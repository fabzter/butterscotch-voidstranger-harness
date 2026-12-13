#include "gl_renderer.h"
#include "input_recording.h"
#include "log.h"
#include "platformdefs.h"
#include "runner_mouse_mapping.h"
#include "utils.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// This host harness exercises the real modern-GL surface implementation in a
// hidden SDL GL window. It intentionally does not link the whole runner or a
// data.win parser: texture/font decoding, D3D, input playback, and runner
// event machinery are outside the surface path under test. The stubs below
// are link-closure seams only; GLRenderer_create, glCreateSurface,
// glSurfaceFree, GLCommon_surfaceGetPixels, GLCommon_surfaceSetPixels, and
// GLCommon_surfaceUploadPixels are the real production implementations.

void platformLog(const logType type, const char* format, va_list va) {
    FILE* out = type == LOG_TYPE_NORMAL ? stdout : stderr;
    vfprintf(out, format, va);
}

// SDL2 backend globals normally owned by loop.c/input playback.
enum GraphicsAPI gfx = MODERN_GL;
InputRecording* globalInputRecording = nullptr;

bool InputRecording_isPlaybackActive(InputRecording* recording) {
    (void) recording;
    return false;
}

bool InputRecording_playbackHasMouse(InputRecording* recording) {
    (void) recording;
    return false;
}

bool InputRecording_playbackHasGamepads(InputRecording* recording) {
    (void) recording;
    return false;
}

void RunnerKeyboard_onKeyDown(RunnerKeyboardState* kb, int32_t gmlKeyCode) {
    (void) kb;
    (void) gmlKeyCode;
}

void RunnerKeyboard_onKeyUp(RunnerKeyboardState* kb, int32_t gmlKeyCode) {
    (void) kb;
    (void) gmlKeyCode;
}

void RunnerKeyboard_onCharacter(RunnerKeyboardState* kb, unsigned int character) {
    (void) kb;
    (void) character;
}

void RunnerMouse_onButtonDown(RunnerMouseState* mouse, int32_t button) {
    (void) mouse;
    (void) button;
}

void RunnerMouse_onButtonUp(RunnerMouseState* mouse, int32_t button) {
    (void) mouse;
    (void) button;
}

void RunnerMouse_onWheel(RunnerMouseState* mouse, double yoffset) {
    (void) mouse;
    (void) yoffset;
}

// data.win/texture decode seams: the harness has zero texture pages, sprites,
// shaders, and external files, so none of these paths can be reached by the
// surface proof. They exist only because gl_renderer.c is linked as one TU.
uint32_t DataWin_allocSpriteSlot(DataWin* dw, uint32_t startIndex) {
    (void) dw;
    return startIndex;
}

bool DataWin_isVersionAtLeast(const DataWin* dw, uint32_t major, uint32_t minor, uint32_t release, uint32_t build) {
    const DetectedFormat* f = &dw->detectedFormat;
    if (f->major != major) return f->major > major;
    if (f->minor != minor) return f->minor > minor;
    if (f->release != release) return f->release > release;
    return f->build >= build;
}

void DataWin_loadTxtrIfNeeded(DataWin* dw, uint32_t textureId) {
    (void) dw;
    (void) textureId;
}

uint8_t* ImageDecoder_decodeToRgba(const uint8_t* blob, size_t blobSize, bool gm2022_5, int* outW, int* outH) {
    (void) blob;
    (void) blobSize;
    (void) gm2022_5;
    (void) outW;
    (void) outH;
    return nullptr;
}

// D3D is impossible in this harness (renderer->d3d stays null). Match the
// null-state behavior needed by renderer teardown/view hooks without linking
// the VM builtin translation unit.
void VMBuiltins_resetD3D(Renderer* renderer) {
    if (renderer == nullptr) return;
    renderer->drawDepth = 0;
    renderer->legacyTextureCoordinates = false;
}

void VMBuiltins_applyD3DDefaultView(Renderer* renderer, float x, float y, float width, float height, float angle) {
    (void) renderer;
    (void) x;
    (void) y;
    (void) width;
    (void) height;
    (void) angle;
}

// Camera helpers are link-closure seams because glSetRenderTarget lives in the
// same gl_renderer.c translation unit. They are copied verbatim from the runner
// implementation, but this pixel proof seeds the surface through direct GL so the
// camera/projection stack is outside the measurement path.
GMLCamera* Runner_getCameraById(Runner* runner, int32_t id) {
    return (GMLCamera*) RunnerMouseMapping_getCameraById(runner, id);
}

