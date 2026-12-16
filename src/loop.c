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
#include "snapshot/capture_semantic.h"
#include "snapshot/capture_render.h"
#include "snapshot/capture_surfaces.h"
#include "snapshot/capture_audio.h"
#include "snapshot/sha256.h"
#include "snapshot/install.h"
#include "snapshot/teardown.h"
#include "snapshot/failure_report.h"
#if ENABLE_P1B_SPIKES
#include "snapshot/spike_cli.h"
#endif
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
// Scan a printf-style filename pattern for supported integer conversions.
// Returns -1 for malformed/unsafe conversions and otherwise the number of
// %d/%i conversions. Width forms such as %03d remain supported; '*' and
// length modifiers are rejected because their argument arity/types do not
// match the generation/frame pair supplied here.
static int32_t saveStateScanIntConversions(const char* pattern) {
    if (pattern == nullptr) return -1;
    int32_t conversions = 0;
    for (const char* cursor = pattern; *cursor != '\0'; cursor++) {
        if (*cursor != '%') continue;
        cursor++;
        if (*cursor == '\0') return -1;
        if (*cursor == '%') continue;
        while (*cursor == '-' || *cursor == '+' || *cursor == '0' ||
               *cursor == ' ' || *cursor == '#') {
            cursor++;
        }
        if (*cursor == '*') return -1;
        while (*cursor >= '0' && *cursor <= '9')
            cursor++;
        if (*cursor == '.') {
            cursor++;
            if (*cursor == '*') return -1;
            while (*cursor >= '0' && *cursor <= '9')
                cursor++;
        }
        if (*cursor == 'h' || *cursor == 'l' || *cursor == 'j' ||
            *cursor == 'z' || *cursor == 't' || *cursor == 'L') {
            return -1;
        }
        if (*cursor != 'd' && *cursor != 'i') return -1;
        conversions++;
    }
    return conversions;
}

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

static void captureScreenshot(GLuint fbo, const char* filenamePattern, int generation, int frameNumber, int width, int height, bool flipY) {
    if (filenamePattern == nullptr) {
        logWarn("Screenshot capture requested without a filename pattern\n");
        return;
    }

    int32_t conversions = saveStateScanIntConversions(filenamePattern);
    if (conversions < 0 || conversions > 2) {
        logWarn("Screenshot filename pattern '%s' has unsupported conversions\n", filenamePattern);
        return;
    }

    char filename[512];
    int written;
    if (conversions == 2) {
        written = snprintf(filename, sizeof(filename), filenamePattern, generation, frameNumber);
    } else if (conversions == 1) {
        written = snprintf(filename, sizeof(filename), filenamePattern, frameNumber);
    } else {
        written = snprintf(filename, sizeof(filename), filenamePattern);
    }
    if (written < 0 || (size_t)written >= sizeof(filename)) {
        logWarn("Screenshot filename pattern '%s' expanded beyond %zu bytes\n",
            filenamePattern, sizeof(filename));
        return;
    }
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
    // v2 semantic protocol ops. They share the queue/drain mechanics with the
    // legacy scalar ops but drive the six-step restore handshake instead of
    // the single request/response exchange.
    SAVE_STATE_OPERATION_SNAPSHOT = 4,
    SAVE_STATE_OPERATION_LOAD = 5,
    SAVE_STATE_OPERATION_SELECT = 6,
    SAVE_STATE_OPERATION_AUTOSAVE = 7,
    // Harness-only meta operation. It is accepted only through
    // --test-save-state-control-request and is never written to the controller
    // plane: pause@N gives headless tests a real paused frame boundary without
    // pretending that playback-injected key edges can reach the pre-step debug
    // key check.
    SAVE_STATE_OPERATION_TEST_PAUSE = 8,
} SaveStateOperation;

// One queued control-plane operation for a single loop iteration. The slot is
// the optional op[:slot]@boundary parameter (empty when unslotted); the
// test-control index keys the consumed[] one-shot array (-1 for input-sourced
// ops, which are inherently one-shot physical events).
typedef struct {
    SaveStateOperation operation;
    char slot[64];
    int32_t testControlIndex;
} SaveStatePendingOp;

typedef enum {
    SAVE_STATE_RESPONSE_OK = 0,
    SAVE_STATE_RESPONSE_ERROR = 1,
    SAVE_STATE_RESPONSE_TIMEOUT = 2,
    SAVE_STATE_RESPONSE_CLOSED = 3,
} SaveStateResponseResult;

#define SAVE_STATE_CONTROL_TIMEOUT_MS 30000

// D3 latency evidence is opt-in so production control-plane operation logs
// stay unchanged unless the measurement harness explicitly asks for it.
static bool saveStateTimingEnabled(void) {
    const char* value = getenv("VS_SAVE_STATE_TIMING");
    return value != nullptr && value[0] != '\0' && strcmp(value, "0") != 0;
}

static int saveStateRequestSequence = 0;
// Test-only countdown for the bounded injected recording-flush fault. Zero in
// CommandLineArgs.testFailSaveStateFlushMaxFailures means uncapped/persistent;
// otherwise the first injected fault initializes this countdown from the cap
// and each exact injected-failure site decrements it until the fault disarms.
static int32_t saveStateInjectedFlushFailuresRemaining = -1;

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

