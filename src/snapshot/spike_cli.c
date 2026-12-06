// P1b Phase 0 CLI spike machinery, quarantined from production gameplay.
//
// This translation unit is compiled only when CMake enables ENABLE_P1B_SPIKES
// on a supported Apple cli configure.  The scanner below intentionally
// remains a spike-local VSPGRPH1 reader: spike_graph_decode rightfully rejects
// legacy non-null owner tokens that this inventory must classify.  The
// production Phase-1 parser is a separate shared layer-1 implementation.

#include "snapshot/spike_cli.h"

#include "platformdefs.h"
#include "runner.h"
#include "vm.h"
#include "vm_builtins.h"
#include "snapshot/spike_graph.h"
#include "gml_array.h"
#include "gml_method.h"
#include "int_rvalue_hashmap.h"

#include "stdio_compat.h"
#include "string_compat.h"
#include "utils.h"
#include "stb_ds.h"

#include <math.h>
#include <stdlib.h>

// ===[ P1b Phase 0 spike: builtin reverse-identity + owner-token inventory ]===
//
// The inventory is deliberately produced inside a real VM so the builtin census
// observes the exact registered runtime table, including compile-time optional
// builtins. Owner tokens are read from the serialized VSPGRPH1 bytes rather
// than through spike_graph_decode: decode rightfully rejects legacy non-null
// owners, while this inventory must be able to classify that shape as a named
// Phase-1 hard-fail case instead of silently dropping it.

#define SPIKE_INVENTORY_REF_NULL 0
#define SPIKE_INVENTORY_REF_REF 1
#define SPIKE_INVENTORY_REF_DEF 2
#define SPIKE_INVENTORY_METHOD_SCRIPT 0
#define SPIKE_INVENTORY_METHOD_BUILTIN 1
#define SPIKE_INVENTORY_METHOD_UNRESOLVED 2
#define SPIKE_INVENTORY_MAX_DEPTH 256

typedef enum {
    SPIKE_INVENTORY_ID_NONE = 0,
    SPIKE_INVENTORY_ID_STRING,
    SPIKE_INVENTORY_ID_ARRAY,
    SPIKE_INVENTORY_ID_METHOD,
    SPIKE_INVENTORY_ID_STRUCT
} SpikeInventoryIdKind;

typedef enum {
    SPIKE_OWNER_CLASS_NULL = 0,
    SPIKE_OWNER_CLASS_U64_TOKEN,
    SPIKE_OWNER_CLASS_POINTER_SHAPED_LEGACY,
    SPIKE_OWNER_CLASS_OTHER_INVALID
} SpikeOwnerClassification;

typedef struct {
    uint32_t graphId;
    uint8_t arrayType;
    uint8_t ownerKind;
    uint64_t ownerToken;
    SpikeOwnerClassification classification;
} SpikeOwnerArrayEntry;

typedef struct {
    uint64_t token;
    uint32_t* arrayIds;
} SpikeOwnerTokenUse;

typedef struct {
    uint32_t valuesTotal;
    uint32_t arraysTotal;
    uint32_t modernArraysTotal;
    uint32_t legacyArraysTotal;
    uint32_t methodsTotal;
    uint32_t builtinMethodsTotal;
    uint32_t structsTotal;
    uint32_t stringsTotal;
    uint32_t nullOwnerCount;
    uint32_t u64TokenOwnerCount;
    uint32_t pointerShapedLegacyOwnerCount;
    uint32_t otherOwnerCount;
    uint32_t hardFailOwnerCount;
    uint32_t graphNextId;
    uint8_t graphVersion;
    uint8_t graphRealSize;
    uint8_t graphEndian;
    const char* parseError;
    size_t parseErrorPosition;
    SpikeOwnerArrayEntry* arrayEntries;
    SpikeOwnerTokenUse* tokenUses;
} SpikeOwnerCensus;

typedef struct {
    const uint8_t* data;
    size_t length;
    size_t position;
    bool failed;
    const char* error;
    size_t errorPosition;
    size_t realSize;
    uint32_t nextId;
    uint8_t* idKinds;
    SpikeOwnerCensus* census;
} SpikeInventoryScanContext;

static void spikeInvFail(SpikeInventoryScanContext* ctx, const char* error) {
    if (ctx->failed) return;
    ctx->failed = true;
    ctx->error = error;
    ctx->errorPosition = ctx->position;
}

static bool spikeInvReadBytes(SpikeInventoryScanContext* ctx, void* destination, size_t length) {
    if (ctx->failed) return false;
    if (ctx->position > ctx->length || length > ctx->length - ctx->position) {
        spikeInvFail(ctx, "unexpected end of graph input");
        return false;
    }
    memcpy(destination, ctx->data + ctx->position, length);
    ctx->position += length;
    return true;
}

static bool spikeInvSkipBytes(SpikeInventoryScanContext* ctx, size_t length) {
    if (ctx->failed) return false;
    if (ctx->position > ctx->length || length > ctx->length - ctx->position) {
        spikeInvFail(ctx, "unexpected end of graph input");
        return false;
    }
    ctx->position += length;
    return true;
}

static uint8_t spikeInvReadU8(SpikeInventoryScanContext* ctx) {
    uint8_t value = 0;
    spikeInvReadBytes(ctx, &value, sizeof(value));
    return value;
}

static uint32_t spikeInvReadU32(SpikeInventoryScanContext* ctx) {
    uint8_t bytes[4] = {0};
    spikeInvReadBytes(ctx, bytes, sizeof(bytes));
    return (uint32_t) bytes[0] |
        ((uint32_t) bytes[1] << 8) |
        ((uint32_t) bytes[2] << 16) |
        ((uint32_t) bytes[3] << 24);
}

static uint64_t spikeInvReadU64(SpikeInventoryScanContext* ctx) {
    uint8_t bytes[8] = {0};
    spikeInvReadBytes(ctx, bytes, sizeof(bytes));
    uint64_t value = 0;
    repeat(8, i) {
        value |= ((uint64_t) bytes[i]) << (i * 8);
    }
    return value;
}

static bool spikeInvPlausibleCount(SpikeInventoryScanContext* ctx, uint32_t count, size_t minimumBytesEach) {
    if (ctx->failed) return false;
    if (count == 0 || minimumBytesEach == 0) return true;
    size_t remaining = ctx->position <= ctx->length ? ctx->length - ctx->position : 0;
    if (count > remaining / minimumBytesEach) {
        spikeInvFail(ctx, "implausible serialized count");
        return false;
    }
    return true;
}

static bool spikeInvExpectDefinition(SpikeInventoryScanContext* ctx, uint32_t id, SpikeInventoryIdKind kind) {
    if (ctx->failed) return false;
    if (id != ctx->nextId || (ptrdiff_t) id != arrlen(ctx->idKinds)) {
        spikeInvFail(ctx, "non-sequential graph definition id");
        return false;
    }
    arrput(ctx->idKinds, (uint8_t) kind);
    ctx->nextId++;
    return true;
}

static bool spikeInvCheckRef(SpikeInventoryScanContext* ctx, uint32_t id, SpikeInventoryIdKind kind) {
    if (ctx->failed) return false;
    if (id == 0 || id >= ctx->nextId || (ptrdiff_t) id >= arrlen(ctx->idKinds) || ctx->idKinds[id] != (uint8_t) kind) {
        spikeInvFail(ctx, "invalid typed graph reference");
        return false;
    }
    return true;
}

static void spikeInvCensusNoteToken(SpikeOwnerCensus* census, uint64_t token, uint32_t graphId) {
    repeat(arrlen(census->tokenUses), index) {
        if (census->tokenUses[index].token == token) {
            arrput(census->tokenUses[index].arrayIds, graphId);
            return;
        }
    }
    SpikeOwnerTokenUse use = {0};
    use.token = token;
    arrput(use.arrayIds, graphId);
    arrput(census->tokenUses, use);
}

