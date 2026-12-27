/*
 * Wombat scripting engine - compile / load-time pipeline.
 *
 * Classifies statements, resolves handlers, pre-computes constant
 * expressions, and walks statement blocks into the tree form the
 * runtime executor consumes.
 */

#include <ctype.h>
#include <malloc.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#include "dat.h"

#include "container.h"
#include "convo.h"
#include "egg.h"
#include "filemanager.h"
#include "gmedit.h"
#include "io.h"
#include "multi.h"
#include "nodepool.h"
#include "player.h"
#include "region.h"
#include "stddeque.h"
#include "stl.h"
#include "taglist.h"
#include "usersock.h"
#include "vg_pool.h"
#include "world.h"

// 0x0063E124 - g_ScriptParserState (only written, never read by binary)
static int g_ScriptParserState;

// Custom: the token that was read last, and the first one where the script does
// something else than it says
static const char *g_lastToken, *g_oddToken;

enum {
	TOKEN_SIZE = 128, // of the buffers for a token outside an expression
	NAMES_SIZE = 132, // of the buffer for the names of the parameters
	SIG_SIZE = 256, // of the buffers for the types of arguments
	OPEN_COUNT = 130, // of the nodes that StoreHandlerResult finds open
	LABEL_COUNT = 128, // of the labels and gotos in a block
	DEFAULT_LABEL = -666, // of the default in a switch
	SCRIPT_SECONDS = 10, // of processor time for one run of a script
	EDITOR_SECONDS = 300, // for one that a player in editing mode sets off on itself, or that holds back the updates
	SCRIPT_KILOBYTES = 1000000, // of memory that one run may take
};

#ifndef CLOCK_MONOTONIC_COARSE
#define CLOCK_MONOTONIC_COARSE CLOCK_MONOTONIC
#endif

// Custom: what the bounds for one run of a script need to know
struct run {
	long look; // the millisecond of the last look at them
	unsigned ended; // g_endedRuns at that time
	time_t start; // the processor time from which the run counts, in seconds
	long memory; // in use at that time, in KB
};

// Custom: the runs that went too far
static unsigned g_endedRuns;

// Custom: parser-allocated CString / CUString tracking. StoreIdResult /
// StoreMemberResult malloc a string into a ResultNode value field; the
// binary never frees these (FIXED below) so the parse trees leak their
// embedded strings. We collect every allocation so Wombat_FreeParserStrings
// can release them for valgrind.
static CString **g_ParserCStrings;
static int g_ParserCStringCount;
static int g_ParserCStringCap;
static CUString **g_ParserCUStrings;
static int g_ParserCUStringCount;
static int g_ParserCUStringCap;

static void
Parser_TrackCString(CString *cs)
{
	if (cs == NULL)
		return;
	if (g_ParserCStringCount >= g_ParserCStringCap) {
		int newCap = g_ParserCStringCap ? g_ParserCStringCap * 2 : 64;
		CString **newBuf = (CString **)realloc(g_ParserCStrings, newCap * sizeof(CString *));
		if (newBuf == NULL)
			return;
		g_ParserCStrings = newBuf;
		g_ParserCStringCap = newCap;
	}
	g_ParserCStrings[g_ParserCStringCount++] = cs;
}

static void
Parser_TrackCUString(CUString *cus)
{
	if (cus == NULL)
		return;
	if (g_ParserCUStringCount >= g_ParserCUStringCap) {
		int newCap = g_ParserCUStringCap ? g_ParserCUStringCap * 2 : 64;
		CUString **newBuf = (CUString **)realloc(g_ParserCUStrings, newCap * sizeof(CUString *));
		if (newBuf == NULL)
			return;
		g_ParserCUStrings = newBuf;
		g_ParserCUStringCap = newCap;
	}
	g_ParserCUStrings[g_ParserCUStringCount++] = cus;
}

// Custom: NodePool batch-block tracking. NodePool_Pop mallocs each
// 0x1000-node batch into a single block and threads the entries onto
// the freelist; the binary never retains the block's base pointer so
// no shutdown path can release it. Wombat_FreeNodePoolBlocks walks
// this list and frees every batch for valgrind.
static char **g_NodePoolBlocks;
static int g_NodePoolBlockCount;
static int g_NodePoolBlockCap;

static void
NodePool_TrackBlock(char *block)
{
	if (block == NULL)
		return;
	if (g_NodePoolBlockCount >= g_NodePoolBlockCap) {
		int newCap = g_NodePoolBlockCap ? g_NodePoolBlockCap * 2 : 8;
		char **newBuf = (char **)realloc(g_NodePoolBlocks, newCap * sizeof(char *));
		if (newBuf == NULL)
			return;
		g_NodePoolBlocks = newBuf;
		g_NodePoolBlockCap = newCap;
	}
	g_NodePoolBlocks[g_NodePoolBlockCount++] = block;
}

// Custom: StoreHandlerResult triplet tracking. The coercion routines
// for case / if / while / endfor / break threads malloc 3*uintptr_t
// "triplet" nodes onto ResultNode->extra chains; the binary never
// walks the chains to free them. Wombat_FreeHandlerTriplets releases
// every malloc for valgrind.
static uintptr_t **g_HandlerTriplets;
static int g_HandlerTripletCount;
static int g_HandlerTripletCap;

static void
Parser_TrackHandlerTriplet(uintptr_t *triplet)
{
	if (triplet == NULL)
		return;
	if (g_HandlerTripletCount >= g_HandlerTripletCap) {
		int newCap = g_HandlerTripletCap ? g_HandlerTripletCap * 2 : 64;
		uintptr_t **newBuf = (uintptr_t **)realloc(g_HandlerTriplets, newCap * sizeof(uintptr_t *));
		if (newBuf == NULL)
			return;
		g_HandlerTriplets = newBuf;
		g_HandlerTripletCap = newCap;
	}
	g_HandlerTriplets[g_HandlerTripletCount++] = triplet;
}

// Built-in handler table (moved before LookupHandler which references it)
#include "wombat_compile.h"
#include "packet_handler.h"
#include "wombat_builtins.inc"
#include "objvar.h"

static const char *ParseForward(const char *stream); // 0x0042809E
static const char *ParseInherits(const char *stream); // 0x00427FB9
static const char *ParseMember(const char *stream, int isForwardDecl); // 0x00427EEF
static const char *ParseTrigger(const char *stream); // 0x00427436
static const char *ParseFunction(const char *stream); // 0x0042715B
static void ScriptStringDB_InitWrapper(void); // 0x0042618B
static void CScriptManager_Destructor(CScriptManager *this); // 0x004260D8
static int CoerceToInt(ResultNode **chainPtr); // 0x004285DD
static int CoerceToStr(ResultNode **chainPtr); // 0x004289EE
static int CoerceToUStr(ResultNode **chainPtr); // 0x00428B57
static int CoerceToLoc(ResultNode **chainPtr); // 0x00428CC4
static int CoerceToObj(ResultNode **chainPtr); // 0x00428E11
static int CoerceToList(ResultNode **chainPtr); // 0x00428F5E
static int CoerceToUnknown(ResultNode **chainPtr); // 0x0042907B
static int TypeDispatch(char sigChar, ResultNode **chainPtr); // 0x0042916F
static int StoreTypesFromSig_Inner(const char *sig, ResultNode **chainPtr); // 0x0042924B
static int ClassifyStatement(const char *tokenBuf, CFuncScope *scope); // 0x0042A5E0
static CScriptCompiler *CScriptCompiler_ScalarDelete(CScriptCompiler *compiler, int flags); // 0x0042B180
static void ResultNode_Constructor(ResultNode *node); // 0x0042B301
static void ResultNode_Clear(ResultNode *node); // 0x0042B30C
static int ExtractEventParams(int eventType, va_list ap, EventParam *params); // 0x0042B951
static int DispatchEvent(CItem *entity, int eventType, va_list ap); // 0x0042B951
static const char *readToken(const char *stream, char *outBuf, size_t size);
static void appendEnd(ResultNode **chain);
static int isNext(const char *stream, const int *types, size_t count);
static void logScript(const char *name, const char *kind, const char *what);
static void markOdd(void);
static int isNumber(int typeId);
static int isAlike(int typeId, int other);
static int fitValues(const char *sig, ResultNode **chain);
static void fitCall(const BuiltinHandlerEntry *handler, ResultNode **chain);
static ResultNode **lastValue(ResultNode **chain);
static void keepLast(ResultNode **chain);
static ResultNode *takeOthers(ResultNode **chain);
static int CoerceCheckVarRef(ResultNode **chainPtr, int targetType);
static int CoerceCheckHandler(ResultNode **chainPtr, int targetType, const char *oprlistSig, const char *getObjVarSig);
static int CoerceCheckFunc(ResultNode **chainPtr, int targetType);

/*
 * 0x00406A30 - CEntity::GetBodyType
 *
 * Returns the entity's bodyType (graphic ID).
 */
uint16_t
CEntity_GetBodyType(CItem *item)
{
	return item->resourceEntity.entity.bodyType;
}

/*
 * 0x00406A50 - Script_FireTransferEvent
 *
 * Fires Transfer event (0x41) on entity with target's serial and flag 0.
 */
void
Script_FireTransferEvent(CItem *entity, CItem *target)
{
	Entity_ExecuteEvent(&entity->resourceEntity.entity, Transfer, target->serial, 0);
}

/*
 * 0x00406A6C - Script_FireCheckTransferEvent
 *
 * Fires CheckTransfer event (0x40) on entity with target's serial and flag 1.
 */
void
Script_FireCheckTransferEvent(CItem *entity, CItem *target)
{
	Entity_ExecuteEvent(&entity->resourceEntity.entity, CheckTransfer, target->serial, 1);
}

/*
 * 0x00406AA0 - StoreSemiResult
 *
 * Appends a type-10 ResultNode delimiter to chain, marking the end
 * of a statement or expression for case-dispatch coercion.
 */
void
StoreSemiResult(ResultNode **chain)
{
	ResultNode *n;
	ResultNode **cur = chain;

	while (*cur != NULL)
		cur = &(*cur)->next;
	n = AllocResultNode();
	*cur = n;
	n->next = NULL;
	n->type = 10;
	n->value = 0;
	n->extra = 0;
}

// Custom: ends the script. It stands for a number, since a handler whose
// arguments have no size runs without them.
static const BuiltinHandlerEntry g_endOfScript = { .name = "", .handler = (uintptr_t)ExecAbortCurrent, .opcode = 0, .typeSig = "i" };

// Custom: stand for a keyword within parentheses, which has no value. A return
// ends the script there, and any other keyword is opcode 22, which does nothing.
static const BuiltinHandlerEntry g_returnInside = { .name = "", .handler = (uintptr_t)ExecAbortCurrent, .opcode = 0, .typeSig = "v" };
static const BuiltinHandlerEntry g_keywordInside = { .name = "", .handler = 0, .opcode = 22, .typeSig = "v" };

/*
 * Custom - makeList
 *
 * Returns a new empty list.
 */
static uintptr_t
makeList(void)
{
	return (uintptr_t)CList_Constructor(OperatorNew(sizeof(CList)));
}

// Custom: take a value, and stand for an empty one of the type of this index, or
// for none. DispatchHandler makes the strings, and opcode 1 has it take the list.
static const BuiltinHandlerEntry g_emptyValues[] = {
	{ .name = "", .handler = 0, .opcode = 22, .typeSig = "iu" },
	{ .name = "", .handler = 0, .opcode = 22, .typeSig = "su" },
	{ .name = "", .handler = 0, .opcode = 22, .typeSig = "qu" },
	{ .name = "", .handler = 0, .opcode = 22, .typeSig = "cu" },
	{ .name = "", .handler = 0, .opcode = 22, .typeSig = "ou" },
	{ .name = "", .handler = (uintptr_t)makeList, .opcode = 1, .typeSig = "lu" },
	{ .name = "", .handler = 0, .opcode = 22, .typeSig = "vu" },
};

/*
 * Custom - appendNodes
 *
 * Puts nodes at the end of chain.
 */
static void
appendNodes(ResultNode **chain, ResultNode *nodes)
{
	while (*chain != NULL)
		chain = &(*chain)->next;
	*chain = nodes;
}

/*
 * Helper - AppendResultNode
 *
 * Walk to the end of the chain, allocate and append a new node. This is the
 * pattern every Store* function inlines in the binary: walk **chain until
 * *cur == NULL, then allocate and link a new node.
 */
ResultNode *
AppendResultNode(ResultNode **chain)
{
	ResultNode **cur = chain;
	while (*cur != NULL)
		cur = &(*cur)->next;
	*cur = AllocResultNode();
	(*cur)->next = NULL;
	return *cur;
}

/*
 * Custom - appendEnd
 *
 * Puts a call at the end of chain that ends the script. It stands for a value
 * that is missing or fits no place, where the binary crashes.
 */
static void
appendEnd(ResultNode **chain)
{
	markOdd();
	StoreHandlerResult(chain, &g_endOfScript, NULL);
}

/*
 * Custom - noteOf
 *
 * Returns the argument of node, which starts a block, that tells where the
 * block ends. It is the last one. The binary takes the second one, since it
 * counts on a condition that is a single value.
 */
static ResultNode *
noteOf(const ResultNode *node)
{
	ResultNode *arg = (ResultNode *)node->extra;

	while (arg->next != NULL)
		arg = arg->next;
	return arg;
}

/*
 * 0x00406AFC - StoreTriggerVarResult
 *
 * Appends a type-2 (trigger var rvalue) node referring to value.
 */
void
StoreTriggerVarResult(ResultNode **chain, uintptr_t value)
{
	ResultNode *n = AppendResultNode(chain);
	n->type = 2;
	n->value = value;
	n->extra = 0;
}

/*
 * 0x00406B57 - StoreLVarRef
 *
 * Appends a type-3 (local var lvalue) node referring to value.
 * Used by ProcessAssignment for the LHS of an assignment.
 */
void
StoreLVarRef(ResultNode **chain, uintptr_t value)
{
	ResultNode *n = AppendResultNode(chain);
	n->type = 3;
	n->value = value;
	n->extra = 0;
}

/*
 * 0x00406BB2 - StoreLocalVarResult
 *
 * Appends a type-4 (local var rvalue) node referring to value.
 */
void
StoreLocalVarResult(ResultNode **chain, uintptr_t value)
{
	ResultNode *n = AppendResultNode(chain);
	n->type = 4;
	n->value = value;
	n->extra = 0;
}

/*
 * 0x00406C0D - StoreTVarRef
 *
 * Appends a type-5 (trigger var lvalue) node referring to value.
 * Used by ProcessAssignment for the LHS of a trigger-var assignment.
 */
void
StoreTVarRef(ResultNode **chain, uintptr_t value)
{
	ResultNode *n = AppendResultNode(chain);
	n->type = 5;
	n->value = value;
	n->extra = 0;
}

/*
 * 0x00406C68 - StoreIntLiteral
 *
 * Appends a type-6 (int literal) node carrying value.
 */
void
StoreIntLiteral(ResultNode **chain, uintptr_t value)
{
	ResultNode *n = AppendResultNode(chain);
	n->type = 6;
	n->value = value;
	n->extra = 0;
}

/*
 * 0x00406CC3 - StoreIdResult
 *
 * Appends a type-7 (string literal) node carrying a heap-allocated
 * CString built from tokenBuf. Strips the surrounding quotes when
 * present.
 *
 * FIXED: the binary reads buf[len-1] without first checking len > 0,
 * which loads buf[-1] on an empty string; we guard with len > 0.
 * FIXED: the binary leaks every CString it allocates here - the
 * ResultNode tree that owns the node is later discarded without
 * walking node->value, and neither ResultNode_FreeTree nor any
 * compilation epilogue releases it. We register each CString with
 * Parser_TrackCString so Wombat_FreeParserStrings can release them
 * for valgrind.
 */
void
StoreIdResult(ResultNode **chain, const char *tokenBuf)
{
	ResultNode *n;
	char buf[2048];
	int len;
	CString *cs;

	if (tokenBuf[0] == '"')
		strcpy(buf, tokenBuf + 1);
	else
		strcpy(buf, tokenBuf);

	len = strlen(buf);
	if (len > 0 && buf[len - 1] == '"')
		buf[len - 1] = '\0';

	n = AppendResultNode(chain);
	n->type = 7;
	cs = (CString *)OperatorNew(sizeof(CString));
	if (cs != NULL) {
		CString_Constructor(cs, buf);
		Parser_TrackCString(cs);
	}
	n->value = (uintptr_t)cs;
	n->extra = 0;
}

/*
 * 0x00406E05 - StoreMemberResult
 *
 * Appends a type-8 (unicode string / member ref) node carrying a
 * heap-allocated CUString built from tokenBuf. Strips a leading
 * '"' or 'L"' and a trailing '"'.
 *
 * FIXED: the binary reads buf[len-1] without first checking len > 0,
 * which loads buf[-1] on an empty string; we guard with len > 0.
 * FIXED: same CUString-leak pattern as StoreIdResult - the parse
 * tree that owns this node is later discarded without releasing
 * node->value. We register each CUString with Parser_TrackCUString
 * so Wombat_FreeParserStrings can release them for valgrind.
 */
void
StoreMemberResult(ResultNode **chain, const char *tokenBuf)
{
	ResultNode *n;
	char buf[2048];
	unsigned short wbuf[2048];
	int len;
	CUString *cus;

	// Strip leading '"' or 'L"'
	if (tokenBuf[0] == '"')
		strcpy(buf, tokenBuf + 1);
	else if (tokenBuf[0] == 'L' && tokenBuf[1] == '"')
		strcpy(buf, tokenBuf + 2);
	else
		strcpy(buf, tokenBuf);

	// Strip trailing '"'
	len = strlen(buf);
	if (len > 0 && buf[len - 1] == '"')
		buf[len - 1] = '\0';

	Hex2Wchar(buf, wbuf);

	n = AppendResultNode(chain);
	n->type = 8;
	cus = (CUString *)OperatorNew(sizeof(CUString));
	if (cus != NULL) {
		CUString_Constructor(cus, wbuf);
		Parser_TrackCUString(cus);
	}
	n->value = (uintptr_t)cus;
	n->extra = 0;
}

/*
 * 0x00406F90 - StoreHandlerResult
 *
 * Compile-time helper invoked by ParseStatementBlock. Appends a
 * type-0 handler-reference node to the chain, then applies the
 * coercion needed by control-flow handlers (CASE, SWITCH, IF,
 * WHILE, ENDFOR, BREAK, ...) to rearrange the surrounding nodes.
 *
 * FIXED: the case-rewrite and break-list paths each malloc a
 * 3*uintptr_t "triplet" node that gets threaded into a ResultNode
 * extra/next chain. The binary never walks the chain to release
 * those allocations, so every conditional branch in every loaded
 * script leaks 24 bytes. We register each malloc with
 * Parser_TrackHandlerTriplet so Wombat_FreeHandlerTriplets can
 * release them for valgrind. It also returns 0 for blocks that do not
 * fit together, as an end without its start, where the binary reads in
 * front of its table, and for more open nodes than the table holds. A
 * continue in a switch belongs to the loop around it. The binary goes
 * back to the switch, again and again for ever.
 */
int
StoreHandlerResult(ResultNode **chain, const BuiltinHandlerEntry *handler, ResultNode *argChain)
{
	ResultNode **tailPtr;
	ResultNode *scan;
	ResultNode *walkPtr;
	int matchCount;
	uintptr_t *tmpNode;
	int idx;
	uintptr_t *walkNode;
	uintptr_t savedNode;
	const BuiltinHandlerEntry *nodeHandler;
	int loopVar;
	ResultNode *matches[OPEN_COUNT];

	tailPtr = chain;
	while (*tailPtr != NULL)
		tailPtr = &(*tailPtr)->next;

	*tailPtr = AllocResultNode();
	(*tailPtr)->next = NULL;
	(*tailPtr)->type = 0;
	(*tailPtr)->value = (uintptr_t)handler;

	// TK_CASE coercion
	// Scans chain for TK_SWITCH/TK_ENDSWITCH nodes, rearranges for
	// case/switch nesting.
	if (handler->handler == (uintptr_t)Handler_SWITCH) {
		matchCount = 0;
		scan = *chain;
		while (scan != NULL) {
			if (scan->type != 0) {
				scan = scan->next;
				continue;
			}
			nodeHandler = (const BuiltinHandlerEntry *)(uintptr_t)scan->value;
			if (nodeHandler->handler == (uintptr_t)Handler_CASE || nodeHandler->handler == (uintptr_t)Handler_ENDIF2) {
				matches[matchCount] = scan;
				matchCount++;
			}
			if (scan == *tailPtr)
				break;
			if (nodeHandler->handler == (uintptr_t)Handler_ENDIF2)
				matchCount -= 2;
			if (matchCount < 0 || matchCount == OPEN_COUNT)
				return 0;
			scan = scan->next;
		}

		if (matchCount == 0)
			return 0;

		tmpNode = (uintptr_t *)OperatorNew(3 * sizeof(uintptr_t));
		Parser_TrackHandlerTriplet(tmpNode);
		tmpNode[0] = argChain->value;
		tmpNode[1] = (uintptr_t)*tailPtr;
		tmpNode[2] = noteOf(matches[matchCount - 1])->value;

		noteOf(matches[matchCount - 1])->value = (uintptr_t)tmpNode;

		FreeResultNode(argChain);
		(*tailPtr)->extra = 0;
		return 1;
	}

	// TK_IF / TK_WHILE / TK_BREAK
	// Append type=6 (int literal 0) to argChain.
	if (handler->handler == (uintptr_t)Handler_IF || handler->handler == (uintptr_t)Handler_WHILE || handler->handler == (uintptr_t)Handler_FOR_BODY) {
		StoreIntLiteral(&argChain, 0);
		goto check_endwhile_continue;
	}

	// TK_SWITCH
	// Append type=10 (semi) node to argChain.
	if (handler->handler == (uintptr_t)Handler_CASE) {
		StoreSemiResult(&argChain);
		goto check_endwhile_continue;
	}

	// TK_ENDFOR coercion
	// Looks up TK_ENDWHILE handler, replaces node's value,
	// scans for matching TK_WHILE/TK_ENDWHILE nodes,
	// rearranges chain.
	if (handler->handler == (uintptr_t)Handler_ENDFOR_NOP) {
		handler = LookupHandler("TK_ENDWHILE", "v");
		(*tailPtr)->value = (uintptr_t)handler;

		matchCount = 0;
		scan = *chain;
		while (scan != NULL) {
			if (scan->type != 0) {
				scan = scan->next;
				continue;
			}
			nodeHandler = (const BuiltinHandlerEntry *)(uintptr_t)scan->value;
			if (nodeHandler->handler == (uintptr_t)Handler_WHILE || nodeHandler->handler == (uintptr_t)Handler_ENDWHILE) {
				matches[matchCount] = scan;
				matchCount++;
			}
			if (scan == *tailPtr)
				break;
			if (nodeHandler->handler == (uintptr_t)Handler_ENDWHILE)
				matchCount -= 2;
			if (matchCount < 0 || matchCount == OPEN_COUNT)
				return 0;
			scan = scan->next;
		}
		if (matchCount < 2)
			return 0;

		// Move node after matches[matchCount-2] to just before
		// matches[matchCount-1]
		scan = matches[matchCount - 2]->next;
		matches[matchCount - 2]->next = scan->next;

		walkPtr = matches[matchCount - 2];
		while (walkPtr->next != matches[matchCount - 1])
			walkPtr = walkPtr->next;

		scan->next = walkPtr->next;
		walkPtr->next = scan;
		tailPtr = &scan->next;
	}

check_endwhile_continue:
	// TK_ENDWHILE / TK_CONTINUE coercion
	if (handler->handler == (uintptr_t)Handler_ENDWHILE || handler->handler == (uintptr_t)Handler_ENDFOR) {
		matchCount = 0;
		scan = *chain;
		while (scan != NULL) {
			if (scan->type != 0) {
				scan = scan->next;
				continue;
			}
			nodeHandler = (const BuiltinHandlerEntry *)(uintptr_t)scan->value;
			if (nodeHandler->handler == (uintptr_t)Handler_WHILE || nodeHandler->handler == (uintptr_t)Handler_ENDWHILE ||
			        nodeHandler->handler == (uintptr_t)Handler_CASE || nodeHandler->handler == (uintptr_t)Handler_ENDIF2) {
				matches[matchCount] = scan;
				matchCount++;
			} else if (nodeHandler->handler == (uintptr_t)Handler_FOR_BODY && handler->handler == (uintptr_t)Handler_ENDWHILE) {
				matches[matchCount] = scan;
				matchCount++;
			} else if (scan == *tailPtr) {
				matches[matchCount] = scan;
				matchCount++;
			}
			if (scan == *tailPtr)
				break;
			if (nodeHandler->handler == (uintptr_t)Handler_ENDWHILE || nodeHandler->handler == (uintptr_t)Handler_ENDIF2) {
				matchCount -= 2;
				while (matchCount > 0 && ((const BuiltinHandlerEntry *)(uintptr_t)matches[matchCount]->value)->handler == (uintptr_t)Handler_FOR_BODY) {
					matchCount--;
				}
			}
			if (matchCount < 0 || matchCount == OPEN_COUNT)
				return 0;
			scan = scan->next;
		}

		if (handler->handler == (uintptr_t)Handler_ENDWHILE) {
			// TK_ENDWHILE post-processing
			idx = matchCount - 2;
			while (idx >= 0 && ((const BuiltinHandlerEntry *)(uintptr_t)matches[idx]->value)->handler == (uintptr_t)Handler_FOR_BODY)
				idx--;
			if (idx < 0)
				return 0;

			StoreIntLiteral(&argChain, 0);
			argChain->value = (uintptr_t)matches[idx];

			noteOf(matches[idx])->value = (uintptr_t)*tailPtr;

			idx++;
			while (idx < matchCount - 1) {
				((ResultNode *)(uintptr_t)matches[idx]->extra)->value = (uintptr_t)*tailPtr;
				idx++;
			}
		} else {
			// TK_CONTINUE post-processing
			idx = matchCount - 2;
			while (idx >= 0 && ((const BuiltinHandlerEntry *)(uintptr_t)matches[idx]->value)->handler == (uintptr_t)Handler_CASE)
				idx--;
			if (idx < 0)
				return 0;
			StoreIntLiteral(&argChain, 0);
			argChain->value = (uintptr_t)matches[idx];
		}
		goto epilogue;
	}

	// TK_ENDSWITCH coercion
	if (handler->handler == (uintptr_t)Handler_ENDIF2) {
		matchCount = 0;
		scan = *chain;
		while (scan != NULL) {
			if (scan->type != 0) {
				scan = scan->next;
				continue;
			}
			nodeHandler = (const BuiltinHandlerEntry *)(uintptr_t)scan->value;
			if (nodeHandler->handler == (uintptr_t)Handler_CASE || nodeHandler->handler == (uintptr_t)Handler_ENDIF2 ||
			        nodeHandler->handler == (uintptr_t)Handler_WHILE || nodeHandler->handler == (uintptr_t)Handler_ENDWHILE ||
			        nodeHandler->handler == (uintptr_t)Handler_FOR_BODY) {
				matches[matchCount] = scan;
				matchCount++;
			}
			if (scan == *tailPtr)
				break;
			if (nodeHandler->handler == (uintptr_t)Handler_ENDIF2 || nodeHandler->handler == (uintptr_t)Handler_ENDWHILE) {
				matchCount -= 2;
				while (matchCount > 0 && ((const BuiltinHandlerEntry *)(uintptr_t)matches[matchCount]->value)->handler == (uintptr_t)Handler_FOR_BODY) {
					matchCount--;
				}
			}
			if (matchCount < 0 || matchCount == OPEN_COUNT)
				return 0;
			scan = scan->next;
		}

		// Skip TK_BREAK entries from the end
		loopVar = 2;
		while (loopVar <= matchCount && ((const BuiltinHandlerEntry *)(uintptr_t)matches[matchCount - loopVar]->value)->handler == (uintptr_t)Handler_FOR_BODY) {
			((ResultNode *)(uintptr_t)matches[matchCount - loopVar]->extra)->value = (uintptr_t)*tailPtr;
			loopVar++;
		}
		if (loopVar > matchCount)
			return 0;

		// Get saved chain pointer
		savedNode = noteOf(matches[matchCount - loopVar])->value;
		walkNode = (uintptr_t *)savedNode;

		// Walk sentinel chain looking for -666 marker
		while (walkNode != NULL) {
			if (walkNode[0] == 0xFFFFFD66)
				break;
			walkNode = (uintptr_t *)walkNode[2];
		}

		if (walkNode == NULL) {
			// Allocate new sentinel node
			walkNode = (uintptr_t *)OperatorNew(3 * sizeof(uintptr_t));
			Parser_TrackHandlerTriplet(walkNode);
			walkNode[2] = savedNode;
			walkNode[0] = 0xFFFFFD66;
			walkNode[1] = (uintptr_t)matches[matchCount - 1];
			noteOf(matches[matchCount - loopVar])->value = (uintptr_t)walkNode;
		}

		goto epilogue;
	}

	// TK_ELSE / TK_ENDIF coercion
	if (handler->handler == (uintptr_t)Handler_ELSE || handler->handler == (uintptr_t)Handler_ENDIF) {
		matchCount = 0;
		scan = *chain;
		while (scan != NULL) {
			if (scan->type != 0) {
				scan = scan->next;
				continue;
			}
			nodeHandler = (const BuiltinHandlerEntry *)(uintptr_t)scan->value;
			if (nodeHandler->handler == (uintptr_t)Handler_IF || nodeHandler->handler == (uintptr_t)Handler_ELSE || nodeHandler->handler == (uintptr_t)Handler_ENDIF) {
				matches[matchCount] = scan;
				matchCount++;
			}
			if (scan == *tailPtr)
				break;
			if (nodeHandler->handler == (uintptr_t)Handler_ENDIF) {
				matchCount -= 2;
				if (matchCount >= 0 && ((const BuiltinHandlerEntry *)(uintptr_t)matches[matchCount]->value)->handler == (uintptr_t)Handler_ELSE)
					matchCount--;
			}
			if (matchCount < 0 || matchCount == OPEN_COUNT)
				return 0;
			scan = scan->next;
		}

		if (matchCount < 2)
			return 0;

		nodeHandler = (const BuiltinHandlerEntry *)(uintptr_t)matches[matchCount - 2]->value;
		if (handler->handler == (uintptr_t)Handler_ELSE) {
			// TK_ELSE
			if (nodeHandler->handler != (uintptr_t)Handler_IF)
				return 0;
			StoreIntLiteral(&argChain, 0);
			noteOf(matches[matchCount - 2])->value = (uintptr_t)*tailPtr;
		} else {
			// TK_ENDIF
			if (nodeHandler->handler == (uintptr_t)Handler_ELSE) {
				((ResultNode *)(uintptr_t)matches[matchCount - 2]->extra)->value = (uintptr_t)*tailPtr;
			} else {
				noteOf(matches[matchCount - 2])->value = (uintptr_t)*tailPtr;
			}
		}
		goto epilogue;
	}

epilogue:
	(*tailPtr)->extra = (uintptr_t)argChain;
	return 1;
}

