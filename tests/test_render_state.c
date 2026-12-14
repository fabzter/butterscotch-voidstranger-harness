#include "gl_renderer.h"
#include "input_recording.h"
#include "log.h"
#include "noop_renderer.h"
#include "platformdefs.h"
#include "runner.h"
#include "runner_mouse_mapping.h"
#include "snapshot/capture_render.h"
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
  // Pinned against the production rendering path: the value below is what the
  // hidden-GL harness produces once frame geometry exists (see main). The
  // previously pinned all-zero-image hash was vacuous: with zero game
  // dimensions the surface binding scissored out every fragment, so the
  // comparison could never fail. Tamper evidence: reverting the blend
  // canonicalization changes this scene's hash to b4737775645a8170...,
  // and the naive field-mutation restore diverges the restore probe pixels.
  static const char *expectedPixelHash =
      "541a122d8af283acc87d5cd94a1814fff3323968c8b540d8bab96ff06fccca90";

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

  static const int32_t simpleModes[] = {
      bm_normal, bm_add, bm_max, bm_subtract, bm_min, bm_reverse_subtract,
  };
  for (size_t modeIndex = 0;
       modeIndex < sizeof(simpleModes) / sizeof(simpleModes[0]); modeIndex++) {
    int32_t mode = simpleModes[modeIndex];
    renderer->vtable->gpuSetBlendMode(renderer, mode);
    BlendFactors factors = renderer->vtable->gpuGetBlendFactors(renderer);
    CHECK_I64(renderer->vtable->gpuGetBlendEquation(renderer),
              GLCommon_blendModeToEquation(mode),
              "noop simple-mode equation mapping matches GLCommon");
    CHECK_I64(factors.src, GLCommon_blendModeToSFactor(mode),
              "noop simple-mode source factor mapping matches GLCommon");
    CHECK_I64(factors.dst, GLCommon_blendModeToDFactor(mode),
              "noop simple-mode destination factor mapping matches GLCommon");
    CHECK_I64(factors.srcAlpha, GLCommon_blendModeToSFactor(mode),
              "noop simple-mode source alpha factor mapping matches GLCommon");
    CHECK_I64(factors.dstAlpha, GLCommon_blendModeToDFactor(mode),
              "noop simple-mode destination alpha factor mapping matches GLCommon");
  }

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


static void fillNondefaultRndr(VssnapRndr *rndr) {
  memset(rndr, 0, sizeof(*rndr));
  rndr->drawColor = 0x123456;
  rndr->drawAlpha = 0.625f;
  rndr->drawFont = 3;
  rndr->drawHalign = 1;
  rndr->drawValign = 2;
  rndr->circlePrecision = 36;
  for (uint32_t matrix = 0; matrix < VSSNAP_RNDR_MATRIX_COUNT; matrix++) {
    for (uint32_t i = 0; i < 16; i++) {
      rndr->gmlMatrices[matrix][i] =
          (float)(matrix + 1) * 100.0f + (float)i + 0.25f;
    }
  }
  rndr->currentShader = -1;
  rndr->texFilter = 1;
  rndr->cameraCurrent = 7;
  rndr->drawDepth = 0.0f;
  rndr->legacyTextureCoordinates = 0;
  rndr->blendEnable = 1;
  rndr->blendMode = bm_complex;
  rndr->blendSFactor = bm_src_alpha;
  rndr->blendDFactor = bm_inv_dest_alpha;
  rndr->blendSFactorAlpha = bm_one;
  rndr->blendDFactorAlpha = bm_dest_color;
  rndr->blendEquation = bm_eq_reverse_subtract;
  rndr->colorWriteR = 0;
  rndr->colorWriteG = 1;
  rndr->colorWriteB = 0;
  rndr->colorWriteA = 1;
  rndr->alphaTestEnable = 1;
  rndr->alphaTestRef = 96.0f;
  rndr->fogEnable = 1;
  rndr->fogColor = 0x334455;
  rndr->fogStart = 12.5f;
  rndr->fogEnd = 90.25f;
  rndr->depthTestEnable = 1;
  rndr->depthWriteEnable = 0;
  rndr->depthCullEnable = 1;
}

