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

/* Float instance fields are canonical IEEE-754 binary32 on the wire. */
typedef char VssnapWireFloatMustBeIeee754Binary32[
    (sizeof(float) == sizeof(uint32_t) && FLT_MANT_DIG == 24 && FLT_MAX_EXP == 128) ? 1 : -1];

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

/* ===[ GRPH logical wire schema (schema version 1) ]===
 *
 * Graph ids are zero-based dense indexes into their per-kind table. They are
 * never host addresses. Chunk payloads outside GRPH carry only VssnapGraphRef
 * or VssnapWireRValue references; object definitions live exclusively in the
 * snapshot-wide GRPH chunk.
 */
#define VSSNAP_GRPH_WIRE_VERSION 1u
#define VSSNAP_MAX_GRAPH_DEPTH 256u
/* Decode resource fences. The cell cost is deliberately a conservative
 * wire-independent estimate, not sizeof(any host struct). */
#define VSSNAP_GRPH_MAX_TABLE_OBJECTS (UINT32_C(1024) * UINT32_C(1024))
#define VSSNAP_GRPH_MAX_DECODE_MEMORY_BYTES (UINT64_C(64) * UINT64_C(1024) * UINT64_C(1024))
#define VSSNAP_GRPH_DECODE_CELL_COST_BYTES UINT64_C(64)
#define VSSNAP_GRPH_DECODE_OBJECT_COST_BYTES UINT64_C(512)
#define VSSNAP_GRAPH_STRING_INDEX_NULL UINT32_C(0xffffffff)
#define VSSNAP_WIRE_STRUCT_OBJECT_INDEX (-1)

/* RValue type numeric values mirror rvalue.h exactly. They are duplicated
 * here because this layer is deliberately engine-independent. */
typedef enum {
    VSSNAP_WIRE_RVALUE_UNDEFINED = 0,
    VSSNAP_WIRE_RVALUE_STRING = 1,
    VSSNAP_WIRE_RVALUE_INT32 = 2,
    VSSNAP_WIRE_RVALUE_INT64 = 3,
    VSSNAP_WIRE_RVALUE_BOOL = 4,
    VSSNAP_WIRE_RVALUE_REAL = 5,
    VSSNAP_WIRE_RVALUE_ARRAY = 6,
    VSSNAP_WIRE_RVALUE_METHOD = 7,
    VSSNAP_WIRE_RVALUE_STRUCT = 8,
    VSSNAP_WIRE_RVALUE_ASSETREF = 9
} VssnapWireRValueType;

/* GML instruction type numeric values mirror rvalue.h. */
typedef enum {
    VSSNAP_WIRE_GML_TYPE_DOUBLE = 0x0,
    VSSNAP_WIRE_GML_TYPE_FLOAT = 0x1,
    VSSNAP_WIRE_GML_TYPE_INT32 = 0x2,
    VSSNAP_WIRE_GML_TYPE_INT64 = 0x3,
    VSSNAP_WIRE_GML_TYPE_BOOL = 0x4,
    VSSNAP_WIRE_GML_TYPE_VARIABLE = 0x5,
    VSSNAP_WIRE_GML_TYPE_STRING = 0x6,
    VSSNAP_WIRE_GML_TYPE_INT16 = 0xf
} VssnapWireGmlType;

/* Asset type numeric values mirror rvalue.h. */
typedef enum {
    VSSNAP_WIRE_ASSET_TYPE_OBJECT = 0,
    VSSNAP_WIRE_ASSET_TYPE_SPRITE = 1,
    VSSNAP_WIRE_ASSET_TYPE_SOUND = 2,
    VSSNAP_WIRE_ASSET_TYPE_ROOM = 3,
    VSSNAP_WIRE_ASSET_TYPE_PATH = 4,
    VSSNAP_WIRE_ASSET_TYPE_SCRIPT = 5,
    VSSNAP_WIRE_ASSET_TYPE_FONT = 6,
    VSSNAP_WIRE_ASSET_TYPE_TIMELINE = 7,
    VSSNAP_WIRE_ASSET_TYPE_SHADER = 8,
    VSSNAP_WIRE_ASSET_TYPE_SEQUENCE = 9,
    VSSNAP_WIRE_ASSET_TYPE_ANIMCURVE = 10,
    VSSNAP_WIRE_ASSET_TYPE_PARTICLESYSTEM = 11,
    VSSNAP_WIRE_ASSET_TYPE_TILEMAP = 12,
    VSSNAP_WIRE_ASSET_TYPE_TILESET = 13,
    VSSNAP_WIRE_ASSET_TYPE_INSTANCE = 14,
    VSSNAP_WIRE_ASSET_TYPE_PARTICLESYSTEMINSTANCE = 15
} VssnapWireAssetRefType;