static void spikeInvCensusNoteArray(SpikeOwnerCensus* census, uint32_t graphId, uint8_t arrayType, uint8_t ownerKind, uint64_t ownerToken) {
    SpikeOwnerClassification classification = SPIKE_OWNER_CLASS_OTHER_INVALID;
    if (ownerKind == 0) {
        classification = SPIKE_OWNER_CLASS_NULL;
    } else if (ownerKind == 1 && arrayType == (uint8_t) GML_MODERN_ARRAY) {
        classification = SPIKE_OWNER_CLASS_U64_TOKEN;
    } else if (ownerKind == 1 && arrayType == (uint8_t) GML_LEGACY_ARRAY) {
        classification = SPIKE_OWNER_CLASS_POINTER_SHAPED_LEGACY;
    }

    SpikeOwnerArrayEntry entry = {0};
    entry.graphId = graphId;
    entry.arrayType = arrayType;
    entry.ownerKind = ownerKind;
    entry.ownerToken = ownerToken;
    entry.classification = classification;
    arrput(census->arrayEntries, entry);

    census->arraysTotal++;
    if (arrayType == (uint8_t) GML_MODERN_ARRAY) census->modernArraysTotal++;
    if (arrayType == (uint8_t) GML_LEGACY_ARRAY) census->legacyArraysTotal++;
    switch (classification) {
        case SPIKE_OWNER_CLASS_NULL:
            census->nullOwnerCount++;
            break;
        case SPIKE_OWNER_CLASS_U64_TOKEN:
            census->u64TokenOwnerCount++;
            spikeInvCensusNoteToken(census, ownerToken, graphId);
            break;
        case SPIKE_OWNER_CLASS_POINTER_SHAPED_LEGACY:
            census->pointerShapedLegacyOwnerCount++;
            census->hardFailOwnerCount++;
            break;
        case SPIKE_OWNER_CLASS_OTHER_INVALID:
            census->otherOwnerCount++;
            census->hardFailOwnerCount++;
            break;
    }
}

static void spikeInvScanValue(SpikeInventoryScanContext* ctx, uint32_t depth);
static void spikeInvScanStructRef(SpikeInventoryScanContext* ctx, uint32_t depth);

static void spikeInvScanStringPayload(SpikeInventoryScanContext* ctx) {
    uint8_t kind = spikeInvReadU8(ctx);
    if (ctx->failed || kind == SPIKE_INVENTORY_REF_NULL) return;
    if (kind != SPIKE_INVENTORY_REF_REF && kind != SPIKE_INVENTORY_REF_DEF) {
        spikeInvFail(ctx, "invalid string reference kind");
        return;
    }
    uint32_t id = spikeInvReadU32(ctx);
    if (ctx->failed) return;
    if (kind == SPIKE_INVENTORY_REF_REF) {
        spikeInvCheckRef(ctx, id, SPIKE_INVENTORY_ID_STRING);
        return;
    }
    if (!spikeInvExpectDefinition(ctx, id, SPIKE_INVENTORY_ID_STRING)) return;
    uint32_t length = spikeInvReadU32(ctx);
    if (ctx->failed) return;
    if ((size_t) length > ctx->length - ctx->position) {
        spikeInvFail(ctx, "string payload overruns graph input");
        return;
    }
    spikeInvSkipBytes(ctx, length);
    if (!ctx->failed) ctx->census->stringsTotal++;
}

static void spikeInvScanArrayDefinition(SpikeInventoryScanContext* ctx, uint32_t graphId, uint32_t depth) {
    if (depth > SPIKE_INVENTORY_MAX_DEPTH) {
        spikeInvFail(ctx, "graph recursion depth limit exceeded");
        return;
    }
    uint8_t arrayType = spikeInvReadU8(ctx);
    uint8_t ownerKind = spikeInvReadU8(ctx);
    if (ctx->failed) return;
    if (arrayType != (uint8_t) GML_LEGACY_ARRAY && arrayType != (uint8_t) GML_MODERN_ARRAY) {
        spikeInvFail(ctx, "invalid array type");
        return;
    }
    uint64_t ownerToken = 0;
    if (ownerKind == 1) ownerToken = spikeInvReadU64(ctx);
    if (ctx->failed) return;
    spikeInvCensusNoteArray(ctx->census, graphId, arrayType, ownerKind, ownerToken);

    if (arrayType == (uint8_t) GML_LEGACY_ARRAY) {
        uint32_t rowCount = spikeInvReadU32(ctx);
        if (!spikeInvPlausibleCount(ctx, rowCount, sizeof(uint32_t))) return;
        uint32_t* rowLengths = nullptr;
        for (uint32_t rowIndex = 0; rowIndex < rowCount && !ctx->failed; rowIndex++) {
            arrput(rowLengths, spikeInvReadU32(ctx));
        }
        for (uint32_t rowIndex = 0; rowIndex < rowCount && !ctx->failed; rowIndex++) {
            uint32_t rowLength = rowLengths[rowIndex];
            if (!spikeInvPlausibleCount(ctx, rowLength, sizeof(uint32_t))) break;
            for (uint32_t columnIndex = 0; columnIndex < rowLength && !ctx->failed; columnIndex++) {
                spikeInvScanValue(ctx, depth + 1);
            }
        }
        arrfree(rowLengths);
    } else {
        uint32_t length = spikeInvReadU32(ctx);
        if (!spikeInvPlausibleCount(ctx, length, sizeof(uint32_t))) return;
        for (uint32_t index = 0; index < length && !ctx->failed; index++) {
            spikeInvScanValue(ctx, depth + 1);
        }
    }
}

static void spikeInvScanArrayRef(SpikeInventoryScanContext* ctx, uint32_t depth) {
    uint8_t kind = spikeInvReadU8(ctx);
    if (ctx->failed || kind == SPIKE_INVENTORY_REF_NULL) return;
    if (kind != SPIKE_INVENTORY_REF_REF && kind != SPIKE_INVENTORY_REF_DEF) {
        spikeInvFail(ctx, "invalid array reference kind");
        return;
    }
    uint32_t id = spikeInvReadU32(ctx);
    if (ctx->failed) return;
    if (kind == SPIKE_INVENTORY_REF_REF) {
        spikeInvCheckRef(ctx, id, SPIKE_INVENTORY_ID_ARRAY);
        return;
    }
    if (!spikeInvExpectDefinition(ctx, id, SPIKE_INVENTORY_ID_ARRAY)) return;
    spikeInvScanArrayDefinition(ctx, id, depth);
}

static void spikeInvScanMethodRef(SpikeInventoryScanContext* ctx) {
    uint8_t kind = spikeInvReadU8(ctx);
    if (ctx->failed || kind == SPIKE_INVENTORY_REF_NULL) return;
    if (kind != SPIKE_INVENTORY_REF_REF && kind != SPIKE_INVENTORY_REF_DEF) {
        spikeInvFail(ctx, "invalid method reference kind");
        return;
    }
    uint32_t id = spikeInvReadU32(ctx);
    if (ctx->failed) return;
    if (kind == SPIKE_INVENTORY_REF_REF) {
        spikeInvCheckRef(ctx, id, SPIKE_INVENTORY_ID_METHOD);
        return;
    }
    if (!spikeInvExpectDefinition(ctx, id, SPIKE_INVENTORY_ID_METHOD)) return;

    uint8_t methodKind = spikeInvReadU8(ctx);
    spikeInvSkipBytes(ctx, 8); // codeIndex + boundInstanceId
    if (ctx->failed) return;
    if (methodKind != SPIKE_INVENTORY_METHOD_SCRIPT &&
        methodKind != SPIKE_INVENTORY_METHOD_BUILTIN &&
        methodKind != SPIKE_INVENTORY_METHOD_UNRESOLVED) {
        spikeInvFail(ctx, "invalid method kind");
        return;
    }
    if (methodKind == SPIKE_INVENTORY_METHOD_UNRESOLVED) {
        spikeInvScanStringPayload(ctx);
    }
    if (!ctx->failed) {
        ctx->census->methodsTotal++;
        if (methodKind == SPIKE_INVENTORY_METHOD_BUILTIN) ctx->census->builtinMethodsTotal++;
    }
}

