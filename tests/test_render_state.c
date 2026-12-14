#include "gl_renderer.h"
#include "input_recording.h"
#include "log.h"
#include "noop_renderer.h"
#include "platformdefs.h"
#include "runner.h"
#include "runner_mouse_mapping.h"
#include "snapshot/sha256.h"
#include "utils.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Renderer/GPU state capture and restore proof. The blend section drives the
// donor obj_dancing blend-mode choreography in a hidden GL window and records
// the exact GLenum sequence reaching the driver. Canonical GML bm_* state is
// asserted separately from driver-visible output so representation cleanup
// cannot silently become a behavior change.

void platformLog(const logType type, const char *format, va_list va) {
  FILE *out = type == LOG_TYPE_NORMAL ? stdout : stderr;
  vfprintf(out, format, va);
}

// SDL2 backend globals normally owned by loop.c/input playback.
enum GraphicsAPI gfx = MODERN_GL;
InputRecording *globalInputRecording = nullptr;

bool InputRecording_isPlaybackActive(InputRecording *recording) {
  (void)recording;
  return false;
}

bool InputRecording_playbackHasMouse(InputRecording *recording) {
  (void)recording;
  return false;
}

bool InputRecording_playbackHasGamepads(InputRecording *recording) {
  (void)recording;
  return false;
}

void RunnerKeyboard_onKeyDown(RunnerKeyboardState *kb, int32_t gmlKeyCode) {
  (void)kb;
  (void)gmlKeyCode;
}

void RunnerKeyboard_onKeyUp(RunnerKeyboardState *kb, int32_t gmlKeyCode) {
  (void)kb;
  (void)gmlKeyCode;
}

void RunnerKeyboard_onCharacter(RunnerKeyboardState *kb,
                                unsigned int character) {
  (void)kb;
  (void)character;
}

void RunnerMouse_onButtonDown(RunnerMouseState *mouse, int32_t button) {
  (void)mouse;
  (void)button;
}

void RunnerMouse_onButtonUp(RunnerMouseState *mouse, int32_t button) {
  (void)mouse;
  (void)button;
}

void RunnerMouse_onWheel(RunnerMouseState *mouse, double yoffset) {
  (void)mouse;
  (void)yoffset;
}

// data.win/texture decode seams: no texture pages, sprites, shaders, or
// external files exist in this harness, so none of these paths are reachable.
uint32_t DataWin_allocSpriteSlot(DataWin *dw, uint32_t startIndex) {
  (void)dw;
  return startIndex;
}

bool DataWin_isVersionAtLeast(const DataWin *dw, uint32_t major, uint32_t minor,
                              uint32_t release, uint32_t build) {
  const DetectedFormat *f = &dw->detectedFormat;
  if (f->major != major)
    return f->major > major;
  if (f->minor != minor)
    return f->minor > minor;
  if (f->release != release)
    return f->release > release;
  return f->build >= build;
}

void DataWin_loadTxtrIfNeeded(DataWin *dw, uint32_t textureId) {
  (void)dw;
  (void)textureId;
}

uint8_t *ImageDecoder_decodeToRgba(const uint8_t *blob, size_t blobSize,
                                   bool gm2022_5, int *outW, int *outH) {
  (void)blob;
  (void)blobSize;
  (void)gm2022_5;
  (void)outW;
  (void)outH;
  return nullptr;
}

void VMBuiltins_resetD3D(Renderer *renderer) {
  if (renderer == nullptr)
    return;
  renderer->drawDepth = 0;
  renderer->legacyTextureCoordinates = false;
}

void VMBuiltins_applyD3DDefaultView(Renderer *renderer, float x, float y,
                                    float width, float height, float angle) {
  (void)renderer;
  (void)x;
  (void)y;
  (void)width;
  (void)height;
  (void)angle;
}

GMLCamera *Runner_getCameraById(Runner *runner, int32_t id) {
  return (GMLCamera *)RunnerMouseMapping_getCameraById(runner, id);
}

