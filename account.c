/*
 * Account management - flat-file account storage backing the login flow.
 *
 * Logins hash into an in-memory table keyed off access.list, with
 * SHA256 + 8-byte salt password hashes stored as salt_hex:hash_hex.
 * Accounts auto-create on first successful login.
 *
 * CUSTOM - no binary equivalent.
 */
#include <ctype.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <sysexits.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/xattr.h>
#endif

#include "account.h"
#include "dynamic.h"
#include "io.h"
#include "log.h"
#include "sha256.h"
#include "usersock.h"

static uint32_t hashLogin(const char *login);
static int Account_ValidateLogin(const char *login);
static int Account_ValidatePassword(const char *password);
static void generateSalt(uint8_t *salt);
static void computePassHash(const uint8_t *salt, const char *password, uint8_t *out);
static void hexEncode(const uint8_t *data, int len, char *out);
static void hexDecode(const char *hex, uint8_t *out, int len);
static int parseCredential(const char *text, uint8_t salt[8], uint8_t passHash[32]);
static const char *splitLogin(const char *line, char login[31]);
static void logAccount(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static int copyChatName(char *dst, const char *src);
static void appendLogAddress(char *buf, size_t bufSize, int formattedLen, uint32_t addr);

#define ACCOUNT_HASH_SIZE 64
#define CREDENTIAL_LEN    (16 + 1 + 64) // salt_hex:hash_hex

// Custom - login-to-account hash table
static CAccount *accountHash[ACCOUNT_HASH_SIZE];
// Custom - number-to-account hash table
static CAccount *accountNumHash[ACCOUNT_HASH_SIZE];
// Custom - next sequential account number to assign
static uint32_t nextAccountNum = 1;

// Custom - path to the account database file
static const char *accessListPath = "../.rundir/access.list";
// Custom - that file when the server last read or wrote it
static struct stat accessListStat;

// Custom - the lines of access.list that the server does not use, or NULL
static char *keptLines;
// Custom - what parseLine finds in a line with no other fault
static const char badCredential[] = "bad credential format";
// Custom - what parseLine finds in a line that is no account's
static const char remark[] = "a remark";

static const char hexDigits[] = "0123456789abcdefABCDEF";

static uint32_t
hashLogin(const char *login)
{
	uint32_t h = 5381;
	const unsigned char *p = (const unsigned char *)login;

	while (*p) {
		h = h * 33 + tolower(*p);
		p++;
	}
	return h % ACCOUNT_HASH_SIZE;
}

static void
generateSalt(uint8_t *salt)
{
	int fd = open("/dev/urandom", O_RDONLY);
	if (fd >= 0) {
		read(fd, salt, 8);
		close(fd);
	} else {
		int i;
		for (i = 0; i < 8; i++)
			salt[i] = (uint8_t)rand();
	}
}

static void
computePassHash(const uint8_t *salt, const char *password, uint8_t *out)
{
	Sha256Ctx ctx;
	sha256_init(&ctx);
	sha256_update(&ctx, salt, 8);
	sha256_update(&ctx, (const uint8_t *)password, strlen(password));
	sha256_final(&ctx, out);
}

static void
hexEncode(const uint8_t *data, int len, char *out)
{
	int i;
	for (i = 0; i < len; i++)
		sprintf(out + i * 2, "%02x", data[i]);
}

static void
hexDecode(const char *hex, uint8_t *out, int len)
{
	int i;
	for (i = 0; i < len; i++) {
		unsigned int val = 0;
		sscanf(hex + i * 2, "%2x", &val);
		out[i] = (uint8_t)val;
	}
}

/*
 * Custom - saltLength
 *
 * Returns how many hexadecimal digits start text when a colon follows them, as
 * in a credential, or 0.
 */
static size_t
saltLength(const char *text)
{
	size_t n = strspn(text, hexDigits);

	return text[n] == ':' ? n : 0;
}

/*
 * Custom - findCredential
 *
 * Returns the first credential in a line, salt_hex:hash_hex, which is
 * CREDENTIAL_LEN long, or NULL.
 */
static const char *
findCredential(const char *line)
{
	for (; *line != '\0' && *line != '\n'; line++) {
		if (saltLength(line) == 16 && strspn(line + 17, hexDigits) >= 64)
			return line;
	}
	return NULL;
}

/*
 * Custom - parseCredential
 *
 * Decodes the credential field at the start of text. Returns 0 when the
 * field is none.
 */
static int
parseCredential(const char *text, uint8_t salt[8], uint8_t passHash[32])
{
	if (strcspn(text, " \t\r\n") != CREDENTIAL_LEN || findCredential(text) != text)
		return 0;
	hexDecode(text, salt, 8);
	hexDecode(text + 17, passHash, 32);
	return 1;
}

/*
 * Custom - parseNumber
 *
 * Reads the decimal field at the start of text, at most max, into value.
 * Returns the text behind it, or NULL when there is no such field.
 */
static const char *
parseNumber(const char *text, uint32_t max, uint32_t *value)
{
	char *end;
	unsigned long long n;

	text += strspn(text, " \t");
	n = strtoull(text, &end, 10);
	if (!isdigit((unsigned char)*text) || n > max || strchr(" \t\r\n", *end) == NULL)
		return NULL;
	*value = (uint32_t)n;
	return end;
}

/*
 * Custom - splitLogin
 *
 * Copies the login name that starts an access.list line into login, which
 * stays empty when no name fits, and returns the rest of the line, from the
 * credential on. A name may contain spaces but no colon, so the credential is
 * the field with the line's first colon. A line without a colon has a bad
 * credential, and its name is the first field.
 */
static const char *
splitLogin(const char *line, char login[31])
{
	const char *credential, *end;

	line += strspn(line, " \t");
	credential = line + strcspn(line, ":\r\n");
	if (*credential == ':') {
		while (credential > line && credential[-1] != ' ' && credential[-1] != '\t')
			credential--;
	} else {
		credential = line + strcspn(line, " \t\r\n");
		credential += strspn(credential, " \t");
	}
	end = credential;
	while (end > line && (end[-1] == ' ' || end[-1] == '\t'))
		end--;
	if (end - line > 30)
		end = line;
	memcpy(login, line, end - line);
	login[end - line] = '\0';
	return credential;
}

/*
 * Custom - logAccount
 *
 * Logs an event with category "account".
 */
static void
logAccount(const char *fmt, ...)
{
	char buf[160];
	va_list ap;

	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	EventLogger_Log(&g_EventLogger, 0, 0, 0, "", "account", "misc", buf);
}

/*
 * Custom - reserveNumbers
 *
 * Reserves each number that stands by itself in a line, or right behind a
 * password hash: a slip can hide which one is the account's.
 */
static void
reserveNumbers(const char *line)
{
	const char *word;
	size_t len;
	unsigned long long n;

	for (word = line; *word != '\0'; word += len > 0 ? len : 1) {
		for (len = 0; isalnum((unsigned char)word[len]); len++)
			;
		if (len > 64 && word > line && word[-1] == ':')
			len = 64;
		n = strtoull(word, NULL, 10);
		if (len > 0 && strspn(word, "0123456789") >= len && n < UINT32_MAX)
			Account_ReserveNum((uint32_t)n);
	}
}

/*
 * Custom - hasSalt
 *
 * Reports whether a line reads like that of an account, though its salt may lack
 * a digit or two.
 */
static int
hasSalt(const char *line)
{
	char login[31];

	return saltLength(splitLogin(line, login)) >= 8;
}

/*
 * Custom - logLine
 *
 * Logs why the server does not use line n of access.list. It names the account
 * when a salt follows the name, or when it knows that name: another word may
 * be of a password or of a hash.
 */
static void
logLine(int n, const char *line, const char *why)
{
	char login[31];

	if ((saltLength(splitLogin(line, login)) == 16 && login[0] != '\0') || Account_FindByLogin(login) != NULL)
		logAccount("skipping line %d, '%s' (%s)", n, login, why);
	else
		logAccount("skipping line %d (%s)", n, why);
}

/*
 * Custom - keepLine
 *
 * Has Account_SaveAll write a line that the server does not use back to
 * access.list, so that an administrator can put it right, behind mark when it is
 * no remark yet. The numbers in it are taken, but for those in a remark.
 */
static void
keepLine(const char *mark, const char *line)
{
	char *lines;
	size_t len, n;

	line += strspn(line, " \t\r\n");
	n = strlen(line);
	while (n > 0 && (line[n - 1] == '\r' || line[n - 1] == '\n'))
		n--;
	if (n == 0)
		return;
	if (*line == '#')
		mark = "";
	if (*line != '#' || hasSalt(line))
		reserveNumbers(line);

	len = keptLines != NULL ? strlen(keptLines) : 0;
	lines = realloc(keptLines, len + strlen(mark) + n + 2);
	if (lines == NULL)
		return;
	sprintf(lines + len, "%s%.*s\n", mark, (int)n, line);
	keptLines = lines;
}

/*
 * Custom - isKept
 *
 * Reports whether a line that the server does not use may be the one of a
 * login name: the name starts it, or stands before a credential in it, as
 * where an editor joined two lines, even without a space. splitLogin may find
 * another name in it, when the field behind the name is damaged. In a remark, a
 * salt has to follow the name, and the first line of the two may have been one
 * of several words.
 */
static int
isKept(const char *login)
{
	size_t len = strlen(login);
	const char *line, *name, *word, *credential, *end;
	int joined;

	for (line = keptLines; line != NULL && *line != '\0'; line += strcspn(line, "\n") + 1) {
		name = line + strspn(line, "# \t");
		if (strncasecmp(name, login, len) == 0 && !isalnum((unsigned char)name[len]) && (*line != '#' || hasSalt(name)))
			return 1;
		word = name + strcspn(name, " \t");
		joined = 0;
		for (credential = line; (credential = findCredential(credential)) != NULL; credential += CREDENTIAL_LEN) {
			end = credential;
			while (end > line && (end[-1] == ' ' || end[-1] == '\t'))
				end--;
			if (*line == '#' && word < end)
				joined = 1;
			if ((size_t)(end - line) >= len) {
				name = end - len;
				if (strncasecmp(name, login, len) == 0 && (joined || name == line || !isalpha((unsigned char)name[-1])))
					return 1;
			}
			joined = 1;
		}
	}
	return 0;
}

/*
 * Custom - copyChatName
 *
 * Copies the optional trailing chat-name field of an access.list line into
 * a 32-byte account field. The chat name is the last field and may contain
 * spaces, so it is taken as the rest of the line: leading whitespace is
 * skipped, the line terminator and trailing spaces are stripped. Returns 0
 * for a rest that is no chat name: it is longer, or has a carriage return in
 * it.
 */
static int
copyChatName(char *dst, const char *src)
{
	size_t len;

	src += strspn(src, " \t");
	len = strlen(src);
	while (len > 0 && (src[len - 1] == ' ' || src[len - 1] == '\r' || src[len - 1] == '\n'))
		len--;
	if (len > 31 || memchr(src, '\r', len) != NULL)
		return 0;
	memcpy(dst, src, len);
	dst[len] = '\0';
	return 1;
}

/*
 * Custom - Account_Init
 */
void
Account_Init(void)
{
	memset(accountHash, 0, sizeof(accountHash));
	memset(accountNumHash, 0, sizeof(accountNumHash));
	nextAccountNum = 1;
}

/*
 * Custom - Account_ReserveNum
 *
 * Keeps an account number, and the characters it holds, from the accounts
 * made later.
 */
void
Account_ReserveNum(uint32_t accountNum)
{
	if (accountNum >= nextAccountNum && accountNum != UINT32_MAX)
		nextAccountNum = accountNum + 1;
}

/*
 * Custom - readLines
 *
 * Returns the lines of access.list, each with a zero byte behind it, and sets
 * end behind the last one, and st to the file before it was read. Returns NULL
 * with errno set when the file cannot be read, which it also does for one in
 * UTF-16.
 */
static char *
readLines(char **end, struct stat *st)
{
	FILE *fp;
	char *text = NULL, *p;
	size_t len = 0;
	int err = 0;

	fp = fopen(accessListPath, "r");
	if (fp == NULL)
		return NULL;
	if (fstat(fileno(fp), st) != 0 || (text = malloc(st->st_size + 1)) == NULL) {
		err = errno;
	} else {
		len = fread(text, 1, st->st_size, fp);
		if (ferror(fp)) {
			err = errno;
		} else if (memchr(text, '\0', len) != NULL) {
			logAccount("access.list has a zero byte in it");
			err = EILSEQ;
		}
	}
	fclose(fp);
	if (err != 0) {
		free(text);
		errno = err;
		return NULL;
	}
	*end = text + len;
	**end = '\0';
	for (p = text; (p = strchr(p, '\n')) != NULL; p++)
		*p = '\0';
	return text;
}

/*
 * Custom - nextLine
 *
 * Returns the line at *p, behind the byte order mark that some editors write,
 * and moves *p to the next one. Returns NULL at end.
 */
static char *
nextLine(char **p, const char *end)
{
	char *line = *p;

	if (line >= end)
		return NULL;
	*p += strlen(line) + 1;
	return strncmp(line, "\xEF\xBB\xBF", 3) == 0 ? line + 3 : line;
}

/*
 * Custom - parseLine
 *
 * Reads a line of access.list, "login salt_hex:hash_hex accountNum flags
 * plevel [chatName]", into acct. Returns NULL, or what is wrong with the line.
 * With badCredential the other fields are set. extra gets text behind the
 * privilege level that is no chat name, or NULL. A line that starts with a # is
 * a remark.
 */
static const char *
parseLine(const char *line, CAccount *acct, const char **extra)
{
	const char *rest;
	uint32_t plevel;
	int valid;

	*extra = NULL;
	memset(acct, 0, sizeof(*acct));
	if (line[strspn(line, " \t")] == '#')
		return hasSalt(line) ? "it starts with a #" : remark;
	rest = splitLogin(line, acct->login);
	valid = parseCredential(rest, acct->salt, acct->passHash);
	rest = parseNumber(rest + strcspn(rest, " \t\r\n"), UINT32_MAX, &acct->accountNum);
	if (acct->login[0] == '\0')
		return "no account name of 1 to 30 characters";
	if (!Account_ValidateLogin(acct->login))
		return "a name that no login accepts";
	if (rest == NULL)
		return "no account number";
	rest = parseNumber(rest, UINT32_MAX, &acct->flags);
	if (rest == NULL)
		return "no flags";
	rest = parseNumber(rest, UINT8_MAX, &plevel);
	if (rest == NULL)
		return "no privilege level";
	if (findCredential(rest) != NULL)
		return "two accounts in one line";
	acct->plevel = (uint8_t)plevel;
	if (!copyChatName(acct->chatName, rest))
		*extra = rest;
	return valid ? NULL : badCredential;
}

/*
 * Custom - setAccount
 *
 * Gives an account the fields of another, or makes a new one when acct is
 * NULL, and reserves its number. Returns the account.
 */
static CAccount *
setAccount(CAccount *acct, const CAccount *fields)
{
	CAccount **link;

	if (acct == NULL) {
		acct = malloc(sizeof(CAccount));
	} else {
		link = &accountHash[hashLogin(acct->login)];
		while (*link != acct)
			link = &(*link)->next;
		*link = acct->next;
		link = &accountNumHash[acct->accountNum % ACCOUNT_HASH_SIZE];
		while (*link != acct)
			link = &(*link)->nextNum;
		*link = acct->nextNum;
	}
	memcpy(acct, fields, offsetof(CAccount, next));
	link = &accountHash[hashLogin(acct->login)];
	acct->next = *link;
	*link = acct;
	link = &accountNumHash[acct->accountNum % ACCOUNT_HASH_SIZE];
	acct->nextNum = *link;
	*link = acct;
	Account_ReserveNum(acct->accountNum);
	return acct;
}

/*
 * Custom - isDamaged
 *
 * Reports whether a line is that of an account but for its credential: it has
 * the name and the number.
 */
static int
isDamaged(const char *line)
{
	CAccount fields, *acct;
	const char *extra;

	if (parseLine(line, &fields, &extra) != badCredential)
		return 0;
	acct = Account_FindByLogin(fields.login);
	return acct != NULL && acct->accountNum == fields.accountNum;
}

/*
 * Custom - hasLine
 *
 * Reports whether one of the lines is that of an account: it has the name and
 * the number.
 */
static int
hasLine(const CAccount *acct, char *lines, const char *end)
{
	CAccount fields;
	const char *line, *extra, *why;

	while ((line = nextLine(&lines, end)) != NULL) {
		why = parseLine(line, &fields, &extra);
		if ((why == NULL || why == badCredential) && fields.accountNum == acct->accountNum && strcasecmp(fields.login, acct->login) == 0)
			return 1;
	}
	return 0;
}

/*
 * Custom - findRenamed
 *
 * Returns the account that a line with a new name renames, or NULL: it has the
 * number and the credential of that line, and no other line is its own.
 */
static CAccount *
findRenamed(const CAccount *new, char *lines, const char *end)
{
	CAccount *acct;

	for (acct = accountNumHash[new->accountNum % ACCOUNT_HASH_SIZE]; acct != NULL; acct = acct->nextNum) {
		if (acct->accountNum == new->accountNum && memcmp(acct->salt, new->salt, sizeof(new->salt)) == 0 &&
		        memcmp(acct->passHash, new->passHash, sizeof(new->passHash)) == 0 && !hasLine(acct, lines, end))
			return acct;
	}
	return NULL;
}

/*
 * Custom - logChanges
 *
 * Logs what a line changes of an account's rights and of its password. An edit
 * of an older copy lifts a ban that is newer.
 */
static void
logChanges(const CAccount *old, const CAccount *new)
{
	if ((old->flags & ACCT_BANNED) != (new->flags & ACCT_BANNED))
		logAccount("'%s' is %s", new->login, new->flags & ACCT_BANNED ? "banned" : "banned no more");
	if ((old->flags | ACCT_BANNED) != (new->flags | ACCT_BANNED))
		logAccount("'%s' has the flags %u, not %u", new->login, new->flags, old->flags);
	if (old->plevel != new->plevel)
		logAccount("'%s' has the privilege level %u, not %u", new->login, (unsigned)new->plevel, (unsigned)old->plevel);
	if (memcmp(old->salt, new->salt, sizeof(new->salt)) != 0 || memcmp(old->passHash, new->passHash, sizeof(new->passHash)) != 0)
		logAccount("'%s' has another password", new->login);
}

/*
 * Custom - readAccounts
 *
 * Has each line of access.list update its account, or make one. The number is
 * what binds the characters, so an account keeps the one it has: a line that
 * gives its name another number becomes a remark, or the next start could use
 * it. An account keeps its chat name when the line has none, since an edit may be
 * of a copy from before the player picked it. Text that is too long for a chat
 * name becomes a remark too. The connections of a banned account end.
 */
static void
readAccounts(char *lines, const char *end, int *updated, int *added)
{
	CAccount new, *acct, *other;
	char *first = lines;
	const char *line, *extra, *why, *mark;
	int n;

	*updated = *added = 0;
	for (n = 1; (line = nextLine(&lines, end)) != NULL; n++) {
		mark = "";
		why = parseLine(line, &new, &extra);
		acct = Account_FindByLogin(new.login);
		if (isDamaged(line)) {
			logAccount("'%s' keeps its password (%s)", acct->login, why);
			memcpy(new.salt, acct->salt, sizeof(new.salt));
			memcpy(new.passHash, acct->passHash, sizeof(new.passHash));
			why = NULL;
		}
		if (why == NULL && acct != NULL && acct->accountNum != new.accountNum) {
			why = "the account of that name has another number";
			mark = "# ";
		}
		if (why != NULL) {
			if (why != remark)
				logLine(n, line, why);
			keepLine(mark, line);
			continue;
		}
		if (extra != NULL) {
			logAccount("the text behind the privilege level of '%s' is a remark now", new.login);
			keepLine("# ", extra);
		}
		if (acct == NULL) {
			acct = findRenamed(&new, first, end);
			if (acct != NULL)
				logAccount("'%s' is called '%s' now", acct->login, new.login);
		}
		if (acct != NULL && new.chatName[0] == '\0')
			memcpy(new.chatName, acct->chatName, sizeof(new.chatName));
		if (acct != NULL) {
			logChanges(acct, &new);
			(*updated)++;
		} else {
			(*added)++;
		}
		acct = setAccount(acct, &new);
		if (acct->flags & ACCT_BANNED)
			CUserSock_CloseAccount(acct);
		for (other = acct->nextNum; other != NULL; other = other->nextNum) {
			if (other->accountNum == acct->accountNum)
				logAccount("'%s' has the number of '%s'", acct->login, other->login);
		}
	}
}

/*
 * Custom - Account_LoadAll
 *
 * Reads access.list at the start and returns the number of accounts. Ends the
 * server when it cannot read the file: without its accounts it would make new
 * ones, and save them over the file. A link that leads to no file is worth
 * another start, since the disk of the file may still come.
 */
int
Account_LoadAll(void)
{
	CAccount new, *acct;
	char *lines, *p, *end;
	const char *line, *extra;
	struct stat st;
	int updated, added, err;

	if (lstat(accessListPath, &st) != 0 && errno == ENOENT)
		return 0;
	lines = readLines(&end, &accessListStat);
	if (lines == NULL) {
		err = errno;
		fprintf(stderr, "%s: %s\n", accessListPath, strerror(err));
		exit(err == ENOENT ? EXIT_FAILURE : EX_CONFIG);
	}

	// An older server made another account, with a higher number, at every
	// login of a 30-character name: the lowest counts.
	p = lines;
	while ((line = nextLine(&p, end)) != NULL) {
		if (parseLine(line, &new, &extra) != NULL)
			continue;
		acct = Account_FindByLogin(new.login);
		if (acct == NULL || new.accountNum < acct->accountNum)
			setAccount(acct, &new);
	}
	readAccounts(lines, end, &updated, &added);
	free(lines);
	return updated + added;
}

/*
 * Custom - writeAccounts
 *
 * Writes the lines of access.list: the accounts, and then the lines that the
 * server does not use.
 */
static void
writeAccounts(FILE *fp)
{
	CAccount *acct;
	char saltHex[17], hashHex[65];
	int i;

	for (i = 0; i < ACCOUNT_HASH_SIZE; i++) {
		for (acct = accountHash[i]; acct != NULL; acct = acct->next) {
			hexEncode(acct->salt, 8, saltHex);
			hexEncode(acct->passHash, 32, hashHex);
			fprintf(fp, "%s %s:%s %u %u %u", acct->login, saltHex, hashHex, acct->accountNum, acct->flags, (unsigned)acct->plevel);
			if (acct->chatName[0] != '\0')
				fprintf(fp, " %s", acct->chatName);
			fputc('\n', fp);
		}
	}
	if (keptLines != NULL)
		fputs(keptLines, fp);
}

/*
 * Custom - changeTime
 *
 * Returns the time of the last change to a file, in nanoseconds.
 */
static int64_t
changeTime(const struct stat *st)
{
#ifdef __APPLE__
	return (int64_t)st->st_mtime * 1000000000 + st->st_mtimensec;
#else
	return (int64_t)st->st_mtim.tv_sec * 1000000000 + st->st_mtim.tv_nsec;
#endif
}

/*
 * Custom - isEdited
 *
 * Tells whether access.list is another file than the server last read or
 * wrote.
 */
static int
isEdited(void)
{
	struct stat st;

	if (stat(accessListPath, &st) != 0)
		return errno != ENOENT;
	return st.st_size != accessListStat.st_size || changeTime(&st) != changeTime(&accessListStat);
}

/*
 * Custom - readEdits
 *
 * Reads access.list again when it was edited. An editor may empty the file
 * first, and gets a second to write its text. Returns 0, or -1 when the file was
 * edited, and cannot be read.
 */
static int
readEdits(void)
{
	struct stat st;
	int i;

	for (i = 0; i < 10 && isEdited() && stat(accessListPath, &st) == 0 && st.st_size == 0; i++)
		poll(NULL, 0, 100);
	return isEdited() ? Account_ReloadAll() : 0;
}

/*
 * Custom - findAccessList
 *
 * Finds the file itself, which may lie behind links, and makes an empty one
 * where there is none. It takes no path from the root, unlike realpath: the
 * server's user may lack the right to enter a directory above. Returns 0, or
 * the errno.
 */
static int
findAccessList(char path[PATH_MAX])
{
	char to[PATH_MAX];
	struct stat st;
	size_t dir;
	ssize_t n;
	int fd, i;

	if (stat(accessListPath, &st) != 0) {
		fd = open(accessListPath, O_WRONLY | O_CREAT, 0600);
		if (fd < 0)
			return errno;
		fstat(fd, &accessListStat);
		close(fd);
	}
	snprintf(path, PATH_MAX, "%s", accessListPath);
	for (i = 0; i < 40; i++) {
		n = readlink(path, to, sizeof(to));
		if (n < 0)
			return errno == EINVAL ? 0 : errno; // EINVAL: it is no link
		dir = to[0] == '/' ? 0 : (size_t)(strrchr(path, '/') + 1 - path);
		if (dir + (size_t)n >= PATH_MAX)
			return ENAMETOOLONG;
		memcpy(path + dir, to, (size_t)n);
		path[dir + (size_t)n] = '\0';
	}
	return ELOOP;
}

/*
 * Custom - hasAcl
 *
 * Tells whether a file has an access control list, which a new one would lack.
 */
static int
hasAcl(const char *path)
{
#ifdef __linux__
	return getxattr(path, "system.posix_acl_access", NULL, 0) > 0;
#else
	(void)path;
	return 0;
#endif
}

/*
 * Custom - writeNewFile
 *
 * Writes the accounts to tmp, which has the mode and the group of the file
 * that it is to replace. Returns 0, or the errno of the first error.
 */
static int
writeNewFile(const char *tmp, const char *path)
{
	FILE *fp = NULL;
	struct stat st;
	int fd;

	if (stat(path, &st) != 0)
		return errno;
	fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600);
	if (fd >= 0 && (fp = fdopen(fd, "w")) == NULL)
		close(fd);
	if (fp != NULL) {
		// Another group must not get the rights of the file's.
		if (fchown(fd, -1, st.st_gid) != 0) {
			logAccount("access.list loses its group (%s)", strerror(errno));
			st.st_mode &= ~070;
		}
		fchmod(fd, st.st_mode & 0777);
		writeAccounts(fp);
	}
	return CloseSaveFile(fp);
}

