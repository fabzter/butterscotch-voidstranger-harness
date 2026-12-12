#include "snapshot/graph_internal.h"
#include "snapshot/vssnap.h"

#include "int_rvalue_hashmap.h"
#include "stb_ds.h"
#include "utils.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define GRAPH_DECODE_CELL_COST_BYTES UINT64_C(80)
#define GRAPH_DECODE_OBJECT_COST_BYTES UINT64_C(384)

typedef struct {
  GMLArray *object;
  uint32_t strongCount;
} DecArrayEntry;

typedef struct {
  GMLMethod *object;
  uint32_t strongCount;
} DecMethodEntry;

typedef struct {
  Instance *object;
  uint32_t strongCount;
  uint32_t registryCount;
  uint32_t staticCount;
  uint32_t globalCount;
} DecStructEntry;

typedef struct {
  Instance *object;
  uint32_t registryCount;
  uint32_t staticCount;
  uint32_t globalCount;
} DecInstanceEntry;

struct GraphDecoder {
  VMContext *vmContext;
  DataWin *dataWin;
  GraphErrorCode code;
  char error[384];
  bool loaded;
  bool finished;

  VssnapGrph *grph;
  DecArrayEntry *arrays;
  DecMethodEntry *methods;
  DecStructEntry *structs;
  DecInstanceEntry *instances;

  // Method names are borrowed by GMLMethod and must not be freed by
  // GMLMethod_decRef. This decoder-owned arena keeps unresolved names alive
  // until GraphDecoder_free.
  char **ownedMethodNames;
  uint64_t memoryEstimate;
};

static bool dec_fail(GraphDecoder *dec, GraphErrorCode code, const char *fmt,
                     ...) {
  if (dec == nullptr)
    return false;
  if (dec->code == GRAPH_ERROR_NONE) {
    dec->code = code;
    va_list args;
    va_start(args, fmt);
    vsnprintf(dec->error, sizeof(dec->error), fmt, args);
    va_end(args);
  }
  return false;
}

static bool dec_account(GraphDecoder *dec, uint64_t bytes) {
  if (bytes > VSSNAP_GRPH_MAX_DECODE_MEMORY_BYTES - dec->memoryEstimate) {
    return dec_fail(dec, GRAPH_ERROR_RESOURCE_LIMIT,
                    "graph decode memory cap exceeded (%llu + %llu bytes)",
                    (unsigned long long)dec->memoryEstimate,
                    (unsigned long long)bytes);
  }
  dec->memoryEstimate += bytes;
  return true;
}

static void *dec_calloc(GraphDecoder *dec, size_t count, size_t size) {
  if (count == 0 || size == 0)
    return nullptr;
  if (size > SIZE_MAX / count) {
    dec_fail(dec, GRAPH_ERROR_RESOURCE_LIMIT, "allocation size overflow");
    return nullptr;
  }
  if (!dec_account(dec, (uint64_t)count * (uint64_t)size))
    return nullptr;
  void *out = calloc(count, size);
  if (out == nullptr)
    dec_fail(dec, GRAPH_ERROR_RESOURCE_LIMIT, "allocation failed");
  return out;
}

GraphDecoder *GraphDecoder_create(VMContext *vmContext, DataWin *dataWin) {
  if (dataWin == nullptr)
    return nullptr;
  GraphDecoder *dec = (GraphDecoder *)calloc(1, sizeof(GraphDecoder));
  if (dec == nullptr)
    return nullptr;
  dec->vmContext = vmContext;
  dec->dataWin = dataWin;
  dec->code = GRAPH_ERROR_NONE;
  return dec;
}

static void bulk_free_string_if_owned(RValue *value) {
  if (value != nullptr && value->type == RVALUE_STRING &&
      value->ownsReference && value->string != nullptr) {
    free((void *)value->string);
    value->string = nullptr;
    value->ownsReference = false;
  }
}

static void bulk_free_array_object(GMLArray *array) {
  if (array == nullptr)
    return;
  if (array->type == GML_LEGACY_ARRAY) {
    for (int32_t row = 0; row < array->legacy.rowCount; row++) {
      GMLArrayRow *cells = &array->legacy.rows[row];
      for (int32_t col = 0; col < cells->length; col++)
        bulk_free_string_if_owned(&cells->data[col]);
      free(cells->data);
    }
    free(array->legacy.rows);
  } else if (array->type == GML_MODERN_ARRAY) {
    for (int32_t i = 0; i < array->modern.length; i++)
      bulk_free_string_if_owned(&array->modern.data[i]);
    free(array->modern.data);
  }
  free(array);
}

static void bulk_free_instance_object(Instance *inst) {
  if (inst == nullptr)
    return;
  if (inst->selfVars.entries != nullptr) {
    for (uint32_t slot = 0; slot < inst->selfVars.capacity; slot++) {
      IntRValueEntry *entry = &inst->selfVars.entries[slot];
      if (entry->key != INT_RVALUE_HASHMAP_EMPTY_KEY)
        bulk_free_string_if_owned(&entry->value);
    }
    free(inst->selfVars.entries);
  }
  arrfree(inst->collisionCells);
  free(inst);
}

