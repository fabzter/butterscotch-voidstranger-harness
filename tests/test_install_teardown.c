#include "snapshot/capture_semantic.h"
#include "snapshot/install.h"
#include "snapshot/teardown.h"

#include "data_win.h"
#include "gml_array.h"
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
 * stub (same host-test seam as the Phase-0 spike targets). Particles are an
 * unsupported nonempty feature in semantic capture; the pool-free seam is the
 * small production body copied here so empty-pool teardown uses the same
 * arrfree behavior without dragging the vm_builtins translation unit into the
 * closure. */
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

typedef struct {
  DataWin dataWin;
  Runner runner;
  VMContext vm;
  GameObject *objects;
  Room *rooms;
  CodeEntry *codeEntries;
  Variable *variables;
  Instance *live;
  Instance *globalScope;
  GMLArray *cycle;
  bool initialized;
} InstallFixture;

static RValue strong_array_value(GMLArray *array) {
  RValue value = RValue_makeArrayWeak(array);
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

static bool fixture_init(InstallFixture *f) {
  memset(f, 0, sizeof(*f));
  DataWin *dw = &f->dataWin;
  Runner *runner = &f->runner;
  VMContext *vm = &f->vm;

  f->objects = (GameObject *)calloc(1, sizeof(*f->objects));
  f->rooms = (Room *)calloc(1, sizeof(*f->rooms));
  f->codeEntries = (CodeEntry *)calloc(1, sizeof(*f->codeEntries));
  f->variables = (Variable *)calloc(1, sizeof(*f->variables));
  CHECK(f->objects != nullptr && f->rooms != nullptr &&
            f->codeEntries != nullptr && f->variables != nullptr,
        "fixture inventory allocation failed");

  f->objects[0].present = true;
  f->objects[0].name = "obj_dummy";
  f->objects[0].spriteId = -1;
  f->objects[0].parentId = -1;
  f->objects[0].textureMaskId = -1;
  dw->objt.count = 1;
  dw->objt.objects = f->objects;

  f->rooms[0].present = true;
  f->rooms[0].name = "room0";
  f->rooms[0].caption = "room0";
  f->rooms[0].width = 640;
  f->rooms[0].height = 480;
  f->rooms[0].speed = 60;
  f->rooms[0].creationCodeId = -1;
  f->rooms[0].payloadLoaded = true;
  dw->room.count = 1;
  dw->room.rooms = f->rooms;

  f->codeEntries[0].present = true;
  f->codeEntries[0].name = "gml_Script_dummy";
  dw->code.count = 1;
  dw->code.entries = f->codeEntries;

  f->variables[0].name = "probe";
  f->variables[0].instanceType = INSTANCE_SELF;
  f->variables[0].varID = 0;
  dw->vari.variableCount = 1;
  dw->vari.variables = f->variables;

  dw->gen8.wadVersion = 17;
  dw->detectedFormat.major = 2024;
  dw->detectedFormat.minor = 11;
  dw->detectedFormat.release = 0;
  dw->detectedFormat.build = 0;
  dw->hasSha256 = true;
  for (size_t i = 0; i < sizeof(dw->sha256); i++)
    dw->sha256[i] = (uint8_t)(0x40 + i);

  runner->dataWin = dw;
  runner->vmContext = vm;
  vm->runner = runner;
  vm->dataWin = dw;
  vm->nextDynamicVarID = 1;
  vm->staticInitialized = (bool *)calloc(1, sizeof(bool));
  vm->staticStructs = (Instance **)calloc(1, sizeof(Instance *));
  CHECK(vm->staticInitialized != nullptr && vm->staticStructs != nullptr,
        "static table allocation failed");
  char *probeName = strdup("probe");
  CHECK(probeName != nullptr, "varNameMap key allocation failed");
  shput(vm->varNameMap, probeName, 0);

  runner->keyboard =
      (RunnerKeyboardState *)calloc(1, sizeof(RunnerKeyboardState));
  runner->mouse = (RunnerMouseState *)calloc(1, sizeof(RunnerMouseState));
  runner->gamepads =
      (RunnerGamepadState *)calloc(1, sizeof(RunnerGamepadState));
  CHECK(runner->keyboard != nullptr && runner->mouse != nullptr &&
            runner->gamepads != nullptr,
        "input state allocation failed");
  runner->keyboard->stringLen = 0;
  runner->gamepads->connectedCount = 0;
  for (size_t i = 0; i < MAX_GAMEPADS; i++)
    runner->gamepads->slots[i].jid = -1;

  runner->currentRoom = &f->rooms[0];
  runner->currentRoomIndex = 0;
  runner->currentRoomOrderPosition = 0;
  runner->pendingRoom = -1;
  runner->nextInstanceId = 100001;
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
  runner->savedRoomStates = (SavedRoomState *)calloc(1, sizeof(SavedRoomState));
  CHECK(runner->savedRoomStates != nullptr,
        "saved room state allocation failed");
  runner->spatialGrid = SpatialGrid_create(640, 480);
  CHECK(runner->spatialGrid != nullptr, "spatial grid allocation failed");

  f->live = Instance_create(100000, 0, 32, 48);
  f->globalScope = Instance_create(0, STRUCT_OBJECT_INDEX, 0, 0);
  f->cycle = alloc_modern_array(1);
  CHECK(f->live != nullptr && f->globalScope != nullptr && f->cycle != nullptr,
        "fixture object allocation failed");
  f->live->active = true;
  f->live->visible = true;
  f->live->spriteIndex = -1;
  f->live->maskIndex = -1;
  f->live->pathIndex = -1;
  f->live->timelineIndex = -1;
  f->globalScope->active = false;
  f->globalScope->visible = false;
  f->globalScope->spriteIndex = -1;
  f->globalScope->maskIndex = -1;
  f->globalScope->pathIndex = -1;
  f->globalScope->timelineIndex = -1;

  /* Strong root edge live.probe -> array plus a strong array self-edge.  The
   * resulting cyclic object has refCount exactly two, matching the two
   * serialized strong ownership edges and exercising census teardown. */
  f->cycle->refCount = 0;
  put_selfvar_raw(f->live, 0, strong_array_value(f->cycle));
  f->cycle->modern.data[0] = strong_array_value(f->cycle);
  f->cycle->refCount = 2;

  arrput(runner->instances, f->live);
  vm->globalScopeInstance = f->globalScope;
  f->initialized = true;
  return true;
}

static void fixture_free_session(InstallFixture *f) {
  /* Semantic-world memory is expected to have been released by the ordered
   * teardown under test.  This releases only session-long fixture plumbing. */
  if (f->runner.spatialGrid != nullptr)
    SpatialGrid_free(f->runner.spatialGrid);
  free(f->runner.savedRoomStates);
  free(f->runner.keyboard);
  free(f->runner.mouse);
  free(f->runner.gamepads);
  if (f->vm.varNameMap != nullptr) {
    for (size_t i = 0; i < (size_t)shlen(f->vm.varNameMap); i++)
      free(f->vm.varNameMap[i].key);
    shfree(f->vm.varNameMap);
  }
  free(f->vm.staticInitialized);
  free(f->vm.staticStructs);
  arrfree(f->runner.instances);
  arrfree(f->runner.structInstances);
  free(f->objects);
  free(f->rooms);
  free(f->codeEntries);
  free(f->variables);
}

typedef struct {
  int calls;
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
  InstallResult result =
      Runner_commitSemanticInstall(&f->runner, prepared, &plan);
  CHECK(result.code == INSTALL_RESULT_OK, "commit failed (%d): %s", result.code,
        result.message);
  CHECK(arrlen(f->runner.instances) == 1,
        "installed live instance count %td != 1", arrlen(f->runner.instances));
  CHECK(f->runner.instances[0] != nullptr &&
            f->runner.instances[0]->instanceId == 100000,
        "installed live instance identity mismatch");
  CHECK(f->runner.vmContext != nullptr &&
            f->runner.vmContext->globalScopeInstance != nullptr,
        "installed global scope missing");
  CHECK(f->runner.vmContext->globalScopeInstance != f->runner.instances[0],
        "global scope aliases live instance");
  CHECK(f->runner.vmContext->staticInitialized != nullptr &&
            f->runner.vmContext->staticStructs != nullptr,
        "installed static tables missing");
  CHECK(f->runner.currentRoomIndex == 0 && f->runner.currentRoom != nullptr,
        "installed room binding invalid");
  CHECK(f->runner.keyboard != nullptr && f->runner.mouse != nullptr &&
            f->runner.gamepads != nullptr,
        "input states missing after install");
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
  const int iterations = 1000;
  for (int i = 0; i < iterations; i++) {
    if (!semantic_lifecycle_once(&fixture, snapshot, &probe)) {
      fprintf(stderr, "lifecycle iteration %d failed\n", i);
      SemanticSnapshot_free(snapshot);
      return 1;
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

  fixture_free_session(&fixture);
  SemanticSnapshot_free(snapshot);
  printf("PASS test_install_teardown (%d install/teardown cycles)\n",
         iterations);
  return 0;
}
