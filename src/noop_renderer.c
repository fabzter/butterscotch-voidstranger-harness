#include "noop_renderer.h"

#include "common.h"
#include "renderer.h"
#include "vm_builtins.h"
#include "runner.h"
#include "data_win.h"
#include "utils.h"
#include "log.h"

#include <stdlib.h>
#include <string.h>

// ===[ NoopRenderer Struct ]===

typedef struct {
    Renderer base; // Must be first field for struct embedding

    // Minimal surface bookkeeping so surface_exists / get_width etc. behave sanely
    int32_t *surfaceWidths;
    int32_t *surfaceHeights;
    bool *surfaceExistsFlag;
    uint8_t **surfacePixels;
    size_t *surfacePixelLengths;
    uint32_t surfaceCount;
    uint32_t surfaceCapacity;

    uint32_t originalTexturePageCount;
    uint32_t originalTpagCount;
    uint32_t originalSpriteCount;

    // GPU state shadows (returned by getters, mutated by setters)
    bool blendEnable;
    int32_t blendMode;
    int32_t blendEquation;
    BlendFactors blendFactors;
    bool alphaTestEnable;
    uint8_t alphaTestRef;
    bool colorWriteR, colorWriteG, colorWriteB, colorWriteA;
    bool fogEnable;
    uint32_t fogColor;
    float fogStart;
    float fogEnd;
    bool depthTest;
    bool depthWrite;
    bool depthCull;
} NoopRenderer;

// Helpers
static int32_t noopBlendModeToEquation(int32_t mode) {
    switch (mode) {
        default:
        case bm_normal:
        case bm_add:
        case bm_subtract:
        case bm_max:
            return bm_eq_add;
        case bm_reverse_subtract:
            return bm_eq_reverse_subtract;
        case bm_min:
            return bm_eq_min;
    }
}

static int32_t noopBlendModeToSFactor(int32_t mode) {
    switch (mode) {
        default:
        case bm_normal:
        case bm_add:
        case bm_reverse_subtract:
        case bm_max:
            return bm_src_alpha;
        case bm_subtract:
            return bm_zero;
        case bm_min:
            return bm_one;
    }
}

static int32_t noopBlendModeToDFactor(int32_t mode) {
    switch (mode) {
        default:
        case bm_normal:
            return bm_inv_src_alpha;
        case bm_add:
        case bm_reverse_subtract:
        case bm_min:
            return bm_one;
        case bm_subtract:
        case bm_max:
            return bm_inv_src_color;
    }
}

static void noopEnsureSurfaceCapacity(NoopRenderer *noop, uint32_t needed) {
    if (needed <= noop->surfaceCapacity) return;
    uint32_t newCap = noop->surfaceCapacity ? noop->surfaceCapacity * 2 : 16;
    while (newCap < needed) newCap *= 2;
    noop->surfaceWidths = (int32_t *)safeRealloc(noop->surfaceWidths, newCap * sizeof(int32_t));
    noop->surfaceHeights = (int32_t *)safeRealloc(noop->surfaceHeights, newCap * sizeof(int32_t));
    noop->surfaceExistsFlag = (bool *)safeRealloc(noop->surfaceExistsFlag, newCap * sizeof(bool));
    noop->surfacePixels = (uint8_t **)safeRealloc(noop->surfacePixels, newCap * sizeof(uint8_t *));
    noop->surfacePixelLengths = (size_t *)safeRealloc(noop->surfacePixelLengths, newCap * sizeof(size_t));
    for (uint32_t i = noop->surfaceCapacity; i < newCap; i++) {
        noop->surfaceWidths[i] = 0;
        noop->surfaceHeights[i] = 0;
        noop->surfaceExistsFlag[i] = false;
        noop->surfacePixels[i] = nullptr;
        noop->surfacePixelLengths[i] = 0;
    }
    noop->surfaceCapacity = newCap;
}

// ===[ Vtable stubs ]===

static void noopInit(Renderer *renderer, DataWin *dataWin) {
    renderer->dataWin = dataWin;
    NoopRenderer *noop = (NoopRenderer *)renderer;
    if (dataWin != nullptr) {
        noop->originalTexturePageCount = dataWin->txtr.count;
        noop->originalTpagCount = dataWin->tpag.count;
        noop->originalSpriteCount = dataWin->sprt.count;
    }
    Matrix4f world;
    Matrix4f_identity(&world);
    renderer->gmlMatrices[MATRIX_WORLD] = world;
    logInfo("No-op renderer initialized\n");
}

static void noopDestroy(Renderer *renderer) {
    VMBuiltins_resetD3D(renderer);
    NoopRenderer *noop = (NoopRenderer *)renderer;
    if (noop->surfacePixels != nullptr) {
        for (uint32_t i = 0; i < noop->surfaceCapacity; i++) free(noop->surfacePixels[i]);
    }
    free(noop->surfacePixels);
    free(noop->surfacePixelLengths);
    free(noop->surfaceWidths);
    free(noop->surfaceHeights);
    free(noop->surfaceExistsFlag);
    free(noop);
}

static bool noopValidateStaticAssetCounts(Renderer *renderer, const char **outError) {
    if (outError != nullptr) *outError = nullptr;
    if (renderer == nullptr) {
        if (outError != nullptr) *outError = "noop static asset validation requires a renderer";
        return false;
    }
    NoopRenderer *noop = (NoopRenderer *)renderer;
    DataWin *dataWin = renderer->dataWin;
    if (dataWin == nullptr) {
        if (outError != nullptr) *outError = "noop static asset validation requires data.win inventory";
        return false;
    }
    if (dataWin->txtr.count != noop->originalTexturePageCount) {
        if (outError != nullptr) *outError = "data.win TXTR count diverged from original texture page count";
        return false;
    }
    if (dataWin->tpag.count != noop->originalTpagCount) {
        if (outError != nullptr) *outError = "data.win TPAG count diverged from original";
        return false;
    }
    if (dataWin->sprt.count != noop->originalSpriteCount) {
        if (outError != nullptr) *outError = "data.win SPRT count diverged from original";
        return false;
    }
    return true;
}