void GraphDecoder_free(GraphDecoder *dec) {
  if (dec == nullptr)
    return;
  if (dec->grph != nullptr) {
    if (dec->arrays != nullptr)
      for (uint32_t i = 0; i < dec->grph->arrayCount; i++)
        bulk_free_array_object(dec->arrays[i].object);
    if (dec->methods != nullptr)
      for (uint32_t i = 0; i < dec->grph->methodCount; i++)
        free(dec->methods[i].object);
    if (dec->structs != nullptr)
      for (uint32_t i = 0; i < dec->grph->structCount; i++)
        bulk_free_instance_object(dec->structs[i].object);
    if (dec->instances != nullptr)
      for (uint32_t i = 0; i < dec->grph->instanceCount; i++)
        bulk_free_instance_object(dec->instances[i].object);
    vssnap_grph_free(dec->grph);
  }
  free(dec->arrays);
  free(dec->methods);
  free(dec->structs);
  free(dec->instances);
  repeat((uint32_t)arrlen(dec->ownedMethodNames), i)
      free(dec->ownedMethodNames[i]);
  arrfree(dec->ownedMethodNames);
  free(dec);
}

void GraphDecoder_releaseObjects(GraphDecoder *dec) {
  if (dec == nullptr)
    return;
  if (dec->arrays != nullptr && dec->grph != nullptr)
    for (uint32_t i = 0; i < dec->grph->arrayCount; i++)
      dec->arrays[i].object = nullptr;
  if (dec->methods != nullptr && dec->grph != nullptr)
    for (uint32_t i = 0; i < dec->grph->methodCount; i++)
      dec->methods[i].object = nullptr;
  if (dec->structs != nullptr && dec->grph != nullptr)
    for (uint32_t i = 0; i < dec->grph->structCount; i++)
      dec->structs[i].object = nullptr;
  if (dec->instances != nullptr && dec->grph != nullptr)
    for (uint32_t i = 0; i < dec->grph->instanceCount; i++)
      dec->instances[i].object = nullptr;
}

char **GraphDecoder_takeOwnedMethodNames(GraphDecoder *dec) {
  if (dec == nullptr)
    return nullptr;
  char **names = dec->ownedMethodNames;
  dec->ownedMethodNames = nullptr;
  return names;
}

GraphErrorCode GraphDecoder_errorCode(const GraphDecoder *dec) {
  return dec == nullptr ? GRAPH_ERROR_INVALID_ARGUMENT : dec->code;
}

const char *GraphDecoder_error(const GraphDecoder *dec) {
  if (dec == nullptr)
    return "null decoder";
  if (dec->code == GRAPH_ERROR_NONE)
    return "";
  return dec->error;
}

static char *dec_copy_bytes(GraphDecoder *dec, const uint8_t *bytes,
                            size_t len) {
  if (!dec_account(dec, (uint64_t)len + 1u))
    return nullptr;
  char *copy = (char *)malloc(len + 1u);
  if (copy == nullptr) {
    dec_fail(dec, GRAPH_ERROR_RESOURCE_LIMIT, "string copy allocation failed");
    return nullptr;
  }
  if (len != 0)
    memcpy(copy, bytes, len);
  copy[len] = '\0';
  return copy;
}

