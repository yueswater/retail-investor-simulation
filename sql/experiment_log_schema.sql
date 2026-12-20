-- experiment_log_schema.sql
--
-- SQLite schema for logging every OpenAI (Responses API) call made by an
-- agent during the research simulation. This is intentionally a SEPARATE
-- database/schema from sql/banking_schema.sql (owned by the banking
-- module) -- experiment telemetry and ledger/account state must never be
-- mixed in the same tables.
--
-- Hard requirement this schema exists to support: an API failure (network
-- error, timeout, non-2xx, refusal, truncation, JSON parse failure) must
-- NEVER be indistinguishable from the agent genuinely deciding to HOLD.
-- `status` is the field that disambiguates this; agent_runner must always
-- be able to tell "model really chose HOLD" (status='OK' or 'DRY_RUN' with
-- parsed_response.orders == []) apart from "this call did not succeed"
-- (any of the *_ERROR / REFUSAL / TRUNCATED / BUDGET_EXCEEDED statuses).

PRAGMA foreign_keys = ON;

CREATE TABLE IF NOT EXISTS experiment_log (
    -- Surrogate primary key for the row itself.
    id INTEGER PRIMARY KEY AUTOINCREMENT,

    -- Logical identifier for this experiment/run (groups many calls together,
    -- e.g. one id per backtest execution). Not globally unique across machines
    -- by itself -- treat as an opaque label chosen by the caller.
    experiment_id TEXT NOT NULL,

    -- Which configured agent persona made this call (e.g. "neutral-agent-1",
    -- "retail-agent-1"). Corresponds to prompts/<profile>.md.
    agent_id TEXT NOT NULL,

    -- The simulated trading date this decision cycle is for (ISO-8601,
    -- e.g. '2026-11-27'). This is simulation time, not wall-clock call time.
    date TEXT NOT NULL,

    -- Model identifier as configured, e.g. 'gpt-6.1-terra'.
    model_id TEXT NOT NULL,

    -- Model/API version string reported by the provider, if any. May be
    -- NULL for DRY_RUN calls where no real API version is available.
    model_version TEXT,

    -- Which prompt file/version was used as the system prompt, e.g.
    -- 'neutral-v1' or 'retail-v1'. Lets prompt changes be tracked over time.
    prompt_version TEXT NOT NULL,

    -- Deterministic hash (see include/hashutil.h, FNV-1a 64-bit hex) of
    -- the exact input snapshot (system + user prompt text) sent to the
    -- model, so identical inputs across experiments can be detected.
    input_snapshot_hash TEXT NOT NULL,

    -- Provider-assigned request id for the call, if the call reached the
    -- provider at all. NULL for DRY_RUN and for failures that occurred
    -- before any request id was returned (e.g. connection refused).
    request_id TEXT,

    -- Full raw HTTP response body text (or, on failure, whatever error body
    -- was available) exactly as received, for audit/debugging. Must never
    -- contain the API key (the key is sent only in the Authorization
    -- header, which is never logged here).
    raw_response TEXT,

    -- The structured-output JSON text the model produced, after it has been
    -- extracted from the raw response (still the model's own JSON, before
    -- or after schema validation -- whichever was last successfully
    -- obtained). NULL if no parseable decision JSON was ever obtained
    -- (e.g. API_ERROR, TIMEOUT, REFUSAL).
    parsed_response TEXT,

    -- Reasoning effort used for the call, e.g. 'low'. Recorded per-row
    -- because it is a cost-relevant and behavior-relevant knob that may
    -- change between experiments.
    reasoning_effort TEXT NOT NULL,

    -- Actual token usage reported by the API for this call. 0 for DRY_RUN
    -- and for calls that never reached the point of getting a usage block.
    input_tokens INTEGER NOT NULL DEFAULT 0,
    output_tokens INTEGER NOT NULL DEFAULT 0,

    -- Cost in USD computed from input_tokens/output_tokens using the fixed
    -- project pricing (input $1.00 / 1M tokens, output $5.00 / 1M tokens).
    -- 0 for DRY_RUN calls, which never spend real money.
    total_cost REAL NOT NULL DEFAULT 0.0,

    -- Wall-clock latency of the call attempt (including any retries it
    -- took), in milliseconds.
    latency_ms INTEGER NOT NULL DEFAULT 0,

    -- Number of retry attempts made beyond the first try (0 means the
    -- first attempt succeeded or the first attempt's failure was not
    -- retried, e.g. a non-retryable error).
    retry_count INTEGER NOT NULL DEFAULT 0,

    -- Disambiguates every outcome this call could have had. See the
    -- CHECK constraint below for the closed set of values. In particular:
    --   'OK'              -- real API call succeeded, decision JSON parsed and schema-valid
    --   'DRY_RUN'         -- no network call made; fixed mock HOLD decision returned
    --   'API_ERROR'       -- network/HTTP failure (non-timeout) talking to the provider
    --   'TIMEOUT'         -- the call exceeded REQUEST_TIMEOUT_SECONDS
    --   'JSON_PARSE_ERROR'-- HTTP succeeded but the response body / structured
    --                        output text could not be parsed as the expected JSON
    --   'SCHEMA_INVALID'  -- JSON parsed, but failed decision.schema.json-level
    --                        validation (bad action/shares/reason length, etc.)
    --   'REFUSAL'         -- the model explicitly refused to answer
    --   'TRUNCATED'       -- the output was cut off (e.g. max output tokens)
    --   'BUDGET_EXCEEDED' -- the call was never sent because the budget gate
    --                        (MAX_TOTAL_COST_USD / MAX_REQUESTS /
    --                        MAX_CONCURRENT_REQUESTS) blocked it
    --   'MISSING_API_KEY' -- DRY_RUN=false but OPENAI_API_KEY was not set
    --   'LOCAL_ERROR'     -- a local precondition failed before any call was
    --                        attempted (e.g. prompt file or schema file missing)
    -- Only 'OK' and 'DRY_RUN' may ever be treated upstream as a usable
    -- decision (including a genuine HOLD); every other status MUST result
    -- in zero executable orders being produced.
    status TEXT NOT NULL CHECK (status IN (
        'OK',
        'DRY_RUN',
        'API_ERROR',
        'TIMEOUT',
        'JSON_PARSE_ERROR',
        'SCHEMA_INVALID',
        'REFUSAL',
        'TRUNCATED',
        'BUDGET_EXCEEDED',
        'MISSING_API_KEY',
        'LOCAL_ERROR'
    )),

    -- Row creation time (wall clock, UTC), independent of `date` (which is
    -- simulation time). Defaults to insertion time.
    created_at TEXT NOT NULL DEFAULT (strftime('%Y-%m-%dT%H:%M:%fZ', 'now'))
);

CREATE INDEX IF NOT EXISTS idx_experiment_log_experiment_id
    ON experiment_log (experiment_id);

CREATE INDEX IF NOT EXISTS idx_experiment_log_agent_date
    ON experiment_log (agent_id, date);

CREATE INDEX IF NOT EXISTS idx_experiment_log_status
    ON experiment_log (status);
