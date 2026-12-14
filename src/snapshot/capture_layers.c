#include "snapshot/capture_layers.h"

#include "runner.h"
#include "instance.h"
#include "snapshot/capture_common.h"
#include "stb_ds.h"

#include <stdlib.h>
#include <string.h>

typedef char capture_layers_view_count_check[(MAX_VIEWS == VSSNAP_ROOM_VIEW_COUNT) ? 1 : -1];
typedef char capture_layers_default_camera_count_check[(MAX_DEFAULT_ROOM_CAMERAS == VSSNAP_ROOM_DEFAULT_CAMERA_COUNT) ? 1 : -1];
typedef char capture_layers_user_camera_count_check[(MAX_USER_CAMERAS == VSSNAP_ROOM_USER_CAMERA_COUNT) ? 1 : -1];

static void capture_layers_copy_view(const RuntimeView* src, VssnapRoomView* out) {
    out->enabled = src->enabled ? 1 : 0;
    out->portX = src->portX;
    out->portY = src->portY;
    out->portWidth = src->portWidth;
    out->portHeight = src->portHeight;
    out->cameraId = src->cameraId;
    out->surfaceId = src->surfaceId;
}

static void capture_layers_copy_camera(const GMLCamera* src, VssnapRoomCamera* out) {
    out->allocated = src->allocated ? 1 : 0;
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
    memcpy(out->viewMatrix, src->viewMatrix.m, sizeof(out->viewMatrix));
    memcpy(out->projectionMatrix, src->projectionMatrix.m, sizeof(out->projectionMatrix));
}

static void capture_layers_copy_background(const RuntimeBackground* src, VssnapRoomBackground* out) {
    out->visible = src->visible ? 1 : 0;
    out->foreground = src->foreground ? 1 : 0;
    out->backgroundIndex = src->backgroundIndex;
    out->x = src->x;
    out->y = src->y;
    out->tileX = src->tileX ? 1 : 0;
    out->tileY = src->tileY ? 1 : 0;
    out->speedX = src->speedX;
    out->speedY = src->speedY;
    out->xScale = src->xScale;
    out->yScale = src->yScale;
    out->stretch = src->stretch ? 1 : 0;
    out->alpha = src->alpha;
}

static void capture_layers_copy_background_element(const RuntimeBackgroundElement* src,
                                                   VssnapRoomBackgroundElement* out) {
    out->spriteIndex = src->spriteIndex;
    out->visible = src->visible ? 1 : 0;
    out->hTiled = src->hTiled ? 1 : 0;
    out->vTiled = src->vTiled ? 1 : 0;
    out->stretch = src->stretch ? 1 : 0;
    out->xScale = src->xScale;
    out->yScale = src->yScale;
    out->blend = src->blend;
    out->alpha = src->alpha;
    out->xOffset = src->xOffset;
    out->yOffset = src->yOffset;
    out->imageIndex = src->imageIndex;
}

static void capture_layers_copy_tile(const RoomTile* src, VssnapRoomTile* out) {
    out->x = src->x;
    out->y = src->y;
    out->useSpriteDefinition = src->useSpriteDefinition ? 1 : 0;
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

static int capture_layers_compare_tile_layer(const void* lhs, const void* rhs) {
    const VssnapRoomTileLayer* a = (const VssnapRoomTileLayer*)lhs;
    const VssnapRoomTileLayer* b = (const VssnapRoomTileLayer*)rhs;
    if (a->depth < b->depth) return -1;
    if (a->depth > b->depth) return 1;
    return 0;
}

static bool capture_layers_fill_tile_layers(TileLayerMapEntry* map, uint32_t* outCount,
                                            VssnapRoomTileLayer** outLayers,
                                            CaptureInstancesError* error) {
    size_t count = map == nullptr ? 0 : (size_t)hmlen(map);
    if (count > UINT32_MAX) {
        return capture_common_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
            "tileLayerMap count exceeds uint32 wire range");
    }
    *outCount = (uint32_t)count;
    *outLayers = nullptr;
    if (count == 0) return true;
    VssnapRoomTileLayer* layers = (VssnapRoomTileLayer*)calloc(count, sizeof(*layers));
    if (layers == nullptr) {
        return capture_common_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
            "tileLayerMap allocation failed");
    }
    for (size_t i = 0; i < count; i++) {
        layers[i].depth = map[i].key;
        layers[i].visible = map[i].value.visible ? 1 : 0;
        layers[i].offsetX = map[i].value.offsetX;
        layers[i].offsetY = map[i].value.offsetY;
    }
    qsort(layers, count, sizeof(*layers), capture_layers_compare_tile_layer);
    *outLayers = layers;
    return true;
}