/*
 * Custom - writeAt
 *
 * Writes text at an offset of a file. Returns 0, or the errno.
 */
static int
writeAt(int fd, const char *text, size_t size, off_t offset)
{
	ssize_t n;

	for (; size > 0; text += n, size -= n, offset += n) {
		n = pwrite(fd, text, size, offset);
		if (n < 0)
			return errno;
	}
	return 0;
}

/*
 * Custom - overwriteFile
 *
 * Writes the accounts over the old text of a file. What it grows by comes
 * first, so that a full disk leaves the old text. Returns 0, or the errno of
 * the first error.
 */
static int
overwriteFile(const char *path)
{
	FILE *fp;
	char *text = NULL;
	size_t size = 0, old;
	struct stat st;
	int fd, err;

	fp = open_memstream(&text, &size);
	if (fp == NULL)
		return errno;
	writeAccounts(fp);
	fd = fclose(fp) == 0 ? open(path, O_WRONLY) : -1;
	if (fd < 0 || fstat(fd, &st) != 0) {
		err = errno;
	} else {
		old = (size_t)st.st_size < size ? (size_t)st.st_size : size;
		err = writeAt(fd, text + old, size - old, old);
		if (err != 0)
			ftruncate(fd, old);
		else
			err = writeAt(fd, text, old, 0);
		if (err == 0 && (ftruncate(fd, size) != 0 || fsync(fd) != 0))
			err = errno;
	}
	if (fd >= 0)
		close(fd);
	free(text);
	return err;
}

