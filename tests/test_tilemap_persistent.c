#include "snapshot/capture_semantic.h"
#include "snapshot/install.h"
#include "snapshot/teardown.h"

#include "data_win.h"
#include "instance.h"
#include "log.h"
#include "runner.h"
#include "stb_ds.h"
#include "vm.h"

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

RuntimeLayerElement *Runner_findLayerElementById(Runner *runner,
                                                 int32_t elementId,
                                                 RuntimeLayer **outLayer) {
  if (outLayer != nullptr)
    *outLayer = nullptr;
  if (runner == nullptr)
    return nullptr;
  for (size_t i = 0; i < arrlenu(runner->runtimeLayers); i++) {
    RuntimeLayer *layer = &runner->runtimeLayers[i];
    for (size_t j = 0; j < arrlenu(layer->elements); j++) {
      if ((int32_t)layer->elements[j].id == elementId) {
        if (outLayer != nullptr)
          *outLayer = layer;
        return &layer->elements[j];
      }
    }
  }
  return nullptr;
}

uint32_t Runner_getNextLayerId(Runner *runner) { return runner->nextLayerId++; }

RValue VMTest_builtin_tilemap_set(VMContext *ctx, RValue *args,
                                  int32_t argCount);
RValue VMTest_builtin_tilemap_set_at_pixel(VMContext *ctx, RValue *args,
                                           int32_t argCount);
RValue VMTest_builtin_layer_tile_x(VMContext *ctx, RValue *args,
                                   int32_t argCount);
RValue VMTest_builtin_layer_tile_y(VMContext *ctx, RValue *args,
                                   int32_t argCount);

static int failures = 0;

#define EXPECT(cond, ...)                                                      \
  do {                                                                         \
    if (!(cond)) {                                                             \
      fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                     \
      fprintf(stderr, __VA_ARGS__);                                            \
      fputc('\n', stderr);                                                     \
      failures++;                                                              \
    }                                                                          \
  } while (0)

#define REQUIRE(cond, ...)                                                     \
  do {                                                                         \
    if (!(cond)) {                                                             \
      fprintf(stderr, "FATAL %s:%d: ", __FILE__, __LINE__);                    \
      fprintf(stderr, __VA_ARGS__);                                            \
      fputc('\n', stderr);                                                     \
      exit(1);                                                                 \
    }                                                                          \
  } while (0)

typedef struct {
  uint8_t *bytes;
  size_t length;
  size_t capacity;
} Blob;

static void blob_reserve(Blob *blob, size_t extra) {
  if (blob->length + extra <= blob->capacity)
    return;
  size_t capacity = blob->capacity == 0 ? 4096 : blob->capacity;
  while (capacity < blob->length + extra)
    capacity *= 2;
  blob->bytes = (uint8_t *)realloc(blob->bytes, capacity);
  REQUIRE(blob->bytes != nullptr, "blob allocation failed");
  blob->capacity = capacity;
}

static size_t blob_pos(const Blob *blob) { return blob->length; }

static void blob_u32(Blob *blob, uint32_t value) {
  blob_reserve(blob, 4);
  for (int i = 0; i < 4; i++)
    blob->bytes[blob->length++] = (uint8_t)(value >> (i * 8));
}

static void blob_i32(Blob *blob, int32_t value) {
  blob_u32(blob, (uint32_t)value);
}

static void blob_f32(Blob *blob, float value) {
  uint32_t bits;
  memcpy(&bits, &value, sizeof(bits));
  blob_u32(blob, bits);
}

static void blob_bytes(Blob *blob, const void *bytes, size_t length) {
  blob_reserve(blob, length);
  memcpy(blob->bytes + blob->length, bytes, length);
  blob->length += length;
}

static void blob_cstr(Blob *blob, const char *text) {
  blob_bytes(blob, text, strlen(text) + 1);
}

static void blob_patch_u32(Blob *blob, size_t offset, uint32_t value) {
  REQUIRE(offset + 4 <= blob->length, "blob patch outside written range");
  for (int i = 0; i < 4; i++)
    blob->bytes[offset + (size_t)i] = (uint8_t)(value >> (i * 8));
}

static void write_backgrounds_section(Blob *blob) {
  blob_u32(blob, 8);
  size_t ptrs = blob_pos(blob);
  for (int i = 0; i < 8; i++)
    blob_u32(blob, 0);
  for (int i = 0; i < 8; i++) {
    blob_patch_u32(blob, ptrs + (size_t)i * 4, (uint32_t)blob_pos(blob));
    for (int field = 0; field < 9; field++)
      blob_u32(blob, 0);
  }
}

static void write_views_section(Blob *blob) {
  blob_u32(blob, 8);
  size_t ptrs = blob_pos(blob);
  for (int i = 0; i < 8; i++)
    blob_u32(blob, 0);
  for (int i = 0; i < 8; i++) {
    blob_patch_u32(blob, ptrs + (size_t)i * 4, (uint32_t)blob_pos(blob));
    for (int field = 0; field < 14; field++)
      blob_u32(blob, 0);
  }
}

