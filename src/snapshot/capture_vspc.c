#include "snapshot/capture_vspc.h"

#include "runner.h"
#include "instance.h"
#include "vm.h"
#include "snapshot/capture_common.h"
#include "snapshot/sha256.h"
#include "stb_ds.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

#define VSPC_GRID_WIDTH 23
#define VSPC_GRID_HEIGHT 4
#define VSPC_LINEAGE_CELL_COUNT 18

typedef struct {
    int32_t x;
    int32_t y;
} VspcCell;

/* Ascending (x,y) lexicographic union of the donor lineage counters and
 * timestamps. Indexing the live grid itself remains row-major x + y*width. */
static const VspcCell vspcLineageCells[VSPC_LINEAGE_CELL_COUNT] = {
    {2, 0}, {2, 1}, {2, 2}, {2, 3},
    {4, 2}, {4, 3},
    {5, 2}, {5, 3},
    {6, 1}, {6, 3},
    {8, 0}, {8, 1},
    {9, 0}, {9, 1}, {9, 2}, {9, 3},
    {10, 0}, {10, 1}
};


static bool capture_vspc_error(CaptureInstancesError* error, const char* message) {
    return capture_common_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE, "VSPC %s", message);
}

static bool capture_vspc_find_inventory_object(Runner* runner, int32_t* outObjectIndex) {
    *outObjectIndex = -1;
    if (runner->dataWin == nullptr) return false;
    for (uint32_t i = 0; i < runner->dataWin->objt.count; i++) {
        const GameObject* object = &runner->dataWin->objt.objects[i];
        if (!object->present || object->name == nullptr) continue;
        if (strcmp(object->name, "obj_inventory") == 0) {
            *outObjectIndex = (int32_t)i;
            return true;
        }
    }
    return false;
}

/* Mirror VM_findInstanceByTarget object-index resolution exactly: the first
 * ACTIVE instance in the descendant-inclusive object bucket, live instances
 * only (destroyed instances are never active, so the active test alone is the
 * VM's exact rule). Banked copies in savedRoomStates are invisible to the VM
 * and never participate. Multiplicity is genuine donor game state, not an
 * inconsistency: rm_room7 carries an authored persistent obj_inventory while
 * the boot instance keeps traveling as a persistent, so later rooms run with
 * two live copies. Object-index variable access in the VM deterministically
 * resolves to the first active bucket entry, and this digest must hash the
 * grid the game itself observes rather than fail on an overstrict uniqueness
 * assumption. The oracle's cross-generation comparison remains sound because
 * faithful restore reproduces the same bucket order. */
static Instance* capture_vspc_resolve_live_inventory(Runner* runner, int32_t objectIndex) {
    if (objectIndex < 0 || runner->dataWin == nullptr ||
        (uint32_t)objectIndex >= runner->dataWin->objt.count) return nullptr;
    if (runner->instancesByObject != nullptr) {
        Instance** bucket = runner->instancesByObject[objectIndex];
        for (size_t i = 0; i < (size_t)arrlen(bucket); i++) {
            Instance* instance = bucket[i];
            if (instance != nullptr && instance->active) return instance;
        }
        return nullptr;
    }
    /* The per-object bucket table is allocated unconditionally when the runner
     * loads a data.win, so a null table occurs only in synthetic test fixtures.
     * Bucket order and per-object relative order inside runner->instances are
     * the same sequence (every mutation appends to both in lockstep), so the
     * array scan reproduces the VM pick for exact object matches; descendant
     * inclusion is a bucket-only structure and obj_inventory has no children in
     * practice, so the approximation never diverges in production. */
    for (size_t i = 0; i < (size_t)arrlen(runner->instances); i++) {
        Instance* instance = runner->instances[i];
        if (instance != nullptr && instance->active && instance->objectIndex == objectIndex) return instance;
    }
    return nullptr;
}

static bool capture_vspc_find_player_info_var(Runner* runner, int32_t* outVarId, CaptureInstancesError* error) {
    *outVarId = -1;
    if (runner->dataWin == nullptr) {
        return capture_vspc_error(error, "cannot resolve ds_player_info without dataWin");
    }
    bool found = false;
    for (uint32_t i = 0; i < runner->dataWin->vari.variableCount; i++) {
        const Variable* variable = &runner->dataWin->vari.variables[i];
        if (variable->name == nullptr || strcmp(variable->name, "ds_player_info") != 0 ||
            variable->instanceType != INSTANCE_SELF) continue;
        if (found) {
            return capture_vspc_error(error, "ds_player_info VARI resolution is ambiguous");
        }
        found = true;
        *outVarId = variable->varID;
    }
    if (!found) {
        return capture_vspc_error(error, "ds_player_info VARI self variable not found");
    }
    return true;
}