void Runner_updateCameraViewSimple(GMLCamera *camera) {
  float x = camera->viewX + camera->viewWidth / 2;
  float y = camera->viewY + camera->viewHeight / 2;
  Matrix4f viewMatrix;
  Matrix4f_identity(&viewMatrix);
  Matrix4f_LookAt(&viewMatrix, x, y, -16000.0, x, y, 16000.0, 0.0, 1.0, 0.0);
  Matrix4f_translate(&viewMatrix, x, y, 0.0f);
  Matrix4f_rotateZ(&viewMatrix, -camera->viewAngle * (float)M_PI / 180.0f);
  Matrix4f_translate(&viewMatrix, -x, -y, 0.0f);

  Matrix4f projectionMatrix;
  Matrix4f_Orthographic(&projectionMatrix, (float)camera->viewWidth,
                        -((float)camera->viewHeight), 32000.0, 0.0);

  camera->viewMatrix = viewMatrix;
  camera->projectionMatrix = projectionMatrix;
}

static int failures = 0;

#define CHECK_TRUE(cond, message)                                              \
  do {                                                                         \
    if (!(cond)) {                                                             \
      fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, message);        \
      failures++;                                                              \
    }                                                                          \
  } while (0)

#define CHECK_I64(actual, expected, message)                                   \
  do {                                                                         \
    int64_t actualValue = (int64_t)(actual);                                   \
    int64_t expectedValue = (int64_t)(expected);                               \
    if (actualValue != expectedValue) {                                        \
      fprintf(stderr, "FAIL %s:%d: %s (actual=%lld expected=%lld)\n",          \
              __FILE__, __LINE__, message, (long long)actualValue,             \
              (long long)expectedValue);                                       \
      failures++;                                                              \
    }                                                                          \
  } while (0)

#define CHECK_F32(actual, expected, message)                                   \
  do {                                                                         \
    float actualValue = (float)(actual);                                       \
    float expectedValue = (float)(expected);                                   \
    if (!(fabsf(actualValue - expectedValue) <= 0.00001f)) {                   \
      fprintf(stderr, "FAIL %s:%d: %s (actual=%f expected=%f)\n", __FILE__,    \
              __LINE__, message, (double)actualValue, (double)expectedValue);  \
      failures++;                                                              \
    }                                                                          \
  } while (0)

enum {
  APP_W = 16,
  APP_H = 16,
};

static bool initHiddenGl(void) {
  gfx = MODERN_GL;
  if (!platformInit(APP_W, APP_H, "render-state", true, false)) {
    fprintf(stderr, "FAIL: platformInit(headless hidden GL) failed\n");
    return false;
  }

  glGetString = (PFNGLGETSTRINGPROC)platformGetProcAddress("glGetString");
  if (!glGetString) {
    fprintf(stderr,
            "FAIL: platformGetProcAddress(glGetString) returned null\n");
    return false;
  }

  GLVer version = GLCommon_getGLVersion();
  bool loaded = version.isGLES ? gladLoadGLES2Loader(platformGetProcAddress)
                               : gladLoadGLLoader(platformGetProcAddress);
  if (!loaded) {
    fprintf(stderr, "FAIL: glad loader failed\n");
    return false;
  }
  return true;
}

typedef struct {
  char kind;
  GLenum a;
  GLenum b;
  GLenum c;
  GLenum d;
} BlendCall;

static BlendCall blendCalls[32];
static uint32_t blendCallCount = 0;
static PFNGLBLENDFUNCPROC realGlBlendFunc = nullptr;
static PFNGLBLENDFUNCSEPARATEPROC realGlBlendFuncSeparate = nullptr;
static PFNGLBLENDEQUATIONPROC realGlBlendEquation = nullptr;

static void recordBlendCall(char kind, GLenum a, GLenum b, GLenum c, GLenum d) {
  if (blendCallCount < sizeof(blendCalls) / sizeof(blendCalls[0])) {
    blendCalls[blendCallCount].kind = kind;
    blendCalls[blendCallCount].a = a;
    blendCalls[blendCallCount].b = b;
    blendCalls[blendCallCount].c = c;
    blendCalls[blendCallCount].d = d;
  }
  blendCallCount++;
}

static void APIENTRY testGlBlendFunc(GLenum sfactor, GLenum dfactor) {
  recordBlendCall('F', sfactor, dfactor, 0, 0);
  realGlBlendFunc(sfactor, dfactor);
}

static void APIENTRY testGlBlendFuncSeparate(GLenum sfactorRGB,
                                             GLenum dfactorRGB,
                                             GLenum sfactorAlpha,
                                             GLenum dfactorAlpha) {
  recordBlendCall('S', sfactorRGB, dfactorRGB, sfactorAlpha, dfactorAlpha);
  realGlBlendFuncSeparate(sfactorRGB, dfactorRGB, sfactorAlpha, dfactorAlpha);
}