static bool dec_allocate_shells(GraphDecoder *dec) {
  const VssnapGrph *grph = dec->grph;
  if (!dec_account(dec, ((uint64_t)grph->arrayCount + grph->methodCount +
                         grph->structCount + grph->instanceCount) *
                            GRAPH_DECODE_OBJECT_COST_BYTES))
    return false;

  if (grph->arrayCount != 0) {
    dec->arrays = (DecArrayEntry *)dec_calloc(dec, grph->arrayCount,
                                              sizeof(DecArrayEntry));
    if (dec->arrays == nullptr)
      return false;
  }
  if (grph->methodCount != 0) {
    dec->methods = (DecMethodEntry *)dec_calloc(dec, grph->methodCount,
                                                sizeof(DecMethodEntry));
    if (dec->methods == nullptr)
      return false;
  }
  if (grph->structCount != 0) {
    dec->structs = (DecStructEntry *)dec_calloc(dec, grph->structCount,
                                                sizeof(DecStructEntry));
    if (dec->structs == nullptr)
      return false;
  }
  if (grph->instanceCount != 0) {
    dec->instances = (DecInstanceEntry *)dec_calloc(dec, grph->instanceCount,
                                                    sizeof(DecInstanceEntry));
    if (dec->instances == nullptr)
      return false;
  }

  for (uint32_t i = 0; i < grph->arrayCount; i++) {
    const VssnapWireArray *wire = &grph->arrays[i];
    GMLArray *array = (GMLArray *)dec_calloc(dec, 1, sizeof(GMLArray));
    if (array == nullptr)
      return false;
    array->type = wire->type == VSSNAP_WIRE_ARRAY_LEGACY ? GML_LEGACY_ARRAY
                                                         : GML_MODERN_ARRAY;
    array->owner = wire->ownerKind == VSSNAP_WIRE_ARRAY_OWNER_NULL
                       ? nullptr
                       : (void *)(uintptr_t)wire->ownerToken;
    array->refCount = 0;
    dec->arrays[i].object = array;
  }

  for (uint32_t i = 0; i < grph->methodCount; i++) {
    const VssnapWireMethod *wire = &grph->methods[i];
    GMLMethod *method = (GMLMethod *)dec_calloc(dec, 1, sizeof(GMLMethod));
    if (method == nullptr)
      return false;
    method->refCount = 0;
    method->codeIndex = wire->codeIndex;
    method->boundInstanceId = wire->boundInstanceId;
    // Register the shell before validation so every donor-bounds/builtin
    // failure path is cleaned by GraphDecoder_free.
    dec->methods[i].object = method;
    if (wire->kind == VSSNAP_WIRE_METHOD_SCRIPT &&
        dec->dataWin->code.count != 0 &&
        (wire->codeIndex < 0 ||
         (uint32_t)wire->codeIndex >= dec->dataWin->code.count)) {
      return dec_fail(
          dec, GRAPH_ERROR_MALFORMED_GRPH,
          "method graph-id %u codeIndex %d outside donor CODE count %u", i,
          wire->codeIndex, dec->dataWin->code.count);
    }
    if (wire->kind == VSSNAP_WIRE_METHOD_BUILTIN) {
      if (dec->vmContext == nullptr)
        return dec_fail(dec, GRAPH_ERROR_BUILTIN_IDENTITY,
                        "builtin decode requires VMContext");
      ptrdiff_t slot = shgeti(dec->vmContext->builtinMap, wire->name);
      if (slot < 0)
        return dec_fail(dec, GRAPH_ERROR_BUILTIN_IDENTITY,
                        "builtin name '%s' absent from builtinMap", wire->name);
      method->builtin = dec->vmContext->builtinMap[slot].value;
      method->builtinName =
          dec->vmContext->builtinMap[slot]
              .key; // borrowed registry key; never freed by GMLMethod
      method->codeIndex = -1;
    } else if (wire->kind == VSSNAP_WIRE_METHOD_UNRESOLVED) {
      char *copy =
          dec_copy_bytes(dec, (const uint8_t *)wire->name, wire->nameLength);
      if (copy == nullptr)
        return false;
      arrput(dec->ownedMethodNames, copy);
      method->unresolvedName = copy; // decoder arena; never freed by GMLMethod
      method->codeIndex = -1;
    }
  }

  for (uint32_t i = 0; i < grph->structCount; i++) {
    const VssnapWireInstance *wire = &grph->structs[i];
    /* Account BEFORE allocation: a cap-boundary accounting failure after
     * Instance_create would orphan the unregistered shell. */
    if (!dec_account(dec, sizeof(Instance)))
      return false;
    Instance *inst = Instance_create(wire->instanceId, wire->objectIndex, 0, 0);
    inst->refCount = 0;
    inst->structRegistryIndex = -1;
    dec->structs[i].object = inst;
  }
  for (uint32_t i = 0; i < grph->instanceCount; i++) {
    const VssnapWireInstance *wire = &grph->instances[i];
    if (!dec_account(dec, sizeof(Instance)))
      return false;
    Instance *inst = Instance_create(wire->instanceId, wire->objectIndex, 0, 0);
    inst->refCount = 0;
    inst->structRegistryIndex = -1;
    dec->instances[i].object = inst;
  }
  return true;
}

static bool dec_validate_wire_value(GraphDecoder *dec,
                                    const VssnapWireRValue *wire) {
  if (wire == nullptr)
    return dec_fail(dec, GRAPH_ERROR_INVALID_RVALUE, "null wire RValue");
  if (!graph_valid_rvalue_metadata(wire->type, wire->ownsReference,
                                   wire->gmlStackType, wire->assetRefType)) {
    return dec_fail(
        dec, GRAPH_ERROR_INVALID_RVALUE,
        "invalid wire RValue metadata type=%u owns=%u stack=%u asset=%u",
        wire->type, wire->ownsReference, wire->gmlStackType,
        wire->assetRefType);
  }
  if (wire->type == RVALUE_BOOL && wire->int32 != 0 && wire->int32 != 1) {
    return dec_fail(dec, GRAPH_ERROR_INVALID_RVALUE,
                    "BOOL payload %d outside {0,1}", wire->int32);
  }
  if (wire->type == RVALUE_STRING && wire->ownsReference &&
      wire->stringStorage == VSSNAP_WIRE_STRING_DATAWIN_STRG) {
    return dec_fail(dec, GRAPH_ERROR_INVALID_RVALUE,
                    "owned DATAWIN_STRG string is not representable");
  }
  return true;
}

