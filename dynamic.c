/*
 * Dynamic object persistence - mutable world state save and load.
 *
 * Reads dynidx0.mul + dynamic0.mul on boot and writes them (plus
 * .bkp backups) on save. Entity references not resolvable inline
 * during ParseBlock are pushed onto a deferred-link list and fixed up
 * once all blocks are loaded.
 */

#include <ctype.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sysexits.h>
#include <unistd.h>

#include "dat.h"

#include "account.h"
#include "bboard.h"
#include "combat.h"
#include "container.h"
#include "corpse.h"
#include "dynamic.h"
#include "egg.h"
#include "entitymanager.h"
#include "feature.h"
#include "filemanager.h"
#include "fns.h"
#include "io.h"
#include "log.h"
#include "multi.h"
#include "npc.h"
#include "objvar.h"
#include "packet_handler.h"
#include "player.h"
#include "region.h"
#include "resbank.h"
#include "shopkeeper.h"
#include "signpost.h"
#include "skill.h"
#include "taglist.h"
#include "timer.h"
#include "utils.h"
#include "vtable.h"
#include "weapon.h"
#include "wombat_compile.h"
#include "world.h"

// The beginning of a saved line with a script. A string whose tag begins so keeps
// such a line for a script that the server lacks. Behind that, the tag has the
// place of the line among the scripts of the thing, from 0 on.
#define WOM_SCR "wom_scr="

/*
 * Custom - the names of a file that a save replaces.
 */
typedef struct SaveFile {
	char path[1024];
	char bkp[1024];         // the file of the last save
	char tmp[1024];         // the new file, until it is whole
} SaveFile;

static char *ReadToken(char *src, char *dst); // 0x004C8BB7
static CItem *FindContainerBySerial(CItem *container, uint32_t serial); // 0x004C8C1F
static CItem *FindParentBySerial(uint32_t serial); // 0x004C8D14
static CItem *FindParentInBlock(CItem *blockItemHead, uint32_t serial); // 0x004C8D4C
static void Dynamic_ParseDeferredSerial(CItem *entity, CSerialList *list, const char *str); // 0x004C8FFA
static void Dynamic_InitDeferredSerials(void); // 0x004C9095
static void Dynamic_atexitDeferredSerials(void); // 0x004C90AB
static void Dynamic_atexitDeferredSerials_thunk(void); // 0x004C90BD
static void LoadDynamic0_ParseBlock(int blockIdx, char *data, int dataLen, CItem *recursiveParent, CLocation *recursiveLoc); // 0x004C9184
static int compareNumbers(const void *a, const void *b);
static void readNumbers(const char *text, int len);

CBulletinBoard *g_BBoardHead; // 0x006933A8

int g_BBoardBroadcastMode; // 0x006DA938

// 0x0064B358 = g_World->isLoading (g_World+0x08).
// Set to 1 during dynamic loading; temporarily cleared for event dispatch.

// 0x006E76A0 - deferred master/follower links (resolved after all blocks load)
static DeferredContainerLink *g_deferredList;

// 0x006E7690 - CVector of serials loaded during LoadDynamic0
static CVector g_deferredLoadedSerials; // 0x006E7690

// Custom: what readNumbers found in the text of the loaded world, sorted.
static CVector g_LoadedNumbers;

/*
 * 0x004654E0 - CIndexedFileManager::CIndexedFileManager
 *
 * Zero-initializes the data/index FILE* pair and mode string.
 */
CIndexedFileManager *
CIndexedFileManager_Constructor(CIndexedFileManager *this)
{
	this->dataFile = NULL;
	this->indexFile = NULL;
	this->mode = NULL;

	return this;
}

/*
 * 0x0046550B - CIndexedFileManager::~CIndexedFileManager
 *
 * Closes indexFile and dataFile without zeroing the struct fields.
 */
void
CIndexedFileManager_Destructor(CIndexedFileManager *this)
{
	if (this->indexFile != NULL)
		fclose_ServerSide(this->indexFile);
	if (this->dataFile != NULL)
		fclose_ServerSide(this->dataFile);
}

/*
 * 0x00465544 - CIndexedFileManager::Open
 *
 * Opens the index and data files through ContainerHandle paged I/O.
 */
void
CIndexedFileManager_Open(CIndexedFileManager *this, char *indexPath, char *dataPath, char *mode)
{
	this->indexFile = fopen_ServerSide(indexPath, mode);
	this->dataFile = fopen_ServerSide(dataPath, mode);
	this->mode = mode;
}

/*
 * 0x00465585 - CIndexedFileManager::Close
 *
 * Flushes and closes both files and zeroes the struct fields.
 */
void
CIndexedFileManager_Close(CIndexedFileManager *this)
{
	if (this->indexFile != NULL) {
		fclose_ServerSide(this->indexFile);
	}
	if (this->dataFile != NULL) {
		fclose_ServerSide(this->dataFile);
	}
	this->dataFile = NULL;
	this->indexFile = NULL;
	this->mode = NULL;
}

/*
 * 0x004655DB - CIndexedFileManager::Repack
 *
 * Defragments a MUL index+data file pair when waste exceeds ~33%.
 * Copies only valid entries into temp files, then replaces the
 * originals.
 *
 * FIXED: Binary directory-extraction loop uses i++ (forward scan),
 * which never finds '/' and walks past the buffer on Linux. Changed
 * to i-- (backward scan).
 * FIXED: Binary uses sprintf into tmpPath with a dirBuf prefix of the
 * same size. Changed to snprintf to avoid overflow.
 */
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-truncation"
void
CIndexedFileManager_Repack(CIndexedFileManager *this, char *indexPath, char *dataPath)
{
	char dirBuf[256];
	char tmpPath[256];
	int32_t *entries;
	int32_t *entryPtr;
	int32_t numEntries;
	int32_t totalDataSize;
	int32_t maxBlockSize;
	int32_t dataFileSize;
	int32_t blockLen;
	int32_t offset;
	int32_t extra;
	int32_t newOffset;
	int i;
	FILE *tmpIdxFile;
	FILE *tmpDataFile;
	uint8_t *copyBuf;
	int32_t tmp;

	strcpy(dirBuf, dataPath);
	i = (int)strlen(dataPath) - 1;
	for (; i > 0; i--) {
		if (dirBuf[i] == '/')
			break;
	}
	dirBuf[i + 1] = '\0';

	CIndexedFileManager_Open(this, indexPath, dataPath, "rb");

	snprintf(tmpPath, sizeof(tmpPath), "%stempidx.bla", dirBuf);
	remove(tmpPath);
	snprintf(tmpPath, sizeof(tmpPath), "%stempout.bla", dirBuf);
	remove(tmpPath);

	fseek_ServerSide(this->indexFile, 0, SEEK_END);
	numEntries = (int32_t)ftell_ServerSide(this->indexFile) / 12;

	fseek_ServerSide(this->indexFile, 0, SEEK_SET);
	entries = (int32_t *)OperatorNew(numEntries * 3 * sizeof(int32_t));
	fread_ServerSide(entries, 12, numEntries, this->indexFile);

	for (i = 0; i < numEntries * 3; i++) {
		SwapEndian(&entries[i]);
	}

	totalDataSize = 0;
	entryPtr = entries;
	maxBlockSize = 0x10000;
	for (i = 0; i < numEntries; i++) {
		if (*entryPtr != -1) {
			blockLen = entryPtr[1];
			if (blockLen > maxBlockSize)
				maxBlockSize = blockLen;
			totalDataSize += blockLen;
		}
		entryPtr += 3;
	}

	fseek_ServerSide(this->dataFile, 0, SEEK_END);
	dataFileSize = (int32_t)ftell_ServerSide(this->dataFile);

	if (totalDataSize * 150 / 100 >= dataFileSize) {
		CIndexedFileManager_Close(this);
		OperatorDelete(entries);
		return;
	}

	copyBuf = (uint8_t *)OperatorNew(maxBlockSize);

	snprintf(tmpPath, sizeof(tmpPath), "%stempidx.bla", dirBuf);
	tmpIdxFile = fopen_ServerSide(tmpPath, "wb");

	snprintf(tmpPath, sizeof(tmpPath), "%stempout.bla", dirBuf);
	tmpDataFile = fopen_ServerSide(tmpPath, "wb");

	newOffset = 0;
	entryPtr = entries;
	for (i = 0; i < numEntries; i++) {
		offset = *entryPtr;
		entryPtr++;
		blockLen = *entryPtr;
		entryPtr++;
		extra = *entryPtr;
		entryPtr++;

		if (offset == -1) {
			tmp = offset;
			SwapEndian(&tmp);
			fwrite_ServerSide(&tmp, 4, 1, tmpIdxFile);
			fwrite_ServerSide(&tmp, 4, 1, tmpIdxFile);
			tmp = extra;
			SwapEndian(&tmp);
			fwrite_ServerSide(&tmp, 4, 1, tmpIdxFile);
		} else {
			tmp = newOffset;
			SwapEndian(&tmp);
			fwrite_ServerSide(&tmp, 4, 1, tmpIdxFile);

			tmp = blockLen;
			SwapEndian(&tmp);
			fwrite_ServerSide(&tmp, 4, 1, tmpIdxFile);

			tmp = extra;
			SwapEndian(&tmp);
			fwrite_ServerSide(&tmp, 4, 1, tmpIdxFile);

			fseek_ServerSide(this->dataFile, offset, SEEK_SET);
			fread_ServerSide(copyBuf, blockLen, 1, this->dataFile);
			fwrite_ServerSide(copyBuf, blockLen, 1, tmpDataFile);

			newOffset += blockLen;
		}
	}

	OperatorDelete(entries);
	OperatorDelete(copyBuf);

	fclose_ServerSide(tmpIdxFile);
	fclose_ServerSide(tmpDataFile);

	CIndexedFileManager_Close(this);

	remove(indexPath);
	remove(dataPath);

	snprintf(tmpPath, sizeof(tmpPath), "%stempidx.bla", dirBuf);
	rename(tmpPath, indexPath);

	snprintf(tmpPath, sizeof(tmpPath), "%stempout.bla", dirBuf);
	rename(tmpPath, dataPath);
}
#pragma GCC diagnostic pop

/*
 * 0x00465C37 - CIndexedFileManager::WriteBlock
 *
 * Writes (or updates) the index entry and data for a block. In write
 * mode ('w') entries are appended sequentially; otherwise the data
 * overwrites the old slot when it fits, or is appended at end.
 * A dataLen < 1 writes offset=-1, length=-1.
 */
void
CIndexedFileManager_WriteBlock(CIndexedFileManager *this, int blockIdx, uint8_t *data, int dataLen, int extra)
{
	int32_t tmp;
	int32_t tmp2;

	if (this->mode[0] == 'w') {
		if (dataLen < 1) {
			tmp = -1;
			SwapEndian(&tmp);
			fwrite_ServerSide(&tmp, 4, 1, this->indexFile);
			fwrite_ServerSide(&tmp, 4, 1, this->indexFile);
			tmp = extra;
			SwapEndian(&tmp);
			fwrite_ServerSide(&tmp, 4, 1, this->indexFile);
			return;
		}

		tmp = (int32_t)ftell_ServerSide(this->dataFile);
		SwapEndian(&tmp);
		fwrite_ServerSide(&tmp, 4, 1, this->indexFile);

		tmp2 = dataLen;
		SwapEndian(&tmp2);
		fwrite_ServerSide(&tmp2, 4, 1, this->indexFile);

		tmp = extra;
		SwapEndian(&tmp);
		fwrite_ServerSide(&tmp, 4, 1, this->indexFile);

		fwrite_ServerSide(data, dataLen, 1, this->dataFile);
	} else {
		fseek_ServerSide(this->indexFile, blockIdx * 12, SEEK_SET);

		if (dataLen < 1) {
			tmp = -1;
			SwapEndian(&tmp);
			fwrite_ServerSide(&tmp, 4, 1, this->indexFile);
			fwrite_ServerSide(&tmp, 4, 1, this->indexFile);
			tmp = extra;
			SwapEndian(&tmp);
			fwrite_ServerSide(&tmp, 4, 1, this->indexFile);
			return;
		}

		fread_ServerSide(&tmp, 4, 1, this->indexFile);
		SwapEndian(&tmp);
		fread_ServerSide(&tmp2, 4, 1, this->indexFile);
		SwapEndian(&tmp2);

		if (dataLen > tmp2) {
			fseek_ServerSide(this->dataFile, 0, SEEK_END);
			tmp = (int32_t)ftell_ServerSide(this->dataFile);
			fseek_ServerSide(this->indexFile, blockIdx * 12, SEEK_SET);
			SwapEndian(&tmp);
			fwrite_ServerSide(&tmp, 4, 1, this->indexFile);
		} else {
			fseek_ServerSide(this->dataFile, tmp, SEEK_SET);
			fseek_ServerSide(this->indexFile, blockIdx * 12 + 4, SEEK_SET);
		}

		tmp2 = dataLen;
		SwapEndian(&tmp2);
		fwrite_ServerSide(&tmp2, 4, 1, this->indexFile);

		tmp2 = extra;
		SwapEndian(&tmp2);
		fwrite_ServerSide(&tmp2, 4, 1, this->indexFile);

		fwrite_ServerSide(data, dataLen, 1, this->dataFile);
	}
}

/*
 * 0x00465F39 - CIndexedFileManager::ReadBlock
 *
 * Reads the 12-byte index entry and the matching data block.
 *
 * FIXED: Binary allocates exactly length bytes. On Linux the adjacent
 * heap memory is not NUL, so NUL-scanning parsers read past the buffer.
 * Allocates length+1 to guarantee NUL termination.
 *
 * FIXED: the binary leaves the three index-entry locals uninitialized and
 * byte-swaps whatever the stack held when a fread comes up short; they are
 * initialized here, so a truncated index file takes the offset == -1 path.
 */
void
CIndexedFileManager_ReadBlock(CIndexedFileManager *this, int blockIdx, uint8_t **outData, int *outLen, int *outExtra)
{
	int32_t offset = -1;
	int32_t length = 0;
	int32_t extra = 0;

	fseek_ServerSide(this->indexFile, blockIdx * 12, SEEK_SET);

	fread_ServerSide(&offset, 4, 1, this->indexFile);
	SwapEndian(&offset);
	fread_ServerSide(&length, 4, 1, this->indexFile);
	SwapEndian(&length);
	fread_ServerSide(&extra, 4, 1, this->indexFile);
	SwapEndian(&extra);

	*outExtra = extra;

	if (offset == -1 || length < 1) {
		*outData = NULL;
		*outLen = 0;
		return;
	}

	*outData = (uint8_t *)OperatorNew(length + 1);
	(*outData)[length] = '\0';
	*outLen = length;

	fseek_ServerSide(this->dataFile, offset, SEEK_SET);
	fread_ServerSide(*outData, length, 1, this->dataFile);
}

/*
 * 0x004C4020 - AddDeferredContainerLink
 *
 * Queues a master/follower link to be resolved once all blocks load.
 * No-op when parentSerial is zero.
 *
 * FIXED: Binary does not check the malloc return value; added a NULL
 * check to avoid dereferencing on allocation failure.
 */
void
AddDeferredContainerLink(CItem *child, uint32_t parentSerial, uint32_t skipFlag)
{
	DeferredContainerLink *node;

	if (parentSerial == 0)
		return;

	node = OperatorNew(sizeof(DeferredContainerLink));
	if (node == NULL)
		return;

	node->child = child;
	node->parentSerial = parentSerial;
	node->skipFlag = skipFlag;

	node->next = g_deferredList;
	g_deferredList = node;
}

/*
 * 0x004C406C - ProcessDeferredContainerLinks
 *
 * Resolves queued master/follower links once all blocks are loaded.
 */
void
ProcessDeferredContainerLinks(void)
{
	DeferredContainerLink *node;

	while (g_deferredList != NULL) {
		node = g_deferredList;

		g_deferredList = node->next;

		CItem *parent = CWorld_FindBySerial(g_World, node->parentSerial);

		if (parent != NULL) {
			if (node->skipFlag == 0) {
				CMobile_AddFollower((CMobile *)parent, (CMobile *)node->child);
			}
		}

		OperatorDelete(node);
	}
}

/*
 * 0x004C5716 - CMultiComponent::Save
 *
 * Serialises the component: optional "multitype=component" marker,
 * then multislave/multiflags/multioffset fields.
 */
void
CMultiComponent_Save(CMultiComponent *mc, CDataBuffer *buf, int isComponent)
{
	char tmp[0x4000];

	if (isComponent != 0) {
		sprintf(tmp, "multitype=component");
		CDataBuffer_Append(buf, tmp, strlen(tmp) + 1);
	}

	sprintf(tmp, "multislave=%d", mc->serial);
	CDataBuffer_Append(buf, tmp, strlen(tmp) + 1);

	sprintf(tmp, "multiflags=%d", (unsigned int)mc->flags);
	CDataBuffer_Append(buf, tmp, strlen(tmp) + 1);

	sprintf(tmp, "multioffset=%d %d %d", (int)(int16_t)mc->offset.x, (int)(int16_t)mc->offset.y, (int)(int16_t)mc->offset.z);
	CDataBuffer_Append(buf, tmp, strlen(tmp) + 1);
}

