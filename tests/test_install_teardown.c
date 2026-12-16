#include "snapshot/capture_semantic.h"
#include "snapshot/graph.h"
#include "snapshot/install.h"
#include "snapshot/spike_counted_alloc.h"
#include "snapshot/teardown.h"

#include "data_win.h"
#include "gettime.h"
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
  runner->fps = 87.25;
  runner->fpsReal = 1439.5;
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

typedef struct {
  int frameCount;
  int pendingRoom;
  ptrdiff_t instanceCount;
  ptrdiff_t structCount;
  Instance *firstInstance;
  Instance *globalScope;
} InstallLiveFingerprint;

static InstallLiveFingerprint install_live_fingerprint(InstallFixture *f) {
  InstallLiveFingerprint out;
  out.frameCount = f->runner.frameCount;
  out.pendingRoom = f->runner.pendingRoom;
  out.instanceCount = arrlen(f->runner.instances);
  out.structCount = arrlen(f->runner.structInstances);
  out.firstInstance = out.instanceCount > 0 ? f->runner.instances[0] : nullptr;
  out.globalScope = f->vm.globalScopeInstance;
  return out;
}

static bool
install_live_fingerprint_matches(InstallFixture *f,
                                 const InstallLiveFingerprint *before) {
  InstallLiveFingerprint after = install_live_fingerprint(f);
  return after.frameCount == before->frameCount &&
         after.pendingRoom == before->pendingRoom &&
         after.instanceCount == before->instanceCount &&
         after.structCount == before->structCount &&
         after.firstInstance == before->firstInstance &&
         after.globalScope == before->globalScope;
}

/* Every preflight negative must fail inside prepare, before teardown/commit.
 * The counted-allocator bytes and blocks therefore return exactly to baseline,
 * and the live world is byte-for-byte untouched at the fingerprint level. */
static bool expect_prepare_reject(InstallFixture *f,
                                  const SemanticSnapshot *variant,
                                  const char *label,
                                  const char *messageNeedle) {
  CaptureInstancesError error = {0};
  InstallLiveFingerprint before = install_live_fingerprint(f);
  int64_t beforeBytes = spike_counted_live_bytes();
  int64_t beforeBlocks = spike_counted_live_blocks();
  struct PreparedSemanticSnapshot *prepared =
      Runner_prepareSemanticInstall(&f->runner, variant, nullptr, &error);
  if (prepared != nullptr) {
    PreparedSemanticSnapshot_free(prepared);
    CHECK(false, "%s: prepare unexpectedly succeeded", label);
  }
  CHECK(error.code != CAPTURE_INSTANCES_ERROR_NONE,
        "%s: rejection carried no error code", label);
  CHECK(error.message[0] != '\0', "%s: rejection carried no named error",
        label);
  if (messageNeedle != nullptr) {
    CHECK(strstr(error.message, messageNeedle) != nullptr,
          "%s: error '%s' lacks expected substring '%s'", label, error.message,
          messageNeedle);
  }
  CHECK(spike_counted_live_bytes() == beforeBytes,
        "%s: failed prepare byte delta %lld", label,
        (long long)(spike_counted_live_bytes() - beforeBytes));
  CHECK(spike_counted_live_blocks() == beforeBlocks,
        "%s: failed prepare block delta %lld", label,
        (long long)(spike_counted_live_blocks() - beforeBlocks));
  CHECK(install_live_fingerprint_matches(f, &before),
        "%s: failed prepare mutated the live world", label);
  return true;
}

static bool make_encoded_grph_variant(const SemanticSnapshot *snapshot,
                                      VssnapWireWriter *writer,
                                      SemanticSnapshot *outVariant) {
  if (writer->error)
    return false;
  *outVariant = *snapshot;
  outVariant->grphBytes = writer->bytes;
  outVariant->grphLen = writer->len;
  return true;
}

typedef enum {
  INSTALL_GRPH_EDIT_OBJECT_INDEX,
  INSTALL_GRPH_EDIT_CONSTRUCTOR_CODE_INDEX,
  INSTALL_GRPH_EDIT_INSTANCE_ID
} InstallGrphInstanceEditKind;

static bool make_grph_instance_edit_variant(const SemanticSnapshot *snapshot,
                                            uint32_t graphIndex,
                                            InstallGrphInstanceEditKind kind,
                                            int64_t value,
                                            SemanticSnapshot *outVariant) {
  if (graphIndex >= snapshot->grph->instanceCount)
    return false;
  VssnapWireInstance *wire = &snapshot->grph->instances[graphIndex];
  int32_t oldI32 = 0;
  uint32_t oldU32 = 0;
  switch (kind) {
  case INSTALL_GRPH_EDIT_OBJECT_INDEX:
    oldI32 = wire->objectIndex;
    wire->objectIndex = (int32_t)value;
    break;
  case INSTALL_GRPH_EDIT_CONSTRUCTOR_CODE_INDEX:
    oldI32 = wire->constructorCodeIndex;
    wire->constructorCodeIndex = (int32_t)value;
    break;
  case INSTALL_GRPH_EDIT_INSTANCE_ID:
    oldU32 = wire->instanceId;
    wire->instanceId = (uint32_t)value;
    break;
  }

  VssnapWireWriter writer;
  vssnap_wire_writer_init(&writer);
  bool encoded = vssnap_grph_encode_wire(snapshot->grph, &writer);
  switch (kind) {
  case INSTALL_GRPH_EDIT_OBJECT_INDEX:
    wire->objectIndex = oldI32;
    break;
  case INSTALL_GRPH_EDIT_CONSTRUCTOR_CODE_INDEX:
    wire->constructorCodeIndex = oldI32;
    break;
  case INSTALL_GRPH_EDIT_INSTANCE_ID:
    wire->instanceId = oldU32;
    break;
  }
  if (!encoded) {
    vssnap_wire_writer_free(&writer);
    return false;
  }
  return make_encoded_grph_variant(snapshot, &writer, outVariant);
}

