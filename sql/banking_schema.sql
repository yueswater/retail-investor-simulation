-- Banking core schema for the AI trading agent research system (Phase 3).
--
-- All monetary / price columns are INTEGER and store fixed-point values
-- scaled by MONEY_SCALE (10000) as defined in include/money.h. Never
-- store money as REAL.
--
-- Dates are stored as integers in YYYYMMDD form (e.g. 20261127) so they
-- sort and compare naturally without any timezone ambiguity. Timestamps
-- (created_at / expires_at / executed_at) are Unix epoch seconds (INTEGER).

PRAGMA foreign_keys = ON;

-- ---------------------------------------------------------------------
-- accounts: one row per agent. Every agent starts with NT$10,000,000 cash
-- and zero holdings. Passwords are never stored in plaintext -- only a
-- per-account random salt and the salted SHA-256 hash (see src/auth.c).
-- ---------------------------------------------------------------------
CREATE TABLE IF NOT EXISTS accounts (
    account_id      TEXT PRIMARY KEY,
    password_salt   TEXT NOT NULL,              -- 32 hex chars (16 random bytes)
    password_hash   TEXT NOT NULL,              -- 64 hex chars (SHA-256)
    cash_balance    INTEGER NOT NULL DEFAULT 0, -- scaled by MONEY_SCALE
    reserved_cash   INTEGER NOT NULL DEFAULT 0, -- reserved for future limit-order support; always 0 in v1
    realized_pnl    INTEGER NOT NULL DEFAULT 0, -- cumulative realized PnL, scaled
    is_active       INTEGER NOT NULL DEFAULT 1, -- 0/1
    is_verified     INTEGER NOT NULL DEFAULT 1, -- 0/1, KYC/onboarding flag
    created_at      INTEGER NOT NULL,
    CHECK (cash_balance >= 0),
    CHECK (reserved_cash >= 0),
    CHECK (is_active IN (0, 1)),
    CHECK (is_verified IN (0, 1))
);

-- ---------------------------------------------------------------------
-- positions: current holdings per (account, ticker, market). A row with
-- shares = 0 may be kept (not deleted) so average_cost / history is not
-- lost, though in v1 we delete fully-closed positions for simplicity;
-- either policy is fine as application logic owns this, not the schema.
-- ---------------------------------------------------------------------
CREATE TABLE IF NOT EXISTS positions (
    account_id      TEXT NOT NULL REFERENCES accounts(account_id),
    ticker          TEXT NOT NULL,
    market          TEXT NOT NULL,
    shares          INTEGER NOT NULL DEFAULT 0,
    average_cost    INTEGER NOT NULL DEFAULT 0, -- per-share cost, scaled by MONEY_SCALE
    updated_at      INTEGER NOT NULL,
    PRIMARY KEY (account_id, ticker, market),
    CHECK (shares >= 0)
);

CREATE INDEX IF NOT EXISTS idx_positions_account ON positions(account_id);

-- ---------------------------------------------------------------------
-- tradable_universe: the pool of tickers each agent is allowed to trade,
-- with an optional effective date range. ETL / ops populate this table.
-- ---------------------------------------------------------------------
CREATE TABLE IF NOT EXISTS tradable_universe (
    ticker          TEXT NOT NULL,
    market          TEXT NOT NULL,
    effective_from  INTEGER NOT NULL,            -- YYYYMMDD, inclusive
    effective_to    INTEGER NOT NULL DEFAULT 99999999, -- YYYYMMDD, inclusive
    is_active       INTEGER NOT NULL DEFAULT 1,
    PRIMARY KEY (ticker, market, effective_from)
);

CREATE INDEX IF NOT EXISTS idx_universe_ticker ON tradable_universe(ticker, market);

