#include <ctype.h>

#include "data_win.h"
#include "vm.h"
#include "vm_builtins.h"
#include "loop.h"

#include "platformdefs.h"
#include "stdio_compat.h"
#include <stdlib.h>
#include "string_compat.h"
#include <time.h>
#include <math.h>
#include <sys/stat.h>
#ifdef _WIN32
#include <windows.h>
#include <mmsystem.h>
#include <io.h>
#endif
#ifdef __APPLE__
#include <mach/mach.h>
#endif
#ifdef __GLIBC__
#include <malloc.h>
#ifdef __GLIBC_PREREQ
#if __GLIBC_PREREQ(2, 33)
#define HAVE_MALLINFO2
#endif
#endif
#endif
#ifndef __wasi__
#include <signal.h>
#endif

#include "runner_keyboard.h"
#include "ini.h"
#include "runner.h"
#include "input_recording.h"
#include "json_reader.h"
#include "snapshot/spike_graph.h"
#include "gml_array.h"
#include "gml_method.h"
#include "int_rvalue_hashmap.h"
#include "restore_file_state.h"
#include "debug_overlay.h"
#include "default_font/default_font.h"
#if (defined(ENABLE_LEGACY_GL) || defined(ENABLE_MODERN_GL) || ((defined(USE_GLFW3) || defined(USE_GLFW2)) && defined(ENABLE_SW_RENDERER))) && \
    !defined(__EMSCRIPTEN__) && !defined(__ANDROID__) && !defined(PLATFORM_PS3) && !defined(PLATFORM_VITA) && !defined(__SWITCH__)
#define USE_GLAD
#include <glad/glad.h>
#endif
#if defined(ENABLE_LEGACY_GL) || defined(ENABLE_MODERN_GL)
#include "gl_renderer.h"
#ifdef ENABLE_LEGACY_GL
#include "gl_legacy_renderer.h"
#endif
#include "gl_common.h"
#endif
#ifdef ENABLE_SW_RENDERER
#include "sw_renderer.h"
#endif
#ifdef ENABLE_NOOP_RENDERER
#include "noop_renderer.h"
#endif
#include "overlay_file_system.h"
#if defined(USE_OPENAL)
#include "al_audio_system.h"
#elif defined(USE_MINIAUDIO)
#include "ma_audio_system.h"
#endif
#include "noop_audio_system.h"
#include "stb_ds.h"
#include "stb_image_write.h"

#include "utils.h"
#include "profiler.h"
#include "gettime.h"

#ifdef PLATFORM_VITA
#include "vita_textures.h"
#endif

enum GraphicsAPI gfx;

#if defined(ENABLE_LEGACY_GL) || defined(ENABLE_MODERN_GL)
const GLuint *hostFramebuffer;
#endif

#ifndef _WIN32
#include <fcntl.h>
#include <unistd.h>
#else
/* we define this ourselves because psapi.h isn't available in msvc 4.0 */
typedef struct {
    DWORD cb;
    DWORD PageFaultCount;
    size_t PeakWorkingSetSize;
    size_t WorkingSetSize;
    size_t QuotaPeakPagedPoolUsage;
    size_t QuotaPagedPoolUsage;
    size_t QuotaPeakNonPagedPoolUsage;
    size_t QuotaNonPagedPoolUsage;
    size_t PagefileUsage;
    size_t PeakPagefileUsage;
} BS_PROCESS_MEMORY_COUNTERS;
#endif

static size_t get_used_memory(void) {
#if defined(__linux__)
    int fd = open("/proc/self/smaps_rollup", O_RDONLY);
    if (fd < 0)
        return 0;

    char buf[512];
    int n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0)
        return 0;
    buf[n] = '\0';

    char *p = buf;
    while (*p) {
        if (strncmp(p, "Anonymous:", 10) == 0) {
            p += 10;
            while (*p == ' ' || *p == '\t')
                p++;
            size_t kb = 0;
            while (*p >= '0' && *p <= '9')
                kb = kb * 10 + (size_t)(*p++ - '0');
            return kb * 1024;
        }
        while (*p && *p != '\n')
            p++;
        if (*p)
            p++;
    }
#elif defined(__APPLE__)
    task_basic_info_data_t info;
    mach_msg_type_number_t count = TASK_BASIC_INFO_COUNT;
    if (task_info(mach_task_self(), TASK_BASIC_INFO, (task_info_t)&info, &count) == KERN_SUCCESS) {
        return info.resident_size;
    }
#elif defined(_WIN32)
    typedef BOOL (WINAPI *GetProcessMemoryInfo_t)(HANDLE, BS_PROCESS_MEMORY_COUNTERS*, DWORD);
    static GetProcessMemoryInfo_t func = NULL;
    static bool initialized = false;

    if (!initialized) {
        initialized = true;
        HMODULE dll = LoadLibrary("psapi.dll");
        if (dll) {
            FARPROC p = GetProcAddress(dll, "GetProcessMemoryInfo");
            memcpy(&func, &p, sizeof(func));
        }
    }

    if (func) {
        BS_PROCESS_MEMORY_COUNTERS pmc;
        pmc.cb = sizeof(pmc);
        if (func(GetCurrentProcess(), &pmc, sizeof(pmc)))
            return pmc.WorkingSetSize;
    }
#endif
    return 0;
}

#ifdef USE_GLAD
static bool platformInitGlad(void) {
    glGetString = (PFNGLGETSTRINGPROC)platformGetProcAddress("glGetString");
    if (!glGetString)
        return 0;

    logInfo("OpenGL Version: %s\n", (const char*)glGetString(GL_VERSION));
    GLVer ver = GLCommon_getGLVersion();

    if (ver.isGLES) {
        if (!gladLoadGLES2Loader(platformGetProcAddress))
            return false;
    } else {
        if (!gladLoadGLLoader(platformGetProcAddress))
            return false;
    }
    return true;
}
#endif

#if (defined(ENABLE_MODERN_GL) || defined(ENABLE_LEGACY_GL)) && !defined(NDEBUG) && !defined(PLATFORM_VITA) && !defined(PLATFORM_WEB)
#define USE_OPENGL_DEBUG
static void APIENTRY glDebugCallback(GLenum source, GLenum type, GLuint id, GLenum severity, MAYBE_UNUSED GLsizei length, const GLchar* message, MAYBE_UNUSED const void* userParam) {
    const char* sourceStr;
    switch (source) {
        case GL_DEBUG_SOURCE_API: sourceStr = "API"; break;
        case GL_DEBUG_SOURCE_WINDOW_SYSTEM: sourceStr = "Window System"; break;
        case GL_DEBUG_SOURCE_SHADER_COMPILER: sourceStr = "Shader Compiler"; break;
        case GL_DEBUG_SOURCE_THIRD_PARTY: sourceStr = "Third Party"; break;
        case GL_DEBUG_SOURCE_APPLICATION: sourceStr = "Application"; break;
        case GL_DEBUG_SOURCE_OTHER: sourceStr = "Other"; break;
        default: sourceStr = "Unknown"; break;
    }

    const char* typeStr;
    switch (type) {
        case GL_DEBUG_TYPE_ERROR: typeStr = "Error"; break;
        case GL_DEBUG_TYPE_DEPRECATED_BEHAVIOR: typeStr = "Deprecated Behaviour"; break;
        case GL_DEBUG_TYPE_UNDEFINED_BEHAVIOR: typeStr = "Undefined Behaviour"; break;
        case GL_DEBUG_TYPE_PORTABILITY: typeStr = "Portability"; break;
        case GL_DEBUG_TYPE_PERFORMANCE: typeStr = "Performance"; break;
        case GL_DEBUG_TYPE_MARKER: typeStr = "Marker"; break;
        case GL_DEBUG_TYPE_PUSH_GROUP: typeStr = "Push Group"; break;
        case GL_DEBUG_TYPE_POP_GROUP: typeStr = "Pop Group"; break;
        case GL_DEBUG_TYPE_OTHER: typeStr = "Other"; break;
        default: typeStr = "Unknown"; break;
    }

    const char* severityStr;
    switch (severity) {
        case GL_DEBUG_SEVERITY_HIGH: severityStr = "High"; break;
        case GL_DEBUG_SEVERITY_MEDIUM: severityStr = "Medium"; break;
        case GL_DEBUG_SEVERITY_LOW: severityStr = "Low"; break;
        case GL_DEBUG_SEVERITY_NOTIFICATION: severityStr = "Notification"; break;
        default: severityStr = "Unknown"; break;
    }

    logInfo("[OpenGL %s] id=%u Type: %s; Severity: %s; Message: %.*s\n", sourceStr, id, typeStr, severityStr, (int) length, message);
}

static void installGLDebugCallback(void) {
    if (glDebugMessageCallback && glDebugMessageControl) {
        glEnable(GL_DEBUG_OUTPUT);
        glEnable(GL_DEBUG_OUTPUT_SYNCHRONOUS);
        glDebugMessageCallback(glDebugCallback, NULL);
        glDebugMessageControl(GL_DONT_CARE, GL_DONT_CARE, GL_DONT_CARE, 0, NULL, GL_TRUE);
        return;
    }

    if (glDebugMessageCallbackKHR && glDebugMessageControlKHR) {
        glEnable(GL_DEBUG_OUTPUT_KHR);
        glEnable(GL_DEBUG_OUTPUT_SYNCHRONOUS_KHR);
        glDebugMessageCallbackKHR(glDebugCallback, NULL);
        glDebugMessageControlKHR(GL_DONT_CARE, GL_DONT_CARE, GL_DONT_CARE, 0, NULL, GL_TRUE);
        return;
    }

    if (glDebugMessageCallbackARB && glDebugMessageControlARB) {
        glEnable(GL_DEBUG_OUTPUT_SYNCHRONOUS_ARB);
        glDebugMessageCallbackARB(glDebugCallback, NULL);
        glDebugMessageControlARB(GL_DONT_CARE, GL_DONT_CARE, GL_DONT_CARE, 0, NULL, GL_TRUE);
        return;
    }
}
#endif

// Resolves the window size for the specified operating system.
// The "--window-size" argument takes precedence over the default resolution for each platform.
static void resolveWindowSize(const CommandLineArgs* args, uint32_t gen8Width, uint32_t gen8Height, int32_t* outW, int32_t* outH) {
    if (args->windowWidth > 0 && args->windowHeight > 0) {
        *outW = args->windowWidth;
        *outH = args->windowHeight;
        return;
    }

    switch (args->osType) {
        case OS_PS4:
        case OS_XBOXONE:
        case OS_PS3:
        case OS_XBOX360:
            *outW = 1920;
            *outH = 1080;
            break;
        case OS_SWITCH:
            *outW = 1280;
            *outH = 720;
            break;
        case OS_PSVITA:
            *outW = 960;
            *outH = 544;
            break;
        default:
            *outW = (int32_t) gen8Width;
            *outH = (int32_t) gen8Height;
            break;
    }

    // Widescreen hack handling to grow the window size to match
    if (args->widescreenAspect > 0.0f && *outW > 0 && *outH > 0) {
        float nativeAspect = (float) *outW / (float) *outH;
        if (args->widescreenAspect > nativeAspect) {
            int widened = (int) ((float) *outH * args->widescreenAspect + 0.5f);
            if (widened > *outW) *outW = widened;
        } else if (args->widescreenAspect < nativeAspect) {
            int heightened = (int) ((float) *outW / args->widescreenAspect + 0.5f);
            if (heightened > *outH) *outH = heightened;
        }
    }
}

// Extracts the Runner arguments from a string, returning the values on stb_ds array
// The "Runner arguments" is used for the "--game-args" and for the game_change GML function
// Returns the modified array
char** extractRunnerArguments(char* rawArguments) {
    // The "saveptr" is used for strtok_r to store its state
    // So it is thread safe™
    char *saveptr;
    // We create a copy because strtok_r completely obliterates the original char buffer
    char* copy = safeStrdup(rawArguments);
    char* token = strtok_r(copy, " \t\r\n", &saveptr);
    char** array = nullptr;

    while (token != nullptr) {
        arrput(array, safeStrdup(token));
        token = strtok_r(nullptr, " \t\r\n", &saveptr);
    }

    free(copy);

    return array;
}

static char* buildGameChangeTargetPath(const char* currentDataWinPath, const char* workingDirectory, const char* dataWinFilename) {
    if (dataWinFilename == nullptr || dataWinFilename[0] == '\0') {
        return nullptr;
    }

    char* parentDir = safeStrdup(currentDataWinPath);
    bsGetDirname(parentDir);

    const char* normalizedWorkingDir = workingDirectory;
    while (*normalizedWorkingDir == '/' || *normalizedWorkingDir == '\\') {
        normalizedWorkingDir++;
    }

    bool needParentSeparator = parentDir[0] != '\0' && parentDir[strlen(parentDir) - 1] != '/' && parentDir[strlen(parentDir) - 1] != '\\';
    size_t newPathLen = strlen(parentDir) + (needParentSeparator ? 1 : 0) + strlen(normalizedWorkingDir) + 1 + strlen(dataWinFilename) + 1;
    char* newPath = (char *)safeMalloc(newPathLen);
    if (normalizedWorkingDir[0] == '\0') {
        snprintf(newPath, newPathLen, "%s%s%s", parentDir, needParentSeparator ? "/" : "", dataWinFilename);
    } else {
        snprintf(newPath, newPathLen, "%s%s%s/%s", parentDir, needParentSeparator ? "/" : "", normalizedWorkingDir, dataWinFilename);
    }

    free(parentDir);
    return newPath;
}

// ===[ SCREENSHOT ]===
// Reads the contents of an FBO (use 0 for the default framebuffer) into a PNG file.
// If forceOpaque is true, the alpha channel is overwritten with 255, fixing any clobbering done by blending modes.
#ifdef ENABLE_SCREENSHOTS
// When flipY is true, the image will be flipped vertically.
static void writeFramebufferAsPng(GLuint fbo, int width, int height, const char* filename, const char* logPrefix, bool forceOpaque, bool flipY) {
    glBindFramebuffer(GL_FRAMEBUFFER, fbo);

    int stride = width * 4;
    unsigned char* pixels = (unsigned char *)safeMalloc(stride * height);
    if (pixels == nullptr) {
        logWarn("Failed to allocate memory for %s (%dx%d)\n", logPrefix, width, height);
        return;
    }

    glReadPixels(0, 0, width, height, GL_RGBA, GL_UNSIGNED_BYTE, pixels);

    if (forceOpaque) {
        int totalPixels = width * height;
        repeat(totalPixels, i) pixels[i * 4 + 3] = 255;
    }

    if (flipY) {
        // Use stb's negative stride trick: point to the last row and use a negative stride to flip vertically.
        unsigned char* lastRow = pixels + (height - 1) * stride;
        stbi_write_png(filename, width, height, 4, lastRow, -stride);
    } else {
        stbi_write_png(filename, width, height, 4, pixels, stride);
    }

    free(pixels);
    logInfo("%s: %s (%dx%d)\n", logPrefix, filename, width, height);
}

static void captureScreenshot(GLuint fbo, const char* filenamePattern, int frameNumber, int width, int height, bool flipY) {
    if (filenamePattern == nullptr) {
        logWarn("Screenshot capture requested without a filename pattern\n");
        return;
    }

    char filename[512];
    snprintf(filename, sizeof(filename), filenamePattern, frameNumber);
    writeFramebufferAsPng(fbo, width, height, filename, "Screenshot saved", true, flipY);
}

// Dumps every live surface in the GL renderer as a PNG.
// Filename pattern takes two %d slots: frame number, then surface ID.
static void dumpAllSurfaces(GLRenderer* gl, const char* filenamePattern, int frameNumber) {
    if (filenamePattern == nullptr) {
        logWarn("Surface dump requested without a filename pattern\n");
        return;
    }
    
    repeat(gl->surfaceCount, surfaceId) {
        if (gl->surfaces[surfaceId] == 0)
            continue;

        int width = gl->surfaceWidth[surfaceId];
        int height = gl->surfaceHeight[surfaceId];
        if (0 >= width || 0 >= height) continue;

        char filename[512];
        snprintf(filename, sizeof(filename), filenamePattern, frameNumber, (int) surfaceId);
        writeFramebufferAsPng(gl->surfaces[surfaceId], width, height, filename, "Surface dump", false, false);
    }

    glBindFramebuffer(GL_FRAMEBUFFER, *hostFramebuffer);
}
#endif

// ===[ KEYBOARD INPUT ]===

InputRecording* globalInputRecording = nullptr;
TimeRecording* globalTimeRecording = nullptr;

// Restore fast-forward is orchestration state, not part of normal input
// playback: while active the sim runs as quickly as possible without presenting
// video/audio, then exactly one handshake commits external file lineage before
// the first unrecorded interactive frame.
static bool restoreFastForwardActive = false;

// A quickload/rewind control operation transfers ownership of the live branch
// to the Python orchestrator. If the old window is closed while it is parked
// for that operation, the old engine must disappear quietly: running the
// game's End-of-Game handlers or flushing its stale in-memory logs would race
// the replacement engine that already owns sandbox/ and live/.
static bool saveStateSuppressShutdownWrites = false;

static uint32_t generateInitialRandomSeed(void) {
    uint32_t seed = 0;
#ifdef _WIN32
    if (rand_s(&seed) == 0 && seed != 0) return seed;
#else
    FILE* entropy = fopen("/dev/urandom", "rb");
    if (entropy != nullptr) {
        size_t bytesRead = fread(&seed, 1, sizeof(seed), entropy);
        fclose(entropy);
        if (bytesRead == sizeof(seed) && seed != 0) return seed;
    }
#endif
    // Fallback is still process/host entropy rather than a constant: mix two
    // independent clocks, the process id, and an ASLR-sensitive address.
    uint64_t a = nowNanos();
    uint64_t b = nowRealtimeNanos();
#ifdef _WIN32
    uint64_t pid = (uint64_t) GetCurrentProcessId();
#else
    uint64_t pid = (uint64_t) getpid();
#endif
    uint64_t addr = (uint64_t) (uintptr_t) &seed;
    uint64_t mixed = a ^ (b << 1) ^ (pid << 32) ^ addr;
    mixed ^= mixed >> 33;
    mixed *= 0xff51afd7ed558ccdULL;
    mixed ^= mixed >> 33;
    seed = (uint32_t) mixed;
    return seed != 0 ? seed : 1u;
}

static bool restoreFileExists(const char* path) {
    FILE* file = fopen(path, "rb");
    if (file == nullptr) return false;
    fclose(file);
    return true;
}

// ===[ SAVE-STATE CONTROL PLANE ]===
//
// Save-state hotkeys are engine-meta input, not game input. The engine flushes
// the complete in-memory input/time recordings at an exact stepped-frame
// boundary, writes one atomic request file, then waits with all platform input
// shielded. The Python SlotSession owns slot selection, branch lineage, and
// process replacement; this file plane deliberately carries no game-state or
// donor-path authority in the other direction.

typedef enum {
    SAVE_STATE_OPERATION_NONE = 0,
    SAVE_STATE_OPERATION_QUICKSAVE = 1,
    SAVE_STATE_OPERATION_QUICKLOAD = 2,
    SAVE_STATE_OPERATION_REWIND = 3,
} SaveStateOperation;

typedef enum {
    SAVE_STATE_RESPONSE_OK = 0,
    SAVE_STATE_RESPONSE_ERROR = 1,
    SAVE_STATE_RESPONSE_TIMEOUT = 2,
    SAVE_STATE_RESPONSE_CLOSED = 3,
} SaveStateResponseResult;

#define SAVE_STATE_CONTROL_TIMEOUT_MS 30000

static int saveStateRequestSequence = 0;

static char* saveStateJoinPath(const char* directory, const char* leaf) {
    size_t length = strlen(directory) + strlen(leaf) + 2;
    char* path = (char*) safeMalloc(length);
    snprintf(path, length, "%s/%s", directory, leaf);
    return path;
}

static bool saveStateControlDirectoryExists(const char* saveStateDir) {
    char* controlDir = saveStateJoinPath(saveStateDir, "control");
    struct stat controlStat;
    bool exists = stat(controlDir, &controlStat) == 0 && S_ISDIR(controlStat.st_mode);
    free(controlDir);
    return exists;
}

static void saveStateWriteJsonString(FILE* file, const char* value) {
    fputc('"', file);
    for (const unsigned char* cursor = (const unsigned char*) value; *cursor != '\0'; cursor++) {
        switch (*cursor) {
            case '"': fputs("\\\"", file); break;
            case '\\': fputs("\\\\", file); break;
            case '\b': fputs("\\b", file); break;
            case '\f': fputs("\\f", file); break;
            case '\n': fputs("\\n", file); break;
            case '\r': fputs("\\r", file); break;
            case '\t': fputs("\\t", file); break;
            default:
                if (*cursor < 0x20) fprintf(file, "\\u%04x", (unsigned int) *cursor);
                else fputc(*cursor, file);
                break;
        }
    }
    fputc('"', file);
}

static bool saveStateWriteRequest(const CommandLineArgs* args, const char* operation, const char* requestId, int32_t frameCount, Runner* runner) {
    double virtualTimeBaseMs = Runner_osTimeMs(runner);
    if (!isfinite(virtualTimeBaseMs)) {
        logError("SaveState: refusing to write %s request with non-finite time base\n", operation);
        return false;
    }

    char* controlDir = saveStateJoinPath(args->saveStateDir, "control");
    char* finalPath = saveStateJoinPath(controlDir, "request.json");
    size_t tempLength = strlen(finalPath) + strlen(".tmp") + 1;
    char* tempPath = (char*) safeMalloc(tempLength);
    snprintf(tempPath, tempLength, "%s.tmp", finalPath);

    FILE* file = fopen(tempPath, "wb");
    bool ok = file != nullptr;
    if (ok) {
        fputs("{\"version\":1,\"operation\":", file);
        saveStateWriteJsonString(file, operation);
        fputs(",\"request_id\":", file);
        saveStateWriteJsonString(file, requestId);
        fprintf(file, ",\"frame_count\":%d,\"runner_frame\":%d,\"virtual_time_base_ms\":%.17g,\"input_log\":",
            (int) frameCount, (int) runner->frameCount, virtualTimeBaseMs);
        saveStateWriteJsonString(file, args->recordInputsPath != nullptr ? args->recordInputsPath : "");
        fputs(",\"time_log\":", file);
        saveStateWriteJsonString(file, args->timeLogPath != nullptr ? args->timeLogPath : "");
        fputs("}\n", file);
        if (fclose(file) != 0) ok = false;
    }
    if (ok && rename(tempPath, finalPath) != 0) {
        remove(finalPath);
        ok = rename(tempPath, finalPath) == 0;
    }
    if (!ok) {
        remove(tempPath);
        logError("SaveState: failed to write %s control request '%s'\n", operation, finalPath);
    } else {
        logInfo("SaveState: wrote %s request at input frame %d (runner frame %d)\n",
            operation, frameCount, runner->frameCount);
    }
    free(controlDir);
    free(finalPath);
    free(tempPath);
    return ok;
}

