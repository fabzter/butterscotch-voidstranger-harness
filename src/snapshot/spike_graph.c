#include "snapshot/spike_graph.h"

#include "gml_array.h"
#include "gml_method.h"
#include "instance.h"
#include "int_rvalue_hashmap.h"
#include "log.h"
#include "stb_ds.h"
#include "utils.h"

#include <stdlib.h>
#include <string.h>

#define SPIKE_GRAPH_MAGIC_SIZE 8
#define SPIKE_GRAPH_VERSION 1
#define SPIKE_GRAPH_ENDIAN_LITTLE 1

#define SPIKE_REF_NULL 0
#define SPIKE_REF_REF 1
#define SPIKE_REF_DEF 2

#define SPIKE_METHOD_SCRIPT 0
#define SPIKE_METHOD_BUILTIN 1
#define SPIKE_METHOD_UNRESOLVED 2

typedef struct {
    const void* key;
    uint32_t value;
} GraphPointerInternEntry;

typedef struct {
    char* key;
    uint32_t value;
} GraphStringInternEntry;

struct GraphInternTables {
    GraphPointerInternEntry* arrays;
    GraphPointerInternEntry* methods;
    GraphPointerInternEntry* structs;
    GraphStringInternEntry* strings;
    uint32_t nextId;
};

void spike_graph_intern_tables_reset(GraphInternTables* tables) {
    if (tables == nullptr) return;
    if (tables->arrays != nullptr) hmfree(tables->arrays);
    if (tables->methods != nullptr) hmfree(tables->methods);
    if (tables->structs != nullptr) hmfree(tables->structs);
    if (tables->strings != nullptr) shfree(tables->strings);
    tables->arrays = nullptr;
    tables->methods = nullptr;
    tables->structs = nullptr;
    tables->strings = nullptr;
    tables->nextId = 1;
    sh_new_strdup(tables->strings);
}

GraphInternTables* spike_graph_intern_tables_create(void) {
    GraphInternTables* tables = (GraphInternTables*) safeCalloc(1, sizeof(GraphInternTables));
    spike_graph_intern_tables_reset(tables);
    return tables;
}

void spike_graph_intern_tables_destroy(GraphInternTables* tables) {
    if (tables == nullptr) return;
    if (tables->arrays != nullptr) hmfree(tables->arrays);
    if (tables->methods != nullptr) hmfree(tables->methods);
    if (tables->structs != nullptr) hmfree(tables->structs);
    if (tables->strings != nullptr) shfree(tables->strings);
    free(tables);
}

// ===[ Binary writer ]===

typedef struct {
    uint8_t* data;
    size_t length;
    size_t capacity;
    bool failed;
} GraphWriter;

static void writerReserve(GraphWriter* writer, size_t extra) {
    if (writer->failed) return;
    size_t needed = writer->length + extra;
    if (needed <= writer->capacity) return;
    size_t newCapacity = writer->capacity == 0 ? 256 : writer->capacity;
    while (newCapacity < needed) newCapacity *= 2;
    writer->data = (uint8_t*) safeRealloc(writer->data, newCapacity);
    writer->capacity = newCapacity;
}

static void writeBytes(GraphWriter* writer, const void* bytes, size_t length) {
    if (writer->failed || length == 0) return;
    writerReserve(writer, length);
    memcpy(writer->data + writer->length, bytes, length);
    writer->length += length;
}

static void writeU8(GraphWriter* writer, uint8_t value) {
    writeBytes(writer, &value, 1);
}

static void writeU16(GraphWriter* writer, uint16_t value) {
    uint8_t bytes[2] = {
        (uint8_t) (value & 0xffu),
        (uint8_t) ((value >> 8) & 0xffu)
    };
    writeBytes(writer, bytes, sizeof(bytes));
}

static void writeU32(GraphWriter* writer, uint32_t value) {
    uint8_t bytes[4] = {
        (uint8_t) (value & 0xffu),
        (uint8_t) ((value >> 8) & 0xffu),
        (uint8_t) ((value >> 16) & 0xffu),
        (uint8_t) ((value >> 24) & 0xffu)
    };
    writeBytes(writer, bytes, sizeof(bytes));
}

static void writeU64(GraphWriter* writer, uint64_t value) {
    uint8_t bytes[8];
    repeat(8, i) {
        bytes[i] = (uint8_t) ((value >> (i * 8)) & 0xffu);
    }
    writeBytes(writer, bytes, sizeof(bytes));
}

static void writeI32(GraphWriter* writer, int32_t value) {
    uint32_t bits = 0;
    memcpy(&bits, &value, sizeof(bits));
    writeU32(writer, bits);
}

static void writeI64(GraphWriter* writer, int64_t value) {
    uint64_t bits = 0;
    memcpy(&bits, &value, sizeof(bits));
    writeU64(writer, bits);
}

static void writeFloat32(GraphWriter* writer, float value) {
    uint32_t bits = 0;
    memcpy(&bits, &value, sizeof(bits));
    writeU32(writer, bits);
}

static void writeRealBits(GraphWriter* writer, GMLReal value) {
#ifdef USE_FLOAT_REALS
    uint32_t bits = 0;
    memcpy(&bits, &value, sizeof(bits));
    writeU32(writer, bits);
#else
    uint64_t bits = 0;
    memcpy(&bits, &value, sizeof(bits));
    writeU64(writer, bits);
#endif
}

static void encodeFail(GraphWriter* writer) {
    writer->failed = true;
}

// ===[ Encode-side interning and validation ]===

static bool validGmlStackType(uint8_t type) {
    return type == GML_TYPE_DOUBLE || type == GML_TYPE_FLOAT || type == GML_TYPE_INT32 ||
        type == GML_TYPE_INT64 || type == GML_TYPE_BOOL || type == GML_TYPE_VARIABLE ||
        type == GML_TYPE_STRING || type == GML_TYPE_INT16;
}

static bool typeCanOwnReference(uint8_t type) {
    return type == RVALUE_STRING || type == RVALUE_ARRAY || type == RVALUE_METHOD || type == RVALUE_STRUCT;
}

static bool validValueMetadataFields(uint8_t type, uint8_t ownsReference, uint8_t gmlStackType, uint8_t assetRefType) {
    if (type > RVALUE_ASSETREF || ownsReference > 1 || !validGmlStackType(gmlStackType) ||
        assetRefType > ASSET_TYPE_PARTICLESYSTEMINSTANCE) {
        return false;
    }
    // ASSET_TYPE_INSTANCE is explicitly legal on RVALUE_INT32; every other
    // asset-type tag on INT32 is meaningless (rvalue.h:99). Other scalar kinds
    // do not carry an asset type in this schema.
    if (type == RVALUE_INT32) {
        if (assetRefType != 0 && assetRefType != ASSET_TYPE_INSTANCE) return false;
    } else if (type != RVALUE_ASSETREF && assetRefType != 0) {
        return false;
    }
    if (ownsReference != 0 && !typeCanOwnReference(type)) return false;
    return true;
}

static bool validateValueMetadata(GraphWriter* writer, const RValue* value) {
    if (!validValueMetadataFields(value->type, value->ownsReference ? 1 : 0, value->gmlStackType, value->assetRefType)) {
        encodeFail(writer);
        return false;
    }
    return true;
}

