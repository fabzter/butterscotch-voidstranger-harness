#include "runner.h"

#include "stb_ds.h"

#include <string.h>

// ===[ Per-Object Instance Lists ]===
// Each instance lives in the list of its own object and every ancestor object
// (descendant-inclusive). This mirrors the native runner and lets collision
// dispatch iterate only the candidate instances for a target object, instead of
// scanning the whole room per collision event. The difference is that the
// native runner uses a linked list, while we move things manually with memmove.
//
// These helpers are in a separate translation unit so focused host-test engine
// models can exercise the real cache-maintenance logic without linking all of
// runner.c.

void Runner_addInstanceToObjectLists(Runner *runner, Instance *inst) {
  DataWin *dataWin = runner->dataWin;
  int32_t currentObj = inst->objectIndex;
  int32_t depth = 0;
  while (currentObj >= 0 && dataWin->objt.count > (uint32_t)currentObj &&
         32 > depth) {
    arrput(runner->instancesByObject[currentObj], inst);
    currentObj = dataWin->objt.objects[currentObj].parentId;
    depth++;
  }
  if (inst->objectIndex >= 0 &&
      dataWin->objt.count > (uint32_t)inst->objectIndex) {
    arrput(runner->instancesByExactObject[inst->objectIndex], inst);
  }
  SpatialGrid_markInstanceAsDirty(runner->spatialGrid, inst);
}

// Stable remove of inst from list, preserving creation order. Returns true if
// removed.
static bool removeInstanceFromList(Instance ***listPtr, Instance *inst) {
  Instance **list = *listPtr;
  int32_t n = (int32_t)arrlen(list);
  repeat(n, i) {
    if (list[i] == inst) {
      if (n - 1 > i)
        memmove(&list[i], &list[i + 1],
                (size_t)(n - 1 - i) * sizeof(Instance *));
      arrsetlen(*listPtr, n - 1);
      return true;
    }
  }
  return false;
}

void Runner_removeInstanceFromObjectLists(Runner *runner, Instance *inst) {
  DataWin *dataWin = runner->dataWin;
  int32_t currentObj = inst->objectIndex;
  int32_t depth = 0;
  while (currentObj >= 0 && dataWin->objt.count > (uint32_t)currentObj &&
         32 > depth) {
    removeInstanceFromList(&runner->instancesByObject[currentObj], inst);
    currentObj = dataWin->objt.objects[currentObj].parentId;
    depth++;
  }
  if (inst->objectIndex >= 0 &&
      dataWin->objt.count > (uint32_t)inst->objectIndex) {
    removeInstanceFromList(&runner->instancesByExactObject[inst->objectIndex],
                           inst);
  }
}

void Runner_clearAllObjectLists(Runner *runner) {
  if (runner->instancesByObject == nullptr)
    return;
  uint32_t count = runner->dataWin->objt.count;
  repeat(count, i) {
    arrsetlen(runner->instancesByObject[i], 0);
    if (runner->instancesByExactObject != nullptr) {
      arrsetlen(runner->instancesByExactObject[i], 0);
    }
  }
}
