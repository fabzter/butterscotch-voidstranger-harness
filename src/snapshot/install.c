#include "snapshot/install.h"

#include "data_win.h"
#include "gettime.h"
#include "ini.h"
#include "instance.h"
#include "runner.h"
#include "runner_mouse_mapping.h"
#include "snapshot/graph.h"
#include "snapshot/teardown.h"
#include "spatial_grid.h"
#include "stb_ds.h"
#include "utils.h"
#include "vm.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
  uintptr_t key;
  uint8_t value;
} InstallPtrSetEntry;

typedef struct PreparedSemanticSnapshot {
  Runner runner;
  VMContext vm;
  GraphDecoder *decoder;
  DataWin *donor;
  const SemanticSnapshot *snapshot;
  bool objectsReleased;
  bool committed;
  // Flattened canonical-order saved-room instance objects, resolved while the
  // decoder still owns object shells. ROOM payload materialization happens
  // after GraphDecoder_releaseObjects by design, so it consumes these staged
  // pointers rather than querying the released decoder.
  Instance **savedRoomInstanceObjects;
} PreparedSemanticSnapshot;

static bool install_error(CaptureInstancesError *error,
                          CaptureInstancesErrorCode code, const char *format,
                          ...) {
  if (error != nullptr) {
    va_list args;
    va_start(args, format);
    vsnprintf(error->message, sizeof(error->message), format, args);
    va_end(args);
    error->message[sizeof(error->message) - 1] = '\0';
    error->code = code;
  }
  return false;
}

static InstallResult install_result(InstallResultCode code,
                                    const char *message) {
  InstallResult result;
  result.code = code;
  if (message == nullptr)
    message = "";
  snprintf(result.message, sizeof(result.message), "%s", message);
  result.message[sizeof(result.message) - 1] = '\0';
  return result;
}

static bool install_ptr_set_add(InstallPtrSetEntry **set, const void *ptr) {
  uintptr_t key = (uintptr_t)ptr;
  if (hmgeti(*set, key) >= 0)
    return false;
  hmput(*set, key, 1);
  return true;
}

static char *install_strdup(const char *string) {
  if (string == nullptr)
    return nullptr;
  size_t len = strlen(string);
  char *copy = (char *)malloc(len + 1u);
  if (copy != nullptr)
    memcpy(copy, string, len + 1u);
  return copy;
}

static Instance *install_ref_instance(PreparedSemanticSnapshot *prepared,
                                      VssnapGraphRef ref, bool *ok) {
  if (!*ok)
    return nullptr;
  if (ref.kind != VSSNAP_GRAPH_REF_INSTANCE) {
    *ok = false;
    return nullptr;
  }
  Instance *inst = GraphDecoder_getInstance(prepared->decoder, ref.id);
  if (inst == nullptr)
    *ok = false;
  return inst;
}

static Instance *install_ref_struct(PreparedSemanticSnapshot *prepared,
                                    VssnapGraphRef ref, bool *ok) {
  if (!*ok)
    return nullptr;
  if (ref.kind != VSSNAP_GRAPH_REF_STRUCT) {
    *ok = false;
    return nullptr;
  }
  Instance *inst = GraphDecoder_getStruct(prepared->decoder, ref.id);
  if (inst == nullptr)
    *ok = false;
  return inst;
}

static bool install_validate_graph_instances(PreparedSemanticSnapshot *prepared,
                                             const SemanticSnapshot *snapshot,
                                             CaptureInstancesError *error) {
  GraphDecoder *decoder = prepared->decoder;
  DataWin *donor = prepared->donor;
  InstallPtrSetEntry *numericIds = nullptr;
  bool ok = true;

  for (uint32_t i = 0; ok && i < snapshot->grph->instanceCount; i++) {
    Instance *inst = GraphDecoder_getInstance(decoder, i);
    if (inst == nullptr || inst->objectIndex < 0 ||
        (uint32_t)inst->objectIndex >= donor->objt.count) {
      ok = install_error(
          error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
          "live instance graph id %u objectIndex outside donor OBJT", i);
      break;
    }
    if (inst->constructorCodeIndex < -1 ||
        inst->constructorCodeIndex >= (int32_t)donor->code.count) {
      ok = install_error(
          error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
          "live instance graph id %u constructorCodeIndex outside donor CODE",
          i);
      break;
    }
    uintptr_t key = (uintptr_t)inst->instanceId;
    if (hmgeti(numericIds, key) >= 0) {
      ok = install_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                         "duplicate numeric instanceId %u", inst->instanceId);
      break;
    }
    hmput(numericIds, key, 1);
  }
  for (uint32_t i = 0; ok && i < snapshot->grph->structCount; i++) {
    Instance *inst = GraphDecoder_getStruct(decoder, i);
    if (inst == nullptr || inst->objectIndex != STRUCT_OBJECT_INDEX) {
      ok = install_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                         "struct graph id %u has non-struct objectIndex", i);
      break;
    }
    if (inst->constructorCodeIndex < -1 ||
        inst->constructorCodeIndex >= (int32_t)donor->code.count) {
      ok = install_error(
          error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
          "struct graph id %u constructorCodeIndex outside donor CODE", i);
      break;
    }
    uintptr_t key = (uintptr_t)inst->instanceId;
    if (hmgeti(numericIds, key) >= 0) {
      ok = install_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                         "duplicate numeric instanceId %u", inst->instanceId);
      break;
    }
    hmput(numericIds, key, 1);
  }
  hmfree(numericIds);
  return ok;
}

static bool install_validate_layer_scripts(DataWin *donor,
                                           const VssnapRoomRuntimeLayer *layers,
                                           uint32_t count,
                                           CaptureInstancesError *error,
                                           const char *owner) {
  for (uint32_t i = 0; i < count; i++) {
    const VssnapRoomRuntimeLayer *layer = &layers[i];
    if ((layer->beginScript >= 0 &&
         (uint32_t)layer->beginScript >= donor->code.count) ||
        (layer->endScript >= 0 &&
         (uint32_t)layer->endScript >= donor->code.count)) {
      return install_error(
          error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
          "%s runtime layer %u script index outside donor CODE", owner,
          layer->id);
    }
    if (layer->shaderIndex >= 0 &&
        (uint32_t)layer->shaderIndex >= donor->shdr.count) {
      return install_error(
          error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
          "%s runtime layer %u shader index outside donor SHDR", owner,
          layer->id);
    }
  }
  return true;
}

static bool install_validate_cross_refs(PreparedSemanticSnapshot *prepared,
                                        const SemanticSnapshot *snapshot,
                                        CaptureInstancesError *error) {
  const VssnapInst *inst = snapshot->inst;
  const VssnapRoom *room = snapshot->room;
  DataWin *donor = prepared->donor;
  InstallPtrSetEntry *instanceRefs = nullptr;
  InstallPtrSetEntry *structRefs = nullptr;
  InstallPtrSetEntry *savedRefs = nullptr;
  InstallPtrSetEntry *savedRoomIndexes = nullptr;
  bool ok = true;

  if (inst->staticEntryCount != donor->code.count) {
    return install_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                         "INST staticEntryCount %u != donor CODE count %u",
                         inst->staticEntryCount, donor->code.count);
  }
  if (inst->frameCount < 0 ||
      (uint64_t)inst->frameCount != snapshot->meta.captureFrame) {
    return install_error(
        error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
        "INST frameCount %d does not match META captureFrame %llu",
        inst->frameCount, (unsigned long long)snapshot->meta.captureFrame);
  }
  if (room->currentRoomIndex < 0 ||
      (uint32_t)room->currentRoomIndex >= donor->room.count) {
    return install_error(
        error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
        "ROOM currentRoomIndex %d outside donor ROOM inventory",
        room->currentRoomIndex);
  }

  for (uint32_t i = 0; ok && i < inst->instanceCount; i++) {
    if (inst->instances[i].kind != VSSNAP_GRAPH_REF_INSTANCE ||
        inst->instances[i].id >= snapshot->grph->instanceCount) {
      ok =
          install_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                        "INST live instance ref %u is dangling or mistyped", i);
      break;
    }
    Instance *object =
        GraphDecoder_getInstance(prepared->decoder, inst->instances[i].id);
    if (!install_ptr_set_add(&instanceRefs, object)) {
      ok = install_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                         "duplicate graph ref inside INST instances");
    }
  }
  for (uint32_t i = 0; ok && i < inst->structInstanceCount; i++) {
    if (inst->structInstances[i].kind != VSSNAP_GRAPH_REF_STRUCT ||
        inst->structInstances[i].id >= snapshot->grph->structCount) {
      ok = install_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                         "INST struct registry ref %u is dangling or mistyped",
                         i);
      break;
    }
    Instance *object =
        GraphDecoder_getStruct(prepared->decoder, inst->structInstances[i].id);
    if (!install_ptr_set_add(&structRefs, object)) {
      ok = install_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                         "duplicate graph ref inside INST structInstances");
    }
  }

  for (uint32_t r = 0; ok && r < room->savedRoomCount; r++) {
    const VssnapRoomSavedState *saved = &room->savedRooms[r];
    if (saved->roomIndex >= donor->room.count) {
      ok = install_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                         "saved room %u roomIndex outside donor ROOM inventory",
                         r);
      break;
    }
    uintptr_t roomIndexKey = (uintptr_t)saved->roomIndex;
    if (hmgeti(savedRoomIndexes, roomIndexKey) >= 0) {
      ok = install_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                         "duplicate saved room roomIndex %u", saved->roomIndex);
      break;
    }
    hmput(savedRoomIndexes, roomIndexKey, 1);

    InstallPtrSetEntry *intra = nullptr;
    for (uint32_t i = 0; ok && i < saved->instanceCount; i++) {
      if (saved->instances[i].kind != VSSNAP_GRAPH_REF_INSTANCE ||
          saved->instances[i].id >= snapshot->grph->instanceCount) {
        ok = install_error(
            error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
            "saved room %u instance ref %u is dangling or mistyped", r, i);
        break;
      }
      Instance *object =
          GraphDecoder_getInstance(prepared->decoder, saved->instances[i].id);
      if (!install_ptr_set_add(&intra, object)) {
        ok = install_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                           "duplicate graph ref inside saved room %u instances",
                           r);
        break;
      }
      uintptr_t objectKey = (uintptr_t)object;
      if (hmgeti(instanceRefs, objectKey) >= 0) {
        ok = install_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                           "saved room %u aliases a live INST instance", r);
        break;
      }
      if (!install_ptr_set_add(&savedRefs, object)) {
        ok = install_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                           "instance graph ref aliases across saved rooms");
      }
    }
    hmfree(intra);
  }

  hmfree(instanceRefs);
  hmfree(structRefs);
  hmfree(savedRefs);
  hmfree(savedRoomIndexes);
  if (!ok)
    return false;

  if (!install_validate_graph_instances(prepared, snapshot, error))
    return false;
  if (!install_validate_layer_scripts(donor, room->runtimeLayers,
                                      room->runtimeLayerCount, error,
                                      "current-room"))
    return false;
  for (uint32_t r = 0; r < room->savedRoomCount; r++) {
    if (!install_validate_layer_scripts(
            donor, room->savedRooms[r].runtimeLayers,
            room->savedRooms[r].runtimeLayerCount, error, "saved-room"))
      return false;
  }
  return true;
}

static void install_shallow_free_root_rvalue(RValue *value);
static void install_shallow_free_rvalue_array(RValue *items, size_t count);

static bool install_decode_value(PreparedSemanticSnapshot *prepared,
                                 const VssnapWireRValue *wire, RValue *out,
                                 CaptureInstancesError *error,
                                 const char *what) {
  if (!GraphDecoder_decodeRValue(prepared->decoder, wire, out)) {
    return install_error(error, CAPTURE_INSTANCES_ERROR_GRAPH,
                         "%s decode failed: %s", what,
                         GraphDecoder_error(prepared->decoder));
  }
  return true;
}

static bool install_materialize_rvalue_pool(
    PreparedSemanticSnapshot *prepared, const VssnapDscrRValuePoolSlot *wire,
    RValue **outItems, bool *outFreed, CaptureInstancesError *error,
    const char *what) {
  *outItems = nullptr;
  *outFreed = wire->freed != 0;
  if (*outFreed)
    return true;
  arrsetcap(*outItems, wire->itemCount);
  for (uint32_t i = 0; i < wire->itemCount; i++) {
    RValue value;
    if (!install_decode_value(prepared, &wire->items[i], &value, error, what)) {
      install_shallow_free_rvalue_array(*outItems, arrlenu(*outItems));
      *outItems = nullptr;
      return false;
    }
    arrput(*outItems, value);
  }
  return true;
}