static void write_empty_pointer_table(Blob *blob) { blob_u32(blob, 0); }

static void write_tile_layer_record(Blob *blob, size_t nameOffset, uint32_t id,
                                    int32_t depth, const uint32_t cells[4]) {
  blob_u32(blob, (uint32_t)nameOffset);
  blob_u32(blob, id);
  blob_u32(blob, RoomLayerType_Tiles);
  blob_i32(blob, depth);
  blob_f32(blob, 0.0f);
  blob_f32(blob, 0.0f);
  blob_f32(blob, 0.0f);
  blob_f32(blob, 0.0f);
  blob_u32(blob, 1);
  blob_i32(blob, 0);
  blob_u32(blob, 2);
  blob_u32(blob, 2);
  for (int i = 0; i < 4; i++)
    blob_u32(blob, cells[i]);
}

static void write_legacy_tile_record(Blob *blob) {
  blob_i32(blob, 32);
  blob_i32(blob, 64);
  blob_i32(blob, 0);
  blob_i32(blob, 0);
  blob_i32(blob, 0);
  blob_u32(blob, 16);
  blob_u32(blob, 16);
  blob_i32(blob, 200);
  blob_u32(blob, 6100);
  blob_f32(blob, 1.0f);
  blob_f32(blob, 1.0f);
  blob_u32(blob, 0xFFFFFFFFu);
}

static void write_assets_layer_record(Blob *blob, size_t nameOffset,
                                      uint32_t id, int32_t depth) {
  blob_u32(blob, (uint32_t)nameOffset);
  blob_u32(blob, id);
  blob_u32(blob, RoomLayerType_Assets);
  blob_i32(blob, depth);
  blob_f32(blob, 0.0f);
  blob_f32(blob, 0.0f);
  blob_f32(blob, 0.0f);
  blob_f32(blob, 0.0f);
  blob_u32(blob, 1);
  size_t legacyTilesPtrPos = blob_pos(blob);
  blob_u32(blob, 0);
  size_t spritesPtrPos = blob_pos(blob);
  blob_u32(blob, 0);

  blob_patch_u32(blob, legacyTilesPtrPos, (uint32_t)blob_pos(blob));
  blob_u32(blob, 1);
  size_t tilePtrPos = blob_pos(blob);
  blob_u32(blob, 0);
  blob_patch_u32(blob, tilePtrPos, (uint32_t)blob_pos(blob));
  write_legacy_tile_record(blob);

  blob_patch_u32(blob, spritesPtrPos, (uint32_t)blob_pos(blob));
  write_empty_pointer_table(blob);
}

static void write_layers_section(Blob *blob, int roomIndex, Room *room) {
  room->layersFileOffset = (uint32_t)blob_pos(blob);
  uint32_t layerCount = roomIndex == 2 ? 0u : (roomIndex == 1 ? 1u : 2u);
  blob_u32(blob, layerCount);
  if (layerCount == 0)
    return;

  size_t ptrs = blob_pos(blob);
  for (uint32_t i = 0; i < layerCount; i++)
    blob_u32(blob, 0);

  if (roomIndex == 0) {
    size_t tilesName = blob_pos(blob);
    blob_cstr(blob, "tiles0");
    size_t assetsName = blob_pos(blob);
    blob_cstr(blob, "assets0");

    blob_patch_u32(blob, ptrs, (uint32_t)blob_pos(blob));
    static const uint32_t cells[4] = {10, 11, 12, 13};
    write_tile_layer_record(blob, tilesName, 1100, 100, cells);
    blob_patch_u32(blob, ptrs + 4, (uint32_t)blob_pos(blob));
    write_assets_layer_record(blob, assetsName, 1200, 200);
  } else if (roomIndex == 1) {
    size_t tilesName = blob_pos(blob);
    blob_cstr(blob, "tiles1");
    blob_patch_u32(blob, ptrs, (uint32_t)blob_pos(blob));
    static const uint32_t cells[4] = {20, 21, 22, 23};
    write_tile_layer_record(blob, tilesName, 2100, 100, cells);
  }
}

static void write_room_payload(Blob *blob, int roomIndex, Room *room) {
  room->backgroundsFileOffset = (uint32_t)blob_pos(blob);
  write_backgrounds_section(blob);
  room->viewsFileOffset = (uint32_t)blob_pos(blob);
  write_views_section(blob);
  room->gameObjectsFileOffset = (uint32_t)blob_pos(blob);
  write_empty_pointer_table(blob);
  room->tilesFileOffset = (uint32_t)blob_pos(blob);
  write_empty_pointer_table(blob);
  write_layers_section(blob, roomIndex, room);
}

typedef struct {
  DataWin dataWin;
  Runner runner;
  VMContext vm;
  GameObject object;
  Background background;
  Room rooms[3];
  int32_t roomOrder[3];
  FILE *lazyFile;
  uint8_t *blobCopy;
} TileFixture;

