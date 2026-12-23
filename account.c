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
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <unistd.h>
#ifdef __linux__
#include <sys/xattr.h>
#endif

#include "account.h"
#include "dynamic.h"
#include "io.h"
#include "log.h"
#include "sha256.h"

static uint32_t hashLogin(const char *login);
static int Account_ValidateLogin(const char *login);
static int Account_ValidatePassword(const char *password);
static void generateSalt(uint8_t *salt);
static void computePassHash(const uint8_t *salt, const char *password, uint8_t *out);
static void hexEncode(const uint8_t *data, int len, char *out);
static int hexDecode(const char *hex, uint8_t *out, int len);
static char *splitLogin(char *line, char login[31]);
static void skipLine(const char *login, const char *why);
static void copyChatName(char *dst, const char *src);
static void appendLogAddress(char *buf, size_t bufSize, int formattedLen, uint32_t addr);

#define ACCOUNT_HASH_SIZE 64

// Custom - login-to-account hash table
static CAccount *accountHash[ACCOUNT_HASH_SIZE];
// Custom - next sequential account number to assign
static uint32_t nextAccountNum = 1;

// Custom - path to the account database file
static const char *accessListPath = "../.rundir/access.list";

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

static int
hexDecode(const char *hex, uint8_t *out, int len)
{
	int i;
	for (i = 0; i < len; i++) {
		unsigned int val;
		if (sscanf(hex + i * 2, "%2x", &val) != 1)
			return 0;
		out[i] = (uint8_t)val;
	}
	return 1;
}

/*
 * Custom - splitLogin
 *
 * Copies the login name that starts an access.list line into login, and
 * returns the rest of the line, from the credential on, or NULL when no
 * name fits. A name may contain spaces but no colon, so the credential is
 * the field with the line's first colon. A line without a colon has a bad
 * credential, and its name is the first field.
 */
static char *
splitLogin(char *line, char login[31])
{
	char *credential, *end;

	while (*line == ' ' || *line == '\t')
		line++;
	credential = strchr(line, ':');
	if (credential != NULL) {
		while (credential > line && credential[-1] != ' ' && credential[-1] != '\t')
			credential--;
	} else {
		credential = line + strcspn(line, " \t");
	}
	end = credential;
	while (end > line && (end[-1] == ' ' || end[-1] == '\t'))
		end--;
	if (end == line || end - line > 30)
		return NULL;
	memcpy(login, line, end - line);
	login[end - line] = '\0';
	return credential;
}

/*
 * Custom - skipLine
 *
 * Logs an access.list line that the loaders drop.
 */
static void
skipLine(const char *login, const char *why)
{
	char buf[128];

	snprintf(buf, sizeof(buf), "skipping '%s' (%s)", login, why);
	EventLogger_Log(&g_EventLogger, 0, 0, 0, "", "account", "misc", buf);
}

/*
 * Custom - copyChatName
 *
 * Copies the optional trailing chat-name field of an access.list line into
 * a 32-byte account field. The chat name is the last field and may contain
 * spaces, so it is taken as the rest of the line: leading whitespace is
 * skipped, the line terminator and trailing spaces are stripped.
 */
static void
copyChatName(char *dst, const char *src)
{
	int i;

	while (*src == ' ' || *src == '\t')
		src++;
	i = 0;
	while (src[i] != '\0' && src[i] != '\n' && src[i] != '\r' && i < 31) {
		dst[i] = src[i];
		i++;
	}
	while (i > 0 && dst[i - 1] == ' ')
		i--;
	dst[i] = '\0';
}

/*
 * Custom - Account_Init
 */