static void spikeInvScanStructDefinition(SpikeInventoryScanContext* ctx, uint32_t depth) {
    if (depth > SPIKE_INVENTORY_MAX_DEPTH) {
        spikeInvFail(ctx, "graph recursion depth limit exceeded");
        return;
    }

    // instanceId, objectIndex, roomIndex, pinned, constructorCodeIndex.
    spikeInvSkipBytes(ctx, 4 + 4 + 4 + 1 + 4);
    spikeInvScanStructRef(ctx, depth + 1); // staticParent
    if (ctx->failed) return;

    spikeInvSkipBytes(ctx, 6 * 4); // x/y/previous/start float32 block
    spikeInvSkipBytes(ctx, 10); // ten packed bool u8 fields
    spikeInvSkipBytes(ctx, 2 + 4 + 4); // activeAlarmMask, maskIndex, lastCollisionQueryId
    spikeInvSkipBytes(ctx, 4); // spriteIndex
    spikeInvSkipBytes(ctx, 5 * 4); // image speed/index/scales/alpha float32 block
    spikeInvSkipBytes(ctx, ctx->realSize); // imageAngle uses the encoded GMLReal width
    spikeInvSkipBytes(ctx, 3 * 4); // imageBlend, depth, layer
    spikeInvSkipBytes(ctx, 7 * 4); // speed/direction/hspeed/vspeed/friction/gravity/gravityDirection
    spikeInvSkipBytes(ctx, 5 * 4); // physicsContact[5]
    spikeInvSkipBytes(ctx, 4); // pathIndex
    spikeInvSkipBytes(ctx, 5 * 4); // path position/previous/speed/scale/orientation
    spikeInvSkipBytes(ctx, 4); // pathEndAction
    spikeInvSkipBytes(ctx, 2 * 4); // pathXStart/pathYStart
    spikeInvSkipBytes(ctx, GML_ALARM_COUNT * 4); // alarm[]
    spikeInvSkipBytes(ctx, 4 + 2 * 4 + 2); // timeline index/position/speed/loop/running
    if (ctx->failed) return;

    uint32_t count = spikeInvReadU32(ctx);
    if (!spikeInvPlausibleCount(ctx, count, sizeof(uint32_t) * 2)) return;
    for (uint32_t index = 0; index < count && !ctx->failed; index++) {
        spikeInvReadU32(ctx); // sorted self-var key
        spikeInvScanValue(ctx, depth + 1);
    }
    if (!ctx->failed) ctx->census->structsTotal++;
}

static void spikeInvScanStructRef(SpikeInventoryScanContext* ctx, uint32_t depth) {
    uint8_t kind = spikeInvReadU8(ctx);
    if (ctx->failed || kind == SPIKE_INVENTORY_REF_NULL) return;
    if (kind != SPIKE_INVENTORY_REF_REF && kind != SPIKE_INVENTORY_REF_DEF) {
        spikeInvFail(ctx, "invalid struct reference kind");
        return;
    }
    uint32_t id = spikeInvReadU32(ctx);
    if (ctx->failed) return;
    if (kind == SPIKE_INVENTORY_REF_REF) {
        spikeInvCheckRef(ctx, id, SPIKE_INVENTORY_ID_STRUCT);
        return;
    }
    if (!spikeInvExpectDefinition(ctx, id, SPIKE_INVENTORY_ID_STRUCT)) return;
    spikeInvScanStructDefinition(ctx, depth);
}

static bool spikeInvValidGmlStackType(uint8_t type) {
    return type == GML_TYPE_DOUBLE || type == GML_TYPE_FLOAT || type == GML_TYPE_INT32 ||
        type == GML_TYPE_INT64 || type == GML_TYPE_BOOL || type == GML_TYPE_VARIABLE ||
        type == GML_TYPE_STRING || type == GML_TYPE_INT16;
}

static bool spikeInvTypeCanOwnReference(uint8_t type) {
    return type == RVALUE_STRING || type == RVALUE_ARRAY || type == RVALUE_METHOD || type == RVALUE_STRUCT;
}

static bool spikeInvValidValueMetadata(uint8_t type, uint8_t ownsReference, uint8_t gmlStackType, uint8_t assetRefType) {
    if (type > RVALUE_ASSETREF || ownsReference > 1 || !spikeInvValidGmlStackType(gmlStackType) ||
        assetRefType > ASSET_TYPE_PARTICLESYSTEMINSTANCE) {
        return false;
    }
    if (type == RVALUE_INT32) {
        if (assetRefType != 0 && assetRefType != ASSET_TYPE_INSTANCE) return false;
    } else if (type != RVALUE_ASSETREF && assetRefType != 0) {
        return false;
    }
    if (ownsReference != 0 && !spikeInvTypeCanOwnReference(type)) return false;
    return true;
}

static void spikeInvScanValue(SpikeInventoryScanContext* ctx, uint32_t depth) {
    if (ctx->failed) return;
    if (depth > SPIKE_INVENTORY_MAX_DEPTH) {
        spikeInvFail(ctx, "graph recursion depth limit exceeded");
        return;
    }
    uint8_t type = spikeInvReadU8(ctx);
    uint8_t ownsReference = spikeInvReadU8(ctx);
    uint8_t gmlStackType = spikeInvReadU8(ctx);
    uint8_t assetRefType = spikeInvReadU8(ctx);
    if (ctx->failed) return;
    if (!spikeInvValidValueMetadata(type, ownsReference, gmlStackType, assetRefType)) {
        spikeInvFail(ctx, "invalid serialized value metadata");
        return;
    }
    ctx->census->valuesTotal++;

    switch (type) {
        case RVALUE_UNDEFINED:
            break;
        case RVALUE_STRING:
            spikeInvScanStringPayload(ctx);
            break;
        case RVALUE_INT32:
        case RVALUE_BOOL:
        case RVALUE_ASSETREF:
            spikeInvSkipBytes(ctx, 4);
            break;
        case RVALUE_INT64:
            spikeInvSkipBytes(ctx, 8);
            break;
        case RVALUE_REAL:
            spikeInvSkipBytes(ctx, ctx->realSize);
            break;
        case RVALUE_ARRAY:
            spikeInvScanArrayRef(ctx, depth);
            break;
        case RVALUE_METHOD:
            spikeInvScanMethodRef(ctx);
            break;
        case RVALUE_STRUCT:
            spikeInvScanStructRef(ctx, depth);
            break;
        default:
            spikeInvFail(ctx, "invalid serialized value type");
            break;
    }
}