static bool saveStateFlushRecordings(void) {
    if (globalInputRecording == nullptr || !globalInputRecording->isRecording ||
        globalTimeRecording == nullptr || !globalTimeRecording->isRecording) {
        logError("SaveState: input/time recording is not active; refusing to create a slot boundary\n");
        return false;
    }
    bool inputOk = InputRecording_save(globalInputRecording);
    bool timeOk = TimeRecording_save(globalTimeRecording);
    if (!inputOk || !timeOk) {
        logError("SaveState: failed to flush input/time recordings at the control boundary\n");
        return false;
    }
    return true;
}

static void saveStateRemoveControlFile(const char* controlDir, const char* leaf) {
    char* path = saveStateJoinPath(controlDir, leaf);
    remove(path);
    free(path);
}

static char* saveStateReadSmallFile(const char* path) {
    FILE* file = fopen(path, "rb");
    if (file == nullptr) return nullptr;
    if (fseek(file, 0, SEEK_END) != 0) {
        fclose(file);
        return nullptr;
    }
    long size = ftell(file);
    if (size < 0 || size > 16384 || fseek(file, 0, SEEK_SET) != 0) {
        fclose(file);
        return nullptr;
    }
    char* contents = (char*) safeMalloc((size_t) size + 1);
    size_t bytesRead = fread(contents, 1, (size_t) size, file);
    fclose(file);
    if (bytesRead != (size_t) size) {
        free(contents);
        return nullptr;
    }
    contents[size] = '\0';
    return contents;
}

// Read one correlated response/heartbeat. Any malformed or mismatched file is
// stale control-plane debris from an earlier request/process and is deleted so
// it cannot be consumed by this or a later unrelated request.
static bool saveStateControlMessageMatches(const char* controlDir, const char* leaf,
    const char* requestId, const char* operation) {
    char* path = saveStateJoinPath(controlDir, leaf);
    if (!restoreFileExists(path)) {
        free(path);
        return false;
    }
    char* contents = saveStateReadSmallFile(path);
    bool matches = false;
    if (contents != nullptr) {
        JsonValue* root = JsonReader_parse(contents);
        if (root != nullptr && JsonReader_isObject(root)) {
            JsonValue* version = JsonReader_getJsonValueByKey(root, "version");
            JsonValue* responseRequestId = JsonReader_getJsonValueByKey(root, "request_id");
            JsonValue* responseOperation = JsonReader_getJsonValueByKey(root, "operation");
            matches = version != nullptr && JsonReader_isNumber(version) && JsonReader_getInt(version) == 1 &&
                responseRequestId != nullptr && JsonReader_isString(responseRequestId) &&
                strcmp(JsonReader_getString(responseRequestId), requestId) == 0 &&
                responseOperation != nullptr && JsonReader_isString(responseOperation) &&
                strcmp(JsonReader_getString(responseOperation), operation) == 0;
        }
        if (root != nullptr) JsonReader_free(root);
        free(contents);
    }
    if (!matches) remove(path);
    free(path);
    return matches;
}

static SaveStateResponseResult saveStateWaitForResponse(Runner* runner, const char* controlDir,
    int32_t timeoutMs, const char* requestId, const char* operation) {
    uint64_t timeoutNs = (uint64_t) timeoutMs * 1000000ULL;
    uint64_t deadline = nowNanos() + timeoutNs;
    while (nowNanos() < deadline) {
        if (saveStateControlMessageMatches(controlDir, "response.ok", requestId, operation)) {
            saveStateRemoveControlFile(controlDir, "response.ok");
            return SAVE_STATE_RESPONSE_OK;
        }
        if (saveStateControlMessageMatches(controlDir, "response.error", requestId, operation)) {
            saveStateRemoveControlFile(controlDir, "response.error");
            return SAVE_STATE_RESPONSE_ERROR;
        }
        if (saveStateControlMessageMatches(controlDir, "response.heartbeat", requestId, operation)) {
            // Long Stage-1 restores legitimately exceed one fixed replay-budget
            // timeout. The controller heartbeats through both handshake waits;
            // each correlated heartbeat proves progress/cancellation ownership
            // and extends the engine-side liveness deadline.
            saveStateRemoveControlFile(controlDir, "response.heartbeat");
            deadline = nowNanos() + timeoutNs;
        }

        // Keep the OS window responsive without letting keys, text, mouse, or
        // gamepad mutations cross the exact recorded boundary. This mirrors
        // the restore acknowledgement wait rather than inventing a second
        // input-shielding policy.
        InputLiveStateSnapshot pumpSnapshot;
        InputLiveStateSnapshot_capture(&pumpSnapshot, runner);
        bool closeRequested = platformHandleEvents();
        InputLiveStateSnapshot_restore(&pumpSnapshot, runner);
        if (closeRequested) return SAVE_STATE_RESPONSE_CLOSED;
        platformSleepUntil(nowNanos() + 1000000ULL);
    }
    return SAVE_STATE_RESPONSE_TIMEOUT;
}

static bool saveStateHandlePendingOperation(Runner* runner, const CommandLineArgs* args,
    SaveStateOperation operation, int32_t recordingFrameCount,
    uint64_t* lastFrameStartTime, uint64_t* lastFrameTime) {
    const char* operationName = operation == SAVE_STATE_OPERATION_QUICKSAVE ? "quicksave"
        : operation == SAVE_STATE_OPERATION_QUICKLOAD ? "quickload"
        : "rewind";
    // The flush is part of the engine-meta pause too. Start the exclusion
    // clock before it so large artifact writes cannot leak a multi-second
    // stall into the next interactive frame delta outside Runner_noteMetaPause.
    uint64_t waitStart = nowNanos();
    if (!saveStateFlushRecordings()) return true;

    char* controlDir = saveStateJoinPath(args->saveStateDir, "control");
    // A response can only apply to the request it explicitly correlates with.
    // Remove debris before publishing so a late response from a previous
    // process/request cannot be consumed as this request's result.
    saveStateRemoveControlFile(controlDir, "response.ok");
    saveStateRemoveControlFile(controlDir, "response.error");
    saveStateRemoveControlFile(controlDir, "response.heartbeat");

    saveStateRequestSequence++;
    // Request IDs must be unique across replacement-engine generations, not
    // merely within this process: a late error/heartbeat for an old restore
    // must never satisfy a same-operation request from its successor. Wall and
    // monotonic nanoseconds plus the per-process sequence make collisions
    // practically impossible while keeping the id plain JSON data.
    char requestId[96];
    snprintf(requestId, sizeof(requestId), "%llu-%llu-%d",
        (unsigned long long) nowRealtimeNanos(),
        (unsigned long long) nowNanos(),
        saveStateRequestSequence);
    if (!saveStateWriteRequest(args, operationName, requestId, recordingFrameCount, runner)) {
        free(controlDir);
        return true;
    }

    if (runner->audioSystem != nullptr && runner->audioSystem->vtable != nullptr &&
        runner->audioSystem->vtable->suspend != nullptr) {
        runner->audioSystem->vtable->suspend(runner->audioSystem);
    }

    SaveStateResponseResult result = saveStateWaitForResponse(runner, controlDir, SAVE_STATE_CONTROL_TIMEOUT_MS, requestId, operationName);
    uint64_t waitEnd = nowNanos();

    if (runner->audioSystem != nullptr && runner->audioSystem->vtable != nullptr &&
        runner->audioSystem->vtable->resume != nullptr) {
        runner->audioSystem->vtable->resume(runner->audioSystem);
    }

    // The control plane is outside the game. Exclude the full parent round-trip
    // from frame deltas, session time, os/time builtins, virtual-time release,
    // and host frame pacing instead of hiding a multi-second jump in frame N+1.
    Runner_noteMetaPause(runner, waitEnd - waitStart);
    if (lastFrameStartTime != nullptr) *lastFrameStartTime = waitEnd;
    if (lastFrameTime != nullptr) *lastFrameTime = waitEnd;

    if (result == SAVE_STATE_RESPONSE_TIMEOUT) {
        logWarn("SaveState: timed out waiting for %s controller response; resuming unchanged\n", operationName);
        saveStateRemoveControlFile(controlDir, "request.json");
    } else if (result == SAVE_STATE_RESPONSE_ERROR) {
        logWarn("SaveState: controller rejected %s; resuming unchanged\n", operationName);
    } else if (result == SAVE_STATE_RESPONSE_CLOSED) {
        logInfo("SaveState: window closed while waiting for %s controller\n", operationName);
        // Every control operation owns the exact paused boundary while the
        // controller works. A close during quicksave is just as much a race
        // with sandbox.capture() as a close during quickload/rewind: shutdown
        // game-save/recording writes must not mutate files underneath that
        // capture. Ownership transfers back only after proven handback (or is
        // irrelevant because this process is exiting for a quicksave close).
        saveStateSuppressShutdownWrites = true;
    }
    free(controlDir);
    return result != SAVE_STATE_RESPONSE_CLOSED;
}

// Reserve and consume F9-F11 at exactly one input boundary. Filtering is a
// separate helper because restore handback performs a second live platform
// pump after playback ends; that pump must pass through the same meta-key
// filter before any legacy debug handler or recording capture can observe it.
static SaveStateOperation saveStateFilterHotkeys(Runner* runner, const CommandLineArgs* args,
    bool inputLive, int32_t keyboardLastKeyBeforePlatformEvents) {
    if (args->saveStateDir == nullptr) return SAVE_STATE_OPERATION_NONE;

    bool f9Pressed = inputLive && RunnerKeyboard_checkPressed(runner->keyboard, VK_F9);
    bool f10Pressed = inputLive && RunnerKeyboard_checkPressed(runner->keyboard, VK_F10);
    bool f11Pressed = inputLive && RunnerKeyboard_checkPressed(runner->keyboard, VK_F11);
    SaveStateOperation pending = SAVE_STATE_OPERATION_NONE;
    if (f9Pressed) pending = SAVE_STATE_OPERATION_QUICKSAVE;
    else if (f10Pressed) pending = SAVE_STATE_OPERATION_QUICKLOAD;
    else if (f11Pressed) pending = SAVE_STATE_OPERATION_REWIND;

    bool saveStateKeyActive = false;
    repeat(3, keyIndex) {
        int32_t key = VK_F9 + keyIndex;
        saveStateKeyActive = saveStateKeyActive || runner->keyboard->keyDown[key]
            || runner->keyboard->keyPressed[key] || runner->keyboard->keyReleased[key];
    }
    if (!saveStateKeyActive) return pending;

    repeat(3, keyIndex) {
        RunnerKeyboard_clear(runner->keyboard, VK_F9 + keyIndex);
    }
    // Do not roll back lastKey unconditionally: a gameplay key pressed in the
    // same pump as F9-F11 is still game input. Only erase the meta key itself,
    // then reconstruct the latest non-meta press in platform-event order.
    if (runner->keyboard->lastKey == VK_F9 || runner->keyboard->lastKey == VK_F10 ||
        runner->keyboard->lastKey == VK_F11) {
        int32_t reconstructedLastKey = keyboardLastKeyBeforePlatformEvents;
        bool nonMetaPressedThisFrame = false;
        repeat(GML_KEY_COUNT, key) {
            if (key == VK_F9 || key == VK_F10 || key == VK_F11) continue;
            if (runner->keyboard->keyPressed[key]) nonMetaPressedThisFrame = true;
        }
        if (nonMetaPressedThisFrame) {
            reconstructedLastKey = runner->keyboard->lastNonSaveStateKey;
        }
        runner->keyboard->lastKey = reconstructedLastKey;
    }
    return pending;
}

static double restoreProgressFraction(int32_t completedFrames) {
    if (globalInputRecording == nullptr || globalInputRecording->playbackFrameCount <= 0) return 0.0;
    double fraction = (double) completedFrames / (double) globalInputRecording->playbackFrameCount;
    if (fraction < 0.0) return 0.0;
    if (fraction > 1.0) return 1.0;
    return fraction;
}

// Honest Stage-1 restore feedback. The overlay is host-framebuffer presentation
// chrome only: it is drawn after all GML rendering, never enters a surface or
// the sim, and is skipped entirely in headless/oracle lanes.
static void restoreDrawProgressOverlay(Renderer* renderer, int32_t fbWidth, int32_t fbHeight,
    int32_t slot, double fraction) {
    if (renderer == nullptr || renderer->vtable == nullptr || fbWidth <= 0 || fbHeight <= 0) return;
    if (renderer->vtable->beginGUI == nullptr || renderer->vtable->drawRectangle == nullptr ||
        renderer->vtable->endGUI == nullptr) return;

    renderer->vtable->beginGUI(renderer, fbWidth, fbHeight, 0, 0, fbWidth, fbHeight, RENDER_TARGET_HOST_FRAMEBUFFER);
    float width = (float) fbWidth;
    float height = (float) fbHeight;
    float stripHeight = height < 80.0f ? height * 0.35f : 30.0f;
    float stripTop = height - stripHeight;
    renderer->vtable->drawRectangle(renderer, 0.0f, stripTop, width, height, 0x000000, 0.78f, false);

    float margin = width < 40.0f ? 4.0f : 12.0f;
    float barHeight = stripHeight < 18.0f ? 3.0f : 5.0f;
    float barY = height - margin - barHeight;
    float barWidth = width - margin * 2.0f;
    renderer->vtable->drawRectangle(renderer, margin, barY, margin + barWidth, barY + barHeight, 0x303030, 1.0f, false);
    renderer->vtable->drawRectangle(renderer, margin, barY, margin + barWidth * (float) fraction, barY + barHeight, 0x66CCFF, 1.0f, false);

    if (renderer->vtable->drawTextUI != nullptr) {
        int32_t savedHalign = renderer->drawHalign;
        int32_t savedValign = renderer->drawValign;
        renderer->drawHalign = 0;
        renderer->drawValign = 0;
        char progressText[96];
        int percent = (int) (fraction * 100.0 + 0.5);
        snprintf(progressText, sizeof(progressText), "RESTORING SLOT %d - %d%%", (int) slot, percent);
        renderer->vtable->drawTextUI(renderer, progressText, margin, stripTop + 5.0f,
            0.5f, 0.5f, 0.0f, 0xFFFFFF, 0xFFFFFF, 0xFFFFFF, 0xFFFFFF, 1.0f, -1.0f);
        renderer->drawHalign = savedHalign;
        renderer->drawValign = savedValign;
    }
    renderer->vtable->endGUI(renderer);
}

static bool restoreWriteHandshakeFile(const char* prefix, const char* extension, bool interactive, int32_t frame, double virtualTimeBaseMs) {
    size_t prefixLen = strlen(prefix);
    size_t extensionLen = strlen(extension);
    size_t finalLen = prefixLen + extensionLen + 1;
    size_t tempLen = finalLen + strlen(".tmp");
    char* finalPath = (char*) safeMalloc(finalLen);
    char* tempPath = (char*) safeMalloc(tempLen);
    snprintf(finalPath, finalLen, "%s%s", prefix, extension);
    snprintf(tempPath, tempLen, "%s%s.tmp", prefix, extension);

    FILE* file = fopen(tempPath, "wb");
    bool ok = file != nullptr;
    if (ok) {
        int written = fprintf(file, "{\"frame\":%d,\"virtual_time_base_ms\":%.17g,\"interactive\":%s}\n",
            (int) frame, virtualTimeBaseMs, interactive ? "true" : "false");
        int closeResult = fclose(file);
        if (written < 0 || closeResult != 0) ok = false;
    }
    if (ok && rename(tempPath, finalPath) != 0) {
        // POSIX rename is atomic. Keep a Windows-style fallback for targets
        // whose rename does not replace an existing destination.
        remove(finalPath);
        ok = rename(tempPath, finalPath) == 0;
    }
    if (!ok) remove(tempPath);
    free(finalPath);
    free(tempPath);
    return ok;
}

static bool restoreWaitForAckFile(const char* prefix, int32_t timeoutMs, Runner* runner) {
    size_t ackLen = strlen(prefix) + strlen(".ack") + 1;
    char* ackPath = (char*) safeMalloc(ackLen);
    snprintf(ackPath, ackLen, "%s.ack", prefix);

    // The orchestrator passes its own handshake budget through
    // --restore-ack-timeout-ms so neither side can outlive the other silently.
    uint64_t timeoutNs = (uint64_t) timeoutMs * 1000000ULL;
    uint64_t deadline = nowNanos() + timeoutNs;
    bool ok = false;
    while (nowNanos() < deadline) {
        if (restoreFileExists(ackPath)) {
            ok = true;
            break;
        }
        // The sim is still on the recorded side of the boundary while the
        // parent commits files. Pumping the window must not allow stray live
        // keys/text/buttons to leak into that lineage; only the close request
        // itself is honored, then the exact pre-pump input state is restored.
        InputLiveStateSnapshot ackPumpSnapshot;
        InputLiveStateSnapshot_capture(&ackPumpSnapshot, runner);
        bool closeRequested = platformHandleEvents();
        InputLiveStateSnapshot_restore(&ackPumpSnapshot, runner);
        if (closeRequested) {
            logError("Restore: window closed while waiting for handback acknowledgement\n");
            break;
        }
        platformSleepUntil(nowNanos() + 1000000ULL);
    }
    if (!ok && nowNanos() >= deadline) {
        logError("Restore: timed out waiting for handback acknowledgement '%s'\n", ackPath);
    }
    free(ackPath);
    return ok;
}

static void restoreCaptureHeldInput(Runner* runner, bool keyWasDown[GML_KEY_COUNT],
    bool mouseButtonWasDown[GML_MOUSE_BUTTON_COUNT],
    bool gamepadButtonWasDown[MAX_GAMEPADS][GP_BUTTON_COUNT]) {
    memcpy(keyWasDown, runner->keyboard->keyDown, sizeof(runner->keyboard->keyDown));
    repeat(GML_MOUSE_BUTTON_COUNT, button) {
        mouseButtonWasDown[button] = runner->mouse->buttonDown[button];
    }
    repeat(MAX_GAMEPADS, slotIndex) {
        GamepadSlot* slot = runner->gamepads->slots + slotIndex;
        repeat(GP_BUTTON_COUNT, button) {
            gamepadButtonWasDown[slotIndex][button] = slot->buttonDown[button];
        }
    }
}

static void restoreNeutralizeInput(Runner* runner) {
    // Playback ends by no longer applying recorded frames. Without this step a
    // key/button held in the final recorded frame could remain synthetically
    // stuck forever. Physical keys already held through the hidden fast-forward
    // cannot be reconstructed portably; handback therefore starts from a
    // neutral input surface and then records truthful release edges for the
    // playback-held inputs that do not come back from the first live pump.
    RunnerKeyboard_clear(runner->keyboard, VK_ANYKEY);
    RunnerMouse_clear(runner->mouse, GML_MB_ANY);
    runner->mouse->lastButton = GML_MB_NONE;
    runner->mouse->wheelUp = false;
    runner->mouse->wheelDown = false;
    repeat(MAX_GAMEPADS, slotIndex) {
        GamepadSlot* slot = runner->gamepads->slots + slotIndex;
        memset(slot->buttonDownPrev, 0, sizeof(slot->buttonDownPrev));
        memset(slot->buttonDown, 0, sizeof(slot->buttonDown));
        memset(slot->buttonPressed, 0, sizeof(slot->buttonPressed));
        memset(slot->buttonReleased, 0, sizeof(slot->buttonReleased));
        memset(slot->buttonValue, 0, sizeof(slot->buttonValue));
        memset(slot->axisValue, 0, sizeof(slot->axisValue));
    }
}

static void restoreEmitNeutralizedReleases(Runner* runner, const bool keyWasDown[GML_KEY_COUNT],
    const bool mouseButtonWasDown[GML_MOUSE_BUTTON_COUNT],
    const bool gamepadButtonWasDown[MAX_GAMEPADS][GP_BUTTON_COUNT]) {
    // Keyboard playback is transition-only. A key held by frame N-1 but absent
    // after neutralization must carry a release edge in frame N, or every
    // child-branch replay would keep it stuck down forever.
    repeat(GML_KEY_COUNT, key) {
        if (keyWasDown[key] && !runner->keyboard->keyDown[key]) {
            runner->keyboard->keyReleased[key] = true;
        }
    }
    // Mouse frames are absolute, but their pressed/released masks are explicit
    // because a physical click can begin and end inside one frame. Preserve the
    // same truth for a playback-held button neutralized at handback.
    repeat(GML_MOUSE_BUTTON_COUNT, button) {
        if (mouseButtonWasDown[button] && !runner->mouse->buttonDown[button]) {
            runner->mouse->buttonReleased[button] = true;
        }
    }
    // Gamepad recording is absolute: a second-generation replay derives the
    // handback transition from terminal-frame down=true followed by live-frame
    // down=false. SDL live polling normally cannot produce that edge here
    // because neutralization zeroes buttonDown before line-copying it into
    // buttonDownPrev. Reconcile the live surface to the same transition truth:
    // playback-held buttons keep previous-down provenance, continuous physical
    // holds do not refire pressed, and absent holds emit exactly one release.
    repeat(MAX_GAMEPADS, slotIndex) {
        GamepadSlot* slot = runner->gamepads->slots + slotIndex;
        repeat(GP_BUTTON_COUNT, button) {
            bool wasDown = gamepadButtonWasDown[slotIndex][button];
            if (!wasDown) continue;
            slot->buttonDownPrev[button] = true;
            slot->buttonPressed[button] = false;
            slot->buttonReleased[button] = !slot->buttonDown[button];
        }
    }
}

static bool neutralizeEndedPlaybackInput(Runner* runner, const CommandLineArgs* args,
    SaveStateOperation* outOperation) {
    // Ordinary playback continuation has the same truth problem as restore
    // handback: once no recorded frame applies, a transition-only key held by
    // playback would otherwise remain synthetically stuck even when the physical
    // input surface is neutral. Capture the playback-held surface, neutralize
    // it, pump live input once, then emit truthful release edges for inputs
    // that did not come back. Physical keys held through playback cannot be
    // reconstructed portably; this is the documented conservative handoff.
    if (outOperation != nullptr) *outOperation = SAVE_STATE_OPERATION_NONE;
    bool keyWasDown[GML_KEY_COUNT] = {0};
    bool mouseButtonWasDown[GML_MOUSE_BUTTON_COUNT] = {0};
    bool gamepadButtonWasDown[MAX_GAMEPADS][GP_BUTTON_COUNT] = {0};
    restoreCaptureHeldInput(runner, keyWasDown, mouseButtonWasDown, gamepadButtonWasDown);
    restoreNeutralizeInput(runner);
    int32_t keyboardLastKeyBeforePlatformEvents = runner->keyboard->lastKey;
    bool closeRequested = platformHandleEvents();
    restoreEmitNeutralizedReleases(runner, keyWasDown, mouseButtonWasDown, gamepadButtonWasDown);
    // This second live pump is input-facing just like restore handback. Run it
    // through the same meta-key filter so F9-F11 neither leak into game/debug
    // input nor resurrect as synthesized playback-release edges.
    SaveStateOperation operation = saveStateFilterHotkeys(
        runner, args, true, keyboardLastKeyBeforePlatformEvents);
    if (outOperation != nullptr) *outOperation = operation;
    return closeRequested;
}