/*
 * 0x004077AB - StoreFuncCallResult
 *
 * Appends a type-1 (script function call) node carrying funcIndex
 * and argChain. The argument chain becomes owned by the new node
 * and is consumed when the function is later executed.
 */
void
StoreFuncCallResult(ResultNode **chain, int funcIndex, ResultNode *argChain)
{
	ResultNode *n = AppendResultNode(chain);
	n->type = 1; /* function reference */
	n->value = (uint32_t)funcIndex;
	n->extra = (uintptr_t)argChain;
}

/*
 * 0x00407805 - StoreGotoResult
 *
 * Appends a type=9 node for goto labels. Allocates a copy of the
 * label string (malloc + strcpy). Used by STMT_GOTO processing.
 */
void
StoreGotoResult(ResultNode **chain, const char *label)
{
	ResultNode *n = AppendResultNode(chain);

	n->type = 9;
	n->value = (uintptr_t)OperatorNew(strlen(label) + 1);
	strcpy((char *)n->value, label);
	n->extra = 0;
}

/*
 * 0x0040788A - ResolveGotoLabels
 *
 * Post-compilation pass that resolves goto/label nodes in a ResultNode chain.
 * Walks the chain collecting type=9 nodes into parallel arrays of name strings
 * and node pointers. Label definitions (names ending with ':') get their value
 * cleared. Goto references get converted to type=0 handler nodes with a
 * TK_GOTO handler and a type=6 child node pointing to the target label node.
 *
 * Returns 1 if all gotos resolved, 0 if any label not found.
 *
 * FIXED: returns 0 as well for more labels and gotos than the tables hold, and
 * has room for "bad label" and the longest token in buf. The binary writes past
 * the end of each.
 */
int
ResolveGotoLabels(ResultNode *head)
{
	char *values[LABEL_COUNT]; // ebp-0x400
	ResultNode *nodes[LABEL_COUNT]; // ebp-0x200
	int count; // ebp-0x484
	int i; // ebp-0x488
	int j; // ebp-0x48C
	char buf[TOKEN_SIZE + 12]; // ebp-0x480
	char *p; // ebp-0x490

	// Pass 1: collect all type=9 (goto/label) nodes
	count = 0;
	while (head != NULL) {
		if (head->type == 9) {
			if (count == LABEL_COUNT)
				return 0;
			values[count] = (char *)head->value;
			nodes[count] = head;
			count++;
		}
		head = head->next;
	}

	// Pass 2: resolve each entry
	for (i = 0; i < count; i++) {
		// Check if last char is ':' (label definition)
		int len = strlen(values[i]);
		if (values[i][len - 1] == ':') {
			// Label definition: clear the value field
			nodes[i]->value = 0;
			continue;
		}

		// Goto reference: build "name:" and search for matching label
		strcpy(buf, values[i]);
		strcat(buf, ":");

		for (j = 0; j < count; j++) {
			if (strcmp(values[j], buf) == 0)
				break;
		}

		if (j == count) {
			// Label not found
			sprintf(buf, "bad label '%s'", values[i]);
			break;
		}

		// Resolve: convert type=9 node to type=0 (handler) with TK_GOTO
		nodes[i]->type = 0;
		nodes[i]->value = (uintptr_t)LookupHandler("TK_GOTO", "vi");

		// Allocate child node: type=6 (int literal) pointing to label node
		nodes[i]->extra = (uintptr_t)AllocResultNode();
		{
			ResultNode *child = (ResultNode *)(uintptr_t)nodes[i]->extra;
			child->type = 6;
			child->value = (uintptr_t)nodes[j];
			child->next = NULL;
			child->extra = 0;
		}
	}

	// Cleanup: free all collected label name strings
	for (j = 0; j < count; j++) {
		p = values[j];
		OperatorDelete(p);
	}

	// Return 1 if all resolved (i reached count), 0 otherwise
	if (i == count)
		return 1;
	return 0;
}

/*
 * 0x00425CC0 - ScriptCreation_BeginDefer
 *
 * Sets g_deferScriptCreation = 1, resets count and list head to 0.
 */
void
ScriptCreation_BeginDefer(void)
{
	g_deferScriptCreation = 1;
	g_scriptCreationCount = 0;
	g_scriptCreationListHead = NULL;
}

/*
 * Helper - CoerceCheckVarRef
 *
 * Check var ref type (cases 2-5).
 *
 * Returns 0 when the variable referenced by the current node has
 * typeId == targetType, advancing *chainPtr; returns 1 on mismatch.
 */
static int
CoerceCheckVarRef(ResultNode **chainPtr, int targetType)
{
	CNamedScopeEntry *var = (CNamedScopeEntry *)(uintptr_t)(*chainPtr)->value;
	if (var->typeId == targetType) {
		*chainPtr = (*chainPtr)->next;
		return 0;
	}
	return 1;
}

/*
 * Custom - isInParens
 *
 * Tells whether node stands for one value in parentheses.
 */
static int
isInParens(const ResultNode *node)
{
	return node->type == 0 && ((const BuiltinHandlerEntry *)node->value)->handler == (uintptr_t)Opr_null && ((const ResultNode *)node->extra)->next == NULL;
}

/*
 * Custom - typeOf
 *
 * Returns the type of the value that node stands for. One in parentheses has
 * the type that it has without them.
 */
static int
typeOf(ResultNode *node)
{
	int flag;

	while (isInParens(node))
		node = (ResultNode *)node->extra;
	return ResolveResultType(g_ScriptCompiler->script, node, &flag);
}

/*
 * Custom - openParens
 *
 * Takes the parentheses off a value that is no number, which node would be with
 * them.
 */
static void
openParens(ResultNode *node)
{
	ResultNode *next = node->next, *value;

	if (typeOf(node) == WTYPE_INT)
		return;
	while (isInParens(node)) {
		value = (ResultNode *)node->extra;
		*node = *value;
		node->next = next;
		FreeResultNode(value);
	}
}

/*
 * Helper - CoerceCheckHandler
 *
 * Check handler result type (case 0) with oprlist/getObjVar
 * specialization for WTYPE_UNKNOWN handlers.
 *
 * Returns 0 when the handler's return type matches targetType.
 * For WTYPE_UNKNOWN handlers, rebinds Opr_listuni and
 * Script_getObjVar to the typed variants matching the requested
 * sigs and treats them as a match. A getObjVar without such a variant
 * ends the script. Returns 1 on a real mismatch.
 */
static int
CoerceCheckHandler(ResultNode **chainPtr, int targetType, const char *oprlistSig, const char *getObjVarSig)
{
	const BuiltinHandlerEntry *handler;
	int typeId;

	handler = (const BuiltinHandlerEntry *)(uintptr_t)(*chainPtr)->value;
	typeId = typeOf(*chainPtr);

	if (typeId == targetType) {
		openParens(*chainPtr);
		*chainPtr = (*chainPtr)->next;
		return 0;
	}
	if (typeId == WTYPE_UNKNOWN) {
		if (handler->handler == (uintptr_t)Opr_listuni) {
			(*chainPtr)->value = (uintptr_t)LookupHandler("oprlist", oprlistSig);
		} else if (handler->handler == (uintptr_t)Script_getObjVar) {
			handler = getObjVarSig != NULL ? LookupHandler("getObjVar", getObjVarSig) : NULL;
			if (handler == NULL) {
				markOdd();
				handler = &g_endOfScript;
			}
			(*chainPtr)->value = (uintptr_t)handler;
		}
		*chainPtr = (*chainPtr)->next;
		return 0;
	}
	return 1;
}

/*
 * Helper - CoerceCheckFunc
 *
 * Check script function return type (case 1).
 *
 * Returns 0 when the function referenced by the current node has
 * return type == targetType, advancing *chainPtr; returns 1 on
 * mismatch.
 */
static int
CoerceCheckFunc(ResultNode **chainPtr, int targetType)
{
	CScript *script;
	CFunction *func;
	int funcIdx;
	int retType;

	script = g_ScriptCompiler->script;
	funcIdx = (int)(*chainPtr)->value;
	func = (CFunction *)((char *)script->funcList.array + funcIdx * (int)sizeof(CFunction));
	retType = GetFuncRetType(func);
	if (retType != targetType)
		return 1;
	*chainPtr = (*chainPtr)->next;
	return 0;
}

/*
 * 0x00425CE3 - ScriptCreation_FlushDeferred
 *
 * Clears g_deferScriptCreation. If g_scriptCreationListHead is NULL,
 * returns. Otherwise collects all blocks from the linked list into a
 * CVector (newest-first), then iterates entries 0..count-1 starting
 * from the oldest block (last in vector). For each entry, looks up
 * the entity by serial and fires Entity_ExecuteEvent(entity, 0x0F,
 * param). Every 256 entries, frees the exhausted block and advances
 * to the next one. Clears g_scriptCreationListHead, destroys vector.
 *
 * FIXED: the binary only frees a block on the `(i & 0xFF) == 0xFF`
 * boundary, so when `g_scriptCreationCount` is not a multiple of 256
 * the final partial block is processed but never released. Free the
 * remaining block (if any) after the loop. When the count is a multiple of
 * 256, the binary reads in front of the vector.
 */
void
ScriptCreation_FlushDeferred(void)
{
	CVector vec;
	static const char vecType = 0;
	ScriptCreationBlock *node;
	int idx;
	int i;
	CItem *entity;
	ScriptCreationBlock *oldBlock;
	int slot;

	g_deferScriptCreation = 0;

	if (g_scriptCreationListHead == NULL)
		return;

	CVector_Constructor(&vec, &vecType);

	node = g_scriptCreationListHead;
	while (node != NULL) {
		CVector_PushBack(&vec, (uintptr_t)node);
		node = node->next;
	}

	idx = (int)CVector_GetCount(&vec) - 1;
	node = (ScriptCreationBlock *)((uintptr_t *)vec.begin)[idx];

	for (i = 0; i < g_scriptCreationCount; i++) {
		slot = i & 0xFF;

		entity = CWorld_FindBySerial(g_World, node->serials[slot]);

		if (entity != NULL) {
			Entity_ExecuteEvent(&entity->resourceEntity.entity, 0x0F, node->params[slot]);
		}

		if ((i & 0xFF) == 0xFF) {
			oldBlock = (ScriptCreationBlock *)((uintptr_t *)vec.begin)[idx];
			OperatorDelete(oldBlock);
			idx--;
			if (idx >= 0)
				node = (ScriptCreationBlock *)((uintptr_t *)vec.begin)[idx];
		}
	}

	if (idx >= 0) {
		oldBlock = (ScriptCreationBlock *)((uintptr_t *)vec.begin)[idx];
		OperatorDelete(oldBlock);
	}

	g_scriptCreationListHead = NULL;
	CVector_Destructor(&vec);
}

/*
 * 0x00425E4B - ScriptCreation_RecordDeferred
 *
 * Records an entity serial and script instance for deferred creation
 * event firing. Allocates 0x804-byte blocks as needed (every 256
 * entries), links them into g_scriptCreationListHead. Stores the
 * entity's serial at block->serials[slot] and scriptInstance at
 * block->params[slot].
 */
void
ScriptCreation_RecordDeferred(CItem *entity, uint32_t scriptInstance)
{
	int slot;
	ScriptCreationBlock *block;

	if ((g_scriptCreationCount & 0xFF) == 0) {
		block = (ScriptCreationBlock *)OperatorNew(sizeof(ScriptCreationBlock));
		block->next = g_scriptCreationListHead;
		g_scriptCreationListHead = block;
	}

	slot = g_scriptCreationCount & 0xFF;
	g_scriptCreationListHead->serials[slot] = entity->serial;
	g_scriptCreationListHead->params[slot] = scriptInstance;
	g_scriptCreationCount++;
}

/*
 * 0x00425ECE - TriggerEdit_DetachScript
 *
 * Cdecl wrapper: calls CResourceEntity::RemoveObjVar (0x004CDEAC)
 * which removes named tag from entity->tagList.
 */
void
TriggerEdit_DetachScript(CItem *ent, const char *data)
{
	CResourceEntity_RemoveObjVar(ent, data);
}

/*
 * 0x00425EDF - ObjVar_SetStr
 *
 * Sets (type, value) under name on entity, then destroys name. The
 * binary takes name by value; the C port passes a pointer that the
 * callee destructs to keep the same ownership semantics.
 */
void
ObjVar_SetStr(CItem *entity, CString *name, int type, uintptr_t value)
{
	const char *nameStr;

	nameStr = CString_GetData(name);
	CEntity_SetObjVar(entity, nameStr, type, value);
	CString_Destructor(name);
}

/*
 * 0x00425F34 - Entity_AttachScript
 *
 * Loads (or finds) the named script class, allocates an instance, binds it
 * to entity, and either records the creation event for deferred firing or
 * fires it immediately. Returns NULL on success or an error message string
 * on failure.
 */
const char *
Entity_AttachScript(CItem *entity, const char *scriptName, int fireCreation)
{
	CScript *scriptClass;
	ScriptAttachNode *instance;

	scriptClass = CScriptManager_FindOrLoad(&g_ScriptManager, scriptName);
	if (scriptClass == NULL)
		return "Failed to get script class";

	if (CResourceEntity_HasScriptClass(entity, scriptClass))
		return "Script already attached of class";

	instance = CScriptManager_CreateInstance(&g_ScriptManager, scriptClass);
	if (instance == NULL)
		return "Failed to get script instance";

	CScriptInstance_AttachToEntity(instance, entity);

#ifdef DEBUG_UPDATEREGION
	fprintf(stderr, "AttachScript: 0x%08X '%s' -> OK (trigHandlers[0x10]=%p)\n", entity->serial, scriptName, scriptClass->trigHandlers[0x10]);
#endif

	if (fireCreation) {
		if (g_deferScriptCreation) {
			ScriptCreation_RecordDeferred(entity, (uintptr_t)instance);
		} else {
			Entity_ExecuteEvent(&entity->resourceEntity.entity, 0x0F, (uintptr_t)instance);
		}
	}

	return NULL;
}

/*
 * Custom - Entity_AttachHeld
 *
 * Attaches a script and runs its creation event, for a function that goes on
 * with entity and with others even if that event deletes them (CItem_HoldAll).
 */
const char *
Entity_AttachHeld(CItem *entity, const char *scriptName)
{
	HeldItem held;
	const char *fault;

	CItem_HoldAll(&held, entity);
	fault = Entity_AttachScript(entity, scriptName, 1);
	CItem_LetGo(&held);
	return fault;
}

/*
 * 0x00425FD2 - ValidateInWorld
 *
 * For body types flagged in g_ValidateInWorldBitmap, which are those of
 * objscr.txt, attaches a script named after the body type id and fires its
 * creation event. Returns 0 when the script destroyed the entity, 1
 * otherwise.
 *
 * FIXED: the script may delete others too, for example the creature that
 * bleeds. The binary's callers go on with their freed memory.
 */
int
ValidateInWorld(CItem *item)
{
	HeldItem held;
	uint16_t artID;
	char nameBuf[16];
	CScript *script;

	artID = item->resourceEntity.entity.bodyType;

	// Check bitmap: if bit not set, item is valid
	if ((g_ValidateInWorldBitmap[artID >> 5] & (1U << (artID & 0x1F))) == 0)
		return 1;

	// Bit is set: look up script by artID string
	sprintf(nameBuf, "%d", artID);
	script = CScriptManager_FindOrLoad(&g_ScriptManager, nameBuf);
	if (script == NULL)
		return 1;

	if (CResourceEntity_HasScriptClass(item, script))
		return 1;

	// Attach script with fireCreation = 1
	CItem_HoldAll(&held, NULL);
	Entity_AttachScript(item, nameBuf, 1);
	CItem_LetGo(&held);

	// Re-validate: script may have destroyed the entity
	return !CItem_IsGoing(item);
}

/*
 * 0x00426097 - CScriptManager::Init
 *
 * Resets the script manager: clears the loaded-script list head,
 * zeroes the validate-in-world bitmap, and clears the intern
 * string hash buckets.
 */
CScriptManager *
CScriptManager_Init(CScriptManager *this)
{
	this->head = NULL;
	memset(g_ValidateInWorldBitmap, 0, 0x800);
	memset(this->internBuckets, 0, sizeof(this->internBuckets));

	return this;
}

/*
 * 0x004260D8 - CScriptManager::~CScriptManager
 *
 * No-op destructor (registered via atexit but does nothing).
 */
static __attribute__((unused)) void
CScriptManager_Destructor(CScriptManager *this)
{
	USED(this);
}

/*
 * 0x004260E3 - CScriptManager::AddScript
 *
 * Inserts script at the head of the manager's loaded-scripts list.
 */
void
CScriptManager_AddScript(CScriptManager *mgr, CScript *script)
{
	script->nextLoaded = mgr->head;
	mgr->head = script;
}

/*
 * 0x00426106 - CScriptManager::FindOrLoadScript
 *
 * Returns the loaded script with the given name, loading it from
 * disk on first use. Tracks recursion depth in g_ScriptLoadCount.
 */
CScript *
CScriptManager_FindOrLoad(CScriptManager *mgr, const char *name)
{
	CScript *script;

	// Walk linked list searching by name
	for (script = mgr->head; script != NULL; script = script->nextLoaded) {
		if (strcmp(script->name, name) == 0)
			return script;
	}

	// Not found - load from file
	g_ScriptLoadCount++;
	script = CScriptManager_LoadScript(mgr, name);
	g_ScriptLoadCount--;

	return script;
}

/*
 * 0x0042618B - ScriptStringDB_InitWrapper
 *
 * Static initializer that constructs the global script string
 * database vector.
 */
static __attribute__((unused)) void
ScriptStringDB_InitWrapper(void)
{
	CVector_ConstructorWrapper((CVector *)&g_ScriptStringDB);
}

/*
 * Custom - isToken
 *
 * Tells whether the code at p is that of a token.
 */
static int
isToken(const char *p)
{
	uint16_t code;
	int i;

	memcpy(&code, p, sizeof(code));
	if (code == 0) // what g_TokenVariants has for a token that is a text
		return 0;
	for (i = 0; i < TOKEN_TYPE_COUNT * 5; i++) {
		if (g_TokenVariants[i / 5][i % 5] == code)
			return 1;
	}
	return 0;
}

/*
 * Custom - isNamed
 *
 * Tells whether the token at p stands for a string of sdb.txt.
 */
static int
isNamed(const char *p)
{
	return ScriptTokenizer_MatchToken(p, T_STR) || ScriptTokenizer_MatchToken(p, T_ID);
}

/*
 * Custom - skipToken
 *
 * Returns what follows the token at p.
 */
static const char *
skipToken(const char *p)
{
	if (isNamed(p) || ScriptTokenizer_MatchToken(p, T_WORD))
		return p + 4;
	if (ScriptTokenizer_MatchToken(p, T_BYTE))
		return p + 3;
	if (ScriptTokenizer_MatchToken(p, T_DWORD))
		return p + 6;
	return p + 2;
}

/*
 * Custom - isWholeScript
 *
 * Tells whether the size bytes at bytecode are whole tokens alone, and whether
 * sdb.txt has a string for each text and a line for each name. A text with the
 * token of a name counts as a text, and one that begins with L as Unicode.
 */
static int
isWholeScript(const char *bytecode, long size)
{
	const char *p, *text, *end = bytecode + size;
	uint16_t number;

	for (p = bytecode; p < end; p = skipToken(p)) {
		if (!isToken(p))
			return 0;
		if (isNamed(p)) {
			if (end - p < 4)
				return 0;
			memcpy(&number, p + 2, sizeof(number));
			if (number >= CVector_GetCount16((CVector *)&g_ScriptStringDB))
				return 0;
			text = CScriptStringDB_Get(&g_ScriptStringDB, number);
			if (*text == '\0' || (strchr(text, '"') == NULL && ScriptTokenizer_MatchToken(p, T_STR)))
				return 0;
		}
	}
	return p == end;
}

/*
 * Custom - dropBlockEnds
 *
 * Takes the words that end a block out of the script at bytecode, since a brace
 * does that, and returns the place of the first one or NULL. The binary passes
 * over one between two declarations, and does not come back from one in a
 * function. It takes any token for the semicolon behind a declaration or the
 * comma behind a parameter, so a word where one of them is missing turns into
 * it.
 */
static const char *
dropBlockEnds(char *bytecode)
{
	static const int words[] = { TK_ENDIF, TK_ENDWHILE, TK_ENDFOR, TK_ENDSWITCH };
	static const int ends[] = { SM_RPAREN, T_STR, T_BYTE, T_WORD, T_DWORD, T_ID };
	static const int starts[] = { TK_INT, TK_STRING, TK_USTRING, TK_LOC, TK_OBJ, TK_LIST, TK_VOID, TK_FUNCTION, TK_TRIGGER, TK_MEMBER, TK_INHERITS, TK_FORWARD };
	const char *p, *next, *first = NULL, *before = NULL;
	char *to = bytecode;
	int braces = 0, parens = 0;

	for (p = bytecode; *p != '\0'; p = next) {
		next = skipToken(p);
		if (!isNext(p, words, sizeof(words) / sizeof(words[0]))) {
			if (ScriptTokenizer_MatchToken(p, SM_LBRACE))
				braces++;
			else if (ScriptTokenizer_MatchToken(p, SM_RBRACE) && braces > 0)
				braces--;
			else if (ScriptTokenizer_MatchToken(p, SM_LPAREN))
				parens++;
			else if (ScriptTokenizer_MatchToken(p, SM_RPAREN) || ScriptTokenizer_MatchToken(p, SM_SEMI))
				parens = 0;
			before = to;
			memmove(to, p, next - p);
			to += next - p;
			continue;
		}
		if (first == NULL)
			first = to;
		if (braces == 0 && before != NULL && isNext(before, ends, sizeof(ends) / sizeof(ends[0])) &&
		        (*next == '\0' || isNext(next, starts, sizeof(starts) / sizeof(starts[0])))) {
			before = to;
			memcpy(to, &g_TokenVariants[parens > 0 ? SM_COMMA : SM_SEMI][0], 2);
			to += 2;
		}
	}
	*to = '\0';
	return first;
}

/*
 * Custom - markOdd
 *
 * Notes that the script does something else than it says at the last token.
 */
static void
markOdd(void)
{
	if (g_oddToken == NULL)
		g_oddToken = g_lastToken;
}

/*
 * Custom - placeOf
 *
 * Returns what and where: the declaration in the script at bytecode that has
 * token or comes next, and the last name up to there. A declaration may lack
 * its name.
 */
static const char *
placeOf(const char *bytecode, const char *token, const char *what)
{
	static const struct {
		int token;
		const char *name;
	} kinds[] = {
		{ TK_FUNCTION, "function" },
		{ TK_TRIGGER, "trigger" },
		{ TK_MEMBER, "member" },
		{ TK_FORWARD, "forward" },
		{ TK_INHERITS, "inherits" },
	};
	static char place[320];
	const char *p, *name, *kind = "", *declared = "", *last = "";
	uint16_t number;
	size_t i;
	int depth = 0;

	for (p = bytecode; *p != '\0' && (p <= token || *declared == '\0'); p = skipToken(p)) {
		for (i = 0; i < sizeof(kinds) / sizeof(kinds[0]); i++) {
			if (depth == 0 && ScriptTokenizer_MatchToken(p, kinds[i].token))
				break;
		}
		if (i < sizeof(kinds) / sizeof(kinds[0])) {
			if (p > token && *kind != '\0')
				break;
			kind = kinds[i].name;
			declared = "";
		}
		if (ScriptTokenizer_MatchToken(p, T_ID)) {
			memcpy(&number, p + 2, sizeof(number));
			name = CScriptStringDB_Get(&g_ScriptStringDB, number);
			if (p <= token || *last == '\0')
				last = name;
			if (*kind != '\0' && *declared == '\0')
				declared = name;
		}
		if (ScriptTokenizer_MatchToken(p, SM_LBRACE))
			depth++;
		else if (ScriptTokenizer_MatchToken(p, SM_RBRACE))
			depth--;
	}
	snprintf(place, sizeof(place), "%s: %s%s%s%s%s", what, kind, *declared != '\0' ? " " : "", declared, *last != '\0' ? ", near " : "", last);
	return place;
}

// Custom: the scripts that were refused, and when their files had changed. An
// heir was refused for a script that it inherits.
static struct refusal {
	struct refusal *next;
	struct timespec changed;
	int isHeir;
	char name[];
} *g_refusals;

// Custom: why the script that compiles cannot inherit another one, or empty
static char g_parentFault[192];

/*
 * Custom - logScript
 *
 * Logs what the matter is with the script name.
 */
static void
logScript(const char *name, const char *kind, const char *what)
{
	char msg[800];

	snprintf(msg, sizeof(msg), "scripts/%s.m %s", name, what);
	EventLogger_Log(&g_EventLogger, 0, 0, 0, "", "script", kind, msg);
}

/*
 * Custom - isRefused
 *
 * Tells whether the script name was refused, as an heir or for itself, when its
 * file had changed at this time.
 */
static int
isRefused(const char *name, const struct timespec *changed, int isHeir)
{
	const struct refusal *r;

	for (r = g_refusals; r != NULL; r = r->next) {
		if (r->isHeir == isHeir && strcmp(r->name, name) == 0 && r->changed.tv_sec == changed->tv_sec && r->changed.tv_nsec == changed->tv_nsec)
			return 1;
	}
	return 0;
}

