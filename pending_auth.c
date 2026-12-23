/*
 * PendingAuth - nonce-keyed table for the login-to-game handoff.
 *
 * When a client picks a shard in BRITANNIA_SELECT, its account and the
 * cipher context are parked here under a random nonce. The client
 * presents the nonce on the new game connection to retrieve them,
 * avoiding the races that the binary's globals would have had under
 * concurrent logins.
 *
 * CUSTOM - no binary equivalent.
 */

#include <fcntl.h>
#include <stdint.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include "pending_auth.h"

#define MAX_PENDING 256
#define EXPIRY_SECS 30

// Custom - nonce-keyed pending authentication slots
static PendingAuth pending[MAX_PENDING];

/*
 * Custom - generateNonce
 *
 * Returns a random nonce that no pending entry has, or 0 when the system
 * has no random bytes to give: whoever guesses a nonce gets the account.
 */
static uint32_t
generateNonce(void)
{
	uint32_t nonce;
	int fd;

	fd = open("/dev/urandom", O_RDONLY);
	if (fd < 0)
		return 0;
	do {
		if (read(fd, &nonce, sizeof(nonce)) != sizeof(nonce)) {
			nonce = 0;
			break;
		}
	} while (nonce == 0 || PendingAuth_Find(nonce) != NULL);
	close(fd);
	return nonce;
}

/*
 * Custom - PendingAuth_Create
 *
 * Allocate a pending auth entry with the given account and cipher config.
 * Returns the random nonce to send in USER_SERVER (0x8C), or 0 when
 * generateNonce has none.
 */
uint32_t
PendingAuth_Create(CAccount *account, int gameCipher, int bfIndex, uint16_t *packetTable, int xorVersion, int clientEnum)
{
	int i;
	uint32_t nonce;
	PendingAuth *pa;

	PendingAuth_ExpireStale();

	nonce = generateNonce();
	if (nonce == 0)
		return 0;

	// Find a free slot (nonce == 0 means empty).
	for (i = 0; i < MAX_PENDING; i++) {
		if (pending[i].nonce == 0)
			break;
	}
	if (i == MAX_PENDING) {
		// Table full - evict oldest entry.
		int oldest = 0;
		for (i = 1; i < MAX_PENDING; i++) {
			if (pending[i].created < pending[oldest].created)
				oldest = i;
		}
		i = oldest;
	}

	pa = &pending[i];
	pa->nonce = nonce;
	pa->account = account;
	pa->gameCipher = gameCipher;
	pa->bfIndex = bfIndex;
	pa->packetTable = packetTable;
	pa->xorVersion = xorVersion;
	pa->clientEnum = clientEnum;
	pa->created = time(NULL);

	return nonce;
}

/*
 * Custom - PendingAuth_Find
 *
 * Look up a pending auth entry by nonce. Returns NULL if not found or
 * older than EXPIRY_SECS.
 */
PendingAuth *
PendingAuth_Find(uint32_t nonce)
{
	int i;

	if (nonce == 0)
		return NULL;
	PendingAuth_ExpireStale();
	for (i = 0; i < MAX_PENDING; i++) {
		if (pending[i].nonce == nonce)
			return &pending[i];
	}
	return NULL;
}

/*
 * Custom - PendingAuth_Remove
 *
 * Remove a pending auth entry by nonce (clear the slot).
 */
void
PendingAuth_Remove(uint32_t nonce)
{
	int i;

	for (i = 0; i < MAX_PENDING; i++) {
		if (pending[i].nonce == nonce) {
			memset(&pending[i], 0, sizeof(pending[i]));
			return;
		}
	}
}

/*
 * Custom - PendingAuth_RemoveAccount
 *
 * Remove the pending auth entries of an account.
 */
void
PendingAuth_RemoveAccount(const CAccount *account)
{
	int i;

	for (i = 0; i < MAX_PENDING; i++) {
		if (pending[i].account == account)
			memset(&pending[i], 0, sizeof(pending[i]));
	}
}

/*
 * Custom - PendingAuth_ExpireStale
 *
 * Remove entries older than EXPIRY_SECS seconds.
 */
void
PendingAuth_ExpireStale(void)
{
	int i;
	time_t now = time(NULL);

	for (i = 0; i < MAX_PENDING; i++) {
		if (pending[i].nonce != 0 && now - pending[i].created > EXPIRY_SECS)
			memset(&pending[i], 0, sizeof(pending[i]));
	}
}
