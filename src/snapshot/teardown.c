#include "snapshot/teardown.h"

#include "ini.h"
#include "instance.h"
#include "physics/physics.h"
#include "runner.h"
#include "snapshot/graph.h"
#include "spatial_grid.h"
#include "stb_ds.h"
#include "vm.h"

#include <stdlib.h>
#include <string.h>

static void free_runtime_layers_array(RuntimeLayer **layers) {
  if (layers == nullptr)
    return;
  size_t count = arrlenu(*layers);
  for (size_t i = 0; i < count; i++)
    Runner_freeRuntimeLayer(&(*layers)[i]);
  arrfree(*layers);
  *layers = nullptr;
}

static void clear_census_array_elements(GMLArray **arrays, size_t count) {
  for (size_t index = 0; index < count; index++) {
    GMLArray *arr = arrays[index];
    if (arr == nullptr)
      continue;
    if (arr->type == GML_LEGACY_ARRAY) {
      for (int32_t rowIndex = 0; rowIndex < arr->legacy.rowCount; rowIndex++) {
        GMLArrayRow *row = &arr->legacy.rows[rowIndex];
        for (int32_t columnIndex = 0; columnIndex < row->length;
             columnIndex++) {
          RValue_free(&row->data[columnIndex]);
          row->data[columnIndex] = RValue_makeUndefined();
        }
      }
    } else if (arr->type == GML_MODERN_ARRAY) {
      for (int32_t elementIndex = 0; elementIndex < arr->modern.length;
           elementIndex++) {
        RValue_free(&arr->modern.data[elementIndex]);
        arr->modern.data[elementIndex] = RValue_makeUndefined();
      }
    }
  }
}

#ifdef ENABLE_WAD17
static void release_vm_exception_state(VMContext *vm) {
  if (vm->parkedException != nullptr) {
    free(vm->parkedException->message);
    free(vm->parkedException);
    vm->parkedException = nullptr;
  }
  if (vm->exception != nullptr) {
    free(vm->exception->message);
    free(vm->exception);
    vm->exception = nullptr;
  }
  vm->exceptionHandlerStackTop = 0;
}
#endif

static void free_open_text_files(Runner *runner) {
  for (int32_t i = 0; i < MAX_OPEN_TEXT_FILES; i++) {
    OpenTextFile *file = &runner->openTextFiles[i];
    if (!file->isOpen)
      continue;
    free(file->content);
    free(file->writeBuffer);
    free(file->filePath);
    memset(file, 0, sizeof(*file));
  }
}