void Runner_updateCameraViewSimple(GMLCamera* camera) {
    float x = camera->viewX + camera->viewWidth / 2;
    float y = camera->viewY + camera->viewHeight / 2;
    Matrix4f viewMatrix;
    Matrix4f_identity(&viewMatrix);
    Matrix4f_LookAt(&viewMatrix, x, y, -16000.0, x, y, 16000.0, 0.0, 1.0, 0.0);
    Matrix4f_translate(&viewMatrix, x, y, 0.0f);
    Matrix4f_rotateZ(&viewMatrix, -camera->viewAngle * (float) M_PI / 180.0f);
    Matrix4f_translate(&viewMatrix, -x, -y, 0.0f);

    Matrix4f projectionMatrix;
    Matrix4f_Orthographic(&projectionMatrix, (float) camera->viewWidth, -((float) camera->viewHeight), 32000.0, 0.0);

    camera->viewMatrix = viewMatrix;
    camera->projectionMatrix = projectionMatrix;
}

static int failures = 0;

#define CHECK_TRUE(condition, message) \
    do { \
        if (!(condition)) { \
            fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, message); \
            failures++; \
        } \
    } while (0)

#define CHECK_I64(actual, expected, message) \
    do { \
        int64_t actualValue = (int64_t) (actual); \
        int64_t expectedValue = (int64_t) (expected); \
        if (actualValue != expectedValue) { \
            fprintf(stderr, "FAIL %s:%d: %s (actual=%lld expected=%lld)\n", \
                __FILE__, __LINE__, message, (long long) actualValue, (long long) expectedValue); \
            failures++; \
        } \
    } while (0)

enum {
    APP_W = 32,
    APP_H = 24,
    SURF_W = 64,
    SURF_H = 48,
};

static bool initHiddenGl(void) {
    gfx = MODERN_GL;
    if (!platformInit(APP_W, APP_H, "spike-surface-pixels", true, false)) {
        fprintf(stderr, "FAIL: platformInit(headless hidden GL) failed\n");
        return false;
    }

    glGetString = (PFNGLGETSTRINGPROC) platformGetProcAddress("glGetString");
    if (!glGetString) {
        fprintf(stderr, "FAIL: platformGetProcAddress(glGetString) returned null\n");
        return false;
    }

    GLVer version = GLCommon_getGLVersion();
    bool loaded = version.isGLES
        ? gladLoadGLES2Loader(platformGetProcAddress)
        : gladLoadGLLoader(platformGetProcAddress);
    if (!loaded) {
        fprintf(stderr, "FAIL: glad loader failed\n");
        return false;
    }
    return true;
}

static size_t pixelByteCount(void) {
    return (size_t) SURF_W * (size_t) SURF_H * 4u;
}

static const uint8_t* pixelAt(const uint8_t* pixels, int32_t x, int32_t y) {
    return pixels + ((size_t) y * (size_t) SURF_W + (size_t) x) * 4u;
}

static uint64_t fnv1a64(const uint8_t* bytes, size_t length) {
    uint64_t hash = 1469598103934665603ULL;
    for (size_t i = 0; i < length; i++) {
        hash ^= bytes[i];
        hash *= 1099511628211ULL;
    }
    return hash;
}

static void checkPixel(const uint8_t* pixels, int32_t x, int32_t y, uint8_t r, uint8_t g, uint8_t b, uint8_t a, const char* label) {
    const uint8_t* p = pixelAt(pixels, x, y);
    if (p[0] != r || p[1] != g || p[2] != b || p[3] != a) {
        fprintf(stderr,
            "FAIL %s:%d: %s pixel(%d,%d) actual=(%u,%u,%u,%u) expected=(%u,%u,%u,%u)\n",
            __FILE__, __LINE__, label, x, y, p[0], p[1], p[2], p[3], r, g, b, a);
        failures++;
    }
}

static void checkAsymmetricPattern(const uint8_t* pixels) {
    checkPixel(pixels, 0, 0, 255, 0, 0, 255, "top-left red");
    checkPixel(pixels, SURF_W - 1, 0, 255, 0, 0, 255, "top-right red");
    checkPixel(pixels, 0, SURF_H - 1, 0, 0, 255, 255, "bottom-left blue");
    checkPixel(pixels, SURF_W - 1, SURF_H - 1, 0, 0, 255, 255, "bottom-right blue");

    const uint8_t* upperMiddle = pixelAt(pixels, SURF_W / 2, 1);
    const uint8_t* lowerMiddle = pixelAt(pixels, SURF_W / 2, SURF_H - 2);
    CHECK_TRUE(upperMiddle[1] != lowerMiddle[1], "middle vertical gradient has different upper/lower green values");
    CHECK_TRUE(memcmp(pixelAt(pixels, 0, 0), pixelAt(pixels, 0, SURF_H - 1), 4) != 0,
        "top and bottom rows are vertically asymmetric");
}