typedef enum {
    VSSNAP_GRAPH_REF_NULL = 0,
    VSSNAP_GRAPH_REF_ARRAY = 1,
    VSSNAP_GRAPH_REF_METHOD = 2,
    VSSNAP_GRAPH_REF_STRUCT = 3,
    VSSNAP_GRAPH_REF_INSTANCE = 4
} VssnapGraphRefKind;

typedef struct {
    uint8_t kind;
    uint32_t id;
} VssnapGraphRef;

typedef enum {
    VSSNAP_WIRE_STRING_NULL = 0,
    VSSNAP_WIRE_STRING_INTERNED = 1,
    VSSNAP_WIRE_STRING_DATAWIN_STRG = 2
} VssnapWireStringStorage;

/* Logical decoded form of one serialized RValue. Only the fields relevant to
 * `type` are serialized; the rest are zeroed by the decoder. */
typedef struct {
    uint8_t type;
    uint8_t ownsReference;
    uint8_t gmlStackType;
    uint8_t assetRefType;
    int32_t int32;
    int64_t int64;
    double real;
    uint8_t stringStorage;
    uint32_t stringIndex;
    VssnapGraphRef objectRef;
} VssnapWireRValue;

typedef enum {
    VSSNAP_WIRE_ARRAY_LEGACY = 0,
    VSSNAP_WIRE_ARRAY_MODERN = 1
} VssnapWireArrayType;

typedef enum {
    VSSNAP_WIRE_ARRAY_OWNER_NULL = 0,
    VSSNAP_WIRE_ARRAY_OWNER_U64 = 1
} VssnapWireArrayOwnerKind;

/* Legacy rows are stored row-major. Modern arrays are exactly one row whose
 * length is the flat array length; keeping one shape here makes the wire codec
 * total-cell budget uniform. */
typedef struct {
    uint8_t type;
    uint8_t ownerKind;
    uint64_t ownerToken;
    uint32_t rowCount;
    uint32_t* rowLengths;
    uint64_t cellCount;
    VssnapWireRValue* cells;
} VssnapWireArray;

typedef enum {
    VSSNAP_WIRE_METHOD_SCRIPT = 0,
    VSSNAP_WIRE_METHOD_BUILTIN = 1,
    VSSNAP_WIRE_METHOD_UNRESOLVED = 2
} VssnapWireMethodKind;

typedef struct {
    uint8_t kind;
    int32_t codeIndex;
    int32_t boundInstanceId;
    uint32_t nameLength;
    char* name; /* NUL-terminated in memory; wire bytes never contain NUL. */
} VssnapWireMethod;

typedef struct {
    int32_t key;
    VssnapWireRValue value;
} VssnapWireSelfVar;

/* Full semantic Instance payload. Derived/runtime-only fields deliberately do
 * not exist here: refCount, structRegistryIndex, collisionCells,
 * lastCollisionQueryId, spatialGridDirty, and physicsBody. */
typedef struct {
    uint32_t instanceId;
    int32_t objectIndex;
    int32_t roomIndex;
    uint8_t pinned;
    int32_t constructorCodeIndex;
    VssnapGraphRef staticParent;
    float x, y;
    float xprevious, yprevious;
    float xstart, ystart;
    uint8_t persistent, solid, active, destroyed, visible;
    uint8_t createEventFired, outsideRoom, mouseOver;
    uint16_t activeAlarmMask;
    uint8_t cleanupEventFired;
    int32_t maskIndex;
    int32_t spriteIndex;
    float imageSpeed;
    float imageIndex;
    float imageXscale, imageYscale, imageAlpha;
    double imageAngle;
    uint32_t imageBlend;
    int32_t depth;
    int32_t layer;
    float speed, direction;
    float hspeed, vspeed;
    float friction;
    float gravity, gravityDirection;
    float physicsContact[5];
    int32_t pathIndex;
    float pathPosition;
    float pathPositionPrevious;
    float pathSpeed;
    float pathScale;
    float pathOrientation;
    int32_t pathEndAction;
    float pathXStart;
    float pathYStart;
    int32_t alarm[12];
    int32_t timelineIndex;
    float timelinePosition;
    float timelineSpeed;
    uint8_t timelineLoop;
    uint8_t timelineRunning;
    uint32_t selfVarCount;
    VssnapWireSelfVar* selfVars;
} VssnapWireInstance;

typedef struct {
    uint32_t length;
    uint8_t* bytes;
} VssnapWireString;