static bool dec_resolve_ref(GraphDecoder *dec, const VssnapWireRValue *wire,
                            void **outObject) {
  *outObject = nullptr;
  VssnapGraphRef ref = wire->objectRef;
  if (ref.kind == VSSNAP_GRAPH_REF_NULL) {
    if (wire->ownsReference) {
      return dec_fail(dec, GRAPH_ERROR_INVALID_RVALUE,
                      "owned object-valued RValue type %u has null graph ref",
                      wire->type);
    }
    *outObject = nullptr;
    return true;
  }
  if (wire->type == RVALUE_ARRAY) {
    if (ref.kind != VSSNAP_GRAPH_REF_ARRAY || ref.id >= dec->grph->arrayCount) {
      return dec_fail(dec, GRAPH_ERROR_MALFORMED_GRPH,
                      "dangling/mistyped array graph id %u", ref.id);
    }
    *outObject = dec->arrays[ref.id].object;
    if (wire->ownsReference)
      dec->arrays[ref.id].strongCount++;
    return true;
  }
  if (wire->type == RVALUE_METHOD) {
    if (ref.kind != VSSNAP_GRAPH_REF_METHOD ||
        ref.id >= dec->grph->methodCount) {
      return dec_fail(dec, GRAPH_ERROR_MALFORMED_GRPH,
                      "dangling/mistyped method graph id %u", ref.id);
    }
    *outObject = dec->methods[ref.id].object;
    if (wire->ownsReference)
      dec->methods[ref.id].strongCount++;
    return true;
  }
  if (wire->type == RVALUE_STRUCT) {
    if (ref.kind != VSSNAP_GRAPH_REF_STRUCT ||
        ref.id >= dec->grph->structCount) {
      return dec_fail(dec, GRAPH_ERROR_MALFORMED_GRPH,
                      "dangling/mistyped struct graph id %u", ref.id);
    }
    *outObject = dec->structs[ref.id].object;
    if (wire->ownsReference)
      dec->structs[ref.id].strongCount++;
    return true;
  }
  return dec_fail(dec, GRAPH_ERROR_INVALID_RVALUE,
                  "non-object RValue reached graph ref resolver");
}

static bool dec_convert_value(GraphDecoder *dec, const VssnapWireRValue *wire,
                              RValue *out) {
  if (!dec_validate_wire_value(dec, wire))
    return false;
  memset(out, 0, sizeof(*out));
  out->type = wire->type;
  out->ownsReference = wire->ownsReference != 0;
  out->gmlStackType = wire->gmlStackType;
  out->assetRefType = wire->assetRefType;

  switch (wire->type) {
  case RVALUE_UNDEFINED:
    return true;
  case RVALUE_STRING: {
    if (wire->stringStorage == VSSNAP_WIRE_STRING_NULL) {
      if (wire->ownsReference)
        return dec_fail(dec, GRAPH_ERROR_INVALID_RVALUE, "owned null string");
      out->string = nullptr;
      out->ownsReference = false;
      return true;
    }
    if (wire->stringStorage == VSSNAP_WIRE_STRING_DATAWIN_STRG) {
      if (wire->stringIndex >= dec->dataWin->strg.count) {
        return dec_fail(dec, GRAPH_ERROR_MALFORMED_GRPH,
                        "STRG string index %u out of range", wire->stringIndex);
      }
      const char *donor = dec->dataWin->strg.strings[wire->stringIndex];
      if (!wire->ownsReference) {
        out->string = donor;
        out->ownsReference = false;
        return true;
      }
      char *copy = dec_copy_bytes(dec, (const uint8_t *)donor, strlen(donor));
      if (copy == nullptr)
        return false;
      out->string = copy;
      out->ownsReference = true;
      return true;
    }
    if (wire->stringStorage != VSSNAP_WIRE_STRING_INTERNED ||
        wire->stringIndex >= dec->grph->stringCount) {
      return dec_fail(dec, GRAPH_ERROR_MALFORMED_GRPH,
                      "interned string index %u out of range",
                      wire->stringIndex);
    }
    const VssnapWireString *interned = &dec->grph->strings[wire->stringIndex];
    char *copy = dec_copy_bytes(dec, interned->bytes, interned->length);
    if (copy == nullptr)
      return false;
    // R5: every non-STRG decoded string is an owned copy, including values that
    // were non-owning views at encode time. This prevents snapshot-table
    // lifetime UAFs.
    out->string = copy;
    out->ownsReference = true;
    return true;
  }
  case RVALUE_INT32:
  case RVALUE_BOOL:
  case RVALUE_ASSETREF:
    out->int32 = wire->int32;
    return true;
  case RVALUE_INT64:
    out->int64 = wire->int64;
    return true;
  case RVALUE_REAL:
    out->real = wire->real;
    return true;
  case RVALUE_ARRAY:
  case RVALUE_METHOD:
  case RVALUE_STRUCT: {
    void *object = nullptr;
    if (!dec_resolve_ref(dec, wire, &object))
      return false;
    if (wire->type == RVALUE_ARRAY)
      out->array = (GMLArray *)object;
    else if (wire->type == RVALUE_METHOD)
      out->method = (GMLMethod *)object;
    else
      out->structInst = (Instance *)object;
    return true;
  }
  default:
    return dec_fail(dec, GRAPH_ERROR_INVALID_RVALUE,
                    "unknown wire RValue type %u", wire->type);
  }
}