static bool make_grph_method_code_edit_variant(const SemanticSnapshot *snapshot,
                                               int32_t codeIndex,
                                               SemanticSnapshot *outVariant) {
  uint32_t methodIndex = UINT32_MAX;
  for (uint32_t i = 0; i < snapshot->grph->methodCount; i++) {
    if (snapshot->grph->methods[i].kind == VSSNAP_WIRE_METHOD_SCRIPT) {
      methodIndex = i;
      break;
    }
  }
  if (methodIndex == UINT32_MAX)
    return false;
  VssnapWireMethod *wire = &snapshot->grph->methods[methodIndex];
  int32_t oldCodeIndex = wire->codeIndex;
  wire->codeIndex = codeIndex;
  VssnapWireWriter writer;
  vssnap_wire_writer_init(&writer);
  bool encoded = vssnap_grph_encode_wire(snapshot->grph, &writer);
  wire->codeIndex = oldCodeIndex;
  if (!encoded) {
    vssnap_wire_writer_free(&writer);
    return false;
  }
  return make_encoded_grph_variant(snapshot, &writer, outVariant);
}

static void write_manual_header(VssnapWireWriter *writer, uint32_t strings,
                                uint32_t arrays, uint32_t methods,
                                uint32_t structs, uint32_t instances) {
  vssnap_wire_write_u32(writer, strings);
  vssnap_wire_write_u32(writer, arrays);
  vssnap_wire_write_u32(writer, methods);
  vssnap_wire_write_u32(writer, structs);
  vssnap_wire_write_u32(writer, instances);
  vssnap_wire_write_u32(writer, 0);
}

static void write_manual_array_header(VssnapWireWriter *writer, uint8_t type,
                                      uint8_t ownerKind, uint64_t ownerToken,
                                      uint32_t rowCount) {
  vssnap_wire_write_u8(writer, type);
  vssnap_wire_write_u8(writer, ownerKind);
  vssnap_wire_write_u64(writer, ownerToken);
  vssnap_wire_write_u32(writer, rowCount);
}

static void write_manual_array_ref_cell(VssnapWireWriter *writer, uint8_t owns,
                                        uint32_t refId) {
  VssnapWireRValue value;
  memset(&value, 0, sizeof(value));
  value.type = RVALUE_ARRAY;
  value.ownsReference = owns;
  value.gmlStackType = GML_TYPE_VARIABLE;
  value.stringIndex = VSSNAP_GRAPH_STRING_INDEX_NULL;
  value.objectRef.kind = VSSNAP_GRAPH_REF_ARRAY;
  value.objectRef.id = refId;
  vssnap_wire_write_rvalue(writer, &value);
}

static bool finish_manual_grph_variant(const SemanticSnapshot *snapshot,
                                       VssnapWireWriter *writer,
                                       SemanticSnapshot *outVariant) {
  if (writer->error) {
    vssnap_wire_writer_free(writer);
    return false;
  }
  return make_encoded_grph_variant(snapshot, writer, outVariant);
}

static bool make_owned_strg_variant(const SemanticSnapshot *snapshot,
                                    SemanticSnapshot *outVariant) {
  VssnapWireWriter writer;
  vssnap_wire_writer_init(&writer);
  write_manual_header(&writer, 0, 1, 0, 0, 0);
  write_manual_array_header(&writer, VSSNAP_WIRE_ARRAY_MODERN,
                            VSSNAP_WIRE_ARRAY_OWNER_NULL, 0, 1);
  vssnap_wire_write_u32(&writer, 1);
  VssnapWireRValue value;
  memset(&value, 0, sizeof(value));
  value.type = RVALUE_STRING;
  value.ownsReference = 1;
  value.gmlStackType = GML_TYPE_STRING;
  value.stringStorage = VSSNAP_WIRE_STRING_DATAWIN_STRG;
  value.stringIndex = 0;
  value.objectRef.kind = VSSNAP_GRAPH_REF_NULL;
  value.objectRef.id = 0;
  vssnap_wire_write_rvalue(&writer, &value);
  return finish_manual_grph_variant(snapshot, &writer, outVariant);
}

static bool make_deep_graph_variant(const SemanticSnapshot *snapshot,
                                    SemanticSnapshot *outVariant) {
  const uint32_t deepCount = VSSNAP_MAX_GRAPH_DEPTH + 2;
  VssnapWireWriter writer;
  vssnap_wire_writer_init(&writer);
  write_manual_header(&writer, 0, deepCount, 0, 0, 0);
  for (uint32_t i = 0; i < deepCount; i++) {
    write_manual_array_header(&writer, VSSNAP_WIRE_ARRAY_MODERN,
                              VSSNAP_WIRE_ARRAY_OWNER_NULL, 0, 1);
    vssnap_wire_write_u32(&writer, 1);
    uint32_t target = i + 1 < deepCount ? i + 1 : 0;
    write_manual_array_ref_cell(&writer, 1, target);
  }
  return finish_manual_grph_variant(snapshot, &writer, outVariant);
}