/*
 * Custom - Account_SaveAll
 *
 * Writes a new access.list and renames it over the old one when it is whole.
 * Without the right to do so, or when the file is a mount or has an access
 * control list, it writes over the old one. An edit of the old one is read
 * first, and stays there when that fails. The file holds password hashes: the
 * first one is for its owner alone. Returns 0, or -1 after reporting the error,
 * which leaves the file as it was.
 */
int
Account_SaveAll(void)
{
	char path[PATH_MAX], tmp[PATH_MAX + 4];
	struct stat st;
	int err, i;

	err = findAccessList(path);
	if (err != 0) {
		ReportSaveError("Account", strerror(err));
		return -1;
	}
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	for (i = 0; i < 10; i++) {
		// It may be edited while the new one is written.
		if (readEdits() != 0) {
			unlink(tmp);
			ReportSaveError("Account", "access.list was edited and cannot be read");
			return -1;
		}
		err = hasAcl(path) ? EPERM : writeNewFile(tmp, path);
		if (err != 0 || !isEdited())
			break;
	}
	if (err == 0 && (stat(tmp, &st) != 0 || rename(tmp, path) != 0))
		err = errno;
	if (err != 0)
		unlink(tmp);
	if (err == EACCES || err == EPERM || err == EROFS || err == EBUSY) {
		err = overwriteFile(path);
		if (err == 0 && stat(path, &st) != 0)
			err = errno;
	}
	if (err != 0) {
		ReportSaveError("Account", strerror(err));
		return -1;
	}
	accessListStat = st;
	return 0;
}