/*
 * 0x004C5844 - CMultiSlave::Save
 *
 * Serialises the slave: optional "multitype=slave" marker,
 * mtypeid/mcarry/mrange, the base component, and one
 * "multicomponent" line per component serial.
 */
void
CMultiSlave_Save(CMultiSlave *slave, CDataBuffer *buf, int isComponent)
{
	char tmp[0x4000];
	uintptr_t *iter;

	if (isComponent != 0) {
		sprintf(tmp, "multitype=slave");
		CDataBuffer_Append(buf, tmp, strlen(tmp) + 1);
	}

	sprintf(tmp, "mtypeid=%d", CMultiSlave_GetTypeId(slave));
	CDataBuffer_Append(buf, tmp, strlen(tmp) + 1);

	sprintf(tmp, "mcarry=%d", CMultiSlave_GetCarry(slave));
	CDataBuffer_Append(buf, tmp, strlen(tmp) + 1);

	sprintf(tmp, "mrange=%d", CMultiSlave_GetRange(slave) & 0xFFFF);
	CDataBuffer_Append(buf, tmp, strlen(tmp) + 1);

	CMultiComponent_Save(&slave->base, buf, 0);

	iter = (uintptr_t *)slave->components.begin;
	while (iter != (uintptr_t *)slave->components.end) {
		sprintf(tmp, "multicomponent=%d", (uint32_t)*iter);
		CDataBuffer_Append(buf, tmp, strlen(tmp) + 1);
		iter++;
	}
}

/*
 * Custom - saveMissing
 *
 * Writes the line that a tag keeps for a missing script.
 */
static void
saveMissing(const TagNode *node, CDataBuffer *b)
{
	const char *line = CString_GetData((CString *)(uintptr_t)node->value);

	CDataBuffer_Append(b, WOM_SCR, strlen(WOM_SCR));
	CDataBuffer_Append(b, line, strlen(line) + 1);
}

/*
 * Custom - saveMissingAt
 *
 * Writes the lines for missing scripts at the place n and right behind it.
 * Returns the place of the script that follows.
 */
static int
saveMissingAt(CItem *obj, CDataBuffer *b, int n)
{
	const TagNode *node;
	char tag[32];

	for (;; n++) {
		snprintf(tag, sizeof(tag), WOM_SCR "%d", n);
		node = CItem_GetTagNodeRaw(obj, tag);
		if (node == NULL || node->type != WTYPE_STRING)
			return n;
		saveMissing(node, b);
	}
}

/*
 * 0x004C59EF - CItem::Save
 *
 * Serialises the common CItem/CEntity fields, tracking struct,
 * resource children, multi linkage, equipment position, and the
 * attached scripts and tag vars.
 *
 * FIXED: appends the text of a str or ust variable by itself. The binary
 * prints it behind the name of the variable into the same 0x4000 bytes.
 *
 * CUSTOM (FEAT_CLOSED_ECONOMY): the line of a node that owes a bank ends with
 * the debt and the number of the bank's region.
 *
 * CUSTOM: writes the line of a script that the server lacks as it was read.
 */
void
CItem_Save(CItem *obj, CDataBuffer *b, int writeMarker)
{
	char buf[0x4000];
	int len;
	CEntity *ent;

	ent = &obj->resourceEntity.entity;

	if (writeMarker)
		CDataBuffer_Append(b, "@=D", 4);

	if (obj->serial != 0)
		CDataBuffer_WriteInt(b, "id", obj->serial);

	if ((CEntity_GetBodyType(obj) & 0xFFFF) != 0)
		CDataBuffer_WriteInt(b, "type", CEntity_GetBodyType(obj) & 0xFFFF);

	if (obj->itemFlags != 0)
		CDataBuffer_WriteInt(b, "stat", obj->itemFlags);

	if (ent->color != 0)
		CDataBuffer_WriteInt(b, "hue", ent->color);

	if (CItem_HasHome(obj) == 1) {
		CLocation homeLoc;
		CLocation_Init(&homeLoc);
		CItem_GetHomeLocation(obj, &homeLoc);
		len = snprintf(buf, sizeof(buf), "home=%d %d %d", (int)(int16_t)homeLoc.x, (int)(int16_t)homeLoc.y, (int)homeLoc.z);
		CDataBuffer_Append(b, buf, len + 1);
	}

	if (obj->tracking != NULL) {
		CItemTracking *tr = obj->tracking;

		if (tr->lastCont != 0) {
			len = snprintf(buf, sizeof(buf), "lastcont=%u", tr->lastCont);
			CDataBuffer_Append(b, buf, len + 1);
		}

		if (tr->lastMob != 0) {
			len = snprintf(buf, sizeof(buf), "lastmob=%u", tr->lastMob);
			CDataBuffer_Append(b, buf, len + 1);
		}

		if (tr->lastMobEqPos != 0x1A) {
			len = snprintf(buf, sizeof(buf), "lastmobeqpos=%d", tr->lastMobEqPos);
			CDataBuffer_Append(b, buf, len + 1);
		}

		if (!CLocation_IsInvalid(&tr->lastLoc)) {
			len = snprintf(buf, sizeof(buf), "lastloc=%d %d %d", (int)(int16_t)tr->lastLoc.x, (int)(int16_t)tr->lastLoc.y, (int)tr->lastLoc.z);
			CDataBuffer_Append(b, buf, len + 1);
		}

		if (!CLocation_IsInvalid(&tr->lastContLoc)) {
			len = snprintf(buf, sizeof(buf), "lastcontloc=%d %d %d", (int)(int16_t)tr->lastContLoc.x, (int)(int16_t)tr->lastContLoc.y, (int)tr->lastContLoc.z);
			CDataBuffer_Append(b, buf, len + 1);
		}
	}

	if ((CResourceEntity_GetTemplateIndex(obj) & 0xFFFF) != 0xFFFF)
		CDataBuffer_WriteInt(b, "template", CResourceEntity_GetTemplateIndex(obj) & 0xFFFF);

	if (obj->decayCount != 0)
		CDataBuffer_WriteInt(b, "decayCount", obj->decayCount);

	if (!CLocation_IsInvalid((CLocation *)&obj->resourceEntity.nextInContainer)) {
		CLocation *cloc = (CLocation *)&obj->resourceEntity.nextInContainer;
		len = snprintf(buf, sizeof(buf), "cloc=%d %d %d", (int)(int16_t)cloc->x, (int)(int16_t)cloc->y, (int)(int16_t)cloc->z);
		CDataBuffer_Append(b, buf, len + 1);
	}

	{
		CResourceNode *rn;

		for (rn = obj->resourceEntity.firstChild; rn != NULL; rn = rn->next) {
			if (rn->id == 0)
				continue;
			len = snprintf(buf, sizeof(buf), "r=%d %d %d %d %d", (int)rn->id, (int)(int8_t)rn->type, rn->value1, rn->value2, rn->value3);
			// CUSTOM (FEAT_CLOSED_ECONOMY): a creature always tells what it
			// owes. One that tells nothing is of an older save.
			if (feat(FEAT_CLOSED_ECONOMY) && rn->type == 3 && (rn->owed > 0 || VT_IsNPC(obj)))
				len += snprintf(buf + len, sizeof(buf) - len, " %d %d", rn->owed, rn->bank);
			CDataBuffer_Append(b, buf, len + 1);
		}
	}

	// The binary dispatches through the multi's vtable slot 0xC; our
	// multi system replaces that dispatch with the isOwner
	// field, which is the documented container replacement. Either way the
	// two Save functions do the work - inlining them here had already
	// drifted, printing the serials with %u and dropping mrange's mask.
	if (CItem_HasMulti(obj)) {
		CMultiComponent *mc = CItem_GetMulti(obj);
		if (CMultiComponent_IsOwner(mc))
			CMultiSlave_Save((CMultiSlave *)mc, b, 1);
		else
			CMultiComponent_Save(mc, b, 1);
	}

	len = snprintf(buf, sizeof(buf), "loc=%d %d %d", (int)(int16_t)ent->location.x, (int)(int16_t)ent->location.y, (int)ent->location.z);
	CDataBuffer_Append(b, buf, len + 1);

	if (obj->parent != NULL)
		CDataBuffer_WriteInt(b, "cont", obj->parent->serial);

	if (obj->parent != NULL && VT_IsMobile(obj->parent)) {
		CMobile *mob = (CMobile *)obj->parent;
		int i;
		for (i = 0; i < 30; i++) {
			if (mob->equipment[i] == obj) {
				CDataBuffer_WriteInt(b, "eqpos", i);
				break;
			}
		}
	}

	if (obj->tagList != NULL) {
		static const char *typeNames[] = { "int", "str", "ust", "loc", "obj", "lis", "voi", "unk" };
		int place = saveMissingAt(obj, b, 0);

		if (CItem_HasScripts(obj)) {
			CVector scrVec;
			char typeFlag = 0;
			uintptr_t *scrIter;
			CVector_Constructor(&scrVec, &typeFlag);
			CItem_GetScriptListRaw(obj, &scrVec);
			scrIter = (uintptr_t *)scrVec.begin;
			while (scrIter != (uintptr_t *)scrVec.end) {
				ScriptAttachNode *sn = (ScriptAttachNode *)*scrIter;
				CScript *sc = (CScript *)sn->scriptClassPtr;

				len = snprintf(buf, sizeof(buf), "wom_scr=%s %d", sc->name, sc->namedScope.count);
				CDataBuffer_Append(b, buf, len);

				{
					CNamedScopeEntry *entries = (CNamedScopeEntry *)sc->namedScope.entries;
					int vi;
					for (vi = 0; vi < sc->namedScope.count; vi++) {
						const char *vname = entries[vi].name;
						int typeId = entries[vi].typeId;
						int offset = entries[vi].offset;

						len = snprintf(buf, sizeof(buf), " %3s %s ", typeNames[typeId], vname);
						CDataBuffer_Append(b, buf, len);

						switch (typeId) {
						case WTYPE_INT: {
							uintptr_t val;
							memcpy(&val, (char *)sn->memberScope + offset, sizeof(void *));
							len = snprintf(buf, sizeof(buf), "%d", (int)val);
							CDataBuffer_Append(b, buf, len);
							break;
						}
						case WTYPE_STRING: {
							CString *cs;
							memcpy(&cs, (char *)sn->memberScope + offset, sizeof(void *));
							len = snprintf(buf, sizeof(buf), "%s", ObjVar_EscapeStr(CString_GetData(cs)));
							CDataBuffer_Append(b, buf, len);
							break;
						}
						case WTYPE_USTRING: {
							CUString *cus;
							memcpy(&cus, (char *)sn->memberScope + offset, sizeof(void *));
							len = snprintf(buf, sizeof(buf), "%s", ObjVar_EscapeUStr((const uint16_t *)CUString_GetData(cus)));
							CDataBuffer_Append(b, buf, len);
							break;
						}
						case WTYPE_LOC: {
							int16_t *loc = (int16_t *)((char *)sn->memberScope + offset);
							len = snprintf(buf, sizeof(buf), "%d %d %d", (int)(int16_t)loc[0], (int)(int16_t)loc[1], (int)(int16_t)loc[2]);
							CDataBuffer_Append(b, buf, len);
							break;
						}
						case WTYPE_OBJ: {
							uintptr_t val;
							memcpy(&val, (char *)sn->memberScope + offset, sizeof(void *));
							len = snprintf(buf, sizeof(buf), "%u", (uint32_t)val);
							CDataBuffer_Append(b, buf, len);
							break;
						}
						case WTYPE_LIST: {
							CList *list;
							memcpy(&list, (char *)sn->memberScope + offset, sizeof(void *));
							if (ObjVar_ValidateListPtr(list)) {
								len = snprintf(buf, sizeof(buf), "%d", list->count);
								CDataBuffer_Append(b, buf, len);
								List_SerializeToBuf(b, list);
							} else {
								CDataBuffer_Append(b, "0", 1);
							}
							break;
						}
						default:
							break;
						}
					}
				}

				CDataBuffer_Append(b, "", 1);
				place = saveMissingAt(obj, b, place + 1);
				scrIter++;
			}
			CVector_Destructor(&scrVec);
		}

		if (CItem_HasTagDefs(obj)) {
			CVector tagVec;
			char typeFlag = 0;
			uintptr_t *tagIter;
			CVector_Constructor(&tagVec, &typeFlag);
			CItem_GetTagDefListRaw(obj, &tagVec);
			tagIter = (uintptr_t *)tagVec.begin;
			while (tagIter != (uintptr_t *)tagVec.end) {
				TagNode *node = (TagNode *)*tagIter;

				if (node->type == WTYPE_STRING && strncmp(node->name, WOM_SCR, strlen(WOM_SCR)) == 0) {
					if (atoi(node->name + strlen(WOM_SCR)) > place)
						saveMissing(node, b);
					tagIter++;
					continue;
				}

				len = snprintf(buf, sizeof(buf), "wom_var=%3s %s ", typeNames[node->type], node->name);

				switch (node->type) {
				case WTYPE_INT:
					len += snprintf(buf + len, sizeof(buf) - len, "%d", (int)node->value);
					CDataBuffer_Append(b, buf, len + 1);
					break;
				case WTYPE_STRING: {
					char *text = ObjVar_EscapeStr(CString_GetData((CString *)(uintptr_t)node->value));
					CDataBuffer_Append(b, buf, len);
					CDataBuffer_Append(b, text, strlen(text) + 1);
					break;
				}
				case WTYPE_USTRING: {
					char *text = ObjVar_EscapeUStr((const uint16_t *)CUString_GetData((CUString *)(uintptr_t)node->value));
					CDataBuffer_Append(b, buf, len);
					CDataBuffer_Append(b, text, strlen(text) + 1);
					break;
				}
				case WTYPE_LOC: {
					CLocation *loc = (CLocation *)(uintptr_t)node->value;
					len += snprintf(buf + len, sizeof(buf) - len, "%d %d %d", (int)(int16_t)loc->x, (int)(int16_t)loc->y, (int)(int16_t)loc->z);
					CDataBuffer_Append(b, buf, len + 1);
					break;
				}
				case WTYPE_OBJ:
					len += snprintf(buf + len, sizeof(buf) - len, "%u", (unsigned)node->value);
					CDataBuffer_Append(b, buf, len + 1);
					break;
				case WTYPE_LIST: {
					CList *list = (CList *)(uintptr_t)node->value;
					if (ObjVar_ValidateListPtr(list)) {
						len += snprintf(buf + len, sizeof(buf) - len, "%d", list->count);
						CDataBuffer_Append(b, buf, len);
						List_SerializeToBuf(b, list);
						CDataBuffer_Append(b, "", 1);
					} else {
						CDataBuffer_Append(b, "0", 1);
					}
					break;
				}
				default:
					break;
				}
				tagIter++;
			}
			CVector_Destructor(&tagVec);
		}
	}

	CEntity_SaveTimers((CItem *)obj, b);

	CDataBuffer_Append(b, "", 1);
}

/*
 * Custom - saveFromLast
 *
 * Saves the items of a chain, without those that have the flag skip, from the
 * last to the first. Loading puts each in front of the others, so that the
 * chain comes back in its order.
 */
static void
saveFromLast(CItem *item, CDataBuffer *b, int skip)
{
	CVector items;
	uintptr_t *p;
	char type = 0;

	CVector_Constructor(&items, &type);
	for (; item != NULL; item = item->spatialNext) {
		if ((item->itemFlags & skip) == 0)
			CVector_PushBack(&items, (uintptr_t)item);
	}
	for (p = (uintptr_t *)items.end; p != (uintptr_t *)items.begin;) {
		item = (CItem *)*--p;
		((void (*)(CItem *, CDataBuffer *, int))VT_FN(item, VT_SAVE))(item, b, 1);
	}
	CVector_Destructor(&items);
}

/*
 * 0x004C6A1D - CContainer::Save
 *
 * Saves common CItem fields, then recursively saves children.
 *
 * FIXED: saves the children from the last to the first. The binary starts with
 * the first, and as loading puts each in front of the others, a start turns
 * every container around. On a board an answer then comes to the client before
 * its notice, and stays out of sight.
 */
void
CContainer_Save(CContainer *cont, CDataBuffer *b, int writeMarker)
{
	if (writeMarker)
		CDataBuffer_Append(b, "@=C", 4);

	CItem_Save(&cont->item, b, 0);

	saveFromLast(cont->contents, b, 0);
}

/*
 * 0x004C6A7F - CCorpse::Save (type @=X)
 *
 * Serializes a CCorpse: writes the "@=X" marker, corpse body type,
 * each occupied equipment slot, then the base container payload.
 */
