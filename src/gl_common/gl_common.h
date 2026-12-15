#ifndef _BS_GL_COMMON_H_
#define _BS_GL_COMMON_H_

#include "common.h"
#include "renderer.h"
#include "runner.h"
#include <stdint.h>
#include "data_win.h"
#include "default_font/default_font.h"

struct GLRenderer;
typedef struct GLRenderer GLRenderer;

#if defined(__EMSCRIPTEN__) || defined(__ANDROID__) || defined(__SWITCH__)
#include <GLES3/gl3.h>
#elif PLATFORM_PS3
#include "ps3gl.h"
#include "rsxutil.h"
#elif PLATFORM_VITA
#include <vitaGL.h>
#else
#include <glad/glad.h>
#endif

void GLCommon_beginFrame(GLRenderer* gl, int32_t gameW, int32_t gameH, int32_t windowW, int32_t windowH);
void GLCommon_init(Renderer* renderer);
void GLCommon_destroy(Renderer* renderer);
void GLCommon_setTexFilter(Renderer* renderer, bool enable);
void GLCommon_forceTexFilter(Renderer* renderer, bool enable);
void GLCommon_applyTexFilter(bool enable);
void GLCommon_applyViewport(GLRenderer* gl, int32_t portX, int32_t portY, int32_t portW, int32_t portH);
typedef void (*GLApplyProjectionFunc)(Renderer* renderer, const Matrix4f* viewMatrix, const Matrix4f* projectionMatrix);
void GLCommon_beginView(Renderer* renderer, int32_t portX, int32_t portY, int32_t portW, int32_t portH, GLuint activeTexture, GLApplyProjectionFunc glApplyProjection);
void GLCommon_endView();
void GLCommon_beginGUI(
    Renderer* renderer, int32_t targetSurfaceId, GLuint hostFramebuffer, GLuint activeTexture, GLApplyProjectionFunc glApplyProjection,
    int32_t guiW, int32_t guiH, int32_t portX, int32_t portY, int32_t portW, int32_t portH
);
void GLCommon_setGuiProjection(Renderer *renderer, bool renderingToUserSurface, GLApplyProjectionFunc glApplyProjection, int32_t guiW, int32_t guiH);

// ===[ Letterbox blit ]===

// Computes the letterboxed destination rect for a gameW x gameH frame inside a windowW x windowH window.
// All four outputs are pixel coordinates with (0,0) at the bottom-left of the window (OpenGL convention).
void GLCommon_computeLetterbox(int32_t gameW, int32_t gameH, int32_t windowW, int32_t windowH, int32_t* outStartX, int32_t* outStartY, int32_t* outEndX, int32_t* outEndY);

// Blits the given FBO (typically the application_surface) into hostFbo with letterboxing (hostFbo 0 == the window).
void GLCommon_beginLetterboxBlit(GLuint fbo, GLuint hostFbo);
void GLCommon_endLetterboxBlit(int32_t fboWidth, int32_t fboHeight, int32_t gameW, int32_t gameH, int32_t windowW, int32_t windowH, GLuint hostFbo);

// ===[ Surface arrays ]===

// Texture handle flag distinguishing a surface texture (surface_get_texture) from a sprite (tpag+1) handle.
// Encoded as (GL_SURFACE_TEXTURE_FLAG | surfaceID); tpag counts never approach this, so the two can't collide.
#define GL_SURFACE_TEXTURE_FLAG 0x40000000u

uint32_t GLCommon_allocateSurfaceSlot(GLuint** surfaces, GLuint** surfaceTexture, int32_t** surfaceWidth, int32_t** surfaceHeight, uint32_t* count);

// Backend-specific depth renderbuffer hooks used by the atomic table builder.
// createDepth is called with the slot's temporary FBO already bound and must
// create/storage/attach a nonzero depth renderbuffer. deleteDepth destroys one
// temporary or previously live depth handle.
typedef bool (*GLCommonSurfaceDepthCreateFunc)(int32_t width, int32_t height, GLuint* outDepth, const char** outError);
typedef void (*GLCommonSurfaceDepthDeleteFunc)(GLuint depth);

// Optional backend-specific surface texture sizing hook. The logical surface
// dimensions remain the serialized contract; backends that require padded
// physical textures (legacy NPOT-incompatible GPUs) map them here. A zero
// textureWrapMode selects the original modern-GL policy (repeat for power-of-
// two textures, clamp otherwise); a nonzero value is applied to both axes.
typedef void (*GLCommonSurfaceTextureSizeFunc)(const GLRenderer* gl, int32_t logicalWidth, int32_t logicalHeight, int32_t* outTextureWidth, int32_t* outTextureHeight);
typedef struct {
    GLCommonSurfaceTextureSizeFunc textureSize;
    GLint textureWrapMode;
} GLCommonSurfaceInstallOptions;