static bool install_materialize_dscr(PreparedSemanticSnapshot *prepared,
                                     const VssnapDscr *dscr,
                                     CaptureInstancesError *error) {
  Runner *staged = &prepared->runner;
  arrsetcap(staged->dsListPool, dscr->dsListCount);
  for (uint32_t i = 0; i < dscr->dsListCount; i++) {
    DsList slot;
    memset(&slot, 0, sizeof(slot));
    if (!install_materialize_rvalue_pool(prepared, &dscr->dsLists[i],
                                         &slot.items, &slot.freed, error,
                                         "dsList"))
      return false;
    arrput(staged->dsListPool, slot);
  }
  arrsetcap(staged->dsQueuePool, dscr->dsQueueCount);
  for (uint32_t i = 0; i < dscr->dsQueueCount; i++) {
    DsQueue slot;
    memset(&slot, 0, sizeof(slot));
    if (!install_materialize_rvalue_pool(prepared, &dscr->dsQueues[i],
                                         &slot.items, &slot.freed, error,
                                         "dsQueue"))
      return false;
    arrput(staged->dsQueuePool, slot);
  }
  arrsetcap(staged->dsStackPool, dscr->dsStackCount);
  for (uint32_t i = 0; i < dscr->dsStackCount; i++) {
    DsStack slot;
    memset(&slot, 0, sizeof(slot));
    if (!install_materialize_rvalue_pool(prepared, &dscr->dsStacks[i],
                                         &slot.items, &slot.freed, error,
                                         "dsStack"))
      return false;
    arrput(staged->dsStackPool, slot);
  }

  arrsetcap(staged->dsPriorityPool, dscr->dsPriorityCount);
  for (uint32_t i = 0; i < dscr->dsPriorityCount; i++) {
    DsPriority slot;
    memset(&slot, 0, sizeof(slot));
    slot.freed = dscr->dsPriorities[i].freed != 0;
    if (!slot.freed) {
      arrsetcap(slot.items, dscr->dsPriorities[i].itemCount);
      for (uint32_t j = 0; j < dscr->dsPriorities[i].itemCount; j++) {
        DsPriorityItem item;
        item.depth = dscr->dsPriorities[i].items[j].depth;
        if (!install_decode_value(prepared,
                                  &dscr->dsPriorities[i].items[j].item,
                                  &item.item, error, "dsPriority")) {
          for (size_t k = 0; k < arrlenu(slot.items); k++)
            install_shallow_free_root_rvalue(&slot.items[k].item);
          arrfree(slot.items);
          return false;
        }
        arrput(slot.items, item);
      }
    }
    arrput(staged->dsPriorityPool, slot);
  }

  arrsetcap(staged->dsGridPool, dscr->dsGridCount);
  for (uint32_t i = 0; i < dscr->dsGridCount; i++) {
    const VssnapDscrDsGridSlot *wire = &dscr->dsGrids[i];
    DsGrid slot;
    memset(&slot, 0, sizeof(slot));
    slot.freed = wire->freed != 0;
    slot.width = wire->width;
    slot.height = wire->height;
    if (!slot.freed && wire->cellCount != 0) {
      if (wire->cellCount > SIZE_MAX / sizeof(RValue)) {
        return install_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                             "dsGrid cell count exceeds host allocation range");
      }
      slot.items = (RValue *)calloc((size_t)wire->cellCount, sizeof(RValue));
      if (slot.items == nullptr) {
        return install_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
                             "dsGrid cell allocation failed");
      }
      for (uint64_t j = 0; j < wire->cellCount; j++) {
        if (!install_decode_value(prepared, &wire->cells[j], &slot.items[j],
                                  error, "dsGrid")) {
          for (uint64_t k = 0; k < j; k++)
            install_shallow_free_root_rvalue(&slot.items[k]);
          free(slot.items);
          return false;
        }
      }
    }
    arrput(staged->dsGridPool, slot);
  }

  arrsetcap(staged->dsMapPool, dscr->dsMapCount);
  for (uint32_t i = 0; i < dscr->dsMapCount; i++) {
    DsMapEntry *map = nullptr;
    for (uint32_t j = 0; j < dscr->dsMaps[i].entryCount; j++) {
      RValue value;
      if (!install_decode_value(prepared, &dscr->dsMaps[i].entries[j].value,
                                &value, error, "dsMap")) {
        for (ptrdiff_t k = 0; k < shlen(map); k++) {
          free(map[k].key);
          install_shallow_free_root_rvalue(&map[k].value);
        }
        shfree(map);
        return false;
      }
      char *key = install_strdup(dscr->dsMaps[i].entries[j].key);
      if (key == nullptr) {
        install_shallow_free_root_rvalue(&value);
        for (ptrdiff_t k = 0; k < shlen(map); k++) {
          free(map[k].key);
          install_shallow_free_root_rvalue(&map[k].value);
        }
        shfree(map);
        return install_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
                             "dsMap key copy failed");
      }
      shput(map, key, value);
    }
    arrput(staged->dsMapPool, map);
  }

  arrsetcap(staged->gmlBufferPool, dscr->bufferCount);
  for (uint32_t i = 0; i < dscr->bufferCount; i++) {
    const VssnapDscrBufferSlot *wire = &dscr->buffers[i];
    GmlBuffer buffer;
    memset(&buffer, 0, sizeof(buffer));
    buffer.isValid = wire->isValid != 0;
    buffer.size = wire->size;
    buffer.position = wire->position;
    buffer.usedSize = wire->usedSize;
    buffer.alignment = wire->alignment;
    buffer.type = wire->type;
    if (buffer.isValid && wire->byteLength != 0) {
      if (wire->byteLength > SIZE_MAX) {
        return install_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                             "buffer byte length exceeds host range");
      }
      buffer.data = (uint8_t *)malloc((size_t)wire->byteLength);
      if (buffer.data == nullptr) {
        return install_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
                             "buffer payload allocation failed");
      }
      memcpy(buffer.data, wire->bytes, (size_t)wire->byteLength);
    }
    arrput(staged->gmlBufferPool, buffer);
  }

  arrsetcap(staged->mpGridPool, dscr->mpGridCount);
  for (uint32_t i = 0; i < dscr->mpGridCount; i++) {
    const VssnapDscrMpGridSlot *wire = &dscr->mpGrids[i];
    MpGrid grid;
    memset(&grid, 0, sizeof(grid));
    grid.inUse = wire->inUse != 0;
    grid.left = wire->left;
    grid.top = wire->top;
    grid.hcells = wire->hcells;
    grid.vcells = wire->vcells;
    grid.cellWidth = wire->cellWidth;
    grid.cellHeight = wire->cellHeight;
    if (grid.inUse && wire->cellCount != 0) {
      if (wire->cellCount > SIZE_MAX) {
        return install_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                             "mpGrid cell count exceeds host range");
      }
      grid.cells = (uint8_t *)malloc((size_t)wire->cellCount);
      if (grid.cells == nullptr) {
        return install_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
                             "mpGrid cell allocation failed");
      }
      memcpy(grid.cells, wire->cells, (size_t)wire->cellCount);
    }
    arrput(staged->mpGridPool, grid);
  }
  return true;
}

static IniFile *install_materialize_ini(const VssnapFileIni *wire) {
  IniFile *ini = (IniFile *)calloc(1, sizeof(*ini));
  if (ini == nullptr)
    return nullptr;
  ini->count = (int)wire->sectionCount;
  ini->capacity = ini->count;
  if (wire->sectionCount != 0) {
    ini->sections =
        (IniSection *)calloc(wire->sectionCount, sizeof(*ini->sections));
    if (ini->sections == nullptr) {
      free(ini);
      return nullptr;
    }
  }
  for (uint32_t i = 0; i < wire->sectionCount; i++) {
    IniSection *out = &ini->sections[i];
    const VssnapFileIniSection *src = &wire->sections[i];
    out->name = install_strdup(src->name != nullptr ? src->name : "");
    out->count = (int)src->keyCount;
    out->capacity = out->count;
    if (src->keyCount != 0) {
      out->keys = (char **)calloc(src->keyCount, sizeof(char *));
      out->values = (char **)calloc(src->keyCount, sizeof(char *));
    }
    if (out->name == nullptr ||
        (src->keyCount != 0 &&
         (out->keys == nullptr || out->values == nullptr))) {
      Ini_free(ini);
      return nullptr;
    }
    for (uint32_t j = 0; j < src->keyCount; j++) {
      out->keys[j] =
          install_strdup(src->keys[j].key != nullptr ? src->keys[j].key : "");
      out->values[j] = install_strdup(
          src->keys[j].value != nullptr ? src->keys[j].value : "");
      if (out->keys[j] == nullptr || out->values[j] == nullptr) {
        Ini_free(ini);
        return nullptr;
      }
    }
  }
  return ini;
}

static bool install_materialize_file(PreparedSemanticSnapshot *prepared,
                                     const VssnapFile *file,
                                     CaptureInstancesError *error) {
  Runner *staged = &prepared->runner;
  if (file->current.present) {
    staged->currentIni = install_materialize_ini(&file->current.ini);
    if (staged->currentIni == nullptr) {
      return install_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
                           "current INI materialization failed");
    }
    staged->currentIniDirty = file->current.dirty != 0;
  }
  if (file->current.pathPresent) {
    staged->currentIniPath = install_strdup(file->current.path);
    if (staged->currentIniPath == nullptr) {
      return install_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
                           "current INI path copy failed");
    }
  }
  if (file->cached.present) {
    staged->cachedIni = install_materialize_ini(&file->cached.ini);
    if (staged->cachedIni == nullptr) {
      return install_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
                           "cached INI materialization failed");
    }
  }
  if (file->cached.pathPresent) {
    staged->cachedIniPath = install_strdup(file->cached.path);
    if (staged->cachedIniPath == nullptr) {
      return install_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
                           "cached INI path copy failed");
    }
  }
  return true;
}

static void install_copy_view(const VssnapRoomView *src, RuntimeView *out) {
  out->enabled = src->enabled != 0;
  out->portX = src->portX;
  out->portY = src->portY;
  out->portWidth = src->portWidth;
  out->portHeight = src->portHeight;
  out->cameraId = src->cameraId;
  out->surfaceId = src->surfaceId;
}

static void install_copy_camera(const VssnapRoomCamera *src, GMLCamera *out) {
  out->allocated = src->allocated != 0;
  out->viewX = src->viewX;
  out->viewY = src->viewY;
  out->viewWidth = src->viewWidth;
  out->viewHeight = src->viewHeight;
  out->borderX = src->borderX;
  out->borderY = src->borderY;
  out->speedX = src->speedX;
  out->speedY = src->speedY;
  out->objectId = src->objectId;
  out->viewAngle = src->viewAngle;
  memcpy(out->viewMatrix.m, src->viewMatrix, sizeof(out->viewMatrix.m));
  memcpy(out->projectionMatrix.m, src->projectionMatrix,
         sizeof(out->projectionMatrix.m));
}

static void install_copy_background(const VssnapRoomBackground *src,
                                    RuntimeBackground *out) {
  out->visible = src->visible != 0;
  out->foreground = src->foreground != 0;
  out->backgroundIndex = src->backgroundIndex;
  out->x = src->x;
  out->y = src->y;
  out->tileX = src->tileX != 0;
  out->tileY = src->tileY != 0;
  out->speedX = src->speedX;
  out->speedY = src->speedY;
  out->xScale = src->xScale;
  out->yScale = src->yScale;
  out->stretch = src->stretch != 0;
  out->alpha = src->alpha;
}

static bool install_find_parsed_layer(DataWin *donor, int32_t roomIndex,
                                      uint32_t layerId, RoomLayer **outLayer,
                                      CaptureInstancesError *error) {
  if (roomIndex < 0 || (uint32_t)roomIndex >= donor->room.count) {
    return install_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                         "rebind roomIndex %d outside donor ROOM", roomIndex);
  }
  Room *room = &donor->room.rooms[roomIndex];
  if (!room->payloadLoaded && donor->lazyLoadRooms &&
      donor->lazyLoadFile != nullptr) {
    DataWin_loadRoomPayload(donor, roomIndex);
  }
  if (!room->payloadLoaded || room->layers == nullptr) {
    return install_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                         "rebind room %d parsed payload is unavailable",
                         roomIndex);
  }
  for (uint32_t i = 0; i < room->layerCount; i++) {
    if (room->layers[i].id == layerId) {
      *outLayer = &room->layers[i];
      return true;
    }
  }
  return install_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                       "rebind layer id %u not found in room %d", layerId,
                       roomIndex);
}

static bool install_resolve_sprite_name(DataWin *donor,
                                        const VssnapRoomRebind *rebind,
                                        const char **outName,
                                        CaptureInstancesError *error) {
  if (!rebind->present) {
    return install_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                         "borrowed sprite name has no rebind identity");
  }
  RoomLayer *layer = nullptr;
  if (!install_find_parsed_layer(donor, rebind->roomIndex, rebind->layerId,
                                 &layer, error))
    return false;
  if (layer->assetsData == nullptr ||
      rebind->elementIndex >= layer->assetsData->spriteCount) {
    return install_error(
        error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
        "sprite name rebind elementIndex outside parsed sprites");
  }
  *outName = layer->assetsData->sprites[rebind->elementIndex].name;
  return true;
}

static bool install_resolve_tile(DataWin *donor, const VssnapRoomRebind *rebind,
                                 const RoomTile **outTile,
                                 CaptureInstancesError *error) {
  if (!rebind->present) {
    return install_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                         "borrowed tile has no rebind identity");
  }
  RoomLayer *layer = nullptr;
  if (!install_find_parsed_layer(donor, rebind->roomIndex, rebind->layerId,
                                 &layer, error))
    return false;
  if (layer->assetsData == nullptr ||
      rebind->elementIndex >= layer->assetsData->legacyTileCount) {
    return install_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                         "tile rebind elementIndex outside parsed legacyTiles");
  }
  *outTile = &layer->assetsData->legacyTiles[rebind->elementIndex];
  return true;
}

static bool install_validate_tilemap_rebind(DataWin *donor,
                                            const VssnapRoomTilemapData *tilemap,
                                            bool dynamicLayer,
                                            CaptureInstancesError *error) {
  const VssnapRoomRebind *rebind = &tilemap->rebind;
  if (!rebind->present) {
    return install_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                         "tilemap has no rebind identity");
  }
  // Runtime-created layers have no parsed donor layer to rebind to. Capture
  // still writes their original parsed-room identity as provenance, but donor
  // resolution is meaningful only for parsed-backed layers.
  if (dynamicLayer)
    return true;
  RoomLayer *layer = nullptr;
  if (!install_find_parsed_layer(donor, rebind->roomIndex, rebind->layerId,
                                 &layer, error))
    return false;
  if (rebind->elementIndex != 0) {
    return install_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                         "tilemap rebind elementIndex %u is malformed",
                         rebind->elementIndex);
  }
  if (layer->tilesData == nullptr) {
    return install_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                         "tilemap rebind layer %u in room %d has no tilesData",
                         rebind->layerId, rebind->roomIndex);
  }
  return true;
}