void
Account_Init(void)
{
	memset(accountHash, 0, sizeof(accountHash));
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
 * Custom - Account_LoadAll
 *
 * File format: login salt_hex:hash_hex accountNum flags plevel
 */
int
Account_LoadAll(void)
{
	FILE *fp;
	char line[256];
	char login[31], credential[128];
	uint32_t accountNum, flags;
	unsigned int plevel;
	int count = 0;

	fp = fopen(accessListPath, "r");
	if (fp == NULL)
		return 0;

	while (fgets(line, sizeof(line), fp) != NULL) {
		int consumed = 0;
		char *rest = splitLogin(line, login);
		if (rest == NULL || sscanf(rest, "%127s %u %u %u%n", credential, &accountNum, &flags, &plevel, &consumed) != 4)
			continue;

		char *colon = strchr(credential, ':');
		if (colon == NULL || colon - credential != 16 || strlen(colon + 1) != 64) {
			skipLine(login, "bad credential format");
			continue;
		}

		// An older server made another account, with a higher number,
		// at every login of a 30-character name: keep the lowest.
		CAccount *acct = Account_FindByLogin(login);
		if (acct != NULL) {
			skipLine(login, "second account of that name");
			if (accountNum > acct->accountNum)
				continue;
		} else {
			acct = malloc(sizeof(CAccount));
			strncpy(acct->login, login, 30);
			acct->login[30] = '\0';
			uint32_t bucket = hashLogin(acct->login);
			acct->next = accountHash[bucket];
			accountHash[bucket] = acct;
			count++;
		}
		acct->accountNum = accountNum;
		acct->flags = flags;
		acct->plevel = (uint8_t)plevel;
		copyChatName(acct->chatName, rest + consumed);
		hexDecode(credential, acct->salt, 8);
		hexDecode(colon + 1, acct->passHash, 32);
		Account_ReserveNum(accountNum);
	}

	fclose(fp);
	return count;
}

/*
 * Custom - writeAccounts
 *
 * Writes the lines of access.list.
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
		if (fchown(fd, -1, st.st_gid) != 0)
			st.st_mode &= ~070;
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
 * control list, it writes over the old one. The file holds password hashes: the
 * first one is for its owner alone. Returns 0, or -1 after reporting the error,
 * which leaves the file as it was.
 */
int
Account_SaveAll(void)
{
	char path[PATH_MAX], tmp[PATH_MAX + 4];
	int err;

	err = findAccessList(path);
	if (err != 0) {
		ReportSaveError("Account", strerror(err));
		return -1;
	}
	snprintf(tmp, sizeof(tmp), "%s.tmp", path);
	err = hasAcl(path) ? EPERM : writeNewFile(tmp, path);
	if (err == 0 && rename(tmp, path) != 0)
		err = errno;
	if (err != 0)
		unlink(tmp);
	if (err == EACCES || err == EPERM || err == EROFS || err == EBUSY)
		err = overwriteFile(path);
	if (err != 0) {
		ReportSaveError("Account", strerror(err));
		return -1;
	}
	return 0;
}

/*
 * Custom - Account_ReloadAll
 *
 * Re-reads access.list and updates flags/plevel on existing accounts.
 * New accounts found in the file are added. Existing accounts not in the
 * file are left in memory (they may have active sessions).
 * Called from the main loop in response to SIGHUP.
 */
void
Account_ReloadAll(void)
{
	FILE *fp;
	char line[256];
	char login[31], credential[128];
	uint32_t accountNum, flags;
	unsigned int plevel;
	int updated = 0, added = 0;

	fp = fopen(accessListPath, "r");
	if (fp == NULL) {
		EventLogger_Log(&g_EventLogger, 0, 0, 0, "", "account", "misc", "reload failed - cannot open access.list");
		return;
	}

	while (fgets(line, sizeof(line), fp) != NULL) {
		int consumed = 0;
		char *rest = splitLogin(line, login);
		if (rest == NULL || sscanf(rest, "%127s %u %u %u%n", credential, &accountNum, &flags, &plevel, &consumed) != 4)
			continue;

		CAccount *acct = Account_FindByLogin(login);
		if (acct != NULL && acct->accountNum != accountNum) {
			skipLine(login, "another account number");
			continue;
		}
		if (acct != NULL) {
			acct->flags = flags;
			acct->plevel = (uint8_t)plevel;
			copyChatName(acct->chatName, rest + consumed);
			char *colon = strchr(credential, ':');
			if (colon != NULL && colon - credential == 16 && strlen(colon + 1) == 64) {
				hexDecode(credential, acct->salt, 8);
				hexDecode(colon + 1, acct->passHash, 32);
			}
			updated++;
		} else {
			char *colon = strchr(credential, ':');
			if (colon == NULL || colon - credential != 16 || strlen(colon + 1) != 64)
				continue;
			acct = malloc(sizeof(CAccount));
			strncpy(acct->login, login, 30);
			acct->login[30] = '\0';
			acct->accountNum = accountNum;
			acct->flags = flags;
			acct->plevel = (uint8_t)plevel;
			copyChatName(acct->chatName, rest + consumed);
			hexDecode(credential, acct->salt, 8);
			hexDecode(colon + 1, acct->passHash, 32);

			uint32_t bucket = hashLogin(acct->login);
			acct->next = accountHash[bucket];
			accountHash[bucket] = acct;

			Account_ReserveNum(accountNum);
			added++;
		}
	}

	fclose(fp);
	{
		char buf[128];
		snprintf(buf, sizeof(buf), "reloaded access.list (%d updated, %d added)", updated, added);
		EventLogger_Log(&g_EventLogger, 0, 0, 0, "", "account", "misc", buf);
	}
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
 * Resolve an accountNum back to its CAccount record by scanning all hash
 * buckets. Accounts are keyed by login name in the hash; this scan is used
 * by paths that only have the numeric accountNum (e.g. archived players
 * without a live usersock).
 */
CAccount *
Account_FindByNum(uint32_t accountNum)
{
	int i;

	if (accountNum == 0)
		return NULL;

	for (i = 0; i < ACCOUNT_HASH_SIZE; i++) {
		CAccount *acct;
		for (acct = accountHash[i]; acct != NULL; acct = acct->next) {
			if (acct->accountNum == accountNum)
				return acct;
		}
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
	strncpy(acct->chatName, chatName, 31);
	acct->chatName[31] = '\0';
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
 */
CAccount *
Account_Create(const char *login, const char *password)
{
	CAccount *acct;
	uint32_t bucket;

	acct = malloc(sizeof(CAccount));
	strncpy(acct->login, login, 30);
	acct->login[30] = '\0';
	generateSalt(acct->salt);
	computePassHash(acct->salt, password, acct->passHash);
	acct->accountNum = nextAccountNum++;
	acct->flags = 0;
	acct->plevel = 0;
	acct->chatName[0] = '\0';

	bucket = hashLogin(acct->login);
	acct->next = accountHash[bucket];
	accountHash[bucket] = acct;

	Account_SaveAll();

	{
		char buf[128];
		snprintf(buf, sizeof(buf), "created '%s' accountNum=%u", acct->login, acct->accountNum);
		EventLogger_Log(&g_EventLogger, 0, 0, 0, "", "account", "misc", buf);
	}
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

	if (login[0] == ' ' || login[len - 1] == ' ')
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
 */
CAccount *
Account_FindOrCreate(const char *login, const char *password)
{
	if (!Account_ValidateLogin(login) || !Account_ValidatePassword(password))
		return NULL;

	if (Account_FindByLogin(login) == NULL)
		return Account_Create(login, password);
	return Account_Authenticate(login, password);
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