static void noopBeginFrame(MAYBE_UNUSED Renderer *renderer, MAYBE_UNUSED int32_t gameW, MAYBE_UNUSED int32_t gameH, MAYBE_UNUSED int32_t windowW, MAYBE_UNUSED int32_t windowH) {}
static void noopEndFrameInit(MAYBE_UNUSED Renderer *renderer) {}
static void noopEndFrameEnd(MAYBE_UNUSED Renderer *renderer) {}
static void noopBeginView(MAYBE_UNUSED Renderer *renderer, MAYBE_UNUSED int32_t viewX, MAYBE_UNUSED int32_t viewY, MAYBE_UNUSED int32_t viewW, MAYBE_UNUSED int32_t viewH, MAYBE_UNUSED int32_t portX, MAYBE_UNUSED int32_t portY, MAYBE_UNUSED int32_t portW, MAYBE_UNUSED int32_t portH, MAYBE_UNUSED float viewAngle) {}
static void noopEndView(MAYBE_UNUSED Renderer *renderer) {}
static void noopApplyProjection(MAYBE_UNUSED Renderer *renderer, MAYBE_UNUSED const Matrix4f *viewMatrix, MAYBE_UNUSED const Matrix4f *projectionMatrix) {}
static void noopBeginGUI(MAYBE_UNUSED Renderer *renderer, MAYBE_UNUSED int32_t guiW, MAYBE_UNUSED int32_t guiH, MAYBE_UNUSED int32_t portX, MAYBE_UNUSED int32_t portY, MAYBE_UNUSED int32_t portW, MAYBE_UNUSED int32_t portH, MAYBE_UNUSED int32_t targetSurfaceId) {}
static void noopSetGuiProjection(MAYBE_UNUSED Renderer *renderer, MAYBE_UNUSED int32_t guiW, MAYBE_UNUSED int32_t guiH, MAYBE_UNUSED int32_t portW, MAYBE_UNUSED int32_t portH, MAYBE_UNUSED bool renderingToUserSurface) {}
static void noopEndGUI(MAYBE_UNUSED Renderer *renderer) {}

static void noopDrawSprite(MAYBE_UNUSED Renderer *renderer, MAYBE_UNUSED int32_t tpagIndex, MAYBE_UNUSED float x, MAYBE_UNUSED float y, MAYBE_UNUSED float originX, MAYBE_UNUSED float originY, MAYBE_UNUSED float xscale, MAYBE_UNUSED float yscale, MAYBE_UNUSED float angleDeg, MAYBE_UNUSED uint32_t color, MAYBE_UNUSED float alpha) {}
static void noopDrawSpritePart(MAYBE_UNUSED Renderer *renderer, MAYBE_UNUSED int32_t tpagIndex, MAYBE_UNUSED float srcOffX, MAYBE_UNUSED float srcOffY, MAYBE_UNUSED float srcW, MAYBE_UNUSED float srcH, MAYBE_UNUSED float x, MAYBE_UNUSED float y, MAYBE_UNUSED float xscale, MAYBE_UNUSED float yscale, MAYBE_UNUSED float angleDeg, MAYBE_UNUSED float pivotX, MAYBE_UNUSED float pivotY, MAYBE_UNUSED uint32_t color, MAYBE_UNUSED float alpha) {}
static void noopDrawSpritePartColor(MAYBE_UNUSED Renderer *renderer, MAYBE_UNUSED int32_t tpagIndex, MAYBE_UNUSED float srcOffX, MAYBE_UNUSED float srcOffY, MAYBE_UNUSED float srcW, MAYBE_UNUSED float srcH, MAYBE_UNUSED float x, MAYBE_UNUSED float y, MAYBE_UNUSED float xscale, MAYBE_UNUSED float yscale, MAYBE_UNUSED float angleDeg, MAYBE_UNUSED float pivotX, MAYBE_UNUSED float pivotY, MAYBE_UNUSED uint32_t color1, MAYBE_UNUSED uint32_t color2, MAYBE_UNUSED uint32_t color3, MAYBE_UNUSED uint32_t color4, MAYBE_UNUSED float alpha) {}
static void noopDrawSpritePos(MAYBE_UNUSED Renderer *renderer, MAYBE_UNUSED int32_t tpagIndex, MAYBE_UNUSED float x1, MAYBE_UNUSED float y1, MAYBE_UNUSED float x2, MAYBE_UNUSED float y2, MAYBE_UNUSED float x3, MAYBE_UNUSED float y3, MAYBE_UNUSED float x4, MAYBE_UNUSED float y4, MAYBE_UNUSED float alpha) {}
static void noopDrawRectangle(MAYBE_UNUSED Renderer *renderer, MAYBE_UNUSED float x1, MAYBE_UNUSED float y1, MAYBE_UNUSED float x2, MAYBE_UNUSED float y2, MAYBE_UNUSED uint32_t color, MAYBE_UNUSED float alpha, MAYBE_UNUSED bool outline) {}
static void noopDrawRectangleColor(MAYBE_UNUSED Renderer *renderer, MAYBE_UNUSED float x1, MAYBE_UNUSED float y1, MAYBE_UNUSED float x2, MAYBE_UNUSED float y2, MAYBE_UNUSED uint32_t color1, MAYBE_UNUSED uint32_t color2, MAYBE_UNUSED uint32_t color3, MAYBE_UNUSED uint32_t color4, MAYBE_UNUSED float alpha, MAYBE_UNUSED bool outline) {}
static void noopDrawLine(MAYBE_UNUSED Renderer *renderer, MAYBE_UNUSED float x1, MAYBE_UNUSED float y1, MAYBE_UNUSED float x2, MAYBE_UNUSED float y2, MAYBE_UNUSED float width, MAYBE_UNUSED uint32_t color, MAYBE_UNUSED float alpha) {}
static void noopDrawLineColor(MAYBE_UNUSED Renderer *renderer, MAYBE_UNUSED float x1, MAYBE_UNUSED float y1, MAYBE_UNUSED float x2, MAYBE_UNUSED float y2, MAYBE_UNUSED float width, MAYBE_UNUSED uint32_t color1, MAYBE_UNUSED uint32_t color2, MAYBE_UNUSED float alpha) {}
static void noopDrawTriangle(MAYBE_UNUSED Renderer *renderer, MAYBE_UNUSED float x1, MAYBE_UNUSED float y1, MAYBE_UNUSED float x2, MAYBE_UNUSED float y2, MAYBE_UNUSED float x3, MAYBE_UNUSED float y3, MAYBE_UNUSED uint32_t color1, MAYBE_UNUSED uint32_t color2, MAYBE_UNUSED uint32_t color3, MAYBE_UNUSED float alpha, MAYBE_UNUSED bool outline) {}
static void noopDrawText(MAYBE_UNUSED Renderer *renderer, MAYBE_UNUSED const char *text, MAYBE_UNUSED float x, MAYBE_UNUSED float y, MAYBE_UNUSED float xscale, MAYBE_UNUSED float yscale, MAYBE_UNUSED float angleDeg, MAYBE_UNUSED float lineSeparation) {}
static void noopDrawTextColor(MAYBE_UNUSED Renderer *renderer, MAYBE_UNUSED const char *text, MAYBE_UNUSED float x, MAYBE_UNUSED float y, MAYBE_UNUSED float xscale, MAYBE_UNUSED float yscale, MAYBE_UNUSED float angleDeg, MAYBE_UNUSED int32_t c1, MAYBE_UNUSED int32_t c2, MAYBE_UNUSED int32_t c3, MAYBE_UNUSED int32_t c4, MAYBE_UNUSED float alpha, MAYBE_UNUSED float lineSeparation) {}
static void noopFlush(MAYBE_UNUSED Renderer *renderer) {}
static void noopClearScreen(MAYBE_UNUSED Renderer *renderer, MAYBE_UNUSED uint32_t color, MAYBE_UNUSED float alpha) {}

