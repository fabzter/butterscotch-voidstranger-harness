#ifndef _BS_GL_RENDERER_H_
#define _BS_GL_RENDERER_H_

#include "common.h"
#include "gl_common.h"
#include "renderer.h"
#include "runner.h"
#if defined(__EMSCRIPTEN__) || defined(__ANDROID__) || defined(__SWITCH__)
#include <GLES3/gl3.h>
#elif PLATFORM_VITA
#include <vitaGL.h>
#define GL_BOOL 0x8B56
#else
#include <glad/glad.h>
#endif

typedef enum {
    BATCHTYPE_QUAD,
    BATCHTYPE_TRIANGLE
} BatchType;

// ===[ GLRenderer Struct ]===
typedef struct {
    char* name; // owned
    int32_t location;
    GLenum type;
    uint32_t samplerSlot;
} GLShaderUniform;

typedef struct {
    GLuint shaderId;
    bool compiled;
    uint32_t uniformCount;
    GLShaderUniform* uniforms;

    // cached uniforms
    GLShaderUniform* gmBaseTexture;
    GLShaderUniform* gmMatrices;
    GLShaderUniform* gmFogColour;
    GLShaderUniform* gmAlphaTestEnabled;
    GLShaderUniform* gmAlphaRefValue;
} GMLShader;

typedef struct GLModernRenderer {
    GLRenderer base; // Must be first field for struct embedding
    
    GMLShader* defaultShaderProgram;
    GMLShader* gmlShaders;
    uint32_t gmlShaderCount;

    bool fogEnable;
    uint32_t fogColor; // BGR
    float fogStart, fogEnd;

    GLuint vao, vertexBufferVao, vbo, ebo;

    BatchType batchType;
    int32_t batchCount;
    GLuint currentTextureId;

    GLuint hostFramebuffer; // present target for the composited frame, where 0 == the window
    GLuint* surfaceDepth;
    GlVertex* primitiveVertices;
    size_t primitiveVertexCapacity;
    bool primitiveLocalUV, batchLocalUV;
    float primitiveUVRect[4], batchUVRect[4];
    bool depthTest, depthWrite, cull;
    GLenum frontFace;
    bool savedDepthTest, savedDepthWrite, savedCull;
    bool guiActive;
    Matrix4f savedGUIWorld;
    GLint uTextureRect, uLocalUV;

    bool isGL3; // TRUE if running on OpenGL (ES) 3.x+
    bool isGLES;  // TRUE if running on OpenGL ES (GLES)

    // Cached default shader uniforms
    GLShaderUniform* uWorldViewProjection;
    GLShaderUniform* uWorldView;
    GLShaderUniform* uFogRange;
    GLShaderUniform* uFogColor;
    GLShaderUniform* uAlphaTestRef;
    GLShaderUniform* uAlphaTestEnabled;
    GLShaderUniform* uTexture;
} GLModernRenderer;

#if ENABLE_P1B_SPIKES
// Logical surface-table slot shape serialized by the save-state surface spike.
// width/height > 0 describe a live surface; width == height == 0 is a tombstone.
// Native FBO/texture/depth-buffer handles are deliberately absent: restore always
// allocates fresh handles while preserving numeric slot ids and tombstone positions.
typedef struct {
    int32_t width;
    int32_t height;
} GLSpikeSurfaceRestoreSlot;

// Spike-only save-state seam. Rebuilds the append-only surface table to exactly the
// serialized slot count/shape, keeping GLRenderer surface arrays and GLModernRenderer
// surfaceDepth in sync. applicationSurfaceId remains the runner's logical id and is
// not rewritten. Normal gameplay never calls this helper.
bool GLRenderer_spikeRestoreSurfaceTable(Renderer* renderer, const GLSpikeSurfaceRestoreSlot* slots, uint32_t count);
#endif

bool GLRenderer_ensureTextureLoaded(GLRenderer* gl, uint32_t pageId);
Renderer* GLRenderer_create(void);

#endif /* _BS_GL_RENDERER_H_ */