/*
 * Custom - refuseScript
 *
 * Refuses the script name, and logs why unless it did so since the last change
 * of its file. The loader reads an heir again all the same, since the file of
 * the other script may have changed.
 */
static void
refuseScript(const char *name, const struct timespec *changed, int isHeir, const char *why)
{
	struct refusal *r;

	if (isRefused(name, changed, isHeir))
		return;
	r = (struct refusal *)OperatorNew(sizeof(*r) + strlen(name) + 1);
	strcpy(r->name, name);
	r->changed = *changed;
	r->isHeir = isHeir;
	r->next = g_refusals;
	g_refusals = r;
	logScript(name, "error", why);
}

/*
 * Custom - forgetRefusals
 *
 * Has the loader read each refused script again. One that inherits another may
 * compile once that one is replaced.
 */
void
forgetRefusals(void)
{
	struct refusal *r;

	while ((r = g_refusals) != NULL) {
		g_refusals = r->next;
		OperatorDelete(r);
	}
}

/*
 * 0x004261BB - CScriptManager::LoadScript
 *
 * Reads "<name>.m" from the script directory, parses it via
 * ParseScriptOuter, and registers the result with the manager. On
 * the first load it also primes the SDB by reading sdb.txt.
 * Returns NULL on read or parse failure.
 *
 * FIXED: returns NULL for a script that is cut short or has a hole, that is
 * newer than sdb.txt, that does not compile, or whose parent does not load, and
 * logs the reason. Its file is read again once it has changed. The binary goes
 * round for ever at the end of such a script, reads past the end of the string
 * table for one that is newer, and crashes for one without its parent or with a
 * longer name than its buffers hold. The log also names the first place where a
 * script does something else than it says.
 */
CScript *
CScriptManager_LoadScript(CScriptManager *mgr, const char *name)
{
	char filename[1024];
	FILE *fp;
	struct stat st;
	long fileSize;
	char *bytecode;
	const char *dropped;
	CScript *script;

	int oldSdbLoaded = g_SdbLoaded;
	g_SdbLoaded++;
	if (oldSdbLoaded == 0) {
		CScriptStringDB_Load(&g_ScriptStringDB, "../.rundir/scripts/sdb.txt");
	}

	if (strlen(name) >= TOKEN_SIZE)
		return NULL;
	sprintf(filename, "%s.m", name);
	fp = FileManager_OpenByType(0x31, filename, "rb");
	if (fp == NULL)
		return NULL;

	if (fstat(fileno(fp), &st) != 0 || isRefused(name, &st.st_ctim, 0)) {
		fclose_ServerSide(fp);
		return NULL;
	}

	fseek_ServerSide(fp, 0, SEEK_END);
	fileSize = ftell_ServerSide(fp);
	fseek_ServerSide(fp, 0, SEEK_SET);

	if (fileSize == -1) {
		fclose_ServerSide(fp);
		return NULL;
	}

	bytecode = (char *)OperatorNew(fileSize + 1);
	fread_ServerSide(bytecode, 1, (int)fileSize, fp);
	bytecode[fileSize] = '\0';
	fclose_ServerSide(fp);

	script = NULL;
	if (!isWholeScript(bytecode, fileSize)) {
		refuseScript(name, &st.st_ctim, 0, "is damaged, or newer than scripts/sdb.txt");
	} else {
		g_oddToken = NULL;
		g_parentFault[0] = '\0';
		dropped = dropBlockEnds(bytecode);
		script = ParseScriptOuter(bytecode, name);
		if (dropped != NULL && (g_oddToken == NULL || dropped < g_oddToken))
			g_oddToken = dropped;
		if (g_oddToken != NULL && !isRefused(name, &st.st_ctim, 1))
			logScript(name, "misc", placeOf(bytecode, g_oddToken, "does something else than it says"));
		if (script == NULL && g_parentFault[0] != '\0')
			refuseScript(name, &st.st_ctim, 1, g_parentFault);
		else if (script == NULL)
			refuseScript(name, &st.st_ctim, 0, placeOf(bytecode, g_lastToken, *g_lastToken == '\0' ? "ends too early" : "does not compile"));
	}

	OperatorDelete(bytecode);

	if (script != NULL) {
		CScriptManager_AddScript(mgr, script);
		return script;
	}

	return NULL;
}

/*
 * 0x00426344 - CScriptManager::CreateInstance
 *
 * Allocates a fresh ScriptAttachNode from the script-node pool and
 * binds it to scriptClass. Returns the new instance.
 */
ScriptAttachNode *
CScriptManager_CreateInstance(CScriptManager *mgr, CScript *scriptClass)
{
	USED(mgr);
	return ScriptNodePool_AllocAndConstruct(scriptClass);
}

/*
 * 0x0042635D - CScriptManager::InternString
 *
 * Returns a stable pointer to a copy of s, deduplicating against
 * a 256-bucket hash table indexed by the string's first character.
 * A miss bump allocates the node out of the arena and links it at the
 * head of its bucket under the arena page's critical section, which is
 * a no-op in the binary. Nothing ever frees a node.
 *
 * The binary asks for strlen + 5 bytes - four for the next pointer plus
 * the NUL. Here the pointer takes its native width.
 *
 * FIXED: a letter above 127 is a negative number for the binary, and its
 * bucket lies in front of the table.
 */
const char *
CScriptManager_InternString(CScriptManager *mgr, const char *s)
{
	struct InternNode {
		struct InternNode *next;
		char str[4];
	} *node;
	void *page;
	int bucket;
	size_t slen;

	bucket = (uint8_t)s[0];
	node = (struct InternNode *)mgr->internBuckets[bucket];

	// Walk linked list searching for match
	while (node != NULL) {
		if (strcmp(node->str, s) == 0)
			return node->str;
		node = node->next;
	}

	// Not found - bump allocate the node: next ptr + strlen + 1 (NUL)
	slen = strlen(s);
	page = ArenaAllocator_Alloc((uint32_t)(sizeof(void *) + slen + 1), (void **)&node);

	CCriticalSection_Lock((uint32_t *)page);
	node->next = (struct InternNode *)mgr->internBuckets[bucket];
	strcpy(node->str, s);
	mgr->internBuckets[bucket] = node;
	CCriticalSection_Unlock((uint32_t *)page);

	return node->str;
}

/*
 * 0x00426E20 - CScriptCompiler::CScriptCompiler (CScriptCompiler constructor)
 *
 * Pushes the compiler onto the global compiler stack with empty
 * script and bytecode references.
 */
CScriptCompiler *
CScriptCompiler_Constructor(CScriptCompiler *compiler)
{
	compiler->next = g_ScriptCompiler;
	compiler->prev = NULL;
	if (compiler->next != NULL)
		compiler->next->prev = compiler;
	g_ScriptCompiler = compiler;
	compiler->script = NULL;
	compiler->flags = 1;
	compiler->bytecode = NULL;

	return compiler;
}

/*
 * 0x00426E7D - CScriptCompiler::~CScriptCompiler (CScriptCompiler destructor)
 *
 * Unlinks the compiler from the global compiler stack.
 */
void
CScriptCompiler_Destructor(CScriptCompiler *compiler)
{
	if (compiler->next != NULL)
		compiler->next->prev = compiler->prev;
	if (compiler->prev != NULL)
		compiler->prev->next = compiler->next;
	else
		g_ScriptCompiler = compiler->next;
}

/*
 * 0x00426EC1 - ParseScriptOuter (CScriptManager::ParseScript wrapper)
 *
 * Forwards to ParseScriptInner.
 */
CScript *
ParseScriptOuter(const char *bytecode, const char *name)
{
	return ParseScriptInner(bytecode, name);
}

/*
 * 0x00426ED6 - ParseScriptInner (CScriptManager::ParseScriptInner)
 *
 * Compiles a script's bytecode into a freshly allocated CScript by
 * dispatching each top-level declaration (function, trigger,
 * member, inherits, forward) until the tokenizer drains. Pushes a
 * CScriptCompiler onto the global compiler stack for the duration.
 *
 * FIXED: returns NULL for a script with a declaration that does not compile, or
 * with a longer text between two of them than tokenBuf holds. The binary
 * compiles that declaration for ever, and takes memory each time. It writes the
 * text past the end of tokenBuf, and a name of more than 63 letters past the
 * end of the compiler's.
 */
CScript *
ParseScriptInner(const char *bytecode, const char *name)
{
	CScriptCompiler *compiler;
	CScript *script;
	char tokenBuf[384];
	int hasOwn = 0; // functions, triggers or members

	compiler = (CScriptCompiler *)OperatorNew(sizeof(CScriptCompiler));
	if (compiler != NULL)
		CScriptCompiler_Constructor(compiler);

	g_ScriptCompiler->flags = 1;
	g_ScriptCompiler->bytecode = (char *)bytecode;
	sprintf(g_ScriptCompiler->name, "%.63s", name);

	script = (CScript *)OperatorNew(sizeof(CScript));
	if (script != NULL)
		CScript_Constructor(script, name);

	g_ScriptCompiler->script = script;
	g_ScriptParserState = 0;
	CScript_AddVar(script, "this", WTYPE_OBJ);

	for (;;) {
		bytecode = readToken(bytecode, tokenBuf, sizeof(tokenBuf));

		if (CompareTokenType(tokenBuf, TK_FUNCTION)) {
			bytecode = ParseFunction(bytecode);
			hasOwn = 1;
		} else if (CompareTokenType(tokenBuf, TK_TRIGGER)) {
			bytecode = ParseTrigger(bytecode);
			hasOwn = 1;
		} else if (CompareTokenType(tokenBuf, TK_MEMBER)) {
			bytecode = ParseMember(bytecode, 0);
			hasOwn = 1;
		} else if (CompareTokenType(tokenBuf, TK_INHERITS)) {
			if (hasOwn)
				markOdd(); // What stands in front of it is lost.
			bytecode = ParseInherits(bytecode);
		} else if (CompareTokenType(tokenBuf, TK_FORWARD)) {
			bytecode = ParseForward(bytecode);
		} else if (*g_lastToken == '\0') {
			script = g_ScriptCompiler->script;
			if (g_ScriptCompiler != NULL)
				CScriptCompiler_ScalarDelete(g_ScriptCompiler, 1);
			return script;
		} else if (!CompareTokenType(tokenBuf, SM_SEMI)) {
			markOdd(); // It belongs to no declaration.
		}

		if (bytecode == NULL) {
			CScriptCompiler_ScalarDelete(g_ScriptCompiler, 1);
			CScript_ScalarDelete(script, 1);
			return NULL;
		}
	}
}

/*
 * Custom - isNext
 *
 * Tells whether the token at stream is one of the count types.
 */
static int
isNext(const char *stream, const int *types, size_t count)
{
	size_t i;

	if (*stream == '\0')
		return 0;
	for (i = 0; i < count; i++) {
		if (ScriptTokenizer_MatchToken(stream, types[i]))
			return 1;
	}
	return 0;
}

/*
 * Custom - skipSemi
 *
 * Returns what follows the token that has to be a semicolon.
 */
static const char *
skipSemi(const char *stream)
{
	const int semi = SM_SEMI;

	if (stream == NULL)
		return NULL;
	if (!isNext(stream, &semi, 1))
		markOdd();
	return *stream == '\0' ? stream : skipToken(stream);
}

/*
 * Custom - readDeclared
 *
 * Reads a type and a name, and returns what follows them. A name without a type
 * is a number, and the last one of several. The name is empty where there is
 * none.
 */
static const char *
readDeclared(const char *stream, int *typeId, char *name)
{
	static const int ends[] = { SM_LPAREN, SM_RPAREN, SM_COMMA, SM_SEMI, SM_LBRACE, SM_RBRACE, OP_ASSIGN };
	char tokenBuf[TOKEN_SIZE];
	const char *next;
	int type, isName;

	*typeId = WTYPE_COUNT;
	name[0] = '\0';
	while (stream != NULL && *stream != '\0' && !isNext(stream, ends, sizeof(ends) / sizeof(ends[0]))) {
		isName = ScriptTokenizer_MatchToken(stream, T_ID);
		next = ScriptTokenizer_ReadToken(stream, tokenBuf);
		type = GetTypeId(tokenBuf);
		if (type != WTYPE_COUNT) {
			if (*typeId != WTYPE_COUNT || name[0] != '\0')
				markOdd();
			*typeId = type;
			name[0] = '\0';
		} else if (isName) {
			strcpy(name, tokenBuf);
			if (*typeId != WTYPE_COUNT)
				return next;
		} else {
			markOdd();
		}
		stream = next;
	}
	if (*typeId == WTYPE_COUNT) {
		markOdd();
		*typeId = WTYPE_INT;
	}
	return stream;
}

/*
 * Custom - readName
 *
 * Reads the name of a variable and returns what follows it. The number is the
 * name of one that has none.
 */
static const char *
readName(const char *stream, int number, char *name)
{
	const int id = T_ID;
	int isName = stream != NULL && isNext(stream, &id, 1);

	stream = ScriptTokenizer_ReadToken(stream, name);
	if (!isName) {
		markOdd();
		sprintf(name, "%d", number);
	}
	return stream;
}

/*
 * Custom - readParam
 *
 * Reads the parameter with this number and what stands behind it, up to the
 * next one or the end of the list. The number is the name of one that has none.
 * A void without a name stands for no parameter.
 */
static const char *
readParam(const char *stream, int number, int *typeId, char *name)
{
	static const int ends[] = { SM_COMMA, SM_RPAREN, SM_LBRACE, SM_SEMI, TK_INT, TK_STRING, TK_USTRING, TK_LOC, TK_OBJ, TK_LIST, TK_VOID };
	char tokenBuf[TOKEN_SIZE];

	stream = readDeclared(stream, typeId, name);
	while (stream != NULL && !isNext(stream, ends, sizeof(ends) / sizeof(ends[0]))) {
		stream = ScriptTokenizer_ReadToken(stream, tokenBuf);
		markOdd();
	}
	if (stream == NULL)
		return NULL;
	if (name[0] == '\0') {
		sprintf(name, "%d", number);
	} else if (*typeId == WTYPE_VOID) {
		markOdd();
		*typeId = WTYPE_INT;
	}
	if (isNext(stream, ends, 1))
		return stream + 2;
	if (!isNext(stream, ends + 1, 1))
		markOdd();
	return stream;
}

/*
 * Custom - openParams
 *
 * Returns what follows the parenthesis in front of the parameters. Another
 * token may stand in front or in place of it. It is missing where a type, a
 * brace or the other parenthesis stands.
 */
static const char *
openParams(const char *stream)
{
	static const int firsts[] = { SM_LBRACE, SM_RPAREN, TK_INT, TK_STRING, TK_USTRING, TK_LOC, TK_OBJ, TK_LIST, TK_VOID };
	const int lparen = SM_LPAREN;

	if (stream == NULL)
		return NULL;
	if (!isNext(stream, &lparen, 1)) {
		markOdd();
		if (*stream != '\0' && !isNext(stream, firsts, sizeof(firsts) / sizeof(firsts[0])))
			stream = skipToken(stream);
	}
	return isNext(stream, &lparen, 1) ? stream + 2 : stream;
}

/*
 * Custom - isEndOfParams
 *
 * Tells whether the list of parameters ends at stream, and moves it behind the
 * parenthesis. Where that is missing the list ends with the declaration.
 */
static int
isEndOfParams(const char **stream)
{
	static const int ends[] = { SM_RPAREN, SM_LBRACE, SM_SEMI };

	if (!isNext(*stream, ends, sizeof(ends) / sizeof(ends[0])))
		return 0;
	if (isNext(*stream, ends, 1))
		*stream += 2;
	return 1;
}

/*
 * Custom - returnOf
 *
 * Returns the handler of a return with a value of this type. There is none for
 * a list and a Unicode string, and the script ends there.
 */
static const BuiltinHandlerEntry *
returnOf(int typeId)
{
	const char sig[] = { 'v', g_WombatTypeCodes[typeId], '\0' };
	const BuiltinHandlerEntry *handler = LookupHandler("TK_RETURN", sig);

	if (handler != NULL)
		return handler;
	markOdd();
	return &g_endOfScript;
}

// Custom: how many braces that open a block are still to come, where the parser
// took another token for them
static int g_lateBraces;

/*
 * Custom - readBrace
 *
 * Returns what follows the token that has to open a block.
 */
static const char *
readBrace(const char *stream)
{
	char tokenBuf[TOKEN_SIZE];

	stream = ScriptTokenizer_ReadToken(stream, tokenBuf);
	if (!CompareTokenType(tokenBuf, SM_LBRACE)) {
		g_lateBraces++;
		if (!CompareTokenType(tokenBuf, SM_RPAREN))
			markOdd();
	}
	return stream;
}

/*
 * Custom - isEmptyReturn
 *
 * Tells whether node is a return that lacks its value.
 */
static int
isEmptyReturn(const ResultNode *node)
{
	const BuiltinHandlerEntry *handler = (const BuiltinHandlerEntry *)node->value;

	return node->type == 0 && node->extra == 0 && strcmp(handler->name, "TK_RETURN") == 0 && handler->typeSig[1] != '\0';
}

/*
 * Custom - lastLocal
 *
 * Returns the last of the locals, which begin behind the first params variables
 * of scope, or a variable that nobody sets when that has another type.
 */
static const CNamedScopeEntry *
lastLocal(CFuncScope *scope, int typeId, int params)
{
	const CNamedScopeEntry *vars = scope->namedScope.entries;
	int count = scope->namedScope.count;

	if (count > params && isAlike(vars[count - 1].typeId, typeId))
		return &vars[count - 1];
	AddVarToScope(scope, typeId, "");
	vars = scope->namedScope.entries;
	return &vars[count];
}

/*
 * Custom - endFunction
 *
 * Ends a function whose last statement is no return with one, and makes one of
 * each break outside a loop. A return that lacks its value gives the last
 * local, as the binary does by chance.
 */
static void
endFunction(CFuncScope *scope, int typeId, int params)
{
	const BuiltinHandlerEntry *handler = returnOf(typeId);
	ResultNode **body = (ResultNode **)&scope->bodyStream;
	ResultNode *node;

	for (node = *body; node != NULL && node->next != NULL; node = node->next)
		;
	if (node == NULL || node->type != 0 || node->value != (uintptr_t)handler)
		StoreHandlerResult(body, handler, NULL);
	for (node = *body; node != NULL; node = node->next) {
		if (node->type == 0 && ((const BuiltinHandlerEntry *)node->value)->handler == (uintptr_t)Handler_FOR_BODY && ((const ResultNode *)node->extra)->value == 0) {
			node->value = (uintptr_t)handler;
			node->extra = 0;
		}
		if (isEmptyReturn(node))
			StoreTriggerVarResult((ResultNode **)&node->extra, (uintptr_t)lastLocal(scope, typeId, params));
	}
}

/*
 * 0x0042715B - ParseFunction
 *
 * Parses a function declaration: return type, name, parameter list,
 * then registers each parameter in a fresh CFuncScope and parses
 * the body. Returns the cursor past the function. The compiler also
 * computes (and discards) a needNewScope flag that the binary
 * never reads.
 *
 * FIXED: a function without a type returns a number, as the one in
 * radiusdamage.m. The binary reads past the end of its type table for it, and
 * crashes. A function also returns at its end. The binary calls one that has
 * neither a return nor a variable again and again for ever. For one that has
 * variables it takes the last one for the value, and so does ours.
 */
static const char *
ParseFunction(const char *stream)
{
	char nameBuf[128];
	char sigBuf[128];
	char paramNamesBuf[NAMES_SIZE];
	char paramName[128];
	CFunction *func;
	CFuncScope *scope;
	CFunction *parentFunc;
	const char *namePtr;
	const char *sigPtr;
	int paramLen;
	int typeId;
	int paramTypeId;
	int needNewScope;

	stream = readDeclared(stream, &typeId, nameBuf);
	sigBuf[0] = g_WombatTypeCodes[typeId];
	stream = ParseFunctionParams(stream, sigBuf, paramNamesBuf);
	if (stream == NULL)
		return NULL;
	g_lateBraces = 0;
	stream = readBrace(stream);
	if (stream == NULL)
		return NULL;

	func = CScript_AddFunction(g_ScriptCompiler->script, nameBuf, sigBuf);
	if (func == NULL)
		return NULL;

	// Dead computation - needNewScope is set but never read
	if (func->scope != NULL) {
		needNewScope = 0;
		if (g_ScriptCompiler->script->parent == NULL) {
			needNewScope = 1;
		} else {
			parentFunc = CScript_FindFunction(g_ScriptCompiler->script->parent, nameBuf);
			if (parentFunc == NULL) {
				needNewScope = 1;
			} else if (parentFunc->scope != func->scope) {
				needNewScope = 1;
			}
		}
		USED(needNewScope);
	}

	scope = (CFuncScope *)OperatorNew(sizeof(CFuncScope));
	if (scope != NULL)
		CFuncScope_Constructor(scope);

	func->scope = scope;

	namePtr = paramNamesBuf;
	sigPtr = (const char *)func->sig + 1;
	while (*sigPtr != '\0') {
		paramTypeId = SigCharToTypeId(*sigPtr);
		paramLen = 0;
		while (*namePtr != '\0' && *namePtr != '|') {
			paramName[paramLen++] = *namePtr++;
		}
		if (*namePtr == '|')
			namePtr++;
		paramName[paramLen] = '\0';
		AddVarToScope(func->scope, paramTypeId, paramName);
		sigPtr++;
	}

	stream = ParseStatementBlock(stream, func->scope, GetFuncRetType(func));
	if (stream != NULL)
		endFunction(func->scope, GetFuncRetType(func), strlen(func->sig) - 1);
	return stream;
}

/*
 * 0x00427436 - ParseTrigger
 *
 * Parses a trigger declaration: an optional numeric filter, the
 * event name, an optional parenthesised filter string, then the
 * body. Registers per-event parameter variables (driven by
 * g_TriggerParamTable, which mirrors the binary's switch payloads)
 * in a fresh CFuncScope and parses the statement block.
 *
 * FIXED: compiles the trigger of an event that does not exist, and drops it.
 * The binary stores it past the end of the table of the script. Of several
 * values in a filter the first counts, where the binary loses a part of the
 * body. A return without a value ends the script, where the binary crashes.
 */
static const char *
ParseTrigger(const char *stream)
{
	char nameBuf[128];
	char tokenBuf[128];
	char filterStr[128];
	int filter;
	int eventIndex;
	int flags;
	CTrigger *trig;
	CFuncScope *scope;
	ResultNode *node;
	int i;
	int val;
	size_t len;

	stream = ScriptTokenizer_ReadToken(stream, nameBuf);

	if (CompareTokenType(nameBuf, T_BYTE) || CompareTokenType(nameBuf, T_WORD) || CompareTokenType(nameBuf, T_DWORD)) {
		filter = GetInlineInt(nameBuf);
		stream = ScriptTokenizer_ReadToken(stream, nameBuf);
	} else {
		filter = 0x3E8;
	}

	flags = 0;
	for (i = 0; i < TRIGGER_EVENT_COUNT; i++) {
		if (strcmp(nameBuf, g_TriggerEventNames[i]) == 0)
			break;
	}
	eventIndex = i;

	stream = ScriptTokenizer_ReadToken(stream, tokenBuf);

	if (CompareTokenType(tokenBuf, SM_LPAREN)) {
		stream = ScriptTokenizer_ReadToken(stream, filterStr);

		if (CompareTokenType(filterStr, T_BYTE) || CompareTokenType(filterStr, T_WORD) || CompareTokenType(filterStr, T_DWORD)) {
			val = GetInlineInt(filterStr);
			sprintf(filterStr, "%d", val);
		}

		if (CompareTokenType(filterStr, SM_RPAREN)) {
			filterStr[0] = '\0';
		} else {
			stream = ScriptTokenizer_ReadToken(stream, tokenBuf);
			while (stream != NULL && !CompareTokenType(tokenBuf, SM_RPAREN) && !CompareTokenType(tokenBuf, SM_LBRACE)) {
				markOdd(); // Only the first value of a filter counts.
				stream = ScriptTokenizer_ReadToken(stream, tokenBuf);
			}
		}
		if (!CompareTokenType(tokenBuf, SM_LBRACE))
			stream = ScriptTokenizer_ReadToken(stream, tokenBuf);
	} else {
		filterStr[0] = '\0';
	}
	g_lateBraces = 0;
	if (!CompareTokenType(tokenBuf, SM_LBRACE)) {
		g_lateBraces++;
		if (!CompareTokenType(tokenBuf, SM_RPAREN))
			markOdd();
	}

	if (eventIndex == TRIGGER_EVENT_COUNT) {
		// Nothing calls a trigger for an event that does not exist.
		markOdd();
		scope = (CFuncScope *)OperatorNew(sizeof(CFuncScope));
		CFuncScope_Constructor(scope);
		stream = ParseStatementBlock(stream, scope, 0);
		CFuncScope_Destructor(scope);
		OperatorDelete(scope);
		return stream;
	}

	if (filterStr[0] != '\0' && filterStr[0] == '"') {
		len = strlen(filterStr);
		filterStr[len - 1] = '\0';
		trig = CScript_AddTrigger(g_ScriptCompiler->script, filter, flags, eventIndex, filterStr + 1);
	} else {
		trig = CScript_AddTrigger(g_ScriptCompiler->script, filter, flags, eventIndex, filterStr);
	}

	if (trig == NULL)
		return NULL;

	scope = (CFuncScope *)OperatorNew(sizeof(CFuncScope));
	if (scope != NULL)
		CFuncScope_Constructor(scope);

	trig->scope = scope;

	// Binary: 71-case switch dispatching to AddVarToScope sequences.
	// Replaced by g_TriggerParamTable lookup which holds the same
	// (name, typeId) sequences encoded as data.
	if (eventIndex < TRIGGER_EVENT_COUNT) {
		for (i = 0; i < g_TriggerParamTable[eventIndex].count; i++) {
			AddVarToScope(trig->scope, g_TriggerParamTable[eventIndex].params[i].typeId, g_TriggerParamTable[eventIndex].params[i].name);
		}
	}

	stream = ParseStatementBlock(stream, trig->scope, 0);
	for (node = (ResultNode *)trig->scope->bodyStream; node != NULL; node = node->next) {
		if (isEmptyReturn(node))
			node->value = (uintptr_t)&g_endOfScript;
	}

	return stream;
}

/*
 * 0x00427EEF - ParseMember
 *
 * Parses a member declaration of the form "type name;". When
 * isForwardDecl is zero, registers the variable on the current
 * compile script; otherwise just consumes the tokens.
 *
 * FIXED: a member without a type is a number, where the binary reads past the
 * end of its table of sizes.
 */
static const char *
ParseMember(const char *stream, int isForwardDecl)
{
	char nameBuf[128];
	int typeId;

	stream = skipSemi(readDeclared(stream, &typeId, nameBuf));

	if (nameBuf[0] == '\0')
		markOdd();
	else if (isForwardDecl == 0)
		CScript_AddVar(g_ScriptCompiler->script, nameBuf, typeId);

	return stream;
}

/*
 * Custom - loadParent
 *
 * Returns the script name, which the one that compiles inherits, or NULL with
 * the reason in g_parentFault. A script cannot inherit one that waits for it.
 */
static CScript *
loadParent(const char *name)
{
	const char *lastToken = g_lastToken, *oddToken = g_oddToken;
	const char *fault = "in a circle";
	const CScriptCompiler *heir;
	CScript *parent = NULL;

	for (heir = g_ScriptCompiler; heir != NULL && strcmp(heir->script->name, name) != 0; heir = heir->next)
		;
	if (heir == NULL) {
		fault = "which is missing or damaged";
		parent = CScriptManager_FindOrLoad(&g_ScriptManager, name);
	}
	g_lastToken = lastToken;
	g_oddToken = oddToken;
	if (parent == NULL)
		snprintf(g_parentFault, sizeof(g_parentFault), "inherits scripts/%s.m, %s", name, fault);
	return parent;
}

/*
 * 0x00427FB9 - ParseInherits
 *
 * Parses an "inherits ParentName;" clause: loads the parent script,
 * copies its function list, named scope, and 71 trigger-handler
 * slots into the current script, and stores it as the parent.
 *
 * FIXED: the original dereferences the parent pointer
 * without checking whether CScriptManager_FindOrLoad returned NULL,
 * crashing in CFuncList_Copy when the parent script is missing or
 * fails to parse. Returns NULL when that happens, since the script would lose
 * what the parent has, and for a script that inherits itself.
 */