static bool spikeInvScanGraphBytes(const uint8_t* bytes, size_t length, SpikeOwnerCensus* census) {
    SpikeInventoryScanContext ctx = {0};
    ctx.data = bytes;
    ctx.length = length;
    ctx.nextId = 1;
    ctx.census = census;
    arrput(ctx.idKinds, (uint8_t) SPIKE_INVENTORY_ID_NONE);

    static const uint8_t expectedMagic[8] = { 'V', 'S', 'P', 'G', 'R', 'P', 'H', '1' };
    uint8_t magic[8] = {0};
    spikeInvReadBytes(&ctx, magic, sizeof(magic));
    if (!ctx.failed && memcmp(magic, expectedMagic, sizeof(magic)) != 0) {
        spikeInvFail(&ctx, "bad graph magic");
    }
    uint8_t version = spikeInvReadU8(&ctx);
    uint8_t realSize = spikeInvReadU8(&ctx);
    uint8_t endian = spikeInvReadU8(&ctx);
    uint8_t reserved = spikeInvReadU8(&ctx);
    uint32_t flags = spikeInvReadU32(&ctx);
    if (!ctx.failed) {
        if (version != 1) spikeInvFail(&ctx, "unsupported graph version");
        if (realSize != (uint8_t) sizeof(GMLReal)) spikeInvFail(&ctx, "graph GMLReal width mismatch");
        if (endian != 1) spikeInvFail(&ctx, "unsupported graph endianness");
        if (reserved != 0 || flags != 0) spikeInvFail(&ctx, "nonzero graph reserved header bits");
    }
    ctx.realSize = realSize;

    if (!ctx.failed) spikeInvScanValue(&ctx, 0);
    if (!ctx.failed && ctx.position != ctx.length) {
        spikeInvFail(&ctx, "trailing bytes after root graph value");
    }

    census->graphNextId = ctx.nextId;
    census->graphVersion = version;
    census->graphRealSize = realSize;
    census->graphEndian = endian;
    if (ctx.failed) {
        census->parseError = ctx.error != nullptr ? ctx.error : "unknown graph parse error";
        census->parseErrorPosition = ctx.errorPosition;
    }
    arrfree(ctx.idKinds);
    return !ctx.failed;
}

static uint8_t* spikeInvReadEntireFile(const char* path, size_t* outLength) {
    FILE* file = fopen(path, "rb");
    if (file == nullptr) return nullptr;
    if (fseek(file, 0, SEEK_END) != 0) {
        fclose(file);
        return nullptr;
    }
    long end = ftell(file);
    if (end < 0 || fseek(file, 0, SEEK_SET) != 0) {
        fclose(file);
        return nullptr;
    }
    size_t length = (size_t) end;
    uint8_t* bytes = (uint8_t*) safeMalloc(length == 0 ? 1 : length);
    size_t bytesRead = fread(bytes, 1, length, file);
    bool closeOk = fclose(file) == 0;
    bool ok = bytesRead == length && closeOk;
    if (!ok) {
        free(bytes);
        return nullptr;
    }
    *outLength = length;
    return bytes;
}

typedef struct {
    const char* name;
    BuiltinFunc func;
    int32_t aliasGroupIndex;
} SpikeBuiltinInventoryEntry;

typedef struct {
    BuiltinFunc func;
    const char** names;
} SpikeBuiltinAliasGroup;

static int spikeInvCompareBuiltinEntries(const void* lhs, const void* rhs) {
    const SpikeBuiltinInventoryEntry* a = (const SpikeBuiltinInventoryEntry*) lhs;
    const SpikeBuiltinInventoryEntry* b = (const SpikeBuiltinInventoryEntry*) rhs;
    return strcmp(a->name, b->name);
}

static int spikeInvCompareTokenUses(const void* lhs, const void* rhs) {
    const SpikeOwnerTokenUse* a = (const SpikeOwnerTokenUse*) lhs;
    const SpikeOwnerTokenUse* b = (const SpikeOwnerTokenUse*) rhs;
    if (a->token < b->token) return -1;
    if (a->token > b->token) return 1;
    return 0;
}

static void spikeInvWriteJsonString(FILE* file, const char* string) {
    fputc('"', file);
    for (const unsigned char* p = (const unsigned char*) string; *p != '\0'; p++) {
        switch (*p) {
            case '"': fputs("\\\"", file); break;
            case '\\': fputs("\\\\", file); break;
            case '\b': fputs("\\b", file); break;
            case '\f': fputs("\\f", file); break;
            case '\n': fputs("\\n", file); break;
            case '\r': fputs("\\r", file); break;
            case '\t': fputs("\\t", file); break;
            default:
                if (*p < 0x20) fprintf(file, "\\u%04x", *p);
                else fputc(*p, file);
                break;
        }
    }
    fputc('"', file);
}

static void spikeInvWriteJsonNullableString(FILE* file, const char* string) {
    if (string == nullptr) fputs("null", file);
    else spikeInvWriteJsonString(file, string);
}

static const char* spikeInvOwnerClassificationName(SpikeOwnerClassification classification) {
    switch (classification) {
        case SPIKE_OWNER_CLASS_NULL: return "null";
        case SPIKE_OWNER_CLASS_U64_TOKEN: return "u64-token";
        case SPIKE_OWNER_CLASS_POINTER_SHAPED_LEGACY: return "pointer-shaped-legacy";
        case SPIKE_OWNER_CLASS_OTHER_INVALID: return "other-invalid-owner-kind";
    }
    return "other-invalid-owner-kind";
}

static const char* spikeInvArrayTypeName(uint8_t arrayType) {
    if (arrayType == (uint8_t) GML_LEGACY_ARRAY) return "legacy";
    if (arrayType == (uint8_t) GML_MODERN_ARRAY) return "modern";
    return "unknown";
}

static const char* spikeInvOwnerHardFailReason(const SpikeOwnerArrayEntry* entry) {
    if (entry->classification == SPIKE_OWNER_CLASS_POINTER_SHAPED_LEGACY) {
        return "BC16 legacy array carries a non-null owner slot pointer; that pointer is runtime topology, not portable owner identity";
    }
    if (entry->classification == SPIKE_OWNER_CLASS_OTHER_INVALID) {
        return "owner kind is outside the VSPGRPH1 null/u64 encoding and has no portable Phase-1 interpretation";
    }
    return nullptr;
}

static void spikeInvWriteU64TokenJson(FILE* file, uint64_t token) {
    fprintf(file, "\"0x%016llx\"", (unsigned long long) token);
}

