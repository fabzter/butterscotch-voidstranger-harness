#include "vssnap.h"
#include "sha256.h"

#include "miniz.h"

#include <errno.h>
#include <limits.h>
#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#if defined(_WIN32)
    #define WIN32_LEAN_AND_MEAN
    #include <windows.h>
    #include <io.h>
#endif

#if defined(__APPLE__) || defined(__unix__) || defined(__unix) || defined(__linux__)
    #define VSSNAP_POSIX_WRITER 1
    #include <fcntl.h>
    #include <unistd.h>
#else
    #define VSSNAP_POSIX_WRITER 0
#endif

#define VSSNAP_COMPRESSION_THRESHOLD 128u

#define DIR_SCHEMA_VERSION_OFF 4u
#define DIR_FLAGS_OFF 8u
#define DIR_UNCOMPRESSED_SIZE_OFF 12u
#define DIR_COMPRESSED_SIZE_OFF 20u
#define DIR_SHA256_OFF 28u
#define DIR_OFFSET_OFF 60u

static VssnapError g_lastError = VSSNAP_OK;
static char g_lastDiagnostic[256] = "no error";

static void clear_error(void) {
    g_lastError = VSSNAP_OK;
    strcpy(g_lastDiagnostic, "no error");
}

static VssnapError set_error(VssnapError error, const char* format, ...) {
    va_list args;
    va_start(args, format);
    vsnprintf(g_lastDiagnostic, sizeof(g_lastDiagnostic), format, args);
    va_end(args);
    g_lastDiagnostic[sizeof(g_lastDiagnostic) - 1] = '\0';
    g_lastError = error;
    return error;
}

VssnapError vssnap_last_error(void) {
    return g_lastError;
}

const char* vssnap_last_diagnostic(void) {
    return g_lastDiagnostic;
}

const char* vssnap_error_name(VssnapError error) {
    switch (error) {
        case VSSNAP_OK: return "VSSNAP_OK";
        case VSSNAP_ERROR_INVALID_ARGUMENT: return "VSSNAP_ERROR_INVALID_ARGUMENT";
        case VSSNAP_ERROR_OUT_OF_MEMORY: return "VSSNAP_ERROR_OUT_OF_MEMORY";
        case VSSNAP_ERROR_IO: return "VSSNAP_ERROR_IO";
        case VSSNAP_ERROR_WRITE_FAILED: return "VSSNAP_ERROR_WRITE_FAILED";
        case VSSNAP_ERROR_RENAME_FAILED: return "VSSNAP_ERROR_RENAME_FAILED";
        case VSSNAP_ERROR_BAD_MAGIC: return "VSSNAP_ERROR_BAD_MAGIC";
        case VSSNAP_ERROR_TRUNCATED_FILE: return "VSSNAP_ERROR_TRUNCATED_FILE";
        case VSSNAP_ERROR_INVALID_UTF8_HEADER: return "VSSNAP_ERROR_INVALID_UTF8_HEADER";
        case VSSNAP_ERROR_INVALID_JSON_HEADER: return "VSSNAP_ERROR_INVALID_JSON_HEADER";
        case VSSNAP_ERROR_JSON_HEADER_NOT_OBJECT: return "VSSNAP_ERROR_JSON_HEADER_NOT_OBJECT";
        case VSSNAP_ERROR_CHUNK_COUNT_ZERO: return "VSSNAP_ERROR_CHUNK_COUNT_ZERO";
        case VSSNAP_ERROR_TOO_MANY_CHUNKS: return "VSSNAP_ERROR_TOO_MANY_CHUNKS";
        case VSSNAP_ERROR_MISSING_META: return "VSSNAP_ERROR_MISSING_META";
        case VSSNAP_ERROR_UNKNOWN_CHUNK: return "VSSNAP_ERROR_UNKNOWN_CHUNK";
        case VSSNAP_ERROR_UNKNOWN_CHUNK_VERSION: return "VSSNAP_ERROR_UNKNOWN_CHUNK_VERSION";
        case VSSNAP_ERROR_DUPLICATE_CHUNK: return "VSSNAP_ERROR_DUPLICATE_CHUNK";
        case VSSNAP_ERROR_CHUNK_NOT_PRESENT: return "VSSNAP_ERROR_CHUNK_NOT_PRESENT";
        case VSSNAP_ERROR_TRAILING_GARBAGE: return "VSSNAP_ERROR_TRAILING_GARBAGE";
        case VSSNAP_ERROR_UNKNOWN_FLAGS: return "VSSNAP_ERROR_UNKNOWN_FLAGS";
        case VSSNAP_ERROR_DIRECTORY_OVERLAP: return "VSSNAP_ERROR_DIRECTORY_OVERLAP";
        case VSSNAP_ERROR_DIRECTORY_OUT_OF_ORDER: return "VSSNAP_ERROR_DIRECTORY_OUT_OF_ORDER";
        case VSSNAP_ERROR_DIRECTORY_GAP: return "VSSNAP_ERROR_DIRECTORY_GAP";
        case VSSNAP_ERROR_DIRECTORY_OVERFLOW: return "VSSNAP_ERROR_DIRECTORY_OVERFLOW";
        case VSSNAP_ERROR_SIZE_MISMATCH_UNCOMPRESSED: return "VSSNAP_ERROR_SIZE_MISMATCH_UNCOMPRESSED";
        case VSSNAP_ERROR_DEFLATE_TRUNCATED: return "VSSNAP_ERROR_DEFLATE_TRUNCATED";
        case VSSNAP_ERROR_DEFLATE_SIZE_MISMATCH: return "VSSNAP_ERROR_DEFLATE_SIZE_MISMATCH";
        case VSSNAP_ERROR_CHUNK_TOO_LARGE: return "VSSNAP_ERROR_CHUNK_TOO_LARGE";
        case VSSNAP_ERROR_BAD_CHUNK_SHA256: return "VSSNAP_ERROR_BAD_CHUNK_SHA256";
        case VSSNAP_ERROR_WRONG_DONOR_HASH: return "VSSNAP_ERROR_WRONG_DONOR_HASH";
        case VSSNAP_ERROR_REAL_WIDTH_UNSUPPORTED: return "VSSNAP_ERROR_REAL_WIDTH_UNSUPPORTED";
        case VSSNAP_ERROR_INCOMPATIBLE_SCHEMA: return "VSSNAP_ERROR_INCOMPATIBLE_SCHEMA";
        case VSSNAP_ERROR_META_MALFORMED: return "VSSNAP_ERROR_META_MALFORMED";
        case VSSNAP_ERROR_META_MISMATCH: return "VSSNAP_ERROR_META_MISMATCH";
        case VSSNAP_ERROR_INVALID_META_VISIBILITY: return "VSSNAP_ERROR_INVALID_META_VISIBILITY";
        case VSSNAP_ERROR_GRAPH_MALFORMED: return "VSSNAP_ERROR_GRAPH_MALFORMED";
        case VSSNAP_ERROR_GRAPH_RESOURCE_LIMIT: return "VSSNAP_ERROR_GRAPH_RESOURCE_LIMIT";
        case VSSNAP_ERROR_INST_MALFORMED: return "VSSNAP_ERROR_INST_MALFORMED";
        case VSSNAP_ERROR_INST_RESOURCE_LIMIT: return "VSSNAP_ERROR_INST_RESOURCE_LIMIT";
    }
    return "VSSNAP_ERROR_UNKNOWN";
}

/* ===[ explicit little-endian wire helpers ]=== */

static void put_u32le(uint8_t* out, uint32_t value) {
    out[0] = (uint8_t)value;
    out[1] = (uint8_t)(value >> 8);
    out[2] = (uint8_t)(value >> 16);
    out[3] = (uint8_t)(value >> 24);
}

static void put_u64le(uint8_t* out, uint64_t value) {
    for (unsigned i = 0; i < 8; i++) out[i] = (uint8_t)(value >> (i * 8));
}

static uint32_t get_u32le(const uint8_t* in) {
    return (uint32_t)in[0] | ((uint32_t)in[1] << 8) | ((uint32_t)in[2] << 16) | ((uint32_t)in[3] << 24);
}

static uint64_t get_u64le(const uint8_t* in) {
    uint64_t value = 0;
    for (unsigned i = 0; i < 8; i++) value |= ((uint64_t)in[i]) << (i * 8);
    return value;
}

void vssnap_wire_reader_init(VssnapWireReader* reader, const uint8_t* bytes, size_t len) {
    if (!reader) return;
    reader->bytes = bytes;
    reader->len = len;
    reader->pos = 0;
    reader->error = false;
}

bool vssnap_wire_read_bytes(VssnapWireReader* reader, void* out, size_t len) {
    if (!reader || reader->error || (!out && len != 0) || reader->pos > reader->len || len > reader->len - reader->pos) {
        if (reader) reader->error = true;
        return false;
    }
    if (len != 0) memcpy(out, reader->bytes + reader->pos, len);
    reader->pos += len;
    return true;
}

bool vssnap_wire_read_u8(VssnapWireReader* reader, uint8_t* out) {
    return vssnap_wire_read_bytes(reader, out, 1);
}

bool vssnap_wire_read_u16(VssnapWireReader* reader, uint16_t* out) {
    uint8_t bytes[2];
    if (!vssnap_wire_read_bytes(reader, bytes, sizeof(bytes))) return false;
    if (out) *out = (uint16_t)((uint16_t)bytes[0] | ((uint16_t)bytes[1] << 8));
    return true;
}

bool vssnap_wire_read_u32(VssnapWireReader* reader, uint32_t* out) {
    uint8_t bytes[4];
    if (!vssnap_wire_read_bytes(reader, bytes, sizeof(bytes))) return false;
    if (out) *out = get_u32le(bytes);
    return true;
}

bool vssnap_wire_read_u64(VssnapWireReader* reader, uint64_t* out) {
    uint8_t bytes[8];
    if (!vssnap_wire_read_bytes(reader, bytes, sizeof(bytes))) return false;
    if (out) *out = get_u64le(bytes);
    return true;
}


bool vssnap_wire_read_f32(VssnapWireReader* reader, float* out) {
    uint32_t bits = 0;
    if (!vssnap_wire_read_u32(reader, &bits)) return false;
    if (out) memcpy(out, &bits, sizeof(bits));
    return true;
}
bool vssnap_wire_read_f64(VssnapWireReader* reader, double* out) {
    uint64_t bits = 0;
    if (!vssnap_wire_read_u64(reader, &bits)) return false;
    if (out) memcpy(out, &bits, sizeof(bits));
    return true;
}

size_t vssnap_wire_remaining(const VssnapWireReader* reader) {
    if (!reader || reader->pos > reader->len) return 0;
    return reader->len - reader->pos;
}

void vssnap_wire_writer_init(VssnapWireWriter* writer) {
    if (!writer) return;
    writer->bytes = NULL;
    writer->len = 0;
    writer->cap = 0;
    writer->error = false;
}

void vssnap_wire_writer_free(VssnapWireWriter* writer) {
    if (!writer) return;
    free(writer->bytes);
    writer->bytes = NULL;
    writer->len = 0;
    writer->cap = 0;
    writer->error = false;
}

static bool wire_writer_reserve(VssnapWireWriter* writer, size_t additional) {
    if (!writer || writer->error) return false;
    if (additional > SIZE_MAX - writer->len) {
        writer->error = true;
        return false;
    }
    size_t needed = writer->len + additional;
    if (needed <= writer->cap) return true;
    size_t newCap = writer->cap == 0 ? 256 : writer->cap;
    while (newCap < needed) {
        if (newCap > SIZE_MAX / 2) {
            newCap = needed;
            break;
        }
        newCap *= 2;
    }
    uint8_t* resized = (uint8_t*)realloc(writer->bytes, newCap);
    if (!resized) {
        writer->error = true;
        return false;
    }
    writer->bytes = resized;
    writer->cap = newCap;
    return true;
}

bool vssnap_wire_write_bytes(VssnapWireWriter* writer, const void* bytes, size_t len) {
    if (!writer || writer->error || (!bytes && len != 0) || !wire_writer_reserve(writer, len)) {
        if (writer) writer->error = true;
        return false;
    }
    if (len != 0) memcpy(writer->bytes + writer->len, bytes, len);
    writer->len += len;
    return true;
}

bool vssnap_wire_write_u8(VssnapWireWriter* writer, uint8_t value) {
    return vssnap_wire_write_bytes(writer, &value, 1);
}

bool vssnap_wire_write_u16(VssnapWireWriter* writer, uint16_t value) {
    uint8_t bytes[2] = { (uint8_t)value, (uint8_t)(value >> 8) };
    return vssnap_wire_write_bytes(writer, bytes, sizeof(bytes));
}

bool vssnap_wire_write_u32(VssnapWireWriter* writer, uint32_t value) {
    uint8_t bytes[4];
    put_u32le(bytes, value);
    return vssnap_wire_write_bytes(writer, bytes, sizeof(bytes));
}

bool vssnap_wire_write_u64(VssnapWireWriter* writer, uint64_t value) {
    uint8_t bytes[8];
    put_u64le(bytes, value);
    return vssnap_wire_write_bytes(writer, bytes, sizeof(bytes));
}


bool vssnap_wire_write_f32(VssnapWireWriter* writer, float value) {
    uint32_t bits = 0;
    memcpy(&bits, &value, sizeof(bits));
    return vssnap_wire_write_u32(writer, bits);
}
bool vssnap_wire_write_f64(VssnapWireWriter* writer, double value) {
    uint64_t bits = 0;
    memcpy(&bits, &value, sizeof(bits));
    return vssnap_wire_write_u64(writer, bits);
}

void vssnap_meta_encode_wire(const VssnapMeta* meta, uint8_t out[VSSNAP_META_WIRE_SIZE]) {
    memset(out, 0, VSSNAP_META_WIRE_SIZE);
    put_u32le(out + 0, meta->schemaMajor);
    put_u32le(out + 4, meta->schemaMinor);
    put_u32le(out + 8, meta->realWidth);
    put_u32le(out + 12, 0);
    put_u64le(out + 16, meta->semanticFeatureFlags);
    put_u64le(out + 24, meta->captureFrame);
    memcpy(out + 32, meta->donorSha256, 32);
}

bool vssnap_meta_decode_wire_ex(const uint8_t* bytes, size_t len, VssnapMeta* out, const char** outReason) {
    if (outReason != NULL) *outReason = NULL;
    if (out == NULL) {
        if (outReason != NULL) *outReason = "META decode output argument is null";
        return false;
    }
    memset(out, 0, sizeof(*out));
    if (bytes == NULL) {
        if (outReason != NULL) *outReason = "META input bytes are null";
        return false;
    }
    if (len != VSSNAP_META_WIRE_SIZE) {
        if (outReason != NULL) *outReason = "META wire payload length mismatch";
        return false;
    }
    if (get_u32le(bytes + 12) != 0) {
        if (outReason != NULL) *outReason = "META reserved0 is nonzero";
        return false;
    }
    out->schemaMajor = get_u32le(bytes + 0);
    out->schemaMinor = get_u32le(bytes + 4);
    out->realWidth = get_u32le(bytes + 8);
    out->semanticFeatureFlags = get_u64le(bytes + 16);
    out->captureFrame = get_u64le(bytes + 24);
    memcpy(out->donorSha256, bytes + 32, 32);
    return true;
}

bool vssnap_meta_decode_wire(const uint8_t* bytes, size_t len, VssnapMeta* out) {
    return vssnap_meta_decode_wire_ex(bytes, len, out, NULL);
}


/* ===[ GRPH wire primitive and whole-chunk codecs ]=== */

static bool valid_utf8(const uint8_t* bytes, size_t len);

static bool grph_valid_gml_stack_type(uint8_t type) {
    return type == VSSNAP_WIRE_GML_TYPE_DOUBLE || type == VSSNAP_WIRE_GML_TYPE_FLOAT ||
        type == VSSNAP_WIRE_GML_TYPE_INT32 || type == VSSNAP_WIRE_GML_TYPE_INT64 ||
        type == VSSNAP_WIRE_GML_TYPE_BOOL || type == VSSNAP_WIRE_GML_TYPE_VARIABLE ||
        type == VSSNAP_WIRE_GML_TYPE_STRING || type == VSSNAP_WIRE_GML_TYPE_INT16;
}

static bool grph_type_can_own_reference(uint8_t type) {
    return type == VSSNAP_WIRE_RVALUE_STRING || type == VSSNAP_WIRE_RVALUE_ARRAY ||
        type == VSSNAP_WIRE_RVALUE_METHOD || type == VSSNAP_WIRE_RVALUE_STRUCT;
}

static uint8_t grph_ref_kind_for_rvalue_type(uint8_t type) {
    switch (type) {
        case VSSNAP_WIRE_RVALUE_ARRAY: return VSSNAP_GRAPH_REF_ARRAY;
        case VSSNAP_WIRE_RVALUE_METHOD: return VSSNAP_GRAPH_REF_METHOD;
        case VSSNAP_WIRE_RVALUE_STRUCT: return VSSNAP_GRAPH_REF_STRUCT;
        default: return VSSNAP_GRAPH_REF_NULL;
    }
}

static bool grph_validate_value_metadata(uint8_t type, uint8_t ownsReference, uint8_t gmlStackType, uint8_t assetRefType) {
    if (type > VSSNAP_WIRE_RVALUE_ASSETREF || ownsReference > 1 ||
        !grph_valid_gml_stack_type(gmlStackType) ||
        assetRefType > VSSNAP_WIRE_ASSET_TYPE_PARTICLESYSTEMINSTANCE) {
        return false;
    }
    if (type == VSSNAP_WIRE_RVALUE_INT32) {
        if (assetRefType != 0 && assetRefType != VSSNAP_WIRE_ASSET_TYPE_INSTANCE) return false;
    } else if (type != VSSNAP_WIRE_RVALUE_ASSETREF && assetRefType != 0) {
        return false;
    }
    if (ownsReference != 0 && !grph_type_can_own_reference(type)) return false;
    return true;
}

static bool grph_validate_string_ref(const VssnapWireRValue* value) {
    if (value->stringStorage == VSSNAP_WIRE_STRING_NULL) {
        return value->stringIndex == VSSNAP_GRAPH_STRING_INDEX_NULL;
    }
    if (value->stringStorage == VSSNAP_WIRE_STRING_INTERNED || value->stringStorage == VSSNAP_WIRE_STRING_DATAWIN_STRG) {
        return value->stringIndex != VSSNAP_GRAPH_STRING_INDEX_NULL;
    }
    return false;
}

static bool grph_validate_object_ref_shape(const VssnapWireRValue* value) {
    if (!grph_type_can_own_reference(value->type) || value->type == VSSNAP_WIRE_RVALUE_STRING) {
        return value->objectRef.kind == VSSNAP_GRAPH_REF_NULL && value->objectRef.id == 0;
    }
    if (value->objectRef.kind == VSSNAP_GRAPH_REF_NULL) {
        return value->objectRef.id == 0 && value->ownsReference == 0;
    }
    return value->objectRef.kind == grph_ref_kind_for_rvalue_type(value->type);
}

bool vssnap_wire_write_graph_ref(VssnapWireWriter* writer, VssnapGraphRef ref) {
    if (!writer || ref.kind > VSSNAP_GRAPH_REF_INSTANCE || (ref.kind == VSSNAP_GRAPH_REF_NULL && ref.id != 0)) {
        if (writer) writer->error = true;
        return false;
    }
    return vssnap_wire_write_u8(writer, ref.kind) && vssnap_wire_write_u32(writer, ref.id);
}

