#include "snapshot/spike_graph.h"

#include "gml_array.h"
#include "gml_method.h"
#include "instance.h"
#include "int_rvalue_hashmap.h"
#include "log.h"
#include "spatial_grid.h"
#include "utils.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// gml_array.c/instance.c use the engine logging facade; tests provide the
// platform sink normally supplied by the CLI backend.
void platformLog(const logType type, const char* format, va_list va) {
    (void) type;
    vfprintf(stderr, format, va);
}

// data_win.c is intentionally outside this host-test link closure. The graph
// fixtures still construct real GMLArrays; this is the exact version ordering
// helper implementation needed by GMLArray_create.
bool DataWin_isVersionAtLeast(const DataWin* dw, uint32_t major, uint32_t minor, uint32_t release, uint32_t build) {
    const DetectedFormat* f = &dw->detectedFormat;
    if (f->major != major) return f->major > major;
    if (f->minor != minor) return f->minor > minor;
    if (f->release != release) return f->release > release;
    return f->build >= build;
}

// PHYSICS_SOURCES is linked whole because instance.c calls
// PhysicsEngine_destroyBody. The fixtures never step a physics world, so the
// runner/event callbacks reachable only from live physics simulation are
// inert link-closure stubs here; nowNanos uses the real gettime.c linked by
// the target.
void Runner_executeEventFromObject(Runner* runner, Instance* instance, Instance* other, int32_t startObjectIndex, int32_t eventType, int32_t eventSubtype) {
    (void) runner;
    (void) instance;
    (void) other;
    (void) startObjectIndex;
    (void) eventType;
    (void) eventSubtype;
}

void SpatialGrid_markInstanceAsDirty(SpatialGrid* grid, Instance* instance) {
    (void) grid;
    (void) instance;
}

static int failures = 0;

#define CHECK_TRUE(condition, message) \
    do { \
        if (!(condition)) { \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, message); \
            failures++; \
        } \
    } while (0)

static void initModernDataWin(DataWin* dw) {
    memset(dw, 0, sizeof(*dw));
    dw->detectedFormat.major = 2;
    dw->detectedFormat.minor = 3;
    dw->detectedFormat.release = 0;
    dw->detectedFormat.build = 0;
}

static void storeArrayStrong(GMLArray* parent, int32_t index, GMLArray* child) {
    GMLArray_set(parent, index, RValue_makeArrayWeak(child));
}

static void storeArrayWeakDirect(GMLArray* arr, int32_t index, GMLArray* child) {
    GMLArray_growTo(arr, index + 1);
    RValue* slot = GMLArray_slot(arr, index);
    RValue_free(slot);
    *slot = RValue_makeArrayWeak(child);
}

static void storeMethodStrong(GMLArray* parent, int32_t index, GMLMethod* method) {
    GMLArray_set(parent, index, RValue_makeMethodWeak(method));
}

static void storeStructStrong(GMLArray* parent, int32_t index, Instance* inst) {
    GMLArray_set(parent, index, RValue_makeStructWeak(inst));
}

static void storeWeakStringDirect(GMLArray* arr, int32_t index, const char* text) {
    GMLArray_growTo(arr, index + 1);
    RValue* slot = GMLArray_slot(arr, index);
    RValue_free(slot);
    *slot = RValue_makeString(text);
}

static bool pointerSeen(const void** seen, const void* ptr) {
    repeat(arrlen(seen), i) {
        if (seen[i] == ptr) return true;
    }
    return false;
}