static int32_t noopCreateSpriteFromSurface(MAYBE_UNUSED Renderer *renderer, MAYBE_UNUSED int32_t surfaceID, MAYBE_UNUSED int32_t x, MAYBE_UNUSED int32_t y, MAYBE_UNUSED int32_t w, MAYBE_UNUSED int32_t h, MAYBE_UNUSED bool removeback, MAYBE_UNUSED bool smooth, MAYBE_UNUSED int32_t xorig, MAYBE_UNUSED int32_t yorig) {
    return -1;
}
static void noopDeleteSprite(MAYBE_UNUSED Renderer *renderer, MAYBE_UNUSED int32_t spriteIndex) {}

static BlendFactors noopGpuGetBlendFactors(Renderer *renderer) {
    NoopRenderer *noop = (NoopRenderer *)renderer;
    return noop->blendFactors;
}
static int32_t noopGpuGetBlendMode(Renderer *renderer) {
    NoopRenderer *noop = (NoopRenderer *)renderer;
    return noop->blendMode;
}
static int32_t noopGpuGetBlendEquation(Renderer *renderer) {
    NoopRenderer *noop = (NoopRenderer *)renderer;
    return noop->blendEquation;
}
static void noopGpuSetBlendMode(Renderer *renderer, int32_t mode) {
    NoopRenderer *noop = (NoopRenderer *)renderer;
    noop->blendMode = mode;
    noop->blendEquation = noopBlendModeToEquation(mode);
    noop->blendFactors.src = noopBlendModeToSFactor(mode);
    noop->blendFactors.dst = noopBlendModeToDFactor(mode);
    noop->blendFactors.srcAlpha = noop->blendFactors.src;
    noop->blendFactors.dstAlpha = noop->blendFactors.dst;
}
static void noopGpuSetBlendEquation(Renderer *renderer, int32_t equation) {
    NoopRenderer *noop = (NoopRenderer *)renderer;
    noop->blendEquation = equation;
}
static void noopGpuSetBlendModeExt(Renderer *renderer, int32_t sfactor, int32_t dfactor, int32_t sfactor_alpha, int32_t dfactor_alpha) {
    NoopRenderer *noop = (NoopRenderer *)renderer;
    noop->blendMode = bm_complex;
    noop->blendFactors.src = sfactor;
    noop->blendFactors.dst = dfactor;
    noop->blendFactors.srcAlpha = sfactor_alpha;
    noop->blendFactors.dstAlpha = dfactor_alpha;
}
static void noopGpuSetBlendEnable(Renderer *renderer, bool enable) {
    ((NoopRenderer *)renderer)->blendEnable = enable;
}
static void noopGpuSetAlphaTestEnable(Renderer *renderer, bool enable) {
    ((NoopRenderer *)renderer)->alphaTestEnable = enable;
}
static bool noopGpuGetAlphaTestEnable(Renderer *renderer) {
    return ((NoopRenderer *)renderer)->alphaTestEnable;
}
static void noopGpuSetAlphaTestRef(Renderer *renderer, uint8_t ref) {
    ((NoopRenderer *)renderer)->alphaTestRef = ref;
}
static float noopGpuGetAlphaTestRef(Renderer *renderer) {
    return (float)((NoopRenderer *)renderer)->alphaTestRef;
}
static void noopGpuSetColorWriteEnable(Renderer *renderer, bool red, bool green, bool blue, bool alpha) {
    NoopRenderer *noop = (NoopRenderer *)renderer;
    noop->colorWriteR = red;
    noop->colorWriteG = green;
    noop->colorWriteB = blue;
    noop->colorWriteA = alpha;
}
static void noopGpuGetColorWriteEnable(Renderer *renderer, bool *red, bool *green, bool *blue, bool *alpha) {
    NoopRenderer *noop = (NoopRenderer *)renderer;
    if (red) *red = noop->colorWriteR;
    if (green) *green = noop->colorWriteG;
    if (blue) *blue = noop->colorWriteB;
    if (alpha) *alpha = noop->colorWriteA;
}
static bool noopGpuGetBlendEnable(Renderer *renderer) {
    return ((NoopRenderer *)renderer)->blendEnable;
}
static void noopGpuSetFog(Renderer *renderer, bool enable, uint32_t color, float start, float end) {
    NoopRenderer *noop = (NoopRenderer *)renderer;
    noop->fogEnable = enable;
    noop->fogColor = color;
    noop->fogStart = start;
    noop->fogEnd = end;
}
static void noopGpuGetFog(Renderer *renderer, bool *enable, uint32_t *color, float *start, float *end) {
    NoopRenderer *noop = (NoopRenderer *)renderer;
    if (enable) *enable = noop->fogEnable;
    if (color) *color = noop->fogColor;
    if (start) *start = noop->fogStart;
    if (end) *end = noop->fogEnd;
}
static void noopSetDepthState(Renderer *renderer, bool test, bool write, bool cull) {
    NoopRenderer *noop = (NoopRenderer *)renderer;
    noop->depthTest = test;
    noop->depthWrite = write;
    noop->depthCull = cull;
}
static void noopGetDepthState(Renderer *renderer, bool *test, bool *write, bool *cull) {
    NoopRenderer *noop = (NoopRenderer *)renderer;
    if (test) *test = noop->depthTest;
    if (write) *write = noop->depthWrite;
    if (cull) *cull = noop->depthCull;
}
static bool noopRestoreRenderState(Renderer *renderer, const RendererRenderState *state, const char **outError) {
    if (outError) *outError = nullptr;
    if (renderer == nullptr || state == nullptr) {
        if (outError) *outError = "noop render-state restore argument is null";
        return false;
    }
    if (state->currentShader != -1) {
        if (outError) *outError = "noop render-state restore requires currentShader -1";
        return false;
    }
    NoopRenderer *noop = (NoopRenderer *)renderer;
    renderer->drawColor = state->drawColor;
    renderer->drawAlpha = state->drawAlpha;
    renderer->drawFont = state->drawFont;
    renderer->drawHalign = state->drawHalign;
    renderer->drawValign = state->drawValign;
    renderer->circlePrecision = state->circlePrecision;
    memcpy(renderer->gmlMatrices, state->gmlMatrices, sizeof(renderer->gmlMatrices));
    renderer->currentShader = state->currentShader;
    renderer->texFilter = state->texFilter;
    renderer->cameraCurrent = state->cameraCurrent;
    renderer->drawDepth = state->drawDepth;
    renderer->legacyTextureCoordinates = state->legacyTextureCoordinates;
    noop->blendEnable = state->blendEnable;
    noop->blendMode = state->blendMode;
    noop->blendEquation = state->blendEquation;
    noop->blendFactors.src = state->blendSFactor;
    noop->blendFactors.dst = state->blendDFactor;
    noop->blendFactors.srcAlpha = state->blendSFactorAlpha;
    noop->blendFactors.dstAlpha = state->blendDFactorAlpha;
    noop->alphaTestEnable = state->alphaTestEnable;
    noop->alphaTestRef = (uint8_t)(state->alphaTestRef < 0.0f ? 0.0f : state->alphaTestRef > 255.0f ? 255.0f : state->alphaTestRef + 0.5f);
    noop->colorWriteR = state->colorWriteR;
    noop->colorWriteG = state->colorWriteG;
    noop->colorWriteB = state->colorWriteB;
    noop->colorWriteA = state->colorWriteA;
    noop->fogEnable = state->fogEnable;
    noop->fogColor = state->fogColor;
    noop->fogStart = state->fogStart;
    noop->fogEnd = state->fogEnd;
    noop->depthTest = state->depthTestEnable;
    noop->depthWrite = state->depthWriteEnable;
    noop->depthCull = state->depthCullEnable;
    return true;
}
static void noopDrawTile(MAYBE_UNUSED Renderer *renderer, MAYBE_UNUSED RoomTile *tile, MAYBE_UNUSED float offsetX, MAYBE_UNUSED float offsetY) {}
static void noopDrawSpriteTiled(MAYBE_UNUSED Renderer *renderer, MAYBE_UNUSED int32_t tpagIndex, MAYBE_UNUSED float originX, MAYBE_UNUSED float originY, MAYBE_UNUSED float x, MAYBE_UNUSED float y, MAYBE_UNUSED float xscale, MAYBE_UNUSED float yscale, MAYBE_UNUSED bool tileX, MAYBE_UNUSED bool tileY, MAYBE_UNUSED float roomW, MAYBE_UNUSED float roomH, MAYBE_UNUSED uint32_t color, MAYBE_UNUSED float alpha) {}
static void noopPrimitiveBegin(MAYBE_UNUSED Renderer *renderer, MAYBE_UNUSED int32_t kind) {}
static void noopPrimitiveBeginTexture(MAYBE_UNUSED Renderer *renderer, MAYBE_UNUSED int32_t kind, MAYBE_UNUSED int32_t texture) {}
static void noopPrimitiveEnd(MAYBE_UNUSED Renderer *renderer) {}
static void noopDrawVertex(MAYBE_UNUSED Renderer *renderer, MAYBE_UNUSED float x, MAYBE_UNUSED float y, MAYBE_UNUSED float z, MAYBE_UNUSED uint32_t colour, MAYBE_UNUSED float alpha, MAYBE_UNUSED float u, MAYBE_UNUSED float v) {}