// Atomically replaces the common append-only surface arrays. Every live slot
// is first built into temporary parallel arrays and validated for nonzero
// handles plus GL_FRAMEBUFFER_COMPLETE; any failure deletes only temporaries
// and leaves the live table untouched. When surfaceDepthIo is non-null its
// parallel array is kept synchronized through the depth callbacks.
// GLCommon_installSurfaceTable is the original modern-GL-shaped contract;
// GLCommon_installSurfaceTableEx additionally lets a backend preserve its own
// physical texture sizing/wrapping policy while reusing the same atomic
// fail-close builder.
bool GLCommon_installSurfaceTable(GLRenderer* gl, const RendererSurfaceInstallSlot* slots, uint32_t slotCount, int32_t serializedApplicationSurfaceId, GLuint** surfaceDepthIo, GLCommonSurfaceDepthCreateFunc createDepth, GLCommonSurfaceDepthDeleteFunc deleteDepth, const char** outError);
bool GLCommon_installSurfaceTableEx(GLRenderer* gl, const RendererSurfaceInstallSlot* slots, uint32_t slotCount, int32_t serializedApplicationSurfaceId, const GLCommonSurfaceInstallOptions* options, GLuint** surfaceDepthIo, GLCommonSurfaceDepthCreateFunc createDepth, GLCommonSurfaceDepthDeleteFunc deleteDepth, const char** outError);

// Validates that renderer and data.win static asset inventories still match
// the counts captured during renderer initialization.
bool GLCommon_validateStaticAssetCounts(Renderer* renderer, const char** outError);

// Uploads one top-down RGBA8 logical image to an existing texture using the
// bottom-up row order required by GL. Returns false when allocation or the GL
// upload itself fails; texture binding and unpack alignment are restored.
bool glCommon_uploadSurfaceRgbaTopDown(GLuint texture, int32_t width, int32_t height, const uint8_t* rgba);

#if ENABLE_P1B_SPIKES
// Spike-only save-state seam: deletes every surface FBO/color texture and resets the
// common parallel surface arrays to empty. Backend-specific resources (for example
// modern GL depth renderbuffers) must be released by the backend before calling this.
// Normal gameplay never calls it; it exists so the surface serialization proof can
// rebuild exact append-only slot positions instead of reusing live ids accidentally.
void GLCommon_spikeResetSurfaceTable(GLuint** surfaces, GLuint** surfaceTexture, int32_t** surfaceWidth, int32_t** surfaceHeight, uint32_t* count);
#endif

// Blits a region between two surface FBOs.
// If part == false, ignores src{X,Y,W,H} and copies the whole source to a matching-size box at (dstX, dstY) on the destination.
// If part == true, copies a src{W,H}-sized region starting at (srcX, srcY) on the source (top-down GML coords) to (dstX, dstY) on the destination.
// Silently returns if either id is invalid.
void GLCommon_surfaceBlit(GLuint* surfaces, int32_t* surfaceWidth, int32_t* surfaceHeight, uint32_t count, int32_t dstId, int32_t dstX, int32_t dstY, int32_t srcId, int32_t srcX, int32_t srcY, int32_t srcW, int32_t srcH, bool part);

// Reads a surface's pixels into a top-down RGBA8 buffer of size width*height*4.
// Returns false on invalid surfaceId.
// Saves/restores GL_FRAMEBUFFER_BINDING and GL_PACK_ALIGNMENT around the read.
bool GLCommon_surfaceGetPixels(GLuint* surfaces, int32_t* surfaceWidth, int32_t* surfaceHeight, uint32_t count, int32_t surfaceId, uint8_t* outRGBA);

bool GLCommon_surfaceSetPixels(Renderer* renderer, int32_t surfaceId, const uint8_t* rgba);
void GLCommon_surfaceUploadPixels(Renderer* renderer, int32_t surfaceId, int32_t w, int32_t h, const uint8_t* rgba);

// ===[ Blend mode translation ]===

// Maps a bm_* factor constant (bm_zero, bm_src_alpha, etc.) to a GL blend factor.
GLenum GLCommon_blendFactorToGL(int factor);

// Maps a bm_* mode constant (bm_normal, bm_add, bm_subtract, ...) to the
// canonical bm_eq_* equation produced by that simple mode in this engine.
int32_t GLCommon_blendModeToEquation(int mode);

// Maps a bm_* mode constant to its canonical GML source blend factor.
int32_t GLCommon_blendModeToSFactor(int mode);

// Maps a bm_* mode constant to its canonical GML destination blend factor.
int32_t GLCommon_blendModeToDFactor(int mode);

