#include "gl_common.h"
#include "gl_wrappers.h"

#include "stdio_compat.h"
#include <stdlib.h>
#include "string_compat.h"

#include "runner.h"
#include "utils.h"
#include "renderer.h" // for bm_* constants
#include "default_font/default_font.h"
#include "vm_builtins.h"

#ifdef PLATFORM_PS3
#include "ps3_textures.h"
#elif PLATFORM_VITA
#include "vita_textures.h"
#endif

void GLCommon_beginFrame(GLRenderer* gl,  int32_t gameW, int32_t gameH, int32_t windowW, int32_t windowH) {
    gl->gameW = gameW;
    gl->gameH = gameH;
    gl->windowW = windowW;
    gl->windowH = windowH;

    // Bind the application surface
    int32_t appId = gl->base.runner->applicationSurfaceId;
    glBindFramebuffer(GL_FRAMEBUFFER, gl->surfaces[appId]);
    glViewport(0, 0, gameW, gameH);
    gl->base.CPortX = 0;
    gl->base.CPortY = 0;
    gl->base.CPortW = gameW;
    gl->base.CPortH = gameH;
}

void GLCommon_init(Renderer* renderer) {   
    GLRenderer* gl = (GLRenderer*) renderer; 
    DataWin* dataWin = renderer->dataWin;

    Matrix4f world;
    Matrix4f_identity(&world);
    renderer->gmlMatrices[MATRIX_WORLD] = world;

#if !defined(__EMSCRIPTEN__) && !defined(__ANDROID__) && !defined(PLATFORM_VITA) && !defined(__SWITCH__) && !defined(PLATFORM_PS3)
    gl_init_wrappers();
#endif

    gl->alphaTestEnable = false;
    gl->alphaTestRef = 0.0f;
    gl->colorWriteR = true;
    gl->colorWriteG = true;
    gl->colorWriteB = true;
    gl->colorWriteA = true;

    // Prepare texture slots for lazy loading (PNG decode deferred to first use)
#ifdef PLATFORM_PS3
    // TXTR is empty on PS3; page count comes from TEXTURES.BIN.
    gl->textureCount = PS3Textures_getPageCount();
#elif defined(PLATFORM_VITA)
    if (VitaTextures_Active())
        gl->textureCount = VitaTextures_GetPageCount();
    else
        gl->textureCount = dataWin->txtr.count;
#else
    gl->textureCount = dataWin->txtr.count;
#endif

    gl->glTextures = (GLuint *)safeMalloc(gl->textureCount * sizeof(GLuint));
    gl->textureWidths = (int32_t *)safeMalloc(gl->textureCount * sizeof(int32_t));
    gl->textureHeights = (int32_t *)safeMalloc(gl->textureCount * sizeof(int32_t));
    gl->textureLoaded = (bool *)safeMalloc(gl->textureCount * sizeof(bool));

    glGenTextures((GLsizei) gl->textureCount, gl->glTextures);

    for (uint32_t i = 0; gl->textureCount > i; i++) {
        gl->textureWidths[i] = 0;
        gl->textureHeights[i] = 0;
        gl->textureLoaded[i] = false;
    }

    GlPrimitive_reset(&gl->currentPrimitive);

    // Create 1x1 white pixel texture for primitive drawing (rectangles, lines, etc.)
    glGenTextures(1, &gl->whiteTexture);
    glBindTexture(GL_TEXTURE_2D, gl->whiteTexture);
    uint8_t whitePixel[4] = {255, 255, 255, 255};
    glTexImage2D(GL_TEXTURE_2D, 0, gl->textureFormat, 1, 1, 0, GL_RGBA, GL_UNSIGNED_BYTE, whitePixel);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST); //I believe the old way this was done was wrong
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);

    // Enable blending. Renderer-owned state is canonical GML bm_* even though
    // GL receives converted GLenum values.
    glEnable(GL_BLEND);
    gl->currentBlendMode = bm_normal;
    gl->currentBlendEquation = bm_eq_add;
    gl->currentSFactor = bm_src_alpha;
    gl->currentDFactor = bm_inv_src_alpha;
    gl->currentSFactorAlpha = bm_src_alpha;
    gl->currentDFactorAlpha = bm_inv_src_alpha;
    glBlendFunc(GLCommon_blendFactorToGL(gl->currentSFactor), GLCommon_blendFactorToGL(gl->currentDFactor));
    gl->blendEnable = true;

    // Save original counts so we know which slots are from data.win vs dynamic
    gl->originalTexturePageCount = gl->textureCount;
    gl->originalTpagCount = dataWin->tpag.count;
    gl->originalSpriteCount = dataWin->sprt.count;

    gl->surfaces = nullptr;
    gl->surfaceTexture = nullptr;
    gl->surfaceWidth = nullptr;
    gl->surfaceHeight = nullptr;
    gl->surfaceCount = 0;
}

bool GLCommon_validateStaticAssetCounts(Renderer* renderer, const char** outError) {
    if (outError != nullptr) *outError = nullptr;
    if (renderer == nullptr) {
        if (outError != nullptr) *outError = "static asset validation requires a renderer";
        return false;
    }
    GLRenderer* gl = (GLRenderer*)renderer;
    DataWin* dataWin = renderer->dataWin;
    if (dataWin == nullptr) {
        if (outError != nullptr) *outError = "static asset validation requires data.win inventory";
        return false;
    }
    if (gl->textureCount != gl->originalTexturePageCount) {
        if (outError != nullptr) *outError = "renderer texture page count diverged from data.win original";
        return false;
    }
    if (dataWin->txtr.count != gl->originalTexturePageCount) {
        if (outError != nullptr) *outError = "data.win TXTR count diverged from original texture page count";
        return false;
    }
    if (dataWin->tpag.count != gl->originalTpagCount) {
        if (outError != nullptr) *outError = "data.win TPAG count diverged from original";
        return false;
    }
    if (dataWin->sprt.count != gl->originalSpriteCount) {
        if (outError != nullptr) *outError = "data.win SPRT count diverged from original";
        return false;
    }
    return true;
}