static void install_copy_room_tile(const VssnapRoomTile *src, RoomTile *out) {
  out->x = src->x;
  out->y = src->y;
  out->useSpriteDefinition = src->useSpriteDefinition != 0;
  out->backgroundDefinition = src->backgroundDefinition;
  out->sourceX = src->sourceX;
  out->sourceY = src->sourceY;
  out->width = src->width;
  out->height = src->height;
  out->tileDepth = src->tileDepth;
  out->instanceID = src->instanceID;
  out->scaleX = src->scaleX;
  out->scaleY = src->scaleY;
  out->color = src->color;
  out->alpha = src->alpha;
}

static bool install_wire_tile_matches_donor(const VssnapRoomTile *wire,
                                            const RoomTile *donor) {
  return wire->x == donor->x && wire->y == donor->y &&
         (wire->useSpriteDefinition != 0) == donor->useSpriteDefinition &&
         wire->backgroundDefinition == donor->backgroundDefinition &&
         wire->sourceX == donor->sourceX && wire->sourceY == donor->sourceY &&
         wire->width == donor->width && wire->height == donor->height &&
         wire->tileDepth == donor->tileDepth &&
         wire->instanceID == donor->instanceID &&
         wire->scaleX == donor->scaleX && wire->scaleY == donor->scaleY &&
         wire->color == donor->color && wire->alpha == donor->alpha;
}

static bool install_materialize_element(PreparedSemanticSnapshot *prepared,
                                        const VssnapRoomElement *wire,
                                        bool dynamicLayer,
                                        RuntimeLayerElement *out,
                                        CaptureInstancesError *error) {
  DataWin *donor = prepared->donor;
  memset(out, 0, sizeof(*out));
  out->id = wire->id;
  out->type = (RuntimeLayerElementType)wire->type;
  out->visible = wire->visible != 0;
  out->alpha = wire->alpha;
  out->blend = wire->blend;

  switch (out->type) {
  case RuntimeLayerElementType_Background: {
    if (!wire->backgroundPresent)
      return install_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                           "background runtime element lacks payload");
    out->backgroundElement =
        (RuntimeBackgroundElement *)calloc(1, sizeof(*out->backgroundElement));
    if (out->backgroundElement == nullptr)
      return install_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
                           "background element allocation failed");
    out->backgroundElement->spriteIndex = wire->background.spriteIndex;
    out->backgroundElement->visible = wire->background.visible != 0;
    out->backgroundElement->hTiled = wire->background.hTiled != 0;
    out->backgroundElement->vTiled = wire->background.vTiled != 0;
    out->backgroundElement->stretch = wire->background.stretch != 0;
    out->backgroundElement->xScale = wire->background.xScale;
    out->backgroundElement->yScale = wire->background.yScale;
    out->backgroundElement->blend = wire->background.blend;
    out->backgroundElement->alpha = wire->background.alpha;
    out->backgroundElement->xOffset = wire->background.xOffset;
    out->backgroundElement->yOffset = wire->background.yOffset;
    out->backgroundElement->imageIndex = wire->background.imageIndex;
    return true;
  }
  case RuntimeLayerElementType_Instance:
    out->instanceId = wire->instanceId;
    return true;
  case RuntimeLayerElementType_Sprite: {
    if (!wire->spritePresent)
      return install_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                           "sprite runtime element lacks payload");
    const VssnapRoomSpriteElement *src = &wire->sprite;
    // Resolve and validate the borrowed sprite name BEFORE allocating the
    // payload shell: a donor-unresolvable rebind must never strand a partial
    // element outside layer.elements ownership (t1-contrarian P0-1).
    const char *resolvedName = nullptr;
    if (src->nameKind == VSSNAP_ROOM_SPRITE_NAME_BORROWED) {
      if (!install_resolve_sprite_name(donor, &src->nameRebind, &resolvedName,
                                       error))
        return false;
    } else if (src->nameKind != VSSNAP_ROOM_SPRITE_NAME_NULL) {
      return install_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                           "sprite name kind %u is malformed", src->nameKind);
    }
    out->spriteElement =
        (RuntimeSpriteElement *)calloc(1, sizeof(*out->spriteElement));
    if (out->spriteElement == nullptr)
      return install_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
                           "sprite element allocation failed");
    out->spriteElement->name = resolvedName;
    out->spriteElement->spriteIndex = src->spriteIndex;
    out->spriteElement->x = src->x;
    out->spriteElement->y = src->y;
    out->spriteElement->scaleX = src->scaleX;
    out->spriteElement->scaleY = src->scaleY;
    out->spriteElement->color = src->color;
    out->spriteElement->animationSpeed = src->animationSpeed;
    out->spriteElement->animationSpeedType = src->animationSpeedType;
    out->spriteElement->frameIndex = src->frameIndex;
    out->spriteElement->rotation = src->rotation;
    return true;
  }
  case RuntimeLayerElementType_Tile: {
    if (!wire->tilePresent)
      return install_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                           "tile runtime element lacks payload");
    if (wire->tileProvenance == VSSNAP_ROOM_TILE_PROVENANCE_BORROWED_PARSED) {
      const RoomTile *borrowed = nullptr;
      if (!install_resolve_tile(donor, &wire->tileRebind, &borrowed, error))
        return false;
      if (install_wire_tile_matches_donor(&wire->tile, borrowed)) {
        out->tileElement = (RoomTile *)borrowed;
        out->tileElementOwned = false;
        out->tileElementDynamic = false;
        return true;
      }
      // Correctly implemented copy-on-write means a borrowed parsed tile can no
      // longer diverge from donor memory at runtime. If such divergence is
      // serialized anyway, the wire bytes are the semantic state and must not be
      // silently discarded: install them as the owned persisted-parsed shape.
      out->tileElement = (RoomTile *)calloc(1, sizeof(*out->tileElement));
      if (out->tileElement == nullptr)
        return install_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
                             "divergent tile element allocation failed");
      install_copy_room_tile(&wire->tile, out->tileElement);
      out->tileElementOwned = true;
      out->tileElementDynamic = false;
      return true;
    }
    if (wire->tileProvenance != VSSNAP_ROOM_TILE_PROVENANCE_OWNED_DYNAMIC &&
        wire->tileProvenance !=
            VSSNAP_ROOM_TILE_PROVENANCE_OWNED_PERSISTED_PARSED) {
      return install_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                           "tile provenance %u is malformed",
                           wire->tileProvenance);
    }
    out->tileElement = (RoomTile *)calloc(1, sizeof(*out->tileElement));
    if (out->tileElement == nullptr)
      return install_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
                           "tile element allocation failed");
    install_copy_room_tile(&wire->tile, out->tileElement);
    out->tileElementOwned = true;
    out->tileElementDynamic =
        wire->tileProvenance == VSSNAP_ROOM_TILE_PROVENANCE_OWNED_DYNAMIC;
    return true;
  }
  case RuntimeLayerElementType_Tilemap: {
    if (!wire->tilemapPresent)
      return install_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                           "tilemap runtime element lacks payload");
    // Validate the cell shape BEFORE allocating the shell, and release the
    // shell again if the cell allocation itself fails: no failure path may
    // strand a partial element outside layer.elements ownership
    // (t1-contrarian P0-1).
    if (wire->tilemap.cellCount != 0 &&
        wire->tilemap.cellCount > SIZE_MAX / sizeof(uint32_t)) {
      return install_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                           "tilemap cell count exceeds host allocation range");
    }
    out->tilemapData =
        (RoomLayerTilesData *)calloc(1, sizeof(*out->tilemapData));
    if (out->tilemapData == nullptr)
      return install_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
                           "tilemap allocation failed");
    out->tilemapData->backgroundIndex = wire->tilemap.backgroundIndex;
    out->tilemapData->tilesX = wire->tilemap.tilesX;
    out->tilemapData->tilesY = wire->tilemap.tilesY;
    if (wire->tilemap.cellCount != 0) {
      out->tilemapData->tileData = (uint32_t *)malloc(
          (size_t)wire->tilemap.cellCount * sizeof(uint32_t));
      if (out->tilemapData->tileData == nullptr) {
        free(out->tilemapData);
        out->tilemapData = nullptr;
        return install_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
                             "tilemap cells allocation failed");
      }
      memcpy(out->tilemapData->tileData, wire->tilemap.tileData,
             (size_t)wire->tilemap.cellCount * sizeof(uint32_t));
    }
    if (!install_validate_tilemap_rebind(donor, &wire->tilemap, dynamicLayer,
                                         error)) {
      free(out->tilemapData->tileData);
      free(out->tilemapData);
      out->tilemapData = nullptr;
      return false;
    }
    // R8a: every installed tilemap is an owned payload copy. The rebind is
    // validated donor identity even though the payload remains an owned copy.
    out->tilemapDataOwned = true;
    return true;
  }
  default:
    return install_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                         "unsupported runtime layer element type %u",
                         wire->type);
  }
}

static bool
install_materialize_runtime_layers(PreparedSemanticSnapshot *prepared,
                                   const VssnapRoomRuntimeLayer *wireLayers,
                                   uint32_t count, RuntimeLayer **outLayers,
                                   CaptureInstancesError *error) {
  *outLayers = nullptr;
  arrsetcap(*outLayers, count);
  for (uint32_t i = 0; i < count; i++) {
    const VssnapRoomRuntimeLayer *src = &wireLayers[i];
    RuntimeLayer layer;
    memset(&layer, 0, sizeof(layer));
    layer.id = src->id;
    layer.depth = src->depth;
    layer.drawOrder = src->drawOrder;
    layer.automaticDepth = src->automaticDepth != 0;
    layer.visible = src->visible != 0;
    layer.xOffset = src->xOffset;
    layer.yOffset = src->yOffset;
    layer.hSpeed = src->hSpeed;
    layer.vSpeed = src->vSpeed;
    layer.dynamic = src->dynamic != 0;
    if (src->dynamicName != nullptr) {
      layer.dynamicName = install_strdup(src->dynamicName);
      if (layer.dynamicName == nullptr) {
        return install_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
                             "runtime layer dynamicName copy failed");
      }
    }
    layer.beginScript = src->beginScript;
    layer.endScript = src->endScript;
    layer.shaderIndex = src->shaderIndex;
    arrsetcap(layer.elements, src->elementCount);
    for (uint32_t j = 0; j < src->elementCount; j++) {
      RuntimeLayerElement element;
      if (!install_materialize_element(prepared, &src->elements[j],
                                       src->dynamic != 0, &element, error)) {
        Runner_freeRuntimeLayer(&layer);
        return false;
      }
      arrput(layer.elements, element);
    }
    arrput(*outLayers, layer);
  }
  return true;
}

static bool install_materialize_tile_layers(const VssnapRoomTileLayer *wire,
                                            uint32_t count,
                                            TileLayerMapEntry **outMap) {
  *outMap = nullptr;
  for (uint32_t i = 0; i < count; i++) {
    TileLayerState state;
    state.visible = wire[i].visible != 0;
    state.offsetX = wire[i].offsetX;
    state.offsetY = wire[i].offsetY;
    int key = wire[i].depth;
    hmput(*outMap, key, state);
  }
  return true;
}

static bool install_materialize_saved_rooms(PreparedSemanticSnapshot *prepared,
                                            const VssnapRoom *room,
                                            CaptureInstancesError *error) {
  Runner *staged = &prepared->runner;
  DataWin *donor = prepared->donor;
  // savedRoomStates and its per-room instance wiring are established before
  // decoder release in install_materialize_instances_and_vm; keep the backing
  // allocation here idempotent only as a defensive fallback.
  if (staged->savedRoomStates == nullptr) {
    staged->savedRoomStates =
        (SavedRoomState *)calloc(donor->room.count, sizeof(SavedRoomState));
    if (staged->savedRoomStates == nullptr && donor->room.count != 0) {
      return install_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
                           "savedRoomStates allocation failed");
    }
  }
  for (uint32_t r = 0; r < room->savedRoomCount; r++) {
    const VssnapRoomSavedState *src = &room->savedRooms[r];
    SavedRoomState *out = &staged->savedRoomStates[src->roomIndex];
    out->initialized = true;
    out->backgroundColor = src->backgroundColor;
    out->drawBackgroundColor = src->drawBackgroundColor != 0;
    out->viewsEnabled = src->viewsEnabled != 0;
    for (size_t i = 0; i < VSSNAP_ROOM_VIEW_COUNT; i++)
      install_copy_view(&src->views[i], &out->views[i]);
    for (size_t i = 0; i < VSSNAP_ROOM_BACKGROUND_COUNT; i++)
      install_copy_background(&src->backgrounds[i], &out->backgrounds[i]);
    for (size_t i = 0; i < VSSNAP_ROOM_DEFAULT_CAMERA_COUNT; i++)
      install_copy_camera(&src->defaultCameras[i], &out->defaultCameras[i]);
    install_materialize_tile_layers(src->tileLayers, src->tileLayerCount,
                                    &out->tileLayerMap);
    if (!install_materialize_runtime_layers(prepared, src->runtimeLayers,
                                            src->runtimeLayerCount,
                                            &out->runtimeLayers, error))
      return false;
    // Instance objects were already wired into out->instances in canonical
    // order before decoder release, so a failure anywhere in this post-release
    // phase still leaves every decoded object reachable for teardown. Verify
    // the pre-wiring instead of wiring here.
    if (arrlenu(out->instances) != src->instanceCount) {
      return install_error(
          error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
          "saved room %u pre-wired instance count %td != serialized %u", r,
          arrlen(out->instances), src->instanceCount);
    }
  }
  return true;
}

