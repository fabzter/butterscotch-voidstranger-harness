#include "runner.h"

#include "stb_ds.h"
#include "utils.h"

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

// Frees one runtime layer and every payload owned by its elements. Borrowed
// parsed-room payloads are intentionally left untouched.
void Runner_freeRuntimeLayer(RuntimeLayer* runtimeLayer) {
    free(runtimeLayer->dynamicName);
    runtimeLayer->dynamicName = nullptr;
    size_t elementCount = arrlenu(runtimeLayer->elements);
    repeat(elementCount, i) {
        RuntimeLayerElement* el = &runtimeLayer->elements[i];
        if (el->backgroundElement != nullptr) {
            free(el->backgroundElement);
            el->backgroundElement = nullptr;
        }
        if (el->spriteElement != nullptr) {
            free(el->spriteElement);
            el->spriteElement = nullptr;
        }
        if (el->tileElement != nullptr && el->tileElementOwned) {
            free(el->tileElement);
            el->tileElement = nullptr;
            el->tileElementOwned = false;
        }
        if (el->tilemapData != nullptr && el->tilemapDataOwned) {
            free(el->tilemapData->tileData);
            el->tilemapData->tileData = nullptr;
            free(el->tilemapData);
            el->tilemapData = nullptr;
            el->tilemapDataOwned = false;
        }
    }
    arrfree(runtimeLayer->elements);
    runtimeLayer->elements = nullptr;
}

// Deep-copy mutable tile payloads that normally borrow parsed room memory.
// persistRoomState uses this before transferring runtime layers into an
// inactive SavedRoomState: lazy room payload unload must never invalidate a
// persistent room's mutated tiles or tilemap cells. Already-owned payloads are
// left as-is, making the operation idempotent across persist/restore cycles.
void Runner_makeRuntimeLayersTileDataSelfContained(RuntimeLayer* runtimeLayers) {
    size_t layerCount = arrlenu(runtimeLayers);
    repeat(layerCount, layerIndex) {
        RuntimeLayer* layer = &runtimeLayers[layerIndex];
        size_t elementCount = arrlenu(layer->elements);
        repeat(elementCount, elementIndex) {
            RuntimeLayerElement* el = &layer->elements[elementIndex];
            if (el->type == RuntimeLayerElementType_Tile &&
                el->tileElement != nullptr && !el->tileElementOwned) {
                RoomTile* copy = (RoomTile*)safeMalloc(sizeof(*copy));
                *copy = *el->tileElement;
                el->tileElement = copy;
                el->tileElementOwned = true;
            } else if (el->type == RuntimeLayerElementType_Tilemap &&
                el->tilemapData != nullptr && !el->tilemapDataOwned) {
                RoomLayerTilesData* copy = (RoomLayerTilesData*)safeMalloc(sizeof(*copy));
                *copy = *el->tilemapData;
                uint64_t cellCount = (uint64_t)el->tilemapData->tilesX * (uint64_t)el->tilemapData->tilesY;
                requireMessage(cellCount <= SIZE_MAX / sizeof(uint32_t), "tilemap cell count exceeds host allocation range");
                if (cellCount == 0) {
                    copy->tileData = nullptr;
                } else if (el->tilemapData->tileData != nullptr) {
                    copy->tileData = (uint32_t*)safeMalloc((size_t)cellCount * sizeof(uint32_t));
                    memcpy(copy->tileData, el->tilemapData->tileData, (size_t)cellCount * sizeof(uint32_t));
                } else {
                    // Preserve an already-inconsistent null payload exactly; capture remains fail-closed for it.
                    copy->tileData = nullptr;
                }
                el->tilemapData = copy;
                el->tilemapDataOwned = true;
            }
        }
    }
}