static bool restorePlaybackExhausted(void) {
    return globalInputRecording != nullptr && globalInputRecording->isPlayback && globalInputRecording->playbackEnded
        && globalTimeRecording != nullptr && globalTimeRecording->isPlayback && globalTimeRecording->playbackEnded;
}

static bool restoreCompleteHandback(Runner* runner, const CommandLineArgs* args, uint64_t* lastFrameStartTime,
    const AudioTrackPosition* handbackAudioPositions, size_t handbackAudioPositionCount) {
    uint64_t interactiveBaseTime = 0;
    if (args->restoreHandshakePath != nullptr) {
        double virtualTimeBaseMs = Runner_virtualTimeBase(runner);
        if (!restoreWriteHandshakeFile(args->restoreHandshakePath, ".ready", false, runner->frameCount, virtualTimeBaseMs)) {
            logError("Restore: failed to write handback ready file for prefix '%s'\n", args->restoreHandshakePath);
            return false;
        }
        if (!restoreWaitForAckFile(args->restoreHandshakePath, args->restoreAckTimeoutMs, runner)) return false;
        interactiveBaseTime = nowNanos();
    }

    // The parent has atomically exchanged the save tree at this point. Drop
    // every cached/open view of the pre-restore bytes before any unrecorded
    // GML step can observe them.
    Runner_invalidateExternalFileState(runner);
    logInfo("Restore: invalidated external file state at frame %d\n", runner->frameCount);

    restoreFastForwardActive = false;
    Runner_rebaseVirtualTimeRelease(runner);
    bool keyWasDown[GML_KEY_COUNT] = {0};
    bool mouseButtonWasDown[GML_MOUSE_BUTTON_COUNT] = {0};
    bool gamepadButtonWasDown[MAX_GAMEPADS][GP_BUTTON_COUNT] = {0};
    restoreCaptureHeldInput(runner, keyWasDown, mouseButtonWasDown, gamepadButtonWasDown);
    restoreNeutralizeInput(runner);
    // Pump once after playback is inactive so polled gamepad state can already
    // reflect live hardware on the first interactive frame.
    if (platformHandleEvents()) {
        logError("Restore: window closed during input handback\n");
        return false;
    }
    restoreEmitNeutralizedReleases(runner, keyWasDown, mouseButtonWasDown, gamepadButtonWasDown);

    runner->audioOutputSuppressed = false;
    if (runner->audioSystem != nullptr && runner->audioSystem->vtable != nullptr) {
        AudioSystemVtable* audioVtable = runner->audioSystem->vtable;
        if (audioVtable->setVoiceAllocationSuppressed != nullptr) {
            audioVtable->setVoiceAllocationSuppressed(runner->audioSystem, false);
        }
        // No real voices were allocated during fast-forward, but stop-all is
        // deliberately harmless insurance for launch-time/backend edge cases:
        // an accumulated pre-restore voice must not erupt over handback.
        audioVtable->stopAll(runner->audioSystem);
        if (audioVtable->playSoundWithInstanceId != nullptr && handbackAudioPositions != nullptr) {
            repeat(handbackAudioPositionCount, positionIndex) {
                const AudioTrackPosition* position = &handbackAudioPositions[positionIndex];
                // Every voice present in the terminal virtual table was alive in
                // the uninterrupted lane, including paused voices and ordinary
                // non-looping music/rhythm handles. runner->lastMusicInstance is
                // dead legacy state in modern WADs and must not decide what is
                // allowed to exist. A still-playing non-looping voice whose
                // virtual cursor is already beyond its known duration is the
                // only table entry that no longer corresponds to a live voice.
                if (!position->looping && position->playing && audioVtable->getSoundLength != nullptr) {
                    float lengthSeconds = audioVtable->getSoundLength(runner->audioSystem, position->soundIndex);
                    if (lengthSeconds > 0.0f && position->positionSeconds >= lengthSeconds) continue;
                }
                int32_t realized = audioVtable->playSoundWithInstanceId(
                    runner->audioSystem,
                    position->soundIndex,
                    0,
                    position->looping,
                    position->instanceId
                );
                if (realized == position->instanceId) {
                    if (audioVtable->setTrackPosition != nullptr) {
                        audioVtable->setTrackPosition(runner->audioSystem, position->instanceId, position->positionSeconds);
                    }
                    AudioTrackPosition_applyHandbackGain(runner->audioSystem, position->instanceId, position);
                    if (isfinite((double) position->pitch) && audioVtable->setSoundPitch != nullptr) {
                        audioVtable->setSoundPitch(runner->audioSystem, position->instanceId, position->pitch);
                    }
                    if (!position->playing && audioVtable->pauseSound != nullptr) {
                        audioVtable->pauseSound(runner->audioSystem, position->instanceId);
                    }
                } else if (realized < 0) {
                    logWarn("Restore: could not realize active voice instance %d (sound %d) at handback\n",
                        position->instanceId, position->soundIndex);
                }
            }
        }
        audioVtable->setMasterGain(runner->audioSystem, runner->requestedMasterGain);
    }

    if (interactiveBaseTime == 0) interactiveBaseTime = nowNanos();
    uint64_t interactiveStart = nowNanos();
    // delta_time is frame-start-to-frame-start. The first interactive frame
    // starts only after acknowledgement/re-enable, so the parent handshake
    // pause is explicitly outside its domain rather than being hidden in a
    // multi-second first delta.
    if (!args->testDeterministicContinuationTime) {
        runner->deltaTime = (int64_t)(interactiveStart - interactiveBaseTime) / 1000.0;
    }
    if (lastFrameStartTime != nullptr) *lastFrameStartTime = interactiveStart;

    if (args->restoreHandshakePath != nullptr) {
        double interactiveVirtualTimeBaseMs = Runner_virtualTimeBase(runner);
        if (!restoreWriteHandshakeFile(args->restoreHandshakePath, ".interactive", true, runner->frameCount, interactiveVirtualTimeBaseMs)) {
            logError("Restore: failed to write interactive handback marker for prefix '%s'\n", args->restoreHandshakePath);
            return false;
        }
    }
    logInfo("Restore: interactive handback at frame %d (slot %d, meta-visibility %s)\n",
        runner->frameCount, args->restoreSlot,
        args->metaVisibility == META_VISIBILITY_AUTHENTIC ? "authentic" : "invisible");
    // Ownership transfer is complete only now. Interactive shutdown after this
    // point may flush the continuation normally; every earlier close/crash was
    // a cancelled restore and stayed quiet.
    saveStateSuppressShutdownWrites = false;
    return true;
}

#ifndef __wasi__

#if defined(__has_feature)
    #if __has_feature(address_sanitizer)
        #define BUTTERSCOTCH_HAS_ASAN 1
    #endif
#endif
#if defined(__SANITIZE_ADDRESS__)
    #define BUTTERSCOTCH_HAS_ASAN 1
#endif

#if BUTTERSCOTCH_HAS_ASAN
void __asan_set_death_callback(void (*callback)(void));
#endif

static volatile sig_atomic_t crashSaveInProgress = 0;

static void saveRecordingOnCrash(void) {
    if (crashSaveInProgress) return;
    crashSaveInProgress = 1;
    if (saveStateSuppressShutdownWrites) return;
    if (globalInputRecording != nullptr && globalInputRecording->isRecording) {
        InputRecording_save(globalInputRecording);
    }
    if (globalTimeRecording != nullptr && globalTimeRecording->isRecording) {
        TimeRecording_save(globalTimeRecording);
    }
}

static void crashSignalHandler(int sig) {
    saveRecordingOnCrash();
    signal(sig, SIG_DFL);
    raise(sig);
}

static void installCrashHandlers(void) {
#if BUTTERSCOTCH_HAS_ASAN
    __asan_set_death_callback(saveRecordingOnCrash);
#endif
    signal(SIGSEGV, crashSignalHandler);
    signal(SIGABRT, crashSignalHandler);
#ifdef SIGBUS
    signal(SIGBUS,  crashSignalHandler);
#endif
    signal(SIGFPE,  crashSignalHandler);
    signal(SIGILL,  crashSignalHandler);
}

#endif

void saveInputRecording() {
    // Save input/time recordings if active, then free them as a pair. A
    // superseded quickload/rewind engine owns no live files: its branch tip
    // was archived before restore and the replacement process is already
    // recording the continuation, so flushing here would be cross-generation
    // corruption rather than crash recovery.
    bool suppressWrites = saveStateSuppressShutdownWrites;
    if (suppressWrites) {
        logInfo("SaveState: superseded engine exiting without flushing stale recordings\n");
    }
    if (globalInputRecording != nullptr) {
        if (globalInputRecording->isRecording && !suppressWrites) {
            InputRecording_save(globalInputRecording);
        }
        InputRecording_free(globalInputRecording);
        globalInputRecording = nullptr;
    }
    if (globalTimeRecording != nullptr) {
        if (globalTimeRecording->isRecording && !suppressWrites) {
            TimeRecording_save(globalTimeRecording);
        }
        TimeRecording_free(globalTimeRecording);
        globalTimeRecording = nullptr;
    }
}

#if !defined(_WIN32) && !defined(PLATFORM_VITA) && !defined(__SWITCH__) && !defined(__wasi__)
#define USE_CRASH_SIGNAL_HANDLER
typedef struct { int key; struct sigaction value; } PreviousSignalActionEntry;
static PreviousSignalActionEntry* previousSignalActions = nullptr;

static void onCrashSignal(int sig) {
    saveInputRecording();
    // Restore the previous handler (ASAN) and re-raise so it can report the fault
    ssize_t idx = hmgeti(previousSignalActions, sig);
    sigaction(sig, &previousSignalActions[idx].value, nullptr);
    raise(sig);
}
#endif

char* collapseNewlines(const char *input) {
    if (input == nullptr) {
        return nullptr;
    }

    size_t len = strlen(input);
    char *result = (char *)malloc(len + 1);
    if (result == nullptr) {
        return nullptr;
    }

    size_t j = 0;
    bool isNewline = false;
    repeat(len, i) {
        if (input[i] == '\n' || input[i] == '\r') {
            if (isNewline)
                continue;

            isNewline = true;
            result[j++] = '\n';
            continue;
        } else {
            isNewline = false;
        }
        result[j++] = input[i];
    }
    result[j] = '\0';

    return result;
}

static void PreProcessedStuff_free(void) {
#ifdef PLATFORM_VITA
    VitaTextures_Free();
#endif
}

static bool saveStateParseTestControlRequest(const char* request, SaveStateOperation* outOperation, int32_t* outBoundary) {
    const char* at = request != nullptr ? strchr(request, '@') : nullptr;
    if (at == nullptr) return false;
    size_t operationLength = (size_t) (at - request);
    SaveStateOperation operation = SAVE_STATE_OPERATION_NONE;
    if (operationLength == strlen("quicksave") && strncmp(request, "quicksave", operationLength) == 0) {
        operation = SAVE_STATE_OPERATION_QUICKSAVE;
    } else if (operationLength == strlen("quickload") && strncmp(request, "quickload", operationLength) == 0) {
        operation = SAVE_STATE_OPERATION_QUICKLOAD;
    } else if (operationLength == strlen("rewind") && strncmp(request, "rewind", operationLength) == 0) {
        operation = SAVE_STATE_OPERATION_REWIND;
    } else {
        return false;
    }
    char* endPtr = nullptr;
    long boundary = strtol(at + 1, &endPtr, 10);
    if (endPtr == at + 1 || *endPtr != '\0' || boundary <= 0 || boundary > INT32_MAX) return false;
    *outOperation = operation;
    *outBoundary = (int32_t) boundary;
    return true;
}

// ===[ P1b Phase 0 spike: builtin reverse-identity + owner-token inventory ]===
//
// The inventory is deliberately produced inside a real VM so the builtin census
// observes the exact registered runtime table, including compile-time optional
// builtins. Owner tokens are read from the serialized VSPGRPH1 bytes rather
// than through spike_graph_decode: decode rightfully rejects legacy non-null
// owners, while this inventory must be able to classify that shape as a named
// Phase-1 hard-fail case instead of silently dropping it.

#define SPIKE_INVENTORY_REF_NULL 0
#define SPIKE_INVENTORY_REF_REF 1
#define SPIKE_INVENTORY_REF_DEF 2
#define SPIKE_INVENTORY_METHOD_SCRIPT 0
#define SPIKE_INVENTORY_METHOD_BUILTIN 1
#define SPIKE_INVENTORY_METHOD_UNRESOLVED 2
#define SPIKE_INVENTORY_MAX_DEPTH 256

typedef enum {
    SPIKE_INVENTORY_ID_NONE = 0,
    SPIKE_INVENTORY_ID_STRING,
    SPIKE_INVENTORY_ID_ARRAY,
    SPIKE_INVENTORY_ID_METHOD,
    SPIKE_INVENTORY_ID_STRUCT
} SpikeInventoryIdKind;

typedef enum {
    SPIKE_OWNER_CLASS_NULL = 0,
    SPIKE_OWNER_CLASS_U64_TOKEN,
    SPIKE_OWNER_CLASS_POINTER_SHAPED_LEGACY,
    SPIKE_OWNER_CLASS_OTHER_INVALID
} SpikeOwnerClassification;

typedef struct {
    uint32_t graphId;
    uint8_t arrayType;
    uint8_t ownerKind;
    uint64_t ownerToken;
    SpikeOwnerClassification classification;
} SpikeOwnerArrayEntry;

typedef struct {
    uint64_t token;
    uint32_t* arrayIds;
} SpikeOwnerTokenUse;

typedef struct {
    uint32_t valuesTotal;
    uint32_t arraysTotal;
    uint32_t modernArraysTotal;
    uint32_t legacyArraysTotal;
    uint32_t methodsTotal;
    uint32_t builtinMethodsTotal;
    uint32_t structsTotal;
    uint32_t stringsTotal;
    uint32_t nullOwnerCount;
    uint32_t u64TokenOwnerCount;
    uint32_t pointerShapedLegacyOwnerCount;
    uint32_t otherOwnerCount;
    uint32_t hardFailOwnerCount;
    uint32_t graphNextId;
    uint8_t graphVersion;
    uint8_t graphRealSize;
    uint8_t graphEndian;
    const char* parseError;
    size_t parseErrorPosition;
    SpikeOwnerArrayEntry* arrayEntries;
    SpikeOwnerTokenUse* tokenUses;
} SpikeOwnerCensus;

typedef struct {
    const uint8_t* data;
    size_t length;
    size_t position;
    bool failed;
    const char* error;
    size_t errorPosition;
    size_t realSize;
    uint32_t nextId;
    uint8_t* idKinds;
    SpikeOwnerCensus* census;
} SpikeInventoryScanContext;

static void spikeInvFail(SpikeInventoryScanContext* ctx, const char* error) {
    if (ctx->failed) return;
    ctx->failed = true;
    ctx->error = error;
    ctx->errorPosition = ctx->position;
}

static bool spikeInvReadBytes(SpikeInventoryScanContext* ctx, void* destination, size_t length) {
    if (ctx->failed) return false;
    if (ctx->position > ctx->length || length > ctx->length - ctx->position) {
        spikeInvFail(ctx, "unexpected end of graph input");
        return false;
    }
    memcpy(destination, ctx->data + ctx->position, length);
    ctx->position += length;
    return true;
}

static bool spikeInvSkipBytes(SpikeInventoryScanContext* ctx, size_t length) {
    if (ctx->failed) return false;
    if (ctx->position > ctx->length || length > ctx->length - ctx->position) {
        spikeInvFail(ctx, "unexpected end of graph input");
        return false;
    }
    ctx->position += length;
    return true;
}

static uint8_t spikeInvReadU8(SpikeInventoryScanContext* ctx) {
    uint8_t value = 0;
    spikeInvReadBytes(ctx, &value, sizeof(value));
    return value;
}

static uint32_t spikeInvReadU32(SpikeInventoryScanContext* ctx) {
    uint8_t bytes[4] = {0};
    spikeInvReadBytes(ctx, bytes, sizeof(bytes));
    return (uint32_t) bytes[0] |
        ((uint32_t) bytes[1] << 8) |
        ((uint32_t) bytes[2] << 16) |
        ((uint32_t) bytes[3] << 24);
}

static uint64_t spikeInvReadU64(SpikeInventoryScanContext* ctx) {
    uint8_t bytes[8] = {0};
    spikeInvReadBytes(ctx, bytes, sizeof(bytes));
    uint64_t value = 0;
    repeat(8, i) {
        value |= ((uint64_t) bytes[i]) << (i * 8);
    }
    return value;
}

static bool spikeInvPlausibleCount(SpikeInventoryScanContext* ctx, uint32_t count, size_t minimumBytesEach) {
    if (ctx->failed) return false;
    if (count == 0 || minimumBytesEach == 0) return true;
    size_t remaining = ctx->position <= ctx->length ? ctx->length - ctx->position : 0;
    if (count > remaining / minimumBytesEach) {
        spikeInvFail(ctx, "implausible serialized count");
        return false;
    }
    return true;
}

static bool spikeInvExpectDefinition(SpikeInventoryScanContext* ctx, uint32_t id, SpikeInventoryIdKind kind) {
    if (ctx->failed) return false;
    if (id != ctx->nextId || (ptrdiff_t) id != arrlen(ctx->idKinds)) {
        spikeInvFail(ctx, "non-sequential graph definition id");
        return false;
    }
    arrput(ctx->idKinds, (uint8_t) kind);
    ctx->nextId++;
    return true;
}

static bool spikeInvCheckRef(SpikeInventoryScanContext* ctx, uint32_t id, SpikeInventoryIdKind kind) {
    if (ctx->failed) return false;
    if (id == 0 || id >= ctx->nextId || (ptrdiff_t) id >= arrlen(ctx->idKinds) || ctx->idKinds[id] != (uint8_t) kind) {
        spikeInvFail(ctx, "invalid typed graph reference");
        return false;
    }
    return true;
}

static void spikeInvCensusNoteToken(SpikeOwnerCensus* census, uint64_t token, uint32_t graphId) {
    repeat(arrlen(census->tokenUses), index) {
        if (census->tokenUses[index].token == token) {
            arrput(census->tokenUses[index].arrayIds, graphId);
            return;
        }
    }
    SpikeOwnerTokenUse use = {0};
    use.token = token;
    arrput(use.arrayIds, graphId);
    arrput(census->tokenUses, use);
}

static void spikeInvCensusNoteArray(SpikeOwnerCensus* census, uint32_t graphId, uint8_t arrayType, uint8_t ownerKind, uint64_t ownerToken) {
    SpikeOwnerClassification classification = SPIKE_OWNER_CLASS_OTHER_INVALID;
    if (ownerKind == 0) {
        classification = SPIKE_OWNER_CLASS_NULL;
    } else if (ownerKind == 1 && arrayType == (uint8_t) GML_MODERN_ARRAY) {
        classification = SPIKE_OWNER_CLASS_U64_TOKEN;
    } else if (ownerKind == 1 && arrayType == (uint8_t) GML_LEGACY_ARRAY) {
        classification = SPIKE_OWNER_CLASS_POINTER_SHAPED_LEGACY;
    }

    SpikeOwnerArrayEntry entry = {0};
    entry.graphId = graphId;
    entry.arrayType = arrayType;
    entry.ownerKind = ownerKind;
    entry.ownerToken = ownerToken;
    entry.classification = classification;
    arrput(census->arrayEntries, entry);

    census->arraysTotal++;
    if (arrayType == (uint8_t) GML_MODERN_ARRAY) census->modernArraysTotal++;
    if (arrayType == (uint8_t) GML_LEGACY_ARRAY) census->legacyArraysTotal++;
    switch (classification) {
        case SPIKE_OWNER_CLASS_NULL:
            census->nullOwnerCount++;
            break;
        case SPIKE_OWNER_CLASS_U64_TOKEN:
            census->u64TokenOwnerCount++;
            spikeInvCensusNoteToken(census, ownerToken, graphId);
            break;
        case SPIKE_OWNER_CLASS_POINTER_SHAPED_LEGACY:
            census->pointerShapedLegacyOwnerCount++;
            census->hardFailOwnerCount++;
            break;
        case SPIKE_OWNER_CLASS_OTHER_INVALID:
            census->otherOwnerCount++;
            census->hardFailOwnerCount++;
            break;
    }
}

static void spikeInvScanValue(SpikeInventoryScanContext* ctx, uint32_t depth);
static void spikeInvScanStructRef(SpikeInventoryScanContext* ctx, uint32_t depth);

static void spikeInvScanStringPayload(SpikeInventoryScanContext* ctx) {
    uint8_t kind = spikeInvReadU8(ctx);
    if (ctx->failed || kind == SPIKE_INVENTORY_REF_NULL) return;
    if (kind != SPIKE_INVENTORY_REF_REF && kind != SPIKE_INVENTORY_REF_DEF) {
        spikeInvFail(ctx, "invalid string reference kind");
        return;
    }
    uint32_t id = spikeInvReadU32(ctx);
    if (ctx->failed) return;
    if (kind == SPIKE_INVENTORY_REF_REF) {
        spikeInvCheckRef(ctx, id, SPIKE_INVENTORY_ID_STRING);
        return;
    }
    if (!spikeInvExpectDefinition(ctx, id, SPIKE_INVENTORY_ID_STRING)) return;
    uint32_t length = spikeInvReadU32(ctx);
    if (ctx->failed) return;
    if ((size_t) length > ctx->length - ctx->position) {
        spikeInvFail(ctx, "string payload overruns graph input");
        return;
    }
    spikeInvSkipBytes(ctx, length);
    if (!ctx->failed) ctx->census->stringsTotal++;
}

static void spikeInvScanArrayDefinition(SpikeInventoryScanContext* ctx, uint32_t graphId, uint32_t depth) {
    if (depth > SPIKE_INVENTORY_MAX_DEPTH) {
        spikeInvFail(ctx, "graph recursion depth limit exceeded");
        return;
    }
    uint8_t arrayType = spikeInvReadU8(ctx);
    uint8_t ownerKind = spikeInvReadU8(ctx);
    if (ctx->failed) return;
    if (arrayType != (uint8_t) GML_LEGACY_ARRAY && arrayType != (uint8_t) GML_MODERN_ARRAY) {
        spikeInvFail(ctx, "invalid array type");
        return;
    }
    uint64_t ownerToken = 0;
    if (ownerKind == 1) ownerToken = spikeInvReadU64(ctx);
    if (ctx->failed) return;
    spikeInvCensusNoteArray(ctx->census, graphId, arrayType, ownerKind, ownerToken);

    if (arrayType == (uint8_t) GML_LEGACY_ARRAY) {
        uint32_t rowCount = spikeInvReadU32(ctx);
        if (!spikeInvPlausibleCount(ctx, rowCount, sizeof(uint32_t))) return;
        uint32_t* rowLengths = nullptr;
        for (uint32_t rowIndex = 0; rowIndex < rowCount && !ctx->failed; rowIndex++) {
            arrput(rowLengths, spikeInvReadU32(ctx));
        }
        for (uint32_t rowIndex = 0; rowIndex < rowCount && !ctx->failed; rowIndex++) {
            uint32_t rowLength = rowLengths[rowIndex];
            if (!spikeInvPlausibleCount(ctx, rowLength, sizeof(uint32_t))) break;
            for (uint32_t columnIndex = 0; columnIndex < rowLength && !ctx->failed; columnIndex++) {
                spikeInvScanValue(ctx, depth + 1);
            }
        }
        arrfree(rowLengths);
    } else {
        uint32_t length = spikeInvReadU32(ctx);
        if (!spikeInvPlausibleCount(ctx, length, sizeof(uint32_t))) return;
        for (uint32_t index = 0; index < length && !ctx->failed; index++) {
            spikeInvScanValue(ctx, depth + 1);
        }
    }
}