static int32_t noopCreateSurface(Renderer *renderer, int32_t width, int32_t height) {
    NoopRenderer *noop = (NoopRenderer *)renderer;
    uint32_t id = noop->surfaceCount;
    noopEnsureSurfaceCapacity(noop, id + 1);
    noop->surfaceCount = id + 1; // creation always advances the high-water mark
    noop->surfaceWidths[id] = width;
    noop->surfaceHeights[id] = height;
    noop->surfaceExistsFlag[id] = true;
    free(noop->surfacePixels[id]);
    noop->surfacePixels[id] = nullptr;
    noop->surfacePixelLengths[id] = 0;
    if (width > 0 && height > 0) {
        uint64_t length64 = (uint64_t)(uint32_t)width * (uint64_t)(uint32_t)height * UINT64_C(4);
        if (length64 <= SIZE_MAX) {
            size_t length = (size_t)length64;
            noop->surfacePixels[id] = (uint8_t *)safeCalloc(1, length);
            noop->surfacePixelLengths[id] = length;
        }
    }
    return (int32_t)id;
}
static bool noopSurfaceExists(Renderer *renderer, int32_t surfaceID) {
    NoopRenderer *noop = (NoopRenderer *)renderer;
    if (surfaceID < 0 || (uint32_t)surfaceID >= noop->surfaceCount) return false;
    return noop->surfaceExistsFlag[surfaceID];
}
static bool noopSetRenderTarget(MAYBE_UNUSED Renderer *renderer, int32_t surfaceID, MAYBE_UNUSED bool implicitApplicationSurface) {
    if (surfaceID == APPLICATION_SURFACE_ID || surfaceID == RENDER_TARGET_HOST_FRAMEBUFFER) return true;
    return noopSurfaceExists(renderer, surfaceID);
}
static int32_t noopEnsureApplicationSurface(Renderer *renderer, int32_t width, int32_t height) {
    NoopRenderer *noop = (NoopRenderer *)renderer;
    int32_t id = renderer->runner->applicationSurfaceId;
    bool needsCreate = (id < 0) || ((uint32_t)id >= noop->surfaceCount) || !noop->surfaceExistsFlag[id];
    if (needsCreate) {
        id = noopCreateSurface(renderer, width, height);
        renderer->runner->applicationSurfaceId = id;
        return id;
    }
    if (noop->surfaceWidths[id] != width || noop->surfaceHeights[id] != height) {
        renderer->vtable->surfaceResize(renderer, id, width, height);
    }
    return id;
}
static uint32_t noopSurfaceSlotCount(Renderer *renderer) {
    NoopRenderer *noop = (NoopRenderer *)renderer;
    return noop == nullptr ? 0u : noop->surfaceCount;
}
static void noopFreeSurfacePixelSlots(uint8_t **pixels, uint32_t count) {
    if (pixels == nullptr) return;
    for (uint32_t i = 0; i < count; i++) free(pixels[i]);
}

