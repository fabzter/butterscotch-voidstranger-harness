#include "snapshot/capture_semantic.h"
#include "snapshot/install.h"
#include "snapshot/spike_counted_alloc.h"
#include "snapshot/teardown.h"

#include "data_win.h"
#include "gml_array.h"
#include "gml_method.h"
#include "ini.h"
#include "instance.h"
#include "int_rvalue_hashmap.h"
#include "log.h"
#include "runner.h"
#include "spatial_grid.h"
#include "stb_ds.h"
#include "vm.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void platformLog(const logType type, const char *format, va_list va) {
  (void)type;
  vfprintf(stderr, format, va);
}

BuiltinFunc VM_findBuiltin(VMContext *ctx, const char *name) {
  ptrdiff_t idx = shgeti(ctx->builtinMap, (char *)name);
  if (idx < 0)
    return nullptr;
  return ctx->builtinMap[idx].value;
}

/* PHYSICS_SOURCES is linked whole because instance.c calls physics helpers.
 * The fixture never steps physics, so contact dispatch is an inert link-closure
 * stub. Particles are an unsupported nonempty feature in semantic capture; the
 * pool-free seam mirrors the production empty-pool behavior without dragging
 * vm_builtins into this direct-compiled target. */
void Runner_executeEventFromObject(Runner *runner, Instance *instance,
                                   Instance *other, int32_t startObjectIndex,
                                   int32_t eventType, int32_t eventSubtype) {
  (void)runner;
  (void)instance;
  (void)other;
  (void)startObjectIndex;
  (void)eventType;
  (void)eventSubtype;
}

void Particles_freeAll(Runner *runner) {
  int32_t count = (int32_t)arrlen(runner->particleSystemPool);
  for (int32_t i = 0; i < count; i++) {
    arrfree(runner->particleSystemPool[i].particles);
    arrfree(runner->particleSystemPool[i].emitters);
  }
  arrfree(runner->particleSystemPool);
  runner->particleSystemPool = nullptr;
  arrfree(runner->particleTypePool);
  runner->particleTypePool = nullptr;
}

#define CHECK(cond, ...)                                                       \
  do {                                                                         \
    if (!(cond)) {                                                             \
      fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                     \
      fprintf(stderr, __VA_ARGS__);                                            \
      fputc('\n', stderr);                                                     \
      return false;                                                            \
    }                                                                          \
  } while (0)

#define CHECK_MAIN(cond, ...)                                                  \
  do {                                                                         \
    if (!(cond)) {                                                             \
      fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                     \
      fprintf(stderr, __VA_ARGS__);                                            \
      fputc('\n', stderr);                                                     \
      return 1;                                                                \
    }                                                                          \
  } while (0)

#define VAR_PROBE 0
#define VAR_SHARED 1
#define VAR_STRUCT_A 2
#define VAR_STRUCT_B 3
#define VAR_METHOD 4
#define BASE_DYNAMIC_ID 5
#define DYN_ARRAY_KEY 5
#define DYN_GRAFT_KEY 6
#define DEEP_CHAIN_LEN 300

typedef struct {
  DataWin dataWin;
  Runner runner;
  VMContext vm;
  GameObject *objects;
  Room *rooms;
  CodeEntry *codeEntries;
  Variable *variables;
  bool initialized;
} InstallFixture;

static RValue strong_array_value(GMLArray *array) {
  RValue value = RValue_makeArrayWeak(array);
  value.ownsReference = true;
  return value;
}

static RValue strong_struct_value(Instance *inst) {
  RValue value = RValue_makeStructWeak(inst);
  value.ownsReference = true;
  return value;
}

static void put_selfvar_raw(Instance *inst, int32_t key, RValue value) {
  RValue *slot = IntRValueHashMap_getOrInsertUndefined(&inst->selfVars, key);
  RValue_free(slot);
  *slot = value;
}

static GMLArray *alloc_modern_array(int32_t length) {
  GMLArray *array = (GMLArray *)calloc(1, sizeof(GMLArray));
  array->type = GML_MODERN_ARRAY;
  array->modern.length = length;
  array->modern.capacity = length;
  if (length > 0) {
    array->modern.data = (RValue *)calloc((size_t)length, sizeof(RValue));
    for (int32_t i = 0; i < length; i++)
      array->modern.data[i] = RValue_makeReal(0);
  }
  return array;
}

static Instance *new_instance(uint32_t id, int32_t objectIndex,
                              int32_t roomIndex, double x, double y) {
  Instance *inst = Instance_create(id, objectIndex, x, y);
  if (inst != nullptr)
    inst->roomIndex = roomIndex;
  return inst;
}

static bool add_var_name(VMContext *vm, const char *name, int32_t id) {
  char *copy = strdup(name);
  if (copy == nullptr)
    return false;
  shput(vm->varNameMap, copy, id);
  return true;
}