// ===[ Encode-side ownership closure validation ]===

typedef struct {
    const void* key;
    int32_t value;
} GraphOwnershipScanEntry;

typedef struct {
    GraphOwnershipScanEntry* arrays;
    GraphOwnershipScanEntry* methods;
    GraphOwnershipScanEntry* structs;
} GraphOwnershipScan;

static void scanNoteObject(GraphOwnershipScanEntry** map, const void* object, bool strong, bool* isNew) {
    ptrdiff_t existing = hmgeti(*map, object);
    if (existing >= 0) {
        if (strong) (*map)[existing].value++;
        *isNew = false;
        return;
    }
    hmput(*map, object, strong ? 1 : 0);
    *isNew = true;
}

static void scanValueOwnership(GraphOwnershipScan* scan, const RValue* value);

static void scanArrayOwnership(GraphOwnershipScan* scan, const GMLArray* array, bool strong) {
    if (array == nullptr) return;
    bool isNew = false;
    scanNoteObject(&scan->arrays, array, strong, &isNew);
    if (!isNew) return;

    if (array->type == GML_LEGACY_ARRAY) {
        for (int32_t rowIndex = 0; rowIndex < array->legacy.rowCount; rowIndex++) {
            const GMLArrayRow* row = &array->legacy.rows[rowIndex];
            for (int32_t columnIndex = 0; columnIndex < row->length; columnIndex++) {
                scanValueOwnership(scan, &row->data[columnIndex]);
            }
        }
    } else {
        for (int32_t index = 0; index < array->modern.length; index++) {
            scanValueOwnership(scan, &array->modern.data[index]);
        }
    }
}

static void scanMethodOwnership(GraphOwnershipScan* scan, const GMLMethod* method, bool strong) {
    if (method == nullptr) return;
    bool isNew = false;
    scanNoteObject(&scan->methods, method, strong, &isNew);
}

static void scanStructOwnership(GraphOwnershipScan* scan, const Instance* inst, bool strong) {
    if (inst == nullptr) return;
    bool isNew = false;
    scanNoteObject(&scan->structs, inst, strong, &isNew);
    if (!isNew) return;

    // staticParent is a structural raw pointer, not an RValue strong reference;
    // mirror decode-time refcount reconstruction by traversing it weakly.
    scanStructOwnership(scan, inst->staticParent, false);
    if (inst->selfVars.entries != nullptr) {
        for (uint32_t entryIndex = 0; entryIndex < inst->selfVars.capacity; entryIndex++) {
            const IntRValueEntry* entry = &inst->selfVars.entries[entryIndex];
            if (entry->key != INT_RVALUE_HASHMAP_EMPTY_KEY) {
                scanValueOwnership(scan, &entry->value);
            }
        }
    }
}

static void scanValueOwnership(GraphOwnershipScan* scan, const RValue* value) {
    if (value == nullptr) return;
    bool strong = value->ownsReference;
    if (value->type == RVALUE_ARRAY) {
        scanArrayOwnership(scan, value->array, strong);
#if IS_WAD17_OR_HIGHER_ENABLED
    } else if (value->type == RVALUE_METHOD) {
        scanMethodOwnership(scan, value->method, strong);
#endif
    } else if (value->type == RVALUE_STRUCT) {
        scanStructOwnership(scan, value->structInst, strong);
    }
}

static bool validateSerializedOwnershipClosure(const RValue* root) {
    GraphOwnershipScan scan = {0};
    scanValueOwnership(&scan, root);

    bool valid = true;
    repeat(hmlen(scan.arrays), index) {
        if (scan.arrays[index].value <= 0) valid = false;
    }
    repeat(hmlen(scan.methods), index) {
        if (scan.methods[index].value <= 0) valid = false;
    }
    repeat(hmlen(scan.structs), index) {
        const Instance* inst = (const Instance*) scan.structs[index].key;
        if (!inst->pinned && scan.structs[index].value <= 0) valid = false;
    }

    hmfree(scan.arrays);
    hmfree(scan.methods);
    hmfree(scan.structs);
    return valid;
}

static uint32_t internPointer(GraphPointerInternEntry** map, const void* pointer, bool* isNew, GraphInternTables* tables) {
    ptrdiff_t existing = hmgeti(*map, pointer);
    if (existing >= 0) {
        *isNew = false;
        return (*map)[existing].value;
    }
    uint32_t id = tables->nextId++;
    hmput(*map, pointer, id);
    *isNew = true;
    return id;
}

static void encodeValue(GraphWriter* writer, GraphInternTables* tables, const RValue* value);

static void encodeStringPayload(GraphWriter* writer, GraphInternTables* tables, const char* string) {
    if (string == nullptr) {
        writeU8(writer, SPIKE_REF_NULL);
        return;
    }

    ptrdiff_t existing = shgeti(tables->strings, (char*) string);
    if (existing >= 0) {
        writeU8(writer, SPIKE_REF_REF);
        writeU32(writer, tables->strings[existing].value);
        return;
    }

    uint32_t id = tables->nextId++;
    shput(tables->strings, (char*) string, id);
    size_t length = strlen(string);
    if (length > UINT32_MAX) {
        encodeFail(writer);
        return;
    }
    writeU8(writer, SPIKE_REF_DEF);
    writeU32(writer, id);
    writeU32(writer, (uint32_t) length);
    writeBytes(writer, string, length);
}

static void encodeArrayRef(GraphWriter* writer, GraphInternTables* tables, const GMLArray* array);
static void encodeMethodRef(GraphWriter* writer, GraphInternTables* tables, const GMLMethod* method);
static void encodeStructRef(GraphWriter* writer, GraphInternTables* tables, const Instance* inst);

typedef struct {
    int32_t key;
    const RValue* value;
} GraphSortedSelfVar;

static int compareSortedSelfVars(const void* lhs, const void* rhs) {
    const GraphSortedSelfVar* a = (const GraphSortedSelfVar*) lhs;
    const GraphSortedSelfVar* b = (const GraphSortedSelfVar*) rhs;
    if (a->key < b->key) return -1;
    if (a->key > b->key) return 1;
    return 0;
}

static void encodeArrayDefinition(GraphWriter* writer, GraphInternTables* tables, const GMLArray* array) {
    if (array->type != GML_LEGACY_ARRAY && array->type != GML_MODERN_ARRAY) {
        encodeFail(writer);
        return;
    }
    if (array->type == GML_LEGACY_ARRAY && array->owner != nullptr) {
        // Legacy owners point at RValue slots. Those addresses are runtime
        // topology, not the opaque u64 owner tokens used by the BC17 lane.
        encodeFail(writer);
        return;
    }

    writeU8(writer, (uint8_t) array->type);
    if (array->owner == nullptr) {
        writeU8(writer, 0);
    } else {
        writeU8(writer, 1);
        writeU64(writer, (uint64_t) (uintptr_t) array->owner);
    }

    if (array->type == GML_LEGACY_ARRAY) {
        writeU32(writer, (uint32_t) array->legacy.rowCount);
        for (int32_t rowIndex = 0; rowIndex < array->legacy.rowCount; rowIndex++) {
            writeU32(writer, (uint32_t) array->legacy.rows[rowIndex].length);
        }
        for (int32_t rowIndex = 0; rowIndex < array->legacy.rowCount; rowIndex++) {
            const GMLArrayRow* row = &array->legacy.rows[rowIndex];
            for (int32_t columnIndex = 0; columnIndex < row->length; columnIndex++) {
                encodeValue(writer, tables, &row->data[columnIndex]);
            }
        }
    } else {
        writeU32(writer, (uint32_t) array->modern.length);
        for (int32_t index = 0; index < array->modern.length; index++) {
            encodeValue(writer, tables, &array->modern.data[index]);
        }
    }
}