bool vssnap_wire_read_graph_ref(VssnapWireReader* reader, VssnapGraphRef* out) {
    VssnapGraphRef ref = {0};
    if (!vssnap_wire_read_u8(reader, &ref.kind) || !vssnap_wire_read_u32(reader, &ref.id)) return false;
    if (ref.kind > VSSNAP_GRAPH_REF_INSTANCE || (ref.kind == VSSNAP_GRAPH_REF_NULL && ref.id != 0)) {
        if (reader) reader->error = true;
        return false;
    }
    if (out) *out = ref;
    return true;
}

bool vssnap_wire_write_rvalue(VssnapWireWriter* writer, const VssnapWireRValue* value) {
    if (!writer || !value || !grph_validate_value_metadata(value->type, value->ownsReference,
            value->gmlStackType, value->assetRefType) ||
        (value->type == VSSNAP_WIRE_RVALUE_STRING && !grph_validate_string_ref(value)) ||
        !grph_validate_object_ref_shape(value) ||
        (value->type == VSSNAP_WIRE_RVALUE_BOOL && value->int32 != 0 && value->int32 != 1)) {
        if (writer) writer->error = true;
        return false;
    }
    if (!vssnap_wire_write_u8(writer, value->type) ||
        !vssnap_wire_write_u8(writer, value->ownsReference) ||
        !vssnap_wire_write_u8(writer, value->gmlStackType) ||
        !vssnap_wire_write_u8(writer, value->assetRefType)) {
        return false;
    }
    switch (value->type) {
        case VSSNAP_WIRE_RVALUE_UNDEFINED:
            return true;
        case VSSNAP_WIRE_RVALUE_STRING:
            return vssnap_wire_write_u8(writer, value->stringStorage) &&
                vssnap_wire_write_u32(writer, value->stringIndex);
        case VSSNAP_WIRE_RVALUE_INT32:
        case VSSNAP_WIRE_RVALUE_BOOL:
        case VSSNAP_WIRE_RVALUE_ASSETREF:
            return vssnap_wire_write_u32(writer, (uint32_t)value->int32);
        case VSSNAP_WIRE_RVALUE_INT64:
            return vssnap_wire_write_u64(writer, (uint64_t)value->int64);
        case VSSNAP_WIRE_RVALUE_REAL:
            return vssnap_wire_write_f64(writer, value->real);
        case VSSNAP_WIRE_RVALUE_ARRAY:
        case VSSNAP_WIRE_RVALUE_METHOD:
        case VSSNAP_WIRE_RVALUE_STRUCT:
            return vssnap_wire_write_graph_ref(writer, value->objectRef);
        default:
            writer->error = true;
            return false;
    }
}

bool vssnap_wire_read_rvalue(VssnapWireReader* reader, VssnapWireRValue* out) {
    VssnapWireRValue value;
    memset(&value, 0, sizeof(value));
    value.stringIndex = VSSNAP_GRAPH_STRING_INDEX_NULL;
    if (!vssnap_wire_read_u8(reader, &value.type) ||
        !vssnap_wire_read_u8(reader, &value.ownsReference) ||
        !vssnap_wire_read_u8(reader, &value.gmlStackType) ||
        !vssnap_wire_read_u8(reader, &value.assetRefType)) {
        return false;
    }
    if (!grph_validate_value_metadata(value.type, value.ownsReference, value.gmlStackType, value.assetRefType)) {
        if (reader) reader->error = true;
        return false;
    }
    switch (value.type) {
        case VSSNAP_WIRE_RVALUE_UNDEFINED:
            break;
        case VSSNAP_WIRE_RVALUE_STRING:
            if (!vssnap_wire_read_u8(reader, &value.stringStorage) ||
                !vssnap_wire_read_u32(reader, &value.stringIndex)) return false;
            break;
        case VSSNAP_WIRE_RVALUE_INT32:
        case VSSNAP_WIRE_RVALUE_BOOL:
        case VSSNAP_WIRE_RVALUE_ASSETREF: {
            uint32_t bits = 0;
            if (!vssnap_wire_read_u32(reader, &bits)) return false;
            memcpy(&value.int32, &bits, sizeof(bits));
            break;
        }
        case VSSNAP_WIRE_RVALUE_INT64: {
            uint64_t bits = 0;
            if (!vssnap_wire_read_u64(reader, &bits)) return false;
            memcpy(&value.int64, &bits, sizeof(bits));
            break;
        }
        case VSSNAP_WIRE_RVALUE_REAL:
            if (!vssnap_wire_read_f64(reader, &value.real)) return false;
            break;
        case VSSNAP_WIRE_RVALUE_ARRAY:
        case VSSNAP_WIRE_RVALUE_METHOD:
        case VSSNAP_WIRE_RVALUE_STRUCT:
            if (!vssnap_wire_read_graph_ref(reader, &value.objectRef)) return false;
            break;
        default:
            if (reader) reader->error = true;
            return false;
    }
    if ((value.type == VSSNAP_WIRE_RVALUE_BOOL && value.int32 != 0 && value.int32 != 1) ||
        (value.type == VSSNAP_WIRE_RVALUE_STRING && !grph_validate_string_ref(&value)) ||
        !grph_validate_object_ref_shape(&value)) {
        if (reader) reader->error = true;
        return false;
    }
    if (out) *out = value;
    return true;
}

static bool grph_ref_in_bounds(VssnapGraphRef ref, const VssnapGrph* grph) {
    switch (ref.kind) {
        case VSSNAP_GRAPH_REF_NULL: return ref.id == 0;
        case VSSNAP_GRAPH_REF_ARRAY: return ref.id < grph->arrayCount;
        case VSSNAP_GRAPH_REF_METHOD: return ref.id < grph->methodCount;
        case VSSNAP_GRAPH_REF_STRUCT: return ref.id < grph->structCount;
        case VSSNAP_GRAPH_REF_INSTANCE: return ref.id < grph->instanceCount;
        default: return false;
    }
}

static bool grph_validate_rvalue_tables(const VssnapWireRValue* value, const VssnapGrph* grph) {
    if (!grph_validate_value_metadata(value->type, value->ownsReference, value->gmlStackType, value->assetRefType) ||
        !grph_validate_object_ref_shape(value)) return false;
    if (value->type == VSSNAP_WIRE_RVALUE_BOOL && value->int32 != 0 && value->int32 != 1) return false;
    if (value->type == VSSNAP_WIRE_RVALUE_STRING) {
        if (!grph_validate_string_ref(value)) return false;
        if (value->stringStorage == VSSNAP_WIRE_STRING_INTERNED && value->stringIndex >= grph->stringCount) return false;
    }
    if (grph_type_can_own_reference(value->type) && value->type != VSSNAP_WIRE_RVALUE_STRING) {
        return grph_ref_in_bounds(value->objectRef, grph);
    }
    return true;
}

static uint16_t grph_expected_alarm_mask(const int32_t alarm[12]) {
    uint16_t mask = 0;
    for (unsigned i = 0; i < 12; i++) {
        if (alarm[i] > 0) mask = (uint16_t)(mask | (uint16_t)(1u << i));
    }
    return mask;
}

static bool grph_validate_instance_shape(const VssnapWireInstance* inst, bool isStruct, const VssnapGrph* grph) {
    if (!inst) return false;
    if (isStruct) {
        if (inst->objectIndex != VSSNAP_WIRE_STRUCT_OBJECT_INDEX) return false;
        if (inst->staticParent.kind != VSSNAP_GRAPH_REF_NULL &&
            inst->staticParent.kind != VSSNAP_GRAPH_REF_STRUCT) return false;
    } else {
        if (inst->objectIndex < 0) return false;
        if (inst->staticParent.kind != VSSNAP_GRAPH_REF_NULL) return false;
    }
    if (!grph_ref_in_bounds(inst->staticParent, grph)) return false;
    const uint8_t bools[] = {
        inst->pinned, inst->persistent, inst->solid, inst->active, inst->destroyed,
        inst->visible, inst->createEventFired, inst->outsideRoom, inst->mouseOver,
        inst->cleanupEventFired, inst->timelineLoop, inst->timelineRunning
    };
    for (size_t i = 0; i < sizeof(bools); i++) if (bools[i] > 1) return false;
    if (inst->activeAlarmMask != grph_expected_alarm_mask(inst->alarm)) return false;
    int32_t previous = 0;
    for (uint32_t i = 0; i < inst->selfVarCount; i++) {
        int32_t key = inst->selfVars[i].key;
        if (key == -1 || (i != 0 && key <= previous)) return false;
        previous = key;
        if (!grph_validate_rvalue_tables(&inst->selfVars[i].value, grph)) return false;
    }
    return true;
}

static bool grph_validate_arrays_shape(const VssnapGrph* grph) {
    for (uint32_t ai = 0; ai < grph->arrayCount; ai++) {
        const VssnapWireArray* array = &grph->arrays[ai];
        if (array->type != VSSNAP_WIRE_ARRAY_LEGACY && array->type != VSSNAP_WIRE_ARRAY_MODERN) return false;
        if (array->ownerKind != VSSNAP_WIRE_ARRAY_OWNER_NULL && array->ownerKind != VSSNAP_WIRE_ARRAY_OWNER_U64) return false;
        if (array->ownerKind == VSSNAP_WIRE_ARRAY_OWNER_NULL && array->ownerToken != 0) return false;
        if (array->type == VSSNAP_WIRE_ARRAY_LEGACY && array->ownerKind != VSSNAP_WIRE_ARRAY_OWNER_NULL) return false;
        if (array->type == VSSNAP_WIRE_ARRAY_MODERN && array->rowCount != 1) return false;
        if (array->rowCount != 0 && !array->rowLengths) return false;
        uint64_t sum = 0;
        for (uint32_t row = 0; row < array->rowCount; row++) {
            sum += array->rowLengths[row];
            if (sum > UINT64_C(0xffffffff) * UINT64_C(4)) return false;
        }
        if (sum != array->cellCount) return false;
        if (array->cellCount != 0 && !array->cells) return false;
        for (uint64_t cell = 0; cell < array->cellCount; cell++) {
            if (!grph_validate_rvalue_tables(&array->cells[cell], grph)) return false;
        }
    }
    return true;
}

static bool grph_validate_methods_shape(const VssnapGrph* grph) {
    for (uint32_t i = 0; i < grph->methodCount; i++) {
        const VssnapWireMethod* method = &grph->methods[i];
        if (method->kind > VSSNAP_WIRE_METHOD_UNRESOLVED) return false;
        if (method->kind == VSSNAP_WIRE_METHOD_SCRIPT) {
            if (method->codeIndex < 0 || method->nameLength != 0 || method->name != NULL) return false;
        } else {
            if (method->codeIndex != -1 || method->nameLength == 0 || !method->name) return false;
        }
    }
    return true;
}

static bool grph_validate_shape(const VssnapGrph* grph) {
    if (!grph || grph->stringCount > VSSNAP_GRPH_MAX_TABLE_OBJECTS ||
        grph->arrayCount > VSSNAP_GRPH_MAX_TABLE_OBJECTS ||
        grph->methodCount > VSSNAP_GRPH_MAX_TABLE_OBJECTS ||
        grph->structCount > VSSNAP_GRPH_MAX_TABLE_OBJECTS ||
        grph->instanceCount > VSSNAP_GRPH_MAX_TABLE_OBJECTS) return false;
    for (uint32_t i = 0; i < grph->stringCount; i++) {
        if (grph->strings[i].length != 0 && !grph->strings[i].bytes) return false;
    }
    if (!grph_validate_arrays_shape(grph) || !grph_validate_methods_shape(grph)) return false;
    for (uint32_t i = 0; i < grph->structCount; i++) {
        if (!grph_validate_instance_shape(&grph->structs[i], true, grph)) return false;
    }
    for (uint32_t i = 0; i < grph->instanceCount; i++) {
        if (!grph_validate_instance_shape(&grph->instances[i], false, grph)) return false;
    }
    return true;
}

static bool grph_write_instance(VssnapWireWriter* writer, const VssnapWireInstance* inst) {
    if (!vssnap_wire_write_u32(writer, inst->instanceId) ||
        !vssnap_wire_write_u32(writer, (uint32_t)inst->objectIndex) ||
        !vssnap_wire_write_u32(writer, (uint32_t)inst->roomIndex) ||
        !vssnap_wire_write_u8(writer, inst->pinned) ||
        !vssnap_wire_write_u32(writer, (uint32_t)inst->constructorCodeIndex) ||
        !vssnap_wire_write_graph_ref(writer, inst->staticParent)) return false;
    const float firstFloats[] = { inst->x, inst->y, inst->xprevious, inst->yprevious, inst->xstart, inst->ystart };
    for (size_t i = 0; i < sizeof(firstFloats) / sizeof(firstFloats[0]); i++) {
        if (!vssnap_wire_write_f32(writer, firstFloats[i])) return false;
    }
    const uint8_t bools[] = {
        inst->persistent, inst->solid, inst->active, inst->destroyed, inst->visible,
        inst->createEventFired, inst->outsideRoom, inst->mouseOver, inst->cleanupEventFired
    };
    for (size_t i = 0; i < sizeof(bools); i++) {
        if (!vssnap_wire_write_u8(writer, bools[i])) return false;
    }
    if (!vssnap_wire_write_u16(writer, inst->activeAlarmMask) ||
        !vssnap_wire_write_u32(writer, (uint32_t)inst->maskIndex) ||
        !vssnap_wire_write_u32(writer, (uint32_t)inst->spriteIndex)) return false;
    const float imageFloats[] = { inst->imageSpeed, inst->imageIndex, inst->imageXscale, inst->imageYscale, inst->imageAlpha };
    for (size_t i = 0; i < sizeof(imageFloats) / sizeof(imageFloats[0]); i++) {
        if (!vssnap_wire_write_f32(writer, imageFloats[i])) return false;
    }
    if (!vssnap_wire_write_f64(writer, inst->imageAngle) ||
        !vssnap_wire_write_u32(writer, inst->imageBlend) ||
        !vssnap_wire_write_u32(writer, (uint32_t)inst->depth) ||
        !vssnap_wire_write_u32(writer, (uint32_t)inst->layer)) return false;
    const float motionFloats[] = {
        inst->speed, inst->direction, inst->hspeed, inst->vspeed,
        inst->friction, inst->gravity, inst->gravityDirection
    };
    for (size_t i = 0; i < sizeof(motionFloats) / sizeof(motionFloats[0]); i++) {
        if (!vssnap_wire_write_f32(writer, motionFloats[i])) return false;
    }
    for (size_t i = 0; i < 5; i++) {
        if (!vssnap_wire_write_f32(writer, inst->physicsContact[i])) return false;
    }
    if (!vssnap_wire_write_u32(writer, (uint32_t)inst->pathIndex)) return false;
    const float pathFloats[] = { inst->pathPosition, inst->pathPositionPrevious, inst->pathSpeed, inst->pathScale, inst->pathOrientation };
    for (size_t i = 0; i < sizeof(pathFloats) / sizeof(pathFloats[0]); i++) {
        if (!vssnap_wire_write_f32(writer, pathFloats[i])) return false;
    }
    if (!vssnap_wire_write_u32(writer, (uint32_t)inst->pathEndAction) ||
        !vssnap_wire_write_f32(writer, inst->pathXStart) ||
        !vssnap_wire_write_f32(writer, inst->pathYStart)) return false;
    for (size_t i = 0; i < 12; i++) {
        if (!vssnap_wire_write_u32(writer, (uint32_t)inst->alarm[i])) return false;
    }
    if (!vssnap_wire_write_u32(writer, (uint32_t)inst->timelineIndex) ||
        !vssnap_wire_write_f32(writer, inst->timelinePosition) ||
        !vssnap_wire_write_f32(writer, inst->timelineSpeed) ||
        !vssnap_wire_write_u8(writer, inst->timelineLoop) ||
        !vssnap_wire_write_u8(writer, inst->timelineRunning) ||
        !vssnap_wire_write_u32(writer, inst->selfVarCount)) return false;
    for (uint32_t i = 0; i < inst->selfVarCount; i++) {
        if (!vssnap_wire_write_u32(writer, (uint32_t)inst->selfVars[i].key) ||
            !vssnap_wire_write_rvalue(writer, &inst->selfVars[i].value)) return false;
    }
    return !writer->error;
}

bool vssnap_grph_encode_wire(const VssnapGrph* grph, VssnapWireWriter* writer) {
    if (!grph || !writer || writer->error || !grph_validate_shape(grph)) {
        if (writer) writer->error = true;
        return false;
    }
    if (!vssnap_wire_write_u32(writer, grph->stringCount) ||
        !vssnap_wire_write_u32(writer, grph->arrayCount) ||
        !vssnap_wire_write_u32(writer, grph->methodCount) ||
        !vssnap_wire_write_u32(writer, grph->structCount) ||
        !vssnap_wire_write_u32(writer, grph->instanceCount) ||
        !vssnap_wire_write_u32(writer, 0)) return false;
    for (uint32_t i = 0; i < grph->stringCount; i++) {
        const VssnapWireString* string = &grph->strings[i];
        if (!vssnap_wire_write_u32(writer, string->length) ||
            !vssnap_wire_write_bytes(writer, string->bytes, string->length)) return false;
    }
    for (uint32_t ai = 0; ai < grph->arrayCount; ai++) {
        const VssnapWireArray* array = &grph->arrays[ai];
        if (!vssnap_wire_write_u8(writer, array->type) ||
            !vssnap_wire_write_u8(writer, array->ownerKind) ||
            !vssnap_wire_write_u64(writer, array->ownerToken) ||
            !vssnap_wire_write_u32(writer, array->rowCount)) return false;
        for (uint32_t row = 0; row < array->rowCount; row++) {
            if (!vssnap_wire_write_u32(writer, array->rowLengths[row])) return false;
        }
        for (uint64_t cell = 0; cell < array->cellCount; cell++) {
            if (!vssnap_wire_write_rvalue(writer, &array->cells[cell])) return false;
        }
    }
    for (uint32_t mi = 0; mi < grph->methodCount; mi++) {
        const VssnapWireMethod* method = &grph->methods[mi];
        if (!vssnap_wire_write_u8(writer, method->kind) ||
            !vssnap_wire_write_u32(writer, (uint32_t)method->codeIndex) ||
            !vssnap_wire_write_u32(writer, (uint32_t)method->boundInstanceId) ||
            !vssnap_wire_write_u32(writer, method->nameLength) ||
            !vssnap_wire_write_bytes(writer, method->name, method->nameLength)) return false;
    }
    for (uint32_t i = 0; i < grph->structCount; i++) {
        if (!grph_write_instance(writer, &grph->structs[i])) return false;
    }
    for (uint32_t i = 0; i < grph->instanceCount; i++) {
        if (!grph_write_instance(writer, &grph->instances[i])) return false;
    }
    return !writer->error;
}