// ---------------------------------------------------------------------------
// Mid-build surface-install fault-injection hooks (T4 fix round 1, P1).
//
// GLCommon_installSurfaceTable takes its depth renderbuffer hooks as
// parameters; production passes glModernCreateSurfaceDepth through
// glInstallSurfaceTable. These wrappers replicate that hook's exact GL call
// sequence and add a call-indexed failure plus spies, so the failure happens
// genuinely mid-build inside the real builder while it holds real temporary
// FBO/texture/depth objects.
// ---------------------------------------------------------------------------

enum { DEPTH_SPY_MAX = 8 };

static int depthCreateCalls = 0;
static int depthDeleteCalls = 0;
static int failAtCreateCall = -1; // 1-based createDepth call index to fail; -1 = never
static GLuint spyFramebufferAtCreate[DEPTH_SPY_MAX];
static GLuint spyTextureAtCreate[DEPTH_SPY_MAX];
static GLuint depthCreatedIds[DEPTH_SPY_MAX];
static int depthCreatedCount = 0;
static GLuint depthDeletedIds[DEPTH_SPY_MAX];
static int depthDeletedCount = 0;

static void resetDepthFaultHooks(int failAtCall) {
    depthCreateCalls = 0;
    depthDeleteCalls = 0;
    failAtCreateCall = failAtCall;
    depthCreatedCount = 0;
    depthDeletedCount = 0;
    memset(spyFramebufferAtCreate, 0, sizeof(spyFramebufferAtCreate));
    memset(spyTextureAtCreate, 0, sizeof(spyTextureAtCreate));
    memset(depthCreatedIds, 0, sizeof(depthCreatedIds));
    memset(depthDeletedIds, 0, sizeof(depthDeletedIds));
}

static bool testCreateSurfaceDepth(int32_t width, int32_t height, GLuint* outDepth, const char** outError) {
    if (outError != nullptr) *outError = nullptr;
    if (depthCreateCalls < DEPTH_SPY_MAX) {
        GLint boundFramebuffer = 0;
        GLint boundTexture = 0;
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &boundFramebuffer);
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &boundTexture);
        spyFramebufferAtCreate[depthCreateCalls] = (GLuint) boundFramebuffer;
        spyTextureAtCreate[depthCreateCalls] = (GLuint) boundTexture;
    }
    depthCreateCalls++;
    if (depthCreateCalls == failAtCreateCall) {
        if (outError != nullptr) *outError = "injected mid-build depth failure";
        return false;
    }
    // The exact GL sequence of production glModernCreateSurfaceDepth.
    GLuint depth = 0;
    glGenRenderbuffers(1, &depth);
    if (depth == 0) {
        if (outError != nullptr) *outError = "gl surface install depth renderbuffer creation failed";
        return false;
    }
    glBindRenderbuffer(GL_RENDERBUFFER, depth);
    glRenderbufferStorage(GL_RENDERBUFFER, GL_DEPTH_COMPONENT24, width, height);
    glFramebufferRenderbuffer(GL_FRAMEBUFFER, GL_DEPTH_ATTACHMENT, GL_RENDERBUFFER, depth);
    *outDepth = depth;
    if (depthCreatedCount < DEPTH_SPY_MAX) depthCreatedIds[depthCreatedCount++] = depth;
    return true;
}

static void testDeleteSurfaceDepth(GLuint depth) {
    depthDeleteCalls++;
    if (depthDeletedCount < DEPTH_SPY_MAX) depthDeletedIds[depthDeletedCount++] = depth;
    if (depth != 0) glDeleteRenderbuffers(1, &depth);
}