/*
 * Custom - Account_ReloadAll
 *
 * Reads access.list again. An account that is gone from the file stays, since
 * its player may be in the world, unless a line renames it. The lines that the
 * server does not use stay when the file is empty: it lost its text. The main
 * loop calls this in response to SIGHUP. Returns 0, or -1 after logging why the
 * file cannot be read.
 */
int
Account_ReloadAll(void)
{
	char *lines, *end, *lastLines = keptLines;
	struct stat st;
	int updated, added;

	lines = readLines(&end, &st);
	if (lines == NULL) {
		logAccount("reload failed - access.list: %s", strerror(errno));
		return -1;
	}
	accessListStat = st;
	keptLines = NULL;
	readAccounts(lines, end, &updated, &added);
	free(lines);
	if (updated + added == 0 && keptLines == NULL) {
		keptLines = lastLines;
		logAccount("access.list is empty: the next save writes its lines again");
	} else {
		free(lastLines);
		logAccount("reloaded access.list (%d updated, %d added)", updated, added);
	}
	return 0;
}

/*
 * Custom - Account_FindByLogin
 */
CAccount *
Account_FindByLogin(const char *login)
{
	uint32_t bucket = hashLogin(login);
	CAccount *acct;

	for (acct = accountHash[bucket]; acct != NULL; acct = acct->next) {
		if (strcasecmp(acct->login, login) == 0)
			return acct;
	}
	return NULL;
}

