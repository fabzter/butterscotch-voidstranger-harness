#include "gl_renderer.h"
#include "input_recording.h"
#include "log.h"
#include "noop_renderer.h"
#include "platformdefs.h"
#include "runner.h"
#include "runner_mouse_mapping.h"
#include "snapshot/capture_surfaces.h"
#include "snapshot/capture_surfaces_meta.h"
#include "snapshot/vssnap_wire.h"
#include "utils.h"

#include <math.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Pixel-bearing SURF round-trip and atomic install proof.
//
// This harness drives the production layer-2 callbacks and the production
// renderer vtable chain in a hidden SDL GL window:
//
//   capture_surfaces -> canonical mode-1 SURF wire -> install_surfaces
//     -> renderer->vtable->installSurfaceTable
//       -> GLCommon_installSurfaceTable
//
// The pixel fixtures are vertically asymmetric on purpose. A Y-flip regression
// cannot pass the post-restore memcmp. Fault injection is test-local only:
// the glad entry pointers are reassigned around individual install calls and
// restored immediately afterward. Production code contains no test hooks.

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

enum {
  APP_W = 32,
  APP_H = 24,
  SURF_W = 64,
  SURF_H = 48,
  SCRATCH_W = 16,
  SCRATCH_H = 16,
  ODD_W = 5,
  ODD_H = 3,
  MAX_SLOTS = 8,
};