static bool slotInRange(const GLRenderer* gl, int32_t id);
static void writeAsymmetricPatternDirectGL(Renderer* renderer, int32_t surfaceId) {
    // Seed the texture through GL directly, not through either production upload
    // API. That makes the capture oracle independent of the SetPixels/UploadPixels
    // distinction under test. glReadPixels row zero is the bottom row of the
    // framebuffer in this pipeline, so top-down logical row y is written at GL
    // row h-1-y.
    GLRenderer* gl = (GLRenderer*) renderer;
    CHECK_TRUE(slotInRange(gl, surfaceId) && gl->surfaceTexture[surfaceId] != 0, "direct pattern target is a live surface");
    if (!slotInRange(gl, surfaceId) || gl->surfaceTexture[surfaceId] == 0) return;

    GLint previousTexture = 0;
    GLint previousUnpackAlignment = 4;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &previousTexture);
    glGetIntegerv(GL_UNPACK_ALIGNMENT, &previousUnpackAlignment);
    glBindTexture(GL_TEXTURE_2D, gl->surfaceTexture[surfaceId]);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 1);

    for (int32_t y = 0; y < SURF_H; y++) {
        uint8_t row[SURF_W * 4];
        for (int32_t x = 0; x < SURF_W; x++) {
            uint8_t* px = row + (size_t) x * 4u;
            px[0] = y == 0 ? 255 : 0;
            px[1] = (y > 0 && y < SURF_H - 1) ? (uint8_t) (24 + y * 3) : 0;
            px[2] = y == SURF_H - 1 ? 255 : 0;
            px[3] = 255;
        }
        glTexSubImage2D(GL_TEXTURE_2D, 0, 0, SURF_H - 1 - y, SURF_W, 1, GL_RGBA, GL_UNSIGNED_BYTE, row);
    }

    glPixelStorei(GL_UNPACK_ALIGNMENT, previousUnpackAlignment);
    glBindTexture(GL_TEXTURE_2D, (GLuint) previousTexture);
}

static bool slotInRange(const GLRenderer* gl, int32_t id) {
    return id >= 0 && (uint32_t) id < gl->surfaceCount;
}

static void checkLiveSlot(const GLRenderer* gl, const GLModernRenderer* modernGl, int32_t id, int32_t width, int32_t height, const char* label) {
    CHECK_TRUE(slotInRange(gl, id), label);
    if (!slotInRange(gl, id)) return;
    CHECK_TRUE(gl->surfaces[id] != 0, label);
    CHECK_TRUE(gl->surfaceTexture[id] != 0, label);
    CHECK_I64(gl->surfaceWidth[id], width, label);
    CHECK_I64(gl->surfaceHeight[id], height, label);
    CHECK_TRUE(modernGl->surfaceDepth != nullptr && modernGl->surfaceDepth[id] != 0, label);
}

static void checkTombstoneSlot(const GLRenderer* gl, const GLModernRenderer* modernGl, int32_t id, const char* label) {
    CHECK_TRUE(slotInRange(gl, id), label);
    if (!slotInRange(gl, id)) return;
    CHECK_I64(gl->surfaces[id], 0, label);
    CHECK_I64(gl->surfaceTexture[id], 0, label);
    CHECK_I64(gl->surfaceWidth[id], 0, label);
    CHECK_I64(gl->surfaceHeight[id], 0, label);
    CHECK_TRUE(modernGl->surfaceDepth != nullptr && modernGl->surfaceDepth[id] == 0, label);
}

static bool uploadRestoredPixels(Renderer* renderer, int32_t surfaceId, const uint8_t* pixels) {
    return renderer->vtable->surfaceSetPixels(renderer, surfaceId, pixels);
}