static bool fixture_init(InstallFixture *f) {
  memset(f, 0, sizeof(*f));
  DataWin *dw = &f->dataWin;
  Runner *runner = &f->runner;
  VMContext *vm = &f->vm;

  f->objects = (GameObject *)calloc(3, sizeof(*f->objects));
  f->rooms = (Room *)calloc(2, sizeof(*f->rooms));
  f->codeEntries = (CodeEntry *)calloc(2, sizeof(*f->codeEntries));
  f->variables = (Variable *)calloc(5, sizeof(*f->variables));
  CHECK(f->objects != nullptr && f->rooms != nullptr &&
            f->codeEntries != nullptr && f->variables != nullptr,
        "fixture inventory allocation failed");

  f->objects[0].present = true;
  f->objects[0].name = "obj_parent";
  f->objects[0].spriteId = -1;
  f->objects[0].parentId = -1;
  f->objects[0].textureMaskId = -1;
  f->objects[1].present = true;
  f->objects[1].name = "obj_child";
  f->objects[1].spriteId = -1;
  f->objects[1].parentId = 0;
  f->objects[1].textureMaskId = -1;
  f->objects[2].present = true;
  f->objects[2].name = "obj_other";
  f->objects[2].spriteId = -1;
  f->objects[2].parentId = -1;
  f->objects[2].textureMaskId = -1;
  dw->objt.count = 3;
  dw->objt.objects = f->objects;

  for (int i = 0; i < 2; i++) {
    f->rooms[i].present = true;
    f->rooms[i].width = 640;
    f->rooms[i].height = 480;
    f->rooms[i].speed = 60;
    f->rooms[i].creationCodeId = -1;
    f->rooms[i].payloadLoaded = true;
  }
  f->rooms[0].name = "room_current";
  f->rooms[0].caption = "room_current";
  f->rooms[1].name = "room_saved";
  f->rooms[1].caption = "room_saved";
  f->rooms[1].persistent =
      false; // initialized saved state is still semantic state
  dw->room.count = 2;
  dw->room.rooms = f->rooms;

  f->codeEntries[0].present = true;
  f->codeEntries[0].name = "gml_Script_zero";
  f->codeEntries[1].present = true;
  f->codeEntries[1].name = "gml_Script_one";
  dw->code.count = 2;
  dw->code.entries = f->codeEntries;

  const char *names[5] = {"probe", "shared", "structA", "structB", "method"};
  for (int i = 0; i < 5; i++) {
    f->variables[i].name = names[i];
    f->variables[i].instanceType = INSTANCE_SELF;
    f->variables[i].varID = i;
    f->variables[i].builtinVarId = -1;
  }
  dw->vari.variableCount = 5;
  dw->vari.variables = f->variables;

  dw->gen8.wadVersion = 17;
  dw->detectedFormat.major = 2024;
  dw->detectedFormat.minor = 11;
  dw->hasSha256 = true;
  for (size_t i = 0; i < sizeof(dw->sha256); i++)
    dw->sha256[i] = (uint8_t)(0x40 + i);

  runner->dataWin = dw;
  runner->vmContext = vm;
  vm->runner = runner;
  vm->dataWin = dw;
  vm->nextDynamicVarID = BASE_DYNAMIC_ID + 2;
  vm->staticInitialized = (bool *)calloc(2, sizeof(bool));
  vm->staticStructs = (Instance **)calloc(2, sizeof(Instance *));
  CHECK(vm->staticInitialized != nullptr && vm->staticStructs != nullptr,
        "static table allocation failed");
  vm->staticInitialized[0] = true;
  vm->staticInitialized[1] = true;
  for (int i = 0; i < 5; i++)
    CHECK(add_var_name(vm, names[i], i), "donor varNameMap insertion failed");
  CHECK(add_var_name(vm, "dynArray", DYN_ARRAY_KEY),
        "dynamic varNameMap insertion failed");
  CHECK(add_var_name(vm, "dynGraft", DYN_GRAFT_KEY),
        "dynamic varNameMap insertion failed");

  runner->keyboard =
      (RunnerKeyboardState *)calloc(1, sizeof(RunnerKeyboardState));
  runner->mouse = (RunnerMouseState *)calloc(1, sizeof(RunnerMouseState));
  runner->gamepads =
      (RunnerGamepadState *)calloc(1, sizeof(RunnerGamepadState));
  CHECK(runner->keyboard != nullptr && runner->mouse != nullptr &&
            runner->gamepads != nullptr,
        "input state allocation failed");
  runner->gamepads->connectedCount = 0;
  for (size_t i = 0; i < MAX_GAMEPADS; i++)
    runner->gamepads->slots[i].jid = -1;
  runner->mouse->screenX = 100.0;
  runner->mouse->screenY = 80.0;
  runner->mouse->normalizedX = 100.0;
  runner->mouse->normalizedY = 80.0;
  runner->mouse->roomX = -999.0;
  runner->mouse->roomY = -999.0;

  runner->currentRoom = &f->rooms[0];
  runner->currentRoomIndex = 0;
  runner->currentRoomOrderPosition = 0;
  runner->pendingRoom = -1;
  runner->nextInstanceId = 100100;
  runner->frameCount = 7;
  runner->mathEpsilon = 0.00001;
  runner->applicationWidth = 640;
  runner->applicationHeight = 480;
  runner->oldApplicationWidth = 640;
  runner->oldApplicationHeight = 480;
  runner->guiWidth = 640;
  runner->guiHeight = 480;
  runner->fps = 60.0;
  runner->fpsReal = 60.0;
  runner->deltaTime = 16666.0;
  runner->gameSpeedOverride = 1.0;
  runner->currentVertexFormatId = 1;
  runner->xboxAccountPickerPendingId = -1;
  runner->osType = OS_MACOSX;
  runner->drawEnabled = true;
  runner->appSurfaceEnabled = true;
  runner->appSurfaceAutoDraw = true;
  runner->usingAppSurface = true;
  runner->gameStartFired = true;
  runner->random.index = 0;
  for (size_t i = 0; i < 16; i++)
    runner->random.state[i] = (uint32_t)(0x1000 + i);
  runner->initialRandomSeed = 1234;
  runner->nextLayerId = 200;
  runner->nextLayerDrawOrder = 20;
  for (int i = 0; i < MAX_SURFACES; i++)
    runner->surfaceStack[i] = -1;
  runner->savedRoomStates = (SavedRoomState *)calloc(2, sizeof(SavedRoomState));
  CHECK(runner->savedRoomStates != nullptr,
        "saved room state allocation failed");
  runner->spatialGrid = SpatialGrid_create(640, 480);
  CHECK(runner->spatialGrid != nullptr, "spatial grid allocation failed");

  Instance *liveParent = new_instance(100000, 0, 0, 32, 48);
  Instance *liveChild1 = new_instance(100001, 1, 0, 40, 50);
  Instance *liveChild2 = new_instance(100002, 1, 0, 60, 70);
  Instance *liveOther = new_instance(100003, 2, 0, 80, 90);
  Instance *saved = new_instance(100004, 2, 1, 130, 140);
  Instance *global = new_instance(9000, STRUCT_OBJECT_INDEX, -1, 0, 0);
  Instance *static0 = new_instance(9001, STRUCT_OBJECT_INDEX, -1, 0, 0);
  Instance *static1 = new_instance(9002, STRUCT_OBJECT_INDEX, -1, 0, 0);
  Instance *structA = new_instance(9003, STRUCT_OBJECT_INDEX, -1, 0, 0);
  Instance *structB = new_instance(9004, STRUCT_OBJECT_INDEX, -1, 0, 0);
  CHECK(liveParent != nullptr && liveChild1 != nullptr &&
            liveChild2 != nullptr && liveOther != nullptr && saved != nullptr &&
            global != nullptr && static0 != nullptr && static1 != nullptr &&
            structA != nullptr && structB != nullptr,
        "fixture instance allocation failed");
  global->active = false;
  global->visible = false;
  static0->active = false;
  static0->visible = false;
  static1->active = false;
  static1->visible = false;
  structA->active = false;
  structA->visible = false;
  structB->active = false;
  structB->visible = false;
  static0->constructorCodeIndex = 0;
  static1->constructorCodeIndex = 1;
  static1->staticParent = static0;
  structA->constructorCodeIndex = -1;
  structB->constructorCodeIndex = -1;

  GMLArray *pureCycle = alloc_modern_array(1);
  GMLArray *sharedCycle = alloc_modern_array(1);
  GMLArray *listArray = alloc_modern_array(2);
  GMLArray *queueArray = alloc_modern_array(1);
  GMLArray *stackArray = alloc_modern_array(1);
  GMLArray *priorityArray = alloc_modern_array(1);
  GMLArray *gridArray = alloc_modern_array(1);
  GMLArray *mapArray = alloc_modern_array(1);
  CHECK(pureCycle != nullptr && sharedCycle != nullptr &&
            listArray != nullptr && queueArray != nullptr &&
            stackArray != nullptr && priorityArray != nullptr &&
            gridArray != nullptr && mapArray != nullptr,
        "fixture array allocation failed");
  pureCycle->modern.data[0] = strong_array_value(pureCycle);
  sharedCycle->modern.data[0] = strong_array_value(sharedCycle);
  listArray->modern.data[0] = RValue_makeReal(11.0);
  listArray->modern.data[1] = RValue_makeOwnedString(strdup("list text"));
  queueArray->modern.data[0] = RValue_makeInt32(12);
  stackArray->modern.data[0] = RValue_makeBool(true);
  priorityArray->modern.data[0] = RValue_makeReal(13.0);
  gridArray->modern.data[0] = RValue_makeOwnedString(strdup("grid text"));
  mapArray->modern.data[0] = RValue_makeReal(14.0);

  put_selfvar_raw(liveParent, VAR_PROBE, strong_array_value(pureCycle));
  put_selfvar_raw(liveParent, VAR_SHARED, strong_array_value(sharedCycle));
  put_selfvar_raw(global, VAR_SHARED, strong_array_value(sharedCycle));

  GMLMethod *scriptMethod =
      GMLMethod_create(0, (int32_t)liveParent->instanceId);
  GMLMethod *unresolvedMethod =
      GMLMethod_createUnresolved("missing_script", -1);
  CHECK(scriptMethod != nullptr && unresolvedMethod != nullptr,
        "fixture method allocation failed");
  put_selfvar_raw(liveChild1, VAR_METHOD, RValue_makeMethod(scriptMethod));

  put_selfvar_raw(static0, 100, strong_struct_value(static1));
  put_selfvar_raw(static0, 101, RValue_makeOwnedString(strdup("static zero")));
  put_selfvar_raw(static1, 102, RValue_makeReal(2.5));
  put_selfvar_raw(structA, VAR_STRUCT_B, strong_struct_value(structB));
  put_selfvar_raw(structB, VAR_STRUCT_A, strong_struct_value(structA));

  /* Exact encoder-closure refcounts. Registry membership contributes one;
   * strong serialized object slots contribute one each. Global scope is a
   * zero-refcount explicit role. */
  pureCycle->refCount = 2;
  sharedCycle->refCount = 3;
  listArray->refCount = 1;
  queueArray->refCount = 1;
  stackArray->refCount = 1;
  priorityArray->refCount = 1;
  gridArray->refCount = 1;
  mapArray->refCount = 1;
  global->refCount = 0;
  static0->refCount = 1;
  static1->refCount = 2;
  structA->refCount = 2;
  structB->refCount = 2;

  arrput(runner->instances, liveParent);
  arrput(runner->instances, liveChild1);
  arrput(runner->instances, liveChild2);
  arrput(runner->instances, liveOther);
  vm->globalScopeInstance = global;
  vm->staticStructs[0] = static0;
  vm->staticStructs[1] = static1;
  arrput(runner->structInstances, static0);
  static0->structRegistryIndex = 0;
  arrput(runner->structInstances, static1);
  static1->structRegistryIndex = 1;
  arrput(runner->structInstances, structA);
  structA->structRegistryIndex = 2;
  arrput(runner->structInstances, structB);
  structB->structRegistryIndex = 3;

  runner->savedRoomStates[1].initialized = true;
  arrput(runner->savedRoomStates[1].instances, saved);

  DsList list = {0};
  arrput(list.items, strong_array_value(listArray));
  arrput(runner->dsListPool, list);
  DsQueue queue = {0};
  arrput(queue.items, strong_array_value(queueArray));
  arrput(runner->dsQueuePool, queue);
  DsStack stack = {0};
  arrput(stack.items, strong_array_value(stackArray));
  arrput(runner->dsStackPool, stack);
  DsPriority priority = {0};
  DsPriorityItem priorityItem = {.depth = 1.0,
                                 .item = strong_array_value(priorityArray)};
  arrput(priority.items, priorityItem);
  arrput(runner->dsPriorityPool, priority);
  DsGrid grid = {0};
  grid.width = 1;
  grid.height = 1;
  grid.items = (RValue *)calloc(1, sizeof(RValue));
  CHECK(grid.items != nullptr, "grid cells allocation failed");
  grid.items[0] = strong_array_value(gridArray);
  arrput(runner->dsGridPool, grid);
  DsMapEntry *map = nullptr;
  shput(map, strdup("mapArray"), strong_array_value(mapArray));
  shput(map, strdup("mapMethod"), RValue_makeMethod(unresolvedMethod));
  arrput(runner->dsMapPool, map);

  GmlBuffer validBuffer = {0};
  validBuffer.size = 4;
  validBuffer.position = 2;
  validBuffer.usedSize = 4;
  validBuffer.alignment = 1;
  validBuffer.type = GML_BUFFER_FIXED;
  validBuffer.isValid = true;
  validBuffer.data = (uint8_t *)malloc(4);
  CHECK(validBuffer.data != nullptr, "buffer allocation failed");
  memcpy(validBuffer.data, "VS2!", 4);
  arrput(runner->gmlBufferPool, validBuffer);
  GmlBuffer invalidBuffer = {0};
  invalidBuffer.isValid = false;
  invalidBuffer.alignment = 1;
  invalidBuffer.type = GML_BUFFER_FIXED;
  arrput(runner->gmlBufferPool, invalidBuffer);

  MpGrid mp = {0};
  mp.inUse = true;
  mp.left = 0;
  mp.top = 0;
  mp.hcells = 2;
  mp.vcells = 2;
  mp.cellWidth = 16;
  mp.cellHeight = 16;
  mp.cells = (uint8_t *)calloc(4, 1);
  CHECK(mp.cells != nullptr, "mp grid allocation failed");
  mp.cells[3] = 1;
  arrput(runner->mpGridPool, mp);

  runner->currentIni = Ini_parse("[current]\n");
  runner->cachedIni = Ini_parse("[cached]\n");
  CHECK(runner->currentIni != nullptr && runner->cachedIni != nullptr,
        "INI fixture parse failed");
  Ini_setString(runner->currentIni, "current", "key", "live");
  Ini_setString(runner->cachedIni, "cached", "key", "cached");
  runner->currentIniPath = strdup("current.ini");
  runner->cachedIniPath = strdup("cached.ini");
  runner->currentIniDirty = true;
  CHECK(runner->currentIniPath != nullptr && runner->cachedIniPath != nullptr,
        "INI path allocation failed");

  TileLayerState tileState = {0};
  tileState.visible = true;
  tileState.offsetX = 3.5f;
  tileState.offsetY = -2.5f;
  int32_t tileLayerDepth = -100;
  hmput(runner->tileLayerMap, tileLayerDepth, tileState);

  RuntimeLayer layer = {0};
  layer.id = 100;
  layer.depth = -100;
  layer.drawOrder = 4;
  layer.visible = true;
  layer.dynamic = true;
  layer.dynamicName = strdup("fixture_dynamic_layer");
  layer.beginScript = -1;
  layer.endScript = -1;
  layer.shaderIndex = -1;
  CHECK(layer.dynamicName != nullptr, "runtime layer name allocation failed");
  RuntimeLayerElement instanceElement = {0};
  instanceElement.id = 101;
  instanceElement.type = RuntimeLayerElementType_Instance;
  instanceElement.visible = true;
  instanceElement.alpha = 1.0f;
  instanceElement.instanceId = (int32_t)liveParent->instanceId;
  arrput(layer.elements, instanceElement);
  RuntimeLayerElement tilemapElement = {0};
  tilemapElement.id = 102;
  tilemapElement.type = RuntimeLayerElementType_Tilemap;
  tilemapElement.visible = true;
  tilemapElement.alpha = 1.0f;
  tilemapElement.tilemapData =
      (RoomLayerTilesData *)calloc(1, sizeof(RoomLayerTilesData));
  CHECK(tilemapElement.tilemapData != nullptr, "tilemap allocation failed");
  tilemapElement.tilemapData->backgroundIndex = -1;
  tilemapElement.tilemapData->tilesX = 2;
  tilemapElement.tilemapData->tilesY = 2;
  tilemapElement.tilemapData->tileData =
      (uint32_t *)calloc(4, sizeof(uint32_t));
  CHECK(tilemapElement.tilemapData->tileData != nullptr,
        "tilemap cells allocation failed");
  tilemapElement.tilemapData->tileData[0] = 7;
  tilemapElement.tilemapData->tileData[3] = 9;
  tilemapElement.tilemapDataOwned = true;
  arrput(layer.elements, tilemapElement);
  arrput(runner->runtimeLayers, layer);

  f->initialized = true;
  return true;
}