static bool capture_vspc_grid_index(const RValue* value, int32_t* outIndex) {
    if (value->type == RVALUE_INT32) {
        *outIndex = value->int32;
        return true;
    }
    if (value->type == RVALUE_INT64) {
        if (value->int64 < INT32_MIN || value->int64 > INT32_MAX) return false;
        *outIndex = (int32_t)value->int64;
        return true;
    }
    if (value->type == RVALUE_REAL) {
        double number = (double)value->real;
        if (!isfinite(number) || number < (double)INT32_MIN || number > (double)INT32_MAX) return false;
        int32_t index = (int32_t)number;
        if ((double)index != number) return false;
        *outIndex = index;
        return true;
    }
    return false;
}

static bool capture_vspc_resolve_grid(Runner* runner, Instance* inventory, DsGrid const** outGrid,
                                      CaptureInstancesError* error) {
    int32_t varId = -1;
    if (!capture_vspc_find_player_info_var(runner, &varId, error)) return false;
    RValue value = Instance_getSelfVar(inventory, varId);
    int32_t slot = -1;
    if (!capture_vspc_grid_index(&value, &slot)) {
        return capture_vspc_error(error, "ds_player_info is absent or is not an integral ds_grid id");
    }
    if (slot < 0 || slot >= arrlen(runner->dsGridPool)) {
        return capture_vspc_error(error, "ds_player_info ds_grid id outside pool");
    }
    const DsGrid* grid = &runner->dsGridPool[slot];
    if (grid->freed) {
        return capture_vspc_error(error, "ds_player_info names a freed ds_grid");
    }
    if (grid->width != VSPC_GRID_WIDTH || grid->height != VSPC_GRID_HEIGHT || grid->items == nullptr) {
        return capture_vspc_error(error, "ds_player_info live ds_grid is not 23x4");
    }
    *outGrid = grid;
    return true;
}

static bool capture_vspc_utf8_valid(const uint8_t* bytes, size_t len) {
    size_t i = 0;
    while (i < len) {
        uint8_t c = bytes[i];
        if (c == 0) return false;
        if (c < 0x80) {
            i++;
            continue;
        }
        uint32_t codepoint = 0;
        size_t continuation = 0;
        if (c >= 0xc2 && c <= 0xdf) {
            codepoint = c & 0x1f;
            continuation = 1;
        } else if (c >= 0xe0 && c <= 0xef) {
            codepoint = c & 0x0f;
            continuation = 2;
        } else if (c >= 0xf0 && c <= 0xf4) {
            codepoint = c & 0x07;
            continuation = 3;
        } else {
            return false;
        }
        if (i + continuation >= len) return false;
        for (size_t j = 1; j <= continuation; j++) {
            uint8_t cc = bytes[i + j];
            if ((cc & 0xc0) != 0x80) return false;
            codepoint = (codepoint << 6) | (uint32_t)(cc & 0x3f);
        }
        if ((continuation == 2 && codepoint < 0x800) ||
            (continuation == 3 && codepoint < 0x10000) ||
            codepoint > 0x10ffff ||
            (codepoint >= 0xd800 && codepoint <= 0xdfff)) return false;
        i += continuation + 1;
    }
    return true;
}

static void capture_vspc_sha_u32le(Sha256* sha, uint32_t value) {
    uint8_t bytes[4] = {
        (uint8_t)(value & 0xffu),
        (uint8_t)((value >> 8) & 0xffu),
        (uint8_t)((value >> 16) & 0xffu),
        (uint8_t)((value >> 24) & 0xffu)
    };
    sha256_update(sha, bytes, sizeof(bytes));
}

static void capture_vspc_sha_f64le(Sha256* sha, double value) {
    uint64_t bits = 0;
    memcpy(&bits, &value, sizeof(bits));
    // Normalize both zero bit patterns bit-wise. A floating-point equality
    // rewrite (value == 0.0) is not observable enough: Release optimization
    // may fold it away and leave -0.0 bytes in the canonical digest stream.
    if ((bits & UINT64_C(0x7fffffffffffffff)) == 0) bits = 0;
    uint8_t bytes[8];
    for (size_t i = 0; i < sizeof(bytes); i++) bytes[i] = (uint8_t)((bits >> (i * 8)) & 0xffu);
    sha256_update(sha, bytes, sizeof(bytes));
}