static const char *
ParseInherits(const char *stream)
{
	const int id = T_ID;
	char parentName[128];
	CScript *parent;
	CScript *current;
	int i;

	if (!isNext(stream, &id, 1))
		return NULL;
	stream = skipSemi(ScriptTokenizer_ReadToken(stream, parentName));
	parent = loadParent(parentName);
	if (parent == NULL)
		return NULL;

	current = g_ScriptCompiler->script;

	CFuncList_Copy(&current->funcList, &parent->funcList);
	CNamedScope_Copy(&current->namedScope, &parent->namedScope);

	for (i = 0; i < BINARY_TRIGGER_COUNT; i++)
		current->trigHandlers[i] = parent->trigHandlers[i];

	current->parent = parent;

	return stream;
}

/*
 * 0x0042809E - ParseForward
 *
 * Parses a forward declaration "type name(params);" and registers
 * the function prototype on the current compile script.
 *
 * FIXED: a function without a type returns a number, where the binary reads
 * past the end of its type table. Returns NULL for more parameters than sigBuf
 * holds.
 */
static const char *
ParseForward(const char *stream)
{
	char nameBuf[128];
	char sigBuf[TOKEN_SIZE];
	int typeId;

	stream = readDeclared(stream, &typeId, nameBuf);
	sigBuf[0] = g_WombatTypeCodes[typeId];
	stream = ParseParamSignature(stream, sigBuf);
	if (stream == NULL)
		return NULL;
	CScript_AddFunction(g_ScriptCompiler->script, nameBuf, sigBuf);
	return skipSemi(stream);
}

/*
 * 0x00428149 - ParseFunctionParams
 *
 * Like ParseParamSignature, but also captures parameter names into
 * a pipe-delimited string. Used by ParseFunction to build both the
 * type signature and the parameter name list.
 *
 * For "function int foo(int x, string y)":
 *   sigBuf   = "iis"  (return 'i', param 'i', param 's')
 *   namesBuf = "x|y|"
 *
 * FIXED: a parameter without a type is a number, where the binary leaves its
 * place in sigBuf as it is. Returns NULL for names that paramNamesBuf cannot
 * hold, where the binary writes past its end.
 */
const char *
ParseFunctionParams(const char *stream, char *sigBuf, char *paramNamesBuf)
{
	char paramNameBuf[128];
	int paramIndex = 0;
	int typeId;

	// Initialize names buffer to empty
	*paramNamesBuf = '\0';

	stream = openParams(stream);
	if (stream == NULL)
		return NULL;

	while (!isEndOfParams(&stream)) {
		stream = readParam(stream, paramIndex, &typeId, paramNameBuf);
		if (stream == NULL)
			return NULL;
		if (typeId == WTYPE_VOID)
			continue;

		// Append name + "|" to paramNamesBuf
		if (strlen(paramNamesBuf) + strlen(paramNameBuf) + 2 > NAMES_SIZE)
			return NULL;
		strcat(paramNamesBuf, paramNameBuf);
		strcat(paramNamesBuf, "|");
		sigBuf[++paramIndex] = g_WombatTypeCodes[typeId];
	}
	sigBuf[paramIndex + 1] = '\0';
	return stream;
}

/*
 * 0x0042829B - ParseParamSignature
 *
 * Reads parameter types from bytecode stream and builds a type
 * signature string. The sigBuf[0] is already set to the return type
 * char; this function appends parameter type chars starting at sigBuf[1].
 *
 * Bytecode layout: SM_LPAREN type1 name1 SM_COMMA type2 name2 SM_RPAREN
 * Variable names are read and discarded. Type keywords are converted
 * to sig chars via GetTypeId + g_WombatTypeCodes.
 *
 * Returns updated stream pointer, or NULL on error.
 *
 * FIXED: a parameter without a type is a number, where the binary reads past
 * the end of its type table. Returns NULL for more parameters than the
 * TOKEN_SIZE bytes of sigBuf hold, where the binary writes past their end.
 */
const char *
ParseParamSignature(const char *stream, char *sigBuf)
{
	char paramBuf[128];
	int paramIndex = 0;
	int typeId;

	stream = openParams(stream);
	if (stream == NULL)
		return NULL;

	while (!isEndOfParams(&stream)) {
		stream = readParam(stream, paramIndex, &typeId, paramBuf);
		if (stream == NULL || paramIndex + 2 == TOKEN_SIZE)
			return NULL;
		if (typeId != WTYPE_VOID)
			sigBuf[++paramIndex] = g_WombatTypeCodes[typeId];
	}
	sigBuf[paramIndex + 1] = '\0';
	return stream;
}

/*
 * 0x004283E4 - ScriptTokenizer_ReadToken
 *
 * Reads the next token from the bytecode stream, decodes it into a
 * human-readable form in outBuf, and returns the cursor past the
 * consumed token.
 *
 * Token decoding:
 *   - NULL stream pointer or NULL byte at stream: EOF, zero-fills outBuf
 *     (8 bytes) and returns NULL.
 *   - T_STR (0x3A): string literal from sdb - writes a leading '"'
 *     and concatenates one or more sdb entries, dropping each
 *     entry's leading '"' so only the final closing '"' remains.
 *   - T_ID (0x41): identifier from sdb - copies the named entry.
 *   - T_BYTE / T_WORD / T_DWORD: copy 3 / 4 / 6 bytes of inline data.
 *   - Default: 16-bit word copy of two raw bytes.
 *
 * The binary's dead "copy bytes until null or space" loop is
 * unreachable and omitted.
 *
 * FIXED: at EOF the binary returns stream, and what waits there for the end
 * of an expression waits for ever. It also writes a text that is longer than
 * outBuf past its end. Ours takes one of up to TOKEN_SIZE bytes, and
 * EvaluateExpression longer ones. Zeros follow what is copied inline, where
 * the binary leaves the end of an older token. Behind a text at the end of the
 * script the binary reads on for another one.
 */
const char *
ScriptTokenizer_ReadToken(const char *stream, char *outBuf)
{
	return readToken(stream, outBuf, TOKEN_SIZE);
}

/*
 * Custom - readToken
 *
 * The body of ScriptTokenizer_ReadToken, for a buffer of size bytes. It treats
 * a text or a name that is longer as the end of the stream.
 */
static const char *
readToken(const char *stream, char *outBuf, size_t size)
{
	uint16_t sdbIndex;
	const char *str;
	char *writePos;
	int len;

	memset(outBuf, 0, 8);
	if (stream == NULL)
		return NULL;
	g_lastToken = stream;
	if (*stream == '\0')
		return NULL;

	// T_STR (0x3A): string literal reference - chainable
	// Writes '"' at outBuf[0], advances writePos to outBuf+1. For
	// each T_STR token, reads sdb index, calls CScriptStringDB_Get,
	// does strcpy(writePos, str + 1) to skip the leading '"' from the
	// SDB entry. The trailing '"' from the last SDB entry serves as
	// the closing quote. For chained T_STR tokens, backs up 1 to
	// overwrite the trailing '"' before appending the next entry.
	if (ScriptTokenizer_MatchToken(stream, T_STR)) {
		outBuf[0] = '"';
		writePos = outBuf + 1;
		for (;;) {
			stream += 2; /* skip token */
			memcpy(&sdbIndex, stream, 2);
			stream += 2; /* skip sdb index */
			str = CScriptStringDB_Get(&g_ScriptStringDB, sdbIndex);
			if ((writePos - outBuf) + strlen(str) > size) {
				memset(outBuf, 0, 8);
				return NULL;
			}
			strcpy(writePos, str + 1);
			if (*stream == '\0' || !ScriptTokenizer_MatchToken(stream, T_STR))
				break;
			len = strlen(writePos);
			writePos = writePos + len - 1;
		}
		return stream;
	}

	// T_ID (0x41): identifier reference
	if (ScriptTokenizer_MatchToken(stream, T_ID)) {
		stream += 2; /* skip token */
		memcpy(&sdbIndex, stream, 2);
		stream += 2; /* skip sdb index */
		str = CScriptStringDB_Get(&g_ScriptStringDB, sdbIndex);
		if (strlen(str) + 1 > size)
			return NULL;
		strcpy(outBuf, str);
		return stream;
	}

	// T_BYTE (0x3C): 3 bytes inline data
	if (ScriptTokenizer_MatchToken(stream, T_BYTE)) {
		memcpy(outBuf, stream, 3);
		return stream + 3;
	}

	// T_WORD (0x3D): 4 bytes inline data
	if (ScriptTokenizer_MatchToken(stream, T_WORD)) {
		memcpy(outBuf, stream, 4);
		return stream + 4;
	}

	// T_DWORD (0x3E): 6 bytes inline data
	if (ScriptTokenizer_MatchToken(stream, T_DWORD)) {
		memcpy(outBuf, stream, 6);
		return stream + 6;
	}

	// Default: 16-bit word copy of 2 raw bytes
	memcpy(outBuf, stream, 2);
	return stream + 2;
}

/*
 * 0x004285DD - CoerceToInt
 *
 * Coerces the current ResultNode to WTYPE_INT. Int literals (type 6)
 * always pass; handler/func/var nodes pass when their declared type
 * matches; other literals fail.
 *
 * FIXED: a value in parentheses goes by the type that it has without them. The
 * binary takes it for a number.
 */
static int
CoerceToInt(ResultNode **chainPtr)
{
	ResultNode *node;
	if (*chainPtr == NULL)
		return 1;
	node = *chainPtr;
	switch (node->type) {
	case 0:
		return CoerceCheckHandler(chainPtr, WTYPE_INT, "ili", "ios");
	case 1:
		return CoerceCheckFunc(chainPtr, WTYPE_INT);
	case 2:
	case 3:
	case 4:
	case 5:
		return CoerceCheckVarRef(chainPtr, WTYPE_INT);
	case 6: /* int literal - always succeeds */
		*chainPtr = (*chainPtr)->next;
		return 0;
	default:
		return 1;
	}
}

/*
 * 0x00428741 - CoerceVarRefToInt
 *
 * Coercion for var-ref nodes only: rewrites node type 2 to 3 and 4 to
 * 5, then accepts the node when its declared variable is WTYPE_INT.
 * Every other node type is rejected outright, where CoerceToInt would
 * have consulted the handler and function tables.
 */
static __attribute__((unused)) int
CoerceVarRefToInt(ResultNode **chainPtr)
{
	ResultNode *node;
	CNamedScopeEntry *var;

	if (*chainPtr == NULL)
		return 1;

	node = *chainPtr;
	switch (node->type) {
	case 2:
	case 4:
		node->type = (node->type == 2) ? 3 : 5;
		break;
	case 3:
	case 5:
		break;
	default:
		return 1;
	}

	var = (CNamedScopeEntry *)(uintptr_t)node->value;
	if (var->typeId != WTYPE_INT)
		return 1;

	*chainPtr = node->next;
	return 0;
}

/*
 * 0x004287CA - CoerceVarRefToUString
 *
 * As CoerceVarRefToInt but accepts WTYPE_USTRING instead.
 */
static __attribute__((unused)) int
CoerceVarRefToUString(ResultNode **chainPtr)
{
	ResultNode *node;
	CNamedScopeEntry *var;

	if (*chainPtr == NULL)
		return 1;

	node = *chainPtr;
	switch (node->type) {
	case 2:
	case 4:
		node->type = (node->type == 2) ? 3 : 5;
		break;
	case 3:
	case 5:
		break;
	default:
		return 1;
	}

	var = (CNamedScopeEntry *)(uintptr_t)node->value;
	if (var->typeId != WTYPE_USTRING)
		return 1;

	*chainPtr = node->next;
	return 0;
}

/*
 * 0x004289EE - CoerceToStr
 *
 * Coerces the current ResultNode to WTYPE_STRING. String literals
 * (type 7) always pass; handler/func/var nodes pass when their
 * declared type matches; int literals and other types fail.
 *
 * FIXED: a value in parentheses goes by the type that it has without them. The
 * binary takes it for a number.
 */
static int
CoerceToStr(ResultNode **chainPtr)
{
	ResultNode *node;
	if (*chainPtr == NULL)
		return 1;
	node = *chainPtr;
	switch (node->type) {
	case 0:
		return CoerceCheckHandler(chainPtr, WTYPE_STRING, "sli", "sos");
	case 1:
		return CoerceCheckFunc(chainPtr, WTYPE_STRING);
	case 2:
	case 3:
	case 4:
	case 5:
		return CoerceCheckVarRef(chainPtr, WTYPE_STRING);
	case 7: /* string literal - always succeeds */
		*chainPtr = (*chainPtr)->next;
		return 0;
	default:
		return 1;
	}
}

/*
 * 0x00428B57 - CoerceToUStr
 *
 * Coerces the current ResultNode to WTYPE_USTRING. Type-8 unicode
 * literals always pass; handler/func/var nodes pass when their
 * declared type matches; literal types and unknown types fail.
 *
 * FIXED: a value in parentheses goes by the type that it has without them. The
 * binary takes it for a number.
 */
static int
CoerceToUStr(ResultNode **chainPtr)
{
	ResultNode *node;
	if (*chainPtr == NULL)
		return 1;
	node = *chainPtr;
	switch (node->type) {
	case 0:
		return CoerceCheckHandler(chainPtr, WTYPE_USTRING, "qli", "qos");
	case 1:
		return CoerceCheckFunc(chainPtr, WTYPE_USTRING);
	case 2:
	case 3:
	case 4:
	case 5:
		return CoerceCheckVarRef(chainPtr, WTYPE_USTRING);
	case 8: /* ustr member - always succeeds */
		*chainPtr = (*chainPtr)->next;
		return 0;
	default:
		return 1;
	}
}

/*
 * 0x00428CC4 - CoerceToLoc
 *
 * Coerces the current ResultNode to WTYPE_LOC. Handler/func/var
 * nodes pass when their declared type is location; literal types
 * fail.
 *
 * FIXED: a value in parentheses goes by the type that it has without them. The
 * binary takes it for a number.
 */
static int
CoerceToLoc(ResultNode **chainPtr)
{
	ResultNode *node;
	if (*chainPtr == NULL)
		return 1;
	node = *chainPtr;
	switch (node->type) {
	case 0:
		return CoerceCheckHandler(chainPtr, WTYPE_LOC, "cli", "cos");
	case 1:
		return CoerceCheckFunc(chainPtr, WTYPE_LOC);
	case 2:
	case 3:
	case 4:
	case 5:
		return CoerceCheckVarRef(chainPtr, WTYPE_LOC);
	default:
		return 1;
	}
}

/*
 * 0x00428E11 - CoerceToObj
 *
 * Coerces the current ResultNode to WTYPE_OBJ. Handler/func/var
 * nodes pass when their declared type is object; literal types
 * fail.
 *
 * FIXED: a value in parentheses goes by the type that it has without them. The
 * binary takes it for a number.
 */
static int
CoerceToObj(ResultNode **chainPtr)
{
	ResultNode *node;
	if (*chainPtr == NULL)
		return 1;
	node = *chainPtr;
	switch (node->type) {
	case 0:
		return CoerceCheckHandler(chainPtr, WTYPE_OBJ, "oli", "oos");
	case 1:
		return CoerceCheckFunc(chainPtr, WTYPE_OBJ);
	case 2:
	case 3:
	case 4:
	case 5:
		return CoerceCheckVarRef(chainPtr, WTYPE_OBJ);
	default:
		return 1;
	}
}

/*
 * 0x00428F5E - CoerceToList
 *
 * Coerces the current ResultNode to WTYPE_LIST. Handler/func/var
 * nodes pass when their declared type is list; literal types fail.
 * Unknown handlers can be specialised to oprlist but not to
 * getObjVar (no list-typed getObjVar variant exists).
 *
 * FIXED: a value in parentheses goes by the type that it has without them. The
 * binary takes it for a number.
 */
static int
CoerceToList(ResultNode **chainPtr)
{
	ResultNode *node;
	if (*chainPtr == NULL)
		return 1;
	node = *chainPtr;
	switch (node->type) {
	case 0:
		return CoerceCheckHandler(chainPtr, WTYPE_LIST, "lli", NULL);
	case 1:
		return CoerceCheckFunc(chainPtr, WTYPE_LIST);
	case 2:
	case 3:
	case 4:
	case 5:
		return CoerceCheckVarRef(chainPtr, WTYPE_LIST);
	default:
		return 1;
	}
}

/*
 * 0x0042907B - CoerceToUnknown
 *
 * Accepts any concrete-type ResultNode (1-8). Handler results
 * (type 0) are accepted only when their return type is concrete
 * (not WTYPE_UNKNOWN). Out-of-range types fail.
 *
 * FIXED: a value in parentheses goes by the type that it has without them. The
 * binary takes it for a number, and so does this for a thing, whose number says
 * which one it is.
 */
static int
CoerceToUnknown(ResultNode **chainPtr)
{
	ResultNode *node;
	if (*chainPtr == NULL)
		return 1;
	node = *chainPtr;

	if (node->type == 0) {
		// Handler result: check that return type is concrete
		const BuiltinHandlerEntry *handler;
		handler = (const BuiltinHandlerEntry *)(uintptr_t)node->value;
		if (GetVarType(handler) == WTYPE_UNKNOWN)
			return 1;
		if (isInParens(node) && typeOf(node) == WTYPE_OBJ)
			markOdd();
		else
			openParens(node);
		*chainPtr = (*chainPtr)->next;
		return 0;
	}
	if (node->type > 0 && node->type <= 8) {
		*chainPtr = (*chainPtr)->next;
		return 0;
	}
	return 1;
}

/*
 * 0x004290EF - SigCharToTypeId
 *
 * Maps a script type signature character to its WTYPE_* index.
 * Returns WTYPE_COUNT (8) when the character is not recognised.
 */
int
SigCharToTypeId(char c)
{
	int i;

	for (i = 0; i < WTYPE_COUNT; i++) {
		if (g_WombatTypeCodes[i] == c)
			return i;
	}
	return WTYPE_COUNT;
}

/*
 * 0x0042912B - GetTypeId
 *
 * Returns the WTYPE_* index for the type keyword in tokenBuf, or
 * WTYPE_COUNT (8) when the token does not match any type.
 */
int
GetTypeId(const char *tokenBuf)
{
	int i;

	for (i = 0; i < WTYPE_COUNT; i++) {
		if (CompareTokenType(tokenBuf, g_TypeTokenIds[i]))
			return i;
	}
	return WTYPE_COUNT;
}

/*
 * 0x0042916F - TypeDispatch
 *
 * Routes a single signature character to the matching CoerceTo*
 * function. 'i'/'s'/'q'/'c'/'o'/'l'/'u' map to int/str/ustr/loc/
 * obj/list/unknown coercion (case-insensitive: uppercase marks
 * lvalue parameters but uses the same coercion). 'v' fails because
 * void cannot be coerced to; unrecognised sig chars pass through.
 */
static int
TypeDispatch(char sigChar, ResultNode **chainPtr)
{
	int c;

	c = tolower((unsigned char)sigChar);

	switch (c) {
	case 'i':
		return CoerceToInt(chainPtr);
	case 's':
		return CoerceToStr(chainPtr);
	case 'q':
		return CoerceToUStr(chainPtr);
	case 'c':
		return CoerceToLoc(chainPtr);
	case 'o':
		return CoerceToObj(chainPtr);
	case 'l':
		return CoerceToList(chainPtr);
	case 'u':
		return CoerceToUnknown(chainPtr);
	case 'v':
		return 1; /* can't coerce to void */
	default:
		return 0; /* unknown sig char, no-op */
	}
}

/*
 * 0x0042924B - StoreTypesFromSig_Inner
 *
 * Coerces each ResultNode in *chainPtr against the parameter
 * portion of sig (skipping the leading return type). Stops at NUL
 * or '|'. Returns 0 on success, 1 when a coercion fails or the
 * chain runs out before the signature does.
 */
static int
StoreTypesFromSig_Inner(const char *sig, ResultNode **chainPtr)
{
	sig += 1; /* skip return type char */

	while (*sig != '\0' && *sig != '|') {
		if (TypeDispatch(*sig, chainPtr) != 0)
			return 1; /* coercion failed or no more nodes */
		sig++;
	}
	return 0;
}

/*
 * 0x0042929A - StoreTypesFromSig
 *
 * Coerces the argument chain against funcEntry's signature. Used
 * for script-defined function calls to annotate argument nodes.
 *
 * FIXED: an argument of another type, such as a number for a string, becomes an
 * empty one. The binary passes it as it is, and crashes when the function uses
 * it. A string for a number is the number of its address, as in the binary.
 */
void
StoreTypesFromSig(CFunction *funcEntry, ResultNode *chain)
{
	if (fitValues(funcEntry->sig, &chain) > 0)
		markOdd(); // HandleFuncReturn drops what is too much.
}

/*
 * Custom - isNumber
 *
 * Tells whether the interpreter holds a value of this type as a number.
 */
static int
isNumber(int typeId)
{
	return typeId == WTYPE_INT || typeId == WTYPE_OBJ;
}

/*
 * Custom - isAlike
 *
 * Tells whether a value of the one type can stand for one of the other.
 */
static int
isAlike(int typeId, int other)
{
	return typeId == other || (isNumber(typeId) && isNumber(other));
}

/*
 * Custom - slotSize
 *
 * Returns the size of a value of this type on the stack of the interpreter.
 */
static int
slotSize(int typeId)
{
	return (g_WombatTypeSizes[typeId] + 3) & ~3;
}

/*
 * Custom - emptyValue
 *
 * Has node take its value and stand for an empty one of another type, or for
 * none with WTYPE_VOID.
 */
static void
emptyValue(ResultNode *node, int typeId)
{
	ResultNode *value = AllocResultNode();

	*value = *node;
	value->next = NULL;
	node->type = 0;
	node->value = (uintptr_t)&g_emptyValues[typeId];
	node->extra = (uintptr_t)value;
}

/*
 * Custom - fitValues
 *
 * Fits the values of chain to the types that sig has behind the first. A number
 * and an object stand for each other. Any other value in the place of one, or
 * of a location, is an odd one as long as it has the same size. Where the
 * interpreter would take it for a pointer, or take more or less than it, an
 * empty value of the right type stands in its place. The script ends behind the
 * values where the type of one shows only as it runs, and where a builtin would
 * write to one. A call without a value is none. Returns 1 when there are more
 * values than types, and -1 when there are fewer.
 */
static int
fitValues(const char *sig, ResultNode **chain)
{
	ResultNode *node, *next, *value;
	int from, to, isWrong = 0, more = 0;

	sig++;
	for (node = *chain; node != NULL; node = next) {
		next = node->next;
		from = typeOf(node);
		if (from == WTYPE_VOID) {
			markOdd();
			continue;
		}
		if (*sig == '\0' || *sig == '|') {
			more = 1;
			break;
		}
		to = SigCharToTypeId(tolower((unsigned char)*sig));
		value = node;
		if (TypeDispatch(*sig, &value) != 0) {
			if (isupper((unsigned char)*sig) || from == WTYPE_UNKNOWN) {
				isWrong = 1;
			} else if (!isAlike(from, to)) {
				markOdd();
				if ((!isNumber(to) && to != WTYPE_LOC) || slotSize(from) != slotSize(to))
					emptyValue(node, to);
			}
		}
		sig++;
	}
	if (isWrong)
		appendEnd(chain);
	if (more)
		return 1;
	return *sig == '\0' || *sig == '|' ? 0 : -1;
}

/*
 * Custom - fitCall
 *
 * Fits the values of chain to handler. A number that is missing is 0. The
 * script ends where anything else is missing, and where there is a value too
 * many, which LookupHandler lets pass behind a call without a value.
 */
static void
fitCall(const BuiltinHandlerEntry *handler, ResultNode **chain)
{
	int more = fitValues(handler->typeSig, chain);

	if (more == 0)
		return;
	if (more < 0 && lastValue(chain) == NULL && handler->typeSig[1] == 'i') {
		markOdd();
		StoreIntLiteral(chain, 0);
	} else {
		appendEnd(chain);
	}
}

/*
 * Custom - lastValue
 *
 * Returns the link in chain to its last value, or NULL for none.
 */
static ResultNode **
lastValue(ResultNode **chain)
{
	ResultNode **last = NULL;
	int flag;

	for (; *chain != NULL; chain = &(*chain)->next) {
		if (ResolveResultType(g_ScriptCompiler->script, *chain, &flag) != WTYPE_VOID)
			last = chain;
	}
	return last;
}

/*
 * Custom - keepLast
 *
 * Drops all values but the last of chain, whose handler takes one, as they are
 * worked out. The binary leaves them on the stack, and takes one for the place
 * where the function was called.
 */
static void
keepLast(ResultNode **chain)
{
	ResultNode **link = lastValue(chain);
	const ResultNode *last = link != NULL ? *link : NULL;
	int typeId, flag;

	while (last != NULL && *chain != last) {
		openParens(*chain);
		typeId = ResolveResultType(g_ScriptCompiler->script, *chain, &flag);
		if (typeId != WTYPE_VOID)
			markOdd();
		if (typeId == WTYPE_UNKNOWN) {
			*chain = (*chain)->next;
			continue;
		}
		if (typeId != WTYPE_VOID)
			emptyValue(*chain, WTYPE_VOID);
		chain = &(*chain)->next;
	}
}

/*
 * Custom - takeOthers
 *
 * Takes what stands in front of the last value out of chain and returns it, with
 * its values dropped.
 */
static ResultNode *
takeOthers(ResultNode **chain)
{
	ResultNode *others;
	ResultNode **link;

	keepLast(chain);
	others = *chain;
	link = lastValue(chain);
	if (link == NULL || link == chain)
		return NULL;
	*chain = *link;
	*link = NULL;
	return others;
}

/*
 * ConsumeItemsFromContainer - static helper for destroyGeneric (0x004163AF)
 *
 * Recursively searches a container for items matching bodyType and consumes
 * up to 'remaining' quantity. Reduces stack amounts or destroys items
 * entirely. Returns number actually consumed.
 *
 * The binary equivalent does recursive container search plus stack
 * splitting; our version modifies amounts directly and broadcasts changes.
 */

/*
 * 0x004292B2 - BuildSignature
 *
 * Writes a type signature string to sigBuf describing chain: the
 * leading character is 'u' (unknown return type) and each
 * subsequent character is the type code resolved for one argument
 * node. Returns sigBuf.
 *
 * FIXED: returns NULL for more arguments than the SIG_SIZE bytes of sigBuf
 * hold. The binary writes past their end.
 */
char *
BuildSignature(char *sigBuf, ResultNode *chain)
{
	int pos = 1;

	sigBuf[0] = 'u';

	while (chain != NULL) {
		if (pos == SIG_SIZE - 1)
			return NULL;
		int typeIdx = typeOf(chain);
		sigBuf[pos] = g_WombatTypeCodes[typeIdx];
		chain = chain->next;
		pos++;
	}

	sigBuf[pos] = '\0';
	return sigBuf;
}

/*
 * Custom - findHandler
 *
 * Returns the handler name for the values of chain, or NULL. Where none takes a
 * value in parentheses as what it is, one may take it as a number, as the
 * binary always does.
 */
static const BuiltinHandlerEntry *
findHandler(const char *name, ResultNode *chain)
{
	const BuiltinHandlerEntry *handler;
	char sigBuf[SIG_SIZE];
	int i;

	if (BuildSignature(sigBuf, chain) == NULL)
		return NULL;
	handler = LookupHandler(name, sigBuf);
	if (handler != NULL)
		return handler;
	for (i = 1; chain != NULL; chain = chain->next, i++) {
		if (isInParens(chain))
			sigBuf[i] = g_WombatTypeCodes[WTYPE_INT];
	}
	return LookupHandler(name, sigBuf);
}

/*
 * 0x00429328 - StoreHandlerArgNodes
 *
 * Coerces the argument chain against the handler's type signature
 * to type-annotate each argument node.
 */
int
StoreHandlerArgNodes(const BuiltinHandlerEntry *handler, ResultNode *nodes)
{
	return StoreTypesFromSig_Inner(handler->typeSig, &nodes);
}

/*
 * Custom - isInLoop
 *
 * Tells whether one of the open blocks is a loop.
 */