static bool make_shell_cap_variant(const SemanticSnapshot *snapshot,
                                   SemanticSnapshot *outVariant) {
  /* Empty modern arrays are tiny on the wire and in the layer-1 logical POD,
   * but the layer-2 decoder reserves the per-shell object cost before any
   * semantic validation. 175k shells crosses the 64 MiB shell-accounting cap
   * while keeping this test's real allocation pressure small. */
  const uint32_t shellCount = 175000;
  VssnapWireWriter writer;
  vssnap_wire_writer_init(&writer);
  write_manual_header(&writer, 0, shellCount, 0, 0, 0);
  for (uint32_t i = 0; i < shellCount; i++) {
    write_manual_array_header(&writer, VSSNAP_WIRE_ARRAY_MODERN,
                              VSSNAP_WIRE_ARRAY_OWNER_NULL, 0, 1);
    vssnap_wire_write_u32(&writer, 0);
  }
  return finish_manual_grph_variant(snapshot, &writer, outVariant);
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
  // Review Focus #4(b): teardown invalidation ran before FILE-chunk install -
  // pre-restore handles/enumerations are gone and the installed INI content is
  // the serialized capture ("live"), never the diverged pre-restore document.
  bool anyTextOpen = false;
  repeat(MAX_OPEN_TEXT_FILES, i) {
    if (runner->openTextFiles[i].isOpen)
      anyTextOpen = true;
  }
  CHECK(!anyTextOpen, "pre-restore open text handle survived install");
  bool anyBinaryOpen = false;
  repeat(MAX_OPEN_BINARY_FILES, i) {
    if (runner->openBinaryFiles[i].isOpen)
      anyBinaryOpen = true;
  }
  CHECK(!anyBinaryOpen, "pre-restore open binary handle survived install");
  CHECK(runner->fileFindResults == nullptr && runner->fileFindPosition == 0,
        "pre-restore file_find enumeration survived install");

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

static bool run_two_global_decoder_negative(InstallFixture *f,
                                            const SemanticSnapshot *snapshot) {
  /* INST has exactly one globalScopeInstance field, so a two-global snapshot
   * is not representable through the semantic wire schema. The underlying
   * decoder multiplicity fence is pinned directly on a minimal two-struct
   * graph; the prepare-side zero-global case below covers the representable
   * API mutation. */
  int64_t beforeBytes = spike_counted_live_bytes();
  int64_t beforeBlocks = spike_counted_live_blocks();
  CHECK(snapshot->grph->structCount >= 2,
        "two-global fixture lacks two structs");
  VssnapWireInstance structs[2];
  memcpy(structs, snapshot->grph->structs, sizeof(structs));
  for (size_t i = 0; i < 2; i++) {
    structs[i].staticParent.kind = VSSNAP_GRAPH_REF_NULL;
    structs[i].staticParent.id = 0;
    structs[i].selfVarCount = 0;
    structs[i].selfVars = nullptr;
  }
  VssnapGrph minimal;
  memset(&minimal, 0, sizeof(minimal));
  minimal.structCount = 2;
  minimal.structs = structs;
  VssnapWireWriter writer;
  vssnap_wire_writer_init(&writer);
  CHECK(vssnap_grph_encode_wire(&minimal, &writer),
        "two-global minimal GRPH encode failed");
  uint8_t *bytes = writer.bytes;
  size_t len = writer.len;

  GraphDecoder *decoder = GraphDecoder_create(&f->vm, &f->dataWin);
  CHECK(decoder != nullptr, "two-global decoder allocation failed");
  bool loadOk = GraphDecoder_loadGRPH(decoder, bytes, len);
  CHECK(loadOk, "two-global fixture GRPH load failed: %s",
        GraphDecoder_error(decoder));
  CHECK(GraphDecoder_noteGlobalScopeInstance(decoder, 0),
        "first global note failed");
  CHECK(GraphDecoder_noteGlobalScopeInstance(decoder, 1),
        "second global note failed");
  bool finishOk = GraphDecoder_finish(decoder);
  const char *decoderError = GraphDecoder_error(decoder);
  bool rejected = !finishOk && strstr(decoderError, "global-scope") != nullptr;
  GraphDecoder_free(decoder);
  free(bytes);
  CHECK(rejected, "two global-scope structs were not rejected");
  CHECK(spike_counted_live_bytes() == beforeBytes,
        "two-global decoder byte delta %lld",
        (long long)(spike_counted_live_bytes() - beforeBytes));
  CHECK(spike_counted_live_blocks() == beforeBlocks,
        "two-global decoder block delta %lld",
        (long long)(spike_counted_live_blocks() - beforeBlocks));
  return true;
}

static bool run_negative_preflight_matrix(InstallFixture *f,
                                          const SemanticSnapshot *snapshot) {
  CHECK(snapshot->inst->instanceCount == 4,
        "negative matrix fixture live ref count %u != 4",
        snapshot->inst->instanceCount);
  CHECK(snapshot->room->savedRoomCount == 1,
        "negative matrix fixture saved room count %u != 1",
        snapshot->room->savedRoomCount);
  CHECK(run_two_global_decoder_negative(f, snapshot),
        "two-global decoder negative failed");

  {
    SemanticSnapshot variant = *snapshot;
    VssnapInst instCopy = *snapshot->inst;
    instCopy.frameCount++;
    variant.inst = &instCopy;
    if (!expect_prepare_reject(f, &variant, "frameCount mismatch",
                               "does not match META captureFrame"))
      return false;
  }

  {
    SemanticSnapshot variant = *snapshot;
    VssnapInst instCopy = *snapshot->inst;
    VssnapGraphRef refs[4];
    memcpy(refs, snapshot->inst->instances, sizeof(refs));
    refs[1] = refs[0];
    instCopy.instances = refs;
    variant.inst = &instCopy;
    if (!expect_prepare_reject(f, &variant, "duplicate live graph ref",
                               "duplicate graph ref inside INST instances"))
      return false;
  }

  {
    SemanticSnapshot variant = *snapshot;
    VssnapInst instCopy = *snapshot->inst;
    VssnapGraphRef refs[4];
    memcpy(refs, snapshot->inst->instances, sizeof(refs));
    refs[0].kind = VSSNAP_GRAPH_REF_STRUCT;
    refs[0].id = 0;
    instCopy.instances = refs;
    variant.inst = &instCopy;
    if (!expect_prepare_reject(f, &variant, "mistyped live graph ref",
                               "dangling or mistyped"))
      return false;
  }

  {
    SemanticSnapshot variant = *snapshot;
    VssnapInst instCopy = *snapshot->inst;
    instCopy.globalScopeInstance.kind = VSSNAP_GRAPH_REF_NULL;
    instCopy.globalScopeInstance.id = 0;
    variant.inst = &instCopy;
    if (!expect_prepare_reject(f, &variant, "zero global scope",
                               "globalScopeInstance is missing or mistyped"))
      return false;
  }

  {
    SemanticSnapshot variant = *snapshot;
    VssnapRoom roomCopy = *snapshot->room;
    VssnapGraphRef aliasRef = snapshot->inst->instances[0];
    VssnapRoomSavedState savedCopy = snapshot->room->savedRooms[0];
    savedCopy.instances = &aliasRef;
    savedCopy.instanceCount = 1;
    VssnapRoomSavedState savedRooms[1] = {savedCopy};
    roomCopy.savedRooms = savedRooms;
    variant.room = &roomCopy;
    if (!expect_prepare_reject(f, &variant, "cross-room aliased instance",
                               "aliases a live INST instance"))
      return false;
  }

  {
    SemanticSnapshot variant;
    CHECK(make_grph_method_code_edit_variant(
              snapshot, (int32_t)f->dataWin.code.count, &variant),
          "failed to encode OOB method codeIndex variant");
    bool ok = expect_prepare_reject(f, &variant, "OOB method codeIndex",
                                    "outside donor CODE");
    free(variant.grphBytes);
    if (!ok)
      return false;
  }

  {
    SemanticSnapshot variant;
    CHECK(make_grph_instance_edit_variant(snapshot, 0,
                                          INSTALL_GRPH_EDIT_OBJECT_INDEX,
                                          f->dataWin.objt.count, &variant),
          "failed to encode OOB objectIndex variant");
    bool ok = expect_prepare_reject(f, &variant, "OOB objectIndex",
                                    "outside donor OBJT");
    free(variant.grphBytes);
    if (!ok)
      return false;
  }

  {
    SemanticSnapshot variant;
    CHECK(make_grph_instance_edit_variant(
              snapshot, 0, INSTALL_GRPH_EDIT_CONSTRUCTOR_CODE_INDEX,
              f->dataWin.code.count, &variant),
          "failed to encode OOB constructorCodeIndex variant");
    bool ok = expect_prepare_reject(f, &variant, "OOB constructorCodeIndex",
                                    "constructorCodeIndex");
    free(variant.grphBytes);
    if (!ok)
      return false;
  }

  {
    SemanticSnapshot variant;
    CHECK(make_grph_instance_edit_variant(
              snapshot, 0, INSTALL_GRPH_EDIT_INSTANCE_ID,
              snapshot->grph->instances[1].instanceId, &variant),
          "failed to encode duplicate numeric instanceId variant");
    bool ok = expect_prepare_reject(f, &variant, "duplicate numeric instanceId",
                                    "duplicate numeric instanceId");
    free(variant.grphBytes);
    if (!ok)
      return false;
  }

  {
    SemanticSnapshot variant;
    CHECK(make_owned_strg_variant(snapshot, &variant),
          "failed to build owned DATAWIN_STRG variant");
    bool ok = expect_prepare_reject(f, &variant, "owned DATAWIN_STRG",
                                    "owned DATAWIN_STRG");
    free(variant.grphBytes);
    if (!ok)
      return false;
  }

  {
    SemanticSnapshot variant;
    CHECK(make_shell_cap_variant(snapshot, &variant),
          "failed to build shell cap-edge variant");
    bool ok = expect_prepare_reject(f, &variant, "shell allocation cap-edge",
                                    "memory");
    free(variant.grphBytes);
    if (!ok)
      return false;
  }

  {
    SemanticSnapshot variant;
    CHECK(make_deep_graph_variant(snapshot, &variant),
          "failed to build encode-depth variant");
    bool ok =
        expect_prepare_reject(f, &variant, "encode-depth negative", "depth");
    free(variant.grphBytes);
    if (!ok)
      return false;
  }

  // ===[ t1-contrarian P0 negative matrix ]===
  CHECK(snapshot->room->runtimeLayerCount == 1,
        "negative fixture current-room runtime layer count %u != 1",
        snapshot->room->runtimeLayerCount);
  CHECK(snapshot->room->runtimeLayers[0].elementCount == 2,
        "negative fixture runtime element count %u != 2",
        snapshot->room->runtimeLayers[0].elementCount);
  CHECK(snapshot->room->runtimeLayers[0].elements[1].tilemapPresent == 1,
        "negative fixture element 1 is not the tilemap");

  // P0-1: a syntactically valid sprite element whose borrowed-name rebind
  // names a room outside the donor inventory passes layer-1 shape checks but
  // fails resolution AFTER the payload shell stage. Prepare must reject it
  // without stranding the partial element allocation.
  {
    SemanticSnapshot variant = *snapshot;
    VssnapRoom roomCopy = *snapshot->room;
    VssnapRoomRuntimeLayer layerCopy = snapshot->room->runtimeLayers[0];
    VssnapRoomElement elements[2];
    memcpy(elements, snapshot->room->runtimeLayers[0].elements,
           sizeof(elements));
    memset(&elements[1], 0, sizeof(elements[1]));
    elements[1].id = 102;
    elements[1].type = RuntimeLayerElementType_Sprite;
    elements[1].visible = 1;
    elements[1].alpha = 1.0f;
    elements[1].spritePresent = 1;
    elements[1].sprite.nameKind = VSSNAP_ROOM_SPRITE_NAME_BORROWED;
    elements[1].sprite.nameRebind.present = 1;
    elements[1].sprite.nameRebind.roomIndex = 777;
    elements[1].sprite.nameRebind.layerId = 100;
    elements[1].sprite.nameRebind.elementIndex = 0;
    elements[1].sprite.spriteIndex = -1;
    layerCopy.elements = elements;
    VssnapRoomRuntimeLayer layers[1] = {layerCopy};
    roomCopy.runtimeLayers = layers;
    variant.room = &roomCopy;
    if (!expect_prepare_reject(f, &variant, "unresolvable sprite rebind",
                               "rebind roomIndex"))
      return false;
  }

  // P0-1: a tilemap element whose serialized cell count exceeds the host
  // allocation range fails AFTER the shell stage in the original
  // implementation. Prepare must reject it with zero allocation drift.
  {
    SemanticSnapshot variant = *snapshot;
    VssnapRoom roomCopy = *snapshot->room;
    VssnapRoomRuntimeLayer layerCopy = snapshot->room->runtimeLayers[0];
    VssnapRoomElement elements[2];
    memcpy(elements, snapshot->room->runtimeLayers[0].elements,
           sizeof(elements));
    elements[1].tilemap.cellCount = UINT64_MAX;
    layerCopy.elements = elements;
    VssnapRoomRuntimeLayer layers[1] = {layerCopy};
    roomCopy.runtimeLayers = layers;
    variant.room = &roomCopy;
    if (!expect_prepare_reject(f, &variant, "oversized tilemap cells",
                               "tilemap cell count"))
      return false;
  }

  // P0-2: an otherwise valid INSTANCE object present in GRPH but omitted from
  // both INST wiring and every saved-room instance list satisfies the decoder
  // closure yet has no owner after releaseObjects. Prepare must reject it
  // while the decoder still owns every object.
  {
    VssnapGrph grphCopy = *snapshot->grph;
    uint32_t n = snapshot->grph->instanceCount;
    VssnapWireInstance *table =
        (VssnapWireInstance *)malloc((n + 1) * sizeof(*table));
    CHECK(table != nullptr, "omitted-instance table allocation failed");
    memcpy(table, snapshot->grph->instances, n * sizeof(*table));
    table[n] = snapshot->grph->instances[0];
    table[n].instanceId = 100999;
    table[n].selfVarCount = 0;
    table[n].selfVars = nullptr;
    grphCopy.instances = table;
    grphCopy.instanceCount = n + 1;
    VssnapWireWriter writer;
    vssnap_wire_writer_init(&writer);
    CHECK(vssnap_grph_encode_wire(&grphCopy, &writer),
          "failed to encode omitted-instance variant");
    SemanticSnapshot variant;
    CHECK(make_encoded_grph_variant(snapshot, &writer, &variant),
          "failed to build omitted-instance variant");
    variant.grph = &grphCopy;
    bool ok = expect_prepare_reject(f, &variant, "omitted extra instance",
                                    "unreachable");
    free(variant.grphBytes);
    free(table);
    if (!ok)
      return false;
  }

  // P0-2: two arrays strongly referencing each other but disconnected from
  // every semantic root satisfy the strong-count closure while remaining
  // unreachable. Prepare must reject the orphaned cycle.
  {
    VssnapGrph grphCopy = *snapshot->grph;
    uint32_t n = snapshot->grph->arrayCount;
    VssnapWireArray *table =
        (VssnapWireArray *)malloc((n + 2) * sizeof(*table));
    CHECK(table != nullptr, "cyclic-array table allocation failed");
    memcpy(table, snapshot->grph->arrays, n * sizeof(*table));
    uint32_t rowLenA = 1;
    uint32_t rowLenB = 1;
    VssnapWireRValue cellA;
    memset(&cellA, 0, sizeof(cellA));
    cellA.type = RVALUE_ARRAY;
    cellA.ownsReference = 1;
    cellA.gmlStackType = GML_TYPE_VARIABLE;
    cellA.stringIndex = VSSNAP_GRAPH_STRING_INDEX_NULL;
    cellA.objectRef.kind = VSSNAP_GRAPH_REF_ARRAY;
    cellA.objectRef.id = n + 1;
    VssnapWireRValue cellB;
    memset(&cellB, 0, sizeof(cellB));
    cellB.type = RVALUE_ARRAY;
    cellB.ownsReference = 1;
    cellB.gmlStackType = GML_TYPE_VARIABLE;
    cellB.stringIndex = VSSNAP_GRAPH_STRING_INDEX_NULL;
    cellB.objectRef.kind = VSSNAP_GRAPH_REF_ARRAY;
    cellB.objectRef.id = n;
    memset(&table[n], 0, sizeof(table[n]));
    table[n].type = VSSNAP_WIRE_ARRAY_MODERN;
    table[n].ownerKind = VSSNAP_WIRE_ARRAY_OWNER_NULL;
    table[n].rowCount = 1;
    table[n].rowLengths = &rowLenA;
    table[n].cellCount = 1;
    table[n].cells = &cellA;
    memset(&table[n + 1], 0, sizeof(table[n + 1]));
    table[n + 1].type = VSSNAP_WIRE_ARRAY_MODERN;
    table[n + 1].ownerKind = VSSNAP_WIRE_ARRAY_OWNER_NULL;
    table[n + 1].rowCount = 1;
    table[n + 1].rowLengths = &rowLenB;
    table[n + 1].cellCount = 1;
    table[n + 1].cells = &cellB;
    grphCopy.arrays = table;
    grphCopy.arrayCount = n + 2;
    VssnapWireWriter writer;
    vssnap_wire_writer_init(&writer);
    CHECK(vssnap_grph_encode_wire(&grphCopy, &writer),
          "failed to encode cyclic-array variant");
    SemanticSnapshot variant;
    CHECK(make_encoded_grph_variant(snapshot, &writer, &variant),
          "failed to build cyclic-array variant");
    variant.grph = &grphCopy;
    bool ok = expect_prepare_reject(f, &variant, "disconnected cyclic arrays",
                                    "unreachable");
    free(variant.grphBytes);
    free(table);
    if (!ok)
      return false;
  }

  // P0-2 round 2: two arrays strongly cycling with each other must still be
  // census-owned when their ONLY semantic root is a pre-wired saved-room
  // instance. The current-room sprite rebind below is valid until post-release
  // ROOM materialization, so the failure happens after decoder release and
  // before install_materialize_saved_rooms can set SavedRoomState.initialized.
  // The rejection needle proves the intended post-release trigger fired; the
  // zero byte/block delta proves teardown censused and dismantled the cycle.
  {
    CHECK(snapshot->room->savedRooms[0].instanceCount == 1,
          "saved-room census fixture instance count %u != 1",
          snapshot->room->savedRooms[0].instanceCount);
    VssnapGraphRef savedRef = snapshot->room->savedRooms[0].instances[0];
    CHECK(savedRef.kind == VSSNAP_GRAPH_REF_INSTANCE &&
              savedRef.id < snapshot->grph->instanceCount,
          "saved-room census fixture ref is not a valid instance ref");

    VssnapGrph grphCopy = *snapshot->grph;
    uint32_t arrayBase = snapshot->grph->arrayCount;
    VssnapWireArray *arrayTable =
        (VssnapWireArray *)malloc((arrayBase + 2) * sizeof(*arrayTable));
    CHECK(arrayTable != nullptr,
          "saved-room cyclic-array table allocation failed");
    memcpy(arrayTable, snapshot->grph->arrays, arrayBase * sizeof(*arrayTable));
    uint32_t rowLenA = 1;
    uint32_t rowLenB = 1;
    VssnapWireRValue cellA;
    memset(&cellA, 0, sizeof(cellA));
    cellA.type = RVALUE_ARRAY;
    cellA.ownsReference = 1;
    cellA.gmlStackType = GML_TYPE_VARIABLE;
    cellA.stringIndex = VSSNAP_GRAPH_STRING_INDEX_NULL;
    cellA.objectRef.kind = VSSNAP_GRAPH_REF_ARRAY;
    cellA.objectRef.id = arrayBase + 1;
    VssnapWireRValue cellB;
    memset(&cellB, 0, sizeof(cellB));
    cellB.type = RVALUE_ARRAY;
    cellB.ownsReference = 1;
    cellB.gmlStackType = GML_TYPE_VARIABLE;
    cellB.stringIndex = VSSNAP_GRAPH_STRING_INDEX_NULL;
    cellB.objectRef.kind = VSSNAP_GRAPH_REF_ARRAY;
    cellB.objectRef.id = arrayBase;
    memset(&arrayTable[arrayBase], 0, sizeof(arrayTable[arrayBase]));
    arrayTable[arrayBase].type = VSSNAP_WIRE_ARRAY_MODERN;
    arrayTable[arrayBase].ownerKind = VSSNAP_WIRE_ARRAY_OWNER_NULL;
    arrayTable[arrayBase].rowCount = 1;
    arrayTable[arrayBase].rowLengths = &rowLenA;
    arrayTable[arrayBase].cellCount = 1;
    arrayTable[arrayBase].cells = &cellA;
    memset(&arrayTable[arrayBase + 1], 0, sizeof(arrayTable[arrayBase + 1]));
    arrayTable[arrayBase + 1].type = VSSNAP_WIRE_ARRAY_MODERN;
    arrayTable[arrayBase + 1].ownerKind = VSSNAP_WIRE_ARRAY_OWNER_NULL;
    arrayTable[arrayBase + 1].rowCount = 1;
    arrayTable[arrayBase + 1].rowLengths = &rowLenB;
    arrayTable[arrayBase + 1].cellCount = 1;
    arrayTable[arrayBase + 1].cells = &cellB;
    grphCopy.arrays = arrayTable;
    grphCopy.arrayCount = arrayBase + 2;

    uint32_t instanceCount = snapshot->grph->instanceCount;
    VssnapWireInstance *instanceTable =
        (VssnapWireInstance *)malloc(instanceCount * sizeof(*instanceTable));
    CHECK(instanceTable != nullptr,
          "saved-room cyclic-instance table allocation failed");
    memcpy(instanceTable, snapshot->grph->instances,
           instanceCount * sizeof(*instanceTable));
    uint32_t oldSelfVarCount =
        snapshot->grph->instances[savedRef.id].selfVarCount;
    VssnapWireSelfVar *savedSelfVars = (VssnapWireSelfVar *)malloc(
        (oldSelfVarCount + 1) * sizeof(*savedSelfVars));
    CHECK(savedSelfVars != nullptr,
          "saved-room cyclic selfVars allocation failed");
    if (oldSelfVarCount != 0) {
      memcpy(savedSelfVars, snapshot->grph->instances[savedRef.id].selfVars,
             oldSelfVarCount * sizeof(*savedSelfVars));
    }
    VssnapWireSelfVar *cycleVar = &savedSelfVars[oldSelfVarCount];
    memset(cycleVar, 0, sizeof(*cycleVar));
    cycleVar->key = 100000;
    cycleVar->value.type = RVALUE_ARRAY;
    cycleVar->value.ownsReference = 1;
    cycleVar->value.gmlStackType = GML_TYPE_VARIABLE;
    cycleVar->value.stringIndex = VSSNAP_GRAPH_STRING_INDEX_NULL;
    cycleVar->value.objectRef.kind = VSSNAP_GRAPH_REF_ARRAY;
    cycleVar->value.objectRef.id = arrayBase;
    instanceTable[savedRef.id].selfVarCount = oldSelfVarCount + 1;
    instanceTable[savedRef.id].selfVars = savedSelfVars;
    grphCopy.instances = instanceTable;

    VssnapWireWriter writer;
    vssnap_wire_writer_init(&writer);
    CHECK(vssnap_grph_encode_wire(&grphCopy, &writer),
          "failed to encode saved-room cyclic-array variant");
    SemanticSnapshot variant;
    CHECK(make_encoded_grph_variant(snapshot, &writer, &variant),
          "failed to build saved-room cyclic-array variant");
    variant.grph = &grphCopy;

    VssnapRoom roomCopy = *snapshot->room;
    VssnapRoomRuntimeLayer layerCopy = snapshot->room->runtimeLayers[0];
    VssnapRoomElement elements[2];
    memcpy(elements, snapshot->room->runtimeLayers[0].elements,
           sizeof(elements));
    memset(&elements[1], 0, sizeof(elements[1]));
    elements[1].id = 102;
    elements[1].type = RuntimeLayerElementType_Sprite;
    elements[1].visible = 1;
    elements[1].alpha = 1.0f;
    elements[1].spritePresent = 1;
    elements[1].sprite.nameKind = VSSNAP_ROOM_SPRITE_NAME_BORROWED;
    elements[1].sprite.nameRebind.present = 1;
    elements[1].sprite.nameRebind.roomIndex = 777;
    elements[1].sprite.nameRebind.layerId = 100;
    elements[1].sprite.nameRebind.elementIndex = 0;
    elements[1].sprite.spriteIndex = -1;
    layerCopy.elements = elements;
    VssnapRoomRuntimeLayer layers[1] = {layerCopy};
    roomCopy.runtimeLayers = layers;
    variant.room = &roomCopy;

    bool ok = expect_prepare_reject(f, &variant,
                                    "saved-room cyclic arrays post-release",
                                    "rebind roomIndex");
    free(variant.grphBytes);
    free(savedSelfVars);
    free(instanceTable);
    free(arrayTable);
    if (!ok)
      return false;
  }

  // P0-3: a dynamic variable named exactly like a donor VARI entry collides
  // with the donor-preserving varNameMap insert. shput would overwrite the
  // donor mapping and leak the duplicate key copy, so prepare must reject the
  // impossible-by-construction artifact and leave the live donor map intact.
  {
    CHECK(snapshot->inst->dynamicVarCount == 2,
          "negative fixture dynamic var count %u != 2",
          snapshot->inst->dynamicVarCount);
    SemanticSnapshot variant = *snapshot;
    VssnapInst instCopy = *snapshot->inst;
    VssnapInstDynamicVar dynVars[2];
    memcpy(dynVars, snapshot->inst->dynamicVars, sizeof(dynVars));
    dynVars[0].name = (char *)"probe";
    dynVars[0].nameLength = 5;
    instCopy.dynamicVars = dynVars;
    variant.inst = &instCopy;
    if (!expect_prepare_reject(f, &variant, "donor-name dynamic var collision",
                               "collides"))
      return false;
    CHECK(shget(f->vm.varNameMap, "probe") == VAR_PROBE,
          "donor var probe mapping not preserved after collision rejection");
  }

  // P3: duplicate saved-room roomIndex entries are impossible in canonical
  // captures even in the zero-instance degenerate form. They must be rejected
  // explicitly rather than silently overwriting/re-materializing one slot.
  {
    SemanticSnapshot variant = *snapshot;
    // Keep the erstwhile saved instance reachable as an extra live root so
    // graph-object coverage cannot reject this variant for an unrelated
    // reason: without the explicit duplicate fence, prepare must otherwise
    // reach post-release materialization successfully.
    VssnapInst instCopy = *snapshot->inst;
    CHECK(snapshot->inst->instanceCount == 4,
          "P3 variant live ref count %u != 4 (memcpy width guard)",
          snapshot->inst->instanceCount);
    VssnapGraphRef liveRefs[5];
    memcpy(liveRefs, snapshot->inst->instances, 4 * sizeof(*liveRefs));
    liveRefs[4] = snapshot->room->savedRooms[0].instances[0];
    instCopy.instances = liveRefs;
    instCopy.instanceCount = 5;
    variant.inst = &instCopy;
    VssnapRoom roomCopy = *snapshot->room;
    VssnapRoomSavedState savedRooms[2];
    savedRooms[0] = snapshot->room->savedRooms[0];
    savedRooms[0].instances = nullptr;
    savedRooms[0].instanceCount = 0;
    savedRooms[1] = savedRooms[0];
    roomCopy.savedRooms = savedRooms;
    roomCopy.savedRoomCount = 2;
    variant.room = &roomCopy;
    if (!expect_prepare_reject(f, &variant, "duplicate saved room roomIndex",
                               "duplicate saved room roomIndex"))
      return false;
  }

  return true;
}

static bool seed_pre_restore_file_junk(InstallFixture *f) {
  // Review Focus #4(a): the dirty live INI diverges from the serialized
  // capture after capture time. The restore must install the SERIALIZED
  // content, proving capture neither flushed nor aliased the live document.
  if (f->runner.currentIni != nullptr) {
    Ini_setString(f->runner.currentIni, "current", "key", "diverged");
    f->runner.currentIniDirty = true;
  }
  // Review Focus #4(b): pre-restore host file state (open handles, active
  // file_find) must be invalidated during teardown, before the FILE chunk
  // installs - otherwise it would leak across the sandbox exchange or clobber
  // the freshly installed INI state.
  OpenTextFile *file = &f->runner.openTextFiles[3];
  file->content = strdup("stale");
  file->writeBuffer = nullptr;
  file->filePath = nullptr;
  file->readPos = 0;
  file->contentLen = 5;
  file->isWriteMode = false;
  file->isOpen = true;
  arrput(f->runner.fileFindResults, strdup("stale-match"));
  f->runner.fileFindPosition = 0;
  return true;
}

static bool semantic_lifecycle_once(InstallFixture *f,
                                    const SemanticSnapshot *snapshot,
                                    InstallProbe *probe) {
  seed_pre_restore_file_junk(f);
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
  // Simulate the dirty continuation's measurement window: its start frame is
  // ahead of the restored boundary and its clock is already past rollover.
  // Commit must rebase the window to the restored frame instead of letting the
  // next fps calculation subtract a future start frame.
  f->runner.fpsWindowStartFrame = f->runner.frameCount + 900;
  f->runner.fpsWindowStartNanos = 1;
  f->runner.fpsRealFrameStartNanos = 1;
  Runner_teardownSemanticWorld(&f->runner, nullptr);
  spike_counted_phase_reset();
  uint64_t commitClockStart = nowNanos();
  InstallResult result =
      Runner_commitSemanticInstall(&f->runner, prepared, &plan);
  uint64_t commitClockEnd = nowNanos();
  CHECK(result.code == INSTALL_RESULT_OK, "commit failed (%d): %s", result.code,
        result.message);
  CHECK(f->runner.fps == 87.25, "installed fps %.17g != 87.25", f->runner.fps);
  CHECK(f->runner.fpsReal == 1439.5, "installed fpsReal %.17g != 1439.5",
        f->runner.fpsReal);
  CHECK(f->runner.fpsWindowStartFrame == f->runner.frameCount,
        "fps window start frame %lld != restored frame %lld",
        (long long)f->runner.fpsWindowStartFrame,
        (long long)f->runner.frameCount);
  CHECK(f->runner.fpsWindowStartNanos >= commitClockStart &&
            f->runner.fpsWindowStartNanos <= commitClockEnd,
        "fps window start clock %llu outside commit interval [%llu, %llu]",
        (unsigned long long)f->runner.fpsWindowStartNanos,
        (unsigned long long)commitClockStart,
        (unsigned long long)commitClockEnd);
  CHECK(f->runner.fpsRealFrameStartNanos >= commitClockStart &&
            f->runner.fpsRealFrameStartNanos <= commitClockEnd,
        "fps_real frame start clock %llu outside commit interval [%llu, %llu]",
        (unsigned long long)f->runner.fpsRealFrameStartNanos,
        (unsigned long long)commitClockStart,
        (unsigned long long)commitClockEnd);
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

// ===[ AUDI composed-install ordering probe ]===
// Drives the REAL Runner_prepareSemanticInstall/Runner_commitSemanticInstall
// handshake with an AUDI-bearing artifact and proves the spec step-1 ordering
// install.c enforces: the quiesce hook must fire after teardown but BEFORE
// the memory transfer (observing the live continuation's memory), while the
// realize hook must fire after it (observing the restored memory). The frame
// counter is the sentinel: mutated live before the handshake, restored to the
// snapshot's 7 by the transfer.

static bool probe_capture_audio_bytes(Runner *runner, void *context,
                                      uint8_t **outBytes, size_t *outLen,
                                      CaptureInstancesError *error) {
  (void)runner;
  (void)context;
  (void)error;
  VssnapAudiGroupGain gains[1] = {{1.0f, 1.0f, 1.0f, 0.0f, 0.0f}};
  VssnapAudi audi = {0};
  audi.voiceCount = 0;
  audi.groupCount = 1;
  audi.loadedAudioGroupMask = 1;
  audi.nextInstanceCounter = 100000;
  audi.lastMusicInstance = -1;
  for (int i = 0; i < 4; i++)
    audi.listenerGains[i] = 1.0f;
  audi.requestedMasterGain = 1.0f;
  audi.groupGains = gains;
  VssnapWireWriter writer;
  vssnap_wire_writer_init(&writer);
  if (!vssnap_audi_encode_wire(&audi, &writer)) {
    vssnap_wire_writer_free(&writer);
    return false;
  }
  *outBytes = writer.bytes;
  *outLen = writer.len;
  return true;
}

typedef struct {
  int order;
  int prepareOrder;
  int quiesceOrder;
  int realizeOrder;
  long long prepareFrame;
  long long quiesceFrame;
  long long realizeFrame;
} AudioOrderProbe;

static bool probe_prepare_audio(Runner *runner, const SemanticSnapshot *snapshot,
                                void *context, CaptureInstancesError *error) {
  (void)snapshot;
  (void)error;
  AudioOrderProbe *probe = (AudioOrderProbe *)context;
  probe->prepareOrder = ++probe->order;
  probe->prepareFrame = (long long)runner->frameCount;
  return true;
}

static bool probe_quiesce_audio(Runner *runner, const SemanticSnapshot *snapshot,
                                void *context, CaptureInstancesError *error) {
  (void)snapshot;
  (void)error;
  AudioOrderProbe *probe = (AudioOrderProbe *)context;
  probe->quiesceOrder = ++probe->order;
  probe->quiesceFrame = (long long)runner->frameCount;
  return true;
}

static bool probe_realize_audio(Runner *runner, const SemanticSnapshot *snapshot,
                                void *context, CaptureInstancesError *error) {
  (void)snapshot;
  (void)error;
  AudioOrderProbe *probe = (AudioOrderProbe *)context;
  probe->realizeOrder = ++probe->order;
  probe->realizeFrame = (long long)runner->frameCount;
  return true;
}

static bool run_audio_install_ordering_probe(InstallFixture *f) {
  CaptureInstancesError captureError = {0};
  CaptureRequest request = {0};
  request.captureLane = "test";
  request.artifactProvenance = "test_install_teardown audio ordering";
  request.engineCommit = "local";
  request.semanticFeatureFlags = VSSNAP_SEMANTIC_FEATURE_AUDIO_STATE;
  request.audioCallback = probe_capture_audio_bytes;
  request.error = &captureError;
  SemanticSnapshot *audioSnapshot =
      Runner_captureSemantic(&f->runner, &request);
  CHECK(audioSnapshot != nullptr && audioSnapshot->audi != nullptr,
        "AUDI-bearing capture failed: %s",
        captureError.message[0] != '\0' ? captureError.message
                                         : capture_semantic_last_error());

  // An AUDI artifact with a plan missing the pre-commit hooks must be
  // rejected with a named diagnostic before anything mutates.
  AudioOrderProbe probe = {0};
  InstallPlan incomplete = {0};
  incomplete.realizeAudio = probe_realize_audio;
  incomplete.realizeAudioContext = &probe;
  CaptureInstancesError error = {0};
  struct PreparedSemanticSnapshot *rejected =
      Runner_prepareSemanticInstall(&f->runner, audioSnapshot, &incomplete, &error);
  CHECK(rejected == nullptr,
        "prepare accepted an AUDI plan missing prepareAudio/quiesceAudio");
  CHECK(strstr(error.message, "prepareAudio/quiesceAudio") != nullptr,
        "missing-hook rejection lacks named diagnostic: %s", error.message);

  InstallPlan plan = {0};
  plan.prepareAudio = probe_prepare_audio;
  plan.prepareAudioContext = &probe;
  plan.quiesceAudio = probe_quiesce_audio;
  plan.quiesceAudioContext = &probe;
  plan.realizeAudio = probe_realize_audio;
  plan.realizeAudioContext = &probe;

  // Diverge the live continuation from the snapshot: the snapshot restored
  // frameCount 7, so 700 unambiguously marks pre-commit live memory.
  f->runner.frameCount = 700;

  memset(&error, 0, sizeof(error));
  struct PreparedSemanticSnapshot *prepared =
      Runner_prepareSemanticInstall(&f->runner, audioSnapshot, &plan, &error);
  CHECK(prepared != nullptr, "AUDI ordering prepare failed: %s", error.message);
  CHECK(probe.prepareOrder == 1 && probe.quiesceOrder == 0 &&
            probe.realizeOrder == 0,
        "audio prepare hook ordering wrong: prepare=%d quiesce=%d realize=%d",
        probe.prepareOrder, probe.quiesceOrder, probe.realizeOrder);

  Runner_teardownSemanticWorld(&f->runner, nullptr);
  InstallResult result = Runner_commitSemanticInstall(&f->runner, prepared, &plan);
  CHECK(result.code == INSTALL_RESULT_OK, "AUDI ordering commit failed: %s",
        result.message);
  CHECK(probe.quiesceOrder == 2 && probe.realizeOrder == 3,
        "commit hook ordering wrong: prepare=%d quiesce=%d realize=%d",
        probe.prepareOrder, probe.quiesceOrder, probe.realizeOrder);
  CHECK(probe.quiesceFrame == 700,
        "quiesce observed frame %lld, want 700 (pre-commit live memory): spec "
        "step 1 requires physical quiescence BEFORE the memory transfer",
        probe.quiesceFrame);
  CHECK(probe.realizeFrame == 7,
        "realize observed frame %lld, want 7 (post-commit restored memory)",
        probe.realizeFrame);
  SemanticSnapshot_free(audioSnapshot);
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

  if (!run_negative_preflight_matrix(&fixture, snapshot)) {
    SemanticSnapshot_free(snapshot);
    return 1;
  }

  // The AUDI ordering probe recaptures the pristine world with the audio
  // feature bit; it must run before the graft loop makes the live world
  // non-capturable (deep chains exceed the graph encoder depth cap).
  if (!run_audio_install_ordering_probe(&fixture)) {
    SemanticSnapshot_free(snapshot);
    return 1;
  }

  InstallProbe probe = {0};
  const int iterations = 1000;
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

  // The controller passes handback anchors after commit in both in-process
  // and cold-start flows. Those anchors, not the capture-time clocks, own the
  // first post-restore fps measurement windows.
  SemanticInstall_rebaseVirtualTimeRelease(&fixture.runner, 123456789, 987654321);
  CHECK_MAIN(fixture.runner.virtualTimeReleaseRealtimeNanos == 123456789,
             "release realtime anchor %llu != 123456789",
             (unsigned long long)fixture.runner.virtualTimeReleaseRealtimeNanos);
  CHECK_MAIN(fixture.runner.virtualTimeReleaseMonotonicNanos == 987654321,
             "release monotonic anchor %llu != 987654321",
             (unsigned long long)fixture.runner.virtualTimeReleaseMonotonicNanos);
  CHECK_MAIN(fixture.runner.fpsWindowStartFrame == fixture.runner.frameCount,
             "release fps window start frame %lld != restored frame %lld",
             (long long)fixture.runner.fpsWindowStartFrame,
             (long long)fixture.runner.frameCount);
  CHECK_MAIN(fixture.runner.fpsWindowStartNanos == 987654321,
             "release fps window clock %llu != 987654321",
             (unsigned long long)fixture.runner.fpsWindowStartNanos);
  CHECK_MAIN(fixture.runner.fpsRealFrameStartNanos == 987654321,
             "release fps_real frame clock %llu != 987654321",
             (unsigned long long)fixture.runner.fpsRealFrameStartNanos);

  Runner_updateFpsWindow(&fixture.runner, 987654321 + 1000000000);
  CHECK_MAIN(isfinite(fixture.runner.fps),
             "post-restore rollover fps %f is not finite", fixture.runner.fps);
  CHECK_MAIN(fixture.runner.fps >= 0.0,
             "post-restore rollover fps %f is negative", fixture.runner.fps);
  CHECK_MAIN(fixture.runner.fps == 0.0,
             "post-restore rollover fps %f != zero-frame rebase window",
             fixture.runner.fps);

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