typedef struct {
    uint32_t stringCount;
    uint32_t arrayCount;
    uint32_t methodCount;
    uint32_t structCount;
    uint32_t instanceCount;
    VssnapWireString* strings;
    VssnapWireArray* arrays;
    VssnapWireMethod* methods;
    VssnapWireInstance* structs;
    VssnapWireInstance* instances;
} VssnapGrph;


/* ===[ INST logical wire schema (schema version 1) ]===
 * INST is the runner inventory: pure graph references for live instances,
 * struct registry entries, static structs, and the global scope, plus the
 * VM/runner-global scalar inventory. It deliberately contains no FILE/ROOM/
 * TIME-owned state. Decode fences mirror GRPH's fail-closed posture; strings
 * are valid UTF-8 and never carry embedded NULs on the wire.
 */
#define VSSNAP_INST_WIRE_VERSION 1u
#define VSSNAP_INST_MAX_TABLE_OBJECTS (UINT32_C(1024) * UINT32_C(1024))
#define VSSNAP_INST_MAX_DECODE_MEMORY_BYTES (UINT64_C(16) * UINT64_C(1024) * UINT64_C(1024))
#define VSSNAP_INST_DECODE_OBJECT_COST_BYTES UINT64_C(96)
#define VSSNAP_INST_SURFACE_STACK_LEN 16u

typedef struct {
    int32_t codeIndex;
    uint8_t staticInitialized;
    VssnapGraphRef staticStruct; /* NULL or STRUCT. */
} VssnapInstStaticEntry;

typedef struct {
    int32_t varId;
    uint32_t nameLength;
    char* name; /* NUL-terminated in memory; wire bytes never contain NUL. */
} VssnapInstDynamicVar;

typedef struct {
    uint32_t keyLength;
    char* key; /* NUL-terminated in memory; wire bytes never contain NUL. */
    uint32_t value;
} VssnapInstDisabledObject;

typedef struct {
    uint32_t instanceCount;
    uint32_t structInstanceCount;
    uint32_t staticEntryCount;
    uint32_t dynamicVarCount;
    uint32_t disabledObjectCount;

    VssnapGraphRef* instances;       /* exact runner->instances order; all INSTANCE refs. */
    VssnapGraphRef* structInstances; /* exact runner->structInstances order; all STRUCT refs. */
    VssnapGraphRef globalScopeInstance; /* STRUCT ref, never NULL. */
    VssnapInstStaticEntry* staticEntries; /* canonical codeIndex == array index. */
    int32_t baseDynamicVarID;
    int32_t nextDynamicVarID;
    VssnapInstDynamicVar* dynamicVars; /* filtered varId >= base, ascending varId. */
    VssnapInstDisabledObject* disabledObjects; /* lexicographic key order. */

    uint8_t currentArrayOwnerKind; /* VssnapWireArrayOwnerKind; 9-byte kind+u64 wire token. */
    uint64_t currentArrayOwnerToken;
    uint8_t actionRelativeFlag;

    uint8_t paused;
    uint8_t appSurfaceEnabled;
    uint8_t appSurfaceAutoDraw;
    uint8_t usingAppSurface;
    int32_t applicationWidth;
    int32_t applicationHeight;
    int32_t oldApplicationWidth;
    int32_t oldApplicationHeight;
    double score;
    double lives;
    double health;
    double mpPotMaxrot;
    double mpPotStep;
    double mpPotAhead;
    uint8_t mpPotOnSpot;
    uint8_t dateTimeLocal;
    double mathEpsilon;
    uint8_t collisionCompatibilityMode;
    int32_t guiWidth;
    int32_t guiHeight;
    int32_t currentCursor;
    int32_t cursorSprite;
    int32_t cursorSpriteSubimage;
    uint8_t windowTitlePresent;
    uint32_t windowTitleLength;
    char* windowTitle; /* NUL-terminated in memory when present. */
    uint8_t drawEnabled;
    uint8_t forceDrawDepth;
    int32_t forcedDepth;
    uint8_t applyOffsetForPrimitives;
    int32_t surfaceStack[VSSNAP_INST_SURFACE_STACK_LEN];
    int32_t asyncLoadMapId;
    int32_t eventDataMapId;
    int32_t asyncBufferNextRequestId;
    int32_t xboxAsyncIdCounter;
    int32_t nextCallLaterId;
    int32_t osType;
    uint8_t debugMode;
    float freeCamPanX;
    float freeCamPanY;
    float freeCamZoom;
    int32_t applicationSurfaceId;
    uint8_t audioOutputSuppressed;       /* invariant 0 in this phase. */
    uint32_t observedRandomizeSeedCount; /* invariant 0 in this phase. */
    uint8_t gameStartFired;
    int32_t frameCount;
    uint32_t nextInstanceId;
    int32_t pendingRoom; /* invariant -1 at the quiescent capture boundary. */
} VssnapInst;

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
bool vssnap_wire_read_u16(VssnapWireReader* reader, uint16_t* out);
bool vssnap_wire_read_u32(VssnapWireReader* reader, uint32_t* out);
bool vssnap_wire_read_u64(VssnapWireReader* reader, uint64_t* out);
bool vssnap_wire_read_f32(VssnapWireReader* reader, float* out);
bool vssnap_wire_read_f64(VssnapWireReader* reader, double* out);
size_t vssnap_wire_remaining(const VssnapWireReader* reader);