static bool noopInstallSurfaceTable(Renderer *renderer, const RendererSurfaceInstallSlot *slots, uint32_t slotCount, int32_t serializedApplicationSurfaceId, const char **outError) {
    if (outError != nullptr) *outError = nullptr;
    NoopRenderer *noop = (NoopRenderer *)renderer;
    if (noop == nullptr || (slots == nullptr && slotCount != 0u)) {
        if (outError != nullptr) *outError = "noop surface install received invalid arguments";
        return false;
    }
    for (uint32_t i = 0; i < slotCount; i++) {
        if (!slots[i].present) {
            if (slots[i].width != 0 || slots[i].height != 0) {
                if (outError != nullptr) *outError = "noop surface install tombstone dimensions must be zero";
                return false;
            }
            if (slots[i].pixels != nullptr || slots[i].pixelLength != 0) {
                if (outError != nullptr) *outError = "noop surface install tombstone pixel payload must be empty";
                return false;
            }
        } else {
            if (slots[i].width <= 0 || slots[i].height <= 0) {
                if (outError != nullptr) *outError = "noop surface install live slot dimensions must be positive";
                return false;
            }
            bool hasPixels = slots[i].pixels != nullptr || slots[i].pixelLength != 0;
            if (hasPixels) {
                if (slots[i].pixels == nullptr || slots[i].pixelLength == 0) {
                    if (outError != nullptr) *outError = "noop surface install pixel payload is incomplete";
                    return false;
                }
                uint64_t expectedLength = (uint64_t)(uint32_t)slots[i].width * (uint64_t)(uint32_t)slots[i].height * UINT64_C(4);
                if (slots[i].pixelLength != expectedLength) {
                    if (outError != nullptr) *outError = "noop surface install pixel payload length mismatch";
                    return false;
                }
            }
        }
    }
    if (serializedApplicationSurfaceId != APPLICATION_SURFACE_ID) {
        if (serializedApplicationSurfaceId < 0 || (uint32_t)serializedApplicationSurfaceId >= slotCount ||
            !slots[serializedApplicationSurfaceId].present ||
            slots[serializedApplicationSurfaceId].width <= 0 ||
            slots[serializedApplicationSurfaceId].height <= 0) {
            if (outError != nullptr) *outError = "noop surface install application surface id does not reference a live positive-dimension slot";
            return false;
        }
    }

    int32_t *widths = nullptr;
    int32_t *heights = nullptr;
    bool *exists = nullptr;
    uint8_t **pixels = nullptr;
    size_t *pixelLengths = nullptr;
    if (slotCount != 0u) {
        widths = (int32_t *)calloc((size_t)slotCount, sizeof(int32_t));
        heights = (int32_t *)calloc((size_t)slotCount, sizeof(int32_t));
        exists = (bool *)calloc((size_t)slotCount, sizeof(bool));
        pixels = (uint8_t **)calloc((size_t)slotCount, sizeof(uint8_t *));
        pixelLengths = (size_t *)calloc((size_t)slotCount, sizeof(size_t));
        if (widths == nullptr || heights == nullptr || exists == nullptr || pixels == nullptr || pixelLengths == nullptr) {
            free(widths);
            free(heights);
            free(exists);
            free(pixels);
            free(pixelLengths);
            if (outError != nullptr) *outError = "noop surface install allocation failed";
            return false;
        }
        for (uint32_t i = 0; i < slotCount; i++) {
            widths[i] = slots[i].present ? slots[i].width : 0;
            heights[i] = slots[i].present ? slots[i].height : 0;
            exists[i] = slots[i].present;
            if (!slots[i].present) continue;
            uint64_t length64 = (uint64_t)(uint32_t)slots[i].width * (uint64_t)(uint32_t)slots[i].height * UINT64_C(4);
            if (length64 == 0 || length64 > SIZE_MAX) {
                noopFreeSurfacePixelSlots(pixels, slotCount);
                free(widths);
                free(heights);
                free(exists);
                free(pixels);
                free(pixelLengths);
                if (outError != nullptr) *outError = "noop surface install pixel payload exceeds host range";
                return false;
            }
            size_t length = (size_t)length64;
            pixels[i] = (uint8_t *)calloc(1, length);
            if (pixels[i] == nullptr) {
                noopFreeSurfacePixelSlots(pixels, slotCount);
                free(widths);
                free(heights);
                free(exists);
                free(pixels);
                free(pixelLengths);
                if (outError != nullptr) *outError = "noop surface install allocation failed";
                return false;
            }
            if (slots[i].pixels != nullptr) memcpy(pixels[i], slots[i].pixels, length);
            pixelLengths[i] = length;
        }
    }

    noopFreeSurfacePixelSlots(noop->surfacePixels, noop->surfaceCapacity);
    free(noop->surfacePixels);
    free(noop->surfacePixelLengths);
    free(noop->surfaceWidths);
    free(noop->surfaceHeights);
    free(noop->surfaceExistsFlag);
    noop->surfaceWidths = widths;
    noop->surfaceHeights = heights;
    noop->surfaceExistsFlag = exists;
    noop->surfacePixels = pixels;
    noop->surfacePixelLengths = pixelLengths;
    noop->surfaceCount = slotCount;
    noop->surfaceCapacity = slotCount;
    return true;
}
static float noopGetSurfaceWidth(Renderer *renderer, int32_t surfaceID) {
    NoopRenderer *noop = (NoopRenderer *)renderer;
    if (surfaceID < 0 || (uint32_t)surfaceID >= noop->surfaceCount) return 0.0f;
    if (!noop->surfaceExistsFlag[surfaceID]) return 0.0f;
    return (float)noop->surfaceWidths[surfaceID];
}
static float noopGetSurfaceHeight(Renderer *renderer, int32_t surfaceID) {
    NoopRenderer *noop = (NoopRenderer *)renderer;
    if (surfaceID < 0 || (uint32_t)surfaceID >= noop->surfaceCount) return 0.0f;
    if (!noop->surfaceExistsFlag[surfaceID]) return 0.0f;
    return (float)noop->surfaceHeights[surfaceID];
}
static void noopDrawSurface(MAYBE_UNUSED Renderer *renderer, MAYBE_UNUSED int32_t surfaceID, MAYBE_UNUSED int32_t srcLeft, MAYBE_UNUSED int32_t srcTop, MAYBE_UNUSED int32_t srcWidth, MAYBE_UNUSED int32_t srcHeight, MAYBE_UNUSED float x, MAYBE_UNUSED float y, MAYBE_UNUSED float xscale, MAYBE_UNUSED float yscale, MAYBE_UNUSED float angleDeg, MAYBE_UNUSED uint32_t color, MAYBE_UNUSED float alpha) {}
static void noopDrawSurfaceColor(MAYBE_UNUSED Renderer *renderer, MAYBE_UNUSED int32_t surfaceID, MAYBE_UNUSED int32_t srcLeft, MAYBE_UNUSED int32_t srcTop, MAYBE_UNUSED int32_t srcWidth, MAYBE_UNUSED int32_t srcHeight, MAYBE_UNUSED float x, MAYBE_UNUSED float y, MAYBE_UNUSED float xscale, MAYBE_UNUSED float yscale, MAYBE_UNUSED float angleDeg, MAYBE_UNUSED uint32_t color1, MAYBE_UNUSED uint32_t color2, MAYBE_UNUSED uint32_t color3, MAYBE_UNUSED uint32_t color4, MAYBE_UNUSED float alpha) {}
static void noopDrawSurfaceTiled(MAYBE_UNUSED Renderer *renderer, MAYBE_UNUSED int32_t surfaceID, MAYBE_UNUSED float x, MAYBE_UNUSED float y, MAYBE_UNUSED float xscale, MAYBE_UNUSED float yscale, MAYBE_UNUSED float roomW, MAYBE_UNUSED float roomH, MAYBE_UNUSED uint32_t color, MAYBE_UNUSED float alpha) {}
static void noopSurfaceResize(Renderer *renderer, int32_t surfaceID, int32_t width, int32_t height) {
    NoopRenderer *noop = (NoopRenderer *)renderer;
    if (surfaceID < 0 || (uint32_t)surfaceID >= noop->surfaceCount) return;
    if (!noop->surfaceExistsFlag[surfaceID]) return;
    noop->surfaceWidths[surfaceID] = width;
    noop->surfaceHeights[surfaceID] = height;
    free(noop->surfacePixels[surfaceID]);
    noop->surfacePixels[surfaceID] = nullptr;
    noop->surfacePixelLengths[surfaceID] = 0;
    if (width > 0 && height > 0) {
        uint64_t length64 = (uint64_t)(uint32_t)width * (uint64_t)(uint32_t)height * UINT64_C(4);
        if (length64 <= SIZE_MAX) {
            size_t length = (size_t)length64;
            noop->surfacePixels[surfaceID] = (uint8_t *)safeCalloc(1, length);
            noop->surfacePixelLengths[surfaceID] = length;
        }
    }
}
static void noopSurfaceFree(Renderer *renderer, int32_t surfaceID) {
    NoopRenderer *noop = (NoopRenderer *)renderer;
    if (surfaceID < 0 || (uint32_t)surfaceID >= noop->surfaceCount) return;
    // Freeing the application_surface is a no-op from GML, matching both GL
    // backends; the runner manages its lifecycle via application_surface_enable.
    if (surfaceID == renderer->runner->applicationSurfaceId) return;
    noop->surfaceExistsFlag[surfaceID] = false;
    noop->surfaceWidths[surfaceID] = 0;
    noop->surfaceHeights[surfaceID] = 0;
    free(noop->surfacePixels[surfaceID]);
    noop->surfacePixels[surfaceID] = nullptr;
    noop->surfacePixelLengths[surfaceID] = 0;
}
static void noopSurfaceCopy(MAYBE_UNUSED Renderer *renderer, MAYBE_UNUSED int32_t destSurfaceID, MAYBE_UNUSED int32_t destX, MAYBE_UNUSED int32_t destY, MAYBE_UNUSED int32_t srcSurfaceID, MAYBE_UNUSED int32_t srcX, MAYBE_UNUSED int32_t srcY, MAYBE_UNUSED int32_t srcW, MAYBE_UNUSED int32_t srcH, MAYBE_UNUSED bool part) {}
static bool noopSurfaceGetPixels(Renderer *renderer, int32_t surfaceID, uint8_t *outRGBA) {
    NoopRenderer *noop = (NoopRenderer *)renderer;
    if (noop == nullptr || outRGBA == nullptr || surfaceID < 0 || (uint32_t)surfaceID >= noop->surfaceCount) return false;
    if (!noop->surfaceExistsFlag[surfaceID] || noop->surfacePixels == nullptr || noop->surfacePixels[surfaceID] == nullptr) return false;
    uint64_t expectedLength = (uint64_t)(uint32_t)noop->surfaceWidths[surfaceID] * (uint64_t)(uint32_t)noop->surfaceHeights[surfaceID] * UINT64_C(4);
    if (expectedLength == 0 || expectedLength > SIZE_MAX || noop->surfacePixelLengths[surfaceID] != (size_t)expectedLength) return false;
    memcpy(outRGBA, noop->surfacePixels[surfaceID], (size_t)expectedLength);
    return true;
}
static void noopDrawTiledPart(MAYBE_UNUSED Renderer *renderer, MAYBE_UNUSED int32_t tpagIndex, MAYBE_UNUSED int32_t srcX, MAYBE_UNUSED int32_t srcY, MAYBE_UNUSED int32_t srcW, MAYBE_UNUSED int32_t srcH, MAYBE_UNUSED float dstX, MAYBE_UNUSED float dstY, MAYBE_UNUSED float dstW, MAYBE_UNUSED float dstH, MAYBE_UNUSED uint32_t color, MAYBE_UNUSED float alpha) {}