static bool capture_layers_find_parsed_layer(Runner* runner, int32_t roomIndex, uint32_t layerId,
                                             RoomLayer** outLayer, CaptureInstancesError* error) {
    if (runner->dataWin == nullptr || roomIndex < 0 || (uint32_t)roomIndex >= runner->dataWin->room.count) {
        return capture_common_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
            "borrowed room layer payload roomIndex %d outside ROOM chunk", roomIndex);
    }
    Room* room = &runner->dataWin->room.rooms[roomIndex];
    if (!room->payloadLoaded && runner->dataWin->lazyLoadRooms && runner->dataWin->lazyLoadFile != nullptr) {
        // Rebinding borrowed immutable payloads (notably RuntimeSpriteElement.name)
        // requires the parsed layer table. Room payloads are a reloadable cache;
        // use the engine's lazy loader rather than reading or trusting borrowed memory.
        DataWin_loadRoomPayload(runner->dataWin, roomIndex);
    }
    if (!room->payloadLoaded || room->layers == nullptr) {
        return capture_common_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
            "borrowed room layer payload for room %d is not loaded", roomIndex);
    }
    for (uint32_t i = 0; i < room->layerCount; i++) {
        if (room->layers[i].id == layerId) {
            *outLayer = &room->layers[i];
            return true;
        }
    }
    return capture_common_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
        "borrowed room layer payload layer id %u not found in room %d", layerId, roomIndex);
}

static bool capture_layers_rebind_tile(Runner* runner, int32_t roomIndex, uint32_t layerId,
                                       const RoomTile* tile, VssnapRoomRebind* out,
                                       CaptureInstancesError* error) {
    RoomLayer* layer = nullptr;
    if (!capture_layers_find_parsed_layer(runner, roomIndex, layerId, &layer, error)) return false;
    if (layer->assetsData != nullptr) {
        for (uint32_t i = 0; i < layer->assetsData->legacyTileCount; i++) {
            if (&layer->assetsData->legacyTiles[i] == tile) {
                out->present = 1;
                out->roomIndex = roomIndex;
                out->layerId = layerId;
                out->elementIndex = i;
                return true;
            }
        }
    }
    return capture_common_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
        "borrowed tileElement %p not found in room %d layer %u legacyTiles", (const void*)tile, roomIndex, layerId);
}

static bool capture_layers_rebind_tilemap(Runner* runner, int32_t roomIndex, uint32_t layerId,
                                          const RoomLayerTilesData* tilemap, VssnapRoomRebind* out,
                                          CaptureInstancesError* error) {
    RoomLayer* layer = nullptr;
    if (!capture_layers_find_parsed_layer(runner, roomIndex, layerId, &layer, error)) return false;
    if (layer->tilesData == tilemap) {
        out->present = 1;
        out->roomIndex = roomIndex;
        out->layerId = layerId;
        out->elementIndex = 0;
        return true;
    }
    return capture_common_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
        "borrowed tilemapData %p is not room %d layer %u tilesData", (const void*)tilemap, roomIndex, layerId);
}