-- ---------------------------------------------------------------------
-- market_daily_bars: daily OHLCV + VWAP + tradability flags. Populated by
-- the Python ETL pipeline from normalized parquet data. execution_price in
-- trades always comes from this table's vwap column for the settlement
-- date (T+1 relative to the order's trade_date).
-- ---------------------------------------------------------------------
CREATE TABLE IF NOT EXISTS market_daily_bars (
    ticker          TEXT NOT NULL,
    market          TEXT NOT NULL,
    trade_date      INTEGER NOT NULL,           -- YYYYMMDD
    open            INTEGER,                    -- scaled by MONEY_SCALE, NULL if unknown
    high            INTEGER,
    low             INTEGER,
    close           INTEGER,
    volume          INTEGER,
    vwap            INTEGER,                    -- scaled by MONEY_SCALE; NULL if no valid VWAP that day
    is_suspended    INTEGER NOT NULL DEFAULT 0, -- 停牌
    is_delisted     INTEGER NOT NULL DEFAULT 0, -- 下市
    PRIMARY KEY (ticker, market, trade_date),
    CHECK (is_suspended IN (0, 1)),
    CHECK (is_delisted IN (0, 1))
);

CREATE INDEX IF NOT EXISTS idx_bars_ticker_date ON market_daily_bars(ticker, market, trade_date);

-- ---------------------------------------------------------------------
-- orders: one row per order submission. client_order_id is an
-- idempotency key chosen by the caller (e.g. agent-generated UUID);
-- resubmitting the same client_order_id for the same account must not
-- create a second order. The UNIQUE constraint on
-- (account_id, ticker, market, trade_date, side) enforces "no duplicate
-- same-side order for the same ticker on the same day"; the application
-- layer additionally enforces the same-day buy-then-sell (wash trade) ban
-- across sides, which a single UNIQUE index cannot express.
-- ---------------------------------------------------------------------
CREATE TABLE IF NOT EXISTS orders (
    order_id        INTEGER PRIMARY KEY AUTOINCREMENT,
    client_order_id TEXT NOT NULL,
    account_id      TEXT NOT NULL REFERENCES accounts(account_id),
    ticker          TEXT NOT NULL,
    market          TEXT NOT NULL,
    side            TEXT NOT NULL CHECK (side IN ('BUY', 'SELL')),
    lot_type        TEXT NOT NULL DEFAULT 'ROUND' CHECK (lot_type IN ('ROUND', 'ODD')),
    shares          INTEGER NOT NULL CHECK (shares > 0),
    trade_date      INTEGER NOT NULL,           -- YYYYMMDD, the day the order was placed (T)
    settlement_date INTEGER NOT NULL,           -- YYYYMMDD, the day whose VWAP will be used (T+1)
    status          TEXT NOT NULL DEFAULT 'PENDING'
                        CHECK (status IN ('PENDING', 'FILLED', 'REJECTED', 'UNFILLED_NO_VWAP', 'CANCELLED')),
    reject_reason   TEXT,
    created_at      INTEGER NOT NULL,
    decided_at      INTEGER,                    -- when status left PENDING
    UNIQUE (account_id, client_order_id),
    UNIQUE (account_id, ticker, market, trade_date, side)
);

CREATE INDEX IF NOT EXISTS idx_orders_account_date ON orders(account_id, trade_date);
CREATE INDEX IF NOT EXISTS idx_orders_status_settle ON orders(status, settlement_date);

-- ---------------------------------------------------------------------
-- trades: one row per FILLED order. order_id is UNIQUE so that an order
-- can never be filled twice, even if the settlement batch job is re-run
-- after a crash (it only re-processes orders still in PENDING status, and
-- the trade insert + order status update happen in the same SQLite
-- transaction, so a crash mid-fill always rolls back cleanly).
-- ---------------------------------------------------------------------
CREATE TABLE IF NOT EXISTS trades (
    trade_id            INTEGER PRIMARY KEY AUTOINCREMENT,
    order_id            INTEGER NOT NULL UNIQUE REFERENCES orders(order_id),
    account_id          TEXT NOT NULL REFERENCES accounts(account_id),
    ticker              TEXT NOT NULL,
    market              TEXT NOT NULL,
    side                TEXT NOT NULL CHECK (side IN ('BUY', 'SELL')),
    shares              INTEGER NOT NULL CHECK (shares > 0),
    execution_price     INTEGER NOT NULL,       -- scaled, = VWAP(settlement_date)
    gross_amount        INTEGER NOT NULL,       -- scaled, shares * execution_price
    commission          INTEGER NOT NULL,       -- scaled
    tax                 INTEGER NOT NULL,       -- scaled (0 for BUY)
    net_cash_delta      INTEGER NOT NULL,       -- scaled, signed (negative for BUY, positive for SELL)
    realized_pnl_delta  INTEGER NOT NULL DEFAULT 0, -- scaled, non-zero only for SELL
    settlement_date     INTEGER NOT NULL,       -- YYYYMMDD, = execution VWAP's date
    executed_at         INTEGER NOT NULL        -- unix epoch seconds
);

CREATE INDEX IF NOT EXISTS idx_trades_account ON trades(account_id);
CREATE INDEX IF NOT EXISTS idx_trades_ticker ON trades(ticker, market);

-- ---------------------------------------------------------------------
-- sessions: opaque bearer tokens mapping to an account_id. All
-- account-mutating API calls must resolve account_id via a valid,
-- non-expired, non-revoked session token -- never trust a caller-supplied
-- account_id directly. See src/auth.c: auth_verify_session().
-- ---------------------------------------------------------------------
CREATE TABLE IF NOT EXISTS sessions (
    session_token   TEXT PRIMARY KEY,
    account_id      TEXT NOT NULL REFERENCES accounts(account_id),
    created_at      INTEGER NOT NULL,
    expires_at      INTEGER NOT NULL,
    revoked         INTEGER NOT NULL DEFAULT 0,
    CHECK (revoked IN (0, 1))
);

CREATE INDEX IF NOT EXISTS idx_sessions_account ON sessions(account_id);

-- ---------------------------------------------------------------------
-- corporate_actions: the bank's own copy of the corporate-action table
-- (cash/stock dividends, capital reductions, par-value changes, share
-- conversions). Same layout as the table python/etl/load_corporate_actions.py
-- writes into data/market.sqlite; apps/bank_server.c copies it in at
-- startup when this table is empty. It is an after-the-fact compilation
-- and is read only by the broker (src/corporate_actions.c); no endpoint
-- returns it. Per-share amounts and ratios are INTEGER x 10^12 (the
-- source is DECIMAL(24,12), so this is exact); NULL means the source
-- field is empty and is never read as 0.
-- ---------------------------------------------------------------------
CREATE TABLE IF NOT EXISTS corporate_actions (
    event_id                     TEXT PRIMARY KEY,
    market                       TEXT NOT NULL,
    ticker                       TEXT NOT NULL,
    ex_date                      INTEGER NOT NULL,  -- YYYYMMDD; for reductions/par changes the first day of new shares
    action_type                  TEXT NOT NULL,
    cash_dividend_e12            INTEGER,           -- TWD per share x 10^12 (final amount)
    stock_dividend_ratio_e12     INTEGER,           -- new shares per old share x 10^12
    share_exchange_ratio_e12     INTEGER,           -- new shares per old share x 10^12
    cash_return_per_share_e12    INTEGER,           -- TWD per share x 10^12
    indicative_cash_dividend_e12 INTEGER,           -- amount known on the ex-date when the final one came later
    cash_amount_announced_at     TEXT,
    cash_amount_announced_date   INTEGER,           -- YYYYMMDD (Taipei) of the final amount's announcement
    payment_date                 INTEGER,           -- YYYYMMDD, NULL = unknown (never credited)
    share_delivery_date          INTEGER,
    share_tradable_date          INTEGER,
    target_market                TEXT,              -- share conversion: the new stock
    target_ticker                TEXT,
    announced_date               INTEGER,
    currency                     TEXT,
    quality_status               TEXT
);

CREATE INDEX IF NOT EXISTS idx_corporate_actions_ex_date ON corporate_actions(ex_date);

-- ---------------------------------------------------------------------
-- corporate_action_progress: for each (account, market) the settlement
-- date up to which corporate actions have been evaluated. A settle for T
-- evaluates the events with last_applied_date < ex_date <= T.
-- tracking_started_after is the date tracking began after (0 for an
-- account that has been tracked from its first settlement; > 0 for an
-- account that already had decided orders when this table appeared, whose
-- earlier events were not applied).
-- ---------------------------------------------------------------------
CREATE TABLE IF NOT EXISTS corporate_action_progress (
    account_id              TEXT NOT NULL REFERENCES accounts(account_id),
    market                  TEXT NOT NULL,
    last_applied_date       INTEGER NOT NULL,   -- YYYYMMDD
    tracking_started_after  INTEGER NOT NULL DEFAULT 0,
    updated_at              INTEGER NOT NULL,
    PRIMARY KEY (account_id, market)
);

-- ---------------------------------------------------------------------
-- corporate_action_ledger: one row per (account, event) for every event
-- on a stock the account held at the end of the day before the ex-date.
-- Written in the same transaction as the position change, so the primary
-- key makes every application idempotent. Cash is a receivable
-- (cash_entitlement - cash_credited) until payment_date, when it is
-- credited to accounts.cash_balance in one transaction with paid_on.
-- status says what was done; needs_review = 1 lists every row a person
-- should look at (anything not fully applied, or cash with no payment
-- date):  SELECT * FROM corporate_action_ledger WHERE needs_review = 1;
-- ---------------------------------------------------------------------
CREATE TABLE IF NOT EXISTS corporate_action_ledger (
    account_id                     TEXT NOT NULL REFERENCES accounts(account_id),
    event_id                       TEXT NOT NULL,
    ticker                         TEXT NOT NULL,
    market                         TEXT NOT NULL,
    action_type                    TEXT NOT NULL,
    ex_date                        INTEGER NOT NULL,
    applied_on                     INTEGER NOT NULL,           -- settlement date of the run that wrote this row
    status                         TEXT NOT NULL,              -- APPLIED, PARTIAL_*, UNHANDLED_* (include/corporate_actions.h)
    needs_review                   INTEGER NOT NULL DEFAULT 0,
    note                           TEXT,
    shares_held                    INTEGER NOT NULL,           -- old ticker, end of the day before ex_date
    shares_after                   INTEGER NOT NULL,           -- old ticker, after the event
    new_ticker                     TEXT,                       -- share conversion only
    new_market                     TEXT,
    new_shares                     INTEGER NOT NULL DEFAULT 0,
    fractional_shares_dropped_e12  INTEGER NOT NULL DEFAULT 0, -- shares x 10^12 not delivered
    average_cost_before            INTEGER NOT NULL,           -- scaled
    average_cost_after             INTEGER NOT NULL,           -- scaled, of the resulting position
    cost_basis_before              INTEGER NOT NULL,           -- scaled
    cost_basis_after               INTEGER NOT NULL,           -- scaled
    cash_per_share_e12             INTEGER NOT NULL DEFAULT 0,
    cash_entitlement               INTEGER NOT NULL DEFAULT 0, -- scaled, whole TWD
    indicative_cash_entitlement    INTEGER,                    -- scaled; NULL unless the final amount came after the ex-date
    final_amount_announced_date    INTEGER,
    payment_date                   INTEGER,                    -- NULL = unknown
    cash_credited                  INTEGER NOT NULL DEFAULT 0, -- scaled
    paid_on                        INTEGER,                    -- settlement date credited, NULL = not yet
    created_at                     INTEGER NOT NULL,
    PRIMARY KEY (account_id, event_id),
    CHECK (needs_review IN (0, 1)),
    CHECK (cash_entitlement >= 0),
    CHECK (cash_credited >= 0 AND cash_credited <= cash_entitlement)
);

CREATE INDEX IF NOT EXISTS idx_ca_ledger_unpaid ON corporate_action_ledger(account_id, paid_on, payment_date);
