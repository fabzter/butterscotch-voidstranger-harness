#ifndef BUTTERSCOTCH_SNAPSHOT_VSSNAP_JSON_H
#define BUTTERSCOTCH_SNAPSHOT_VSSNAP_JSON_H

/*
 * Read-only JSON rendering for VSSNAP1 containers.  This is part of the pure
 * layer-1 wire library: it consumes the shared strict container reader and
 * wire decoders only.  JSON is diagnostic/inspection output and is never an
 * authoritative snapshot encoding.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdio.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Render one validated container as deterministic compact JSON.
 * chunkFilter is either NULL or exactly four ASCII bytes; when present only
 * that chunk is emitted.  Returns false and fills errorBuffer on container
 * validation, filter, or output errors.
 */
bool vssnap_json_dump_container(const char* path, const char* chunkFilter,
                                FILE* out, char* errorBuffer, size_t errorBufferSize);

#ifdef __cplusplus
}
#endif

#endif /* BUTTERSCOTCH_SNAPSHOT_VSSNAP_JSON_H */