static bool dec_fill_array(GraphDecoder *dec, uint32_t id) {
  VssnapWireArray *wire = &dec->grph->arrays[id];
  GMLArray *array = dec->arrays[id].object;
  if (wire->rowCount > INT32_MAX || wire->cellCount > INT32_MAX) {
    return dec_fail(dec, GRAPH_ERROR_RESOURCE_LIMIT,
                    "array graph-id %u exceeds engine int32 shape limits", id);
  }
  if (!dec_account(dec, wire->cellCount * GRAPH_DECODE_CELL_COST_BYTES +
                            wire->rowCount * sizeof(GMLArrayRow)))
    return false;

  if (wire->type == VSSNAP_WIRE_ARRAY_LEGACY) {
    array->legacy.rowCount = (int32_t)wire->rowCount;
    array->legacy.rowCapacity = (int32_t)wire->rowCount;
    if (wire->rowCount != 0) {
      array->legacy.rows =
          (GMLArrayRow *)dec_calloc(dec, wire->rowCount, sizeof(GMLArrayRow));
      if (array->legacy.rows == nullptr)
        return false;
    }
    uint64_t cellIndex = 0;
    for (uint32_t row = 0; row < wire->rowCount; row++) {
      uint32_t len = wire->rowLengths[row];
      if (len > INT32_MAX)
        return dec_fail(dec, GRAPH_ERROR_RESOURCE_LIMIT,
                        "legacy row length exceeds int32");
      array->legacy.rows[row].length = (int32_t)len;
      array->legacy.rows[row].capacity = (int32_t)len;
      if (len != 0) {
        array->legacy.rows[row].data =
            (RValue *)dec_calloc(dec, len, sizeof(RValue));
        if (array->legacy.rows[row].data == nullptr)
          return false;
        for (uint32_t col = 0; col < len; col++) {
          if (!dec_convert_value(dec, &wire->cells[cellIndex++],
                                 &array->legacy.rows[row].data[col]))
            return false;
        }
      }
    }
    return true;
  }

  uint32_t len = wire->rowLengths[0];
  if (len > INT32_MAX)
    return dec_fail(dec, GRAPH_ERROR_RESOURCE_LIMIT,
                    "modern array length exceeds int32");
  array->modern.length = (int32_t)len;
  array->modern.capacity = (int32_t)len;
  if (len != 0) {
    array->modern.data = (RValue *)dec_calloc(dec, len, sizeof(RValue));
    if (array->modern.data == nullptr)
      return false;
    for (uint32_t i = 0; i < len; i++) {
      if (!dec_convert_value(dec, &wire->cells[i], &array->modern.data[i]))
        return false;
    }
  }
  return true;
}

static void copy_wire_instance_scalars(Instance *inst,
                                       const VssnapWireInstance *wire) {
  inst->instanceId = wire->instanceId;
  inst->objectIndex = wire->objectIndex;
  inst->roomIndex = wire->roomIndex;
  inst->pinned = wire->pinned != 0;
  inst->constructorCodeIndex = wire->constructorCodeIndex;
  inst->x = wire->x;
  inst->y = wire->y;
  inst->xprevious = wire->xprevious;
  inst->yprevious = wire->yprevious;
  inst->xstart = wire->xstart;
  inst->ystart = wire->ystart;
  inst->persistent = wire->persistent != 0;
  inst->solid = wire->solid != 0;
  inst->active = wire->active != 0;
  inst->destroyed = wire->destroyed != 0;
  inst->visible = wire->visible != 0;
  inst->createEventFired = wire->createEventFired != 0;
  inst->outsideRoom = wire->outsideRoom != 0;
  inst->mouseOver = wire->mouseOver != 0;
  inst->activeAlarmMask = wire->activeAlarmMask;
  inst->cleanupEventFired = wire->cleanupEventFired != 0;
  inst->maskIndex = wire->maskIndex;
  inst->spriteIndex = wire->spriteIndex;
  inst->imageSpeed = wire->imageSpeed;
  inst->imageIndex = wire->imageIndex;
  inst->imageXscale = wire->imageXscale;
  inst->imageYscale = wire->imageYscale;
  inst->imageAlpha = wire->imageAlpha;
  inst->imageAngle = wire->imageAngle;
  inst->imageBlend = wire->imageBlend;
  inst->depth = wire->depth;
  inst->layer = wire->layer;
  inst->speed = wire->speed;
  inst->direction = wire->direction;
  inst->hspeed = wire->hspeed;
  inst->vspeed = wire->vspeed;
  inst->friction = wire->friction;
  inst->gravity = wire->gravity;
  inst->gravityDirection = wire->gravityDirection;
  repeat(5, i) inst->physicsContact[i] = wire->physicsContact[i];
  inst->pathIndex = wire->pathIndex;
  inst->pathPosition = wire->pathPosition;
  inst->pathPositionPrevious = wire->pathPositionPrevious;
  inst->pathSpeed = wire->pathSpeed;
  inst->pathScale = wire->pathScale;
  inst->pathOrientation = wire->pathOrientation;
  inst->pathEndAction = wire->pathEndAction;
  inst->pathXStart = wire->pathXStart;
  inst->pathYStart = wire->pathYStart;
  repeat(GML_ALARM_COUNT, i) inst->alarm[i] = wire->alarm[i];
  inst->timelineIndex = wire->timelineIndex;
  inst->timelinePosition = wire->timelinePosition;
  inst->timelineSpeed = wire->timelineSpeed;
  inst->timelineLoop = wire->timelineLoop != 0;
  inst->timelineRunning = wire->timelineRunning != 0;

  // Derived collision/runtime state intentionally is not payload (spec verdict
  // D).
  inst->spatialGridDirty = false;
  inst->lastCollisionQueryId = 0;
  inst->collisionCells = nullptr;
  inst->physicsBody = nullptr;
}