static void checkRndrMatches(const VssnapRndr *actual,
                             const VssnapRndr *expected) {
  CHECK_I64(actual->drawColor, expected->drawColor, "RNDR drawColor round trip");
  CHECK_F32(actual->drawAlpha, expected->drawAlpha, "RNDR drawAlpha round trip");
  CHECK_I64(actual->drawFont, expected->drawFont, "RNDR drawFont round trip");
  CHECK_I64(actual->drawHalign, expected->drawHalign,
            "RNDR drawHalign round trip");
  CHECK_I64(actual->drawValign, expected->drawValign,
            "RNDR drawValign round trip");
  CHECK_I64(actual->circlePrecision, expected->circlePrecision,
            "RNDR circlePrecision round trip");
  for (uint32_t matrix = 0; matrix < VSSNAP_RNDR_MATRIX_COUNT; matrix++) {
    for (uint32_t i = 0; i < 16; i++) {
      CHECK_F32(actual->gmlMatrices[matrix][i],
                expected->gmlMatrices[matrix][i],
                "RNDR matrix scalar round trip");
    }
  }
  CHECK_I64(actual->currentShader, expected->currentShader,
            "RNDR currentShader round trip");
  CHECK_I64(actual->texFilter, expected->texFilter,
            "RNDR texFilter round trip");
  CHECK_I64(actual->cameraCurrent, expected->cameraCurrent,
            "RNDR cameraCurrent round trip");
  CHECK_F32(actual->drawDepth, expected->drawDepth,
            "RNDR drawDepth round trip");
  CHECK_I64(actual->legacyTextureCoordinates,
            expected->legacyTextureCoordinates,
            "RNDR legacyTextureCoordinates round trip");
  CHECK_I64(actual->blendEnable, expected->blendEnable,
            "RNDR blendEnable round trip");
  CHECK_I64(actual->blendMode, expected->blendMode,
            "RNDR blendMode round trip");
  CHECK_I64(actual->blendSFactor, expected->blendSFactor,
            "RNDR blendSFactor round trip");
  CHECK_I64(actual->blendDFactor, expected->blendDFactor,
            "RNDR blendDFactor round trip");
  CHECK_I64(actual->blendSFactorAlpha, expected->blendSFactorAlpha,
            "RNDR blendSFactorAlpha round trip");
  CHECK_I64(actual->blendDFactorAlpha, expected->blendDFactorAlpha,
            "RNDR blendDFactorAlpha round trip");
  CHECK_I64(actual->blendEquation, expected->blendEquation,
            "RNDR blendEquation round trip");
  CHECK_I64(actual->colorWriteR, expected->colorWriteR,
            "RNDR colorWriteR round trip");
  CHECK_I64(actual->colorWriteG, expected->colorWriteG,
            "RNDR colorWriteG round trip");
  CHECK_I64(actual->colorWriteB, expected->colorWriteB,
            "RNDR colorWriteB round trip");
  CHECK_I64(actual->colorWriteA, expected->colorWriteA,
            "RNDR colorWriteA round trip");
  CHECK_I64(actual->alphaTestEnable, expected->alphaTestEnable,
            "RNDR alphaTestEnable round trip");
  CHECK_F32(actual->alphaTestRef, expected->alphaTestRef,
            "RNDR alphaTestRef round trip");
  CHECK_I64(actual->fogEnable, expected->fogEnable,
            "RNDR fogEnable round trip");
  CHECK_I64(actual->fogColor, expected->fogColor,
            "RNDR fogColor round trip");
  CHECK_F32(actual->fogStart, expected->fogStart,
            "RNDR fogStart round trip");
  CHECK_F32(actual->fogEnd, expected->fogEnd, "RNDR fogEnd round trip");
  CHECK_I64(actual->depthTestEnable, expected->depthTestEnable,
            "RNDR depthTestEnable round trip");
  CHECK_I64(actual->depthWriteEnable, expected->depthWriteEnable,
            "RNDR depthWriteEnable round trip");
  CHECK_I64(actual->depthCullEnable, expected->depthCullEnable,
            "RNDR depthCullEnable round trip");
}