static void fixture_init(TileFixture *fixture) {
  memset(fixture, 0, sizeof(*fixture));
  DataWin *dw = &fixture->dataWin;
  Runner *runner = &fixture->runner;
  VMContext *vm = &fixture->vm;

  Blob blob = {0};
  for (int i = 0; i < 3; i++)
    write_room_payload(&blob, i, &fixture->rooms[i]);

  fixture->lazyFile = tmpfile();
  REQUIRE(fixture->lazyFile != nullptr, "tmpfile failed");
  REQUIRE(fwrite(blob.bytes, 1, blob.length, fixture->lazyFile) == blob.length,
          "lazy room blob write failed");
  REQUIRE(fflush(fixture->lazyFile) == 0, "lazy room blob flush failed");
  REQUIRE(fseek(fixture->lazyFile, 0, SEEK_SET) == 0,
          "lazy room blob rewind failed");
  fixture->blobCopy = (uint8_t *)malloc(blob.length);
  REQUIRE(fixture->blobCopy != nullptr, "string buffer copy allocation failed");
  memcpy(fixture->blobCopy, blob.bytes, blob.length);

  dw->strgBuffer = fixture->blobCopy;
  dw->strgBufferBase = 0;
  dw->lazyLoadFile = fixture->lazyFile;
  dw->fileSize = blob.length;
  dw->lazyLoadRooms = true;
  dw->gen8.wadVersion = 17;
  dw->gen8.roomOrderCount = 3;
  fixture->roomOrder[0] = 0;
  fixture->roomOrder[1] = 1;
  fixture->roomOrder[2] = 2;
  dw->gen8.roomOrder = fixture->roomOrder;
  dw->detectedFormat.major = 2;
  dw->detectedFormat.minor = 3;
  dw->detectedFormat.release = 0;
  dw->detectedFormat.build = 0;
  dw->hasSha256 = true;
  for (size_t i = 0; i < sizeof(dw->sha256); i++)
    dw->sha256[i] = (uint8_t)(0x30 + i);

  fixture->object.present = true;
  fixture->object.name = "obj_probe";
  fixture->object.spriteId = -1;
  fixture->object.parentId = -1;
  fixture->object.textureMaskId = -1;
  dw->objt.count = 1;
  dw->objt.objects = &fixture->object;

  fixture->background.present = true;
  fixture->background.name = "tileset";
  fixture->background.gms2TileWidth = 16;
  fixture->background.gms2TileHeight = 16;
  fixture->background.gms2TileCount = 0;
  dw->bgnd.count = 1;
  dw->bgnd.backgrounds = &fixture->background;

  const char *names[3] = {"room0", "room1", "room2"};
  for (int i = 0; i < 3; i++) {
    fixture->rooms[i].present = true;
    fixture->rooms[i].name = names[i];
    fixture->rooms[i].caption = names[i];
    fixture->rooms[i].width = 640;
    fixture->rooms[i].height = 480;
    fixture->rooms[i].speed = 60;
    fixture->rooms[i].creationCodeId = -1;
    fixture->rooms[i].drawBackgroundColor = true;
  }
  fixture->rooms[0].eagerlyLoaded = true;
  fixture->rooms[1].persistent = true;
  fixture->rooms[1].originalPersistent = true;
  dw->room.count = 3;
  dw->room.rooms = fixture->rooms;

  runner->dataWin = dw;
  runner->vmContext = vm;
  vm->runner = runner;
  vm->dataWin = dw;
  vm->nextDynamicVarID = 1;

  runner->keyboard =
      (RunnerKeyboardState *)calloc(1, sizeof(RunnerKeyboardState));
  runner->mouse = (RunnerMouseState *)calloc(1, sizeof(RunnerMouseState));
  runner->gamepads =
      (RunnerGamepadState *)calloc(1, sizeof(RunnerGamepadState));
  REQUIRE(runner->keyboard != nullptr && runner->mouse != nullptr &&
              runner->gamepads != nullptr,
          "input allocation failed");
  for (size_t i = 0; i < MAX_GAMEPADS; i++)
    runner->gamepads->slots[i].jid = -1;
  runner->mouse->screenX = 10.0;
  runner->mouse->screenY = 20.0;
  runner->mouse->normalizedX = 10.0;
  runner->mouse->normalizedY = 20.0;
  runner->mouse->roomX = 10.0;
  runner->mouse->roomY = 20.0;

  runner->pendingRoom = -1;
  runner->nextInstanceId = 100100;
  runner->frameCount = 41;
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
  runner->initialRandomSeed = 99;
  for (size_t i = 0; i < 16; i++)
    runner->random.state[i] = (uint32_t)(0x2000 + i);
  runner->nextLayerId = 3000;
  for (int i = 0; i < MAX_SURFACES; i++)
    runner->surfaceStack[i] = -1;
  runner->savedRoomStates =
      (SavedRoomState *)calloc(dw->room.count, sizeof(SavedRoomState));
  REQUIRE(runner->savedRoomStates != nullptr,
          "saved room state allocation failed");
  runner->instancesByObject =
      (Instance ***)calloc(dw->objt.count, sizeof(Instance **));
  runner->instancesByExactObject =
      (Instance ***)calloc(dw->objt.count, sizeof(Instance **));
  REQUIRE(runner->instancesByObject != nullptr &&
              runner->instancesByExactObject != nullptr,
          "object cache allocation failed");

  Instance *live = Instance_create(5001, 0, 16.0, 24.0);
  Instance *global = Instance_create(9000, STRUCT_OBJECT_INDEX, 0.0, 0.0);
  REQUIRE(live != nullptr && global != nullptr, "instance allocation failed");
  live->roomIndex = 0;
  global->active = false;
  global->visible = false;
  vm->globalScopeInstance = global;
  arrput(runner->instances, live);
  arrput(runner->instancesByObject[0], live);
  arrput(runner->instancesByExactObject[0], live);
  hmput(runner->instancesById, live->instanceId, live);

  free(blob.bytes);
}