static bool spikeInvWriteInventoryJson(
    const char* outputPath,
    const char* inputPath,
    size_t inputBytes,
    VMContext* vm,
    SpikeOwnerCensus* census
) {
    SpikeBuiltinInventoryEntry* entries = nullptr;
    SpikeBuiltinAliasGroup* groups = nullptr;

    repeat(shlen(vm->builtinMap), index) {
        SpikeBuiltinInventoryEntry entry = {0};
        entry.name = vm->builtinMap[index].key;
        entry.func = vm->builtinMap[index].value;
        entry.aliasGroupIndex = -1;
        arrput(entries, entry);
    }
    qsort(entries, (size_t) arrlen(entries), sizeof(SpikeBuiltinInventoryEntry), spikeInvCompareBuiltinEntries);

    repeat(arrlen(entries), index) {
        ptrdiff_t groupIndex = -1;
        repeat(arrlen(groups), candidate) {
            if (groups[candidate].func == entries[index].func) {
                groupIndex = candidate;
                break;
            }
        }
        if (groupIndex < 0) {
            SpikeBuiltinAliasGroup group = {0};
            group.func = entries[index].func;
            arrput(groups, group);
            groupIndex = arrlen(groups) - 1;
        }
        entries[index].aliasGroupIndex = (int32_t) groupIndex;
        arrput(groups[groupIndex].names, entries[index].name);
    }

    uint32_t aliasGroupCount = 0;
    uint32_t aliasedNameCount = 0;
    repeat(arrlen(groups), index) {
        ptrdiff_t nameCount = arrlen(groups[index].names);
        if (nameCount > 1) {
            aliasGroupCount++;
            aliasedNameCount += (uint32_t) nameCount;
        }
    }

    qsort(census->tokenUses, (size_t) arrlen(census->tokenUses), sizeof(SpikeOwnerTokenUse), spikeInvCompareTokenUses);

    FILE* file = fopen(outputPath, "w");
    if (file == nullptr) {
        repeat(arrlen(groups), index) arrfree(groups[index].names);
        arrfree(groups);
        arrfree(entries);
        return false;
    }

    fputs("{\n", file);
    fputs("  \"schema\": \"p1b-builtin-owner-inventory-v1\",\n", file);
    fputs("  \"generated_by\": \"butterscotch --spike-builtin-inventory\",\n", file);

    fputs("  \"builtins\": {\n", file);
    fputs("    \"identity_policy\": \"name\",\n", file);
    fputs("    \"registry_scope\": \"live VMContext builtinMap for this data.win after VMBuiltins_registerAll; GMS1-only compatibility registrations inside !isGMS2 branches are absent on WAD17/GMS2\",\n", file);
    fputs("    \"stable_id_semantics\": \"zero-based ordinal over lexicographically sorted registered builtin names in this exact build; identity_key/name is the durable Phase-1 identity\",\n", file);
    fputs("    \"pointer_identity_policy\": \"hard-fail: raw BuiltinFunc addresses are process-local and are non-unique inside alias groups\",\n", file);
    fprintf(file, "    \"registration_count\": %d,\n", (int) arrlen(entries));
    fprintf(file, "    \"unique_function_count\": %d,\n", (int) arrlen(groups));
    fprintf(file, "    \"alias_group_count\": %u,\n", aliasGroupCount);
    fprintf(file, "    \"aliased_name_count\": %u,\n", aliasedNameCount);
    fputs("    \"unclassified_count\": 0,\n", file);
    fputs("    \"entries\": {\n", file);
    repeat(arrlen(entries), index) {
        const SpikeBuiltinInventoryEntry* entry = &entries[index];
        const SpikeBuiltinAliasGroup* group = &groups[entry->aliasGroupIndex];
        ptrdiff_t aliasCount = arrlen(group->names);
        bool aliased = aliasCount > 1;
        if (index > 0) fputs(",\n", file);
        fputs("      ", file);
        spikeInvWriteJsonString(file, entry->name);
        fprintf(file, ": {\"stable_id\": %d, \"identity_key\": ", (int) index);
        spikeInvWriteJsonString(file, entry->name);
        fprintf(file, ", \"alias_group_id\": %d, \"canonical_name\": ", entry->aliasGroupIndex);
        spikeInvWriteJsonString(file, group->names[0]);
        fprintf(file, ", \"alias_count\": %d, \"reverse_identity\": \"name\", \"classification\": ", (int) aliasCount);
        spikeInvWriteJsonString(file, aliased ? "aliased-name" : "unique-name");
        fputs(", \"pointer_reverse_identity\": ", file);
        spikeInvWriteJsonString(file, aliased ? "ambiguous-hard-fail" : "process-local-not-portable");
        fputs(", \"hard_fail_reason\": ", file);
        if (aliased) {
            spikeInvWriteJsonString(file, "one BuiltinFunc is shared by multiple registered names; raw function-pointer reverse lookup is ambiguous, so Phase 1 must encode builtin identity by name or canonical alias-group id");
        } else {
            fputs("null", file);
        }
        fputs("}", file);
    }
    fputs("\n    },\n", file);

    fputs("    \"alias_groups\": [", file);
    bool firstAliasGroup = true;
    repeat(arrlen(groups), groupIndex) {
        const SpikeBuiltinAliasGroup* group = &groups[groupIndex];
        ptrdiff_t nameCount = arrlen(group->names);
        if (nameCount <= 1) continue;
        fputs(firstAliasGroup ? "\n" : ",\n", file);
        firstAliasGroup = false;
        fprintf(file, "      {\"alias_group_id\": %d, \"canonical_name\": ", (int) groupIndex);
        spikeInvWriteJsonString(file, group->names[0]);
        fprintf(file, ", \"name_count\": %d, \"names\": [", (int) nameCount);
        repeat(nameCount, nameIndex) {
            if (nameIndex > 0) fputs(", ", file);
            spikeInvWriteJsonString(file, group->names[nameIndex]);
        }
        fputs("], \"pointer_reverse_identity\": \"ambiguous-hard-fail\", \"hard_fail_case\": ", file);
        spikeInvWriteJsonString(file, "registered aliases share one BuiltinFunc; a raw pointer cannot reverse to one unique name");
        fputs("}", file);
    }
    fputs(firstAliasGroup ? "]\n" : "\n    ]\n", file);
    fputs("  },\n", file);

    fputs("  \"owner_tokens\": {\n", file);
    fputs("    \"input_path\": ", file);
    spikeInvWriteJsonString(file, inputPath);
    fprintf(file, ",\n    \"input_bytes\": %zu,\n", inputBytes);
    fputs("    \"parse_status\": \"ok\",\n", file);
    fputs("    \"format\": {\"magic\": \"VSPGRPH1\", \"version\": ", file);
    fprintf(file, "%u, \"real_size\": %u, \"endian\": \"%s\"},\n",
        (uint32_t) census->graphVersion, (uint32_t) census->graphRealSize,
        census->graphEndian == 1 ? "little" : "unknown");
    fprintf(file, "    \"graph_stats\": {\"next_graph_id\": %u, \"values\": %u, \"arrays\": %u, \"methods\": %u, \"builtin_methods\": %u, \"structs\": %u, \"strings\": %u},\n",
        census->graphNextId, census->valuesTotal, census->arraysTotal, census->methodsTotal,
        census->builtinMethodsTotal, census->structsTotal, census->stringsTotal);
    fprintf(file, "    \"arrays_total\": %u,\n", census->arraysTotal);
    fprintf(file, "    \"modern_arrays\": %u,\n", census->modernArraysTotal);
    fprintf(file, "    \"legacy_arrays\": %u,\n", census->legacyArraysTotal);
    fprintf(file, "    \"classification_counts\": {\"null\": %u, \"u64_token\": %u, \"pointer_shaped_legacy\": %u, \"other\": %u},\n",
        census->nullOwnerCount, census->u64TokenOwnerCount, census->pointerShapedLegacyOwnerCount, census->otherOwnerCount);
    fputs("    \"unclassified_count\": 0,\n", file);
    fprintf(file, "    \"hard_fail_owner_count\": %u,\n", census->hardFailOwnerCount);
    fprintf(file, "    \"distinct_u64_token_count\": %d,\n", (int) arrlen(census->tokenUses));

    fputs("    \"array_entries\": [\n", file);
    repeat(arrlen(census->arrayEntries), index) {
        const SpikeOwnerArrayEntry* entry = &census->arrayEntries[index];
        if (index > 0) fputs(",\n", file);
        fputs("      ", file);
        fprintf(file, "{\"graph_id\": %u, \"array_type\": ", entry->graphId);
        spikeInvWriteJsonString(file, spikeInvArrayTypeName(entry->arrayType));
        fprintf(file, ", \"owner_kind\": %u, \"classification\": ", (uint32_t) entry->ownerKind);
        spikeInvWriteJsonString(file, spikeInvOwnerClassificationName(entry->classification));
        fputs(", \"owner_token\": ", file);
        if (entry->ownerKind == 1) spikeInvWriteU64TokenJson(file, entry->ownerToken);
        else fputs("null", file);
        fputs(", \"hard_fail_reason\": ", file);
        spikeInvWriteJsonNullableString(file, spikeInvOwnerHardFailReason(entry));
        fputs("}", file);
    }
    fputs(arrlen(census->arrayEntries) == 0 ? "],\n" : "\n    ],\n", file);

    fputs("    \"distinct_u64_tokens\": [", file);
    repeat(arrlen(census->tokenUses), tokenIndex) {
        const SpikeOwnerTokenUse* use = &census->tokenUses[tokenIndex];
        fputs(tokenIndex == 0 ? "\n      " : ",\n      ", file);
        fputs("{\"token\": ", file);
        spikeInvWriteU64TokenJson(file, use->token);
        fprintf(file, ", \"array_count\": %d, \"array_graph_ids\": [", (int) arrlen(use->arrayIds));
        repeat(arrlen(use->arrayIds), idIndex) {
            fprintf(file, "%s%u", idIndex == 0 ? "" : ", ", use->arrayIds[idIndex]);
        }
        fputs("]}", file);
    }
    fputs(arrlen(census->tokenUses) == 0 ? "],\n" : "\n    ],\n", file);

    fputs("    \"schema_hard_fail_rules\": [\n", file);
    fputs("      \"legacy array + non-null encoded owner is a pointer-shaped BC16 owner slot address and is a Phase-1 hard-fail case\",\n", file);
    fputs("      \"owner_kind values outside the VSPGRPH1 null/u64 encoding are other/invalid and are Phase-1 hard-fail cases\"\n", file);
    fputs("    ],\n", file);

    fputs("    \"hard_fail_cases\": [", file);
    bool firstHardFail = true;
    repeat(arrlen(census->arrayEntries), index) {
        const SpikeOwnerArrayEntry* entry = &census->arrayEntries[index];
        const char* reason = spikeInvOwnerHardFailReason(entry);
        if (reason == nullptr) continue;
        fputs(firstHardFail ? "\n      " : ",\n      ", file);
        firstHardFail = false;
        fprintf(file, "{\"graph_id\": %u, \"array_type\": ", entry->graphId);
        spikeInvWriteJsonString(file, spikeInvArrayTypeName(entry->arrayType));
        fprintf(file, ", \"owner_kind\": %u, \"classification\": ", (uint32_t) entry->ownerKind);
        spikeInvWriteJsonString(file, spikeInvOwnerClassificationName(entry->classification));
        fputs(", \"owner_token\": ", file);
        if (entry->ownerKind == 1) spikeInvWriteU64TokenJson(file, entry->ownerToken);
        else fputs("null", file);
        fputs(", \"reason\": ", file);
        spikeInvWriteJsonString(file, reason);
        fputs("}", file);
    }
    fputs(firstHardFail ? "]\n" : "\n    ]\n", file);
    fputs("  }\n", file);
    fputs("}\n", file);

    bool writeOk = ferror(file) == 0;
    if (fclose(file) != 0) writeOk = false;

    repeat(arrlen(groups), index) arrfree(groups[index].names);
    arrfree(groups);
    arrfree(entries);
    return writeOk;
}