static bool dec_validate_instance_donor_refs(GraphDecoder *dec,
                                             const VssnapWireInstance *wire,
                                             uint32_t id, bool isStruct) {
  const DataWin *dw = dec->dataWin;
  if (isStruct) {
    if (wire->objectIndex != STRUCT_OBJECT_INDEX) {
      return dec_fail(
          dec, GRAPH_ERROR_MALFORMED_GRPH,
          "struct graph-id %u objectIndex %d is not STRUCT_OBJECT_INDEX", id,
          wire->objectIndex);
    }
  } else if (dw->objt.count != 0 &&
             (wire->objectIndex < 0 ||
              (uint32_t)wire->objectIndex >= dw->objt.count)) {
    return dec_fail(
        dec, GRAPH_ERROR_MALFORMED_GRPH,
        "instance graph-id %u objectIndex %d outside donor OBJT count %u", id,
        wire->objectIndex, dw->objt.count);
  }
  if (dw->code.count != 0 &&
      (wire->constructorCodeIndex < -1 ||
       (wire->constructorCodeIndex >= 0 &&
        (uint32_t)wire->constructorCodeIndex >= dw->code.count))) {
    return dec_fail(dec, GRAPH_ERROR_MALFORMED_GRPH,
                    "instance graph-id %u constructorCodeIndex %d outside "
                    "donor CODE count %u",
                    id, wire->constructorCodeIndex, dw->code.count);
  }
  return true;
}

static bool dec_fill_instance(GraphDecoder *dec, uint32_t id, bool isStruct) {
  VssnapWireInstance *wire =
      isStruct ? &dec->grph->structs[id] : &dec->grph->instances[id];
  Instance *inst =
      isStruct ? dec->structs[id].object : dec->instances[id].object;
  if (!dec_validate_instance_donor_refs(dec, wire, id, isStruct))
    return false;
  copy_wire_instance_scalars(inst, wire);

  if (wire->staticParent.kind == VSSNAP_GRAPH_REF_NULL) {
    inst->staticParent = nullptr;
  } else {
    if (wire->staticParent.kind != VSSNAP_GRAPH_REF_STRUCT ||
        wire->staticParent.id >= dec->grph->structCount) {
      return dec_fail(dec, GRAPH_ERROR_MALFORMED_GRPH,
                      "dangling staticParent struct id %u",
                      wire->staticParent.id);
    }
    inst->staticParent = dec->structs[wire->staticParent.id].object;
  }

  if (!dec_account(dec, wire->selfVarCount * GRAPH_DECODE_CELL_COST_BYTES))
    return false;
  for (uint32_t i = 0; i < wire->selfVarCount; i++) {
    RValue decoded;
    if (!dec_convert_value(dec, &wire->selfVars[i].value, &decoded))
      return false;
    RValue *slot = IntRValueHashMap_getOrInsertUndefined(&inst->selfVars,
                                                         wire->selfVars[i].key);
    RValue_free(slot);
    *slot = decoded;
  }
  return true;
}

// Depth scan state: 0=unvisited, 1=in stack, 2=done. Cycles are legal and stop
// at in-stack edges.
typedef struct {
  uint8_t *arrays;
  uint8_t *methods;
  uint8_t *structs;
  uint8_t *instances;
} DepthStates;

static bool dec_scan_value_depth(GraphDecoder *dec,
                                 const VssnapWireRValue *value, uint32_t depth,
                                 DepthStates *states);

static bool dec_scan_array_depth(GraphDecoder *dec, uint32_t id, uint32_t depth,
                                 DepthStates *states) {
  if (depth > VSSNAP_MAX_GRAPH_DEPTH)
    return dec_fail(dec, GRAPH_ERROR_DEPTH_EXCEEDED,
                    "decoded array graph exceeds depth bound");
  if (states->arrays[id] != 0)
    return true;
  states->arrays[id] = 1;
  VssnapWireArray *array = &dec->grph->arrays[id];
  for (uint64_t i = 0; i < array->cellCount; i++) {
    if (!dec_scan_value_depth(dec, &array->cells[i], depth + 1, states))
      return false;
  }
  states->arrays[id] = 2;
  return true;
}

static bool dec_scan_struct_depth(GraphDecoder *dec, uint32_t id,
                                  uint32_t depth, DepthStates *states,
                                  bool instanceTable) {
  if (depth > VSSNAP_MAX_GRAPH_DEPTH)
    return dec_fail(dec, GRAPH_ERROR_DEPTH_EXCEEDED,
                    "decoded instance graph exceeds depth bound");
  uint8_t *table = instanceTable ? states->instances : states->structs;
  if (table[id] != 0)
    return true;
  table[id] = 1;
  VssnapWireInstance *inst =
      instanceTable ? &dec->grph->instances[id] : &dec->grph->structs[id];
  if (!instanceTable && inst->staticParent.kind == VSSNAP_GRAPH_REF_STRUCT) {
    if (!dec_scan_struct_depth(dec, inst->staticParent.id, depth + 1, states,
                               false))
      return false;
  }
  for (uint32_t i = 0; i < inst->selfVarCount; i++) {
    if (!dec_scan_value_depth(dec, &inst->selfVars[i].value, depth + 1, states))
      return false;
  }
  table[id] = 2;
  return true;
}

