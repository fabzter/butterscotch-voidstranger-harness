#ifndef BUTTERSCOTCH_SNAPSHOT_VSSNAP_WIRE_H
#define BUTTERSCOTCH_SNAPSHOT_VSSNAP_WIRE_H

/*
 * VSSNAP1 pure wire-schema layer.
 *
 * This header intentionally has no engine, SDL, GL, audio, or platform runtime
 * dependencies. Structs here describe logical wire fields only; host memory
 * layout is never serialized. All multi-byte integer encoding/decoding goes
 * through the explicit little-endian helpers in vssnap.c.
 *
 * Task 1 pins the container framework and META wire struct. Tasks 2-4 extend
 * this file with the semantic chunk payloads (GRPH/INST/DSCR/FILE/TIME/INPT/
 * ROOM/VSPC/DIGS) beside their codecs; the constants below register the full
 * initial chunk namespace so unknown-fourcc validation is stable from day one.
 */

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <float.h>

/* C99 compile-time guard: wire f64 helpers require IEEE-754 binary64
 * doubles. Width alone is not sufficient; the mantissa/exponent shape must
 * also match the 53/1024 binary64 format whose bits are memcpy'ed onto the
 * wire. */
typedef char VssnapWireDoubleMustBeIeee754Binary64[
    (sizeof(double) == sizeof(uint64_t) && DBL_MANT_DIG == 53 && DBL_MAX_EXP == 1024) ? 1 : -1];

#ifdef __cplusplus
extern "C" {
#endif

#define VSSNAP_SCHEMA_MAJOR 1u
#define VSSNAP_SCHEMA_MINOR 0u
#define VSSNAP_REAL_WIDTH_DESKTOP 8u

#define VSSNAP_CHUNK_SCHEMA_VERSION 1u
/* Flag bit 0 means exactly zlib-wrapped deflate bytes: the wrapper produced
 * by the vendored miniz mz_compress2 API and consumed by mz_inflateInit /
 * mz_inflate. It is not a raw DEFLATE stream. */
#define VSSNAP_CHUNK_FLAG_DEFLATE UINT32_C(0x00000001)
#define VSSNAP_CHUNK_FLAG_KNOWN_MASK UINT32_C(0x00000001)

/* Deflate-bomb fence for one uncompressed chunk payload. */
#define VSSNAP_MAX_CHUNK_UNCOMPRESSED_BYTES (UINT64_C(256) * UINT64_C(1024) * UINT64_C(1024))
/* Metadata is small and fixed-shape; cap it independently of chunk payloads. */
#define VSSNAP_MAX_HEADER_BYTES (UINT32_C(1024) * UINT32_C(1024))
#define VSSNAP_MAX_CHUNKS 64u

/* Fixed binary container widths. Directory entries are encoded field-by-field
 * in this packed order (no host padding): fourcc @0, schema_version u32 @4,
 * flags u32 @8, uncompressed_size u64 @12, compressed_size u64 @20,
 * sha256[32] @28, absolute payload offset u64 @60. */
#define VSSNAP_MAGIC_SIZE 8u
#define VSSNAP_DIRECTORY_ENTRY_SIZE 68u
#define VSSNAP_META_WIRE_SIZE 64u

#define VSSNAP_META_ENGINE_COMMIT_CAP 128u
#define VSSNAP_META_WAD_VERSION_CAP 64u
#define VSSNAP_META_CAPTURE_LANE_CAP 64u
#define VSSNAP_META_VISIBILITY_CAP 32u
#define VSSNAP_META_PROVENANCE_CAP 256u

/* META logical wire struct for Task 1. The leading scalar fields are exactly
 * the binary META payload; the trailing fixed-size strings are canonical JSON
 * provenance metadata, not binary state. The binary payload is exactly
 * VSSNAP_META_WIRE_SIZE bytes:
 *   u32 schema_major, u32 schema_minor, u32 real_width, u32 reserved0,
 *   u64 semantic_feature_flags, u64 capture_frame, u8 donor_sha256[32]
 * all little-endian. reserved0 must be zero.
 */
typedef struct {
    uint32_t schemaMajor;
    uint32_t schemaMinor;
    uint32_t realWidth;
    uint64_t semanticFeatureFlags;
    uint64_t captureFrame;
    uint8_t donorSha256[32];
    char engineCommit[VSSNAP_META_ENGINE_COMMIT_CAP];
    char wadVersion[VSSNAP_META_WAD_VERSION_CAP];
    char captureLane[VSSNAP_META_CAPTURE_LANE_CAP];
    char metaVisibility[VSSNAP_META_VISIBILITY_CAP];
    char artifactProvenance[VSSNAP_META_PROVENANCE_CAP];
} VssnapMeta;

/* Bounds-checked wire cursor used by the container and by later chunk codecs. */
typedef struct {
    const uint8_t* bytes;
    size_t len;
    size_t pos;
    bool error;
} VssnapWireReader;

typedef struct {
    uint8_t* bytes;
    size_t len;
    size_t cap;
    bool error;
} VssnapWireWriter;

void vssnap_wire_reader_init(VssnapWireReader* reader, const uint8_t* bytes, size_t len);
bool vssnap_wire_read_bytes(VssnapWireReader* reader, void* out, size_t len);
bool vssnap_wire_read_u8(VssnapWireReader* reader, uint8_t* out);
bool vssnap_wire_read_u32(VssnapWireReader* reader, uint32_t* out);
bool vssnap_wire_read_u64(VssnapWireReader* reader, uint64_t* out);
bool vssnap_wire_read_f64(VssnapWireReader* reader, double* out);
size_t vssnap_wire_remaining(const VssnapWireReader* reader);

void vssnap_wire_writer_init(VssnapWireWriter* writer);
void vssnap_wire_writer_free(VssnapWireWriter* writer);
bool vssnap_wire_write_bytes(VssnapWireWriter* writer, const void* bytes, size_t len);
bool vssnap_wire_write_u8(VssnapWireWriter* writer, uint8_t value);
bool vssnap_wire_write_u32(VssnapWireWriter* writer, uint32_t value);
bool vssnap_wire_write_u64(VssnapWireWriter* writer, uint64_t value);
bool vssnap_wire_write_f64(VssnapWireWriter* writer, double value);

void vssnap_meta_encode_wire(const VssnapMeta* meta, uint8_t out[VSSNAP_META_WIRE_SIZE]);
bool vssnap_meta_decode_wire(const uint8_t* bytes, size_t len, VssnapMeta* out);

/* Registered initial fourcc namespace from spec section 3.2. */
bool vssnap_fourcc_is_registered(const char fourcc[4]);

#ifdef __cplusplus
}
#endif

#endif /* BUTTERSCOTCH_SNAPSHOT_VSSNAP_WIRE_H */
