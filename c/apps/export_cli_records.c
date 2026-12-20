/* Read-only, explicit-column CSV export. No authentication or raw model traces.
 * cc -std=c11 -Wall -Wextra -Werror apps/export_cli_records.c -lsqlite3 -o /tmp/export_cli_records
 * Usage: export_cli_records RUN_DIR EXISTING_OUTPUT_DIR
 * Numeric money/price fields retain the bank's 1/10000 TWD units.
 * CSV: all non-null fields quoted, NULL unquoted empty, UTF-8, LF.
 */
#include <sqlite3.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct { const char *db, *file, *sql; } Export;
static const Export exports[] = {
 {"experiment_log.sqlite", "decisions.csv", "SELECT experiment_id,agent_id,date,model_id,model_version,prompt_version,input_snapshot_hash,reasoning_effort,parsed_response,input_tokens,output_tokens,latency_ms,status FROM experiment_log WHERE status='OK' ORDER BY agent_id,date,id"},
 {"experiment_log.sqlite", "call_usage.csv", "SELECT id,experiment_id,agent_id,date,model_id,reasoning_effort,input_tokens,output_tokens,latency_ms,retry_count,status,created_at FROM experiment_log ORDER BY id"},
 {"backtest_state.sqlite", "decision_orders.csv", "SELECT experiment_id,agent_id,trade_date,order_index,market,ticker,side,shares,reason FROM backtest_decision_cache ORDER BY agent_id,trade_date,order_index"},
 {"backtest_state.sqlite", "initial_capital.csv", "SELECT experiment_id,agent_id,initial_capital_scaled FROM backtest_initial_capital ORDER BY agent_id"},
 {"bank.sqlite", "orders.csv", "SELECT order_id,client_order_id,account_id,ticker,market,side,lot_type,shares,trade_date,settlement_date,status,reject_reason FROM orders ORDER BY account_id,trade_date,order_id"},
 {"bank.sqlite", "trades.csv", "SELECT trade_id,order_id,account_id,ticker,market,side,shares,execution_price,gross_amount,commission,tax,net_cash_delta,realized_pnl_delta,settlement_date FROM trades ORDER BY account_id,settlement_date,trade_id"},
 {"bank.sqlite", "accounts_final.csv", "SELECT account_id,cash_balance,reserved_cash,realized_pnl FROM accounts ORDER BY account_id"},
 {"bank.sqlite", "positions_final.csv", "SELECT account_id,ticker,market,shares,average_cost FROM positions ORDER BY account_id,market,ticker"},
 {"bank.sqlite", "corporate_action_progress.csv", "SELECT account_id,market,last_applied_date,tracking_started_after FROM corporate_action_progress ORDER BY account_id,market"},
 {"bank.sqlite", "corporate_action_ledger.csv", "SELECT account_id,event_id,ticker,market,action_type,ex_date,applied_on,status,needs_review,note,shares_held,shares_after,new_ticker,new_market,new_shares,fractional_shares_dropped_e12,average_cost_before,average_cost_after,cost_basis_before,cost_basis_after,cash_per_share_e12,cash_entitlement,indicative_cash_entitlement,final_amount_announced_date,payment_date,cash_credited,paid_on FROM corporate_action_ledger ORDER BY account_id,ex_date,event_id"}
};

static void field(FILE *f, const unsigned char *s) {
    if (!s) return;
    fputc('"', f);
    for (; *s; ++s) { if (*s == '"') fputc('"', f); fputc(*s, f); }
    fputc('"', f);
}

int main(int argc, char **argv) {
    if (argc != 3) { fprintf(stderr, "usage: %s RUN_DIR OUTPUT_DIR\n", argv[0]); return 2; }
    for (size_t i = 0; i < sizeof(exports)/sizeof(exports[0]); ++i) {
        const Export *e = &exports[i];
        char src[4096], dst[4096];
        if (snprintf(src,sizeof(src),"%s/%s",argv[1],e->db) >= (int)sizeof(src) ||
            snprintf(dst,sizeof(dst),"%s/%s",argv[2],e->file) >= (int)sizeof(dst)) return 2;
        sqlite3 *db = NULL; sqlite3_stmt *stmt = NULL;
        if (sqlite3_open_v2(src,&db,SQLITE_OPEN_READONLY,NULL) != SQLITE_OK) {
            fprintf(stderr,"open %s: %s\n",src,sqlite3_errmsg(db)); sqlite3_close(db); return 1;
        }
        if (sqlite3_prepare_v2(db,e->sql,-1,&stmt,NULL) != SQLITE_OK) {
            fprintf(stderr,"query %s: %s\n",e->file,sqlite3_errmsg(db)); sqlite3_close(db); return 1;
        }
        /* Exclusive creation prevents accidentally overwriting a prior export. */
        FILE *f = fopen(dst,"wx");
        if (!f) { perror(dst); sqlite3_finalize(stmt); sqlite3_close(db); return 1; }
        int n = sqlite3_column_count(stmt), rc;
        for (int j=0;j<n;++j) { if(j) fputc(',',f); field(f,(const unsigned char *)sqlite3_column_name(stmt,j)); }
        fputc('\n',f);
        long long rows = 0;
        while ((rc=sqlite3_step(stmt)) == SQLITE_ROW) {
            for(int j=0;j<n;++j) { if(j) fputc(',',f); field(f,sqlite3_column_text(stmt,j)); }
            fputc('\n',f); ++rows;
        }
        int failed = rc != SQLITE_DONE || ferror(f);
        if (fclose(f)) failed = 1;
        if (failed) fprintf(stderr,"export failed %s: %s\n",e->file,sqlite3_errmsg(db));
        sqlite3_finalize(stmt); sqlite3_close(db);
        if (failed) { remove(dst); return 1; }
        printf("%s,%lld\n",e->file,rows);
    }
    return 0;
}