static int
isInLoop(const CNodeList *blocks)
{
	const BuiltinHandlerEntry *handler;
	int i;

	for (i = 0; i < blocks->count; i++) {
		handler = (const BuiltinHandlerEntry *)blocks->arr[i];
		if (handler != NULL && (handler->handler == (uintptr_t)Handler_WHILE || handler->handler == (uintptr_t)Handler_FOR))
			return 1;
	}
	return 0;
}

/*
 * Custom - isInt
 *
 * Tells whether the token at stream is a number.
 */
static int
isInt(const char *stream)
{
	static const int numbers[] = { T_BYTE, T_WORD, T_DWORD };

	return isNext(stream, numbers, sizeof(numbers) / sizeof(numbers[0]));
}

/*
 * Custom - readLabel
 *
 * Reads the label of a case and returns what follows it. Only the first of
 * several numbers counts. Anything else counts as -1, and so does the number
 * that stands for default.
 */
static const char *
readLabel(const char *stream, int *label)
{
	const int comma = SM_COMMA;
	char tokenBuf[TOKEN_SIZE];

	stream = ScriptTokenizer_ReadToken(stream, tokenBuf);
	if (stream == NULL)
		return NULL;
	if (CompareTokenType(tokenBuf, OP_SUB) && isInt(stream)) {
		stream = ScriptTokenizer_ReadToken(stream, tokenBuf);
		*label = -GetInlineInt(tokenBuf);
	} else {
		*label = GetInlineInt(tokenBuf);
		if (!isInt(g_lastToken))
			markOdd();
	}
	if (isNext(stream, &comma, 1))
		markOdd();
	if (*label == DEFAULT_LABEL) {
		*label = -1;
		markOdd();
	}
	return stream;
}

/*
 * Custom - endPart
 *
 * Returns the end of a part of the head of a for loop, whose expression ends in
 * front of stream. A keyword, where EvaluateExpression ends one, means nothing
 * there.
 */
static const char *
endPart(CFuncScope *scope, const char *stream)
{
	ResultNode *chain = NULL;

	while (stream != NULL && stream == g_lastToken)
		stream = EvaluateExpression(scope, skipToken(stream), &chain, SM_SEMI);
	return stream;
}

/*
 * Custom - parseStep
 *
 * Compiles the step of a for loop, which begins with the token tokenBuf at step
 * and goes on at stream. Returns what follows its parenthesis, or NULL for one
 * that counts something else than a variable, as in ++i. Any other step that
 * begins with neither a variable nor a call does nothing.
 */
static const char *
parseStep(CFuncScope *scope, const char *step, const char *stream, char *tokenBuf)
{
	static const int counts[] = { OP_INC, OP_DEC };
	static const int ends[] = { SM_RPAREN, SM_SEMI };
	ResultNode *chain = NULL;
	int stmtType = ClassifyStatement(tokenBuf, scope);
	int i;

	if (stmtType == STMT_LOCAL_VAR || stmtType == STMT_TRIGGER_VAR)
		return endPart(scope, ProcessAssignment(scope, stream, tokenBuf));
	for (i = TK_IF; i <= TK_RETURN; i++) {
		if (CompareTokenType(tokenBuf, i))
			stmtType = STMT_UNKNOWN;
	}
	if (stmtType == STMT_BUILTIN_CALL || stmtType == STMT_MEMBER_VAR) {
		stream = EvaluateExpression(scope, step, &chain, -1);
		if (stream == NULL)
			return NULL;
		appendNodes((ResultNode **)&scope->bodyStream, chain);
		chain = NULL;
	} else if (isNext(stream, counts, sizeof(counts) / sizeof(counts[0])) || (stmtType == STMT_OPERATOR && !isNext(stream, ends, sizeof(ends) / sizeof(ends[0])))) {
		return NULL;
	} else {
		markOdd();
	}
	stream = EvaluateExpression(scope, stream, &chain, SM_SEMI);
	if (chain != NULL)
		markOdd();
	return endPart(scope, stream);
}

/*
 * Custom - isShut
 *
 * Tells whether this function shuts all depth braces that are open at stream.
 */
static int
isShut(const char *stream, int depth)
{
	static const int starts[] = { TK_FUNCTION, TK_TRIGGER };

	for (; *stream != '\0' && !isNext(stream, starts, sizeof(starts) / sizeof(starts[0])); stream = skipToken(stream)) {
		if (ScriptTokenizer_MatchToken(stream, SM_LBRACE))
			depth++;
		else if (ScriptTokenizer_MatchToken(stream, SM_RBRACE) && --depth == 0)
			return 1;
	}
	return 0;
}

/*
 * 0x00429340 - ParseStatementBlock (parse-time compiler)
 *
 * Compiles statements until a closing brace into the function or
 * trigger scope. Each token is classified and routed: variable
 * declarations and assignments through ProcessAssignment, builtin
 * and control-flow handlers through StoreHandlerResult, script
 * function calls through StoreFuncCallResult, goto labels through
 * StoreGotoResult. After the loop, ResolveGotoLabels patches up
 * label references. Returns the cursor past the block.
 *
 * FIXED: leaves out a builtin that takes no such arguments, as an if on a
 * string, whose block always runs then. The binary crashes there. So it does at
 * the return of a list, of a Unicode string or of a value that does not fit the
 * function. Here such a return ends the script.
 *
 * FIXED: the function ends at a break or a continue outside a loop, and at an
 * else without an if, where the binary goes on for ever. A block may stand on
 * its own. The binary takes its end for that of the function, as ours does with
 * a brace that the function never shuts. A goto to a number ends the
 * function, where the binary goes on at that address.
 *
 * FIXED: a for loop without a step is a while loop. The binary moves the
 * first statement of its body to the end, as if it were the step, and
 * crashes when the body is empty. A call can be the step, which the binary
 * passes over.
 */
const char *
ParseStatementBlock(const char *stream, CFuncScope *scope, int retTypeId)
{
	char tokenBuf[128];
	char tokenBuf2[128];
	char gotoNextBuf[128];
	CNodeList handlerStack;
	int stmtType;
	const BuiltinHandlerEntry *closingHandler;
	ResultNode *resultChain;
	ResultNode **last;
	ResultNode *loop;
	const char *step;
	int typeLoop;
	const BuiltinHandlerEntry *poppedHandler;
	int subStmtType;
	CFunction *findResult;
	int funcIdx;
	int isMember;
	int label;

	CNodeList_Constructor(&handlerStack);
	stream = ScriptTokenizer_ReadToken(stream, tokenBuf);

	while (stream != NULL) {
		if (handlerStack.count <= 1 && CompareTokenType(tokenBuf, SM_RBRACE))
			break;

		stmtType = ClassifyStatement(tokenBuf, scope);

		switch (stmtType) {
		case STMT_VAR_DECL:
			isMember = 1;

			if (CompareTokenType(tokenBuf, TK_MEMBER)) {
				isMember = 0;
				stream = ScriptTokenizer_ReadToken(stream, tokenBuf);
			}

			for (typeLoop = 0; typeLoop < 7; typeLoop++) {
				if (CompareTokenType(tokenBuf, g_TypeTokenIds[typeLoop]))
					break;
			}
			if (typeLoop >= 7) {
				markOdd();
				goto loop_restart;
			}

			stream = readName(stream, scope->namedScope.count, tokenBuf);

			if (isMember == 0) {
				CScript_AddVar(g_ScriptCompiler->script, tokenBuf, typeLoop);
			} else {
				AddVarToScope(scope, typeLoop, tokenBuf);
			}
			__attribute__((fallthrough));

		case STMT_LOCAL_VAR:
		case STMT_TRIGGER_VAR:
			stream = ProcessAssignment(scope, stream, tokenBuf);
			if (stream == NULL)
				goto cleanup;
			goto loop_restart;

		case STMT_BUILTIN_CALL:
			closingHandler = NULL;

			if (CompareTokenType(tokenBuf, TK_FOR)) {
				// read '('
				stream = ScriptTokenizer_ReadToken(stream, tokenBuf2);
				// read first init token
				stream = ScriptTokenizer_ReadToken(stream, tokenBuf2);

				subStmtType = ClassifyStatement(tokenBuf2, scope);

				if (subStmtType == STMT_VAR_DECL) {
					for (typeLoop = 0; typeLoop < 7; typeLoop++) {
						if (CompareTokenType(tokenBuf2, g_TypeTokenIds[typeLoop]))
							break;
					}
					stream = readName(stream, scope->namedScope.count, tokenBuf2);
					AddVarToScope(scope, typeLoop, tokenBuf2);
				} else if (subStmtType != STMT_LOCAL_VAR && subStmtType != STMT_TRIGGER_VAR) {
					if (!CompareTokenType(tokenBuf2, SM_SEMI))
						markOdd();
					goto for_condition;
				}

				stream = endPart(scope, ProcessAssignment(scope, stream, tokenBuf2));
				if (stream == NULL)
					goto cleanup;

for_condition:
				resultChain = NULL;
				stream = endPart(scope, EvaluateExpression(scope, stream, &resultChain, SM_SEMI));
				if (stream == NULL)
					goto cleanup;

				if (resultChain == NULL) {
					resultChain = AllocResultNode();
					resultChain->type = 6;
					resultChain->next = NULL;
					resultChain->extra = 0;
					resultChain->value = 1;
				}
				keepLast(&resultChain);
				fitCall(LookupHandler("TK_WHILE", "vi"), &resultChain);

				if (!StoreHandlerResult((ResultNode **)&scope->bodyStream, LookupHandler("TK_WHILE", "vi"), resultChain))
					goto cleanup;
				for (loop = (ResultNode *)(uintptr_t)scope->bodyStream; loop->next != NULL; loop = loop->next)
					;

				step = stream;
				stream = ScriptTokenizer_ReadToken(stream, tokenBuf2);

				if (stream != NULL && !CompareTokenType(tokenBuf2, SM_RPAREN))
					stream = parseStep(scope, step, stream, tokenBuf2);
				if (stream == NULL)
					goto cleanup;

				stream = readBrace(stream);
				if (stream == NULL)
					goto cleanup;

				// With TK_FOR, the node behind loop goes to the end of the body.
				if (loop->next != NULL)
					CNodeList_Push(&handlerStack, (uintptr_t)LookupHandler("TK_FOR", "vii"));
				else
					CNodeList_Push(&handlerStack, (uintptr_t)LookupHandler("TK_WHILE", "vi"));
				goto loop_restart;
			}

			if (CompareTokenType(tokenBuf, TK_RETURN)) {
				closingHandler = returnOf(retTypeId);
				goto generic_handler;
			}

			if (CompareTokenType(tokenBuf, TK_ELSE)) {
				// It has no if, and the function ends here.
				markOdd();
				if (!StoreHandlerResult((ResultNode **)&scope->bodyStream, returnOf(retTypeId), NULL))
					goto cleanup;
				stream = readBrace(stream);
				CNodeList_Push(&handlerStack, 0);
				goto loop_restart;
			}

			if (CompareTokenType(tokenBuf, TK_CASE)) {
				stream = readLabel(stream, &label);
				if (stream == NULL)
					goto cleanup;
				resultChain = AllocResultNode();
				resultChain->extra = 0;
				resultChain->next = NULL;
				resultChain->type = 6;
				resultChain->value = label;
				if (!StoreHandlerResult((ResultNode **)&scope->bodyStream, LookupHandler("TK_CASE", "v"), resultChain))
					goto cleanup;
				goto loop_restart;
			}

			if (CompareTokenType(tokenBuf, TK_DEFAULT)) {
				resultChain = AllocResultNode();
				resultChain->extra = 0;
				resultChain->next = NULL;
				resultChain->type = 6;
				resultChain->value = (uint32_t)DEFAULT_LABEL;
				if (!StoreHandlerResult((ResultNode **)&scope->bodyStream, LookupHandler("TK_CASE", "v"), resultChain))
					goto cleanup;
				goto loop_restart;
			}

generic_handler:
			resultChain = NULL;

			if (CompareTokenType(tokenBuf, SM_RBRACE)) {
				poppedHandler = (BuiltinHandlerEntry *)(uintptr_t)CNodeList_Pop(&handlerStack);
				if (poppedHandler == NULL)
					goto loop_restart;

				if (poppedHandler->handler == (uintptr_t)Handler_FOR) {
					closingHandler = LookupHandler("TK_ENDFOR", "v");
				} else if (poppedHandler->handler == (uintptr_t)Handler_WHILE) {
					closingHandler = LookupHandler("TK_ENDWHILE", "v");
				} else if (poppedHandler->handler == (uintptr_t)Handler_ELSE) {
					closingHandler = LookupHandler("TK_ENDIF", "v");
				} else if (poppedHandler->handler == (uintptr_t)Handler_CASE) {
					closingHandler = LookupHandler("TK_ENDSWITCH", "v");
				} else if (poppedHandler->handler == (uintptr_t)Handler_IF) {
					// Save g_ScriptCompiler state, peek ahead for TK_ELSE
					int savedFlags = g_ScriptCompiler->flags;
					char *savedBytecode = g_ScriptCompiler->bytecode;
					const char *readResult;

					readResult = ScriptTokenizer_ReadToken(stream, tokenBuf2);
					if (readResult == NULL)
						goto cleanup;

					g_ScriptCompiler->flags = savedFlags;
					g_ScriptCompiler->bytecode = savedBytecode;

					if (CompareTokenType(tokenBuf2, TK_ELSE)) {
						closingHandler = LookupHandler("TK_ELSE", "v");
						stream = readResult;
					} else {
						closingHandler = LookupHandler("TK_ENDIF", "v");
					}
				}
			} else {
				stream = EvaluateExpression(scope, stream, &resultChain, SM_RPAREN);
				if (stream == NULL)
					goto cleanup;
			}

			if (stream == NULL)
				goto cleanup;

			if (closingHandler == NULL) {
				closingHandler = findHandler(tokenBuf, resultChain);
				if (closingHandler == NULL) {
					// No builtin takes these arguments.
					markOdd();
					if (CompareTokenType(tokenBuf, TK_IF) || CompareTokenType(tokenBuf, TK_WHILE) || CompareTokenType(tokenBuf, TK_SWITCH))
						g_lateBraces++;
					goto loop_restart;
				}
				if (CompareTokenType(tokenBuf, TK_GOTO)) {
					// It has no label, and the function ends here.
					markOdd();
					appendNodes((ResultNode **)&scope->bodyStream, resultChain);
					if (!StoreHandlerResult((ResultNode **)&scope->bodyStream, returnOf(retTypeId), NULL))
						goto cleanup;
					goto loop_restart;
				}
				if (CompareTokenType(tokenBuf, TK_CONTINUE) && !isInLoop(&handlerStack)) {
					markOdd();
					closingHandler = LookupHandler("TK_BREAK", "v");
				}
				fitCall(closingHandler, &resultChain);
			} else if (CompareTokenType(tokenBuf, TK_RETURN)) {
				last = lastValue(&resultChain);
				if (last != NULL && retTypeId != WTYPE_VOID) {
					if (last != &resultChain)
						markOdd();
					fitValues(closingHandler->typeSig, last);
				} else {
					// In a function without a value, a call behind the return
					// is lost, and a value ends the script.
					if (last != NULL || retTypeId != WTYPE_VOID)
						appendNodes((ResultNode **)&scope->bodyStream, resultChain);
					if (last != NULL)
						appendEnd((ResultNode **)&scope->bodyStream);
					else if (resultChain != NULL || retTypeId != WTYPE_VOID)
						markOdd();
					resultChain = NULL;
				}
			}

			if (stream != NULL) {
				if (!StoreHandlerResult((ResultNode **)&scope->bodyStream, closingHandler, resultChain))
					goto cleanup;
			}

			if (closingHandler->handler == (uintptr_t)Handler_WHILE || closingHandler->handler == (uintptr_t)Handler_IF ||
			        closingHandler->handler == (uintptr_t)Handler_ELSE || closingHandler->handler == (uintptr_t)Handler_CASE) {
				stream = readBrace(stream);
				if (stream == NULL)
					goto cleanup;
				CNodeList_Push(&handlerStack, (uintptr_t)closingHandler);
			}
			goto loop_restart;

		case STMT_MEMBER_VAR:
			resultChain = NULL;
			stream = EvaluateExpression(scope, stream, &resultChain, SM_RPAREN);
			if (stream == NULL)
				goto cleanup;

			findResult = CFuncList_FindFunc(&g_ScriptCompiler->script->funcList, tokenBuf, &funcIdx);

			StoreTypesFromSig(findResult, resultChain);

			if (stream != NULL) {
				StoreFuncCallResult((ResultNode **)&scope->bodyStream, funcIdx, resultChain);
			}
			goto loop_restart;

		case STMT_GOTO:
			if (CompareTokenType(tokenBuf, TK_GOTO)) {
				// read label name into tokenBuf
				stream = ScriptTokenizer_ReadToken(stream, tokenBuf);
				// read and discard next token
				stream = ScriptTokenizer_ReadToken(stream, gotoNextBuf);
			}
			StoreGotoResult((ResultNode **)&scope->bodyStream, tokenBuf);
			goto loop_restart;

		case STMT_INT_LITERAL:
		case STMT_STR_LITERAL:
		case STMT_USTR_LITERAL:
		case STMT_SEMI:
			goto loop_restart;

		default:
			if (CompareTokenType(tokenBuf, SM_LBRACE)) {
				if (g_lateBraces > 0)
					g_lateBraces--;
				else if (isShut(stream, handlerStack.count + 1))
					CNodeList_Push(&handlerStack, 0); // A block of its own has no node that ends it.
				else
					markOdd();
			} else if (!CompareTokenType(tokenBuf, SM_LPAREN) && !CompareTokenType(tokenBuf, SM_RPAREN) && !CompareTokenType(tokenBuf, SM_COMMA)) {
				markOdd();
			}
			goto loop_restart;
		}

loop_restart:
		stream = ScriptTokenizer_ReadToken(stream, tokenBuf);
		continue;
	}

	if (stream == NULL || !ResolveGotoLabels((ResultNode *)(uintptr_t)scope->bodyStream))
		goto cleanup;

	// Return type handler scan
	{
		int ifDepth = 0;
		const BuiltinHandlerEntry *returnHandler;
		ResultNode *node;
		BuiltinHandlerEntry *nodeHandler;

		returnHandler = returnOf(retTypeId);
		node = (ResultNode *)(uintptr_t)scope->bodyStream;
		while (node != NULL) {
			if (node->type != 0) {
				node = (ResultNode *)(uintptr_t)node->next;
				continue;
			}
			nodeHandler = (BuiltinHandlerEntry *)(uintptr_t)node->value;
			if (nodeHandler->handler == returnHandler->handler && ifDepth == 0)
				break;
			if (nodeHandler->handler == (uintptr_t)Handler_IF) {
				ifDepth++;
			} else if (nodeHandler->handler == (uintptr_t)Handler_ENDIF) {
				ifDepth--;
			}
			node = (ResultNode *)(uintptr_t)node->next;
		}
	}

	CNodeList_Destructor(&handlerStack);
	return stream;

cleanup:
	CNodeList_Destructor(&handlerStack);
	return NULL;
}

/*
 * Custom - evaluatePart
 *
 * EvaluateExpression for an expression within another. Returns NULL for one
 * that lies too deep for the stack.
 */
static const char *
evaluatePart(CFuncScope *scope, const char *stream, ResultNode **chain, int endToken)
{
	static int depth;

	if (depth == 500)
		return NULL;
	depth++;
	stream = EvaluateExpression(scope, stream, chain, endToken);
	depth--;
	return stream;
}

/*
 * 0x00429F46 - EvaluateExpression
 *
 * Compile-time expression evaluator. Reads tokens up to endToken,
 * classifies each, and appends matching ResultNodes to the chain:
 * variables, literals, builtin and script-function calls (which
 * recurse for their argument lists), and operators (unary OP_NOT,
 * grouping parentheses/brackets, or binary operators that detach
 * the previous node as the LHS). Returns the cursor past the
 * expression, or NULL on error.
 *
 * FIXED: on a binary operator the binary detaches the last node by
 * reading (*chain)->next without testing *chain, so an operator with
 * no left-hand operand faults. Here a minus sign without one takes its
 * value from 0. Any other such operator is passed over, or takes the value
 * in front of the comma as in the binary.
 *
 * FIXED: the binary passes LookupHandler's result straight into
 * StoreHandlerArgNodes at 0x0042A505 with no NULL test, so an operator
 * whose handler is missing from the table faults inside it. Here the script
 * ends there when it runs, and at a call that no builtin takes. Of several
 * values in parentheses the last counts, where the binary leaves the others
 * on the stack.
 */
const char *
EvaluateExpression(CFuncScope *scope, const char *stream, ResultNode **chain, int endToken)
{
	static const int ends[] = { SM_SEMI, SM_COMMA, SM_RPAREN, SM_RBRACKET };
	char tokenBuf[2048]; // var_91ch
	int stmtType; // var_92ch
	int typeIdx; // var_928h
	const BuiltinHandlerEntry *binOpHandler; // var_924h
	int rtFlag; // var_920h
	int oprIndex; // var_11ch
	int prevEndToken; // var_118h
	int funcIdx; // var_114h
	ResultNode *tmpNode; // var_110h
	CFunction *findResult; // var_10ch
	const BuiltinHandlerEntry *handler; // var_108h
	ResultNode *tmpPrev; // var_4h
	const char *right; // what the operator has behind it
	int isFirst = 1; // whether a value begins at tokenBuf
	int isValue; // whether tokenBuf is one
	int isName;
	int isKeyword; // such as if or return

	stream = readToken(stream, tokenBuf, sizeof(tokenBuf));

	if (CompareTokenType(tokenBuf, SM_SEMI))
		return stream;

	if (endToken == SM_RPAREN) {
		if (!CompareTokenType(tokenBuf, SM_LPAREN))
			markOdd();
		stream = readToken(stream, tokenBuf, sizeof(tokenBuf));
	}

	for (;;) {
		if (stream == NULL)
			break;

		if (CompareTokenType(tokenBuf, endToken))
			break;

		if (CompareTokenType(tokenBuf, SM_RPAREN))
			break;

		stmtType = ClassifyStatement(tokenBuf, scope);
		isName = ScriptTokenizer_MatchToken(g_lastToken, T_ID);
		isValue = 1;

		switch (stmtType - 1) {
		case 0: // stmtType=1 (STMT_LOCAL_VAR) → type=2 node
			StoreTriggerVarResult(chain, (uintptr_t)ResolveVarValue(scope, tokenBuf));
			break;

		case 1: // stmtType=2 (STMT_TRIGGER_VAR) → type=4 node
			StoreLocalVarResult(chain, (uintptr_t)ResolveVarValue(scope, tokenBuf));
			break;

		case 2: // stmtType=3 (STMT_INT_LITERAL)
			StoreIntLiteral(chain, (uint32_t)GetInlineInt(tokenBuf));
			break;

		case 3: // stmtType=4 (STMT_STR_LITERAL)
			StoreIdResult(chain, tokenBuf);
			break;

		case 4: // stmtType=5 (STMT_USTR_LITERAL)
			StoreMemberResult(chain, tokenBuf);
			break;

		case 5: // stmtType=6 (STMT_BUILTIN_CALL)
			isKeyword = !isName && !CompareTokenType(tokenBuf, SM_RBRACE);
			if (isKeyword && endToken == SM_SEMI) {
				markOdd();
				return g_lastToken; // the next statement, as if a semicolon stood in front
			}

			tmpNode = NULL;
			stream = evaluatePart(scope, stream, &tmpNode, SM_RPAREN);
			if (stream == NULL)
				return NULL;

			if (isKeyword) {
				markOdd();
				StoreHandlerResult(chain, CompareTokenType(tokenBuf, TK_RETURN) ? &g_returnInside : &g_keywordInside, NULL);
				break;
			}
			handler = findHandler(tokenBuf, tmpNode);
			if (handler == NULL && isName) {
				appendEnd(chain);
				break;
			}
			if (handler == NULL)
				return NULL;

			fitCall(handler, &tmpNode);
			if (stream != NULL) {
				if (!StoreHandlerResult(chain, handler, tmpNode))
					return NULL;
			}
			break;

		case 6: // stmtType=7 (STMT_MEMBER_VAR / script func call)
			tmpNode = NULL;
			stream = evaluatePart(scope, stream, &tmpNode, SM_RPAREN);
			if (stream == NULL)
				return NULL;

			findResult = CFuncList_FindFunc(&g_ScriptCompiler->script->funcList, tokenBuf, &funcIdx);

			StoreTypesFromSig(findResult, tmpNode);

			if (stream != NULL) {
				StoreFuncCallResult(chain, funcIdx, tmpNode);
			}
			break;

		case 7: // stmtType=8 (STMT_OPERATOR)
			prevEndToken = -1;

			if (CompareTokenType(tokenBuf, OP_NOT)) {
				tmpNode = NULL;
				stream = evaluatePart(scope, stream, &tmpNode, -1);
				if (stream == NULL)
					return NULL;

				handler = LookupHandler("oprnot", "ii");
				fitCall(handler, &tmpNode);
				if (stream != NULL) {
					if (!StoreHandlerResult(chain, LookupHandler("oprnot", "ii"), tmpNode))
						return NULL;
				}
				break;
			}

			if (CompareTokenType(tokenBuf, SM_LBRACKET))
				prevEndToken = SM_RBRACKET;

			if (CompareTokenType(tokenBuf, SM_LPAREN)) {
				// Back up to re-find LPAREN
				stream--;
				while (!ScriptTokenizer_MatchToken(stream, SM_LPAREN))
					stream--;

				tmpNode = NULL;
				stream = evaluatePart(scope, stream, &tmpNode, SM_RPAREN);
				if (stream == NULL)
					return NULL;

				keepLast(&tmpNode);
				if (tmpNode == NULL || tmpNode->next != NULL)
					markOdd();
				if (lastValue(&tmpNode) == NULL)
					StoreIntLiteral(&tmpNode, 0);

				handler = LookupHandler("oprnull", "ii");
				StoreHandlerArgNodes(handler, *lastValue(&tmpNode));
				if (stream != NULL) {
					if (!StoreHandlerResult(chain, handler, tmpNode))
						return NULL;
				}
				break;
			}

			if (isFirst && CompareTokenType(tokenBuf, OP_SUB)) {
				StoreIntLiteral(chain, 0);
			} else if (isFirst) {
				markOdd(); // It takes the value in front of the comma, if any.
				if (*chain == NULL) {
					stream = readToken(stream, tokenBuf, sizeof(tokenBuf));
					continue;
				}
			}

			// Binary operator - detach last node
			tmpNode = *chain;
			if (tmpNode->next == NULL) {
				*chain = NULL;
			} else {
				for (;;) {
					if (tmpNode->next == NULL)
						break;
					if (tmpNode->next->next == NULL) {
						tmpPrev = tmpNode;
						tmpNode = tmpNode->next;
						tmpPrev->next = NULL;
					} else {
						tmpNode = tmpNode->next;
					}
				}
			}

			right = stream;
			stream = evaluatePart(scope, stream, &tmpNode, prevEndToken);
			if (stream == NULL)
				return NULL;

			for (oprIndex = 0; oprIndex < 0x13; oprIndex++) {
				if (CompareTokenType(tokenBuf, g_OperatorTable[oprIndex].tokenType))
					break;
			}

			if (stream == NULL)
				break;

			// Result unused
			typeIdx = ResolveResultType(g_ScriptCompiler->script, tmpNode, &rtFlag);
			USED(typeIdx);

			binOpHandler = findHandler(g_OperatorTable[oprIndex].name, tmpNode);

			if (binOpHandler == NULL) {
				appendEnd(chain);
				if (isNext(right, ends, sizeof(ends) / sizeof(ends[0])))
					stream = right;
				break;
			}

			fitCall(binOpHandler, &tmpNode);
			if (!StoreHandlerResult(chain, binOpHandler, tmpNode))
				return NULL;
			break;

		default:
			// A type in front of a value and one comma more mean nothing.
			if (GetTypeId(tokenBuf) == WTYPE_COUNT && !CompareTokenType(tokenBuf, SM_COMMA))
				markOdd();
			isValue = 0;
			break;
		}

		if (endToken == -1)
			return stream;

		stream = readToken(stream, tokenBuf, sizeof(tokenBuf));
		if (stream == NULL)
			break;

		if (isValue)
			isFirst = 0;
		if (CompareTokenType(tokenBuf, SM_COMMA)) {
			isFirst = 1;
			stream = readToken(stream, tokenBuf, sizeof(tokenBuf));
		}
	}

	if (CompareTokenType(tokenBuf, endToken))
		return stream;
	if (CompareTokenType(tokenBuf, SM_RPAREN))
		return stream;
	return NULL;
}