int main(void) {
    if (!initHiddenGl()) {
        platformExit();
        return 1;
    }

    DataWin dataWin;
    memset(&dataWin, 0, sizeof(dataWin));

    Runner runner;
    memset(&runner, 0, sizeof(runner));
    runner.applicationSurfaceId = APPLICATION_SURFACE_ID;
    runner.viewsEnabled = false;
    runner.viewCurrent = 0;
    runner.views[0].surfaceId = -1;
    runner.views[0].cameraId = -1;

    Renderer* renderer = GLRenderer_create();
    GLRenderer* gl = (GLRenderer*) renderer;
    GLModernRenderer* modernGl = (GLModernRenderer*) renderer;
    gl->textureFormat = GL_RGBA;
    gl->surfaceFormat = GL_RGBA;
    renderer->runner = &runner;
    runner.renderer = renderer;
    renderer->vtable->init(renderer, &dataWin);

    uint8_t* saved = nullptr;
    uint8_t* after = nullptr;
    size_t bytes = pixelByteCount();
    uint64_t savedDigest = 0;
    int32_t appSurfaceId = -1;
    int32_t disposableId = -1;
    int32_t originalId = -1;
    int32_t otherId = -1;

    // Build a realistic table with an application surface at slot 0, then a
    // disposable user surface whose tombstone must survive the whole proof.
    appSurfaceId = renderer->vtable->ensureApplicationSurface(renderer, APP_W, APP_H);
    CHECK_I64(appSurfaceId, 0, "application surface occupies first append-only slot");
    CHECK_I64(runner.applicationSurfaceId, appSurfaceId, "runner publishes applicationSurfaceId");
    CHECK_I64(gl->surfaceCount, 1, "surface count after application surface creation");
    checkLiveSlot(gl, modernGl, appSurfaceId, APP_W, APP_H, "application surface slot is live");

    disposableId = renderer->vtable->createSurface(renderer, 8, 8);
    CHECK_I64(disposableId, 1, "disposable surface id");
    renderer->vtable->surfaceFree(renderer, disposableId);
    CHECK_I64(gl->surfaceCount, 2, "free leaves slot count unchanged");
    checkTombstoneSlot(gl, modernGl, disposableId, "pre-existing tombstone slot");

    originalId = renderer->vtable->createSurface(renderer, SURF_W, SURF_H);
    CHECK_I64(originalId, 2, "original 64x48 surface id advances past tombstone");
    CHECK_I64(gl->surfaceCount, 3, "surface count after original surface creation");
    checkLiveSlot(gl, modernGl, originalId, SURF_W, SURF_H, "original surface slot before capture");
    checkTombstoneSlot(gl, modernGl, disposableId, "pre-existing tombstone remains after append");

    // Seed the canonical top-down pattern independently of both upload paths,
    // then validate that production GetPixels returns exactly that orientation.
    writeAsymmetricPatternDirectGL(renderer, originalId);

    saved = (uint8_t*) calloc(bytes, 1);
    after = (uint8_t*) calloc(bytes, 1);
    CHECK_TRUE(saved != nullptr && after != nullptr, "pixel buffers allocated");
    if (saved == nullptr || after == nullptr) goto cleanup;

    CHECK_TRUE(renderer->vtable->surfaceGetPixels(renderer, originalId, saved), "surfaceGetPixels(original) succeeds");
    checkAsymmetricPattern(saved);
    savedDigest = fnv1a64(saved, bytes);

    // Capture-time table shape: slot 0 is the application surface, slot 1 is
    // already a tombstone, and slot 2 is the live 64x48 surface being saved.
    GLSpikeSurfaceRestoreSlot restoreSlots[3] = {
        { APP_W, APP_H },
        { 0, 0 },
        { SURF_W, SURF_H },
    };

    // GML surface_free must not free application_surface. Exercise that guard
    // before mutating the user surface; it is part of applicationSurfaceId
    // semantics rather than incidental table bookkeeping.
    renderer->vtable->surfaceFree(renderer, appSurfaceId);
    checkLiveSlot(gl, modernGl, appSurfaceId, APP_W, APP_H, "application surface survives surfaceFree(applicationSurfaceId)");

    renderer->vtable->surfaceFree(renderer, originalId);
    CHECK_I64(gl->surfaceCount, 3, "freeing original leaves slot count unchanged");
    checkTombstoneSlot(gl, modernGl, originalId, "original surface tombstone after free");
    checkTombstoneSlot(gl, modernGl, disposableId, "older tombstone still preserved after original free");

    otherId = renderer->vtable->createSurface(renderer, 16, 16);
    CHECK_I64(otherId, 3, "next surface id advances instead of reusing tombstone");
    CHECK_I64(gl->surfaceCount, 4, "append-only creation grows surface count");
    checkLiveSlot(gl, modernGl, otherId, 16, 16, "post-free appended surface slot");
    checkTombstoneSlot(gl, modernGl, disposableId, "older tombstone survives append");
    checkTombstoneSlot(gl, modernGl, originalId, "original tombstone survives append");

    // Restore the capture-time table over the advanced live table. This is
    // the spec §6.1 path: exact numeric ids and tombstone positions return,
    // while native FBO/texture/depth handles are recreated rather than copied.
    CHECK_TRUE(GLRenderer_spikeRestoreSurfaceTable(renderer, restoreSlots, 3), "spike surface table restore succeeds");
    CHECK_I64(gl->surfaceCount, 3, "restored surface table count matches capture");
    CHECK_I64(runner.applicationSurfaceId, appSurfaceId, "applicationSurfaceId remains the logical id after restore");
    checkLiveSlot(gl, modernGl, appSurfaceId, APP_W, APP_H, "restored application surface slot");
    checkTombstoneSlot(gl, modernGl, disposableId, "restored tombstone position");
    checkLiveSlot(gl, modernGl, originalId, SURF_W, SURF_H, "restored original-id surface slot");
    CHECK_TRUE(renderer->vtable->surfaceExists(renderer, appSurfaceId), "surfaceExists(applicationSurfaceId) after restore");
    CHECK_TRUE(!renderer->vtable->surfaceExists(renderer, disposableId), "surfaceExists(tombstone) is false after restore");
    CHECK_TRUE(renderer->vtable->surfaceExists(renderer, originalId), "surfaceExists(originalId) after restore");
    CHECK_TRUE(!renderer->vtable->surfaceExists(renderer, otherId), "surfaceExists(appended post-capture id) is false after restore");
    CHECK_TRUE(!renderer->vtable->surfaceGetPixels(renderer, disposableId, after), "surfaceGetPixels(tombstone) fails after restore");

    // SetPixels must restore the caller's texture binding and unpack alignment
    // in addition to flipping rows. Use a nonzero sentinel texture and nondefault
    // alignment so both halves of that contract are observable.
    GLuint sentinelTexture = gl->whiteTexture;
    glBindTexture(GL_TEXTURE_2D, sentinelTexture);
    glPixelStorei(GL_UNPACK_ALIGNMENT, 8);
    CHECK_TRUE(uploadRestoredPixels(renderer, originalId, saved), "surfaceSetPixels restore upload succeeds");
    GLint boundAfterUpload = -1;
    GLint unpackAfterUpload = -1;
    glGetIntegerv(GL_TEXTURE_BINDING_2D, &boundAfterUpload);
    glGetIntegerv(GL_UNPACK_ALIGNMENT, &unpackAfterUpload);
    CHECK_I64(boundAfterUpload, sentinelTexture, "surfaceSetPixels restores prior texture binding");
    CHECK_I64(unpackAfterUpload, 8, "surfaceSetPixels restores prior unpack alignment");
    glPixelStorei(GL_UNPACK_ALIGNMENT, 4);
    CHECK_TRUE(renderer->vtable->surfaceGetPixels(renderer, originalId, after), "surfaceGetPixels after restore succeeds");

    int comparison = memcmp(saved, after, bytes);
    if (comparison != 0) {
        size_t differentBytes = 0;
        size_t firstDifference = bytes;
        for (size_t i = 0; i < bytes; i++) {
            if (saved[i] != after[i]) {
                if (firstDifference == bytes) firstDifference = i;
                differentBytes++;
            }
        }
        fprintf(stderr,
            "FAIL %s:%d: restored pixels differ (first byte=%zu different bytes=%zu/%zu savedDigest=0x%016llx afterDigest=0x%016llx)\n",
            __FILE__, __LINE__, firstDifference, differentBytes, bytes,
            (unsigned long long) savedDigest, (unsigned long long) fnv1a64(after, bytes));
        failures++;
    }
    CHECK_I64(fnv1a64(after, bytes), savedDigest, "restored pixel digest matches capture digest");

    if (failures == 0) {
        const uint8_t* top = pixelAt(after, 0, 0);
        const uint8_t* bottom = pixelAt(after, 0, SURF_H - 1);
        printf("surface proof: app=%d original=%d tombstone=%d other=%d restored-count=3 bytes=%zu digest=0x%016llx\n",
            appSurfaceId, originalId, disposableId, otherId, bytes, (unsigned long long) savedDigest);
        printf("pixel round-trip: memcmp=0 top=(%u,%u,%u,%u) bottom=(%u,%u,%u,%u)\n",
            top[0], top[1], top[2], top[3], bottom[0], bottom[1], bottom[2], bottom[3]);
        printf("spike_surface_pixels: PASS\n");
    }


    // -----------------------------------------------------------------------
    // Mid-build surface-install fault proof (T4 fix round 1, contrarian P1).
    //
    // The pre-callback surface-alloc fault stage in install.c never enters the
    // builder, so no engine test ever proves what happens when installation
    // fails after one or more slots have been partially constructed. Here the
    // failure is injected inside the real GLCommon_installSurfaceTable through
    // its own depth-hook seam: the second present slot's depth creation fails
    // after slot 0 was fully built (FBO + color texture + depth renderbuffer)
    // and after slot 2's FBO and texture already exist. The builder must
    // delete exactly those temporaries, leave the live table byte-identical,
    // restore the caller's bindings, and fail closed with the injected error.
    // -----------------------------------------------------------------------
    {
        // Snapshot the live table: array pointer identity, count, ids and dims.
        GLuint* preSurfacesArray = gl->surfaces;
        GLuint* preTextureArray = gl->surfaceTexture;
        int32_t* preWidthArray = gl->surfaceWidth;
        int32_t* preHeightArray = gl->surfaceHeight;
        GLuint* preDepthArray = modernGl->surfaceDepth;
        uint32_t preCount = gl->surfaceCount;
        GLuint preSurfaces[8] = { 0 };
        GLuint preTextures[8] = { 0 };
        GLuint preDepths[8] = { 0 };
        int32_t preWidths[8] = { 0 };
        int32_t preHeights[8] = { 0 };
        CHECK_TRUE(preCount <= 8, "live table fits the proof snapshot");
        for (uint32_t i = 0; i < preCount && i < 8; i++) {
            preSurfaces[i] = gl->surfaces[i];
            preTextures[i] = gl->surfaceTexture[i];
            preWidths[i] = gl->surfaceWidth[i];
            preHeights[i] = gl->surfaceHeight[i];
            preDepths[i] = modernGl->surfaceDepth != nullptr ? modernGl->surfaceDepth[i] : 0;
        }

        GLint preBoundFramebuffer = -1;
        GLint preBoundTexture = -1;
        GLint preBoundRenderbuffer = -1;
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &preBoundFramebuffer);
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &preBoundTexture);
#ifdef GL_RENDERBUFFER_BINDING
        glGetIntegerv(GL_RENDERBUFFER_BINDING, &preBoundRenderbuffer);