void vssnap_wire_writer_init(VssnapWireWriter* writer);
void vssnap_wire_writer_free(VssnapWireWriter* writer);
bool vssnap_wire_write_bytes(VssnapWireWriter* writer, const void* bytes, size_t len);
bool vssnap_wire_write_u8(VssnapWireWriter* writer, uint8_t value);
bool vssnap_wire_write_u16(VssnapWireWriter* writer, uint16_t value);
bool vssnap_wire_write_u32(VssnapWireWriter* writer, uint32_t value);
bool vssnap_wire_write_u64(VssnapWireWriter* writer, uint64_t value);
bool vssnap_wire_write_f32(VssnapWireWriter* writer, float value);
bool vssnap_wire_write_f64(VssnapWireWriter* writer, double value);
#include "snapshot/vssnap_chunks_wire.h"

void vssnap_meta_encode_wire(const VssnapMeta* meta, uint8_t out[VSSNAP_META_WIRE_SIZE]);
bool vssnap_meta_decode_wire(const uint8_t* bytes, size_t len, VssnapMeta* out);
bool vssnap_meta_decode_wire_ex(const uint8_t* bytes, size_t len, VssnapMeta* out, const char** outReason);

/* Generic GRPH primitive codecs. These serialize references and metadata but
 * intentionally do not know table bounds; the GRPH codec validates ids against
 * the table counts. */
bool vssnap_wire_write_graph_ref(VssnapWireWriter* writer, VssnapGraphRef ref);
bool vssnap_wire_read_graph_ref(VssnapWireReader* reader, VssnapGraphRef* out);
bool vssnap_wire_write_rvalue(VssnapWireWriter* writer, const VssnapWireRValue* value);
bool vssnap_wire_read_rvalue(VssnapWireReader* reader, VssnapWireRValue* out);

/* GRPH whole-chunk codec. Decode allocates a logical POD graph owned by the
 * caller; release it with vssnap_grph_free. The decoder is strict: trailing
 * bytes, dangling ids, invalid enum/flag combinations, embedded NULs,
 * out-of-order selfVars, bool payloads outside {0,1}, malformed alarm masks,
 * legacy non-null owner tokens, table bombs, and inconsistent shapes fail.
 */
bool vssnap_grph_encode_wire(const VssnapGrph* grph, VssnapWireWriter* writer);
bool vssnap_grph_decode_wire(const uint8_t* bytes, size_t len, VssnapGrph** outGrph);
bool vssnap_grph_decode_wire_ex(const uint8_t* bytes, size_t len, VssnapGrph** outGrph, const char** outReason);
void vssnap_grph_free(VssnapGrph* grph);


/* INST whole-chunk codec. Decode allocates a logical POD inventory owned by
 * the caller; release it with vssnap_inst_free. The codec is strict: trailing
 * bytes, non-canonical ordering, duplicate/out-of-range dynamic variable ids,
 * duplicate/out-of-order disabled-object keys, invalid graph-ref kinds,
 * embedded NUL/invalid UTF-8 strings, bool payloads outside {0,1}, non-finite
 * mathEpsilon, nonzero fixed invariants, and malformed owner tokens fail.
 */
/* Returns nullptr when the logical INST shape is valid; otherwise a static,
 * field-named validation reason suitable for capture diagnostics. */
const char* vssnap_inst_validate_wire_shape(const VssnapInst* inst);
bool vssnap_inst_encode_wire(const VssnapInst* inst, VssnapWireWriter* writer);
bool vssnap_inst_decode_wire(const uint8_t* bytes, size_t len, VssnapInst** outInst);
bool vssnap_inst_decode_wire_ex(const uint8_t* bytes, size_t len, VssnapInst** outInst, const char** outReason);
void vssnap_inst_free(VssnapInst* inst);

/* Registered initial fourcc namespace from spec section 3.2. */
bool vssnap_fourcc_is_registered(const char fourcc[4]);

#ifdef __cplusplus
}
#endif

#endif /* BUTTERSCOTCH_SNAPSHOT_VSSNAP_WIRE_H */