static void free_active_runtime_layers(Runner *runner) {
  for (size_t i = 0; i < arrlenu(runner->runtimeLayers); i++)
    Runner_freeRuntimeLayer(&runner->runtimeLayers[i]);
  arrfree(runner->runtimeLayers);
  runner->runtimeLayers = nullptr;
}

static void copy_room_scalars_to_runner(Runner *runner, Room *room) {
  memset(runner->views, 0, sizeof(runner->views));
  memset(runner->defaultCameras, 0, sizeof(runner->defaultCameras));
  memset(runner->backgrounds, 0, sizeof(runner->backgrounds));
  runner->backgroundColor = room->backgroundColor;
  runner->drawBackgroundColor = room->drawBackgroundColor;
  runner->viewsEnabled = (room->flags & 1u) != 0;
  for (int i = 0; i < 8; i++) {
    runner->backgrounds[i].visible = room->backgrounds[i].enabled;
    runner->backgrounds[i].foreground = room->backgrounds[i].foreground;
    runner->backgrounds[i].backgroundIndex =
        room->backgrounds[i].backgroundDefinition;
    runner->backgrounds[i].x = (float)room->backgrounds[i].x;
    runner->backgrounds[i].y = (float)room->backgrounds[i].y;
    runner->backgrounds[i].tileX = room->backgrounds[i].tileX != 0;
    runner->backgrounds[i].tileY = room->backgrounds[i].tileY != 0;
    runner->backgrounds[i].speedX = (float)room->backgrounds[i].speedX;
    runner->backgrounds[i].speedY = (float)room->backgrounds[i].speedY;
    runner->backgrounds[i].xScale = 1.0f;
    runner->backgrounds[i].yScale = 1.0f;
    runner->backgrounds[i].stretch = room->backgrounds[i].stretch;
    runner->backgrounds[i].alpha = 1.0f;
  }
}

static void construct_runtime_layers(Runner *runner, Room *room) {
  runner->nextLayerDrawOrder = room->layerCount;
  uint32_t maxLayerId = 0;
  for (uint32_t i = 0; i < room->layerCount; i++) {
    RoomLayer *source = &room->layers[i];
    RuntimeLayer layer = {0};
    layer.id = source->id;
    layer.depth = source->depth;
    layer.drawOrder = i + 1;
    layer.visible = source->visible;
    layer.xOffset = source->xOffset;
    layer.yOffset = source->yOffset;
    layer.hSpeed = source->hSpeed;
    layer.vSpeed = source->vSpeed;
    layer.dynamic = false;
    layer.beginScript = -1;
    layer.endScript = -1;
    layer.shaderIndex = -1;
    arrput(runner->runtimeLayers, layer);
    if (source->id > maxLayerId)
      maxLayerId = source->id;
  }
  if (maxLayerId >= runner->nextLayerId)
    runner->nextLayerId = maxLayerId + 1;

  for (uint32_t i = 0; i < room->layerCount; i++) {
    RoomLayer *source = &room->layers[i];
    RuntimeLayer *layer = &runner->runtimeLayers[i];
    if (source->type == RoomLayerType_Tiles && source->tilesData != nullptr) {
      RuntimeLayerElement element = {0};
      element.id = Runner_getNextLayerId(runner);
      element.type = RuntimeLayerElementType_Tilemap;
      element.visible = true;
      element.alpha = 1.0f;
      element.blend = 0xFFFFFFu;
      element.tilemapData = source->tilesData;
      arrput(layer->elements, element);
    } else if (source->type == RoomLayerType_Assets &&
               source->assetsData != nullptr) {
      for (uint32_t j = 0; j < source->assetsData->legacyTileCount; j++) {
        RoomTile *tile = &source->assetsData->legacyTiles[j];
        RuntimeLayerElement element = {0};
        element.id = Runner_getNextLayerId(runner);
        element.type = RuntimeLayerElementType_Tile;
        element.visible = true;
        element.alpha = tile->alpha;
        element.blend = tile->color & 0xFFFFFFu;
        element.tileElement = tile;
        arrput(layer->elements, element);
      }
    }
  }
}