void
CCorpse_Save(CCorpse *corpse, CDataBuffer *b, int writeMarker)
{
	char buf[128];
	int len, i;

	if (writeMarker)
		CDataBuffer_Append(b, "@=X", 4);

	len = snprintf(buf, sizeof(buf), "corpsetype=%u", corpse->corpseBodyType);
	CDataBuffer_Append(b, buf, len + 1);

	for (i = 0; i < 26; i++) {
		if (corpse->equipSlots[i] != 0) {
			len = snprintf(buf, sizeof(buf), "corpitem=%d %u", i, corpse->equipSlots[i]);
			CDataBuffer_Append(b, buf, len + 1);
		}
	}

	CContainer_Save(&corpse->container, b, 0);
}

/*
 * 0x004C6B76 - CBoard::Save (type @=B)
 *
 * Serializes a bulletin board: writes the "@=B" marker, then the base
 * container payload (posted messages live in cont->contents).
 */
void
CBoard_Save(CContainer *cont, CDataBuffer *b, int writeMarker)
{
	if (writeMarker)
		CDataBuffer_Append(b, "@=B", 4);
	CContainer_Save(cont, b, 0);
}

/*
 * 0x004C6BA6 - CSignpost::Save (type @=Z)
 *
 * Writes the signpost's map-extents bounding box and vect entries,
 * then CItem::Save.
 */
void
CSignpost_Save(CSignpost *sp, CDataBuffer *b, int writeMarker)
{
	char buf[128];
	int len;
	VectNode *v;

	if (writeMarker)
		CDataBuffer_Append(b, "@=Z", 4);

	len = snprintf(buf, sizeof(buf), "mapextents=%d %d %d %d %d %d", (int)(uint16_t)sp->mapExtent[0], (int)(uint16_t)sp->mapExtent[1], (int)(uint16_t)sp->mapExtent[2],
	        (int)(uint16_t)sp->mapExtent[3], (int)(uint16_t)sp->mapExtent[4], (int)(uint16_t)sp->mapExtent[5]);
	CDataBuffer_Append(b, buf, len + 1);

	for (v = sp->vectHead; v != NULL; v = v->next) {
		len = snprintf(buf, sizeof(buf), "vect=%d %d", (int)v->x, (int)v->y);
		CDataBuffer_Append(b, buf, len + 1);
	}

	CItem_Save(&sp->item, b, 0);
}

/*
 * 0x004C6CC9 - CWeapon::Save (type @=W)
 *
 * Writes weapon-specific fields, then CItem::Save (no child iteration).
 */
void
CWeapon_Save(CContainer *cont, CDataBuffer *b, int writeMarker)
{
	if (writeMarker)
		CDataBuffer_Append(b, "@=W", 4);

	if (cont->weaponClass != 0)
		CDataBuffer_WriteInt(b, "wtemp", cont->weaponClass);

	if (!CDiceRoll_IsZero(&cont->weaponDamage)) {
		CString diceStr = { NULL, 0, 1, 0 };
		char wcbuf[256];
		int len;
		CDiceRoll_ToString(&cont->weaponDamage, &diceStr);
		len = snprintf(wcbuf, sizeof(wcbuf), "wcstr=%s", CString_GetBuffer(&diceStr));
		CDataBuffer_Append(b, wcbuf, len + 1);
		CString_Destructor(&diceStr);
	}

	if (cont->weaponHitPoints != 0)
		CDataBuffer_WriteInt(b, "mac", cont->weaponHitPoints);

	if (cont->weaponCurrentHP != 0)
		CDataBuffer_WriteInt(b, "chp", cont->weaponCurrentHP);

	if (cont->weaponMaxHP != 0)
		CDataBuffer_WriteInt(b, "mhp", cont->weaponMaxHP);

	CItem_Save(&cont->item, b, 0);
}

/*
 * 0x004C6F3A - SerialList_Save
 *
 * Writes "name=serial flags" for each node in the serial list.
 */
void
SerialList_Save(CSerialList *list, char *buf, char *name, CDataBuffer *b)
{
	CSerialNode *node;
	CSerialNode *sentinel;

	sentinel = list->data;
	for (node = sentinel->next; node != sentinel; node = node->next) {
		sprintf(buf, "%s=%u %d", name, node->serial, (int)node->flags);
		CDataBuffer_Append(b, buf, strlen(buf) + 1);
	}
}

/*
 * 0x004C6FD1 - CMobile::Save (type @=M)
 *
 * Writes all mobile fields, then CContainer::Save, then iterates
 * equipment[0..29] through each item's virtual Save.
 */
void
CMobile_Save(CMobile *mob, CDataBuffer *b, int writeMarker)
{
	char buf[128];
	int len, i;

	if (writeMarker)
		CDataBuffer_Append(b, "@=M", 4);

	for (i = 0; i < 50; i++) {
		if (mob->skills[i] != 0) {
			len = snprintf(buf, sizeof(buf), "skill=%d %d", i, mob->skills[i]);
			CDataBuffer_Append(b, buf, len + 1);
		}
		if (mob->skillBonuses[i] != 0) {
			len = snprintf(buf, sizeof(buf), "skillmod=%d %d", i, mob->skillBonuses[i]);
			CDataBuffer_Append(b, buf, len + 1);
		}
	}

	if (mob->skillWeightBudget != 0)
		CDataBuffer_WriteInt(b, "skillslush", mob->skillWeightBudget);

	if (mob->mobileFlags != 0)
		CDataBuffer_WriteInt(b, "state", mob->mobileFlags);

	if (mob->baseStr != 0)
		CDataBuffer_WriteInt(b, "str", mob->baseStr);
	if (mob->baseDex != 0)
		CDataBuffer_WriteInt(b, "dex", mob->baseDex);
	if (mob->baseInt != 0)
		CDataBuffer_WriteInt(b, "int", mob->baseInt);

	if (mob->strBonus != 0)
		CDataBuffer_WriteInt(b, "strmod", mob->strBonus);
	if (mob->dexBonus != 0)
		CDataBuffer_WriteInt(b, "dexmod", mob->dexBonus);
	if (mob->intBonus != 0)
		CDataBuffer_WriteInt(b, "intmod", mob->intBonus);

	if (mob->maxHp != 0)
		CDataBuffer_WriteInt(b, "hp", mob->maxHp);
	if (mob->hp != mob->maxHp)
		CDataBuffer_WriteInt(b, "curhp", mob->hp);
	if (mob->maxMana != 0)
		CDataBuffer_WriteInt(b, "mana", mob->maxMana);
	if (mob->mana != mob->maxMana)
		CDataBuffer_WriteInt(b, "curmana", mob->mana);
	if (mob->maxStamina != 0)
		CDataBuffer_WriteInt(b, "fat", mob->maxStamina);
	if (mob->stamina != mob->maxStamina)
		CDataBuffer_WriteInt(b, "curfat", mob->stamina);

	len = snprintf(buf, sizeof(buf), "clocks=%d %d %d %d", mob->staminaRegenTimer, mob->staminaLossCounter, mob->manaRegenTimer, mob->hpRegenTimer);
	CDataBuffer_Append(b, buf, len + 1);

	if (mob->notoriety != 0)
		CDataBuffer_WriteInt(b, "not", mob->notoriety);
	if (mob->fame != 0)
		CDataBuffer_WriteInt(b, "fame", mob->fame);
	if (mob->karma != 0)
		CDataBuffer_WriteInt(b, "karma", mob->karma);

	if (mob->hunger != 0)
		CDataBuffer_WriteInt(b, "hung", mob->hunger);
	if (mob->attackMode != 0)
		CDataBuffer_WriteInt(b, "att", mob->attackMode);
	if (mob->speechHue != 0x3B2)
		CDataBuffer_WriteInt(b, "deftexthue", mob->speechHue);

	if (mob->direction != 0)
		CDataBuffer_WriteInt(b, "dir", mob->direction);
	if (mob->statClock != 0)
		CDataBuffer_WriteInt(b, "stclk", mob->statClock);
	if (mob->stomach != 0)
		CDataBuffer_WriteInt(b, "stom", mob->stomach);

	if (mob->isFollower != 0) {
		CMobile *owner = mob->owner;
		CDataBuffer_WriteInt(b, "master", owner->container.item.serial);
	}

	if (mob->sex != 0)
		CDataBuffer_WriteInt(b, "sex", mob->sex);
	CDataBuffer_WriteField(b, "name", mob->name);

	if (mob->lightTime != 0)
		CDataBuffer_WriteInt(b, "lt", mob->lightTime);
	if (mob->lightVal != 0)
		CDataBuffer_WriteInt(b, "lv", mob->lightVal);

	if (mob->lifeclock != 0)
		CDataBuffer_WriteInt(b, "lifeclock", mob->lifeclock);

	if (mob->sfxDie != 0xFFFF)
		CDataBuffer_WriteInt(b, "sfxdie", mob->sfxDie);
	if (mob->sfxNotice != 0xFFFF)
		CDataBuffer_WriteInt(b, "sfxnotice", mob->sfxNotice);
	if (mob->sfxIdle != 0xFFFF)
		CDataBuffer_WriteInt(b, "sfxidle", mob->sfxIdle);
	if (mob->sfxHit != 0xFFFF)
		CDataBuffer_WriteInt(b, "sfxhit", mob->sfxHit);
	if (mob->sfxWasHit != 0xFFFF)
		CDataBuffer_WriteInt(b, "sfxwashit", mob->sfxWasHit);

	if (mob->movementType != 1)
		CDataBuffer_WriteInt(b, "movetype", mob->movementType);
	if (mob->savedRidingSerial != 0)
		CDataBuffer_WriteInt(b, "savedriding", mob->savedRidingSerial);

	if (VT_IsDead((CItem *)mob)) {
		if (CMobile_CheckStatusFlag(mob, 2))
			CMobile_SetStatusFlag(mob, 2, 0);
	}

	if (mob->statusFlags != 0)
		CDataBuffer_WriteInt(b, "mobflags", mob->statusFlags);

	SerialList_Save(&mob->combatTargetList, buf, "attacking", b);
	SerialList_Save(&mob->attackerList, buf, "attackedby", b);

	CContainer_Save(&mob->container, b, 0);

	for (i = 0; i < 30; i++) {
		if (mob->equipment[i] != NULL)
			((void (*)(CItem *, CDataBuffer *, int))VT_FN(mob->equipment[i], VT_SAVE))(mob->equipment[i], b, 1);
	}
}

/*
 * 0x004C7D7E - CNPC::Save (type @=N)
 *
 * Writes NPC-specific fields, then CMobile::Save.
 */
void
CNPC_Save(CNPC *npc, CDataBuffer *b, int writeMarker)
{
	char buf[128];
	int len;

	if (writeMarker)
		CDataBuffer_Append(b, "@=N", 4);

	if (npc->behaviorFlags != 0)
		CDataBuffer_WriteInt(b, "flags", npc->behaviorFlags & ~0x8000);

	if (npc->convoFragList != NULL) {
		StdPtrNode *fragIter, *fragBeginTemp, *fragEndTemp;
		StdPtrNode *fragEndCopy, *fragPostIncTemp;

		StdPtrIter_CopyConstructor(&fragIter, StdPtrList_Begin((StdPtrList *)npc->convoFragList, &fragBeginTemp));
		for (;;) {
			StdPtrIter_CopyConstructor(&fragEndCopy, StdPtrList_End((StdPtrList *)npc->convoFragList, &fragEndTemp));
			if (!(StdPtrIter_Neq(&fragIter, &fragEndCopy) & 0xFF))
				break;
			if (CString_GetCStr((CString *)StdPtrIter_Deref(&fragIter)) != NULL && strlen(CString_GetCStr((CString *)StdPtrIter_Deref(&fragIter))) < 0x78)
				CDataBuffer_WriteField(b, "frag", CString_GetCStr((CString *)StdPtrIter_Deref(&fragIter)));
			StdPtrIter_PostInc(&fragIter, &fragPostIncTemp, 0);
		}
	}

	if (strcmp(npc->npcJob, "no job") != 0)
		CDataBuffer_WriteField(b, "job", npc->npcJob);

	if (strcmp(npc->npcTown, "no town") != 0)
		CDataBuffer_WriteField(b, "town", npc->npcTown);

	if (npc->npcFlee != 0x10)
		CDataBuffer_WriteInt(b, "npcflee", npc->npcFlee);

	len = snprintf(buf, sizeof(buf), "desireLoc=%d %d %d", (int)(int16_t)npc->desireLoc.x, (int)(int16_t)npc->desireLoc.y, npc->desireLoc.z);
	CDataBuffer_Append(b, buf, len + 1);

	len = snprintf(buf, sizeof(buf), "lastDesireLoc=%d %d %d", (int)(int16_t)npc->lastDesireLoc.x, (int)(int16_t)npc->lastDesireLoc.y, npc->lastDesireLoc.z);
	CDataBuffer_Append(b, buf, len + 1);

	len = snprintf(buf, sizeof(buf), "homeLoc=%d %d %d", (int)(int16_t)npc->homeLoc.x, (int)(int16_t)npc->homeLoc.y, npc->homeLoc.z);
	CDataBuffer_Append(b, buf, len + 1);

	len = snprintf(buf, sizeof(buf), "followObjs=%d %d %d", npc->followObj1, npc->followObj2, npc->followObj3);
	CDataBuffer_Append(b, buf, len + 1);

	len = snprintf(buf, sizeof(buf), "npcInfo1=%d %d %d %d", npc->npcInfo1_0, npc->npcInfo1_1, npc->tickCount, npc->npcInfo1_3);
	CDataBuffer_Append(b, buf, len + 1);

	len = snprintf(buf, sizeof(buf), "homeInfo=%d %d %d", npc->homeInfo1, npc->homeInfo2, npc->homeInfo3);
	CDataBuffer_Append(b, buf, len + 1);

	len = snprintf(buf, sizeof(buf), "npcInfo2=%d %d", npc->speechCounter, npc->npcCombatTarget);
	CDataBuffer_Append(b, buf, len + 1);

	len = snprintf(buf, sizeof(buf), "loiterInfo=%d %d %d %d", (int)(int16_t)npc->loiterLoc.x, (int)(int16_t)npc->loiterLoc.y, npc->loiterLoc.z, npc->loiterData);
	CDataBuffer_Append(b, buf, len + 1);

	len = snprintf(buf, sizeof(buf), "stateInfo=%d %d %d %d", npc->npcInfo1_0, npc->aiState, npc->ltype, npc->stateInfo2);
	CDataBuffer_Append(b, buf, len + 1);

	CMobile_Save(&npc->mobile, b, 0);
}

/*
 * 0x004C832B - CGuard::Save (type @=G)
 *
 * Serializes a guard: writes the "@=G" marker, then the base NPC payload.
 */
void
CGuard_Save(CNPC *npc, CDataBuffer *b, int writeMarker)
{
	if (writeMarker)
		CDataBuffer_Append(b, "@=G", 4);
	CNPC_Save(npc, b, 0);
}

/*
 * 0x004C835B - CShopkeeper::Save (type @=S)
 *
 * Writes restockCounter, then CNPC::Save.
 */
void
CShopkeeper_Save(CNPC *npc, CDataBuffer *b, int writeMarker)
{
	if (writeMarker)
		CDataBuffer_Append(b, "@=S", 4);
	CDataBuffer_WriteInt(b, "restockCounter", npc->restockCounter);
	CNPC_Save(npc, b, 0);
}

/*
 * 0x004C83D0 - CEgg::Save (type @=E)
 *
 * Eggs are CItem-sized, so this forwards to CItem::Save (not
 * CContainer::Save). The block-index lookup before the marker check
 * is dead code in the binary and is reproduced verbatim.
 */
void
CEgg_Save(CItem *item, CDataBuffer *b, int writeMarker)
{
	int blockIdx;
	MapBlock *blockPtr;

	blockIdx = CBlockManager_GetBlockIndexFromLoc(&g_SpatialGrid, &item->resourceEntity.entity.location, 0);
	blockPtr = &g_MapBlocks[blockIdx];
	USED(blockPtr);

	if (writeMarker)
		CDataBuffer_Append(b, "@=E", 4);
	CItem_Save(item, b, 0);
}

/*
 * 0x004C842C - CPlayer::Save (type @=P)
 *
 * Writes player-specific fields, then CMobile::Save.
 *
 * CUSTOM (FEAT_SKILL_LOCK): one more key, skilllock, for each skill that
 * the player marked Down or Stop.
 */