void vssnap_grph_free(VssnapGrph* grph) {
    if (!grph) return;
    /* Decode failure cleanup uses this on partially initialized logical
     * graphs. A table pointer can legitimately be null while its count is
     * nonzero when the resource fence fires before table allocation. */
    if (grph->strings != NULL)
        for (uint32_t i = 0; i < grph->stringCount; i++) free(grph->strings[i].bytes);
    free(grph->strings);
    if (grph->arrays != NULL) {
        for (uint32_t i = 0; i < grph->arrayCount; i++) {
            free(grph->arrays[i].rowLengths);
            free(grph->arrays[i].cells);
        }
    }
    free(grph->arrays);
    if (grph->methods != NULL)
        for (uint32_t i = 0; i < grph->methodCount; i++) free(grph->methods[i].name);
    free(grph->methods);
    if (grph->structs != NULL)
        for (uint32_t i = 0; i < grph->structCount; i++) free(grph->structs[i].selfVars);
    free(grph->structs);
    if (grph->instances != NULL)
        for (uint32_t i = 0; i < grph->instanceCount; i++) free(grph->instances[i].selfVars);
    free(grph->instances);
    free(grph);
}

typedef struct {
    VssnapWireReader reader;
    uint64_t memoryEstimate;
    bool resourceLimit;
} GrphDecodeContext;

static bool grph_decode_account(GrphDecodeContext* ctx, uint64_t bytes) {
    if (bytes > VSSNAP_GRPH_MAX_DECODE_MEMORY_BYTES - ctx->memoryEstimate) {
        ctx->resourceLimit = true;
        ctx->reader.error = true;
        return false;
    }
    ctx->memoryEstimate += bytes;
    return true;
}

static void* grph_calloc(GrphDecodeContext* ctx, size_t count, size_t size) {
    if (count == 0 || size == 0) return NULL;
    if (size > SIZE_MAX / count || !grph_decode_account(ctx, (uint64_t)count * (uint64_t)size)) return NULL;
    void* out = calloc(count, size);
    if (!out) ctx->reader.error = true;
    return out;
}

static bool grph_read_i32(VssnapWireReader* reader, int32_t* out) {
    uint32_t bits = 0;
    if (!vssnap_wire_read_u32(reader, &bits)) return false;
    memcpy(out, &bits, sizeof(bits));
    return true;
}

static bool grph_read_bool8(VssnapWireReader* reader, uint8_t* out) {
    if (!vssnap_wire_read_u8(reader, out)) return false;
    if (*out > 1) {
        reader->error = true;
        return false;
    }
    return true;
}

static bool grph_read_instance(GrphDecodeContext* ctx, VssnapWireInstance* inst) {
    VssnapWireReader* reader = &ctx->reader;
    memset(inst, 0, sizeof(*inst));
    if (!vssnap_wire_read_u32(reader, &inst->instanceId) ||
        !grph_read_i32(reader, &inst->objectIndex) ||
        !grph_read_i32(reader, &inst->roomIndex) ||
        !grph_read_bool8(reader, &inst->pinned) ||
        !grph_read_i32(reader, &inst->constructorCodeIndex) ||
        !vssnap_wire_read_graph_ref(reader, &inst->staticParent)) return false;
    float* firstFloats[] = { &inst->x, &inst->y, &inst->xprevious, &inst->yprevious, &inst->xstart, &inst->ystart };
    for (size_t i = 0; i < sizeof(firstFloats) / sizeof(firstFloats[0]); i++) {
        if (!vssnap_wire_read_f32(reader, firstFloats[i])) return false;
    }
    uint8_t* bools[] = {
        &inst->persistent, &inst->solid, &inst->active, &inst->destroyed, &inst->visible,
        &inst->createEventFired, &inst->outsideRoom, &inst->mouseOver, &inst->cleanupEventFired
    };
    for (size_t i = 0; i < sizeof(bools) / sizeof(bools[0]); i++) {
        if (!grph_read_bool8(reader, bools[i])) return false;
    }
    if (!vssnap_wire_read_u16(reader, &inst->activeAlarmMask) ||
        !grph_read_i32(reader, &inst->maskIndex) ||
        !grph_read_i32(reader, &inst->spriteIndex)) return false;
    float* imageFloats[] = { &inst->imageSpeed, &inst->imageIndex, &inst->imageXscale, &inst->imageYscale, &inst->imageAlpha };
    for (size_t i = 0; i < sizeof(imageFloats) / sizeof(imageFloats[0]); i++) {
        if (!vssnap_wire_read_f32(reader, imageFloats[i])) return false;
    }
    if (!vssnap_wire_read_f64(reader, &inst->imageAngle) ||
        !vssnap_wire_read_u32(reader, &inst->imageBlend) ||
        !grph_read_i32(reader, &inst->depth) ||
        !grph_read_i32(reader, &inst->layer)) return false;
    float* motionFloats[] = {
        &inst->speed, &inst->direction, &inst->hspeed, &inst->vspeed,
        &inst->friction, &inst->gravity, &inst->gravityDirection
    };
    for (size_t i = 0; i < sizeof(motionFloats) / sizeof(motionFloats[0]); i++) {
        if (!vssnap_wire_read_f32(reader, motionFloats[i])) return false;
    }
    for (size_t i = 0; i < 5; i++) {
        if (!vssnap_wire_read_f32(reader, &inst->physicsContact[i])) return false;
    }
    if (!grph_read_i32(reader, &inst->pathIndex)) return false;
    float* pathFloats[] = { &inst->pathPosition, &inst->pathPositionPrevious, &inst->pathSpeed, &inst->pathScale, &inst->pathOrientation };
    for (size_t i = 0; i < sizeof(pathFloats) / sizeof(pathFloats[0]); i++) {
        if (!vssnap_wire_read_f32(reader, pathFloats[i])) return false;
    }
    if (!grph_read_i32(reader, &inst->pathEndAction) ||
        !vssnap_wire_read_f32(reader, &inst->pathXStart) ||
        !vssnap_wire_read_f32(reader, &inst->pathYStart)) return false;
    for (size_t i = 0; i < 12; i++) {
        if (!grph_read_i32(reader, &inst->alarm[i])) return false;
    }
    if (!grph_read_i32(reader, &inst->timelineIndex) ||
        !vssnap_wire_read_f32(reader, &inst->timelinePosition) ||
        !vssnap_wire_read_f32(reader, &inst->timelineSpeed) ||
        !grph_read_bool8(reader, &inst->timelineLoop) ||
        !grph_read_bool8(reader, &inst->timelineRunning) ||
        !vssnap_wire_read_u32(reader, &inst->selfVarCount)) return false;
    if (inst->selfVarCount > vssnap_wire_remaining(reader) / 8 ||
        !grph_decode_account(ctx, (uint64_t)inst->selfVarCount * 64u)) {
        reader->error = true;
        return false;
    }
    if (inst->selfVarCount != 0) {
        inst->selfVars = (VssnapWireSelfVar*)grph_calloc(ctx, inst->selfVarCount, sizeof(VssnapWireSelfVar));
        if (!inst->selfVars) return false;
    }
    int32_t previous = 0;
    for (uint32_t i = 0; i < inst->selfVarCount; i++) {
        if (!grph_read_i32(reader, &inst->selfVars[i].key)) return false;
        if (inst->selfVars[i].key == -1 || (i != 0 && inst->selfVars[i].key <= previous)) {
            reader->error = true;
            return false;
        }
        previous = inst->selfVars[i].key;
        if (!vssnap_wire_read_rvalue(reader, &inst->selfVars[i].value)) return false;
    }
    return true;
}

bool vssnap_grph_decode_wire_ex(const uint8_t* bytes, size_t len, VssnapGrph** outGrph, const char** outReason) {
    if (outReason != NULL) *outReason = NULL;
    if (!bytes || !outGrph) {
        if (outReason != NULL) *outReason = !outGrph ? "GRPH decode output argument is null" : "GRPH input bytes are null";
        set_error(VSSNAP_ERROR_INVALID_ARGUMENT, "GRPH decode invalid argument");
        return false;
    }
    *outGrph = NULL;
    VssnapGrph* grph = (VssnapGrph*)calloc(1, sizeof(VssnapGrph));
    if (!grph) {
        if (outReason != NULL) *outReason = "GRPH decode allocation failed";
        set_error(VSSNAP_ERROR_OUT_OF_MEMORY, "GRPH allocation failed");
        return false;
    }
    GrphDecodeContext ctx;
    memset(&ctx, 0, sizeof(ctx));
    vssnap_wire_reader_init(&ctx.reader, bytes, len);
    grph_decode_account(&ctx, sizeof(VssnapGrph));

    bool ok = vssnap_wire_read_u32(&ctx.reader, &grph->stringCount) &&
        vssnap_wire_read_u32(&ctx.reader, &grph->arrayCount) &&
        vssnap_wire_read_u32(&ctx.reader, &grph->methodCount) &&
        vssnap_wire_read_u32(&ctx.reader, &grph->structCount) &&
        vssnap_wire_read_u32(&ctx.reader, &grph->instanceCount);
    uint32_t reserved = 0;
    ok = ok && vssnap_wire_read_u32(&ctx.reader, &reserved);
    if (ok && (reserved != 0 || grph->stringCount > VSSNAP_GRPH_MAX_TABLE_OBJECTS ||
        grph->arrayCount > VSSNAP_GRPH_MAX_TABLE_OBJECTS || grph->methodCount > VSSNAP_GRPH_MAX_TABLE_OBJECTS ||
        grph->structCount > VSSNAP_GRPH_MAX_TABLE_OBJECTS || grph->instanceCount > VSSNAP_GRPH_MAX_TABLE_OBJECTS)) {
        ctx.reader.error = true;
        ok = false;
    }
    uint64_t objectCost = ((uint64_t)grph->stringCount + grph->arrayCount + grph->methodCount +
        grph->structCount + grph->instanceCount) * VSSNAP_GRPH_DECODE_OBJECT_COST_BYTES;
    if (ok && !grph_decode_account(&ctx, objectCost)) ok = false;

    if (ok) {
        grph->strings = (VssnapWireString*)grph_calloc(&ctx, grph->stringCount, sizeof(VssnapWireString));
        grph->arrays = (VssnapWireArray*)grph_calloc(&ctx, grph->arrayCount, sizeof(VssnapWireArray));
        grph->methods = (VssnapWireMethod*)grph_calloc(&ctx, grph->methodCount, sizeof(VssnapWireMethod));
        grph->structs = (VssnapWireInstance*)grph_calloc(&ctx, grph->structCount, sizeof(VssnapWireInstance));
        grph->instances = (VssnapWireInstance*)grph_calloc(&ctx, grph->instanceCount, sizeof(VssnapWireInstance));
        if ((grph->stringCount && !grph->strings) || (grph->arrayCount && !grph->arrays) ||
            (grph->methodCount && !grph->methods) || (grph->structCount && !grph->structs) ||
            (grph->instanceCount && !grph->instances)) ok = false;
    }

    for (uint32_t i = 0; ok && i < grph->stringCount; i++) {
        uint32_t length = 0;
        if (!vssnap_wire_read_u32(&ctx.reader, &length) || length > vssnap_wire_remaining(&ctx.reader) ||
            !grph_decode_account(&ctx, (uint64_t)length + 1u)) {
            ok = false;
            break;
        }
        grph->strings[i].length = length;
        grph->strings[i].bytes = (uint8_t*)grph_calloc(&ctx, (size_t)length + 1u, 1);
        if (!grph->strings[i].bytes) { ok = false; break; }
        if (!vssnap_wire_read_bytes(&ctx.reader, grph->strings[i].bytes, length)) { ok = false; break; }
        if (memchr(grph->strings[i].bytes, 0, length) != NULL) {
            ctx.reader.error = true;
            ok = false;
            break;
        }
    }

    for (uint32_t ai = 0; ok && ai < grph->arrayCount; ai++) {
        VssnapWireArray* array = &grph->arrays[ai];
        if (!vssnap_wire_read_u8(&ctx.reader, &array->type) ||
            !vssnap_wire_read_u8(&ctx.reader, &array->ownerKind) ||
            !vssnap_wire_read_u64(&ctx.reader, &array->ownerToken) ||
            !vssnap_wire_read_u32(&ctx.reader, &array->rowCount)) {
            ok = false;
            break;
        }
        if ((array->type != VSSNAP_WIRE_ARRAY_LEGACY && array->type != VSSNAP_WIRE_ARRAY_MODERN) ||
            (array->ownerKind != VSSNAP_WIRE_ARRAY_OWNER_NULL && array->ownerKind != VSSNAP_WIRE_ARRAY_OWNER_U64) ||
            (array->ownerKind == VSSNAP_WIRE_ARRAY_OWNER_NULL && array->ownerToken != 0) ||
            (array->type == VSSNAP_WIRE_ARRAY_LEGACY && array->ownerKind != VSSNAP_WIRE_ARRAY_OWNER_NULL) ||
            (array->type == VSSNAP_WIRE_ARRAY_MODERN && array->rowCount != 1) ||
            array->rowCount > vssnap_wire_remaining(&ctx.reader) / 4) {
            ctx.reader.error = true;
            ok = false;
            break;
        }
        array->rowLengths = (uint32_t*)grph_calloc(&ctx, array->rowCount, sizeof(uint32_t));
        if (array->rowCount != 0 && !array->rowLengths) { ok = false; break; }
        uint64_t totalCells = 0;
        for (uint32_t row = 0; row < array->rowCount; row++) {
            if (!vssnap_wire_read_u32(&ctx.reader, &array->rowLengths[row])) { ok = false; break; }
            totalCells += array->rowLengths[row];
            if (totalCells > UINT64_C(1) << 34) {
                ctx.reader.error = true;
                ctx.resourceLimit = true;
                ok = false;
                break;
            }
        }
        if (!ok) break;
        array->cellCount = totalCells;
        if (totalCells > vssnap_wire_remaining(&ctx.reader) / 4 ||
            !grph_decode_account(&ctx, totalCells * VSSNAP_GRPH_DECODE_CELL_COST_BYTES)) {
            ctx.reader.error = true;
            if (totalCells > VSSNAP_GRPH_MAX_DECODE_MEMORY_BYTES / VSSNAP_GRPH_DECODE_CELL_COST_BYTES) ctx.resourceLimit = true;
            ok = false;
            break;
        }
        array->cells = (VssnapWireRValue*)grph_calloc(&ctx, (size_t)totalCells, sizeof(VssnapWireRValue));
        if (totalCells != 0 && !array->cells) { ok = false; break; }
        for (uint64_t cell = 0; cell < totalCells; cell++) {
            if (!vssnap_wire_read_rvalue(&ctx.reader, &array->cells[cell])) { ok = false; break; }
        }
    }

    for (uint32_t mi = 0; ok && mi < grph->methodCount; mi++) {
        VssnapWireMethod* method = &grph->methods[mi];
        if (!vssnap_wire_read_u8(&ctx.reader, &method->kind) ||
            !grph_read_i32(&ctx.reader, &method->codeIndex) ||
            !grph_read_i32(&ctx.reader, &method->boundInstanceId) ||
            !vssnap_wire_read_u32(&ctx.reader, &method->nameLength)) {
            ok = false;
            break;
        }
        if (method->kind > VSSNAP_WIRE_METHOD_UNRESOLVED ||
            method->nameLength > vssnap_wire_remaining(&ctx.reader) ||
            !grph_decode_account(&ctx, (uint64_t)method->nameLength + 1u)) {
            ctx.reader.error = true;
            ok = false;
            break;
        }
        if (method->nameLength != 0) {
            method->name = (char*)grph_calloc(&ctx, (size_t)method->nameLength + 1u, 1);
            if (!method->name) { ok = false; break; }
            if (!vssnap_wire_read_bytes(&ctx.reader, method->name, method->nameLength)) { ok = false; break; }
            if (memchr(method->name, 0, method->nameLength) != NULL ||
                !valid_utf8((const uint8_t*)method->name, method->nameLength)) {
                ctx.reader.error = true;
                ok = false;
                break;
            }
        }
    }

    for (uint32_t i = 0; ok && i < grph->structCount; i++) {
        if (!grph_read_instance(&ctx, &grph->structs[i])) ok = false;
    }
    for (uint32_t i = 0; ok && i < grph->instanceCount; i++) {
        if (!grph_read_instance(&ctx, &grph->instances[i])) ok = false;
    }

    if (ok && (ctx.reader.error || ctx.reader.pos != len || !grph_validate_shape(grph))) {
        ctx.reader.error = true;
        ok = false;
    }

    if (!ok) {
        const char* reason;
        if (ctx.resourceLimit) reason = "GRPH decode memory/resource limit exceeded";
        else if (ctx.reader.pos != len && !ctx.reader.error) reason = "GRPH trailing bytes";
        else reason = "GRPH wire payload truncated or malformed logical shape";
        if (outReason != NULL) *outReason = reason;
        vssnap_grph_free(grph);
        set_error(ctx.resourceLimit ? VSSNAP_ERROR_GRAPH_RESOURCE_LIMIT : VSSNAP_ERROR_GRAPH_MALFORMED,
            "GRPH decode failed at byte %zu", ctx.reader.pos);
        return false;
    }
    *outGrph = grph;
    return true;
}

bool vssnap_grph_decode_wire(const uint8_t* bytes, size_t len, VssnapGrph** outGrph) {
    return vssnap_grph_decode_wire_ex(bytes, len, outGrph, NULL);
}

/* ===[ INST whole-chunk codec ]=== */

static bool inst_validate_ref_kind(VssnapGraphRef ref, uint8_t kind) {
    return ref.kind == kind;
}

static int inst_compare_bytes(const char* a, uint32_t aLen, const char* b, uint32_t bLen) {
    uint32_t common = aLen < bLen ? aLen : bLen;
    int cmp = common == 0 ? 0 : memcmp(a, b, common);
    if (cmp != 0) return cmp;
    if (aLen < bLen) return -1;
    if (aLen > bLen) return 1;
    return 0;
}

static bool inst_validate_string_shape(const char* bytes, uint32_t length, bool requireNonempty) {
    if (length == 0) return !requireNonempty;
    if (bytes == NULL) return false;
    if (memchr(bytes, 0, length) != NULL) return false;
    return valid_utf8((const uint8_t*)bytes, length);
}

typedef struct {
    const char* bytes;
    uint32_t length;
    uint32_t index;
} InstNameSortEntry;

static int inst_name_sort_compare(const void* lhs, const void* rhs) {
    const InstNameSortEntry* a = (const InstNameSortEntry*)lhs;
    const InstNameSortEntry* b = (const InstNameSortEntry*)rhs;
    int cmp = inst_compare_bytes(a->bytes, a->length, b->bytes, b->length);
    if (cmp != 0) return cmp;
    if (a->index < b->index) return -1;
    if (a->index > b->index) return 1;
    return 0;
}

static bool inst_dynamic_names_unique(const VssnapInst* inst) {
    if (inst->dynamicVarCount < 2) return true;
    InstNameSortEntry* entries = (InstNameSortEntry*)malloc((size_t)inst->dynamicVarCount * sizeof(*entries));
    if (!entries) return false;
    for (uint32_t i = 0; i < inst->dynamicVarCount; i++) {
        entries[i].bytes = inst->dynamicVars[i].name;
        entries[i].length = inst->dynamicVars[i].nameLength;
        entries[i].index = i;
    }
    qsort(entries, inst->dynamicVarCount, sizeof(*entries), inst_name_sort_compare);
    bool unique = true;
    for (uint32_t i = 1; i < inst->dynamicVarCount; i++) {
        if (inst_compare_bytes(entries[i - 1].bytes, entries[i - 1].length,
                               entries[i].bytes, entries[i].length) == 0) {
            unique = false;
            break;
        }
    }
    free(entries);
    return unique;
}

