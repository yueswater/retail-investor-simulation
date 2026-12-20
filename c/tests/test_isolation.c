#include <string.h>

#include "account.h"
#include "auth.h"
#include "config.h"
#include "money.h"
#include "order.h"
#include "portfolio.h"
#include "test_helpers.h"

/* Agent A must not be able to see or operate on Agent B's orders/account,
 * and a session token must always resolve to its own owner, never to a
 * caller-claimed account_id. */
static void test_agent_cannot_see_or_operate_other_agent_data(void) {
    sqlite3 *db = test_open_db();
    trading_config_t cfg;
    trading_config_default(&cfg);

    T_ASSERT(account_create(db, "agent_a", "password-a", 10000000LL * MONEY_SCALE) == ACCOUNT_OK);
    T_ASSERT(account_create(db, "agent_b", "password-b", 10000000LL * MONEY_SCALE) == ACCOUNT_OK);

    test_seed_bar(db, "1101", "TWSE", 20260101, 5000 * MONEY_SCALE, 0, 0);

    auth_session_t session_a, session_b;
    T_ASSERT(auth_login(db, "agent_a", "password-a", 3600, &session_a) == AUTH_OK);
    T_ASSERT(auth_login(db, "agent_b", "password-b", 3600, &session_b) == AUTH_OK);

    /* Session tokens always resolve to their own owner, no matter what. */
    char resolved[ACCOUNT_ID_MAXLEN];
    T_ASSERT(auth_verify_session(db, session_a.session_token, resolved, sizeof(resolved)) == AUTH_OK);
    T_ASSERT(strcmp(resolved, "agent_a") == 0);
    T_ASSERT(auth_verify_session(db, session_b.session_token, resolved, sizeof(resolved)) == AUTH_OK);
    T_ASSERT(strcmp(resolved, "agent_b") == 0);
    /* agent_b's token must never resolve to agent_a, and vice versa. */
    T_ASSERT(strcmp(resolved, "agent_a") != 0);

    /* agent_a places an order using its OWN resolved account_id. */
    order_t order;
    order_validation_result_t ov = order_submit(db, &cfg, "agent_a", "iso-order-1", "1101", "TWSE",
                                                 ORDER_SIDE_BUY, ORDER_LOT_ROUND, 1000, 20260101, 20260102,
                                                 &order);
    T_ASSERT(ov == ORDER_OK);

    /* agent_b must not be able to read agent_a's order by id. */
    order_t fetched;
    order_validation_result_t grc = order_get(db, order.order_id, "agent_b", &fetched);
    T_ASSERT(grc == ORDER_ERR_ACCOUNT_NOT_FOUND);

    /* agent_a CAN read its own order. */
    grc = order_get(db, order.order_id, "agent_a", &fetched);
    T_ASSERT(grc == ORDER_OK);
    T_ASSERT(strcmp(fetched.account_id, "agent_a") == 0);

    /* agent_b's position list must not contain anything from agent_a. */
    position_t positions[16];
    int num = 0;
    T_ASSERT(portfolio_list_by_account(db, "agent_b", positions, 16, &num) == PORTFOLIO_OK);
    T_ASSERT_EQ_I64(num, 0);

    /* agent_b's own account summary must be unaffected by agent_a's order. */
    account_summary_t sb;
    T_ASSERT(account_get_summary(db, "agent_b", 0, &sb) == ACCOUNT_OK);
    T_ASSERT_EQ_I64(sb.cash_balance_scaled, 10000000LL * MONEY_SCALE);

    sqlite3_close(db);
}

int main(void) {
    test_agent_cannot_see_or_operate_other_agent_data();
    printf("test_isolation: all passed\n");
    return 0;
}