static void checkPositiveRefcountsValue(RValue value, const void*** seen, const char* fixtureName) {
    if (value.type == RVALUE_ARRAY && value.array != nullptr) {
        GMLArray* arr = value.array;
        CHECK_TRUE(arr->refCount > 0, "array refcount reconstruction is positive");
        if (pointerSeen(*seen, arr)) return;
        arrput(*seen, (const void*) arr);
        if (arr->type == GML_LEGACY_ARRAY) {
            repeat(arr->legacy.rowCount, rowIndex) {
                GMLArrayRow* row = &arr->legacy.rows[rowIndex];
                repeat(row->length, columnIndex) {
                    checkPositiveRefcountsValue(row->data[columnIndex], seen, fixtureName);
                }
            }
        } else {
            repeat(arr->modern.length, index) {
                checkPositiveRefcountsValue(arr->modern.data[index], seen, fixtureName);
            }
        }
#if IS_WAD17_OR_HIGHER_ENABLED
    } else if (value.type == RVALUE_METHOD && value.method != nullptr) {
        CHECK_TRUE(value.method->refCount > 0, "method refcount reconstruction is positive");
#endif
    } else if (value.type == RVALUE_STRUCT && value.structInst != nullptr) {
        Instance* inst = value.structInst;
        CHECK_TRUE(inst->refCount > 0, "struct refcount reconstruction is positive");
        if (pointerSeen(*seen, inst)) return;
        arrput(*seen, (const void*) inst);
        if (inst->selfVars.entries != nullptr) {
            repeat(inst->selfVars.capacity, index) {
                IntRValueEntry* entry = &inst->selfVars.entries[index];
                if (entry->key != INT_RVALUE_HASHMAP_EMPTY_KEY) {
                    checkPositiveRefcountsValue(entry->value, seen, fixtureName);
                }
            }
        }
    }
    (void) fixtureName;
}

static void checkPositiveRefcounts(RValue* root, const char* fixtureName) {
    const void** seen = nullptr;
    checkPositiveRefcountsValue(*root, &seen, fixtureName);
    arrfree(seen);
}

// Encodes, decodes, proves digest parity and byte-stable re-encode, and checks
// that every reachable live refcounted object has a positive reconstructed
// refcount. Returns the decoded graph for fixture-specific assertions; caller
// frees it with spike_graph_free.
static RValue* assertRoundTrip(const char* fixtureName, const RValue* root) {
    size_t encodedLength = 0;
    GraphInternTables* tables = spike_graph_intern_tables_create();
    uint8_t* encoded = spike_graph_encode(root, tables, &encodedLength);
    spike_graph_intern_tables_destroy(tables);
    CHECK_TRUE(encoded != nullptr, "encode succeeds");
    CHECK_TRUE(encodedLength > 0, "encode emits bytes");
    if (encoded == nullptr) return nullptr;

    RValue* decoded = spike_graph_decode(encoded, encodedLength);
    CHECK_TRUE(decoded != nullptr, "decode succeeds");
    if (decoded == nullptr) {
        free(encoded);
        return nullptr;
    }

    uint64_t originalDigest = spike_graph_digest(root);
    uint64_t decodedDigest = spike_graph_digest(decoded);
    CHECK_TRUE(originalDigest == decodedDigest, "digest(decode(encode(v))) == digest(v)");

    size_t reencodedLength = 0;
    GraphInternTables* reencodeTables = spike_graph_intern_tables_create();
    uint8_t* reencoded = spike_graph_encode(decoded, reencodeTables, &reencodedLength);
    spike_graph_intern_tables_destroy(reencodeTables);
    CHECK_TRUE(reencoded != nullptr, "re-encode succeeds");
    if (reencoded != nullptr) {
        CHECK_TRUE(reencodedLength == encodedLength, "re-encode length matches original encode length");
        if (reencodedLength == encodedLength) {
            CHECK_TRUE(memcmp(encoded, reencoded, encodedLength) == 0, "encode(decode(encode(v))) is byte-identical");
        }
        free(reencoded);
    }

    checkPositiveRefcounts(decoded, fixtureName);
    free(encoded);
    if (failures == 0) {
        printf("%s: round-trip PASS\n", fixtureName);
    }
    return decoded;
}

static uint64_t doubleBits(double value) {
    uint64_t bits = 0;
    memcpy(&bits, &value, sizeof(bits));
    return bits;
}

static double doubleFromBits(uint64_t bits) {
    double value = 0.0;
    memcpy(&value, &bits, sizeof(value));
    return value;
}