static void encodeArrayRef(GraphWriter* writer, GraphInternTables* tables, const GMLArray* array) {
    if (array == nullptr) {
        writeU8(writer, SPIKE_REF_NULL);
        return;
    }
    bool isNew = false;
    uint32_t id = internPointer(&tables->arrays, array, &isNew, tables);
    if (!isNew) {
        writeU8(writer, SPIKE_REF_REF);
        writeU32(writer, id);
        return;
    }
    writeU8(writer, SPIKE_REF_DEF);
    writeU32(writer, id);
    encodeArrayDefinition(writer, tables, array);
}

static void encodeMethodDefinition(GraphWriter* writer, GraphInternTables* tables, const GMLMethod* method) {
    if (method->builtin != nullptr) {
        // Raw BuiltinFunc addresses are process-local. The spike has no VM
        // builtin registry to reverse them against, so this is a hard failure
        // by design rather than a non-portable pointer leak.
        encodeFail(writer);
        return;
    }

    if (method->unresolvedName != nullptr) {
        writeU8(writer, SPIKE_METHOD_UNRESOLVED);
        writeI32(writer, method->codeIndex);
        writeI32(writer, method->boundInstanceId);
        encodeStringPayload(writer, tables, method->unresolvedName);
    } else {
        writeU8(writer, SPIKE_METHOD_SCRIPT);
        writeI32(writer, method->codeIndex);
        writeI32(writer, method->boundInstanceId);
    }
}

static void encodeMethodRef(GraphWriter* writer, GraphInternTables* tables, const GMLMethod* method) {
    if (method == nullptr) {
        writeU8(writer, SPIKE_REF_NULL);
        return;
    }
    bool isNew = false;
    uint32_t id = internPointer(&tables->methods, method, &isNew, tables);
    if (!isNew) {
        writeU8(writer, SPIKE_REF_REF);
        writeU32(writer, id);
        return;
    }
    writeU8(writer, SPIKE_REF_DEF);
    writeU32(writer, id);
    encodeMethodDefinition(writer, tables, method);
}

static void encodeStructDefinition(GraphWriter* writer, GraphInternTables* tables, const Instance* inst) {
    if (inst->physicsBody != nullptr || inst->collisionCells != nullptr) {
        // Physics bodies and broadphase cell membership are process/backend
        // state. The vertical slice admits detached quiescent graphs only.
        encodeFail(writer);
        return;
    }

    writeU32(writer, inst->instanceId);
    writeI32(writer, inst->objectIndex);
    writeI32(writer, inst->roomIndex);
    writeU8(writer, inst->pinned ? 1 : 0);
    writeI32(writer, inst->constructorCodeIndex);
    encodeStructRef(writer, tables, inst->staticParent);

    writeFloat32(writer, inst->x);
    writeFloat32(writer, inst->y);
    writeFloat32(writer, inst->xprevious);
    writeFloat32(writer, inst->yprevious);
    writeFloat32(writer, inst->xstart);
    writeFloat32(writer, inst->ystart);
    writeU8(writer, inst->persistent ? 1 : 0);
    writeU8(writer, inst->solid ? 1 : 0);
    writeU8(writer, inst->active ? 1 : 0);
    writeU8(writer, inst->destroyed ? 1 : 0);
    writeU8(writer, inst->visible ? 1 : 0);
    writeU8(writer, inst->createEventFired ? 1 : 0);
    writeU8(writer, inst->outsideRoom ? 1 : 0);
    writeU8(writer, inst->spatialGridDirty ? 1 : 0);
    writeU8(writer, inst->mouseOver ? 1 : 0);
    writeU8(writer, inst->cleanupEventFired ? 1 : 0);
    writeU16(writer, inst->activeAlarmMask);
    writeI32(writer, inst->maskIndex);
    writeU32(writer, inst->lastCollisionQueryId);

    writeI32(writer, inst->spriteIndex);
    writeFloat32(writer, inst->imageSpeed);
    writeFloat32(writer, inst->imageIndex);
    writeFloat32(writer, inst->imageXscale);
    writeFloat32(writer, inst->imageYscale);
    writeFloat32(writer, inst->imageAlpha);
    writeRealBits(writer, inst->imageAngle);
    writeU32(writer, inst->imageBlend);
    writeI32(writer, inst->depth);
    writeI32(writer, inst->layer);

    writeFloat32(writer, inst->speed);
    writeFloat32(writer, inst->direction);
    writeFloat32(writer, inst->hspeed);
    writeFloat32(writer, inst->vspeed);
    writeFloat32(writer, inst->friction);
    writeFloat32(writer, inst->gravity);
    writeFloat32(writer, inst->gravityDirection);
    repeat(5, i) {
        writeFloat32(writer, inst->physicsContact[i]);
    }

    writeI32(writer, inst->pathIndex);
    writeFloat32(writer, inst->pathPosition);
    writeFloat32(writer, inst->pathPositionPrevious);
    writeFloat32(writer, inst->pathSpeed);
    writeFloat32(writer, inst->pathScale);
    writeFloat32(writer, inst->pathOrientation);
    writeI32(writer, inst->pathEndAction);
    writeFloat32(writer, inst->pathXStart);
    writeFloat32(writer, inst->pathYStart);
    repeat(GML_ALARM_COUNT, i) {
        writeI32(writer, inst->alarm[i]);
    }

    writeI32(writer, inst->timelineIndex);
    writeFloat32(writer, inst->timelinePosition);
    writeFloat32(writer, inst->timelineSpeed);
    writeU8(writer, inst->timelineLoop ? 1 : 0);
    writeU8(writer, inst->timelineRunning ? 1 : 0);

    uint32_t count = inst->selfVars.count;
    writeU32(writer, count);
    if (count == 0) return;

    GraphSortedSelfVar* entries = (GraphSortedSelfVar*) safeMalloc(count * sizeof(GraphSortedSelfVar));
    uint32_t outIndex = 0;
    if (inst->selfVars.entries != nullptr) {
        for (uint32_t index = 0; index < inst->selfVars.capacity; index++) {
            const IntRValueEntry* entry = &inst->selfVars.entries[index];
            if (entry->key != INT_RVALUE_HASHMAP_EMPTY_KEY) {
                entries[outIndex].key = entry->key;
                entries[outIndex].value = &entry->value;
                outIndex++;
            }
        }
    }
    if (outIndex != count) {
        free(entries);
        encodeFail(writer);
        return;
    }
    qsort(entries, count, sizeof(GraphSortedSelfVar), compareSortedSelfVars);
    repeat(count, index) {
        writeI32(writer, entries[index].key);
        encodeValue(writer, tables, entries[index].value);
    }
    free(entries);
}