static bool install_materialize_room(PreparedSemanticSnapshot *prepared,
                                     const VssnapRoom *room,
                                     CaptureInstancesError *error) {
  Runner *staged = &prepared->runner;
  DataWin *donor = prepared->donor;
  staged->currentRoomIndex = room->currentRoomIndex;
  staged->currentRoomOrderPosition = room->currentRoomOrderPosition;
  Room *current = &donor->room.rooms[room->currentRoomIndex];
  if (!current->payloadLoaded && donor->lazyLoadRooms &&
      donor->lazyLoadFile != nullptr) {
    DataWin_loadRoomPayload(donor, room->currentRoomIndex);
  }
  if (!current->payloadLoaded) {
    return install_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                         "current room %d parsed payload is unavailable",
                         room->currentRoomIndex);
  }
  staged->currentRoom = current;
  staged->backgroundColor = room->backgroundColor;
  staged->drawBackgroundColor = room->drawBackgroundColor != 0;
  staged->viewsEnabled = room->viewsEnabled != 0;
  staged->nextLayerId = room->nextLayerId;
  staged->nextLayerDrawOrder = room->nextLayerDrawOrder;
  for (size_t i = 0; i < VSSNAP_ROOM_VIEW_COUNT; i++)
    install_copy_view(&room->views[i], &staged->views[i]);
  for (size_t i = 0; i < VSSNAP_ROOM_BACKGROUND_COUNT; i++)
    install_copy_background(&room->backgrounds[i], &staged->backgrounds[i]);
  for (size_t i = 0; i < VSSNAP_ROOM_DEFAULT_CAMERA_COUNT; i++)
    install_copy_camera(&room->defaultCameras[i], &staged->defaultCameras[i]);
  for (size_t i = 0; i < VSSNAP_ROOM_USER_CAMERA_COUNT; i++)
    install_copy_camera(&room->userCameras[i], &staged->userCameras[i]);
  install_copy_camera(&room->surfaceCamera, &staged->surfaceCamera);
  install_copy_camera(&room->guiCamera, &staged->guiCamera);
  install_materialize_tile_layers(room->tileLayers, room->tileLayerCount,
                                  &staged->tileLayerMap);
  if (!install_materialize_runtime_layers(prepared, room->runtimeLayers,
                                          room->runtimeLayerCount,
                                          &staged->runtimeLayers, error))
    return false;
  if (!install_materialize_saved_rooms(prepared, room, error))
    return false;

  uint32_t gridWidth = current->width;
  uint32_t gridHeight = current->height;
  staged->spatialGrid = SpatialGrid_create(gridWidth, gridHeight);
  if (staged->spatialGrid == nullptr) {
    return install_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
                         "spatial grid allocation failed");
  }
  return true;
}

static bool install_materialize_input(PreparedSemanticSnapshot *prepared,
                                      const VssnapInpt *input,
                                      CaptureInstancesError *error) {
  Runner *staged = &prepared->runner;
  staged->keyboard =
      (RunnerKeyboardState *)calloc(1, sizeof(RunnerKeyboardState));
  staged->mouse = (RunnerMouseState *)calloc(1, sizeof(RunnerMouseState));
  staged->gamepads =
      (RunnerGamepadState *)calloc(1, sizeof(RunnerGamepadState));
  if (staged->keyboard == nullptr || staged->mouse == nullptr ||
      staged->gamepads == nullptr) {
    return install_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
                         "input state allocation failed");
  }
  for (size_t i = 0; i < VSSNAP_INPT_KEY_COUNT; i++) {
    staged->keyboard->keyDown[i] = input->keyboard.keyDown[i] != 0;
    staged->keyboard->keyPressed[i] = input->keyboard.keyPressed[i] != 0;
    staged->keyboard->keyReleased[i] = input->keyboard.keyReleased[i] != 0;
    staged->keyboard->keyMap[i] = input->keyboard.keyMap[i];
  }
  staged->keyboard->lastKey = input->keyboard.lastKey;
  staged->keyboard->lastNonSaveStateKey = input->keyboard.lastNonSaveStateKey;
  staged->keyboard->lastChar[0] = (char)input->keyboard.lastChar[0];
  staged->keyboard->lastChar[1] = (char)input->keyboard.lastChar[1];
  staged->keyboard->stringLen = (int32_t)input->keyboard.stringLength;
  if (input->keyboard.string != nullptr) {
    memcpy(staged->keyboard->string, input->keyboard.string,
           input->keyboard.stringLength);
    staged->keyboard->string[input->keyboard.stringLength] = '\0';
  }

  staged->mouse->screenX = input->mouse.screenX;
  staged->mouse->screenY = input->mouse.screenY;
  staged->mouse->normalizedX = input->mouse.normalizedX;
  staged->mouse->normalizedY = input->mouse.normalizedY;
  staged->mouse->roomX = input->mouse.roomX;
  staged->mouse->roomY = input->mouse.roomY;
  for (size_t i = 0; i < VSSNAP_INPT_MOUSE_BUTTON_COUNT; i++) {
    staged->mouse->buttonDown[i] = input->mouse.buttonDown[i] != 0;
    staged->mouse->buttonPressed[i] = input->mouse.buttonPressed[i] != 0;
    staged->mouse->buttonReleased[i] = input->mouse.buttonReleased[i] != 0;
  }
  staged->mouse->wheelUp = input->mouse.wheelUp != 0;
  staged->mouse->wheelDown = input->mouse.wheelDown != 0;
  staged->mouse->currentButton = input->mouse.currentButton;
  staged->mouse->lastButton = input->mouse.lastButton;

  staged->gamepads->connectedCount = input->connectedCount;
  for (size_t slot = 0; slot < VSSNAP_INPT_GAMEPAD_COUNT; slot++) {
    const VssnapInptGamepad *src = &input->gamepads[slot];
    GamepadSlot *out = &staged->gamepads->slots[slot];
    out->connectedPrev = src->connectedPrev != 0;
    out->connected = src->connected != 0;
    out->jid = src->connected ? src->jid : 0;
    if (src->description != nullptr) {
      snprintf(out->description, sizeof(out->description), "%s",
               src->description);
    }
    if (src->guid != nullptr) {
      snprintf(out->guid, sizeof(out->guid), "%s", src->guid);
    }
    for (size_t i = 0; i < VSSNAP_INPT_GAMEPAD_BUTTON_COUNT; i++) {
      out->buttonDownPrev[i] = src->buttonDownPrev[i] != 0;
      out->buttonDown[i] = src->buttonDown[i] != 0;
      out->buttonPressed[i] = src->buttonPressed[i] != 0;
      out->buttonReleased[i] = src->buttonReleased[i] != 0;
      out->buttonValue[i] = src->buttonValue[i];
    }
    for (size_t i = 0; i < VSSNAP_INPT_GAMEPAD_AXIS_COUNT; i++)
      out->axisValue[i] = src->axisValue[i];
    out->deadzone = src->deadzone;
    out->triggerThreshold = src->triggerThreshold;
  }
  return true;
}

static void install_materialize_time(PreparedSemanticSnapshot *prepared,
                                     const VssnapTime *timeValue) {
  Runner *staged = &prepared->runner;
  Runner_setVirtualTimeEnvironment(
      staged, timeValue->deltaTime, timeValue->osTimeMs,
      timeValue->sessionTimeNanos, nullptr, 0, nullptr, 0);
  for (size_t i = 0; i < VSSNAP_TIME_RANDOM_STATE_COUNT; i++) {
    staged->random.state[i] = timeValue->randomState[i];
  }
  staged->random.index = timeValue->randomIndex;
  staged->initialRandomSeed = timeValue->initialRandomSeed;
  staged->randomizeEntropyEnabled = timeValue->randomizeEntropyEnabled != 0;
  staged->gameSpeedOverride = timeValue->gameSpeedOverride;
  staged->fps = timeValue->fps;
  staged->fpsReal = timeValue->fpsReal;
}

static bool
install_materialize_instances_and_vm(PreparedSemanticSnapshot *prepared,
                                     const SemanticSnapshot *snapshot,
                                     CaptureInstancesError *error) {
  Runner *staged = &prepared->runner;
  VMContext *vm = &prepared->vm;
  const VssnapInst *inst = snapshot->inst;
  DataWin *donor = prepared->donor;

  arrsetcap(staged->instances, inst->instanceCount);
  for (uint32_t i = 0; i < inst->instanceCount; i++) {
    bool ok = true;
    Instance *object = install_ref_instance(prepared, inst->instances[i], &ok);
    if (!ok) {
      return install_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                           "INST live instance ref %u is invalid", i);
    }
    arrput(staged->instances, object);
  }

  arrsetcap(staged->structInstances, inst->structInstanceCount);
  for (uint32_t i = 0; i < inst->structInstanceCount; i++) {
    bool ok = true;
    Instance *object =
        install_ref_struct(prepared, inst->structInstances[i], &ok);
    if (!ok) {
      return install_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                           "INST struct registry ref %u is invalid", i);
    }
    object->structRegistryIndex = (int32_t)i;
    arrput(staged->structInstances, object);
    if (!GraphDecoder_noteStructRegistryEntry(prepared->decoder,
                                              inst->structInstances[i].id)) {
      return install_error(error, CAPTURE_INSTANCES_ERROR_GRAPH,
                           "struct registry role note failed: %s",
                           GraphDecoder_error(prepared->decoder));
    }
  }

  {
    bool ok = true;
    Instance *global =
        install_ref_struct(prepared, inst->globalScopeInstance, &ok);
    if (!ok || global == nullptr) {
      return install_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                           "globalScopeInstance is missing or mistyped");
    }
    vm->globalScopeInstance = global;
    if (!GraphDecoder_noteGlobalScopeInstance(prepared->decoder,
                                              inst->globalScopeInstance.id)) {
      return install_error(error, CAPTURE_INSTANCES_ERROR_GRAPH,
                           "global scope role note failed: %s",
                           GraphDecoder_error(prepared->decoder));
    }
  }

  if (inst->staticEntryCount != 0) {
    vm->staticInitialized =
        (bool *)calloc(inst->staticEntryCount, sizeof(bool));
    vm->staticStructs =
        (Instance **)calloc(inst->staticEntryCount, sizeof(Instance *));
    if (vm->staticInitialized == nullptr || vm->staticStructs == nullptr) {
      return install_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
                           "static table allocation failed");
    }
  }
  for (uint32_t i = 0; i < inst->staticEntryCount; i++) {
    const VssnapInstStaticEntry *entry = &inst->staticEntries[i];
    if (entry->codeIndex != (int32_t)i) {
      return install_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                           "static entries are not canonical codeIndex order");
    }
    vm->staticInitialized[i] = entry->staticInitialized != 0;
    if (entry->staticStruct.kind != VSSNAP_GRAPH_REF_NULL) {
      bool ok = true;
      vm->staticStructs[i] =
          install_ref_struct(prepared, entry->staticStruct, &ok);
      if (!ok) {
        return install_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                             "static entry %u has invalid struct ref", i);
      }
      if (!GraphDecoder_noteStaticStruct(prepared->decoder, entry->codeIndex,
                                         entry->staticStruct.id)) {
        return install_error(error, CAPTURE_INSTANCES_ERROR_GRAPH,
                             "static role note failed: %s",
                             GraphDecoder_error(prepared->decoder));
      }
    }
  }

  // Rebuild the varNameMap from donor inventory plus snapshot dynamic entries;
  // post-capture dirty dynamic names are deliberately absent.
  int32_t maxSelfVarID = 0;
  for (uint32_t i = 0; i < donor->vari.variableCount; i++) {
    Variable *variable = &donor->vari.variables[i];
    if (variable->varID < 0)
      continue;
    if (shgeti(vm->varNameMap, (char *)variable->name) < 0) {
      char *key = install_strdup(variable->name);
      if (key == nullptr) {
        return install_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
                             "donor variable name copy failed");
      }
      shput(vm->varNameMap, key, variable->varID);
    }
    if (variable->varID > maxSelfVarID)
      maxSelfVarID = variable->varID;
  }
  if (inst->baseDynamicVarID != maxSelfVarID + 1) {
    return install_error(
        error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
        "INST baseDynamicVarID %d does not match recomputed donor base %d",
        inst->baseDynamicVarID, maxSelfVarID + 1);
  }
  for (uint32_t i = 0; i < inst->dynamicVarCount; i++) {
    // stb_ds shput does not copy the key and silently updates the value when
    // the key already exists: a dynamic name colliding with a donor-preserved
    // entry would both overwrite the mandatory donor mapping and leak the
    // strdup'd duplicate key. A valid capture cannot contain this state (the
    // live map itself cannot hold duplicate keys), so it is impossible by
    // construction and must be rejected before any copy is made
    // (t1-contrarian P0-3).
    if (shgeti(vm->varNameMap, inst->dynamicVars[i].name) >= 0) {
      return install_error(
          error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
          "dynamic variable name '%s' collides with an existing varNameMap "
          "entry",
          inst->dynamicVars[i].name);
    }
    char *key = install_strdup(inst->dynamicVars[i].name);
    if (key == nullptr) {
      return install_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
                           "dynamic variable name copy failed");
    }
    shput(vm->varNameMap, key, inst->dynamicVars[i].varId);
  }
  vm->nextDynamicVarID = inst->nextDynamicVarID;
  vm->currentArrayOwner =
      inst->currentArrayOwnerKind == VSSNAP_WIRE_ARRAY_OWNER_NULL
          ? nullptr
          : (void *)(uintptr_t)inst->currentArrayOwnerToken;
  vm->actionRelativeFlag = inst->actionRelativeFlag != 0;

  if (inst->disabledObjectCount != 0) {
    sh_new_strdup(staged->disabledObjects);
    for (uint32_t i = 0; i < inst->disabledObjectCount; i++)
      shput(staged->disabledObjects, inst->disabledObjects[i].key,
            (int)inst->disabledObjects[i].value);
  }
  // Wire every ROOM saved-instance root while decoder object shells are still
  // queryable. The owning refs were already shape/uniqueness-validated, but the
  // actual object pointers must be captured before finish+releaseObjects: the
  // binding prepare order intentionally materializes ROOM payloads only after
  // decoder ownership has transferred into the staged world.
  size_t savedObjectTotal = 0;
  const VssnapRoom *roomWire = snapshot->room;
  for (uint32_t r = 0; r < roomWire->savedRoomCount; r++)
    savedObjectTotal += roomWire->savedRooms[r].instanceCount;
  // The savedRoomStates backing array and the per-room instance wiring are
  // established HERE, while the decoder still owns every object shell. The
  // instance objects are decoded heap memory; if they only entered the staged
  // world inside the post-release ROOM materialization, any failure in that
  // phase (e.g. a crafted runtime-layer element) would leave them unreachable
  // from every runner root and therefore unfreeable — a measured 328-byte
  // leak per omitted object on the prepare failure path. Wiring them into the
  // world now keeps every decoded object covered by the census-based teardown
  // no matter where post-release materialization fails.
  if (staged->savedRoomStates == nullptr) {
    staged->savedRoomStates =
        (SavedRoomState *)calloc(donor->room.count, sizeof(SavedRoomState));
    if (staged->savedRoomStates == nullptr && donor->room.count != 0) {
      return install_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
                           "savedRoomStates allocation failed");
    }
  }
  arrsetcap(prepared->savedRoomInstanceObjects, savedObjectTotal);
  for (uint32_t r = 0; r < roomWire->savedRoomCount; r++) {
    const VssnapRoomSavedState *saved = &roomWire->savedRooms[r];
    arrsetcap(staged->savedRoomStates[saved->roomIndex].instances,
              saved->instanceCount);
    for (uint32_t i = 0; i < saved->instanceCount; i++) {
      bool ok = true;
      Instance *object =
          install_ref_instance(prepared, saved->instances[i], &ok);
      if (!ok) {
        return install_error(
            error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
            "saved room %u instance ref %u is invalid before release", r, i);
      }
      arrput(prepared->savedRoomInstanceObjects, object);
      arrput(staged->savedRoomStates[saved->roomIndex].instances, object);
    }
  }
  return true;
}