static void enter_room(TileFixture *fixture, int roomIndex) {
  Runner *runner = &fixture->runner;
  DataWin *dw = &fixture->dataWin;
  REQUIRE(runner->runtimeLayers == nullptr,
          "enter_room called while runtime layers are still active");
  REQUIRE(roomIndex >= 0 && roomIndex < (int)dw->room.count,
          "enter_room index outside fixture");
  Room *room = &dw->room.rooms[roomIndex];
  if (!room->payloadLoaded)
    DataWin_loadRoomPayload(dw, roomIndex);
  REQUIRE(room->payloadLoaded, "room %d payload failed to load", roomIndex);

  runner->currentRoom = room;
  runner->currentRoomIndex = roomIndex;
  runner->currentRoomOrderPosition = -1;
  for (uint32_t i = 0; i < dw->gen8.roomOrderCount; i++) {
    if (dw->gen8.roomOrder[i] == roomIndex)
      runner->currentRoomOrderPosition = (int32_t)i;
  }

  SavedRoomState *saved = &runner->savedRoomStates[roomIndex];
  if (room->persistent && saved->initialized) {
    memcpy(runner->views, saved->views, sizeof(runner->views));
    memcpy(runner->defaultCameras, saved->defaultCameras,
           sizeof(runner->defaultCameras));
    memcpy(runner->backgrounds, saved->backgrounds,
           sizeof(runner->backgrounds));
    runner->backgroundColor = saved->backgroundColor;
    runner->drawBackgroundColor = saved->drawBackgroundColor;
    runner->viewsEnabled = saved->viewsEnabled;
    runner->tileLayerMap = saved->tileLayerMap;
    saved->tileLayerMap = nullptr;
    runner->runtimeLayers = saved->runtimeLayers;
    saved->runtimeLayers = nullptr;
    return;
  }

  copy_room_scalars_to_runner(runner, room);
  construct_runtime_layers(runner, room);
}

static void leave_room(TileFixture *fixture) {
  Runner *runner = &fixture->runner;
  Room *room = runner->currentRoom;
  REQUIRE(room != nullptr, "leave_room called with no active room");
  int roomIndex = runner->currentRoomIndex;

  if (room->persistent) {
    Runner_makeRuntimeLayersTileDataSelfContained(runner->runtimeLayers);
    SavedRoomState *saved = &runner->savedRoomStates[roomIndex];
    saved->initialized = true;
    memcpy(saved->views, runner->views, sizeof(saved->views));
    memcpy(saved->defaultCameras, runner->defaultCameras,
           sizeof(saved->defaultCameras));
    memcpy(saved->backgrounds, runner->backgrounds, sizeof(saved->backgrounds));
    saved->backgroundColor = runner->backgroundColor;
    saved->drawBackgroundColor = runner->drawBackgroundColor;
    saved->viewsEnabled = runner->viewsEnabled;
    hmfree(saved->tileLayerMap);
    saved->tileLayerMap = runner->tileLayerMap;
    runner->tileLayerMap = nullptr;
    saved->runtimeLayers = runner->runtimeLayers;
    runner->runtimeLayers = nullptr;
  } else {
    free_active_runtime_layers(runner);
    hmfree(runner->tileLayerMap);
    runner->tileLayerMap = nullptr;
  }

  if (!room->eagerlyLoaded)
    DataWin_freeRoomPayload(room);
  runner->currentRoom = nullptr;
  runner->currentRoomIndex = -1;
  runner->currentRoomOrderPosition = -1;
}

static RuntimeLayerElement *find_element(RuntimeLayer *layers, uint32_t layerId,
                                         RuntimeLayerElementType type) {
  for (size_t i = 0; i < arrlenu(layers); i++) {
    if (layers[i].id != layerId)
      continue;
    for (size_t j = 0; j < arrlenu(layers[i].elements); j++) {
      if (layers[i].elements[j].type == type)
        return &layers[i].elements[j];
    }
  }
  return nullptr;
}

static SemanticSnapshot *capture_fixture(TileFixture *fixture) {
  CaptureInstancesError captureError = {0};
  CaptureRequest request = {0};
  request.captureLane = "test";
  request.artifactProvenance = "test_tilemap_persistent";
  request.engineCommit = "local";
  request.error = &captureError;
  SemanticSnapshot *snapshot =
      Runner_captureSemantic(&fixture->runner, &request);
  REQUIRE(snapshot != nullptr, "semantic capture failed: %s",
          captureError.message[0] != '\0' ? captureError.message
                                          : capture_semantic_last_error());
  return snapshot;
}