void GLCommon_destroy(Renderer* renderer) {
    GLRenderer* gl = (GLRenderer*)renderer;
    VMBuiltins_resetD3D(renderer);
    GlPrimitive_reset(&gl->currentPrimitive);
    
    GLCommon_deleteDefaultFontTexture(&gl->defaultUI);

    glDeleteTextures(1, &gl->whiteTexture);
    glDeleteTextures((GLsizei) gl->textureCount, gl->glTextures);
    gl->textureCount = 0;
    
    for (uint32_t i = 0; gl->surfaceCount > i; i++) {
        if (gl->surfaceTexture[i] != 0) glDeleteTextures(1, &gl->surfaceTexture[i]);
        if (gl->surfaces[i] != 0) glDeleteFramebuffers(1, &gl->surfaces[i]);
    }
    gl->surfaceCount = 0;

    free(gl->surfaces);
    free(gl->surfaceTexture);
    free(gl->surfaceWidth);
    free(gl->surfaceHeight);

    free(gl->glTextures);
    free(gl->textureWidths);
    free(gl->textureHeights);
    free(gl->textureLoaded);

#ifndef PLATFORM_VITA
    free(gl->vertexData);
#endif

    free(gl);
}

void GLCommon_applyTexFilter(bool enable) {
    GLint filter = enable ? GL_LINEAR : GL_NEAREST;
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, filter);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, filter);
}

void GLCommon_setTexFilter(Renderer* renderer, bool enable) {
    if (renderer->texFilter == enable) return;
    GLRenderer* gl = (GLRenderer*) renderer;
    renderer->texFilter = enable;

    GLint previousBinding;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &previousBinding);
    for (uint32_t i = 0; i < gl->textureCount; i++) {
#ifdef PLATFORM_PS3
        if (i < gl->originalTexturePageCount) continue;
#endif
        if (!gl->textureLoaded[i] || !gl->glTextures[i]) continue;
        glBindTexture(GL_TEXTURE_2D, gl->glTextures[i]);
        GLCommon_applyTexFilter(enable);
    }
    for (uint32_t i = 0; i < gl->surfaceCount; i++) {
        if (!gl->surfaceTexture[i]) continue;
        glBindTexture(GL_TEXTURE_2D, gl->surfaceTexture[i]);
        GLCommon_applyTexFilter(enable);
    }
    glBindTexture(GL_TEXTURE_2D, (GLuint) previousBinding);
}

void GLCommon_forceTexFilter(Renderer* renderer, bool enable) {
    GLRenderer* gl = (GLRenderer*) renderer;
    renderer->texFilter = enable;

    GLint previousBinding;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &previousBinding);
    for (uint32_t i = 0; i < gl->textureCount; i++) {
#ifdef PLATFORM_PS3
        if (i < gl->originalTexturePageCount) continue;
#endif
        if (!gl->textureLoaded[i] || !gl->glTextures[i]) continue;
        glBindTexture(GL_TEXTURE_2D, gl->glTextures[i]);
        GLCommon_applyTexFilter(enable);
    }
    for (uint32_t i = 0; i < gl->surfaceCount; i++) {
        if (!gl->surfaceTexture[i]) continue;
        glBindTexture(GL_TEXTURE_2D, gl->surfaceTexture[i]);
        GLCommon_applyTexFilter(enable);
    }
    glBindTexture(GL_TEXTURE_2D, (GLuint) previousBinding);
}

void GLCommon_applyViewport(GLRenderer* gl, int32_t portX, int32_t portY, int32_t portW, int32_t portH) {
    glViewport(portX, portY, portW, portH);

    gl->base.CPortX = portX;
    gl->base.CPortY = portY;
    gl->base.CPortW = portW;
    gl->base.CPortH = portH;

    glEnable(GL_SCISSOR_TEST);
    glScissor(portX, portY, portW, portH);
}

void GLCommon_beginView(
    Renderer* renderer,
    int32_t portX, int32_t portY, int32_t portW, int32_t portH,
    GLuint activeTexture, GLApplyProjectionFunc glApplyProjection
) {
    GLRenderer* gl = (GLRenderer*) renderer;
    GLCommon_applyViewport(gl, portX, portY, portW, portH);
    int32_t viewCurrent = 0;
    if (gl->base.runner->viewsEnabled) {
        viewCurrent = gl->base.runner->viewCurrent;
    }
    RuntimeView* view = &gl->base.runner->views[viewCurrent];
    gl->base.cameraCurrent = view->cameraId;
    GMLCamera* camera = Runner_getCameraById(gl->base.runner, gl->base.cameraCurrent);
    glApplyProjection(renderer, &camera->viewMatrix,&camera->projectionMatrix);
    glActiveTexture(activeTexture);
}

void GLCommon_endView() {
    glDisable(GL_SCISSOR_TEST);
}