static bool install_build_object_caches(PreparedSemanticSnapshot *prepared,
                                        CaptureInstancesError *error) {
  Runner *staged = &prepared->runner;
  DataWin *donor = prepared->donor;
  uint32_t objectCount = donor->objt.count;
  if (objectCount != 0) {
    staged->instancesByObject =
        (Instance ***)calloc(objectCount, sizeof(Instance **));
    staged->instancesByExactObject =
        (Instance ***)calloc(objectCount, sizeof(Instance **));
    if (staged->instancesByObject == nullptr ||
        staged->instancesByExactObject == nullptr) {
      return install_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
                           "object-list backing allocation failed");
    }
  }

  size_t *inclusiveCounts =
      (size_t *)calloc(objectCount == 0 ? 1 : objectCount, sizeof(size_t));
  size_t *exactCounts =
      (size_t *)calloc(objectCount == 0 ? 1 : objectCount, sizeof(size_t));
  if (inclusiveCounts == nullptr || exactCounts == nullptr) {
    free(inclusiveCounts);
    free(exactCounts);
    return install_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
                         "object-list count allocation failed");
  }
  for (size_t i = 0; i < arrlenu(staged->instances); i++) {
    Instance *instance = staged->instances[i];
    int32_t object = instance->objectIndex;
    int32_t depth = 0;
    if (object >= 0 && (uint32_t)object < objectCount)
      exactCounts[object]++;
    while (object >= 0 && (uint32_t)object < objectCount && depth < 32) {
      inclusiveCounts[object]++;
      object = donor->objt.objects[object].parentId;
      depth++;
    }
  }
  for (uint32_t object = 0; object < objectCount; object++) {
    arrsetcap(staged->instancesByObject[object], inclusiveCounts[object]);
    arrsetcap(staged->instancesByExactObject[object], exactCounts[object]);
  }
  free(inclusiveCounts);
  free(exactCounts);

  // Fill the pre-reserved staged tables through the same helper that maintains
  // live object caches. arrput cannot grow here because the capacity
  // calculation above is exact for the immutable snapshot population.
  for (size_t i = 0; i < arrlenu(staged->instances); i++) {
    Instance *instance = staged->instances[i];
    Runner_addInstanceToObjectLists(staged, instance);
    int key = (int)instance->instanceId;
    hmput(staged->instancesById, key, instance);
  }
  for (size_t i = 0; i < arrlenu(staged->structInstances); i++) {
    Instance *instance = staged->structInstances[i];
    int key = (int)instance->instanceId;
    hmput(staged->instancesById, key, instance);
  }
  if (staged->savedRoomStates != nullptr) {
    for (uint32_t room = 0; room < donor->room.count; room++) {
      if (!staged->savedRoomStates[room].initialized)
        continue;
      for (size_t i = 0; i < arrlenu(staged->savedRoomStates[room].instances);
           i++) {
        Instance *instance = staged->savedRoomStates[room].instances[i];
        int key = (int)instance->instanceId;
        hmput(staged->instancesById, key, instance);
      }
    }
  }
  // The spatial index is part of the prepared cache population, not a lazy
  // post-commit structure. instancesById is fully populated above, so the real
  // sync helper can now materialize collisionCells/grid buckets while every
  // allocation is still inside prepare.
  if (staged->spatialGrid != nullptr) {
    SpatialGrid_syncGrid(staged, staged->spatialGrid);
  }
  return true;
}

static bool install_materialize_scalars(PreparedSemanticSnapshot *prepared,
                                        const VssnapInst *inst,
                                        CaptureInstancesError *error) {
  Runner *staged = &prepared->runner;
  staged->paused = inst->paused != 0;
  staged->appSurfaceEnabled = inst->appSurfaceEnabled != 0;
  staged->appSurfaceAutoDraw = inst->appSurfaceAutoDraw != 0;
  staged->usingAppSurface = inst->usingAppSurface != 0;
  staged->applicationWidth = inst->applicationWidth;
  staged->applicationHeight = inst->applicationHeight;
  staged->oldApplicationWidth = inst->oldApplicationWidth;
  staged->oldApplicationHeight = inst->oldApplicationHeight;
  staged->score = inst->score;
  staged->lives = inst->lives;
  staged->health = inst->health;
  staged->mpPotMaxrot = inst->mpPotMaxrot;
  staged->mpPotStep = inst->mpPotStep;
  staged->mpPotAhead = inst->mpPotAhead;
  staged->mpPotOnSpot = inst->mpPotOnSpot != 0;
  staged->dateTimeLocal = inst->dateTimeLocal != 0;
  staged->mathEpsilon = inst->mathEpsilon;
  staged->collisionCompatibilityMode = inst->collisionCompatibilityMode != 0;
  staged->guiWidth = inst->guiWidth;
  staged->guiHeight = inst->guiHeight;
  staged->currentCursor = inst->currentCursor;
  staged->cursorSprite = inst->cursorSprite;
  staged->cursorSpriteSubimage = inst->cursorSpriteSubimage;
  if (inst->windowTitlePresent) {
    staged->windowTitle = install_strdup(inst->windowTitle);
    if (staged->windowTitle == nullptr) {
      return install_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
                           "windowTitle copy failed");
    }
  }
  staged->drawEnabled = inst->drawEnabled != 0;
  staged->forceDrawDepth = inst->forceDrawDepth != 0;
  staged->forcedDepth = inst->forcedDepth;
  staged->applyOffsetForPrimitives = inst->applyOffsetForPrimitives != 0;
  for (size_t i = 0; i < VSSNAP_INST_SURFACE_STACK_LEN; i++)
    staged->surfaceStack[i] = inst->surfaceStack[i];
  staged->asyncLoadMapId = inst->asyncLoadMapId;
  staged->eventDataMapId = inst->eventDataMapId;
  staged->asyncBufferNextRequestId = inst->asyncBufferNextRequestId;
  staged->xboxAsyncIdCounter = inst->xboxAsyncIdCounter;
  staged->nextCallLaterId = inst->nextCallLaterId;
  staged->osType = (YoYoOperatingSystem)inst->osType;
  staged->debugMode = inst->debugMode != 0;
  staged->freeCamPanX = inst->freeCamPanX;
  staged->freeCamPanY = inst->freeCamPanY;
  staged->freeCamZoom = inst->freeCamZoom;
  staged->applicationSurfaceId = inst->applicationSurfaceId;
  staged->gameStartFired = inst->gameStartFired != 0;
  staged->frameCount = inst->frameCount;
  staged->nextInstanceId = inst->nextInstanceId;
  staged->pendingRoom = inst->pendingRoom;
  arrsetlen(staged->cachedDrawables, 0);
  staged->drawableListStructureDirty = true;
  staged->drawableListSortDirty = true;
  return true;
}

static void install_free_var_name_map(VMContext *vm) {
  if (vm == nullptr)
    return;
  for (ptrdiff_t i = 0; i < shlen(vm->varNameMap); i++)
    free(vm->varNameMap[i].key);
  shfree(vm->varNameMap);
  vm->varNameMap = nullptr;
}

static void install_free_input_states(Runner *runner) {
  if (runner == nullptr)
    return;
  free(runner->keyboard);
  runner->keyboard = nullptr;
  free(runner->mouse);
  runner->mouse = nullptr;
  free(runner->gamepads);
  runner->gamepads = nullptr;
}

// Pre-release failure cleanup. Before GraphDecoder_releaseObjects the decoder
// still bulk-owns every array/method/struct shell and every string nested in
// those objects. Root RValues returned by GraphDecoder_decodeRValue may claim
// object ownership, but decRef'ing them here would corrupt the decoder bulk;
// only their malloc-copied root strings are independently owned (R3).
static void install_shallow_free_root_rvalue(RValue *value) {
  if (value != nullptr && value->type == RVALUE_STRING &&
      value->ownsReference && value->string != nullptr) {
    free((void *)value->string);
    value->string = nullptr;
    value->ownsReference = false;
  }
}

static void install_shallow_free_rvalue_array(RValue *items, size_t count) {
  for (size_t i = 0; i < count; i++)
    install_shallow_free_root_rvalue(&items[i]);
  arrfree(items);
}

static void install_shallow_free_dscr(Runner *runner) {
  for (size_t i = 0; i < arrlenu(runner->dsListPool); i++)
    install_shallow_free_rvalue_array(runner->dsListPool[i].items,
                                      arrlenu(runner->dsListPool[i].items));
  arrfree(runner->dsListPool);
  runner->dsListPool = nullptr;

  for (size_t i = 0; i < arrlenu(runner->dsQueuePool); i++)
    install_shallow_free_rvalue_array(runner->dsQueuePool[i].items,
                                      arrlenu(runner->dsQueuePool[i].items));
  arrfree(runner->dsQueuePool);
  runner->dsQueuePool = nullptr;

  for (size_t i = 0; i < arrlenu(runner->dsStackPool); i++)
    install_shallow_free_rvalue_array(runner->dsStackPool[i].items,
                                      arrlenu(runner->dsStackPool[i].items));
  arrfree(runner->dsStackPool);
  runner->dsStackPool = nullptr;

  for (size_t i = 0; i < arrlenu(runner->dsPriorityPool); i++) {
    for (size_t j = 0; j < arrlenu(runner->dsPriorityPool[i].items); j++)
      install_shallow_free_root_rvalue(
          &runner->dsPriorityPool[i].items[j].item);
    arrfree(runner->dsPriorityPool[i].items);
  }
  arrfree(runner->dsPriorityPool);
  runner->dsPriorityPool = nullptr;

  for (size_t i = 0; i < arrlenu(runner->dsGridPool); i++) {
    DsGrid *grid = &runner->dsGridPool[i];
    if (grid->items != nullptr) {
      uint64_t cells = grid->width > 0 && grid->height > 0
                           ? (uint64_t)grid->width * (uint64_t)grid->height
                           : 0;
      for (uint64_t j = 0; j < cells; j++)
        install_shallow_free_root_rvalue(&grid->items[j]);
      free(grid->items);
    }
  }
  arrfree(runner->dsGridPool);
  runner->dsGridPool = nullptr;

  for (size_t i = 0; i < arrlenu(runner->dsMapPool); i++) {
    DsMapEntry *map = runner->dsMapPool[i];
    if (map != nullptr) {
      for (ptrdiff_t j = 0; j < shlen(map); j++) {
        free(map[j].key);
        install_shallow_free_root_rvalue(&map[j].value);
      }
      shfree(map);
    }
  }
  arrfree(runner->dsMapPool);
  runner->dsMapPool = nullptr;

  for (size_t i = 0; i < arrlenu(runner->gmlBufferPool); i++)
    free(runner->gmlBufferPool[i].data);
  arrfree(runner->gmlBufferPool);
  runner->gmlBufferPool = nullptr;

  for (size_t i = 0; i < arrlenu(runner->mpGridPool); i++)
    free(runner->mpGridPool[i].cells);
  arrfree(runner->mpGridPool);
  runner->mpGridPool = nullptr;
}