/*
 * 0x0042A5E0 - ClassifyStatement (parse-time version)
 *
 * Returns the STMT_* category for tokenBuf during compilation.
 * Resolution order: local scope variable, script scope variable,
 * script-defined function, control-flow keyword, built-in function
 * name, semicolon, closing brace, member declarations and type
 * keywords, numeric / string / unicode literals, goto, return, and
 * finally operator tokens. Anything unrecognised classifies as
 * STMT_UNKNOWN.
 */
static int
ClassifyStatement(const char *tokenBuf, CFuncScope *scope)
{
	int i;

	// Step 1: check local scope (funcScope->namedScope)
	{
		void *found = CNamedScope_FindVar(&scope->namedScope, tokenBuf);
		if (found != NULL)
			return STMT_LOCAL_VAR;
	}

	// Step 2: check script scope (g_ScriptCompiler->script->namedScope)
	{
		void *found = CNamedScope_FindVar(&g_ScriptCompiler->script->namedScope, tokenBuf);
		if (found != NULL)
			return STMT_TRIGGER_VAR;
	}

	// Step 3: check script funcList for script-defined functions
	{
		CFunction *func = CFuncList_FindFunc(&g_ScriptCompiler->script->funcList, tokenBuf, NULL);
		if (func != NULL)
			return STMT_MEMBER_VAR;
	}

	// Step 4: control flow tokens TK_IF(0x25) through TK_RETURN(0x33)
	for (i = TK_IF; i <= TK_RETURN; i++) {
		if (CompareTokenType(tokenBuf, i))
			return STMT_BUILTIN_CALL;
	}

	// Step 5: built-in function names - strcmp against g_BuiltInFuncs
	{
		const BuiltinHandlerEntry *entry;
		for (entry = g_BuiltInFuncs; entry->name != NULL; entry++) {
			if (strcmp(tokenBuf, entry->name) == 0)
				return STMT_BUILTIN_CALL;
		}
	}

	// Step 6: SM_SEMI -> skip
	if (CompareTokenType(tokenBuf, SM_SEMI))
		return STMT_SEMI;

	// Step 7: SM_RBRACE -> builtin (pops control flow)
	if (CompareTokenType(tokenBuf, SM_RBRACE))
		return STMT_BUILTIN_CALL;

	// Step 8: TK_MEMBER -> var decl
	if (CompareTokenType(tokenBuf, TK_MEMBER))
		return STMT_VAR_DECL;

	// Step 9: type keywords (g_TypeTokenIds[0..6]) -> var decl
	for (i = 0; i < 7; i++) {
		if (CompareTokenType(tokenBuf, g_TypeTokenIds[i]))
			return STMT_VAR_DECL;
	}

	// Step 10: T_BYTE/T_WORD/T_DWORD -> int literal
	if (CompareTokenType(tokenBuf, T_BYTE) || CompareTokenType(tokenBuf, T_WORD) || CompareTokenType(tokenBuf, T_DWORD))
		return STMT_INT_LITERAL;

	// Step 11: string literal
	if (tokenBuf[0] == '"')
		return STMT_STR_LITERAL;

	// Step 12: unicode string literal
	if (tokenBuf[0] == 'L' && tokenBuf[1] == '"')
		return STMT_USTR_LITERAL;

	// Step 13: TK_GOTO
	if (CompareTokenType(tokenBuf, TK_GOTO))
		return STMT_GOTO;

	// Step 14: TK_RETURN (redundant with step 4, but binary checks again)
	if (CompareTokenType(tokenBuf, TK_RETURN))
		return STMT_BUILTIN_CALL;

	// Step 15: operator table
	for (i = 0; i < OPERATOR_COUNT; i++) {
		if (CompareTokenType(tokenBuf, g_OperatorTable[i].tokenType))
			return STMT_OPERATOR;
	}

	// Step 16: default
	return STMT_UNKNOWN;
}

/*
 * 0x0042A847 - ProcessAssignment (compile-time assignment handler)
 *
 * Compiles an assignment statement into ResultNode chains attached
 * to scope->bodyStream. ++ and -- emit oprinc / oprdec; otherwise
 * the RHS is evaluated and routed to a typed assignment handler
 * (assignint, assignstr, assignust, assignloc, assignlocint,
 * assignobj, assignlist, ...) selected from the LHS variable's
 * declared type and the resolved RHS type. List-typed LHS values
 * fall through to a clearlist/append sequence when the RHS is not
 * itself a list.
 *
 * FIXED: ends the script at an assignment without a value, where the binary
 * crashes. Of several values for one variable the last counts, where the binary
 * leaves the others on the stack. As in the binary, a value of a type that the
 * variable cannot take changes nothing, and any token behind the variable
 * stands for the equals sign, as == in human.m and - in statue_spikes_one.m.
 */
const char *
ProcessAssignment(CFuncScope *scope, const char *stream, char *varTokenBuf)
{
	char tokenBuf[128];
	ResultNode *lhsChain;
	ResultNode *others = NULL;
	void *varPtr;
	const BuiltinHandlerEntry *handler;
	int stmtType;
	int rhsType;
	int outFlag;
	ResultNode *lhsCopy;

	varPtr = NULL;
	stream = ScriptTokenizer_ReadToken(stream, tokenBuf);

	if (!CompareTokenType(tokenBuf, SM_SEMI) && !CompareTokenType(tokenBuf, SM_RPAREN))
		goto do_assign;

	return stream;

do_assign:
	lhsChain = NULL;
	stmtType = ClassifyStatement(varTokenBuf, scope);

	if (stmtType == 1) {
		varPtr = ResolveVarValue(scope, varTokenBuf);
		StoreLVarRef(&lhsChain, (uintptr_t)varPtr);
	} else if (stmtType == 2) {
		varPtr = ResolveVarValue(scope, varTokenBuf);
		StoreTVarRef(&lhsChain, (uintptr_t)varPtr);
	} else {
		return NULL;
	}

	if (CompareTokenType(tokenBuf, 0x1b)) {
		handler = LookupHandler("oprinc", "vI");
		fitCall(handler, &lhsChain);
		if (!StoreHandlerResult((ResultNode **)&scope->bodyStream, handler, lhsChain))
			return NULL;
		stream = ScriptTokenizer_ReadToken(stream, varTokenBuf);
		return stream;
	}

	if (CompareTokenType(tokenBuf, 0x1c)) {
		handler = LookupHandler("oprdec", "vI");
		fitCall(handler, &lhsChain);
		if (!StoreHandlerResult((ResultNode **)&scope->bodyStream, handler, lhsChain))
			return NULL;
		stream = ScriptTokenizer_ReadToken(stream, varTokenBuf);
		return stream;
	}

	if (!CompareTokenType(tokenBuf, OP_ASSIGN) && !CompareTokenType(tokenBuf, OP_ISEQ))
		markOdd();

	stream = EvaluateExpression(scope, stream, &lhsChain, SM_SEMI);
	if (stream == NULL)
		return NULL;

	handler = NULL;
	if (stream == NULL || varPtr == NULL)
		goto done;
	rhsType = ((CNamedScopeEntry *)varPtr)->typeId;
	if ((unsigned int)rhsType > 5)
		goto done;
	if (lhsChain->next == NULL) {
		appendEnd((ResultNode **)&scope->bodyStream);
		return stream;
	}
	if (rhsType != WTYPE_LOC && rhsType != WTYPE_LIST && typeOf(lhsChain->next) != WTYPE_VOID)
		others = takeOthers(&lhsChain->next);

	switch (rhsType) {
	case 0: // INT
		rhsType = typeOf(lhsChain->next);
		if (isNumber(rhsType) || rhsType == 7 || (rhsType != 1 && isInParens(lhsChain->next))) {
			handler = LookupHandler("assignint", "vIi");
			if (!StoreHandlerResult((ResultNode **)&scope->bodyStream, handler, lhsChain))
				return NULL;
			fitValues(handler->typeSig, &lhsChain);
		} else if (rhsType == 1) {
			handler = LookupHandler("assignintstr", "vIs");
			if (!StoreHandlerResult((ResultNode **)&scope->bodyStream, handler, lhsChain))
				return NULL;
			if (StoreHandlerArgNodes(handler, lhsChain) != 0)
				return NULL;
		}
		goto done;

	case 1: // STRING
		rhsType = typeOf(lhsChain->next);
		if (rhsType == 1 || rhsType == 7) {
			handler = LookupHandler("assignstr", "vSs");
			if (!StoreHandlerResult((ResultNode **)&scope->bodyStream, handler, lhsChain))
				return NULL;
			if (StoreHandlerArgNodes(handler, lhsChain) != 0)
				return NULL;
		} else if (rhsType == 0 || isInParens(lhsChain->next)) {
			handler = LookupHandler("assignstrint", "vSi");
			if (!StoreHandlerResult((ResultNode **)&scope->bodyStream, handler, lhsChain))
				return NULL;
			fitCall(handler, &lhsChain);
		}
		goto done;

	case 2: // USTRING
		rhsType = typeOf(lhsChain->next);
		if (rhsType == 2 || rhsType == 7) {
			handler = LookupHandler("assignust", "vQq");
			if (!StoreHandlerResult((ResultNode **)&scope->bodyStream, handler, lhsChain))
				return NULL;
			if (StoreHandlerArgNodes(handler, lhsChain) != 0)
				return NULL;
		} else if (rhsType == 0 || isInParens(lhsChain->next)) {
			handler = LookupHandler("assignustint", "vQi");
			if (!StoreHandlerResult((ResultNode **)&scope->bodyStream, handler, lhsChain))
				return NULL;
			fitCall(handler, &lhsChain);
		}
		goto done;

	case 3: // LOC
		if (lhsChain->next->next == NULL) {
			rhsType = typeOf(lhsChain->next);
			if (rhsType == 3 || rhsType == 7) {
				handler = LookupHandler("assignloc", "vCc");
				if (!StoreHandlerResult((ResultNode **)&scope->bodyStream, handler, lhsChain))
					return NULL;
				if (StoreHandlerArgNodes(handler, lhsChain) != 0)
					return NULL;
			}
			goto done;
		}
		if (lhsChain->next->next->next == NULL)
			goto list_case;
		if (lhsChain->next->next->next->next != NULL)
			goto list_case;
		// exactly 3 components - check all are INT, as anything in parentheses is
		rhsType = ResolveResultType(g_ScriptCompiler->script, lhsChain->next, &outFlag);
		if (rhsType != 0)
			goto list_case;
		rhsType = ResolveResultType(g_ScriptCompiler->script, lhsChain->next->next, &outFlag);
		if (rhsType != 0)
			goto list_case;
		rhsType = ResolveResultType(g_ScriptCompiler->script, lhsChain->next->next->next, &outFlag);
		if (rhsType != 0)
			goto list_case;
		// all 3 are INT: assignlocint
		handler = LookupHandler("assignlocint", "vCiii");
		if (!StoreHandlerResult((ResultNode **)&scope->bodyStream, handler, lhsChain))
			return NULL;
		fitCall(handler, &lhsChain);
		goto done;

	case 4: // OBJ
		rhsType = typeOf(lhsChain->next);
		if (isNumber(rhsType) || rhsType == 7) {
			handler = LookupHandler("assignobj", "vOo");
			if (!StoreHandlerResult((ResultNode **)&scope->bodyStream, handler, lhsChain))
				return NULL;
			fitValues(handler->typeSig, &lhsChain);
		}
		goto done;

	case 5: // LIST
list_case:
		if (lhsChain->next->next == NULL) {
			rhsType = typeOf(lhsChain->next);
			if (rhsType == 5) {
				handler = LookupHandler("assignlist", "vll");
				if (!StoreHandlerResult((ResultNode **)&scope->bodyStream, handler, lhsChain))
					return NULL;
				if (StoreHandlerArgNodes(handler, lhsChain) != 0)
					return NULL;
				goto done;
			}
		}
		lhsCopy = AllocResultNode();
		lhsCopy->type = lhsChain->type;
		lhsCopy->value = lhsChain->value;
		lhsCopy->next = lhsChain->next;
		lhsCopy->extra = lhsChain->extra;
		lhsCopy->next = NULL;
		handler = LookupHandler("clearlist", "vl");
		if (!StoreHandlerResult((ResultNode **)&scope->bodyStream, handler, lhsCopy))
			return NULL;
		fitCall(handler, &lhsCopy);
		// append loop
		handler = LookupHandler("append", "vlu");
		for (;;) {
			if (lhsChain->next->next == NULL)
				break;
			// not last: copy node, detach first child
			lhsCopy = AllocResultNode();
			lhsCopy->type = lhsChain->type;
			lhsCopy->value = lhsChain->value;
			lhsCopy->next = lhsChain->next;
			lhsCopy->extra = lhsChain->extra;
			// advance lhsChain past first child
			lhsChain->next = lhsChain->next->next;
			// null-terminate the detached child
			lhsCopy->next->next = NULL;
			if (!StoreHandlerResult((ResultNode **)&scope->bodyStream, handler, lhsCopy))
				return NULL;
			fitCall(handler, &lhsCopy);
		}
		// final element: store lhsChain directly
		if (!StoreHandlerResult((ResultNode **)&scope->bodyStream, handler, lhsChain))
			return NULL;
		fitCall(handler, &lhsChain);
		goto done;
	}

done:
	if (handler == NULL)
		markOdd(); // The variable cannot take the value.
	if (others != NULL) {
		appendNodes(&others, lhsChain->next);
		lhsChain->next = others;
	}
	return stream;
}

/*
 * 0x0042B11B - ResolveVarValue
 *
 * Looks up tokenBuf as a variable name in the function scope first
 * and the script's global scope second. Returns the matching
 * CNamedScopeEntry, or NULL when nothing matches.
 */
CNamedScopeEntry *
ResolveVarValue(CFuncScope *scope, const char *tokenBuf)
{
	CNamedScopeEntry *found;

	found = CNamedScope_FindVar(&scope->namedScope, tokenBuf);
	if (found != NULL)
		return found;

	return CNamedScope_FindVar(&g_ScriptCompiler->script->namedScope, tokenBuf);
}

/*
 * 0x0042B161 - ResolveVarValue_AtexitGuard
 *
 * MSVC atexit guard for static initialization of a local variable in
 * ResolveVarValue. MSVC CRT glue - OMITTED.
 */

/*
 * 0x0042B180 - CScriptCompiler::~CScriptCompiler (scalar deleting destructor)
 *
 * Runs the destructor and optionally frees the object.
 */
static __attribute__((unused)) CScriptCompiler *
CScriptCompiler_ScalarDelete(CScriptCompiler *compiler, int flags)
{
	CScriptCompiler_Destructor(compiler);
	if (flags & 1)
		OperatorDelete(compiler);
	return compiler;
}

/*
 * 0x0042B1B0 - ScriptTokenizer_MatchToken
 *
 * Returns 1 when the bytecode at stream matches tokenType. Variant-
 * encoded tokens compare the leading 16-bit word against any of the
 * type's five permitted encodings; text-based tokens (trigger names)
 * compare by string prefix.
 */
int
ScriptTokenizer_MatchToken(const char *stream, int tokenType)
{
	uint16_t streamVal;
	int i;

	if (tokenType < 0 || tokenType >= TOKEN_TYPE_COUNT)
		return 0;

	// Check if this token type has variant encoding
	if (g_TokenHasVariants[tokenType] != 0) {
		// Variant-encoded: compare uint16 at stream against all 5 variants
		memcpy(&streamVal, stream, 2);
		for (i = 0; i < 5; i++) {
			if (g_TokenVariants[tokenType][i] == streamVal)
				return 1;
		}
		return 0;
	}

	// Text-based token (trigger names): compare string. The seven rows
	// whose .str points into the zeroed tail of .data compare zero bytes
	// and so always match.
	{
		int len = strlen(g_TriggerNames[tokenType]);
		return memcmp(stream, g_TriggerNames[tokenType], len) == 0 ? 1 : 0;
	}
}

/*
 * 0x0042B260 - GetInlineInt
 *
 * Extracts an integer value from inline data token buffers.
 * The token buffer has been populated by ReadToken which copies
 * the raw bytes (including the 2-byte token prefix).
 *
 * T_BYTE (0x3C): 3 bytes total - token[2] is uint8 value
 * T_WORD (0x3D): 4 bytes total - token[2..3] is uint16 value
 * T_DWORD (0x3E): 6 bytes total - token[2..5] is uint32 value
 *
 * Returns -1 if the buffer doesn't match any inline data token.
 */
int
GetInlineInt(const char *tokenBuf)
{
	if (CompareTokenType(tokenBuf, T_BYTE))
		return (unsigned char)tokenBuf[2];

	if (CompareTokenType(tokenBuf, T_WORD)) {
		uint16_t val;
		memcpy(&val, tokenBuf + 2, 2);
		return val;
	}

	if (CompareTokenType(tokenBuf, T_DWORD)) {
		uint32_t val;
		memcpy(&val, tokenBuf + 2, 4);
		return (int)val;
	}

	return -1;
}

/*
 * 0x0042B2CA - GetInlineInt_InitNodePool
 *
 * Static-init wrapper for one-time initialisation of the ResultNode pool
 * allocator. Omitted (CRT glue).
 */

/*
 * 0x0042B301 - ResultNode::ResultNode
 *
 * No-op constructor invoked by the pool allocator's batch
 * initialiser; the binary leaves the node uninitialised.
 */
static void
ResultNode_Constructor(ResultNode *node)
{
	USED(node);
}

/*
 * 0x0042B30C - ResultNode::Clear
 *
 * No-op called by NodePool_Push before the node returns to the
 * free list.
 */
static __attribute__((unused)) void
ResultNode_Clear(ResultNode *node)
{
	USED(node);
}

/*
 * 0x0042B317 - AllocResultNode
 *
 * Returns a fresh ResultNode from the global pool.
 */
ResultNode *
AllocResultNode(void)
{
	return NodePool_Pop(&g_NodePool);
}
/*
 * 0x0042B326 - FreeResultNode
 *
 * Returns node to the global ResultNode pool's free list.
 */
void
FreeResultNode(ResultNode *node)
{
	NodePool_Push(&g_NodePool, node);
}

/*
 * 0x0042B340 - NodePool::Init
 *
 * Initialises an empty ResultNode pool with the given batch size
 * (number of nodes allocated per refill).
 */
NodePool *
NodePool_Init(NodePool *pool, int batchSize)
{
	pool->head = NULL;
	pool->batchSize = batchSize;
	pool->flag = 0;
	VG_CREATE_POOL(pool);
	return pool;
}

/*
 * 0x0042B370 - NodePool::Pop
 *
 * Returns a ResultNode from the pool. Pops the free-list head when
 * available; otherwise allocates a batch of batchSize nodes laid
 * out as [count header][nodes...], returns node 0, and threads the
 * remaining nodes onto the free list.
 *
 * FIXED: the binary loses every batch's base pointer after using it
 * to initialize the freelist, so the underlying malloc'd block can
 * never be released. We hand the block to NodePool_TrackBlock so
 * Wombat_FreeNodePoolBlocks can free each batch for valgrind.
 *
 * FIXED: on a failed allocation the binary carries on with a null
 * batch, leaving the pool flagged allocating and running the node
 * constructor through the null pointer. We return instead.
 */
ResultNode *
NodePool_Pop(NodePool *pool)
{
	static int poolCreated;
	ResultNode *node;

	if (!poolCreated) {
		VG_CREATE_POOL(pool);
		poolCreated = 1;
	}

	if (pool->head != NULL) {
		// Pop from free list
		node = pool->head;
		VG_POOL_ALLOC(pool, node, sizeof(ResultNode));
		VG_MAKE_DEFINED(&node->next, sizeof(node->next));
		pool->head = node->next;
	} else {
		int i;
		int batchSize = pool->batchSize;
		char *block;
		ResultNode *batch;

		pool->flag = 1;

		// Binary: OperatorNew(batchSize * 0x10 + 4)
		block = (char *)OperatorNew(batchSize * sizeof(ResultNode) + sizeof(uintptr_t));
		if (block == NULL)
			return NULL;

		NodePool_TrackBlock(block);

		*(uint32_t *)block = batchSize;

		// Binary: batch = block + 4
		batch = (ResultNode *)(block + sizeof(uintptr_t));

		// The batch constructor calls a per-element constructor that is a
		// no-op - it reads pool->flag and discards it.

		pool->flag = 0;

		// Link nodes 1..batchSize-1 into free list (reverse order)
		for (i = batchSize - 1; i >= 1; i--) {
			batch[i].next = pool->head;
			pool->head = &batch[i];
		}

		// Node 0 is returned
		node = &batch[0];
		VG_POOL_ALLOC(pool, node, sizeof(ResultNode));
	}

	ResultNode_Constructor(node);

	return node;
}

/*
 * 0x0042B490 - NodePool::Push
 *
 * Pushes node onto the pool's free list.
 */
void
NodePool_Push(NodePool *pool, ResultNode *node)
{
	ResultNode_Clear(node);
	node->next = pool->head;
	pool->head = node;
	VG_POOL_FREE(pool, node);
}

/*
 * 0x0042B4C0 - NodePool::NodePool
 *
 * Default-constructs an empty pool (head NULL, batchSize 0).
 */
NodePool *
NodePool_Constructor(NodePool *pool)
{
	pool->head = NULL;
	pool->batchSize = 0;
	return pool;
}

/*
 * 0x0042B4E1 - NodePool::~NodePool
 *
 * No-op destructor.
 */
void
NodePool_Destructor(NodePool *pool)
{
	USED(pool);
}

/*
 * 0x0042B4EC - ThreadList::GetCurrent (GetCurrentExecThread)
 *
 * Returns the head exec thread (the one currently running).
 */
CExecThread *
ThreadList_GetCurrent(ThreadList *list)
{
	return list->head;
}

/*
 * 0x0042B4FC - ThreadList::Unlink (UnlinkThread)
 *
 * Removes thread from the active thread list, decrementing the
 * count and clearing thread's link pointers.
 */
void
ThreadList_Unlink(ThreadList *list, CExecThread *thread)
{
	// Check if thread is actually in this list
	if (thread->activeNext != NULL || thread->activePrev != NULL || list->head == thread) {
		list->count--;
	}

	// Unlink from doubly-linked list
	if (thread->activeNext != NULL) {
		thread->activeNext->activePrev = thread->activePrev;
	}

	if (thread->activePrev != NULL) {
		thread->activePrev->activeNext = thread->activeNext;
	} else {
		// Thread is head (no prev)
		if (list->head == thread)
			list->head = thread->activeNext;
	}

	// Clear links
	thread->activePrev = NULL;
	thread->activeNext = NULL;
}

/*
 * 0x0042B58F - ThreadList::Push (PushThread)
 *
 * Pushes thread onto the head of the active thread list.
 */
void
ThreadList_Push(ThreadList *list, CExecThread *thread)
{
	list->count++;

	thread->activeNext = list->head;
	if (list->head != NULL)
		list->head->activePrev = thread;

	list->head = thread;
	thread->activePrev = NULL;
}

/*
 * 0x0042B5DB - ThreadList::MoveToHead (MoveToHead)
 *
 * Re-links thread to the head of the active thread list.
 */
void
ThreadList_MoveToHead(ThreadList *list, CExecThread *thread)
{
	ThreadList_Unlink(list, thread);
	ThreadList_Push(list, thread);
}

/*
 * 0x0042B600 - ThreadList::Remove
 *
 * Removes thread from the active thread list.
 */
void
ThreadList_Remove(ThreadList *list, CExecThread *thread)
{
	ThreadList_Unlink(list, thread);
}

/*
 * 0x0042B619 - ThreadList::PopHead
 *
 * Unlinks the head thread from the active thread list, if any.
 */
void
ThreadList_PopHead(ThreadList *list)
{
	if (list->head != NULL)
		ThreadList_Unlink(list, list->head);
}

/*
 * 0x0042B63A - ThreadList::FinishCurrent
 *
 * Terminates the active thread (the head of g_activeThreadList).
 */
void
ThreadList_FinishCurrent(ThreadList *list, int arg)
{
	CExecThread *thread;

	thread = ThreadList_GetCurrent(&g_activeThreadList);
	ThreadList_FinishThread(list, thread, arg);
}

/*
 * 0x0042B666 - ThreadList::StopByScriptField
 *
 * Finishes every active thread whose scriptRef points to a node
 * whose entity field equals value.
 */
void
ThreadList_StopByScriptField(ThreadList *list, uintptr_t value)
{
	CExecThread *cur, *next;

	cur = list->head;
	while (cur != NULL) {
		next = cur->activeNext;
		if (cur->scriptRef != NULL) {
			ScriptAttachNode *node = (ScriptAttachNode *)cur->scriptRef;
			if ((uintptr_t)node->entity == value) {
				ThreadList_FinishThread(list, cur, 1);
			}
		}
		cur = next;
	}
}

/*
 * 0x0042B6BB - ThreadList::StopBySerial
 *
 * Finishes every active thread whose scriptRef equals value.
 */
void
ThreadList_StopBySerial(ThreadList *list, uintptr_t value)
{
	CExecThread *cur, *next;

	cur = list->head;
	while (cur != NULL) {
		next = cur->activeNext;
		if ((uintptr_t)cur->scriptRef == value) {
			ThreadList_FinishThread(list, cur, 1);
		}
		cur = next;
	}
}

/*
 * 0x0042B704 - ThreadList::DetachFromEntity
 *
 * Finishes every active thread that is running scriptName on
 * entity.
 */
void
ThreadList_DetachFromEntity(ThreadList *list, CItem *entity, CString *scriptName)
{
	CExecThread *cur, *next;
	ScriptAttachNode *ref;
	CScript *script;

	cur = list->head;
	while (cur != NULL) {
		next = cur->activeNext;
		if (cur->scriptRef != NULL) {
			ref = (ScriptAttachNode *)cur->scriptRef;
			if (ref->entity == (void *)entity) {
				script = (CScript *)ref->scriptClassPtr;
				if (strcmp(script->name, CString_GetBuffer(scriptName)) == 0) {
					ThreadList_FinishThread(list, cur, 1);
				}
			}
		}
		cur = next;
	}
}

/*
 * 0x0042B779 - ThreadList::FinishThread
 *
 * Terminates a thread: appends its return value and a zero sentinel
 * to the scope, nulls the stream, marks the thread finished, and
 * clears the script reference.
 */
void
ThreadList_FinishThread(ThreadList *list, CExecThread *thread, int unused)
{
	uint32_t retVal;
	uint32_t zero;
	const char *scriptName;
	void *ref;
	void *p;

	USED(list);
	USED(unused);

	// Dead code: get script name for debugging (never used)
	scriptName = "unknown";
	if (thread != NULL && thread->scriptRef != NULL) {
		ref = thread->scriptRef;
		p = *(void **)ref;
		if (p != NULL && *(void **)p != NULL)
			scriptName = (const char *)*(void **)p;
	}
	USED(scriptName);

	if (thread == NULL)
		return;

	retVal = (uint32_t)thread->returnVal;
	CScope_Append(&thread->scope, &retVal, 4);

	zero = 0;
	CScope_Append(&thread->scope, &zero, 4);

	thread->stream = NULL;
	thread->defaultReturn = 0;
	thread->finished = 1;
	thread->scriptRef = NULL;
}

/*
 * 0x0042B822 - GetCurrentThreadEntity
 *
 * Returns the entity hosting the currently running script thread,
 * or NULL when no thread is active.
 */
CItem *
GetCurrentThreadEntity(void)
{
	CExecThread *thread;

	thread = ThreadList_GetCurrent(&g_activeThreadList);
	return CExecThread_GetEntity(thread);
}

/*
 * 0x0042B850 - BroadcastEventToNearby
 *
 * Fires eventType (with the variadic event args) on every entity
 * within range of loc. Returns 0 as soon as any handler cancels
 * the event by returning 0; returns 1 when all handlers succeed.
 *
 * FIXED: takes down the serials first, so each entity has the event once. A
 * script may move an entity to the head of a list. The binary goes along the
 * list meanwhile, and never comes to its end when two of them do that.
 */
