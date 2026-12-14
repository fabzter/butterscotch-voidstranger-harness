#include "gl_renderer.h"
#include "input_recording.h"
#include "log.h"
#include "platformdefs.h"
#include "runner.h"
#include "runner_mouse_mapping.h"
#include "snapshot/capture_surfaces_meta.h"
#include "snapshot/vssnap_wire.h"
#include "utils.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

// Natural surface-install failure proof for the adapter/vtable chain.
//
// The p1b spike harness proved the mid-build fail-close contract of
// GLCommon_installSurfaceTable by injecting faults through test depth hooks,
// and called the builder directly. This harness instead drives the exact
// production propagation chain end to end in process:
//
//   install_surfaces_meta (the production SURF adapter)
//     -> renderer->vtable->installSurfaceTable (glInstallSurfaceTable)
//       -> GLCommon_installSurfaceTable (the production builder)
//         -> real GL object construction in a hidden SDL window
//
// The fault is NATURAL: a serialized live slot whose width exceeds the
// host's GL_MAX_TEXTURE_SIZE. That width is positive, integral, and well
// below INT32_MAX, so it passes wire-shape validation and the adapter's
// dimension gate untouched, reaches glTexImage2D/glRenderbufferStorage, and
// the driver itself refuses it. No test hook, fault hook, or shim sits
// anywhere in the chain; the only stubs below are the same link-closure
// seams the spike harness needs because gl_renderer.c compiles as one TU.
//
// Assertions:
//   1. install_surfaces_meta fails and its diagnostic is exactly
//      "SURF renderer install failed: <builder message>" with the builder's
//      natural text verbatim - the propagation proof.
//   2. The diagnostic contains no hook/injection vocabulary.
//   3. Fail-close: the live surface table is byte-identical to its pre-call
//      state (ids, textures, widths, heights, depth renderbuffers, count),
//      every pre-existing GL object still exists, and the GL bindings are
//      restored.
//   4. A success control through the identical chain installs a fresh table,
//      proving the harness drives the real path rather than passing
//      vacuously on a no-op.
//   5. A hostile-slot-LAST layout means every well-formed slot is fully
//      constructed before the driver refusal: the failure is genuinely
//      mid-build, not a first-slot fast path.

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
  SMALL_W = 16,
  SMALL_H = 16,
  MAX_SLOTS = 8,
};