static bool inst_bool_is_valid(uint8_t value) {
    return value <= 1;
}

const char* vssnap_inst_validate_wire_shape(const VssnapInst* inst) {
    if (!inst) return "INST inventory is null";
    if (inst->instanceCount > VSSNAP_INST_MAX_TABLE_OBJECTS) return "instanceCount exceeds table object limit";
    if (inst->structInstanceCount > VSSNAP_INST_MAX_TABLE_OBJECTS) return "structInstanceCount exceeds table object limit";
    if (inst->staticEntryCount > VSSNAP_INST_MAX_TABLE_OBJECTS) return "staticEntryCount exceeds table object limit";
    if (inst->dynamicVarCount > VSSNAP_INST_MAX_TABLE_OBJECTS) return "dynamicVarCount exceeds table object limit";
    if (inst->disabledObjectCount > VSSNAP_INST_MAX_TABLE_OBJECTS) return "disabledObjectCount exceeds table object limit";
    if (inst->instanceCount != 0 && !inst->instances) return "instances table missing for nonzero instanceCount";
    if (inst->structInstanceCount != 0 && !inst->structInstances) return "structInstances table missing for nonzero structInstanceCount";
    if (inst->staticEntryCount != 0 && !inst->staticEntries) return "staticEntries table missing for nonzero staticEntryCount";
    if (inst->dynamicVarCount != 0 && !inst->dynamicVars) return "dynamicVars table missing for nonzero dynamicVarCount";
    if (inst->disabledObjectCount != 0 && !inst->disabledObjects) return "disabledObjects table missing for nonzero disabledObjectCount";

    for (uint32_t i = 0; i < inst->instanceCount; i++) {
        if (!inst_validate_ref_kind(inst->instances[i], VSSNAP_GRAPH_REF_INSTANCE)) {
            return "instances entry kind is not INSTANCE";
        }
    }
    for (uint32_t i = 0; i < inst->structInstanceCount; i++) {
        if (!inst_validate_ref_kind(inst->structInstances[i], VSSNAP_GRAPH_REF_STRUCT)) {
            return "structInstances entry kind is not STRUCT";
        }
    }
    if (!inst_validate_ref_kind(inst->globalScopeInstance, VSSNAP_GRAPH_REF_STRUCT)) {
        return "globalScopeInstance kind is not STRUCT";
    }

    for (uint32_t i = 0; i < inst->staticEntryCount; i++) {
        const VssnapInstStaticEntry* entry = &inst->staticEntries[i];
        if (entry->codeIndex != (int32_t)i) return "staticEntries codeIndex is not contiguous";
        if (!inst_bool_is_valid(entry->staticInitialized)) return "staticInitialized bool payload outside {0,1}";
        if (entry->staticStruct.kind != VSSNAP_GRAPH_REF_NULL && entry->staticStruct.kind != VSSNAP_GRAPH_REF_STRUCT) {
            return "staticStruct ref kind is not NULL or STRUCT";
        }
        if (entry->staticStruct.kind == VSSNAP_GRAPH_REF_NULL && entry->staticStruct.id != 0) {
            return "null staticStruct ref carries nonzero id";
        }
    }

    if (inst->baseDynamicVarID <= 0) return "baseDynamicVarID is not positive";
    if (inst->nextDynamicVarID < inst->baseDynamicVarID) return "nextDynamicVarID is below baseDynamicVarID";
    int32_t previousVarId = -1;
    for (uint32_t i = 0; i < inst->dynamicVarCount; i++) {
        const VssnapInstDynamicVar* var = &inst->dynamicVars[i];
        if (var->varId < inst->baseDynamicVarID || var->varId >= inst->nextDynamicVarID) {
            return "dynamicVars varId outside [baseDynamicVarID,nextDynamicVarID)";
        }
        if (i != 0 && var->varId <= previousVarId) return "dynamicVars are not strictly ascending by varId";
        previousVarId = var->varId;
        if (!inst_validate_string_shape(var->name, var->nameLength, true)) {
            return "dynamicVars name is missing, empty, embedded-NUL, or invalid UTF-8";
        }
    }
    if (!inst_dynamic_names_unique(inst)) return "dynamicVars contains duplicate names";

    for (uint32_t i = 0; i < inst->disabledObjectCount; i++) {
        const VssnapInstDisabledObject* entry = &inst->disabledObjects[i];
        if (!inst_validate_string_shape(entry->key, entry->keyLength, true)) {
            return "disabledObjects key is missing, empty, embedded-NUL, or invalid UTF-8";
        }
        if (i != 0) {
            const VssnapInstDisabledObject* previous = &inst->disabledObjects[i - 1];
            if (inst_compare_bytes(previous->key, previous->keyLength, entry->key, entry->keyLength) >= 0) {
                return "disabledObjects keys are not in strict lexicographic order";
            }
        }
    }

    if (inst->currentArrayOwnerKind != VSSNAP_WIRE_ARRAY_OWNER_NULL &&
        inst->currentArrayOwnerKind != VSSNAP_WIRE_ARRAY_OWNER_U64) {
        return "currentArrayOwnerKind is invalid";
    }
    if (inst->currentArrayOwnerKind == VSSNAP_WIRE_ARRAY_OWNER_NULL && inst->currentArrayOwnerToken != 0) {
        return "null currentArrayOwner carries nonzero token";
    }

#define INST_CHECK_BOOL_FIELD(field) \
    if (!inst_bool_is_valid(inst->field)) return #field " bool payload outside {0,1}"
    INST_CHECK_BOOL_FIELD(actionRelativeFlag);
    INST_CHECK_BOOL_FIELD(paused);
    INST_CHECK_BOOL_FIELD(appSurfaceEnabled);
    INST_CHECK_BOOL_FIELD(appSurfaceAutoDraw);
    INST_CHECK_BOOL_FIELD(usingAppSurface);
    INST_CHECK_BOOL_FIELD(mpPotOnSpot);
    INST_CHECK_BOOL_FIELD(dateTimeLocal);
    INST_CHECK_BOOL_FIELD(collisionCompatibilityMode);
    INST_CHECK_BOOL_FIELD(windowTitlePresent);
    INST_CHECK_BOOL_FIELD(drawEnabled);
    INST_CHECK_BOOL_FIELD(forceDrawDepth);
    INST_CHECK_BOOL_FIELD(applyOffsetForPrimitives);
    INST_CHECK_BOOL_FIELD(debugMode);
    INST_CHECK_BOOL_FIELD(audioOutputSuppressed);
    INST_CHECK_BOOL_FIELD(gameStartFired);
#undef INST_CHECK_BOOL_FIELD

    if (!isfinite(inst->mathEpsilon)) return "mathEpsilon is not finite";
    if (inst->windowTitlePresent) {
        if (!inst_validate_string_shape(inst->windowTitle, inst->windowTitleLength, false)) {
            return "windowTitle is embedded-NUL or invalid UTF-8";
        }
    } else if (inst->windowTitleLength != 0 || inst->windowTitle != NULL) {
        return "absent windowTitle carries nonzero length or non-null bytes";
    }

    bool surfaceStackClosed = false;
    for (size_t i = 0; i < VSSNAP_INST_SURFACE_STACK_LEN; i++) {
        if (inst->surfaceStack[i] == -1) {
            surfaceStackClosed = true;
        } else if (surfaceStackClosed) {
            return "surfaceStack has a hole after -1";
        }
    }

    if (inst->audioOutputSuppressed != 0) return "audioOutputSuppressed invariant is nonzero";
    if (inst->observedRandomizeSeedCount != 0) return "observedRandomizeSeedCount invariant is nonzero";
    if (inst->pendingRoom != -1) return "pendingRoom invariant is not -1";
    return NULL;
}

static bool inst_validate_shape(const VssnapInst* inst) {
    return vssnap_inst_validate_wire_shape(inst) == NULL;
}

static bool inst_write_i32(VssnapWireWriter* writer, int32_t value) {
    return vssnap_wire_write_u32(writer, (uint32_t)value);
}

static bool inst_write_counted_string(VssnapWireWriter* writer, const char* bytes, uint32_t length) {
    return vssnap_wire_write_u32(writer, length) && vssnap_wire_write_bytes(writer, bytes, length);
}

bool vssnap_inst_encode_wire(const VssnapInst* inst, VssnapWireWriter* writer) {
    if (!inst || !writer || writer->error || !inst_validate_shape(inst)) {
        if (writer) writer->error = true;
        return false;
    }
    if (!vssnap_wire_write_u32(writer, inst->instanceCount) ||
        !vssnap_wire_write_u32(writer, inst->structInstanceCount) ||
        !vssnap_wire_write_u32(writer, inst->staticEntryCount) ||
        !vssnap_wire_write_u32(writer, inst->dynamicVarCount) ||
        !vssnap_wire_write_u32(writer, inst->disabledObjectCount) ||
        !vssnap_wire_write_u32(writer, 0)) return false;

    for (uint32_t i = 0; i < inst->instanceCount; i++) {
        if (!vssnap_wire_write_graph_ref(writer, inst->instances[i])) return false;
    }
    for (uint32_t i = 0; i < inst->structInstanceCount; i++) {
        if (!vssnap_wire_write_graph_ref(writer, inst->structInstances[i])) return false;
    }
    if (!vssnap_wire_write_graph_ref(writer, inst->globalScopeInstance)) return false;

    for (uint32_t i = 0; i < inst->staticEntryCount; i++) {
        const VssnapInstStaticEntry* entry = &inst->staticEntries[i];
        if (!inst_write_i32(writer, entry->codeIndex) ||
            !vssnap_wire_write_u8(writer, entry->staticInitialized) ||
            !vssnap_wire_write_graph_ref(writer, entry->staticStruct)) return false;
    }

    if (!inst_write_i32(writer, inst->baseDynamicVarID) ||
        !inst_write_i32(writer, inst->nextDynamicVarID)) return false;
    for (uint32_t i = 0; i < inst->dynamicVarCount; i++) {
        const VssnapInstDynamicVar* var = &inst->dynamicVars[i];
        if (!inst_write_i32(writer, var->varId) || !inst_write_counted_string(writer, var->name, var->nameLength)) return false;
    }
    for (uint32_t i = 0; i < inst->disabledObjectCount; i++) {
        const VssnapInstDisabledObject* entry = &inst->disabledObjects[i];
        if (!inst_write_counted_string(writer, entry->key, entry->keyLength) ||
            !vssnap_wire_write_u32(writer, entry->value)) return false;
    }

    if (!vssnap_wire_write_u8(writer, inst->currentArrayOwnerKind) ||
        !vssnap_wire_write_u64(writer, inst->currentArrayOwnerToken) ||
        !vssnap_wire_write_u8(writer, inst->actionRelativeFlag) ||
        !vssnap_wire_write_u8(writer, inst->paused) ||
        !vssnap_wire_write_u8(writer, inst->appSurfaceEnabled) ||
        !vssnap_wire_write_u8(writer, inst->appSurfaceAutoDraw) ||
        !vssnap_wire_write_u8(writer, inst->usingAppSurface) ||
        !inst_write_i32(writer, inst->applicationWidth) ||
        !inst_write_i32(writer, inst->applicationHeight) ||
        !inst_write_i32(writer, inst->oldApplicationWidth) ||
        !inst_write_i32(writer, inst->oldApplicationHeight) ||
        !vssnap_wire_write_f64(writer, inst->score) ||
        !vssnap_wire_write_f64(writer, inst->lives) ||
        !vssnap_wire_write_f64(writer, inst->health) ||
        !vssnap_wire_write_f64(writer, inst->mpPotMaxrot) ||
        !vssnap_wire_write_f64(writer, inst->mpPotStep) ||
        !vssnap_wire_write_f64(writer, inst->mpPotAhead) ||
        !vssnap_wire_write_u8(writer, inst->mpPotOnSpot) ||
        !vssnap_wire_write_u8(writer, inst->dateTimeLocal) ||
        !vssnap_wire_write_f64(writer, inst->mathEpsilon) ||
        !vssnap_wire_write_u8(writer, inst->collisionCompatibilityMode) ||
        !inst_write_i32(writer, inst->guiWidth) ||
        !inst_write_i32(writer, inst->guiHeight) ||
        !inst_write_i32(writer, inst->currentCursor) ||
        !inst_write_i32(writer, inst->cursorSprite) ||
        !inst_write_i32(writer, inst->cursorSpriteSubimage) ||
        !vssnap_wire_write_u8(writer, inst->windowTitlePresent) ||
        !vssnap_wire_write_u32(writer, inst->windowTitleLength) ||
        !vssnap_wire_write_bytes(writer, inst->windowTitle, inst->windowTitlePresent ? inst->windowTitleLength : 0) ||
        !vssnap_wire_write_u8(writer, inst->drawEnabled) ||
        !vssnap_wire_write_u8(writer, inst->forceDrawDepth) ||
        !inst_write_i32(writer, inst->forcedDepth) ||
        !vssnap_wire_write_u8(writer, inst->applyOffsetForPrimitives)) return false;

    for (size_t i = 0; i < VSSNAP_INST_SURFACE_STACK_LEN; i++) {
        if (!inst_write_i32(writer, inst->surfaceStack[i])) return false;
    }

    if (!inst_write_i32(writer, inst->asyncLoadMapId) ||
        !inst_write_i32(writer, inst->eventDataMapId) ||
        !inst_write_i32(writer, inst->asyncBufferNextRequestId) ||
        !inst_write_i32(writer, inst->xboxAsyncIdCounter) ||
        !inst_write_i32(writer, inst->nextCallLaterId) ||
        !inst_write_i32(writer, inst->osType) ||
        !vssnap_wire_write_u8(writer, inst->debugMode) ||
        !vssnap_wire_write_f32(writer, inst->freeCamPanX) ||
        !vssnap_wire_write_f32(writer, inst->freeCamPanY) ||
        !vssnap_wire_write_f32(writer, inst->freeCamZoom) ||
        !inst_write_i32(writer, inst->applicationSurfaceId) ||
        !vssnap_wire_write_u8(writer, inst->audioOutputSuppressed) ||
        !vssnap_wire_write_u32(writer, inst->observedRandomizeSeedCount) ||
        !vssnap_wire_write_u8(writer, inst->gameStartFired) ||
        !inst_write_i32(writer, inst->frameCount) ||
        !vssnap_wire_write_u32(writer, inst->nextInstanceId) ||
        !inst_write_i32(writer, inst->pendingRoom)) return false;
    return !writer->error;
}

void vssnap_inst_free(VssnapInst* inst) {
    if (!inst) return;
    free(inst->instances);
    free(inst->structInstances);
    free(inst->staticEntries);
    if (inst->dynamicVars) {
        for (uint32_t i = 0; i < inst->dynamicVarCount; i++) free(inst->dynamicVars[i].name);
        free(inst->dynamicVars);
    }
    if (inst->disabledObjects) {
        for (uint32_t i = 0; i < inst->disabledObjectCount; i++) free(inst->disabledObjects[i].key);
        free(inst->disabledObjects);
    }
    free(inst->windowTitle);
    free(inst);
}

typedef struct {
    VssnapWireReader reader;
    uint64_t memoryEstimate;
    bool resourceLimit;
} InstDecodeContext;

static bool inst_decode_account(InstDecodeContext* ctx, uint64_t bytes) {
    if (bytes > VSSNAP_INST_MAX_DECODE_MEMORY_BYTES - ctx->memoryEstimate) {
        ctx->resourceLimit = true;
        ctx->reader.error = true;
        return false;
    }
    ctx->memoryEstimate += bytes;
    return true;
}

static void* inst_calloc(InstDecodeContext* ctx, size_t count, size_t size) {
    if (count == 0 || size == 0) return NULL;
    if (size > SIZE_MAX / count || !inst_decode_account(ctx, (uint64_t)count * (uint64_t)size)) return NULL;
    void* out = calloc(count, size);
    if (!out) ctx->reader.error = true;
    return out;
}

static bool inst_read_bool8(VssnapWireReader* reader, uint8_t* out) {
    if (!vssnap_wire_read_u8(reader, out)) return false;
    if (*out > 1) {
        reader->error = true;
        return false;
    }
    return true;
}

static bool inst_read_counted_string(InstDecodeContext* ctx, uint32_t length, bool requireNonempty, char** out) {
    if ((requireNonempty && length == 0) || length > vssnap_wire_remaining(&ctx->reader) ||
        !inst_decode_account(ctx, (uint64_t)length + 1u)) {
        ctx->reader.error = true;
        return false;
    }
    char* bytes = (char*)inst_calloc(ctx, (size_t)length + 1u, 1);
    if (!bytes) return false;
    if (!vssnap_wire_read_bytes(&ctx->reader, bytes, length)) {
        free(bytes);
        return false;
    }
    if (memchr(bytes, 0, length) != NULL || !valid_utf8((const uint8_t*)bytes, length)) {
        free(bytes);
        ctx->reader.error = true;
        return false;
    }
    *out = bytes;
    return true;
}