int
BroadcastEventToNearby(CLocation *loc, int range, int eventType, ...)
{
	int blockBuf[1024];
	CItem *entity;
	CVector serials;
	uintptr_t *serial;
	char type = 0;
	int result = 1;
	int i;
	va_list ap, ap_copy;

	CVector_Constructor(&serials, &type);
	CBlockManager_GetNearbyBlocks(&g_SpatialGrid, loc, range, blockBuf, 1024);
	for (i = 0; blockBuf[i] != -1; i++) {
		for (entity = g_SpatialGrid.cells[blockBuf[i]].itemHead; entity != NULL; entity = entity->spatialNext)
			CVector_PushBack(&serials, entity->serial);
	}

	va_start(ap, eventType);
	for (serial = (uintptr_t *)serials.begin; result != 0 && serial != (uintptr_t *)serials.end; serial++) {
		entity = CWorld_FindBySerial(g_World, (uint32_t)*serial);
		if (entity == NULL || entity->parent != NULL || CItem_IsGoing(entity))
			continue;
		if (CLocation_ChebyshevDistance(loc, CEntity_GetLocation(&entity->resourceEntity.entity)) >= range)
			continue;
		va_copy(ap_copy, ap);
		result = CWombatManager_FireTrigger_va(entity, eventType, ap_copy);
		va_end(ap_copy);
	}
	va_end(ap);
	CVector_Destructor(&serials);
	return result != 0;
}

/*
 * 0x0042B951 - DispatchEvent / ExtractEventParams
 *
 * Pulls event-specific arguments out of ap into params and returns
 * the parameter count. The parameter shape (names and types) is
 * implicit per event type - scripts don't declare them - and
 * matches what the Wombat compiler bakes into each trigger's
 * scope. See the case bodies for the per-event layouts.
 *
 * FIXED: two bugs in the trigger dispatch path. The binary does not call
 * AddParam for filter-only arguments, so the remaining parameters no longer
 * line up with the trigger's scope entries; every va_arg is stored here with
 * an `_`-prefixed name and the filter-only ones are stripped after the filter
 * switch. The binary also never frees the CList that AddParam allocates for
 * message-event (0x16) format-string arguments; LIST params are released
 * after the execution loop.
 */
static int
ExtractEventParams(int eventType, va_list ap, EventParam *params)
{
	int n = 0;

	switch (eventType) {
	case 0x17: /* use - binary: 0x0042C9B2 reads 1 obj arg */
		params[n].name = "user";
		params[n].type = WTYPE_OBJ;
		params[n].ival = va_arg(ap, uintptr_t);
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
		break;

	case 0x18: /* targetobj - binary: 0x0042CE44 reads 2 obj args */
		params[n].name = "user";
		params[n].type = WTYPE_OBJ;
		params[n].ival = va_arg(ap, uintptr_t);
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
		params[n].name = "usedon";
		params[n].type = WTYPE_OBJ;
		params[n].ival = va_arg(ap, uintptr_t);
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
		break;

	case 0x19: /* targetloc - binary: 0x0042CE83 reads obj + CLocation* + objtype */
		params[n].name = "user";
		params[n].type = WTYPE_OBJ;
		params[n].ival = va_arg(ap, uintptr_t);
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
		{
			// Binary reads CLocation* via va_arg, then memcpy 6 bytes
			CLocation *locPtr = va_arg(ap, CLocation *);
			params[n].name = "place";
			params[n].type = WTYPE_LOC;
			memcpy(&params[n].ival, locPtr, 4);
			params[n].ival2 = locPtr->z;
			params[n].sval = NULL;
			n++;
		}
		params[n].name = "objtype";
		params[n].type = WTYPE_INT;
		params[n].ival = va_arg(ap, int);
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
		break;

	case 0x00: /* speech - binary: 0x0042BAFB reads obj + string */
		params[n].name = "speaker";
		params[n].type = WTYPE_OBJ;
		params[n].ival = va_arg(ap, uintptr_t);
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
		/*
		 * Speech text available as "arg" variable in trigger scope.
		 * Binary: ParseTrigger 0x00427795 defines param name "arg";
		 * DispatchEvent 0x0042BB18 reads string, stores in param block. */
		{
			const char *text = va_arg(ap, const char *);
			params[n].name = "arg";
			params[n].type = WTYPE_STRING;
			params[n].ival = 0;
			params[n].ival2 = 0;
			params[n].sval = text;
			n++;
		}
		break;

	case 0x0E: /* time - binary: 0x0042BC23 reads 1 int arg, used only
		    * for the filter compare at 0x0042BC64 and never added as
		    * a trigger param. */
		params[n].name = "_filterValue";
		params[n].type = WTYPE_INT;
		params[n].ival = va_arg(ap, uintptr_t);
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
		break;

	case 0x0F: /* creation - binary: 0x0042D011 reads 1 obj arg
		    * (scriptInstance). Not added as a trigger param - used
		    * only for scriptArr filtering. */
		params[n].name = "_scriptInstance";
		params[n].type = WTYPE_OBJ;
		params[n].ival = va_arg(ap, uintptr_t);
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
		break;

	case 0x10: /* enterrange - binary: 0x0042D0FA reads 4 args */
	case 0x11: /* leaverange - binary: 0x0042D271 reads 4 args */
		params[n].name = "_trigPtr";
		params[n].type = WTYPE_OBJ;
		params[n].ival = va_arg(ap, uintptr_t);
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
		params[n].name = "_mob";
		params[n].type = WTYPE_OBJ;
		params[n].ival = va_arg(ap, uintptr_t);
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
		params[n].name = "_oldLoc";
		params[n].type = WTYPE_OBJ;
		params[n].ival = va_arg(ap, uintptr_t);
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
		params[n].name = "_newLoc";
		params[n].type = WTYPE_OBJ;
		params[n].ival = va_arg(ap, uintptr_t);
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
		break;

	case 0x01: /* gotattacked - binary: 0x0042CC47 reads 1 obj arg */
		params[n].name = "attacker";
		params[n].type = WTYPE_OBJ;
		params[n].ival = va_arg(ap, uintptr_t);
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
		break;

	case 0x04: /* death - binary: 0x0042CD2B reads 2 obj args */
		params[n].name = "attacker";
		params[n].type = WTYPE_OBJ;
		params[n].ival = va_arg(ap, uintptr_t);
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
		params[n].name = "corpse";
		params[n].type = WTYPE_OBJ;
		params[n].ival = va_arg(ap, uintptr_t);
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
		break;

	case 0x02: /* killedtarget - binary: 0x0042CC47 reads 1 OBJ arg */
		params[n].name = "attacker";
		params[n].type = WTYPE_OBJ;
		params[n].ival = va_arg(ap, uintptr_t);
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
		break;

	case 0x05: /* sawdeath - binary: 0x0042CD6A reads 3 OBJ args */
		params[n].name = "attacker";
		params[n].type = WTYPE_OBJ;
		params[n].ival = va_arg(ap, uintptr_t);
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
		params[n].name = "victim";
		params[n].type = WTYPE_OBJ;
		params[n].ival = va_arg(ap, uintptr_t);
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
		params[n].name = "corpse";
		params[n].type = WTYPE_OBJ;
		params[n].ival = va_arg(ap, uintptr_t);
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
		break;

	case 0x07: /* washit - binary: 0x0042CCEC reads 2 args (obj + int).
		    * Disassembly: AddParam(type=4/OBJ, arg1), AddParam(type=0/INT, arg2).
		    * Scripts reference "attacker" (obj) and "damamt" (int).
		    * Script can call intRet(newDamage) to override damage. */
		params[n].name = "attacker";
		params[n].type = WTYPE_OBJ;
		params[n].ival = va_arg(ap, uintptr_t);
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
		params[n].name = "damamt";
		params[n].type = WTYPE_INT;
		params[n].ival = va_arg(ap, uintptr_t);
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
		break;

	case 0x06: /* fightpulse - binary: 0x0042CC8B reads 1 obj arg */
		params[n].name = "target";
		params[n].type = WTYPE_OBJ;
		params[n].ival = va_arg(ap, uintptr_t);
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
		break;

	case 0x1C: /* lookedat - binary: 0x0042CA18 reads 1 obj arg */
		params[n].name = "looker";
		params[n].type = WTYPE_OBJ;
		params[n].ival = va_arg(ap, uintptr_t);
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
		break;

	case 0x1B: /* wasdropped - binary: 0x0042C9D4 reads 1 obj arg */
		params[n].name = "dropper";
		params[n].type = WTYPE_OBJ;
		params[n].ival = va_arg(ap, uintptr_t);
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
		break;

	case 0x1E: /* wasgotten - binary: 0x0042C9F6 reads 1 obj arg */
		params[n].name = "getter";
		params[n].type = WTYPE_OBJ;
		params[n].ival = va_arg(ap, uintptr_t);
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
		break;

	case 0x2C: /* equip - binary: 0x0042D470 reads 1 obj arg */
		params[n].name = "equippedon";
		params[n].type = WTYPE_OBJ;
		params[n].ival = va_arg(ap, uintptr_t);
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
		break;

	case 0x2D: /* unequip - binary: 0x0042D4B4 reads 1 obj arg */
		params[n].name = "unequippedfrom";
		params[n].type = WTYPE_OBJ;
		params[n].ival = va_arg(ap, uintptr_t);
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
		break;

	case 0x3C: /* stolenfrom - binary: 0x0042CA3A reads 1 obj arg */
		params[n].name = "stealer";
		params[n].type = WTYPE_OBJ;
		params[n].ival = va_arg(ap, uintptr_t);
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
		break;

	case 0x38: /* oortargetobj - binary: reads 2 obj args (user, usedon) */
		params[n].name = "user";
		params[n].type = WTYPE_OBJ;
		params[n].ival = va_arg(ap, uintptr_t);
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
		params[n].name = "usedon";
		params[n].type = WTYPE_OBJ;
		params[n].ival = va_arg(ap, uintptr_t);
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
		break;

	case 0x33: /* ooruse - binary: reads 1 obj arg (user) */
		params[n].name = "user";
		params[n].type = WTYPE_OBJ;
		params[n].ival = va_arg(ap, uintptr_t);
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
		break;

	case 0x2B: /* destroyed - binary: 0x0042D6A9 (no params) */
		break;

	case 0x1D: /* give - binary: 0x0042CE05 reads 2 obj args */
		params[n].name = "giver";
		params[n].type = WTYPE_OBJ;
		params[n].ival = va_arg(ap, uintptr_t);
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
		params[n].name = "givenobj";
		params[n].type = WTYPE_OBJ;
		params[n].ival = va_arg(ap, uintptr_t);
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
		break;

	case 0x16: { /* message - binary: 0x0042C286.
		    * Reads: obj sender, string msgName, string formatStr,
		    * then parses formatStr to read typed args into a list.
		    * Params: sender (OBJ), _msgName (STRING for filter),
		    * args (LIST from format string parsing).
		    * Format chars, from the 22-entry index table at 0x0042D8E4:
		    * c=LOC, i=INT, o=OBJ, q=USTRING, s=STRING, x=LIST copy.
		    * Everything else, p included, falls to the skip case. */
		const char *msgName;
		const char *fmt;
		CList *argsList;

		params[n].name = "sender";
		params[n].type = WTYPE_OBJ;
		params[n].ival = va_arg(ap, uintptr_t);
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
		msgName = va_arg(ap, const char *);
		params[n].name = "_msgName";
		params[n].type = WTYPE_STRING;
		params[n].ival = 0;
		params[n].ival2 = 0;
		params[n].sval = msgName;
		n++;
		argsList = (CList *)OperatorNew(sizeof(CList));
		if (argsList != NULL)
			CList_Constructor(argsList);
		fmt = va_arg(ap, const char *);
		if (fmt != NULL && argsList != NULL) {
			while (*fmt) {
				switch (*fmt) {
				case 'i': {
					int val = va_arg(ap, int);
					CList_Append(argsList, WTYPE_INT, (uint32_t)val);
					break;
				}
				case 'o': {
					uint32_t val = va_arg(ap, uintptr_t);
					CList_Append(argsList, WTYPE_OBJ, val);
					break;
				}
				case 's': {
					const char *sval = va_arg(ap, const char *);
					CList_Append(argsList, WTYPE_STRING, (uintptr_t)sval);
					break;
				}
				case 'q': {
					const void *wval = va_arg(ap, const void *);
					CUString *ustr = (CUString *)OperatorNew(sizeof(CUString));
					if (ustr != NULL)
						CUString_Constructor(ustr, wval);
					CList_Append(argsList, WTYPE_USTRING, (uintptr_t)ustr);
					break;
				}
				case 'c': {
					uint32_t val = va_arg(ap, uintptr_t);
					CList_Append(argsList, WTYPE_LOC, val);
					break;
				}
				case 'x': {
					CList *srcList = va_arg(ap, CList *);
					if (srcList != NULL) {
						CListNode *node = srcList->head;
						while (node != NULL) {
							CList_Append(argsList, node->typeTag, node->value);
							node = node->next;
						}
					}
					break;
				}
				default:
					break;
				}
				fmt++;
			}
		}
		params[n].name = "args";
		params[n].type = WTYPE_LIST;
		params[n].ival = (uintptr_t)argsList;
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
		break;
	}

	case 0x22: /* ishitting - binary: 0x0042CCAD reads 2 args (obj + int).
		    * Fires on weapon when it hits. Scripts use "victim" (obj) and
		    * optionally damage amount (int). */
		params[n].name = "victim";
		params[n].type = WTYPE_OBJ;
		params[n].ival = va_arg(ap, uintptr_t);
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
		params[n].name = "damamt";
		params[n].type = WTYPE_INT;
		params[n].ival = va_arg(ap, uintptr_t);
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
		break;

	case 0x43: /* mobishitting - binary: 0x0042D66F reads 2 args (obj + int).
		    * Fires on TARGET mob when hit. "victim" is attacker serial,
		    * "damage" is amount. */
		params[n].name = "victim";
		params[n].type = WTYPE_OBJ;
		params[n].ival = va_arg(ap, uintptr_t);
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
		params[n].name = "damage";
		params[n].type = WTYPE_INT;
		params[n].ival = va_arg(ap, uintptr_t);
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
		break;

	case 0x24: /* typeselected - binary: 0x0042BCD6 reads filter + 4 args.
		    * First va_arg is dialogId/menuId used for filterData matching,
		    * NOT passed to script. Remaining 4 are trigger-visible params. */
	{
		uint32_t filterVal = va_arg(ap, uintptr_t);
		params[n].name = "_filterValue";
		params[n].type = WTYPE_INT;
		params[n].ival = filterVal;
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
	}
		params[n].name = "user";
		params[n].type = WTYPE_OBJ;
		params[n].ival = va_arg(ap, uintptr_t);
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
		params[n].name = "listindex";
		params[n].type = WTYPE_INT;
		params[n].ival = va_arg(ap, int);
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
		params[n].name = "objtype";
		params[n].type = WTYPE_INT;
		params[n].ival = va_arg(ap, int);
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
		params[n].name = "objhue";
		params[n].type = WTYPE_INT;
		params[n].ival = va_arg(ap, int);
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
		break;

	case 0x0B: /* foundfood - binary: 0x0042CA7E reads 1 obj arg */
	case 0x0C: /* founddesire - binary: 0x0042CAA0 */
	case 0x0D: /* foundshelter - binary: 0x0042CAC2 */
		params[n].name = "target";
		params[n].type = WTYPE_OBJ;
		params[n].ival = va_arg(ap, uintptr_t);
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
		break;

	case 0x3A: /* textentry - binary: 0x0042CAE4 reads filter + obj + int + string */
	{
		uint32_t promptId = va_arg(ap, uintptr_t);
		params[n].name = "_filterValue";
		params[n].type = WTYPE_INT;
		params[n].ival = promptId;
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
	}
		params[n].name = "sender";
		params[n].type = WTYPE_OBJ;
		params[n].ival = va_arg(ap, uintptr_t);
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
		params[n].name = "button";
		params[n].type = WTYPE_INT;
		params[n].ival = va_arg(ap, int);
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
		{
			const char *text = va_arg(ap, const char *);
			params[n].name = "text";
			params[n].type = WTYPE_STRING;
			params[n].ival = 0;
			params[n].ival2 = 0;
			params[n].sval = text;
			n++;
		}
		break;

	case 0x25: /* hueselected - binary: 0x0042BD85 reads filter + 2 args.
		    * First va_arg is itemID used for filterData matching,
		    * NOT passed to script. Remaining 2 are trigger-visible params. */
	{
		uint32_t filterVal = va_arg(ap, uintptr_t);
		params[n].name = "_filterValue";
		params[n].type = WTYPE_INT;
		params[n].ival = filterVal;
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
	}
		params[n].name = "user";
		params[n].type = WTYPE_OBJ;
		params[n].ival = va_arg(ap, uintptr_t);
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
		params[n].name = "objhue";
		params[n].type = WTYPE_INT;
		params[n].ival = va_arg(ap, int);
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
		break;

	case 0x37: { /* genericgump - binary: 0x0042C6FB.
		     * arg1 = gumpID (filter value, not a parameter).
		     * arg2 = user serial (OBJ), arg3 = button ID (INT).
		     * arg4 and arg5 are the switch and text-entry lists; the
		     * binary allocates a fresh CList for each, hands that to
		     * AddParam, then copies the caller's nodes into it. */
		uint32_t gumpId = va_arg(ap, uintptr_t);
		int listIdx;

		params[n].name = "_filterValue";
		params[n].type = WTYPE_INT;
		params[n].ival = gumpId;
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;

		params[n].name = "user";
		params[n].type = WTYPE_OBJ;
		params[n].ival = va_arg(ap, uintptr_t);
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
		params[n].name = "closeId";
		params[n].type = WTYPE_INT;
		params[n].ival = va_arg(ap, int);
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;

		for (listIdx = 0; listIdx < 2; listIdx++) {
			CList *copy = (CList *)OperatorNew(sizeof(CList));
			CList *src;
			CListNode *node;

			if (copy != NULL)
				CList_Constructor(copy);

			params[n].name = (listIdx == 0) ? "selectList" : "entryList";
			params[n].type = WTYPE_LIST;
			params[n].ival = (uintptr_t)copy;
			params[n].ival2 = 0;
			params[n].sval = NULL;
			n++;

			src = va_arg(ap, CList *);
			if (src != NULL && copy != NULL) {
				for (node = src->head; node != NULL; node = node->next)
					CList_Append(copy, node->typeTag, node->value);
			}
		}
		break;
	}

	case 0x44: /* famechanged - binary: events >= 0x44 are beyond jump table,
		    * DispatchEvent skips to script loop with no params. */
	case 0x45: /* karmachanged */
	case 0x46: /* murdercountchanged */
		// No parameters - these events fire with no trigger variables.
		break;

	case 0x1F: /* pathfound - binary: 0x0042C001 reads 1 int arg (filter).
		    * Used only for filterData matching, no AddParam. */
	case 0x20: /* pathnotfound - binary: 0x0042C0D8 reads 1 int arg (filter).
		    * Used only for filterData matching, no AddParam. */
		params[n].name = "_filterValue";
		params[n].type = WTYPE_INT;
		params[n].ival = va_arg(ap, int);
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
		break;

	case 0x21: /* callback - binary: 0x0042C1AF reads 1 int arg (callback ID).
		    * Used only for filterData matching, no AddParam. */
		params[n].name = "_callbackId";
		params[n].type = WTYPE_INT;
		params[n].ival = va_arg(ap, int);
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
		break;

	case 0x3D: /* objaccess - binary: 0x0042BF06 reads int filter + 2 obj args.
		    * Filter value (sub-type) is matched against trigger filterData.
		    * Sub-types: 4=drop-into, 5=pickup-from, 7=drop-into-alt,
		    *            8=container-open, 9=snooping. */
	{
		int filterVal = va_arg(ap, int);
		params[n].name = "_filterValue";
		params[n].type = WTYPE_INT;
		params[n].ival = filterVal;
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
	}
		params[n].name = "user";
		params[n].type = WTYPE_OBJ;
		params[n].ival = va_arg(ap, uintptr_t);
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
		params[n].name = "usedon";
		params[n].type = WTYPE_OBJ;
		params[n].ival = va_arg(ap, uintptr_t);
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
		break;

	case 0x3B: /* shop - binary: 0x0042D576 reads 1 int arg */
		params[n].name = "func";
		params[n].type = WTYPE_INT;
		params[n].ival = va_arg(ap, int);
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
		break;

	case 0x42: /* canbuy - binary: 0x0042D616 reads 2 obj + 1 int args */
		params[n].name = "buyer";
		params[n].type = WTYPE_OBJ;
		params[n].ival = va_arg(ap, uintptr_t);
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
		params[n].name = "seller";
		params[n].type = WTYPE_OBJ;
		params[n].ival = va_arg(ap, uintptr_t);
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
		params[n].name = "quantity";
		params[n].type = WTYPE_INT;
		params[n].ival = va_arg(ap, int);
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
		break;

	case 0x23: /* convofunc - binary: 0x0042CEEB reads string filter + obj + string.
		    * 1st va_arg = function name (strcmp filter, NOT AddParam).
		    * 2nd va_arg = talker serial (AddParam type=4/OBJ).
		    * 3rd va_arg = arg string (AddParam type=1/STRING). */
	{
		const char *funcName = va_arg(ap, const char *);
		params[n].name = "_funcName";
		params[n].type = WTYPE_STRING;
		params[n].ival = 0;
		params[n].ival2 = 0;
		params[n].sval = funcName;
		n++;
	}
		params[n].name = "talker";
		params[n].type = WTYPE_OBJ;
		params[n].ival = va_arg(ap, uintptr_t);
		params[n].ival2 = 0;
		params[n].sval = NULL;
		n++;
		{
			const char *text = va_arg(ap, const char *);
			params[n].name = "arg";
			params[n].type = WTYPE_STRING;
			params[n].ival = 0;
			params[n].ival2 = 0;
			params[n].sval = text;
			n++;
		}
		break;

	default:
		/*
		 * Table-driven fallback for events with only OBJ/INT params.
		 * Binary dispatch jump table at 0x0042D7B8 reads params matching
		 * g_TriggerParamTable. Events with STRING (1), LOC (3), or
		 * LIST (5) params must have explicit cases above. */
		if (eventType >= 0 && eventType < TRIGGER_EVENT_COUNT) {
			int i;
			for (i = 0; i < g_TriggerParamTable[eventType].count; i++) {
				int typeId = g_TriggerParamTable[eventType].params[i].typeId;
				params[n].name = g_TriggerParamTable[eventType].params[i].name;
				params[n].ival2 = 0;
				params[n].sval = NULL;
				if (typeId == 4) { /* OBJ */
					params[n].type = WTYPE_OBJ;
					params[n].ival = va_arg(ap, uintptr_t);
				} else if (typeId == 0) { /* INT */
					params[n].type = WTYPE_INT;
					params[n].ival = va_arg(ap, int);
				} else {
					break; /* STRING/LOC/LIST: needs explicit case */
				}
				n++;
			}
		}
		break;
	}

	return n;
}

/*
 * 0x0042B951 - DispatchEvent
 *
 * Fires eventType on entity, walking every attached script and
 * running its matching triggers. Speech, message, convofunc,
 * enter/leave-range and a handful of integer-filter events filter
 * the trigger set against filterData before execution. Recursion
 * is capped at 0x40. Returns 0 when a handler consumed the event,
 * 1 otherwise.
 *
 * FIXED: ExtractEventParams stores filter-only args with '_'-
 * prefixed names so the filter switch can read them; we strip
 * those out before invoking each trigger so the remaining params
 * align with the trigger's scope.
 *
 * FIXED: The binary leaks the CList allocated for message event
 * (0x16) format-string args; we free LIST params after the loop.
 *
 * FIXED: answers 0 when a script has deleted entity, also one that has called
 * setDefaultReturn(1) before, since callers go on with entity at a 1. A message
 * keeps its answer, which messageret hands to the script that has sent it. The
 * other scripts of entity are skipped then, as those that have been detached.
 */