static void spikeInvScanArrayRef(SpikeInventoryScanContext* ctx, uint32_t depth) {
    uint8_t kind = spikeInvReadU8(ctx);
    if (ctx->failed || kind == SPIKE_INVENTORY_REF_NULL) return;
    if (kind != SPIKE_INVENTORY_REF_REF && kind != SPIKE_INVENTORY_REF_DEF) {
        spikeInvFail(ctx, "invalid array reference kind");
        return;
    }
    uint32_t id = spikeInvReadU32(ctx);
    if (ctx->failed) return;
    if (kind == SPIKE_INVENTORY_REF_REF) {
        spikeInvCheckRef(ctx, id, SPIKE_INVENTORY_ID_ARRAY);
        return;
    }
    if (!spikeInvExpectDefinition(ctx, id, SPIKE_INVENTORY_ID_ARRAY)) return;
    spikeInvScanArrayDefinition(ctx, id, depth);
}

static void spikeInvScanMethodRef(SpikeInventoryScanContext* ctx) {
    uint8_t kind = spikeInvReadU8(ctx);
    if (ctx->failed || kind == SPIKE_INVENTORY_REF_NULL) return;
    if (kind != SPIKE_INVENTORY_REF_REF && kind != SPIKE_INVENTORY_REF_DEF) {
        spikeInvFail(ctx, "invalid method reference kind");
        return;
    }
    uint32_t id = spikeInvReadU32(ctx);
    if (ctx->failed) return;
    if (kind == SPIKE_INVENTORY_REF_REF) {
        spikeInvCheckRef(ctx, id, SPIKE_INVENTORY_ID_METHOD);
        return;
    }
    if (!spikeInvExpectDefinition(ctx, id, SPIKE_INVENTORY_ID_METHOD)) return;

    uint8_t methodKind = spikeInvReadU8(ctx);
    spikeInvSkipBytes(ctx, 8); // codeIndex + boundInstanceId
    if (ctx->failed) return;
    if (methodKind != SPIKE_INVENTORY_METHOD_SCRIPT &&
        methodKind != SPIKE_INVENTORY_METHOD_BUILTIN &&
        methodKind != SPIKE_INVENTORY_METHOD_UNRESOLVED) {
        spikeInvFail(ctx, "invalid method kind");
        return;
    }
    if (methodKind == SPIKE_INVENTORY_METHOD_UNRESOLVED) {
        spikeInvScanStringPayload(ctx);
    }
    if (!ctx->failed) {
        ctx->census->methodsTotal++;
        if (methodKind == SPIKE_INVENTORY_METHOD_BUILTIN) ctx->census->builtinMethodsTotal++;
    }
}

static void spikeInvScanStructDefinition(SpikeInventoryScanContext* ctx, uint32_t depth) {
    if (depth > SPIKE_INVENTORY_MAX_DEPTH) {
        spikeInvFail(ctx, "graph recursion depth limit exceeded");
        return;
    }

    // instanceId, objectIndex, roomIndex, pinned, constructorCodeIndex.
    spikeInvSkipBytes(ctx, 4 + 4 + 4 + 1 + 4);
    spikeInvScanStructRef(ctx, depth + 1); // staticParent
    if (ctx->failed) return;

    spikeInvSkipBytes(ctx, 6 * 4); // x/y/previous/start float32 block
    spikeInvSkipBytes(ctx, 10); // ten packed bool u8 fields
    spikeInvSkipBytes(ctx, 2 + 4 + 4); // activeAlarmMask, maskIndex, lastCollisionQueryId
    spikeInvSkipBytes(ctx, 4); // spriteIndex
    spikeInvSkipBytes(ctx, 5 * 4); // image speed/index/scales/alpha float32 block
    spikeInvSkipBytes(ctx, ctx->realSize); // imageAngle uses the encoded GMLReal width
    spikeInvSkipBytes(ctx, 3 * 4); // imageBlend, depth, layer
    spikeInvSkipBytes(ctx, 7 * 4); // speed/direction/hspeed/vspeed/friction/gravity/gravityDirection
    spikeInvSkipBytes(ctx, 5 * 4); // physicsContact[5]
    spikeInvSkipBytes(ctx, 4); // pathIndex
    spikeInvSkipBytes(ctx, 5 * 4); // path position/previous/speed/scale/orientation
    spikeInvSkipBytes(ctx, 4); // pathEndAction
    spikeInvSkipBytes(ctx, 2 * 4); // pathXStart/pathYStart
    spikeInvSkipBytes(ctx, GML_ALARM_COUNT * 4); // alarm[]
    spikeInvSkipBytes(ctx, 4 + 2 * 4 + 2); // timeline index/position/speed/loop/running
    if (ctx->failed) return;

    uint32_t count = spikeInvReadU32(ctx);
    if (!spikeInvPlausibleCount(ctx, count, sizeof(uint32_t) * 2)) return;
    for (uint32_t index = 0; index < count && !ctx->failed; index++) {
        spikeInvReadU32(ctx); // sorted self-var key
        spikeInvScanValue(ctx, depth + 1);
    }
    if (!ctx->failed) ctx->census->structsTotal++;
}

static void spikeInvScanStructRef(SpikeInventoryScanContext* ctx, uint32_t depth) {
    uint8_t kind = spikeInvReadU8(ctx);
    if (ctx->failed || kind == SPIKE_INVENTORY_REF_NULL) return;
    if (kind != SPIKE_INVENTORY_REF_REF && kind != SPIKE_INVENTORY_REF_DEF) {
        spikeInvFail(ctx, "invalid struct reference kind");
        return;
    }
    uint32_t id = spikeInvReadU32(ctx);
    if (ctx->failed) return;
    if (kind == SPIKE_INVENTORY_REF_REF) {
        spikeInvCheckRef(ctx, id, SPIKE_INVENTORY_ID_STRUCT);
        return;
    }
    if (!spikeInvExpectDefinition(ctx, id, SPIKE_INVENTORY_ID_STRUCT)) return;
    spikeInvScanStructDefinition(ctx, depth);
}

static bool spikeInvValidGmlStackType(uint8_t type) {
    return type == GML_TYPE_DOUBLE || type == GML_TYPE_FLOAT || type == GML_TYPE_INT32 ||
        type == GML_TYPE_INT64 || type == GML_TYPE_BOOL || type == GML_TYPE_VARIABLE ||
        type == GML_TYPE_STRING || type == GML_TYPE_INT16;
}

static bool spikeInvTypeCanOwnReference(uint8_t type) {
    return type == RVALUE_STRING || type == RVALUE_ARRAY || type == RVALUE_METHOD || type == RVALUE_STRUCT;
}

static bool spikeInvValidValueMetadata(uint8_t type, uint8_t ownsReference, uint8_t gmlStackType, uint8_t assetRefType) {
    if (type > RVALUE_ASSETREF || ownsReference > 1 || !spikeInvValidGmlStackType(gmlStackType) ||
        assetRefType > ASSET_TYPE_PARTICLESYSTEMINSTANCE) {
        return false;
    }
    if (type == RVALUE_INT32) {
        if (assetRefType != 0 && assetRefType != ASSET_TYPE_INSTANCE) return false;
    } else if (type != RVALUE_ASSETREF && assetRefType != 0) {
        return false;
    }
    if (ownsReference != 0 && !spikeInvTypeCanOwnReference(type)) return false;
    return true;
}

static void spikeInvScanValue(SpikeInventoryScanContext* ctx, uint32_t depth) {
    if (ctx->failed) return;
    if (depth > SPIKE_INVENTORY_MAX_DEPTH) {
        spikeInvFail(ctx, "graph recursion depth limit exceeded");
        return;
    }
    uint8_t type = spikeInvReadU8(ctx);
    uint8_t ownsReference = spikeInvReadU8(ctx);
    uint8_t gmlStackType = spikeInvReadU8(ctx);
    uint8_t assetRefType = spikeInvReadU8(ctx);
    if (ctx->failed) return;
    if (!spikeInvValidValueMetadata(type, ownsReference, gmlStackType, assetRefType)) {
        spikeInvFail(ctx, "invalid serialized value metadata");
        return;
    }
    ctx->census->valuesTotal++;

    switch (type) {
        case RVALUE_UNDEFINED:
            break;
        case RVALUE_STRING:
            spikeInvScanStringPayload(ctx);
            break;
        case RVALUE_INT32:
        case RVALUE_BOOL:
        case RVALUE_ASSETREF:
            spikeInvSkipBytes(ctx, 4);
            break;
        case RVALUE_INT64:
            spikeInvSkipBytes(ctx, 8);
            break;
        case RVALUE_REAL:
            spikeInvSkipBytes(ctx, ctx->realSize);
            break;
        case RVALUE_ARRAY:
            spikeInvScanArrayRef(ctx, depth);
            break;
        case RVALUE_METHOD:
            spikeInvScanMethodRef(ctx);
            break;
        case RVALUE_STRUCT:
            spikeInvScanStructRef(ctx, depth);
            break;
        default:
            spikeInvFail(ctx, "invalid serialized value type");
            break;
    }
}

static bool spikeInvScanGraphBytes(const uint8_t* bytes, size_t length, SpikeOwnerCensus* census) {
    SpikeInventoryScanContext ctx = {0};
    ctx.data = bytes;
    ctx.length = length;
    ctx.nextId = 1;
    ctx.census = census;
    arrput(ctx.idKinds, (uint8_t) SPIKE_INVENTORY_ID_NONE);

    static const uint8_t expectedMagic[8] = { 'V', 'S', 'P', 'G', 'R', 'P', 'H', '1' };
    uint8_t magic[8] = {0};
    spikeInvReadBytes(&ctx, magic, sizeof(magic));
    if (!ctx.failed && memcmp(magic, expectedMagic, sizeof(magic)) != 0) {
        spikeInvFail(&ctx, "bad graph magic");
    }
    uint8_t version = spikeInvReadU8(&ctx);
    uint8_t realSize = spikeInvReadU8(&ctx);
    uint8_t endian = spikeInvReadU8(&ctx);
    uint8_t reserved = spikeInvReadU8(&ctx);
    uint32_t flags = spikeInvReadU32(&ctx);
    if (!ctx.failed) {
        if (version != 1) spikeInvFail(&ctx, "unsupported graph version");
        if (realSize != (uint8_t) sizeof(GMLReal)) spikeInvFail(&ctx, "graph GMLReal width mismatch");
        if (endian != 1) spikeInvFail(&ctx, "unsupported graph endianness");
        if (reserved != 0 || flags != 0) spikeInvFail(&ctx, "nonzero graph reserved header bits");
    }
    ctx.realSize = realSize;

    if (!ctx.failed) spikeInvScanValue(&ctx, 0);
    if (!ctx.failed && ctx.position != ctx.length) {
        spikeInvFail(&ctx, "trailing bytes after root graph value");
    }

    census->graphNextId = ctx.nextId;
    census->graphVersion = version;
    census->graphRealSize = realSize;
    census->graphEndian = endian;
    if (ctx.failed) {
        census->parseError = ctx.error != nullptr ? ctx.error : "unknown graph parse error";
        census->parseErrorPosition = ctx.errorPosition;
    }
    arrfree(ctx.idKinds);
    return !ctx.failed;
}

static uint8_t* spikeInvReadEntireFile(const char* path, size_t* outLength) {
    FILE* file = fopen(path, "rb");
    if (file == nullptr) return nullptr;
    if (fseek(file, 0, SEEK_END) != 0) {
        fclose(file);
        return nullptr;
    }
    long end = ftell(file);
    if (end < 0 || fseek(file, 0, SEEK_SET) != 0) {
        fclose(file);
        return nullptr;
    }
    size_t length = (size_t) end;
    uint8_t* bytes = (uint8_t*) safeMalloc(length == 0 ? 1 : length);
    size_t bytesRead = fread(bytes, 1, length, file);
    bool closeOk = fclose(file) == 0;
    bool ok = bytesRead == length && closeOk;
    if (!ok) {
        free(bytes);
        return nullptr;
    }
    *outLength = length;
    return bytes;
}

typedef struct {
    const char* name;
    BuiltinFunc func;
    int32_t aliasGroupIndex;
} SpikeBuiltinInventoryEntry;

typedef struct {
    BuiltinFunc func;
    const char** names;
} SpikeBuiltinAliasGroup;

static int spikeInvCompareBuiltinEntries(const void* lhs, const void* rhs) {
    const SpikeBuiltinInventoryEntry* a = (const SpikeBuiltinInventoryEntry*) lhs;
    const SpikeBuiltinInventoryEntry* b = (const SpikeBuiltinInventoryEntry*) rhs;
    return strcmp(a->name, b->name);
}

static int spikeInvCompareTokenUses(const void* lhs, const void* rhs) {
    const SpikeOwnerTokenUse* a = (const SpikeOwnerTokenUse*) lhs;
    const SpikeOwnerTokenUse* b = (const SpikeOwnerTokenUse*) rhs;
    if (a->token < b->token) return -1;
    if (a->token > b->token) return 1;
    return 0;
}

static void spikeInvWriteJsonString(FILE* file, const char* string) {
    fputc('"', file);
    for (const unsigned char* p = (const unsigned char*) string; *p != '\0'; p++) {
        switch (*p) {
            case '"': fputs("\\\"", file); break;
            case '\\': fputs("\\\\", file); break;
            case '\b': fputs("\\b", file); break;
            case '\f': fputs("\\f", file); break;
            case '\n': fputs("\\n", file); break;
            case '\r': fputs("\\r", file); break;
            case '\t': fputs("\\t", file); break;
            default:
                if (*p < 0x20) fprintf(file, "\\u%04x", *p);
                else fputc(*p, file);
                break;
        }
    }
    fputc('"', file);
}

static void spikeInvWriteJsonNullableString(FILE* file, const char* string) {
    if (string == nullptr) fputs("null", file);
    else spikeInvWriteJsonString(file, string);
}

static const char* spikeInvOwnerClassificationName(SpikeOwnerClassification classification) {
    switch (classification) {
        case SPIKE_OWNER_CLASS_NULL: return "null";
        case SPIKE_OWNER_CLASS_U64_TOKEN: return "u64-token";
        case SPIKE_OWNER_CLASS_POINTER_SHAPED_LEGACY: return "pointer-shaped-legacy";
        case SPIKE_OWNER_CLASS_OTHER_INVALID: return "other-invalid-owner-kind";
    }
    return "other-invalid-owner-kind";
}

static const char* spikeInvArrayTypeName(uint8_t arrayType) {
    if (arrayType == (uint8_t) GML_LEGACY_ARRAY) return "legacy";
    if (arrayType == (uint8_t) GML_MODERN_ARRAY) return "modern";
    return "unknown";
}

static const char* spikeInvOwnerHardFailReason(const SpikeOwnerArrayEntry* entry) {
    if (entry->classification == SPIKE_OWNER_CLASS_POINTER_SHAPED_LEGACY) {
        return "BC16 legacy array carries a non-null owner slot pointer; that pointer is runtime topology, not portable owner identity";
    }
    if (entry->classification == SPIKE_OWNER_CLASS_OTHER_INVALID) {
        return "owner kind is outside the VSPGRPH1 null/u64 encoding and has no portable Phase-1 interpretation";
    }
    return nullptr;
}

static void spikeInvWriteU64TokenJson(FILE* file, uint64_t token) {
    fprintf(file, "\"0x%016llx\"", (unsigned long long) token);
}

static bool spikeInvWriteInventoryJson(
    const char* outputPath,
    const char* inputPath,
    size_t inputBytes,
    VMContext* vm,
    SpikeOwnerCensus* census
) {
    SpikeBuiltinInventoryEntry* entries = nullptr;
    SpikeBuiltinAliasGroup* groups = nullptr;

    repeat(shlen(vm->builtinMap), index) {
        SpikeBuiltinInventoryEntry entry = {0};
        entry.name = vm->builtinMap[index].key;
        entry.func = vm->builtinMap[index].value;
        entry.aliasGroupIndex = -1;
        arrput(entries, entry);
    }
    qsort(entries, (size_t) arrlen(entries), sizeof(SpikeBuiltinInventoryEntry), spikeInvCompareBuiltinEntries);

    repeat(arrlen(entries), index) {
        ptrdiff_t groupIndex = -1;
        repeat(arrlen(groups), candidate) {
            if (groups[candidate].func == entries[index].func) {
                groupIndex = candidate;
                break;
            }
        }
        if (groupIndex < 0) {
            SpikeBuiltinAliasGroup group = {0};
            group.func = entries[index].func;
            arrput(groups, group);
            groupIndex = arrlen(groups) - 1;
        }
        entries[index].aliasGroupIndex = (int32_t) groupIndex;
        arrput(groups[groupIndex].names, entries[index].name);
    }

    uint32_t aliasGroupCount = 0;
    uint32_t aliasedNameCount = 0;
    repeat(arrlen(groups), index) {
        ptrdiff_t nameCount = arrlen(groups[index].names);
        if (nameCount > 1) {
            aliasGroupCount++;
            aliasedNameCount += (uint32_t) nameCount;
        }
    }

    qsort(census->tokenUses, (size_t) arrlen(census->tokenUses), sizeof(SpikeOwnerTokenUse), spikeInvCompareTokenUses);

    FILE* file = fopen(outputPath, "w");
    if (file == nullptr) {
        repeat(arrlen(groups), index) arrfree(groups[index].names);
        arrfree(groups);
        arrfree(entries);
        return false;
    }

    fputs("{\n", file);
    fputs("  \"schema\": \"p1b-builtin-owner-inventory-v1\",\n", file);
    fputs("  \"generated_by\": \"butterscotch --spike-builtin-inventory\",\n", file);

    fputs("  \"builtins\": {\n", file);
    fputs("    \"identity_policy\": \"name\",\n", file);
    fputs("    \"registry_scope\": \"live VMContext builtinMap for this data.win after VMBuiltins_registerAll; GMS1-only compatibility registrations inside !isGMS2 branches are absent on WAD17/GMS2\",\n", file);
    fputs("    \"stable_id_semantics\": \"zero-based ordinal over lexicographically sorted registered builtin names in this exact build; identity_key/name is the durable Phase-1 identity\",\n", file);
    fputs("    \"pointer_identity_policy\": \"hard-fail: raw BuiltinFunc addresses are process-local and are non-unique inside alias groups\",\n", file);
    fprintf(file, "    \"registration_count\": %d,\n", (int) arrlen(entries));
    fprintf(file, "    \"unique_function_count\": %d,\n", (int) arrlen(groups));
    fprintf(file, "    \"alias_group_count\": %u,\n", aliasGroupCount);
    fprintf(file, "    \"aliased_name_count\": %u,\n", aliasedNameCount);
    fputs("    \"unclassified_count\": 0,\n", file);
    fputs("    \"entries\": {\n", file);
    repeat(arrlen(entries), index) {
        const SpikeBuiltinInventoryEntry* entry = &entries[index];
        const SpikeBuiltinAliasGroup* group = &groups[entry->aliasGroupIndex];
        ptrdiff_t aliasCount = arrlen(group->names);
        bool aliased = aliasCount > 1;
        if (index > 0) fputs(",\n", file);
        fputs("      ", file);
        spikeInvWriteJsonString(file, entry->name);
        fprintf(file, ": {\"stable_id\": %d, \"identity_key\": ", (int) index);
        spikeInvWriteJsonString(file, entry->name);
        fprintf(file, ", \"alias_group_id\": %d, \"canonical_name\": ", entry->aliasGroupIndex);
        spikeInvWriteJsonString(file, group->names[0]);
        fprintf(file, ", \"alias_count\": %d, \"reverse_identity\": \"name\", \"classification\": ", (int) aliasCount);
        spikeInvWriteJsonString(file, aliased ? "aliased-name" : "unique-name");
        fputs(", \"pointer_reverse_identity\": ", file);
        spikeInvWriteJsonString(file, aliased ? "ambiguous-hard-fail" : "process-local-not-portable");
        fputs(", \"hard_fail_reason\": ", file);
        if (aliased) {
            spikeInvWriteJsonString(file, "one BuiltinFunc is shared by multiple registered names; raw function-pointer reverse lookup is ambiguous, so Phase 1 must encode builtin identity by name or canonical alias-group id");
        } else {
            fputs("null", file);
        }
        fputs("}", file);
    }
    fputs("\n    },\n", file);

    fputs("    \"alias_groups\": [", file);
    bool firstAliasGroup = true;
    repeat(arrlen(groups), groupIndex) {
        const SpikeBuiltinAliasGroup* group = &groups[groupIndex];
        ptrdiff_t nameCount = arrlen(group->names);
        if (nameCount <= 1) continue;
        fputs(firstAliasGroup ? "\n" : ",\n", file);
        firstAliasGroup = false;
        fprintf(file, "      {\"alias_group_id\": %d, \"canonical_name\": ", (int) groupIndex);
        spikeInvWriteJsonString(file, group->names[0]);
        fprintf(file, ", \"name_count\": %d, \"names\": [", (int) nameCount);
        repeat(nameCount, nameIndex) {
            if (nameIndex > 0) fputs(", ", file);
            spikeInvWriteJsonString(file, group->names[nameIndex]);
        }
        fputs("], \"pointer_reverse_identity\": \"ambiguous-hard-fail\", \"hard_fail_case\": ", file);
        spikeInvWriteJsonString(file, "registered aliases share one BuiltinFunc; a raw pointer cannot reverse to one unique name");
        fputs("}", file);
    }
    fputs(firstAliasGroup ? "]\n" : "\n    ]\n", file);
    fputs("  },\n", file);

    fputs("  \"owner_tokens\": {\n", file);
    fputs("    \"input_path\": ", file);
    spikeInvWriteJsonString(file, inputPath);
    fprintf(file, ",\n    \"input_bytes\": %zu,\n", inputBytes);
    fputs("    \"parse_status\": \"ok\",\n", file);
    fputs("    \"format\": {\"magic\": \"VSPGRPH1\", \"version\": ", file);
    fprintf(file, "%u, \"real_size\": %u, \"endian\": \"%s\"},\n",
        (uint32_t) census->graphVersion, (uint32_t) census->graphRealSize,
        census->graphEndian == 1 ? "little" : "unknown");
    fprintf(file, "    \"graph_stats\": {\"next_graph_id\": %u, \"values\": %u, \"arrays\": %u, \"methods\": %u, \"builtin_methods\": %u, \"structs\": %u, \"strings\": %u},\n",
        census->graphNextId, census->valuesTotal, census->arraysTotal, census->methodsTotal,
        census->builtinMethodsTotal, census->structsTotal, census->stringsTotal);
    fprintf(file, "    \"arrays_total\": %u,\n", census->arraysTotal);
    fprintf(file, "    \"modern_arrays\": %u,\n", census->modernArraysTotal);
    fprintf(file, "    \"legacy_arrays\": %u,\n", census->legacyArraysTotal);
    fprintf(file, "    \"classification_counts\": {\"null\": %u, \"u64_token\": %u, \"pointer_shaped_legacy\": %u, \"other\": %u},\n",
        census->nullOwnerCount, census->u64TokenOwnerCount, census->pointerShapedLegacyOwnerCount, census->otherOwnerCount);
    fputs("    \"unclassified_count\": 0,\n", file);
    fprintf(file, "    \"hard_fail_owner_count\": %u,\n", census->hardFailOwnerCount);
    fprintf(file, "    \"distinct_u64_token_count\": %d,\n", (int) arrlen(census->tokenUses));

    fputs("    \"array_entries\": [\n", file);
    repeat(arrlen(census->arrayEntries), index) {
        const SpikeOwnerArrayEntry* entry = &census->arrayEntries[index];
        if (index > 0) fputs(",\n", file);
        fputs("      ", file);
        fprintf(file, "{\"graph_id\": %u, \"array_type\": ", entry->graphId);
        spikeInvWriteJsonString(file, spikeInvArrayTypeName(entry->arrayType));
        fprintf(file, ", \"owner_kind\": %u, \"classification\": ", (uint32_t) entry->ownerKind);
        spikeInvWriteJsonString(file, spikeInvOwnerClassificationName(entry->classification));
        fputs(", \"owner_token\": ", file);
        if (entry->ownerKind == 1) spikeInvWriteU64TokenJson(file, entry->ownerToken);
        else fputs("null", file);
        fputs(", \"hard_fail_reason\": ", file);
        spikeInvWriteJsonNullableString(file, spikeInvOwnerHardFailReason(entry));
        fputs("}", file);
    }
    fputs(arrlen(census->arrayEntries) == 0 ? "],\n" : "\n    ],\n", file);

    fputs("    \"distinct_u64_tokens\": [", file);
    repeat(arrlen(census->tokenUses), tokenIndex) {
        const SpikeOwnerTokenUse* use = &census->tokenUses[tokenIndex];
        fputs(tokenIndex == 0 ? "\n      " : ",\n      ", file);
        fputs("{\"token\": ", file);
        spikeInvWriteU64TokenJson(file, use->token);
        fprintf(file, ", \"array_count\": %d, \"array_graph_ids\": [", (int) arrlen(use->arrayIds));
        repeat(arrlen(use->arrayIds), idIndex) {
            fprintf(file, "%s%u", idIndex == 0 ? "" : ", ", use->arrayIds[idIndex]);
        }
        fputs("]}", file);
    }
    fputs(arrlen(census->tokenUses) == 0 ? "],\n" : "\n    ],\n", file);

    fputs("    \"schema_hard_fail_rules\": [\n", file);
    fputs("      \"legacy array + non-null encoded owner is a pointer-shaped BC16 owner slot address and is a Phase-1 hard-fail case\",\n", file);
    fputs("      \"owner_kind values outside the VSPGRPH1 null/u64 encoding are other/invalid and are Phase-1 hard-fail cases\"\n", file);
    fputs("    ],\n", file);

    fputs("    \"hard_fail_cases\": [", file);
    bool firstHardFail = true;
    repeat(arrlen(census->arrayEntries), index) {
        const SpikeOwnerArrayEntry* entry = &census->arrayEntries[index];
        const char* reason = spikeInvOwnerHardFailReason(entry);
        if (reason == nullptr) continue;
        fputs(firstHardFail ? "\n      " : ",\n      ", file);
        firstHardFail = false;
        fprintf(file, "{\"graph_id\": %u, \"array_type\": ", entry->graphId);
        spikeInvWriteJsonString(file, spikeInvArrayTypeName(entry->arrayType));
        fprintf(file, ", \"owner_kind\": %u, \"classification\": ", (uint32_t) entry->ownerKind);
        spikeInvWriteJsonString(file, spikeInvOwnerClassificationName(entry->classification));
        fputs(", \"owner_token\": ", file);
        if (entry->ownerKind == 1) spikeInvWriteU64TokenJson(file, entry->ownerToken);
        else fputs("null", file);
        fputs(", \"reason\": ", file);
        spikeInvWriteJsonString(file, reason);
        fputs("}", file);
    }
    fputs(firstHardFail ? "]\n" : "\n    ]\n", file);
    fputs("  }\n", file);
    fputs("}\n", file);

    bool writeOk = ferror(file) == 0;
    if (fclose(file) != 0) writeOk = false;

    repeat(arrlen(groups), index) arrfree(groups[index].names);
    arrfree(groups);
    arrfree(entries);
    return writeOk;
}