bool vssnap_inst_decode_wire_ex(const uint8_t* bytes, size_t len, VssnapInst** outInst, const char** outReason) {
    if (outReason != NULL) *outReason = NULL;
    if (!bytes || !outInst) {
        if (outReason != NULL) *outReason = !outInst ? "INST decode output argument is null" : "INST input bytes are null";
        set_error(VSSNAP_ERROR_INVALID_ARGUMENT, "INST decode invalid argument");
        return false;
    }
    *outInst = NULL;
    VssnapInst* inst = (VssnapInst*)calloc(1, sizeof(VssnapInst));
    if (!inst) {
        if (outReason != NULL) *outReason = "INST decode allocation failed";
        set_error(VSSNAP_ERROR_OUT_OF_MEMORY, "INST allocation failed");
        return false;
    }
    InstDecodeContext ctx;
    memset(&ctx, 0, sizeof(ctx));
    vssnap_wire_reader_init(&ctx.reader, bytes, len);
    inst_decode_account(&ctx, sizeof(VssnapInst));

    uint32_t reserved = 0;
    bool ok = vssnap_wire_read_u32(&ctx.reader, &inst->instanceCount) &&
        vssnap_wire_read_u32(&ctx.reader, &inst->structInstanceCount) &&
        vssnap_wire_read_u32(&ctx.reader, &inst->staticEntryCount) &&
        vssnap_wire_read_u32(&ctx.reader, &inst->dynamicVarCount) &&
        vssnap_wire_read_u32(&ctx.reader, &inst->disabledObjectCount) &&
        vssnap_wire_read_u32(&ctx.reader, &reserved);
    if (ok && (reserved != 0 || inst->instanceCount > VSSNAP_INST_MAX_TABLE_OBJECTS ||
        inst->structInstanceCount > VSSNAP_INST_MAX_TABLE_OBJECTS || inst->staticEntryCount > VSSNAP_INST_MAX_TABLE_OBJECTS ||
        inst->dynamicVarCount > VSSNAP_INST_MAX_TABLE_OBJECTS || inst->disabledObjectCount > VSSNAP_INST_MAX_TABLE_OBJECTS)) {
        ctx.reader.error = true;
        ok = false;
    }
    uint64_t objectCost = ((uint64_t)inst->instanceCount + inst->structInstanceCount + inst->staticEntryCount +
        inst->dynamicVarCount + inst->disabledObjectCount) * VSSNAP_INST_DECODE_OBJECT_COST_BYTES;
    if (ok && !inst_decode_account(&ctx, objectCost)) ok = false;

    if (ok) {
        inst->instances = (VssnapGraphRef*)inst_calloc(&ctx, inst->instanceCount, sizeof(VssnapGraphRef));
        inst->structInstances = (VssnapGraphRef*)inst_calloc(&ctx, inst->structInstanceCount, sizeof(VssnapGraphRef));
        inst->staticEntries = (VssnapInstStaticEntry*)inst_calloc(&ctx, inst->staticEntryCount, sizeof(VssnapInstStaticEntry));
        inst->dynamicVars = (VssnapInstDynamicVar*)inst_calloc(&ctx, inst->dynamicVarCount, sizeof(VssnapInstDynamicVar));
        inst->disabledObjects = (VssnapInstDisabledObject*)inst_calloc(&ctx, inst->disabledObjectCount, sizeof(VssnapInstDisabledObject));
        if ((inst->instanceCount && !inst->instances) || (inst->structInstanceCount && !inst->structInstances) ||
            (inst->staticEntryCount && !inst->staticEntries) || (inst->dynamicVarCount && !inst->dynamicVars) ||
            (inst->disabledObjectCount && !inst->disabledObjects)) ok = false;
    }

    for (uint32_t i = 0; ok && i < inst->instanceCount; i++) {
        if (!vssnap_wire_read_graph_ref(&ctx.reader, &inst->instances[i])) ok = false;
    }
    for (uint32_t i = 0; ok && i < inst->structInstanceCount; i++) {
        if (!vssnap_wire_read_graph_ref(&ctx.reader, &inst->structInstances[i])) ok = false;
    }
    if (ok && !vssnap_wire_read_graph_ref(&ctx.reader, &inst->globalScopeInstance)) ok = false;

    for (uint32_t i = 0; ok && i < inst->staticEntryCount; i++) {
        VssnapInstStaticEntry* entry = &inst->staticEntries[i];
        if (!grph_read_i32(&ctx.reader, &entry->codeIndex) ||
            !inst_read_bool8(&ctx.reader, &entry->staticInitialized) ||
            !vssnap_wire_read_graph_ref(&ctx.reader, &entry->staticStruct)) ok = false;
    }

    if (ok && (!grph_read_i32(&ctx.reader, &inst->baseDynamicVarID) ||
        !grph_read_i32(&ctx.reader, &inst->nextDynamicVarID))) ok = false;
    for (uint32_t i = 0; ok && i < inst->dynamicVarCount; i++) {
        VssnapInstDynamicVar* var = &inst->dynamicVars[i];
        uint32_t nameLength = 0;
        if (!grph_read_i32(&ctx.reader, &var->varId) || !vssnap_wire_read_u32(&ctx.reader, &nameLength)) {
            ok = false;
            break;
        }
        var->nameLength = nameLength;
        if (!inst_read_counted_string(&ctx, nameLength, true, &var->name)) {
            var->nameLength = 0;
            ok = false;
            break;
        }
    }
    for (uint32_t i = 0; ok && i < inst->disabledObjectCount; i++) {
        VssnapInstDisabledObject* entry = &inst->disabledObjects[i];
        uint32_t keyLength = 0;
        if (!vssnap_wire_read_u32(&ctx.reader, &keyLength)) {
            ok = false;
            break;
        }
        entry->keyLength = keyLength;
        if (!inst_read_counted_string(&ctx, keyLength, true, &entry->key) ||
            !vssnap_wire_read_u32(&ctx.reader, &entry->value)) {
            if (!entry->key) entry->keyLength = 0;
            ok = false;
            break;
        }
    }

    if (ok && (!vssnap_wire_read_u8(&ctx.reader, &inst->currentArrayOwnerKind) ||
        !vssnap_wire_read_u64(&ctx.reader, &inst->currentArrayOwnerToken) ||
        !inst_read_bool8(&ctx.reader, &inst->actionRelativeFlag) ||
        !inst_read_bool8(&ctx.reader, &inst->paused) ||
        !inst_read_bool8(&ctx.reader, &inst->appSurfaceEnabled) ||
        !inst_read_bool8(&ctx.reader, &inst->appSurfaceAutoDraw) ||
        !inst_read_bool8(&ctx.reader, &inst->usingAppSurface) ||
        !grph_read_i32(&ctx.reader, &inst->applicationWidth) ||
        !grph_read_i32(&ctx.reader, &inst->applicationHeight) ||
        !grph_read_i32(&ctx.reader, &inst->oldApplicationWidth) ||
        !grph_read_i32(&ctx.reader, &inst->oldApplicationHeight) ||
        !vssnap_wire_read_f64(&ctx.reader, &inst->score) ||
        !vssnap_wire_read_f64(&ctx.reader, &inst->lives) ||
        !vssnap_wire_read_f64(&ctx.reader, &inst->health) ||
        !vssnap_wire_read_f64(&ctx.reader, &inst->mpPotMaxrot) ||
        !vssnap_wire_read_f64(&ctx.reader, &inst->mpPotStep) ||
        !vssnap_wire_read_f64(&ctx.reader, &inst->mpPotAhead) ||
        !inst_read_bool8(&ctx.reader, &inst->mpPotOnSpot) ||
        !inst_read_bool8(&ctx.reader, &inst->dateTimeLocal) ||
        !vssnap_wire_read_f64(&ctx.reader, &inst->mathEpsilon) ||
        !inst_read_bool8(&ctx.reader, &inst->collisionCompatibilityMode) ||
        !grph_read_i32(&ctx.reader, &inst->guiWidth) ||
        !grph_read_i32(&ctx.reader, &inst->guiHeight) ||
        !grph_read_i32(&ctx.reader, &inst->currentCursor) ||
        !grph_read_i32(&ctx.reader, &inst->cursorSprite) ||
        !grph_read_i32(&ctx.reader, &inst->cursorSpriteSubimage) ||
        !inst_read_bool8(&ctx.reader, &inst->windowTitlePresent) ||
        !vssnap_wire_read_u32(&ctx.reader, &inst->windowTitleLength))) ok = false;

    if (ok) {
        if (inst->windowTitleLength > vssnap_wire_remaining(&ctx.reader)) {
            ctx.reader.error = true;
            ok = false;
        } else if (inst->windowTitlePresent) {
            if (!inst_read_counted_string(&ctx, inst->windowTitleLength, false, &inst->windowTitle)) {
                inst->windowTitleLength = 0;
                ok = false;
            }
        } else if (inst->windowTitleLength != 0) {
            ctx.reader.error = true;
            ok = false;
        }
    }

    if (ok && (!inst_read_bool8(&ctx.reader, &inst->drawEnabled) ||
        !inst_read_bool8(&ctx.reader, &inst->forceDrawDepth) ||
        !grph_read_i32(&ctx.reader, &inst->forcedDepth) ||
        !inst_read_bool8(&ctx.reader, &inst->applyOffsetForPrimitives))) ok = false;
    for (size_t i = 0; ok && i < VSSNAP_INST_SURFACE_STACK_LEN; i++) {
        if (!grph_read_i32(&ctx.reader, &inst->surfaceStack[i])) ok = false;
    }
    if (ok && (!grph_read_i32(&ctx.reader, &inst->asyncLoadMapId) ||
        !grph_read_i32(&ctx.reader, &inst->eventDataMapId) ||
        !grph_read_i32(&ctx.reader, &inst->asyncBufferNextRequestId) ||
        !grph_read_i32(&ctx.reader, &inst->xboxAsyncIdCounter) ||
        !grph_read_i32(&ctx.reader, &inst->nextCallLaterId) ||
        !grph_read_i32(&ctx.reader, &inst->osType) ||
        !inst_read_bool8(&ctx.reader, &inst->debugMode) ||
        !vssnap_wire_read_f32(&ctx.reader, &inst->freeCamPanX) ||
        !vssnap_wire_read_f32(&ctx.reader, &inst->freeCamPanY) ||
        !vssnap_wire_read_f32(&ctx.reader, &inst->freeCamZoom) ||
        !grph_read_i32(&ctx.reader, &inst->applicationSurfaceId) ||
        !inst_read_bool8(&ctx.reader, &inst->audioOutputSuppressed) ||
        !vssnap_wire_read_u32(&ctx.reader, &inst->observedRandomizeSeedCount) ||
        !inst_read_bool8(&ctx.reader, &inst->gameStartFired) ||
        !grph_read_i32(&ctx.reader, &inst->frameCount) ||
        !vssnap_wire_read_u32(&ctx.reader, &inst->nextInstanceId) ||
        !grph_read_i32(&ctx.reader, &inst->pendingRoom))) ok = false;

    if (ok && (ctx.reader.error || ctx.reader.pos != len || !inst_validate_shape(inst))) {
        ctx.reader.error = true;
        ok = false;
    }

    if (!ok) {
        const char* shapeReason = vssnap_inst_validate_wire_shape(inst);
        const char* reason;
        if (ctx.resourceLimit) reason = "INST decode memory/resource limit exceeded";
        else if (ctx.reader.pos != len && !ctx.reader.error) reason = "INST trailing bytes";
        else if (shapeReason != NULL && !ctx.reader.error) reason = shapeReason;
        else reason = "INST wire payload truncated or malformed scalar shape";
        if (outReason != NULL) *outReason = reason;
        vssnap_inst_free(inst);
        set_error(ctx.resourceLimit ? VSSNAP_ERROR_INST_RESOURCE_LIMIT : VSSNAP_ERROR_INST_MALFORMED,
            "INST decode failed at byte %zu", ctx.reader.pos);
        return false;
    }
    *outInst = inst;
    return true;
}

bool vssnap_inst_decode_wire(const uint8_t* bytes, size_t len, VssnapInst** outInst) {
    return vssnap_inst_decode_wire_ex(bytes, len, outInst, NULL);
}

bool vssnap_fourcc_is_registered(const char fourcc[4]) {
    static const char registered[][4] = {
        {'M','E','T','A'}, {'T','I','M','E'}, {'I','N','P','T'},
        {'R','O','O','M'}, {'I','N','S','T'}, {'G','R','P','H'},
        {'D','S','C','R'}, {'A','U','D','I'}, {'R','N','D','R'},
        {'S','U','R','F'}, {'F','I','L','E'}, {'V','S','P','C'},
        {'D','I','G','S'}
    };
    if (!fourcc) return false;
    for (size_t i = 0; i < sizeof(registered) / sizeof(registered[0]); i++) {
        if (memcmp(fourcc, registered[i], 4) == 0) return true;
    }
    return false;
}

/* ===[ strict UTF-8 + small JSON reader for the fixed metadata preamble ]=== */