// Write the semantic cold-start boot contract atomically. This file is the
// controller's only positive proof that teardown+install commit and both
// checkpoint recording reloads completed; process spawn alone proves neither.
static bool saveStateWriteSemanticColdStartReady(const char* path, int32_t frameCount, const char* snapshotPath) {
    size_t tempLength = strlen(path) + strlen(".tmp") + 1;
    char* tempPath = (char*) safeMalloc(tempLength);
    snprintf(tempPath, tempLength, "%s.tmp", path);

    FILE* file = fopen(tempPath, "wb");
    bool ok = file != nullptr;
    if (ok) {
        fputs("{\"version\":1,\"evidence\":", file);
        saveStateWriteJsonString(file, "semantic-install-and-recording-reload");
        fprintf(file, ",\"frame_count\":%d,\"snapshot\":", (int) frameCount);
        saveStateWriteJsonString(file, snapshotPath);
        fputs("}\n", file);
        if (fclose(file) != 0) ok = false;
    }
    if (ok && rename(tempPath, path) != 0) {
        remove(path);
        ok = rename(tempPath, path) == 0;
    }
    if (!ok) remove(tempPath);
    free(tempPath);
    return ok;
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

static bool saveStateValidateRecordingSegmentInvariant(int32_t boundaryFrame) {
    if (globalInputRecording == nullptr || globalTimeRecording == nullptr) return false;
    int32_t inputLength = (int32_t) arrlen(globalInputRecording->recordedFrames);
    int32_t timeLength = (int32_t) arrlen(globalTimeRecording->recordedFrames);
    int64_t inputEnd = (int64_t) globalInputRecording->recordingSegmentStartFrame + inputLength;
    int64_t timeEnd = (int64_t) globalTimeRecording->recordingSegmentStartFrame + timeLength;
    if (inputEnd != (int64_t) boundaryFrame || timeEnd != (int64_t) boundaryFrame) {
        logError("SaveState: recording segment invariant failed at boundary %d "
            "(input [%d,%d), time [%d,%d)); refusing request publication\n",
            (int) boundaryFrame,
            (int) globalInputRecording->recordingSegmentStartFrame, (int) inputEnd,
            (int) globalTimeRecording->recordingSegmentStartFrame, (int) timeEnd);
        return false;
    }
    return true;
}

// The controller has durably accepted the flushed segment when response.ok
// arrives. Only then may the mutable recorder drop it: rejection/timeout keeps
// the same growing segment so a later accepted boundary still forms one
// contiguous immutable chain.
static bool saveStateCutRecordingsAtAcceptedBoundary(const CommandLineArgs* args,
    const char* operationName, int32_t boundaryFrame) {
    int32_t inputBefore = (int32_t) arrlen(globalInputRecording->recordedFrames);
    int32_t timeBefore = (int32_t) arrlen(globalTimeRecording->recordedFrames);
    int64_t inputOwnedBefore = globalInputRecording->leakCheckOutstandingFrames;
    int64_t timeOwnedBefore = globalTimeRecording->leakCheckOutstandingFrames;
    size_t rssBefore = args->testSaveStateMemoryLog ? get_used_memory() : 0;
    bool inputOk = InputRecording_beginNewSegment(globalInputRecording, boundaryFrame);
    bool timeOk = TimeRecording_beginNewSegment(globalTimeRecording, boundaryFrame);
    int32_t inputAfter = (int32_t) arrlen(globalInputRecording->recordedFrames);
    int32_t timeAfter = (int32_t) arrlen(globalTimeRecording->recordedFrames);
    int64_t inputOwnedAfter = globalInputRecording->leakCheckOutstandingFrames;
    int64_t timeOwnedAfter = globalTimeRecording->leakCheckOutstandingFrames;
    size_t rssAfter = args->testSaveStateMemoryLog ? get_used_memory() : 0;
    if (args->testSaveStateMemoryLog) {
        logInfo("SaveState: memory-evidence boundary %d %s input frames %d->%d time frames %d->%d input owned %lld->%lld time owned %lld->%lld rss bytes %zu->%zu\n",
            (int) boundaryFrame, operationName,
            (int) inputBefore, (int) inputAfter,
            (int) timeBefore, (int) timeAfter,
            (long long) inputOwnedBefore, (long long) inputOwnedAfter,
            (long long) timeOwnedBefore, (long long) timeOwnedAfter,
            rssBefore, rssAfter);
    }
    if (!inputOk || !timeOk) {
        logError("SaveState: accepted %s boundary %d could not cut both recording segments\n",
            operationName, (int) boundaryFrame);
        return false;
    }
    // The controller has already hardened the copied segment. Truncate the
    // mutable workspace to the now-empty current segment so live/ never
    // masquerades as either an immutable checkpoint artifact or an abandoned
    // pre-restore branch tail.
    if (!InputRecording_save(globalInputRecording) || !TimeRecording_save(globalTimeRecording)) {
        logError("SaveState: accepted %s boundary %d cut memory but failed to persist the empty current segment\n",
            operationName, (int) boundaryFrame);
        return false;
    }
    return true;
}

static bool saveStatePersistCurrentEmptySegment(const char* operationName, int32_t boundaryFrame) {
    if (globalInputRecording == nullptr || globalTimeRecording == nullptr ||
        (int32_t) arrlen(globalInputRecording->recordedFrames) != 0 ||
        (int32_t) arrlen(globalTimeRecording->recordedFrames) != 0 ||
        globalInputRecording->recordingSegmentStartFrame != boundaryFrame ||
        globalTimeRecording->recordingSegmentStartFrame != boundaryFrame) {
        logError("SaveState: accepted %s boundary %d does not have an empty current recording segment\n",
            operationName, (int) boundaryFrame);
        return false;
    }
    if (!InputRecording_save(globalInputRecording) || !TimeRecording_save(globalTimeRecording)) {
        logError("SaveState: accepted %s boundary %d failed to persist the empty current recording segment\n",
            operationName, (int) boundaryFrame);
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
    const char* requestId, const char* operation, int32_t expectedVersion) {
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
            matches = version != nullptr && JsonReader_isNumber(version) && JsonReader_getInt(version) == expectedVersion &&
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
    int32_t timeoutMs, const char* requestId, const char* operation, int32_t protocolVersion) {
    uint64_t timeoutNs = (uint64_t) timeoutMs * 1000000ULL;
    uint64_t deadline = nowNanos() + timeoutNs;
    while (nowNanos() < deadline) {
        if (saveStateControlMessageMatches(controlDir, "response.ok", requestId, operation, protocolVersion)) {
            saveStateRemoveControlFile(controlDir, "response.ok");
            return SAVE_STATE_RESPONSE_OK;
        }
        if (saveStateControlMessageMatches(controlDir, "response.error", requestId, operation, protocolVersion)) {
            saveStateRemoveControlFile(controlDir, "response.error");
            return SAVE_STATE_RESPONSE_ERROR;
        }
        if (saveStateControlMessageMatches(controlDir, "response.heartbeat", requestId, operation, protocolVersion)) {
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

    SaveStateResponseResult result = saveStateWaitForResponse(runner, controlDir, SAVE_STATE_CONTROL_TIMEOUT_MS, requestId, operationName, 1);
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

// ====[ v2 semantic control plane ]====
//
// Everything below is gated on args->saveStateProtocolVersion == 2. The v1
// lane above is byte-identical to its pre-v2 behavior; the two protocols
// never mix inside one request generation.

typedef enum {
    SAVE_STATE_V2_FILE_FOUND = 0,
    SAVE_STATE_V2_FILE_ABORTED = 1,
    SAVE_STATE_V2_FILE_TIMEOUT = 2,
    SAVE_STATE_V2_FILE_CLOSED = 3,
} SaveStateV2FileWait;

typedef enum {
    SAVE_STATE_V2_CONTINUE = 0,
    SAVE_STATE_V2_CLOSED = 1,
    SAVE_STATE_V2_COMMITTED = 2,
    // The controller answered response.ok for a non-load operation.
    SAVE_STATE_V2_ACCEPTED = 3,
    // The operation never reached request publication (for example a local
    // recording-flush or staging/write failure), so no controller decision
    // exists yet.
    SAVE_STATE_V2_NOT_STARTED = 4,
    // The restore committed, but the final response wait also consumed a
    // window-close request. The commit still truncates the boundary even
    // though the loop must exit.
    SAVE_STATE_V2_COMMITTED_CLOSED = 5,
} SaveStateV2Outcome;

// Generation counter for post-restore artifact indexing. Generation 0 is the
// boot continuation; every successful in-process semantic commit increments
// it, so generation-indexed dump artifacts cannot overwrite the prior
// generation's evidence for the same frame number.
static int32_t saveStateGeneration = 0;

static bool saveStateMkdirs(const char* path) {
    char copy[1024];
    size_t length = strlen(path);
    if (length == 0 || length >= sizeof(copy)) return false;
    memcpy(copy, path, length + 1);
    for (char* cursor = copy + 1; *cursor != '\0'; cursor++) {
        if (*cursor == '/') {
            *cursor = '\0';
#ifdef _WIN32
            _mkdir(copy);
#else
            mkdir(copy, 0755);
#endif
            *cursor = '/';
        }
    }
#ifdef _WIN32
    if (_mkdir(copy) == 0) return true;
#else
    if (mkdir(copy, 0755) == 0) return true;
#endif
    struct stat statResult;
    return stat(path, &statResult) == 0 && (statResult.st_mode & S_IFMT) == S_IFDIR;
}

// Create every parent directory of one artifact file path without turning
// the leaf filename itself into a directory.
static bool saveStateMkdirsForFile(const char* path) {
    char copy[1024];
    size_t length = strlen(path);
    if (length == 0 || length >= sizeof(copy)) return false;
    memcpy(copy, path, length + 1);
    char* slash = strrchr(copy, '/');
    if (slash == nullptr) return true;
    *slash = '\0';
    if (copy[0] == '\0') return true;
    return saveStateMkdirs(copy);
}

// VS_SHADER_TRACE is an opt-in diagnostic evidence lane. Unset, empty, or "0"
// disables it completely; "1" selects shader-trace.jsonl in the process cwd,
// and any other value is the exact output path. The file is truncated once per
// engine process and every frame record is flushed immediately because oracle
// lanes intentionally park the process in-process at their terminal frame.
static FILE* shaderTraceOpenFromEnvironment(void) {
    const char* spec = getenv("VS_SHADER_TRACE");
    if (spec == nullptr || spec[0] == '\0' || strcmp(spec, "0") == 0) return nullptr;
    const char* path = strcmp(spec, "1") == 0 ? "shader-trace.jsonl" : spec;
    if (!saveStateMkdirsForFile(path)) {
        logWarn("Shader trace disabled: could not create parent directories for '%s'\n", path);
        return nullptr;
    }
    FILE* file = fopen(path, "wb");
    if (file == nullptr) {
        logWarn("Shader trace disabled: could not open '%s' for writing\n", path);
        return nullptr;
    }
    logInfo("Shader trace writing per-frame activity to %s\n", path);
    return file;
}

static void shaderTraceWriteFrame(FILE* traceFile, Renderer* renderer, int32_t generation, int32_t frame) {
    if (traceFile == nullptr || renderer == nullptr || !renderer->shaderTraceEnabled) return;

    bool shaderActive = renderer->shaderTraceMask != 0 || renderer->shaderTraceOverflow;
    fprintf(traceFile, "{\"schema\":1,\"generation\":%d,\"frame\":%d,\"shader_active\":%s,\"shader_indices\":[",
        generation, frame, shaderActive ? "true" : "false");
    bool first = true;
    for (int32_t shaderIndex = 0; shaderIndex < 64; shaderIndex++) {
        if ((renderer->shaderTraceMask & (1ULL << shaderIndex)) == 0) continue;
        fprintf(traceFile, "%s%d", first ? "" : ",", shaderIndex);
        first = false;
    }
    fprintf(traceFile, "],\"shader_overflow\":%s}\n",
        renderer->shaderTraceOverflow ? "true" : "false");
    fflush(traceFile);
}

// Write one small engine-produced v2 control-plane file atomically
// (temp+rename), correlated by request id and operation.
static bool saveStateWriteV2ControlFile(const char* controlDir, const char* leaf,
    const char* requestId, const char* operation, const char* error, const char* stage) {
    char* finalPath = saveStateJoinPath(controlDir, leaf);
    size_t tempLength = strlen(finalPath) + strlen(".tmp") + 1;
    char* tempPath = (char*) safeMalloc(tempLength);
    snprintf(tempPath, tempLength, "%s.tmp", finalPath);
    FILE* file = fopen(tempPath, "wb");
    bool ok = file != nullptr;
    if (ok) {
        fputs("{\"version\":2,\"request_id\":", file);
        saveStateWriteJsonString(file, requestId);
        fputs(",\"operation\":", file);
        saveStateWriteJsonString(file, operation);
        if (error != nullptr) {
            fputs(",\"error\":", file);
            saveStateWriteJsonString(file, error);
        }
        if (stage != nullptr) {
            fputs(",\"stage\":", file);
            saveStateWriteJsonString(file, stage);
        }
        fputs("}\n", file);
        if (fclose(file) != 0) ok = false;
    }
    if (ok && rename(tempPath, finalPath) != 0) {
        remove(finalPath);
        ok = rename(tempPath, finalPath) == 0;
    }
    if (!ok) {
        remove(tempPath);
        logError("SaveState: failed to write control file '%s'\n", finalPath);
    }
    free(finalPath);
    free(tempPath);
    return ok;
}

static bool saveStateWriteRequestV2(const CommandLineArgs* args, const char* operation, const char* requestId,
    const char* slotId, int32_t frameCount, Runner* runner, const char* semanticObjectPath) {
    double virtualTimeBaseMs = Runner_osTimeMs(runner);
    if (!isfinite(virtualTimeBaseMs)) {
        logError("SaveState: refusing to write v2 %s request with non-finite time base\n", operation);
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
        fputs("{\"version\":2,\"operation\":", file);
        saveStateWriteJsonString(file, operation);
        fputs(",\"request_id\":", file);
        saveStateWriteJsonString(file, requestId);
        if (slotId != nullptr && slotId[0] != '\0') {
            fputs(",\"selected_slot\":", file);
            saveStateWriteJsonString(file, slotId);
        }
        fprintf(file, ",\"frame_count\":%d,\"runner_frame\":%d,\"virtual_time_base_ms\":%.17g,",
            (int) frameCount, (int) runner->frameCount, virtualTimeBaseMs);
        fprintf(file, "\"input_segment_start_frame\":%d,\"time_segment_start_frame\":%d,\"input_log\":",
            globalInputRecording != nullptr ? (int) globalInputRecording->recordingSegmentStartFrame : 0,
            globalTimeRecording != nullptr ? (int) globalTimeRecording->recordingSegmentStartFrame : 0);
        saveStateWriteJsonString(file, args->recordInputsPath != nullptr ? args->recordInputsPath : "");
        fputs(",\"time_log\":", file);
        saveStateWriteJsonString(file, args->timeLogPath != nullptr ? args->timeLogPath : "");
        if (semanticObjectPath != nullptr) {
            fputs(",\"semantic_object_path\":", file);
            saveStateWriteJsonString(file, semanticObjectPath);
        }
        fputs("}\n", file);
        if (fclose(file) != 0) ok = false;
    }
    if (ok && rename(tempPath, finalPath) != 0) {
        remove(finalPath);
        ok = rename(tempPath, finalPath) == 0;
    }
    if (!ok) {
        remove(tempPath);
        logError("SaveState: failed to write v2 %s control request '%s'\n", operation, finalPath);
    } else {
        logInfo("SaveState: wrote v2 %s request at input frame %d (runner frame %d)\n",
            operation, frameCount, runner->frameCount);
    }
    free(controlDir);
    free(finalPath);
    free(tempPath);
    return ok;
}

// Wait for one correlated controller-produced v2 handshake file, returning its
// contents when found. A correlated response.error aborts the wait (the
// controller rejected or cleaned up the request); response.heartbeat extends
// the liveness deadline exactly like the v1 response wait. Mismatched debris
// is consumed by the correlation helper.
static SaveStateV2FileWait saveStateWaitV2ControlFile(Runner* runner, const char* controlDir,
    const char* leaf, const char* requestId, const char* operation, int32_t timeoutMs, char** outContents) {
    if (outContents != nullptr) *outContents = nullptr;
    uint64_t timeoutNs = (uint64_t) timeoutMs * 1000000ULL;
    uint64_t deadline = nowNanos() + timeoutNs;
    while (nowNanos() < deadline) {
        char* path = saveStateJoinPath(controlDir, leaf);
        bool exists = restoreFileExists(path);
        free(path);
        if (exists && saveStateControlMessageMatches(controlDir, leaf, requestId, operation, 2)) {
            char* contentsPath = saveStateJoinPath(controlDir, leaf);
            char* contents = saveStateReadSmallFile(contentsPath);
            remove(contentsPath);
            free(contentsPath);
            if (outContents != nullptr) *outContents = contents;
            else free(contents);
            return SAVE_STATE_V2_FILE_FOUND;
        }
        if (saveStateControlMessageMatches(controlDir, "response.error", requestId, operation, 2)) {
            saveStateRemoveControlFile(controlDir, "response.error");
            return SAVE_STATE_V2_FILE_ABORTED;
        }
        if (saveStateControlMessageMatches(controlDir, "response.heartbeat", requestId, operation, 2)) {
            saveStateRemoveControlFile(controlDir, "response.heartbeat");
            deadline = nowNanos() + timeoutNs;
        }

        InputLiveStateSnapshot pumpSnapshot;
        InputLiveStateSnapshot_capture(&pumpSnapshot, runner);
        bool closeRequested = platformHandleEvents();
        InputLiveStateSnapshot_restore(&pumpSnapshot, runner);
        if (closeRequested) return SAVE_STATE_V2_FILE_CLOSED;
        platformSleepUntil(nowNanos() + 1000000ULL);
    }
    return SAVE_STATE_V2_FILE_TIMEOUT;
}

static char* saveStateJsonStringFieldCopy(JsonValue* root, const char* key) {
    if (root == nullptr || !JsonReader_isObject(root)) return nullptr;
    JsonValue* value = JsonReader_getJsonValueByKey(root, key);
    if (value == nullptr || !JsonReader_isString(value)) return nullptr;
    return safeStrdup(JsonReader_getString(value));
}

// Count integer (%d/%i) conversions in a validated printf-style file pattern.
static int32_t saveStateCountIntConversions(const char* pattern) {
    int32_t conversions = saveStateScanIntConversions(pattern);
    return conversions < 0 ? 0 : conversions;
}

// Generation-aware dump-json artifact emission. A file pattern with two
// integer conversions receives (generation, frame); the legacy single-
// conversion pattern keeps receiving (frame) so existing users are unaffected.
static void saveStateWriteDumpJsonArtifact(Runner* runner, const CommandLineArgs* args, int32_t generation) {
    // stb_ds hmget writes the probed map pointer back through its argument,
    // so the lookup runs on a mutable copy of the (stable) map pointer rather
    // than through the const args view.
    FrameSetEntry* dumpFramesProbe = (FrameSetEntry*) (void*) args->dumpJsonFrames;
    if (!hmget(dumpFramesProbe, runner->frameCount)) return;
    char* json = Runner_dumpStateJson(runner);
    if (json == nullptr) return;
    if (args->dumpJsonFilePattern != nullptr) {
        char filename[512];
        if (saveStateCountIntConversions(args->dumpJsonFilePattern) >= 2) {
            snprintf(filename, sizeof(filename), args->dumpJsonFilePattern, (int) generation, (int) runner->frameCount);
        } else {
            snprintf(filename, sizeof(filename), args->dumpJsonFilePattern, (int) runner->frameCount);
        }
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

// ====[ P1b Phase 2 post-full-frame oracle artifacts ]====
// These artifacts are emitted only after TimeRecording_finishFrame at the
// canonical quiescent boundary, never from the P1a pre-draw dump site. Their
// patterns were strictly validated in args.c as generation,frame integer
// conversions with no other percent conversion except %%.
static bool saveStateFormatPostFramePath(char* out, size_t outSize, const char* pattern, int32_t generation, int32_t frameCount) {
    int written = snprintf(out, outSize, pattern, (int) generation, (int) frameCount);
    return written >= 0 && (size_t) written < outSize;
}

static void saveStateWriteHexDigest(FILE* file, const uint8_t digest[32]) {
    for (int index = 0; index < 32; index++) fprintf(file, "%02x", digest[index]);
}

static bool saveStateWriteDigsAndSurfaceArtifacts(Runner* runner, const CommandLineArgs* args, int32_t generation, const char* digsPath) {
    CaptureInstancesError captureError = {0};
    CaptureRequest captureRequest;
    memset(&captureRequest, 0, sizeof(captureRequest));
    captureRequest.captureLane = args->headless ? "headless-replay" : "interactive";
    captureRequest.artifactProvenance = "engine post-full-frame DIGS/SURF sidecar";
    captureRequest.engineCommit = BUTTERSCOTCH_COMMIT_HASH;
    captureRequest.semanticFeatureFlags = VSSNAP_SEMANTIC_FEATURE_SURFACE_METADATA |
        VSSNAP_SEMANTIC_FEATURE_SURFACE_PIXELS | VSSNAP_SEMANTIC_FEATURE_RENDER_STATE;
    captureRequest.surfaceCallback = capture_surfaces;
    captureRequest.renderCallback = capture_render;
    // AUDI is offered only on backends carrying the complete exact-state hook
    // set: incapable lanes (noop headless) keep the pre-AUDI artifact shape so
    // regression oracle lanes stay byte-comparable, while capable lanes
    // (miniaudio, interactive or null-device) capture exact audio state.
    if (capture_audio_backend_capable(runner->audioSystem)) {
        captureRequest.semanticFeatureFlags |= VSSNAP_SEMANTIC_FEATURE_AUDIO_STATE;
        captureRequest.audioCallback = capture_audio;
    }
    captureRequest.error = &captureError;
    SemanticSnapshot* snapshot = Runner_captureSemantic(runner, &captureRequest);
    if (snapshot == nullptr) {
        logError("Post-frame DIGS capture failed at frame %d: %s\n", runner->frameCount, captureError.message);
        return false;
    }
    if (snapshot->digs == nullptr) {
        logError("Post-frame DIGS capture at frame %d produced no digest table\n", runner->frameCount);
        SemanticSnapshot_free(snapshot);
        return false;
    }
    if ((snapshot->digs->presentMask & VSSNAP_DIGS_CHANNEL_PHASE1_MASK) != VSSNAP_DIGS_CHANNEL_PHASE1_MASK) {
        logError("Post-frame DIGS capture at frame %d is missing required phase-1 DIGS channels in mask 0x%x\n",
            runner->frameCount, snapshot->digs->presentMask);
        SemanticSnapshot_free(snapshot);
        return false;
    }

    saveStateMkdirsForFile(digsPath);
    FILE* digsFile = fopen(digsPath, "wb");
    if (digsFile == nullptr) {
        logError("Could not write post-frame DIGS sidecar '%s'\n", digsPath);
        SemanticSnapshot_free(snapshot);
        return false;
    }
    // Emit exactly the channels whose presentMask bit is set, keyed by the
    // canonical channel-name table shared with the snapdump JSON renderer.
    // The pixel era adds channel 13, so hardcoding the 13 phase-1 names here
    // would silently drop the SURF digest the semantic comparator reads.
    int lastChannel = -1;
    for (int channel = 0; channel < (int) VSSNAP_DIGS_CHANNEL_COUNT; channel++) {
        if ((snapshot->digs->presentMask & (UINT32_C(1) << channel)) != 0) lastChannel = channel;
    }
    fprintf(digsFile, "{\n  \"schema\": \"vssnap-digs-sidecar-v1\",\n  \"artifact\": \"digs\",\n");
    fprintf(digsFile, "  \"generation\": %d,\n  \"frame\": %d,\n  \"semantic_feature_flags\": %llu,\n  \"present_mask\": \"0x%08x\",\n  \"digests\": {\n",
        (int) generation, runner->frameCount, (unsigned long long) snapshot->meta.semanticFeatureFlags, snapshot->digs->presentMask);
    for (int channel = 0; channel < (int) VSSNAP_DIGS_CHANNEL_COUNT; channel++) {
        if ((snapshot->digs->presentMask & (UINT32_C(1) << channel)) == 0) continue;
        fprintf(digsFile, "    \"%s\": \"", vssnap_digs_channel_name((uint32_t) channel));
        saveStateWriteHexDigest(digsFile, snapshot->digs->digests[channel]);
        fprintf(digsFile, "\"%s\n", channel == lastChannel ? "" : ",");
    }
    fprintf(digsFile, "  }\n}\n");
    fclose(digsFile);

    char surfacePath[512];
    size_t digsLength = strlen(digsPath);
    const char* jsonSuffix = ".json";
    size_t jsonSuffixLength = strlen(jsonSuffix);
    if (digsLength >= jsonSuffixLength && strcmp(digsPath + digsLength - jsonSuffixLength, jsonSuffix) == 0) {
        size_t prefixLength = digsLength - jsonSuffixLength;
        if (prefixLength + strlen(".surf.json") + 1 > sizeof(surfacePath)) {
            logError("Post-frame surface sidecar path is too long for '%s'\n", digsPath);
            SemanticSnapshot_free(snapshot);
            return false;
        }
        memcpy(surfacePath, digsPath, prefixLength);
        strcpy(surfacePath + prefixLength, ".surf.json");
    } else {
        if (digsLength + strlen(".surf.json") + 1 > sizeof(surfacePath)) {
            logError("Post-frame surface sidecar path is too long for '%s'\n", digsPath);
            SemanticSnapshot_free(snapshot);
            return false;
        }
        memcpy(surfacePath, digsPath, digsLength);
        strcpy(surfacePath + digsLength, ".surf.json");
    }
    saveStateMkdirsForFile(surfacePath);
    FILE* surfaceFile = fopen(surfacePath, "wb");
    if (surfaceFile == nullptr) {
        logError("Could not write post-frame surface sidecar '%s'\n", surfacePath);
        SemanticSnapshot_free(snapshot);
        return false;
    }
    VssnapSurf* surf = snapshot->surf;
    fprintf(surfaceFile, "{\n  \"schema\": \"vssnap-surface-projection-v1\",\n  \"artifact\": \"surface\",\n");
    fprintf(surfaceFile, "  \"generation\": %d,\n  \"frame\": %d,\n  \"application_surface_id\": %d,\n  \"slots\": [\n",
        (int) generation, runner->frameCount, surf != nullptr ? surf->applicationSurfaceId : -1);
    uint32_t slotCount = surf != nullptr ? surf->slotCount : 0;
    for (uint32_t slot = 0; slot < slotCount; slot++) {
        VssnapSurfSlot* entry = &surf->slots[slot];
        fprintf(surfaceFile,
            "    {\"slot\": %u, \"surface_id\": %u, \"width\": %u, \"height\": %u, \"present\": %s, \"tombstone\": %s",
            slot, entry->surfaceId, entry->width, entry->height,
            entry->present ? "true" : "false", entry->present ? "false" : "true");
        // Live slots carry their pixel hash as oracle evidence: the semantic
        // comparator diffs slots exactly across generations, so a restore that
        // diverges by even one pixel fails the surface projection comparison.
        if (entry->present) {
            fprintf(surfaceFile, ", \"has_pixels\": %s", entry->hasPixels ? "true" : "false");
            if (entry->hasPixels && entry->pixels != nullptr) {
                uint8_t pixelDigest[32];
                sha256(entry->pixels, (size_t) entry->pixelPayloadLength, pixelDigest);
                fprintf(surfaceFile, ", \"pixel_sha256\": \"");
                saveStateWriteHexDigest(surfaceFile, pixelDigest);
                fprintf(surfaceFile, "\"");
            }
        }
        fprintf(surfaceFile, "}%s\n", slot + 1 == slotCount ? "" : ",");
    }
    fprintf(surfaceFile, "  ]\n}\n");
    fclose(surfaceFile);
    SemanticSnapshot_free(snapshot);
    return true;
}

// ====[ Oracle dump canonical self-variable layout ]====
// Runner_dumpStateJson iterates instance/global selfVars hashmaps in capacity
// order, so its text bytes depend on the open-addressing layout, which in turn
// depends on the full insertion history. The semantic capture sorts keys
// ascending into the wire and the decoder reinserts them in that ascending
// order into a naturally-grown table; a post-restore generation therefore
// carries a different layout than the uninterrupted generation whose tables
// grew in gameplay insertion order. The oracle comparison contract requires
// raw byte equality across generations, so the emission helper rebuilds every
// dumped table in-place by reinserting its entries in ascending key order
// into a naturally-grown table first. That replicates the decode-time
// insertion sequence exactly, making the dump bytes canonical in both
// generations. The rebuild is semantically transparent: the hashmap contract
// is key-to-value lookup only, entry values are moved (never freed or
// duplicated), and both generations receive the identical treatment.
static int saveStateCompareSelfVarKeysAscending(const void* lhs, const void* rhs) {
    int32_t a = ((const IntRValueEntry*) lhs)->key;
    int32_t b = ((const IntRValueEntry*) rhs)->key;
    return (a > b) - (a < b);
}

static void saveStateCanonicalizeSelfVarLayout(IntRValueHashMap* map) {
    if (map->entries == nullptr || map->count == 0) return;
    uint32_t count = map->count;
    IntRValueEntry* extracted = (IntRValueEntry*) safeMalloc(count * sizeof(IntRValueEntry));
    uint32_t outIndex = 0;
    for (uint32_t slot = 0; slot < map->capacity; slot++) {
        if (map->entries[slot].key != INT_RVALUE_HASHMAP_EMPTY_KEY) {
            extracted[outIndex++] = map->entries[slot];
        }
    }
    requireMessage(outIndex == count, "saveStateCanonicalizeSelfVarLayout: entry count mismatch during extraction");
    qsort(extracted, count, sizeof(IntRValueEntry), saveStateCompareSelfVarKeysAscending);
    // Reset to the zero-capacity fresh-table state without freeing the values;
    // ownership of each RValue moved into `extracted` with the struct copy.
    free(map->entries);
    map->entries = nullptr;
    map->capacity = 0;
    map->mask = 0;
    map->count = 0;
    for (uint32_t i = 0; i < count; i++) {
        RValue* valueSlot = IntRValueHashMap_getOrInsertUndefined(map, extracted[i].key);
        *valueSlot = extracted[i].value;
    }
    free(extracted);
}

static void saveStateCanonicalizeDumpTables(Runner* runner) {
    if (runner->vmContext != nullptr && runner->vmContext->globalScopeInstance != nullptr) {
        saveStateCanonicalizeSelfVarLayout(&runner->vmContext->globalScopeInstance->selfVars);
    }
    repeat(arrlen(runner->instances), i) {
        Instance* inst = runner->instances[i];
        if (inst != nullptr) {
            saveStateCanonicalizeSelfVarLayout(&inst->selfVars);
        }
    }
}

static void saveStateWritePostFrameArtifacts(Runner* runner, const CommandLineArgs* args, int32_t generation) {
    FrameSetEntry* postFramesProbe = (FrameSetEntry*) (void*) args->dumpPostFrameJsonFrames;
    if (!hmget(postFramesProbe, runner->frameCount)) return;

    bool hasStatePath = args->dumpPostFrameJsonFilePattern != nullptr;
    char statePath[512];
    if (hasStatePath && !saveStateFormatPostFramePath(statePath, sizeof(statePath), args->dumpPostFrameJsonFilePattern, generation, runner->frameCount)) {
        logError("Post-frame state path is too long for pattern '%s'\n", args->dumpPostFrameJsonFilePattern);
        exit(1);
    }
    saveStateCanonicalizeDumpTables(runner);
    char* json = Runner_dumpStateJson(runner);
    if (json == nullptr) {
        logError("Post-frame state dump failed at frame %d\n", runner->frameCount);
        exit(1);
    }
    if (hasStatePath) {
        saveStateMkdirsForFile(statePath);
        FILE* stateFile = fopen(statePath, "wb");
        if (stateFile == nullptr || fwrite(json, 1, strlen(json), stateFile) != strlen(json)) {
            logError("Could not write post-frame state dump '%s'\n", statePath);
            if (stateFile != nullptr) fclose(stateFile);
            free(json);
            exit(1);
        }
        fputc('\n', stateFile);
        fclose(stateFile);
    } else {
        logInfo("%s\n", json);
    }
    free(json);

    if (args->dumpPostFrameDigsFilePattern != nullptr) {
        char digsPath[512];
        if (!saveStateFormatPostFramePath(digsPath, sizeof(digsPath), args->dumpPostFrameDigsFilePattern, generation, runner->frameCount)) {
            logError("Post-frame DIGS path is too long for pattern '%s'\n", args->dumpPostFrameDigsFilePattern);
            exit(1);
        }
        if (!saveStateWriteDigsAndSurfaceArtifacts(runner, args, generation, digsPath)) exit(1);
    }
    logInfo("Post-frame artifacts written at frame %d (generation %d)\n", runner->frameCount, (int) generation);
}

// ====[ v2 semantic restore input neutralization ]====
// A semantic restore materializes the snapshot's serialized input surface
// wholesale, including keys/buttons the snapshot reports as held. The host
// never saw those key-down events, so it will never generate the matching
// key-up events: without correction every snapshot-held key would stay
// synthetically stuck forever. The held set is captured FROM THE SERIALIZED
// INPT STATE at commit time (never the dirty pre-restore live arrays) and the
// transition runs exactly once on the first stepped frame entering unrecorded
// live control: neutralize before the live pump, let the pump re-add physical
// input, then emit truthful release edges for snapshot-held inputs that did
// not come back.
static bool pendingSemanticInputNeutralization = false;
static bool semanticNeutralizeKeyWasDown[GML_KEY_COUNT];
static bool semanticNeutralizeMouseButtonWasDown[GML_MOUSE_BUTTON_COUNT];
static bool semanticNeutralizeGamepadButtonWasDown[MAX_GAMEPADS][GP_BUTTON_COUNT];

static void semanticArmInputNeutralization(const VssnapInpt* inpt) {
    memset(semanticNeutralizeKeyWasDown, 0, sizeof(semanticNeutralizeKeyWasDown));
    memset(semanticNeutralizeMouseButtonWasDown, 0, sizeof(semanticNeutralizeMouseButtonWasDown));
    memset(semanticNeutralizeGamepadButtonWasDown, 0, sizeof(semanticNeutralizeGamepadButtonWasDown));
    if (inpt != nullptr) {
        repeat(GML_KEY_COUNT, key) {
            semanticNeutralizeKeyWasDown[key] = inpt->keyboard.keyDown[key] != 0;
        }
        repeat(GML_MOUSE_BUTTON_COUNT, button) {
            semanticNeutralizeMouseButtonWasDown[button] = inpt->mouse.buttonDown[button] != 0;
        }
        repeat(MAX_GAMEPADS, slotIndex) {
            repeat(GP_BUTTON_COUNT, button) {
                semanticNeutralizeGamepadButtonWasDown[slotIndex][button] =
                    inpt->gamepads[slotIndex].buttonDown[button] != 0;
            }
        }
    }
    pendingSemanticInputNeutralization = true;
}

// Rebuild the deterministic oracle lane's virtual audio control table from
// the semantic AUDI rows that were just restored. AUDI is the authoritative
// serialization of voice state; the checkpoint time log is only the legacy
// fallback for artifacts captured before AUDI existed.
static void semanticRebuildVirtualAudioFromAudi(Runner* runner, const VssnapAudi* audi) {
    if (runner == nullptr || audi == nullptr) return;
    arrfree(runner->virtualAudioPositions);
    runner->virtualAudioPositions = nullptr;
    for (uint32_t voiceIndex = 0; voiceIndex < audi->voiceCount; voiceIndex++) {
        const VssnapAudiVoice* voice = &audi->voices[voiceIndex];
        AudioTrackPosition position = {
            .instanceId = voice->instanceId,
            .soundIndex = voice->soundIndex,
            .positionSeconds = voice->positionSeconds,
            .playing = voice->playing != 0,
            .looping = voice->looping != 0,
            .gain = voice->gain,
            .pitch = voice->pitch,
            .fadeStartGain = voice->fadeStartGain,
            .fadeTargetGain = voice->fadeTargetGain,
            .fadeTimeRemainingSeconds = voice->fadeTimeRemainingSeconds,
            .fadeTotalTimeSeconds = voice->fadeTotalTimeSeconds,
        };
        arrput(runner->virtualAudioPositions, position);
    }
    runner->virtualAudioPositionsActive = true;
}

// Run the REAL engine capture path into the request-scoped staging object.
// The artifact is produced by Runner_captureSemantic + vssnap_write_semantic
// (whose temp+rename commit is atomic) so interactive snapshots never bypass
// the engine capture path and the controller's commit gate validates exactly
// the bytes the engine produced.
static bool saveStateCaptureSemanticIntoStaging(Runner* runner, const CommandLineArgs* args, const char* stagingPath) {
    CaptureInstancesError captureError = {0};
    CaptureRequest captureRequest;
    memset(&captureRequest, 0, sizeof(captureRequest));
    captureRequest.captureLane = args->headless ? "headless-replay" : "interactive";
    captureRequest.artifactProvenance = "engine v2 save-state control boundary";
    captureRequest.engineCommit = BUTTERSCOTCH_COMMIT_HASH;
    // The v2 capture lane emits the pixel-bearing SURF chunk (bits 0+1) and
    // the RNDR render-state chunk (bit 2) so a restore reproduces visible
    // surface contents and backend GPU state exactly. The legacy
    // --capture-semantic-frame CLI path keeps flags=0 and stays a 10-chunk
    // artifact; only this control-plane lane is v2.
    captureRequest.semanticFeatureFlags = VSSNAP_SEMANTIC_FEATURE_SURFACE_METADATA |
        VSSNAP_SEMANTIC_FEATURE_SURFACE_PIXELS | VSSNAP_SEMANTIC_FEATURE_RENDER_STATE;
    captureRequest.surfaceCallback = capture_surfaces;
    captureRequest.renderCallback = capture_render;
    // AUDI capture is backend-conditional exactly like the DIGS sidecar lane:
    // capable backends record exact audio state, incapable ones keep the
    // pre-AUDI v2 artifact shape rather than hard-failing every capture.
    if (capture_audio_backend_capable(runner->audioSystem)) {
        captureRequest.semanticFeatureFlags |= VSSNAP_SEMANTIC_FEATURE_AUDIO_STATE;
        captureRequest.audioCallback = capture_audio;
    }
    captureRequest.error = &captureError;
    SemanticSnapshot* semanticSnapshot = Runner_captureSemantic(runner, &captureRequest);
    if (semanticSnapshot == nullptr) {
        logError("SaveState: v2 semantic capture failed before artifact commit: %s\n", captureError.message);
        return false;
    }
    if (!vssnap_write_semantic(stagingPath, semanticSnapshot)) {
        logError("SaveState: v2 semantic artifact staging commit failed: %s\n", capture_semantic_last_error());
        SemanticSnapshot_free(semanticSnapshot);
        return false;
    }
    logInfo("SaveState: staged v2 semantic capture at %s (frame %d)\n", stagingPath, runner->frameCount);
    SemanticSnapshot_free(semanticSnapshot);
    return true;
}

// Control-plane work is outside the game even when the operation fails before
// request publication. Exclude the whole engine-meta operation from both the
// game-visible clocks and the host frame-time anchors exactly like the
// post-publication capture outcome path does.
static void saveStateRebaseAfterMetaOperation(Runner* runner, uint64_t waitStart, uint64_t waitEnd,
    uint64_t* lastFrameStartTime, uint64_t* lastFrameTime) {
    Runner_noteMetaPause(runner, waitEnd - waitStart);
    if (lastFrameStartTime != nullptr) *lastFrameStartTime = waitEnd;
    if (lastFrameTime != nullptr) *lastFrameTime = waitEnd;
}

// Dispatch one v2 control-plane operation. select is the lightweight metadata
// path: no recording flush and no audio suspend/resume, so cycling slots never
// causes dropouts. snapshot/autosave run the real engine capture into the
// request-scoped staging object before publishing the request. load drives
// the six-step restore handshake.
static SaveStateV2Outcome saveStateHandleV2Operation(Runner* runner, const CommandLineArgs* args,
    SaveStateOperation operation, const char* slotId, int32_t recordingFrameCount,
    uint64_t* lastFrameStartTime, uint64_t* lastFrameTime) {
    const char* operationName = operation == SAVE_STATE_OPERATION_SNAPSHOT ? "snapshot"
        : operation == SAVE_STATE_OPERATION_LOAD ? "load"
        : operation == SAVE_STATE_OPERATION_SELECT ? "select"
        : "autosave";
    bool isSelect = operation == SAVE_STATE_OPERATION_SELECT;
    bool isCaptureOp = operation == SAVE_STATE_OPERATION_SNAPSHOT || operation == SAVE_STATE_OPERATION_AUTOSAVE;
    bool isLoad = operation == SAVE_STATE_OPERATION_LOAD;

    uint64_t waitStart = nowNanos();
    uint64_t prepublishStart = nowNanos();
    uint64_t prepublishNanos = 0;
    uint64_t captureNanos = 0;
    uint64_t publishNanos = 0;
    uint64_t captureCutNanos = 0;
    bool injectionConfigured = args->testFailSaveStateFlushOperation != nullptr &&
        strcmp(args->testFailSaveStateFlushOperation, operationName) == 0;
    if (injectionConfigured && saveStateInjectedFlushFailuresRemaining < 0) {
        saveStateInjectedFlushFailuresRemaining = args->testFailSaveStateFlushMaxFailures;
    }
    bool injectedFlushFailure = injectionConfigured &&
        (args->testFailSaveStateFlushMaxFailures == 0 || saveStateInjectedFlushFailuresRemaining > 0);
    if (!isSelect && !saveStateValidateRecordingSegmentInvariant(recordingFrameCount)) {
        logError("SaveState: v2 %s operation aborted before request publication by recording segment invariant failure\n",
            operationName);
        saveStateRebaseAfterMetaOperation(runner, waitStart, nowNanos(), lastFrameStartTime, lastFrameTime);
        return SAVE_STATE_V2_NOT_STARTED;
    }
    if (!isSelect && (injectedFlushFailure || !saveStateFlushRecordings())) {
        if (injectedFlushFailure) {
            if (args->testFailSaveStateFlushMaxFailures > 0) saveStateInjectedFlushFailuresRemaining--;
            logError("SaveState: v2 %s operation aborted before request publication by injected recording-flush fault\n",
                operationName);
        } else {
            logError("SaveState: v2 %s operation aborted before request publication because the recording flush failed\n",
                operationName);
        }
        saveStateRebaseAfterMetaOperation(runner, waitStart, nowNanos(), lastFrameStartTime, lastFrameTime);
        return SAVE_STATE_V2_NOT_STARTED;
    }

    prepublishNanos = nowNanos() - prepublishStart;

    char* controlDir = saveStateJoinPath(args->saveStateDir, "control");
    saveStateRemoveControlFile(controlDir, "response.ok");
    saveStateRemoveControlFile(controlDir, "response.error");
    saveStateRemoveControlFile(controlDir, "response.heartbeat");

    saveStateRequestSequence++;
    char requestId[96];
    snprintf(requestId, sizeof(requestId), "%llu-%llu-%d",
        (unsigned long long) nowRealtimeNanos(),
        (unsigned long long) nowNanos(),
        saveStateRequestSequence);

    // The capture artifact is staged request-scoped BEFORE the request
    // publishes it: request.json's semantic_object_path is the canonical
    // <save-state-dir>/staging/<request_id>.vssnap.tmp the controller
    // validates, publishes into the object store, and cleans up on failure.
    char* stagingPath = nullptr;
    if (isCaptureOp) {
        char* stagingDir = saveStateJoinPath(args->saveStateDir, "staging");
        saveStateMkdirs(stagingDir);
        size_t stagingLength = strlen(stagingDir) + strlen(requestId) + strlen(".vssnap.tmp") + 2;
        stagingPath = (char*) safeMalloc(stagingLength);
        snprintf(stagingPath, stagingLength, "%s/%s.vssnap.tmp", stagingDir, requestId);
        free(stagingDir);
        uint64_t captureStart = nowNanos();
        bool captureSucceeded = saveStateCaptureSemanticIntoStaging(runner, args, stagingPath);
        captureNanos = nowNanos() - captureStart;
        if (!captureSucceeded) {
            remove(stagingPath);
            free(stagingPath);
            free(controlDir);
            saveStateRebaseAfterMetaOperation(runner, waitStart, nowNanos(), lastFrameStartTime, lastFrameTime);
            return SAVE_STATE_V2_NOT_STARTED;
        }
    }

    uint64_t publishStart = nowNanos();
    bool requestPublished = saveStateWriteRequestV2(args, operationName, requestId, slotId, recordingFrameCount, runner, stagingPath);
    publishNanos = nowNanos() - publishStart;
    if (!requestPublished) {
        if (stagingPath != nullptr) {
            remove(stagingPath);
            free(stagingPath);
        }
        free(controlDir);
        saveStateRebaseAfterMetaOperation(runner, waitStart, nowNanos(), lastFrameStartTime, lastFrameTime);
        return SAVE_STATE_V2_NOT_STARTED;
    }
    free(stagingPath);
    stagingPath = nullptr;

    if (!isSelect && runner->audioSystem != nullptr && runner->audioSystem->vtable != nullptr &&
        runner->audioSystem->vtable->suspend != nullptr) {
        runner->audioSystem->vtable->suspend(runner->audioSystem);
    }

    SaveStateV2Outcome outcome = SAVE_STATE_V2_CONTINUE;
    bool resumeAudio = !isSelect;

    if (!isLoad) {
        uint64_t responseWaitStart = nowNanos();
        SaveStateResponseResult result = saveStateWaitForResponse(runner, controlDir,
            SAVE_STATE_CONTROL_TIMEOUT_MS, requestId, operationName, 2);
        uint64_t waitEnd = nowNanos();
        uint64_t responseWaitNanos = waitEnd - responseWaitStart;
        if (resumeAudio && runner->audioSystem != nullptr && runner->audioSystem->vtable != nullptr &&
            runner->audioSystem->vtable->resume != nullptr) {
            runner->audioSystem->vtable->resume(runner->audioSystem);
        }
        saveStateRebaseAfterMetaOperation(runner, waitStart, waitEnd, lastFrameStartTime, lastFrameTime);

        if (result == SAVE_STATE_RESPONSE_OK) {
            outcome = SAVE_STATE_V2_ACCEPTED;
            bool cutSucceeded = true;
            if (isCaptureOp) {
                uint64_t cutStart = nowNanos();
                cutSucceeded = saveStateCutRecordingsAtAcceptedBoundary(args, operationName, recordingFrameCount);
                captureCutNanos = nowNanos() - cutStart;
            }
            if (isCaptureOp && !cutSucceeded) {
                // The invariant was validated before publication, so failure
                // here denotes an engine ownership bug rather than controller
                // behavior. The checkpoint is already durable; keep the
                // continuation truthful but loud instead of pretending the
                // memory-bounding cut happened.
                logError("SaveState: continuing after accepted %s with an uncut recording segment\n", operationName);
            }
        } else if (result == SAVE_STATE_RESPONSE_TIMEOUT) {
            logWarn("SaveState: timed out waiting for v2 %s controller response; resuming unchanged\n", operationName);
            saveStateRemoveControlFile(controlDir, "request.json");
        } else if (result == SAVE_STATE_RESPONSE_ERROR) {
            logWarn("SaveState: controller rejected v2 %s; resuming unchanged\n", operationName);
        } else if (result == SAVE_STATE_RESPONSE_CLOSED) {
            logInfo("SaveState: window closed while waiting for v2 %s controller\n", operationName);
            saveStateSuppressShutdownWrites = true;
            outcome = SAVE_STATE_V2_CLOSED;
        }
        if (isCaptureOp && saveStateTimingEnabled()) {
            uint64_t captureEnd = nowNanos();
            uint64_t wallNanos = captureEnd - waitStart;
            uint64_t engineActiveNanos = wallNanos >= responseWaitNanos ? wallNanos - responseWaitNanos : 0;
            logInfo("SaveStateTiming: {\"kind\":\"capture\",\"operation\":\"%s\",\"frame\":%d,"
                "\"wall_ns\":%llu,\"controller_wait_ns\":%llu,\"engine_active_ns\":%llu,"
                "\"prepublish_ns\":%llu,\"capture_ns\":%llu,\"publish_ns\":%llu,\"cut_ns\":%llu}\n",
                operationName, (int) runner->frameCount,
                (unsigned long long) wallNanos,
                (unsigned long long) responseWaitNanos,
                (unsigned long long) engineActiveNanos,
                (unsigned long long) prepublishNanos,
                (unsigned long long) captureNanos,
                (unsigned long long) publishNanos,
                (unsigned long long) captureCutNanos);
        }
        free(controlDir);
        return outcome;
    }

    // ==== load: the six-step restore handshake ====
    // Step 2: the controller archives the live tip, stages the target sandbox
    // in a sibling generation dir, and answers with restore_plan.json.
    char* planContents = nullptr;
    uint64_t planWaitStart = nowNanos();
    SaveStateV2FileWait planWait = saveStateWaitV2ControlFile(runner, controlDir,
        "restore_plan.json", requestId, "load", SAVE_STATE_CONTROL_TIMEOUT_MS, &planContents);
    uint64_t planWaitNanos = nowNanos() - planWaitStart;
    if (planWait != SAVE_STATE_V2_FILE_FOUND) {
        uint64_t waitEnd = nowNanos();
        if (resumeAudio && runner->audioSystem != nullptr && runner->audioSystem->vtable != nullptr &&
            runner->audioSystem->vtable->resume != nullptr) {
            runner->audioSystem->vtable->resume(runner->audioSystem);
        }
        Runner_noteMetaPause(runner, waitEnd - waitStart);
        if (lastFrameStartTime != nullptr) *lastFrameStartTime = waitEnd;
        if (lastFrameTime != nullptr) *lastFrameTime = waitEnd;
        if (planWait == SAVE_STATE_V2_FILE_TIMEOUT) {
            logWarn("SaveState: timed out waiting for v2 load restore_plan.json; resuming unchanged\n");
            saveStateRemoveControlFile(controlDir, "request.json");
        } else if (planWait == SAVE_STATE_V2_FILE_ABORTED) {
            logWarn("SaveState: controller rejected v2 load before staging; resuming unchanged\n");
        } else if (planWait == SAVE_STATE_V2_FILE_CLOSED) {
            saveStateSuppressShutdownWrites = true;
            outcome = SAVE_STATE_V2_CLOSED;
        }
        free(controlDir);
        return outcome;
    }

    char* semanticObjectPath = nullptr;
    char* planSlotId = nullptr;
    char* checkpointId = nullptr;
    char* inputRecordingPath = nullptr;
    char* timeLogPath = nullptr;
    JsonValue* planRoot = planContents != nullptr ? JsonReader_parse(planContents) : nullptr;
    if (planRoot != nullptr) {
        semanticObjectPath = saveStateJsonStringFieldCopy(planRoot, "semantic_object_path");
        planSlotId = saveStateJsonStringFieldCopy(planRoot, "slot_id");
        checkpointId = saveStateJsonStringFieldCopy(planRoot, "checkpoint_id");
        inputRecordingPath = saveStateJsonStringFieldCopy(planRoot, "input_recording_path");
        timeLogPath = saveStateJsonStringFieldCopy(planRoot, "time_log_path");
        JsonReader_free(planRoot);
    }
    free(planContents);

    // Step 3: detached decode + full prevalidate/prepare. The live runner is
    // not mutated by either stage, so any failure here resumes untouched.
    uint64_t decodePrepareStart = nowNanos();
    const char* stageName = nullptr;
    char failureDetail[512];
    failureDetail[0] = '\0';
    SemanticSnapshot* snapshot = nullptr;
    struct PreparedSemanticSnapshot* prepared = nullptr;
    bool decodeFault = args->testFailSemanticInstallStage != nullptr &&
        strcmp(args->testFailSemanticInstallStage, "decode") == 0;
    if (decodeFault) {
        stageName = "decode";
        snprintf(failureDetail, sizeof(failureDetail), "injected semantic install fault at stage decode");
    } else if (semanticObjectPath == nullptr) {
        stageName = "decode";
        snprintf(failureDetail, sizeof(failureDetail), "restore_plan.json carries no semantic_object_path");
    } else {
        snapshot = vssnap_read_semantic(semanticObjectPath, runner->dataWin);
        if (snapshot == nullptr) {
            stageName = "decode";
            snprintf(failureDetail, sizeof(failureDetail), "semantic artifact decode failed: %s",
                capture_semantic_last_error());
        }
    }
    // Surface and render-state installs are layer-3 adapter hooks injected
    // through the plan; layer 2 never calls GL directly. Both adapters are
    // no-ops for legacy 10-chunk artifacts, so the plan is unconditional.
    InstallPlan installPlan = {0};
    installPlan.installSurfaces = install_surfaces;
    installPlan.installRenderState = install_render_state;
    // Audio install is unconditional-if-present like the surface/render hooks:
    // the layer-3 adapters no-op for legacy artifacts without AUDI, and for
    // AUDI artifacts the trio enforces the spec ordering (pre-commit staging,
    // pre-commit quiesce, post-commit realize). One staging object services
    // the whole prepare -> commit window and is cleared on every exit path.
    installPlan.prepareAudio = prepare_audio_install;
    installPlan.quiesceAudio = quiesce_audio;
    installPlan.realizeAudio = realize_audio;
    AudioInstallStaging audioInstallStaging;
    AudioInstallStaging_init(&audioInstallStaging);
    installPlan.prepareAudioContext = &audioInstallStaging;
    installPlan.quiesceAudioContext = &audioInstallStaging;
    installPlan.realizeAudioContext = &audioInstallStaging;
    if (snapshot != nullptr) {
        CaptureInstancesError prepareError = {0};
        prepared = Runner_prepareSemanticInstall(runner, snapshot, &installPlan, &prepareError);
        if (prepared == nullptr) {
            // Do not substring-match arbitrary backend messages: an unrelated
            // validation error that happens to mention a stage word would be
            // mislabeled. The exact fault-injection sentence is the only
            // message allowed to carry a finer prepare-stage attribution.
            const char* injectedPrefix = "injected semantic install fault at stage ";
            stageName = "prepare";
            if (strncmp(prepareError.message, injectedPrefix, strlen(injectedPrefix)) == 0) {
                const char* injectedStage = prepareError.message + strlen(injectedPrefix);
                if (strcmp(injectedStage, "preflight") == 0) stageName = "preflight";
                else if (strcmp(injectedStage, "staging") == 0) stageName = "staging";
            }
            snprintf(failureDetail, sizeof(failureDetail), "semantic prevalidate/prepare failed: %s",
                prepareError.message);
        }
    }

    uint64_t decodePrepareNanos = nowNanos() - decodePrepareStart;

    if (prepared == nullptr) {
        logWarn("SaveState: v2 load pre-commit failure at stage %s: %s\n",
            stageName != nullptr ? stageName : "unknown", failureDetail);
        saveStateWriteV2ControlFile(controlDir, "restore_decoded.error", requestId, "load", failureDetail, stageName);
        if (snapshot != nullptr) SemanticSnapshot_free(snapshot);
        AudioInstallStaging_clear(&audioInstallStaging);
        // The controller deletes the staged dir and answers response.error;
        // either terminal response (or a controller-loss timeout) resumes the
        // untouched live continuation.
        SaveStateResponseResult decodeResult = saveStateWaitForResponse(runner, controlDir,
            SAVE_STATE_CONTROL_TIMEOUT_MS, requestId, "load", 2);
        uint64_t waitEnd = nowNanos();
        if (resumeAudio && runner->audioSystem != nullptr && runner->audioSystem->vtable != nullptr &&
            runner->audioSystem->vtable->resume != nullptr) {
            runner->audioSystem->vtable->resume(runner->audioSystem);
        }
        Runner_noteMetaPause(runner, waitEnd - waitStart);
        if (lastFrameStartTime != nullptr) *lastFrameStartTime = waitEnd;
        if (lastFrameTime != nullptr) *lastFrameTime = waitEnd;
        if (decodeResult == SAVE_STATE_RESPONSE_CLOSED) {
            saveStateSuppressShutdownWrites = true;
            outcome = SAVE_STATE_V2_CLOSED;
        }
        free(semanticObjectPath);
        free(planSlotId);
        free(checkpointId);
        free(inputRecordingPath);
        free(timeLogPath);
        free(controlDir);
        return outcome;
    }

    saveStateWriteV2ControlFile(controlDir, "restore_decoded.ok", requestId, "load", nullptr, nullptr);

    // Step 4: the controller atomically exchanges the sandbox and keeps the
    // pre-restore handle. The live runner is still untouched here, so an
    // abort or timeout resumes the existing continuation.
    uint64_t swapWaitStart = nowNanos();
    SaveStateV2FileWait swapWait = saveStateWaitV2ControlFile(runner, controlDir,
        "sandbox_swapped.ok", requestId, "load", SAVE_STATE_CONTROL_TIMEOUT_MS, nullptr);
    uint64_t swapWaitNanos = nowNanos() - swapWaitStart;
    if (swapWait != SAVE_STATE_V2_FILE_FOUND) {
        logWarn("SaveState: v2 load aborted before the sandbox swap; resuming unchanged\n");
        PreparedSemanticSnapshot_free(prepared);
        SemanticSnapshot_free(snapshot);
        AudioInstallStaging_clear(&audioInstallStaging);
        uint64_t waitEnd = nowNanos();
        if (resumeAudio && runner->audioSystem != nullptr && runner->audioSystem->vtable != nullptr &&
            runner->audioSystem->vtable->resume != nullptr) {
            runner->audioSystem->vtable->resume(runner->audioSystem);
        }
        Runner_noteMetaPause(runner, waitEnd - waitStart);
        if (lastFrameStartTime != nullptr) *lastFrameStartTime = waitEnd;
        if (lastFrameTime != nullptr) *lastFrameTime = waitEnd;
        if (swapWait == SAVE_STATE_V2_FILE_CLOSED) {
            saveStateSuppressShutdownWrites = true;
            outcome = SAVE_STATE_V2_CLOSED;
        }
        free(semanticObjectPath);
        free(planSlotId);
        free(checkpointId);
        free(inputRecordingPath);
        free(timeLogPath);
        free(controlDir);
        return outcome;
    }

    // Step 5: ordered teardown, then the pure ownership-transfer commit. After
    // teardown the live semantic world is gone: a commit failure here is the
    // D8 post-teardown case and can never resume this continuation.
    uint64_t commitStart = nowNanos();
    Runner_teardownSemanticWorld(runner, nullptr);
    InstallResult installResult = Runner_commitSemanticInstall(runner, prepared, &installPlan);
    // Realize consumed the staged group parses it installed; anything left
    // (failure paths, groups that turned out usable) is released here exactly
    // once per prepare -> commit window.
    AudioInstallStaging_clear(&audioInstallStaging);
    if (installResult.code == INSTALL_RESULT_OK) {
        // Segmented recorder reconciliation: the live recordings retain no
        // O(N) prefix at all. The checkpoint artifact proves lineage up to
        // terminal frame N-1, only that terminal frame is retained as the
        // continuation anchor, and live recording resumes at frame N BEFORE
        // the commit is acknowledged. Re-anchor validation happens before
        // mutating anything, so a failure
        // here means the commit cannot produce truthful lineage: like every
        // other post-teardown failure the live continuation is already gone,
        // so this shares the D8 shape - suppressed shutdown writes, failure
        // artifacts for the controller, exit - rather than resuming with a
        // spliced or foreign-branch recording.
        bool oracleContinuation = globalTimeRecording != nullptr && globalTimeRecording->deterministicContinuation;
        bool reloadFailed = false;
        const char* reloadFailureDetail = nullptr;
        // v2 restore plans are contractually required to carry the checkpoint
        // recording paths. A plan missing them while this process actively
        // records cannot produce truthful lineage, so absence is a refusal,
        // not a silent skip.
        if (inputRecordingPath == nullptr && globalInputRecording != nullptr && globalInputRecording->isRecording) {
            reloadFailed = true;
            reloadFailureDetail = "restore_plan.json carries no input_recording_path for an actively recording engine";
        }
        if (!reloadFailed && timeLogPath == nullptr && globalTimeRecording != nullptr && globalTimeRecording->isRecording) {
            reloadFailed = true;
            reloadFailureDetail = "restore_plan.json carries no time_log_path for an actively recording engine";
        }
        if (!reloadFailed && inputRecordingPath != nullptr && globalInputRecording != nullptr && globalInputRecording->isRecording) {
            if (!InputRecording_reanchorAtCheckpoint(globalInputRecording, inputRecordingPath,
                    globalInputRecording->recordFilePath, runner->frameCount, oracleContinuation)) {
                reloadFailed = true;
                reloadFailureDetail = "input recording checkpoint re-anchor failed";
            }
        }
        if (!reloadFailed && timeLogPath != nullptr && globalTimeRecording != nullptr && globalTimeRecording->isRecording) {
            if (!TimeRecording_reanchorAtCheckpoint(globalTimeRecording, timeLogPath,
                    globalTimeRecording->recordFilePath, runner->frameCount, oracleContinuation)) {
                reloadFailed = true;
                reloadFailureDetail = "time recording checkpoint re-anchor failed";
            }
        }
        if (reloadFailed) {
            saveStateSuppressShutdownWrites = true;
            FailureReport_writeSemanticInstallFailure(args->saveStateDir,
                planSlotId != nullptr ? planSlotId : "",
                checkpointId != nullptr ? checkpointId : "",
                "post-teardown", reloadFailureDetail, BUTTERSCOTCH_COMMIT_HASH,
                snapshot, semanticObjectPath, nullptr, 0);
            saveStateWriteV2ControlFile(controlDir, "restore_failed.json", requestId, "load",
                reloadFailureDetail, "post-teardown");
            logError("SaveState: v2 load commit aborted after install because the checkpoint recordings "
                "could not be reloaded: %s - engine exits; the controller owns sandbox rollback\n",
                reloadFailureDetail);
            SemanticSnapshot_free(snapshot);
            free(semanticObjectPath);
            free(planSlotId);
            free(checkpointId);
            free(inputRecordingPath);
            free(timeLogPath);
            free(controlDir);
            exit(1);
        }

        // Deterministic-continuation oracle lanes consume the runner's virtual
        // audio table when synthesizing post-restore frames. When the restored
        // artifact carries AUDI, that semantic table is authoritative and the
        // control projection is rebuilt from its rows. The checkpoint time-log
        // terminal frame N-1 remains only the legacy fallback for pre-AUDI
        // artifacts. Guarded on N > 0: a paused frame_count==0 restore must not
        // index frame -1.
        if (oracleContinuation && snapshot->audi != nullptr) {
            semanticRebuildVirtualAudioFromAudi(runner, snapshot->audi);
        } else if (oracleContinuation && runner->frameCount > 0 && globalTimeRecording != nullptr) {
            const TimeFrame* terminalTimeFrame = TimeRecording_terminalContinuationFrame(globalTimeRecording);
            if (terminalTimeFrame != nullptr) {
                arrfree(runner->virtualAudioPositions);
                runner->virtualAudioPositions = nullptr;
                repeat(arrlen(terminalTimeFrame->audioTrackPositions), positionIndex) {
                    arrput(runner->virtualAudioPositions, terminalTimeFrame->audioTrackPositions[positionIndex]);
                }
                runner->virtualAudioPositionsActive = true;
            }
        }

        // Held-input neutralization (R5): capture the snapshot-held input set
        // FROM THE SERIALIZED INPT STATE - never the dirty live arrays, which
        // no longer exist post-install anyway - and arm the one-shot frame-loop
        // transition. It fires on the first stepped frame entering unrecorded
        // live control, never during playback, never on paused idle spins.
        semanticArmInputNeutralization(snapshot->inpt);

        // The re-anchor emptied the live recording arrays and re-based the
        // segment start at the restored checkpoint frame. Persist that empty
        // current segment immediately so the mutable live/ workspace is
        // truthful from the moment the restore commits - not only after the
        // next accepted control op rewrites it. A write failure here cannot
        // un-commit the restore; the workspace invariant is owned separately
        // from checkpoint durability, so failure is loud but not fatal.
        if (globalInputRecording != nullptr && globalInputRecording->isRecording &&
                globalTimeRecording != nullptr && globalTimeRecording->isRecording &&
                !saveStatePersistCurrentEmptySegment("load", runner->frameCount)) {
            logError("SaveState: continuing after committed load with stale mutable live recording artifacts\n");
        }
        saveStateWriteV2ControlFile(controlDir, "restore_committed.ok", requestId, "load", nullptr, nullptr);
        // The controller publishes the position update and answers response.ok;
        // a terminal error here cannot un-install the world, so the engine
        // resumes either way. A close consumed by this wait is still a real
        // close request even though the completed restore remains committed.
        uint64_t finalWaitStart = nowNanos();
        SaveStateResponseResult finalResult = saveStateWaitForResponse(runner, controlDir,
            SAVE_STATE_CONTROL_TIMEOUT_MS, requestId, "load", 2);
        uint64_t finalWaitNanos = nowNanos() - finalWaitStart;
        bool closeAfterCommit = finalResult == SAVE_STATE_RESPONSE_CLOSED;
        if (closeAfterCommit) {
            logInfo("SaveState: window closed after v2 load commit; shutting down without rollback writes\n");
            saveStateSuppressShutdownWrites = true;
        }
        // rr2-C-P0-1: the generation-1 frame-N dump is emitted synchronously
        // inside this op-handle completion while frameCount == N — the loop
        // never observes frame N again post-commit — and only then does the
        // virtual-time frame lock release, unless the deterministic-
        // continuation oracle keeps time virtualized.
        saveStateGeneration++;
        saveStateWriteDumpJsonArtifact(runner, args, saveStateGeneration);
        saveStateWritePostFrameArtifacts(runner, args, saveStateGeneration);
        if (globalTimeRecording == nullptr || !globalTimeRecording->deterministicContinuation) {
            Runner_releaseVirtualTimeFrame(runner);
        }
        logInfo("SaveState: v2 load committed in-process at frame %d (generation %d)\n",
            runner->frameCount, (int) saveStateGeneration);
        SemanticSnapshot_free(snapshot);
        uint64_t waitEnd = nowNanos();
        if (resumeAudio && runner->audioSystem != nullptr && runner->audioSystem->vtable != nullptr &&
            runner->audioSystem->vtable->resume != nullptr) {
            runner->audioSystem->vtable->resume(runner->audioSystem);
        }
        // rr2 R6-supersession: a committed restore does NOT run
        // Runner_noteMetaPause here. noteMetaPause would shift gameStartTime,
        // metaPauseRealtimeNanos and the virtualTimeRelease anchors forward a
        // SECOND time by waitEnd - waitStart - the install-time rebase below
        // is the single logical-time correction, anchored at waitEnd, and the
        // noteMetaPause double-shift would push gameStartTime past nowNanos()
        // so Runner_sessionTimeNanos underflows unsigned. The lastFrameStartTime/
        // lastFrameTime assignments are KEPT: runner->deltaTime derives from
        // those loop stack locals, which install.c cannot touch, and skipping
        // them would charge the multi-second handshake stall into frame N+1's
        // delta_time.
        SemanticInstall_rebaseVirtualTimeRelease(runner, nowRealtimeNanos(), waitEnd);
        if (lastFrameStartTime != nullptr) *lastFrameStartTime = waitEnd;
        if (lastFrameTime != nullptr) *lastFrameTime = waitEnd;
        uint64_t restoreEnd = nowNanos();
        if (saveStateTimingEnabled()) {
            uint64_t wallNanos = restoreEnd - waitStart;
            uint64_t controllerWaitNanos = planWaitNanos + swapWaitNanos + finalWaitNanos;
            uint64_t engineActiveNanos = wallNanos >= controllerWaitNanos ? wallNanos - controllerWaitNanos : 0;
            uint64_t commitSpanNanos = restoreEnd - commitStart;
            uint64_t commitNanos = commitSpanNanos >= finalWaitNanos ? commitSpanNanos - finalWaitNanos : 0;
            logInfo("SaveStateTiming: {\"kind\":\"restore\",\"operation\":\"%s\",\"frame\":%d,"
                "\"wall_ns\":%llu,\"controller_wait_ns\":%llu,\"engine_active_ns\":%llu,"
                "\"prepublish_ns\":%llu,\"publish_ns\":%llu,\"decode_prepare_ns\":%llu,\"commit_ns\":%llu,"
                "\"plan_wait_ns\":%llu,\"swap_wait_ns\":%llu,\"final_wait_ns\":%llu}\n",
                operationName, (int) runner->frameCount,
                (unsigned long long) wallNanos,
                (unsigned long long) controllerWaitNanos,
                (unsigned long long) engineActiveNanos,
                (unsigned long long) prepublishNanos,
                (unsigned long long) publishNanos,
                (unsigned long long) decodePrepareNanos,
                (unsigned long long) commitNanos,
                (unsigned long long) planWaitNanos,
                (unsigned long long) swapWaitNanos,
                (unsigned long long) finalWaitNanos);
        }
        free(semanticObjectPath);
        free(planSlotId);
        free(checkpointId);
        free(inputRecordingPath);
        free(timeLogPath);
        free(controlDir);
        return closeAfterCommit ? SAVE_STATE_V2_COMMITTED_CLOSED : SAVE_STATE_V2_COMMITTED;
    }

    // Step 6 (D8): post-teardown commit failure. Shutdown writes are
    // suppressed BEFORE exit so OTHER_END_OF_GAME and the recording flush
    // cannot mutate the already-swapped sandbox underneath the controller's
    // rollback. The report is built from the caller-owned decoded snapshot —
    // never from the torn-down runner — then control/restore_failed.json
    // carries the request-correlated failure notification. The exit code
    // itself is never load-bearing.
    saveStateSuppressShutdownWrites = true;
    FailureReport_writeSemanticInstallFailure(args->saveStateDir,
        planSlotId != nullptr ? planSlotId : "",
        checkpointId != nullptr ? checkpointId : "",
        "post-teardown", installResult.message, BUTTERSCOTCH_COMMIT_HASH,
        snapshot, semanticObjectPath, nullptr, 0);
    saveStateWriteV2ControlFile(controlDir, "restore_failed.json", requestId, "load",
        installResult.message, "post-teardown");
    logError("SaveState: D8 post-teardown semantic install failure for v2 load: %s — "
        "engine is degraded and exits; the controller owns sandbox rollback and replay fallback\n",
        installResult.message);
    SemanticSnapshot_free(snapshot);
    free(semanticObjectPath);
    free(planSlotId);
    free(checkpointId);
    free(inputRecordingPath);
    free(timeLogPath);
    free(controlDir);
    exit(1);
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
    if (args->saveStateProtocolVersion == 2) {
        // v2 slot semantics: F9 captures into the selected slot, F10 loads it,
        // F11 cycles slot selection (the controller owns the cyclic order).
        if (f9Pressed) pending = SAVE_STATE_OPERATION_SNAPSHOT;
        else if (f10Pressed) pending = SAVE_STATE_OPERATION_LOAD;
        else if (f11Pressed) pending = SAVE_STATE_OPERATION_SELECT;
    } else {
        if (f9Pressed) pending = SAVE_STATE_OPERATION_QUICKSAVE;
        else if (f10Pressed) pending = SAVE_STATE_OPERATION_QUICKLOAD;
        else if (f11Pressed) pending = SAVE_STATE_OPERATION_REWIND;
    }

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
    // keyboard lastKey/lastNonSaveStateKey and mouse lastButton are PRESERVED:
    // they are historical input truth the recorded timeline produced, not
    // transient host-pump state, and nothing in an uninterrupted timeline ever
    // clears them. Wiping them here would make a post-handback continuation
    // diverge from any sibling timeline that materializes the same serialized
    // input surface wholesale (the semantic restore lane compares exactly
    // those two continuations byte-for-byte).
    memset(runner->keyboard->keyDown, 0, sizeof(runner->keyboard->keyDown));
    memset(runner->keyboard->keyPressed, 0, sizeof(runner->keyboard->keyPressed));
    memset(runner->keyboard->keyReleased, 0, sizeof(runner->keyboard->keyReleased));
    RunnerMouse_clear(runner->mouse, GML_MB_ANY);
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

// Semantic-restore variant of restoreNeutralizeInput. The shape is the P1a
// one - clear the down/pressed/released/button arrays so no snapshot-held
// input stays synthetically stuck - but the semantic boundary PRESERVES
// keyboard lastKey/lastNonSaveStateKey and mouse lastButton: those are part
// of the serialized INPT truth the install just materialized, not transient
// host-pump state. lastChar/string/keyMap are likewise left intact.
static void semanticNeutralizeInputPreserveMeta(Runner* runner) {
    memset(runner->keyboard->keyDown, 0, sizeof(runner->keyboard->keyDown));
    memset(runner->keyboard->keyPressed, 0, sizeof(runner->keyboard->keyPressed));
    memset(runner->keyboard->keyReleased, 0, sizeof(runner->keyboard->keyReleased));
    memset(runner->mouse->buttonDown, 0, sizeof(runner->mouse->buttonDown));
    memset(runner->mouse->buttonPressed, 0, sizeof(runner->mouse->buttonPressed));
    memset(runner->mouse->buttonReleased, 0, sizeof(runner->mouse->buttonReleased));
    runner->mouse->currentButton = GML_MB_NONE;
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

// Surgical release emission for the engine-paused stepping case. The pre-pump
// neutralize is gated on !runner->paused, so a frame stepped with 'O' while
// the runner stays paused never neutralized the input surface. The serialized
// held keys would otherwise remain stuck down with no release edge. Here the
// live pump already ran, so physical non-meta input must stay intact: only
// snapshot-held inputs without a fresh physical press edge this frame are
// forced up with a release edge. This is the documented P1a sacrifice in
// surgical form - a key physically held since before the restore produces no
// fresh press edge and therefore still receives the release.
static void semanticEmitSurgicalReleases(Runner* runner) {
    repeat(GML_KEY_COUNT, key) {
        if (!semanticNeutralizeKeyWasDown[key]) continue;
        if (runner->keyboard->keyDown[key] && !runner->keyboard->keyPressed[key]) {
            runner->keyboard->keyDown[key] = false;
            runner->keyboard->keyReleased[key] = true;
        }
    }
    repeat(GML_MOUSE_BUTTON_COUNT, button) {
        if (!semanticNeutralizeMouseButtonWasDown[button]) continue;
        if (runner->mouse->buttonDown[button] && !runner->mouse->buttonPressed[button]) {
            runner->mouse->buttonDown[button] = false;
            runner->mouse->buttonReleased[button] = true;
        }
    }
    repeat(MAX_GAMEPADS, slotIndex) {
        GamepadSlot* slot = runner->gamepads->slots + slotIndex;
        repeat(GP_BUTTON_COUNT, button) {
            if (!semanticNeutralizeGamepadButtonWasDown[slotIndex][button]) continue;
            if (!slot->buttonDown[button]) {
                slot->buttonDownPrev[button] = true;
                slot->buttonPressed[button] = false;
                slot->buttonReleased[button] = true;
            }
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
        AudioSystem_warnHandbackExplicitIdRealizationUnavailable(runner->audioSystem, handbackAudioPositionCount);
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
                } else {
                    logError("Restore: could not realize active voice instance %d (sound %d) at handback "
                        "(backend returned %d); handback cannot continue honestly\n",
                        position->instanceId, position->soundIndex, realized);
                    return false;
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

static bool saveStateParseTestControlRequest(const char* request, SaveStateOperation* outOperation,
    int32_t* outBoundary, char* outSlot, size_t outSlotSize) {
    const char* at = request != nullptr ? strchr(request, '@') : nullptr;
    if (at == nullptr) return false;
    size_t operationLength = (size_t) (at - request);
    const char* colon = memchr(request, ':', operationLength);
    size_t opNameLength = colon != nullptr ? (size_t) (colon - request) : operationLength;
    if (outSlot != nullptr && outSlotSize > 0) outSlot[0] = '\0';
    if (colon != nullptr) {
        size_t slotLength = operationLength - opNameLength - 1;
        if (slotLength == 0) return false;
        if (outSlot != nullptr && outSlotSize > 0) {
            size_t copyLength = slotLength < outSlotSize - 1 ? slotLength : outSlotSize - 1;
            memcpy(outSlot, colon + 1, copyLength);
            outSlot[copyLength] = '\0';
        }
    }
    SaveStateOperation operation = SAVE_STATE_OPERATION_NONE;
    if (opNameLength == strlen("quicksave") && strncmp(request, "quicksave", opNameLength) == 0) {
        operation = SAVE_STATE_OPERATION_QUICKSAVE;
    } else if (opNameLength == strlen("quickload") && strncmp(request, "quickload", opNameLength) == 0) {
        operation = SAVE_STATE_OPERATION_QUICKLOAD;
    } else if (opNameLength == strlen("rewind") && strncmp(request, "rewind", opNameLength) == 0) {
        operation = SAVE_STATE_OPERATION_REWIND;
    } else if (opNameLength == strlen("snapshot") && strncmp(request, "snapshot", opNameLength) == 0) {
        operation = SAVE_STATE_OPERATION_SNAPSHOT;
    } else if (opNameLength == strlen("load") && strncmp(request, "load", opNameLength) == 0) {
        operation = SAVE_STATE_OPERATION_LOAD;
    } else if (opNameLength == strlen("select") && strncmp(request, "select", opNameLength) == 0) {
        operation = SAVE_STATE_OPERATION_SELECT;
    } else if (opNameLength == strlen("autosave") && strncmp(request, "autosave", opNameLength) == 0) {
        operation = SAVE_STATE_OPERATION_AUTOSAVE;
    } else if (opNameLength == strlen("pause") && strncmp(request, "pause", opNameLength) == 0) {
        operation = SAVE_STATE_OPERATION_TEST_PAUSE;
    } else {
        return false;
    }
    // The harness pause hook is purely scalar; a slot parameter would be
    // meaningless and almost certainly a misspelled control-plane request.
    if (operation == SAVE_STATE_OPERATION_TEST_PAUSE && colon != nullptr) return false;
    char* endPtr = nullptr;
    long boundary = strtol(at + 1, &endPtr, 10);
    // boundary >= 0: the paused frame-zero capture boundary is representable.
    if (endPtr == at + 1 || *endPtr != '\0' || boundary < 0 || boundary > INT32_MAX) return false;
    *outOperation = operation;
    *outBoundary = (int32_t) boundary;
    return true;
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
    bool semanticColdStartPending = args.restoreSemanticSnapshotPath != nullptr;
#if ENABLE_P1B_SPIKES
    bool spikeBuiltinInventoryCompleted = false;
#endif

    bool fastForwardActive = false;
    bool fastForwardTabPrev = false;
    bool showDebugOverlay = args.debug;
    FILE* shaderTraceFile = shaderTraceOpenFromEnvironment();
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
        if (!args.headless || args.headlessAudioNull)
            options.parseAudo = true;
#endif
        options.skipLoadingPreciseMasksForNonPreciseSprites = true;
        options.loadType = args.loadType;
        options.lazyLoadRooms = args.lazyRooms;
        options.lazyLoadTextures = args.lazyTextures;
        options.lazyLoadAudio = args.lazyAudio;
        options.eagerlyLoadedRooms = args.eagerRooms;
        // The semantic-snapshot donor identity is the main data.win hash only.
        // Audiogroup DataWin_parse calls deliberately keep computeSha256 false.
        options.computeSha256 = true;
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
#if ENABLE_P1B_SPIKES
        if (!spikeCliWriteBuiltinOwnerInventoryAtVmInit(vm, &args, &spikeBuiltinInventoryCompleted)) {
            exit(1);
        }
#endif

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
        if (args.saveFolder != nullptr) {
            // An explicit --save-folder makes mutable save/settings reads hermetic:
            // loose save-state files in the bundle directory (the P1a oracle
            // contamination class) can never leak into the observed initial state.
            // Only declared read-only Included Files keep the GameMaker bundle
            // fallback. Legacy bundle-derived save folders are untouched.
            if (!OverlayFileSystem_configureHermeticSaveReads(overlayFs, args.bundleIncludeFiles,
                                                              (int)arrlen(args.bundleIncludeFiles))) {
                // The overlap refusal is already logged with the actionable
                // correction; running on would silently downgrade to legacy
                // bundle-fallback semantics, voiding the hermetic guarantee
                // the launcher asked for. Fatal configuration error.
                OverlayFileSystem_destroy(overlayFs);
                free(dataWinDir);
                VM_free(vm);
                DataWin_free(dataWin);
                PreProcessedStuff_free();
                return 2;
            }
        }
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
        renderer->shaderTraceEnabled = shaderTraceFile != nullptr;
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
#if defined(USE_MINIAUDIO)
            if (args.headlessAudioNull) {
                audioSystem = (AudioSystem*) MaAudioSystem_createNoDevice(dataWin);
            } else {
                audioSystem = (AudioSystem*) NoopAudioSystem_create();
            }
#else
            if (args.headlessAudioNull) {
                logWarn("Audio: --headless-audio-null requested, but this build lacks miniaudio; using NoopAudioSystem\n");
            }
            audioSystem = (AudioSystem*) NoopAudioSystem_create();
#endif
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
        // phase, outside stepped frame zero. A semantic cold start installs the
        // already-initialized checkpoint world instead: no Create events and no
        // init-time capture/apply sequence rerun. The checkpoint's own recording
        // artifacts are then reloaded through the explicit seed flags, including
        // their init TimeFrame and boot RNG provenance.
        if (semanticColdStartPending) {
            semanticColdStartPending = false;
            SemanticSnapshot* coldSnapshot = vssnap_read_semantic(args.restoreSemanticSnapshotPath, runner->dataWin);
            if (coldSnapshot == nullptr) {
                logError("Semantic cold start decode failed for '%s': %s\n",
                    args.restoreSemanticSnapshotPath, capture_semantic_last_error());
                exit(1);
            }
            InstallPlan coldInstallPlan = {0};
            coldInstallPlan.installSurfaces = install_surfaces;
            coldInstallPlan.installRenderState = install_render_state;
            coldInstallPlan.prepareAudio = prepare_audio_install;
            coldInstallPlan.quiesceAudio = quiesce_audio;
            coldInstallPlan.realizeAudio = realize_audio;
            AudioInstallStaging coldAudioStaging;
            AudioInstallStaging_init(&coldAudioStaging);
            coldInstallPlan.prepareAudioContext = &coldAudioStaging;
            coldInstallPlan.quiesceAudioContext = &coldAudioStaging;
            coldInstallPlan.realizeAudioContext = &coldAudioStaging;
            CaptureInstancesError prepareError = {0};
            struct PreparedSemanticSnapshot* coldPrepared = Runner_prepareSemanticInstall(
                runner, coldSnapshot, &coldInstallPlan, &prepareError);
            if (coldPrepared == nullptr) {
                logError("Semantic cold start prevalidate/prepare failed: %s\n", prepareError.message);
                SemanticSnapshot_free(coldSnapshot);
                exit(1);
            }
            Runner_teardownSemanticWorld(runner, nullptr);
            InstallResult coldInstallResult = Runner_commitSemanticInstall(runner, coldPrepared, &coldInstallPlan);
            AudioInstallStaging_clear(&coldAudioStaging);
            if (coldInstallResult.code != INSTALL_RESULT_OK) {
                logError("Semantic cold start install commit failed: %s\n", coldInstallResult.message);
                SemanticSnapshot_free(coldSnapshot);
                exit(1);
            }
            bool oracleContinuation = globalTimeRecording != nullptr && globalTimeRecording->deterministicContinuation;
            if (globalInputRecording == nullptr || !globalInputRecording->isRecording ||
                globalTimeRecording == nullptr || !globalTimeRecording->isRecording) {
                logError("Semantic cold start requires live --record-inputs and --time-log recorders for the continuation\n");
                SemanticSnapshot_free(coldSnapshot);
                exit(1);
            }
            if (!InputRecording_reanchorAtCheckpoint(globalInputRecording,
                    args.semanticSeedInputRecordingPath, globalInputRecording->recordFilePath,
                    runner->frameCount, oracleContinuation)) {
                logError("Semantic cold start input recording seed re-anchor failed\n");
                SemanticSnapshot_free(coldSnapshot);
                exit(1);
            }
            if (!TimeRecording_reanchorAtCheckpoint(globalTimeRecording,
                    args.semanticSeedTimeLogPath, globalTimeRecording->recordFilePath,
                    runner->frameCount, oracleContinuation)) {
                logError("Semantic cold start time recording seed re-anchor failed\n");
                SemanticSnapshot_free(coldSnapshot);
                exit(1);
            }
            // Same workspace invariant as the warm-load path: the re-anchored
            // recorders own an empty current segment starting at the restored
            // frame, and the mutable live/ files must say so immediately -
            // the seed bytes copied pre-launch are checkpoint lineage, not
            // current continuation, and must not masquerade as it.
            if (!saveStatePersistCurrentEmptySegment("cold start", runner->frameCount)) {
                logError("Semantic cold start continuing with stale mutable live recording artifacts\n");
            }
            if (oracleContinuation && coldSnapshot->audi != nullptr) {
                semanticRebuildVirtualAudioFromAudi(runner, coldSnapshot->audi);
            } else if (oracleContinuation && runner->frameCount > 0) {
                const TimeFrame* terminalTimeFrame = TimeRecording_terminalContinuationFrame(globalTimeRecording);
                if (terminalTimeFrame != nullptr) {
                    arrfree(runner->virtualAudioPositions);
                    runner->virtualAudioPositions = nullptr;
                    repeat(arrlen(terminalTimeFrame->audioTrackPositions), positionIndex) {
                        arrput(runner->virtualAudioPositions, terminalTimeFrame->audioTrackPositions[positionIndex]);
                    }
                    runner->virtualAudioPositionsActive = true;
                }
            }
            runner->timeEventRecordingEnabled = globalTimeRecording->isRecording;
            Runner_clearObservedRandomizeSeeds(runner);
            semanticArmInputNeutralization(coldSnapshot->inpt);
            inputFrameCount = runner->frameCount;
            SemanticInstall_rebaseVirtualTimeRelease(runner, nowRealtimeNanos(), nowNanos());
            if (!oracleContinuation) Runner_releaseVirtualTimeFrame(runner);
            bool coldReadyOk = true;
            if (args.semanticColdStartReadyFilePath != nullptr) {
                coldReadyOk = saveStateWriteSemanticColdStartReady(
                    args.semanticColdStartReadyFilePath, runner->frameCount,
                    args.restoreSemanticSnapshotPath);
            }
            if (!coldReadyOk) {
                logError("Semantic cold start readiness evidence write failed for '%s'\n",
                    args.semanticColdStartReadyFilePath);
                SemanticSnapshot_free(coldSnapshot);
                exit(1);
            }
            logInfo("Semantic cold start installed frame %d from %s; input recording resumes at frame %d\n",
                runner->frameCount, args.restoreSemanticSnapshotPath, inputFrameCount);
            SemanticSnapshot_free(coldSnapshot);
        } else {
            TimeRecording_prepareInit(globalTimeRecording, runner);
            Runner_initFirstRoom(runner);
            TimeRecording_finishInit(globalTimeRecording, runner);
        }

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
#if ENABLE_P1B_SPIKES
        bool spikeGraphDumpCompleted = false;
#endif
        SemanticInstall_setTestFaultStage(args.testFailSemanticInstallStage);
        SaveStateOperation* testControlOperations = nullptr;
        int32_t* testControlBoundaries = nullptr;
        char* testControlSlots = nullptr;
        bool* testControlConsumed = nullptr;
        bool* testControlRetryBlocked = nullptr;
        SaveStatePendingOp* opQueue = nullptr;
        if (testControlRequestCount > 0) {
            testControlOperations = (SaveStateOperation*) safeCalloc((size_t) testControlRequestCount, sizeof(SaveStateOperation));
            testControlBoundaries = (int32_t*) safeCalloc((size_t) testControlRequestCount, sizeof(int32_t));
            testControlSlots = (char*) safeCalloc((size_t) testControlRequestCount, 64);
            testControlConsumed = (bool*) safeCalloc((size_t) testControlRequestCount, sizeof(bool));
            testControlRetryBlocked = (bool*) safeCalloc((size_t) testControlRequestCount, sizeof(bool));
            repeat(testControlRequestCount, requestIndex) {
                if (!saveStateParseTestControlRequest(args.testSaveStateControlRequests[requestIndex],
                        &testControlOperations[requestIndex], &testControlBoundaries[requestIndex],
                        testControlSlots + (size_t) requestIndex * 64, 64)) {
                    logError("invalid test save-state control request '%s'\n", args.testSaveStateControlRequests[requestIndex]);
                    exit(1);
                }
            }
        }
        // The per-iteration op queue replaces the scalar pendingSaveStateOperation
        // handoff: playback-boundary, handback, hotkey, and automatic-autosave
        // ops plus every test-control op sharing one boundary all fire in pinned
        // precedence order instead of overwriting each other in one scalar slot.
        opQueue = (SaveStatePendingOp*) safeMalloc(sizeof(SaveStatePendingOp) * (size_t) (4 + (testControlRequestCount > 0 ? testControlRequestCount : 1)));
        bool captureSemanticFired = false;
        int64_t autosaveSteppedMicros = 0;
        // The retry budget counts retry authorizations still available to the
        // current trigger. Each failed automatic autosave consumes one when it
        // re-arms; when a failure arrives with none left the trigger is abandoned.
        int64_t autosaveRetrySteppedMicros = 0;
        int32_t autosaveRetryBudget = 0;
        int32_t autosaveRetryAttempt = 0;
        bool autosaveRetryPending = false;
        int32_t autosaveLastRoomIndex = runner->currentRoomIndex;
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
            // Semantic restore input transition (rr2-P1-1): the one-shot
            // neutralize runs BEFORE the live platform pump - running it after
            // would erase every live physical input delivered on this frame,
            // and SDL never emits KEYUP for an unseen KEYDOWN. The gate is
            // !runner->paused: F8 pausing keeps the flag armed with the
            // snapshot held-set preserved, and paused idle spins never enter
            // the transition. Playback suppression is defensive: the recorder
            // reload disengages playback at commit, so this only matters if a
            // foreign playback is somehow still applying frames.
            bool semanticNeutralizeRanThisFrame = false;
            bool semanticPlaybackApplying = globalInputRecording != nullptr &&
                InputRecording_isPlaybackActive(globalInputRecording);
            if (pendingSemanticInputNeutralization && !runner->paused && !semanticPlaybackApplying) {
                semanticNeutralizeInputPreserveMeta(runner);
                semanticNeutralizeRanThisFrame = true;
            }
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
            // P1a shape capture-neutralize-pump-emit-filter: with the live
            // pump complete, snapshot-held inputs that did not come back
            // physically receive exactly one truthful release edge. Physical
            // input the pump just delivered is untouched.
            if (semanticNeutralizeRanThisFrame) {
                restoreEmitNeutralizedReleases(runner, semanticNeutralizeKeyWasDown,
                    semanticNeutralizeMouseButtonWasDown, semanticNeutralizeGamepadButtonWasDown);
            }

            SaveStateOperation hotkeyOperation = saveStateFilterHotkeys(
                runner, &args, !restoreFastForwardActive, keyboardLastKeyBeforePlatformEvents);
            SaveStateOperation playbackBoundaryOperation = SAVE_STATE_OPERATION_NONE;
            SaveStateOperation handbackOperation = SAVE_STATE_OPERATION_NONE;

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
                Renderer_beginShaderTraceFrame(renderer);
                // The semantic neutralization transition consumes exactly on
                // the first stepped frame entering unrecorded live control.
                // The emission already happened pre-step so the release edges
                // are part of this frame's recorded input truth. A frame
                // stepped with 'O' while the runner stays paused could not run
                // the pre-pump neutralize (gated on !runner->paused), so the
                // surgical fallback emits releases for snapshot-held inputs
                // only, leaving every pumped live non-meta key intact.
                if (pendingSemanticInputNeutralization && !semanticPlaybackApplying) {
                    if (!semanticNeutralizeRanThisFrame) {
                        semanticEmitSurgicalReleases(runner);
                    }
                    pendingSemanticInputNeutralization = false;
                    logInfo("Restore: semantic input neutralization transition consumed at input frame %d (runner frame %d)\n",
                        inputFrameCount, runner->frameCount);
                }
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
                    if (neutralizeEndedPlaybackInput(runner, &args, &playbackBoundaryOperation)) {
                        shouldWindowClose = true;
                        continue;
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
                    handbackOperation = saveStateFilterHotkeys(
                        runner, &args, true, VK_NOKEY);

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
                        if (saveStateCountIntConversions(args.dumpJsonFilePattern) == 2) {
                            snprintf(filename, sizeof(filename), args.dumpJsonFilePattern,
                                saveStateGeneration, runner->frameCount);
                        } else {
                            snprintf(filename, sizeof(filename), args.dumpJsonFilePattern, runner->frameCount);
                        }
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
                        if (saveStateCountIntConversions(args.dumpJsonFilePattern) == 2) {
                            snprintf(filename, sizeof(filename), args.dumpJsonFilePattern,
                                saveStateGeneration, runner->frameCount);
                        } else {
                            snprintf(filename, sizeof(filename), args.dumpJsonFilePattern, runner->frameCount);
                        }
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
                captureScreenshot(0, args.screenshotPattern, saveStateGeneration, runner->frameCount, fbWidth, fbHeight, true);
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
            if (shouldStep) {
                shaderTraceWriteFrame(shaderTraceFile, renderer, saveStateGeneration, runner->frameCount);
            }

            // P1b spike: the canonical post-full-frame boundary. This is
            // deliberately BEFORE save-state control flush/request/wait below:
            // spec §2 defines that boundary as the first quiescent inter-frame
            // point. frameCount has already been incremented by the completed
            // Runner_step, so N here means frame N has finished. The writer
            // hard-asserts quiescence before serializing any bytes.
#if ENABLE_P1B_SPIKES
            spikeCliWriteDonorSliceAtPostFrameBoundary(runner, vm, &args, &spikeGraphDumpCompleted);
#endif
            saveStateWritePostFrameArtifacts(runner, &args, saveStateGeneration);
            bool automaticAutosavePending = false;
            bool autosaveTriggerActive = args.autosaveEnabled &&
                args.saveStateDir != nullptr && args.saveStateProtocolVersion == 2;
            if (autosaveTriggerActive && shouldStep && !restoreFastForwardActive) {
                if (runner->deltaTime > 0) {
                    autosaveSteppedMicros += runner->deltaTime;
                    if (autosaveRetryPending) autosaveRetrySteppedMicros += runner->deltaTime;
                }
                // Bare trigger detection never resets the cadence clock: only
                // autosave acceptance, restore commit, or abandonment may do so.
                if (runner->currentRoomIndex != autosaveLastRoomIndex) {
                    automaticAutosavePending = true;
                    autosaveLastRoomIndex = runner->currentRoomIndex;
                    autosaveRetryBudget = 3;
                    autosaveRetryAttempt = 0;
                    autosaveRetryPending = false;
                    autosaveRetrySteppedMicros = 0;
                    logInfo("SaveState: automatic autosave trigger fired on room transition to %d at frame %d\n",
                        runner->currentRoomIndex, runner->frameCount);
                } else if (!autosaveRetryPending && autosaveSteppedMicros >= 60000000LL) {
                    automaticAutosavePending = true;
                    autosaveRetryBudget = 3;
                    autosaveRetryAttempt = 0;
                    autosaveRetryPending = false;
                    autosaveRetrySteppedMicros = 0;
                    logInfo("SaveState: automatic autosave trigger fired after 60 seconds of stepped play at frame %d\n",
                        runner->frameCount);
                } else if (autosaveRetryPending && autosaveRetrySteppedMicros >= 5000000LL) {
                    automaticAutosavePending = true;
                    // The fired retry remains pending while its op is in flight:
                    // the outcome decides whether to clear, re-arm, or abandon it.
                    autosaveRetrySteppedMicros = 0;
                    logInfo("SaveState: automatic autosave retry attempt %d of 3 fired after 5 seconds of stepped play at frame %d\n",
                        autosaveRetryAttempt, runner->frameCount);
                }
            }
            if (args.captureSemanticPath != nullptr && runner->frameCount == args.captureSemanticFrame
                && !captureSemanticFired) {
                CaptureInstancesError captureError = {0};
                CaptureRequest captureRequest;
                memset(&captureRequest, 0, sizeof(captureRequest));
                captureRequest.captureLane = args.headless ? "headless-replay" : "interactive";
                captureRequest.artifactProvenance = "engine --capture-semantic post-full-frame boundary";
                captureRequest.engineCommit = BUTTERSCOTCH_COMMIT_HASH;
                captureRequest.semanticFeatureFlags = 0;
                captureRequest.error = &captureError;
                SemanticSnapshot* semanticSnapshot = Runner_captureSemantic(runner, &captureRequest);
                if (semanticSnapshot == nullptr) {
                    logError("Semantic capture failed at frame %d before artifact commit: %s\n",
                        runner->frameCount, captureError.message);
                    exit(1);
                }
                if (!vssnap_write_semantic(args.captureSemanticPath, semanticSnapshot)) {
                    logError("Semantic capture artifact commit failed at frame %d: %s\n",
                        runner->frameCount, capture_semantic_last_error());
                    SemanticSnapshot_free(semanticSnapshot);
                    exit(1);
                }
                logInfo("Semantic capture wrote %s at frame %d\n", args.captureSemanticPath, runner->frameCount);
                SemanticSnapshot_free(semanticSnapshot);
                captureSemanticFired = true;
            }
            // Assemble the per-iteration op queue in pinned precedence order:
            // playback-boundary -> handback -> hotkey -> automatic-autosave ->
            // test-control. Engine lifecycle transitions complete before external
            // control requests,
            // and every op observed at a shared boundary fires exactly once
            // (test-control ops via their consumed[] one-shot flag). A
            // committing v2 load supersedes the boundary and truncates the
            // drain, so later ops bound to the old timeline never fire.
            // Ops are not scanned while fast-forwarding because rewind access
            // to the recording is not neutralized there; they no longer
            // require a stepped frame, so ops landing on a paused frame still
            // fire exactly once.
            int32_t opQueueCount = 0;
            if (playbackBoundaryOperation != SAVE_STATE_OPERATION_NONE) {
                opQueue[opQueueCount].operation = playbackBoundaryOperation;
                opQueue[opQueueCount].slot[0] = '\0';
                opQueue[opQueueCount].testControlIndex = -1;
                opQueueCount++;
            }
            if (handbackOperation != SAVE_STATE_OPERATION_NONE) {
                opQueue[opQueueCount].operation = handbackOperation;
                opQueue[opQueueCount].slot[0] = '\0';
                opQueue[opQueueCount].testControlIndex = -1;
                opQueueCount++;
            }
            if (hotkeyOperation != SAVE_STATE_OPERATION_NONE) {
                opQueue[opQueueCount].operation = hotkeyOperation;
                opQueue[opQueueCount].slot[0] = '\0';
                opQueue[opQueueCount].testControlIndex = -1;
                opQueueCount++;
            }
            if (automaticAutosavePending) {
                opQueue[opQueueCount].operation = SAVE_STATE_OPERATION_AUTOSAVE;
                snprintf(opQueue[opQueueCount].slot, sizeof(opQueue[opQueueCount].slot), "autosave");
                opQueue[opQueueCount].testControlIndex = -1;
                opQueueCount++;
            }
            if (!restoreFastForwardActive) {
                repeat(testControlRequestCount, requestIndex) {
                    // A rejected capture is eligible again only after the
                    // timeline leaves its boundary. While paused/frozen at the
                    // same boundary this suppression prevents response-error
                    // spam; a later distinct arrival (rewind-style timelines)
                    // clears it and receives one fresh attempt.
                    if (testControlRetryBlocked[requestIndex] && testControlBoundaries[requestIndex] != inputFrameCount) {
                        testControlRetryBlocked[requestIndex] = false;
                    }
                    if (testControlConsumed[requestIndex] || testControlRetryBlocked[requestIndex]) continue;
                    if (testControlBoundaries[requestIndex] == inputFrameCount) {
                        opQueue[opQueueCount].operation = testControlOperations[requestIndex];
                        snprintf(opQueue[opQueueCount].slot, sizeof(opQueue[opQueueCount].slot), "%s",
                            testControlSlots + (size_t) requestIndex * 64);
                        opQueue[opQueueCount].testControlIndex = (int32_t) requestIndex;
                        opQueueCount++;
                    }
                }
            }
            bool testControlPauseAfterDrain = false;
            for (int32_t opIndex = 0; opIndex < opQueueCount; opIndex++) {
                SaveStatePendingOp* op = &opQueue[opIndex];
                bool isTestControlOp = op->testControlIndex >= 0;
                bool isCaptureOp = op->operation == SAVE_STATE_OPERATION_SNAPSHOT ||
                    op->operation == SAVE_STATE_OPERATION_AUTOSAVE;
                // Control ops burn their one-shot once the operation genuinely
                // starts. Capture ops are stricter still: their flag is burned
                // only when the controller accepts the staged artifact. Any
                // pre-publication NOT_STARTED outcome is not an operation at
                // all, so consumption is deferred and retries are merely blocked
                // while the timeline remains frozen at this boundary.
                if (isTestControlOp && !isCaptureOp) {
                    testControlConsumed[op->testControlIndex] = true;
                    testControlRetryBlocked[op->testControlIndex] = false;
                }
                bool keepRunning = true;
                bool committed = false;
                if (op->operation == SAVE_STATE_OPERATION_TEST_PAUSE) {
                    // The harness pause is a post-boundary continuation state,
                    // not an additional control-plane effect racing the ops in
                    // this drain. Applying it after the queue lets a committed
                    // restore at the same boundary hand back an actually paused
                    // continuation, which is exactly the frozen-inputFrameCount
                    // state the one-shot/truncation contracts must survive.
                    testControlPauseAfterDrain = true;
                } else if (op->operation >= SAVE_STATE_OPERATION_SNAPSHOT) {
                    SaveStateV2Outcome outcome = saveStateHandleV2Operation(
                        runner, &args, op->operation,
                        op->slot[0] != '\0' ? op->slot : nullptr, inputFrameCount,
                        &lastFrameStartTime, &lastFrameTime);
                    keepRunning = outcome != SAVE_STATE_V2_CLOSED && outcome != SAVE_STATE_V2_COMMITTED_CLOSED;
                    committed = outcome == SAVE_STATE_V2_COMMITTED || outcome == SAVE_STATE_V2_COMMITTED_CLOSED;
                    if (isTestControlOp && outcome == SAVE_STATE_V2_NOT_STARTED) {
                        testControlConsumed[op->testControlIndex] = false;
                        testControlRetryBlocked[op->testControlIndex] = true;
                        logInfo("SaveState: test-control op %d never started at input frame %d; one-shot consumption deferred\n",
                            (int) op->testControlIndex, inputFrameCount);
                    } else if (isTestControlOp && isCaptureOp) {
                        if (outcome == SAVE_STATE_V2_ACCEPTED) {
                            testControlConsumed[op->testControlIndex] = true;
                            testControlRetryBlocked[op->testControlIndex] = false;
                        } else if (outcome != SAVE_STATE_V2_CLOSED) {
                            testControlRetryBlocked[op->testControlIndex] = true;
                            logInfo("SaveState: capture test-control op %d was not accepted at input frame %d; one-shot consumption deferred\n",
                                (int) op->testControlIndex, inputFrameCount);
                        }
                    }
                    if (!isTestControlOp && op->operation == SAVE_STATE_OPERATION_AUTOSAVE) {
                        if (outcome == SAVE_STATE_V2_ACCEPTED) {
                            autosaveSteppedMicros = 0;
                            autosaveRetryBudget = 0;
                            autosaveRetryAttempt = 0;
                            autosaveRetryPending = false;
                            autosaveRetrySteppedMicros = 0;
                        } else if (outcome == SAVE_STATE_V2_NOT_STARTED || outcome == SAVE_STATE_V2_CONTINUE) {
                            if (autosaveRetryBudget > 0) {
                                autosaveRetryBudget--;
                                autosaveRetryAttempt++;
                                autosaveRetryPending = true;
                                autosaveRetrySteppedMicros = 0;
                                logInfo("SaveState: automatic autosave failed to commit at frame %d; retry attempt %d of 3 re-armed for 5 seconds of stepped play\n",
                                    runner->frameCount, autosaveRetryAttempt);
                            } else {
                                autosaveSteppedMicros = 0;
                                autosaveRetryAttempt = 0;
                                autosaveRetryPending = false;
                                autosaveRetrySteppedMicros = 0;
                                logWarn("SaveState: automatic autosave trigger abandoned at frame %d after 3 retry attempts failed to commit; cadence resumes from the next room transition or 60 seconds of stepped play\n",
                                    runner->frameCount);
                            }
                        }
                    }
                } else {
                    keepRunning = saveStateHandlePendingOperation(
                        runner, &args, op->operation, inputFrameCount,
                        &lastFrameStartTime, &lastFrameTime);
                }
                if (committed) {
                    // Frame-count continuity across the commit: the snapshot
                    // restored runner->frameCount to the checkpoint's capture
                    // frame N, and the control plane's input frame numbering
                    // resumes from exactly that truth. The recording re-anchor
                    // retained only the terminal frame N-1 as the segment
                    // anchor and opened a fresh segment at N, so the next
                    // stepped frame records at index N. Rewinding inputFrameCount across a
                    // load boundary must not re-fire the load: consumed[] is
                    // deliberately NOT cleared here - the truncation pass
                    // below is the only consumed[] mutation a commit performs.
                    inputFrameCount = runner->frameCount;
                    autosaveSteppedMicros = 0;
                    autosaveRetryBudget = 0;
                    autosaveRetryAttempt = 0;
                    autosaveRetryPending = false;
                    autosaveRetrySteppedMicros = 0;
                    autosaveLastRoomIndex = runner->currentRoomIndex;
                    // The semantic commit is also a live-control handback:
                    // mark the recording frame the continuation resumes at so
                    // the post-handback input probe can inject physical input
                    // events relative to it exactly like the v1 handback lane.
                    restoreHandbackRecordingFrame = inputFrameCount;
                    // Pause bookkeeping resyncs against the restored world as
                    // a fresh edge baseline: a paused restored continuation
                    // renders its pause overlay once on the first post-commit
                    // frame even if the pre-restore process was already
                    // paused, because the world behind the overlay is new.
                    wasPaused = false;
                    // The committing restore supersedes this boundary. Ops later
                    // in the same drain never fired in the old timeline, so mark
                    // them consumed as truncated rather than leaving them live
                    // to re-fire if inputFrameCount freezes at this boundary in
                    // the restored continuation.
                    for (int32_t truncatedIndex = opIndex + 1; truncatedIndex < opQueueCount; truncatedIndex++) {
                        SaveStatePendingOp* truncatedOp = &opQueue[truncatedIndex];
                        if (truncatedOp->testControlIndex < 0) {
                            if (truncatedOp->operation == SAVE_STATE_OPERATION_AUTOSAVE) {
                                logInfo("SaveState: automatic autosave truncated by committed restore at input frame %d\n",
                                    inputFrameCount);
                            }
                            continue;
                        }
                        testControlConsumed[truncatedOp->testControlIndex] = true;
                        testControlRetryBlocked[truncatedOp->testControlIndex] = false;
                        logInfo("SaveState: test-control op %d truncated by committed restore at input frame %d\n",
                            (int) truncatedOp->testControlIndex, inputFrameCount);
                    }
                    // A restore that committed and closed in the same drain must
                    // still run the full commit handling above: the truncation
                    // diagnostic is ratified never-silent, and the close only
                    // decides whether the process continues afterwards.
                    if (!keepRunning) shouldWindowClose = true;
                    break;
                }
                if (!keepRunning) {
                    shouldWindowClose = true;
                    break;
                }
            }
            if (testControlPauseAfterDrain) {
                Runner_setPaused(runner, true);
                logInfo("SaveState: test-control pause engaged at input frame %d (runner frame %d)\n",
                    inputFrameCount, runner->frameCount);
            }

            if (args.testOracleFreezeAtFrame > 0 && runner->frameCount >= args.testOracleFreezeAtFrame) {
                logInfo("Oracle freeze at frame %d; process is parked without further game steps\n", runner->frameCount);
                while (true) {
                    platformSleepUntil(nowNanos() + 1000000ULL);
                }
            }
        }

        repeat(testControlRequestCount, requestIndex) {
            const char* finalState = testControlConsumed[requestIndex] ? "consumed"
                : testControlRetryBlocked[requestIndex] ? "retry-blocked"
                : "pending";
            logInfo("SaveState: test-control op %d final state %s at input frame %d (boundary %d)\n",
                (int) requestIndex, finalState, inputFrameCount, (int) testControlBoundaries[requestIndex]);
        }
        free(testControlOperations);
        free(testControlBoundaries);
        free(testControlSlots);
        free(testControlConsumed);
        free(testControlRetryBlocked);
        free(opQueue);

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
            if (shaderTraceFile != nullptr) {
                fclose(shaderTraceFile);
                shaderTraceFile = nullptr;
            }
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
    hmfree(args->dumpPostFrameJsonFrames);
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
    repeat(arrlen(args->bundleIncludeFiles), i) free(args->bundleIncludeFiles[i]);
    arrfree(args->bundleIncludeFiles);
    repeat(arrlen(args->gameArgs), i) free(args->gameArgs[i]);
    arrfree(args->gameArgs);
}