static void spikeInvFreeOwnerCensus(SpikeOwnerCensus* census) {
    arrfree(census->arrayEntries);
    repeat(arrlen(census->tokenUses), index) {
        arrfree(census->tokenUses[index].arrayIds);
    }
    arrfree(census->tokenUses);
}

static bool spikeWriteBuiltinOwnerInventory(VMContext* vm, const char* outputPath, const char* graphInputPath) {
    if (vm == nullptr || outputPath == nullptr || graphInputPath == nullptr) return false;

    size_t inputLength = 0;
    uint8_t* inputBytes = spikeInvReadEntireFile(graphInputPath, &inputLength);
    if (inputBytes == nullptr) {
        logError("SpikeInventory: cannot read graph input '%s'\n", graphInputPath);
        return false;
    }

    SpikeOwnerCensus census = {0};
    bool scanOk = spikeInvScanGraphBytes(inputBytes, inputLength, &census);
    if (!scanOk) {
        logError("SpikeInventory: graph input parse failed at byte %zu: %s\n",
            census.parseErrorPosition, census.parseError != nullptr ? census.parseError : "unknown error");
    }

    bool writeOk = false;
    if (scanOk) {
        writeOk = spikeInvWriteInventoryJson(outputPath, graphInputPath, inputLength, vm, &census);
        if (!writeOk) {
            logError("SpikeInventory: cannot write inventory JSON '%s'\n", outputPath);
        }
    }

    if (writeOk) {
        logInfo("SpikeInventory: builtin-owner inventory builtins=%d arrays=%u nullOwners=%u u64Owners=%u path=%s\n",
            (int) shlen(vm->builtinMap), census.arraysTotal, census.nullOwnerCount, census.u64TokenOwnerCount, outputPath);
    }
    spikeInvFreeOwnerCensus(&census);
    free(inputBytes);
    return writeOk;
}

// ===[ MAIN ]===
// ===[ P1b Phase 0 spike: donor-slice graph dump ]===
//
// Vertical-slice evidence for the semantic-snapshot object graph. At the
// post-full-frame boundary the walk reaches the live global scope, every room
// instance's self variables, the struct registry, the static-struct table, and
// the ds_grid pool, then encodes that slice through the spike graph codec.
// Room instances are deliberately represented by identity + self-vars only:
// live instances carry non-null collisionCells broadphase membership, which
// the codec rightfully rejects as process runtime state. Struct instances
// (objectIndex == STRUCT_OBJECT_INDEX) never join the spatial grid, so they
// encode as whole detached objects.
//
// The synthetic container arrays copy live RValues VERBATIM (ownsReference and
// metadata included) and never incRef them: the copies are read-only views for
// the encoder, torn down afterwards without decRef. Strengthening weak edges
// would misrepresent the live ownership topology and hide weak-only closure
// failures that are exactly what this spike must surface.

typedef struct {
    int32_t key;
    RValue value;
} SpikeDonorSelfVarEntry;

static int spikeDonorCompareSelfVars(const void* lhs, const void* rhs) {
    const SpikeDonorSelfVarEntry* a = (const SpikeDonorSelfVarEntry*) lhs;
    const SpikeDonorSelfVarEntry* b = (const SpikeDonorSelfVarEntry*) rhs;
    if (a->key < b->key) return -1;
    if (a->key > b->key) return 1;
    return 0;
}

// Creates a real modern GML array owned by the walk (never the sim) and tracks
// it for memory-only teardown.
static GMLArray* spikeDonorCreateArray(Runner* runner, GMLArray*** tracking, int32_t length) {
    GMLArray* arr = GMLArray_create(runner->dataWin, length);
    arrput(*tracking, arr);
    return arr;
}

// Strong reference RValue to a synthetic container array. The synthetic parent
// owns its child containers exactly as encoded.
static RValue spikeDonorArrayRef(GMLArray* arr) {
    RValue rv = {0};
    rv.type = RVALUE_ARRAY;
    rv.ownsReference = true;
    rv.gmlStackType = GML_TYPE_VARIABLE;
    rv.array = arr;
    return rv;
}

// Strong struct reference modeling the owning edge of the VM global scope or
// the struct registry's implicit +1 ref.
static RValue spikeDonorStructRef(Instance* inst) {
    RValue rv = {0};
    rv.type = RVALUE_STRUCT;
    rv.ownsReference = true;
    rv.gmlStackType = GML_TYPE_VARIABLE;
    rv.structInst = inst;
    return rv;
}

// Diagnostic scan run only when the codec rejects the slice: identifies the
// exact objects behind the two hard-fail classes the codec names (builtin-bound
// methods, structs still carrying process runtime state). Ownership-closure
// and metadata failures are codec-internal validation and surface here as
// their absence: the log then says the failure is not one of the scan-able classes.
typedef struct {
    const void** seen;
    int32_t builtinMethodCount;
    int32_t runtimeStateStructCount;
    bool reported;
} SpikeDonorDiagnosis;

static void spikeDonorDiagnoseValue(RValue value, SpikeDonorDiagnosis* diagnosis);

static bool spikeDonorDiagnoseSeen(SpikeDonorDiagnosis* diagnosis, const void* ptr) {
    repeat(arrlen(diagnosis->seen), i) {
        if (diagnosis->seen[i] == ptr) return true;
    }
    arrput(diagnosis->seen, ptr);
    return false;
}

static void spikeDonorDiagnoseArray(GMLArray* arr, SpikeDonorDiagnosis* diagnosis) {
    if (arr == nullptr || spikeDonorDiagnoseSeen(diagnosis, arr)) return;
    if (arr->type == GML_LEGACY_ARRAY) {
        repeat(arr->legacy.rowCount, rowIndex) {
            GMLArrayRow* row = &arr->legacy.rows[rowIndex];
            repeat(row->length, columnIndex) {
                spikeDonorDiagnoseValue(row->data[columnIndex], diagnosis);
            }
        }
    } else {
        repeat(arr->modern.length, index) {
            spikeDonorDiagnoseValue(arr->modern.data[index], diagnosis);
        }
    }
}

static void spikeDonorDiagnoseStruct(Instance* inst, SpikeDonorDiagnosis* diagnosis) {
    if (inst == nullptr || spikeDonorDiagnoseSeen(diagnosis, inst)) return;
    // The codec ownership scan treats staticParent as a structural weak edge.
    // Follow it here as well, otherwise a failure caused only by inherited
    // static state is invisible to the named diagnostic scan.
    spikeDonorDiagnoseStruct(inst->staticParent, diagnosis);
    if (inst->physicsBody != nullptr || inst->collisionCells != nullptr) {
        diagnosis->runtimeStateStructCount++;
        if (!diagnosis->reported) {
            logError("SpikeGraph: encode hard-fail suspect: struct instanceId=%u objectIndex=%d carries %s%s\n",
                inst->instanceId, inst->objectIndex,
                inst->physicsBody != nullptr ? "live physicsBody" : "",
                inst->collisionCells != nullptr ? " collisionCells membership" : "");
        }
    }
    if (inst->selfVars.entries != nullptr) {
        for (uint32_t entryIndex = 0; entryIndex < inst->selfVars.capacity; entryIndex++) {
            const IntRValueEntry* entry = &inst->selfVars.entries[entryIndex];
            if (entry->key != INT_RVALUE_HASHMAP_EMPTY_KEY) {
                spikeDonorDiagnoseValue(entry->value, diagnosis);
            }
        }
    }
}

static void spikeDonorDiagnoseValue(RValue value, SpikeDonorDiagnosis* diagnosis) {
    if (value.type == RVALUE_ARRAY) {
        spikeDonorDiagnoseArray(value.array, diagnosis);
#if IS_WAD17_OR_HIGHER_ENABLED
    } else if (value.type == RVALUE_METHOD) {
        GMLMethod* method = value.method;
        if (method == nullptr || spikeDonorDiagnoseSeen(diagnosis, method)) return;
        if (method->builtin != nullptr) {
            diagnosis->builtinMethodCount++;
            if (!diagnosis->reported) {
                logError("SpikeGraph: encode hard-fail suspect: builtin-bound method codeIndex=%d boundInstanceId=%d\n",
                    method->codeIndex, method->boundInstanceId);
            }
        }
#endif
    } else if (value.type == RVALUE_STRUCT) {
        spikeDonorDiagnoseStruct(value.structInst, diagnosis);
    }
}

static void spikeGraphQuiescenceHardFail(const char* diagnostic, long actual) {
    logError("SpikeGraph: QUIESCENCE-%s hard-fail at capture boundary (actual=%ld); dump aborted before serialization\n",
        diagnostic, actual);
    abort();
}

// The donor walk is only meaningful at the inter-frame boundary described by
// the P1b spec: no bytecode frame, VM operand stack, with-environment, active
// exception handler, or event-iteration snapshot may still be in flight. These
// are hard assertions, not validation warnings: violating them means the engine
// is capturing half a frame and must stop before any bytes are serialized.
static void spikeGraphAssertCaptureQuiescent(Runner* runner, VMContext* vm) {
    if (vm->currentCallFrame != nullptr) {
        spikeGraphQuiescenceHardFail("CURRENT-CALL-FRAME", 1);
    }
    if (vm->stack.top != 0) {
        spikeGraphQuiescenceHardFail("VM-STACK-NONEMPTY", (long) vm->stack.top);
    }
    if (vm->envStack != nullptr) {
        spikeGraphQuiescenceHardFail("ENV-STACK", 1);
    }
#ifdef ENABLE_WAD17
    if (vm->exceptionHandlerStackTop != 0) {
        spikeGraphQuiescenceHardFail("EXCEPTION-FRAME", (long) vm->exceptionHandlerStackTop);
    }
#endif
    if (arrlen(runner->instanceSnapshots) != 0) {
        spikeGraphQuiescenceHardFail("EVENT-ITERATION-SNAPSHOT", (long) arrlen(runner->instanceSnapshots));
    }
}

static void spikeGraphWriteDonorSlice(Runner* runner, VMContext* vm, const char* dumpPath) {
    GMLArray** tracking = nullptr;
    uint8_t* bytes = nullptr;

    DataWin* dataWin = runner->dataWin;

    GMLArray* root = spikeDonorCreateArray(runner, &tracking, 5);
    if (root->type != GML_MODERN_ARRAY) {
        logError("SpikeGraph: donor slice requires BC17 modern arrays; legacy array lane is outside the spike scope\n");
        goto teardown;
    }

    // [0] the global scope instance: every global variable lives in its selfVars.
    root->modern.data[0] = spikeDonorStructRef(vm->globalScopeInstance);

    // [1] one entry per live room instance: identity scalars plus sorted
    // (varID, value) pairs copied verbatim from the self-vars hashmap.
    {
        int32_t instanceCount = (int32_t) arrlen(runner->instances);
        GMLArray* instancesArray = spikeDonorCreateArray(runner, &tracking, instanceCount);
        root->modern.data[1] = spikeDonorArrayRef(instancesArray);
        repeat(instanceCount, instanceIndex) {
            Instance* inst = runner->instances[instanceIndex];
            uint32_t varCount = inst->selfVars.count;
            GMLArray* entry = spikeDonorCreateArray(runner, &tracking, 3 + (int32_t) (2 * varCount));
            entry->modern.data[0] = RValue_makeInt32((int32_t) inst->instanceId);
            entry->modern.data[1] = RValue_makeInt32(inst->objectIndex);
            entry->modern.data[2] = RValue_makeInt32((int32_t) varCount);
            if (varCount > 0) {
                SpikeDonorSelfVarEntry* entries = (SpikeDonorSelfVarEntry*) safeMalloc(varCount * sizeof(SpikeDonorSelfVarEntry));
                uint32_t outIndex = 0;
                if (inst->selfVars.entries != nullptr) {
                    for (uint32_t slotIndex = 0; slotIndex < inst->selfVars.capacity; slotIndex++) {
                        const IntRValueEntry* slot = &inst->selfVars.entries[slotIndex];
                        if (slot->key != INT_RVALUE_HASHMAP_EMPTY_KEY) {
                            entries[outIndex].key = slot->key;
                            entries[outIndex].value = slot->value;
                            outIndex++;
                        }
                    }
                }
                if (outIndex != varCount) {
                    logError("SpikeGraph: self-vars count mismatch on instanceId=%u (%u counted, %u scanned); dump aborted\n",
                        inst->instanceId, varCount, outIndex);
                    free(entries);
                    goto teardown;
                }
                qsort(entries, varCount, sizeof(SpikeDonorSelfVarEntry), spikeDonorCompareSelfVars);
                repeat(varCount, pairIndex) {
                    entry->modern.data[3 + 2 * pairIndex] = RValue_makeInt32(entries[pairIndex].key);
                    entry->modern.data[3 + 2 * pairIndex + 1] = entries[pairIndex].value;
                }
                free(entries);
            }
            instancesArray->modern.data[instanceIndex] = spikeDonorArrayRef(entry);
        }
    }

    // [2] the struct registry: every struct instance, strongly referenced
    // exactly like the registry's implicit +1 ref.
    {
        int32_t structCount = (int32_t) arrlen(runner->structInstances);
        GMLArray* structsArray = spikeDonorCreateArray(runner, &tracking, structCount);
        root->modern.data[2] = spikeDonorArrayRef(structsArray);
        repeat(structCount, structIndex) {
            structsArray->modern.data[structIndex] = spikeDonorStructRef(runner->structInstances[structIndex]);
        }
    }

    // [3] static structs: (codeIndex, struct) pairs in code-index order. Most
    // are shared with the struct registry; the interning codec keeps them one
    // object, which is precisely the identity evidence this spike exists for.
    {
        int32_t staticCount = 0;
        if (vm->staticStructs != nullptr) {
            repeat((int32_t) dataWin->code.count, codeIndex) {
                if (vm->staticStructs[codeIndex] != nullptr) staticCount++;
            }
        }
        GMLArray* staticsArray = spikeDonorCreateArray(runner, &tracking, staticCount);
        root->modern.data[3] = spikeDonorArrayRef(staticsArray);
        int32_t outIndex = 0;
        if (vm->staticStructs != nullptr) {
            repeat((int32_t) dataWin->code.count, codeIndex) {
                Instance* staticStruct = vm->staticStructs[codeIndex];
                if (staticStruct == nullptr) continue;
                GMLArray* pair = spikeDonorCreateArray(runner, &tracking, 2);
                pair->modern.data[0] = RValue_makeInt32(codeIndex);
                pair->modern.data[1] = spikeDonorStructRef(staticStruct);
                staticsArray->modern.data[outIndex] = spikeDonorArrayRef(pair);
                outIndex++;
            }
        }
    }

    // [4] the ds_grid pool including tombstone slots: ds_player_info is the
    // load-bearing lineage grid, and pool shape decides id reuse. Cell values
    // are copied verbatim in row-major storage order.
    {
        int32_t gridSlots = (int32_t) arrlen(runner->dsGridPool);
        GMLArray* gridsArray = spikeDonorCreateArray(runner, &tracking, gridSlots);
        root->modern.data[4] = spikeDonorArrayRef(gridsArray);
        repeat(gridSlots, slotIndex) {
            DsGrid* grid = &runner->dsGridPool[slotIndex];
            size_t cellCount = 0;
            if (!grid->freed) {
                if (grid->width < 0 || grid->height < 0) {
                    logError("SpikeGraph: GRID-INCONSISTENT-NEGATIVE-DIMENSIONS slot=%d width=%d height=%d; dump aborted\n",
                        slotIndex, grid->width, grid->height);
                    goto teardown;
                }
                bool positiveDimensions = grid->width > 0 && grid->height > 0;
                if (positiveDimensions && grid->items == nullptr) {
                    logError("SpikeGraph: GRID-INCONSISTENT-NULL-ITEMS slot=%d width=%d height=%d; dump aborted\n",
                        slotIndex, grid->width, grid->height);
                    goto teardown;
                }
                if (!positiveDimensions && grid->items != nullptr) {
                    logError("SpikeGraph: GRID-INCONSISTENT-ZERO-DIMENSION-ITEMS slot=%d width=%d height=%d; dump aborted\n",
                        slotIndex, grid->width, grid->height);
                    goto teardown;
                }
                if (positiveDimensions) {
                    size_t width = (size_t) grid->width;
                    size_t height = (size_t) grid->height;
                    if (width > SIZE_MAX / height) {
                        logError("SpikeGraph: GRID-INCONSISTENT-CELLCOUNT-OVERFLOW slot=%d width=%d height=%d; dump aborted\n",
                            slotIndex, grid->width, grid->height);
                        goto teardown;
                    }
                    cellCount = width * height;
                    if (cellCount > (size_t) INT32_MAX - 4) {
                        logError("SpikeGraph: GRID-INCONSISTENT-CELLCOUNT-TOO-LARGE slot=%d width=%d height=%d cells=%zu; dump aborted\n",
                            slotIndex, grid->width, grid->height, cellCount);
                        goto teardown;
                    }
                }
            }
            int32_t entryLength = 4 + (int32_t) cellCount;
            GMLArray* entry = spikeDonorCreateArray(runner, &tracking, entryLength);
            entry->modern.data[0] = RValue_makeInt32(slotIndex);
            entry->modern.data[1] = RValue_makeInt32(grid->width);
            entry->modern.data[2] = RValue_makeInt32(grid->height);
            entry->modern.data[3] = RValue_makeInt32(grid->freed ? 1 : 0);
            repeat((int32_t) cellCount, cellIndex) {
                entry->modern.data[4 + cellIndex] = grid->items[cellIndex];
            }
            gridsArray->modern.data[slotIndex] = spikeDonorArrayRef(entry);
        }
    }

    {
        RValue rootValue = {0};
        rootValue.type = RVALUE_ARRAY;
        rootValue.ownsReference = true;
        rootValue.gmlStackType = GML_TYPE_VARIABLE;
        rootValue.array = root;

        size_t length = 0;
        bytes = spike_graph_encode(&rootValue, nullptr, &length);
        if (bytes == nullptr) {
            logError("SpikeGraph: donor slice encode FAILED at frame %d; no dump written\n", runner->frameCount);
            SpikeDonorDiagnosis diagnosis = {0};
            spikeDonorDiagnoseValue(rootValue, &diagnosis);
            logError("SpikeGraph: diagnostic scan found %d builtin-bound method(s), %d struct(s) with live runtime state; if both are zero the failure is ownership-closure or value metadata validation\n",
                diagnosis.builtinMethodCount, diagnosis.runtimeStateStructCount);
            arrfree(diagnosis.seen);
            goto teardown;
        }

        uint64_t digest = spike_graph_digest(&rootValue);

        FILE* file = fopen(dumpPath, "wb");
        if (file == nullptr) {
            logError("SpikeGraph: cannot open dump path '%s' for writing\n", dumpPath);
            goto teardown;
        }
        size_t written = fwrite(bytes, 1, length, file);
        bool closeOk = fclose(file) == 0;
        if (written != length || !closeOk) {
            logError("SpikeGraph: short write on dump path '%s' (%zu of %zu bytes)\n", dumpPath, written, length);
            goto teardown;
        }

        logInfo("SpikeGraph: donor slice dump frame=%d bytes=%zu digest=0x%016llx path=%s\n",
            runner->frameCount, length, (unsigned long long) digest, dumpPath);
        int32_t nonNullStatics = 0;
        if (vm->staticStructs != nullptr) {
            repeat((int32_t) dataWin->code.count, codeIndex) {
                if (vm->staticStructs[codeIndex] != nullptr) nonNullStatics++;
            }
        }
        logInfo("SpikeGraph: walk inventory instances=%d structs=%d statics=%d gridSlots=%d\n",
            (int32_t) arrlen(runner->instances), (int32_t) arrlen(runner->structInstances),
            nonNullStatics, (int32_t) arrlen(runner->dsGridPool));
    }

teardown:
    // Memory-only teardown: the container copies were never incRef'd, so the
    // backing buffers are released without decRef cascading into live state.
    repeat(arrlen(tracking), i) {
        GMLArray* arr = tracking[i];
        if (arr->type == GML_MODERN_ARRAY) {
            free(arr->modern.data);
        }
        free(arr);
    }
    arrfree(tracking);
    free(bytes);
}