static bool capture_layers_rebind_sprite_name(Runner* runner, int32_t roomIndex, uint32_t layerId,
                                              const char* name, VssnapRoomRebind* out,
                                              CaptureInstancesError* error) {
    RoomLayer* layer = nullptr;
    if (!capture_layers_find_parsed_layer(runner, roomIndex, layerId, &layer, error)) return false;
    if (layer->assetsData != nullptr) {
        for (uint32_t i = 0; i < layer->assetsData->spriteCount; i++) {
            if (layer->assetsData->sprites[i].name == name) {
                out->present = 1;
                out->roomIndex = roomIndex;
                out->layerId = layerId;
                out->elementIndex = i;
                return true;
            }
        }
    }
    return capture_common_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
        "RuntimeSpriteElement.name %p not found in room %d layer %u sprites", (const void*)name, roomIndex, layerId);
}

static bool capture_layers_instance_live_in_array(Instance** instances, int32_t instanceId) {
    for (size_t i = 0; i < (size_t)arrlen(instances); i++) {
        Instance* instance = instances[i];
        if (instance != nullptr && instance->instanceId == (uint32_t)instanceId && !instance->destroyed) return true;
    }
    return false;
}

static bool capture_layers_instance_live(Runner* runner, int32_t instanceId) {
    if (capture_layers_instance_live_in_array(runner->instances, instanceId)) return true;
    if (runner->savedRoomStates != nullptr && runner->dataWin != nullptr) {
        for (uint32_t room = 0; room < runner->dataWin->room.count; room++) {
            if (capture_layers_instance_live_in_array(runner->savedRoomStates[room].instances, instanceId)) return true;
        }
    }
    return false;
}

static bool capture_layers_fill_tilemap(Runner* runner, int32_t roomIndex, uint32_t layerId,
                                        const RoomLayerTilesData* src, bool ownedCopy,
                                        VssnapRoomTilemapData* out, CaptureInstancesError* error) {
    if (ownedCopy) {
        // Persistent-room copies are self-contained. The rebind remains the
        // semantic parsed-room/layer identity needed by restore, but capture must
        // not require (or dereference) the possibly-unloaded payload to prove it.
        out->rebind.present = 1;
        out->rebind.roomIndex = roomIndex;
        out->rebind.layerId = layerId;
        out->rebind.elementIndex = 0;
    } else if (!capture_layers_rebind_tilemap(runner, roomIndex, layerId, src, &out->rebind, error)) {
        return false;
    }
    out->backgroundIndex = src->backgroundIndex;
    out->tilesX = src->tilesX;
    out->tilesY = src->tilesY;
    uint64_t cellCount = (uint64_t)src->tilesX * (uint64_t)src->tilesY;
    if (cellCount > SIZE_MAX / sizeof(uint32_t)) {
        return capture_common_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
            "tilemapData cell count exceeds host range");
    }
    out->cellCount = cellCount;
    if (cellCount == 0) {
        // Zero-dimension tilemaps are genuine authored state: GameMaker serializes
        // an empty tile layer with no assigned tileset as tilesX/tilesY zero with
        // no cells (verified against donor data.win bytes: backgroundIndex -1,
        // both dimensions zero, systemic across many rooms). The original runner
        // carries such elements harmlessly, so capture must preserve them exactly
        // rather than fail as if the runtime were inconsistent.
        out->tileData = nullptr;
        return true;
    }
    if (src->tileData == nullptr) {
        return capture_common_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
            "tilemapData has null tileData cells");
    }
    out->tileData = (uint32_t*)malloc((size_t)cellCount * sizeof(uint32_t));
    if (out->tileData == nullptr) {
        return capture_common_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
            "tilemapData allocation failed");
    }
    memcpy(out->tileData, src->tileData, (size_t)cellCount * sizeof(uint32_t));
    return true;
}