static void testRndrWireRoundTrip(void) {
  VssnapRndr expected;
  fillNondefaultRndr(&expected);
  VssnapWireWriter writer;
  vssnap_wire_writer_init(&writer);
  CHECK_TRUE(vssnap_rndr_encode_wire(&expected, &writer),
             "RNDR non-default wire encode succeeds");
  CHECK_I64(writer.len, VSSNAP_RNDR_WIRE_SIZE,
            "RNDR wire payload is exactly 408 bytes");
  VssnapRndr *decoded = nullptr;
  const char *reason = nullptr;
  CHECK_TRUE(vssnap_rndr_decode_wire_ex(writer.bytes, writer.len, &decoded,
                                        &reason),
             "RNDR non-default wire decode succeeds");
  if (decoded != nullptr) {
    checkRndrMatches(decoded, &expected);
    vssnap_rndr_free(decoded);
  }

  if (writer.len >= 348u) {
    memset(writer.bytes + 344, 0, 4);
    VssnapRndr *rejected = nullptr;
    reason = nullptr;
    CHECK_TRUE(!vssnap_rndr_decode_wire_ex(writer.bytes, writer.len, &rejected,
                                           &reason),
               "RNDR decode rejects currentShader other than -1");
    CHECK_TRUE(rejected == nullptr,
               "RNDR shader-corrupt decode yields no object");
  }
  vssnap_wire_writer_free(&writer);
}

static void configureNoopRenderState(Renderer *renderer) {
  renderer->drawColor = 0x123456;
  renderer->drawAlpha = 0.625f;
  renderer->drawFont = 3;
  renderer->drawHalign = 1;
  renderer->drawValign = 2;
  renderer->circlePrecision = 36;
  for (int matrix = 0; matrix < MATRICES_MAX; matrix++) {
    Matrix4f value;
    Matrix4f_identity(&value);
    for (int i = 0; i < 16; i++)
      value.m[i] = (float)(matrix + 1) * 100.0f + (float)i + 0.25f;
    renderer->gmlMatrices[matrix] = value;
  }
  renderer->cameraCurrent = 7;
  renderer->vtable->gpuSetTexFilter(renderer, true);
  renderer->vtable->gpuSetBlendEnable(renderer, true);
  renderer->vtable->gpuSetBlendEquation(renderer, bm_eq_reverse_subtract);
  renderer->vtable->gpuSetBlendModeExt(renderer, bm_src_alpha,
                                       bm_inv_dest_alpha, bm_one,
                                       bm_dest_color);
  renderer->vtable->gpuSetColorWriteEnable(renderer, false, true, false, true);
  renderer->vtable->gpuSetAlphaTestEnable(renderer, true);
  renderer->vtable->gpuSetAlphaTestRef(renderer, 96);
  renderer->vtable->gpuSetFog(renderer, true, 0x334455, 12.5f, 90.25f);
  if (renderer->vtable->setDepthState != nullptr)
    renderer->vtable->setDepthState(renderer, true, false, true);
}

static bool captureRenderBytes(Runner *runner, uint8_t **outBytes,
                               size_t *outLen, CaptureInstancesError *error) {
  return capture_render(runner, nullptr, outBytes, outLen, error);
}