void Runner_teardownSemanticWorld(Runner *runner,
                                  SemanticTeardownResult *outResult) {
  if (outResult != nullptr)
    memset(outResult, 0, sizeof(*outResult));
  if (runner == nullptr)
    return;
  SemanticTeardownResult local;
  SemanticTeardownResult *out = outResult != nullptr ? outResult : &local;

  // Reachability is established before any drain step. Pins protect every
  // array/method from cascading frees while cyclic edges are dismantled.
  GraphObjectCensus census;
  bool censusOk = GraphWalker_censusRunner(runner, &census);
  if (!censusOk)
    memset(&census, 0, sizeof(census));
  for (size_t i = 0; i < census.arrayCount; i++)
    census.arrays[i]->refCount++;
  for (size_t i = 0; i < census.methodCount; i++)
    census.methods[i]->refCount++;

  // 1. Physics first.
  Physics_free(runner);

  // 2. VM references before instance memory. Static TABLES are per-world;
  // their structs are registry members and are not destroyed here.
  VMContext *vm = runner->vmContext;
  if (vm != nullptr) {
    free(vm->staticInitialized);
    vm->staticInitialized = nullptr;
    free(vm->staticStructs);
    vm->staticStructs = nullptr;
    Instance_free(vm->globalScopeInstance);
    vm->globalScopeInstance = nullptr;
#ifdef ENABLE_WAD17
    release_vm_exception_state(vm);
#endif
    for (size_t i = 0; i < arrlenu(vm->snapshotOwnedMethodNames); i++)
      free(vm->snapshotOwnedMethodNames[i]);
    arrfree(vm->snapshotOwnedMethodNames);
    vm->snapshotOwnedMethodNames = nullptr;
    vm->currentArrayOwner = nullptr;
    vm->savearefBalance = 0;
  }

  // 3. Live instances.
  for (size_t i = 0; i < arrlenu(runner->instances); i++) {
    if (runner->instancesById != nullptr)
      hmdel(runner->instancesById, runner->instances[i]->instanceId);
    Instance_free(runner->instances[i]);
  }
  arrfree(runner->instances);
  runner->instances = nullptr;

  // 4. Object-list buckets are cleared, then their backing stores released:
  // the install staging owns the replacement backing stores.
  Runner_clearAllObjectLists(runner);
  if (runner->instancesByObject != nullptr && runner->dataWin != nullptr) {
    for (uint32_t i = 0; i < runner->dataWin->objt.count; i++)
      arrfree(runner->instancesByObject[i]);
    free(runner->instancesByObject);
    runner->instancesByObject = nullptr;
  }
  if (runner->instancesByExactObject != nullptr && runner->dataWin != nullptr) {
    for (uint32_t i = 0; i < runner->dataWin->objt.count; i++)
      arrfree(runner->instancesByExactObject[i]);
    free(runner->instancesByExactObject);
    runner->instancesByExactObject = nullptr;
  }

  // 5. Saved persistent-room states.
  if (runner->savedRoomStates != nullptr && runner->dataWin != nullptr) {
    for (uint32_t room = 0; room < runner->dataWin->room.count; room++) {
      SavedRoomState *state = &runner->savedRoomStates[room];
      for (size_t i = 0; i < arrlenu(state->instances); i++) {
        if (runner->instancesById != nullptr)
          hmdel(runner->instancesById, state->instances[i]->instanceId);
        Instance_free(state->instances[i]);
      }
      arrfree(state->instances);
      state->instances = nullptr;
      hmfree(state->tileLayerMap);
      state->tileLayerMap = nullptr;
      free_runtime_layers_array(&state->runtimeLayers);
      state->initialized = false;
    }
    free(runner->savedRoomStates);
    runner->savedRoomStates = nullptr;
  }

  // 6. Particles and audio emitters.
  Particles_freeAll(runner);
  for (size_t i = 0; i < arrlenu(runner->audioEmitters); i++)
    arrfree(runner->audioEmitters[i].voices);
  arrfree(runner->audioEmitters);
  runner->audioEmitters = nullptr;

  // 7. ds pools BEFORE struct bulk-free. Each RValue_free can decrement a
  // struct refcount, but struct memory is still alive throughout this phase.
  for (size_t i = 0; i < arrlenu(runner->dsMapPool); i++) {
    DsMapEntry *map = runner->dsMapPool[i];
    for (ptrdiff_t j = 0; j < shlen(map); j++) {
      free(map[j].key);
      RValue_free(&map[j].value);
    }
    if (map != nullptr)
      shfree(map);
  }
  arrfree(runner->dsMapPool);
  runner->dsMapPool = nullptr;

  for (size_t i = 0; i < arrlenu(runner->dsListPool); i++) {
    for (size_t j = 0; j < arrlenu(runner->dsListPool[i].items); j++)
      RValue_free(&runner->dsListPool[i].items[j]);
    arrfree(runner->dsListPool[i].items);
  }
  arrfree(runner->dsListPool);
  runner->dsListPool = nullptr;

  for (size_t i = 0; i < arrlenu(runner->dsQueuePool); i++) {
    for (size_t j = 0; j < arrlenu(runner->dsQueuePool[i].items); j++)
      RValue_free(&runner->dsQueuePool[i].items[j]);
    arrfree(runner->dsQueuePool[i].items);
  }
  arrfree(runner->dsQueuePool);
  runner->dsQueuePool = nullptr;

  for (size_t i = 0; i < arrlenu(runner->dsStackPool); i++) {
    for (size_t j = 0; j < arrlenu(runner->dsStackPool[i].items); j++)
      RValue_free(&runner->dsStackPool[i].items[j]);
    arrfree(runner->dsStackPool[i].items);
  }
  arrfree(runner->dsStackPool);
  runner->dsStackPool = nullptr;

  for (size_t i = 0; i < arrlenu(runner->dsPriorityPool); i++) {
    for (size_t j = 0; j < arrlenu(runner->dsPriorityPool[i].items); j++)
      RValue_free(&runner->dsPriorityPool[i].items[j].item);
    arrfree(runner->dsPriorityPool[i].items);
  }
  arrfree(runner->dsPriorityPool);
  runner->dsPriorityPool = nullptr;

  for (size_t i = 0; i < arrlenu(runner->dsGridPool); i++) {
    DsGrid *grid = &runner->dsGridPool[i];
    size_t count = grid->width > 0 && grid->height > 0
                       ? (size_t)grid->width * (size_t)grid->height
                       : 0;
    for (size_t j = 0; j < count; j++)
      RValue_free(&grid->items[j]);
    free(grid->items);
  }
  arrfree(runner->dsGridPool);
  runner->dsGridPool = nullptr;

  // Gap fix: buffer payload memory is part of the semantic world and must
  // not be leaked across repeated restores.
  for (size_t i = 0; i < arrlenu(runner->gmlBufferPool); i++)
    free(runner->gmlBufferPool[i].data);
  arrfree(runner->gmlBufferPool);
  runner->gmlBufferPool = nullptr;

  // 8. call_later callbacks.
  for (size_t i = 0; i < arrlenu(runner->callLaterEntries); i++)
    RValue_free(&runner->callLaterEntries[i].callback);
  arrfree(runner->callLaterEntries);
  runner->callLaterEntries = nullptr;

  // 9. Struct contents first; memory stays valid while cross-struct decRefs
  // are drained.
  for (size_t i = 0; i < arrlenu(runner->structInstances); i++) {
    Instance *inst = runner->structInstances[i];
    if (runner->instancesById != nullptr)
      hmdel(runner->instancesById, inst->instanceId);
    inst->structRegistryIndex = -1;
    Instance_freeContents(inst);
  }

  // 10. Array-cycle element walk. Pure and cross-root cycles collapse to
  // exactly their pins.
  clear_census_array_elements(census.arrays, census.arrayCount);

  // 11. Struct refcount gate and bulk-free.
  for (size_t i = 0; i < arrlenu(runner->structInstances); i++) {
    Instance *inst = runner->structInstances[i];
    if (inst->refCount != 1) {
      out->structsLeaked++;
      out->leakedStructRefcountSum += inst->refCount;
    }
  }
  for (size_t i = 0; i < arrlenu(runner->structInstances); i++) {
    free(runner->structInstances[i]);
    out->structsFreed++;
  }
  arrfree(runner->structInstances);
  runner->structInstances = nullptr;
  hmfree(runner->instancesById);
  runner->instancesById = nullptr;

  // 12. Unpin and collect arrays/methods whose edges were fully drained.
  for (size_t i = 0; i < census.arrayCount; i++) {
    GMLArray *arr = census.arrays[i];
    if (arr->refCount == 1) {
      GMLArray_decRef(arr);
      out->arraysFreed++;
    } else {
      out->arraysLeaked++;
      out->leakedRefcountSum += arr->refCount;
    }
  }
  for (size_t i = 0; i < census.methodCount; i++) {
    GMLMethod *method = census.methods[i];
    if (method->refCount == 1) {
      GMLMethod_decRef(method);
      out->methodsFreed++;
    } else {
      out->methodsLeaked++;
      out->leakedRefcountSum += method->refCount;
    }
  }
  GraphObjectCensus_free(&census);

  // 13. Maps/layers.
  hmfree(runner->tileLayerMap);
  runner->tileLayerMap = nullptr;
  free_runtime_layers_array(&runner->runtimeLayers);
  // disabledObjects is an sh_new_strdup map in normal runner construction and
  // is constructed in the same mode by install; shfree owns key disposal.
  shfree(runner->disabledObjects);
  runner->disabledObjects = nullptr;

  // 14. mp grids.
  for (size_t i = 0; i < arrlenu(runner->mpGridPool); i++)
    free(runner->mpGridPool[i].cells);
  arrfree(runner->mpGridPool);
  runner->mpGridPool = nullptr;

  // 15. Async save/load state.
  for (size_t i = 0; i < arrlenu(runner->asyncBufferGroupOps); i++)
    free(runner->asyncBufferGroupOps[i].filename);
  arrfree(runner->asyncBufferGroupOps);
  runner->asyncBufferGroupOps = nullptr;
  arrfree(runner->asyncSaveLoadQueue);
  runner->asyncSaveLoadQueue = nullptr;
  free(runner->asyncBufferGroupName);
  runner->asyncBufferGroupName = nullptr;
  runner->asyncBufferGroupActive = false;

  // 16. INI state.
  if (runner->currentIni != nullptr) {
    Ini_free(runner->currentIni);
    runner->currentIni = nullptr;
  }
  free(runner->currentIniPath);
  runner->currentIniPath = nullptr;
  runner->currentIniDirty = false;
  if (runner->cachedIni != nullptr) {
    Ini_free(runner->cachedIni);
    runner->cachedIni = nullptr;
  }
  free(runner->cachedIniPath);
  runner->cachedIniPath = nullptr;

  // 17-18. Files and file-find enumeration.
  free_open_text_files(runner);
  for (size_t i = 0; i < arrlenu(runner->fileFindResults); i++)
    free(runner->fileFindResults[i]);
  arrfree(runner->fileFindResults);
  runner->fileFindResults = nullptr;
  runner->fileFindPosition = 0;

  // 19. Spatial index and small cached/transient arrays.
  if (runner->spatialGrid != nullptr) {
    SpatialGrid_free(runner->spatialGrid);
    runner->spatialGrid = nullptr;
  }
  runner->collisionQueryCounter = 0;
  arrsetlen(runner->eventDispatchInstances, 0);
  arrsetlen(runner->instanceSnapshots, 0);
  arrfree(runner->deferredInstanceDepthChanges);
  runner->deferredInstanceDepthChanges = nullptr;
  arrsetlen(runner->cachedDrawables, 0);
  runner->drawableListStructureDirty = true;
  runner->drawableListSortDirty = true;
  Runner_clearVirtualTimeState(runner);
  runner->currentRoom = nullptr;
  runner->currentRoomIndex = -1;
  runner->currentRoomOrderPosition = -1;
}