static void encodeStructRef(GraphWriter* writer, GraphInternTables* tables, const Instance* inst) {
    if (inst == nullptr) {
        writeU8(writer, SPIKE_REF_NULL);
        return;
    }
    bool isNew = false;
    uint32_t id = internPointer(&tables->structs, inst, &isNew, tables);
    if (!isNew) {
        writeU8(writer, SPIKE_REF_REF);
        writeU32(writer, id);
        return;
    }
    writeU8(writer, SPIKE_REF_DEF);
    writeU32(writer, id);
    encodeStructDefinition(writer, tables, inst);
}

static void encodeValue(GraphWriter* writer, GraphInternTables* tables, const RValue* value) {
    if (writer->failed) return;
    if (value == nullptr || !validateValueMetadata(writer, value)) {
        encodeFail(writer);
        return;
    }

    writeU8(writer, value->type);
    writeU8(writer, value->ownsReference ? 1 : 0);
    writeU8(writer, value->gmlStackType);
    writeU8(writer, value->assetRefType);

    switch (value->type) {
        case RVALUE_UNDEFINED:
            break;
        case RVALUE_STRING:
            encodeStringPayload(writer, tables, value->string);
            break;
        case RVALUE_INT32:
            writeI32(writer, value->int32);
            break;
#ifndef NO_RVALUE_INT64
        case RVALUE_INT64:
            writeI64(writer, value->int64);
            break;
#endif
        case RVALUE_BOOL:
            writeI32(writer, value->int32);
            break;
        case RVALUE_REAL:
            writeRealBits(writer, value->real);
            break;
        case RVALUE_ARRAY:
            encodeArrayRef(writer, tables, value->array);
            break;
#if IS_WAD17_OR_HIGHER_ENABLED
        case RVALUE_METHOD:
            encodeMethodRef(writer, tables, value->method);
            break;
#endif
        case RVALUE_STRUCT:
            encodeStructRef(writer, tables, value->structInst);
            break;
        case RVALUE_ASSETREF:
            writeI32(writer, value->int32);
            break;
        default:
            encodeFail(writer);
            break;
    }
}

uint8_t* spike_graph_encode(const RValue* root, GraphInternTables* tables, size_t* out_len) {
    if (root == nullptr || out_len == nullptr) return nullptr;
    // Weak-only ownership closure is a named encode-time rejection: emitting
    // it would produce bytes that decode's positive-refcount validation must
    // reject. Strong+weak sharing remains legal because the scan counts all
    // serialized strong edges before validating the closure.
    if (!validateSerializedOwnershipClosure(root)) return nullptr;


    GraphInternTables* ownedTables = nullptr;
    if (tables == nullptr) {
        ownedTables = spike_graph_intern_tables_create();
        tables = ownedTables;
    } else {
        spike_graph_intern_tables_reset(tables);
    }

    GraphWriter writer = {0};
    static const uint8_t magic[SPIKE_GRAPH_MAGIC_SIZE] = { 'V', 'S', 'P', 'G', 'R', 'P', 'H', '1' };
    writeBytes(&writer, magic, sizeof(magic));
    writeU8(&writer, SPIKE_GRAPH_VERSION);
    writeU8(&writer, (uint8_t) sizeof(GMLReal));
    writeU8(&writer, SPIKE_GRAPH_ENDIAN_LITTLE);
    writeU8(&writer, 0);
    writeU32(&writer, 0);
    encodeValue(&writer, tables, root);

    if (ownedTables != nullptr) spike_graph_intern_tables_destroy(ownedTables);
    if (writer.failed) {
        free(writer.data);
        return nullptr;
    }
    *out_len = writer.length;
    return writer.data;
}

// ===[ Binary reader / decoder ]===

typedef struct {
    const uint8_t* data;
    size_t length;
    size_t position;
    bool failed;
} GraphReader;

static bool readBytes(GraphReader* reader, void* destination, size_t length) {
    if (reader->failed) return false;
    if (length > reader->length - reader->position) {
        reader->failed = true;
        return false;
    }
    memcpy(destination, reader->data + reader->position, length);
    reader->position += length;
    return true;
}

static uint8_t readU8(GraphReader* reader) {
    uint8_t value = 0;
    readBytes(reader, &value, sizeof(value));
    return value;
}

static uint16_t readU16(GraphReader* reader) {
    uint8_t bytes[2] = {0};
    readBytes(reader, bytes, sizeof(bytes));
    return (uint16_t) ((uint16_t) bytes[0] | ((uint16_t) bytes[1] << 8));
}

static uint32_t readU32(GraphReader* reader) {
    uint8_t bytes[4] = {0};
    readBytes(reader, bytes, sizeof(bytes));
    return (uint32_t) bytes[0] |
        ((uint32_t) bytes[1] << 8) |
        ((uint32_t) bytes[2] << 16) |
        ((uint32_t) bytes[3] << 24);
}

static uint64_t readU64(GraphReader* reader) {
    uint8_t bytes[8] = {0};
    readBytes(reader, bytes, sizeof(bytes));
    uint64_t value = 0;
    repeat(8, i) {
        value |= ((uint64_t) bytes[i]) << (i * 8);
    }
    return value;
}

static int32_t readI32(GraphReader* reader) {
    uint32_t bits = readU32(reader);
    int32_t value = 0;
    memcpy(&value, &bits, sizeof(value));
    return value;
}

static int64_t readI64(GraphReader* reader) {
    uint64_t bits = readU64(reader);
    int64_t value = 0;
    memcpy(&value, &bits, sizeof(value));
    return value;
}

static float readFloat32(GraphReader* reader) {
    uint32_t bits = readU32(reader);
    float value = 0.0f;
    memcpy(&value, &bits, sizeof(value));
    return value;
}

static GMLReal readRealBits(GraphReader* reader) {
#ifdef USE_FLOAT_REALS
    uint32_t bits = readU32(reader);
    GMLReal value = 0;
    memcpy(&value, &bits, sizeof(value));
    return value;
#else
    uint64_t bits = readU64(reader);
    GMLReal value = 0;
    memcpy(&value, &bits, sizeof(value));
    return value;
#endif
}

#define DECODED_GRAPH_ROOT_MAGIC UINT64_C(0x5653504752484652)

typedef struct DecodedGraphRoot {
    uint64_t magic;
    bool containerRefsAdded;
    GMLArray** arrays;
    GMLMethod** methods;
    Instance** structs;
    char** internedStrings;
    RValue root;
} DecodedGraphRoot;

typedef struct {
    GraphReader reader;
    uint32_t nextId;
    GMLArray** arraysById;
    GMLMethod** methodsById;
    Instance** structsById;
    char** stringsById;
    DecodedGraphRoot* output;
    DataWin legacyDataWin;
    DataWin modernDataWin;
} DecodeContext;

static void decodeFail(DecodeContext* ctx) {
    ctx->reader.failed = true;
}