static void fixtureA(DataWin* dw) {
    GMLArray* a = GMLArray_create(dw, 1);
    RValue root = RValue_makeArray(a);
    storeArrayStrong(a, 0, a);

    RValue* decoded = assertRoundTrip("fixture A pure array cycle", &root);
    if (decoded != nullptr) {
        CHECK_TRUE(decoded->type == RVALUE_ARRAY && decoded->array != nullptr, "fixture A decoded root is an array");
        if (decoded->type == RVALUE_ARRAY && decoded->array != nullptr) {
            GMLArray* decodedArray = decoded->array;
            RValue* selfSlot = GMLArray_slot(decodedArray, 0);
            CHECK_TRUE(selfSlot != nullptr, "fixture A self slot exists");
            if (selfSlot != nullptr) {
                CHECK_TRUE(selfSlot->type == RVALUE_ARRAY && selfSlot->array == decodedArray,
                    "fixture A self-reference preserves identity");
                CHECK_TRUE(selfSlot->ownsReference, "fixture A self-reference remains a strong reference");
            }
            CHECK_TRUE(decodedArray->refCount == 3, "fixture A reconstructs root+self strong refs plus the decoded-graph container ref");
        }
        spike_graph_free(decoded);
    }

    // Break the original cycle's ownership edge before using the ordinary
    // refcounted teardown path for the root-owned reference.
    RValue* originalSelfSlot = GMLArray_slot(a, 0);
    originalSelfSlot->ownsReference = false;
    GMLArray_decRef(a); // discard the strong edge represented by that slot
    RValue_free(&root);
}

static void fixtureB(DataWin* dw) {
    GMLArray* rootArray = GMLArray_create(dw, 2);
    RValue root = RValue_makeArray(rootArray);

    GMLArray* shared = GMLArray_create(dw, 1);
    shared->owner = (void*) (uintptr_t) 424242;
    GMLArray_set(shared, 0, RValue_makeReal(7.0));

    Instance* left = Instance_create(1001, STRUCT_OBJECT_INDEX, 0, 0);
    Instance* right = Instance_create(1002, STRUCT_OBJECT_INDEX, 0, 0);
    Instance_setSelfVar(left, 7, RValue_makeArrayWeak(shared));
    Instance_setSelfVar(right, 7, RValue_makeArrayWeak(shared));
    // Drop the constructor's owning reference: exactly the two struct fields
    // now own the shared array.
    GMLArray_decRef(shared);

    storeStructStrong(rootArray, 0, left);
    storeStructStrong(rootArray, 1, right);

    RValue* decoded = assertRoundTrip("fixture B shared array across structs", &root);
    if (decoded != nullptr) {
        RValue* leftValue = GMLArray_slot(decoded->array, 0);
        RValue* rightValue = GMLArray_slot(decoded->array, 1);
        CHECK_TRUE(leftValue != nullptr && leftValue->type == RVALUE_STRUCT, "fixture B left struct exists");
        CHECK_TRUE(rightValue != nullptr && rightValue->type == RVALUE_STRUCT, "fixture B right struct exists");
        if (leftValue != nullptr && rightValue != nullptr && leftValue->type == RVALUE_STRUCT && rightValue->type == RVALUE_STRUCT) {
            RValue* leftField = IntRValueHashMap_findSlot(&leftValue->structInst->selfVars, 7);
            RValue* rightField = IntRValueHashMap_findSlot(&rightValue->structInst->selfVars, 7);
            CHECK_TRUE(leftField != nullptr && leftField->type == RVALUE_ARRAY, "fixture B left field is an array");
            CHECK_TRUE(rightField != nullptr && rightField->type == RVALUE_ARRAY, "fixture B right field is an array");
            if (leftField != nullptr && rightField != nullptr && leftField->type == RVALUE_ARRAY && rightField->type == RVALUE_ARRAY) {
                CHECK_TRUE(leftField->array == rightField->array, "fixture B shared array stays one object");
                CHECK_TRUE(leftField->array->owner == (void*) (uintptr_t) 424242, "fixture B u64 owner token round-trips");
                CHECK_TRUE(leftField->array->refCount == 3, "fixture B shared array reconstructs two strong refs plus the decoded-graph container ref");

                GMLArray_set(leftField->array, 0, RValue_makeReal(99.25));
                RValue* seenThroughRight = GMLArray_slot(rightField->array, 0);
                CHECK_TRUE(seenThroughRight != nullptr && seenThroughRight->type == RVALUE_REAL && seenThroughRight->real == 99.25,
                    "fixture B mutation through ref 1 is visible through ref 2");
            }
        }
        spike_graph_free(decoded);
    }

    RValue_free(&root);
    Instance_free(left);
    Instance_free(right);
}