void
CPlayer_Save(CPlayer *player, CDataBuffer *b, int writeMarker)
{
	CMobile *mob = &player->mobile;
	uint16_t entityBodyType;
	uint32_t maskedFlags;
	char buf[256];
	int len, i;

	if (writeMarker)
		CDataBuffer_Append(b, "@=P", 4);

	len = snprintf(buf, sizeof(buf), "cct=%d", player->creationTime);
	CDataBuffer_Append(b, buf, len + 1);

	if (player->password[0] != '\0')
		CDataBuffer_WriteField(b, "pswd", player->password);

	for (i = 0; i < 8; i++) {
		if (player->targetHistory[i] == 0)
			break;
		len = snprintf(buf, sizeof(buf), "sid=%u", player->targetHistory[i]);
		CDataBuffer_Append(b, buf, len + 1);
	}

	entityBodyType = mob->container.item.resourceEntity.entity.bodyType;
	if ((entityBodyType & 0xFFFF) != (player->bodyType & 0xFFFF)) {
		len = snprintf(buf, sizeof(buf), "ltype=%d", player->bodyType);
		CDataBuffer_Append(b, buf, len + 1);
	}

	if (player->deathCount != 0)
		CDataBuffer_WriteInt(b, "dc", player->deathCount);

	if (mob->combatByte2 != 0) {
		len = snprintf(buf, sizeof(buf), "fs=%d", (int)(int8_t)mob->combatByte2);
		CDataBuffer_Append(b, buf, len + 1);
	}

	if (mob->combatByte3 != 0) {
		len = snprintf(buf, sizeof(buf), "fa=%d", (int)(int8_t)mob->combatByte3);
		CDataBuffer_Append(b, buf, len + 1);
	}

	if (mob->combatByte4 != 0) {
		len = snprintf(buf, sizeof(buf), "fw=%d", (int)(int8_t)mob->combatByte4);
		CDataBuffer_Append(b, buf, len + 1);
	}

	maskedFlags = player->pflags & 0x2D47A;
	if (maskedFlags != 0) {
		len = snprintf(buf, sizeof(buf), "pflags=%d", maskedFlags);
		CDataBuffer_Append(b, buf, len + 1);
	}

	if (player->friendCount != 0) {
		for (i = 0; (uint32_t)i < player->friendCount; i++) {
			if (player->friendList[i] != 0) {
				len = snprintf(buf, sizeof(buf), "frnd=%d", player->friendList[i]);
				CDataBuffer_Append(b, buf, len + 1);
			}
		}
	}

	if (player->friendAllowCount != 0) {
		for (i = 0; (uint32_t)i < player->friendAllowCount; i++) {
			if (player->friendAllowList[i] != 0) {
				len = snprintf(buf, sizeof(buf), "frndallw=%d", player->friendAllowList[i]);
				CDataBuffer_Append(b, buf, len + 1);
			}
		}
	}

	len = snprintf(buf, sizeof(buf), "lastvalidloc=%d %d %d", (int)(int16_t)player->lastValidLocation.x, (int)(int16_t)player->lastValidLocation.y,
	        (int)(int16_t)player->lastValidLocation.z);
	CDataBuffer_Append(b, buf, len + 1);

	len = snprintf(buf, sizeof(buf), "acct=%d %d", player->accountNum, player->characterNum);
	CDataBuffer_Append(b, buf, len + 1);

	len = snprintf(buf, sizeof(buf), "playage=%u", player->playAge);
	CDataBuffer_Append(b, buf, len + 1);

	for (i = 0; i < 50; i++) {
		len = snprintf(buf, sizeof(buf), "tsk=%d %d", i, mob->skillTimers[i]);
		CDataBuffer_Append(b, buf, len + 1);
	}

	for (i = 0; i < 50; i++) {
		if (player->skillLocks[i] != SkillLockUp) {
			len = snprintf(buf, sizeof(buf), "skilllock=%d %d", i, player->skillLocks[i]);
			CDataBuffer_Append(b, buf, len + 1);
		}
	}

	CMobile_Save(mob, b, 0);
}

/*
 * 0x004C8A5C - SaveDynamic0
 *
 * Synchronous world save: faults the archived (logged-out) entities
 * into the grid, serializes every map block, and then removes them
 * again. The binary writes dynidx0.mul / dynamic0.mul in place; we
 * delegate the write to SaveDynamic0_WriteCommit, which stages to temp
 * files and atomically renames them in so an interrupted save can never
 * leave a torn file. The binary leaves this unwired ("dead code - never
 * called"); our periodic cadence and the shutdown save call it.
 *
 * MODIFIED: atomic temp+rename commit replaces the binary's in-place write.
 * Returns 0, or -1 after reporting the error that kept the last save.
 *
 * FIXED: the binary leaves g_ArchiveFlag at 0, so that most of the archived
 * entities drop out of g_ArchiveHash.
 */
int
SaveDynamic0(void)
{
	int err;

	g_ArchiveFlag = 1;
	EntityManager_AddAllToWorld();
	err = SaveDynamic0_WriteCommit();
	EntityManager_RemoveAllFromWorld();
	g_ArchiveFlag = 0;
	if (err != 0) {
		ReportSaveError("World", strerror(err));
		return -1;
	}
	return 0;
}

/*
 * 0x004C8BB7 - ReadToken
 *
 * Copies src into dst until NUL or '=', NUL-terminates dst, and
 * returns src positioned past any consumed '='.
 */
static char *
ReadToken(char *src, char *dst)
{
	int i = 0;

	while (*src != '\0' && *src != '=') {
		*dst++ = *src++;
		i++;
	}
	*dst = '\0';
	if (*src == '=')
		src++;
	USED(i);
	return src;
}

/*
 * 0x004C8C1F - FindContainerBySerial
 *
 * Recursively searches a container hierarchy for an entity with the
 * given serial, descending through mobile equipment and the contents
 * chain.
 */
static CItem *
FindContainerBySerial(CItem *container, uint32_t serial)
{
	int i;
	CItem *child;
	CItem *result;

	if (container->serial == serial)
		return container;

	if (VT_IsMobile(container)) {
		for (i = 0; i < 0x1E; i++) {
			CMobile *mob = (CMobile *)container;
			if (mob->equipment[i] == NULL)
				continue;
			if (!VT_IsContainer(mob->equipment[i]))
				continue;
			result = FindContainerBySerial(mob->equipment[i], serial);
			if (result != NULL)
				return result;
		}
	}

	child = ((CContainer *)container)->contents;
	while (child != NULL) {
		if (VT_IsContainer(child)) {
			result = FindContainerBySerial(child, serial);
			if (result != NULL)
				return result;
		}
		child = child->spatialNext;
	}

	return NULL;
}

/*
 * 0x004C8D14 - FindParentBySerial
 *
 * Returns the entity for serial only if it is a container.
 */
static CItem *
FindParentBySerial(uint32_t serial)
{
	CItem *entity;

	entity = CWorld_FindBySerial(g_World, serial);
	if (entity == NULL)
		return NULL;
	if (!VT_IsContainer(entity))
		return NULL;
	return entity;
}

/*
 * 0x004C8D4C - FindParentInBlock
 *
 * Searches the block's container chain and then every player for an
 * entity with the given serial.
 */
static CItem *
FindParentInBlock(CItem *blockItemHead, uint32_t serial)
{
	CItem *item;
	CItem *result;
	CPlayer *p;

	item = blockItemHead;
	while (item != NULL) {
		if (VT_IsContainer(item)) {
			result = FindContainerBySerial(item, serial);
			if (result != NULL)
				return result;
		}
		item = item->spatialNext;
	}

	p = g_PlayerList.head;
	while (p != NULL) {
		result = FindContainerBySerial((CItem *)p, serial);
		if (result != NULL)
			return result;
		p = p->next;
	}

	return NULL;
}

/*
 * 0x004C8DD7 - LoadDynamic0
 *
 * Opens dynidx0.mul/dynamic0.mul, parses each map block's object
 * data, resolves deferred links, and drains the player list.
 *
 * FIXED: the binary counts the serial numbers on behind the highest one of the
 * world. Once the count has begun again (AllocNextSerial), that is the end of
 * the numbers at every start. A world with the next number in its index
 * (WriteWorld) goes on with that one. readNumbers notes the numbers in the text
 * of the world for Dynamic_HadNumber.
 */
void
LoadDynamic0(void)
{
	CIndexedFileManager indexedFile;
	uint32_t nextSerial = 0;
	int blockIdx;

	g_World->isLoading = 1;
	g_deferredList = NULL;

	CIndexedFileManager_Constructor(&indexedFile);
	CIndexedFileManager_Open(&indexedFile, GLOBAL_file_dynidx0_mul, GLOBAL_file_dynamic0_mul, "rb");

	for (blockIdx = 0; blockIdx < g_SpatialGrid.totalBlocks; blockIdx++) {
		uint8_t *data;
		int dataLen;
		int extra;

		data = NULL;
		CIndexedFileManager_ReadBlock(&indexedFile, blockIdx, &data, &dataLen, &extra);
		if (blockIdx == 0)
			nextSerial = (uint32_t)extra;

		readNumbers((const char *)data, dataLen);
		LoadDynamic0_ParseBlock(blockIdx, (char *)data, dataLen, NULL, NULL);

		if (data != NULL)
			OperatorDelete(data);
	}

	CIndexedFileManager_Close(&indexedFile);

	if (CVector_GetCount(&g_LoadedNumbers) > 0)
		qsort(g_LoadedNumbers.begin, CVector_GetCount(&g_LoadedNumbers), sizeof(uintptr_t), compareNumbers);

	ProcessDeferredContainerLinks();

	if (nextSerial > 0x40000000)
		g_World->nextSerial = nextSerial;
	g_World->isLoading = 0;

	while (g_PlayerList.head != NULL)
		BroadcastDestroyAndRemove(&g_PlayerList.head->mobile.container.item);

	CIndexedFileManager_Destructor(&indexedFile);
}

/*
 * 0x004C8EEB - Dynamic_LoadEntity
 *
 * Sets an ObjVar, with type-specific wrapping: list frees the old
 * CList before replacing; string and ustring box the raw pointer
 * through a temporary CString/CUString; other types pass through.
 */
void
Dynamic_LoadEntity(CItem *entity, const char *name, int type, uintptr_t value)
{
	if (type == 5) {
		struct TagNode *tn = CEntity_SetObjVar(entity, name, 5, 0);
		CList *oldList = (CList *)(uintptr_t)tn->value;
		if (oldList != NULL)
			CList_ScalarDelete(oldList, 1);
		tn->value = value;
	} else if (type == 1) {
		CString localStr;
		CString_Constructor(&localStr, (const char *)(uintptr_t)value);
		CEntity_SetObjVar(entity, name, 1, (uintptr_t)&localStr);
		CString_Destructor(&localStr);
	} else if (type == 2) {
		CUString localUStr;
		CUString_Constructor(&localUStr, (const void *)(uintptr_t)value);
		CEntity_SetObjVar(entity, name, 2, (uintptr_t)&localUStr);
		CUString_Destructor(&localUStr);
	} else {
		CEntity_SetObjVar(entity, name, type, value);
	}
}

/*
 * 0x004C8FFA - Dynamic_ParseDeferredSerial
 *
 * Parses "serial flags" and appends a CSerialValue to list. The
 * entity argument is unused in the binary.
 */
static void
Dynamic_ParseDeferredSerial(CItem *entity, CSerialList *list, const char *str)
{
	uint32_t serial = 0;
	int flags = 0;
	CSerialValue val;

	USED(entity);
	sscanf(str, "%u %d", &serial, &flags);
	CSerialValue_Init(&val, serial, (int16_t)flags);
	StdSerialList_PushBack((StdPtrList *)list, &val);
}

/*
 * 0x004C9095 - Dynamic_InitDeferredSerials
 *
 * Constructs the deferred-serial vector with uint32_t element type.
 */
static __attribute__((unused)) void
Dynamic_InitDeferredSerials(void)
{
	char vecType = 0; // the binary leaves this frame slot unwritten
	CVector_Constructor(&g_deferredLoadedSerials, &vecType);
}

/*
 * 0x004C90AB - Dynamic_atexitDeferredSerials
 *
 * Registers the dtor thunk for g_deferredLoadedSerials via atexit.
 */
static __attribute__((unused)) void
Dynamic_atexitDeferredSerials(void)
{
	atexit(Dynamic_atexitDeferredSerials_thunk);
}

/*
 * 0x004C90BD - atexit thunk for g_deferredLoadedSerials
 *
 * Destroys g_deferredLoadedSerials at program exit.
 */
static void
Dynamic_atexitDeferredSerials_thunk(void)
{
	CVector_Destructor(&g_deferredLoadedSerials);
}

/*
 * 0x004C90CC - Dynamic_FireObjectLoadedEvents
 *
 * Fires event 0x36 (objectloaded) on every deferred-load entity,
 * temporarily clearing g_World->isLoading, then empties the vector.
 */
void
Dynamic_FireObjectLoadedEvents(void)
{
	uintptr_t *iter;
	int savedLoading;

	iter = (uintptr_t *)g_deferredLoadedSerials.begin;

	while (iter != (uintptr_t *)g_deferredLoadedSerials.end) {
		uint32_t serial = (uint32_t)*iter;

		CItem *ent = CWorld_FindBySerial(g_World, serial);

		savedLoading = g_World->isLoading;
		g_World->isLoading = 0;

		if (ent != NULL) {
			Entity_ExecuteEvent(&ent->resourceEntity.entity, 0x36);
		}

		g_World->isLoading = savedLoading;

		iter++;
	}

	CVector_Erase(&g_deferredLoadedSerials, g_deferredLoadedSerials.begin, g_deferredLoadedSerials.end);
}

/*
 * When g_pendingLoad is set, newly inserted entities have their
 * objectloaded (event 0x36) dispatch collected in g_deferredLoadedSerials
 * and fired in a later batch via Dynamic_ClearPendingAndFireEvents.
 */

int g_pendingLoad; // 0x006EF6A8

/*
 * 0x004C9161 - SetPendingLoad
 *
 * Marks the dynamic load as in-progress so object-load callbacks
 * queue up instead of firing immediately.
 */
void
Dynamic_SetPendingLoad(void)
{
	g_pendingLoad = 1;
}

/*
 * 0x004C9170 - ClearPendingAndFireEvents
 *
 * Clears g_pendingLoad, then fires all deferred objectloaded events.
 */
void
Dynamic_ClearPendingAndFireEvents(void)
{
	g_pendingLoad = 0;
	Dynamic_FireObjectLoadedEvents();
}

/*
 * Custom - refuseWorld
 *
 * Ends the server because of a world that it cannot load whole. The next save
 * would lack the rest.
 */
static void
refuseWorld(const char *why)
{
	char buf[320];

	snprintf(buf, sizeof(buf), "the world cannot be loaded: %s", why);
	EventLogger_Log(&g_EventLogger, 0, 0, 0, "", "load", "error", buf);
	exit(EX_CONFIG);
}

/*
 * Custom - needWeapon
 *
 * Ends the server when weapons/ lacks the definition of a saved weapon or piece
 * of armour. The loader would delete the thing.
 */
static void
needWeapon(int id)
{
	char why[128];

	if (!CWeaponManager_IsValidId(&g_WeaponManager, id) || CWeaponManager_WeaponDefExists(&g_WeaponManager, id))
		return;
	snprintf(why, sizeof(why), "a weapon or a piece of armour needs weapons/weapon.%d, which is missing", id);
	refuseWorld(why);
}

/*
 * Custom - needSkill
 *
 * Ends the server when skills.txt lacks a skill that a saved creature has.
 */
static void
needSkill(int id)
{
	char why[128];

	if (id < 0 || id >= MAX_SKILLS || CSkillManager_HasSkill(&g_SkillManager, id))
		return;
	snprintf(why, sizeof(why), "a creature has the skill %d, and skills.txt has the skills 0 to %d", id, g_SkillManager.numSkills - 1);
	refuseWorld(why);
}

/*
 * Custom - missScript
 *
 * Logs that a saved thing goes on without the script of line, and keeps the
 * line, the one at this place in a run, for the next save. After a way back to
 * older data, that is a script which newer data brought, and will bring again.
 * Ends the server when the script is there and does not load.
 */
static void
missScript(CItem *obj, int place, const char *line)
{
	char name[128], file[144], tag[32], buf[384];
	FILE *fp;

	if (sscanf(line, "%127s", name) != 1)
		return;
	snprintf(file, sizeof(file), "%s.m", name);
	fp = FileManager_OpenByType(0x31, file, "rb");
	if (fp != NULL) {
		fclose_ServerSide(fp);
		snprintf(buf, sizeof(buf), "0x%08X needs scripts/%s, which does not load", obj->serial, file);
		refuseWorld(buf);
	}
	// The lines of a thing can stand in two runs, which have the same places.
	do {
		snprintf(tag, sizeof(tag), WOM_SCR "%d", place);
		place++;
	} while (CItem_GetTagNodeRaw(obj, tag) != NULL);
	Dynamic_LoadEntity(obj, tag, WTYPE_STRING, (uintptr_t)line);
	snprintf(buf, sizeof(buf), "0x%08X goes on without the script %s: there is no scripts/%s", obj->serial, name, file);
	EventLogger_Log(&g_EventLogger, 0, 0, 0, "", "load", "error", buf);
}

/*
 * Custom - Dynamic_LoadQueuedWomScripts
 *
 * Attaches a run of saved wom_scr lines in reverse. Script attachment
 * prepends to the list, so replaying the saved lines in file order would
 * reverse their attachment order and change event-handler precedence
 * after a restart. Walking the queued run back to front restores the
 * saved order. Clears the queue.
 */