static void setArrayAtId(DecodeContext* ctx, uint32_t id, GMLArray* array) {
    while ((uint32_t) arrlen(ctx->arraysById) <= id) {
        arrput(ctx->arraysById, (GMLArray*) nullptr);
    }
    ctx->arraysById[id] = array;
    arrput(ctx->output->arrays, array);
}

static void setMethodAtId(DecodeContext* ctx, uint32_t id, GMLMethod* method) {
    while ((uint32_t) arrlen(ctx->methodsById) <= id) {
        arrput(ctx->methodsById, (GMLMethod*) nullptr);
    }
    ctx->methodsById[id] = method;
    arrput(ctx->output->methods, method);
}

static void setStructAtId(DecodeContext* ctx, uint32_t id, Instance* inst) {
    while ((uint32_t) arrlen(ctx->structsById) <= id) {
        arrput(ctx->structsById, (Instance*) nullptr);
    }
    ctx->structsById[id] = inst;
    arrput(ctx->output->structs, inst);
}

static void setStringAtId(DecodeContext* ctx, uint32_t id, char* string) {
    while ((uint32_t) arrlen(ctx->stringsById) <= id) {
        arrput(ctx->stringsById, (char*) nullptr);
    }
    ctx->stringsById[id] = string;
    arrput(ctx->output->internedStrings, string);
}

static bool expectDefinitionId(DecodeContext* ctx, uint32_t id) {
    if (id != ctx->nextId) {
        decodeFail(ctx);
        return false;
    }
    ctx->nextId++;
    return true;
}

static bool plausibleCount(DecodeContext* ctx, uint32_t count, size_t minimumBytesEach) {
    if (count == 0) return true;
    size_t remaining = ctx->reader.length - ctx->reader.position;
    if (minimumBytesEach != 0 && count > remaining / minimumBytesEach) {
        decodeFail(ctx);
        return false;
    }
    return true;
}

static void decodedEnsureLegacyRowCapacity(GMLArray* arr, int32_t minRows) {
    if (arr->legacy.rowCapacity >= minRows) return;
    int32_t newCap = arr->legacy.rowCapacity > 0 ? arr->legacy.rowCapacity : 4;
    while (minRows > newCap) newCap *= 2;
    arr->legacy.rows = (GMLArrayRow*) safeRealloc(arr->legacy.rows, (uint32_t) newCap * sizeof(GMLArrayRow));
    memset(arr->legacy.rows + arr->legacy.rowCapacity, 0, (newCap - arr->legacy.rowCapacity) * sizeof(GMLArrayRow));
    arr->legacy.rowCapacity = newCap;
}

static void decodedGrowLegacyRow(GMLArrayRow* row, int32_t minLength) {
    if (row->length >= minLength) return;
    if (minLength > row->capacity) {
        int32_t newCap = row->capacity > 0 ? row->capacity : 4;
        while (minLength > newCap) newCap *= 2;
        row->data = (RValue*) safeRealloc(row->data, (uint32_t) newCap * sizeof(RValue));
        row->capacity = newCap;
    }
    for (int32_t i = row->length; i < minLength; i++) {
        row->data[i] = RValue_makeReal(0);
    }
    row->length = minLength;
}

static void decodeValue(DecodeContext* ctx, RValue* out);

static const char* decodeStringPayload(DecodeContext* ctx) {
    uint8_t kind = readU8(&ctx->reader);
    if (ctx->reader.failed) return nullptr;
    if (kind == SPIKE_REF_NULL) return nullptr;
    if (kind != SPIKE_REF_REF && kind != SPIKE_REF_DEF) {
        decodeFail(ctx);
        return nullptr;
    }

    uint32_t id = readU32(&ctx->reader);
    if (ctx->reader.failed) return nullptr;
    if (kind == SPIKE_REF_REF) {
        if (id == 0 || id >= ctx->nextId || (uint32_t) arrlen(ctx->stringsById) <= id || ctx->stringsById[id] == nullptr) {
            decodeFail(ctx);
            return nullptr;
        }
        return ctx->stringsById[id];
    }

    if (!expectDefinitionId(ctx, id)) return nullptr;
    uint32_t length = readU32(&ctx->reader);
    if (ctx->reader.failed) return nullptr;
    if ((size_t) length > ctx->reader.length - ctx->reader.position) {
        decodeFail(ctx);
        return nullptr;
    }
    char* copy = (char*) safeMalloc((size_t) length + 1);
    if (!readBytes(&ctx->reader, copy, length)) {
        free(copy);
        return nullptr;
    }
    copy[length] = '\0';
    setStringAtId(ctx, id, copy);
    return copy;
}

static GMLArray* decodeArrayRef(DecodeContext* ctx);
static GMLMethod* decodeMethodRef(DecodeContext* ctx);
static Instance* decodeStructRef(DecodeContext* ctx);

static GMLArray* decodeArrayDefinition(DecodeContext* ctx, uint32_t id) {
    uint8_t arrayType = readU8(&ctx->reader);
    uint8_t ownerKind = readU8(&ctx->reader);
    if (ctx->reader.failed) return nullptr;
    if ((arrayType != GML_LEGACY_ARRAY && arrayType != GML_MODERN_ARRAY) || ownerKind > 1) {
        decodeFail(ctx);
        return nullptr;
    }
    uint64_t ownerToken = 0;
    if (ownerKind == 1) ownerToken = readU64(&ctx->reader);
    if (ctx->reader.failed) return nullptr;
    if (arrayType == GML_LEGACY_ARRAY && ownerKind != 0) {
        decodeFail(ctx);
        return nullptr;
    }

    DataWin* dw = arrayType == GML_MODERN_ARRAY ? &ctx->modernDataWin : &ctx->legacyDataWin;
    GMLArray* array = GMLArray_create(dw, 0);
    array->owner = ownerKind == 0 ? nullptr : (void*) (uintptr_t) ownerToken;
    setArrayAtId(ctx, id, array);

    if (arrayType == GML_LEGACY_ARRAY) {
        uint32_t rowCount = readU32(&ctx->reader);
        if (ctx->reader.failed) return array;
        if (!plausibleCount(ctx, rowCount, sizeof(uint32_t))) return array;
        if (rowCount > INT32_MAX) {
            decodeFail(ctx);
            return array;
        }
        decodedEnsureLegacyRowCapacity(array, (int32_t) rowCount);
        array->legacy.rowCount = (int32_t) rowCount;
        repeat(rowCount, rowIndex) {
            uint32_t rowLength = readU32(&ctx->reader);
            if (ctx->reader.failed) return array;
            if (rowLength > INT32_MAX || !plausibleCount(ctx, rowLength, sizeof(uint32_t))) {
                decodeFail(ctx);
                return array;
            }
            decodedGrowLegacyRow(&array->legacy.rows[rowIndex], (int32_t) rowLength);
        }
        repeat(rowCount, rowIndex) {
            GMLArrayRow* row = &array->legacy.rows[rowIndex];
            repeat((uint32_t) row->length, columnIndex) {
                decodeValue(ctx, &row->data[columnIndex]);
                if (ctx->reader.failed) return array;
            }
        }
    } else {
        uint32_t length = readU32(&ctx->reader);
        if (ctx->reader.failed) return array;
        if (length > INT32_MAX || !plausibleCount(ctx, length, sizeof(uint32_t))) {
            decodeFail(ctx);
            return array;
        }
        GMLArray_growTo(array, (int32_t) length);
        repeat(length, index) {
            decodeValue(ctx, &array->modern.data[index]);
            if (ctx->reader.failed) return array;
        }
    }
    return array;
}