static void testNoopRenderCaptureInstallRoundTrip(void) {
  DataWin dataWin;
  memset(&dataWin, 0, sizeof(dataWin));
  Runner runner;
  memset(&runner, 0, sizeof(runner));
  Renderer *renderer = NoopRenderer_create();
  renderer->runner = &runner;
  runner.renderer = renderer;
  renderer->vtable->init(renderer, &dataWin);
  configureNoopRenderState(renderer);

  CaptureInstancesError error;
  memset(&error, 0, sizeof(error));
  uint8_t *bytes = nullptr;
  size_t len = 0;
  CHECK_TRUE(captureRenderBytes(&runner, &bytes, &len, &error),
             "RNDR noop capture succeeds");
  CHECK_I64(len, VSSNAP_RNDR_WIRE_SIZE,
            "RNDR noop capture emits exactly 408 bytes");
  VssnapRndr *decoded = nullptr;
  CHECK_TRUE(vssnap_rndr_decode_wire(bytes, len, &decoded),
             "RNDR noop capture strict-decodes");
  if (decoded != nullptr) {
    VssnapRndr expected;
    fillNondefaultRndr(&expected);
    checkRndrMatches(decoded, &expected);
  }

  renderer->drawColor = 0xffffff;
  renderer->drawAlpha = 1.0f;
  renderer->drawFont = -1;
  renderer->drawHalign = 0;
  renderer->drawValign = 0;
  renderer->circlePrecision = 24;
  renderer->cameraCurrent = 0;
  Matrix4f identity;
  Matrix4f_identity(&identity);
  for (int matrix = 0; matrix < MATRICES_MAX; matrix++)
    renderer->gmlMatrices[matrix] = identity;
  renderer->vtable->gpuSetTexFilter(renderer, false);
  renderer->vtable->gpuSetBlendMode(renderer, bm_normal);
  renderer->vtable->gpuSetColorWriteEnable(renderer, true, true, true, true);
  renderer->vtable->gpuSetAlphaTestEnable(renderer, false);
  renderer->vtable->gpuSetAlphaTestRef(renderer, 0);
  renderer->vtable->gpuSetFog(renderer, false, 0, 0.0f, 1.0f);
  if (renderer->vtable->setDepthState != nullptr)
    renderer->vtable->setDepthState(renderer, false, true, false);

  SemanticSnapshot snapshot;
  memset(&snapshot, 0, sizeof(snapshot));
  snapshot.rndrBytes = bytes;
  snapshot.rndrLen = len;
  snapshot.rndr = decoded;
  memset(&error, 0, sizeof(error));
  CHECK_TRUE(install_render_state(&runner, &snapshot, nullptr, &error),
             "RNDR noop install succeeds");

  uint8_t *roundTrip = nullptr;
  size_t roundTripLen = 0;
  memset(&error, 0, sizeof(error));
  CHECK_TRUE(captureRenderBytes(&runner, &roundTrip, &roundTripLen, &error),
             "RNDR noop post-install capture succeeds");
  CHECK_TRUE(roundTripLen == len && memcmp(roundTrip, bytes, len) == 0,
             "RNDR noop capture/install wire bytes round-trip exactly");
  free(roundTrip);

  renderer->currentShader = 2;
  memset(&error, 0, sizeof(error));
  uint8_t *shaderBytes = nullptr;
  size_t shaderLen = 0;
  CHECK_TRUE(!captureRenderBytes(&runner, &shaderBytes, &shaderLen, &error),
             "RNDR capture hard-fails when currentShader is not -1");
  CHECK_TRUE(strstr(error.message, "currentShader") != nullptr,
             "RNDR shader capture failure names currentShader");
  renderer->currentShader = -1;

  renderer->drawDepth = 2.0f;
  memset(&error, 0, sizeof(error));
  CHECK_TRUE(!captureRenderBytes(&runner, &shaderBytes, &shaderLen, &error),
             "RNDR capture hard-fails on nontrivial d3d state");
  CHECK_TRUE(strstr(error.message, "d3d") != nullptr,
             "RNDR nontrivial d3d failure is named");
  renderer->drawDepth = 0.0f;

  if (decoded != nullptr) {
    SemanticSnapshot mutatedSnapshot = snapshot;
    VssnapWireWriter mutatedWriter;

    decoded->drawDepth = 1.0f;
    vssnap_wire_writer_init(&mutatedWriter);
    CHECK_TRUE(vssnap_rndr_encode_wire(decoded, &mutatedWriter),
               "RNDR nonzero drawDepth mutant re-encodes");
    mutatedSnapshot.rndrBytes = mutatedWriter.bytes;
    mutatedSnapshot.rndrLen = mutatedWriter.len;
    memset(&error, 0, sizeof(error));
    CHECK_TRUE(!install_render_state(&runner, &mutatedSnapshot, nullptr, &error),
               "RNDR install rejects nonzero drawDepth");
    vssnap_wire_writer_free(&mutatedWriter);
    decoded->drawDepth = 0.0f;

    decoded->legacyTextureCoordinates = 1;
    vssnap_wire_writer_init(&mutatedWriter);
    CHECK_TRUE(vssnap_rndr_encode_wire(decoded, &mutatedWriter),
               "RNDR legacy texture coordinate mutant re-encodes");
    mutatedSnapshot.rndrBytes = mutatedWriter.bytes;
    mutatedSnapshot.rndrLen = mutatedWriter.len;
    memset(&error, 0, sizeof(error));
    CHECK_TRUE(!install_render_state(&runner, &mutatedSnapshot, nullptr, &error),
               "RNDR install rejects legacyTextureCoordinates");
    vssnap_wire_writer_free(&mutatedWriter);
    decoded->legacyTextureCoordinates = 0;
  }

  vssnap_rndr_free(decoded);
  free(bytes);
  renderer->vtable->destroy(renderer);
}