static bool initHiddenGl(void) {
  gfx = MODERN_GL;
  if (!platformInit(APP_W, APP_H, "surface-restore", true, false)) {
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
  GLuint surfaces[MAX_SLOTS];
  GLuint textures[MAX_SLOTS];
  GLuint depths[MAX_SLOTS];
  int32_t widths[MAX_SLOTS];
  int32_t heights[MAX_SLOTS];
  uint32_t count;
  GLint framebufferBinding;
  GLint textureBinding;
  GLint renderbufferBinding;
} TableSnapshot;

static void snapshotTable(GLRenderer *gl, GLModernRenderer *modernGl,
                          TableSnapshot *out) {
  memset(out, 0, sizeof(*out));
  out->count = gl->surfaceCount;
  for (uint32_t i = 0; i < gl->surfaceCount && i < MAX_SLOTS; i++) {
    out->surfaces[i] = gl->surfaces[i];
    out->textures[i] = gl->surfaceTexture[i];
    out->widths[i] = gl->surfaceWidth[i];
    out->heights[i] = gl->surfaceHeight[i];
    out->depths[i] =
        modernGl->surfaceDepth != nullptr ? modernGl->surfaceDepth[i] : 0;
  }
  glGetIntegerv(GL_FRAMEBUFFER_BINDING, &out->framebufferBinding);
  glGetIntegerv(GL_TEXTURE_BINDING_2D, &out->textureBinding);
#ifdef GL_RENDERBUFFER_BINDING
  glGetIntegerv(GL_RENDERBUFFER_BINDING, &out->renderbufferBinding);
#endif
}

typedef struct {
  int framebuffers;
  int textures;
  int renderbuffers;
} GlObjectLiveness;

static GlObjectLiveness scanLiveGlObjects(void) {
  GlObjectLiveness counts = {0, 0, 0};
  for (GLuint name = 1; name < 65536; name++) {
    if (glIsFramebuffer(name) == GL_TRUE)
      counts.framebuffers++;
    if (glIsTexture(name) == GL_TRUE)
      counts.textures++;
#ifdef GL_RENDERBUFFER
    if (glIsRenderbuffer(name) == GL_TRUE)
      counts.renderbuffers++;
#endif
  }
  return counts;
}

static void checkTableUnchanged(GLRenderer *gl, GLModernRenderer *modernGl,
                                const TableSnapshot *baseline,
                                const char *label) {
  TableSnapshot now;
  snapshotTable(gl, modernGl, &now);
  CHECK_I64(now.count, baseline->count, label);
  for (uint32_t i = 0; i < baseline->count && i < MAX_SLOTS; i++) {
    if (now.surfaces[i] != baseline->surfaces[i] ||
        now.textures[i] != baseline->textures[i] ||
        now.widths[i] != baseline->widths[i] ||
        now.heights[i] != baseline->heights[i] ||
        now.depths[i] != baseline->depths[i]) {
      fprintf(stderr, "FAIL %s:%d: %s slot %u diverged\n", __FILE__, __LINE__,
              label, i);
      failures++;
    }
    if (baseline->surfaces[i] != 0) {
      CHECK_TRUE(glIsFramebuffer(baseline->surfaces[i]) == GL_TRUE,
                 "pre-existing framebuffer object still exists");
    }
    if (baseline->textures[i] != 0) {
      CHECK_TRUE(glIsTexture(baseline->textures[i]) == GL_TRUE,
                 "pre-existing texture object still exists");
    }
  }
  CHECK_I64(now.framebufferBinding, baseline->framebufferBinding,
            "framebuffer binding restored");
  CHECK_I64(now.textureBinding, baseline->textureBinding,
            "texture binding restored");
  CHECK_I64(now.renderbufferBinding, baseline->renderbufferBinding,
            "renderbuffer binding restored");
}

static void fillVerticalPattern(uint8_t *rgba, int32_t width, int32_t height,
                                uint32_t seed) {
  for (int32_t y = 0; y < height; y++) {
    for (int32_t x = 0; x < width; x++) {
      size_t offset = ((size_t)y * (size_t)width + (size_t)x) * 4u;
      rgba[offset + 0] =
          (uint8_t)((seed + (uint32_t)x * 5u + (uint32_t)y * 31u) & 0xffu);
      rgba[offset + 1] = (uint8_t)((seed * 3u + (uint32_t)x * 7u +
                                    (uint32_t)(height - 1 - y) * 17u) &
                                   0xffu);
      rgba[offset + 2] = y < height / 2
                             ? (uint8_t)(16u + ((uint32_t)x * 3u & 47u))
                             : (uint8_t)(192u + ((uint32_t)x * 5u & 47u));
      rgba[offset + 3] =
          (uint8_t)(32u +
                    (((uint32_t)x * 11u + (uint32_t)y * 13u + seed) % 224u));
    }
  }
}

static bool writeTopDownPixelsDirect(Renderer *renderer, int32_t surfaceId,
                                     int32_t width, int32_t height,
                                     const uint8_t *rgba) {
  GLRenderer *gl = (GLRenderer *)renderer;
  if (surfaceId < 0 || (uint32_t)surfaceId >= gl->surfaceCount ||
      gl->surfaceTexture[surfaceId] == 0)
    return false;

  GLint previousTexture = 0;
  GLint previousUnpackAlignment = 4;
  glGetIntegerv(GL_TEXTURE_BINDING_2D, &previousTexture);
  glGetIntegerv(GL_UNPACK_ALIGNMENT, &previousUnpackAlignment);
  glBindTexture(GL_TEXTURE_2D, gl->surfaceTexture[surfaceId]);
  glPixelStorei(GL_UNPACK_ALIGNMENT, 1);

  size_t rowBytes = (size_t)width * 4u;
  for (int32_t y = 0; y < height; y++) {
    const uint8_t *row = rgba + (size_t)(height - 1 - y) * rowBytes;
    glTexSubImage2D(GL_TEXTURE_2D, 0, 0, y, width, 1, GL_RGBA, GL_UNSIGNED_BYTE,
                    row);
  }

  glPixelStorei(GL_UNPACK_ALIGNMENT, previousUnpackAlignment);
  glBindTexture(GL_TEXTURE_2D, (GLuint)previousTexture);
  return true;
}

static bool clearSurfacePixelsDirect(Renderer *renderer, int32_t surfaceId,
                                     int32_t width, int32_t height) {
  size_t len = (size_t)width * (size_t)height * 4u;
  uint8_t *zeros = (uint8_t *)calloc(1, len);
  if (zeros == nullptr)
    return false;
  bool ok = writeTopDownPixelsDirect(renderer, surfaceId, width, height, zeros);
  free(zeros);
  return ok;
}

static void checkSurfacePixelsExact(Renderer *renderer, int32_t surfaceId,
                                    int32_t width, int32_t height,
                                    const uint8_t *expected,
                                    const char *label) {
  size_t len = (size_t)width * (size_t)height * 4u;
  uint8_t *actual = (uint8_t *)malloc(len);
  CHECK_TRUE(actual != nullptr, "pixel comparison allocation");
  if (actual == nullptr)
    return;
  memset(actual, 0xa5, len);
  bool readOk = renderer->vtable->surfaceGetPixels(renderer, surfaceId, actual);
  CHECK_TRUE(readOk, label);
  if (readOk && memcmp(actual, expected, len) != 0) {
    size_t mismatch = len;
    for (size_t i = 0; i < len; i++) {
      if (actual[i] != expected[i]) {
        mismatch = i;
        break;
      }
    }
    fprintf(
        stderr,
        "FAIL %s:%d: %s first mismatch at byte %llu actual=%u expected=%u\n",
        __FILE__, __LINE__, label, (unsigned long long)mismatch,
        (unsigned)actual[mismatch], (unsigned)expected[mismatch]);
    failures++;
  }
  free(actual);
}

static void checkDepthCleared(Renderer *renderer, int32_t surfaceId,
                              const char *label) {
  GLRenderer *gl = (GLRenderer *)renderer;
  if (surfaceId < 0 || (uint32_t)surfaceId >= gl->surfaceCount ||
      gl->surfaces[surfaceId] == 0) {
    CHECK_TRUE(false, label);
    return;
  }

  GLint previousFramebuffer = 0;
  glGetIntegerv(GL_FRAMEBUFFER_BINDING, &previousFramebuffer);
  glBindFramebuffer(GL_FRAMEBUFFER, gl->surfaces[surfaceId]);
  while (glGetError() != GL_NO_ERROR) {
  }
  GLfloat depth = -1.0f;
  glReadPixels(gl->surfaceWidth[surfaceId] / 2,
               gl->surfaceHeight[surfaceId] / 2, 1, 1, GL_DEPTH_COMPONENT,
               GL_FLOAT, &depth);
  GLenum error = glGetError();
  glBindFramebuffer(GL_FRAMEBUFFER, (GLuint)previousFramebuffer);
  CHECK_I64(error, GL_NO_ERROR, "depth probe readback has no GL error");
  CHECK_TRUE(fabsf(depth - 1.0f) < 0.0001f, label);
  if (fabsf(depth - 1.0f) >= 0.0001f) {
    fprintf(stderr, "depth probe slot %d read %.6f\n", surfaceId, depth);
  }
}

static VssnapSurf *captureArtifact(Runner *runner, const char *label) {
  CaptureInstancesError error;
  memset(&error, 0, sizeof(error));
  uint8_t *wire = nullptr;
  size_t wireLen = 0;
  bool captureOk = capture_surfaces(runner, nullptr, &wire, &wireLen, &error);
  CHECK_TRUE(captureOk, label);
  if (!captureOk) {
    fprintf(stderr, "capture error: %s\n", error.message);
    return nullptr;
  }

  const char *reason = nullptr;
  VssnapSurf *surf = nullptr;
  bool decodeOk = vssnap_surf_decode_wire_ex(wire, wireLen, &surf, &reason);
  free(wire);
  CHECK_TRUE(decodeOk, "captured SURF wire decodes");
  if (!decodeOk) {
    fprintf(stderr, "decode rejection: %s\n",
            reason != nullptr ? reason : "unknown");
    return nullptr;
  }
  return surf;
}

static void expectCaptureFailure(Runner *runner, const char *label) {
  CaptureInstancesError error;
  memset(&error, 0, sizeof(error));
  uint8_t *wire = nullptr;
  size_t wireLen = 0;
  bool captureOk = capture_surfaces(runner, nullptr, &wire, &wireLen, &error);
  CHECK_TRUE(!captureOk, label);
  if (!captureOk) {
    printf("expected capture rejection (%s): %s\n", label, error.message);
  }
  free(wire);
}

static void checkArtifactShapeAndPixels(const VssnapSurf *surf,
                                        const uint8_t *appPixels,
                                        const uint8_t *userPixels,
                                        const uint8_t *oddPixels) {
  CHECK_TRUE(surf != nullptr, "captured SURF object exists");
  if (surf == nullptr)
    return;
  CHECK_I64(surf->slotCount, 4, "captured slot count");
  CHECK_I64(surf->applicationSurfaceId, 0, "captured application surface id");
  if (surf->slotCount != 4)
    return;

  const VssnapSurfSlot *app = &surf->slots[0];
  const VssnapSurfSlot *tombstone = &surf->slots[1];
  const VssnapSurfSlot *user = &surf->slots[2];
  const VssnapSurfSlot *odd = &surf->slots[3];
  CHECK_I64(app->present, 1, "application slot live");
  CHECK_I64(app->width, APP_W, "application slot width");
  CHECK_I64(app->height, APP_H, "application slot height");
  CHECK_I64(app->mode, VSSNAP_SURF_MODE_PIXEL_RGBA8,
            "application slot pixel mode");
  CHECK_I64(app->hasPixels, 1, "application slot carries pixels");
  CHECK_I64(app->pixelPayloadLength, (uint64_t)APP_W * APP_H * 4u,
            "application slot payload length");
  CHECK_TRUE(app->pixels != nullptr && memcmp(app->pixels, appPixels,
                                              (size_t)APP_W * APP_H * 4u) == 0,
             "application surface pixels captured exactly");

  CHECK_I64(tombstone->present, 0, "slot 1 tombstone present flag");
  CHECK_I64(tombstone->width, 0, "slot 1 tombstone width");
  CHECK_I64(tombstone->height, 0, "slot 1 tombstone height");
  CHECK_I64(tombstone->mode, VSSNAP_SURF_MODE_METADATA_ONLY,
            "slot 1 tombstone mode");
  CHECK_I64(tombstone->hasPixels, 0, "slot 1 tombstone hasPixels");
  CHECK_I64(tombstone->pixelPayloadLength, 0,
            "slot 1 tombstone payload length");
  CHECK_TRUE(tombstone->pixels == nullptr, "slot 1 tombstone pixels null");

  CHECK_I64(user->present, 1, "user slot live");
  CHECK_I64(user->width, SURF_W, "user slot width");
  CHECK_I64(user->height, SURF_H, "user slot height");
  CHECK_I64(user->mode, VSSNAP_SURF_MODE_PIXEL_RGBA8, "user slot pixel mode");
  CHECK_I64(user->hasPixels, 1, "user slot carries pixels");
  CHECK_I64(user->pixelPayloadLength, (uint64_t)SURF_W * SURF_H * 4u,
            "user slot payload length");
  CHECK_TRUE(
      user->pixels != nullptr &&
          memcmp(user->pixels, userPixels, (size_t)SURF_W * SURF_H * 4u) == 0,
      "user surface pixels captured exactly");

  CHECK_I64(odd->present, 1, "odd-height slot live");
  CHECK_I64(odd->width, ODD_W, "odd-height slot width");
  CHECK_I64(odd->height, ODD_H, "odd-height slot height");
  CHECK_I64(odd->mode, VSSNAP_SURF_MODE_PIXEL_RGBA8,
            "odd-height slot pixel mode");
  CHECK_I64(odd->hasPixels, 1, "odd-height slot carries pixels");
  CHECK_I64(odd->pixelPayloadLength, (uint64_t)ODD_W * ODD_H * 4u,
            "odd-height slot payload length");
  CHECK_TRUE(
      odd->pixels != nullptr &&
          memcmp(odd->pixels, oddPixels, (size_t)ODD_W * ODD_H * 4u) == 0,
      "odd-height surface pixels captured exactly");
}

// Test-local GL entry overrides. They are installed only for the duration of
// one install call, then the real glad entries are restored unconditionally.
static PFNGLGENFRAMEBUFFERSPROC realGlGenFramebuffers = nullptr;
static PFNGLCHECKFRAMEBUFFERSTATUSPROC realGlCheckFramebufferStatus = nullptr;
static PFNGLTEXSUBIMAGE2DPROC realGlTexSubImage2D = nullptr;
static bool failFramebufferGeneration = false;
static bool failFramebufferStatus = false;
static int failPixelUploadAtCall = 0;
static int pixelUploadCallCount = 0;

static void APIENTRY testGlGenFramebuffers(GLsizei n, GLuint *framebuffers) {
  if (failFramebufferGeneration) {
    if (n > 0)
      framebuffers[0] = 0;
    return;
  }
  realGlGenFramebuffers(n, framebuffers);
}

static GLenum APIENTRY testGlCheckFramebufferStatus(GLenum target) {
  if (failFramebufferStatus)
    return GL_FRAMEBUFFER_INCOMPLETE_ATTACHMENT;
  return realGlCheckFramebufferStatus(target);
}

static void APIENTRY testGlTexSubImage2D(GLenum target, GLint level,
                                         GLint xoffset, GLint yoffset,
                                         GLsizei width, GLsizei height,
                                         GLenum format, GLenum type,
                                         const void *pixels) {
  pixelUploadCallCount++;
  if (failPixelUploadAtCall == pixelUploadCallCount) {
    // A negative width is a driver-visible GL_INVALID_VALUE and writes no
    // pixels. This gives production code a real upload failure to detect.
    realGlTexSubImage2D(target, level, xoffset, yoffset, -1, height, format,
                        type, pixels);
    return;
  }
  realGlTexSubImage2D(target, level, xoffset, yoffset, width, height, format,
                      type, pixels);
}

typedef enum {
  FAULT_ALLOC,
  FAULT_FBO_STATUS,
  FAULT_UPLOAD,
  FAULT_UPLOAD_SECOND,
} FaultKind;

static void installFaultOverride(FaultKind kind) {
  realGlGenFramebuffers = glGenFramebuffers;
  realGlCheckFramebufferStatus = glCheckFramebufferStatus;
  realGlTexSubImage2D = glTexSubImage2D;
  failFramebufferGeneration = kind == FAULT_ALLOC;
  failFramebufferStatus = kind == FAULT_FBO_STATUS;
  failPixelUploadAtCall = kind == FAULT_UPLOAD ? 1
                        : kind == FAULT_UPLOAD_SECOND ? 2
                        : 0;
  pixelUploadCallCount = 0;
  if (kind == FAULT_ALLOC)
    glGenFramebuffers = testGlGenFramebuffers;
  if (kind == FAULT_FBO_STATUS)
    glCheckFramebufferStatus = testGlCheckFramebufferStatus;
  if (kind == FAULT_UPLOAD || kind == FAULT_UPLOAD_SECOND)
    glTexSubImage2D = testGlTexSubImage2D;
}

static void restoreFaultOverrides(void) {
  if (glGenFramebuffers == testGlGenFramebuffers)
    glGenFramebuffers = realGlGenFramebuffers;
  if (glCheckFramebufferStatus == testGlCheckFramebufferStatus)
    glCheckFramebufferStatus = realGlCheckFramebufferStatus;
  if (glTexSubImage2D == testGlTexSubImage2D)
    glTexSubImage2D = realGlTexSubImage2D;
  failFramebufferGeneration = false;
  failFramebufferStatus = false;
  failPixelUploadAtCall = 0;
  while (glGetError() != GL_NO_ERROR) {
  }
}

static void expectFaultedInstallPreservesOldTable(
    Runner *runner, Renderer *renderer, GLRenderer *gl,
    GLModernRenderer *modernGl, const VssnapSurf *artifact,
    int32_t dirtySurfaceId, FaultKind kind, const char *label) {
  TableSnapshot baseline;
  snapshotTable(gl, modernGl, &baseline);
  GlObjectLiveness baselineLiveness = scanLiveGlObjects();

  SemanticSnapshot installSnapshot;
  memset(&installSnapshot, 0, sizeof(installSnapshot));
  installSnapshot.surf = (VssnapSurf *)artifact;
  CaptureInstancesError error;
  memset(&error, 0, sizeof(error));

  installFaultOverride(kind);
  bool installOk = install_surfaces(runner, &installSnapshot, nullptr, &error);
  restoreFaultOverrides();

  CHECK_TRUE(!installOk, label);
  if (!installOk) {
    printf("expected install rejection (%s): %s\n", label, error.message);
  }
  if (kind == FAULT_UPLOAD)
    CHECK_I64(pixelUploadCallCount, 1,
              "first-upload fault probe stops at upload 1 of n");
  if (kind == FAULT_UPLOAD_SECOND)
    CHECK_I64(pixelUploadCallCount, 2,
              "second-upload fault probe reaches upload 2 of n");
  checkTableUnchanged(gl, modernGl, &baseline,
                      "faulted install leaves live surface table unchanged");
  GlObjectLiveness after = scanLiveGlObjects();
  CHECK_I64(after.framebuffers, baselineLiveness.framebuffers,
            "faulted install leaks no framebuffers");
  CHECK_I64(after.textures, baselineLiveness.textures,
            "faulted install leaks no textures");
  CHECK_I64(after.renderbuffers, baselineLiveness.renderbuffers,
            "faulted install leaks no depth renderbuffers");

  // Functional, not merely intact: the old table still reads back and still
  // accepts render-target bindings after the rejected install.
  size_t appLen = (size_t)APP_W * APP_H * 4u;
  uint8_t *appPixels = (uint8_t *)malloc(appLen);
  if (appPixels != nullptr) {
    memset(appPixels, 0xa5, appLen);
    CHECK_TRUE(renderer->vtable->surfaceGetPixels(renderer, 0, appPixels),
               "old application surface remains readable after fault");
    free(appPixels);
  } else {
    CHECK_TRUE(false, "fault proof allocation");
  }
  if (dirtySurfaceId >= 0) {
    CHECK_TRUE(
        renderer->vtable->setRenderTarget(renderer, dirtySurfaceId, false),
        "old user surface remains bindable after fault");
    renderer->vtable->setRenderTarget(renderer, RENDER_TARGET_HOST_FRAMEBUFFER,
                                      false);
  }
}

static void testNoopPixelRoundTrip(void) {
  enum { NOOP_W = 3, NOOP_H = 2 };
  uint8_t pixels[NOOP_W * NOOP_H * 4];
  fillVerticalPattern(pixels, NOOP_W, NOOP_H, 91u);

  DataWin dataWin;
  memset(&dataWin, 0, sizeof(dataWin));
  Runner runner;
  memset(&runner, 0, sizeof(runner));
  runner.applicationSurfaceId = 0;
  Renderer *renderer = NoopRenderer_create();
  renderer->runner = &runner;
  runner.renderer = renderer;
  renderer->vtable->init(renderer, &dataWin);

  VssnapSurfSlot slots[1];
  memset(slots, 0, sizeof(slots));
  slots[0].surfaceId = 0;
  slots[0].width = NOOP_W;
  slots[0].height = NOOP_H;
  slots[0].present = 1;
  slots[0].hasPixels = 1;
  slots[0].mode = VSSNAP_SURF_MODE_PIXEL_RGBA8;
  slots[0].pixelPayloadLength = sizeof(pixels);
  slots[0].pixels = pixels;
  VssnapSurf surf;
  memset(&surf, 0, sizeof(surf));
  surf.slotCount = 1;
  surf.applicationSurfaceId = 0;
  surf.slots = slots;

  SemanticSnapshot installSnapshot;
  memset(&installSnapshot, 0, sizeof(installSnapshot));
  installSnapshot.surf = &surf;
  CaptureInstancesError error;
  memset(&error, 0, sizeof(error));
  bool installOk = install_surfaces(&runner, &installSnapshot, nullptr, &error);
  CHECK_TRUE(installOk, "noop install accepts and records pixel payload");
  if (!installOk)
    fprintf(stderr, "noop install error: %s\n", error.message);

  uint8_t actual[sizeof(pixels)];
  memset(actual, 0, sizeof(actual));
  CHECK_TRUE(renderer->vtable->surfaceGetPixels(renderer, 0, actual),
             "noop surfaceGetPixels returns a stored payload");
  CHECK_TRUE(memcmp(actual, pixels, sizeof(pixels)) == 0,
             "noop stored pixels round-trip exactly");

  VssnapSurf *recaptured = captureArtifact(&runner, "noop pixel capture");
  if (recaptured != nullptr) {
    CHECK_I64(recaptured->slotCount, 1, "noop captured slot count");
    CHECK_TRUE(
        recaptured->slots[0].pixels != nullptr &&
            memcmp(recaptured->slots[0].pixels, pixels, sizeof(pixels)) == 0,
        "noop captured pixels exact");
    vssnap_surf_free(recaptured);
  }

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
  runner.views[0].cameraId = -1;

  Renderer *renderer = GLRenderer_create();
  GLRenderer *gl = (GLRenderer *)renderer;
  GLModernRenderer *modernGl = (GLModernRenderer *)renderer;
  gl->textureFormat = GL_RGBA;
  gl->surfaceFormat = GL_RGBA;
  renderer->runner = &runner;
  runner.renderer = renderer;
  renderer->vtable->init(renderer, &dataWin);

  int32_t appSurfaceId =
      renderer->vtable->ensureApplicationSurface(renderer, APP_W, APP_H);
  CHECK_I64(appSurfaceId, 0, "application surface occupies slot 0");
  int32_t scratchId =
      renderer->vtable->createSurface(renderer, SCRATCH_W, SCRATCH_H);
  CHECK_I64(scratchId, 1, "scratch surface occupies slot 1");
  renderer->vtable->surfaceFree(renderer, scratchId);
  CHECK_TRUE(!renderer->vtable->surfaceExists(renderer, scratchId),
             "slot 1 is a tombstone before capture");
  int32_t userSurfaceId =
      renderer->vtable->createSurface(renderer, SURF_W, SURF_H);
  CHECK_I64(userSurfaceId, 2, "user surface occupies slot 2");
  int32_t oddSurfaceId =
      renderer->vtable->createSurface(renderer, ODD_W, ODD_H);
  CHECK_I64(oddSurfaceId, 3, "odd-height surface occupies slot 3");
  CHECK_I64(gl->surfaceCount, 4, "capture surface table shape");

  size_t appLen = (size_t)APP_W * APP_H * 4u;
  size_t userLen = (size_t)SURF_W * SURF_H * 4u;
  size_t oddLen = (size_t)ODD_W * ODD_H * 4u;
  uint8_t *appPixels = (uint8_t *)malloc(appLen);
  uint8_t *userPixels = (uint8_t *)malloc(userLen);
  uint8_t *oddPixels = (uint8_t *)malloc(oddLen);
  CHECK_TRUE(appPixels != nullptr && userPixels != nullptr &&
                 oddPixels != nullptr,
             "pixel fixture allocation");
  if (appPixels == nullptr || userPixels == nullptr || oddPixels == nullptr) {
    free(appPixels);
    free(userPixels);
    free(oddPixels);
    renderer->vtable->destroy(renderer);
    platformExit();
    return 1;
  }
  fillVerticalPattern(appPixels, APP_W, APP_H, 17u);
  fillVerticalPattern(userPixels, SURF_W, SURF_H, 133u);
  fillVerticalPattern(oddPixels, ODD_W, ODD_H, 201u);
  CHECK_TRUE(writeTopDownPixelsDirect(renderer, 0, APP_W, APP_H, appPixels),
             "application fixture upload");
  CHECK_TRUE(writeTopDownPixelsDirect(renderer, userSurfaceId, SURF_W, SURF_H,
                                      userPixels),
             "user fixture upload");
  CHECK_TRUE(writeTopDownPixelsDirect(renderer, oddSurfaceId, ODD_W, ODD_H,
                                      oddPixels),
             "odd-height fixture upload");

  // Static-asset validation probes. Each mutation is scoped and restored so
  // teardown never walks past the real zero-length arrays.
  gl->textureCount++;
  expectCaptureFailure(&runner, "dynamic texture page count rejected");
  gl->textureCount--;
  dataWin.txtr.count++;
  expectCaptureFailure(&runner, "data.win texture count rejected");
  dataWin.txtr.count--;
  dataWin.tpag.count++;
  expectCaptureFailure(&runner, "dynamic texture page item count rejected");
  dataWin.tpag.count--;
  dataWin.sprt.count++;
  expectCaptureFailure(&runner, "dynamic sprite count rejected");
  dataWin.sprt.count--;
  dataWin.font.count++;
  expectCaptureFailure(&runner, "dynamic font count rejected");
  dataWin.font.count--;

  VssnapSurf *artifact = captureArtifact(&runner, "pixel-bearing SURF capture");
  checkArtifactShapeAndPixels(artifact, appPixels, userPixels, oddPixels);

  // The metadata-only adapter must refuse pixel payloads rather than
  // silently dropping them.
  if (artifact != nullptr) {
    SemanticSnapshot installSnapshot;
    memset(&installSnapshot, 0, sizeof(installSnapshot));
    installSnapshot.surf = artifact;
    CaptureInstancesError error;
    memset(&error, 0, sizeof(error));
    bool metadataOk =
        install_surfaces_meta(&runner, &installSnapshot, nullptr, &error);
    CHECK_TRUE(!metadataOk,
               "metadata-only install adapter rejects mode1 pixel payload");
    if (!metadataOk)
      printf("expected metadata adapter rejection: %s\n", error.message);
  }

  // Mutate the live table: the captured user surface dies, a dirty surface
  // is appended at id 3, and both live color buffers are zeroed. Restore
  // must recreate slot 2, preserve slot 1 as a tombstone, and drop id 3.
  renderer->vtable->surfaceFree(renderer, userSurfaceId);
  int32_t dirtySurfaceId =
      renderer->vtable->createSurface(renderer, SURF_W, SURF_H);
  CHECK_I64(dirtySurfaceId, 4, "dirty surface appended after tombstone");
  CHECK_TRUE(clearSurfacePixelsDirect(renderer, 0, APP_W, APP_H),
             "dirty application surface pixels");
  CHECK_TRUE(clearSurfacePixelsDirect(renderer, dirtySurfaceId, SURF_W, SURF_H),
             "dirty user surface pixels");
  CHECK_TRUE(clearSurfacePixelsDirect(renderer, oddSurfaceId, ODD_W, ODD_H),
             "dirty odd-height surface pixels");

  if (artifact != nullptr) {
    expectFaultedInstallPreservesOldTable(&runner, renderer, gl, modernGl,
                                          artifact, dirtySurfaceId, FAULT_ALLOC,
                                          "allocation failure rejects install");
    expectFaultedInstallPreservesOldTable(
        &runner, renderer, gl, modernGl, artifact, dirtySurfaceId,
        FAULT_FBO_STATUS, "framebuffer status failure rejects install");
    expectFaultedInstallPreservesOldTable(
        &runner, renderer, gl, modernGl, artifact, dirtySurfaceId, FAULT_UPLOAD,
        "first pixel upload failure rejects install");
    expectFaultedInstallPreservesOldTable(
        &runner, renderer, gl, modernGl, artifact, dirtySurfaceId,
        FAULT_UPLOAD_SECOND, "second pixel upload failure rejects install");

    SemanticSnapshot installSnapshot;
    memset(&installSnapshot, 0, sizeof(installSnapshot));
    installSnapshot.surf = artifact;
    CaptureInstancesError error;
    memset(&error, 0, sizeof(error));
    bool installOk =
        install_surfaces(&runner, &installSnapshot, nullptr, &error);
    CHECK_TRUE(installOk, "pixel-bearing production install succeeds");
    if (!installOk)
      fprintf(stderr, "install error: %s\n", error.message);

    CHECK_I64(gl->surfaceCount, 4, "restored surface count exact");
    CHECK_TRUE(!renderer->vtable->surfaceExists(renderer, 1),
               "restored slot 1 remains a tombstone");
    CHECK_TRUE(renderer->vtable->surfaceExists(renderer, 0),
               "restored application surface exists");
    CHECK_TRUE(renderer->vtable->surfaceExists(renderer, 2),
               "restored user surface exists");
    CHECK_I64(gl->surfaceWidth[0], APP_W, "restored application width");
    CHECK_I64(gl->surfaceHeight[0], APP_H, "restored application height");
    CHECK_I64(gl->surfaceWidth[2], SURF_W, "restored user width");
    CHECK_I64(gl->surfaceHeight[2], SURF_H, "restored user height");
    checkSurfacePixelsExact(renderer, 0, APP_W, APP_H, appPixels,
                            "application surface pixels restored exactly");
    checkSurfacePixelsExact(renderer, 2, SURF_W, SURF_H, userPixels,
                            "user surface pixels restored exactly");
    checkSurfacePixelsExact(renderer, 3, ODD_W, ODD_H, oddPixels,
                            "odd-height surface pixels restored exactly");
    checkDepthCleared(renderer, 0,
                      "application depth renderbuffer cleared to 1.0f");
    checkDepthCleared(renderer, 2, "user depth renderbuffer cleared to 1.0f");

    int32_t nextId =
        renderer->vtable->createSurface(renderer, SCRATCH_W, SCRATCH_H);
    CHECK_I64(nextId, 4, "post-restore surface id sequence exact");
  }

  testNoopPixelRoundTrip();

  if (artifact != nullptr)
    vssnap_surf_free(artifact);
  free(appPixels);
  free(userPixels);
  free(oddPixels);
  renderer->vtable->destroy(renderer);
  platformExit();

  if (failures != 0) {
    fprintf(stderr, "surface_restore: FAIL (%d failures)\n", failures);
    return 1;
  }
  printf("surface pixel capture/restore proof: exact pixels, tombstones, ids, "
         "depth, and atomic failure behavior\n");
  return 0;
}