static bool capture_layers_fill_element(Runner* runner, int32_t roomIndex, uint32_t layerId,
                                        const RuntimeLayerElement* src, VssnapRoomElement* out,
                                        CaptureInstancesError* error) {
    out->id = src->id;
    out->type = (uint8_t)src->type;
    out->visible = src->visible ? 1 : 0;
    out->alpha = src->alpha;
    out->blend = src->blend;

    bool mismatchedPayload = false;
    switch (src->type) {
        case RuntimeLayerElementType_Background:
            if (src->backgroundElement == nullptr || src->spriteElement != nullptr || src->tileElement != nullptr ||
                src->tilemapData != nullptr) mismatchedPayload = true;
            else {
                out->backgroundPresent = 1;
                capture_layers_copy_background_element(src->backgroundElement, &out->background);
            }
            break;
        case RuntimeLayerElementType_Instance:
            if (src->backgroundElement != nullptr || src->spriteElement != nullptr || src->tileElement != nullptr ||
                src->tilemapData != nullptr) mismatchedPayload = true;
            else {
                out->instanceId = src->instanceId;
                out->instanceLive = capture_layers_instance_live(runner, src->instanceId) ? 1 : 0;
            }
            break;
        case RuntimeLayerElementType_Sprite:
            if (src->spriteElement == nullptr || src->backgroundElement != nullptr || src->tileElement != nullptr ||
                src->tilemapData != nullptr) mismatchedPayload = true;
            else {
                out->spritePresent = 1;
                const RuntimeSpriteElement* sprite = src->spriteElement;
                out->sprite.spriteIndex = sprite->spriteIndex;
                out->sprite.x = sprite->x;
                out->sprite.y = sprite->y;
                out->sprite.scaleX = sprite->scaleX;
                out->sprite.scaleY = sprite->scaleY;
                out->sprite.color = sprite->color;
                out->sprite.animationSpeed = sprite->animationSpeed;
                out->sprite.animationSpeedType = sprite->animationSpeedType;
                out->sprite.frameIndex = sprite->frameIndex;
                out->sprite.rotation = sprite->rotation;
                if (sprite->name == nullptr) {
                    out->sprite.nameKind = VSSNAP_ROOM_SPRITE_NAME_NULL;
                } else {
                    out->sprite.nameKind = VSSNAP_ROOM_SPRITE_NAME_BORROWED;
                    if (!capture_layers_rebind_sprite_name(runner, roomIndex, layerId, sprite->name,
                        &out->sprite.nameRebind, error)) return false;
                }
            }
            break;
        case RuntimeLayerElementType_Tile:
            if (src->tileElement == nullptr || src->backgroundElement != nullptr || src->spriteElement != nullptr ||
                src->tilemapData != nullptr) mismatchedPayload = true;
            else {
                out->tilePresent = 1;
                /* Provenance tri-state: borrowed parsed storage (0) vs owned
                 * layer_tile_create dynamic tile (1) vs owned persist-time deep
                 * copy of parsed storage (2). dynamic without owned is a shape
                 * the runtime never produces (layer_tile_create allocates), so
                 * it is an inconsistent-state hard-fail, not a silent borrow. */
                if (src->tileElementDynamic && !src->tileElementOwned) {
                    return capture_common_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                        "dynamic tile element is not owned");
                }
                out->tileProvenance = !src->tileElementOwned ? VSSNAP_ROOM_TILE_PROVENANCE_BORROWED_PARSED :
                    (src->tileElementDynamic ? VSSNAP_ROOM_TILE_PROVENANCE_OWNED_DYNAMIC :
                        VSSNAP_ROOM_TILE_PROVENANCE_OWNED_PERSISTED_PARSED);
                // Validate/rebind borrowed storage before copying it. Reordering
                // these operations is load-bearing: a borrowed pointer may belong
                // to a lazily-unloaded payload, so copying first is a UAF.
                if (!src->tileElementOwned &&
                    !capture_layers_rebind_tile(runner, roomIndex, layerId, src->tileElement,
                        &out->tileRebind, error)) return false;
                capture_layers_copy_tile(src->tileElement, &out->tile);
            }
            break;
        case RuntimeLayerElementType_Tilemap:
            if (src->tilemapData == nullptr || src->backgroundElement != nullptr || src->spriteElement != nullptr ||
                src->tileElement != nullptr) mismatchedPayload = true;
            else {
                out->tilemapPresent = 1;
                if (!capture_layers_fill_tilemap(runner, roomIndex, layerId, src->tilemapData,
                    src->tilemapDataOwned, &out->tilemap, error)) return false;
            }
            break;
        default:
            return capture_common_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                "unsupported RuntimeLayerElementType %d", (int)src->type);
    }
    if (mismatchedPayload) {
        return capture_common_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
            "runtime layer element type %d has inconsistent payload pointers", (int)src->type);
    }
    return true;
}