static bool dec_scan_value_depth(GraphDecoder *dec,
                                 const VssnapWireRValue *value, uint32_t depth,
                                 DepthStates *states) {
  if ((value->type == RVALUE_ARRAY || value->type == RVALUE_METHOD ||
       value->type == RVALUE_STRUCT) &&
      value->objectRef.kind == VSSNAP_GRAPH_REF_NULL) {
    return true;
  }
  if (value->type == RVALUE_ARRAY)
    return dec_scan_array_depth(dec, value->objectRef.id, depth, states);
  if (value->type == RVALUE_STRUCT)
    return dec_scan_struct_depth(dec, value->objectRef.id, depth, states,
                                 false);
  if (value->type == RVALUE_METHOD) {
    if (depth > VSSNAP_MAX_GRAPH_DEPTH)
      return dec_fail(dec, GRAPH_ERROR_DEPTH_EXCEEDED,
                      "decoded method graph exceeds depth bound");
    states->methods[value->objectRef.id] = 2;
  }
  return true;
}

static bool dec_validate_depth(GraphDecoder *dec) {
  DepthStates states;
  memset(&states, 0, sizeof(states));
  if (dec->grph->arrayCount)
    states.arrays = (uint8_t *)calloc(dec->grph->arrayCount, 1);
  if (dec->grph->methodCount)
    states.methods = (uint8_t *)calloc(dec->grph->methodCount, 1);
  if (dec->grph->structCount)
    states.structs = (uint8_t *)calloc(dec->grph->structCount, 1);
  if (dec->grph->instanceCount)
    states.instances = (uint8_t *)calloc(dec->grph->instanceCount, 1);
  bool allocationOk = (!dec->grph->arrayCount || states.arrays) &&
                      (!dec->grph->methodCount || states.methods) &&
                      (!dec->grph->structCount || states.structs) &&
                      (!dec->grph->instanceCount || states.instances);
  if (!allocationOk) {
    free(states.arrays);
    free(states.methods);
    free(states.structs);
    free(states.instances);
    return dec_fail(dec, GRAPH_ERROR_RESOURCE_LIMIT,
                    "depth scan allocation failed");
  }
  bool ok = true;
  for (uint32_t i = 0; ok && i < dec->grph->arrayCount; i++)
    ok = dec_scan_array_depth(dec, i, 0, &states);
  for (uint32_t i = 0; ok && i < dec->grph->structCount; i++)
    ok = dec_scan_struct_depth(dec, i, 0, &states, false);
  for (uint32_t i = 0; ok && i < dec->grph->instanceCount; i++)
    ok = dec_scan_struct_depth(dec, i, 0, &states, true);
  free(states.arrays);
  free(states.methods);
  free(states.structs);
  free(states.instances);
  return ok;
}

bool GraphDecoder_loadGRPH(GraphDecoder *dec, const uint8_t *bytes,
                           size_t len) {
  if (dec == nullptr || bytes == nullptr || dec->loaded) {
    if (dec != nullptr)
      dec_fail(dec, GRAPH_ERROR_INVALID_ARGUMENT,
               "invalid loadGRPH argument or GRPH already loaded");
    return false;
  }
  const char *wireReason = nullptr;
  if (!vssnap_grph_decode_wire_ex(bytes, len, &dec->grph, &wireReason)) {
    GraphErrorCode code =
        vssnap_last_error() == VSSNAP_ERROR_GRAPH_RESOURCE_LIMIT
            ? GRAPH_ERROR_RESOURCE_LIMIT
            : GRAPH_ERROR_MALFORMED_GRPH;
    return dec_fail(dec, code, "layer-1 GRPH decode failed: %s",
                    wireReason != nullptr ? wireReason
                                          : vssnap_last_diagnostic());
  }
  if (!dec_allocate_shells(dec))
    return false;

  // Two-pass population: all shells (including static structs) exist before any
  // selfVars are filled, so forward static-to-static and cyclic references
  // resolve by graph id.
  for (uint32_t i = 0; i < dec->grph->arrayCount; i++) {
    if (!dec_fill_array(dec, i))
      return false;
  }
  for (uint32_t i = 0; i < dec->grph->structCount; i++) {
    if (!dec_fill_instance(dec, i, true))
      return false;
  }
  for (uint32_t i = 0; i < dec->grph->instanceCount; i++) {
    if (!dec_fill_instance(dec, i, false))
      return false;
  }
  if (!dec_validate_depth(dec))
    return false;
  dec->loaded = true;
  return true;
}

bool GraphDecoder_decodeRValue(GraphDecoder *dec, const VssnapWireRValue *wire,
                               RValue *outValue) {
  if (dec == nullptr || !dec->loaded || wire == nullptr ||
      outValue == nullptr || dec->finished) {
    if (dec != nullptr)
      dec_fail(dec, GRAPH_ERROR_INVALID_ARGUMENT,
               "invalid decodeRValue state or argument");
    return false;
  }
  return dec_convert_value(dec, wire, outValue);
}

bool GraphDecoder_noteStructRegistryEntry(GraphDecoder *dec,
                                          uint32_t structGraphId) {
  if (dec == nullptr || !dec->loaded ||
      structGraphId >= dec->grph->structCount || dec->finished) {
    if (dec != nullptr)
      dec_fail(dec, GRAPH_ERROR_INVALID_ARGUMENT,
               "invalid struct registry note");
    return false;
  }
  dec->structs[structGraphId].registryCount++;
  return true;
}