/*
 * Custom - Account_FindByNum
 *
 * Returns the account that has a number, or NULL. A character knows its
 * account by the number alone when no connection plays it.
 */
CAccount *
Account_FindByNum(uint32_t accountNum)
{
	CAccount *acct;

	for (acct = accountNumHash[accountNum % ACCOUNT_HASH_SIZE]; acct != NULL; acct = acct->nextNum) {
		if (acct->accountNum == accountNum)
			return acct;
	}
	return NULL;
}

/*
 * Custom - Account_FindByChatName
 *
 * Returns the account whose persistent chat nickname matches chatName
 * (case-insensitive), or NULL. Used to enforce globally-unique chat
 * nicknames when a player first picks one.
 */
CAccount *
Account_FindByChatName(const char *chatName)
{
	int i;

	if (chatName == NULL || chatName[0] == '\0')
		return NULL;

	for (i = 0; i < ACCOUNT_HASH_SIZE; i++) {
		CAccount *acct;
		for (acct = accountHash[i]; acct != NULL; acct = acct->next) {
			if (strcasecmp(acct->chatName, chatName) == 0)
				return acct;
		}
	}
	return NULL;
}

/*
 * Custom - Account_SetChatName
 *
 * Stores a player's chat nickname on the account and persists access.list.
 * The nickname is account-scoped and set once; callers enforce immutability.
 */