static void APIENTRY testGlBlendEquation(GLenum mode) {
  recordBlendCall('E', mode, 0, 0, 0);
  realGlBlendEquation(mode);
}

static void installBlendRecorder(void) {
  realGlBlendFunc = glBlendFunc;
  realGlBlendFuncSeparate = glBlendFuncSeparate;
  realGlBlendEquation = glBlendEquation;
  blendCallCount = 0;
  glBlendFunc = testGlBlendFunc;
  glBlendFuncSeparate = testGlBlendFuncSeparate;
  glBlendEquation = testGlBlendEquation;
}

static void restoreBlendRecorder(void) {
  if (realGlBlendFunc != nullptr)
    glBlendFunc = realGlBlendFunc;
  if (realGlBlendFuncSeparate != nullptr)
    glBlendFuncSeparate = realGlBlendFuncSeparate;
  if (realGlBlendEquation != nullptr)
    glBlendEquation = realGlBlendEquation;
  realGlBlendFunc = nullptr;
  realGlBlendFuncSeparate = nullptr;
  realGlBlendEquation = nullptr;
  while (glGetError() != GL_NO_ERROR) {
  }
}

static bool validGlBlendFactor(GLenum value) {
  switch (value) {
  case GL_ZERO:
  case GL_ONE:
  case GL_SRC_COLOR:
  case GL_ONE_MINUS_SRC_COLOR:
  case GL_DST_COLOR:
  case GL_ONE_MINUS_DST_COLOR:
  case GL_SRC_ALPHA:
  case GL_ONE_MINUS_SRC_ALPHA:
  case GL_DST_ALPHA:
  case GL_ONE_MINUS_DST_ALPHA:
  case GL_SRC_ALPHA_SATURATE:
    return true;
  default:
    return false;
  }
}

static void expectDonorGlSequence(void) {
  CHECK_I64(blendCallCount, 5, "donor blend sequence GL call count");
  if (blendCallCount < 5)
    return;
  CHECK_TRUE(blendCalls[0].kind == 'E' && blendCalls[0].a == GL_FUNC_ADD,
             "bm_subtract applies the legacy add equation");
  CHECK_TRUE(blendCalls[1].kind == 'F' && blendCalls[1].a == GL_ZERO &&
                 blendCalls[1].b == GL_ONE_MINUS_SRC_COLOR,
             "bm_subtract applies zero/inv_src_color factors");
  CHECK_TRUE(blendCalls[2].kind == 'S' &&
                 blendCalls[2].a == GL_ONE_MINUS_DST_ALPHA &&
                 blendCalls[2].b == GL_DST_ALPHA &&
                 blendCalls[2].c == GL_ONE_MINUS_DST_ALPHA &&
                 blendCalls[2].d == GL_DST_ALPHA,
             "donor extended factors apply converted GLenums");
  CHECK_TRUE(blendCalls[3].kind == 'E' && blendCalls[3].a == GL_FUNC_ADD,
             "bm_normal reapplies the legacy add equation");
  CHECK_TRUE(blendCalls[4].kind == 'F' && blendCalls[4].a == GL_SRC_ALPHA &&
                 blendCalls[4].b == GL_ONE_MINUS_SRC_ALPHA,
             "bm_normal applies src_alpha/inv_src_alpha factors");
  for (uint32_t i = 0; i < blendCallCount && i < 5; i++) {
    if (blendCalls[i].kind == 'F') {
      CHECK_TRUE(validGlBlendFactor(blendCalls[i].a) &&
                     validGlBlendFactor(blendCalls[i].b),
                 "raw GML bm factor never reaches glBlendFunc");
    }
    if (blendCalls[i].kind == 'S') {
      CHECK_TRUE(validGlBlendFactor(blendCalls[i].a) &&
                     validGlBlendFactor(blendCalls[i].b) &&
                     validGlBlendFactor(blendCalls[i].c) &&
                     validGlBlendFactor(blendCalls[i].d),
                 "raw GML bm factor never reaches glBlendFuncSeparate");
    }
  }
}

static void hashPixels(const uint8_t *pixels, size_t len, char outHex[65]) {
  uint8_t digest[32];
  sha256(pixels, len, digest);
  for (size_t i = 0; i < sizeof(digest); i++)
    snprintf(outHex + i * 2, 3, "%02x", digest[i]);
  outHex[64] = '\0';
}