static bool capture_vspc_hash_cell(Sha256* sha, const RValue* cell, int32_t x, int32_t y,
                                   CaptureInstancesError* error) {
    uint8_t tag = 0;
    switch (cell->type) {
        case RVALUE_UNDEFINED:
            tag = 0;
            sha256_update(sha, &tag, 1);
            return true;
        case RVALUE_BOOL:
            tag = 1;
            sha256_update(sha, &tag, 1);
            tag = cell->int32 ? 1 : 0;
            sha256_update(sha, &tag, 1);
            return true;
        case RVALUE_INT32:
        case RVALUE_INT64:
        case RVALUE_REAL: {
            double number;
            if (cell->type == RVALUE_INT32) number = (double)cell->int32;
            else if (cell->type == RVALUE_INT64) number = (double)cell->int64;
            else number = (double)cell->real;
            if (!isfinite(number)) {
                return capture_common_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                    "VSPC lineage cell (%d,%d) contains non-finite REAL", x, y);
            }
            tag = 4;
            sha256_update(sha, &tag, 1);
            capture_vspc_sha_f64le(sha, number);
            return true;
        }
        case RVALUE_STRING: {
            if (cell->string == nullptr) {
                return capture_common_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                    "VSPC lineage cell (%d,%d) contains null STRING", x, y);
            }
            size_t len = strlen(cell->string);
            if (len > UINT32_MAX || !capture_vspc_utf8_valid((const uint8_t*)cell->string, len)) {
                return capture_common_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                    "VSPC lineage cell (%d,%d) contains invalid UTF-8/NUL STRING", x, y);
            }
            tag = 5;
            sha256_update(sha, &tag, 1);
            capture_vspc_sha_u32le(sha, (uint32_t)len);
            sha256_update(sha, cell->string, len);
            return true;
        }
        default:
            return capture_common_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                "VSPC lineage cell (%d,%d) contains non-scalar RValue type %u", x, y, cell->type);
    }
}

static bool capture_vspc_digest(const DsGrid* grid, uint8_t outDigest[32], CaptureInstancesError* error) {
    static const char domain[] = "VSSNAP1-VSPC-v1";
    Sha256 sha;
    sha256_init(&sha);
    sha256_update(&sha, domain, sizeof(domain)); /* includes the pinned NUL terminator */
    for (size_t i = 0; i < VSPC_LINEAGE_CELL_COUNT; i++) {
        int32_t x = vspcLineageCells[i].x;
        int32_t y = vspcLineageCells[i].y;
        const RValue* cell = &grid->items[x + y * grid->width];
        if (!capture_vspc_hash_cell(&sha, cell, x, y, error)) return false;
    }
    sha256_final(&sha, outDigest);
    return true;
}

bool capture_vspc(Runner* runner, uint8_t** outVspcBytes, size_t* outVspcLen,
                  CaptureInstancesError* error) {
    if (outVspcBytes == nullptr || outVspcLen == nullptr) {
        return capture_common_error(error, CAPTURE_INSTANCES_ERROR_INVALID_ARGUMENT, "VSPC output arguments are null");
    }
    *outVspcBytes = nullptr;
    *outVspcLen = 0;
    if (runner == nullptr) {
        return capture_common_error(error, CAPTURE_INSTANCES_ERROR_INVALID_ARGUMENT, "VSPC runner is null");
    }

    int32_t inventoryObjectIndex = -1;
    bool hasObjectType = capture_vspc_find_inventory_object(runner, &inventoryObjectIndex);
    Instance* inventory = hasObjectType
        ? capture_vspc_resolve_live_inventory(runner, inventoryObjectIndex)
        : nullptr;

    VssnapVspc vspc;
    memset(&vspc, 0, sizeof(vspc));
    bool ok = true;
    if (inventory == nullptr) {
        vspc.present = 0;
    } else {
        const DsGrid* grid = nullptr;
        ok = capture_vspc_resolve_grid(runner, inventory, &grid, error) &&
            capture_vspc_digest(grid, vspc.sha256, error);
        vspc.present = ok ? 1 : 0;
    }
    if (ok) {
        const char* invalid = vssnap_vspc_validate_wire_shape(&vspc);
        if (invalid != nullptr) {
            ok = capture_common_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                "VSPC wire validation failed: %s", invalid);
        }
    }
    if (ok) {
        VssnapWireWriter writer;
        vssnap_wire_writer_init(&writer);
        if (!vssnap_vspc_encode_wire(&vspc, &writer)) {
            vssnap_wire_writer_free(&writer);
            ok = capture_common_error(error, CAPTURE_INSTANCES_ERROR_WIRE, "VSPC wire encode failed");
        } else {
            ok = capture_common_finish_writer(&writer, outVspcBytes, outVspcLen, error, "VSPC");
        }
    }
    return ok;
}