void GLCommon_beginGUI(
    Renderer* renderer, int32_t targetSurfaceId, GLuint hostFramebuffer, GLuint activeTexture, GLApplyProjectionFunc glApplyProjection,
    int32_t guiW, int32_t guiH, int32_t portX, int32_t portY, int32_t portW, int32_t portH
) {
    GLRenderer* gl = (GLRenderer*) renderer;
    if (targetSurfaceId == RENDER_TARGET_HOST_FRAMEBUFFER) {
        glBindFramebuffer(GL_FRAMEBUFFER, hostFramebuffer);
        int32_t sx, sy, ex, ey;
        GLCommon_computeLetterbox(guiW, guiH, portW, portH, &sx, &sy, &ex, &ey);
        glViewport(sx, sy, ex - sx, ey - sy);
        glScissor(sx, sy, ex - sx, ey - sy);
    } else {
        require(targetSurfaceId >= 0 && (uint32_t) targetSurfaceId < gl->surfaceCount);
        require(gl->surfaces[targetSurfaceId] != 0);
        int32_t glPortY = gl->gameH - portY - portH;
        GLCommon_applyViewport(gl, portX, glPortY, portW, portH);
    }

    glEnable(GL_SCISSOR_TEST);

    gl->base.cameraCurrent = GUI_CAMERA;
    GMLCamera* camera = &renderer->runner->guiCamera;
    camera->allocated = true;
    camera->viewX = 0.0;
    camera->viewY = 0.0;
    camera->viewWidth = guiW;
    camera->viewHeight = guiH;
    camera->borderX = 0;
    camera->borderY = 0;
    camera->speedX = 0;
    camera->speedY = 0;
    camera->objectId = -1;
    camera->viewAngle = 0;

    Matrix4f projectionMatrix;
    Matrix4f_Orthographic(&projectionMatrix, (float) guiW, (float) guiH, 32000.0, 0.0);

    Matrix4f viewMatrix;
    float x = (float) guiW * 0.5f;
    float y = (float) guiH * 0.5f;
    Matrix4f_identity(&viewMatrix);
    Matrix4f_LookAt(&viewMatrix, x, y, -16000.0, x, y, 16000.0, 0.0, 1.0, 0.0);
    camera->viewMatrix = viewMatrix;
    camera->projectionMatrix = projectionMatrix;
    glApplyProjection(renderer, &camera->viewMatrix, &camera->projectionMatrix);

    glActiveTexture(activeTexture);
}

void GLCommon_setGuiProjection(Renderer *renderer, bool renderingToUserSurface, GLApplyProjectionFunc glApplyProjection, int32_t guiW, int32_t guiH) {
    renderer->cameraCurrent = GUI_CAMERA;
    GMLCamera* camera = &renderer->runner->guiCamera;
    camera->allocated = true;
    camera->viewX = 0.0;
    camera->viewY = 0.0;
    camera->viewWidth = guiW;
    camera->viewHeight = guiH;
    camera->borderX = 0;
    camera->borderY = 0;
    camera->speedX = 0;
    camera->speedY = 0;
    camera->objectId = -1;
    camera->viewAngle = 0;

    //yeah no I have no idea how to do the GUI
    Matrix4f projectionMatrix;
    Matrix4f_Orthographic(&projectionMatrix, (float) guiW, (float) guiH, 32000.0, 0.0);

    if (renderingToUserSurface) Matrix4f_flipClipY(&projectionMatrix);
    Matrix4f viewMatrix;
    float x = (float) guiW * 0.5f;
    float y = (float) guiH * 0.5f;
    Matrix4f_identity(&viewMatrix);
    Matrix4f_LookAt(&viewMatrix, x, y, -16000.0, x, y, 16000.0, 0.0, 1.0, 0.0);
    camera->viewMatrix = viewMatrix;
    camera->projectionMatrix = projectionMatrix;
    glApplyProjection(renderer, &camera->viewMatrix, &camera->projectionMatrix);
}

// ===[ Letterbox blit ]===

void GLCommon_computeLetterbox(int32_t gameW, int32_t gameH, int32_t windowW, int32_t windowH, int32_t* outStartX, int32_t* outStartY, int32_t* outEndX, int32_t* outEndY) {
    int32_t effW, effH;
    if ((gameW * windowH) / gameH < windowW) {
        effW = (gameW * windowH) / gameH;
        effH = windowH;
    } else {
        effW = windowW;
        effH = (gameH * windowW) / gameW;
    }
    int32_t startX = (windowW - effW) / 2;
    int32_t startY = (windowH - effH) / 2;
    *outStartX = startX;
    *outStartY = startY;
    *outEndX = startX + effW;
    *outEndY = startY + effH;
}

void GLCommon_beginLetterboxBlit(GLuint fbo, GLuint hostFbo) {
    glBindFramebuffer(GL_READ_FRAMEBUFFER, fbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, hostFbo);
}