static void fixture_free_session(InstallFixture *f) {
  /* Semantic-world memory is expected to have been released by ordered
   * teardown. This releases only session-long fixture plumbing and donor
   * inventory backing arrays. */
  if (f->runner.spatialGrid != nullptr)
    SpatialGrid_free(f->runner.spatialGrid);
  free(f->runner.keyboard);
  free(f->runner.mouse);
  free(f->runner.gamepads);
  if (f->vm.varNameMap != nullptr) {
    for (size_t i = 0; i < (size_t)shlen(f->vm.varNameMap); i++)
      free(f->vm.varNameMap[i].key);
    shfree(f->vm.varNameMap);
  }
  free(f->objects);
  free(f->rooms);
  free(f->codeEntries);
  free(f->variables);
}

typedef struct {
  int calls;
  int commitCallsInZeroPhase;
} InstallProbe;

static bool probe_install_surfaces(Runner *runner,
                                   const SemanticSnapshot *snapshot,
                                   void *context,
                                   CaptureInstancesError *error) {
  (void)runner;
  (void)snapshot;
  (void)error;
  InstallProbe *probe = (InstallProbe *)context;
  probe->calls++;
  if (spike_counted_phase_allocation_calls() != 0 ||
      spike_counted_phase_realloc_calls() != 0)
    probe->commitCallsInZeroPhase++;
  return true;
}

