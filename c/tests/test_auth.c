#include <string.h>

#include "account.h"
#include "auth.h"
#include "money.h"
#include "test_helpers.h"

static void test_sha256_vectors(void) {
    unsigned char out[32];
    char hex[65];

    sha256((const unsigned char *)"", 0, out);
    for (int i = 0; i < 32; i++) sprintf(hex + i * 2, "%02x", out[i]);
    T_ASSERT(strcmp(hex, "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855") == 0);

    sha256((const unsigned char *)"abc", 3, out);
    for (int i = 0; i < 32; i++) sprintf(hex + i * 2, "%02x", out[i]);
    T_ASSERT(strcmp(hex, "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad") == 0);
}

static void test_wrong_password_cannot_login(void) {
    sqlite3 *db = test_open_db();
    T_ASSERT(account_create(db, "acct_pw", "correct-password", 10000000LL * MONEY_SCALE) == ACCOUNT_OK);

    auth_session_t session;
    auth_result_t rc = auth_login(db, "acct_pw", "wrong-password", 3600, &session);
    T_ASSERT(rc == AUTH_ERR_WRONG_PASSWORD);

    rc = auth_login(db, "acct_pw", "correct-password", 3600, &session);
    T_ASSERT(rc == AUTH_OK);
    T_ASSERT(strlen(session.session_token) > 0);

    rc = auth_login(db, "no_such_account", "whatever", 3600, &session);
    T_ASSERT(rc == AUTH_ERR_NOT_FOUND);

    sqlite3_close(db);
}

static void test_session_lifecycle(void) {
    sqlite3 *db = test_open_db();
    T_ASSERT(account_create(db, "acct_sess", "pw123456", 10000000LL * MONEY_SCALE) == ACCOUNT_OK);

    auth_session_t session;
    T_ASSERT(auth_login(db, "acct_sess", "pw123456", 3600, &session) == AUTH_OK);

    char resolved[ACCOUNT_ID_MAXLEN];
    T_ASSERT(auth_verify_session(db, session.session_token, resolved, sizeof(resolved)) == AUTH_OK);
    T_ASSERT(strcmp(resolved, "acct_sess") == 0);

    /* An unknown/garbage token must not resolve to any account. */
    T_ASSERT(auth_verify_session(db, "0000000000000000000000000000000000000000000000000000000000000000",
                                  resolved, sizeof(resolved)) == AUTH_ERR_SESSION_INVALID);

    /* A negative-TTL login should already be expired. */
    auth_session_t expired_session;
    T_ASSERT(auth_login(db, "acct_sess", "pw123456", -10, &expired_session) == AUTH_OK);
    T_ASSERT(auth_verify_session(db, expired_session.session_token, resolved, sizeof(resolved)) ==
              AUTH_ERR_SESSION_EXPIRED);

    /* Logout revokes the session. */
    T_ASSERT(auth_logout(db, session.session_token) == AUTH_OK);
    T_ASSERT(auth_verify_session(db, session.session_token, resolved, sizeof(resolved)) ==
              AUTH_ERR_SESSION_INVALID);

    sqlite3_close(db);
}

int main(void) {
    test_sha256_vectors();
    test_wrong_password_cannot_login();
    test_session_lifecycle();
    printf("test_auth: all passed\n");
    return 0;
}