static void
Dynamic_LoadQueuedWomScripts(CItem *obj, CVector *womScrLines)
{
	uintptr_t *iter;
	uint32_t serial;

	if (womScrLines->begin == womScrLines->end)
		return;

	if (obj != NULL) {
		serial = obj->serial;
		if (serial != 0) {
			iter = (uintptr_t *)womScrLines->end;
			while (iter != (uintptr_t *)womScrLines->begin) {
				iter--;
				if (!WomScr_LoadFromLine(serial, (const char *)*iter))
					missScript(obj, (int)(iter - (uintptr_t *)womScrLines->begin), (const char *)*iter);
			}
		}
	}

	CVector_Erase(womScrLines, womScrLines->begin, womScrLines->end);
}

/*
 * Custom - bringBackToMap
 *
 * Gives a saved character whose place is off the map its last valid one.
 * Without one it gets the first tile of the map, where the login sends it to
 * its town.
 */
static void
bringBackToMap(CPlayer *player)
{
	CLocation *loc = &player->mobile.container.item.resourceEntity.entity.location;

	if (CBlockManager_IsValidCoord(&g_SpatialGrid, loc->x, loc->y))
		return;
	CLocation_SetLoc(loc, &player->lastValidLocation);
	if (CBlockManager_IsValidCoord(&g_SpatialGrid, loc->x, loc->y))
		return;
	CLocation_Init(&player->lastValidLocation);
	CLocation_Set(loc, g_mapStartX, g_mapStartY, 0);
}

/*
 * 0x004C9184 - LoadDynamic0_ParseBlock
 *
 * Parses a block's NUL-delimited object stream. Each object begins
 * with an @=X type marker followed by key=value fields. recursive*
 * args are always NULL from LoadDynamic0.
 *
 * FIXED: After deleting a duplicate egg, the binary leaves obj
 * dangling so a later VT_IsPlayer(obj) reads its freed vtable.
 * Sets obj = NULL after the VT_DELETE call.
 *
 * FIXED: a character whose place is off the map starts where it last stood,
 * or in its town. The binary deletes it like any other object, which a player
 * survives, and crashes when it takes it off the map of players.
 *
 * MODIFIED: the skillmod case bounds the index against the array where
 * the binary calls CMobile::SetSkillBonus, which rejects any id the
 * skill manager does not know. Ids 46 to 49 are stored here and refused
 * by the binary.
 *
 * MODIFIED: reads four keys that the binary's saver writes and its loader
 * has no handler for: dc, fs, fa and fw, the deaths and the three combat
 * bytes of a player. The parser pushes 167 key strings and none of these
 * four is among them.
 *
 * CUSTOM (FEAT_SKILL_LOCK): one more key, skilllock, for the skill locks.
 *
 * CUSTOM: acct also reserves the account number, so that no account made
 * later gets the character.
 *
 * CUSTOM: a weapon or a skill that the game files lack ends the server
 * (needWeapon, needSkill). The binary deletes the one and drops the other.
 *
 * FIXED: the binary tests the return of 3 of its 45 sscanf calls and
 * writes the parsed locals regardless, so a short or malformed line
 * stores uninitialised stack into the object. Ours guards 30 of 32 and
 * leaves the field untouched instead. The corpitem case bounds the equip
 * slot the binary indexes unchecked, and pswd copies into a bounded
 * buffer where the binary calls strcpy into a 32-byte field.
 */