static void drawRenderStateProbeScene(Renderer *renderer) {
  renderer->vtable->clearScreen(renderer, 0x202020, 1.0f);
  renderer->vtable->drawRectangle(renderer, 1.0f, 1.0f, 9.0f, 9.0f, 0x808080,
                                  0.75f, false);
  renderer->vtable->drawTriangle(renderer, 2.0f, 12.0f, 12.0f, 12.0f, 8.0f,
                                 3.0f, 0x204060, 0x608040, 0x806020, 0.8f,
                                 false);
  renderer->vtable->flush(renderer);
}

static void testModernRenderRestore(Renderer *renderer, int32_t appSurfaceId) {
  Runner *runner = renderer->runner;
  CHECK_TRUE(renderer->vtable->setRenderTarget(renderer, appSurfaceId, true),
             "bind application surface for render-state restore proof");
  renderer->vtable->applyProjection(
      renderer, &runner->defaultCameras[0].viewMatrix,
      &runner->defaultCameras[0].projectionMatrix);
  renderer->vtable->gpuSetBlendMode(renderer, bm_normal);
  renderer->vtable->gpuSetTexFilter(renderer, true);
  renderer->vtable->gpuSetColorWriteEnable(renderer, false, true, true, true);
  renderer->vtable->gpuSetAlphaTestEnable(renderer, true);
  renderer->vtable->gpuSetAlphaTestRef(renderer, 32);
  renderer->vtable->gpuSetFog(renderer, true, 0x405060, 15999.0f, 16001.0f);
  if (renderer->vtable->setDepthState != nullptr)
    renderer->vtable->setDepthState(renderer, true, false, true);

  drawRenderStateProbeScene(renderer);
  uint8_t beforePixels[APP_W * APP_H * 4];
  CHECK_TRUE(renderer->vtable->surfaceGetPixels(renderer, appSurfaceId,
                                                beforePixels),
             "read pre-restore render-state scene pixels");
  char beforeHash[65];
  hashPixels(beforePixels, sizeof(beforePixels), beforeHash);

  CaptureInstancesError error;
  memset(&error, 0, sizeof(error));
  uint8_t *bytes = nullptr;
  size_t len = 0;
  CHECK_TRUE(captureRenderBytes(runner, &bytes, &len, &error),
             "RNDR modern capture succeeds");
  VssnapRndr *decoded = nullptr;
  CHECK_TRUE(vssnap_rndr_decode_wire(bytes, len, &decoded),
             "RNDR modern capture strict-decodes");

  GLRenderer *gl = (GLRenderer *)renderer;
  GLint magFilter = 0;
  CHECK_TRUE(appSurfaceId >= 0 &&
                 (uint32_t)appSurfaceId < gl->surfaceCount &&
                 gl->surfaceTexture[appSurfaceId] != 0,
             "application surface has a restorable GL texture");
  glBindTexture(GL_TEXTURE_2D, gl->surfaceTexture[appSurfaceId]);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);

  renderer->vtable->gpuSetBlendMode(renderer, bm_add);
  renderer->vtable->gpuSetTexFilter(renderer, false);
  renderer->vtable->gpuSetColorWriteEnable(renderer, true, true, true, true);
  renderer->vtable->gpuSetAlphaTestEnable(renderer, false);
  renderer->vtable->gpuSetAlphaTestRef(renderer, 0);
  renderer->vtable->gpuSetFog(renderer, false, 0, 0.0f, 1.0f);
  if (renderer->vtable->setDepthState != nullptr)
    renderer->vtable->setDepthState(renderer, false, true, false);

  SemanticSnapshot snapshot;
  memset(&snapshot, 0, sizeof(snapshot));
  snapshot.rndrBytes = bytes;
  snapshot.rndrLen = len;
  snapshot.rndr = decoded;
  memset(&error, 0, sizeof(error));
  CHECK_TRUE(install_render_state(runner, &snapshot, nullptr, &error),
             "RNDR modern install succeeds");

  glBindTexture(GL_TEXTURE_2D, gl->surfaceTexture[appSurfaceId]);
  glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, &magFilter);
  CHECK_I64(magFilter, GL_LINEAR,
            "same-valued texFilter restore force-writes restored surface textures");

  drawRenderStateProbeScene(renderer);
  uint8_t afterPixels[APP_W * APP_H * 4];
  CHECK_TRUE(renderer->vtable->surfaceGetPixels(renderer, appSurfaceId,
                                                afterPixels),
             "read post-restore render-state scene pixels");
  char afterHash[65];
  hashPixels(afterPixels, sizeof(afterPixels), afterHash);
  printf("render-state restore pixel sha256 before %s after %s\n", beforeHash,
         afterHash);
  CHECK_TRUE(strcmp(beforeHash, afterHash) == 0,
             "render-state restore reproduces blend/fog/alpha/colorWrite/matrix pixels");

  vssnap_rndr_free(decoded);
  free(bytes);

  renderer->vtable->gpuSetColorWriteEnable(renderer, true, true, true, true);
  renderer->vtable->gpuSetAlphaTestEnable(renderer, false);
  renderer->vtable->gpuSetFog(renderer, false, 0, 0.0f, 1.0f);
  if (renderer->vtable->setDepthState != nullptr)
    renderer->vtable->setDepthState(renderer, false, true, false);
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
  // The hidden-window harness never runs the production frame loop, so the
  // renderer's game dimensions stay zero and the application-surface binding
  // scissors every fragment out (glScissor 0x0). Establish the frame geometry
  // exactly once so pixel proofs render for real.
  renderer->vtable->beginFrame(renderer, APP_W, APP_H, APP_W, APP_H);
  testModernBlendCanonicalization(renderer, appSurfaceId);
  testRndrWireRoundTrip();
  testModernRenderRestore(renderer, appSurfaceId);
  testNoopBlendCanonicalization();
  testNoopRenderCaptureInstallRoundTrip();

  renderer->vtable->destroy(renderer);
  platformExit();

  if (failures != 0) {
    fprintf(stderr, "FAIL: %d render-state assertions failed\n", failures);
    return 1;
  }
  printf("PASS: render-state assertions passed\n");
  return 0;
}