static bool valid_utf8(const uint8_t* bytes, size_t len) {
    size_t i = 0;
    while (i < len) {
        uint8_t c = bytes[i];
        if (c <= 0x7F) {
            i++;
            continue;
        }
        size_t need = 0;
        uint32_t cp = 0;
        if (c >= 0xC2 && c <= 0xDF) {
            need = 1;
            cp = c & 0x1F;
        } else if (c >= 0xE0 && c <= 0xEF) {
            need = 2;
            cp = c & 0x0F;
        } else if (c >= 0xF0 && c <= 0xF4) {
            need = 3;
            cp = c & 0x07;
        } else {
            return false;
        }
        if (i + need >= len) return false;
        for (size_t j = 1; j <= need; j++) {
            if ((bytes[i + j] & 0xC0) != 0x80) return false;
            cp = (cp << 6) | (uint32_t)(bytes[i + j] & 0x3F);
        }
        if ((need == 1 && cp < 0x80) ||
            (need == 2 && cp < 0x800) ||
            (need == 3 && cp < 0x10000) ||
            cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return false;
        i += need + 1;
    }
    return true;
}

typedef struct {
    uint8_t* bytes;
    size_t len;
    size_t cap;
} JsonStringBuf;

static bool json_buf_append(JsonStringBuf* buf, const void* bytes, size_t len) {
    if (len > SIZE_MAX - buf->len - 1) return false;
    size_t needed = buf->len + len + 1;
    if (needed > buf->cap) {
        size_t newCap = buf->cap == 0 ? 64 : buf->cap;
        while (newCap < needed) {
            if (newCap > SIZE_MAX / 2) {
                newCap = needed;
                break;
            }
            newCap *= 2;
        }
        uint8_t* resized = (uint8_t*)realloc(buf->bytes, newCap);
        if (!resized) return false;
        buf->bytes = resized;
        buf->cap = newCap;
    }
    memcpy(buf->bytes + buf->len, bytes, len);
    buf->len += len;
    buf->bytes[buf->len] = 0;
    return true;
}

static bool json_buf_append_byte(JsonStringBuf* buf, uint8_t byte) {
    return json_buf_append(buf, &byte, 1);
}

static bool json_buf_append_codepoint(JsonStringBuf* buf, uint32_t cp) {
    uint8_t out[4];
    size_t len = 0;
    if (cp <= 0x7F) {
        out[len++] = (uint8_t)cp;
    } else if (cp <= 0x7FF) {
        out[len++] = (uint8_t)(0xC0 | (cp >> 6));
        out[len++] = (uint8_t)(0x80 | (cp & 0x3F));
    } else if (cp <= 0xFFFF) {
        if (cp >= 0xD800 && cp <= 0xDFFF) return false;
        out[len++] = (uint8_t)(0xE0 | (cp >> 12));
        out[len++] = (uint8_t)(0x80 | ((cp >> 6) & 0x3F));
        out[len++] = (uint8_t)(0x80 | (cp & 0x3F));
    } else if (cp <= 0x10FFFF) {
        out[len++] = (uint8_t)(0xF0 | (cp >> 18));
        out[len++] = (uint8_t)(0x80 | ((cp >> 12) & 0x3F));
        out[len++] = (uint8_t)(0x80 | ((cp >> 6) & 0x3F));
        out[len++] = (uint8_t)(0x80 | (cp & 0x3F));
    } else {
        return false;
    }
    return json_buf_append(buf, out, len);
}

typedef struct {
    const uint8_t* bytes;
    size_t len;
    size_t pos;
} JsonParser;

static void json_skip_ws(JsonParser* parser) {
    while (parser->pos < parser->len) {
        uint8_t c = parser->bytes[parser->pos];
        if (c != ' ' && c != '\t' && c != '\r' && c != '\n') break;
        parser->pos++;
    }
}

static bool json_consume(JsonParser* parser, uint8_t expected) {
    json_skip_ws(parser);
    if (parser->pos >= parser->len || parser->bytes[parser->pos] != expected) return false;
    parser->pos++;
    return true;
}

static int hex_value(uint8_t c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return c - 'a' + 10;
    if (c >= 'A' && c <= 'F') return c - 'A' + 10;
    return -1;
}

static bool json_parse_string(JsonParser* parser, uint8_t** outBytes, size_t* outLen) {
    *outBytes = NULL;
    *outLen = 0;
    json_skip_ws(parser);
    if (parser->pos >= parser->len || parser->bytes[parser->pos] != '"') return false;
    parser->pos++;
    JsonStringBuf buf = {0};
    while (parser->pos < parser->len) {
        uint8_t c = parser->bytes[parser->pos++];
        if (c == '"') {
            if (!buf.bytes) {
                buf.bytes = (uint8_t*)malloc(1);
                if (!buf.bytes) return false;
                buf.bytes[0] = 0;
                buf.cap = 1;
            }
            *outBytes = buf.bytes;
            *outLen = buf.len;
            return true;
        }
        if (c < 0x20) {
            free(buf.bytes);
            return false;
        }
        if (c != '\\') {
            if (!json_buf_append_byte(&buf, c)) {
                free(buf.bytes);
                return false;
            }
            continue;
        }
        if (parser->pos >= parser->len) {
            free(buf.bytes);
            return false;
        }
        uint8_t escape = parser->bytes[parser->pos++];
        uint8_t simple = 0;
        bool hasSimple = true;
        switch (escape) {
            case '"': simple = '"'; break;
            case '\\': simple = '\\'; break;
            case '/': simple = '/'; break;
            case 'b': simple = '\b'; break;
            case 'f': simple = '\f'; break;
            case 'n': simple = '\n'; break;
            case 'r': simple = '\r'; break;
            case 't': simple = '\t'; break;
            default: hasSimple = false; break;
        }
        if (hasSimple) {
            if (!json_buf_append_byte(&buf, simple)) {
                free(buf.bytes);
                return false;
            }
            continue;
        }
        if (escape != 'u' || parser->pos + 4 > parser->len) {
            free(buf.bytes);
            return false;
        }
        uint32_t cp = 0;
        for (unsigned i = 0; i < 4; i++) {
            int hv = hex_value(parser->bytes[parser->pos + i]);
            if (hv < 0) {
                free(buf.bytes);
                return false;
            }
            cp = (cp << 4) | (uint32_t)hv;
        }
        parser->pos += 4;
        if (cp >= 0xD800 && cp <= 0xDBFF) {
            if (parser->pos + 6 > parser->len || parser->bytes[parser->pos] != '\\' || parser->bytes[parser->pos + 1] != 'u') {
                free(buf.bytes);
                return false;
            }
            uint32_t low = 0;
            for (unsigned i = 0; i < 4; i++) {
                int hv = hex_value(parser->bytes[parser->pos + 2 + i]);
                if (hv < 0) {
                    free(buf.bytes);
                    return false;
                }
                low = (low << 4) | (uint32_t)hv;
            }
            if (low < 0xDC00 || low > 0xDFFF) {
                free(buf.bytes);
                return false;
            }
            parser->pos += 6;
            cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
        } else if (cp >= 0xDC00 && cp <= 0xDFFF) {
            free(buf.bytes);
            return false;
        }
        if (!json_buf_append_codepoint(&buf, cp)) {
            free(buf.bytes);
            return false;
        }
    }
    free(buf.bytes);
    return false;
}

static bool json_scan_number(JsonParser* parser, size_t* end, bool* isUnsignedInteger, uint64_t* integerValue) {
    size_t pos = parser->pos;
    bool negative = false;
    if (pos < parser->len && parser->bytes[pos] == '-') {
        negative = true;
        pos++;
    }
    if (pos >= parser->len) return false;
    if (parser->bytes[pos] == '0') {
        pos++;
    } else if (parser->bytes[pos] >= '1' && parser->bytes[pos] <= '9') {
        while (pos < parser->len && parser->bytes[pos] >= '0' && parser->bytes[pos] <= '9') pos++;
    } else {
        return false;
    }
    bool fractionalOrExponent = false;
    if (pos < parser->len && parser->bytes[pos] == '.') {
        fractionalOrExponent = true;
        pos++;
        if (pos >= parser->len || parser->bytes[pos] < '0' || parser->bytes[pos] > '9') return false;
        while (pos < parser->len && parser->bytes[pos] >= '0' && parser->bytes[pos] <= '9') pos++;
    }
    if (pos < parser->len && (parser->bytes[pos] == 'e' || parser->bytes[pos] == 'E')) {
        fractionalOrExponent = true;
        pos++;
        if (pos < parser->len && (parser->bytes[pos] == '+' || parser->bytes[pos] == '-')) pos++;
        if (pos >= parser->len || parser->bytes[pos] < '0' || parser->bytes[pos] > '9') return false;
        while (pos < parser->len && parser->bytes[pos] >= '0' && parser->bytes[pos] <= '9') pos++;
    }

    *end = pos;
    *isUnsignedInteger = !negative && !fractionalOrExponent;
    if (*isUnsignedInteger) {
        uint64_t value = 0;
        for (size_t i = parser->pos + (negative ? 1 : 0); i < pos; i++) {
            unsigned digit = (unsigned)(parser->bytes[i] - '0');
            if (value > (UINT64_MAX - digit) / 10) return false;
            value = value * 10 + digit;
        }
        *integerValue = value;
    }
    return true;
}

static bool json_parse_u64(JsonParser* parser, uint64_t* out) {
    json_skip_ws(parser);
    size_t end = 0;
    bool isInteger = false;
    uint64_t value = 0;
    if (!json_scan_number(parser, &end, &isInteger, &value) || !isInteger) return false;
    parser->pos = end;
    *out = value;
    return true;
}

static bool json_skip_value(JsonParser* parser, unsigned depth);

static bool json_skip_array(JsonParser* parser, unsigned depth) {
    if (!json_consume(parser, '[')) return false;
    json_skip_ws(parser);
    if (json_consume(parser, ']')) return true;
    while (true) {
        if (!json_skip_value(parser, depth + 1)) return false;
        if (json_consume(parser, ']')) return true;
        if (!json_consume(parser, ',')) return false;
    }
}

static bool json_skip_object(JsonParser* parser, unsigned depth) {
    if (!json_consume(parser, '{')) return false;
    json_skip_ws(parser);
    if (json_consume(parser, '}')) return true;
    while (true) {
        uint8_t* key = NULL;
        size_t keyLen = 0;
        if (!json_parse_string(parser, &key, &keyLen)) return false;
        free(key);
        if (!json_consume(parser, ':')) return false;
        if (!json_skip_value(parser, depth + 1)) return false;
        if (json_consume(parser, '}')) return true;
        if (!json_consume(parser, ',')) return false;
    }
}

static bool json_skip_value(JsonParser* parser, unsigned depth) {
    if (depth > 64) return false;
    json_skip_ws(parser);
    if (parser->pos >= parser->len) return false;
    uint8_t c = parser->bytes[parser->pos];
    if (c == '{') return json_skip_object(parser, depth);
    if (c == '[') return json_skip_array(parser, depth);
    if (c == '"') {
        uint8_t* string = NULL;
        size_t stringLen = 0;
        bool ok = json_parse_string(parser, &string, &stringLen);
        free(string);
        return ok;
    }
    if (c == 't') {
        if (parser->pos + 4 <= parser->len && memcmp(parser->bytes + parser->pos, "true", 4) == 0) {
            parser->pos += 4;
            return true;
        }
        return false;
    }
    if (c == 'f') {
        if (parser->pos + 5 <= parser->len && memcmp(parser->bytes + parser->pos, "false", 5) == 0) {
            parser->pos += 5;
            return true;
        }
        return false;
    }
    if (c == 'n') {
        if (parser->pos + 4 <= parser->len && memcmp(parser->bytes + parser->pos, "null", 4) == 0) {
            parser->pos += 4;
            return true;
        }
        return false;
    }
    size_t end = 0;
    bool integer = false;
    uint64_t value = 0;
    if (!json_scan_number(parser, &end, &integer, &value)) return false;
    parser->pos = end;
    return true;
}

static size_t bounded_strlen(const char* string, size_t cap) {
    size_t len = 0;
    while (len < cap && string[len] != '\0') len++;
    return len;
}

static bool json_copy_metadata_string(uint8_t* bytes, size_t len, char* out, size_t cap) {
    size_t existingCap = cap;
    if (!bytes || len == 0 || len >= existingCap || memchr(bytes, 0, len) != NULL) return false;
    memcpy(out, bytes, len);
    out[len] = '\0';
    return valid_utf8(bytes, len);
}

static bool json_parse_metadata_string(JsonParser* parser, char* out, size_t cap) {
    uint8_t* bytes = NULL;
    size_t len = 0;
    if (!json_parse_string(parser, &bytes, &len)) return false;
    bool ok = json_copy_metadata_string(bytes, len, out, cap);
    free(bytes);
    return ok;
}

static bool json_parse_donor_hash(JsonParser* parser, uint8_t out[32]) {
    uint8_t* bytes = NULL;
    size_t len = 0;
    if (!json_parse_string(parser, &bytes, &len)) return false;
    bool ok = false;
    if (len == 64) {
        ok = true;
        for (unsigned i = 0; i < 32; i++) {
            int hi = hex_value(bytes[i * 2]);
            int lo = hex_value(bytes[i * 2 + 1]);
            if (hi < 0 || lo < 0) {
                ok = false;
                break;
            }
            out[i] = (uint8_t)((hi << 4) | lo);
        }
    }
    free(bytes);
    return ok;
}

typedef struct {
    VssnapMeta meta;
    uint32_t formatVersion;
    uint8_t chunkFourccs[VSSNAP_MAX_CHUNKS][4];
    uint32_t chunkCount;
} JsonHeader;

static bool json_parse_chunks(JsonParser* parser, JsonHeader* header) {
    if (!json_consume(parser, '[')) return false;
    header->chunkCount = 0;
    json_skip_ws(parser);
    if (json_consume(parser, ']')) return true;
    while (true) {
        uint8_t* bytes = NULL;
        size_t len = 0;
        if (!json_parse_string(parser, &bytes, &len)) return false;
        bool ok = len == 4 && header->chunkCount < VSSNAP_MAX_CHUNKS && memchr(bytes, 0, len) == NULL;
        if (ok) {
            memcpy(header->chunkFourccs[header->chunkCount], bytes, 4);
            header->chunkCount++;
        }
        free(bytes);
        if (!ok) return false;
        if (json_consume(parser, ']')) return true;
        if (!json_consume(parser, ',')) return false;
    }
}

static bool key_is(const uint8_t* key, size_t len, const char* literal) {
    size_t literalLen = strlen(literal);
    return len == literalLen && memcmp(key, literal, literalLen) == 0;
}

static bool remember_key(char*** keys, size_t* count, size_t* cap, const uint8_t* key, size_t keyLen) {
    if (memchr(key, 0, keyLen) != NULL) return false;
    for (size_t i = 0; i < *count; i++) {
        if (strlen((*keys)[i]) == keyLen && memcmp((*keys)[i], key, keyLen) == 0) return false;
    }
    if (*count == *cap) {
        size_t newCap = *cap == 0 ? 16 : *cap * 2;
        char** resized = (char**)realloc(*keys, newCap * sizeof(char*));
        if (!resized) return false;
        *keys = resized;
        *cap = newCap;
    }
    char* copy = (char*)malloc(keyLen + 1);
    if (!copy) return false;
    memcpy(copy, key, keyLen);
    copy[keyLen] = '\0';
    (*keys)[(*count)++] = copy;
    return true;
}

static void free_keys(char** keys, size_t count) {
    for (size_t i = 0; i < count; i++) free(keys[i]);
    free(keys);
}

static bool json_parse_header(const uint8_t* bytes, size_t len, JsonHeader* header, bool* rootWasObject) {
    memset(header, 0, sizeof(*header));
    JsonParser parser = {bytes, len, 0};
    json_skip_ws(&parser);
    *rootWasObject = parser.pos < len && parser.bytes[parser.pos] == '{';
    if (!*rootWasObject) return false;

    bool hasFormat = false;
    bool hasSchemaMajor = false;
    bool hasSchemaMinor = false;
    bool hasRealWidth = false;
    bool hasDonor = false;
    bool hasWad = false;
    bool hasEngine = false;
    bool hasFrame = false;
    bool hasLane = false;
    bool hasVisibility = false;
    bool hasFeatureFlags = false;
    bool hasProvenance = false;
    bool hasChunks = false;

    if (!json_consume(&parser, '{')) return false;
    json_skip_ws(&parser);
    char** keys = NULL;
    size_t keyCount = 0;
    size_t keyCap = 0;
    bool ok = true;

    if (!json_consume(&parser, '}')) {
        while (ok) {
            uint8_t* key = NULL;
            size_t keyLen = 0;
            if (!json_parse_string(&parser, &key, &keyLen) ||
                !remember_key(&keys, &keyCount, &keyCap, key, keyLen)) {
                free(key);
                ok = false;
                break;
            }
            if (!json_consume(&parser, ':')) {
                free(key);
                ok = false;
                break;
            }

            uint64_t integer = 0;
            if (key_is(key, keyLen, "format_version")) {
                ok = !hasFormat && json_parse_u64(&parser, &integer) && integer <= UINT32_MAX;
                header->formatVersion = (uint32_t)integer;
                hasFormat = ok;
            } else if (key_is(key, keyLen, "schema_major")) {
                ok = !hasSchemaMajor && json_parse_u64(&parser, &integer) && integer <= UINT32_MAX;
                header->meta.schemaMajor = (uint32_t)integer;
                hasSchemaMajor = ok;
            } else if (key_is(key, keyLen, "schema_minor")) {
                ok = !hasSchemaMinor && json_parse_u64(&parser, &integer) && integer <= UINT32_MAX;
                header->meta.schemaMinor = (uint32_t)integer;
                hasSchemaMinor = ok;
            } else if (key_is(key, keyLen, "real_width")) {
                ok = !hasRealWidth && json_parse_u64(&parser, &integer) && integer <= UINT32_MAX;
                header->meta.realWidth = (uint32_t)integer;
                hasRealWidth = ok;
            } else if (key_is(key, keyLen, "donor_sha256")) {
                ok = !hasDonor && json_parse_donor_hash(&parser, header->meta.donorSha256);
                hasDonor = ok;
            } else if (key_is(key, keyLen, "wad_version")) {
                ok = !hasWad && json_parse_metadata_string(&parser, header->meta.wadVersion, sizeof(header->meta.wadVersion));
                hasWad = ok;
            } else if (key_is(key, keyLen, "engine_commit")) {
                ok = !hasEngine && json_parse_metadata_string(&parser, header->meta.engineCommit, sizeof(header->meta.engineCommit));
                hasEngine = ok;
            } else if (key_is(key, keyLen, "capture_frame")) {
                ok = !hasFrame && json_parse_u64(&parser, &header->meta.captureFrame);
                hasFrame = ok;
            } else if (key_is(key, keyLen, "capture_lane")) {
                ok = !hasLane && json_parse_metadata_string(&parser, header->meta.captureLane, sizeof(header->meta.captureLane));
                hasLane = ok;
            } else if (key_is(key, keyLen, "meta_visibility")) {
                ok = !hasVisibility && json_parse_metadata_string(&parser, header->meta.metaVisibility, sizeof(header->meta.metaVisibility));
                hasVisibility = ok;
            } else if (key_is(key, keyLen, "semantic_feature_flags")) {
                ok = !hasFeatureFlags && json_parse_u64(&parser, &header->meta.semanticFeatureFlags);
                hasFeatureFlags = ok;
            } else if (key_is(key, keyLen, "artifact_provenance")) {
                ok = !hasProvenance && json_parse_metadata_string(&parser, header->meta.artifactProvenance, sizeof(header->meta.artifactProvenance));
                hasProvenance = ok;
            } else if (key_is(key, keyLen, "chunks")) {
                ok = !hasChunks && json_parse_chunks(&parser, header);
                hasChunks = ok;
            } else {
                ok = json_skip_value(&parser, 1);
            }
            free(key);
            if (!ok) break;
            if (json_consume(&parser, '}')) break;
            if (!json_consume(&parser, ',')) {
                ok = false;
                break;
            }
        }
    }

    free_keys(keys, keyCount);
    json_skip_ws(&parser);
    if (!ok || parser.pos != parser.len) return false;
    if (!hasFormat || !hasSchemaMajor || !hasSchemaMinor || !hasRealWidth || !hasDonor || !hasWad ||
        !hasEngine || !hasFrame || !hasLane || !hasVisibility || !hasFeatureFlags || !hasProvenance || !hasChunks) return false;
    if (header->formatVersion != 1) return false;
    return true;
}

/* ===[ JSON writer helpers ]=== */

static bool append_bytes(VssnapWireWriter* out, const void* bytes, size_t len) {
    return vssnap_wire_write_bytes(out, bytes, len);
}

static bool append_cstr(VssnapWireWriter* out, const char* string) {
    return append_bytes(out, string, strlen(string));
}

static bool append_format_u32(VssnapWireWriter* out, uint32_t value) {
    char tmp[16];
    int len = snprintf(tmp, sizeof(tmp), "%u", value);
    return len > 0 && append_bytes(out, tmp, (size_t)len);
}

static bool append_format_u64(VssnapWireWriter* out, uint64_t value) {
    char tmp[32];
    int len = snprintf(tmp, sizeof(tmp), "%llu", (unsigned long long)value);
    return len > 0 && append_bytes(out, tmp, (size_t)len);
}

static bool append_json_string(VssnapWireWriter* out, const char* string) {
    if (!append_cstr(out, "\"")) return false;
    const uint8_t* p = (const uint8_t*)string;
    while (*p) {
        uint8_t c = *p++;
        char escaped[8];
        const char* text = NULL;
        switch (c) {
            case '"': text = "\\\""; break;
            case '\\': text = "\\\\"; break;
            case '\b': text = "\\b"; break;
            case '\f': text = "\\f"; break;
            case '\n': text = "\\n"; break;
            case '\r': text = "\\r"; break;
            case '\t': text = "\\t"; break;
            default: break;
        }
        if (text) {
            if (!append_cstr(out, text)) return false;
        } else if (c < 0x20) {
            int len = snprintf(escaped, sizeof(escaped), "\\u%04x", c);
            if (len != 6 || !append_bytes(out, escaped, (size_t)len)) return false;
        } else {
            if (!append_bytes(out, &c, 1)) return false;
        }
    }
    return append_cstr(out, "\"");
}

/* ===[ writer ]=== */

typedef struct {
    VssnapChunkInfo info;
    uint8_t* payload;
} VssnapWriterChunk;

struct VssnapWriter {
    char* path;
    VssnapMeta meta;
    VssnapWriterChunk* chunks;
    size_t chunkCount;
    size_t chunkCap;
};

static char* copy_cstr(const char* string) {
    size_t len = strlen(string) + 1;
    char* copy = (char*)malloc(len);
    if (copy) memcpy(copy, string, len);
    return copy;
}

static bool meta_string_valid(const char* string, size_t cap) {
    size_t len = bounded_strlen(string, cap);
    return len > 0 && len < cap && valid_utf8((const uint8_t*)string, len);
}

static bool meta_visibility_valid(const char* string, size_t cap) {
    static const char expected[] = "invisible";
    if (!string) return false;
    size_t len = bounded_strlen(string, cap);
    return len == sizeof(expected) - 1 && memcmp(string, expected, len) == 0;
}

static bool semantic_schema_compatible(uint32_t major, uint32_t minor) {
    return major == VSSNAP_SCHEMA_MAJOR && minor <= VSSNAP_SCHEMA_MINOR;
}

static VssnapError validate_meta_for_write(const VssnapMeta* meta) {
    if (!meta) return VSSNAP_ERROR_INVALID_ARGUMENT;
    if (!semantic_schema_compatible(meta->schemaMajor, meta->schemaMinor)) return VSSNAP_ERROR_INVALID_ARGUMENT;
    if (meta->realWidth != VSSNAP_REAL_WIDTH_DESKTOP) return VSSNAP_ERROR_INVALID_ARGUMENT;
    bool stringsValid = meta_string_valid(meta->engineCommit, sizeof(meta->engineCommit)) &&
        meta_string_valid(meta->wadVersion, sizeof(meta->wadVersion)) &&
        meta_string_valid(meta->captureLane, sizeof(meta->captureLane)) &&
        meta_string_valid(meta->metaVisibility, sizeof(meta->metaVisibility)) &&
        meta_string_valid(meta->artifactProvenance, sizeof(meta->artifactProvenance));
    if (!stringsValid) return VSSNAP_ERROR_INVALID_ARGUMENT;
    if (!meta_visibility_valid(meta->metaVisibility, sizeof(meta->metaVisibility))) {
        return VSSNAP_ERROR_INVALID_META_VISIBILITY;
    }
    return VSSNAP_OK;
}

static void free_writer_chunks(VssnapWriter* writer) {
    if (!writer) return;
    for (size_t i = 0; i < writer->chunkCount; i++) free(writer->chunks[i].payload);
    free(writer->chunks);
    writer->chunks = NULL;
    writer->chunkCount = 0;
    writer->chunkCap = 0;
}

static VssnapError writer_append_chunk(VssnapWriter* writer, const char fourcc[4], uint32_t schemaVersion,
                                       const void* bytes, size_t len, bool forceUncompressed) {
    if (!writer || !fourcc || (!bytes && len != 0)) {
        return set_error(VSSNAP_ERROR_INVALID_ARGUMENT, "writer chunk argument is null");
    }
    if (!vssnap_fourcc_is_registered(fourcc)) {
        return set_error(VSSNAP_ERROR_UNKNOWN_CHUNK, "cannot write unregistered chunk %.4s", fourcc);
    }
    if (schemaVersion != VSSNAP_CHUNK_SCHEMA_VERSION) {
        return set_error(VSSNAP_ERROR_UNKNOWN_CHUNK_VERSION, "cannot write %.4s schema version %u", fourcc, schemaVersion);
    }
    if ((uint64_t)len > VSSNAP_MAX_CHUNK_UNCOMPRESSED_BYTES) {
        return set_error(VSSNAP_ERROR_CHUNK_TOO_LARGE, "chunk %.4s exceeds uncompressed cap", fourcc);
    }
    if (writer->chunkCount >= VSSNAP_MAX_CHUNKS) {
        return set_error(VSSNAP_ERROR_TOO_MANY_CHUNKS, "writer chunk count exceeds %u", VSSNAP_MAX_CHUNKS);
    }
    for (size_t i = 0; i < writer->chunkCount; i++) {
        if (memcmp(writer->chunks[i].info.fourcc, fourcc, 4) == 0) {
            return set_error(VSSNAP_ERROR_DUPLICATE_CHUNK, "duplicate chunk %.4s", fourcc);
        }
    }

    uint8_t* stored = NULL;
    size_t storedLen = 0;
    uint32_t flags = 0;
    if (len != 0) {
        stored = (uint8_t*)malloc(len);
        if (!stored) return set_error(VSSNAP_ERROR_OUT_OF_MEMORY, "out of memory copying %.4s", fourcc);
        memcpy(stored, bytes, len);
        storedLen = len;
    }

    if (!forceUncompressed && len >= VSSNAP_COMPRESSION_THRESHOLD) {
        mz_ulong bound = mz_compressBound((mz_ulong)len);
        uint8_t* compressed = (uint8_t*)malloc((size_t)bound);
        if (!compressed) {
            free(stored);
            return set_error(VSSNAP_ERROR_OUT_OF_MEMORY, "out of memory compressing %.4s", fourcc);
        }
        mz_ulong compressedLen = bound;
        int zrc = mz_compress2(compressed, &compressedLen, (const unsigned char*)bytes, (mz_ulong)len, MZ_DEFAULT_COMPRESSION);
        if (zrc != MZ_OK) {
            free(compressed);
            free(stored);
            return set_error(VSSNAP_ERROR_WRITE_FAILED, "deflate failed for %.4s: %d", fourcc, zrc);
        }
        if ((size_t)compressedLen < len) {
            free(stored);
            stored = compressed;
            storedLen = (size_t)compressedLen;
            flags = VSSNAP_CHUNK_FLAG_DEFLATE;
        } else {
            free(compressed);
        }
    }

    if (writer->chunkCount == writer->chunkCap) {
        size_t newCap = writer->chunkCap == 0 ? 8 : writer->chunkCap * 2;
        VssnapWriterChunk* resized = (VssnapWriterChunk*)realloc(writer->chunks, newCap * sizeof(VssnapWriterChunk));
        if (!resized) {
            free(stored);
            return set_error(VSSNAP_ERROR_OUT_OF_MEMORY, "out of memory growing writer chunks");
        }
        writer->chunks = resized;
        writer->chunkCap = newCap;
    }

    VssnapWriterChunk* chunk = &writer->chunks[writer->chunkCount++];
    memset(chunk, 0, sizeof(*chunk));
    memcpy(chunk->info.fourcc, fourcc, 4);
    chunk->info.schemaVersion = schemaVersion;
    chunk->info.flags = flags;
    chunk->info.uncompressedSize = (uint64_t)len;
    chunk->info.compressedSize = (uint64_t)storedLen;
    sha256(bytes, len, chunk->info.sha256);
    chunk->payload = stored;
    return VSSNAP_OK;
}

VssnapWriter* vssnap_writer_create(const char* path, const VssnapMeta* meta) {
    clear_error();
    if (!path || path[0] == '\0') {
        set_error(VSSNAP_ERROR_INVALID_ARGUMENT, "writer path is empty");
        return NULL;
    }
    VssnapError metaError = validate_meta_for_write(meta);
    if (metaError != VSSNAP_OK) {
        if (metaError == VSSNAP_ERROR_INVALID_META_VISIBILITY) {
            set_error(metaError, "meta_visibility must be \"invisible\"");
        } else {
            set_error(metaError, "VssnapMeta is incomplete or not this schema/real-width");
        }
        return NULL;
    }
    VssnapWriter* writer = (VssnapWriter*)calloc(1, sizeof(VssnapWriter));
    if (!writer) {
        set_error(VSSNAP_ERROR_OUT_OF_MEMORY, "out of memory creating writer");
        return NULL;
    }
    writer->path = copy_cstr(path);
    if (!writer->path) {
        free(writer);
        set_error(VSSNAP_ERROR_OUT_OF_MEMORY, "out of memory copying writer path");
        return NULL;
    }
    writer->meta = *meta;

    uint8_t metaWire[VSSNAP_META_WIRE_SIZE];
    vssnap_meta_encode_wire(meta, metaWire);
    if (writer_append_chunk(writer, "META", VSSNAP_CHUNK_SCHEMA_VERSION, metaWire, sizeof(metaWire), true) != VSSNAP_OK) {
        vssnap_writer_free(writer);
        return NULL;
    }
    return writer;
}

VssnapError vssnap_writer_add_chunk(VssnapWriter* writer, const char fourcc[4], uint32_t schemaVersion,
                                    const void* bytes, size_t len) {
    clear_error();
    if (fourcc && memcmp(fourcc, "META", 4) == 0) {
        return set_error(VSSNAP_ERROR_DUPLICATE_CHUNK, "META is emitted automatically from VssnapMeta");
    }
    return writer_append_chunk(writer, fourcc, schemaVersion, bytes, len, false);
}

static bool build_header_json(const VssnapWriter* writer, VssnapWireWriter* out) {
    char donorHex[65];
    static const char hex[] = "0123456789abcdef";
    for (unsigned i = 0; i < 32; i++) {
        donorHex[i * 2] = hex[writer->meta.donorSha256[i] >> 4];
        donorHex[i * 2 + 1] = hex[writer->meta.donorSha256[i] & 15];
    }
    donorHex[64] = '\0';

    bool ok = true;
    ok = ok && append_cstr(out, "{\"format_version\":");
    ok = ok && append_format_u32(out, 1);
    ok = ok && append_cstr(out, ",\"schema_major\":");
    ok = ok && append_format_u32(out, writer->meta.schemaMajor);
    ok = ok && append_cstr(out, ",\"schema_minor\":");
    ok = ok && append_format_u32(out, writer->meta.schemaMinor);
    ok = ok && append_cstr(out, ",\"engine_commit\":");
    ok = ok && append_json_string(out, writer->meta.engineCommit);
    ok = ok && append_cstr(out, ",\"donor_sha256\":");
    ok = ok && append_json_string(out, donorHex);
    ok = ok && append_cstr(out, ",\"wad_version\":");
    ok = ok && append_json_string(out, writer->meta.wadVersion);
    ok = ok && append_cstr(out, ",\"real_width\":");
    ok = ok && append_format_u32(out, writer->meta.realWidth);
    ok = ok && append_cstr(out, ",\"capture_frame\":");
    ok = ok && append_format_u64(out, writer->meta.captureFrame);
    ok = ok && append_cstr(out, ",\"capture_lane\":");
    ok = ok && append_json_string(out, writer->meta.captureLane);
    ok = ok && append_cstr(out, ",\"meta_visibility\":");
    ok = ok && append_json_string(out, writer->meta.metaVisibility);
    ok = ok && append_cstr(out, ",\"semantic_feature_flags\":");
    ok = ok && append_format_u64(out, writer->meta.semanticFeatureFlags);
    ok = ok && append_cstr(out, ",\"artifact_provenance\":");
    ok = ok && append_json_string(out, writer->meta.artifactProvenance);
    ok = ok && append_cstr(out, ",\"chunks\":[");
    for (size_t i = 0; ok && i < writer->chunkCount; i++) {
        if (i != 0) ok = append_cstr(out, ",");
        char fourccString[5] = {0};
        memcpy(fourccString, writer->chunks[i].info.fourcc, 4);
        ok = ok && append_json_string(out, fourccString);
    }
    ok = ok && append_cstr(out, "]}");
    return ok && !out->error;
}

static bool write_all(FILE* file, const void* bytes, size_t len) {
    return len == 0 || fwrite(bytes, 1, len, file) == len;
}

static bool write_u32_file(FILE* file, uint32_t value) {
    uint8_t bytes[4];
    put_u32le(bytes, value);
    return write_all(file, bytes, sizeof(bytes));
}

static bool write_u64_file(FILE* file, uint64_t value) {
    uint8_t bytes[8];
    put_u64le(bytes, value);
    return write_all(file, bytes, sizeof(bytes));
}

#if VSSNAP_POSIX_WRITER
static FILE* open_unique_temp(const char* targetPath, char** outTempPath) {
    size_t len = strlen(targetPath) + 32;
    char* tempPath = (char*)malloc(len);
    if (!tempPath) return NULL;
    snprintf(tempPath, len, "%s.vssnap-tmp.XXXXXX", targetPath);
    int fd = mkstemp(tempPath);
    if (fd < 0) {
        free(tempPath);
        return NULL;
    }
    FILE* file = fdopen(fd, "wb");
    if (!file) {
        close(fd);
        unlink(tempPath);
        free(tempPath);
        return NULL;
    }
    *outTempPath = tempPath;
    return file;
}

static bool fsync_parent_dir(const char* path) {
    /* This branch is POSIX-only; backslash is an ordinary filename byte there,
     * not a directory separator. */
    const char* slash = strrchr(path, '/');
    char* parent = NULL;
    if (!slash) {
        parent = copy_cstr(".");
    } else if (slash == path) {
        parent = copy_cstr("/");
    } else {
        size_t len = (size_t)(slash - path);
        parent = (char*)malloc(len + 1);
        if (parent) {
            memcpy(parent, path, len);
            parent[len] = '\0';
        }
    }
    if (!parent) return false;
#ifdef O_DIRECTORY
    int fd = open(parent, O_RDONLY | O_DIRECTORY);
#else
    int fd = open(parent, O_RDONLY);
#endif
    free(parent);
    if (fd < 0) return false;
    bool ok = fsync(fd) == 0;
    if (close(fd) != 0) ok = false;
    return ok;
}
#else
static FILE* open_unique_temp(const char* targetPath, char** outTempPath) {
    /* Non-POSIX portability fallback: no atomic O_EXCL/mkstemp is assumed.
     * Use a PID when the platform exposes one plus a process-local sequence,
     * and avoid overwriting an existing temp name. POSIX platforms take the
     * mkstemp path above; this branch is deliberately best-effort. */
    static unsigned fallbackCounter = 0;
    size_t len = strlen(targetPath) + 96;
    char* tempPath = (char*)malloc(len);
    if (!tempPath) return NULL;
#if defined(_WIN32)
    unsigned long pid = (unsigned long)_getpid();
#else
    unsigned long pid = (unsigned long)(uintptr_t)&fallbackCounter;
#endif
    for (unsigned attempt = 0; attempt < 100; attempt++) {
        fallbackCounter++;
        snprintf(tempPath, len, "%s.vssnap-tmp.%lu.%lu.%u", targetPath, pid, (unsigned long)time(NULL), fallbackCounter);
        FILE* existing = fopen(tempPath, "rb");
        if (existing) {
            fclose(existing);
            continue;
        }
        FILE* file = fopen(tempPath, "wb");
        if (file) {
            *outTempPath = tempPath;
            return file;
        }
    }
    free(tempPath);
    return NULL;
}
#endif

static bool commit_rename(const char* tempPath, const char* targetPath) {
#if defined(_WIN32)
    return MoveFileExA(tempPath, targetPath, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != 0;
#else
    return rename(tempPath, targetPath) == 0;
#endif
}

VssnapError vssnap_writer_commit(VssnapWriter* writer) {
    clear_error();
    if (!writer || writer->chunkCount == 0 || writer->chunkCount > VSSNAP_MAX_CHUNKS) {
        return set_error(VSSNAP_ERROR_INVALID_ARGUMENT, "writer is missing or has an invalid chunk count");
    }

    VssnapWireWriter header = {0};
    vssnap_wire_writer_init(&header);
    if (!build_header_json(writer, &header) || header.len == 0 || header.len > VSSNAP_MAX_HEADER_BYTES) {
        vssnap_wire_writer_free(&header);
        return set_error(VSSNAP_ERROR_WRITE_FAILED, "could not build canonical JSON header");
    }

    uint64_t directoryBytes = (uint64_t)writer->chunkCount * VSSNAP_DIRECTORY_ENTRY_SIZE;
    uint64_t payloadOffset = VSSNAP_MAGIC_SIZE + 4u + (uint64_t)header.len + 4u + directoryBytes;
    uint64_t runningOffset = payloadOffset;
    for (size_t i = 0; i < writer->chunkCount; i++) {
        writer->chunks[i].info.offset = runningOffset;
        if (UINT64_MAX - runningOffset < writer->chunks[i].info.compressedSize) {
            vssnap_wire_writer_free(&header);
            return set_error(VSSNAP_ERROR_DIRECTORY_OVERFLOW, "writer offset overflow");
        }
        runningOffset += writer->chunks[i].info.compressedSize;
    }

    char* tempPath = NULL;
    FILE* file = open_unique_temp(writer->path, &tempPath);
    if (!file) {
        vssnap_wire_writer_free(&header);
        return set_error(VSSNAP_ERROR_IO, "could not create unique temp file for %s", writer->path);
    }

    bool ok = true;
    ok = ok && write_all(file, "VSSNAP1\0", VSSNAP_MAGIC_SIZE);
    ok = ok && write_u32_file(file, (uint32_t)header.len);
    ok = ok && write_all(file, header.bytes, header.len);
    ok = ok && write_u32_file(file, (uint32_t)writer->chunkCount);

    for (size_t i = 0; ok && i < writer->chunkCount; i++) {
        const VssnapChunkInfo* info = &writer->chunks[i].info;
        ok = ok && write_all(file, info->fourcc, 4);
        ok = ok && write_u32_file(file, info->schemaVersion);
        ok = ok && write_u32_file(file, info->flags);
        ok = ok && write_u64_file(file, info->uncompressedSize);
        ok = ok && write_u64_file(file, info->compressedSize);
        ok = ok && write_all(file, info->sha256, 32);
        ok = ok && write_u64_file(file, info->offset);
    }
    for (size_t i = 0; ok && i < writer->chunkCount; i++) {
        ok = ok && write_all(file, writer->chunks[i].payload, (size_t)writer->chunks[i].info.compressedSize);
    }

    if (ok && fflush(file) != 0) ok = false;
#if VSSNAP_POSIX_WRITER
    if (ok && fsync(fileno(file)) != 0) ok = false;
#endif
    if (fclose(file) != 0) ok = false;
    vssnap_wire_writer_free(&header);

    if (!ok) {
        remove(tempPath);
        free(tempPath);
        return set_error(VSSNAP_ERROR_WRITE_FAILED, "write/fsync failed for %s", writer->path);
    }

    if (!commit_rename(tempPath, writer->path)) {
        remove(tempPath);
        free(tempPath);
        return set_error(VSSNAP_ERROR_RENAME_FAILED, "atomic rename failed for %s", writer->path);
    }
    free(tempPath);

#if VSSNAP_POSIX_WRITER
    if (!fsync_parent_dir(writer->path)) {
        return set_error(VSSNAP_ERROR_IO, "parent directory fsync failed for %s", writer->path);
    }
#endif
    return VSSNAP_OK;
}

void vssnap_writer_free(VssnapWriter* writer) {
    if (!writer) return;
    free_writer_chunks(writer);
    free(writer->path);
    free(writer);
}

/* ===[ reader ]=== */

struct VssnapReader {
    FILE* file;
    VssnapMeta meta;
    VssnapChunkInfo* chunks;
    uint32_t chunkCount;
};

static bool seek_read(FILE* file, uint64_t offset, void* out, size_t len) {
    if (offset > (uint64_t)LONG_MAX) return false;
    if (fseek(file, (long)offset, SEEK_SET) != 0) return false;
    return len == 0 || fread(out, 1, len, file) == len;
}

static bool read_exact(FILE* file, void* out, size_t len) {
    return len == 0 || fread(out, 1, len, file) == len;
}

static int find_chunk_index(const VssnapChunkInfo* chunks, uint32_t count, const char fourcc[4]) {
    for (uint32_t i = 0; i < count; i++) {
        if (memcmp(chunks[i].fourcc, fourcc, 4) == 0) return (int)i;
    }
    return -1;
}

static VssnapError read_chunk_payload(FILE* file, const VssnapChunkInfo* info, uint8_t** outBytes, size_t* outLen) {
    *outBytes = NULL;
    *outLen = 0;
    if ((uint64_t)info->compressedSize > SIZE_MAX || (uint64_t)info->uncompressedSize > SIZE_MAX) {
        return set_error(VSSNAP_ERROR_CHUNK_TOO_LARGE, "chunk %.4s size does not fit memory", info->fourcc);
    }
    size_t compressedLen = (size_t)info->compressedSize;
    size_t uncompressedLen = (size_t)info->uncompressedSize;
    uint8_t* compressed = NULL;
    if (compressedLen != 0) {
        compressed = (uint8_t*)malloc(compressedLen);
        if (!compressed) return set_error(VSSNAP_ERROR_OUT_OF_MEMORY, "out of memory reading compressed %.4s", info->fourcc);
        if (!seek_read(file, info->offset, compressed, compressedLen)) {
            free(compressed);
            return set_error(VSSNAP_ERROR_IO, "could not read payload for %.4s", info->fourcc);
        }
    }

    uint8_t* uncompressed = NULL;
    if ((info->flags & VSSNAP_CHUNK_FLAG_DEFLATE) != 0) {
        if (compressedLen == 0) {
            free(compressed);
            return set_error(VSSNAP_ERROR_DEFLATE_TRUNCATED, "deflate stream for %.4s is empty", info->fourcc);
        }
        /* Inflate with the streaming API into uncompressed_size + 1 bytes.
         * The extra byte preserves the deflate-bomb fence while distinguishing
         * a stream whose valid output exceeds the declared size (a size
         * mismatch) from a stream that truly ends early (truncation). */
        size_t inflateCapacity = uncompressedLen + 1;
        uncompressed = (uint8_t*)malloc(inflateCapacity);
        if (!uncompressed) {
            free(compressed);
            return set_error(VSSNAP_ERROR_OUT_OF_MEMORY, "out of memory inflating %.4s", info->fourcc);
        }

        mz_stream stream;
        memset(&stream, 0, sizeof(stream));
        if (mz_inflateInit(&stream) != MZ_OK) {
            free(compressed);
            free(uncompressed);
            return set_error(VSSNAP_ERROR_DEFLATE_TRUNCATED, "could not initialize inflater for %.4s", info->fourcc);
        }
        stream.next_out = uncompressed;
        stream.avail_out = (unsigned int)inflateCapacity;

        int zrc = MZ_OK;
        while (zrc == MZ_OK) {
            if (stream.avail_in == 0 && (uint64_t)stream.total_in < info->compressedSize) {
                uint64_t remainingInput = info->compressedSize - (uint64_t)stream.total_in;
                size_t inputChunk = remainingInput > UINT_MAX ? UINT_MAX : (size_t)remainingInput;
                stream.next_in = compressed + stream.total_in;
                stream.avail_in = (unsigned int)inputChunk;
            }
            zrc = mz_inflate(&stream, MZ_NO_FLUSH);
            if ((uint64_t)stream.total_out > info->uncompressedSize) break;
            if (zrc == MZ_OK && stream.avail_in == 0 && (uint64_t)stream.total_in == info->compressedSize) {
                zrc = MZ_BUF_ERROR;
                break;
            }
        }
        uint64_t consumed = (uint64_t)stream.total_in;
        uint64_t produced = (uint64_t)stream.total_out;
        mz_inflateEnd(&stream);

        if (zrc != MZ_STREAM_END && produced <= info->uncompressedSize) {
            free(compressed);
            free(uncompressed);
            return set_error(VSSNAP_ERROR_DEFLATE_TRUNCATED, "deflate stream for %.4s is truncated or corrupt", info->fourcc);
        }
        if (zrc != MZ_STREAM_END || consumed != info->compressedSize || produced != info->uncompressedSize) {
            free(compressed);
            free(uncompressed);
            return set_error(VSSNAP_ERROR_DEFLATE_SIZE_MISMATCH,
                             "deflate byte count mismatch for %.4s (consumed %llu/%llu, produced %llu/%llu)",
                             info->fourcc, (unsigned long long)consumed, (unsigned long long)info->compressedSize,
                             (unsigned long long)produced, (unsigned long long)info->uncompressedSize);
        }
    } else {
        if (compressedLen != uncompressedLen) {
            free(compressed);
            return set_error(VSSNAP_ERROR_SIZE_MISMATCH_UNCOMPRESSED, "uncompressed %.4s size fields differ", info->fourcc);
        }
        uncompressed = compressed;
        compressed = NULL;
    }
    free(compressed);

    uint8_t actualHash[32];
    sha256(uncompressed, uncompressedLen, actualHash);
    if (memcmp(actualHash, info->sha256, 32) != 0) {
        free(uncompressed);
        return set_error(VSSNAP_ERROR_BAD_CHUNK_SHA256, "SHA-256 mismatch for chunk %.4s", info->fourcc);
    }

    *outBytes = uncompressed;
    *outLen = uncompressedLen;
    return VSSNAP_OK;
}

static bool parse_directory_entry(const uint8_t bytes[VSSNAP_DIRECTORY_ENTRY_SIZE], VssnapChunkInfo* out) {
    memcpy(out->fourcc, bytes, 4);
    out->schemaVersion = get_u32le(bytes + DIR_SCHEMA_VERSION_OFF);
    out->flags = get_u32le(bytes + DIR_FLAGS_OFF);
    out->uncompressedSize = get_u64le(bytes + DIR_UNCOMPRESSED_SIZE_OFF);
    out->compressedSize = get_u64le(bytes + DIR_COMPRESSED_SIZE_OFF);
    memcpy(out->sha256, bytes + DIR_SHA256_OFF, 32);
    out->offset = get_u64le(bytes + DIR_OFFSET_OFF);
    return true;
}

static VssnapError validate_header_chunk_list(const JsonHeader* header, const VssnapChunkInfo* chunks, uint32_t count) {
    if (header->chunkCount != count) {
        return set_error(VSSNAP_ERROR_META_MISMATCH, "JSON chunk count %u differs from directory count %u", header->chunkCount, count);
    }
    for (uint32_t i = 0; i < count; i++) {
        if (memcmp(header->chunkFourccs[i], chunks[i].fourcc, 4) != 0) {
            return set_error(VSSNAP_ERROR_META_MISMATCH, "JSON chunk list entry %u differs from directory", i);
        }
    }
    return VSSNAP_OK;
}

VssnapReader* vssnap_reader_open(const char* path) {
    clear_error();
    if (!path || path[0] == '\0') {
        set_error(VSSNAP_ERROR_INVALID_ARGUMENT, "reader path is empty");
        return NULL;
    }
    FILE* file = fopen(path, "rb");
    if (!file) {
        set_error(VSSNAP_ERROR_IO, "could not open %s", path);
        return NULL;
    }
    if (fseek(file, 0, SEEK_END) != 0) {
        fclose(file);
        set_error(VSSNAP_ERROR_IO, "could not seek %s", path);
        return NULL;
    }
    long rawSize = ftell(file);
    if (rawSize < 0 || fseek(file, 0, SEEK_SET) != 0) {
        fclose(file);
        set_error(VSSNAP_ERROR_IO, "could not measure %s", path);
        return NULL;
    }
    uint64_t fileSize = (uint64_t)rawSize;

    uint8_t magic[VSSNAP_MAGIC_SIZE];
    if (!read_exact(file, magic, sizeof(magic))) {
        fclose(file);
        set_error(VSSNAP_ERROR_TRUNCATED_FILE, "file is too short for VSSNAP1 magic");
        return NULL;
    }
    if (memcmp(magic, "VSSNAP1\0", VSSNAP_MAGIC_SIZE) != 0) {
        fclose(file);
        set_error(VSSNAP_ERROR_BAD_MAGIC, "bad container magic");
        return NULL;
    }

    uint8_t u32bytes[4];
    if (!read_exact(file, u32bytes, 4)) {
        fclose(file);
        set_error(VSSNAP_ERROR_TRUNCATED_FILE, "file is truncated before header_len");
        return NULL;
    }
    uint32_t headerLen = get_u32le(u32bytes);
    if (headerLen == 0 || headerLen > VSSNAP_MAX_HEADER_BYTES) {
        fclose(file);
        set_error(VSSNAP_ERROR_INVALID_JSON_HEADER, "JSON header length %u is outside the valid range", headerLen);
        return NULL;
    }
    uint8_t* headerBytes = (uint8_t*)malloc((size_t)headerLen + 1);
    if (!headerBytes) {
        fclose(file);
        set_error(VSSNAP_ERROR_OUT_OF_MEMORY, "out of memory reading JSON header");
        return NULL;
    }
    if (!read_exact(file, headerBytes, headerLen)) {
        free(headerBytes);
        fclose(file);
        set_error(VSSNAP_ERROR_TRUNCATED_FILE, "file is truncated inside the JSON header");
        return NULL;
    }
    headerBytes[headerLen] = 0;

    if (!valid_utf8(headerBytes, headerLen)) {
        free(headerBytes);
        fclose(file);
        set_error(VSSNAP_ERROR_INVALID_UTF8_HEADER, "JSON header is not valid UTF-8");
        return NULL;
    }

    JsonHeader jsonHeader;
    bool rootWasObject = false;
    bool jsonOk = json_parse_header(headerBytes, headerLen, &jsonHeader, &rootWasObject);
    free(headerBytes);
    if (!jsonOk) {
        fclose(file);
        if (!rootWasObject) {
            set_error(VSSNAP_ERROR_JSON_HEADER_NOT_OBJECT, "JSON header root is not an object");
        } else {
            set_error(VSSNAP_ERROR_INVALID_JSON_HEADER, "JSON header is malformed or missing required metadata");
        }
        return NULL;
    }
    if (!semantic_schema_compatible(jsonHeader.meta.schemaMajor, jsonHeader.meta.schemaMinor)) {
        fclose(file);
        set_error(VSSNAP_ERROR_INCOMPATIBLE_SCHEMA, "unsupported JSON semantic schema %u.%u",
                  jsonHeader.meta.schemaMajor, jsonHeader.meta.schemaMinor);
        return NULL;
    }
    if (jsonHeader.meta.realWidth != VSSNAP_REAL_WIDTH_DESKTOP) {
        fclose(file);
        set_error(VSSNAP_ERROR_REAL_WIDTH_UNSUPPORTED, "unsupported JSON real_width %u", jsonHeader.meta.realWidth);
        return NULL;
    }
    if (!meta_visibility_valid(jsonHeader.meta.metaVisibility, sizeof(jsonHeader.meta.metaVisibility))) {
        fclose(file);
        set_error(VSSNAP_ERROR_INVALID_META_VISIBILITY, "JSON meta_visibility must be \"invisible\"");
        return NULL;
    }

    if (!read_exact(file, u32bytes, 4)) {
        fclose(file);
        set_error(VSSNAP_ERROR_TRUNCATED_FILE, "file is truncated before chunk_count");
        return NULL;
    }
    uint32_t chunkCount = get_u32le(u32bytes);
    if (chunkCount == 0) {
        fclose(file);
        set_error(VSSNAP_ERROR_CHUNK_COUNT_ZERO, "chunk_count is zero");
        return NULL;
    }
    if (chunkCount > VSSNAP_MAX_CHUNKS) {
        fclose(file);
        set_error(VSSNAP_ERROR_TOO_MANY_CHUNKS, "chunk_count %u exceeds cap %u", chunkCount, VSSNAP_MAX_CHUNKS);
        return NULL;
    }

    VssnapChunkInfo* chunks = (VssnapChunkInfo*)calloc(chunkCount, sizeof(VssnapChunkInfo));
    if (!chunks) {
        fclose(file);
        set_error(VSSNAP_ERROR_OUT_OF_MEMORY, "out of memory reading directory");
        return NULL;
    }
    uint8_t entryBytes[VSSNAP_DIRECTORY_ENTRY_SIZE];
    for (uint32_t i = 0; i < chunkCount; i++) {
        if (!read_exact(file, entryBytes, sizeof(entryBytes))) {
            free(chunks);
            fclose(file);
            set_error(VSSNAP_ERROR_TRUNCATED_FILE, "file is truncated inside directory entry %u", i);
            return NULL;
        }
        parse_directory_entry(entryBytes, &chunks[i]);
    }

    bool hasMeta = false;
    for (uint32_t i = 0; i < chunkCount; i++) {
        VssnapChunkInfo* info = &chunks[i];
        if (!vssnap_fourcc_is_registered(info->fourcc)) {
            set_error(VSSNAP_ERROR_UNKNOWN_CHUNK, "unknown chunk fourcc %.4s at directory index %u", info->fourcc, i);
            free(chunks);
            fclose(file);
            return NULL;
        }
        if (info->schemaVersion != VSSNAP_CHUNK_SCHEMA_VERSION) {
            set_error(VSSNAP_ERROR_UNKNOWN_CHUNK_VERSION, "unknown %.4s schema version %u", info->fourcc, info->schemaVersion);
            free(chunks);
            fclose(file);
            return NULL;
        }
        if ((info->flags & ~VSSNAP_CHUNK_FLAG_KNOWN_MASK) != 0) {
            set_error(VSSNAP_ERROR_UNKNOWN_FLAGS, "unknown flags bits 0x%x on %.4s", info->flags, info->fourcc);
            free(chunks);
            fclose(file);
            return NULL;
        }
        if (info->uncompressedSize > VSSNAP_MAX_CHUNK_UNCOMPRESSED_BYTES) {
            set_error(VSSNAP_ERROR_CHUNK_TOO_LARGE, "%.4s uncompressed size %llu exceeds cap", info->fourcc,
                      (unsigned long long)info->uncompressedSize);
            free(chunks);
            fclose(file);
            return NULL;
        }
        if ((info->flags & VSSNAP_CHUNK_FLAG_DEFLATE) == 0 && info->compressedSize != info->uncompressedSize) {
            set_error(VSSNAP_ERROR_SIZE_MISMATCH_UNCOMPRESSED,
                      "uncompressed %.4s has compressed_size %llu != uncompressed_size %llu", info->fourcc,
                      (unsigned long long)info->compressedSize, (unsigned long long)info->uncompressedSize);
            free(chunks);
            fclose(file);
            return NULL;
        }
        for (uint32_t j = 0; j < i; j++) {
            if (memcmp(chunks[j].fourcc, info->fourcc, 4) == 0) {
                set_error(VSSNAP_ERROR_DUPLICATE_CHUNK, "duplicate chunk %.4s", info->fourcc);
                free(chunks);
                fclose(file);
                return NULL;
            }
        }
        if (memcmp(info->fourcc, "META", 4) == 0) hasMeta = true;
    }
    if (!hasMeta) {
        free(chunks);
        fclose(file);
        set_error(VSSNAP_ERROR_MISSING_META, "required META chunk is missing");
        return NULL;
    }

    VssnapError chunkListError = validate_header_chunk_list(&jsonHeader, chunks, chunkCount);
    if (chunkListError != VSSNAP_OK) {
        free(chunks);
        fclose(file);
        return NULL;
    }

    for (uint32_t i = 1; i < chunkCount; i++) {
        if (chunks[i].offset < chunks[i - 1].offset) {
            free(chunks);
            fclose(file);
            set_error(VSSNAP_ERROR_DIRECTORY_OUT_OF_ORDER, "payload offset decreases at directory index %u", i);
            return NULL;
        }
    }

    uint64_t directoryBytes = (uint64_t)chunkCount * VSSNAP_DIRECTORY_ENTRY_SIZE;
    uint64_t payloadBase = VSSNAP_MAGIC_SIZE + 4u + (uint64_t)headerLen + 4u + directoryBytes;
    uint64_t expected = payloadBase;
    for (uint32_t i = 0; i < chunkCount; i++) {
        VssnapChunkInfo* info = &chunks[i];
        if (info->offset < expected) {
            set_error(VSSNAP_ERROR_DIRECTORY_OVERLAP, "payload for %.4s overlaps at offset %llu", info->fourcc,
                      (unsigned long long)info->offset);
            free(chunks);
            fclose(file);
            return NULL;
        }
        if (info->offset > expected) {
            set_error(VSSNAP_ERROR_DIRECTORY_GAP, "gap before %.4s payload at offset %llu", info->fourcc,
                      (unsigned long long)info->offset);
            free(chunks);
            fclose(file);
            return NULL;
        }
        if (UINT64_MAX - info->offset < info->compressedSize) {
            set_error(VSSNAP_ERROR_DIRECTORY_OVERFLOW, "payload extent for %.4s overflows u64", info->fourcc);
            free(chunks);
            fclose(file);
            return NULL;
        }
        uint64_t end = info->offset + info->compressedSize;
        if (end > fileSize) {
            set_error(VSSNAP_ERROR_TRUNCATED_FILE, "payload for %.4s extends beyond end of file", info->fourcc);
            free(chunks);
            fclose(file);
            return NULL;
        }
        expected = end;
    }
    if (expected < fileSize) {
        free(chunks);
        fclose(file);
        set_error(VSSNAP_ERROR_TRAILING_GARBAGE, "%llu trailing byte(s) after final payload",
                  (unsigned long long)(fileSize - expected));
        return NULL;
    }

    VssnapMeta binaryMeta;
    bool haveBinaryMeta = false;
    for (uint32_t i = 0; i < chunkCount; i++) {
        uint8_t* payload = NULL;
        size_t payloadLen = 0;
        VssnapError payloadError = read_chunk_payload(file, &chunks[i], &payload, &payloadLen);
        if (payloadError != VSSNAP_OK) {
            free(chunks);
            fclose(file);
            return NULL;
        }
        if (memcmp(chunks[i].fourcc, "META", 4) == 0) {
            if (!vssnap_meta_decode_wire(payload, payloadLen, &binaryMeta)) {
                free(payload);
                free(chunks);
                fclose(file);
                set_error(VSSNAP_ERROR_META_MALFORMED, "META chunk is malformed");
                return NULL;
            }
            haveBinaryMeta = true;
        }
        free(payload);
    }
    if (!haveBinaryMeta) {
        free(chunks);
        fclose(file);
        set_error(VSSNAP_ERROR_MISSING_META, "required META chunk is missing");
        return NULL;
    }

    if (!semantic_schema_compatible(binaryMeta.schemaMajor, binaryMeta.schemaMinor)) {
        free(chunks);
        fclose(file);
        set_error(VSSNAP_ERROR_INCOMPATIBLE_SCHEMA, "unsupported semantic schema %u.%u", binaryMeta.schemaMajor, binaryMeta.schemaMinor);
        return NULL;
    }
    if (binaryMeta.realWidth != VSSNAP_REAL_WIDTH_DESKTOP) {
        free(chunks);
        fclose(file);
        set_error(VSSNAP_ERROR_REAL_WIDTH_UNSUPPORTED, "unsupported real_width %u", binaryMeta.realWidth);
        return NULL;
    }
    if (jsonHeader.meta.schemaMajor != binaryMeta.schemaMajor ||
        jsonHeader.meta.schemaMinor != binaryMeta.schemaMinor) {
        free(chunks);
        fclose(file);
        set_error(VSSNAP_ERROR_META_MISMATCH,
            "JSON header schema %u.%u does not match binary META schema %u.%u",
            jsonHeader.meta.schemaMajor, jsonHeader.meta.schemaMinor,
            binaryMeta.schemaMajor, binaryMeta.schemaMinor);
        return NULL;
    }
    if (jsonHeader.meta.realWidth != binaryMeta.realWidth) {
        free(chunks);
        fclose(file);
        set_error(VSSNAP_ERROR_META_MISMATCH,
            "JSON header real_width %u does not match binary META real_width %u",
            jsonHeader.meta.realWidth, binaryMeta.realWidth);
        return NULL;
    }
    if (jsonHeader.meta.captureFrame != binaryMeta.captureFrame) {
        free(chunks);
        fclose(file);
        set_error(VSSNAP_ERROR_META_MISMATCH,
            "JSON header capture_frame %llu does not match binary META capture_frame %llu",
            (unsigned long long)jsonHeader.meta.captureFrame,
            (unsigned long long)binaryMeta.captureFrame);
        return NULL;
    }
    if (jsonHeader.meta.semanticFeatureFlags != binaryMeta.semanticFeatureFlags) {
        free(chunks);
        fclose(file);
        set_error(VSSNAP_ERROR_META_MISMATCH,
            "JSON header semantic_feature_flags %llu does not match binary META value %llu",
            (unsigned long long)jsonHeader.meta.semanticFeatureFlags,
            (unsigned long long)binaryMeta.semanticFeatureFlags);
        return NULL;
    }
    if (memcmp(jsonHeader.meta.donorSha256, binaryMeta.donorSha256, 32) != 0) {
        free(chunks);
        fclose(file);
        set_error(VSSNAP_ERROR_META_MISMATCH,
            "JSON header donor_sha256 does not match binary META donor hash");
        return NULL;
    }
    VssnapReader* reader = (VssnapReader*)calloc(1, sizeof(VssnapReader));
    if (!reader) {
        free(chunks);
        fclose(file);
        set_error(VSSNAP_ERROR_OUT_OF_MEMORY, "out of memory creating reader");
        return NULL;
    }
    reader->file = file;
    reader->chunks = chunks;
    reader->chunkCount = chunkCount;
    reader->meta = jsonHeader.meta;
    /* Binary META is canonical for duplicated scalar state metadata. Task 4b
     * owns the JSON-header<->binary-META equality hard-fail; Task 1 keeps both
     * representations distinct at parse time so that hook has a precise home. */
    reader->meta.schemaMajor = binaryMeta.schemaMajor;
    reader->meta.schemaMinor = binaryMeta.schemaMinor;
    reader->meta.realWidth = binaryMeta.realWidth;
    reader->meta.captureFrame = binaryMeta.captureFrame;
    reader->meta.semanticFeatureFlags = binaryMeta.semanticFeatureFlags;
    memcpy(reader->meta.donorSha256, binaryMeta.donorSha256, 32);
    clear_error();
    return reader;
}

void vssnap_reader_close(VssnapReader* reader) {
    if (!reader) return;
    if (reader->file) fclose(reader->file);
    free(reader->chunks);
    free(reader);
}

VssnapError vssnap_reader_chunk(VssnapReader* reader, const char fourcc[4], uint8_t** outBytes,
                                size_t* outLen, uint32_t* outSchemaVersion) {
    clear_error();
    if (!reader || !fourcc || !outBytes || !outLen) {
        return set_error(VSSNAP_ERROR_INVALID_ARGUMENT, "reader chunk argument is null");
    }
    int index = find_chunk_index(reader->chunks, reader->chunkCount, fourcc);
    if (index < 0) {
        return set_error(VSSNAP_ERROR_CHUNK_NOT_PRESENT, "chunk %.4s is not present", fourcc);
    }
    uint8_t* bytes = NULL;
    size_t len = 0;
    VssnapError error = read_chunk_payload(reader->file, &reader->chunks[index], &bytes, &len);
    if (error != VSSNAP_OK) return error;
    *outBytes = bytes;
    *outLen = len;
    if (outSchemaVersion) *outSchemaVersion = reader->chunks[index].schemaVersion;
    return VSSNAP_OK;
}

bool vssnap_reader_chunk_info(const VssnapReader* reader, const char fourcc[4], VssnapChunkInfo* outInfo) {
    if (!reader || !fourcc || !outInfo) return false;
    int index = find_chunk_index(reader->chunks, reader->chunkCount, fourcc);
    if (index < 0) return false;
    *outInfo = reader->chunks[index];
    return true;
}

uint32_t vssnap_reader_chunk_count(const VssnapReader* reader) {
    return reader ? reader->chunkCount : 0;
}

bool vssnap_reader_chunk_info_at(const VssnapReader* reader, uint32_t index, VssnapChunkInfo* outInfo) {
    if (!reader || !outInfo || index >= reader->chunkCount) return false;
    *outInfo = reader->chunks[index];
    return true;
}

const VssnapMeta* vssnap_reader_meta(const VssnapReader* reader) {
    return reader ? &reader->meta : NULL;
}

VssnapError vssnap_reader_validate_donor(const VssnapReader* reader, const uint8_t expectedSha256[32]) {
    clear_error();
    if (!reader || !expectedSha256) {
        return set_error(VSSNAP_ERROR_INVALID_ARGUMENT, "donor validation argument is null");
    }
    if (memcmp(reader->meta.donorSha256, expectedSha256, 32) != 0) {
        return set_error(VSSNAP_ERROR_WRONG_DONOR_HASH, "snapshot donor data.win SHA-256 does not match expected donor");
    }
    return VSSNAP_OK;
}