static void checkCanonicalFactors(Renderer *renderer, int32_t src, int32_t dst,
                                  int32_t srcAlpha, int32_t dstAlpha,
                                  const char *label) {
  BlendFactors factors = renderer->vtable->gpuGetBlendFactors(renderer);
  CHECK_I64(factors.src, src, label);
  CHECK_I64(factors.dst, dst, label);
  CHECK_I64(factors.srcAlpha, srcAlpha, label);
  CHECK_I64(factors.dstAlpha, dstAlpha, label);
}

static void testModernBlendCanonicalization(Renderer *renderer,
                                            int32_t appSurfaceId) {
  static const char *expectedPixelHash =
      "5f70bf18a086007016e948b04aed3b82103a36bea41755b6cddfaf10ace3c6ef";

  CHECK_I64(renderer->vtable->gpuGetBlendMode(renderer), bm_normal,
            "initial blend mode is canonical bm_normal");
  checkCanonicalFactors(renderer, bm_src_alpha, bm_inv_src_alpha, bm_src_alpha,
                        bm_inv_src_alpha,
                        "initial blend factors are canonical GML bm values");
  CHECK_I64(renderer->vtable->gpuGetBlendEquation(renderer), bm_eq_add,
            "initial blend equation is canonical bm_eq_add");

  CHECK_TRUE(renderer->vtable->setRenderTarget(renderer, appSurfaceId, true),
             "bind application surface for blend pixel proof");
  installBlendRecorder();

  renderer->vtable->clearScreen(renderer, 0x202020, 1.0f);
  renderer->vtable->gpuSetBlendMode(renderer, bm_subtract);
  CHECK_I64(renderer->vtable->gpuGetBlendMode(renderer), bm_subtract,
            "bm_subtract mode remains canonical");
  checkCanonicalFactors(renderer, bm_zero, bm_inv_src_color, bm_zero,
                        bm_inv_src_color,
                        "bm_subtract factors are canonical GML bm values");
  CHECK_I64(renderer->vtable->gpuGetBlendEquation(renderer), bm_eq_add,
            "bm_subtract tracks the add equation");
  renderer->vtable->drawRectangle(renderer, 0.0f, 0.0f, 7.0f, 15.0f, 0x804020,
                                  0.5f, false);

  renderer->vtable->gpuSetBlendModeExt(renderer, bm_inv_dest_alpha,
                                       bm_dest_alpha, bm_inv_dest_alpha,
                                       bm_dest_alpha);
  CHECK_I64(renderer->vtable->gpuGetBlendMode(renderer), bm_complex,
            "extended factors select canonical bm_complex");
  checkCanonicalFactors(renderer, bm_inv_dest_alpha, bm_dest_alpha,
                        bm_inv_dest_alpha, bm_dest_alpha,
                        "extended factors remain canonical GML bm values");
  CHECK_I64(renderer->vtable->gpuGetBlendEquation(renderer), bm_eq_add,
            "extended blend factors never touch the persistent equation");
  renderer->vtable->drawRectangle(renderer, 4.0f, 0.0f, 11.0f, 15.0f, 0x406080,
                                  0.75f, false);

  renderer->vtable->gpuSetBlendMode(renderer, bm_normal);
  CHECK_I64(renderer->vtable->gpuGetBlendMode(renderer), bm_normal,
            "bm_normal mode is restored canonically");
  checkCanonicalFactors(renderer, bm_src_alpha, bm_inv_src_alpha, bm_src_alpha,
                        bm_inv_src_alpha,
                        "bm_normal factors are canonical GML bm values");
  CHECK_I64(renderer->vtable->gpuGetBlendEquation(renderer), bm_eq_add,
            "bm_normal tracks the add equation");
  renderer->vtable->drawRectangle(renderer, 8.0f, 0.0f, 15.0f, 15.0f, 0xE0F0FF,
                                  1.0f, false);
  renderer->vtable->flush(renderer);

  expectDonorGlSequence();
  restoreBlendRecorder();

  uint8_t pixels[APP_W * APP_H * 4];
  CHECK_TRUE(renderer->vtable->surfaceGetPixels(renderer, appSurfaceId, pixels),
             "read back donor blend-sequence pixels");
  char actualHash[65];
  hashPixels(pixels, sizeof(pixels), actualHash);
  printf("donor blend pixel sha256 %s\n", actualHash);
  CHECK_TRUE(strcmp(actualHash, expectedPixelHash) == 0,
             "donor blend sequence pixels remain byte-identical");

  // Coincidentally matching factors must still transition the tracked mode to
  // bm_complex; otherwise later captures misclassify extended state as normal.
  renderer->vtable->gpuSetBlendMode(renderer, bm_normal);
  renderer->vtable->gpuSetBlendModeExt(renderer, bm_src_alpha, bm_inv_src_alpha,
                                       bm_src_alpha, bm_inv_src_alpha);
  CHECK_I64(renderer->vtable->gpuGetBlendMode(renderer), bm_complex,
            "extended setter updates mode even when factors match bm_normal");
}