static void spikeInvFreeOwnerCensus(SpikeOwnerCensus* census) {
    arrfree(census->arrayEntries);
    repeat(arrlen(census->tokenUses), index) {
        arrfree(census->tokenUses[index].arrayIds);
    }
    arrfree(census->tokenUses);
}

static bool spikeWriteBuiltinOwnerInventory(VMContext* vm, const char* outputPath, const char* graphInputPath) {
    if (vm == nullptr || outputPath == nullptr || graphInputPath == nullptr) return false;

    size_t inputLength = 0;
    uint8_t* inputBytes = spikeInvReadEntireFile(graphInputPath, &inputLength);
    if (inputBytes == nullptr) {
        logError("SpikeInventory: cannot read graph input '%s'\n", graphInputPath);
        return false;
    }

    SpikeOwnerCensus census = {0};
    bool scanOk = spikeInvScanGraphBytes(inputBytes, inputLength, &census);
    if (!scanOk) {
        logError("SpikeInventory: graph input parse failed at byte %zu: %s\n",
            census.parseErrorPosition, census.parseError != nullptr ? census.parseError : "unknown error");
    }

    bool writeOk = false;
    if (scanOk) {
        writeOk = spikeInvWriteInventoryJson(outputPath, graphInputPath, inputLength, vm, &census);
        if (!writeOk) {
            logError("SpikeInventory: cannot write inventory JSON '%s'\n", outputPath);
        }
    }

    if (writeOk) {
        logInfo("SpikeInventory: builtin-owner inventory builtins=%d arrays=%u nullOwners=%u u64Owners=%u path=%s\n",
            (int) shlen(vm->builtinMap), census.arraysTotal, census.nullOwnerCount, census.u64TokenOwnerCount, outputPath);
    }
    spikeInvFreeOwnerCensus(&census);
    free(inputBytes);
    return writeOk;
}

// ===[ MAIN ]===
// ===[ P1b Phase 0 spike: donor-slice graph dump ]===
//
// Vertical-slice evidence for the semantic-snapshot object graph. At the
// post-full-frame boundary the walk reaches the live global scope, every room
// instance's self variables, the struct registry, the static-struct table, and
// the ds_grid pool, then encodes that slice through the spike graph codec.
// Room instances are deliberately represented by identity + self-vars only:
// live instances carry non-null collisionCells broadphase membership, which
// the codec rightfully rejects as process runtime state. Struct instances
// (objectIndex == STRUCT_OBJECT_INDEX) never join the spatial grid, so they
// encode as whole detached objects.
//
// The synthetic container arrays copy live RValues VERBATIM (ownsReference and
// metadata included) and never incRef them: the copies are read-only views for
// the encoder, torn down afterwards without decRef. Strengthening weak edges
// would misrepresent the live ownership topology and hide weak-only closure
// failures that are exactly what this spike must surface.

typedef struct {
    int32_t key;
    RValue value;
} SpikeDonorSelfVarEntry;

static int spikeDonorCompareSelfVars(const void* lhs, const void* rhs) {
    const SpikeDonorSelfVarEntry* a = (const SpikeDonorSelfVarEntry*) lhs;
    const SpikeDonorSelfVarEntry* b = (const SpikeDonorSelfVarEntry*) rhs;
    if (a->key < b->key) return -1;
    if (a->key > b->key) return 1;
    return 0;
}

// Creates a real modern GML array owned by the walk (never the sim) and tracks
// it for memory-only teardown.
static GMLArray* spikeDonorCreateArray(Runner* runner, GMLArray*** tracking, int32_t length) {
    GMLArray* arr = GMLArray_create(runner->dataWin, length);
    arrput(*tracking, arr);
    return arr;
}

// Strong reference RValue to a synthetic container array. The synthetic parent
// owns its child containers exactly as encoded.
static RValue spikeDonorArrayRef(GMLArray* arr) {
    RValue rv = {0};
    rv.type = RVALUE_ARRAY;
    rv.ownsReference = true;
    rv.gmlStackType = GML_TYPE_VARIABLE;
    rv.array = arr;
    return rv;
}

// Strong struct reference modeling the owning edge of the VM global scope or
// the struct registry's implicit +1 ref.
static RValue spikeDonorStructRef(Instance* inst) {
    RValue rv = {0};
    rv.type = RVALUE_STRUCT;
    rv.ownsReference = true;
    rv.gmlStackType = GML_TYPE_VARIABLE;
    rv.structInst = inst;
    return rv;
}

// Diagnostic scan run only when the codec rejects the slice: identifies the
// exact objects behind the two hard-fail classes the codec names (builtin-bound
// methods, structs still carrying process runtime state). Ownership-closure
// and metadata failures are codec-internal validation and surface here as
// their absence: the log then says the failure is not one of the scan-able classes.
typedef struct {
    const void** seen;
    int32_t builtinMethodCount;
    int32_t runtimeStateStructCount;
    bool reported;
} SpikeDonorDiagnosis;

static void spikeDonorDiagnoseValue(RValue value, SpikeDonorDiagnosis* diagnosis);

static bool spikeDonorDiagnoseSeen(SpikeDonorDiagnosis* diagnosis, const void* ptr) {
    repeat(arrlen(diagnosis->seen), i) {
        if (diagnosis->seen[i] == ptr) return true;
    }
    arrput(diagnosis->seen, ptr);
    return false;
}

static void spikeDonorDiagnoseArray(GMLArray* arr, SpikeDonorDiagnosis* diagnosis) {
    if (arr == nullptr || spikeDonorDiagnoseSeen(diagnosis, arr)) return;
    if (arr->type == GML_LEGACY_ARRAY) {
        repeat(arr->legacy.rowCount, rowIndex) {
            GMLArrayRow* row = &arr->legacy.rows[rowIndex];
            repeat(row->length, columnIndex) {
                spikeDonorDiagnoseValue(row->data[columnIndex], diagnosis);
            }
        }
    } else {
        repeat(arr->modern.length, index) {
            spikeDonorDiagnoseValue(arr->modern.data[index], diagnosis);
        }
    }
}