static GMLArray* decodeArrayRef(DecodeContext* ctx) {
    uint8_t kind = readU8(&ctx->reader);
    if (ctx->reader.failed) return nullptr;
    if (kind == SPIKE_REF_NULL) return nullptr;
    if (kind != SPIKE_REF_REF && kind != SPIKE_REF_DEF) {
        decodeFail(ctx);
        return nullptr;
    }
    uint32_t id = readU32(&ctx->reader);
    if (ctx->reader.failed) return nullptr;
    if (kind == SPIKE_REF_REF) {
        if (id == 0 || id >= ctx->nextId || (uint32_t) arrlen(ctx->arraysById) <= id || ctx->arraysById[id] == nullptr) {
            decodeFail(ctx);
            return nullptr;
        }
        return ctx->arraysById[id];
    }
    if (!expectDefinitionId(ctx, id)) return nullptr;
    return decodeArrayDefinition(ctx, id);
}

static GMLMethod* decodeMethodDefinition(DecodeContext* ctx, uint32_t id) {
    uint8_t methodKind = readU8(&ctx->reader);
    int32_t codeIndex = readI32(&ctx->reader);
    int32_t boundInstanceId = readI32(&ctx->reader);
    if (ctx->reader.failed) return nullptr;

    if (methodKind == SPIKE_METHOD_BUILTIN) {
        decodeFail(ctx);
        return nullptr;
    }
    if (methodKind != SPIKE_METHOD_SCRIPT && methodKind != SPIKE_METHOD_UNRESOLVED) {
        decodeFail(ctx);
        return nullptr;
    }
    if (methodKind == SPIKE_METHOD_UNRESOLVED && codeIndex != -1) {
        decodeFail(ctx);
        return nullptr;
    }

    GMLMethod* method = GMLMethod_create(codeIndex, boundInstanceId);
    setMethodAtId(ctx, id, method);
    if (methodKind == SPIKE_METHOD_UNRESOLVED) {
        method->unresolvedName = decodeStringPayload(ctx);
        if (ctx->reader.failed || method->unresolvedName == nullptr) {
            decodeFail(ctx);
        }
    }
    return method;
}

static GMLMethod* decodeMethodRef(DecodeContext* ctx) {
    uint8_t kind = readU8(&ctx->reader);
    if (ctx->reader.failed) return nullptr;
    if (kind == SPIKE_REF_NULL) return nullptr;
    if (kind != SPIKE_REF_REF && kind != SPIKE_REF_DEF) {
        decodeFail(ctx);
        return nullptr;
    }
    uint32_t id = readU32(&ctx->reader);
    if (ctx->reader.failed) return nullptr;
    if (kind == SPIKE_REF_REF) {
        if (id == 0 || id >= ctx->nextId || (uint32_t) arrlen(ctx->methodsById) <= id || ctx->methodsById[id] == nullptr) {
            decodeFail(ctx);
            return nullptr;
        }
        return ctx->methodsById[id];
    }
    if (!expectDefinitionId(ctx, id)) return nullptr;
    return decodeMethodDefinition(ctx, id);
}

static bool readBool8(GraphReader* reader) {
    return readU8(reader) != 0;
}

static Instance* decodeStructDefinition(DecodeContext* ctx, uint32_t id) {
    uint32_t instanceId = readU32(&ctx->reader);
    int32_t objectIndex = readI32(&ctx->reader);
    if (ctx->reader.failed) return nullptr;

    Instance* inst = Instance_create(instanceId, objectIndex, 0, 0);
    setStructAtId(ctx, id, inst);

    inst->roomIndex = readI32(&ctx->reader);
    inst->pinned = readBool8(&ctx->reader);
    inst->constructorCodeIndex = readI32(&ctx->reader);
    inst->staticParent = decodeStructRef(ctx);

    inst->x = readFloat32(&ctx->reader);
    inst->y = readFloat32(&ctx->reader);
    inst->xprevious = readFloat32(&ctx->reader);
    inst->yprevious = readFloat32(&ctx->reader);
    inst->xstart = readFloat32(&ctx->reader);
    inst->ystart = readFloat32(&ctx->reader);
    inst->persistent = readBool8(&ctx->reader);
    inst->solid = readBool8(&ctx->reader);
    inst->active = readBool8(&ctx->reader);
    inst->destroyed = readBool8(&ctx->reader);
    inst->visible = readBool8(&ctx->reader);
    inst->createEventFired = readBool8(&ctx->reader);
    inst->outsideRoom = readBool8(&ctx->reader);
    inst->spatialGridDirty = readBool8(&ctx->reader);
    inst->mouseOver = readBool8(&ctx->reader);
    inst->cleanupEventFired = readBool8(&ctx->reader);
    inst->activeAlarmMask = readU16(&ctx->reader);
    inst->maskIndex = readI32(&ctx->reader);
    inst->lastCollisionQueryId = readU32(&ctx->reader);

    inst->spriteIndex = readI32(&ctx->reader);
    inst->imageSpeed = readFloat32(&ctx->reader);
    inst->imageIndex = readFloat32(&ctx->reader);
    inst->imageXscale = readFloat32(&ctx->reader);
    inst->imageYscale = readFloat32(&ctx->reader);
    inst->imageAlpha = readFloat32(&ctx->reader);
    inst->imageAngle = readRealBits(&ctx->reader);
    inst->imageBlend = readU32(&ctx->reader);
    inst->depth = readI32(&ctx->reader);
    inst->layer = readI32(&ctx->reader);

    inst->speed = readFloat32(&ctx->reader);
    inst->direction = readFloat32(&ctx->reader);
    inst->hspeed = readFloat32(&ctx->reader);
    inst->vspeed = readFloat32(&ctx->reader);
    inst->friction = readFloat32(&ctx->reader);
    inst->gravity = readFloat32(&ctx->reader);
    inst->gravityDirection = readFloat32(&ctx->reader);
    repeat(5, i) {
        inst->physicsContact[i] = readFloat32(&ctx->reader);
    }

    inst->pathIndex = readI32(&ctx->reader);
    inst->pathPosition = readFloat32(&ctx->reader);
    inst->pathPositionPrevious = readFloat32(&ctx->reader);
    inst->pathSpeed = readFloat32(&ctx->reader);
    inst->pathScale = readFloat32(&ctx->reader);
    inst->pathOrientation = readFloat32(&ctx->reader);
    inst->pathEndAction = readI32(&ctx->reader);
    inst->pathXStart = readFloat32(&ctx->reader);
    inst->pathYStart = readFloat32(&ctx->reader);
    repeat(GML_ALARM_COUNT, i) {
        inst->alarm[i] = readI32(&ctx->reader);
    }

    inst->timelineIndex = readI32(&ctx->reader);
    inst->timelinePosition = readFloat32(&ctx->reader);
    inst->timelineSpeed = readFloat32(&ctx->reader);
    inst->timelineLoop = readBool8(&ctx->reader);
    inst->timelineRunning = readBool8(&ctx->reader);
    if (ctx->reader.failed) return inst;

    uint32_t count = readU32(&ctx->reader);
    if (ctx->reader.failed) return inst;
    if (!plausibleCount(ctx, count, sizeof(uint32_t) * 2)) return inst;

    bool havePreviousKey = false;
    int32_t previousKey = 0;
    repeat(count, index) {
        int32_t key = readI32(&ctx->reader);
        if (ctx->reader.failed) return inst;
        if (key == INT_RVALUE_HASHMAP_EMPTY_KEY || (havePreviousKey && key <= previousKey) ||
            IntRValueHashMap_contains(&inst->selfVars, key)) {
            decodeFail(ctx);
            return inst;
        }
        havePreviousKey = true;
        previousKey = key;
        RValue* slot = IntRValueHashMap_getOrInsertUndefined(&inst->selfVars, key);
        decodeValue(ctx, slot);
        if (ctx->reader.failed) return inst;
    }
    return inst;
}