static bool capture_layers_fill_runtime_layer(Runner* runner, int32_t roomIndex,
                                              const RuntimeLayer* src, VssnapRoomRuntimeLayer* out,
                                              CaptureInstancesError* error) {
    out->id = src->id;
    out->depth = src->depth;
    out->drawOrder = src->drawOrder;
    out->automaticDepth = src->automaticDepth ? 1 : 0;
    out->visible = src->visible ? 1 : 0;
    out->xOffset = src->xOffset;
    out->yOffset = src->yOffset;
    out->hSpeed = src->hSpeed;
    out->vSpeed = src->vSpeed;
    out->dynamic = src->dynamic ? 1 : 0;
    if (src->dynamicName != nullptr) {
        out->dynamicName = capture_common_copy_string(src->dynamicName, &out->dynamicNameLength);
        if (out->dynamicName == nullptr) {
            return capture_common_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
                "runtime layer dynamicName allocation failed");
        }
    }
    out->beginScript = src->beginScript;
    out->endScript = src->endScript;
    out->shaderIndex = src->shaderIndex;
    size_t count = (size_t)arrlen(src->elements);
    if (count > UINT32_MAX) {
        return capture_common_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
            "runtime layer element count exceeds uint32 wire range");
    }
    out->elementCount = (uint32_t)count;
    if (count != 0) {
        out->elements = (VssnapRoomElement*)calloc(count, sizeof(*out->elements));
        if (out->elements == nullptr) {
            return capture_common_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
                "runtime layer element allocation failed");
        }
    }
    for (uint32_t i = 0; i < out->elementCount; i++) {
        if (!capture_layers_fill_element(runner, roomIndex, src->id, &src->elements[i],
            &out->elements[i], error)) return false;
    }
    return true;
}

static bool capture_layers_fill_runtime_layers(Runner* runner, int32_t roomIndex,
                                               RuntimeLayer* source, uint32_t* outCount,
                                               VssnapRoomRuntimeLayer** outLayers,
                                               CaptureInstancesError* error) {
    size_t count = (size_t)arrlen(source);
    if (count > UINT32_MAX) {
        return capture_common_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
            "runtime layer count exceeds uint32 wire range");
    }
    *outCount = (uint32_t)count;
    *outLayers = nullptr;
    if (count == 0) return true;
    VssnapRoomRuntimeLayer* layers = (VssnapRoomRuntimeLayer*)calloc(count, sizeof(*layers));
    if (layers == nullptr) {
        return capture_common_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
            "runtime layer allocation failed");
    }
    *outLayers = layers;
    for (uint32_t i = 0; i < *outCount; i++) {
        if (!capture_layers_fill_runtime_layer(runner, roomIndex, &source[i], &layers[i], error)) return false;
    }
    return true;
}

static void capture_layers_copy_fixed_visual(const RuntimeView views[MAX_VIEWS],
                                             const RuntimeBackground backgrounds[8],
                                             const GMLCamera cameras[MAX_DEFAULT_ROOM_CAMERAS],
                                             VssnapRoomView outViews[VSSNAP_ROOM_VIEW_COUNT],
                                             VssnapRoomBackground outBackgrounds[VSSNAP_ROOM_BACKGROUND_COUNT],
                                             VssnapRoomCamera outCameras[VSSNAP_ROOM_DEFAULT_CAMERA_COUNT]) {
    for (size_t i = 0; i < MAX_VIEWS; i++) capture_layers_copy_view(&views[i], &outViews[i]);
    for (size_t i = 0; i < 8; i++) capture_layers_copy_background(&backgrounds[i], &outBackgrounds[i]);
    for (size_t i = 0; i < MAX_DEFAULT_ROOM_CAMERAS; i++) capture_layers_copy_camera(&cameras[i], &outCameras[i]);
}