// Maps a canonical bm_eq_* equation constant to a GL blend equation.
GLenum GLCommon_blendEquationToGL(int equation);

#ifndef PLATFORM_PS3

// ===[ GL version queries ]===

typedef struct {
    int major;
    int minor;
    bool isGLES;
} GLVer;

// Returns the parsed GL version by reading glGetString(GL_VERSION).
GLVer GLCommon_getGLVersion(void);

#endif

// Utils

static inline uint8_t floatToUnormByte(float v) {
    if (v <= 0.0f) return 0;
    if (v >= 1.0f) return 255;
    return (uint8_t)(v * 255.0f + 0.5f);
}

// Primitives and vertices

typedef struct {
    float x, y, z;
    float u, v;
    uint8_t r, g, b, a;
} GlVertex;

typedef struct {
    int32_t type;
    int32_t vertexCount;
    GLuint textureId;
    bool hasTexture;
} GlPrimitive;

void GlPrimitive_reset(GlPrimitive* primitive);

void GLCommon_primitiveBegin(GlPrimitive* primitive, int32_t type, int32_t textureId);
void GLCommon_primitiveBeginTexture(GLRenderer* gl, int32_t primitiveType, GLuint resolvedTexture);
bool GLCommon_primitivePrepare(
    GlPrimitive* primitive, GLuint whiteTexture,
    GLenum* mode, GLuint* textureId
);
void GLCommon_drawVertex(
    GLRenderer* gl,
    float x, float y, float z,
    uint32_t color, float alpha,
    float u, float v
);

// ===[ Default UI font (drawTextUI) ]===

typedef struct {
    Font font;
    FontGlyph glyphs[DEFAULTFONT_GLYPH_COUNT];
    TexturePageItem tpag;
    bool initialized;
    GLuint texture; // 0 = not uploaded yet
} GLDefaultUIFont;

void GLCommon_initDefaultUIFont(GLDefaultUIFont* ui);
bool GLCommon_ensureDefaultFontTexture(GLRenderer* gl, GLDefaultUIFont* ui);
void GLCommon_deleteDefaultFontTexture(GLDefaultUIFont* ui);

// Common GL Renderer struct

enum GlMode {
    GL_MODE_LEGACY = 0,
    GL_MODE_MODERN = 1
};

struct GLRenderer {
    Renderer base; // Must be first field for struct embedding
    enum GlMode glMode;
    GLint textureFormat;
    GLint surfaceFormat; // 0 = unset, derive from textureFormat (compressed falls back to GL_RGBA)

    GlVertex* vertexData; // MAX_QUADS * VERTICES_PER_QUAD vertices
    GlPrimitive currentPrimitive;

    GLuint* glTextures;       // one GL texture per TXTR page
    int32_t* textureWidths;   // needed for UV normalization
    int32_t* textureHeights;
    bool* textureLoaded;      // lazy loading: true once PNG decoded and uploaded
    uint32_t textureCount;

    GLuint whiteTexture; // 1x1 white pixel for drawing primitives (rectangles, lines, etc.)

    // Embedded default UI font backing drawTextUI (see gl_common.h).
    GLDefaultUIFont defaultUI;

    int32_t windowW; // stored from beginFrame for endFrame blit
    int32_t windowH;
    int32_t gameW; // game width (matches the application_surface size)
    int32_t gameH; // game height (matches the application_surface size)

    // Original counts from data.win (dynamic slots start at these indices)
    uint32_t originalTexturePageCount;
    uint32_t originalTpagCount;
    uint32_t originalSpriteCount;

    bool colorWriteR, colorWriteG, colorWriteB, colorWriteA;

    // GML surfaces (each is an FBO with a backing color texture)
    GLuint* surfaces;
    GLuint* surfaceTexture;
    int32_t* surfaceWidth;
    int32_t* surfaceHeight;
    uint32_t surfaceCount;

    // Blending mode + factors
    bool blendEnable;
    int32_t currentBlendMode;
    int32_t currentBlendEquation;
    int32_t currentSFactor;
    int32_t currentDFactor;
    int32_t currentSFactorAlpha;
    int32_t currentDFactorAlpha;

    bool alphaTestEnable;
    float alphaTestRef;
};

static inline GLint GLCommon_surfaceInternalFormat(const GLRenderer* gl) {
    if (gl->surfaceFormat != 0) return gl->surfaceFormat;
#ifdef GL_COMPRESSED_RGBA
    return (gl->textureFormat == GL_COMPRESSED_RGBA) ? GL_RGBA : gl->textureFormat;
#else
    return gl->textureFormat;
#endif
};

#endif /* _BS_GL_COMMON_H_ */
