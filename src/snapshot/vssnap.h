#ifndef BUTTERSCOTCH_SNAPSHOT_VSSNAP_H
#define BUTTERSCOTCH_SNAPSHOT_VSSNAP_H

#include "vssnap_wire.h"

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
    VSSNAP_OK = 0,
    VSSNAP_ERROR_INVALID_ARGUMENT,
    VSSNAP_ERROR_OUT_OF_MEMORY,
    VSSNAP_ERROR_IO,
    VSSNAP_ERROR_WRITE_FAILED,
    VSSNAP_ERROR_RENAME_FAILED,
    VSSNAP_ERROR_BAD_MAGIC,
    VSSNAP_ERROR_TRUNCATED_FILE,
    VSSNAP_ERROR_INVALID_UTF8_HEADER,
    VSSNAP_ERROR_INVALID_JSON_HEADER,
    VSSNAP_ERROR_JSON_HEADER_NOT_OBJECT,
    VSSNAP_ERROR_CHUNK_COUNT_ZERO,
    VSSNAP_ERROR_TOO_MANY_CHUNKS,
    VSSNAP_ERROR_MISSING_META,
    VSSNAP_ERROR_UNKNOWN_CHUNK,
    VSSNAP_ERROR_UNKNOWN_CHUNK_VERSION,
    VSSNAP_ERROR_DUPLICATE_CHUNK,
    VSSNAP_ERROR_CHUNK_NOT_PRESENT,
    VSSNAP_ERROR_TRAILING_GARBAGE,
    VSSNAP_ERROR_UNKNOWN_FLAGS,
    VSSNAP_ERROR_DIRECTORY_OVERLAP,
    VSSNAP_ERROR_DIRECTORY_OUT_OF_ORDER,
    VSSNAP_ERROR_DIRECTORY_GAP,
    VSSNAP_ERROR_DIRECTORY_OVERFLOW,
    VSSNAP_ERROR_SIZE_MISMATCH_UNCOMPRESSED,
    VSSNAP_ERROR_DEFLATE_TRUNCATED,
    VSSNAP_ERROR_DEFLATE_SIZE_MISMATCH,
    VSSNAP_ERROR_CHUNK_TOO_LARGE,
    VSSNAP_ERROR_BAD_CHUNK_SHA256,
    VSSNAP_ERROR_WRONG_DONOR_HASH,
    VSSNAP_ERROR_REAL_WIDTH_UNSUPPORTED,
    VSSNAP_ERROR_INCOMPATIBLE_SCHEMA,
    VSSNAP_ERROR_META_MALFORMED,
    VSSNAP_ERROR_META_MISMATCH,
    VSSNAP_ERROR_INVALID_META_VISIBILITY,
    VSSNAP_ERROR_GRAPH_MALFORMED,
    VSSNAP_ERROR_GRAPH_RESOURCE_LIMIT,
    VSSNAP_ERROR_INST_MALFORMED,
    VSSNAP_ERROR_INST_RESOURCE_LIMIT
} VssnapError;

typedef struct {
    char fourcc[4];
    uint32_t schemaVersion;
    uint32_t flags;
    uint64_t uncompressedSize;
    uint64_t compressedSize;
    uint8_t sha256[32];
    uint64_t offset;
} VssnapChunkInfo;

typedef struct VssnapWriter VssnapWriter;
typedef struct VssnapReader VssnapReader;

/* Writer API. The writer owns no user memory: chunk bytes are copied and the
 * hash is always computed over the uncompressed canonical payload. Chunks of
 * at least 128 bytes are deflate-compressed when compression is strictly
 * smaller; smaller chunks are stored uncompressed. META is emitted first from
 * the VssnapMeta passed to create; callers must not add META themselves.
 */
VssnapWriter* vssnap_writer_create(const char* path, const VssnapMeta* meta);
VssnapError vssnap_writer_add_chunk(VssnapWriter* writer, const char fourcc[4], uint32_t schemaVersion,
                                    const void* bytes, size_t len);
VssnapError vssnap_writer_commit(VssnapWriter* writer);
void vssnap_writer_free(VssnapWriter* writer);

/* Reader API. vssnap_reader_open strictly validates the complete container,
 * including directory contiguity, chunk decompression sizes, and SHA-256 over
 * uncompressed payloads. On failure it returns NULL and the process-local
 * diagnostic can be inspected with vssnap_last_error/vssnap_last_diagnostic.
 *
 * vssnap_reader_chunk returns newly malloc'ed uncompressed bytes owned by the
 * caller (free with free()). The container file remains open until close.
 */
VssnapReader* vssnap_reader_open(const char* path);
void vssnap_reader_close(VssnapReader* reader);
VssnapError vssnap_reader_chunk(VssnapReader* reader, const char fourcc[4], uint8_t** outBytes,
                                size_t* outLen, uint32_t* outSchemaVersion);
bool vssnap_reader_chunk_info(const VssnapReader* reader, const char fourcc[4], VssnapChunkInfo* outInfo);
uint32_t vssnap_reader_chunk_count(const VssnapReader* reader);
bool vssnap_reader_chunk_info_at(const VssnapReader* reader, uint32_t index, VssnapChunkInfo* outInfo);
const VssnapMeta* vssnap_reader_meta(const VssnapReader* reader);
VssnapError vssnap_reader_validate_donor(const VssnapReader* reader, const uint8_t expectedSha256[32]);

VssnapError vssnap_last_error(void);
const char* vssnap_last_diagnostic(void);
const char* vssnap_error_name(VssnapError error);

#ifdef __cplusplus
}
#endif

#endif /* BUTTERSCOTCH_SNAPSHOT_VSSNAP_H */