void GLCommon_endLetterboxBlit(int32_t fboWidth, int32_t fboHeight, int32_t gameW, int32_t gameH, int32_t windowW, int32_t windowH, GLuint hostFbo) {
    int32_t sx, sy, ex, ey;
    glClearColor(0.0, 0.0, 0.0, 1.0); //please remove if it breaks something like borders, it was just my quick-fix for the color to not be randomly changed
    GLCommon_computeLetterbox(gameW, gameH, windowW, windowH, &sx, &sy, &ex, &ey);

#ifdef PLATFORM_PS3
    ey = windowH - ey;
    sy = windowH - sy;
#endif

    glBlitFramebuffer(0, 0, fboWidth, fboHeight, sx, ey, ex, sy, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    glBindFramebuffer(GL_FRAMEBUFFER, hostFbo);
}

// ===[ Surface arrays ]===

uint32_t GLCommon_allocateSurfaceSlot(GLuint** surfaces, GLuint** surfaceTexture, int32_t** surfaceWidth, int32_t** surfaceHeight, uint32_t* count) {
    uint32_t newIndex = *count;
    (*count)++;
    *surfaces = (GLuint *)safeRealloc(*surfaces, *count * sizeof(GLuint));
    *surfaceTexture = (GLuint *)safeRealloc(*surfaceTexture, *count * sizeof(GLuint));
    *surfaceWidth = (int32_t *)safeRealloc(*surfaceWidth,   *count * sizeof(int32_t));
    *surfaceHeight = (int32_t *)safeRealloc(*surfaceHeight,  *count * sizeof(int32_t));
    (*surfaces)[newIndex]       = 0;
    (*surfaceTexture)[newIndex] = 0;
    (*surfaceWidth)[newIndex]   = 0;
    (*surfaceHeight)[newIndex]  = 0;
    return newIndex;
}

static bool glCommon_surfaceInstallError(const char** outError, const char* message) {
    if (outError != nullptr) *outError = message;
    return false;
}

static void glCommon_deleteSurfaceObjects(GLuint* surfaces, GLuint* surfaceTexture, GLuint* surfaceDepth, uint32_t count, GLCommonSurfaceDepthDeleteFunc deleteDepth) {
    for (uint32_t i = 0; i < count; i++) {
        if (surfaceDepth != nullptr && surfaceDepth[i] != 0 && deleteDepth != nullptr) deleteDepth(surfaceDepth[i]);
        if (surfaceTexture != nullptr && surfaceTexture[i] != 0) glDeleteTextures(1, &surfaceTexture[i]);
        if (surfaces != nullptr && surfaces[i] != 0) glDeleteFramebuffers(1, &surfaces[i]);
    }
}

static void glCommon_freeSurfaceArrays(GLuint* surfaces, GLuint* surfaceTexture, int32_t* surfaceWidth, int32_t* surfaceHeight, GLuint* surfaceDepth) {
    free(surfaces);
    free(surfaceTexture);
    free(surfaceWidth);
    free(surfaceHeight);
    free(surfaceDepth);
}

bool glCommon_uploadSurfaceRgbaTopDown(GLuint texture, int32_t width, int32_t height, const uint8_t* rgba) {
    if (texture == 0 || width <= 0 || height <= 0 || rgba == nullptr) return false;
    uint64_t rowBytes64 = (uint64_t)(uint32_t)width * UINT64_C(4);
    uint64_t totalBytes64 = rowBytes64 * (uint64_t)(uint32_t)height;
    if (totalBytes64 == 0 || totalBytes64 > SIZE_MAX) return false;
    size_t rowBytes = (size_t)rowBytes64;
    size_t totalBytes = (size_t)totalBytes64;
    uint8_t* flipped = (uint8_t*)malloc(totalBytes);
    if (flipped == nullptr) return false;
    for (int32_t y = 0; y < height; y++) {
        memcpy(flipped + (size_t)y * rowBytes,
               rgba + (size_t)(height - 1 - y) * rowBytes,
               rowBytes);
    }

    GLint previousTexture = 0;
    GLint previousUnpackAlignment = 4;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &previousTexture);
    glGetIntegerv(GL_UNPACK_ALIGNMENT, &previousUnpackAlignment);
    glBindTexture(GL_TEXTURE_2D, texture);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);
    while (glGetError() != GL_NO_ERROR) {
    }
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, flipped);
    GLenum uploadError = glGetError();
    glPixelStorei(GL_UNPACK_ALIGNMENT, previousUnpackAlignment);
    glBindTexture(GL_TEXTURE_2D, (GLuint)previousTexture);
    free(flipped);
    return uploadError == GL_NO_ERROR;
}

bool GLCommon_installSurfaceTable(GLRenderer* gl, const RendererSurfaceInstallSlot* slots, uint32_t slotCount, int32_t serializedApplicationSurfaceId, GLuint** surfaceDepthIo, GLCommonSurfaceDepthCreateFunc createDepth, GLCommonSurfaceDepthDeleteFunc deleteDepth, const char** outError) {
    return GLCommon_installSurfaceTableEx(gl, slots, slotCount, serializedApplicationSurfaceId, nullptr, surfaceDepthIo, createDepth, deleteDepth, outError);
}

bool GLCommon_installSurfaceTableEx(GLRenderer* gl, const RendererSurfaceInstallSlot* slots, uint32_t slotCount, int32_t serializedApplicationSurfaceId, const GLCommonSurfaceInstallOptions* options, GLuint** surfaceDepthIo, GLCommonSurfaceDepthCreateFunc createDepth, GLCommonSurfaceDepthDeleteFunc deleteDepth, const char** outError) {
    if (outError != nullptr) *outError = nullptr;
    if (gl == nullptr || (slots == nullptr && slotCount != 0u))
        return glCommon_surfaceInstallError(outError, "gl surface install received invalid arguments");
    if (surfaceDepthIo != nullptr && (createDepth == nullptr || deleteDepth == nullptr))
        return glCommon_surfaceInstallError(outError, "gl surface install requires depth renderbuffer hooks");

    for (uint32_t i = 0; i < slotCount; i++) {
        if (!slots[i].present) {
            if (slots[i].width != 0 || slots[i].height != 0)
                return glCommon_surfaceInstallError(outError, "gl surface install tombstone dimensions must be zero");
            if (slots[i].pixels != nullptr || slots[i].pixelLength != 0)
                return glCommon_surfaceInstallError(outError, "gl surface install tombstone pixel payload must be empty");
        } else {
            if (slots[i].width <= 0 || slots[i].height <= 0)
                return glCommon_surfaceInstallError(outError, "gl surface install live slot dimensions must be positive");
            bool hasPixels = slots[i].pixels != nullptr || slots[i].pixelLength != 0;
            if (hasPixels) {
                if (slots[i].pixels == nullptr || slots[i].pixelLength == 0)
                    return glCommon_surfaceInstallError(outError, "gl surface install pixel payload is incomplete");
                uint64_t expectedLength = (uint64_t)(uint32_t)slots[i].width * (uint64_t)(uint32_t)slots[i].height * UINT64_C(4);
                if (slots[i].pixelLength != expectedLength)
                    return glCommon_surfaceInstallError(outError, "gl surface install pixel payload length mismatch");
            }
        }
    }
    if (serializedApplicationSurfaceId != APPLICATION_SURFACE_ID) {
        if (serializedApplicationSurfaceId < 0 || (uint32_t)serializedApplicationSurfaceId >= slotCount ||
            !slots[serializedApplicationSurfaceId].present ||
            slots[serializedApplicationSurfaceId].width <= 0 ||
            slots[serializedApplicationSurfaceId].height <= 0)
            return glCommon_surfaceInstallError(outError, "gl surface install application surface id does not reference a live positive-dimension slot");
    }

    GLint previousFramebufferBinding = 0;
    GLint previousTextureBinding = 0;
    GLint previousRenderbufferBinding = 0;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &previousFramebufferBinding);
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &previousTextureBinding);
#ifdef GL_RENDERBUFFER_BINDING
    glGetIntegerv(GL_RENDERBUFFER_BINDING, &previousRenderbufferBinding);