static void fixtureC(DataWin* dw) {
    GMLArray* rootArray = GMLArray_create(dw, 3);
    RValue root = RValue_makeArray(rootArray);

    GMLMethod* sharedMethod = GMLMethod_create(42, 10001);
    storeMethodStrong(rootArray, 0, sharedMethod);
    storeMethodStrong(rootArray, 1, sharedMethod);
    GMLMethod_decRef(sharedMethod); // drop creator ref; root slots hold the two strong refs

    GMLMethod* unresolved = GMLMethod_createUnresolved("scr_missing_vertical_slice", 10002);
    storeMethodStrong(rootArray, 2, unresolved);
    GMLMethod_decRef(unresolved); // drop creator ref; root slot holds the strong ref

    RValue* decoded = assertRoundTrip("fixture C shared and unresolved methods", &root);
    if (decoded != nullptr) {
        RValue* first = GMLArray_slot(decoded->array, 0);
        RValue* second = GMLArray_slot(decoded->array, 1);
        RValue* unresolvedValue = GMLArray_slot(decoded->array, 2);
        CHECK_TRUE(first != nullptr && first->type == RVALUE_METHOD, "fixture C first method exists");
        CHECK_TRUE(second != nullptr && second->type == RVALUE_METHOD, "fixture C second method exists");
        if (first != nullptr && second != nullptr && first->type == RVALUE_METHOD && second->type == RVALUE_METHOD) {
            CHECK_TRUE(first->method == second->method, "fixture C shared script method stays one object");
            CHECK_TRUE(first->method->codeIndex == 42 && first->method->boundInstanceId == 10001,
                "fixture C script method fields round-trip");
            CHECK_TRUE(first->method->refCount == 3, "fixture C shared method reconstructs two strong refs plus the decoded-graph container ref");
        }
        CHECK_TRUE(unresolvedValue != nullptr && unresolvedValue->type == RVALUE_METHOD, "fixture C unresolved method exists");
        if (unresolvedValue != nullptr && unresolvedValue->type == RVALUE_METHOD) {
            GMLMethod* decodedUnresolved = unresolvedValue->method;
            CHECK_TRUE(decodedUnresolved->codeIndex == -1 && decodedUnresolved->boundInstanceId == 10002,
                "fixture C unresolved method fields round-trip");
            CHECK_TRUE(decodedUnresolved->unresolvedName != nullptr &&
                strcmp(decodedUnresolved->unresolvedName, "scr_missing_vertical_slice") == 0,
                "fixture C unresolved method name round-trips");
        }
        spike_graph_free(decoded);
    }

    RValue_free(&root);
}

static void fixtureD(DataWin* dw) {
    enum { REAL_COUNT = 5 };
    GMLArray* rootArray = GMLArray_create(dw, REAL_COUNT);
    RValue root = RValue_makeArray(rootArray);

    const uint64_t expectedBits[REAL_COUNT] = {
        0x0000000000000000ULL, // +0.0
        0x8000000000000000ULL, // -0.0
        0x7ff0000000000000ULL, // +infinity
        0x7ff8000000000001ULL, // NaN payload
        0
    };
    uint64_t bigBits = doubleBits(1e308);
    for (int i = 0; i < REAL_COUNT; i++) {
        uint64_t bits = i == 4 ? bigBits : expectedBits[i];
        GMLArray_set(rootArray, i, RValue_makeReal((GMLReal) doubleFromBits(bits)));
    }

    RValue* decoded = assertRoundTrip("fixture D real bit patterns", &root);
    if (decoded != nullptr) {
        for (int i = 0; i < REAL_COUNT; i++) {
            RValue* value = GMLArray_slot(decoded->array, i);
            CHECK_TRUE(value != nullptr && value->type == RVALUE_REAL, "fixture D decoded value is real");
            if (value != nullptr && value->type == RVALUE_REAL) {
                uint64_t expected = i == 4 ? bigBits : expectedBits[i];
                uint64_t actual = doubleBits((double) value->real);
                CHECK_TRUE(memcmp(&expected, &actual, sizeof(uint64_t)) == 0,
                    "fixture D real bit pattern round-trips exactly");
            }
        }
        spike_graph_free(decoded);
    }

    RValue_free(&root);
}