static void
LoadDynamic0_ParseBlock(int blockIdx, char *data, int dataLen, CItem *recursiveParent, CLocation *recursiveLoc)
{
	char *p;
	char keybuf[0x4000];
	CItem *obj;
	uint32_t containerSerial;
	int eqpos;
	int blockX = -1, blockY = -1;
	int blockZ = -1;
	CLocation homeLoc;
	int bookStatus;
	int weaponTemplate;
	int quantity;

	CVector loadedSerials;
	static const char vecType = 0;

	int isRecursive = 0;

	CVector_Constructor(&loadedSerials, &vecType);

	if (recursiveParent != NULL || recursiveLoc != NULL)
		isRecursive = 1;
	USED(isRecursive);

	if (recursiveParent != NULL) {
		data += 4;
		blockX = (int16_t)(*(int16_t *)data & 0x3FFF);
		blockY = (int16_t)(*(int16_t *)(data + 2));
		blockZ = (int)(*(int8_t *)(data + 4));
		blockIdx = CBlockManager_GetBlockIndex(&g_SpatialGrid, blockX, blockY, 0);
		data += 5;
		dataLen -= 9;
	}

	if (dataLen < 1) {
		CVector_Destructor(&loadedSerials);
		return;
	}

	p = data;

	p = ReadToken(p, keybuf);

	for (;;) {
		obj = NULL;
		containerSerial = 0;
		eqpos = -1;
		CVector womScrLines;
		int inHash = 1;

		if (strcmp(keybuf, "@") == 0) {
			char typeChar = *p;
			if (typeChar >= 'A' && typeChar <= 'Z')
				typeChar += 0x20;

			switch (typeChar) {
			case 'b': {
				CBulletinBoard *bb = (CBulletinBoard *)OperatorNew(sizeof(CBulletinBoard));
				if (bb != NULL)
					CBulletinBoard_Constructor(bb);
				obj = (CItem *)bb;
				break;
			}
			case 'c':
				obj = (CItem *)OperatorNew(sizeof(CContainer));
				if (obj != NULL)
					CContainer_Constructor((CContainer *)obj);
				break;
			case 'e':
				obj = CEgg_Constructor(OperatorNew(sizeof(CItem)));
				break;
			case 'g': {
				CNPC *npc = (CNPC *)OperatorNew(sizeof(CNPC));
				if (npc != NULL)
					CGuard_Constructor(npc);
				obj = (CItem *)npc;
				break;
			}
			case 'm': {
				CMobile *mob = (CMobile *)OperatorNew(sizeof(CMobile));
				if (mob != NULL)
					CMobile_Constructor(mob);
				obj = (CItem *)mob;
				break;
			}
			case 'n': {
				CNPC *npc = (CNPC *)OperatorNew(sizeof(CNPC));
				if (npc != NULL)
					CResourceMobile_Init(&npc->mobile);
				obj = (CItem *)npc;
				break;
			}
			case 'p': {
				CPlayer *player = (CPlayer *)OperatorNew(sizeof(CPlayer));
				if (player != NULL)
					CPlayer_Constructor(player);
				obj = (CItem *)player;
				break;
			}
			case 's': {
				CNPC *npc = (CNPC *)OperatorNew(sizeof(CNPC));
				if (npc != NULL)
					CShopkeeper_ConstructorNoArgs(npc);
				obj = (CItem *)npc;
				break;
			}
			case 'w':
				obj = (CItem *)OperatorNew(sizeof(CContainer));
				if (obj != NULL)
					CWeapon_ConstructorFromItem(obj);
				break;
			case 'x': {
				CCorpse *corpse = (CCorpse *)OperatorNew(sizeof(CCorpse));
				if (corpse != NULL)
					CCorpse_Constructor(corpse);
				obj = (CItem *)corpse;
				break;
			}
			case 'z': {
				CSignpost *sp = (CSignpost *)OperatorNew(sizeof(CSignpost));
				if (sp != NULL)
					CSignpost_Constructor(sp);
				obj = (CItem *)sp;
				break;
			}
			default:
				break;
			}

			while (*p != '\0')
				p++;
			p++;

			p = ReadToken(p, keybuf);
		} else if (strcmp(keybuf, "end") == 0) {
			break;
		} else {
			break;
		}

		if (obj == NULL)
			obj = CItem_Constructor(OperatorNew(sizeof(CItem)));

		CItem_SetLockdown(obj, 1);

		CLocation_Init(&homeLoc);
		CLocation_Invalidate(&homeLoc);
		bookStatus = -1;
		weaponTemplate = -1;
		if (VT_IsWeapon(obj))
			weaponTemplate = 0;
		quantity = -1;
		CVector_Constructor(&womScrLines, &vecType);

		while (keybuf[0] != '\0') {
			char *val = p;

			if (strcmp(keybuf, "wom_scr") != 0)
				Dynamic_LoadQueuedWomScripts(obj, &womScrLines);

			if (strcmp(keybuf, "id") == 0) {
				uint32_t parsed = (uint32_t)atoi(val);

				if (parsed != 0) {
					if (VT_IsMobile(obj))
						parsed &= 0xBFFFFFFF;
				}

				if (VT_IsPlayer(obj)) {
					World_PreloadPlayerSerial(parsed);
					inHash = 0;
				} else {
					if (World_FindBySerial_Either(parsed)) {
						parsed = 0;
						inHash = 1;
					} else {
						inHash = 0;
					}
				}

				((void (*)(void *, uint32_t))VT_FN(obj, VT_SET_SERIAL))(obj, parsed);

				if (g_World != NULL) {
					uint32_t ns = (obj->serial | 0x40000000);
					if (ns >= g_World->nextSerial)
						g_World->nextSerial = ns + 1;
				}
			} else if (strcmp(keybuf, "type") == 0) {
				CEntity_SetBodyType(obj, (uint16_t)atoi(val));
			} else if (strcmp(keybuf, "hue") == 0) {
				obj->resourceEntity.entity.color = (uint16_t)atoi(val);
			} else if (strcmp(keybuf, "loc") == 0) {
				int x, y, z;
				if (sscanf(val, "%d %d %d", &x, &y, &z) == 3) {
					obj->resourceEntity.entity.location.x = (uint16_t)x;
					obj->resourceEntity.entity.location.y = (uint16_t)y;
					obj->resourceEntity.entity.location.z = (int16_t)z;
				}
			} else if (strcmp(keybuf, "cloc") == 0) {
				int x, y, z;
				if (sscanf(val, "%d %d %d", &x, &y, &z) == 3) {
					CLocation *cloc = (CLocation *)&obj->resourceEntity.nextInContainer;
					cloc->x = (int16_t)x;
					cloc->y = (int16_t)y;
					cloc->z = (int16_t)z;
				}
			} else if (strcmp(keybuf, "cont") == 0) {
				containerSerial = (uint32_t)atoi(val);
			} else if (strcmp(keybuf, "eqpos") == 0) {
				eqpos = atoi(val);
			} else if (strcmp(keybuf, "stat") == 0) {
				// CUSTOM: worlds hold loot and deeds that carry 0x08, which
				// WriteWorld leaves out once they lie on the ground.
				obj->itemFlags = (uint8_t)(atoi(val) & ~0x08);
				CDataManager_SetLockdown(obj, 1);
			} else if (strcmp(keybuf, "flags") == 0) {

				if (VT_IsNPC(obj)) {
					CNPC *npc = (CNPC *)obj;
					npc->behaviorFlags = (uint32_t)atoi(val);
				}
			} else if (strcmp(keybuf, "quan") == 0) {
				quantity = atoi(val);
			} else if (strcmp(keybuf, "name") == 0) {
				if (VT_IsMobile(obj)) {
					CMobile *mob = (CMobile *)obj;
					CMobile_SetName(mob, val);
				}
			} else if (strcmp(keybuf, "dir") == 0) {
				if (VT_IsMobile(obj)) {
					CMobile *mob = (CMobile *)obj;
					mob->direction = (uint8_t)atoi(val);
				}
			} else if (strcmp(keybuf, "str") == 0) {
				if (VT_IsMobile(obj)) {
					CMobile *mob = (CMobile *)obj;
					mob->baseStr = (uint16_t)atoi(val);
				}
			} else if (strcmp(keybuf, "dex") == 0) {
				if (VT_IsMobile(obj)) {
					CMobile *mob = (CMobile *)obj;
					mob->baseDex = (uint16_t)atoi(val);
				}
			} else if (strcmp(keybuf, "int") == 0) {
				if (VT_IsMobile(obj)) {
					CMobile *mob = (CMobile *)obj;
					mob->baseInt = (uint16_t)atoi(val);
				}
			} else if (strcmp(keybuf, "curhp") == 0) {
				if (VT_IsMobile(obj)) {
					CMobile *mob = (CMobile *)obj;
					mob->hp = (uint32_t)atoi(val);
				}
			} else if (strcmp(keybuf, "hp") == 0) {
				if (VT_IsMobile(obj)) {
					CMobile *mob = (CMobile *)obj;
					mob->maxHp = (uint32_t)atoi(val);
					mob->hp = mob->maxHp;
				}
			} else if (strcmp(keybuf, "curmana") == 0) {
				if (VT_IsMobile(obj)) {
					CMobile *mob = (CMobile *)obj;
					mob->mana = (uint32_t)atoi(val);
				}
			} else if (strcmp(keybuf, "mana") == 0) {
				if (VT_IsMobile(obj)) {
					CMobile *mob = (CMobile *)obj;
					mob->maxMana = (uint32_t)atoi(val);
					mob->mana = mob->maxMana;
				}
			} else if (strcmp(keybuf, "curfat") == 0) {
				if (VT_IsMobile(obj)) {
					CMobile *mob = (CMobile *)obj;
					mob->stamina = (uint32_t)atoi(val);
				}
			} else if (strcmp(keybuf, "fat") == 0) {
				if (VT_IsMobile(obj)) {
					CMobile *mob = (CMobile *)obj;
					mob->maxStamina = (uint32_t)atoi(val);
					mob->stamina = mob->maxStamina;
				}
			} else if (strcmp(keybuf, "fame") == 0) {
				if (VT_IsMobile(obj)) {
					CMobile *mob = (CMobile *)obj;
					mob->fame = (int16_t)atoi(val);
				}
			} else if (strcmp(keybuf, "karma") == 0) {
				if (VT_IsMobile(obj)) {
					CMobile *mob = (CMobile *)obj;
					mob->karma = (int16_t)atoi(val);
				}
			} else if (strcmp(keybuf, "not") == 0) {
				if (VT_IsMobile(obj)) {
					CMobile *mob = (CMobile *)obj;
					mob->notoriety = (uint8_t)atoi(val);
				}
			} else if (strcmp(keybuf, "att") == 0) {
				if (VT_IsMobile(obj)) {
					CMobile *mob = (CMobile *)obj;
					mob->attackMode = (uint8_t)atoi(val);
				}
			} else if (strcmp(keybuf, "sex") == 0) {
				if (VT_IsMobile(obj)) {
					CMobile *mob = (CMobile *)obj;
					mob->sex = (uint8_t)atoi(val);
				}
			} else if (strcmp(keybuf, "hung") == 0) {
				if (VT_IsMobile(obj)) {
					CMobile *mob = (CMobile *)obj;
					mob->hunger = (uint8_t)atoi(val);
				}
			} else if (strcmp(keybuf, "stom") == 0) {
				if (VT_IsMobile(obj)) {
					CMobile *mob = (CMobile *)obj;
					mob->stomach = (uint8_t)atoi(val);
				}
			} else if (strcmp(keybuf, "stclk") == 0) {
				if (VT_IsMobile(obj)) {
					CMobile *mob = (CMobile *)obj;
					mob->statClock = (uint32_t)atoi(val);
				}
			} else if (strcmp(keybuf, "lifeclock") == 0) {
				if (VT_IsMobile(obj)) {
					CMobile *mob = (CMobile *)obj;
					mob->lifeclock = (uint32_t)atoi(val);
				}
			} else if (strcmp(keybuf, "movetype") == 0) {
				if (VT_IsMobile(obj)) {
					CMobile *mob = (CMobile *)obj;
					int moveVal = atoi(val);
					CMobile_SetMovementType(mob, (uint8_t)moveVal);
					if (moveVal == 0)
						CMobile_SetStatusFlag(mob, 2, 1);
				}
			} else if (strcmp(keybuf, "lt") == 0) {
				if (VT_IsMobile(obj)) {
					CMobile *mob = (CMobile *)obj;
					mob->lightTime = (uint8_t)atoi(val);
				}
			} else if (strcmp(keybuf, "lv") == 0) {
				if (VT_IsMobile(obj)) {
					CMobile *mob = (CMobile *)obj;
					mob->lightVal = (uint8_t)atoi(val);
				}
			} else if (strcmp(keybuf, "strmod") == 0) {
				if (VT_IsMobile(obj)) {
					CMobile *mob = (CMobile *)obj;
					mob->strBonus = (int16_t)atoi(val);
				}
			} else if (strcmp(keybuf, "dexmod") == 0) {
				if (VT_IsMobile(obj)) {
					CMobile *mob = (CMobile *)obj;
					mob->dexBonus = (int16_t)atoi(val);
				}
			} else if (strcmp(keybuf, "intmod") == 0) {
				if (VT_IsMobile(obj)) {
					CMobile *mob = (CMobile *)obj;
					mob->intBonus = (int16_t)atoi(val);
				}
			} else if (strcmp(keybuf, "clocks") == 0) {

				if (VT_IsMobile(obj)) {
					CMobile *mob = (CMobile *)obj;
					int a, b, c, d;
					if (sscanf(val, "%d %d %d %d", &a, &b, &c, &d) == 4) {
						mob->staminaRegenTimer = (uint32_t)a;
						mob->staminaLossCounter = (int32_t)b;
						mob->manaRegenTimer = (int32_t)c;
						mob->hpRegenTimer = (int32_t)d;
					}
				}
			} else if (strcmp(keybuf, "sfxhit") == 0) {
				if (VT_IsMobile(obj)) {
					CMobile *mob = (CMobile *)obj;
					mob->sfxHit = (uint16_t)atoi(val);
				}
			} else if (strcmp(keybuf, "sfxwashit") == 0) {
				if (VT_IsMobile(obj)) {
					CMobile *mob = (CMobile *)obj;
					mob->sfxWasHit = (uint16_t)atoi(val);
				}
			} else if (strcmp(keybuf, "sfxidle") == 0) {
				if (VT_IsMobile(obj)) {
					CMobile *mob = (CMobile *)obj;
					mob->sfxIdle = (uint16_t)atoi(val);
				}
			} else if (strcmp(keybuf, "sfxnotice") == 0) {
				if (VT_IsMobile(obj)) {
					CMobile *mob = (CMobile *)obj;
					mob->sfxNotice = (uint16_t)atoi(val);
				}
			} else if (strcmp(keybuf, "sfxdie") == 0) {
				if (VT_IsMobile(obj)) {
					CMobile *mob = (CMobile *)obj;
					mob->sfxDie = (uint16_t)atoi(val);
				}
			} else if (strcmp(keybuf, "savedriding") == 0) {
				if (VT_IsMobile(obj)) {
					CMobile *mob = (CMobile *)obj;
					mob->savedRidingSerial = (uint32_t)atoi(val);
				}
			} else if (strcmp(keybuf, "mobflags") == 0) {
				if (VT_IsMobile(obj)) {
					CMobile *mob = (CMobile *)obj;
					CMobile_SetStatusFlagsByte(mob, (uint8_t)atoi(val));
				}
			} else if (strcmp(keybuf, "master") == 0) {
				if (VT_IsMobile(obj)) {
					uint32_t masterSerial = (uint32_t)atoi(val);
					AddDeferredContainerLink(obj, masterSerial, 0);
				}
			} else if (strcmp(keybuf, "mac") == 0) {
				if (VT_IsWeapon(obj))
					CWeapon_SetMaxAC(obj, (uint8_t)atoi(val));
			} else if (strcmp(keybuf, "mhp") == 0) {
				if (VT_IsWeapon(obj))
					CWeapon_SetMaxHP(obj, (uint8_t)atoi(val));
			} else if (strcmp(keybuf, "cct") == 0) {
				if (VT_IsPlayer(obj)) {
					CPlayer *player = (CPlayer *)obj;
					player->creationTime = (uint32_t)atoi(val);
				}
			} else if (strcmp(keybuf, "pflags") == 0) {
				if (VT_IsPlayer(obj)) {
					CPlayer *player = (CPlayer *)obj;
					player->pflags = (uint32_t)atoi(val);
					if (player->pflags & PlayerIsGameMaster)
						CResManager_InsertByRef((CResList *)&g_GMPlayerList, (uintptr_t)player);
				}
			} else if (strcmp(keybuf, "pswd") == 0) {
				if (VT_IsPlayer(obj)) {
					CPlayer *player = (CPlayer *)obj;
					strncpy(player->password, val, 31);
					player->password[31] = '\0';
				}
			} else if (strcmp(keybuf, "playage") == 0) {
				if (VT_IsPlayer(obj)) {
					CPlayer *player = (CPlayer *)obj;
					player->playAge = (uint32_t)atoi(val);
				}

			} else if (strcmp(keybuf, "acct") == 0) {

				if (VT_IsPlayer(obj)) {
					CPlayer *player = (CPlayer *)obj;
					int a, b;
					if (sscanf(val, "%d %d", &a, &b) == 2) {
						player->accountNum = (uint32_t)a;
						player->characterNum = (uint32_t)b;
						Account_ReserveNum(player->accountNum);
					}
				}
			} else if (strcmp(keybuf, "lastvalidloc") == 0) {
				if (VT_IsPlayer(obj)) {
					CPlayer *player = (CPlayer *)obj;
					int x, y, z;
					if (sscanf(val, "%d %d %d", &x, &y, &z) == 3) {
						player->lastValidLocation.x = (uint16_t)x;
						player->lastValidLocation.y = (uint16_t)y;
						player->lastValidLocation.z = (int16_t)z;
					}
				}
			} else if (strcmp(keybuf, "tsk") == 0) {
				if (VT_IsPlayer(obj)) {
					CMobile *mob = (CMobile *)obj;
					int idx;
					uint32_t timer;
					if (sscanf(val, "%d %u", &idx, &timer) == 2) {
						if (timer == 0)
							timer = 0x33FA0481;
						mob->skillTimers[idx] = timer;
					}
				}
			} else if (strcmp(keybuf, "skilllock") == 0) {
				if (VT_IsPlayer(obj)) {
					CPlayer *player = (CPlayer *)obj;
					int idx, lock;
					if (sscanf(val, "%d %d", &idx, &lock) == 2) {
						if (idx >= 0 && idx < 50 && lock >= SkillLockUp && lock <= SkillLockStop)
							player->skillLocks[idx] = (uint8_t)lock;
					}
				}
			} else if (strcmp(keybuf, "skill") == 0) {
				if (VT_IsMobile(obj)) {
					CMobile *mob = (CMobile *)obj;
					int idx, value;
					if (sscanf(val, "%d %d", &idx, &value) == 2) {
						needSkill(idx);
						CMobile_SetSkill(mob, (int8_t)idx, (uint16_t)value);
					}
				}
			} else if (strcmp(keybuf, "skillmod") == 0) {

				if (VT_IsMobile(obj)) {
					CMobile *mob = (CMobile *)obj;
					int idx, value;
					if (sscanf(val, "%d %d", &idx, &value) == 2) {
						if (idx >= 0 && idx < 50)
							mob->skillBonuses[idx] = (int16_t)value;
					}
				}
			} else if (strcmp(keybuf, "r") == 0) {
				int rv1, rv2, rv3, rv4, rv5;
				int owed, bank, n;

				n = sscanf(val, "%d %d %d %d %d %d %d", &rv1, &rv2, &rv3, &rv4, &rv5, &owed, &bank);
				if (n >= 5)
					CResourceEntity_AddNode(obj, rv1, rv2, rv3, rv4, rv5, 1);
				// CUSTOM (FEAT_CLOSED_ECONOMY): ResBank_TakeStock settles
				// what the thing owes.
				if (feat(FEAT_CLOSED_ECONOMY) && n >= 5 && rv2 == 3) {
					CResourceNode *node = CResourceEntity_FindNode(obj, (uint16_t)rv1, 3);

					if (node != NULL && n == 7) {
						node->owed = owed;
						node->bank = bank;
					} else if (node != NULL && VT_IsNPC(obj)) {
						node->owed = RESNODE_DEBT_UNKNOWN;
					}
				}
			} else if (strcmp(keybuf, "job") == 0) {
				{
					CNPC *npc = (CNPC *)obj;
					npc->npcJob = (char *)CScriptManager_InternString(&g_ScriptManager, val);
				}
			} else if (strcmp(keybuf, "town") == 0) {
				if (VT_IsNPC(obj)) {
					CNPC *npc = (CNPC *)obj;
					npc->npcTown = (char *)CScriptManager_InternString(&g_ScriptManager, val);
				}
			} else if (strcmp(keybuf, "npcflee") == 0) {
				if (VT_IsNPC(obj)) {
					CNPC *npc = (CNPC *)obj;
					npc->npcFlee = (uint8_t)atoi(val);
				}
			} else if (strcmp(keybuf, "ltype") == 0) {
				if (VT_IsPlayer(obj)) {
					CPlayer *player = (CPlayer *)obj;
					player->bodyType = (uint16_t)atoi(val);
				}
			} else if (strcmp(keybuf, "stateInfo") == 0) {
				if (VT_IsNPC(obj)) {
					CNPC *npc = (CNPC *)obj;
					int a, b, c, d;
					if (sscanf(val, "%d %d %d %d", &a, &b, &c, &d) == 4) {
						npc->npcInfo1_0 = (uint32_t)a;
						npc->aiState = (uint32_t)b;
						npc->ltype = (uint32_t)c;
						npc->stateInfo2 = (uint32_t)d;
					}
				}
			} else if (strcmp(keybuf, "npcInfo1") == 0) {
				if (VT_IsNPC(obj)) {
					CNPC *npc = (CNPC *)obj;
					int a, b, c, d;
					if (sscanf(val, "%d %d %d %d", &a, &b, &c, &d) == 4) {
						npc->npcInfo1_0 = (uint32_t)a;
						npc->npcInfo1_1 = (uint32_t)b;
						npc->tickCount = (uint32_t)c;
						npc->npcInfo1_3 = (uint32_t)d;
					}
				}
			} else if (strcmp(keybuf, "npcInfo2") == 0) {
				if (VT_IsNPC(obj)) {
					CNPC *npc = (CNPC *)obj;
					int a, b;
					if (sscanf(val, "%d %d", &a, &b) == 2) {
						npc->speechCounter = (uint8_t)a;
						npc->npcCombatTarget = (uint32_t)b;
					}
				}
			} else if (strcmp(keybuf, "followObjs") == 0) {
				if (VT_IsNPC(obj)) {
					CNPC *npc = (CNPC *)obj;
					int a, b, c;
					if (sscanf(val, "%d %d %d", &a, &b, &c) == 3) {
						npc->followObj1 = (uint32_t)a;
						npc->followObj2 = (uint32_t)b;
						npc->followObj3 = (uint32_t)c;
					}
				}
			} else if (strcmp(keybuf, "desireLoc") == 0) {
				if (VT_IsNPC(obj)) {
					CNPC *npc = (CNPC *)obj;
					int x, y, z;
					if (sscanf(val, "%d %d %d", &x, &y, &z) == 3) {
						npc->desireLoc.x = (uint16_t)x;
						npc->desireLoc.y = (uint16_t)y;
						npc->desireLoc.z = (int16_t)z;
					}
				}
			} else if (strcmp(keybuf, "lastDesireLoc") == 0) {
				if (VT_IsNPC(obj)) {
					CNPC *npc = (CNPC *)obj;
					int x, y, z;
					if (sscanf(val, "%d %d %d", &x, &y, &z) == 3) {
						npc->lastDesireLoc.x = (uint16_t)x;
						npc->lastDesireLoc.y = (uint16_t)y;
						npc->lastDesireLoc.z = (int16_t)z;
					}
				}
			} else if (strcmp(keybuf, "loiterInfo") == 0) {
				if (VT_IsNPC(obj)) {
					CNPC *npc = (CNPC *)obj;
					int x, y, z, d;
					if (sscanf(val, "%d %d %d %d", &x, &y, &z, &d) == 4) {
						npc->loiterLoc.x = (uint16_t)x;
						npc->loiterLoc.y = (uint16_t)y;
						npc->loiterLoc.z = (int16_t)z;
						npc->loiterData = (uint32_t)d;
					}
				}
			} else if (strcmp(keybuf, "homeLoc") == 0) {
				if (VT_IsNPC(obj)) {
					CNPC *npc = (CNPC *)obj;
					int x, y, z;
					if (sscanf(val, "%d %d %d", &x, &y, &z) == 3) {
						npc->homeLoc.x = (uint16_t)x;
						npc->homeLoc.y = (uint16_t)y;
						npc->homeLoc.z = (int16_t)z;
					}
				}
			} else if (strcmp(keybuf, "homeInfo") == 0) {
				if (VT_IsNPC(obj)) {
					CNPC *npc = (CNPC *)obj;
					int a, b, c;
					if (sscanf(val, "%d %d %d", &a, &b, &c) == 3) {
						npc->homeInfo1 = (uint8_t)a;
						npc->homeInfo2 = (uint8_t)b;
						npc->homeInfo3 = (uint32_t)c;
					}
				}
			} else if (strcmp(keybuf, "template") == 0) {
				if (VT_IsDynamic(obj))
					CItem_AttachTemplate(obj, (uint16_t)atoi(val));
			} else if (strcmp(keybuf, "decayCount") == 0) {
				{
					int dc = atoi(val);
					if (dc < 0)
						dc = 0xFF;
					obj->decayCount = (uint8_t)dc;
				}
			} else if (strcmp(keybuf, "frame") == 0) {
				if (((int (*)(void *))VT_FN(obj, VT_IS_DOOR))(obj))
					CItem_SetOpen(obj, atoi(val));
			} else if (strcmp(keybuf, "deftexthue") == 0) {
				if (VT_IsMobile(obj)) {
					CMobile *mob = (CMobile *)obj;
					mob->speechHue = (uint16_t)atoi(val);
				}
			} else if (strcmp(keybuf, "restockCounter") == 0) {
				if (VT_IsVendor(obj)) {
					CNPC *npc = (CNPC *)obj;
					npc->restockCounter = (uint32_t)atoi(val);
				}
			} else if (strcmp(keybuf, "chp") == 0) {
				if (VT_IsWeapon(obj))
					CWeapon_SetCurHP(obj, (uint8_t)atoi(val));
			} else if (strcmp(keybuf, "qual") == 0) {
				bookStatus = atoi(val);
			} else if (strcmp(keybuf, "owner") == 0) {
				CItem_SetMsgOwner(obj, (uint32_t)atoi(val));
			} else if (strcmp(keybuf, "sid") == 0) {
				if (VT_IsPlayer(obj)) {
					CPlayer *player = (CPlayer *)obj;
					int i;
					uint32_t sid = (uint32_t)atoi(val);
					for (i = 0; i < 8; i++) {
						if (player->targetHistory[i] == 0) {
							player->targetHistory[i] = sid;
							break;
						}
					}
				}
			} else if (strcmp(keybuf, "dc") == 0) {
				if (VT_IsPlayer(obj)) {
					CPlayer *player = (CPlayer *)obj;
					player->deathCount = (uint32_t)atoi(val);
				}
			} else if (strcmp(keybuf, "fs") == 0) {
				if (VT_IsMobile(obj)) {
					CMobile *mob = (CMobile *)obj;
					mob->combatByte2 = (uint8_t)atoi(val);
				}
			} else if (strcmp(keybuf, "fw") == 0) {
				if (VT_IsMobile(obj)) {
					CMobile *mob = (CMobile *)obj;
					mob->combatByte4 = (uint8_t)atoi(val);
				}

			} else if (strcmp(keybuf, "state") == 0) {
				uint8_t stateVal = (uint8_t)atoi(val);
				((void (*)(CItem *, int))VT_FN(obj, VT_APPLY_STATUS_FLAGS))(obj, stateVal);
			} else if (strcmp(keybuf, "frag") == 0) {
				if (VT_IsNPC(obj)) {
					CString fragStr;
					CString_Constructor(&fragStr, val);
					CNPC_AddFragment((CNPC *)obj, &fragStr);
					CString_Destructor(&fragStr);
				}

			} else if (strcmp(keybuf, "res") == 0) {
				{
					int v[9];
					if (sscanf(val, "%d %d %d %d %d %d %d %d %d", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6], &v[7], &v[8]) == 9) {
						CResourceEntity_AddNode(obj, v[8], v[3], v[0], v[1], v[2], 1);
					}
				}
			} else if (strcmp(keybuf, "newres") == 0) {
				{
					int rv1, rv2, rv3, rv4, rv5, rv6, rv7;
					if (sscanf(val, "%d %d %d %d %d %d %d", &rv1, &rv2, &rv3, &rv4, &rv5, &rv6, &rv7) >= 5) {
						CResourceEntity_AddNode(obj, rv1, rv2, rv3, rv4, rv5, 1);
					}
				}
			} else if (strcmp(keybuf, "nres2") == 0) {
				{
					int rv1, rv2, rv3, rv4, rv5, rv6, rv7, rv8;
					if (sscanf(val, "%d %d %d %d %d %d %d %d", &rv1, &rv2, &rv3, &rv4, &rv5, &rv6, &rv7, &rv8) >= 5) {
						CResourceEntity_AddNode(obj, rv1, rv2, rv3, rv4, rv5, 1);
					}
				}

			} else if (strcmp(keybuf, "wtemp") == 0) {
				if (VT_IsWeapon(obj)) {
					int templateId = 0xFF;
					sscanf(val, "%d", &templateId);
					needWeapon(templateId);
					if (!CWeapon_SetWeaponDef(obj, (uint8_t)templateId))
						inHash = 1;
				}
			} else if (strcmp(keybuf, "wcstr") == 0) {
				if (VT_IsWeapon(obj)) {
					char diceStr[256];
					CWeaponDice dice;
					if (sscanf(val, "%s", diceStr) == 1)
						CWeapon_SetDamageDice(obj, CDiceRoll_InitParse(&dice, diceStr));
				}
			} else if (strcmp(keybuf, "wom_var") == 0) {
				if (obj->serial != 0)
					ObjVar_LoadFromLine(obj->serial, val);

			} else if (strcmp(keybuf, "script") == 0) {

			} else if (strcmp(keybuf, "wom_scr") == 0) {
				if (obj->serial != 0)
					CVector_PushBack(&womScrLines, (uintptr_t)val);

			} else if (strcmp(keybuf, "shopscr") == 0) {
				{
					CString valStr;
					CString_Constructor(&valStr, val);
					CItem_SetShopScript(obj, &valStr);
					CString_Destructor(&valStr);
				}
			} else if (strcmp(keybuf, "callback") == 0) {
				if (obj->serial != 0)
					CEntity_LoadTimers((CItem *)obj, val);
			} else if (strcmp(keybuf, "corpitem") == 0) {
				if (((int (*)(void *))VT_FN(obj, VT_HAS_CORPSE_EQ))(obj)) {
					CCorpse *corpse = (CCorpse *)obj;
					int slot;
					uint32_t serial;
					if (sscanf(val, "%d %u", &slot, &serial) == 2) {
						if (slot >= 0 && slot < 26)
							corpse->equipSlots[slot] = serial;
					}
				}
			} else if (strcmp(keybuf, "corpsetype") == 0) {
				if (((int (*)(void *))VT_FN(obj, VT_HAS_CORPSE_EQ))(obj))
					CCorpse_SetCorpseBodyType((CCorpse *)obj, (uint16_t)atoi(val));
			} else if (strcmp(keybuf, "vect") == 0) {
				if (VT_IsSpatial(obj)) {
					int x, y;
					if (sscanf(val, "%d %d", &x, &y) == 2) {
						PlotOnMap((CSignpost *)obj, 1, 0, (uint16_t)x, (uint16_t)y);
					}
				}
			} else if (strcmp(keybuf, "weapontemplate") == 0) {
				if (VT_IsWeapon(obj)) {
					weaponTemplate = 0xFF;
					sscanf(val, "%d", &weaponTemplate);
				}
			} else if (strcmp(keybuf, "skillslush") == 0) {
				if (VT_IsMobile(obj)) {
					CMobile *mob = (CMobile *)obj;
					mob->skillWeightBudget = (uint32_t)atoi(val);
				}
			} else if (strcmp(keybuf, "home") == 0) {
				{
					int x, y, z;
					if (sscanf(val, "%d %d %d", &x, &y, &z) == 3) {
						homeLoc.x = (uint16_t)x;
						homeLoc.y = (uint16_t)y;
						homeLoc.z = (int16_t)z;
					}
				}
			} else if (strcmp(keybuf, "lastloc") == 0) {
				{
					int x, y, z;
					if (sscanf(val, "%d %d %d", &x, &y, &z) == 3)
						CItem_SetLastLocation(obj, (int16_t)x, (int16_t)y, (int16_t)z);
				}
			} else if (strcmp(keybuf, "lastcontloc") == 0) {
				{
					int x, y, z;
					if (sscanf(val, "%d %d %d", &x, &y, &z) == 3)
						CItem_SetLastContainerLocation(obj, (int16_t)x, (int16_t)y, (int16_t)z);
				}
			} else if (strcmp(keybuf, "lastmob") == 0) {
				CItem_SetLastMobile(obj, (uint32_t)atoi(val));
			} else if (strcmp(keybuf, "lastmobeqpos") == 0) {
				CItem_SetLastMobileEquipPos(obj, (uint16_t)atoi(val));
			} else if (strcmp(keybuf, "lastcont") == 0) {
				CItem_SetLastContainer(obj, (uint32_t)atoi(val));
			} else if (strcmp(keybuf, "mapextents") == 0) {
				if (VT_IsSpatial(obj)) {
					CSignpost *sp = (CSignpost *)obj;
					int v[6];
					if (sscanf(val, "%d %d %d %d %d %d", &v[0], &v[1], &v[2], &v[3], &v[4], &v[5]) == 6) {
						sp->mapExtent[0] = (int16_t)v[0];
						sp->mapExtent[1] = (int16_t)v[1];
						sp->mapExtent[2] = (int16_t)v[2];
						sp->mapExtent[3] = (int16_t)v[3];
						sp->mapExtent[4] = (int16_t)v[4];
						sp->mapExtent[5] = (int16_t)v[5];
					}
				}
			} else if (strcmp(keybuf, "multitype") == 0) {
				if (strcmp(val, "slave") == 0)
					CItem_SetMultiSlave(obj);
				else if (strcmp(val, "component") == 0)
					CItem_SetMultiComponent(obj);
			} else if (strcmp(keybuf, "slave") == 0) {
				CItem_SetMultiSlave(obj);
			} else if (strcmp(keybuf, "component") == 0) {
				CItem_SetMultiComponent(obj);
			} else if (strcmp(keybuf, "multiflags") == 0) {
				if (CItem_HasMulti(obj)) {
					CMultiComponent *mc = CItem_GetMulti(obj);
					CMultiComponent_SetFlags(mc, (uint8_t)atoi(val));
				}
			} else if (strcmp(keybuf, "multislave") == 0) {
				if (CItem_HasMulti(obj)) {
					CMultiComponent *mc = CItem_GetMulti(obj);
					CMultiComponent_SetSerial(mc, (uint32_t)atoi(val));
				}
			} else if (strcmp(keybuf, "multioffset") == 0) {
				if (CItem_HasMulti(obj)) {
					CMultiComponent *mc = CItem_GetMulti(obj);
					int ox, oy, oz;
					if (sscanf(val, "%d %d %d", &ox, &oy, &oz) == 3) {
						CLocation loc;
						loc.x = (uint16_t)(int16_t)ox;
						loc.y = (uint16_t)(int16_t)oy;
						loc.z = (uint16_t)(int16_t)oz;
						CMultiComponent_SetOffset(mc, &loc);
					}
				}
			} else if (strcmp(keybuf, "multicomponent") == 0) {
				if (CItem_IsMultiOwner(obj)) {
					CMultiSlave *ms = CItem_GetMultiSlave(obj);
					CMultiSlave_AddComponent(ms, (uint32_t)atoi(val));
				}
			} else if (strcmp(keybuf, "mtypeid") == 0) {
				if (CItem_IsMultiOwner(obj)) {
					CMultiSlave *ms = CItem_GetMultiSlave(obj);
					CMultiSlave_SetTypeId(ms, atoi(val));
				}
			} else if (strcmp(keybuf, "mcarry") == 0) {
				if (CItem_IsMultiOwner(obj)) {
					CMultiSlave *ms = CItem_GetMultiSlave(obj);
					CMultiSlave_SetCarry(ms, (uint32_t)atoi(val));
				}
			} else if (strcmp(keybuf, "mrange") == 0) {
				if (CItem_IsMultiOwner(obj)) {
					CMultiSlave *ms = CItem_GetMultiSlave(obj);
					CMultiSlave_SetRange(ms, (uint16_t)atoi(val));
				}
			} else if (strcmp(keybuf, "frnd") == 0) {
				if (VT_IsPlayer(obj)) {
					CPlayer *player = (CPlayer *)obj;
					if (player->friendCount != 0) {
						uint32_t *newList;
						player->friendCount++;
						newList = (uint32_t *)OperatorNew(player->friendCount * sizeof(uint32_t));
						memcpy(newList, player->friendList, (player->friendCount - 1) * sizeof(uint32_t));
						if (player->friendList != NULL)
							OperatorDelete(player->friendList);
						player->friendList = newList;
						player->friendList[player->friendCount - 1] = (uint32_t)atoi(val);
					} else {
						player->friendCount = 1;
						player->friendList = (uint32_t *)OperatorNew(sizeof(uint32_t));
						player->friendList[0] = (uint32_t)atoi(val);
					}
				}
			} else if (strcmp(keybuf, "frndallw") == 0) {
				if (VT_IsPlayer(obj)) {
					CPlayer *player = (CPlayer *)obj;
					if (player->friendAllowCount != 0) {
						uint32_t *newList;
						player->friendAllowCount++;
						newList = (uint32_t *)OperatorNew(player->friendAllowCount * sizeof(uint32_t));
						memcpy(newList, player->friendAllowList, (player->friendAllowCount - 1) * sizeof(uint32_t));
						if (player->friendAllowList != NULL)
							OperatorDelete(player->friendAllowList);
						player->friendAllowList = newList;
						player->friendAllowList[player->friendAllowCount - 1] = (uint32_t)atoi(val);
					} else {
						player->friendAllowCount = 1;
						player->friendAllowList = (uint32_t *)OperatorNew(sizeof(uint32_t));
						player->friendAllowList[0] = (uint32_t)atoi(val);
					}
				}
			} else if (strcmp(keybuf, "attacking") == 0) {
				if (VT_IsMobile(obj)) {
					CMobile *mob = (CMobile *)obj;
					Dynamic_ParseDeferredSerial(obj, &mob->combatTargetList, val);
				}
			} else if (strcmp(keybuf, "attackedby") == 0) {
				if (VT_IsMobile(obj)) {
					CMobile *mob = (CMobile *)obj;
					Dynamic_ParseDeferredSerial(obj, &mob->attackerList, val);
				}
			} else if (strcmp(keybuf, "fa") == 0) {
				if (VT_IsMobile(obj)) {
					CMobile *mob = (CMobile *)obj;
					mob->combatByte3 = (uint8_t)atoi(val);
				}
			}

			while (*p != '\0')
				p++;
			p++;

			p = ReadToken(p, keybuf);
		}

		Dynamic_LoadQueuedWomScripts(obj, &womScrLines);

		if (CMobile_GetSerial((CMobile *)obj) == 0)
			inHash = 1;

		if (!CLocation_IsInvalid(&homeLoc)) {
			if ((CEntity_GetBodyType(obj) & 0xFFFF) != 0xEB0)
				CItem_SetHome(obj, &homeLoc);
		}

		if (bookStatus >= 0) {
			if (CItem_IsWritableBook(obj))
				CItem_SetBookStatus(obj, (uint8_t)bookStatus);
		}

		if (VT_IsWeapon(obj)) {
			needWeapon(CItem_GetWordProp(obj) & 0xFFFF);
			if (weaponTemplate >= 0) {
				if (!CItem_LoadWeaponDef(obj, weaponTemplate))
					inHash = 1;
			} else {
				if (!CWeaponManager_WeaponDefExists(&g_WeaponManager, CItem_GetWeaponDefId(obj)))
					inHash = 1;
			}
		}

		if (quantity >= 0) {
			if (CItem_IsWritableBook(obj))
				CItem_SetBookPages(obj, (uint16_t)quantity);
			else if (CItem_IsRunebook(obj))
				CItem_SetBookNum(obj, (uint16_t)quantity);
			else
				CItem_GetTiledataQuantity(obj);
		}

		CItem_CheckOverloadedWeight(obj);

		if (VT_IsMobile(obj))
			CMobile_SetupMasksFromObjVars((CMobile *)obj);

		if (inHash) {
			if (obj->serial == 0) {
				g_DeleteAllowed = 1;
				g_WorldActive2 = 0;
				if (obj != NULL)
					((void (*)(void *))VT_FN(obj, VT_DELETE))(obj);
				g_WorldActive2 = 1;
			} else {
				g_DeleteAllowed = 1;
				if (obj != NULL)
					((void (*)(void *))VT_FN(obj, VT_DELETE))(obj);
				g_DeleteAllowed = 0;
			}
			obj = NULL;
		}

		if (obj == NULL)
			goto done_with_object;

		if (containerSerial != 0) {
			CItem *parent = NULL;

			if (recursiveLoc == NULL && recursiveParent == NULL) {
				parent = FindParentInBlock(g_MapBlocks[blockIdx].itemHead, containerSerial);
			} else {
				parent = FindParentBySerial(containerSerial);
			}

			if (parent == NULL)
				parent = (CItem *)CPlayerList_FindBySerial(containerSerial);

			if (parent != NULL) {
				if (CMobile_GetSerial((CMobile *)parent) == CMobile_GetSerial((CMobile *)obj))
					parent = NULL;
			}

			if (parent == NULL) {
				if (obj != NULL)
					CItem_SetLockdown(obj, 0);
				if (obj != NULL)
					((void (*)(void *))VT_FN(obj, VT_DELETE))(obj);
				obj = NULL;
			} else if (eqpos != -1) {
				// VT_IsMobile, result unused.
				VT_IsMobile(parent);
				int equipped = ((int (*)(void *, void *, int))VT_FN(obj, VT_EQUIP_ON_MOBILE))(obj, parent, (uint8_t)eqpos);
				if (!equipped) {
					// Dead store of parent.
					USED(parent);
					if (obj != NULL)
						CItem_SetLockdown(obj, 0);
					if (obj != NULL)
						((void (*)(void *))VT_FN(obj, VT_DELETE))(obj);
					obj = NULL;
				}
			} else {
				((void (*)(void *, void *, void *))VT_FN(obj, VT_ADD_TO_CONTAINER))(obj, parent, &obj->resourceEntity.entity.location);
			}

			// CEntity_GetBodyType, result unused.
			if (obj != NULL)
				CEntity_GetBodyType(obj);
		} else {

			if (recursiveLoc != NULL)
				CLocation_AddWrappedTo(obj, recursiveLoc);

			// Path unused: recursiveParent always NULL from caller.
			if (recursiveParent != NULL) {
				CLocation_Set(&obj->resourceEntity.entity.location, (int16_t)blockX, (int16_t)blockY, (int16_t)blockZ);
			}

			if (VT_IsPlayer(obj))
				bringBackToMap((CPlayer *)obj);

			if (!CBlockManager_IsValidCoord(&g_SpatialGrid, obj->resourceEntity.entity.location.x, obj->resourceEntity.entity.location.y)) {
				if (obj != NULL)
					CItem_SetLockdown(obj, 0);
				if (obj != NULL)
					((void (*)(void *))VT_FN(obj, VT_DELETE))(obj);
				obj = NULL;
			} else {
				// CEntity_GetBodyType, result unused.
				if (obj != NULL)
					CEntity_GetBodyType(obj);

				if (CItem_HasMulti(obj)) {
					CMultiComponent_SetValid(CItem_GetMulti(obj), 0);
					((void (*)(void *, void *))VT_FN(obj, VT_DROP_AT_FEET))(obj, &obj->resourceEntity.entity.location);
					CMultiComponent_SetValid(CItem_GetMulti(obj), 1);
				} else {
					((void (*)(void *, void *))VT_FN(obj, VT_DROP_AT_FEET))(obj, &obj->resourceEntity.entity.location);
				}
			}
		}

		if (obj != NULL) {
			int isEgg = ((int (*)(void *))VT_FN(obj, VT_ITEM_CHECK_9C))(obj);
			if (isEgg) {
				int bi2 = CBlockManager_GetBlockIndexFromLoc(&g_SpatialGrid, &obj->resourceEntity.entity.location, 0);
				CBlock *blk = &g_SpatialGrid.cells[bi2];
				if (blk->chunkEgg == NULL) {
					blk->chunkEgg = obj;
				} else {
					g_ProcessingEggs = 1;
					if (obj != NULL)
						((void (*)(void *))VT_FN(obj, VT_DELETE))(obj);
					g_ProcessingEggs = 0;
					// FIXED: the binary does not set
					// obj = NULL here, causing a
					// use-after-free.
					obj = NULL;
				}
			}
		}

		if (obj != NULL) {
			if (!ValidateInWorld(obj))
				obj = NULL;
		}

		// Path unused: recursiveParent/recursiveLoc always NULL.
		if (obj != NULL && (recursiveParent != NULL || recursiveLoc != NULL)) {
			uint32_t savedSerial = CMobile_GetSerial((CMobile *)obj);
			int savedLoading = g_World->isLoading;
			g_World->isLoading = 0;
			Entity_ExecuteEvent(&obj->resourceEntity.entity, 0x32);
			g_World->isLoading = savedLoading;

			if (CWorld_FindBySerial(g_World, savedSerial) != obj)
				obj = NULL;

			if (obj != NULL && VT_IsNPC(obj) && CItem_HasTagDefs(obj)) {
				if (CResourceEntity_HasTag(obj, "wasFollowing", 4)) {
					uint32_t wasSerial;
					CResourceEntity_GetTagObj(obj, "wasFollowing", &wasSerial);
					if (CWorld_FindBySerial(g_World, wasSerial) != NULL) {
						CResourceEntity_RemoveObjVar(obj, "wasFollowing");
						Script_followNpc(obj->serial, wasSerial, 0);
						CNPC_Heartbeat((CNPC *)obj);
					}
				}
			}
		}

		if (obj != NULL)
			CItem_SetLockdown(obj, 0);

		if (obj != NULL && CItem_HasScripts(obj)) {
			if (recursiveParent == NULL && recursiveLoc == NULL) {
				if (g_pendingLoad) {
					CVector_PushBack(&g_deferredLoadedSerials, CMobile_GetSerial((CMobile *)obj));
				} else {
					uint32_t ser = CMobile_GetSerial((CMobile *)obj);
					CVector_PushBack(&loadedSerials, ser);
				}
			}
		}

		if (obj != NULL) {
			if (obj->resourceEntity.entity.removedFromWorld) {
				if (!VT_IsPlayer(obj)) {
					if (obj != NULL) {
						((void (*)(void *))VT_FN(obj, VT_DELETE))(obj);
					}
					obj = NULL;
				}
			}
		}

		if (obj != NULL) {
			if (VT_IsPlayer(obj)) {
				int savedLoading2 = g_World->isLoading;
				g_World->isLoading = 0;
				SendStatusToPlayer((CMobile *)obj, (CPlayer *)obj, obj->serial, 1);
				g_World->isLoading = savedLoading2;
				if (CPlayer_IsGameMaster((CPlayer *)obj)) {
					CPlayer_AddToGMCallQueue((CPlayer *)obj);
				}
			}
		}

done_with_object:
		CVector_Destructor(&womScrLines);
		while (*p != '\0')
			p++;
		p++;
		p = ReadToken(p, keybuf);
	}

	if (!g_pendingLoad) {
		uintptr_t *iter;
		int savedLoading;
		for (iter = (uintptr_t *)loadedSerials.begin; iter != (uintptr_t *)loadedSerials.end; iter++) {
			CItem *ent = CWorld_FindBySerial(g_World, (uint32_t)*iter);
			savedLoading = g_World->isLoading;
			g_World->isLoading = 0;
			if (ent != NULL) {
				Entity_ExecuteEvent(&ent->resourceEntity.entity, 0x36);
			}
			g_World->isLoading = savedLoading;
		}
	}

	CVector_Destructor(&loadedSerials);

	USED(blockX);
	USED(blockY);
}