static void testNoopBlendCanonicalization(void) {
  DataWin dataWin;
  memset(&dataWin, 0, sizeof(dataWin));
  Runner runner;
  memset(&runner, 0, sizeof(runner));
  Renderer *renderer = NoopRenderer_create();
  renderer->runner = &runner;
  runner.renderer = renderer;
  renderer->vtable->init(renderer, &dataWin);

  CHECK_I64(renderer->vtable->gpuGetBlendMode(renderer), bm_normal,
            "noop initial blend mode is canonical bm_normal");
  checkCanonicalFactors(renderer, bm_src_alpha, bm_inv_src_alpha, bm_src_alpha,
                        bm_inv_src_alpha, "noop initial factors are canonical");
  CHECK_I64(renderer->vtable->gpuGetBlendEquation(renderer), bm_eq_add,
            "noop initial equation is canonical add");

  renderer->vtable->gpuSetBlendMode(renderer, bm_subtract);
  checkCanonicalFactors(renderer, bm_zero, bm_inv_src_color, bm_zero,
                        bm_inv_src_color,
                        "noop simple mode derives canonical factors");
  CHECK_I64(renderer->vtable->gpuGetBlendEquation(renderer), bm_eq_add,
            "noop bm_subtract tracks the add equation");

  renderer->vtable->gpuSetBlendEquation(renderer, bm_eq_reverse_subtract);
  CHECK_I64(renderer->vtable->gpuGetBlendEquation(renderer),
            bm_eq_reverse_subtract,
            "noop explicit equation setter is independent");
  renderer->vtable->gpuSetBlendModeExt(renderer, bm_inv_dest_alpha,
                                       bm_dest_alpha, bm_inv_dest_alpha,
                                       bm_dest_alpha);
  CHECK_I64(renderer->vtable->gpuGetBlendMode(renderer), bm_complex,
            "noop extended factors select bm_complex");
  CHECK_I64(renderer->vtable->gpuGetBlendEquation(renderer),
            bm_eq_reverse_subtract,
            "noop extended factors never touch the persistent equation");

  renderer->vtable->gpuSetBlendMode(renderer, bm_normal);
  CHECK_I64(renderer->vtable->gpuGetBlendEquation(renderer), bm_eq_add,
            "noop simple mode restores the mode equation");
  renderer->vtable->gpuSetBlendModeExt(renderer, bm_src_alpha, bm_inv_src_alpha,
                                       bm_src_alpha, bm_inv_src_alpha);
  CHECK_I64(renderer->vtable->gpuGetBlendMode(renderer), bm_complex,
            "noop extended setter updates mode despite matching factors");

  renderer->vtable->destroy(renderer);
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
  runner.views[0].cameraId = 0;
  runner.defaultCameras[0].allocated = true;
  runner.defaultCameras[0].viewWidth = APP_W;
  runner.defaultCameras[0].viewHeight = APP_H;
  Runner_updateCameraViewSimple(&runner.defaultCameras[0]);

  Renderer *renderer = GLRenderer_create();
  GLRenderer *gl = (GLRenderer *)renderer;
  gl->textureFormat = GL_RGBA;
  gl->surfaceFormat = GL_RGBA;
  renderer->runner = &runner;
  runner.renderer = renderer;
  renderer->vtable->init(renderer, &dataWin);

  int32_t appSurfaceId =
      renderer->vtable->ensureApplicationSurface(renderer, APP_W, APP_H);
  CHECK_I64(appSurfaceId, 0, "application surface occupies slot 0");
  testModernBlendCanonicalization(renderer, appSurfaceId);
  testNoopBlendCanonicalization();

  renderer->vtable->destroy(renderer);
  platformExit();

  if (failures != 0) {
    fprintf(stderr, "FAIL: %d render-state assertions failed\n", failures);
    return 1;
  }
  printf("PASS: render-state assertions passed\n");
  return 0;
}