#endif

    GLuint* newSurfaces = nullptr;
    GLuint* newSurfaceTexture = nullptr;
    int32_t* newSurfaceWidth = nullptr;
    int32_t* newSurfaceHeight = nullptr;
    GLuint* newSurfaceDepth = nullptr;
    if (slotCount != 0u) {
        newSurfaces = (GLuint*)calloc((size_t)slotCount, sizeof(GLuint));
        newSurfaceTexture = (GLuint*)calloc((size_t)slotCount, sizeof(GLuint));
        newSurfaceWidth = (int32_t*)calloc((size_t)slotCount, sizeof(int32_t));
        newSurfaceHeight = (int32_t*)calloc((size_t)slotCount, sizeof(int32_t));
        if (surfaceDepthIo != nullptr) newSurfaceDepth = (GLuint*)calloc((size_t)slotCount, sizeof(GLuint));
        if (newSurfaces == nullptr || newSurfaceTexture == nullptr || newSurfaceWidth == nullptr || newSurfaceHeight == nullptr ||
            (surfaceDepthIo != nullptr && newSurfaceDepth == nullptr)) {
            glCommon_freeSurfaceArrays(newSurfaces, newSurfaceTexture, newSurfaceWidth, newSurfaceHeight, newSurfaceDepth);
            return glCommon_surfaceInstallError(outError, "gl surface install allocation failed");
        }
    }

    const char* failureMessage = nullptr;
    for (uint32_t i = 0; i < slotCount && failureMessage == nullptr; i++) {
        if (!slots[i].present) continue;
        int32_t width = slots[i].width;
        int32_t height = slots[i].height;

        glGenFramebuffers(1, &newSurfaces[i]);
        if (newSurfaces[i] == 0) {
            failureMessage = "gl surface install framebuffer creation failed";
            break;
        }
        glGenTextures(1, &newSurfaceTexture[i]);
        if (newSurfaceTexture[i] == 0) {
            failureMessage = "gl surface install texture creation failed";
            break;
        }

        int32_t textureWidth = width;
        int32_t textureHeight = height;
        if (options != nullptr && options->textureSize != nullptr) {
            options->textureSize(gl, width, height, &textureWidth, &textureHeight);
        }
        if (textureWidth < width || textureHeight < height || textureWidth <= 0 || textureHeight <= 0) {
            failureMessage = "gl surface install backend texture dimensions are invalid";
            break;
        }

        glBindTexture(GL_TEXTURE_2D, newSurfaceTexture[i]);
        glTexImage2D(GL_TEXTURE_2D, 0, GLCommon_surfaceInternalFormat(gl), textureWidth, textureHeight, 0, GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
        bool isPOT = (textureWidth & (textureWidth - 1)) == 0 && (textureHeight & (textureHeight - 1)) == 0;
        GLint wrapMode = isPOT ? GL_REPEAT : GL_CLAMP_TO_EDGE;
        if (options != nullptr && options->textureWrapMode != 0) wrapMode = options->textureWrapMode;
        GLCommon_applyTexFilter(gl->base.texFilter);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, wrapMode);
        glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, wrapMode);

        glBindFramebuffer(GL_FRAMEBUFFER, newSurfaces[i]);
        glFramebufferTexture2D(GL_FRAMEBUFFER, GL_COLOR_ATTACHMENT0, GL_TEXTURE_2D, newSurfaceTexture[i], 0);

        if (surfaceDepthIo != nullptr) {
            const char* depthError = nullptr;
            if (!createDepth(textureWidth, textureHeight, &newSurfaceDepth[i], &depthError)) {
                failureMessage = depthError != nullptr ? depthError : "gl surface install depth renderbuffer creation failed";
                break;
            }
            if (newSurfaceDepth[i] == 0) {
                failureMessage = "gl surface install depth renderbuffer creation failed";
                break;
            }
        }

        if (glCheckFramebufferStatus(GL_FRAMEBUFFER) != GL_FRAMEBUFFER_COMPLETE) {
            failureMessage = "gl surface install framebuffer is incomplete";
            break;
        }
        newSurfaceWidth[i] = width;
        newSurfaceHeight[i] = height;
        if (slots[i].pixels != nullptr &&
            !glCommon_uploadSurfaceRgbaTopDown(newSurfaceTexture[i], width, height, slots[i].pixels)) {
            failureMessage = "gl surface install pixel upload failed";
            break;
        }
    }

    if (failureMessage != nullptr) {
        glCommon_deleteSurfaceObjects(newSurfaces, newSurfaceTexture, newSurfaceDepth, slotCount, deleteDepth);
        glCommon_freeSurfaceArrays(newSurfaces, newSurfaceTexture, newSurfaceWidth, newSurfaceHeight, newSurfaceDepth);
        glBindTexture(GL_TEXTURE_2D, (GLuint)previousTextureBinding);
#ifdef GL_RENDERBUFFER_BINDING
        glBindRenderbuffer(GL_RENDERBUFFER, (GLuint)previousRenderbufferBinding);
#endif
        glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)previousFramebufferBinding);
        return glCommon_surfaceInstallError(outError, failureMessage);
    }

    GLuint* oldSurfaceDepth = surfaceDepthIo != nullptr ? *surfaceDepthIo : nullptr;
    int32_t previousFramebufferSlot = -1;
    int32_t previousTextureSlot = -1;
    int32_t previousRenderbufferSlot = -1;
    for (uint32_t i = 0; i < gl->surfaceCount; i++) {
        if (previousFramebufferBinding != 0 && gl->surfaces[i] == (GLuint)previousFramebufferBinding) previousFramebufferSlot = (int32_t)i;
        if (previousTextureBinding != 0 && gl->surfaceTexture[i] == (GLuint)previousTextureBinding) previousTextureSlot = (int32_t)i;
        if (oldSurfaceDepth != nullptr && previousRenderbufferBinding != 0 && oldSurfaceDepth[i] == (GLuint)previousRenderbufferBinding) previousRenderbufferSlot = (int32_t)i;
    }

    glCommon_deleteSurfaceObjects(gl->surfaces, gl->surfaceTexture, oldSurfaceDepth, gl->surfaceCount, deleteDepth);
    free(gl->surfaces);
    free(gl->surfaceTexture);
    free(gl->surfaceWidth);
    free(gl->surfaceHeight);
    if (surfaceDepthIo != nullptr) free(oldSurfaceDepth);

    gl->surfaces = newSurfaces;
    gl->surfaceTexture = newSurfaceTexture;
    gl->surfaceWidth = newSurfaceWidth;
    gl->surfaceHeight = newSurfaceHeight;
    gl->surfaceCount = slotCount;
    if (surfaceDepthIo != nullptr) *surfaceDepthIo = newSurfaceDepth;

    GLuint restoreFramebuffer = (GLuint)previousFramebufferBinding;
    GLuint restoreTexture = (GLuint)previousTextureBinding;
    GLuint restoreRenderbuffer = (GLuint)previousRenderbufferBinding;
    if (previousFramebufferSlot >= 0)
        restoreFramebuffer = (uint32_t)previousFramebufferSlot < slotCount && newSurfaces != nullptr ? newSurfaces[previousFramebufferSlot] : 0;
    if (previousTextureSlot >= 0)
        restoreTexture = (uint32_t)previousTextureSlot < slotCount && newSurfaceTexture != nullptr ? newSurfaceTexture[previousTextureSlot] : 0;
    if (previousRenderbufferSlot >= 0)
        restoreRenderbuffer = (uint32_t)previousRenderbufferSlot < slotCount && newSurfaceDepth != nullptr ? newSurfaceDepth[previousRenderbufferSlot] : 0;

    glBindTexture(GL_TEXTURE_2D, restoreTexture);
