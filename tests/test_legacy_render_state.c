#include "gl_legacy_renderer.h"
#include "input_recording.h"
#include "log.h"
#include "platformdefs.h"
#include "runner.h"
#include "runner_mouse_mapping.h"
#include "utils.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Legacy fixed-function render-state proof. The probe creates one real
 * primitive texture through the production TPAG isolation path, then verifies
 * that render-state restore force-writes texture filtering even when the
 * logical texFilter value is already equal to the restored value. */

void platformLog(const logType type, const char *format, va_list va) {
  FILE *out = type == LOG_TYPE_NORMAL ? stdout : stderr;
  vfprintf(out, format, va);
}

enum GraphicsAPI gfx = LEGACY_GL;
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

static bool initHiddenLegacyGl(void) {
  gfx = LEGACY_GL;
  if (!platformInit(16, 16, "legacy-render-state", true, false)) {
    fprintf(stderr, "FAIL: platformInit(hidden legacy GL) failed\n");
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

static void fillRenderState(RendererRenderState *state, bool texFilter) {
  memset(state, 0, sizeof(*state));
  state->drawColor = 0xffffff;
  state->drawAlpha = 1.0f;
  state->drawFont = -1;
  state->circlePrecision = 24;
  for (int matrix = 0; matrix < MATRICES_MAX; matrix++)
    Matrix4f_identity(&state->gmlMatrices[matrix]);
  state->currentShader = -1;
  state->texFilter = texFilter;
  state->cameraCurrent = 0;
  state->drawDepth = 0.0f;
  state->legacyTextureCoordinates = false;
  state->blendEnable = true;
  state->blendMode = bm_normal;
  state->blendSFactor = bm_src_alpha;
  state->blendDFactor = bm_inv_src_alpha;
  state->blendSFactorAlpha = bm_src_alpha;
  state->blendDFactorAlpha = bm_inv_src_alpha;
  state->blendEquation = bm_eq_add;
  state->colorWriteR = true;
  state->colorWriteG = true;
  state->colorWriteB = true;
  state->colorWriteA = true;
  state->alphaTestEnable = false;
  state->alphaTestRef = 0.0f;
  state->fogEnable = false;
  state->fogStart = 0.0f;
  state->fogEnd = 1.0f;
  state->depthTestEnable = false;
  state->depthWriteEnable = true;
  state->depthCullEnable = false;
}

static void checkPrimitiveFilters(GLLegacyRenderer *legacyGl, GLint expected,
                                  const char *label) {
  GLint minFilter = 0;
  GLint magFilter = 0;
  glBindTexture(GL_TEXTURE_2D, legacyGl->primitiveTextures[0]);
  glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, &minFilter);
  glGetTexParameteriv(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, &magFilter);
  CHECK_I64(minFilter, expected, label);
  CHECK_I64(magFilter, expected, label);
}

int main(void) {
  if (!initHiddenLegacyGl()) {
    platformExit();
    return 1;
  }

  TexturePageItem tpag;
  memset(&tpag, 0, sizeof(tpag));
  tpag.present = true;
  tpag.sourceX = 0;
  tpag.sourceY = 0;
  tpag.sourceWidth = 8;
  tpag.sourceHeight = 8;
  tpag.targetWidth = 8;
  tpag.targetHeight = 8;
  tpag.boundingWidth = 8;
  tpag.boundingHeight = 8;
  tpag.texturePageId = 0;

  DataWin dataWin;
  memset(&dataWin, 0, sizeof(dataWin));
  dataWin.txtr.count = 1;
  dataWin.tpag.count = 1;
  dataWin.tpag.items = &tpag;

  Runner runner;
  memset(&runner, 0, sizeof(runner));
  runner.applicationSurfaceId = APPLICATION_SURFACE_ID;

  Renderer *renderer = GLLegacyRenderer_create();
  CHECK_TRUE(renderer != nullptr, "legacy renderer allocation succeeds");
  GLRenderer *gl = (GLRenderer *)renderer;
  GLLegacyRenderer *legacyGl = (GLLegacyRenderer *)renderer;
  gl->textureFormat = GL_RGBA;
  gl->surfaceFormat = GL_RGBA;
  renderer->runner = &runner;
  runner.renderer = renderer;
  renderer->vtable->init(renderer, &dataWin);

  uint8_t pixels[8 * 8 * 4];
  for (size_t i = 0; i < sizeof(pixels); i += 4) {
    pixels[i] = 0x40;
    pixels[i + 1] = 0x80;
    pixels[i + 2] = 0xc0;
    pixels[i + 3] = 0xff;
  }
  CHECK_TRUE(gl->textureCount == 1 && gl->glTextures[0] != 0,
             "legacy renderer precreated the fake texture page");
  glBindTexture(GL_TEXTURE_2D, gl->glTextures[0]);
  glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, 8, 8, 0, GL_RGBA, GL_UNSIGNED_BYTE,
               pixels);
  gl->textureWidths[0] = 8;
  gl->textureHeights[0] = 8;
  gl->textureLoaded[0] = true;

  renderer->legacyTextureCoordinates = true;
  renderer->vtable->primitiveBeginTexture(renderer, PRIMITIVE_TRIANGLES, 1);
  CHECK_I64(legacyGl->primitiveTextureCount, 1,
            "legacy primitive texture table has one entry");
  CHECK_TRUE(legacyGl->primitiveTextures != nullptr &&
                 legacyGl->primitiveTextures[0] != 0,
             "legacy primitive texture was created");
  if (legacyGl->primitiveTextureCount != 1 ||
      legacyGl->primitiveTextures == nullptr ||
      legacyGl->primitiveTextures[0] == 0) {
    renderer->vtable->destroy(renderer);
    platformExit();
    return 1;
  }
  checkPrimitiveFilters(legacyGl, GL_NEAREST,
                        "creation-time nearest filter baseline");

  RendererRenderState state;
  fillRenderState(&state, true);
  const char *backendError = nullptr;
  CHECK_TRUE(
      renderer->vtable->restoreRenderState(renderer, &state, &backendError),
      "false-to-true legacy render-state restore succeeds");
  CHECK_TRUE(renderer->texFilter,
             "false-to-true restore updates logical texFilter");
  checkPrimitiveFilters(
      legacyGl, GL_LINEAR,
      "false-to-true restore syncs primitive texture filters");

  glBindTexture(GL_TEXTURE_2D, legacyGl->primitiveTextures[0]);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MIN_FILTER, GL_NEAREST);
  glTexParameteri(GL_TEXTURE_2D, GL_TEXTURE_MAG_FILTER, GL_NEAREST);
  checkPrimitiveFilters(legacyGl, GL_NEAREST,
                        "manual primitive texture drift is observable");

  backendError = nullptr;
  CHECK_TRUE(
      renderer->vtable->restoreRenderState(renderer, &state, &backendError),
      "same-valued legacy render-state restore succeeds");
  CHECK_TRUE(renderer->texFilter,
             "same-valued restore leaves logical texFilter true");
  checkPrimitiveFilters(
      legacyGl, GL_LINEAR,
      "same-valued restore force-syncs primitive texture filters");

  renderer->vtable->destroy(renderer);
  platformExit();

  if (failures != 0) {
    fprintf(stderr, "FAIL: %d legacy render-state assertions failed\n",
            failures);
    return 1;
  }
  printf("PASS: legacy primitive texture force-sync assertions passed\n");
  return 0;
}