int loop(CommandLineArgs args, const char *argv0) {
#ifdef _WIN32
    timeBeginPeriod(1);
#endif
    char* currentDataWinPath = safeStrdup(args.dataWinPath);
    char** currentGameArgs = args.gameArgs;
    repeat(arrlen(args.gameArgs), i) {
        arrput(currentGameArgs, args.gameArgs[i]);
    }
    // The first argument will ALWAYS be the argv[0]
    arrins(currentGameArgs, 0, safeStrdup(argv0 != nullptr ? argv0 : ""));

    bool platformInitialized = false;
    int32_t inputFrameCount = 0;
    bool spikeBuiltinInventoryCompleted = false;

    bool fastForwardActive = false;
    bool fastForwardTabPrev = false;
    bool showDebugOverlay = args.debug;
    while (true) {
        logInfo("Loading %s...\n", args.dataWinPath);

        DataWinParserOptions options = {0};
        options.parseGen8 = true;
        options.parseOptn = true;
        options.parseLang = true;
        options.parseExtn = true;
        options.parseSond = true;
        options.parseAgrp = true;
        options.parseSprt = true;
        options.parseBgnd = true;
        options.parsePath = true;
        options.parseScpt = true;
        options.parseGlob = true;
        options.parseShdr = true;
        options.parseFont = true;
        options.parseTmln = true;
        options.parseObjt = true;
        options.parseRoom = true;
        options.parseTpag = true;
        options.parseCode = true;
        options.parseVari = true;
        options.parseFunc = true;
        options.parseStrg = true;
        options.parseTxtr = true;
#ifdef PLATFORM_VITA
        do {
            char *texBinDir = safeStrdup(args.dataWinPath);
            bsGetDirname(texBinDir);
            if (strcmp(texBinDir, ".") == 0) {
                free(texBinDir);
                break;
            }
            size_t dirLen = strlen(texBinDir);
            bool needsSep = texBinDir[dirLen - 1] != '/' && texBinDir[dirLen - 1] != '\\' && texBinDir[dirLen - 1] != ':';
            const char *texBinName = "textures.bin";
            size_t texBinPathSize = dirLen + (needsSep ? 1 : 0) + strlen(texBinName) + 1;
            char *texBinPath = (char *)safeMalloc(texBinPathSize);
            snprintf(texBinPath, texBinPathSize, "%s%s%s", texBinDir, needsSep ? "/" : "", texBinName);
            free(texBinDir);
            FILE *texBinFile = fopen(texBinPath, "rb");
            free(texBinPath);
            if (!texBinFile)
                break;
            if (!VitaTextures_Init(texBinFile)) {
                logWarn("textures.bin found but failed to load!\n");
                break;
            }
            options.parseTxtr = false;
        } while(0);
#endif
#if defined(USE_MINIAUDIO) || defined(USE_OPENAL)
        if (!args.headless)
            options.parseAudo = true;
#endif
        options.skipLoadingPreciseMasksForNonPreciseSprites = true;
        options.loadType = args.loadType;
        options.lazyLoadRooms = args.lazyRooms;
        options.lazyLoadTextures = args.lazyTextures;
        options.lazyLoadAudio = args.lazyAudio;
        options.eagerlyLoadedRooms = args.eagerRooms;
        DataWin* dataWin = DataWin_parse(currentDataWinPath, options);

        Gen8* gen8 = &dataWin->gen8;
        logInfo("Loaded \"%s\" (%d) successfully! [WAD Version %u / GameMaker version %u.%u.%u.%u]\n", gen8->name, gen8->gameID, gen8->wadVersion, dataWin->detectedFormat.major, dataWin->detectedFormat.minor, dataWin->detectedFormat.release, dataWin->detectedFormat.build);

#ifdef HAVE_MALLINFO2
        {
            struct mallinfo2 mi = mallinfo2();
            logInfo("Memory after data.win parsing: used=%zu bytes (%.1f KB)\n", mi.uordblks, mi.uordblks / 1024.0f);
        }
#endif

        // Build window title
        char windowTitle[256];
        snprintf(windowTitle, sizeof(windowTitle), "Butterscotch - %s", gen8->displayName);

        // Initialize VM
        VMContext* vm = VM_create(dataWin);
        if (!spikeBuiltinInventoryCompleted && args.spikeBuiltinInventoryPath != nullptr) {
            spikeBuiltinInventoryCompleted = true;
            if (!spikeWriteBuiltinOwnerInventory(vm, args.spikeBuiltinInventoryPath, args.spikeGraphInputPath)) {
                logError("SpikeInventory: failed to write '%s' from graph input '%s'\n",
                    args.spikeBuiltinInventoryPath, args.spikeGraphInputPath);
                exit(1);
            }
        }

        Profiler_setEnabled(&vm->profiler, args.profilerFramesBetween > 0);
#ifdef ENABLE_VM_OPCODE_PROFILER
        vm->opcodeProfilerEnabled = args.opcodeProfiler;
        if (vm->opcodeProfilerEnabled) {
            vm->opcodeVariantCounts = (uint64_t *)safeCalloc(256 * 256, sizeof(uint64_t));
            vm->opcodeRValueTypeCounts = (uint64_t *)safeCalloc(256 * 256, sizeof(uint64_t));
        }
#endif

        if (args.hasSeed)
            vm->hasFixedSeed = true;

        if (args.printRooms) {
            // Under --lazy-rooms we load each room for display and then free it again so the dump
            // reflects what each room contains without keeping all of them resident simultaneously.
            forEachIndexed(Room, room, idx, dataWin->room.rooms, dataWin->room.count) {
                if (!room->present) {
                    logInfo("[%d] <absent>\n", (int)idx);
                    continue;
                }
                bool loadedHere = false;
                if (!room->payloadLoaded) {
                    DataWin_loadRoomPayload(dataWin, (int32_t) idx);
                    loadedHere = true;
                }

                logInfo("[%d] %s ()\n", (int)idx, room->name);

                forEachIndexed(RoomGameObject, roomGameObject, idx2, room->gameObjects, room->gameObjectCount) {
                    if (roomGameObject->objectDefinition < 0 || (uint32_t) roomGameObject->objectDefinition >= dataWin->objt.count) {
                       logInfo("  [%d] <no object> (x=%d,y=%d)\n", (int)idx2, roomGameObject->x, roomGameObject->y);
                        continue;
                    }
                    GameObject* gameObject = &dataWin->objt.objects[roomGameObject->objectDefinition];
                    logInfo(
                        "  [%d] %s (x=%d,y=%d,persistent=%d,solid=%d,spriteId=%d,preCreateCode=%d,creationCode=%d)\n",
                        (int)idx2,
                        gameObject->name,
                        roomGameObject->x,
                        roomGameObject->y,
                        gameObject->persistent,
                        gameObject->solid,
                        gameObject->spriteId,
                        roomGameObject->preCreateCode,
                        roomGameObject->creationCode
                    );
                }

                if (loadedHere && !room->eagerlyLoaded) {
                    DataWin_freeRoomPayload(room);
                }
            }
            VM_free(vm);
            DataWin_free(dataWin);
            PreProcessedStuff_free();
            return 0;
        }

        if (args.printObjects) {
            forEachIndexed(GameObject, obj, idx, dataWin->objt.objects, dataWin->objt.count) {
                uint32_t totalEvents = 0;
                repeat(OBJT_EVENT_TYPE_COUNT, e) {
                    totalEvents += obj->eventLists[e].eventCount;
                }
                logInfo("[%u] %s:\n", (unsigned int)idx, obj->name);
                if (obj->parentId >= 0 && (uint32_t) obj->parentId < dataWin->objt.count) {
                    logInfo("  Parent: %s (%d)\n", dataWin->objt.objects[obj->parentId].name, obj->parentId);
                } else {
                    logInfo("  Parent: none\n");
                }
                if (obj->spriteId >= 0 && (uint32_t) obj->spriteId < dataWin->sprt.count) {
                    logInfo("  Sprite: %s (%d)\n", dataWin->sprt.sprites[obj->spriteId].name, obj->spriteId);
                } else {
                    logInfo("  Sprite: none\n");
                }
                logInfo("  Solid: %d\n", obj->solid);
                logInfo("  Persistent: %d\n", obj->persistent);
                logInfo("  Visible: %d\n", obj->visible);
                logInfo("  Depth: %d\n", obj->depth);
                logInfo("  Events (%u):\n", totalEvents);
                {
                repeat(OBJT_EVENT_TYPE_COUNT, e) {
                    ObjectEventList* list = &obj->eventLists[e];
                    repeat(list->eventCount, eIdx) {
                        ObjectEvent* event = &list->events[eIdx];
                        const char* eventName = Runner_getEventName((int32_t) e, (int32_t) event->eventSubtype);
                        int32_t codeId = -1;
                        if (event->actionCount > 0) codeId = event->actions[0].codeId;
                        logInfo("    %s:\n", eventName);
                        logInfo("      Sub Type: %u\n", event->eventSubtype);
                        logInfo("      Code ID: %d\n", codeId);
                        logInfo("      Actions: %u\n", event->actionCount);
                    }
                }
                }
            }
            VM_free(vm);
            DataWin_free(dataWin);
            PreProcessedStuff_free();
            return 0;
        }

        if (args.printShaders) {
            forEachIndexed(Shader, shader, idx, dataWin->shdr.shaders, dataWin->shdr.count) {
                logInfo("[%u] %s:\n", (unsigned int)idx, shader->name);
                logInfo("GLSL Vertex Shader:\n");
                char* glslVertex = collapseNewlines(shader->glsl_Vertex);
                logInfo("%s\n", glslVertex);
                free(glslVertex);

                logInfo("GLSL Fragment Shader:\n");
                char* glslFragment = collapseNewlines(shader->glsl_Fragment);
                logInfo("%s\n", glslFragment);
                free(glslFragment);

                logInfo("GLSL ES Vertex Shader:\n");
                char* glslESVertex = collapseNewlines(shader->glslES_Vertex);
                logInfo("%s\n", glslESVertex);
                free(glslESVertex);

                logInfo("GLSL ES Fragment Shader:\n");
                char* glslESFragment = collapseNewlines(shader->glslES_Fragment);
                logInfo("%s\n", glslESFragment);
                free(glslESFragment);
            }
            VM_free(vm);
            DataWin_free(dataWin);
            PreProcessedStuff_free();
            return 0;
        }

        if (args.printDeclaredFunctions) {
            repeat(hmlen(vm->codeIndexByName), i) {
                logInfo("[%d] %s\n", vm->codeIndexByName[i].value, vm->codeIndexByName[i].key);
            }
            VM_free(vm);
            DataWin_free(dataWin);
            PreProcessedStuff_free();
            return 0;
        }

        if (args.printUnknownFunctions) {
            uint32_t unimplementedCount = 0;
            logInfo("Unknown Functions:\n");
            repeat(dataWin->func.functionCount, i) {
                const char* name = dataWin->func.functions[i].name;
                if (name == nullptr)
                    continue;

                // Implemented as a user script/code entry?
                if (shgeti(vm->codeIndexByName, (char*) name) >= 0)
                    continue;

                // Implemented as a registered builtin?
                if (VM_findBuiltin(vm, name) != nullptr)
                    continue;

                logInfo("- %s\n", name);
                unimplementedCount++;
            }

            if (unimplementedCount == 0) {
                logInfo("All %u referenced functions are implemented! :3\n", dataWin->func.functionCount);
            } else {
                logInfo("%u unknown function(s) out of %u referenced\n", unimplementedCount, dataWin->func.functionCount);
            }
            VM_free(vm);
            DataWin_free(dataWin);
            PreProcessedStuff_free();
            return 0;
        }

        if (shlen(args.disassemble) > 0) {
            VM_buildCrossReferences(vm);
            if (shgeti(args.disassemble, "*") >= 0) {
                repeat(dataWin->code.count, i) {
                    VM_disassemble(vm, (int32_t) i);
                }
            } else {
                for (ptrdiff_t i = 0; shlen(args.disassemble) > i; i++) {
                    const char* name = args.disassemble[i].key;
                    ptrdiff_t idx = shgeti(vm->codeIndexByName, (char*) name);
                    if (idx >= 0) {
                        VM_disassemble(vm, vm->codeIndexByName[idx].value);
                    } else {
                        logWarn("Script '%s' not found in funcMap\n", name);
                    }
                }
            }
            VM_free(vm);
            DataWin_free(dataWin);
            PreProcessedStuff_free();
            return 0;
        }

        // Initialize the file system
        char* dataWinDir = safeStrdup(args.dataWinPath);
        bsGetDirname(dataWinDir);
        const char* savePath = args.saveFolder != nullptr ? args.saveFolder : dataWinDir;
        OverlayFileSystem* overlayFs = OverlayFileSystem_create(dataWinDir, savePath);
        free(dataWinDir);

        gfx = args.renderer;

#ifndef ENABLE_LEGACY_GL
        if (gfx == LEGACY_GL) {
            logError("The legacy gl renderer is not available in this build!\n");
            return 0;
        }
#endif
#ifndef ENABLE_MODERN_GL
        if (gfx == MODERN_GL) {
            logError("The modern gl renderer is not available in this build!\n");
            return 0;
        }
#endif
#ifndef ENABLE_SW_RENDERER
        if (gfx == SOFTWARE) {
            logError("The software renderer is not available in this build!\n");
            return 0;
        }
#endif
#ifndef ENABLE_NOOP_RENDERER
        if (gfx == NOOP) {
            logError("The noop renderer is not available in this build!\n");
            return 0;
        }
#endif

#ifdef ENABLE_SCREENSHOTS
        if (gfx != MODERN_GL && hmlen(args.screenshotSurfacesFrames)) {
            logError("You can only use --screenshot-surfaces with the modern gl renderer!\n");
            return 0;
        }
#endif


        int32_t windowW, windowH;
        resolveWindowSize(&args, gen8->defaultWindowWidth, gen8->defaultWindowHeight, &windowW, &windowH);

        if (!platformInitialized) {
            if (!platformInit(windowW, windowH, windowTitle, args.headless, args.fullscreen)) {
                DataWin_free(dataWin);
                PreProcessedStuff_free();
                return 1;
            }

            // game_change path: reuse the existing window/GL context, just retitle and resize for the new game.
            platformSetWindowTitle(gen8->displayName);
#ifdef USE_GLAD
#if defined(USE_GLFW3) || defined(USE_GLFW2)
            if (gfx == LEGACY_GL || gfx == MODERN_GL || gfx == SOFTWARE) {
#else
            if (gfx == LEGACY_GL || gfx == MODERN_GL) {
#endif
                if (!platformInitGlad()) {
                    logError("Failed to initialize GLAD\n");
                    platformExit();
                    DataWin_free(dataWin);
                    PreProcessedStuff_free();
                    return 1;
                }
            }
#endif

            // Install the OpenGL debug message callback
#ifdef USE_OPENGL_DEBUG
            if (gfx == MODERN_GL)
                installGLDebugCallback();
#endif

            platformInitialized = true;
        } else {
            platformSetWindowSize(windowW, windowH);
        }

        // Initialize the renderer
        // NOTE: headless mode keeps rendering active (hidden window + normal renderer).
        // NOOP is a separate renderer that stubs all draw calls.
        Renderer* renderer = nullptr;
#ifdef ENABLE_SW_RENDERER
        if (gfx == SOFTWARE)
            renderer = SWRenderer_create();
#endif
#ifdef ENABLE_NOOP_RENDERER
        if (gfx == NOOP) {
            renderer = NoopRenderer_create();
        }
#endif
#ifdef ENABLE_LEGACY_GL
        if (gfx == LEGACY_GL) {
            renderer = GLLegacyRenderer_create();
            static GLuint hostfb = 0;
            hostFramebuffer = &hostfb;
        }
#endif
#ifdef ENABLE_MODERN_GL
        if (gfx == MODERN_GL) {
            renderer = GLRenderer_create();
            hostFramebuffer = &((GLModernRenderer *)renderer)->hostFramebuffer;
        }
#endif
        if (!renderer) {
            logError("Failed to initialize a renderer\n");
            platformExit();
            DataWin_free(dataWin);
            PreProcessedStuff_free();
            return 1;
        }
#if defined(ENABLE_LEGACY_GL) || defined(ENABLE_MODERN_GL)
        if (gfx == LEGACY_GL || gfx == MODERN_GL) {
            switch (args.glTextureFormat) {
                case GL_TEXTURE_FORMAT_RGBA4:
                    ((GLRenderer*)renderer)->textureFormat = GL_RGBA4;
                    break;
                case GL_TEXTURE_FORMAT_RGBA:
                    ((GLRenderer*)renderer)->textureFormat = GL_RGBA;
                    break;
                case GL_TEXTURE_FORMAT_COMPRESSED_RGBA:
#ifdef GL_COMPRESSED_RGBA
                    ((GLRenderer*)renderer)->textureFormat = GL_COMPRESSED_RGBA;
                    break;
#else
                    logError("Compressed textures are unavailable in this build\n");
                    platformExit();
                    DataWin_free(dataWin);
                    PreProcessedStuff_free();
                    return 1;
#endif
                default:
                    abort();
            }
            switch (args.glSurfaceFormat) {
                case GL_SURFACE_FORMAT_RGBA4:
                    ((GLRenderer*)renderer)->surfaceFormat = GL_RGBA4;
                    break;
                case GL_SURFACE_FORMAT_RGBA:
                    ((GLRenderer*)renderer)->surfaceFormat = GL_RGBA;
                    break;
                default:
                    abort();
            }
        }
#endif

        // Initialize the audio system
        AudioSystem* audioSystem = nullptr;
        if (args.headless) {
            audioSystem = (AudioSystem*) NoopAudioSystem_create();
        } else {
#if defined(USE_OPENAL)
            audioSystem = (AudioSystem*) AlAudioSystem_create();
#elif defined(USE_MINIAUDIO)
            audioSystem = (AudioSystem*) MaAudioSystem_create(dataWin);
#else
            audioSystem = (AudioSystem*) NoopAudioSystem_create();
#endif
        }

        // Initialize the runner. `--seed` is the exact upstream-compatibility
        // mode and therefore wins over every other provenance source. Without
        // it, replay consumes the recorded boot seed when present. Seedless
        // playback must never draw host entropy: a slot launcher may recover a
        // pre-hardening slot seed through --playback-fallback-seed, otherwise
        // the documented constant zero fallback applies. Fresh interactive runs
        // (including record-only sessions) still draw genuine host entropy and
        // the recorder persists that value in the v2 boot section.
        uint32_t initialRandomSeed = args.seed;
        bool initialSeedFromLog = false;
        // Seedless playback needs boot provenance before Runner construction.
        // Parse the playback time log once here and transfer ownership to the
        // ordinary recording setup below; the former read-seed-then-reload
        // path synchronously parsed multi-megabyte artifacts twice at startup.
        TimeRecording* startupTimePlayback = nullptr;
        if (!args.hasSeed && args.playbackInputsPath != nullptr && args.timeLogPath != nullptr) {
            FILE* timeProbe = fopen(args.timeLogPath, "rb");
            bool timeLogExists = timeProbe != nullptr;
            if (timeProbe != nullptr) fclose(timeProbe);
            if (timeLogExists) {
                startupTimePlayback = TimeRecording_tryCreatePlayer(
                    args.timeLogPath,
                    args.recordInputsPath != nullptr ? args.timeLogPath : nullptr
                );
                if (startupTimePlayback != nullptr && startupTimePlayback->hasInitialRandomSeed) {
                    initialRandomSeed = startupTimePlayback->initialRandomSeed;
                    initialSeedFromLog = true;
                }
            }
        }
        if (!initialSeedFromLog && !args.hasSeed) {
            if (args.playbackInputsPath != nullptr) {
                initialRandomSeed = args.hasPlaybackFallbackSeed
                    ? (uint32_t) args.playbackFallbackSeed
                    : 0;
            } else {
                initialRandomSeed = generateInitialRandomSeed();
            }
        }

        // Initialize the runner
        Runner* runner = Runner_create(dataWin, vm, renderer, (FileSystem*) overlayFs, audioSystem, initialRandomSeed);
        runner->fixedSeedMode = args.hasSeed;
        if (args.hasSeed) runner->randomizeEntropyEnabled = false;

        if (!args.lazyTextures) {
            repeat(runner->dataWin->txtr.count, i) {
#ifdef ENABLE_MODERN_GL
                if (gfx == MODERN_GL)
                    GLRenderer_ensureTextureLoaded((GLRenderer*) renderer, (int32_t) i);
#endif

#ifdef ENABLE_LEGACY_GL
                if (gfx == LEGACY_GL)
                    GLLegacyRenderer_ensureTextureLoaded((GLRenderer*) renderer, (int32_t) i);
#endif
            }
        }
        runner->debugMode = args.debug;
        runner->osType = args.osType;
        runner->setWindowSize = platformSetWindowSize;
        runner->getWindowSize = platformGetWindowSize;
        runner->setWindowTitle = platformSetWindowTitle;
        runner->getWindowPosition = platformGetWindowPosition;
        runner->setWindowPosition = platformSetWindowPosition;
        runner->getDisplaySize = platformGetDisplaySize;
        runner->setVSync = platformSetVSync;
        Runner_setGameArgs(runner, currentGameArgs, (int32_t) arrlen(currentGameArgs));
        platformInitFunctions(runner);

        // Set up input recording/playback (both can be active: playback then continue recording)
        if (args.playbackInputsPath != nullptr) {
            globalInputRecording = InputRecording_createPlayer(args.playbackInputsPath, args.recordInputsPath);
        } else if (args.recordInputsPath != nullptr) {
            globalInputRecording = InputRecording_createRecorder(args.recordInputsPath);
        }
        if (args.timeLogPath != nullptr && args.playbackInputsPath == nullptr && args.recordInputsPath == nullptr) {
            logError("--time-log requires --record-inputs and/or --playback-inputs\n");
            exit(1);
        }
        if (args.timeLogPath != nullptr) {
            bool canPlaybackInputs = args.playbackInputsPath != nullptr;
            bool timeLogExists = false;
            if (canPlaybackInputs) {
                FILE* probe = fopen(args.timeLogPath, "rb");
                if (probe != nullptr) {
                    timeLogExists = true;
                    fclose(probe);
                }
            }

            if (canPlaybackInputs && timeLogExists) {
                // The single time-log flag names the paired artifact. Playback
                // consumes it; when input playback+record is requested, the
                // in-memory playback log can safely be rewritten at shutdown
                // with the observed continuation because loading is complete.
                if (startupTimePlayback != nullptr) {
                    globalTimeRecording = startupTimePlayback;
                    startupTimePlayback = nullptr;
                } else {
                    globalTimeRecording = TimeRecording_createPlayer(
                        args.timeLogPath,
                        args.recordInputsPath != nullptr ? args.timeLogPath : nullptr
                    );
                }
            } else if (canPlaybackInputs && args.recordInputsPath == nullptr) {
                logError("Time log '%s' does not exist for input playback\n", args.timeLogPath);
                exit(1);
            } else {
                // Playback+record is also the bootstrap path for converting a
                // legacy/scripted input log into a paired time log: absent time
                // data means record the live environment rather than silently
                // falling back to wall time on later runs.
                globalTimeRecording = TimeRecording_createRecorder(args.timeLogPath);
            }
        }
        if (globalTimeRecording != nullptr) {
            globalTimeRecording->deterministicContinuation = args.testDeterministicContinuationTime;
        }
        if (globalInputRecording != nullptr && globalTimeRecording != nullptr &&
            globalInputRecording->isPlayback && globalTimeRecording->isPlayback &&
            args.recordInputsPath == nullptr &&
            globalInputRecording->playbackFrameCount != globalTimeRecording->playbackFrameCount) {
            logError("Input/time recording frame-count mismatch: input has %d frames, time has %d frames\n",
                globalInputRecording->playbackFrameCount, globalTimeRecording->playbackFrameCount);
            exit(1);
        }
        if (globalInputRecording != nullptr) {
            globalInputRecording->filterDebugKeys = args.debug;
        }
        if (globalInputRecording != nullptr) {
            globalInputRecording->filterSaveStateKeys = args.saveStateDir != nullptr;
        }
        if (args.saveStateDir != nullptr && !saveStateControlDirectoryExists(args.saveStateDir)) {
            logError("--save-state-dir requires an existing control directory '%s/control' (launch through session.slots)\n", args.saveStateDir);
            exit(1);
        }
        restoreFastForwardActive = args.restoreSlot >= 0;
        if (restoreFastForwardActive) {
            // Until handback proves ownership, a close/crash of this replacement
            // is a cancelled restore, not a branch tip. The immutable slot and
            // the archived pre-restore tip are the recovery artifacts; a partial
            // in-memory fast-forward flush must never overwrite them.
            saveStateSuppressShutdownWrites = true;
            runner->audioOutputSuppressed = true;
            runner->requestedMasterGain = 1.0f;
            if (runner->audioSystem != nullptr && runner->audioSystem->vtable != nullptr) {
                if (runner->audioSystem->vtable->setVoiceAllocationSuppressed != nullptr) {
                    runner->audioSystem->vtable->setVoiceAllocationSuppressed(runner->audioSystem, true);
                }
                runner->audioSystem->vtable->setMasterGain(runner->audioSystem, 0.0f);
            }
            logInfo("Restore: fast-forwarding recorded tail for slot %d with rendering and audio output suppressed\n", args.restoreSlot);
        }
        if (globalInputRecording != nullptr || globalTimeRecording != nullptr) {
#ifndef __wasi__
            installCrashHandlers();
#endif
        }
#ifdef ENABLE_VM_TRACING
        shcopyFromTo(args.varReadsToBeTraced, runner->vmContext->varReadsToBeTraced);
        shcopyFromTo(args.varWritesToBeTraced, runner->vmContext->varWritesToBeTraced);
        shcopyFromTo(args.functionCallsToBeTraced, runner->vmContext->functionCallsToBeTraced);
        shcopyFromTo(args.alarmsToBeTraced, runner->vmContext->alarmsToBeTraced);
        shcopyFromTo(args.instanceLifecyclesToBeTraced, runner->vmContext->instanceLifecyclesToBeTraced);
        shcopyFromTo(args.eventsToBeTraced, runner->vmContext->eventsToBeTraced);
        shcopyFromTo(args.collisionsToBeTraced, runner->vmContext->collisionsToBeTraced);
        shcopyFromTo(args.opcodesToBeTraced, runner->vmContext->opcodesToBeTraced);
        shcopyFromTo(args.stackToBeTraced, runner->vmContext->stackToBeTraced);
        shcopyFromTo(args.tilesToBeTraced, runner->vmContext->tilesToBeTraced);
        runner->vmContext->traceBytecodeAfterFrame = args.traceBytecodeAfterFrame;
#endif
#ifdef ENABLE_VM_STUB_LOGS
        runner->vmContext->alwaysLogStubbedFunctions = args.alwaysLogStubbedFunctions;
#endif
        runner->vmContext->alwaysLogUnknownFunctions = args.alwaysLogUnknownFunctions;
        runner->vmContext->traceEventInherited = args.traceEventInherited;

#ifdef USE_CRASH_SIGNAL_HANDLER
        struct sigaction sa = {0};
        sa.sa_handler = onCrashSignal;
        sigemptyset(&sa.sa_mask);
        struct sigaction prev;
        sigaction(SIGABRT, &sa, &prev);
        PreviousSignalActionEntry p;
        p.key = SIGABRT;
        p.value = prev;
        hmputs(previousSignalActions, p);
        sigaction(SIGSEGV, &sa, &prev);
        PreviousSignalActionEntry p2;
        p.key = SIGSEGV;
        p.value = prev;
        hmputs(previousSignalActions, p2);
#endif

        // Initialize the first room and fire Game Start / Room Start events.
        // Time playback must own the environment before global init scripts and
        // Game/Room Start execute: obj_game creates and randomizes during this
        // phase, outside stepped frame zero.
        TimeRecording_prepareInit(globalTimeRecording, runner);
        Runner_initFirstRoom(runner);
        TimeRecording_finishInit(globalTimeRecording, runner);

        // Main loop
        const bool legacyDebugKeysEnabled = runner->debugMode || args.testLegacyDebugKeys;
        bool debugShowCollisionMasks = false;
        size_t overlayCachedMemBytes = 0;
        uint64_t overlayLastMemCheck = 0;
        bool freeCamActive = false;
        bool actuallyShuttingDown = false;
        bool wasPaused = false;
        uint64_t lastFrameTime = nowNanos();
        uint64_t lastFrameStartTime = lastFrameTime; // for delta_time
        bool shouldWindowClose = false;
        int32_t restoreHandbackRecordingFrame = -1;
        uint64_t restoreOverlayLastPresentNanos = 0;
        int32_t testControlRequestCount = (int32_t) arrlen(args.testSaveStateControlRequests);
        bool spikeGraphDumpCompleted = false;
        SaveStateOperation* testControlOperations = nullptr;
        int32_t* testControlBoundaries = nullptr;
        if (testControlRequestCount > 0) {
            testControlOperations = (SaveStateOperation*) safeCalloc((size_t) testControlRequestCount, sizeof(SaveStateOperation));
            testControlBoundaries = (int32_t*) safeCalloc((size_t) testControlRequestCount, sizeof(int32_t));
            repeat(testControlRequestCount, requestIndex) {
                if (!saveStateParseTestControlRequest(args.testSaveStateControlRequests[requestIndex],
                        &testControlOperations[requestIndex], &testControlBoundaries[requestIndex])) {
                    logError("invalid test save-state control request '%s'\n", args.testSaveStateControlRequests[requestIndex]);
                    exit(1);
                }
            }
        }
        while (true) {
            if (runner->shouldExit || shouldWindowClose) {
                // GameMaker fires the "End of Game" event (Other_3) when the game ends,
                // including when the player closes the window. This triggers the game's own
                // handlers (obj_inventory calls exit_game, which saves game + settings).
                // Skip if game_end() already fired it (runner->shouldExit was set there).
                if (shouldWindowClose && !runner->shouldExit && !saveStateSuppressShutdownWrites) {
                    Runner_executeEventForAll(runner, EVENT_OTHER, OTHER_END_OF_GAME);
                }
                actuallyShuttingDown = true;
                break;
            }

            if (runner->pendingWorkingDirectory != nullptr && runner->pendingLaunchParameters != nullptr) {
                // Break from the game loop, we'll handle this later
                break;
            }

            uint64_t frameStartNow = nowNanos();
            runner->deltaTime = (int64_t)(frameStartNow - lastFrameStartTime) / 1000.0;
            lastFrameStartTime = frameStartNow;

            // Clear last frame's pressed/released state, then poll new input events.
            RunnerKeyboard_beginFrame(runner->keyboard);
            RunnerGamepad_beginFrame(runner->gamepads);
            RunnerMouse_beginFrame(runner->mouse);
            int32_t keyboardLastKeyBeforePlatformEvents = runner->keyboard->lastKey;
            // Restore fast-forward must be input-proof, not merely visually
            // hidden. Platform backends on every supported host pump live
            // keyboard/mouse/gamepad events before recording playback; because
            // keyboard playback is transition-only, one live keyDown would
            // otherwise survive forever and even reach the debug shortcuts.
            // Snapshot the clean post-beginFrame state and roll back every
            // live platform mutation before applying the authoritative frame.
            bool shieldLiveInput = restoreFastForwardActive;
            InputLiveStateSnapshot liveInputSnapshot;
            if (shieldLiveInput) InputLiveStateSnapshot_capture(&liveInputSnapshot, runner);
            if (platformHandleEvents()) {
                shouldWindowClose = true;
                continue;
            }
            if (shieldLiveInput) InputLiveStateSnapshot_restore(&liveInputSnapshot, runner);

            SaveStateOperation pendingSaveStateOperation = saveStateFilterHotkeys(
                runner, &args, !restoreFastForwardActive, keyboardLastKeyBeforePlatformEvents);

            if (legacyDebugKeysEnabled && RunnerKeyboard_checkPressed(runner->keyboard, VK_F8)) {
                bool isPaused = Runner_isPaused(runner);
                Runner_setPaused(runner, !isPaused);
            }
            bool enteringPause = runner->paused && !wasPaused;
            bool shouldStep = !runner->paused;
            bool shouldRender = !runner->paused || enteringPause;
            if (legacyDebugKeysEnabled && runner->paused) {
                shouldStep = RunnerKeyboard_checkPressed(runner->keyboard, 'O');
                if (shouldStep) {
                    shouldRender = true;
                    enteringPause = false;
                    logDebug("Frame advance (frame %d)\n", runner->frameCount);
                }
            }

            uint64_t frameStartTime = 0;

            if (shouldStep) {
                if (args.traceFrames) {
                    frameStartTime = nowNanos();
                    logInfo("Frame %d (Start)\n", runner->frameCount);
                }

                // Apply recorded input/time first. On the exact handback frame
                // the restore transition must then finish BEFORE either recording
                // captures frame N: frame N is the first interactive frame, not a
                // falsified hybrid of fast-forward playback and post-handback sim.
                int32_t recordingFrameNumber = inputFrameCount++;
                bool inputPlaybackWasEnded = globalInputRecording != nullptr && globalInputRecording->playbackEnded;
                InputRecording_applyPlaybackFrame(globalInputRecording, runner, recordingFrameNumber);
                bool inputPlaybackJustEnded = globalInputRecording != nullptr && globalInputRecording->isPlayback &&
                    !inputPlaybackWasEnded && globalInputRecording->playbackEnded;
                // Restore fast-forward has its own handback transition below;
                // ordinary playback continuation must still not leave final-frame
                // playback-held inputs stuck forever after the recording ends.
                if (inputPlaybackJustEnded && !restoreFastForwardActive) {
                    SaveStateOperation playbackBoundaryOperation = SAVE_STATE_OPERATION_NONE;
                    if (neutralizeEndedPlaybackInput(runner, &args, &playbackBoundaryOperation)) {
                        shouldWindowClose = true;
                        continue;
                    }
                    if (playbackBoundaryOperation != SAVE_STATE_OPERATION_NONE) {
                        pendingSaveStateOperation = playbackBoundaryOperation;
                    }
                }

                // Time playback exhaustion releases/clears the virtual audio
                // table before restoreCompleteHandback runs. Snapshot the
                // terminal authoritative table here; handback uses it only to
                // materialize still-playing looping/music voices, never to
                // replay one-shot SFX accumulated through fast-forward.
                AudioTrackPosition* handbackAudioPositions = nullptr;
                if (restoreFastForwardActive && runner->virtualAudioPositionsActive) {
                    // The virtual table is a frame-start snapshot. The helper
                    // advances it with the terminal recorded virtual-frame
                    // delta, never the host fast-forward wall-clock cost that
                    // this loop iteration wrote into runner->deltaTime.
                    handbackAudioPositions = TimeRecording_copyHandbackAudioPositions(
                        globalTimeRecording, runner);
                }
                TimeRecording_applyPlaybackFrame(globalTimeRecording, runner, recordingFrameNumber);

                if (restoreFastForwardActive && restorePlaybackExhausted()) {
                    if (!restoreCompleteHandback(runner, &args, &lastFrameStartTime,
                            handbackAudioPositions, (size_t) arrlen(handbackAudioPositions))) exit(1);

                    // restoreCompleteHandback performs the first unshielded live
                    // platform pump. F9-F11 arriving in that pump are save-state
                    // control input, never game input or legacy debug input.
                    SaveStateOperation handbackOperation = saveStateFilterHotkeys(
                        runner, &args, true, VK_NOKEY);
                    if (handbackOperation != SAVE_STATE_OPERATION_NONE) {
                        pendingSaveStateOperation = handbackOperation;
                    }

                    if (args.testRestoreIniProbeFile != nullptr) {
                        // Read through the same builtin INI implementation immediately
                        // after handback invalidation. This proves engine-side file
                        // bytes are observable post-handback without delaying the proof
                        // behind a synthetic input step.
                        char* probeValue = VMBuiltins_testProbeIniReadString(
                            runner,
                            args.testRestoreIniProbeFile,
                            args.testRestoreIniProbeSection,
                            args.testRestoreIniProbeKey
                        );
                        logInfo("Restore test INI probe: file='%s' section='%s' key='%s' value='%s' frame=%d\n",
                            args.testRestoreIniProbeFile,
                            args.testRestoreIniProbeSection,
                            args.testRestoreIniProbeKey,
                            probeValue,
                            runner->frameCount);
                        free(probeValue);
                    }
                    // The recording ended inside this iteration; because the
                    // draw pipeline stayed simulation-faithful throughout the
                    // fast-forward, only buffer presentation resumes here.
                    restoreHandbackRecordingFrame = recordingFrameNumber;
                }

                InputRecording_captureFrame(globalInputRecording, runner);
                TimeRecording_captureFrame(globalTimeRecording, runner);
                arrfree(handbackAudioPositions);

                if (restoreHandbackRecordingFrame >= 0 && args.testPostHandbackInputKey >= 0) {
                    int32_t elapsedSinceHandback = recordingFrameNumber - restoreHandbackRecordingFrame;
#if defined(USE_SDL2) && !defined(PLATFORM_SWITCH)
                    if (elapsedSinceHandback == args.testPostHandbackInputStartFrame) {
                        // Queue at the SDL event layer rather than writing runner
                        // keyboard arrays. The next platformHandleEvents() pump must
                        // translate the event through the real SDL backend keymap.
                        if (!platformTestPushKeyEvent(args.testPostHandbackInputKey, true)) {
                            logError("Restore test input probe: failed to queue SDL keydown for key %d\n",
                                args.testPostHandbackInputKey);
                            exit(1);
                        }
                        logInfo("Restore test input probe: queued SDL keydown for key %d at frame %d\n",
                            args.testPostHandbackInputKey, runner->frameCount);
                    }
                    int64_t releaseFrameOffset = (int64_t) args.testPostHandbackInputStartFrame + args.testPostHandbackInputHoldFrames;
                    if ((int64_t) elapsedSinceHandback == releaseFrameOffset) {
                        if (!platformTestPushKeyEvent(args.testPostHandbackInputKey, false)) {
                            logError("Restore test input probe: failed to queue SDL keyup for key %d\n",
                                args.testPostHandbackInputKey);
                            exit(1);
                        }
                        logInfo("Restore test input probe: queued SDL keyup for key %d at frame %d\n",
                            args.testPostHandbackInputKey, runner->frameCount);
                    }
#endif
                }

            }

            // Go to next room
            if (legacyDebugKeysEnabled && RunnerKeyboard_checkPressed(runner->keyboard, VK_PAGEUP)) {
                DataWin* dw = runner->dataWin;
                if ((int32_t) dw->gen8.roomOrderCount > runner->currentRoomOrderPosition + 1) {
                    int32_t nextIdx = dw->gen8.roomOrder[runner->currentRoomOrderPosition + 1];
                    runner->pendingRoom = nextIdx;
                    runner->audioSystem->vtable->stopAll(runner->audioSystem);
                    logDebug("Going to next room -> %s\n", dw->room.rooms[nextIdx].name);
                }
            }

            // Go to previous room
            if (legacyDebugKeysEnabled && RunnerKeyboard_checkPressed(runner->keyboard, VK_PAGEDOWN)) {
                DataWin* dw = runner->dataWin;
                if (runner->currentRoomOrderPosition > 0) {
                    int32_t prevIdx = dw->gen8.roomOrder[runner->currentRoomOrderPosition - 1];
                    runner->pendingRoom = prevIdx;
                    runner->audioSystem->vtable->stopAll(runner->audioSystem);
                    logDebug("Going to previous room -> %s\n", dw->room.rooms[prevIdx].name);
                }
            }

            // Dump runner state to console
            if (legacyDebugKeysEnabled && RunnerKeyboard_checkPressed(runner->keyboard, VK_F12)) {
                logDebug("Dumping runner state at frame %d\n", runner->frameCount);
                Runner_dumpState(runner);
            }

            if (legacyDebugKeysEnabled && RunnerKeyboard_checkPressed(runner->keyboard, VK_F11)) {
                logDebug("Dumping runner state at frame %d\n", runner->frameCount);
                char* json = Runner_dumpStateJson(runner);

                if (json != nullptr) {
                    if (args.dumpJsonFilePattern != nullptr) {
                        char filename[512];
                        snprintf(filename, sizeof(filename), args.dumpJsonFilePattern, runner->frameCount);
                        FILE* f = fopen(filename, "wb");

                        if (f != nullptr) {
                            size_t len = strlen(json);
                            if (fwrite(json, 1, len, f) != len) {
                                logWarn("Error: Could not write JSON dump to '%s'\n", filename);
                                fclose(f);
                            } else {
                                fputc('\n', f);
                                fclose(f);
                                logInfo("JSON dump saved: %s\n", filename);
                            }
                        } else {
                            logWarn("Could not write JSON dump to '%s'\n", filename);
                        }
                    } else {
                        logInfo("%s\n", json);
                    }

                    free(json);
                }
            }

            // Toggle the debug overlay
            if (legacyDebugKeysEnabled && RunnerKeyboard_checkPressed(runner->keyboard, VK_F1)) {
                showDebugOverlay = !showDebugOverlay;
                shouldRender = true;
                logDebug("Debug overlay %s!\n", showDebugOverlay ? "enabled" : "disabled");
            }

            // Toggle the collision mask debug overlay
            if (legacyDebugKeysEnabled && RunnerKeyboard_checkPressed(runner->keyboard, VK_F2)) {
                debugShowCollisionMasks = !debugShowCollisionMasks;
                shouldRender = true;
                logDebug("Collision mask overlay %s!\n", debugShowCollisionMasks ? "enabled" : "disabled");
            }

            // Enable free cam
            if (legacyDebugKeysEnabled && RunnerKeyboard_checkPressed(runner->keyboard, VK_F3)) {
                runner->freeCamPanX = 0.0f;
                runner->freeCamPanY = 0.0f;
                runner->freeCamZoom = 1.0f;

                freeCamActive = !freeCamActive;
                shouldRender = freeCamActive;
                logDebug("Free cam %s!\n", freeCamActive ? "enabled" : "disabled");
            }

            if (freeCamActive) {
                if (RunnerKeyboard_check(runner->keyboard, VK_UP)) {
                    runner->freeCamPanY -= (float) (0.000005f * runner->deltaTime);
                }

                if (RunnerKeyboard_check(runner->keyboard, VK_DOWN)) {
                    runner->freeCamPanY += (float) (0.000005f * runner->deltaTime);
                }

                if (RunnerKeyboard_check(runner->keyboard, VK_LEFT)) {
                    runner->freeCamPanX -= (float) (0.000005f * runner->deltaTime);
                }

                if (RunnerKeyboard_check(runner->keyboard, VK_RIGHT)) {
                    runner->freeCamPanX += (float) (0.000005f * runner->deltaTime);
                }
            }

            // Reset global interact state because I HATE when I get stuck while moving through rooms
            if (legacyDebugKeysEnabled && RunnerKeyboard_checkPressed(runner->keyboard, VK_F10)) {
                int32_t interactVarId = shget(runner->vmContext->varNameMap, "interact");

                Instance_setSelfVar(runner->vmContext->globalScopeInstance, interactVarId, RValue_makeInt32(0));
                logInfo("Changed global.interact [%d] value!\n", interactVarId);
            }

            bool currentKeyDown[GML_KEY_COUNT];
            bool currentKeyPressed[GML_KEY_COUNT];
            bool currentKeyReleased[GML_KEY_COUNT];

            if (freeCamActive) {
                // THIS IS A HACK!! We don't want to pass keys to the runner, but we DO want to keep it so we can hold the arrow keys to move the camera
                memcpy(currentKeyDown, runner->keyboard->keyDown, sizeof(runner->keyboard->keyDown));
                memcpy(currentKeyPressed, runner->keyboard->keyPressed, sizeof(runner->keyboard->keyPressed));
                memcpy(currentKeyReleased, runner->keyboard->keyReleased, sizeof(runner->keyboard->keyReleased));

                memset(runner->keyboard->keyDown, 0, sizeof(runner->keyboard->keyDown));
                memset(runner->keyboard->keyPressed, 0, sizeof(runner->keyboard->keyPressed));
                memset(runner->keyboard->keyReleased, 0, sizeof(runner->keyboard->keyReleased));
            }

            // Run one game step (Begin Step, Keyboard, Alarms, Step, End Step, room transitions)
            if (shouldStep) {
                Runner_step(runner);
            }

            if (freeCamActive) {
                memcpy(runner->keyboard->keyDown, currentKeyDown, sizeof(runner->keyboard->keyDown));
                memcpy(runner->keyboard->keyPressed, currentKeyPressed, sizeof(runner->keyboard->keyPressed));
                memcpy(runner->keyboard->keyReleased, currentKeyReleased, sizeof(runner->keyboard->keyReleased));
            }

            if (shouldStep) {
                if (args.profilerFramesBetween > 0 && runner->frameCount > 0 && runner->frameCount % args.profilerFramesBetween == 0) {
                    char* profilerReport = Profiler_createReport(vm->profiler, 20, args.profilerFramesBetween);
                    if (profilerReport != nullptr) {
                        logInfo("%s\n", profilerReport);
                        free(profilerReport);
                    }
                    Profiler_reset(vm->profiler);
                }

                // Update audio system (gain fading, cleanup ended sounds)
                float dt = (float) (runner->deltaTime / 1000000.0);
                if (0.0f > dt) dt = 0.0f;
                if (dt > 0.1f) dt = 0.1f; // cap delta to avoid huge fades on lag spikes
                runner->audioSystem->vtable->update(runner->audioSystem, dt);
            }

            // Dump full runner state if this frame was requested
            if (hmget(args.dumpFrames, runner->frameCount)) {
                Runner_dumpState(runner);
            }

            // Dump runner state as JSON if this frame was requested
            if (hmget(args.dumpJsonFrames, runner->frameCount)) {
                char* json = Runner_dumpStateJson(runner);

                if (json != nullptr) {
                    if (args.dumpJsonFilePattern != nullptr) {
                        char filename[512];
                        snprintf(filename, sizeof(filename), args.dumpJsonFilePattern, runner->frameCount);
                        FILE* f = fopen(filename, "wb");

                        if (f != nullptr) {
                            size_t len = strlen(json);
                            if (fwrite(json, 1, len, f) != len) {
                                logWarn("Error: Could not write JSON dump to '%s'\n", filename);
                                fclose(f);
                            } else {
                                fputc('\n', f);
                                fclose(f);
                                logInfo("JSON dump saved: %s\n", filename);
                            }
                        } else {
                            logWarn("Could not write JSON dump to '%s'\n", filename);
                        }
                    } else {
                        logInfo("%s\n", json);
                    }
                    free(json);
                }
            }

            // Query actual framebuffer size
            int32_t fbWidth, fbHeight;
            platformGetWindowSize(&fbWidth, &fbHeight);

            bool restoreOverlayWillPresent = runner->pendingRoom == -1 && shouldRender &&
                restoreFastForwardActive && !args.headless &&
                (restoreOverlayLastPresentNanos == 0 || frameStartNow - restoreOverlayLastPresentNanos >= 250000000U);

            if (shouldRender) {
                // Clear the default framebuffer (window background) to black
#ifdef ENABLE_SW_RENDERER
                if (gfx == SOFTWARE && shouldRender)
                    SWRenderer_clearFrameBuffer(renderer, 0);
#endif
#if defined(ENABLE_LEGACY_GL) || defined(ENABLE_MODERN_GL)
                if ((gfx == LEGACY_GL || gfx == MODERN_GL) && shouldRender) {
                    glBindFramebuffer(GL_FRAMEBUFFER, *hostFramebuffer);
                    glClear(GL_COLOR_BUFFER_BIT);
                }
#endif

                if (!runner->appSurfaceEnabled) {
                    runner->applicationWidth = fbWidth;
                    runner->applicationHeight = fbHeight;
                    runner->usingAppSurface = false;
                } else {
                    if (runner->applicationWidth <= 0 || runner->applicationHeight <= 0) {
                        runner->applicationWidth = (int32_t) gen8->defaultWindowWidth;
                        runner->applicationHeight = (int32_t) gen8->defaultWindowHeight;
                    }
                    runner->usingAppSurface = true;
                }

                int32_t gameW = runner->applicationWidth;
                int32_t gameH = runner->applicationHeight;

                // Widescreen hack: render into a surface grown toward the requested aspect to fake a different aspect
                // ratio. The game's logical applicationWidth/Height is left untouched (so the reads above stay the real
                // size and this never compounds frame-to-frame); only the local gameW/gameH used for the projection/FBO
                // grow. A wider-than-native target grows width (reveal left/right); a taller one grows height (reveal
                // top/bottom). Runner_drawViews reads widescreenExtraWidth/Height to expand each view to match.
                runner->widescreenExtraWidth = 0;
                runner->widescreenExtraHeight = 0;
                if (args.widescreenAspect > 0.0f && runner->usingAppSurface && gameW > 0 && gameH > 0) {
                    float nativeAspect = (float) gameW / (float) gameH;
                    if (args.widescreenAspect > nativeAspect) {
                        int32_t targetW = (int32_t) ((float) gameH * args.widescreenAspect + 0.5f);
                        if (targetW > gameW) {
                            runner->widescreenExtraWidth = targetW - gameW;
                            gameW = targetW;
                        }
                    } else if (args.widescreenAspect < nativeAspect) {
                        int32_t targetH = (int32_t) ((float) gameW / args.widescreenAspect + 0.5f);
                        if (targetH > gameH) {
                            runner->widescreenExtraHeight = targetH - gameH;
                            gameH = targetH;
                        }
                    }
                }

                Runner_drawPre(runner, fbWidth, fbHeight);

                // Calculate viewport (letterboxing) in screen coordinates for mouse mapping
                int32_t winW, winH;
                platformGetScaledWindowSize(&winW, &winH);

                Runner_beginFrame(runner, gameW, gameH, winW, winH, fbWidth, fbHeight);

                // v2 input playback owns the mouse position channel: the frame
                // applied before Runner_step already carries FBO-space cursor
                // coordinates. Feeding the live cursor here would overwrite them.
                // v1 keyboard-only logs have no mouse channel, so preserve their
                // legacy live-cursor behavior.
                bool useRecordedMouse = InputRecording_isPlaybackActive(globalInputRecording)
                    && InputRecording_playbackHasMouse(globalInputRecording);
                if (useRecordedMouse) {
                    InputRecording_reapplyPlaybackMouse(globalInputRecording, runner);
                } else {
                    double mx, my;
                    platformGetMousePos(&mx, &my);
                    Runner_updateMousePosition(runner, winW, winH, mx, my);
                }

                Runner_drawViews(runner, gameW, gameH, debugShowCollisionMasks);
                renderer->vtable->endFrameInit(renderer);
                Runner_drawPost(runner, fbWidth, fbHeight);
                renderer->vtable->endFrameEnd(renderer);
                Runner_drawGUI(runner, fbWidth, fbHeight, gameW, gameH);

                if (restoreOverlayWillPresent) {
                    restoreDrawProgressOverlay(renderer, fbWidth, fbHeight, args.restoreSlot,
                        restoreProgressFraction(inputFrameCount));
                }

                if (showDebugOverlay && renderer->vtable->drawTextUI != nullptr) {
                    renderer->vtable->beginGUI(renderer, fbWidth, fbHeight, 0, 0, fbWidth, fbHeight, RENDER_TARGET_HOST_FRAMEBUFFER);

                    int32_t savedHalign = renderer->drawHalign;
                    int32_t savedValign = renderer->drawValign;
                    renderer->drawHalign = 0;
                    renderer->drawValign = 0;

                    char fpsText[64];
                    snprintf(fpsText, sizeof(fpsText), "FPS: %.1f", runner->fps);

                    float text_height = 10.0f;
                    renderer->vtable->drawTextUI(renderer, fpsText, 10.0f, text_height, 0.5f, 0.5f, 0.0f, 0xFFFFFF, 0xFFFFFF, 0xFFFFFF, 0xFFFFFF, 1.0f, -1.0f);

                    /*
                     * get_used_memory() is too slow to do every frame so we
                     * cache the result and only re-check twice a second.
                     */
                    if (overlayCachedMemBytes == 0 || frameStartNow - overlayLastMemCheck >= 500000000U) {
                        overlayCachedMemBytes = get_used_memory();
                        overlayLastMemCheck = frameStartNow;
                    }
                    if (overlayCachedMemBytes != 0) {
                        char memText[96];
                        snprintf(memText, sizeof(memText), "Memory: %zu bytes (%.1f MB)", overlayCachedMemBytes, overlayCachedMemBytes / 1024.0f / 1024.0f);

                        text_height += DEFAULT_FONT_UI_LINE_HEIGHT * 0.5f;
                        renderer->vtable->drawTextUI(renderer, memText, 10.0f, text_height, 0.5f, 0.5f, 0.0f, 0xFFFFFF, 0xFFFFFF, 0xFFFFFF, 0xFFFFFF, 1.0f, -1.0f);
                    }

                    renderer->drawHalign = savedHalign;
                    renderer->drawValign = savedValign;

                    renderer->vtable->endGUI(renderer);
                }
            }

            if (runner->paused && enteringPause && !runner->debugMode) {
                int32_t winW = fbWidth;
                int32_t winH = fbHeight;

                renderer->vtable->beginGUI(renderer, winW, winH, 0, 0, winW, winH, RENDER_TARGET_HOST_FRAMEBUFFER);
                renderer->vtable->drawRectangle(renderer, 0.0f, 0.0f, (float) winW, (float) winH, 0x000000, 0.35f, false);

                // Keep the pause icon visually consistent across screen sizes/aspect ratios by scaling
                // from the shorter dimension instead of the full width, which changes on 4:3 vs 16:9.
                float middleX = 0.5f * (float) winW;
                float middleY = 0.5f * (float) winH;
                float smallerSide = (float) (winW < winH ? winW : winH);

                float barWidth = smallerSide * 0.025f;
                float barHeight = smallerSide * 0.1f;
                float gap = smallerSide * 0.028f;

                float rightBarLeft = middleX + gap * 0.5f;
                float leftBarRight = middleX - gap * 0.5f;

                renderer->vtable->drawRectangle(renderer, rightBarLeft, middleY - barHeight / 2.0f, rightBarLeft + barWidth, middleY + barHeight / 2.0f, 0xFFFFFF, 1.0f, false);
                renderer->vtable->drawRectangle(renderer, leftBarRight - barWidth, middleY - barHeight / 2.0f, leftBarRight, middleY + barHeight / 2.0f, 0xFFFFFF, 1.0f, false);

                renderer->vtable->endGUI(renderer);
            }

#ifdef ENABLE_SCREENSHOTS
            // Capture screenshot if this frame matches a requested frame
            bool shouldScreenshot = hmget(args.screenshotFrames, runner->frameCount);

            if (shouldScreenshot || RunnerKeyboard_checkPressed(runner->keyboard, VK_F5)) {
                captureScreenshot(0, args.screenshotPattern, runner->frameCount, fbWidth, fbHeight, true);
                glBindFramebuffer(GL_FRAMEBUFFER, *hostFramebuffer);
            }

            // Dump all surfaces if this frame matches a requested frame
            bool shouldDumpSurfaces = hmget(args.screenshotSurfacesFrames, runner->frameCount);

            if (shouldDumpSurfaces || RunnerKeyboard_checkPressed(runner->keyboard, VK_F6)) {
                GLRenderer* gl = (GLRenderer*) renderer;
                dumpAllSurfaces(gl, args.screenshotSurfacesPattern, runner->frameCount);
                glBindFramebuffer(GL_FRAMEBUFFER, *hostFramebuffer);
            }
#endif

            if (args.exitAtFrame >= 0 && runner->frameCount >= args.exitAtFrame) {
                logInfo("Exiting at frame %d (--exit-at-frame)\n", runner->frameCount);
                shouldWindowClose = true;
            }

            if (shouldStep && args.traceFrames) {
                double frameElapsedMs = (int64_t)(nowNanos() - frameStartTime) / 1000000.0;
                logInfo("Frame %d (End, %.2f ms)\n", runner->frameCount, frameElapsedMs);
            }

            // Only present a new frame when we actually rendered one. This includes the first paused frame so the
            // pause overlay can be presented once, and all later paused frames stay frozen without re-swapping.
            // Restore fast-forward keeps the full draw pipeline alive (surface
            // lifecycle and image state are sim-visible in Void Stranger) but throttles host presentation to a
            // low-frequency progress overlay. That overlay is presentation chrome only; the sim still never sees it.
            if (runner->pendingRoom == -1 && shouldRender) {
                bool presentFrame = !restoreFastForwardActive || restoreOverlayWillPresent;
                if (presentFrame) {
                    if (restoreOverlayWillPresent) restoreOverlayLastPresentNanos = frameStartNow;
                    platformSwapBuffers();
                }
            }
            if (shouldStep) {
                Runner_handlePendingRoomChange(runner);
            }

            if (RunnerKeyboard_checkPressed(runner->keyboard, VK_BACKSPACE)) {
                size_t bytes_used = get_used_memory();
                if (bytes_used == 0)
                    logWarn("Unable to get memory usage\n");
                else
                    logInfo("Memory use right now: %zu bytes (%.1f MB)\n", bytes_used, bytes_used / 1024.0f / 1024.0f);
            }

            wasPaused = runner->paused;

            // Limit frame rate to room speed (skip in headless mode for max speed!!)
            double effectiveGameSpeed = Runner_getEffectiveGameSpeed(runner);
            if (!args.headless && !restoreFastForwardActive && effectiveGameSpeed > 0.0) {
                bool fastForwardTabNow = RunnerKeyboard_checkPressed(runner->keyboard, VK_TAB);
                if (args.fastForwardSpeed > 0.0 && fastForwardTabNow && !fastForwardTabPrev) {
                    fastForwardActive = !fastForwardActive;
                    lastFrameTime = nowNanos();
                }
                fastForwardTabPrev = fastForwardTabNow;
                double effectiveSpeed = (args.fastForwardSpeed > 0.0 && fastForwardActive) ? args.fastForwardSpeed : args.speedMultiplier;
                uint64_t targetFrameTime = 1000000000 / (effectiveGameSpeed * effectiveSpeed);
                uint64_t nextFrameTime = lastFrameTime + targetFrameTime;
                platformSleepUntil(nextFrameTime);
            }
            lastFrameTime = nowNanos();

            // Randomize can occur anywhere in the full frame iteration: Step,
            // Draw, room-transition creation events, or pending-room handling.
            // Attribute all entropy through the end of the iteration to the
            // frame that the sim just executed, rather than only to Runner_step.
            TimeRecording_finishFrame(globalTimeRecording, runner);

            // P1b spike: the canonical post-full-frame boundary. This is
            // deliberately BEFORE save-state control flush/request/wait below:
            // spec §2 defines that boundary as the first quiescent inter-frame
            // point. frameCount has already been incremented by the completed
            // Runner_step, so N here means frame N has finished. The writer
            // hard-asserts quiescence before serializing any bytes.
            if (args.spikeGraphDumpPath != nullptr && args.spikeGraphDumpFrame >= 0 &&
                !spikeGraphDumpCompleted && runner->frameCount == args.spikeGraphDumpFrame) {
                spikeGraphDumpCompleted = true;
                spikeGraphAssertCaptureQuiescent(runner, vm);
                spikeGraphWriteDonorSlice(runner, vm, args.spikeGraphDumpPath);
            }
            if (shouldStep && !restoreFastForwardActive && pendingSaveStateOperation == SAVE_STATE_OPERATION_NONE) {
                repeat(testControlRequestCount, requestIndex) {
                    if (testControlBoundaries[requestIndex] == inputFrameCount) {
                        // This is deliberately a direct control-plane trigger,
                        // not a keyboard/playback injection. It uses the same
                        // exact-frame flush/request/wait path as F9-F11 while
                        // keeping meta keys out of recorded provenance.
                        pendingSaveStateOperation = testControlOperations[requestIndex];
                        break;
                    }
                }
            }
            if (pendingSaveStateOperation != SAVE_STATE_OPERATION_NONE) {
                if (!saveStateHandlePendingOperation(
                        runner, &args, pendingSaveStateOperation, inputFrameCount,
                        &lastFrameStartTime, &lastFrameTime)) {
                    shouldWindowClose = true;
                }
            }

            if (args.testOracleFreezeAtFrame > 0 && runner->frameCount >= args.testOracleFreezeAtFrame) {
                logInfo("Oracle freeze at frame %d; process is parked without further game steps\n", runner->frameCount);
                while (true) {
                    platformSleepUntil(nowNanos() + 1000000ULL);
                }
            }
        }

        free(testControlOperations);
        free(testControlBoundaries);

        saveInputRecording();

        // Snapshot any pending game_change request before we tear the runner down
        char* nextWorkingDirectory = runner->pendingWorkingDirectory;
        char* nextLaunchParameters = runner->pendingLaunchParameters;
        runner->pendingWorkingDirectory = nullptr;
        runner->pendingLaunchParameters = nullptr;

        // Cleanup
        runner->audioSystem->vtable->destroy(runner->audioSystem);
        runner->audioSystem = nullptr;
        renderer->vtable->destroy(renderer);

        // Keep the window + GL context alive across game_change so we don't spawn a new window
        if (actuallyShuttingDown) {
            platformExit();
            platformInitialized = false;
        }

        Runner_free(runner);
        OverlayFileSystem_destroy(overlayFs);
#ifdef ENABLE_VM_OPCODE_PROFILER
        VM_printOpcodeProfilerReport(vm);
#endif
        VM_free(vm);
        DataWin_free(dataWin);
        PreProcessedStuff_free();

        if (actuallyShuttingDown) {
            free(currentDataWinPath);
            repeat(arrlen(currentGameArgs), i) {
                free(currentGameArgs[i]);
            }
            arrfree(currentGameArgs);
            logInfo("Bye! :3\n");
#ifdef _WIN32
            timeEndPeriod(1);
#endif
            return 0;
        }

        // game_change was called, so we need to restart the runner with the new data.win and launch parameters
        bool macosGameChange = (args.osType == OS_MACOSX);
        char* dataWinFilename = nullptr;

        if (nextWorkingDirectory != nullptr && nextLaunchParameters != nullptr) {
            char** newArguments = nullptr;
            newArguments = extractRunnerArguments(nextLaunchParameters);

            // Extract the data.win filename from "-game <file>" inside the new launch parameters
            if (!macosGameChange) {
                // After extraction, we now need to figure out where is the "-game" argument
                size_t length = arrlen(newArguments);
                repeat(length, i) {
                    if (strcmp(newArguments[i], "-game") == 0) {
                        // So we already know that the data.win file will be the NEXT one
                        if (length - 1 == i)
                            break; // Where's the value?? Bailing...

                        dataWinFilename = safeStrdup(newArguments[i + 1]);
                        break;
                    }
                }
            }

            // For some reason in the official runner, this value is just hardcoded to be game.ios.
            if (macosGameChange) {
                dataWinFilename = safeStrdup("game.ios");
            }

            if (dataWinFilename == nullptr) {
                logError("Runner: Launch parameters '%s' did not contain a '-game <file>' entry! Shutting down...\n", nextLaunchParameters);
                free(nextWorkingDirectory);
                free(nextLaunchParameters);
                free(currentDataWinPath);
                repeat(arrlen(newArguments), i) {
                    free(newArguments[i]);
                }
                arrfree(newArguments);
                {
                repeat(arrlen(currentGameArgs), i) {
                    free(currentGameArgs[i]);
                }
                }
                arrfree(currentGameArgs);
                return 1;
            }

            char* newPath = buildGameChangeTargetPath(currentDataWinPath, nextWorkingDirectory, dataWinFilename);
            if (newPath == nullptr) {
                logError("Runner: Failed to build target path for game_change! Shutting down...\n");
                free(nextWorkingDirectory);
                free(nextLaunchParameters);
                free(currentDataWinPath);
                repeat(arrlen(newArguments), i) {
                    free(newArguments[i]);
                }
                arrfree(newArguments);
                repeat(arrlen(currentGameArgs), j) {
                    free(currentGameArgs[j]);
                }
                arrfree(currentGameArgs);
                return 1;
            }

            free(currentDataWinPath);
            currentDataWinPath = newPath;
            args.dataWinPath = currentDataWinPath;

            // Rebuild the gameArgs
            // First, we'll remove ALL args except the first one (which is the argv[0])
            while (arrlen(currentGameArgs) > 1) {
                free(currentGameArgs[1]);
                arrdel(currentGameArgs, 1);
            }

            if (macosGameChange) {
                arrput(currentGameArgs, safeStrdup("-game"));
                arrput(currentGameArgs, safeStrdup(currentDataWinPath));
            } else {
                repeat(arrlen(newArguments), i) {
                    arrput(currentGameArgs, safeStrdup(newArguments[i]));
                }
            }

            free(dataWinFilename);
            free(nextWorkingDirectory);
            free(nextLaunchParameters);
            repeat(arrlen(newArguments), i) {
                free(newArguments[i]);
            }
            arrfree(newArguments);
        }
    }
}

void freeCommandLineArgs(CommandLineArgs* args) {
#ifdef ENABLE_SCREENSHOTS
    hmfree(args->screenshotFrames);
    hmfree(args->screenshotSurfacesFrames);
#endif
    hmfree(args->dumpFrames);
    hmfree(args->dumpJsonFrames);
#ifdef ENABLE_VM_TRACING
    shfree(args->varReadsToBeTraced);
    shfree(args->varWritesToBeTraced);
    shfree(args->functionCallsToBeTraced);
    shfree(args->alarmsToBeTraced);
    shfree(args->instanceLifecyclesToBeTraced);
    shfree(args->eventsToBeTraced);
    shfree(args->collisionsToBeTraced);
    shfree(args->opcodesToBeTraced);
    shfree(args->stackToBeTraced);
    shfree(args->tilesToBeTraced);
#endif
    shfree(args->disassemble);
    repeat(arrlen(args->testSaveStateControlRequests), i) free(args->testSaveStateControlRequests[i]);
    arrfree(args->testSaveStateControlRequests);
    repeat(arrlen(args->gameArgs), i) free(args->gameArgs[i]);
    arrfree(args->gameArgs);
}