static void
install_shallow_free_prerelease(PreparedSemanticSnapshot *prepared) {
  arrfree(prepared->runner.instances);
  prepared->runner.instances = nullptr;
  arrfree(prepared->runner.structInstances);
  prepared->runner.structInstances = nullptr;
  free(prepared->vm.staticInitialized);
  prepared->vm.staticInitialized = nullptr;
  free(prepared->vm.staticStructs);
  prepared->vm.staticStructs = nullptr;
  install_shallow_free_dscr(&prepared->runner);
  install_free_var_name_map(&prepared->vm);
  shfree(prepared->runner.disabledObjects);
  prepared->runner.disabledObjects = nullptr;
  // The saved-room instance backing arrays are prepared-side memory even
  // though the objects they reference stay decoder-owned until release; drop
  // the backing arrays here without touching the decoder-owned instances.
  if (prepared->runner.savedRoomStates != nullptr &&
      prepared->donor != nullptr) {
    for (uint32_t room = 0; room < prepared->donor->room.count; room++) {
      arrfree(prepared->runner.savedRoomStates[room].instances);
      prepared->runner.savedRoomStates[room].instances = nullptr;
    }
    free(prepared->runner.savedRoomStates);
    prepared->runner.savedRoomStates = nullptr;
  }
}

void PreparedSemanticSnapshot_free(PreparedSemanticSnapshot *prepared) {
  if (prepared == nullptr)
    return;
  if (!prepared->committed) {
    if (!prepared->objectsReleased) {
      install_shallow_free_prerelease(prepared);
    } else {
      Runner_teardownSemanticWorld(&prepared->runner, nullptr);
      free(prepared->runner.windowTitle);
      install_free_var_name_map(&prepared->vm);
      install_free_input_states(&prepared->runner);
    }
  }
  arrfree(prepared->savedRoomInstanceObjects);
  if (prepared->decoder != nullptr)
    GraphDecoder_free(prepared->decoder);
  free(prepared);
}

// ===[ Semantic-root reachability coverage (t1-contrarian P0-2) ]===
// GraphDecoder_finish proves only local strong-closure: a crafted artifact can
// carry decoded objects that no semantic root references — an instance omitted
// from INST/ROOM wiring, or a disconnected strongly-cycling array pair whose
// internal edges satisfy the strong-count closure. After releaseObjects those
// objects would have no owner: install wires only root-referenced objects and
// teardown censuses only runner roots, so they would leak on every path.
// Before any ownership transfer, every decoded array/method/struct/instance
// must be reachable from the staged semantic roots. A canonical capture only
// serializes what its own root walk reaches, so anything unreachable is
// impossible by construction and rejects the artifact while the decoder still
// owns every object, keeping failure cleanup allocation-neutral. Edge types
// and roots mirror the GraphWalker_censusRunner teardown census exactly, plus
// the pre-release saved-room staging that only materializes into
// savedRoomStates after releaseObjects.
typedef struct {
  uint8_t kind; // 1 array, 2 method, 3 instance/struct
  void *object;
} InstallCoverageWork;

static void install_coverage_push(InstallPtrSetEntry **seen,
                                  InstallCoverageWork **work, uint8_t kind,
                                  void *object) {
  if (object == nullptr)
    return;
  uintptr_t key = (uintptr_t)object;
  if (hmgeti(*seen, key) >= 0)
    return;
  hmput(*seen, key, 1);
  InstallCoverageWork item = {kind, object};
  arrput(*work, item);
}

static bool install_coverage_contains(InstallPtrSetEntry *seen,
                                      const void *object) {
  uintptr_t key = (uintptr_t)object;
  return hmgeti(seen, key) >= 0;
}

static void install_coverage_push_value(InstallPtrSetEntry **seen,
                                        InstallCoverageWork **work,
                                        const RValue *value) {
  if (value == nullptr)
    return;
  if (value->type == RVALUE_ARRAY)
    install_coverage_push(seen, work, 1, value->array);
  else if (value->type == RVALUE_METHOD)
    install_coverage_push(seen, work, 2, value->method);
  else if (value->type == RVALUE_STRUCT)
    install_coverage_push(seen, work, 3, value->structInst);
}

static void install_coverage_scan_instance(InstallPtrSetEntry **seen,
                                           InstallCoverageWork **work,
                                           Instance *inst) {
  if (inst->selfVars.entries != nullptr) {
    for (uint32_t slot = 0; slot < inst->selfVars.capacity; slot++) {
      const IntRValueEntry *entry = &inst->selfVars.entries[slot];
      if (entry->key != INT_RVALUE_HASHMAP_EMPTY_KEY)
        install_coverage_push_value(seen, work, &entry->value);
    }
  }
  install_coverage_push(seen, work, 3, inst->staticParent);
}

static void install_coverage_scan_array(InstallPtrSetEntry **seen,
                                        InstallCoverageWork **work,
                                        GMLArray *array) {
  if (array->type == GML_LEGACY_ARRAY) {
    for (int32_t row = 0; row < array->legacy.rowCount; row++) {
      for (int32_t col = 0; col < array->legacy.rows[row].length; col++)
        install_coverage_push_value(seen, work,
                                    &array->legacy.rows[row].data[col]);
    }
  } else if (array->type == GML_MODERN_ARRAY) {
    for (int32_t i = 0; i < array->modern.length; i++)
      install_coverage_push_value(seen, work, &array->modern.data[i]);
  }
}

static void install_coverage_seed_rvalue_array(InstallPtrSetEntry **seen,
                                               InstallCoverageWork **work,
                                               RValue *items) {
  for (size_t i = 0; i < arrlenu(items); i++)
    install_coverage_push_value(seen, work, &items[i]);
}

static bool
install_verify_graph_object_coverage(PreparedSemanticSnapshot *prepared,
                                     const SemanticSnapshot *snapshot,
                                     CaptureInstancesError *error) {
  Runner *staged = &prepared->runner;
  VMContext *vm = &prepared->vm;
  const VssnapInst *inst = snapshot->inst;
  const VssnapGrph *grph = snapshot->grph;
  InstallPtrSetEntry *seen = nullptr;
  InstallCoverageWork *work = nullptr;

  for (size_t i = 0; i < arrlenu(staged->instances); i++)
    install_coverage_push(&seen, &work, 3, staged->instances[i]);
  for (size_t i = 0; i < arrlenu(staged->structInstances); i++)
    install_coverage_push(&seen, &work, 3, staged->structInstances[i]);
  install_coverage_push(&seen, &work, 3, vm->globalScopeInstance);
  if (vm->staticStructs != nullptr) {
    for (uint32_t i = 0; i < inst->staticEntryCount; i++)
      install_coverage_push(&seen, &work, 3, vm->staticStructs[i]);
  }
  for (size_t i = 0; i < arrlenu(prepared->savedRoomInstanceObjects); i++)
    install_coverage_push(&seen, &work, 3,
                          prepared->savedRoomInstanceObjects[i]);
  for (size_t i = 0; i < arrlenu(staged->dsListPool); i++)
    install_coverage_seed_rvalue_array(&seen, &work,
                                       staged->dsListPool[i].items);
  for (size_t i = 0; i < arrlenu(staged->dsQueuePool); i++)
    install_coverage_seed_rvalue_array(&seen, &work,
                                       staged->dsQueuePool[i].items);
  for (size_t i = 0; i < arrlenu(staged->dsStackPool); i++)
    install_coverage_seed_rvalue_array(&seen, &work,
                                       staged->dsStackPool[i].items);
  for (size_t i = 0; i < arrlenu(staged->dsPriorityPool); i++) {
    for (size_t j = 0; j < arrlenu(staged->dsPriorityPool[i].items); j++)
      install_coverage_push_value(&seen, &work,
                                  &staged->dsPriorityPool[i].items[j].item);
  }
  for (size_t i = 0; i < arrlenu(staged->dsGridPool); i++) {
    DsGrid *grid = &staged->dsGridPool[i];
    if (grid->items == nullptr || grid->width <= 0 || grid->height <= 0)
      continue;
    size_t count = (size_t)grid->width * (size_t)grid->height;
    for (size_t j = 0; j < count; j++)
      install_coverage_push_value(&seen, &work, &grid->items[j]);
  }
  for (size_t i = 0; i < arrlenu(staged->dsMapPool); i++) {
    DsMapEntry *map = staged->dsMapPool[i];
    for (ptrdiff_t j = 0; j < shlen(map); j++)
      install_coverage_push_value(&seen, &work, &map[j].value);
  }

  while (arrlen(work) > 0) {
    InstallCoverageWork item = arrpop(work);
    if (item.kind == 1)
      install_coverage_scan_array(&seen, &work, (GMLArray *)item.object);
    else if (item.kind == 3)
      install_coverage_scan_instance(&seen, &work, (Instance *)item.object);
    // kind 2 methods are leaf objects: no outgoing object references.
  }

  const char *uncoveredKind = nullptr;
  uint32_t uncoveredId = 0;
  for (uint32_t i = 0; uncoveredKind == nullptr && i < grph->arrayCount; i++) {
    GMLArray *object = GraphDecoder_getArray(prepared->decoder, i);
    if (object == nullptr || !install_coverage_contains(seen, object)) {
      uncoveredKind = "array";
      uncoveredId = i;
    }
  }
  for (uint32_t i = 0; uncoveredKind == nullptr && i < grph->methodCount; i++) {
    GMLMethod *object = GraphDecoder_getMethod(prepared->decoder, i);
    if (object == nullptr || !install_coverage_contains(seen, object)) {
      uncoveredKind = "method";
      uncoveredId = i;
    }
  }
  for (uint32_t i = 0; uncoveredKind == nullptr && i < grph->structCount; i++) {
    Instance *object = GraphDecoder_getStruct(prepared->decoder, i);
    if (object == nullptr || !install_coverage_contains(seen, object)) {
      uncoveredKind = "struct";
      uncoveredId = i;
    }
  }
  for (uint32_t i = 0; uncoveredKind == nullptr && i < grph->instanceCount;
       i++) {
    Instance *object = GraphDecoder_getInstance(prepared->decoder, i);
    if (object == nullptr || !install_coverage_contains(seen, object)) {
      uncoveredKind = "instance";
      uncoveredId = i;
    }
  }
  arrfree(work);
  hmfree(seen);
  if (uncoveredKind != nullptr) {
    return install_error(
        error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
        "decoded %s graph-id %u is unreachable from semantic roots",
        uncoveredKind, uncoveredId);
  }
  return true;
}

static bool install_validate_surface_metadata(const SemanticSnapshot *snapshot,
                                              CaptureInstancesError *error) {
  const bool featureBit = (snapshot->meta.semanticFeatureFlags &
                           VSSNAP_SEMANTIC_FEATURE_SURFACE_METADATA) != 0;
  const bool hasSurf = snapshot->surfBytes != nullptr ||
                       snapshot->surfLen != 0 || snapshot->surf != nullptr;
  if (featureBit != hasSurf) {
    return install_error(
        error, CAPTURE_INSTANCES_ERROR_WIRE,
        "semanticFeatureFlags bit0/SURF coherence violation: bit %s but SURF "
        "is %s",
        featureBit ? "set" : "clear", hasSurf ? "present" : "absent");
  }
  const bool pixelBit = (snapshot->meta.semanticFeatureFlags &
                         VSSNAP_SEMANTIC_FEATURE_SURFACE_PIXELS) != 0;
  if (pixelBit && !featureBit) {
    return install_error(
        error, CAPTURE_INSTANCES_ERROR_WIRE,
        "semanticFeatureFlags 0x2 surface-pixel bit requires bit0 surface "
        "metadata to be set");
  }
  if (snapshot->surf != nullptr) {
    for (uint32_t i = 0; i < snapshot->surf->slotCount; i++) {
      const VssnapSurfSlot *slot = &snapshot->surf->slots[i];
      if (slot->present == 0)
        continue;
      if (pixelBit && slot->mode != VSSNAP_SURF_MODE_PIXEL_RGBA8) {
        return install_error(
            error, CAPTURE_INSTANCES_ERROR_WIRE,
            "semanticFeatureFlags surface-pixel bit set but live slot %u "
            "encodes metadata-only mode 0",
            i);
      }
      if (!pixelBit && slot->mode != VSSNAP_SURF_MODE_METADATA_ONLY) {
        return install_error(
            error, CAPTURE_INSTANCES_ERROR_WIRE,
            "semanticFeatureFlags surface-pixel bit clear but live slot %u "
            "encodes pixel mode 1",
            i);
      }
    }
  }
  if (!hasSurf)
    return true;
  if (snapshot->surfBytes == nullptr || snapshot->surfLen == 0 ||
      snapshot->surf == nullptr) {
    return install_error(
        error, CAPTURE_INSTANCES_ERROR_WIRE,
        "SURF byte/object coherence violation: canonical bytes and decoded "
        "object must both be present");
  }
  const char *invalid = vssnap_surf_validate_wire_shape(snapshot->surf);
  if (invalid != nullptr) {
    return install_error(error, CAPTURE_INSTANCES_ERROR_WIRE,
                         "SURF wire shape invalid: %s", invalid);
  }
  if (snapshot->surf->applicationSurfaceId !=
      snapshot->inst->applicationSurfaceId) {
    return install_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                         "SURF applicationSurfaceId %d does not match INST "
                         "applicationSurfaceId %d",
                         snapshot->surf->applicationSurfaceId,
                         snapshot->inst->applicationSurfaceId);
  }

  VssnapWireWriter writer;
  vssnap_wire_writer_init(&writer);
  if (!vssnap_surf_encode_wire(snapshot->surf, &writer) || writer.error) {
    vssnap_wire_writer_free(&writer);
    return install_error(error, CAPTURE_INSTANCES_ERROR_WIRE,
                         "SURF canonical re-encode failed");
  }
  const bool canonical =
      writer.len == snapshot->surfLen &&
      memcmp(writer.bytes, snapshot->surfBytes, snapshot->surfLen) == 0;
  vssnap_wire_writer_free(&writer);
  if (!canonical) {
    return install_error(error, CAPTURE_INSTANCES_ERROR_WIRE,
                         "SURF canonical bytes do not match decoded object");
  }
  return true;
}