#ifdef GL_RENDERBUFFER_BINDING
    glBindRenderbuffer(GL_RENDERBUFFER, restoreRenderbuffer);
#endif
    glBindFramebuffer(GL_FRAMEBUFFER, restoreFramebuffer);
    return true;
}

#if ENABLE_P1B_SPIKES
void GLCommon_spikeResetSurfaceTable(GLuint** surfaces, GLuint** surfaceTexture, int32_t** surfaceWidth, int32_t** surfaceHeight, uint32_t* count) {
    if (surfaces == nullptr || surfaceTexture == nullptr || surfaceWidth == nullptr || surfaceHeight == nullptr || count == nullptr) return;

    // Drop GL bindings before deleting objects so a restore never leaves a dangling
    // FBO/texture name installed in the context. This helper is intentionally not
    // used by normal gameplay; it is the common half of the save-state spike seam.
    glBindFramebuffer(GL_FRAMEBUFFER, 0);
    glBindTexture(GL_TEXTURE_2D, 0);

    for (uint32_t i = 0; i < *count; i++) {
        if ((*surfaceTexture)[i] != 0) glDeleteTextures(1, &(*surfaceTexture)[i]);
        if ((*surfaces)[i] != 0) glDeleteFramebuffers(1, &(*surfaces)[i]);
    }

    free(*surfaces);
    free(*surfaceTexture);
    free(*surfaceWidth);
    free(*surfaceHeight);
    *surfaces = nullptr;
    *surfaceTexture = nullptr;
    *surfaceWidth = nullptr;
    *surfaceHeight = nullptr;
    *count = 0;
}
#endif

// Resolves a surface ID to its FBO handle and dimensions. Returns false for out-of-range or freed surfaces.
static bool resolveSurfaceFBO(GLuint* surfaces, int32_t* surfaceWidth, int32_t* surfaceHeight, uint32_t count, int32_t id, GLuint* outFbo, int32_t* outW, int32_t* outH) {
    if (0 > id || (uint32_t) id >= count) return false;
    if (surfaces[id] == 0) return false;
    *outFbo = surfaces[id];
    *outW = surfaceWidth[id];
    *outH = surfaceHeight[id];
    return true;
}

void GLCommon_surfaceBlit(GLuint* surfaces, int32_t* surfaceWidth, int32_t* surfaceHeight, uint32_t count, int32_t dstId, int32_t dstX, int32_t dstY, int32_t srcId, int32_t srcX, int32_t srcY, int32_t srcW, int32_t srcH, bool part) {
    GLuint srcFbo, dstFbo;
    int32_t srcFboW, srcFboH;
    MAYBE_UNUSED int32_t dstFboW, dstFboH;

    if (!resolveSurfaceFBO(surfaces, surfaceWidth, surfaceHeight, count, srcId, &srcFbo, &srcFboW, &srcFboH))
        return;

    if (!resolveSurfaceFBO(surfaces, surfaceWidth, surfaceHeight, count, dstId, &dstFbo, &dstFboW, &dstFboH))
        return;

    int originalFramebufferBinding;

    // Yes, in OpenGL you need to use _BINDING to query things
    glGetIntegerv(GL_DRAW_FRAMEBUFFER_BINDING, &originalFramebufferBinding);

    GLboolean scissorWasEnabled = glIsEnabled(GL_SCISSOR_TEST);
    if (scissorWasEnabled) glDisable(GL_SCISSOR_TEST);

    glBindFramebuffer(GL_READ_FRAMEBUFFER, srcFbo);
    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, dstFbo);

    if (part) {
        // GL Y is bottom-up; convert GML's top-down (srcX, srcY) source rect.
        int32_t srcY0 = srcY;
        glBlitFramebuffer(srcX, srcY0, srcX + srcW, srcY0 + srcH, dstX, dstY, dstX + srcW, dstY + srcH, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    } else {
        glBlitFramebuffer(0, 0, srcFboW, srcFboH, dstX, dstY, dstX + srcFboW, dstY + srcFboH, GL_COLOR_BUFFER_BIT, GL_NEAREST);
    }

    glBindFramebuffer(GL_DRAW_FRAMEBUFFER, originalFramebufferBinding);
    if (scissorWasEnabled) glEnable(GL_SCISSOR_TEST);
}