static void noopGpuSetShader(Renderer *renderer, int32_t shaderIndex) {
    renderer->currentShader = shaderIndex;
}
static void noopGpuResetShader(Renderer *renderer) {
    renderer->currentShader = -1;
}
static int32_t noopShaderGetUniform(MAYBE_UNUSED Renderer *renderer, MAYBE_UNUSED int32_t shaderIndex, MAYBE_UNUSED char *uniform) {
    return -1;
}
static int32_t noopShaderGetSamplerIndex(MAYBE_UNUSED Renderer *renderer, MAYBE_UNUSED int32_t shaderIndex, MAYBE_UNUSED char *uniform) {
    return -1;
}
static void noopShaderSetUniformF(MAYBE_UNUSED Renderer *renderer, MAYBE_UNUSED int32_t handle, MAYBE_UNUSED int32_t count, MAYBE_UNUSED float v1, MAYBE_UNUSED float v2, MAYBE_UNUSED float v3, MAYBE_UNUSED float v4) {}
static void noopShaderSetUniformFArray(MAYBE_UNUSED Renderer *renderer, MAYBE_UNUSED int32_t handle, MAYBE_UNUSED float *values, MAYBE_UNUSED uint32_t count) {}
static void noopShaderSetUniformI(MAYBE_UNUSED Renderer *renderer, MAYBE_UNUSED int32_t handle, MAYBE_UNUSED int32_t count, MAYBE_UNUSED int32_t v1, MAYBE_UNUSED int32_t v2, MAYBE_UNUSED int32_t v3, MAYBE_UNUSED int32_t v4) {}
static uint32_t noopSpriteGetTexture(MAYBE_UNUSED Renderer *renderer, MAYBE_UNUSED int32_t tpagIndex) {
    return 0;
}
static uint32_t noopSurfaceGetTexture(MAYBE_UNUSED Renderer *renderer, MAYBE_UNUSED int32_t surfaceID) {
    return 0;
}
static float noopTextureGetTexelWidth(MAYBE_UNUSED Renderer *renderer, MAYBE_UNUSED uint32_t texID) {
    return 1.0f;
}
static float noopTextureGetTexelHeight(MAYBE_UNUSED Renderer *renderer, MAYBE_UNUSED uint32_t texID) {
    return 1.0f;
}
static bool noopTextureGetUVs(MAYBE_UNUSED Renderer *renderer, MAYBE_UNUSED uint32_t texID, MAYBE_UNUSED float *outUVs) {
    return false;
}
static void noopTextureSetStage(MAYBE_UNUSED Renderer *renderer, MAYBE_UNUSED int32_t slot, MAYBE_UNUSED uint32_t texID) {}
static void noopPrefetchTexture(MAYBE_UNUSED Renderer *renderer, MAYBE_UNUSED int32_t pageId) {}
static bool noopShaderIsCompiled(MAYBE_UNUSED Renderer *renderer, MAYBE_UNUSED int32_t shader) {
    return false;
}
static bool noopShadersSupported(void) {
    return false;
}
static void noopSetMatrix(Renderer *renderer, int32_t matrixType, Matrix4f matrix) {
    if (matrixType >= 0 && matrixType < MATRICES_MAX) renderer->gmlMatrices[matrixType] = matrix;
}
static void noopGpuSetTexFilter(Renderer *renderer, bool enable) {
    renderer->texFilter = enable;
}