bool GraphDecoder_noteStaticStruct(GraphDecoder *dec, int32_t codeIndex,
                                   uint32_t structGraphId) {
  (void)codeIndex;
  if (dec == nullptr || !dec->loaded ||
      structGraphId >= dec->grph->structCount || dec->finished) {
    if (dec != nullptr)
      dec_fail(dec, GRAPH_ERROR_INVALID_ARGUMENT, "invalid static struct note");
    return false;
  }
  dec->structs[structGraphId].staticCount++;
  return true;
}

bool GraphDecoder_noteGlobalScopeInstance(GraphDecoder *dec,
                                          uint32_t structGraphId) {
  if (dec == nullptr || !dec->loaded ||
      structGraphId >= dec->grph->structCount || dec->finished) {
    if (dec != nullptr)
      dec_fail(dec, GRAPH_ERROR_INVALID_ARGUMENT, "invalid global scope note");
    return false;
  }
  dec->structs[structGraphId].globalCount++;
  return true;
}

bool GraphDecoder_finish(GraphDecoder *dec) {
  if (dec == nullptr || !dec->loaded) {
    if (dec != nullptr)
      dec_fail(dec, GRAPH_ERROR_INVALID_ARGUMENT,
               "finish before successful load");
    return false;
  }
  if (dec->finished)
    return true;

  for (uint32_t i = 0; i < dec->grph->arrayCount; i++) {
    uint32_t count = dec->arrays[i].strongCount;
    if (count == 0)
      return dec_fail(dec, GRAPH_ERROR_WEAK_ONLY_CLOSURE,
                      "decoded array graph-id %u has weak-only closure", i);
    dec->arrays[i].object->refCount = (int32_t)count;
  }
  for (uint32_t i = 0; i < dec->grph->methodCount; i++) {
    uint32_t count = dec->methods[i].strongCount;
    if (count == 0)
      return dec_fail(dec, GRAPH_ERROR_WEAK_ONLY_CLOSURE,
                      "decoded method graph-id %u has weak-only closure", i);
    dec->methods[i].object->refCount = (int32_t)count;
  }
  uint32_t globalCount = 0;
  for (uint32_t i = 0; i < dec->grph->structCount; i++) {
    if (dec->structs[i].globalCount != 0)
      globalCount += dec->structs[i].globalCount;
  }
  // The graph codec is also used without INST role metadata in detached
  // round-trip tests, so zero globals cannot be rejected here. Install's
  // semantic preflight supplies the exactly-one invariant; the decoder does
  // reject multiple/conflicting global roles whenever they are noted.
  if (globalCount > 1) {
    return dec_fail(
        dec, GRAPH_ERROR_MALFORMED_GRPH,
        "decoded graph has %u global-scope structs, at most one decodable",
        globalCount);
  }
  for (uint32_t i = 0; i < dec->grph->structCount; i++) {
    Instance *inst = dec->structs[i].object;
    if (dec->structs[i].globalCount > 1 ||
        (dec->structs[i].globalCount == 1 &&
         (dec->structs[i].strongCount != 0 ||
          dec->structs[i].registryCount != 0 ||
          dec->structs[i].staticCount != 0))) {
      return dec_fail(dec, GRAPH_ERROR_MALFORMED_GRPH,
                      "struct graph-id %u has strong/refcounted edges or "
                      "conflicting roles on the global scope",
                      i);
    }
    // Instance_structIncRef is a no-op for pinned structs, so effective
    // strong-edge contribution for a pinned struct is zero even when serialized
    // slots are marked owned.
    uint64_t strong = inst->pinned ? 0 : dec->structs[i].strongCount;
    uint64_t reconstructed = strong + dec->structs[i].registryCount;
    if (dec->structs[i].globalCount == 0) {
      if (!inst->pinned && reconstructed == 0) {
        return dec_fail(
            dec, GRAPH_ERROR_WEAK_ONLY_CLOSURE,
            "decoded struct graph-id %u has weak-only non-pinned closure", i);
      }
      if (reconstructed > INT32_MAX)
        return dec_fail(dec, GRAPH_ERROR_RESOURCE_LIMIT,
                        "struct refcount overflow");
      inst->refCount = (int32_t)reconstructed;
    } else {
      inst->refCount = 0;
    }
  }
  dec->finished = true;
  return true;
}

GMLArray *GraphDecoder_getArray(GraphDecoder *dec, uint32_t graphId) {
  if (dec == nullptr || !dec->loaded || graphId >= dec->grph->arrayCount)
    return nullptr;
  return dec->arrays[graphId].object;
}

GMLMethod *GraphDecoder_getMethod(GraphDecoder *dec, uint32_t graphId) {
  if (dec == nullptr || !dec->loaded || graphId >= dec->grph->methodCount)
    return nullptr;
  return dec->methods[graphId].object;
}

Instance *GraphDecoder_getStruct(GraphDecoder *dec, uint32_t graphId) {
  if (dec == nullptr || !dec->loaded || graphId >= dec->grph->structCount)
    return nullptr;
  return dec->structs[graphId].object;
}

Instance *GraphDecoder_getInstance(GraphDecoder *dec, uint32_t graphId) {
  if (dec == nullptr || !dec->loaded || graphId >= dec->grph->instanceCount)
    return nullptr;
  return dec->instances[graphId].object;
}