static bool assert_installed_world(InstallFixture *f) {
  Runner *runner = &f->runner;
  VMContext *vm = runner->vmContext;
  CHECK(vm != nullptr, "installed VM missing");
  CHECK(arrlen(runner->instances) == 4,
        "installed live instance count %td != 4", arrlen(runner->instances));
  CHECK(runner->instances[0] != nullptr &&
            runner->instances[0]->instanceId == 100000 &&
            runner->instances[0]->objectIndex == 0,
        "installed parent identity mismatch");
  CHECK(runner->instances[1] != nullptr &&
            runner->instances[1]->instanceId == 100001 &&
            runner->instances[1]->objectIndex == 1,
        "installed first child identity mismatch");
  CHECK(runner->instances[2] != nullptr &&
            runner->instances[2]->instanceId == 100002,
        "installed second child identity mismatch");
  CHECK(runner->instances[3] != nullptr &&
            runner->instances[3]->instanceId == 100003,
        "installed other identity mismatch");
  CHECK(vm->globalScopeInstance != nullptr &&
            vm->globalScopeInstance->objectIndex == STRUCT_OBJECT_INDEX,
        "installed global scope missing/mistyped");
  CHECK(vm->globalScopeInstance->refCount == 0,
        "installed global refcount %d != 0", vm->globalScopeInstance->refCount);
  CHECK(arrlen(runner->structInstances) == 4,
        "installed struct registry count %td != 4",
        arrlen(runner->structInstances));
  for (size_t i = 0; i < 4; i++) {
    CHECK(runner->structInstances[i]->structRegistryIndex == (int32_t)i,
          "struct registry index %zu is %d", i,
          runner->structInstances[i]->structRegistryIndex);
  }
  CHECK(vm->staticStructs != nullptr && vm->staticInitialized != nullptr,
        "static tables missing");
  CHECK(vm->staticStructs[0] == runner->structInstances[0] &&
            vm->staticStructs[1] == runner->structInstances[1],
        "static table identity mismatch");
  CHECK(vm->staticInitialized[0] && vm->staticInitialized[1],
        "staticInitialized flags not preserved");
  CHECK(runner->structInstances[1]->staticParent == runner->structInstances[0],
        "static inheritance chain mismatch");

  CHECK(runner->instancesByObject != nullptr &&
            runner->instancesByExactObject != nullptr,
        "object caches missing");
  CHECK(arrlen(runner->instancesByObject[0]) == 3,
        "inclusive parent object count %td != 3",
        arrlen(runner->instancesByObject[0]));
  CHECK(runner->instancesByObject[0][0] == runner->instances[0] &&
            runner->instancesByObject[0][1] == runner->instances[1] &&
            runner->instancesByObject[0][2] == runner->instances[2],
        "inclusive parent object ordering mismatch");
  CHECK(arrlen(runner->instancesByObject[1]) == 2 &&
            runner->instancesByObject[1][0] == runner->instances[1] &&
            runner->instancesByObject[1][1] == runner->instances[2],
        "inclusive child object ordering mismatch");
  CHECK(arrlen(runner->instancesByExactObject[0]) == 1 &&
            runner->instancesByExactObject[0][0] == runner->instances[0],
        "exact parent object cache mismatch");
  CHECK(arrlen(runner->instancesByExactObject[1]) == 2 &&
            runner->instancesByExactObject[1][0] == runner->instances[1] &&
            runner->instancesByExactObject[1][1] == runner->instances[2],
        "exact child object cache mismatch");
  CHECK(arrlen(runner->instancesByExactObject[2]) == 1 &&
            runner->instancesByExactObject[2][0] == runner->instances[3],
        "exact other object cache mismatch");

  for (int id = 100000; id <= 100004; id++) {
    CHECK(hmget(runner->instancesById, id) != nullptr,
          "instancesById missing live/saved id %d", id);
  }
  for (int id = 9001; id <= 9004; id++)
    CHECK(hmget(runner->instancesById, id) != nullptr,
          "instancesById missing struct id %d", id);

  CHECK(runner->currentRoomIndex == 0 && runner->currentRoom != nullptr &&
            strcmp(runner->currentRoom->name, "room_current") == 0,
        "installed room binding invalid");
  CHECK(runner->savedRoomStates != nullptr &&
            runner->savedRoomStates[1].initialized,
        "saved room initialized state missing");
  CHECK(arrlen(runner->savedRoomStates[1].instances) == 1 &&
            runner->savedRoomStates[1].instances[0]->instanceId == 100004,
        "saved room instance identity mismatch");

  CHECK(shlen(vm->varNameMap) == 7, "varNameMap count %td != 7",
        shlen(vm->varNameMap));
  CHECK(shget(vm->varNameMap, "probe") == VAR_PROBE,
        "donor var probe not preserved");
  CHECK(shget(vm->varNameMap, "dynArray") == DYN_ARRAY_KEY,
        "dynamic var dynArray not restored");
  CHECK(vm->nextDynamicVarID == BASE_DYNAMIC_ID + 2,
        "nextDynamicVarID %d mismatch", vm->nextDynamicVarID);

  CHECK(arrlen(runner->dsListPool) == 1 &&
            arrlen(runner->dsListPool[0].items) == 1,
        "dsList shape mismatch");
  CHECK(arrlen(runner->dsQueuePool) == 1 &&
            arrlen(runner->dsQueuePool[0].items) == 1,
        "dsQueue shape mismatch");
  CHECK(arrlen(runner->dsStackPool) == 1 &&
            arrlen(runner->dsStackPool[0].items) == 1,
        "dsStack shape mismatch");
  CHECK(arrlen(runner->dsPriorityPool) == 1 &&
            arrlen(runner->dsPriorityPool[0].items) == 1,
        "dsPriority shape mismatch");
  CHECK(arrlen(runner->dsGridPool) == 1 && runner->dsGridPool[0].width == 1 &&
            runner->dsGridPool[0].height == 1,
        "dsGrid shape mismatch");
  CHECK(arrlen(runner->dsMapPool) == 1 && shlen(runner->dsMapPool[0]) == 2,
        "dsMap shape mismatch");
  CHECK(arrlen(runner->gmlBufferPool) == 2 &&
            runner->gmlBufferPool[0].isValid &&
            !runner->gmlBufferPool[1].isValid,
        "buffer valid/invalid slots mismatch");
  CHECK(arrlen(runner->mpGridPool) == 1 && runner->mpGridPool[0].inUse &&
            runner->mpGridPool[0].cells[3] == 1,
        "mp grid payload mismatch");

  CHECK(runner->currentIni != nullptr && runner->cachedIni != nullptr,
        "INI states missing");
  CHECK(strcmp(Ini_getString(runner->currentIni, "current", "key"), "live") ==
            0,
        "current INI payload mismatch");
  CHECK(strcmp(Ini_getString(runner->cachedIni, "cached", "key"), "cached") ==
            0,
        "cached INI payload mismatch");
  CHECK(runner->currentIniDirty &&
            strcmp(runner->cachedIniPath, "cached.ini") == 0,
        "INI dirty/path state mismatch");

  CHECK(hmlen(runner->tileLayerMap) == 1, "tile layer map count %td != 1",
        hmlen(runner->tileLayerMap));
  int32_t tileLookupDepth = -100;
  ptrdiff_t tileIndex = hmgeti(runner->tileLayerMap, tileLookupDepth);
  CHECK(tileIndex >= 0 && fabsf(runner->tileLayerMap[tileIndex].value.offsetX -
                                3.5f) < 0.001f,
        "tile layer map payload mismatch");
  CHECK(arrlen(runner->runtimeLayers) == 1, "runtime layer count %td != 1",
        arrlen(runner->runtimeLayers));
  RuntimeLayer *layer = &runner->runtimeLayers[0];
  CHECK(layer->id == 100 && layer->dynamic &&
            strcmp(layer->dynamicName, "fixture_dynamic_layer") == 0,
        "runtime layer scalar/name mismatch");
  CHECK(arrlen(layer->elements) == 2, "runtime element count %td != 2",
        arrlen(layer->elements));
  CHECK(layer->elements[0].type == RuntimeLayerElementType_Instance &&
            layer->elements[0].instanceId == 100000,
        "runtime instance element mismatch");
  CHECK(layer->elements[1].type == RuntimeLayerElementType_Tilemap &&
            layer->elements[1].tilemapData != nullptr &&
            layer->elements[1].tilemapDataOwned &&
            layer->elements[1].tilemapData->tileData != nullptr &&
            layer->elements[1].tilemapData->tileData[0] == 7 &&
            layer->elements[1].tilemapData->tileData[3] == 9,
        "owned tilemap payload mismatch");

  RValue methodValue = Instance_getSelfVar(runner->instances[1], VAR_METHOD);
  CHECK(methodValue.type == RVALUE_METHOD && methodValue.method != nullptr &&
            methodValue.method->codeIndex == 0,
        "script method missing after install");
  RValue unresolved = shget(runner->dsMapPool[0], "mapMethod");
  CHECK(unresolved.type == RVALUE_METHOD && unresolved.method != nullptr &&
            unresolved.method->unresolvedName != nullptr &&
            strcmp(unresolved.method->unresolvedName, "missing_script") == 0,
        "unresolved method arena/name invalid after install");

  CHECK(arrlen(runner->cachedDrawables) == 0,
        "cached drawables not empty after install");
  CHECK(runner->drawableListStructureDirty && runner->drawableListSortDirty,
        "drawable dirty flags not set");
  CHECK(arrlen(runner->eventDispatchInstances) == 0,
        "event dispatch cache not empty");
  CHECK(runner->collisionQueryCounter == 0, "collision query counter %u != 0",
        runner->collisionQueryCounter);
  for (size_t i = 0; i < 4; i++) {
    CHECK(runner->instances[i]->collisionCells == nullptr ||
              arrlen(runner->instances[i]->collisionCells) == 0,
          "instance %zu collisionCells unexpectedly populated", i);
    CHECK(runner->instances[i]->lastCollisionQueryId == 0,
          "instance %zu lastCollisionQueryId not reset", i);
  }
  CHECK(runner->keyboard != nullptr && runner->mouse != nullptr &&
            runner->gamepads != nullptr,
        "input states missing after install");
  CHECK(runner->mouse->roomX == 100.0 && runner->mouse->roomY == 80.0,
        "mouse room coordinates not recomputed: %f,%f", runner->mouse->roomX,
        runner->mouse->roomY);
  return true;
}