static void spikeDonorDiagnoseStruct(Instance* inst, SpikeDonorDiagnosis* diagnosis) {
    if (inst == nullptr || spikeDonorDiagnoseSeen(diagnosis, inst)) return;
    // The codec ownership scan treats staticParent as a structural weak edge.
    // Follow it here as well, otherwise a failure caused only by inherited
    // static state is invisible to the named diagnostic scan.
    spikeDonorDiagnoseStruct(inst->staticParent, diagnosis);
    if (inst->physicsBody != nullptr || inst->collisionCells != nullptr) {
        diagnosis->runtimeStateStructCount++;
        if (!diagnosis->reported) {
            logError("SpikeGraph: encode hard-fail suspect: struct instanceId=%u objectIndex=%d carries %s%s\n",
                inst->instanceId, inst->objectIndex,
                inst->physicsBody != nullptr ? "live physicsBody" : "",
                inst->collisionCells != nullptr ? " collisionCells membership" : "");
        }
    }
    if (inst->selfVars.entries != nullptr) {
        for (uint32_t entryIndex = 0; entryIndex < inst->selfVars.capacity; entryIndex++) {
            const IntRValueEntry* entry = &inst->selfVars.entries[entryIndex];
            if (entry->key != INT_RVALUE_HASHMAP_EMPTY_KEY) {
                spikeDonorDiagnoseValue(entry->value, diagnosis);
            }
        }
    }
}

static void spikeDonorDiagnoseValue(RValue value, SpikeDonorDiagnosis* diagnosis) {
    if (value.type == RVALUE_ARRAY) {
        spikeDonorDiagnoseArray(value.array, diagnosis);
#if IS_WAD17_OR_HIGHER_ENABLED
    } else if (value.type == RVALUE_METHOD) {
        GMLMethod* method = value.method;
        if (method == nullptr || spikeDonorDiagnoseSeen(diagnosis, method)) return;
        if (method->builtin != nullptr) {
            diagnosis->builtinMethodCount++;
            if (!diagnosis->reported) {
                logError("SpikeGraph: encode hard-fail suspect: builtin-bound method codeIndex=%d boundInstanceId=%d\n",
                    method->codeIndex, method->boundInstanceId);
            }
        }
#endif
    } else if (value.type == RVALUE_STRUCT) {
        spikeDonorDiagnoseStruct(value.structInst, diagnosis);
    }
}

static void spikeGraphQuiescenceHardFail(const char* diagnostic, long actual) {
    logError("SpikeGraph: QUIESCENCE-%s hard-fail at capture boundary (actual=%ld); dump aborted before serialization\n",
        diagnostic, actual);
    abort();
}

// The donor walk is only meaningful at the inter-frame boundary described by
// the P1b spec: no bytecode frame, VM operand stack, with-environment, active
// exception handler, or event-iteration snapshot may still be in flight. These
// are hard assertions, not validation warnings: violating them means the engine
// is capturing half a frame and must stop before any bytes are serialized.
static void spikeGraphAssertCaptureQuiescent(Runner* runner, VMContext* vm) {
    if (vm->currentCallFrame != nullptr) {
        spikeGraphQuiescenceHardFail("CURRENT-CALL-FRAME", 1);
    }
    if (vm->stack.top != 0) {
        spikeGraphQuiescenceHardFail("VM-STACK-NONEMPTY", (long) vm->stack.top);
    }
    if (vm->envStack != nullptr) {
        spikeGraphQuiescenceHardFail("ENV-STACK", 1);
    }
#ifdef ENABLE_WAD17
    if (vm->exceptionHandlerStackTop != 0) {
        spikeGraphQuiescenceHardFail("EXCEPTION-FRAME", (long) vm->exceptionHandlerStackTop);
    }
#endif
    if (arrlen(runner->instanceSnapshots) != 0) {
        spikeGraphQuiescenceHardFail("EVENT-ITERATION-SNAPSHOT", (long) arrlen(runner->instanceSnapshots));
    }
}

