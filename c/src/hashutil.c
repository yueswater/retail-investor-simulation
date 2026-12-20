#include "hashutil.h"

#include <stdio.h>
#include <string.h>

#define FNV_OFFSET_BASIS 14695981039346656037ULL
#define FNV_PRIME 1099511628211ULL

uint64_t fnv1a64(const char *data) {
    uint64_t hash = FNV_OFFSET_BASIS;
    if (data == NULL) {
        return hash;
    }
    const unsigned char *p = (const unsigned char *)data;
    while (*p != '\0') {
        hash ^= (uint64_t)(*p);
        hash *= FNV_PRIME;
        p++;
    }
    return hash;
}

void fnv1a64_hex(const char *data, char *out, size_t out_size) {
    uint64_t h = fnv1a64(data);
    if (out_size == 0) {
        return;
    }
    snprintf(out, out_size, "%016llx", (unsigned long long)h);
}