/*
 * Custom - SetSaveFile
 *
 * Names the files that a save of path works with. fopen_ServerSide lowercases
 * every path it opens, and link, rename and unlink take a path as it is.
 */
static void
SetSaveFile(SaveFile *file, const char *path, const char *bkp)
{
	snprintf(file->path, sizeof(file->path), "%s", path);
	snprintf(file->bkp, sizeof(file->bkp), "%s", bkp);
	snprintf(file->tmp, sizeof(file->tmp), "%s.tmp", path);
	strlwr(file->path);
	strlwr(file->bkp);
	strlwr(file->tmp);
}

/*
 * Custom - listSaveFiles
 *
 * Names the files of a save in the order in which they take their place, and
 * returns how many they are: the index of the world, under
 * FEAT_CLOSED_ECONOMY the resource bank that it was drained from, and its
 * data.
 */
static int
listSaveFiles(SaveFile files[3])
{
	char bank[256];
	char bankBkp[256];
	int n = 0;

	SetSaveFile(&files[n++], GLOBAL_file_dynidx0_mul, GLOBAL_file_dynidx0_bkp);
	if (feat(FEAT_CLOSED_ECONOMY)) {
		snprintf(bank, sizeof(bank), "../.rundir/%s/resbank.mul", g_Config.serverName);
		snprintf(bankBkp, sizeof(bankBkp), "../.rundir/%s/resbank.bkp", g_Config.serverName);
		SetSaveFile(&files[n++], bank, bankBkp);
	}
	SetSaveFile(&files[n++], GLOBAL_file_dynamic0_mul, GLOBAL_file_dynamic0_bkp);
	return n;
}