static bool install_validate_render_state(const SemanticSnapshot *snapshot,
                                          CaptureInstancesError *error) {
  const bool featureBit = (snapshot->meta.semanticFeatureFlags &
                           VSSNAP_SEMANTIC_FEATURE_RENDER_STATE) != 0;
  const bool hasRndr = snapshot->rndrBytes != nullptr ||
                       snapshot->rndrLen != 0 || snapshot->rndr != nullptr;
  if (featureBit != hasRndr) {
    return install_error(
        error, CAPTURE_INSTANCES_ERROR_WIRE,
        "semanticFeatureFlags bit2/RNDR coherence violation: bit %s but RNDR "
        "is %s",
        featureBit ? "set" : "clear", hasRndr ? "present" : "absent");
  }
  if (!hasRndr) return true;
  if (snapshot->rndrBytes == nullptr || snapshot->rndrLen == 0 ||
      snapshot->rndr == nullptr) {
    return install_error(
        error, CAPTURE_INSTANCES_ERROR_WIRE,
        "RNDR byte/object coherence violation: canonical bytes and decoded "
        "object must both be present");
  }
  const char *invalid = vssnap_rndr_validate_wire_shape(snapshot->rndr);
  if (invalid != nullptr) {
    return install_error(error, CAPTURE_INSTANCES_ERROR_WIRE,
                         "RNDR wire shape invalid: %s", invalid);
  }

  VssnapWireWriter writer;
  vssnap_wire_writer_init(&writer);
  if (!vssnap_rndr_encode_wire(snapshot->rndr, &writer) || writer.error) {
    vssnap_wire_writer_free(&writer);
    return install_error(error, CAPTURE_INSTANCES_ERROR_WIRE,
                         "RNDR canonical re-encode failed");
  }
  const bool canonical =
      writer.len == snapshot->rndrLen &&
      memcmp(writer.bytes, snapshot->rndrBytes, snapshot->rndrLen) == 0;
  vssnap_wire_writer_free(&writer);
  if (!canonical) {
    return install_error(error, CAPTURE_INSTANCES_ERROR_WIRE,
                         "RNDR canonical bytes do not match decoded object");
  }
  if (snapshot->rndr->currentShader != -1) {
    return install_error(
        error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
        "RNDR install hard-fails currentShader %d; shader restoration is out "
        "of scope",
        snapshot->rndr->currentShader);
  }
  if (snapshot->rndr->drawDepth != 0.0f) {
    return install_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                         "RNDR install rejects nonzero legacy drawDepth %g",
                         (double)snapshot->rndr->drawDepth);
  }
  if (snapshot->rndr->legacyTextureCoordinates != 0) {
    return install_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                         "RNDR install rejects legacy texture coordinate mode");
  }
  return true;
}

static bool install_prepare_validate_inputs(Runner *runner,
                                            const SemanticSnapshot *snapshot,
                                            const InstallPlan *plan,
                                            CaptureInstancesError *error) {
  if (runner == nullptr || snapshot == nullptr) {
    return install_error(
        error, CAPTURE_INSTANCES_ERROR_INVALID_ARGUMENT,
        "prepare install requires runner, snapshot, and error output");
  }
  if (runner->dataWin == nullptr || runner->vmContext == nullptr) {
    return install_error(error, CAPTURE_INSTANCES_ERROR_INVALID_ARGUMENT,
                         "runner dataWin/vmContext is null");
  }
  if (snapshot->grph == nullptr || snapshot->inst == nullptr ||
      snapshot->dscr == nullptr || snapshot->file == nullptr ||
      snapshot->time == nullptr || snapshot->inpt == nullptr ||
      snapshot->room == nullptr || snapshot->vspc == nullptr ||
      snapshot->digs == nullptr) {
    return install_error(
        error, CAPTURE_INSTANCES_ERROR_INVALID_ARGUMENT,
        "semantic snapshot is missing a required decoded chunk");
  }
  if (!install_validate_surface_metadata(snapshot, error))
    return false;
  if (!install_validate_render_state(snapshot, error))
    return false;
  if (!runner->dataWin->hasSha256 ||
      memcmp(runner->dataWin->sha256, snapshot->meta.donorSha256, 32) != 0) {
    return install_error(
        error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
        "snapshot donor hash does not match the loaded data.win");
  }
  if (snapshot->surf != nullptr &&
      (plan == nullptr || plan->installSurfaces == nullptr)) {
    return install_error(
        error, CAPTURE_INSTANCES_ERROR_INVALID_ARGUMENT,
        "snapshot contains SURF metadata but install plan lacks "
        "installSurfaces callback");
  }
  if (snapshot->rndr != nullptr &&
      (plan == nullptr || plan->installRenderState == nullptr)) {
    return install_error(
        error, CAPTURE_INSTANCES_ERROR_INVALID_ARGUMENT,
        "snapshot contains RNDR render state but install plan lacks "
        "installRenderState callback");
  }
  if (snapshot->audi != nullptr &&
      (plan == nullptr || plan->realizeAudio == nullptr)) {
    return install_error(
        error, CAPTURE_INSTANCES_ERROR_INVALID_ARGUMENT,
        "snapshot contains AUDI audio state but install plan lacks "
        "realizeAudio callback");
  }
  if (snapshot->audi != nullptr &&
      (plan == nullptr || plan->prepareAudio == nullptr ||
       plan->quiesceAudio == nullptr)) {
    return install_error(
        error, CAPTURE_INSTANCES_ERROR_INVALID_ARGUMENT,
        "snapshot contains AUDI audio state but install plan lacks "
        "prepareAudio/quiesceAudio callbacks");
  }
  return true;
}

/* Test-only fault injection for the restore-handshake stage matrix. The
 * stage string is process-global because the CLI parse layer and the control
 * boundary live in different translation units; production runs never set it.
 * "preflight" and "staging" fail the prepare pipeline at their stage
 * boundaries; "post-teardown" fails commit at entry, immediately after the
 * ordered teardown has already destroyed the live semantic world;
 * "surface-alloc" fails after the ownership transfer immediately before the
 * surface backend allocation hook. */
static char installTestFaultStage[32] = "";

void SemanticInstall_setTestFaultStage(const char *stage) {
  if (stage == nullptr) {
    installTestFaultStage[0] = '\0';
    return;
  }
  snprintf(installTestFaultStage, sizeof(installTestFaultStage), "%s", stage);
}

static bool install_test_fault_active(const char *stage) {
  return installTestFaultStage[0] != '\0' &&
         strcmp(installTestFaultStage, stage) == 0;
}

PreparedSemanticSnapshot *
Runner_prepareSemanticInstall(Runner *runner, const SemanticSnapshot *snapshot,
                              const InstallPlan *plan,
                              CaptureInstancesError *outError) {
  CaptureInstancesError localError;
  CaptureInstancesError *error = outError != nullptr ? outError : &localError;
  error->code = CAPTURE_INSTANCES_ERROR_NONE;
  error->message[0] = '\0';
  if (!install_prepare_validate_inputs(runner, snapshot, plan, error))
    return nullptr;

  PreparedSemanticSnapshot *prepared =
      (PreparedSemanticSnapshot *)calloc(1, sizeof(*prepared));
  if (prepared == nullptr) {
    install_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
                  "prepared snapshot allocation failed");
    return nullptr;
  }
  prepared->donor = runner->dataWin;
  prepared->snapshot = snapshot;
  memset(&prepared->runner, 0, sizeof(prepared->runner));
  memset(&prepared->vm, 0, sizeof(prepared->vm));
  prepared->runner.dataWin = runner->dataWin;
  prepared->runner.vmContext = &prepared->vm;
  prepared->vm.runner = &prepared->runner;
  prepared->vm.dataWin = runner->dataWin;
  prepared->vm.builtinMap = runner->vmContext->builtinMap;

  prepared->decoder = GraphDecoder_create(&prepared->vm, runner->dataWin);
  if (prepared->decoder == nullptr) {
    install_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
                  "graph decoder allocation failed");
    PreparedSemanticSnapshot_free(prepared);
    return nullptr;
  }
  if (!GraphDecoder_loadGRPH(prepared->decoder, snapshot->grphBytes,
                             snapshot->grphLen)) {
    install_error(error, CAPTURE_INSTANCES_ERROR_GRAPH,
                  "GRPH decode failed: %s",
                  GraphDecoder_error(prepared->decoder));
    PreparedSemanticSnapshot_free(prepared);
    return nullptr;
  }

  if (install_test_fault_active("preflight")) {
    install_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                  "injected semantic install fault at stage preflight");
    PreparedSemanticSnapshot_free(prepared);
    return nullptr;
  }

  // The object population and role tables are immutable from here onward.
  if (!install_validate_cross_refs(prepared, snapshot, error) ||
      !install_materialize_dscr(prepared, snapshot->dscr, error) ||
      !install_materialize_instances_and_vm(prepared, snapshot, error)) {
    PreparedSemanticSnapshot_free(prepared);
    return nullptr;
  }

  if (!GraphDecoder_finish(prepared->decoder)) {
    install_error(error, CAPTURE_INSTANCES_ERROR_GRAPH,
                  "GRPH closure finish failed: %s",
                  GraphDecoder_error(prepared->decoder));
    PreparedSemanticSnapshot_free(prepared);
    return nullptr;
  }
  // Positive reachability closure: every decoded object must be reachable
  // from the wired semantic roots BEFORE ownership transfers out of the
  // decoder, so a rejection here is cleaned by the decoder bulk itself.
  if (!install_verify_graph_object_coverage(prepared, snapshot, error)) {
    PreparedSemanticSnapshot_free(prepared);
    return nullptr;
  }

  GraphDecoder_releaseObjects(prepared->decoder);
  prepared->objectsReleased = true;
  prepared->vm.snapshotOwnedMethodNames =
      GraphDecoder_takeOwnedMethodNames(prepared->decoder);

  if (install_test_fault_active("staging")) {
    install_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                  "injected semantic install fault at stage staging");
    PreparedSemanticSnapshot_free(prepared);
    return nullptr;
  }

  if (!install_materialize_file(prepared, snapshot->file, error) ||
      !install_materialize_input(prepared, snapshot->inpt, error) ||
      !install_materialize_room(prepared, snapshot->room, error) ||
      !install_build_object_caches(prepared, error) ||
      !install_materialize_scalars(prepared, snapshot->inst, error)) {
    PreparedSemanticSnapshot_free(prepared);
    return nullptr;
  }
  install_materialize_time(prepared, snapshot->time);

  // Decode-before-commit media validation: the layer-3 audio hook proves
  // required audiogroups decode and stages them for atomic install, so a
  // known-missing audio dependency fails here, before any teardown or memory
  // commit. Media hooks are unconditional-if-present and no-op for artifacts
  // without the chunk.
  if (plan != nullptr && plan->prepareAudio != nullptr) {
    if (!plan->prepareAudio(runner, snapshot, plan->prepareAudioContext,
                            error)) {
      PreparedSemanticSnapshot_free(prepared);
      return nullptr;
    }
  }
  return prepared;
}

static void install_copy_input_back(Runner *live,
                                    PreparedSemanticSnapshot *prepared) {
  if (live->keyboard != nullptr && prepared->runner.keyboard != nullptr) {
    *live->keyboard = *prepared->runner.keyboard;
  }
  if (live->mouse != nullptr && prepared->runner.mouse != nullptr) {
    *live->mouse = *prepared->runner.mouse;
  }
  if (live->gamepads != nullptr && prepared->runner.gamepads != nullptr) {
    *live->gamepads = *prepared->runner.gamepads;
  }
}