static bool restore_fixture(TileFixture *fixture, SemanticSnapshot *snapshot) {
  CaptureInstancesError error = {0};
  struct PreparedSemanticSnapshot *prepared = Runner_prepareSemanticInstall(
      &fixture->runner, snapshot, nullptr, &error);
  if (prepared == nullptr) {
    fprintf(stderr, "restore prepare failed: %s\n", error.message);
    failures++;
    return false;
  }
  Runner_teardownSemanticWorld(&fixture->runner, nullptr);
  InstallResult result =
      Runner_commitSemanticInstall(&fixture->runner, prepared, nullptr);
  if (result.code != INSTALL_RESULT_OK) {
    fprintf(stderr, "restore commit failed: %s\n", result.message);
    failures++;
    return false;
  }
  return true;
}

static bool expect_rebind_reject(TileFixture *fixture,
                                 SemanticSnapshot *snapshot) {
  SemanticSnapshot variant = *snapshot;
  VssnapRoom roomCopy = *snapshot->room;
  VssnapRoomRuntimeLayer layerCopy = snapshot->room->runtimeLayers[0];
  VssnapRoomElement *elements =
      (VssnapRoomElement *)malloc(layerCopy.elementCount * sizeof(*elements));
  REQUIRE(elements != nullptr, "rebind variant allocation failed");
  memcpy(elements, snapshot->room->runtimeLayers[0].elements,
         layerCopy.elementCount * sizeof(*elements));
  bool found = false;
  for (uint32_t i = 0; i < layerCopy.elementCount; i++) {
    if (elements[i].tilemapPresent) {
      elements[i].tilemap.rebind.roomIndex = 999;
      found = true;
    }
  }
  REQUIRE(found, "rebind variant lacks a tilemap element");
  layerCopy.elements = elements;
  VssnapRoomRuntimeLayer layers[1] = {layerCopy};
  roomCopy.runtimeLayers = layers;
  roomCopy.runtimeLayerCount = 1;
  variant.room = &roomCopy;

  CaptureInstancesError error = {0};
  struct PreparedSemanticSnapshot *prepared = Runner_prepareSemanticInstall(
      &fixture->runner, &variant, nullptr, &error);
  bool rejected = prepared == nullptr;
  if (prepared != nullptr)
    PreparedSemanticSnapshot_free(prepared);
  free(elements);
  EXPECT(rejected, "malformed tilemap rebind was silently accepted");
  if (!rejected)
    return false;
  EXPECT(strstr(error.message, "rebind") != nullptr,
         "malformed rebind rejection did not name rebind: %s", error.message);
  return rejected;
}

static VssnapRoomElement *
wire_find_current_element(SemanticSnapshot *snapshot,
                          RuntimeLayerElementType type) {
  for (uint32_t i = 0; i < snapshot->room->runtimeLayerCount; i++) {
    VssnapRoomRuntimeLayer *layer = &snapshot->room->runtimeLayers[i];
    for (uint32_t j = 0; j < layer->elementCount; j++) {
      if (layer->elements[j].type == (uint8_t)type)
        return &layer->elements[j];
    }
  }
  return nullptr;
}

static VssnapRoomElement *
wire_find_saved_element(SemanticSnapshot *snapshot, uint32_t roomIndex,
                        RuntimeLayerElementType type) {
  for (uint32_t r = 0; r < snapshot->room->savedRoomCount; r++) {
    VssnapRoomSavedState *saved = &snapshot->room->savedRooms[r];
    if (saved->roomIndex != roomIndex)
      continue;
    for (uint32_t i = 0; i < saved->runtimeLayerCount; i++) {
      VssnapRoomRuntimeLayer *layer = &saved->runtimeLayers[i];
      for (uint32_t j = 0; j < layer->elementCount; j++) {
        if (layer->elements[j].type == (uint8_t)type)
          return &layer->elements[j];
      }
    }
  }
  return nullptr;
}

static void mutate_tilemap(VMContext *vm, int32_t elementId, uint32_t cell,
                           int32_t x, int32_t y) {
  RValue args[4] = {RValue_makeInt32(elementId),
                    RValue_makeInt32((int32_t)cell), RValue_makeInt32(x),
                    RValue_makeInt32(y)};
  VMTest_builtin_tilemap_set(vm, args, 4);
}

static void mutate_tilemap_at_pixel(VMContext *vm, int32_t elementId,
                                    uint32_t cell, int32_t x, int32_t y) {
  RValue args[4] = {RValue_makeInt32(elementId),
                    RValue_makeInt32((int32_t)cell), RValue_makeInt32(x),
                    RValue_makeInt32(y)};
  VMTest_builtin_tilemap_set_at_pixel(vm, args, 4);
}

static void mutate_legacy_tile(VMContext *vm, int32_t elementId, int32_t x,
                               int32_t y) {
  RValue args[2] = {RValue_makeInt32(elementId), RValue_makeInt32(x)};
  VMTest_builtin_layer_tile_x(vm, args, 2);
  args[1] = RValue_makeInt32(y);
  VMTest_builtin_layer_tile_y(vm, args, 2);
}