static Instance* decodeStructRef(DecodeContext* ctx) {
    uint8_t kind = readU8(&ctx->reader);
    if (ctx->reader.failed) return nullptr;
    if (kind == SPIKE_REF_NULL) return nullptr;
    if (kind != SPIKE_REF_REF && kind != SPIKE_REF_DEF) {
        decodeFail(ctx);
        return nullptr;
    }
    uint32_t id = readU32(&ctx->reader);
    if (ctx->reader.failed) return nullptr;
    if (kind == SPIKE_REF_REF) {
        if (id == 0 || id >= ctx->nextId || (uint32_t) arrlen(ctx->structsById) <= id || ctx->structsById[id] == nullptr) {
            decodeFail(ctx);
            return nullptr;
        }
        return ctx->structsById[id];
    }
    if (!expectDefinitionId(ctx, id)) return nullptr;
    return decodeStructDefinition(ctx, id);
}

static bool validateDecodedMetadata(DecodeContext* ctx, uint8_t type, uint8_t owns, uint8_t gmlStackType, uint8_t assetRefType) {
    if (!validValueMetadataFields(type, owns, gmlStackType, assetRefType)) {
        decodeFail(ctx);
        return false;
    }
    return true;
}

static void decodeValue(DecodeContext* ctx, RValue* out) {
    memset(out, 0, sizeof(*out));
    uint8_t type = readU8(&ctx->reader);
    uint8_t owns = readU8(&ctx->reader);
    uint8_t gmlStackType = readU8(&ctx->reader);
    uint8_t assetRefType = readU8(&ctx->reader);
    if (ctx->reader.failed) return;
    if (!validateDecodedMetadata(ctx, type, owns, gmlStackType, assetRefType)) return;

    out->type = type;
    out->ownsReference = owns != 0;
    out->gmlStackType = gmlStackType;
    out->assetRefType = assetRefType;

    switch (type) {
        case RVALUE_UNDEFINED:
            break;
        case RVALUE_STRING: {
            const char* canonical = decodeStringPayload(ctx);
            if (ctx->reader.failed) return;
            if (canonical == nullptr) {
                out->string = nullptr;
            } else if (out->ownsReference) {
                out->string = safeStrdup(canonical);
            } else {
                out->string = canonical;
            }
            break;
        }
        case RVALUE_INT32:
            out->int32 = readI32(&ctx->reader);
            break;
#ifndef NO_RVALUE_INT64
        case RVALUE_INT64:
            out->int64 = readI64(&ctx->reader);
            break;
#endif
        case RVALUE_BOOL:
            out->int32 = readI32(&ctx->reader);
            break;
        case RVALUE_REAL:
            out->real = readRealBits(&ctx->reader);
            break;
        case RVALUE_ARRAY:
            out->array = decodeArrayRef(ctx);
            if (out->ownsReference && out->array == nullptr) decodeFail(ctx);
            break;
#if IS_WAD17_OR_HIGHER_ENABLED
        case RVALUE_METHOD:
            out->method = decodeMethodRef(ctx);
            if (out->ownsReference && out->method == nullptr) decodeFail(ctx);
            break;
#endif
        case RVALUE_STRUCT:
            out->structInst = decodeStructRef(ctx);
            if (out->ownsReference && out->structInst == nullptr) decodeFail(ctx);
            break;
        case RVALUE_ASSETREF:
            out->int32 = readI32(&ctx->reader);
            break;
        default:
            decodeFail(ctx);
            break;
    }
}

static void countStrongReference(RValue* value) {
    if (!value->ownsReference) return;
    if (value->type == RVALUE_ARRAY && value->array != nullptr) {
        value->array->refCount++;
#if IS_WAD17_OR_HIGHER_ENABLED
    } else if (value->type == RVALUE_METHOD && value->method != nullptr) {
        value->method->refCount++;
#endif
    } else if (value->type == RVALUE_STRUCT && value->structInst != nullptr) {
        value->structInst->refCount++;
    }
}

static void countStrongReferencesInArray(GMLArray* array) {
    if (array->type == GML_LEGACY_ARRAY) {
        repeat(array->legacy.rowCount, rowIndex) {
            GMLArrayRow* row = &array->legacy.rows[rowIndex];
            repeat(row->length, columnIndex) {
                countStrongReference(&row->data[columnIndex]);
            }
        }
    } else {
        repeat(array->modern.length, index) {
            countStrongReference(&array->modern.data[index]);
        }
    }
}

static bool reconstructRefcounts(DecodedGraphRoot* output) {
    repeat(arrlen(output->arrays), index) {
        output->arrays[index]->refCount = 0;
    }
    repeat(arrlen(output->methods), index) {
        output->methods[index]->refCount = 0;
    }
    repeat(arrlen(output->structs), index) {
        output->structs[index]->refCount = 0;
    }

    countStrongReference(&output->root);
    repeat(arrlen(output->arrays), index) {
        countStrongReferencesInArray(output->arrays[index]);
    }
    repeat(arrlen(output->structs), index) {
        Instance* inst = output->structs[index];
        if (inst->selfVars.entries != nullptr) {
            repeat(inst->selfVars.capacity, entryIndex) {
                IntRValueEntry* entry = &inst->selfVars.entries[entryIndex];
                if (entry->key != INT_RVALUE_HASHMAP_EMPTY_KEY) {
                    countStrongReference(&entry->value);
                }
            }
        }
    }

    repeat(arrlen(output->arrays), index) {
        if (output->arrays[index]->refCount <= 0) return false;
    }
    repeat(arrlen(output->methods), index) {
        if (output->methods[index]->refCount <= 0) return false;
    }
    repeat(arrlen(output->structs), index) {
        Instance* inst = output->structs[index];
        if (!inst->pinned && inst->refCount <= 0) return false;
    }
    return true;
}