#endif

        // Four install slots: live, tombstone, live, live. The fault fires at
        // the second present slot's depth creation, so the third present slot
        // must never even begin construction.
        RendererSurfaceInstallSlot faultSlots[4] = {
            { true, APP_W, APP_H },
            { false, 0, 0 },
            { true, SURF_W, SURF_H },
            { true, 16, 16 },
        };
        resetDepthFaultHooks(2);
        const char* installError = nullptr;
        bool installOk = GLCommon_installSurfaceTable(
            gl, faultSlots, 4, appSurfaceId,
            &modernGl->surfaceDepth,
            testCreateSurfaceDepth, testDeleteSurfaceDepth,
            &installError);

        CHECK_TRUE(!installOk, "mid-build depth failure fails the install closed");
        CHECK_TRUE(installError != nullptr && strcmp(installError, "injected mid-build depth failure") == 0,
            "install error is exactly the injected mid-build depth failure");

        // The build really stopped mid-table: exactly two depth calls (slot 0
        // built, slot 2 faulted) and the fourth slot never began.
        CHECK_I64(depthCreateCalls, 2, "build stopped at the faulted second present slot");
        CHECK_I64(depthCreatedCount, 1, "exactly one temporary depth renderbuffer was fully created");

        // The spied bindings prove real temporaries existed mid-build: slot 0's
        // FBO/texture at the first depth call, slot 2's at the faulted call.
        CHECK_TRUE(spyFramebufferAtCreate[0] != 0 && spyTextureAtCreate[0] != 0,
            "slot 0 temporary FBO/texture were bound mid-build");
        CHECK_TRUE(spyFramebufferAtCreate[1] != 0 && spyTextureAtCreate[1] != 0,
            "slot 2 temporary FBO/texture existed when the fault fired");
        CHECK_TRUE(spyFramebufferAtCreate[1] != spyFramebufferAtCreate[0],
            "each slot builds its own temporary framebuffer");

        // Temporaries are deleted, not leaked: every spied temporary object and
        // the one fully created depth renderbuffer are dead now.
        for (int i = 0; i < 2; i++) {
            CHECK_TRUE(!glIsFramebuffer(spyFramebufferAtCreate[i]), "temporary framebuffer deleted after mid-build failure");
            CHECK_TRUE(!glIsTexture(spyTextureAtCreate[i]), "temporary color texture deleted after mid-build failure");
        }
        CHECK_I64(depthDeleteCalls, 1, "exactly the one created temporary depth was deleted");
        CHECK_TRUE(depthDeletedCount == 1 && depthDeletedIds[0] == depthCreatedIds[0],
            "the deleted temporary depth is the one the build created");
        CHECK_TRUE(!glIsRenderbuffer(depthCreatedIds[0]), "temporary depth renderbuffer deleted after mid-build failure");

        // The live table is untouched: same array pointers, same count, and
        // per-slot ids/dimensions byte-identical to before the call.
        CHECK_TRUE(gl->surfaces == preSurfacesArray, "live surfaces array never swapped on failure");
        CHECK_TRUE(gl->surfaceTexture == preTextureArray, "live texture array never swapped on failure");
        CHECK_TRUE(gl->surfaceWidth == preWidthArray, "live width array never swapped on failure");
        CHECK_TRUE(gl->surfaceHeight == preHeightArray, "live height array never swapped on failure");
        CHECK_TRUE(modernGl->surfaceDepth == preDepthArray, "live depth array never swapped on failure");
        CHECK_I64(gl->surfaceCount, preCount, "live surface count unchanged after failed install");
        for (uint32_t i = 0; i < preCount && i < 8; i++) {
            CHECK_I64(gl->surfaces[i], preSurfaces[i], "live framebuffer id unchanged");
            CHECK_I64(gl->surfaceTexture[i], preTextures[i], "live texture id unchanged");
            CHECK_I64(gl->surfaceWidth[i], preWidths[i], "live width unchanged");
            CHECK_I64(gl->surfaceHeight[i], preHeights[i], "live height unchanged");
            if (modernGl->surfaceDepth != nullptr) {
                CHECK_I64(modernGl->surfaceDepth[i], preDepths[i], "live depth id unchanged");
            }
        }
        // And the live objects are still live, not casualties of the cleanup.
        for (uint32_t i = 0; i < preCount && i < 8; i++) {
            if (preSurfaces[i] != 0) {
                CHECK_TRUE(glIsFramebuffer(preSurfaces[i]), "live framebuffer survives failed install");
            }
            if (preTextures[i] != 0) {
                CHECK_TRUE(glIsTexture(preTextures[i]), "live texture survives failed install");
            }
        }

        // The caller's GL bindings are restored exactly.
        GLint postBoundFramebuffer = -1;
        GLint postBoundTexture = -1;
        GLint postBoundRenderbuffer = -1;
        glGetIntegerv(GL_FRAMEBUFFER_BINDING, &postBoundFramebuffer);
        glGetIntegerv(GL_TEXTURE_BINDING_2D, &postBoundTexture);