void
Account_SetChatName(CAccount *acct, const char *chatName)
{
	readEdits();
	strncpy(acct->chatName, chatName, 31);
	acct->chatName[31] = '\0';
	Account_SaveAll();
}

/*
 * Custom - Account_SetPassword
 *
 * Gives an account with the password old another one and saves it, unless an
 * edit of access.list has given it one already.
 */
void
Account_SetPassword(CAccount *acct, const char *old, const char *password)
{
	readEdits();
	if (!Account_CheckPassword(acct, old))
		return;
	generateSalt(acct->salt);
	computePassHash(acct->salt, password, acct->passHash);
	Account_SaveAll();
}

/*
 * Custom - Account_CheckPassword
 */
int
Account_CheckPassword(CAccount *acct, const char *password)
{
	uint8_t checkHash[32];

	computePassHash(acct->salt, password, checkHash);
	return memcmp(acct->passHash, checkHash, 32) == 0;
}

/*
 * Custom - Account_Authenticate
 *
 * Returns the account of a login name, or NULL when there is none, it is
 * banned or the password is wrong.
 */
CAccount *
Account_Authenticate(const char *login, const char *password)
{
	CAccount *acct;

	acct = Account_FindByLogin(login);
	if (acct == NULL || (acct->flags & ACCT_BANNED) != 0 || !Account_CheckPassword(acct, password))
		return NULL;
	return acct;
}

