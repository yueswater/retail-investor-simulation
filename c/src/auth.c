#include "auth.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <time.h>

#if defined(__linux__)
#include <sys/random.h>
#endif
#include <stdlib.h>

/* ===================== SHA-256 (self-contained, public-domain style) =====
 * Standard FIPS 180-4 SHA-256. No external crypto dependency is required;
 * correctness is verified against the official test vectors in
 * tests/test_auth.c (SHA256("") and SHA256("abc")).
 * ========================================================================= */

typedef struct {
    uint32_t state[8];
    uint64_t bitlen;
    unsigned char buffer[64];
    size_t buflen;
} sha256_ctx_t;

static const uint32_t SHA256_K[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1,
    0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
    0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
    0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
    0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
    0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
    0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
    0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
    0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};

static uint32_t rotr32(uint32_t x, uint32_t n) { return (x >> n) | (x << (32 - n)); }

static void sha256_transform(sha256_ctx_t *ctx, const unsigned char block[64]) {
    uint32_t w[64];
    for (int i = 0; i < 16; i++) {
        w[i] = ((uint32_t)block[i * 4] << 24) | ((uint32_t)block[i * 4 + 1] << 16) |
               ((uint32_t)block[i * 4 + 2] << 8) | ((uint32_t)block[i * 4 + 3]);
    }
    for (int i = 16; i < 64; i++) {
        uint32_t s0 = rotr32(w[i - 15], 7) ^ rotr32(w[i - 15], 18) ^ (w[i - 15] >> 3);
        uint32_t s1 = rotr32(w[i - 2], 17) ^ rotr32(w[i - 2], 19) ^ (w[i - 2] >> 10);
        w[i] = w[i - 16] + s0 + w[i - 7] + s1;
    }

    uint32_t a = ctx->state[0], b = ctx->state[1], c = ctx->state[2], d = ctx->state[3];
    uint32_t e = ctx->state[4], f = ctx->state[5], g = ctx->state[6], h = ctx->state[7];

    for (int i = 0; i < 64; i++) {
        uint32_t S1 = rotr32(e, 6) ^ rotr32(e, 11) ^ rotr32(e, 25);
        uint32_t ch = (e & f) ^ (~e & g);
        uint32_t temp1 = h + S1 + ch + SHA256_K[i] + w[i];
        uint32_t S0 = rotr32(a, 2) ^ rotr32(a, 13) ^ rotr32(a, 22);
        uint32_t maj = (a & b) ^ (a & c) ^ (b & c);
        uint32_t temp2 = S0 + maj;

        h = g;
        g = f;
        f = e;
        e = d + temp1;
        d = c;
        c = b;
        b = a;
        a = temp1 + temp2;
    }

    ctx->state[0] += a;
    ctx->state[1] += b;
    ctx->state[2] += c;
    ctx->state[3] += d;
    ctx->state[4] += e;
    ctx->state[5] += f;
    ctx->state[6] += g;
    ctx->state[7] += h;
}

static void sha256_init(sha256_ctx_t *ctx) {
    ctx->state[0] = 0x6a09e667;
    ctx->state[1] = 0xbb67ae85;
    ctx->state[2] = 0x3c6ef372;
    ctx->state[3] = 0xa54ff53a;
    ctx->state[4] = 0x510e527f;
    ctx->state[5] = 0x9b05688c;
    ctx->state[6] = 0x1f83d9ab;
    ctx->state[7] = 0x5be0cd19;
    ctx->bitlen = 0;
    ctx->buflen = 0;
}

static void sha256_update(sha256_ctx_t *ctx, const unsigned char *data, size_t len) {
    ctx->bitlen += (uint64_t)len * 8;
    while (len > 0) {
        size_t take = 64 - ctx->buflen;
        if (take > len) take = len;
        memcpy(ctx->buffer + ctx->buflen, data, take);
        ctx->buflen += take;
        data += take;
        len -= take;
        if (ctx->buflen == 64) {
            sha256_transform(ctx, ctx->buffer);
            ctx->buflen = 0;
        }
    }
}

static void sha256_final(sha256_ctx_t *ctx, unsigned char out[32]) {
    /* Standard FIPS 180-4 padding: append 0x80, then zero bytes, until the
     * buffered length is 56 (mod 64); then append the original message
     * length in bits as a big-endian 8-byte suffix, which completes the
     * final 64-byte block(s) and triggers the last transform(s). */
    uint64_t original_bitlen = ctx->bitlen;

    unsigned char pad[64];
    size_t padlen = (ctx->buflen < 56) ? (56 - ctx->buflen) : (120 - ctx->buflen);
    memset(pad, 0, sizeof(pad));
    pad[0] = 0x80;
    sha256_update(ctx, pad, padlen);

    unsigned char lenbytes[8];
    for (int i = 0; i < 8; i++) {
        lenbytes[7 - i] = (unsigned char)(original_bitlen >> (8 * i));
    }
    sha256_update(ctx, lenbytes, 8);

    for (int i = 0; i < 8; i++) {
        out[i * 4] = (unsigned char)(ctx->state[i] >> 24);
        out[i * 4 + 1] = (unsigned char)(ctx->state[i] >> 16);
        out[i * 4 + 2] = (unsigned char)(ctx->state[i] >> 8);
        out[i * 4 + 3] = (unsigned char)(ctx->state[i]);
    }
}

