#ifndef BUTTERSCOTCH_SNAPSHOT_SHA256_H
#define BUTTERSCOTCH_SNAPSHOT_SHA256_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct {
    uint32_t state[8];
    uint64_t totalBytes;
    uint8_t block[64];
    size_t blockBytes;
} Sha256;

void sha256_init(Sha256* ctx);
void sha256_update(Sha256* ctx, const void* bytes, size_t len);
void sha256_final(Sha256* ctx, uint8_t out32[32]);
void sha256(const void* bytes, size_t len, uint8_t out32[32]);

#ifdef __cplusplus
}
#endif

#endif /* BUTTERSCOTCH_SNAPSHOT_SHA256_H */