bool GLCommon_surfaceGetPixels(GLuint* surfaces, int32_t* surfaceWidth, int32_t* surfaceHeight, uint32_t count, int32_t surfaceId, uint8_t* outRGBA) {
    if (0 > surfaceId || (uint32_t) surfaceId >= count)
        return false;

    if (surfaces[surfaceId] == 0)
        return false;

    int32_t w = surfaceWidth[surfaceId];
    int32_t h = surfaceHeight[surfaceId];
    if (0 >= w || 0 >= h)
        return false;

    GLint prevFbo = 0;
    glGetIntegerv(GL_FRAMEBUFFER_BINDING, &prevFbo);
    GLint prevPackAlign = 4;
    glGetIntegerv(GL_PACK_ALIGNMENT, &prevPackAlign);

    glBindFramebuffer(GL_FRAMEBUFFER, surfaces[surfaceId]);
    glPixelStorei(GL_PACK_ALIGNMENT, 1);

    uint8_t* tmp = (uint8_t *)safeMalloc((size_t) w * (size_t) h * 4);
    glReadPixels(0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, tmp);

    // OpenGL reads bottom-up; native expects y=0 at the top
    int32_t rowBytes = w * 4;
    for (int32_t py = 0; h > py; py++) {
        memcpy(outRGBA + (size_t) py * (size_t) rowBytes, tmp + (size_t) (h - 1 - py) * (size_t) rowBytes, (size_t) rowBytes);
    }
    free(tmp);

    glPixelStorei(GL_PACK_ALIGNMENT, prevPackAlign);
    glBindFramebuffer(GL_FRAMEBUFFER, (GLuint) prevFbo);
    return true;
}

bool GLCommon_surfaceSetPixels(Renderer* renderer, int32_t surfaceId, const uint8_t* rgba) {
    GLRenderer* gl = (GLRenderer*)renderer;
    if (rgba == nullptr || surfaceId < 0 || (uint32_t)surfaceId >= gl->surfaceCount ||
        gl->surfaces[surfaceId] == 0 || gl->surfaceTexture[surfaceId] == 0) return false;

    int32_t w = gl->surfaceWidth[surfaceId];
    int32_t h = gl->surfaceHeight[surfaceId];
    if (w <= 0 || h <= 0 || (size_t)w > ((size_t)-1) / 4 / (size_t)h) return false;

    // Complete queued draws before replacing the pixels of their render target.
    renderer->vtable->flush(renderer);
    return glCommon_uploadSurfaceRgbaTopDown(gl->surfaceTexture[surfaceId], w, h, rgba);
}

void GLCommon_surfaceUploadPixels(Renderer* renderer, int32_t surfaceId, int32_t w, int32_t h, const uint8_t* rgba) {
    GLRenderer* gl = (GLRenderer*)renderer;
    if (gl->surfaceTexture == nullptr || surfaceId < 0 || (uint32_t)surfaceId >= gl->surfaceCount) return;
    if (gl->surfaceTexture[surfaceId] == 0) return;
    glBindTexture(GL_TEXTURE_2D, gl->surfaceTexture[surfaceId]);
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, 0, w, h, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
}

#ifndef PLATFORM_PS3

// ===[ GL version queries ]===

GLVer GLCommon_getGLVersion(void) {
    GLVer v = {0, 0, false};
    const char* ver = (const char*)glGetString(GL_VERSION);
    if (!ver) return v;
    if (strstr(ver, "OpenGL ES")) v.isGLES = true;
    const char* p = ver;
    while (*p && (*p < '0' || *p > '9')) p++;
    if (*p) {
        v.major = *p - '0';
        ++p;
        if (*p == '.') ++p;
        v.minor = *p - '0';
    }
    return v;
}

#endif

// ===[ Blend mode translation ]===

GLenum GLCommon_blendFactorToGL(int factor) {
    switch (factor) {
        case bm_zero:           return GL_ZERO;
        default:
        case bm_one:            return GL_ONE;
        case bm_src_color:      return GL_SRC_COLOR;
        case bm_inv_src_color:  return GL_ONE_MINUS_SRC_COLOR;
        case bm_src_alpha:      return GL_SRC_ALPHA;
        case bm_inv_src_alpha:  return GL_ONE_MINUS_SRC_ALPHA;
        case bm_dest_alpha:     return GL_DST_ALPHA;
        case bm_inv_dest_alpha: return GL_ONE_MINUS_DST_ALPHA;
        case bm_dest_color:     return GL_DST_COLOR;
        case bm_inv_dest_color: return GL_ONE_MINUS_DST_COLOR;
        case bm_src_alpha_sat:  return GL_SRC_ALPHA_SATURATE;
    }
}

int32_t GLCommon_blendModeToEquation(int mode) {
    // Preserve the legacy simple-mode GL mapping exactly. In particular,
    // bm_max historically uses the add equation in this engine.
    switch (mode) {
        default:
        case bm_normal:           return bm_eq_add;
        case bm_add:              return bm_eq_add;
        case bm_subtract:         return bm_eq_add;
        case bm_reverse_subtract: return bm_eq_reverse_subtract;
        case bm_min:              return bm_eq_min;
        case bm_max:              return bm_eq_add;
    }
}

int32_t GLCommon_blendModeToSFactor(int mode) {
    switch (mode) {
        default:
        case bm_normal:           return bm_src_alpha;
        case bm_add:              return bm_src_alpha;
        case bm_subtract:         return bm_zero;
        case bm_reverse_subtract: return bm_src_alpha;
        case bm_min:              return bm_one;
        case bm_max:              return bm_src_alpha;
    }
}