/*
 * Custom - Account_Create
 *
 * Makes an account and saves it. Returns NULL when there is no number left.
 */
CAccount *
Account_Create(const char *login, const char *password)
{
	CAccount new = { 0 };
	CAccount *acct;

	if (nextAccountNum == UINT32_MAX) {
		logAccount("no new account for '%s' (no number is left)", login);
		return NULL;
	}
	strncpy(new.login, login, sizeof(new.login) - 1);
	generateSalt(new.salt);
	computePassHash(new.salt, password, new.passHash);
	new.accountNum = nextAccountNum;
	acct = setAccount(NULL, &new);
	Account_SaveAll();

	logAccount("created '%s' accountNum=%u", acct->login, acct->accountNum);
	return acct;
}

/*
 * Custom - Account_ValidateLogin
 *
 * Validates a login name. Rules:
 * - Must be non-empty
 * - Only printable ASCII (0x20-0x7E)
 * - No leading or trailing spaces
 * - No trailing period
 * - No # at the start, which makes a remark of a line of access.list
 * - Forbidden characters: < > : " / \ | ? *
 * Returns 1 if valid, 0 if invalid.
 */
static int
Account_ValidateLogin(const char *login)
{
	int len;
	const unsigned char *p;

	if (login == NULL || login[0] == '\0')
		return 0;

	len = strlen(login);

	if (login[0] == '#' || login[0] == ' ' || login[len - 1] == ' ')
		return 0;

	if (login[len - 1] == '.')
		return 0;

	for (p = (const unsigned char *)login; *p; p++) {
		if (*p < 0x20 || *p > 0x7E)
			return 0;
		if (*p == '<' || *p == '>' || *p == ':' || *p == '"' || *p == '/' || *p == '\\' || *p == '|' || *p == '?' || *p == '*')
			return 0;
	}

	return 1;
}