static bool initHiddenGl(void) {
  gfx = MODERN_GL;
  if (!platformInit(APP_W, APP_H, "install-surface-natural-failure", true,
                    false)) {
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

// Counts live GL objects across the practical object-name space. glIs*
// queries are exact object-liveness probes (a generated name only becomes a
// real object once bound, and the install path binds every object it
// creates), so a correct failure cleanup leaves these counts unchanged while
// a leak raises them by exactly the temporaries the failure path dropped.
// This is what makes the natural-failure test non-vacuous for the cleanup
// half of fail-close behavior: removing glCommon_deleteSurfaceObjects from
// the failure path must fail here.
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
    // Pre-existing live objects must still be live GL names: fail-close
    // means the builder did not delete or overwrite the resident table.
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

// Build a wire-valid SURF object in memory. Slot order matters: every
// well-formed slot precedes the hostile one so the builder constructs real
// driver objects for them before the natural refusal - the failure is
// observably mid-build rather than a first-slot degenerate case.
static void buildHostileSurf(VssnapSurf *surf, VssnapSurfSlot *slots,
                             uint32_t hostileWidth) {
  memset(slots, 0, sizeof(VssnapSurfSlot) * 4);
  slots[0].surfaceId = 0;
  slots[0].width = APP_W;
  slots[0].height = APP_H;
  slots[0].present = 1;
  slots[0].hasPixels = 0;
  slots[0].mode = VSSNAP_SURF_MODE_METADATA_ONLY;
  slots[1].surfaceId = 1; // tombstone: present=0, everything else zero
  slots[2].surfaceId = 2;
  slots[2].width = SURF_W;
  slots[2].height = SURF_H;
  slots[2].present = 1;
  slots[2].hasPixels = 0;
  slots[2].mode = VSSNAP_SURF_MODE_METADATA_ONLY;
  slots[3].surfaceId = 3;
  slots[3].width = hostileWidth;
  slots[3].height = SMALL_H;
  slots[3].present = 1;
  slots[3].hasPixels = 0;
  slots[3].mode = VSSNAP_SURF_MODE_METADATA_ONLY;

  surf->slotCount = 4;
  surf->applicationSurfaceId = 0;
  surf->slots = slots;
}

static void buildValidSurf(VssnapSurf *surf, VssnapSurfSlot *slots) {
  memset(slots, 0, sizeof(VssnapSurfSlot) * 4);
  slots[0].surfaceId = 0;
  slots[0].width = APP_W;
  slots[0].height = APP_H;
  slots[0].present = 1;
  slots[0].hasPixels = 0;
  slots[0].mode = VSSNAP_SURF_MODE_METADATA_ONLY;
  slots[1].surfaceId = 1; // tombstone
  slots[2].surfaceId = 2;
  slots[2].width = SURF_W;
  slots[2].height = SURF_H;
  slots[2].present = 1;
  slots[2].hasPixels = 0;
  slots[2].mode = VSSNAP_SURF_MODE_METADATA_ONLY;
  slots[3].surfaceId = 3;
  slots[3].width = SMALL_W;
  slots[3].height = SMALL_H;
  slots[3].present = 1;
  slots[3].hasPixels = 0;
  slots[3].mode = VSSNAP_SURF_MODE_METADATA_ONLY;

  surf->slotCount = 4;
  surf->applicationSurfaceId = 0;
  surf->slots = slots;
}

int main(void) {
  if (!initHiddenGl()) {
    platformExit();
    return 1;
  }

  // The natural fault ingredient: one more texel row/column than the driver
  // allows. Probe the driver directly first so the harness fails loudly
  // (rather than vacuously passing) on a host where this does not fault.
  GLint maxTextureSize = 0;
  glGetIntegerv(GL_MAX_TEXTURE_SIZE, &maxTextureSize);
  if (maxTextureSize <= 0 || maxTextureSize >= INT32_MAX - 1) {
    fprintf(stderr, "FAIL: GL_MAX_TEXTURE_SIZE probe implausible (%d)\n",
            (int)maxTextureSize);
    platformExit();
    return 1;
  }
  uint32_t hostileWidth = (uint32_t)maxTextureSize + 1u;
  printf("GL_MAX_TEXTURE_SIZE=%d hostile width=%u\n", (int)maxTextureSize,
         hostileWidth);

  GLuint probeTexture = 0;
  glGenTextures(1, &probeTexture);
  glBindTexture(GL_TEXTURE_2D, probeTexture);
  glTexImage2D(GL_TEXTURE_2D, 0, GL_RGBA, (GLsizei)hostileWidth, SMALL_H, 0,
               GL_RGBA, GL_UNSIGNED_BYTE, nullptr);
  GLenum probeError = glGetError();
  glBindTexture(GL_TEXTURE_2D, 0);
  glDeleteTextures(1, &probeTexture);
  if (probeError == GL_NO_ERROR) {
    fprintf(stderr,
            "FAIL: driver accepted a %ux%u texture; natural fault unavailable "
            "on this host\n",
            hostileWidth, (uint32_t)SMALL_H);
    platformExit();
    return 1;
  }
  printf("driver probe: oversized glTexImage2D faults with 0x%x as required\n",
         (unsigned)probeError);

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

  // Resident table: application surface at slot 0 plus one live user
  // surface at slot 1. This is the state the failed install must not touch.
  int32_t appSurfaceId =
      renderer->vtable->ensureApplicationSurface(renderer, APP_W, APP_H);
  CHECK_I64(appSurfaceId, 0, "application surface occupies slot 0");
  int32_t residentId =
      renderer->vtable->createSurface(renderer, SURF_W, SURF_H);
  CHECK_I64(residentId, 1, "resident user surface id");
  CHECK_I64(gl->surfaceCount, 2, "resident surface count");

  SemanticSnapshot snapshot;
  memset(&snapshot, 0, sizeof(snapshot));
  VssnapSurf surf;
  VssnapSurfSlot slots[4];
  CaptureInstancesError error;

  // ---- Success control through the identical chain -----------------------
  buildValidSurf(&surf, slots);
  CHECK_TRUE(vssnap_surf_validate_wire_shape(&surf) == nullptr,
             "control surf passes wire validation");
  snapshot.surf = &surf;
  memset(&error, 0, sizeof(error));
  bool controlOk = install_surfaces_meta(&runner, &snapshot, nullptr, &error);
  CHECK_TRUE(controlOk, "success control installs through adapter+vtable");
  if (!controlOk) {
    fprintf(stderr, "control error: %s\n", error.message);
  }
  CHECK_I64(gl->surfaceCount, 4, "success control table shape");
  CHECK_TRUE(glIsFramebuffer(gl->surfaces[2]) == GL_TRUE,
             "success control slot 2 framebuffer live");
  CHECK_TRUE(glIsTexture(gl->surfaceTexture[3]) == GL_TRUE,
             "success control slot 3 texture live");
  CHECK_I64(gl->surfaceWidth[2], SURF_W, "success control slot 2 width");
  CHECK_I64(gl->surfaceWidth[3], SMALL_W, "success control slot 3 width");

  // Baseline for the failure proof is the post-control table: the natural
  // failure must leave exactly this state untouched.
  TableSnapshot baseline;
  snapshotTable(gl, modernGl, &baseline);
  GlObjectLiveness baselineLiveness = scanLiveGlObjects();
  printf("baseline liveness: fb=%d tex=%d rb=%d\n",
         baselineLiveness.framebuffers, baselineLiveness.textures,
         baselineLiveness.renderbuffers);

  // ---- Natural mid-build failure -----------------------------------------
  buildHostileSurf(&surf, slots, hostileWidth);
  const char *wireInvalid = vssnap_surf_validate_wire_shape(&surf);
  CHECK_TRUE(
      wireInvalid == nullptr,
      "hostile surf passes wire-shape validation (dims are legal wire data)");
  if (wireInvalid != nullptr) {
    fprintf(stderr, "unexpected wire rejection: %s\n", wireInvalid);
  }
  snapshot.surf = &surf;
  memset(&error, 0, sizeof(error));

  bool hostileOk = install_surfaces_meta(&runner, &snapshot, nullptr, &error);
  CHECK_TRUE(!hostileOk, "hostile install fails through adapter+vtable");

  // Propagation proof: the adapter wraps the builder's natural diagnostic
  // verbatim. The builder never mentions test hooks because none exist.
  const char *expectPrefix =
      "SURF renderer install failed: gl surface install ";
  CHECK_TRUE(
      strncmp(error.message, expectPrefix, strlen(expectPrefix)) == 0,
      "adapter diagnostic propagates the natural builder message verbatim");
  printf("natural failure diagnostic: %s\n", error.message);
  CHECK_TRUE(strstr(error.message, "inject") == nullptr,
             "diagnostic has no injection vocabulary");
  CHECK_TRUE(strstr(error.message, "hook") == nullptr,
             "diagnostic has no hook vocabulary");
  CHECK_TRUE(strstr(error.message, "spike") == nullptr,
             "diagnostic has no spike vocabulary");
  // The failure must be the driver's refusal surfacing at framebuffer
  // completeness or depth construction - the natural GL failure family,
  // never an argument/shape rejection (those would mean the dims never
  // reached the driver).
  CHECK_TRUE(
      strstr(error.message, "incomplete") != nullptr ||
          strstr(error.message, "renderbuffer") != nullptr ||
          strstr(error.message, "texture") != nullptr,
      "failure is a natural GL construction failure, not a shape rejection");
  CHECK_TRUE(strstr(error.message, "dimensions") == nullptr,
             "failure is not the adapter dimension gate");
  CHECK_TRUE(strstr(error.message, "wire shape") == nullptr,
             "failure is not wire validation");

  // Fail-close proof against the exact pre-call state.
  checkTableUnchanged(gl, modernGl, &baseline,
                      "live table byte-identical after natural failure");

  // Temporary-object cleanup proof: every framebuffer/texture/renderbuffer
  // the failed install created for pre-hostile slots (and the hostile slot's
  // partial construction) must be gone. glIs* counts are total-object
  // liveness, so a leaked temporary in ANY slot raises the delta.
  GlObjectLiveness afterFailure = scanLiveGlObjects();
  printf("post-failure liveness: fb=%d tex=%d rb=%d\n",
         afterFailure.framebuffers, afterFailure.textures,
         afterFailure.renderbuffers);
  CHECK_I64(afterFailure.framebuffers, baselineLiveness.framebuffers,
            "no framebuffers leaked by the failed install");
  CHECK_I64(afterFailure.textures, baselineLiveness.textures,
            "no textures leaked by the failed install");
  CHECK_I64(afterFailure.renderbuffers, baselineLiveness.renderbuffers,
            "no depth renderbuffers leaked by the failed install");

  renderer->vtable->destroy(renderer);
  platformExit();

  if (failures != 0) {
    fprintf(stderr, "install_surface_natural_failure: FAIL (%d failures)\n",
            failures);
    return 1;
  }
  printf("natural surface-install failure proof: adapter+vtable chain "
         "propagated the driver refusal, live table byte-identical\n");
  return 0;
}