static RendererVtable noopVtable;

Renderer* NoopRenderer_create(void) {
    NoopRenderer *noop = (NoopRenderer *)safeCalloc(1, sizeof(NoopRenderer));
    noop->base.vtable = &noopVtable;
    noopVtable.init = noopInit;
    noopVtable.destroy = noopDestroy;
    noopVtable.beginFrame = noopBeginFrame;
    noopVtable.endFrameInit = noopEndFrameInit;
    noopVtable.endFrameEnd = noopEndFrameEnd;
    noopVtable.beginView = noopBeginView;
    noopVtable.endView = noopEndView;
    noopVtable.applyProjection = noopApplyProjection;
    noopVtable.beginGUI = noopBeginGUI;
    noopVtable.setGuiProjection = noopSetGuiProjection;
    noopVtable.endGUI = noopEndGUI;
    noopVtable.drawSprite = noopDrawSprite;
    noopVtable.drawSpritePart = noopDrawSpritePart;
    noopVtable.drawSpritePartColor = noopDrawSpritePartColor;
    noopVtable.drawSpritePos = noopDrawSpritePos;
    noopVtable.drawRectangle = noopDrawRectangle;
    noopVtable.drawRectangleColor = noopDrawRectangleColor;
    noopVtable.drawLine = noopDrawLine;
    noopVtable.drawTriangle = noopDrawTriangle;
    noopVtable.drawLineColor = noopDrawLineColor;
    noopVtable.drawText = noopDrawText;
    noopVtable.drawTextColor = noopDrawTextColor;
    noopVtable.flush = noopFlush;
    noopVtable.clearScreen = noopClearScreen;
    noopVtable.createSpriteFromSurface = noopCreateSpriteFromSurface;
    noopVtable.deleteSprite = noopDeleteSprite;
    noopVtable.gpuGetBlendFactors = noopGpuGetBlendFactors;
    noopVtable.gpuGetBlendMode = noopGpuGetBlendMode;
    noopVtable.gpuGetBlendEquation = noopGpuGetBlendEquation;
    noopVtable.gpuSetBlendMode = noopGpuSetBlendMode;
    noopVtable.gpuSetBlendEquation = noopGpuSetBlendEquation;
    noopVtable.gpuSetBlendModeExt = noopGpuSetBlendModeExt;
    noopVtable.gpuSetBlendEnable = noopGpuSetBlendEnable;
    noopVtable.gpuSetAlphaTestEnable = noopGpuSetAlphaTestEnable;
    noopVtable.gpuGetAlphaTestEnable = noopGpuGetAlphaTestEnable;
    noopVtable.gpuSetAlphaTestRef = noopGpuSetAlphaTestRef;
    noopVtable.gpuGetAlphaTestRef = noopGpuGetAlphaTestRef;
    noopVtable.gpuSetColorWriteEnable = noopGpuSetColorWriteEnable;
    noopVtable.gpuGetColorWriteEnable = noopGpuGetColorWriteEnable;
    noopVtable.gpuGetBlendEnable = noopGpuGetBlendEnable;
    noopVtable.gpuSetTexFilter = noopGpuSetTexFilter;
    noopVtable.gpuSetFog = noopGpuSetFog;
    noopVtable.gpuGetFog = noopGpuGetFog;
    noopVtable.getDepthState = noopGetDepthState;
    noopVtable.restoreRenderState = noopRestoreRenderState;
    noopVtable.drawTile = noopDrawTile;
    noopVtable.drawSpriteTiled = noopDrawSpriteTiled;
    noopVtable.primitiveBegin = noopPrimitiveBegin;
    noopVtable.primitiveBeginTexture = noopPrimitiveBeginTexture;
    noopVtable.primitiveEnd = noopPrimitiveEnd;
    noopVtable.drawVertex = noopDrawVertex;
    noopVtable.createSurface = noopCreateSurface;
    noopVtable.surfaceExists = noopSurfaceExists;
    noopVtable.setRenderTarget = noopSetRenderTarget;
    noopVtable.ensureApplicationSurface = noopEnsureApplicationSurface;
    noopVtable.surfaceSlotCount = noopSurfaceSlotCount;
    noopVtable.installSurfaceTable = noopInstallSurfaceTable;
    noopVtable.validateStaticAssetCounts = noopValidateStaticAssetCounts;
    noopVtable.getSurfaceWidth = noopGetSurfaceWidth;
    noopVtable.getSurfaceHeight = noopGetSurfaceHeight;
    noopVtable.drawSurface = noopDrawSurface;
    noopVtable.drawSurfaceColor = noopDrawSurfaceColor;
    noopVtable.drawSurfaceTiled = noopDrawSurfaceTiled;
    noopVtable.surfaceResize = noopSurfaceResize;
    noopVtable.surfaceFree = noopSurfaceFree;
    noopVtable.surfaceCopy = noopSurfaceCopy;
    noopVtable.surfaceGetPixels = noopSurfaceGetPixels;
    noopVtable.drawTiledPart = noopDrawTiledPart;
    noopVtable.gpuSetShader = noopGpuSetShader;
    noopVtable.gpuResetShader = noopGpuResetShader;
    noopVtable.shaderGetUniform = noopShaderGetUniform;
    noopVtable.shaderGetSamplerIndex = noopShaderGetSamplerIndex;
    noopVtable.shaderSetUniformF = noopShaderSetUniformF;
    noopVtable.shaderSetUniformFArray = noopShaderSetUniformFArray;
    noopVtable.shaderSetUniformI = noopShaderSetUniformI;
    noopVtable.spriteGetTexture = noopSpriteGetTexture;
    noopVtable.surfaceGetTexture = noopSurfaceGetTexture;
    noopVtable.textureGetTexelWidth = noopTextureGetTexelWidth;
    noopVtable.textureGetTexelHeight = noopTextureGetTexelHeight;
    noopVtable.textureGetUVs = noopTextureGetUVs;
    noopVtable.textureSetStage = noopTextureSetStage;
    noopVtable.prefetchTexture = noopPrefetchTexture;
    noopVtable.shaderIsCompiled = noopShaderIsCompiled;
    noopVtable.shadersSupported = noopShadersSupported;
    noopVtable.setMatrix = noopSetMatrix;
    noopVtable.setDepthState = noopSetDepthState;
    noop->base.drawColor = 0xFFFFFF;
    noop->base.drawAlpha = 1.0f;
    noop->base.drawFont = -1;
    noop->base.drawHalign = 0;
    noop->base.drawValign = 0;
    noop->base.circlePrecision = 24;
    noop->base.currentShader = -1;
    Matrix4f_identity(&noop->base.gmlMatrices[MATRIX_WORLD]);
    noop->blendEnable = true;
    noop->blendMode = bm_normal;
    noop->blendEquation = bm_eq_add;
    noop->blendFactors.src = bm_src_alpha;
    noop->blendFactors.dst = bm_inv_src_alpha;
    noop->blendFactors.srcAlpha = bm_src_alpha;
    noop->blendFactors.dstAlpha = bm_inv_src_alpha;
    noop->alphaTestEnable = false;
    noop->alphaTestRef = 0;
    noop->colorWriteR = noop->colorWriteG = noop->colorWriteB = noop->colorWriteA = true;
    noop->fogEnable = false;
    noop->fogColor = 0;
    noop->fogStart = 0.0f;
    noop->fogEnd = 1.0f;
    noop->depthTest = false;
    noop->depthWrite = true;
    noop->depthCull = false;
    noop->base.currentShader = -1;
    return (Renderer *)noop;
}
