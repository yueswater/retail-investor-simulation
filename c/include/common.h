#ifndef AI_TRADING_COMMON_H
#define AI_TRADING_COMMON_H

/* Shared buffer-size constants used across the banking core modules. Sizes
 * include the terminating NUL. */

#define ACCOUNT_ID_MAXLEN 64
#define TICKER_MAXLEN 16
#define MARKET_MAXLEN 16
#define CLIENT_ORDER_ID_MAXLEN 96
#define SESSION_TOKEN_MAXLEN 65 /* 32 bytes -> 64 hex chars + NUL */
#define PASSWORD_HASH_HEXLEN 65 /* SHA-256 -> 64 hex chars + NUL */
#define PASSWORD_SALT_HEXLEN 33 /* 16 bytes -> 32 hex chars + NUL */
#define REJECT_REASON_MAXLEN 128

#endif /* AI_TRADING_COMMON_H */
