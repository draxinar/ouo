#ifndef PENDING_AUTH_H_
#define PENDING_AUTH_H_

#include <stdint.h>
#include <time.h>

__extension__ typedef struct CAccount CAccount;

/*
 * One entry in the pending-auth table that bridges login to game
 * connections. BRITANNIA_SELECT (0xA0) hands the client a random nonce
 * via USER_SERVER (0x8C); the nonce is the 4-byte login seed on the
 * reconnect, the key field of POSTLOGIN (0x91) and also the Twofish key
 * for 2.0.4+ clients. The game connection that presents it belongs to
 * the account that logged in.
 */
__extension__ typedef struct PendingAuth PendingAuth;
struct PendingAuth {
	uint32_t nonce;
	CAccount *account;      // account of the login connection
	int gameCipher;         // GAME_NONE / GAME_BF / GAME_TF / GAME_BF_TF
	int bfIndex;            // Blowfish table index
	uint16_t *packetTable;
	int xorVersion;         // CLIENT_* enum for 1.25.x XOR, or -1
	int clientEnum;         // CLIENT_* enum of the detected client, or -1
	time_t created;
};

uint32_t PendingAuth_Create(CAccount *account, int gameCipher, int bfIndex, uint16_t *packetTable, int xorVersion, int clientEnum);
PendingAuth *PendingAuth_Find(uint32_t nonce);
void PendingAuth_Remove(uint32_t nonce);
void PendingAuth_RemoveAccount(const CAccount *account);
void PendingAuth_ExpireStale(void);

#endif /* PENDING_AUTH_H_ */