/*
 * Custom - CommitSaveFiles
 *
 * Renames the new files of a save over those of the last one, which stay as
 * .bkp hard links. Replaces the demo build's byte-copy .mul-to-.bkp backup
 * step. A file system or a file of root's that takes no hard link has no
 * backup. All the backups are there before the first rename, and a rename that
 * fails puts them back, so that the files stay those of one save. Where that
 * fails too, the other new files stay for finishSave. Returns 0, or the errno
 * of the first rename that failed.
 */
static int
CommitSaveFiles(SaveFile *files, int n)
{
	int i, done;
	int err;

	for (i = 0; i < n; i++) {
		unlink(files[i].bkp);
		link(files[i].path, files[i].bkp);
	}
	for (done = 0; done < n; done++) {
		if (rename(files[done].tmp, files[done].path) == 0)
			continue;
		err = errno;
		for (i = done - 1; i >= 0; i--) {
			if (rename(files[i].bkp, files[i].path) != 0)
				return err;
		}
		for (i = n - 1; i >= done; i--)
			unlink(files[i].tmp);
		return err;
	}
	return 0;
}

/*
 * Custom - readSave
 *
 * Returns the contents of a data file, which the caller frees, and their size.
 * Returns NULL with errno set when it cannot read them.
 */
static char *
readSave(const char *path, long *size)
{
	FILE *fp;
	char *data = NULL;

	fp = fopen(path, "rb");
	if (fp == NULL)
		return NULL;
	if (fseek(fp, 0, SEEK_END) == 0 && (*size = ftell(fp)) >= 0 && fseek(fp, 0, SEEK_SET) == 0)
		data = malloc(*size + 1);
	if (data != NULL && fread(data, 1, *size, fp) != (size_t)*size) {
		free(data);
		data = NULL;
		errno = EIO;
	}
	fclose(fp);
	return data;
}

/*
 * Custom - isBlock
 *
 * Tells whether the size bytes at block are a whole block of a save. A zero
 * byte ends each line, an empty line each thing, and the line "end" the block.
 * Two empty lines in a row are a hole, which a broken file system leaves.
 */
static int
isBlock(const char *block, long size)
{
	const char *line, *end = block + size;
	int empty = 0;

	if (size < 4 || memcmp(end - 4, "end", 4) != 0)
		return 0;
	for (line = block; line < end; line += strlen(line) + 1) {
		empty = *line == '\0' ? empty + 1 : 0;
		if (empty == 2)
			return 0;
	}
	return 1;
}

/*
 * Custom - checkSave
 *
 * Tells whether an index and a data file are of one save: the data have each
 * block that the index lists, whole, and nothing else. Up to 7 bytes may
 * follow, since the data in .rundir ended in their own length until 2026. The
 * map has to have all the blocks of the index, or the next save would lack the
 * others. Otherwise why gets what is wrong, up to size bytes.
 */
static int
checkSave(const char *indexPath, const char *dataPath, char *why, size_t size)
{
	FILE *index;
	char *data;
	int32_t entry[3];
	long blockEnd, dataSize, dataEnd = 0, listed = 0;
	int entries = 0;
	int ok = 1;

	index = fopen(indexPath, "rb");
	if (index == NULL) {
		snprintf(why, size, "%s: %s", indexPath, strerror(errno));
		return 0;
	}
	data = readSave(dataPath, &dataSize);
	if (data == NULL) {
		snprintf(why, size, "%s: %s", dataPath, strerror(errno));
		fclose(index);
		return 0;
	}
	while (ok && fread(entry, sizeof(entry), 1, index) == 1) {
		entries++;
		if (entry[0] == -1 || entry[1] < 1)
			continue;
		blockEnd = (long)entry[0] + entry[1];
		if (blockEnd > dataEnd)
			dataEnd = blockEnd;
		listed += entry[1];
		ok = entry[0] >= 0 && blockEnd <= dataSize && isBlock(data + entry[0], entry[1]);
	}
	ok = ok && entries > 0 && listed == dataEnd && dataSize - dataEnd < 8;
	free(data);
	fclose(index);
	if (entries == 0) {
		snprintf(why, size, "%s is empty", indexPath);
	} else if (entries > g_SpatialGrid.totalBlocks) {
		snprintf(why, size, "%s has %d blocks, and the map of server.txt %d", indexPath, entries, g_SpatialGrid.totalBlocks);
		ok = 0;
	} else if (!ok) {
		snprintf(why, size, "%s and %s are not of one save, or one is damaged", indexPath, dataPath);
	}
	return ok;
}

/*
 * Custom - finishSave
 *
 * Puts the last files of a save into their place, when the process that wrote
 * them ended between two renames of CommitSaveFiles. New data without a new
 * index beside them tell so: the index takes its place first, and a save that
 * fails removes it last. Returns 1 when it did, 0 when there is no such save,
 * or -1 with errno set.
 */
static int
finishSave(const SaveFile *files, int n)
{
	int i;

	if (access(files[n - 1].tmp, F_OK) != 0 || access(files[0].tmp, F_OK) == 0)
		return 0;
	if (!checkSave(files[0].path, files[n - 1].tmp, NULL, 0))
		return 0;
	for (i = 1; i < n; i++) {
		// The bank may have its place already.
		if (rename(files[i].tmp, files[i].path) != 0 && errno != ENOENT)
			return -1;
	}
	return 1;
}

/*
 * Custom - CheckWorldFiles
 *
 * Finishes a save that the end of the server interrupted. Ends the server when
 * the world is damaged in another way: it would lose the blocks that it cannot
 * read, and save what is left of the world. The next save would also put a full
 * bank in the place of one that it may not read.
 */
void
CheckWorldFiles(void)
{
	SaveFile files[3];
	char why[256];
	int n, finished;

	n = listSaveFiles(files);
	finished = finishSave(files, n);
	if (finished < 0) {
		snprintf(why, sizeof(why), "the last save cannot be finished: %s", strerror(errno));
		refuseWorld(why);
	}
	if (n == 3 && access(files[1].path, R_OK) != 0 && errno != ENOENT) {
		snprintf(why, sizeof(why), "resbank.mul: %s", strerror(errno));
		refuseWorld(why);
	}
	if (!checkSave(files[0].path, files[n - 1].path, why, sizeof(why)))
		refuseWorld(why);
	if (finished)
		EventLogger_Log(&g_EventLogger, 0, 0, 0, "", "load", "misc", "finished the last save");
}

/*
 * Custom - isWritten
 *
 * Tells whether f is open and has taken all that was written to it.
 */
static int
isWritten(FILE *f)
{
	return f != NULL && !ferror(f);
}

/*
 * Custom - WriteWorld
 *
 * Serializes every spatial-grid block to an index and a data file. The index
 * has a third field for each block, which the binary writes as 0 and ignores.
 * That of the first block holds the next serial number for LoadDynamic0. The
 * items of a block go out from the last to the first, as in CContainer_Save.
 * Returns 0, or the errno of the first error.
 */
static int
WriteWorld(char *indexPath, char *dataPath)
{
	CIndexedFileManager indexedFile;
	int blockIdx;
	int indexErr, dataErr;

	CIndexedFileManager_Constructor(&indexedFile);
	CIndexedFileManager_Open(&indexedFile, indexPath, dataPath, "wb");

	for (blockIdx = 0; blockIdx < g_SpatialGrid.totalBlocks; blockIdx++) {
		CItem *itemHead;
		CDataBuffer buf;
		int extra = blockIdx == 0 ? (int)g_World->nextSerial : 0;

		if (!isWritten(indexedFile.indexFile) || !isWritten(indexedFile.dataFile))
			break;

		CDataBuffer_Constructor(&buf);
		itemHead = g_MapBlocks[blockIdx].itemHead;

		if (itemHead == NULL) {
			CIndexedFileManager_WriteBlock(&indexedFile, blockIdx, NULL, -1, extra);
			CDataBuffer_Destructor(&buf);
			continue;
		}

		saveFromLast(itemHead, &buf, 0x08);

		CDataBuffer_Append(&buf, "end", 4);

		CIndexedFileManager_WriteBlock(&indexedFile, blockIdx, buf.data, buf.len, extra);
		CDataBuffer_Destructor(&buf);
	}

	indexErr = CloseSaveFile(indexedFile.indexFile);
	dataErr = CloseSaveFile(indexedFile.dataFile);
	return indexErr != 0 ? indexErr : dataErr;
}

/*
 * Custom - SaveDynamic0_WriteCommit
 *
 * Writes the files of a save, the resource bank under FEAT_CLOSED_ECONOMY
 * among them, under temporary names, and renames them into place when all
 * of them are on the disk. Assumes the world is already populated
 * (EntityManager_AddAllToWorld done by the caller). Returns 0, or the errno
 * of the first error, after which the files are those of the last save.
 */
int
SaveDynamic0_WriteCommit(void)
{
	SaveFile files[3];
	int n, i;
	int err;

	n = listSaveFiles(files);
	// An interrupted save needs its new data, which this one writes over.
	if (finishSave(files, n) < 0)
		return errno;
	err = WriteWorld(files[0].tmp, files[n - 1].tmp);
	if (err == 0 && feat(FEAT_CLOSED_ECONOMY))
		err = ResBank_SaveToFile(files[1].tmp);
	if (err == 0)
		return CommitSaveFiles(files, n);
	for (i = n - 1; i >= 0; i--)
		unlink(files[i].tmp);
	return err;
}

/*
 * Custom - ReportSaveError
 *
 * Logs why the world or the accounts are not saved, and tells the game
 * masters in the world.
 */
void
ReportSaveError(const char *what, const char *why)
{
	CPlayer *p;
	char buf[128];

	snprintf(buf, sizeof(buf), "%s save failed: %s", what, why);
	EventLogger_Log(&g_EventLogger, 0, 0, 0, "", "save", "error", buf);
	for (p = g_PlayerList.head; p != NULL; p = p->next) {
		if (p->pflags & (PlayerIsEditing | PlayerIsGameMaster))
			CPlayer_SystemMessage(p, buf);
	}
}

/*
 * Helper - CDataBuffer_WriteField
 *
 * Appends "key=value\0" to the buffer.
 */
void
CDataBuffer_WriteField(CDataBuffer *b, const char *key, const char *value)
{
	char buf[256];
	int len;

	len = snprintf(buf, sizeof(buf), "%s=%s", key, value);
	CDataBuffer_Append(b, buf, len + 1);
}

/*
 * Helper - CDataBuffer_WriteInt
 *
 * Appends "key=N\0" to the buffer.
 */
void
CDataBuffer_WriteInt(CDataBuffer *b, const char *key, int value)
{
	char buf[64];
	int len;

	len = snprintf(buf, sizeof(buf), "%s=%d", key, value);
	CDataBuffer_Append(b, buf, len + 1);
}

/*
 * Custom - compareNumbers
 *
 * Compares two elements of g_LoadedNumbers for qsort and bsearch.
 */
static int
compareNumbers(const void *a, const void *b)
{
	uintptr_t x = *(const uintptr_t *)a;
	uintptr_t y = *(const uintptr_t *)b;

	return (x > y) - (x < y);
}

/*
 * Custom - readNumbers
 *
 * Adds the numbers above 0xFFFF in the text of a block to g_LoadedNumbers, the
 * lower 30 bits of each. The smaller ones are coordinates, graphics and hues on
 * nearly every line, and AllocNextSerial begins again behind them.
 */
static void
readNumbers(const char *text, int len)
{
	uint32_t n;
	int i;

	for (i = 0; i < len; i++) {
		n = 0;
		for (; i < len && isdigit((unsigned char)text[i]); i++)
			n = n * 10 + (uint32_t)(text[i] - '0');
		if (n > 0xFFFF)
			CVector_PushBack(&g_LoadedNumbers, n & 0x3FFFFFFF);
	}
}

/*
 * Custom - Dynamic_HadNumber
 *
 * Reports whether the text of the loaded world had the number serial, with or
 * without the bit 0x40000000: as that of an entity, in a script or a field that
 * still names one that is gone, or for something else, such as an amount. The list
 * leaves out what the text has as 0xFFFF or less (readNumbers).
 */
int
Dynamic_HadNumber(uint32_t serial)
{
	uintptr_t n = serial & 0x3FFFFFFF;

	if (CVector_GetCount(&g_LoadedNumbers) == 0)
		return 0;
	return bsearch(&n, g_LoadedNumbers.begin, CVector_GetCount(&g_LoadedNumbers), sizeof(n), compareNumbers) != NULL;
}

/*
 * Per-entity save serializers (vtable[0xC8]).
 *
 * Signature: Save(CDataBuffer *buf, int writeMarker). When writeMarker is 1
 * the function writes its "@=X\0" type header before the fields.
 *
 *   CItem::SaveFields (0x004C59EF) - base item fields
 *   CContainer::Save  (0x004C6A1D) - calls SaveFields, recurses into children
 *   CItem::Save       (0x004C6B76) - @=B, calls CContainer::Save
 *   CWeapon::Save     (0x004C6CC9) - @=W + weapon fields
 *   CSignpost::Save   (0x004C6BA6) - @=Z + mapextents/vect
 *   CCorpse::Save     (0x004C6A7F) - @=X + corpsetype/corpitem
 *   CMobile::Save     (0x004C6FD1) - @=M + mobile fields
 *   CNPC::Save        (0x004C7D7E) - @=N + NPC fields
 *   CPlayer::Save     (0x004C842C) - @=P + player fields
 *   CShopkeeper::Save (0x004C835B) - @=S + restockCounter
 *   CEgg::Save        (0x004C83D0) - @=E
 */