#ifdef GL_RENDERBUFFER_BINDING
        glGetIntegerv(GL_RENDERBUFFER_BINDING, &postBoundRenderbuffer);
#endif
        CHECK_I64(postBoundFramebuffer, preBoundFramebuffer, "framebuffer binding restored after failure");
        CHECK_I64(postBoundTexture, preBoundTexture, "texture binding restored after failure");
        CHECK_I64(postBoundRenderbuffer, preBoundRenderbuffer, "renderbuffer binding restored after failure");

        // Success control through the same direct-call seam: unfaulted, the
        // same install swaps the table into exactly the requested shape. This
        // is what makes the failure case discriminating rather than vacuous.
        resetDepthFaultHooks(-1);
        int32_t preSuccessWidths[8] = { 0 };
        for (uint32_t i = 0; i < preCount && i < 8; i++) preSuccessWidths[i] = gl->surfaceWidth[i];
        const char* successError = nullptr;
        bool successOk = GLCommon_installSurfaceTable(
            gl, faultSlots, 4, appSurfaceId,
            &modernGl->surfaceDepth,
            testCreateSurfaceDepth, testDeleteSurfaceDepth,
            &successError);
        CHECK_TRUE(successOk, "unfaulted install through the same seam succeeds");
        CHECK_I64(gl->surfaceCount, 4, "success control installs the four-slot table");
        CHECK_I64(depthCreateCalls, 3, "success control builds all three present slots");
        checkLiveSlot(gl, modernGl, 0, APP_W, APP_H, "success control slot 0");
        checkTombstoneSlot(gl, modernGl, 1, "success control slot 1 tombstone");
        checkLiveSlot(gl, modernGl, 2, SURF_W, SURF_H, "success control slot 2");
        checkLiveSlot(gl, modernGl, 3, 16, 16, "success control slot 3");

        if (failures == 0) {
            printf("mid-build fault proof: install failed closed at depth call 2, temporaries reaped, live table byte-identical\n");
        }
    }

cleanup:
    free(saved);
    free(after);
    renderer->vtable->destroy(renderer);
    platformExit();

    if (failures != 0) {
        fprintf(stderr, "spike_surface_pixels: FAIL (%d failures)\n", failures);
        return 1;
    }
    return 0;
}