int32_t GLCommon_blendModeToDFactor(int mode) {
    switch (mode) {
        default:
        case bm_normal:           return bm_inv_src_alpha;
        case bm_add:              return bm_one;
        case bm_subtract:         return bm_inv_src_color;
        case bm_reverse_subtract: return bm_one;
        case bm_min:              return bm_one;
        case bm_max:              return bm_inv_src_color;
    }
}

GLenum GLCommon_blendEquationToGL(int equation) {
    switch (equation) {
        default:
        case bm_eq_add:              return GL_FUNC_ADD;
        case bm_eq_subtract:         return GL_FUNC_SUBTRACT;
        case bm_eq_reverse_subtract: return GL_FUNC_REVERSE_SUBTRACT;
        case bm_eq_min:              return GL_MIN;
        case bm_eq_max:              return GL_MAX;
    }
}

// Primitive

void GlPrimitive_reset(GlPrimitive* primitive) {
    primitive->type = PRIMITIVE_NONE;
    primitive->vertexCount = 0;
    primitive->textureId = 0;
    primitive->hasTexture = false;
}

static void _primitiveBeginEx(GlPrimitive* primitive, int32_t type, GLuint textureId, GLuint fallbackTexture) {
    primitive->type = type;
    primitive->vertexCount = 0;
    primitive->hasTexture = (textureId != 0);
    primitive->textureId = primitive->hasTexture
        ? textureId
        : fallbackTexture;
}

void GLCommon_primitiveBegin(GlPrimitive* primitive, int32_t type, int32_t textureId) {
    _primitiveBeginEx(primitive, type, textureId, 0);
}

void GLCommon_primitiveBeginTexture(GLRenderer* gl, int32_t primitiveType, GLuint resolvedTexture) {
    _primitiveBeginEx(&gl->currentPrimitive, primitiveType, resolvedTexture, gl->whiteTexture);
}

bool GLCommon_primitivePrepare(
    GlPrimitive* primitive, GLuint whiteTexture,
    GLenum* mode, GLuint* textureId
) {
    if (primitive->vertexCount <= 0)
        return false;

    switch (primitive->type) {
        case PRIMITIVE_POINTS: *mode = GL_POINTS; break;
        case PRIMITIVE_LINES: *mode = GL_LINES; break;
        case PRIMITIVE_LINE_STRIP: *mode = GL_LINE_STRIP; break;
        case PRIMITIVE_TRIANGLES: *mode = GL_TRIANGLES; break;
        case PRIMITIVE_TRIANGLE_STRIP: *mode = GL_TRIANGLE_STRIP; break;
        case PRIMITIVE_TRIANGLE_FAN: *mode = GL_TRIANGLE_FAN; break;
        default: return false;
    }

    *textureId = primitive->hasTexture
        ? primitive->textureId
        : whiteTexture;

    return true;
}

void GLCommon_drawVertex(
    GLRenderer* gl,
    float x, float y, float z,
    uint32_t color, float alpha,
    float u, float v
) {
    int32_t vertexCount = gl->currentPrimitive.vertexCount;
    GlVertex* vertex = &gl->vertexData[vertexCount];

    vertex->x = x;
    vertex->y = y;
    vertex->z = z;

    vertex->u = u;
    vertex->v = v;

    vertex->r = (uint8_t)BGR_R(color);
    vertex->g = (uint8_t)BGR_G(color);
    vertex->b = (uint8_t)BGR_B(color);
    vertex->a = floatToUnormByte(alpha);

    gl->currentPrimitive.vertexCount++;
}

// ===[ Default UI font (drawTextUI) ]===

void GLCommon_initDefaultUIFont(GLDefaultUIFont* ui) {
    if (ui->initialized) return;
    ui->initialized = true;

    DefaultFont_initialize(&ui->font, ui->glyphs, DEFAULT_FONT_UI);

    ui->tpag.present = true;
    ui->tpag.sourceX = 0;
    ui->tpag.sourceY = 0;
    ui->tpag.sourceWidth = DEFAULTFONT_ATLAS_W;
    ui->tpag.sourceHeight = DEFAULTFONT_ATLAS_H;
    ui->tpag.targetX = 0;
    ui->tpag.targetY = 0;
    ui->tpag.targetWidth = DEFAULTFONT_ATLAS_W;
    ui->tpag.targetHeight = DEFAULTFONT_ATLAS_H;
    ui->tpag.boundingWidth = DEFAULTFONT_ATLAS_W;
    ui->tpag.boundingHeight = DEFAULTFONT_ATLAS_H;
    ui->tpag.texturePageId = -1;
}

bool GLCommon_ensureDefaultFontTexture(GLRenderer* gl, GLDefaultUIFont* ui) {
    if (ui->texture != 0) return true;

    glGenTextures(1, &ui->texture);
    if (ui->texture == 0) return false;

    uint8_t* rgba = (uint8_t *)safeMalloc(DEFAULT_FONT_RGBA_BYTES);
    if (rgba == nullptr) return false;
    DefaultFont_writeRGBA(rgba);

    glBindTexture(GL_TEXTURE_2D, ui->texture);
    glTexImage2D(GL_TEXTURE_2D, 0, gl->textureFormat, DEFAULTFONT_ATLAS_W, DEFAULTFONT_ATLAS_H, 0, GL_RGBA, GL_UNSIGNED_BYTE, rgba);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_LINEAR);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_S, GL_CLAMP_TO_EDGE);
    glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_WRAP_T, GL_CLAMP_TO_EDGE);
    glBindTexture(GL_TEXTURE_2D, 0);
    free(rgba);
    return true;
}

void GLCommon_deleteDefaultFontTexture(GLDefaultUIFont* ui) {
    if (ui->texture != 0) {
        glDeleteTextures(1, &ui->texture);
        ui->texture = 0;
    }
}
