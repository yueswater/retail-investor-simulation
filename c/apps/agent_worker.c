/*
 * agent_worker.c
 *
 * Minimal standalone entry point that exercises the full Phase 4 pipeline
 * end-to-end: load config from the environment (respecting DRY_RUN),
 * build a sample market snapshot, run one decision cycle through
 * agent_runner, and print what happened. It deliberately does NOT connect
 * to the bank_server process -- it only prints the pending_order_list_t
 * that would be handed off, demonstrating the data structure boundary.
 *
 * Usage:
 *   DRY_RUN=true ./agent_worker                 # safe default, no network, no cost
 *   DRY_RUN=true ./agent_worker neutral          # explicit profile
 *   DRY_RUN=true ./agent_worker retail
 *   DRY_RUN=true PERSONA_TABLE_PATH=config/agent_personas.csv \
 *       ./agent_worker demographic demographic-01   # agent id must be in the table
 *
 * DRY_RUN defaults to true even if unset (see openai_client_config_from_env),
 * so simply running this binary with no environment configured is always
 * safe and free.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "agent_runner.h"
#include "decision_validate.h"

static void print_pending_orders(const pending_order_list_t *orders) {
    if (orders->count == 0) {
        printf("  (no orders)\n");
        return;
    }
    for (size_t i = 0; i < orders->count; i++) {
        const pending_order_t *o = &orders->orders[i];
        printf("  [%zu] %s %s %s %ld shares -- %s\n", i, o->market, o->ticker,
                decision_action_to_string(o->action), o->shares, o->reason);
    }
}

static void print_bank_submit(const pending_order_list_t *orders, void *user_data) {
    (void)user_data;
    printf("[agent_worker] (demo submit callback -- NOT actually sent to bank_server)\n");
    print_pending_orders(orders);
}

int main(int argc, char **argv) {
    const char *profile = (argc > 1) ? argv[1] : "neutral";
    if (argc > 3 || (strcmp(profile, "neutral") != 0 && strcmp(profile, "retail") != 0 &&
                     strcmp(profile, "demographic") != 0)) {
        fprintf(stderr, "usage: %s [neutral|retail|demographic] [agent_id]\n", argv[0]);
        return 2;
    }
    /* The agent id matters for demographic: it selects the row of the
     * persona table (PERSONA_TABLE_PATH) the persona is rendered from. */
    const char *agent_id = (argc > 2) ? argv[2] : "demo-agent-1";

    const char *dry_run_env = getenv("DRY_RUN");
    printf("=== agent_worker starting ===\n");
    printf("profile       : %s\n", profile);
    printf("agent_id      : %s\n", agent_id);
    printf("DRY_RUN env   : %s (unset defaults to DRY_RUN=true for safety)\n",
            dry_run_env != NULL ? dry_run_env : "(unset)");

    agent_runner_config_t cfg = agent_runner_config_from_env(agent_id, profile);

    printf("model_id      : %s\n", cfg.openai_cfg.model_id);
    printf("reasoning     : %s\n", cfg.openai_cfg.reasoning_effort);
    printf("dry_run       : %d\n", cfg.openai_cfg.dry_run);
    printf("budget: max_cost=$%.2f max_requests=%ld max_concurrent=%d stop_on_exceed=%d\n",
            cfg.budget_cfg.max_total_cost_usd, cfg.budget_cfg.max_requests,
            cfg.budget_cfg.max_concurrent_requests, cfg.budget_cfg.stop_on_budget_exceeded);
    /* NOTE: cfg.openai_cfg.api_key is never printed, logged, or otherwise
     * surfaced here -- that is a hard project requirement. */

    budget_state_t budget_state;
    budget_state_init(&budget_state);

    market_snapshot_t snapshot;
    market_snapshot_init(
        &snapshot, "2026-11-27",
        "TWSE 2330 (TSMC) closed at 1,105 TWD, +1.2% on the day. No material "
        "events disclosed today for the securities in the current portfolio. "
        "Current cash balance: 500,000 TWD. Current holdings: none.");

    agent_run_result_t result =
        agent_runner_run_once(&cfg, &budget_state, &snapshot, print_bank_submit, NULL);

    printf("\n=== decision cycle result ===\n");
    printf("status                 : %s\n", openai_status_to_string(result.status));
    printf("has_executable_decision: %d\n", result.has_executable_decision);
    if (result.hold_reason != NULL) {
        printf("hold_reason            : %s\n", result.hold_reason);
    }
    if (result.error_message != NULL) {
        printf("error_message          : %s\n", result.error_message);
    }
    printf("pending_orders.count   : %zu\n", result.pending_orders.count);
    print_pending_orders(&result.pending_orders);

    printf("\n=== experiment log row (not yet written if DB open failed) ===\n");
    printf("experiment_id   : %s\n", result.log_record.experiment_id);
    printf("status          : %s\n", result.log_record.status);
    printf("input_tokens    : %ld\n", result.log_record.input_tokens);
    printf("output_tokens   : %ld\n", result.log_record.output_tokens);
    printf("total_cost      : $%.6f\n", result.log_record.total_cost);
    printf("retry_count     : %d\n", result.log_record.retry_count);
    printf("latency_ms      : %ld\n", result.log_record.latency_ms);

    int exit_code = (result.status == OPENAI_STATUS_OK || result.status == OPENAI_STATUS_DRY_RUN)
                         ? 0
                         : 1;

    agent_run_result_free(&result);
    market_snapshot_free(&snapshot);
    agent_runner_config_free(&cfg);

    return exit_code;
}