void sha256(const unsigned char *data, size_t len, unsigned char out[32]) {
    sha256_ctx_t ctx;
    sha256_init(&ctx);
    sha256_update(&ctx, data, len);
    sha256_final(&ctx, out);
}

/* ===================== hex helpers ===================== */

static void bytes_to_hex(const unsigned char *bytes, size_t n, char *out_hex) {
    static const char *hexdigits = "0123456789abcdef";
    for (size_t i = 0; i < n; i++) {
        out_hex[i * 2] = hexdigits[(bytes[i] >> 4) & 0xF];
        out_hex[i * 2 + 1] = hexdigits[bytes[i] & 0xF];
    }
    out_hex[n * 2] = '\0';
}

static int hex_to_bytes(const char *hex, unsigned char *out, size_t out_len) {
    size_t hexlen = strlen(hex);
    if (hexlen != out_len * 2) return -1;
    for (size_t i = 0; i < out_len; i++) {
        unsigned int byte;
        if (sscanf(hex + i * 2, "%2x", &byte) != 1) return -1;
        out[i] = (unsigned char)byte;
    }
    return 0;
}

int auth_random_hex(char *out_hex, size_t num_bytes) {
    unsigned char *buf = (unsigned char *)malloc(num_bytes);
    if (!buf) return -1;

    size_t filled = 0;
#if defined(__linux__)
    while (filled < num_bytes) {
        ssize_t n = getrandom(buf + filled, num_bytes - filled, 0);
        if (n < 0) break;
        filled += (size_t)n;
    }
#endif
    if (filled < num_bytes) {
        FILE *f = fopen("/dev/urandom", "rb");
        if (!f) {
            free(buf);
            return -1;
        }
        filled = fread(buf, 1, num_bytes, f);
        fclose(f);
    }
    if (filled != num_bytes) {
        free(buf);
        return -1;
    }

    bytes_to_hex(buf, num_bytes, out_hex);
    free(buf);
    return 0;
}

void auth_hash_password(const char *password, const char *salt_hex, char out_hash_hex[PASSWORD_HASH_HEXLEN]) {
    unsigned char salt_bytes[16];
    hex_to_bytes(salt_hex, salt_bytes, sizeof(salt_bytes));

    size_t pwlen = strlen(password);
    size_t buflen = sizeof(salt_bytes) + pwlen;
    unsigned char *buf = (unsigned char *)malloc(buflen);
    memcpy(buf, salt_bytes, sizeof(salt_bytes));
    memcpy(buf + sizeof(salt_bytes), password, pwlen);

    unsigned char digest[32];
    sha256(buf, buflen, digest);
    free(buf);

    bytes_to_hex(digest, 32, out_hash_hex);
}

/* ===================== DB-backed account/session operations ===================== */