static void spikeGraphWriteDonorSlice(Runner* runner, VMContext* vm, const char* dumpPath) {
    GMLArray** tracking = nullptr;
    uint8_t* bytes = nullptr;

    DataWin* dataWin = runner->dataWin;

    GMLArray* root = spikeDonorCreateArray(runner, &tracking, 5);
    if (root->type != GML_MODERN_ARRAY) {
        logError("SpikeGraph: donor slice requires BC17 modern arrays; legacy array lane is outside the spike scope\n");
        goto teardown;
    }

    // [0] the global scope instance: every global variable lives in its selfVars.
    root->modern.data[0] = spikeDonorStructRef(vm->globalScopeInstance);

    // [1] one entry per live room instance: identity scalars plus sorted
    // (varID, value) pairs copied verbatim from the self-vars hashmap.
    {
        int32_t instanceCount = (int32_t) arrlen(runner->instances);
        GMLArray* instancesArray = spikeDonorCreateArray(runner, &tracking, instanceCount);
        root->modern.data[1] = spikeDonorArrayRef(instancesArray);
        repeat(instanceCount, instanceIndex) {
            Instance* inst = runner->instances[instanceIndex];
            uint32_t varCount = inst->selfVars.count;
            GMLArray* entry = spikeDonorCreateArray(runner, &tracking, 3 + (int32_t) (2 * varCount));
            entry->modern.data[0] = RValue_makeInt32((int32_t) inst->instanceId);
            entry->modern.data[1] = RValue_makeInt32(inst->objectIndex);
            entry->modern.data[2] = RValue_makeInt32((int32_t) varCount);
            if (varCount > 0) {
                SpikeDonorSelfVarEntry* entries = (SpikeDonorSelfVarEntry*) safeMalloc(varCount * sizeof(SpikeDonorSelfVarEntry));
                uint32_t outIndex = 0;
                if (inst->selfVars.entries != nullptr) {
                    for (uint32_t slotIndex = 0; slotIndex < inst->selfVars.capacity; slotIndex++) {
                        const IntRValueEntry* slot = &inst->selfVars.entries[slotIndex];
                        if (slot->key != INT_RVALUE_HASHMAP_EMPTY_KEY) {
                            entries[outIndex].key = slot->key;
                            entries[outIndex].value = slot->value;
                            outIndex++;
                        }
                    }
                }
                if (outIndex != varCount) {
                    logError("SpikeGraph: self-vars count mismatch on instanceId=%u (%u counted, %u scanned); dump aborted\n",
                        inst->instanceId, varCount, outIndex);
                    free(entries);
                    goto teardown;
                }
                qsort(entries, varCount, sizeof(SpikeDonorSelfVarEntry), spikeDonorCompareSelfVars);
                repeat(varCount, pairIndex) {
                    entry->modern.data[3 + 2 * pairIndex] = RValue_makeInt32(entries[pairIndex].key);
                    entry->modern.data[3 + 2 * pairIndex + 1] = entries[pairIndex].value;
                }
                free(entries);
            }
            instancesArray->modern.data[instanceIndex] = spikeDonorArrayRef(entry);
        }
    }

    // [2] the struct registry: every struct instance, strongly referenced
    // exactly like the registry's implicit +1 ref.
    {
        int32_t structCount = (int32_t) arrlen(runner->structInstances);
        GMLArray* structsArray = spikeDonorCreateArray(runner, &tracking, structCount);
        root->modern.data[2] = spikeDonorArrayRef(structsArray);
        repeat(structCount, structIndex) {
            structsArray->modern.data[structIndex] = spikeDonorStructRef(runner->structInstances[structIndex]);
        }
    }

    // [3] static structs: (codeIndex, struct) pairs in code-index order. Most
    // are shared with the struct registry; the interning codec keeps them one
    // object, which is precisely the identity evidence this spike exists for.
    {
        int32_t staticCount = 0;
        if (vm->staticStructs != nullptr) {
            repeat((int32_t) dataWin->code.count, codeIndex) {
                if (vm->staticStructs[codeIndex] != nullptr) staticCount++;
            }
        }
        GMLArray* staticsArray = spikeDonorCreateArray(runner, &tracking, staticCount);
        root->modern.data[3] = spikeDonorArrayRef(staticsArray);
        int32_t outIndex = 0;
        if (vm->staticStructs != nullptr) {
            repeat((int32_t) dataWin->code.count, codeIndex) {
                Instance* staticStruct = vm->staticStructs[codeIndex];
                if (staticStruct == nullptr) continue;
                GMLArray* pair = spikeDonorCreateArray(runner, &tracking, 2);
                pair->modern.data[0] = RValue_makeInt32(codeIndex);
                pair->modern.data[1] = spikeDonorStructRef(staticStruct);
                staticsArray->modern.data[outIndex] = spikeDonorArrayRef(pair);
                outIndex++;
            }
        }
    }

    // [4] the ds_grid pool including tombstone slots: ds_player_info is the
    // load-bearing lineage grid, and pool shape decides id reuse. Cell values
    // are copied verbatim in row-major storage order.
    {
        int32_t gridSlots = (int32_t) arrlen(runner->dsGridPool);
        GMLArray* gridsArray = spikeDonorCreateArray(runner, &tracking, gridSlots);
        root->modern.data[4] = spikeDonorArrayRef(gridsArray);
        repeat(gridSlots, slotIndex) {
            DsGrid* grid = &runner->dsGridPool[slotIndex];
            size_t cellCount = 0;
            if (!grid->freed) {
                if (grid->width < 0 || grid->height < 0) {
                    logError("SpikeGraph: GRID-INCONSISTENT-NEGATIVE-DIMENSIONS slot=%d width=%d height=%d; dump aborted\n",
                        slotIndex, grid->width, grid->height);
                    goto teardown;
                }
                bool positiveDimensions = grid->width > 0 && grid->height > 0;
                if (positiveDimensions && grid->items == nullptr) {
                    logError("SpikeGraph: GRID-INCONSISTENT-NULL-ITEMS slot=%d width=%d height=%d; dump aborted\n",
                        slotIndex, grid->width, grid->height);
                    goto teardown;
                }
                if (!positiveDimensions && grid->items != nullptr) {
                    logError("SpikeGraph: GRID-INCONSISTENT-ZERO-DIMENSION-ITEMS slot=%d width=%d height=%d; dump aborted\n",
                        slotIndex, grid->width, grid->height);
                    goto teardown;
                }
                if (positiveDimensions) {
                    size_t width = (size_t) grid->width;
                    size_t height = (size_t) grid->height;
                    if (width > SIZE_MAX / height) {
                        logError("SpikeGraph: GRID-INCONSISTENT-CELLCOUNT-OVERFLOW slot=%d width=%d height=%d; dump aborted\n",
                            slotIndex, grid->width, grid->height);
                        goto teardown;
                    }
                    cellCount = width * height;
                    if (cellCount > (size_t) INT32_MAX - 4) {
                        logError("SpikeGraph: GRID-INCONSISTENT-CELLCOUNT-TOO-LARGE slot=%d width=%d height=%d cells=%zu; dump aborted\n",
                            slotIndex, grid->width, grid->height, cellCount);
                        goto teardown;
                    }
                }
            }
            int32_t entryLength = 4 + (int32_t) cellCount;
            GMLArray* entry = spikeDonorCreateArray(runner, &tracking, entryLength);
            entry->modern.data[0] = RValue_makeInt32(slotIndex);
            entry->modern.data[1] = RValue_makeInt32(grid->width);
            entry->modern.data[2] = RValue_makeInt32(grid->height);
            entry->modern.data[3] = RValue_makeInt32(grid->freed ? 1 : 0);
            repeat((int32_t) cellCount, cellIndex) {
                entry->modern.data[4 + cellIndex] = grid->items[cellIndex];
            }
            gridsArray->modern.data[slotIndex] = spikeDonorArrayRef(entry);
        }
    }

    {
        RValue rootValue = {0};
        rootValue.type = RVALUE_ARRAY;
        rootValue.ownsReference = true;
        rootValue.gmlStackType = GML_TYPE_VARIABLE;
        rootValue.array = root;

        size_t length = 0;
        bytes = spike_graph_encode(&rootValue, nullptr, &length);
        if (bytes == nullptr) {
            logError("SpikeGraph: donor slice encode FAILED at frame %d; no dump written\n", runner->frameCount);
            SpikeDonorDiagnosis diagnosis = {0};
            spikeDonorDiagnoseValue(rootValue, &diagnosis);
            logError("SpikeGraph: diagnostic scan found %d builtin-bound method(s), %d struct(s) with live runtime state; if both are zero the failure is ownership-closure or value metadata validation\n",
                diagnosis.builtinMethodCount, diagnosis.runtimeStateStructCount);
            arrfree(diagnosis.seen);
            goto teardown;
        }

        uint64_t digest = spike_graph_digest(&rootValue);

        FILE* file = fopen(dumpPath, "wb");
        if (file == nullptr) {
            logError("SpikeGraph: cannot open dump path '%s' for writing\n", dumpPath);
            goto teardown;
        }
        size_t written = fwrite(bytes, 1, length, file);
        bool closeOk = fclose(file) == 0;
        if (written != length || !closeOk) {
            logError("SpikeGraph: short write on dump path '%s' (%zu of %zu bytes)\n", dumpPath, written, length);
            goto teardown;
        }

        logInfo("SpikeGraph: donor slice dump frame=%d bytes=%zu digest=0x%016llx path=%s\n",
            runner->frameCount, length, (unsigned long long) digest, dumpPath);
        int32_t nonNullStatics = 0;
        if (vm->staticStructs != nullptr) {
            repeat((int32_t) dataWin->code.count, codeIndex) {
                if (vm->staticStructs[codeIndex] != nullptr) nonNullStatics++;
            }
        }
        logInfo("SpikeGraph: walk inventory instances=%d structs=%d statics=%d gridSlots=%d\n",
            (int32_t) arrlen(runner->instances), (int32_t) arrlen(runner->structInstances),
            nonNullStatics, (int32_t) arrlen(runner->dsGridPool));
    }

teardown:
    // Memory-only teardown: the container copies were never incRef'd, so the
    // backing buffers are released without decRef cascading into live state.
    repeat(arrlen(tracking), i) {
        GMLArray* arr = tracking[i];
        if (arr->type == GML_MODERN_ARRAY) {
            free(arr->modern.data);
        }
        free(arr);
    }
    arrfree(tracking);
    free(bytes);
}

// ===[ Quarantined CLI seams ]===

bool spikeCliWriteBuiltinOwnerInventoryAtVmInit(VMContext* vm, const CommandLineArgs* args, bool* completed) {
    if (vm == nullptr || args == nullptr || completed == nullptr) return false;
    if (*completed || args->spikeBuiltinInventoryPath == nullptr) return true;

    *completed = true;
    if (!spikeWriteBuiltinOwnerInventory(vm, args->spikeBuiltinInventoryPath, args->spikeGraphInputPath)) {
        logError("SpikeInventory: failed to write '%s' from graph input '%s'\n",
            args->spikeBuiltinInventoryPath, args->spikeGraphInputPath);
        return false;
    }
    return true;
}

void spikeCliWriteDonorSliceAtPostFrameBoundary(Runner* runner, VMContext* vm, const CommandLineArgs* args, bool* completed) {
    if (runner == nullptr || vm == nullptr || args == nullptr || completed == nullptr) return;
    if (args->spikeGraphDumpPath != nullptr && args->spikeGraphDumpFrame >= 0 &&
        !*completed && runner->frameCount == args->spikeGraphDumpFrame) {
        *completed = true;
        spikeGraphAssertCaptureQuiescent(runner, vm);
        spikeGraphWriteDonorSlice(runner, vm, args->spikeGraphDumpPath);
    }
}
