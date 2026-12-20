/*
 * hashutil.h
 *
 * Small, dependency-free deterministic hash used to compute
 * input_snapshot_hash for the experiment log: a stable fingerprint of the
 * exact prompt/market-snapshot text sent to the model, so two experiment
 * rows can be compared to see if they saw the same input. This is NOT a
 * cryptographic hash (no security property is needed here, only
 * determinism and low collision rate for research bookkeeping), which is
 * why a simple FNV-1a is used instead of pulling in a crypto library.
 */
#ifndef AI_TRADING_HASHUTIL_H
#define AI_TRADING_HASHUTIL_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

uint64_t fnv1a64(const char *data);

/* Writes the hash of `data` as a 16-character lowercase hex string (plus
 * NUL terminator) into out, which must be at least 17 bytes. */
void fnv1a64_hex(const char *data, char *out, size_t out_size);

#ifdef __cplusplus
}
#endif

#endif /* AI_TRADING_HASHUTIL_H */