static void
install_transfer_semantic_state(Runner *live,
                                PreparedSemanticSnapshot *prepared) {
  Runner *staged = &prepared->runner;
  VMContext *liveVm = live->vmContext;
  VMContext *stagedVm = &prepared->vm;

  liveVm->globalScopeInstance = stagedVm->globalScopeInstance;
  liveVm->staticInitialized = stagedVm->staticInitialized;
  liveVm->staticStructs = stagedVm->staticStructs;
  liveVm->currentArrayOwner = stagedVm->currentArrayOwner;
  liveVm->actionRelativeFlag = stagedVm->actionRelativeFlag;
  liveVm->nextDynamicVarID = stagedVm->nextDynamicVarID;
  liveVm->snapshotOwnedMethodNames = stagedVm->snapshotOwnedMethodNames;
  liveVm->varNameMap = stagedVm->varNameMap;
  stagedVm->staticInitialized = nullptr;
  stagedVm->staticStructs = nullptr;
  stagedVm->snapshotOwnedMethodNames = nullptr;
  stagedVm->varNameMap = nullptr;
  stagedVm->globalScopeInstance = nullptr;

  live->instances = staged->instances;
  live->structInstances = staged->structInstances;
  live->instancesByObject = staged->instancesByObject;
  live->instancesByExactObject = staged->instancesByExactObject;
  live->instancesById = staged->instancesById;
  live->tileLayerMap = staged->tileLayerMap;
  live->runtimeLayers = staged->runtimeLayers;
  live->savedRoomStates = staged->savedRoomStates;
  live->disabledObjects = staged->disabledObjects;
  live->dsMapPool = staged->dsMapPool;
  live->dsListPool = staged->dsListPool;
  live->dsQueuePool = staged->dsQueuePool;
  live->dsStackPool = staged->dsStackPool;
  live->dsPriorityPool = staged->dsPriorityPool;
  live->dsGridPool = staged->dsGridPool;
  live->gmlBufferPool = staged->gmlBufferPool;
  live->mpGridPool = staged->mpGridPool;
  live->currentIni = staged->currentIni;
  live->currentIniPath = staged->currentIniPath;
  live->currentIniDirty = staged->currentIniDirty;
  live->cachedIni = staged->cachedIni;
  live->cachedIniPath = staged->cachedIniPath;
  live->spatialGrid = staged->spatialGrid;
  live->virtualAudioPositions = staged->virtualAudioPositions;
  live->virtualAudioPositionsActive = staged->virtualAudioPositionsActive;
  live->virtualRandomizeSeeds = staged->virtualRandomizeSeeds;
  live->virtualRandomizeSeedCursor = staged->virtualRandomizeSeedCursor;
  live->observedRandomizeSeeds = staged->observedRandomizeSeeds;

  staged->instances = nullptr;
  staged->structInstances = nullptr;
  staged->instancesByObject = nullptr;
  staged->instancesByExactObject = nullptr;
  staged->instancesById = nullptr;
  staged->tileLayerMap = nullptr;
  staged->runtimeLayers = nullptr;
  staged->savedRoomStates = nullptr;
  staged->disabledObjects = nullptr;
  staged->dsMapPool = nullptr;
  staged->dsListPool = nullptr;
  staged->dsQueuePool = nullptr;
  staged->dsStackPool = nullptr;
  staged->dsPriorityPool = nullptr;
  staged->dsGridPool = nullptr;
  staged->gmlBufferPool = nullptr;
  staged->mpGridPool = nullptr;
  staged->currentIni = nullptr;
  staged->currentIniPath = nullptr;
  staged->cachedIni = nullptr;
  staged->cachedIniPath = nullptr;
  staged->spatialGrid = nullptr;
  staged->virtualAudioPositions = nullptr;
  staged->virtualRandomizeSeeds = nullptr;
  staged->observedRandomizeSeeds = nullptr;

  live->currentRoom = staged->currentRoom;
  live->currentRoomIndex = staged->currentRoomIndex;
  live->currentRoomOrderPosition = staged->currentRoomOrderPosition;
  live->backgroundColor = staged->backgroundColor;
  live->drawBackgroundColor = staged->drawBackgroundColor;
  live->viewsEnabled = staged->viewsEnabled;
  live->nextLayerId = staged->nextLayerId;
  live->nextLayerDrawOrder = staged->nextLayerDrawOrder;
  memcpy(live->views, staged->views, sizeof(live->views));
  memcpy(live->backgrounds, staged->backgrounds, sizeof(live->backgrounds));
  memcpy(live->defaultCameras, staged->defaultCameras,
         sizeof(live->defaultCameras));
  memcpy(live->userCameras, staged->userCameras, sizeof(live->userCameras));
  live->surfaceCamera = staged->surfaceCamera;
  live->guiCamera = staged->guiCamera;

  live->paused = staged->paused;
  live->appSurfaceEnabled = staged->appSurfaceEnabled;
  live->appSurfaceAutoDraw = staged->appSurfaceAutoDraw;
  live->usingAppSurface = staged->usingAppSurface;
  live->applicationWidth = staged->applicationWidth;
  live->applicationHeight = staged->applicationHeight;
  live->oldApplicationWidth = staged->oldApplicationWidth;
  live->oldApplicationHeight = staged->oldApplicationHeight;
  live->score = staged->score;
  live->lives = staged->lives;
  live->health = staged->health;
  live->mpPotMaxrot = staged->mpPotMaxrot;
  live->mpPotStep = staged->mpPotStep;
  live->mpPotAhead = staged->mpPotAhead;
  live->mpPotOnSpot = staged->mpPotOnSpot;
  live->dateTimeLocal = staged->dateTimeLocal;
  live->mathEpsilon = staged->mathEpsilon;
  live->collisionCompatibilityMode = staged->collisionCompatibilityMode;
  live->guiWidth = staged->guiWidth;
  live->guiHeight = staged->guiHeight;
  live->currentCursor = staged->currentCursor;
  live->cursorSprite = staged->cursorSprite;
  live->cursorSpriteSubimage = staged->cursorSpriteSubimage;
  free(live->windowTitle);
  live->windowTitle = staged->windowTitle;
  staged->windowTitle = nullptr;
  live->drawEnabled = staged->drawEnabled;
  live->forceDrawDepth = staged->forceDrawDepth;
  live->forcedDepth = staged->forcedDepth;
  live->applyOffsetForPrimitives = staged->applyOffsetForPrimitives;
  memcpy(live->surfaceStack, staged->surfaceStack, sizeof(live->surfaceStack));
  live->asyncLoadMapId = staged->asyncLoadMapId;
  live->eventDataMapId = staged->eventDataMapId;
  live->asyncBufferNextRequestId = staged->asyncBufferNextRequestId;
  live->xboxAsyncIdCounter = staged->xboxAsyncIdCounter;
  live->nextCallLaterId = staged->nextCallLaterId;
  live->osType = staged->osType;
  live->debugMode = staged->debugMode;
  live->freeCamPanX = staged->freeCamPanX;
  live->freeCamPanY = staged->freeCamPanY;
  live->freeCamZoom = staged->freeCamZoom;
  live->applicationSurfaceId = staged->applicationSurfaceId;
  live->gameStartFired = staged->gameStartFired;
  live->frameCount = staged->frameCount;
  live->nextInstanceId = staged->nextInstanceId;
  live->pendingRoom = staged->pendingRoom;
  live->deltaTime = staged->deltaTime;
  live->virtualTimeEnabled = staged->virtualTimeEnabled;
  live->virtualTimeFrameLocked = staged->virtualTimeFrameLocked;
  live->virtualOsTimeMs = staged->virtualOsTimeMs;
  live->virtualSessionNanos = staged->virtualSessionNanos;
  live->virtualTimeReleaseRealtimeNanos =
      staged->virtualTimeReleaseRealtimeNanos;
  live->virtualTimeReleaseMonotonicNanos =
      staged->virtualTimeReleaseMonotonicNanos;
  live->random = staged->random;
  live->initialRandomSeed = staged->initialRandomSeed;
  live->randomizeEntropyEnabled = staged->randomizeEntropyEnabled;
  live->gameSpeedOverride = staged->gameSpeedOverride;
  live->fps = staged->fps;
  live->fpsReal = staged->fpsReal;
  live->collisionQueryCounter = 0;
  arrsetlen(live->cachedDrawables, 0);
  live->drawableListStructureDirty = true;
  live->drawableListSortDirty = true;

  install_copy_input_back(live, prepared);
  if (live->mouse != nullptr) {
    GMLReal roomX = (GMLReal)live->mouse->roomX;
    GMLReal roomY = (GMLReal)live->mouse->roomY;
    if (RunnerMouseMapping_computeRoomPosition(live, live->mouse, &roomX,
                                               &roomY)) {
      live->mouse->roomX = (double)roomX;
      live->mouse->roomY = (double)roomY;
    }
  }
}

InstallResult Runner_commitSemanticInstall(Runner *runner,
                                           PreparedSemanticSnapshot *prepared,
                                           const InstallPlan *plan) {
  if (runner == nullptr || prepared == nullptr || prepared->committed) {
    if (prepared != nullptr && !prepared->committed)
      PreparedSemanticSnapshot_free(prepared);
    return install_result(INSTALL_RESULT_INVALID_ARGUMENT,
                          "commit install requires a live runner and "
                          "uncommitted prepared snapshot");
  }
  if (runner->vmContext == nullptr) {
    PreparedSemanticSnapshot_free(prepared);
    return install_result(INSTALL_RESULT_INVALID_ARGUMENT,
                          "runner vmContext is null");
  }

  if (prepared->snapshot != nullptr && prepared->snapshot->surf != nullptr &&
      (plan == nullptr || plan->installSurfaces == nullptr)) {
    PreparedSemanticSnapshot_free(prepared);
    return install_result(
        INSTALL_RESULT_BACKEND_FAILURE,
        "snapshot contains SURF metadata but install plan lacks "
        "installSurfaces callback");
  }
  if (prepared->snapshot != nullptr && prepared->snapshot->rndr != nullptr &&
      (plan == nullptr || plan->installRenderState == nullptr)) {
    PreparedSemanticSnapshot_free(prepared);
    return install_result(
        INSTALL_RESULT_BACKEND_FAILURE,
        "snapshot contains RNDR render state but install plan lacks "
        "installRenderState callback");
  }
  if (prepared->snapshot != nullptr && prepared->snapshot->audi != nullptr &&
      (plan == nullptr || plan->realizeAudio == nullptr)) {
    PreparedSemanticSnapshot_free(prepared);
    return install_result(
        INSTALL_RESULT_BACKEND_FAILURE,
        "snapshot contains AUDI audio state but install plan lacks "
        "realizeAudio callback");
  }
  if (prepared->snapshot != nullptr && prepared->snapshot->audi != nullptr &&
      (plan == nullptr || plan->prepareAudio == nullptr ||
       plan->quiesceAudio == nullptr)) {
    PreparedSemanticSnapshot_free(prepared);
    return install_result(
        INSTALL_RESULT_BACKEND_FAILURE,
        "snapshot contains AUDI audio state but install plan lacks "
        "prepareAudio/quiesceAudio callbacks");
  }

  if (install_test_fault_active("post-teardown")) {
    // The commit-stage stub: this fires after the ordered teardown destroyed
    // the live semantic world, so the runner is no longer resumable. The
    // prepared object is still consumed exactly like any other commit failure.
    PreparedSemanticSnapshot_free(prepared);
    return install_result(
        INSTALL_RESULT_BACKEND_FAILURE,
        "injected semantic install fault at stage post-teardown");
  }

  // Spec step 1: physical audio quiescence lands BEFORE the memory commit.
  // The layer-3 hook suspends the backend and stops every physical voice so
  // no stale voice can advance across the ownership transfer; the backend
  // stays suspended until realizeAudio resumes it after realization. Failure
  // here is still pre-commit, so the transfer below never runs with a live
  // stale audio population behind it.
  if (plan != nullptr && plan->quiesceAudio != nullptr) {
    CaptureInstancesError error;
    memset(&error, 0, sizeof(error));
    if (!plan->quiesceAudio(runner, prepared->snapshot,
                            plan->quiesceAudioContext, &error)) {
      PreparedSemanticSnapshot_free(prepared);
      return install_result(INSTALL_RESULT_BACKEND_FAILURE, error.message);
    }
  }

  // The ordered handshake is prepare -> teardown -> commit. By the time this
  // function runs the live semantic world has already been torn down, so every
  // fallible cache/map/array allocation must already have happened in prepare.
  // This transfer performs no arrput/hmput/shput and no ownership-copying
  // allocation; only the explicit installSurfaces backend hook may allocate.
  install_free_var_name_map(runner->vmContext);
  install_transfer_semantic_state(runner, prepared);
  prepared->committed = true;
  install_free_input_states(&prepared->runner);
  const SemanticSnapshot *snapshot = prepared->snapshot;

  if (install_test_fault_active("surface-alloc")) {
    // This is the real post-transfer surface-allocation failure point. The
    // semantic world has already been swapped in; only process-exit cleanup
    // invariants remain meaningful after this failure.
    PreparedSemanticSnapshot_free(prepared);
    return install_result(
        INSTALL_RESULT_BACKEND_FAILURE,
        "injected semantic install fault at stage surface-alloc");
  }

  if (plan != nullptr && plan->installSurfaces != nullptr) {
    CaptureInstancesError error;
    memset(&error, 0, sizeof(error));
    if (!plan->installSurfaces(runner, snapshot, plan->installSurfacesContext,
                               &error)) {
      PreparedSemanticSnapshot_free(prepared);
      return install_result(INSTALL_RESULT_BACKEND_FAILURE, error.message);
    }
  }
  if (plan != nullptr && plan->installRenderState != nullptr) {
    CaptureInstancesError error;
    memset(&error, 0, sizeof(error));
    if (!plan->installRenderState(runner, snapshot,
                                  plan->installRenderStateContext, &error)) {
      PreparedSemanticSnapshot_free(prepared);
      return install_result(INSTALL_RESULT_BACKEND_FAILURE, error.message);
    }
  }
  if (plan != nullptr && plan->realizeAudio != nullptr) {
    CaptureInstancesError error;
    memset(&error, 0, sizeof(error));
    if (!plan->realizeAudio(runner, snapshot, plan->realizeAudioContext,
                            &error)) {
      PreparedSemanticSnapshot_free(prepared);
      return install_result(INSTALL_RESULT_BACKEND_FAILURE, error.message);
    }
  }

  // fps and fpsReal are serialized display measurements, but their sampling
  // windows are host-clock state.  Rewinding across a one-second rollover can
  // otherwise leave the start frame ahead of the restored frameCount and make
  // the first post-restore fps calculation negative.
  {
    uint64_t commitNowNanos = nowNanos();
    runner->fpsWindowStartFrame = runner->frameCount;
    runner->fpsWindowStartNanos = commitNowNanos;
    runner->fpsRealFrameStartNanos = commitNowNanos;
  }
  PreparedSemanticSnapshot_free(prepared);
  return install_result(INSTALL_RESULT_OK, "");
}

void SemanticInstall_rebaseVirtualTimeRelease(Runner *runner,
                                              uint64_t realtimeAnchorNanos,
                                              uint64_t monotonicAnchorNanos) {
  if (runner == nullptr)
    return;
  runner->virtualTimeReleaseRealtimeNanos = realtimeAnchorNanos;
  runner->virtualTimeReleaseMonotonicNanos = monotonicAnchorNanos;
  runner->fpsWindowStartFrame = runner->frameCount;
  runner->fpsWindowStartNanos = monotonicAnchorNanos;
  runner->fpsRealFrameStartNanos = monotonicAnchorNanos;
}