static void fixtureE(DataWin* dw) {
    enum { VALUE_COUNT = 8 };
    GMLArray* rootArray = GMLArray_create(dw, VALUE_COUNT);
    RValue root = RValue_makeArray(rootArray);

    GMLArray_set(rootArray, 0, RValue_makeUndefined());
    GMLArray_set(rootArray, 1, RValue_makeString("owned string bytes"));
    storeWeakStringDirect(rootArray, 2, "weak string bytes");
    GMLArray_set(rootArray, 3, RValue_makeInt32(INT32_MIN));
    GMLArray_set(rootArray, 4, RValue_makeInt64(-9223372036854775807LL));
    GMLArray_set(rootArray, 5, RValue_makeBool(true));
    GMLArray_set(rootArray, 6, RValue_makeAssetRef(17, ASSET_TYPE_SPRITE));
    GMLArray_set(rootArray, 7, RValue_makeInstanceRef(100000));

    RValue* decoded = assertRoundTrip("fixture E scalar kinds and asset refs", &root);
    if (decoded != nullptr) {
        RValue* undefinedValue = GMLArray_slot(decoded->array, 0);
        RValue* ownedString = GMLArray_slot(decoded->array, 1);
        RValue* weakString = GMLArray_slot(decoded->array, 2);
        RValue* int32Value = GMLArray_slot(decoded->array, 3);
        RValue* int64Value = GMLArray_slot(decoded->array, 4);
        RValue* boolValue = GMLArray_slot(decoded->array, 5);
        RValue* assetRef = GMLArray_slot(decoded->array, 6);
        RValue* instanceRef = GMLArray_slot(decoded->array, 7);

        CHECK_TRUE(undefinedValue != nullptr && undefinedValue->type == RVALUE_UNDEFINED, "fixture E undefined round-trips");
        CHECK_TRUE(ownedString != nullptr && ownedString->type == RVALUE_STRING && ownedString->ownsReference &&
            strcmp(ownedString->string, "owned string bytes") == 0, "fixture E owned string round-trips");
        CHECK_TRUE(weakString != nullptr && weakString->type == RVALUE_STRING && !weakString->ownsReference &&
            strcmp(weakString->string, "weak string bytes") == 0, "fixture E weak string round-trips");
        CHECK_TRUE(int32Value != nullptr && int32Value->type == RVALUE_INT32 && int32Value->int32 == INT32_MIN,
            "fixture E int32 round-trips");
        CHECK_TRUE(int64Value != nullptr && int64Value->type == RVALUE_INT64 && int64Value->int64 == -9223372036854775807LL,
            "fixture E int64 round-trips");
        CHECK_TRUE(boolValue != nullptr && boolValue->type == RVALUE_BOOL && boolValue->int32 == 1,
            "fixture E bool round-trips");
        CHECK_TRUE(assetRef != nullptr && assetRef->type == RVALUE_ASSETREF && assetRef->int32 == 17 &&
            assetRef->assetRefType == ASSET_TYPE_SPRITE, "fixture E RVALUE_ASSETREF round-trips");
        CHECK_TRUE(instanceRef != nullptr && instanceRef->type == RVALUE_INT32 && instanceRef->int32 == 100000 &&
            instanceRef->assetRefType == ASSET_TYPE_INSTANCE,
            "fixture E INT32 + ASSET_TYPE_INSTANCE legal combo round-trips");
        spike_graph_free(decoded);
    }

    RValue_free(&root);
}

static void expectEncodeFailure(const char* message, const RValue* root) {
    size_t encodedLength = 0;
    uint8_t* encoded = spike_graph_encode(root, nullptr, &encodedLength);
    CHECK_TRUE(encoded == nullptr, message);
    free(encoded);
}