static bool capture_layers_fill_saved_states(Runner* runner, GraphEncoder* encoder, VssnapRoom* room,
                                             CaptureInstancesError* error) {
    if (runner->savedRoomStates == nullptr) {
        room->savedRoomCount = 0;
        return true;
    }
    if (runner->dataWin == nullptr) {
        return capture_common_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
            "savedRoomStates present without dataWin room bounds");
    }
    uint32_t initialized = 0;
    for (uint32_t roomIndex = 0; roomIndex < runner->dataWin->room.count; roomIndex++) {
        if (!runner->savedRoomStates[roomIndex].initialized) continue;
        /* Room persistence is mutable sim state (room_persistent). A saved
         * state therefore remains observable even when the room's current
         * persistence flag is false: the flag can be changed again before a
         * later entry decides whether the saved state is consumed. Capture the
         * initialized slot instead of treating the donor-valid shape as an
         * invariant violation. */
        initialized++;
    }
    room->savedRoomCount = initialized;
    if (initialized == 0) return true;
    room->savedRooms = (VssnapRoomSavedState*)calloc(initialized, sizeof(*room->savedRooms));
    if (room->savedRooms == nullptr) {
        return capture_common_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
            "saved room allocation failed");
    }
    uint32_t outIndex = 0;
    for (uint32_t roomIndex = 0; roomIndex < runner->dataWin->room.count; roomIndex++) {
        const SavedRoomState* src = &runner->savedRoomStates[roomIndex];
        if (!src->initialized) continue;
        VssnapRoomSavedState* out = &room->savedRooms[outIndex++];
        out->roomIndex = roomIndex;
        out->backgroundColor = src->backgroundColor;
        out->drawBackgroundColor = src->drawBackgroundColor ? 1 : 0;
        out->viewsEnabled = src->viewsEnabled ? 1 : 0;
        if (!capture_layers_fill_tile_layers(src->tileLayerMap, &out->tileLayerCount,
            &out->tileLayers, error)) return false;
        capture_layers_copy_fixed_visual(src->views, src->backgrounds, src->defaultCameras,
            out->views, out->backgrounds, out->defaultCameras);
        if (!capture_layers_fill_runtime_layers(runner, (int32_t)roomIndex, src->runtimeLayers,
            &out->runtimeLayerCount, &out->runtimeLayers, error)) return false;
        size_t instanceCount = (size_t)arrlen(src->instances);
        if (instanceCount > UINT32_MAX) {
            return capture_common_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
                "saved room instance count exceeds uint32 wire range");
        }
        out->instanceCount = (uint32_t)instanceCount;
        if (out->instanceCount != 0) {
            out->instances = (VssnapGraphRef*)calloc(out->instanceCount, sizeof(*out->instances));
            if (out->instances == nullptr) {
                return capture_common_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
                    "saved room instance ref allocation failed");
            }
            for (uint32_t i = 0; i < out->instanceCount; i++) {
                if (!GraphEncoder_encodeInstanceRef(encoder, src->instances[i], &out->instances[i])) {
                    return capture_common_error(error, CAPTURE_INSTANCES_ERROR_GRAPH,
                        "saved room instance graph encode failed: %s", GraphEncoder_error(encoder));
                }
            }
        }
    }
    return true;
}

