#ifndef AI_TRADING_AUTH_H
#define AI_TRADING_AUTH_H

#include <stddef.h>
#include <stdint.h>

#include <sqlite3.h>

#include "common.h"

/*
 * Authentication module.
 *
 * Passwords are never stored or compared in plaintext. Each account has a
 * random per-account salt; the stored hash is SHA-256(salt_bytes ||
 * password_bytes), hex-encoded. SHA-256 is implemented locally (see
 * sha256.c) since no system crypto library headers are available on this
 * machine; it is a standard, independently-verifiable implementation (see
 * the test vectors exercised in tests/test_auth.c).
 *
 * Session tokens are opaque random 256-bit values, hex-encoded, stored in
 * the `sessions` table together with the account_id they belong to and an
 * expiry. All account-mutating entry points in this codebase MUST resolve
 * the acting account_id via auth_verify_session() from a caller-supplied
 * session token -- never trust an account_id string supplied directly by a
 * caller/agent. This is what prevents Agent A from acting on Agent B's
 * account.
 */

typedef enum {
    AUTH_OK = 0,
    AUTH_ERR_NOT_FOUND,
    AUTH_ERR_WRONG_PASSWORD,
    AUTH_ERR_ACCOUNT_INACTIVE,
    AUTH_ERR_SESSION_INVALID,
    AUTH_ERR_SESSION_EXPIRED,
    AUTH_ERR_DB,
    AUTH_ERR_INVALID_ARGUMENT
} auth_result_t;

typedef struct {
    char account_id[ACCOUNT_ID_MAXLEN];
    char session_token[SESSION_TOKEN_MAXLEN];
    int64_t created_at;
    int64_t expires_at;
} auth_session_t;

/* --- Low-level primitives (exposed for testing / reuse) --- */

/* Computes SHA-256 of data[0..len) into out[32]. */
void sha256(const unsigned char *data, size_t len, unsigned char out[32]);

/* Fills out_hex (must be at least num_bytes*2+1 chars) with num_bytes of
 * cryptographically random data, hex-encoded. Uses getrandom(2) /
 * /dev/urandom. Returns 0 on success, -1 on failure. */
int auth_random_hex(char *out_hex, size_t num_bytes);

/* Computes hex(SHA256(hex_decode(salt_hex) || password)) into
 * out_hash_hex[PASSWORD_HASH_HEXLEN]. */
void auth_hash_password(const char *password, const char *salt_hex, char out_hash_hex[PASSWORD_HASH_HEXLEN]);

/* --- Account credential management --- */

/* Generates a fresh random salt and hash for `password` and writes them
 * into accounts.password_salt / accounts.password_hash for account_id.
 * The account row must already exist. Returns AUTH_OK or AUTH_ERR_DB /
 * AUTH_ERR_NOT_FOUND. */
auth_result_t auth_set_password(sqlite3 *db, const char *account_id, const char *password);

/* --- Login / session lifecycle --- */

/* Verifies account_id/password against the stored salted hash. On success,
 * creates a new session row (expires in session_ttl_seconds from now) and
 * fills *out_session. Returns AUTH_ERR_NOT_FOUND if no such account,
 * AUTH_ERR_WRONG_PASSWORD on mismatch, AUTH_ERR_ACCOUNT_INACTIVE if the
 * account is deactivated. */
auth_result_t auth_login(sqlite3 *db, const char *account_id, const char *password,
                          int64_t session_ttl_seconds, auth_session_t *out_session);

/* Resolves a session token to its owning account_id (writes up to
 * out_account_id_size-1 bytes + NUL into out_account_id). Returns AUTH_OK if
 * the session exists, is not revoked, and has not expired;
 * AUTH_ERR_SESSION_INVALID if the token is unknown or revoked;
 * AUTH_ERR_SESSION_EXPIRED if it has expired. This is the ONLY sanctioned
 * way to turn a caller-supplied token into an account_id for authorization
 * purposes. */
auth_result_t auth_verify_session(sqlite3 *db, const char *session_token,
                                   char *out_account_id, size_t out_account_id_size);

/* Revokes (logs out) a session token. Returns AUTH_OK even if the token
 * did not exist (idempotent). */
auth_result_t auth_logout(sqlite3 *db, const char *session_token);

#endif /* AI_TRADING_AUTH_H */