static void run_borrowed_tilemap_choreography(TileFixture *fixture) {
  RuntimeLayerElement *element = find_element(
      fixture->runner.runtimeLayers, 1100, RuntimeLayerElementType_Tilemap);
  REQUIRE(element != nullptr, "room0 tilemap runtime element missing");
  REQUIRE(!element->tilemapDataOwned, "fixture tilemap did not start borrowed");
  RoomLayerTilesData *donor = fixture->rooms[0].layers[0].tilesData;
  REQUIRE(donor != nullptr && donor->tileData != nullptr,
          "room0 donor tilemap cells missing");
  int32_t elementId = (int32_t)element->id;

  mutate_tilemap(&fixture->vm, elementId, 77, 0, 0);
  mutate_tilemap_at_pixel(&fixture->vm, elementId, 78, 17, 17);
  EXPECT(element->tilemapData->tileData[0] == 77 &&
             element->tilemapData->tileData[3] == 78,
         "tilemap mutations did not land in live cells: %u,%u",
         element->tilemapData->tileData[0], element->tilemapData->tileData[3]);
  EXPECT(donor->tileData[0] == 10 && donor->tileData[3] == 13,
         "borrowed tilemap mutation reached donor cells: %u,%u",
         donor->tileData[0], donor->tileData[3]);
  EXPECT(element->tilemapDataOwned, "tilemap COW did not mark payload owned");

  SemanticSnapshot *snapshot = capture_fixture(fixture);
  VssnapRoomElement *wire =
      wire_find_current_element(snapshot, RuntimeLayerElementType_Tilemap);
  REQUIRE(wire != nullptr && wire->tilemapPresent,
          "wire tilemap element missing");
  EXPECT(wire->tilemap.tileData[0] == 77 && wire->tilemap.tileData[3] == 78,
         "wire tilemap cells mismatch: %u,%u", wire->tilemap.tileData[0],
         wire->tilemap.tileData[3]);
  if (!restore_fixture(fixture, snapshot)) {
    SemanticSnapshot_free(snapshot);
    return;
  }

  element = find_element(fixture->runner.runtimeLayers, 1100,
                         RuntimeLayerElementType_Tilemap);
  REQUIRE(element != nullptr && element->tilemapData != nullptr,
          "restored tilemap runtime element missing");
  EXPECT(element->tilemapData->tileData[0] == 77 &&
             element->tilemapData->tileData[3] == 78,
         "restored tilemap cells mismatch: %u,%u",
         element->tilemapData->tileData[0], element->tilemapData->tileData[3]);
  leave_room(fixture);
  enter_room(fixture, 0);
  element = find_element(fixture->runner.runtimeLayers, 1100,
                         RuntimeLayerElementType_Tilemap);
  REQUIRE(element != nullptr && element->tilemapData != nullptr,
          "re-entered tilemap runtime element missing");
  EXPECT(element->tilemapData->tileData[0] == 10 &&
             element->tilemapData->tileData[1] == 11 &&
             element->tilemapData->tileData[2] == 12 &&
             element->tilemapData->tileData[3] == 13,
         "non-persistent room did not re-enter with pristine donor cells: "
         "%u,%u,%u,%u",
         element->tilemapData->tileData[0], element->tilemapData->tileData[1],
         element->tilemapData->tileData[2], element->tilemapData->tileData[3]);
  SemanticSnapshot_free(snapshot);
}

static void run_borrowed_legacy_tile_choreography(TileFixture *fixture) {
  RuntimeLayerElement *element = find_element(
      fixture->runner.runtimeLayers, 1200, RuntimeLayerElementType_Tile);
  REQUIRE(element != nullptr, "room0 legacy tile runtime element missing");
  REQUIRE(!element->tileElementOwned,
          "fixture legacy tile did not start borrowed");
  RoomTile *donor = &fixture->rooms[0].layers[1].assetsData->legacyTiles[0];
  int32_t elementId = (int32_t)element->id;

  mutate_legacy_tile(&fixture->vm, elementId, 111, 222);
  EXPECT(element->tileElement->x == 111 && element->tileElement->y == 222,
         "legacy tile mutation did not land in live tile: %d,%d",
         element->tileElement->x, element->tileElement->y);
  EXPECT(donor->x == 32 && donor->y == 64,
         "borrowed legacy tile mutation reached donor tile: %d,%d", donor->x,
         donor->y);
  EXPECT(element->tileElementOwned,
         "legacy tile COW did not mark payload owned");

  SemanticSnapshot *snapshot = capture_fixture(fixture);
  VssnapRoomElement *wire =
      wire_find_current_element(snapshot, RuntimeLayerElementType_Tile);
  REQUIRE(wire != nullptr && wire->tilePresent, "wire legacy tile missing");
  EXPECT(wire->tile.x == 111 && wire->tile.y == 222,
         "wire legacy tile coordinates mismatch: %d,%d", wire->tile.x,
         wire->tile.y);
  if (!restore_fixture(fixture, snapshot)) {
    SemanticSnapshot_free(snapshot);
    return;
  }

  element = find_element(fixture->runner.runtimeLayers, 1200,
                         RuntimeLayerElementType_Tile);
  REQUIRE(element != nullptr && element->tileElement != nullptr,
          "restored legacy tile runtime element missing");
  EXPECT(element->tileElement->x == 111 && element->tileElement->y == 222,
         "restored legacy tile coordinates mismatch: %d,%d",
         element->tileElement->x, element->tileElement->y);
  EXPECT(donor->x == 32 && donor->y == 64,
         "donor legacy tile changed across restore: %d,%d", donor->x, donor->y);
  SemanticSnapshot_free(snapshot);
}