static int
DispatchEvent(CItem *entity, int eventType, va_list ap)
{
	CVector scriptVec, trigVec;
	uint32_t serial;
	int numTriggers;
	int i, matchCount;
	EventParam params[MAX_EVENT_PARAMS];
	int numParams;
	uintptr_t *scriptArr;
	uintptr_t *trigArr;
	int result;

	if (entity == NULL)
		return 1;
	serial = entity->serial;

	if (g_ScriptRecursionDepth > 0x40) {
		char buf[512];
		const char *str1 = "";
		const char *str2 = "";
		// The binary dereferences the list head unguarded; a
		// recursion depth above 0x40 means there is a thread there.
		CExecThread *cur = g_activeThreadList.head;

		if (cur != NULL) {
			if (cur->scriptRef != NULL) {
				const char **pp = (const char **)cur->scriptRef;
				if (*pp != NULL)
					str2 = *(const char **)*pp;
			}
			if (cur->globalNext != NULL && cur->globalNext->scriptRef != NULL) {
				const char **pp = (const char **)cur->globalNext->scriptRef;
				if (*pp != NULL)
					str1 = *(const char **)*pp;
			}
		}
		sprintf(buf, "Too many recursive thread calls [%s, %s]", str2, str1);
		EventLogger_Log(&g_EventLogger, 0, 0, 0, "", "wombat", "error", buf);
		return 1;
	}

	if (eventType < 0 || eventType >= TRIGGER_EVENT_COUNT)
		return 1;

	CVector_Constructor(&scriptVec, "");
	CVector_Constructor(&trigVec, "");

	numTriggers = CWombatManager_GetScriptsForObj(entity, &scriptVec, &trigVec, eventType);

	if (numTriggers > 0x40)
		numTriggers = 0x40;

	if (numTriggers == 0) {
		CVector_Destructor(&scriptVec);
		CVector_Destructor(&trigVec);
		return 1;
	}

	memset(params, 0, sizeof(params));
	numParams = ExtractEventParams(eventType, ap, params);

	g_ScriptRecursionDepth++;

	scriptArr = (uintptr_t *)scriptVec.begin;
	trigArr = (uintptr_t *)trigVec.begin;

	// Binary: per-event filterData matching inside switch cases.
	// Each case compacts matching triggers to front and updates numTriggers.
	switch (eventType) {
	case 0: {
		// CStringMatcher_Match includes when filterData is NULL (returns 0 = no match).
		const char *text = NULL;
		for (i = 0; i < numParams; i++) {
			if (params[i].type == WTYPE_STRING && params[i].sval != NULL) {
				text = params[i].sval;
				break;
			}
		}
		matchCount = 0;
		for (i = 0; i < numTriggers; i++) {
			CTrigger *btrig = (CTrigger *)trigArr[i];
			int m = CStringMatcher_Match(&g_StringMatcher, text, (const char *)btrig->filterData);
			if (m) {
				if (matchCount < i) {
					scriptArr[matchCount] = scriptArr[i];
					trigArr[matchCount] = trigArr[i];
				}
				matchCount++;
			}
		}
		numTriggers = matchCount;
		break;
	}
	case 22: {
		const char *text = NULL;
		for (i = 0; i < numParams; i++) {
			if (params[i].type == WTYPE_STRING && params[i].sval != NULL) {
				text = params[i].sval;
				break;
			}
		}
		matchCount = 0;
		for (i = 0; i < numTriggers; i++) {
			CTrigger *btrig = (CTrigger *)trigArr[i];
			if (btrig->filterData != NULL && text != NULL && strcmp((const char *)btrig->filterData, text) == 0) {
				if (matchCount < i) {
					scriptArr[matchCount] = scriptArr[i];
					trigArr[matchCount] = trigArr[i];
				}
				matchCount++;
			}
		}
		numTriggers = matchCount;
		break;
	}
	case 14: {
		// 0x0E (time). The filter block has no back edge: it examines
		// trigger 0, and whether or not the filter matches it falls
		// through to the code that sets the count to one. The comparison
		// is computed and then ignored, so only the first trigger runs.
		numTriggers = (numTriggers > 0) ? 1 : 0;
		break;
	}
	// 0x1F, 0x20 and 0x21 keep every match and compact the arrays, ending
	// with numTriggers set to the match count.
	case 31:
	case 32:
	case 33: {
		int filterValue = 0;
		for (i = 0; i < numParams; i++) {
			if (params[i].name != NULL && params[i].name[0] == '_') {
				filterValue = (int)params[i].ival;
				break;
			}
		}
		matchCount = 0;
		for (i = 0; i < numTriggers; i++) {
			CTrigger *btrig = (CTrigger *)trigArr[i];
			if ((int)(intptr_t)btrig->filterData == filterValue) {
				if (matchCount < i) {
					scriptArr[matchCount] = scriptArr[i];
					trigArr[matchCount] = trigArr[i];
				}
				matchCount++;
			}
		}
		numTriggers = matchCount;
		break;
	}
	// 0x24, 0x25, 0x37, 0x3A and 0x3D stop at the first match instead: the
	// binary breaks out of the loop after copying [i] to [0], and the count
	// becomes the boolean `i < numTriggers`. Only the first matching
	// trigger runs.
	case 36:
	case 37:
	case 55:
	case 58:
	case 61: {
		int filterValue = 0;
		for (i = 0; i < numParams; i++) {
			if (params[i].name != NULL && params[i].name[0] == '_') {
				filterValue = (int)params[i].ival;
				break;
			}
		}
		for (i = 0; i < numTriggers; i++) {
			CTrigger *btrig = (CTrigger *)trigArr[i];
			if ((int)(intptr_t)btrig->filterData == filterValue) {
				scriptArr[0] = scriptArr[i];
				trigArr[0] = trigArr[i];
				break;
			}
		}
		numTriggers = (i < numTriggers) ? 1 : 0;
		break;
	}
	case 35: {
		const char *text = NULL;
		for (i = 0; i < numParams; i++) {
			if (params[i].type == WTYPE_STRING && params[i].sval != NULL) {
				text = params[i].sval;
				break;
			}
		}
		matchCount = 0;
		for (i = 0; i < numTriggers; i++) {
			CTrigger *btrig = (CTrigger *)trigArr[i];
			if (btrig->filterData != NULL && text != NULL && strcmp((const char *)btrig->filterData, text) == 0) {
				scriptArr[0] = scriptArr[i];
				trigArr[0] = trigArr[i];
				matchCount = 1;
				break;
			}
		}
		numTriggers = matchCount;
		break;
	}
	case 0x0F: {
		uintptr_t scriptInstance = 0;
		for (i = 0; i < numParams; i++) {
			if (params[i].name != NULL && strcmp(params[i].name, "_scriptInstance") == 0) {
				scriptInstance = (uintptr_t)params[i].ival;
				break;
			}
		}
		matchCount = 0;
		for (i = 0; i < numTriggers; i++) {
			if (scriptArr[i] == scriptInstance) {
				if (matchCount < i) {
					scriptArr[matchCount] = scriptArr[i];
					trigArr[matchCount] = trigArr[i];
				}
				matchCount++;
			}
		}
		numTriggers = matchCount;
		break;
	}
	case 0x10: {
		CTrigger *trigPtr = NULL;
		CItem *rangeMob = NULL;
		CLocation *rangeOldLoc = NULL;
		CLocation *rangeNewLoc = NULL;
		CLocation *entityLoc;
		int oldDist, newDist, range;

		for (i = 0; i < numParams; i++) {
			if (params[i].name == NULL)
				continue;
			if (strcmp(params[i].name, "_trigPtr") == 0)
				trigPtr = (CTrigger *)(uintptr_t)params[i].ival;
			else if (strcmp(params[i].name, "_mob") == 0)
				rangeMob = (CItem *)(uintptr_t)params[i].ival;
			else if (strcmp(params[i].name, "_oldLoc") == 0)
				rangeOldLoc = (CLocation *)(uintptr_t)params[i].ival;
			else if (strcmp(params[i].name, "_newLoc") == 0)
				rangeNewLoc = (CLocation *)(uintptr_t)params[i].ival;
		}
		if (trigPtr == NULL || rangeMob == NULL || rangeOldLoc == NULL || rangeNewLoc == NULL) {
			numTriggers = 0;
			break;
		}
		range = (int)(intptr_t)trigPtr->filterData;
		entityLoc = CEntity_GetLocation(&entity->resourceEntity.entity);
		oldDist = CLocation_ChebyshevDistance(rangeOldLoc, entityLoc);
#ifdef DEBUG_SPEECH
		fprintf(stderr,
		        "ENTERRANGE: entity=0x%08X at (%d,%d,%d) "
		        "range=%d oldDist=%d\n",
		        entity->serial, (int)(int16_t)entityLoc->x, (int)(int16_t)entityLoc->y, (int)(int16_t)entityLoc->z, range, oldDist);
#endif
		if (oldDist <= range) {
			numTriggers = 0;
			break;
		}
		newDist = CLocation_ChebyshevDistance(rangeNewLoc, entityLoc);
#ifdef DEBUG_SPEECH
		fprintf(stderr, "ENTERRANGE: newDist=%d -> %s\n", newDist, newDist <= range ? "PASS" : "FAIL");
#endif
		if (newDist > range) {
			numTriggers = 0;
			break;
		}
		numParams = 0;
		params[0].name = "target";
		params[0].type = WTYPE_OBJ;
		params[0].ival = rangeMob->serial;
		params[0].ival2 = 0;
		params[0].sval = NULL;
		numParams = 1;
		// The binary copies the match down to slot 0 rather than swapping;
		// slot i keeps its own value, which nothing reads once the count
		// drops to one.
		for (i = 0; i < numTriggers; i++) {
			if ((CTrigger *)trigArr[i] == trigPtr) {
				if (i > 0) {
					trigArr[0] = (uintptr_t)trigPtr;
					scriptArr[0] = scriptArr[i];
				}
				break;
			}
		}
		if (i == numTriggers)
			numTriggers = 0;
		else
			numTriggers = 1;
		break;
	}
	case 0x11: {
		CTrigger *trigPtr = NULL;
		CItem *rangeMob = NULL;
		CLocation *rangeOldLoc = NULL;
		CLocation *rangeNewLoc = NULL;
		CLocation *entityLoc;
		int oldDist, newDist, range;

		for (i = 0; i < numParams; i++) {
			if (params[i].name == NULL)
				continue;
			if (strcmp(params[i].name, "_trigPtr") == 0)
				trigPtr = (CTrigger *)(uintptr_t)params[i].ival;
			else if (strcmp(params[i].name, "_mob") == 0)
				rangeMob = (CItem *)(uintptr_t)params[i].ival;
			else if (strcmp(params[i].name, "_oldLoc") == 0)
				rangeOldLoc = (CLocation *)(uintptr_t)params[i].ival;
			else if (strcmp(params[i].name, "_newLoc") == 0)
				rangeNewLoc = (CLocation *)(uintptr_t)params[i].ival;
		}
		if (trigPtr == NULL || rangeMob == NULL || rangeOldLoc == NULL || rangeNewLoc == NULL) {
			numTriggers = 0;
			break;
		}
		range = (int)(intptr_t)trigPtr->filterData;
		entityLoc = CEntity_GetLocation(&entity->resourceEntity.entity);
		oldDist = CLocation_ChebyshevDistance(rangeOldLoc, entityLoc);
		if (oldDist > range) {
			numTriggers = 0;
			break;
		}
		newDist = CLocation_ChebyshevDistance(rangeNewLoc, entityLoc);
		if (newDist <= range) {
			numTriggers = 0;
			break;
		}
		numParams = 0;
		params[0].name = "target";
		params[0].type = WTYPE_OBJ;
		params[0].ival = rangeMob->serial;
		params[0].ival2 = 0;
		params[0].sval = NULL;
		numParams = 1;
		// The binary copies the match down to slot 0 rather than swapping;
		// slot i keeps its own value, which nothing reads once the count
		// drops to one.
		for (i = 0; i < numTriggers; i++) {
			if ((CTrigger *)trigArr[i] == trigPtr) {
				if (i > 0) {
					trigArr[0] = (uintptr_t)trigPtr;
					scriptArr[0] = scriptArr[i];
				}
				break;
			}
		}
		if (i == numTriggers)
			numTriggers = 0;
		else
			numTriggers = 1;
		break;
	}
	default:
		// All other events: no filterData matching in the binary.
		// All triggers pass through to the execution loop.
		break;
	}

	// The binary reads some event va_args only for filterData matching
	// and never passes them to AddParam. Our ExtractEventParams
	// stores them with '_'-prefixed names (_scriptInstance, _callbackId,
	// _filterValue, _msgName, _funcName). Strip them so the remaining
	// real params align correctly with trigger scope entries.
	{
		int dst = 0;
		for (i = 0; i < numParams; i++) {
			if (params[i].name != NULL && params[i].name[0] == '_')
				continue;
			if (dst != i)
				params[dst] = params[i];
			dst++;
		}
		numParams = dst;
	}

	result = 1;
#ifdef DEBUG_SPEECH
	fprintf(stderr, "DISPATCH: event=0x%02X entity=0x%08X numTriggers=%d numParams=%d\n", eventType, entity->serial, numTriggers, numParams);
	for (i = 0; i < numParams; i++)
		fprintf(stderr, "  param[%d]: name=%s type=%d ival=0x%X\n", i, params[i].name ? params[i].name : "(null)", params[i].type, (unsigned)params[i].ival);
#endif

	// Build binary-format EventParamBlock from EventParam array
	{
		EventParamBlock pb;
		EventParamBlock_Constructor(&pb);

		// Find the trigger scope from the first trigger to determine
		// entry types for param conversion
		if (numTriggers > 0 && trigArr[0] != 0) {
			CTrigger *firstTrig = (CTrigger *)trigArr[0];
			if (firstTrig->scope != NULL)
				EventParamBlock_BuildFromEventParams(&pb, params, numParams, firstTrig->scope);
		}

		for (i = 0; i < numTriggers; i++) {
			ScriptAttachNode *script = (ScriptAttachNode *)scriptArr[i];
			if ((uintptr_t)script->memberScope == 0xABCD || CItem_IsGoing(entity)) {
#ifdef DEBUG_SPEECH
				fprintf(stderr, "DISPATCH: trigger %d SKIP (marker 0xABCD)\n", i);
#endif
				continue;
			}

#ifdef DEBUG_SPEECH
			fprintf(stderr, "DISPATCH: trigger %d ExecuteTrigger...\n", i);
#endif
			result = ExecuteTrigger((void *)scriptArr[i], (CTrigger *)trigArr[i], &pb);
#ifdef DEBUG_SPEECH
			fprintf(stderr, "DISPATCH: trigger %d result=%d\n", i, result);
#endif

			if (result == 0)
				break;
		}

		// EventParamBlock dtor handles cleanup of tracked STRING/LIST objects
		EventParamBlock_Destructor(&pb);
	}

	// Free any CList that ExtractEventParams allocated (the "message"
	// event's args list) but that the param block did not take ownership
	// of - e.g. no trigger matched, the trigger scope had no list entry,
	// or BuildFromEventParams was skipped entirely. Consumed lists have
	// ival zeroed by BuildFromEventParams, so this never double-frees.
	for (i = 0; i < numParams; i++) {
		if (params[i].type == WTYPE_LIST && params[i].ival != 0)
			CList_ScalarDelete((CList *)params[i].ival, 1);
	}

	g_ScriptRecursionDepth--;
	CVector_Destructor(&scriptVec);
	CVector_Destructor(&trigVec);
	if (result != 0 && eventType != Message && (CWorld_FindBySerial(g_World, serial) != entity || CItem_IsGoing(entity)))
		return 0;
	return result;
}

/*
 * 0x0042B951 - DispatchEvent (va_list entry point)
 *
 * Non-variadic version that takes an existing va_list.
 * Used by Entity_ExecuteEvent to forward the caller's va_list
 * directly, matching the binary's architecture where
 * Entity_ExecuteEvent (0x0042B92F) passes entity pointer and
 * &first_vararg to DispatchEvent (0x0042B951).
 */
int
CWombatManager_FireTrigger_va(CItem *entity, int eventType, va_list ap)
{
	return DispatchEvent(entity, eventType, ap);
}

/*
 * Custom - milliseconds
 *
 * Returns the time, from a clock that takes a few nanoseconds to read.
 */
static long
milliseconds(void)
{
	struct timespec now;

	clock_gettime(CLOCK_MONOTONIC_COARSE, &now);
	return now.tv_sec * 1000L + now.tv_nsec / 1000000;
}

/*
 * Custom - memoryInUse
 *
 * Returns the memory that the server has from the system, in KB, or 0 where the
 * system does not tell.
 */
static long
memoryInUse(void)
{
	long size, resident;
	FILE *fp = fopen("/proc/self/statm", "r");

	if (fp == NULL)
		return 0;
	if (fscanf(fp, "%ld %ld", &size, &resident) != 2)
		resident = 0;
	fclose(fp);
	return resident * (sysconf(_SC_PAGESIZE) / 1024);
}

/*
 * Custom - goesTooFar
 *
 * Tells after a step of a run what it has too much of: more processor time than
 * seconds, or memory. Returns NULL for neither. It looks once in a millisecond,
 * since a text that doubles with each step takes all memory within a few dozen.
 * A run in which another one has gone too far counts from the end of that.
 */
static const char *
goesTooFar(struct run *run, int seconds)
{
	struct timespec now;
	long look = milliseconds();
	long memory;

	if (look == run->look)
		return NULL;
	run->look = look;
	clock_gettime(CLOCK_THREAD_CPUTIME_ID, &now);
	memory = memoryInUse();
	if (run->ended != g_endedRuns) {
		run->ended = g_endedRuns;
		run->start = now.tv_sec;
		run->memory = memory;
	}
	if (now.tv_sec - run->start > seconds)
		return "goes on for ever";
	if (memory - run->memory > SCRIPT_KILOBYTES)
		return "takes too much memory";
	return NULL;
}

/*
 * Custom - ownerOf
 *
 * Returns the script whose file has the trigger: script itself, or one that it
 * inherits from.
 */
static const CScript *
ownerOf(const CScript *script, const CTrigger *trigger)
{
	const CTrigger *t;

	while (script->parent != NULL) {
		t = script->parent->trigHandlers[trigger->eventIndex];
		while (t != NULL && t != trigger)
			t = t->next;
		if (t == NULL)
			break;
		script = script->parent;
	}
	return script;
}

/*
 * Custom - nameFiles
 *
 * Appends to buf the file of owner, those of the scripts between the two, and
 * that of script, which inherits from all of them: the order in which they are
 * to be loaded.
 */
static void
nameFiles(char *buf, size_t size, const CScript *owner, const CScript *script)
{
	size_t n;

	if (script != owner) {
		nameFiles(buf, size, owner, script->parent);
		n = strlen(buf);
		snprintf(buf + n, size - n, " and then ");
	}
	n = strlen(buf);
	snprintf(buf + n, size - n, "scripts/%s.m", script->name);
}

/*
 * Custom - endRun
 *
 * Ends a run of trigger by script that went too far, and logs that. The script
 * loses the trigger, which a timer or another run may start again and again, but
 * a player in editing mode keeps it. The updates come back that the run has held
 * back.
 */
static void
endRun(CScript *script, const CTrigger *trigger, const char *fault, int isEditing, int heldBack)
{
	const CScript *owner = ownerOf(script, trigger);
	const char *event = g_TriggerEventNames[trigger->eventIndex];
	char files[512] = "", what[640];

	g_endedRuns++;
	if (isEditing) {
		snprintf(what, sizeof(what), "%s, and is ended", fault);
	} else if (owner == script) {
		snprintf(what, sizeof(what), "%s, and has no trigger %s until it is loaded again", fault, event);
	} else {
		nameFiles(files, sizeof(files), owner, script);
		snprintf(what, sizeof(what), "%s, and has no trigger %s until %s are loaded again", fault, event, files);
	}
	if (!isEditing)
		switchOff(script, trigger);
	logScript(script->name, "error", what);
	while (g_UpdatesSuppressCount > heldBack)
		World_RestoreUpdates();
}

/*
 * 0x0042D8FA - ExecuteTrigger
 *
 * Runs one trigger:
 *   1. Read the trigger scope from CTrigger->scope.
 *   2. Allocate and construct a CExecThread.
 *   3. memcpy the param block data into the scope.
 *   4. For scope entries past the param data, copy-construct empty
 *      CString/CUString/CList from globals.
 *   5. Append a 4-byte zero sentinel to the scope.
 *   6. Run the TreeEvaluator loop.
 *   7. Destroy the scope locals and ScalarDelete the thread.
 *
 * FIXED: ends a script after SCRIPT_SECONDS of processor time in one go, or
 * when it takes more memory than SCRIPT_KILOBYTES. The binary stands still with
 * a script that goes on for ever, or runs out of memory, since a script keeps
 * each text that it makes up to its end. One that a packet of a player in
 * editing mode sets off on that player has EDITOR_SECONDS, and so has one that
 * holds back the updates, since destroyarea.m and build.m go over each tile of
 * an area.
 */
int
ExecuteTrigger(ScriptAttachNode *scriptNode, CTrigger *trigger, EventParamBlock *paramBlock)
{
	CFuncScope *trigScope;
	CNamedScopeEntry *entries;
	CExecThread *thread;
	CItem *thing = scriptNode->entity;
	CScript *script = *(CScript **)scriptNode; // a step may take the node
	int isEditing = g_ScriptRecursionDepth == 1 && thing == (CItem *)g_ActingPlayer && CPlayer_IsEditing((CPlayer *)thing);
	int seconds = isEditing ? EDITOR_SECONDS : SCRIPT_SECONDS;
	int heldBack = g_UpdatesSuppressCount;
	struct run run = { milliseconds(), g_endedRuns - 1, 0, 0 };
	const char *fault;
	int result;
	int i;
	uintptr_t zero;
	void *strObj;
	void *ustrObj;
	void *listObj;

	trigScope = trigger->scope;
	entries = (CNamedScopeEntry *)trigScope->namedScope.entries;

	thread = (CExecThread *)OperatorNew(sizeof(CExecThread));
	if (thread != NULL)
		CExecThread_Constructor(thread, trigScope, scriptNode);

	if (paramBlock->byteCount != 0) {
		memcpy(thread->scope.data, paramBlock->data, paramBlock->byteCount);
	}

	if ((int)paramBlock->byteCount >= trigScope->namedScope.totalSize)
		goto skip_init;

	i = 0;
	while (entries[i].offset != (int)paramBlock->byteCount)
		i++;

	// Allocate empty objects for locals beyond the param block
	for (; i < trigScope->namedScope.count; i++) {
		int typeId = entries[i].typeId;
		switch (typeId) {
		case WTYPE_STRING: {
			CString *str = (CString *)OperatorNew(sizeof(CString));
			if (str != NULL)
				CString_CopyConstructor(str, &g_EmptyCString);
			strObj = str;
			memcpy(thread->scope.data + entries[i].offset, &strObj, sizeof(void *));
			break;
		}
		case WTYPE_USTRING: {
			CUString *ustr = (CUString *)OperatorNew(sizeof(CUString));
			if (ustr != NULL)
				CUString_CopyConstructor(ustr, &g_EmptyCUString);
			ustrObj = ustr;
			memcpy(thread->scope.data + entries[i].offset, &ustrObj, sizeof(void *));
			break;
		}
		case WTYPE_LIST: {
			CList *list = (CList *)OperatorNew(sizeof(CList));
			if (list != NULL)
				CList_Constructor(list);
			listObj = list;
			memcpy(thread->scope.data + entries[i].offset, &listObj, sizeof(void *));
			break;
		}
		}
	}

skip_init:
	zero = 0;
	CScope_Append(&thread->scope, &zero, sizeof(void *));

	do {
		if (ThreadList_GetCurrent(&g_activeThreadList) != thread)
			ThreadList_MoveToHead(&g_activeThreadList, thread);
		result = TreeEvaluator(thread);
		if (g_UpdatesSuppressCount > heldBack)
			seconds = EDITOR_SECONDS;
		fault = goesTooFar(&run, seconds);
	} while (result != 0 && fault == NULL);
	if (result != 0)
		endRun(script, trigger, fault, isEditing, heldBack);

	ThreadList_Remove(&g_activeThreadList, thread);
	result = thread->returnVal;

	if ((int)paramBlock->byteCount >= trigScope->namedScope.totalSize)
		goto skip_cleanup;

	i = 0;
	while (entries[i].offset != (int)paramBlock->byteCount)
		i++;

	// Cleanup loop - destroy locals
	for (; i < trigScope->namedScope.count; i++) {
		int typeId = entries[i].typeId;
		switch (typeId) {
		case WTYPE_STRING:
			memcpy(&strObj, thread->scope.data + entries[i].offset, sizeof(void *));
			if (strObj != NULL)
				CString_ScalarDelete((CString *)strObj, 1);
			break;
		case WTYPE_USTRING:
			memcpy(&ustrObj, thread->scope.data + entries[i].offset, sizeof(void *));
			if (ustrObj != NULL)
				CUString_ScalarDelete((CUString *)ustrObj, 1);
			break;
		case WTYPE_LIST:
			memcpy(&listObj, thread->scope.data + entries[i].offset, sizeof(void *));
			if (listObj != NULL)
				CList_ScalarDelete((CList *)listObj, 1);
			break;
		}
	}

skip_cleanup:
	if (thread != NULL)
		CExecThread_ScalarDelete(thread, 1);
#ifdef __GLIBC__
	if (fault != NULL) // The next run would take its bound from this memory.
		malloc_trim(0);
#endif

	return result;
}

/*
 * 0x0042DD90 - EventParamBlock constructor
 *
 * Initializes byteCount to 0 and constructs three CVector tracking
 * vectors for STRING, USTRING, and LIST heap objects.
 */
void
EventParamBlock_Constructor(EventParamBlock *pb)
{
	pb->byteCount = 0;
	CVector_Constructor(&pb->stringVec, "");
	CVector_Constructor(&pb->ustringVec, "");
	CVector_Constructor(&pb->listVec, "");
}

/*
 * 0x0042DE10 - EventParamBlock destructor
 *
 * Iterates string and list tracking vectors, calling ScalarDelete on
 * each tracked object. Destroys all three CVector objects.
 */
void
EventParamBlock_Destructor(EventParamBlock *pb)
{
	int i, count;
	uintptr_t *base;

	// Destroy tracked CString objects
	count = CVector_GetCount(&pb->stringVec);
	base = (uintptr_t *)pb->stringVec.begin;
	for (i = 0; i < count; i++) {
		CString *str = (CString *)base[i];
		if (str != NULL)
			CString_ScalarDelete(str, 1);
	}

	// Destroy tracked CList objects
	count = CVector_GetCount(&pb->listVec);
	base = (uintptr_t *)pb->listVec.begin;
	for (i = 0; i < count; i++) {
		CList *list = (CList *)base[i];
		if (list != NULL)
			CList_ScalarDelete(list, 1);
	}

	CVector_Destructor(&pb->listVec);
	CVector_Destructor(&pb->ustringVec);
	CVector_Destructor(&pb->stringVec);
}

/*
 * 0x0042DF40 - EventParamBlock::AddParam
 *
 * Appends a typed value to the param block's data buffer.
 * STRING/USTRING/LIST values are tracked in their respective vectors
 * for cleanup by the destructor.
 */
void
EventParamBlock_AddParam(EventParamBlock *pb, int type, uintptr_t value)
{
	int size;

	switch (type) {
	case WTYPE_INT:
	case WTYPE_OBJ: {
		// Widened to sizeof(void*) to match scope variable layout on 64-bit
		uintptr_t v = value;
		memcpy(pb->data + pb->byteCount, &v, sizeof(void *));
		pb->byteCount += sizeof(void *);
		break;
	}
	case WTYPE_STRING: {
		// Heap-allocate CString via copy ctor from const char*
		CString *str = (CString *)OperatorNew(sizeof(CString));
		if (str != NULL)
			CString_Constructor(str, (const char *)value);
		CVector_PushBack(&pb->stringVec, (uintptr_t)str);
		memcpy(pb->data + pb->byteCount, &str, sizeof(void *));
		pb->byteCount += sizeof(void *);
		break;
	}
	case WTYPE_USTRING: {
		// Heap-allocate CUString via copy ctor
		CUString *ustr = (CUString *)OperatorNew(sizeof(CUString));
		if (ustr != NULL)
			CUString_CopyConstructor(ustr, (CUString *)value);
		CVector_PushBack(&pb->ustringVec, (uintptr_t)ustr);
		memcpy(pb->data + pb->byteCount, &ustr, sizeof(void *));
		pb->byteCount += sizeof(void *);
		break;
	}
	case WTYPE_LIST: {
		// Track CList pointer
		CList *list = (CList *)value;
		CVector_PushBack(&pb->listVec, (uintptr_t)list);
		memcpy(pb->data + pb->byteCount, &list, sizeof(void *));
		pb->byteCount += sizeof(void *);
		break;
	}
	default:
		// Generic: use type descriptor table for size. Here value is
		// a pointer to the bytes to copy, not the value itself as in
		// the INT/OBJ arm. WTYPE_LOC (6 bytes) is the only type the
		// jump table routes here with a nonzero size.
		size = g_WombatTypeSizes[type];
		memcpy(pb->data + pb->byteCount, (const void *)value, (size_t)size);
		pb->byteCount += (size + 3) & ~3;
		break;
	}
}

/*
 * Custom - WombatCompile_DestroyPools
 *
 * Server-shutdown cleanup. Walks the global ResultNode freelist
 * marking each node defined so valgrind can read its next pointer,
 * then ends pool tracking. The VG_* macros are no-ops when
 * VALGRIND is not defined.
 */
void
WombatCompile_DestroyPools(void)
{
	ResultNode *cur, *next;

	if (g_NodePool.head == NULL)
		return;
	for (cur = g_NodePool.head; cur != NULL; cur = next) {
		VG_MAKE_DEFINED(cur, sizeof(*cur));
		next = cur->next;
	}
	VG_DESTROY_POOL(&g_NodePool);
}

/*
 * Custom - Wombat_FreeParserStrings
 *
 * Shutdown cleanup for valgrind. Destructs and frees every parser-
 * allocated CString / CUString that StoreIdResult and
 * StoreMemberResult registered via Parser_TrackC[U]String. Closes
 * the binary's CString-in-ResultNode leak without altering compile-
 * or run-time semantics: the strings stay live for every script
 * invocation and are only released after the main tick loop has
 * exited.
 */
void
Wombat_FreeParserStrings(void)
{
	int i;

	for (i = 0; i < g_ParserCStringCount; i++) {
		CString_Destructor(g_ParserCStrings[i]);
		free(g_ParserCStrings[i]);
	}
	free(g_ParserCStrings);
	g_ParserCStrings = NULL;
	g_ParserCStringCount = 0;
	g_ParserCStringCap = 0;

	for (i = 0; i < g_ParserCUStringCount; i++) {
		CUString_Destructor(g_ParserCUStrings[i]);
		free(g_ParserCUStrings[i]);
	}
	free(g_ParserCUStrings);
	g_ParserCUStrings = NULL;
	g_ParserCUStringCount = 0;
	g_ParserCUStringCap = 0;
}

/*
 * Custom - Wombat_FreeNodePoolBlocks
 *
 * Shutdown cleanup for valgrind. Frees every batch block that
 * NodePool_Pop allocated and registered via NodePool_TrackBlock.
 * Must run after WombatCompile_DestroyPools so the pool's freelist
 * pointers are no longer being walked when the underlying memory
 * goes away.
 */
void
Wombat_FreeNodePoolBlocks(void)
{
	int i;

	for (i = 0; i < g_NodePoolBlockCount; i++)
		free(g_NodePoolBlocks[i]);
	free(g_NodePoolBlocks);
	g_NodePoolBlocks = NULL;
	g_NodePoolBlockCount = 0;
	g_NodePoolBlockCap = 0;
}

/*
 * Custom - Wombat_FreeHandlerTriplets
 *
 * Shutdown cleanup for valgrind. Frees every 3*uintptr_t triplet that
 * StoreHandlerResult allocated and registered via
 * Parser_TrackHandlerTriplet. Run after Wombat_FreeNodePoolBlocks
 * so the ResultNodes that referenced the triplets are already
 * gone and we are not racing freed-pool-tracking annotations.
 */
void
Wombat_FreeHandlerTriplets(void)
{
	int i;

	for (i = 0; i < g_HandlerTripletCount; i++)
		free(g_HandlerTriplets[i]);
	free(g_HandlerTriplets);
	g_HandlerTriplets = NULL;
	g_HandlerTripletCount = 0;
	g_HandlerTripletCap = 0;
}