auth_result_t auth_set_password(sqlite3 *db, const char *account_id, const char *password) {
    char salt_hex[PASSWORD_SALT_HEXLEN];
    char hash_hex[PASSWORD_HASH_HEXLEN];

    if (auth_random_hex(salt_hex, 16) != 0) return AUTH_ERR_DB;
    auth_hash_password(password, salt_hex, hash_hex);

    const char *sql = "UPDATE accounts SET password_salt = ?, password_hash = ? WHERE account_id = ?;";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return AUTH_ERR_DB;

    sqlite3_bind_text(stmt, 1, salt_hex, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 2, hash_hex, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(stmt, 3, account_id, -1, SQLITE_TRANSIENT);

    int rc = sqlite3_step(stmt);
    int changes = sqlite3_changes(db);
    sqlite3_finalize(stmt);

    if (rc != SQLITE_DONE) return AUTH_ERR_DB;
    if (changes == 0) return AUTH_ERR_NOT_FOUND;
    return AUTH_OK;
}

auth_result_t auth_login(sqlite3 *db, const char *account_id, const char *password,
                          int64_t session_ttl_seconds, auth_session_t *out_session) {
    const char *sql = "SELECT password_salt, password_hash, is_active FROM accounts WHERE account_id = ?;";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return AUTH_ERR_DB;
    sqlite3_bind_text(stmt, 1, account_id, -1, SQLITE_TRANSIENT);

    int rc = sqlite3_step(stmt);
    if (rc == SQLITE_DONE) {
        sqlite3_finalize(stmt);
        return AUTH_ERR_NOT_FOUND;
    }
    if (rc != SQLITE_ROW) {
        sqlite3_finalize(stmt);
        return AUTH_ERR_DB;
    }

    char salt_hex[PASSWORD_SALT_HEXLEN];
    char stored_hash_hex[PASSWORD_HASH_HEXLEN];
    strncpy(salt_hex, (const char *)sqlite3_column_text(stmt, 0), sizeof(salt_hex) - 1);
    salt_hex[sizeof(salt_hex) - 1] = '\0';
    strncpy(stored_hash_hex, (const char *)sqlite3_column_text(stmt, 1), sizeof(stored_hash_hex) - 1);
    stored_hash_hex[sizeof(stored_hash_hex) - 1] = '\0';
    int is_active = sqlite3_column_int(stmt, 2);
    sqlite3_finalize(stmt);

    if (!is_active) return AUTH_ERR_ACCOUNT_INACTIVE;

    char computed_hash_hex[PASSWORD_HASH_HEXLEN];
    auth_hash_password(password, salt_hex, computed_hash_hex);

    /* Constant-time-ish comparison: compare full length regardless of early
     * mismatch to reduce (not eliminate) timing side-channels. */
    int diff = 0;
    for (size_t i = 0; i < PASSWORD_HASH_HEXLEN - 1; i++) {
        diff |= (unsigned char)(computed_hash_hex[i] ^ stored_hash_hex[i]);
    }
    if (diff != 0) return AUTH_ERR_WRONG_PASSWORD;

    char token_hex[SESSION_TOKEN_MAXLEN];
    if (auth_random_hex(token_hex, 32) != 0) return AUTH_ERR_DB;

    int64_t now = (int64_t)time(NULL);
    int64_t expires = now + session_ttl_seconds;

    const char *ins_sql =
        "INSERT INTO sessions (session_token, account_id, created_at, expires_at, revoked) "
        "VALUES (?, ?, ?, ?, 0);";
    sqlite3_stmt *ins = NULL;
    if (sqlite3_prepare_v2(db, ins_sql, -1, &ins, NULL) != SQLITE_OK) return AUTH_ERR_DB;
    sqlite3_bind_text(ins, 1, token_hex, -1, SQLITE_TRANSIENT);
    sqlite3_bind_text(ins, 2, account_id, -1, SQLITE_TRANSIENT);
    sqlite3_bind_int64(ins, 3, now);
    sqlite3_bind_int64(ins, 4, expires);
    rc = sqlite3_step(ins);
    sqlite3_finalize(ins);
    if (rc != SQLITE_DONE) return AUTH_ERR_DB;

    if (out_session) {
        strncpy(out_session->account_id, account_id, sizeof(out_session->account_id) - 1);
        out_session->account_id[sizeof(out_session->account_id) - 1] = '\0';
        strncpy(out_session->session_token, token_hex, sizeof(out_session->session_token) - 1);
        out_session->session_token[sizeof(out_session->session_token) - 1] = '\0';
        out_session->created_at = now;
        out_session->expires_at = expires;
    }
    return AUTH_OK;
}

auth_result_t auth_verify_session(sqlite3 *db, const char *session_token,
                                   char *out_account_id, size_t out_account_id_size) {
    const char *sql = "SELECT account_id, expires_at, revoked FROM sessions WHERE session_token = ?;";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return AUTH_ERR_DB;
    sqlite3_bind_text(stmt, 1, session_token, -1, SQLITE_TRANSIENT);

    int rc = sqlite3_step(stmt);
    if (rc == SQLITE_DONE) {
        sqlite3_finalize(stmt);
        return AUTH_ERR_SESSION_INVALID;
    }
    if (rc != SQLITE_ROW) {
        sqlite3_finalize(stmt);
        return AUTH_ERR_DB;
    }

    const char *acct = (const char *)sqlite3_column_text(stmt, 0);
    int64_t expires_at = sqlite3_column_int64(stmt, 1);
    int revoked = sqlite3_column_int(stmt, 2);

    if (revoked) {
        sqlite3_finalize(stmt);
        return AUTH_ERR_SESSION_INVALID;
    }
    if (expires_at < (int64_t)time(NULL)) {
        sqlite3_finalize(stmt);
        return AUTH_ERR_SESSION_EXPIRED;
    }

    if (out_account_id && out_account_id_size > 0) {
        strncpy(out_account_id, acct, out_account_id_size - 1);
        out_account_id[out_account_id_size - 1] = '\0';
    }
    sqlite3_finalize(stmt);
    return AUTH_OK;
}

auth_result_t auth_logout(sqlite3 *db, const char *session_token) {
    const char *sql = "UPDATE sessions SET revoked = 1 WHERE session_token = ?;";
    sqlite3_stmt *stmt = NULL;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, NULL) != SQLITE_OK) return AUTH_ERR_DB;
    sqlite3_bind_text(stmt, 1, session_token, -1, SQLITE_TRANSIENT);
    int rc = sqlite3_step(stmt);
    sqlite3_finalize(stmt);
    return (rc == SQLITE_DONE) ? AUTH_OK : AUTH_ERR_DB;
}