/*
 * Custom - Account_ValidatePassword
 *
 * Validates a password. Rules:
 * - Must be non-empty
 * - Only printable ASCII (0x20-0x7E)
 * Returns 1 if valid, 0 if invalid.
 */
static int
Account_ValidatePassword(const char *password)
{
	const unsigned char *p;

	if (password == NULL || password[0] == '\0')
		return 0;

	for (p = (const unsigned char *)password; *p; p++) {
		if (*p < 0x20 || *p > 0x7E)
			return 0;
	}

	return 1;
}

/*
 * Custom - Account_FindOrCreate
 *
 * Returns the account of a login, a new one for a new name, or NULL when the
 * login is refused. A name in a line that the server does not use is an
 * account whose line an administrator has to put right.
 */
CAccount *
Account_FindOrCreate(const char *login, const char *password)
{
	if (!Account_ValidateLogin(login) || !Account_ValidatePassword(password))
		return NULL;

	if (Account_FindByLogin(login) == NULL && readEdits() != 0)
		return NULL;
	if (Account_FindByLogin(login) != NULL)
		return Account_Authenticate(login, password);
	if (isKept(login)) {
		logAccount("no new account for '%s' (a skipped line has that name)", login);
		return NULL;
	}
	return Account_Create(login, password);
}

/*
 * Custom - Account_IsEmpty
 *
 * Reports whether access.list has nothing in it, not even a line that the
 * server does not use.
 */
int
Account_IsEmpty(void)
{
	return Account_Count() == 0 && keptLines == NULL;
}

/*
 * Custom - Account_Count
 *
 * Returns the total number of registered accounts.
 */
int
Account_Count(void)
{
	int count = 0;
	int i;

	for (i = 0; i < ACCOUNT_HASH_SIZE; i++) {
		CAccount *acct;
		for (acct = accountHash[i]; acct != NULL; acct = acct->next)
			count++;
	}
	return count;
}

/*
 * Custom - appendLogAddress
 *
 * Appends " from a.b.c.d" to a log line after a vsnprintf that may have
 * been truncated. vsnprintf returns the length it would have written, so
 * clamp the write position into the buffer before appending.
 */
static void
appendLogAddress(char *buf, size_t bufSize, int formattedLen, uint32_t addr)
{
	size_t off;

	if (bufSize == 0)
		return;

	if (formattedLen < 0) {
		buf[0] = '\0';
		off = 0;
	} else if ((size_t)formattedLen >= bufSize) {
		off = bufSize - 1;
		buf[off] = '\0';
	} else {
		off = (size_t)formattedLen;
	}

	snprintf(buf + off, bufSize - off, " from %u.%u.%u.%u", (addr >> 24) & 0xFF, (addr >> 16) & 0xFF, (addr >> 8) & 0xFF, addr & 0xFF);
}

/*
 * Custom - Log_Auth
 *
 * Logs an authentication event via EventLogger_Log with category "auth".
 * Callers provide a printf-style format for the message body; the client
 * IP is appended automatically before passing to EventLogger_Log.
 */
void
Log_Auth(uint32_t addr, const char *fmt, ...)
{
	char buf[512];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);

	appendLogAddress(buf, sizeof(buf), n, addr);

	EventLogger_Log(&g_EventLogger, 0, 0, 0, "", "auth", "misc", buf);
}

/*
 * Custom - Log_Game
 *
 * Logs a game connection event via EventLogger_Log with category "game".
 * Used for events after the login-to-game reconnection: character
 * create/enter/delete, client version, disconnect.
 */
void
Log_Game(uint32_t addr, const char *fmt, ...)
{
	char buf[512];
	va_list ap;
	int n;

	va_start(ap, fmt);
	n = vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);

	appendLogAddress(buf, sizeof(buf), n, addr);

	EventLogger_Log(&g_EventLogger, 0, 0, 0, "", "game", "misc", buf);
}