// The decoded-graph container retains every decoded refcounted object. These
// refs are ordinary positive refcounts while the graph is live, so engine
// mutation that drops a serialized strong edge cannot free object memory out
// from under the container's identity/teardown tables. They are internal bulk
// ownership refs, not serialized graph edges, and spike_graph_free releases
// them before bulk-freeing the detached graph.
static void addDecodedContainerRefs(DecodedGraphRoot* output) {
    repeat(arrlen(output->arrays), index) {
        output->arrays[index]->refCount++;
    }
    repeat(arrlen(output->methods), index) {
        output->methods[index]->refCount++;
    }
    repeat(arrlen(output->structs), index) {
        output->structs[index]->refCount++;
    }
    output->containerRefsAdded = true;
}

static void releaseDecodedContainerRefs(DecodedGraphRoot* output) {
    if (!output->containerRefsAdded) return;
    repeat(arrlen(output->arrays), index) {
        if (output->arrays[index]->refCount > 0) output->arrays[index]->refCount--;
    }
    repeat(arrlen(output->methods), index) {
        if (output->methods[index]->refCount > 0) output->methods[index]->refCount--;
    }
    repeat(arrlen(output->structs), index) {
        if (output->structs[index]->refCount > 0) output->structs[index]->refCount--;
    }
    output->containerRefsAdded = false;
}

RValue* spike_graph_decode(const uint8_t* bytes, size_t len) {
    if (bytes == nullptr || len < 16) return nullptr;

    GraphReader headerReader = { bytes, len, 0, false };
    uint8_t magic[SPIKE_GRAPH_MAGIC_SIZE] = {0};
    readBytes(&headerReader, magic, sizeof(magic));
    static const uint8_t expectedMagic[SPIKE_GRAPH_MAGIC_SIZE] = { 'V', 'S', 'P', 'G', 'R', 'P', 'H', '1' };
    uint8_t version = readU8(&headerReader);
    uint8_t realWidth = readU8(&headerReader);
    uint8_t endian = readU8(&headerReader);
    uint8_t flags = readU8(&headerReader);
    uint32_t reserved = readU32(&headerReader);
    if (headerReader.failed || memcmp(magic, expectedMagic, sizeof(magic)) != 0 ||
        version != SPIKE_GRAPH_VERSION || realWidth != sizeof(GMLReal) ||
        endian != SPIKE_GRAPH_ENDIAN_LITTLE || flags != 0 || reserved != 0) {
        return nullptr;
    }

    DecodedGraphRoot* output = (DecodedGraphRoot*) safeCalloc(1, sizeof(DecodedGraphRoot));
    output->magic = DECODED_GRAPH_ROOT_MAGIC;

    DecodeContext ctx = {0};
    ctx.reader.data = bytes;
    ctx.reader.length = len;
    ctx.reader.position = headerReader.position;
    ctx.nextId = 1;
    ctx.output = output;
    memset(&ctx.legacyDataWin, 0, sizeof(ctx.legacyDataWin));
    ctx.legacyDataWin.detectedFormat.major = 1;
    memset(&ctx.modernDataWin, 0, sizeof(ctx.modernDataWin));
    ctx.modernDataWin.detectedFormat.major = 2;
    ctx.modernDataWin.detectedFormat.minor = 3;

    decodeValue(&ctx, &output->root);
    if (!ctx.reader.failed && ctx.reader.position != ctx.reader.length) {
        decodeFail(&ctx);
    }
    if (!ctx.reader.failed && !reconstructRefcounts(output)) {
        decodeFail(&ctx);
    }
    if (!ctx.reader.failed) {
        addDecodedContainerRefs(output);
    }

    arrfree(ctx.arraysById);
    arrfree(ctx.methodsById);
    arrfree(ctx.structsById);
    arrfree(ctx.stringsById);

    if (ctx.reader.failed) {
        spike_graph_free(&output->root);
        return nullptr;
    }
    return &output->root;
}

// ===[ Decoded-graph teardown ]===

static DecodedGraphRoot* decodedRootFromValue(RValue* root) {
    if (root == nullptr) return nullptr;
    return (DecodedGraphRoot*) ((char*) root - offsetof(DecodedGraphRoot, root));
}

static void freeOwnedStringInValue(RValue* value) {
    if (value->type == RVALUE_STRING && value->ownsReference && value->string != nullptr) {
        free((void*) value->string);
        value->string = nullptr;
        value->ownsReference = false;
    }
}

static void freeOwnedStringsInArray(GMLArray* array) {
    if (array->type == GML_LEGACY_ARRAY) {
        repeat(array->legacy.rowCount, rowIndex) {
            GMLArrayRow* row = &array->legacy.rows[rowIndex];
            repeat(row->length, columnIndex) {
                freeOwnedStringInValue(&row->data[columnIndex]);
            }
        }
    } else {
        repeat(array->modern.length, index) {
            freeOwnedStringInValue(&array->modern.data[index]);
        }
    }
}

void spike_graph_free(RValue* root) {
    DecodedGraphRoot* output = decodedRootFromValue(root);
    if (output == nullptr || output->magic != DECODED_GRAPH_ROOT_MAGIC) {
        logWarn("spike_graph_free: pointer was not returned by spike_graph_decode\n");
        return;
    }
    output->magic = 0;
    releaseDecodedContainerRefs(output);


    // Free per-RValue owned string copies, but deliberately do not decRef
    // arrays/methods/structs. Refcounted object memory is owned by this
    // detached graph container; following engine decRefs here would either
    // leak pure cycles or free objects while later cycle edges still point at
    // them. Object memory is released directly below after all string scans.
    freeOwnedStringInValue(&output->root);
    repeat(arrlen(output->arrays), index) {
        freeOwnedStringsInArray(output->arrays[index]);
    }
    repeat(arrlen(output->structs), index) {
        Instance* inst = output->structs[index];
        if (inst->selfVars.entries != nullptr) {
            repeat(inst->selfVars.capacity, entryIndex) {
                IntRValueEntry* entry = &inst->selfVars.entries[entryIndex];
                if (entry->key != INT_RVALUE_HASHMAP_EMPTY_KEY) {
                    freeOwnedStringInValue(&entry->value);
                }
            }
        }
    }

    repeat(arrlen(output->internedStrings), index) {
        free(output->internedStrings[index]);
    }
    arrfree(output->internedStrings);

    repeat(arrlen(output->arrays), index) {
        GMLArray* array = output->arrays[index];
        if (array->type == GML_LEGACY_ARRAY) {
            repeat(array->legacy.rowCapacity, rowIndex) {
                free(array->legacy.rows[rowIndex].data);
            }
            free(array->legacy.rows);
        } else {
            free(array->modern.data);
        }
        free(array);
    }
    arrfree(output->arrays);

    repeat(arrlen(output->structs), index) {
        Instance* inst = output->structs[index];
        free(inst->selfVars.entries);
        arrfree(inst->collisionCells);
        free(inst);
    }
    arrfree(output->structs);

    repeat(arrlen(output->methods), index) {
        free(output->methods[index]);
    }
    arrfree(output->methods);

    free(output);
}

uint64_t spike_graph_digest(const RValue* root) {
    size_t length = 0;
    uint8_t* encoded = spike_graph_encode(root, nullptr, &length);
    if (encoded == nullptr) return 0;

    uint64_t hash = UINT64_C(14695981039346656037);
    repeat(length, index) {
        hash ^= encoded[index];
        hash *= UINT64_C(1099511628211);
    }
    free(encoded);
    return hash;
}