static void fixtureF(DataWin* dw) {
    // A weak-only object cannot satisfy decode-time positive-refcount closure;
    // encode must reject it rather than emitting bytes that decode rejects.
    GMLArray* weakOnlyRootArray = GMLArray_create(dw, 1);
    RValue weakOnlyRoot = RValue_makeArray(weakOnlyRootArray);
    GMLArray* weakOnlyChild = GMLArray_create(dw, 0);
    storeArrayWeakDirect(weakOnlyRootArray, 0, weakOnlyChild);
    expectEncodeFailure("fixture F weak-only array closure is rejected at encode time", &weakOnlyRoot);
    RValue_free(&weakOnlyRoot);
    GMLArray_decRef(weakOnlyChild);

    // The same object is legal when at least one serialized strong reference
    // exists; additional weak references remain non-owning views of that object.
    GMLArray* rootArray = GMLArray_create(dw, 2);
    RValue root = RValue_makeArray(rootArray);
    GMLArray* shared = GMLArray_create(dw, 1);
    GMLArray_set(shared, 0, RValue_makeReal(11.0));
    storeArrayStrong(rootArray, 0, shared);
    storeArrayWeakDirect(rootArray, 1, shared);
    GMLArray_decRef(shared); // drop creator ref; the strong root slot owns the serialized object

    RValue* decoded = assertRoundTrip("fixture F strong plus weak array references", &root);
    if (decoded != nullptr) {
        RValue* strongSlot = GMLArray_slot(decoded->array, 0);
        RValue* weakSlot = GMLArray_slot(decoded->array, 1);
        CHECK_TRUE(strongSlot != nullptr && strongSlot->type == RVALUE_ARRAY && strongSlot->ownsReference,
            "fixture F strong slot stays strong");
        CHECK_TRUE(weakSlot != nullptr && weakSlot->type == RVALUE_ARRAY && !weakSlot->ownsReference,
            "fixture F weak slot stays weak");
        if (strongSlot != nullptr && weakSlot != nullptr && strongSlot->type == RVALUE_ARRAY && weakSlot->type == RVALUE_ARRAY) {
            CHECK_TRUE(strongSlot->array == weakSlot->array, "fixture F strong and weak slots share one array object");
            CHECK_TRUE(strongSlot->array->refCount == 2,
                "fixture F shared array reconstructs one strong ref plus the decoded-graph container ref");
        }
        spike_graph_free(decoded);
    }

    RValue_free(&root);
}

static void fixtureG(DataWin* dw) {
    GMLArray* rootArray = GMLArray_create(dw, 2);
    RValue root = RValue_makeArray(rootArray);
    GMLArray* shared = GMLArray_create(dw, 1);
    GMLArray_set(shared, 0, RValue_makeReal(5.0));
    storeArrayStrong(rootArray, 0, shared);
    storeArrayWeakDirect(rootArray, 1, shared);
    GMLArray_decRef(shared); // decoded child starts with exactly one serialized strong edge

    RValue* decoded = assertRoundTrip("fixture G decoded child replacement before free", &root);
    if (decoded != nullptr) {
        RValue* strongSlot = GMLArray_slot(decoded->array, 0);
        RValue* weakSlot = GMLArray_slot(decoded->array, 1);
        CHECK_TRUE(strongSlot != nullptr && strongSlot->type == RVALUE_ARRAY && strongSlot->array != nullptr,
            "fixture G strong child slot exists");
        CHECK_TRUE(weakSlot != nullptr && weakSlot->type == RVALUE_ARRAY && weakSlot->array != nullptr,
            "fixture G weak child slot exists");
        if (strongSlot != nullptr && weakSlot != nullptr && strongSlot->type == RVALUE_ARRAY && weakSlot->type == RVALUE_ARRAY &&
            strongSlot->array != nullptr && strongSlot->array == weakSlot->array) {
            GMLArray* decodedChild = strongSlot->array;
            CHECK_TRUE(decodedChild->refCount == 2,
                "fixture G child starts with one serialized strong ref plus the container ref");
            GMLArray_set(decoded->array, 0, RValue_makeReal(123.0));
            CHECK_TRUE(decodedChild->refCount == 1,
                "fixture G container ref keeps the child alive after the engine strong ref is dropped");
            RValue* replacedSlot = GMLArray_slot(decoded->array, 0);
            CHECK_TRUE(replacedSlot != nullptr && replacedSlot->type == RVALUE_REAL && replacedSlot->real == 123.0,
                "fixture G scalar replacement lands in the root array");
            CHECK_TRUE(weakSlot->array == decodedChild && !weakSlot->ownsReference,
                "fixture G weak slot still points at the live container-retained child");
        }
        // Must not double-free the child whose only engine strong ref was dropped above.
        spike_graph_free(decoded);
    }

    RValue_free(&root);
}