static bool capture_layers_validate_original_room_meta(Runner* runner, CaptureInstancesError* error) {
    if (runner->dataWin == nullptr || !runner->dataWin->hasOriginalRoomMeta) return true;
    DataWin* dataWin = runner->dataWin;
    for (uint32_t i = 0; i < dataWin->room.count; i++) {
        Room* room = &dataWin->room.rooms[i];
        if (!room->present) continue;
        if (room->width != room->originalWidth) {
            return capture_common_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                "unsupported mutation room_width in donor room %u (%u != original %u)",
                i, room->width, room->originalWidth);
        }
        if (room->height != room->originalHeight) {
            return capture_common_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                "unsupported mutation room_height in donor room %u (%u != original %u)",
                i, room->height, room->originalHeight);
        }
        if (room->persistent != room->originalPersistent) {
            return capture_common_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                "unsupported mutation room_persistent in donor room %u (%d != original %d)",
                i, room->persistent ? 1 : 0, room->originalPersistent ? 1 : 0);
        }
    }
    return true;
}

bool capture_layers(Runner* runner, GraphEncoder* encoder,
                    uint8_t** outRoomBytes, size_t* outRoomLen,
                    CaptureInstancesError* error) {
    if (outRoomBytes == nullptr || outRoomLen == nullptr) {
        return capture_common_error(error, CAPTURE_INSTANCES_ERROR_INVALID_ARGUMENT, "ROOM output arguments are null");
    }
    *outRoomBytes = nullptr;
    *outRoomLen = 0;
    if (runner == nullptr || encoder == nullptr) {
        return capture_common_error(error, CAPTURE_INSTANCES_ERROR_INVALID_ARGUMENT, "ROOM runner/encoder is null");
    }
    if (!capture_layers_validate_original_room_meta(runner, error)) return false;

    VssnapRoom* room = (VssnapRoom*)calloc(1, sizeof(*room));
    if (room == nullptr) {
        return capture_common_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY, "ROOM allocation failed");
    }
    room->currentRoomIndex = runner->currentRoomIndex;
    room->currentRoomOrderPosition = runner->currentRoomOrderPosition;
    room->backgroundColor = runner->backgroundColor;
    room->drawBackgroundColor = runner->drawBackgroundColor ? 1 : 0;
    room->viewsEnabled = runner->viewsEnabled ? 1 : 0;
    room->nextLayerId = runner->nextLayerId;
    room->nextLayerDrawOrder = runner->nextLayerDrawOrder;

    bool ok = capture_layers_fill_tile_layers(runner->tileLayerMap, &room->tileLayerCount,
        &room->tileLayers, error);
    if (ok) {
        capture_layers_copy_fixed_visual(runner->views, runner->backgrounds, runner->defaultCameras,
            room->views, room->backgrounds, room->defaultCameras);
        for (size_t i = 0; i < MAX_USER_CAMERAS; i++) {
            capture_layers_copy_camera(&runner->userCameras[i], &room->userCameras[i]);
        }
        capture_layers_copy_camera(&runner->surfaceCamera, &room->surfaceCamera);
        capture_layers_copy_camera(&runner->guiCamera, &room->guiCamera);
        ok = capture_layers_fill_runtime_layers(runner, runner->currentRoomIndex, runner->runtimeLayers,
            &room->runtimeLayerCount, &room->runtimeLayers, error) &&
            capture_layers_fill_saved_states(runner, encoder, room, error);
    }
    if (ok) {
        const char* invalid = vssnap_room_validate_wire_shape(room);
        if (invalid != nullptr) {
            ok = capture_common_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                "ROOM wire validation failed: %s", invalid);
        }
    }
    if (ok) {
        VssnapWireWriter writer;
        vssnap_wire_writer_init(&writer);
        if (!vssnap_room_encode_wire(room, &writer)) {
            vssnap_wire_writer_free(&writer);
            ok = capture_common_error(error, CAPTURE_INSTANCES_ERROR_WIRE, "ROOM wire encode failed");
        } else {
            ok = capture_common_finish_writer(&writer, outRoomBytes, outRoomLen, error, "ROOM");
        }
    }
    vssnap_room_free(room);
    return ok;
}