static bool semantic_lifecycle_once(InstallFixture *f,
                                    const SemanticSnapshot *snapshot,
                                    InstallProbe *probe) {
  InstallPlan plan = {0};
  plan.installSurfaces = probe_install_surfaces;
  plan.installSurfacesContext = probe;
  CaptureInstancesError error = {0};
  struct PreparedSemanticSnapshot *prepared =
      Runner_prepareSemanticInstall(&f->runner, snapshot, &plan, &error);
  CHECK(prepared != nullptr, "prepare failed: %s",
        error.message[0] != '\0' ? error.message
                                 : capture_semantic_last_error());
  // Ordered handshake: prepare every fallible object/cache first, tear down
  // the previous live semantic world second, then commit must be a pure
  // ownership transfer with zero allocation attempts.
  Runner_teardownSemanticWorld(&f->runner, nullptr);
  spike_counted_phase_reset();
  InstallResult result =
      Runner_commitSemanticInstall(&f->runner, prepared, &plan);
  CHECK(result.code == INSTALL_RESULT_OK, "commit failed (%d): %s", result.code,
        result.message);
  CHECK(spike_counted_phase_allocation_calls() == 0,
        "commit allocation calls %llu != 0",
        (unsigned long long)spike_counted_phase_allocation_calls());
  CHECK(spike_counted_phase_realloc_calls() == 0,
        "commit realloc calls %llu != 0",
        (unsigned long long)spike_counted_phase_realloc_calls());
  return assert_installed_world(f);
}