static void run_persistent_inactive_choreography(TileFixture *fixture) {
  leave_room(fixture);
  enter_room(fixture, 1);
  RuntimeLayerElement *element = find_element(
      fixture->runner.runtimeLayers, 2100, RuntimeLayerElementType_Tilemap);
  REQUIRE(element != nullptr, "persistent tilemap runtime element missing");
  int32_t elementId = (int32_t)element->id;
  mutate_tilemap(&fixture->vm, elementId, 88, 0, 0);
  EXPECT(element->tilemapData->tileData[0] == 88,
         "persistent pre-leave mutation missing: %u",
         element->tilemapData->tileData[0]);

  leave_room(fixture);
  EXPECT(!fixture->rooms[1].payloadLoaded,
         "persistent donor payload was not lazily unloaded");
  enter_room(fixture, 2);
  SemanticSnapshot *snapshot = capture_fixture(fixture);
  VssnapRoomElement *wire =
      wire_find_saved_element(snapshot, 1, RuntimeLayerElementType_Tilemap);
  REQUIRE(wire != nullptr && wire->tilemapPresent,
          "inactive saved tilemap missing from wire");
  EXPECT(wire->tilemap.tileData[0] == 88,
         "inactive saved tilemap cell mismatch: %u", wire->tilemap.tileData[0]);

  leave_room(fixture);
  enter_room(fixture, 1);
  element = find_element(fixture->runner.runtimeLayers, 2100,
                         RuntimeLayerElementType_Tilemap);
  REQUIRE(element != nullptr, "persistent tilemap missing after re-enter");
  mutate_tilemap(&fixture->vm, elementId, 99, 1, 1);
  EXPECT(element->tilemapData->tileData[3] == 99,
         "post-reenter mutation missing: %u",
         element->tilemapData->tileData[3]);

  if (!restore_fixture(fixture, snapshot)) {
    SemanticSnapshot_free(snapshot);
    return;
  }
  EXPECT(fixture->runner.currentRoomIndex == 2,
         "inactive snapshot did not restore current room 2 (got %d)",
         fixture->runner.currentRoomIndex);
  leave_room(fixture);
  enter_room(fixture, 1);
  element = find_element(fixture->runner.runtimeLayers, 2100,
                         RuntimeLayerElementType_Tilemap);
  REQUIRE(element != nullptr && element->tilemapData != nullptr,
          "persistent tilemap missing after inactive restore");
  EXPECT(element->tilemapData->tileData[0] == 88,
         "frame-N inactive tilemap cell did not survive: %u",
         element->tilemapData->tileData[0]);
  EXPECT(element->tilemapData->tileData[3] == 23,
         "post-snapshot mutation survived inactive restore: %u",
         element->tilemapData->tileData[3]);
  SemanticSnapshot_free(snapshot);
}

int main(void) {
  TileFixture fixture;
  fixture_init(&fixture);

  enter_room(&fixture, 0);
  run_borrowed_tilemap_choreography(&fixture);
  run_borrowed_legacy_tile_choreography(&fixture);
  run_persistent_inactive_choreography(&fixture);

  leave_room(&fixture);
  enter_room(&fixture, 0);
  SemanticSnapshot *snapshot = capture_fixture(&fixture);
  expect_rebind_reject(&fixture, snapshot);
  SemanticSnapshot_free(snapshot);

  Runner_teardownSemanticWorld(&fixture.runner, nullptr);
  if (fixture.lazyFile != nullptr)
    fclose(fixture.lazyFile);
  free(fixture.blobCopy);
  free(fixture.runner.instancesByObject);
  free(fixture.runner.instancesByExactObject);
  free(fixture.runner.keyboard);
  free(fixture.runner.mouse);
  free(fixture.runner.gamepads);

  if (failures != 0) {
    fprintf(stderr, "FAIL test_tilemap_persistent (%d failures)\n", failures);
    return 1;
  }
  printf("PASS test_tilemap_persistent (4 tile persistence choreographies)\n");
  return 0;
}