static void writeTestU32LE(uint8_t* bytes, size_t* position, uint32_t value) {
    bytes[(*position)++] = (uint8_t) (value & 0xffu);
    bytes[(*position)++] = (uint8_t) ((value >> 8) & 0xffu);
    bytes[(*position)++] = (uint8_t) ((value >> 16) & 0xffu);
    bytes[(*position)++] = (uint8_t) ((value >> 24) & 0xffu);
}

static size_t makeScalarGraphBytes(uint8_t* bytes, uint8_t type, bool ownsReference, uint8_t gmlStackType, uint8_t assetRefType) {
    static const uint8_t magic[8] = { 'V', 'S', 'P', 'G', 'R', 'P', 'H', '1' };
    size_t position = 0;
    memcpy(bytes + position, magic, sizeof(magic));
    position += sizeof(magic);
    bytes[position++] = 1; // version
    bytes[position++] = (uint8_t) sizeof(GMLReal);
    bytes[position++] = 1; // little endian
    bytes[position++] = 0; // flags
    writeTestU32LE(bytes, &position, 0); // reserved

    bytes[position++] = type;
    bytes[position++] = ownsReference ? 1 : 0;
    bytes[position++] = gmlStackType;
    bytes[position++] = assetRefType;

    size_t payloadSize = 0;
    if (type == RVALUE_INT32 || type == RVALUE_BOOL || type == RVALUE_ASSETREF) {
        payloadSize = 4;
    } else if (type == RVALUE_REAL) {
        payloadSize = sizeof(GMLReal);
#ifndef NO_RVALUE_INT64
    } else if (type == RVALUE_INT64) {
        payloadSize = 8;
#endif
    }
    memset(bytes + position, 0, payloadSize);
    position += payloadSize;
    return position;
}

static void expectScalarDecodeFailure(const char* message, uint8_t type, bool ownsReference, uint8_t gmlStackType, uint8_t assetRefType) {
    uint8_t bytes[64] = {0};
    size_t length = makeScalarGraphBytes(bytes, type, ownsReference, gmlStackType, assetRefType);
    RValue* decoded = spike_graph_decode(bytes, length);
    CHECK_TRUE(decoded == nullptr, message);
    if (decoded != nullptr) spike_graph_free(decoded);
}

static void fixtureH(void) {
    RValue badInt32AssetType = RValue_makeInt32(7);
    badInt32AssetType.assetRefType = ASSET_TYPE_SPRITE;
    expectEncodeFailure("fixture H encode rejects INT32 with non-instance asset type", &badInt32AssetType);

    RValue badScalarOwner = RValue_makeReal(1.0);
    badScalarOwner.ownsReference = true;
    expectEncodeFailure("fixture H encode rejects ownsReference on a scalar real", &badScalarOwner);

    RValue badAssetRefOwner = RValue_makeAssetRef(17, ASSET_TYPE_SPRITE);
    badAssetRefOwner.ownsReference = true;
    expectEncodeFailure("fixture H encode rejects ownsReference on an asset ref", &badAssetRefOwner);

    expectScalarDecodeFailure("fixture H decode rejects INT32 with non-instance asset type",
        RVALUE_INT32, false, GML_TYPE_INT32, ASSET_TYPE_SPRITE);
    expectScalarDecodeFailure("fixture H decode rejects ownsReference on a scalar real",
        RVALUE_REAL, true, GML_TYPE_DOUBLE, 0);
    expectScalarDecodeFailure("fixture H decode rejects ownsReference on an asset ref",
        RVALUE_ASSETREF, true, GML_TYPE_INT32, ASSET_TYPE_SPRITE);
}

int main(void) {
    DataWin dw;
    initModernDataWin(&dw);

    fixtureA(&dw);
    fixtureB(&dw);
    fixtureC(&dw);
    fixtureD(&dw);
    fixtureE(&dw);
    fixtureF(&dw);
    fixtureG(&dw);
    fixtureH();

    if (failures != 0) {
        fprintf(stderr, "spike_graph: %d failure(s)\n", failures);
        return 1;
    }
    puts("spike_graph fixtures A-H: PASS");
    return 0;
}