static bool graft_deep_chain(Runner *runner) {
  if (arrlen(runner->instances) == 0 || runner->instances[0] == nullptr)
    return false;
  GMLArray *nodes[DEEP_CHAIN_LEN] = {nullptr};
  for (int i = 0; i < DEEP_CHAIN_LEN; i++) {
    nodes[i] = alloc_modern_array(1);
    if (nodes[i] == nullptr)
      return false;
    nodes[i]->refCount = 1;
  }
  for (int i = 0; i + 1 < DEEP_CHAIN_LEN; i++) {
    RValue_free(&nodes[i]->modern.data[0]);
    nodes[i]->modern.data[0] = strong_array_value(nodes[i + 1]);
  }
  put_selfvar_raw(runner->instances[0], DYN_GRAFT_KEY,
                  strong_array_value(nodes[0]));
  return true;
}

int main(void) {
  InstallFixture fixture;
  if (!fixture_init(&fixture))
    return 1;

  CaptureInstancesError captureError = {0};
  CaptureRequest request = {0};
  request.captureLane = "test";
  request.artifactProvenance = "test_install_teardown";
  request.engineCommit = "local";
  request.error = &captureError;
  SemanticSnapshot *snapshot =
      Runner_captureSemantic(&fixture.runner, &request);
  CHECK_MAIN(snapshot != nullptr, "semantic capture failed: %s",
             captureError.message[0] != '\0' ? captureError.message
                                             : capture_semantic_last_error());

  InstallProbe probe = {0};
  const int iterations = 200;
  int64_t baselineBytes = -1;
  int64_t baselineBlocks = -1;
  for (int i = 0; i < iterations; i++) {
    if (!semantic_lifecycle_once(&fixture, snapshot, &probe)) {
      fprintf(stderr, "lifecycle iteration %d failed\n", i);
      SemanticSnapshot_free(snapshot);
      return 1;
    }
    if (!graft_deep_chain(&fixture.runner)) {
      fprintf(stderr, "deep-chain graft failed at iteration %d\n", i);
      SemanticSnapshot_free(snapshot);
      return 1;
    }
    if (i >= 2) {
      int64_t bytes = spike_counted_live_bytes();
      int64_t blocks = spike_counted_live_blocks();
      if (baselineBytes < 0) {
        baselineBytes = bytes;
        baselineBlocks = blocks;
      }
      CHECK_MAIN(bytes == baselineBytes && blocks == baselineBlocks,
                 "post-graft byte/block drift at iteration %d: bytes %lld vs "
                 "%lld, blocks %lld vs %lld",
                 i, (long long)bytes, (long long)baselineBytes,
                 (long long)blocks, (long long)baselineBlocks);
    }
  }
  CHECK_MAIN(probe.calls == iterations, "installSurfaces calls %d != %d",
             probe.calls, iterations);
  CHECK_MAIN(fixture.runner.frameCount == 7, "installed frameCount %lld != 7",
             (long long)fixture.runner.frameCount);
  CHECK_MAIN(fixture.runner.pendingRoom == -1, "installed pendingRoom %d != -1",
             fixture.runner.pendingRoom);

  SemanticTeardownResult teardown = {0};
  Runner_teardownSemanticWorld(&fixture.runner, &teardown);
  CHECK_MAIN(teardown.arraysLeaked == 0, "teardown arraysLeaked %zu != 0",
             teardown.arraysLeaked);
  CHECK_MAIN(teardown.methodsLeaked == 0, "teardown methodsLeaked %zu != 0",
             teardown.methodsLeaked);
  CHECK_MAIN(teardown.structsLeaked == 0, "teardown structsLeaked %zu != 0",
             teardown.structsLeaked);
  CHECK_MAIN(teardown.leakedRefcountSum == 0,
             "teardown leakedRefcountSum %lld != 0",
             (long long)teardown.leakedRefcountSum);
  CHECK_MAIN(teardown.leakedStructRefcountSum == 0,
             "teardown leakedStructRefcountSum %lld != 0",
             (long long)teardown.leakedStructRefcountSum);

  int64_t finalBytes = spike_counted_live_bytes();
  fixture_free_session(&fixture);
  SemanticSnapshot_free(snapshot);
  printf("PASS test_install_teardown (%d rich install/teardown cycles, stable "
         "post-graft counted bytes %lld, final pre-session bytes %lld)\n",
         iterations, (long long)baselineBytes, (long long)finalBytes);
  return 0;
}
