#ifndef _BS_PLATFORMDEFS_H_
#define _BS_PLATFORMDEFS_H_

#include <stdbool.h>

#include "input_recording.h"
#include "runner.h"

// ===[ COMMAND LINE ARGUMENTS ]===

typedef struct {
  const char *name;
  YoYoOperatingSystem value;
} OsTypeNameEntry;

static const OsTypeNameEntry OS_TYPE_NAMES[] = {
    {"unknown", OS_UNKNOWN},
    {"windows", OS_WINDOWS},
    {"win32", OS_WINDOWS},
    {"macosx", OS_MACOSX},
    {"macos", OS_MACOSX},
    {"psp", OS_PSP},
    {"ios", OS_IOS},
    {"android", OS_ANDROID},
    {"symbian", OS_SYMBIAN},
    {"linux", OS_LINUX},
    {"winphone", OS_WINPHONE},
    {"tizen", OS_TIZEN},
    {"win8native", OS_WIN8NATIVE},
    {"wiiu", OS_WIIU},
    {"3ds", OS_3DS},
    {"psvita", OS_PSVITA},
    {"bb10", OS_BB10},
    {"ps4", OS_PS4},
    {"xboxone", OS_XBOXONE},
    {"ps3", OS_PS3},
    {"xbox360", OS_XBOX360},
    {"uwp", OS_UWP},
    {"amazon", OS_AMAZON},
    {"switch", OS_SWITCH},
};
#define OS_TYPE_NAMES_COUNT (sizeof(OS_TYPE_NAMES) / sizeof(OS_TYPE_NAMES[0]))

enum GraphicsAPI { SOFTWARE, MODERN_GL, LEGACY_GL, NOOP };

enum GlTextureFormat {
  GL_TEXTURE_FORMAT_RGBA,
  GL_TEXTURE_FORMAT_RGBA4,
  GL_TEXTURE_FORMAT_COMPRESSED_RGBA,
};

enum GlSurfaceFormat {
  GL_SURFACE_FORMAT_RGBA,
  GL_SURFACE_FORMAT_RGBA4,
};

extern enum GraphicsAPI gfx;

typedef struct {
  int key;
  // We need this dummy value, think that the ds_map is like a Java HashMap NOT
  // a HashSet (Which is funny, because in Java HashSets are backed by HashMaps
  // lol)
  bool value;
} FrameSetEntry;

#if defined(ENABLE_MODERN_GL) || defined(ENABLE_LEGACY_GL)
#define ENABLE_SCREENSHOTS
#endif

typedef enum {
  META_VISIBILITY_INVISIBLE = 0,
  META_VISIBILITY_AUTHENTIC = 1,
} MetaVisibilityMode;
typedef struct {
  const char *dataWinPath;
  const char
      *saveFolder; // null = default to the directory containing dataWinPath
  // stb_ds array of owned strings naming bundle-relative paths that remain
  // readable from the bundle directory when --save-folder is given. With an
  // explicit save folder the engine reads mutable state hermetically: every
  // relative read resolves inside the save area exclusively, except these
  // declared read-only Included Files (for example the game's shipped csv or
  // data tables), which keep the GameMaker save-first/bundle-fallback
  // resolution. Empty means total hermeticity; meaningless without
  // --save-folder because legacy runs derive the save area from the bundle
  // directory itself.
  char **bundleIncludeFiles;
#ifdef ENABLE_SCREENSHOTS
  const char *screenshotPattern;
  FrameSetEntry *screenshotFrames;
  const char *screenshotSurfacesPattern;
  FrameSetEntry *screenshotSurfacesFrames;
#endif
  FrameSetEntry *dumpFrames;
  FrameSetEntry *dumpJsonFrames;
  const char *dumpJsonFilePattern;
  // P1b Phase 2 post-full-frame oracle artifacts. dumpPostFrameJsonFrames is
  // the frame set; the JSON pattern and DIGS pattern both use exactly two
  // integer conversions in generation,frame order. The SURF sidecar path is
  // derived from the formatted DIGS path rather than having a separate flag.
  FrameSetEntry *dumpPostFrameJsonFrames;
  const char *dumpPostFrameJsonFilePattern;
  const char *dumpPostFrameDigsFilePattern;
  // P1b Phase 2 cold-start semantic install. The snapshot is installed after
  // Runner_create instead of Runner_initFirstRoom; the explicit seed artifacts
  // carry the checkpoint's terminal recording segment (not the full monolithic
  // prefix) and the recorder re-anchors onto it: generation continues at the
  // checkpoint frame with only the terminal frame retained as anchor.
  const char *restoreSemanticSnapshotPath;
  const char *semanticSeedInputRecordingPath;
  const char *semanticSeedTimeLogPath;
  // Optional controller evidence file for semantic cold start. The engine
  // atomically writes it only after install commit and checkpoint recording
  // re-anchor have both succeeded.
  const char *semanticColdStartReadyFilePath;
  // Production automatic autosave control. The product default is enabled;
  // runtime activation is additionally constrained to the v2 save-state
  // control plane because the trigger commits through that controller.
  // autosaveExplicitlyEnabled records a final explicit enable override so
  // argument validation can reject a requested trigger without v2 control.
  bool autosaveEnabled;
  bool autosaveExplicitlyEnabled;
#ifdef ENABLE_VM_TRACING
  StringBooleanEntry *varReadsToBeTraced;
  StringBooleanEntry *varWritesToBeTraced;
  StringBooleanEntry *functionCallsToBeTraced;
  StringBooleanEntry *alarmsToBeTraced;
  StringBooleanEntry *instanceLifecyclesToBeTraced;
  StringBooleanEntry *eventsToBeTraced;
  StringBooleanEntry *collisionsToBeTraced;
  StringBooleanEntry *opcodesToBeTraced;
  StringBooleanEntry *stackToBeTraced;
  StringBooleanEntry *tilesToBeTraced;
#endif
  StringBooleanEntry *disassemble;
  bool alwaysLogUnknownFunctions;
#ifdef ENABLE_VM_STUB_LOGS
  bool alwaysLogStubbedFunctions;
#endif
  bool headless;
  // Deterministic test mode: run headless while driving the real miniaudio
  // backend without an operating-system audio device.
  bool headlessAudioNull;
  bool traceFrames;
  bool printRooms;
  bool printObjects;
  bool printShaders;
  bool printDeclaredFunctions;
  bool printUnknownFunctions;
  int exitAtFrame;
#ifdef ENABLE_VM_TRACING
  int traceBytecodeAfterFrame;
#endif
  double speedMultiplier;
  double fastForwardSpeed;
  int seed;
  bool hasSeed;
  // Internal deterministic fallback for legacy playback logs lacking boot RNG
  // provenance. Unlike --seed, this does not select fixed-seed compatibility
  // mode or alter randomize() semantics; it only replaces host entropy.
  int playbackFallbackSeed;
  bool hasPlaybackFallbackSeed;
  bool debug;
  bool traceEventInherited;
  const char *recordInputsPath;
  const char *playbackInputsPath;
  // Companion time-environment log. In input-record mode this is written;
  // in input-playback mode it is read and virtualized. Playback+record loads
  // it first and may rewrite it with the observed continuation at shutdown.
  const char *timeLogPath;
  // Opt-in save-state control root. The engine uses <dir>/control as a
  // file-based IPC plane and reserves F9/F10/F11 for slot operations.
  const char *saveStateDir;
  // Opt-in stage-1 save-state restore. restoreSlot is metadata for the
  // orchestrating session layer; -1 means the vanilla interactive path.
  int restoreSlot;
  MetaVisibilityMode metaVisibility;
  // Internal orchestration handshake prefix. When set, the engine writes
  // "<prefix>.ready" at the exact first unrecorded frame and waits for
  // "<prefix>.ack" before stepping it, so the parent can commit file lineage.
  const char *restoreHandshakePath;
  // Internal orchestrator budget for the engine-side ack wait, milliseconds.
  int32_t restoreAckTimeoutMs;
  // Opt-in detached semantic capture. When both are set, the post-full-frame
  // boundary at captureSemanticFrame writes one VSSNAP1 artifact and continues.
  const char *captureSemanticPath;
  int32_t captureSemanticFrame;
  // Test-only post-handback probes. They are valid only together with
  // --restore-slot and exist so integration tests can prove that the live
  // interactive engine (not the Python orchestrator) observes restored file
  // bytes and responds to post-handback input. All null/negative means off.
  const char *testRestoreIniProbeFile;
  const char *testRestoreIniProbeSection;
  const char *testRestoreIniProbeKey;
  int32_t testPostHandbackInputKey;
  int32_t testPostHandbackInputStartFrame;
  int32_t testPostHandbackInputHoldFrames;
  // Test-only deterministic control-plane requests, as an stb_ds array of
  // owned "operation@input_frame_count" strings. They exercise the exact same
  // flush/request/wait path as a live hotkey without putting meta keys into
  // playback artifacts. Empty means off.
  char **testSaveStateControlRequests;
  // Test-only oracle controls. Deterministic continuation keeps time
  // virtualized after a time log exhausts by repeating its terminal frame
  // delta; the freeze frame parks the process after that frame's artifacts
  // without stepping again. Neither is valid in user-facing interactive runs.
  bool testDeterministicContinuationTime;
  int32_t testOracleFreezeAtFrame;
  // Test-only compatibility switch for corpus/regression routes recorded
  // when upstream armed legacy debug keys unconditionally. Unlike --debug,
  // this does not enable the visual overlay or alter player-mode pause UI.
  bool testLegacyDebugKeys;
  // Save-state control-plane protocol generation. 1 (the default) is the
  // legacy quicksave/quickload/rewind scalar lane; 2 enables the semantic
  // snapshot/load/select/autosave six-step restore handshake. Every v2
  // behavior — request version, op parsing, capture write path, handshake
  // files — is gated on this field so the v1 lane is byte-identical.
  int32_t saveStateProtocolVersion;
  // Test-only fault injection for the semantic install handshake. One of
  // "decode", "preflight", "staging", "post-teardown", "surface-alloc", or
  // "audio-realize"; the first three fail the pre-commit prepare pipeline at
  // the named stage boundary, "post-teardown" fails Runner_commitSemanticInstall
  // at entry immediately after teardown, and the last two fail their named
  // post-validation realization allocation step. Null means off. Meaningful
  // only with --save-state-protocol v2.
  const char *testFailSemanticInstallStage;
  // Test-only pre-publication flush fault. One of "snapshot", "load", or
  // "autosave"; the matching v2 operation behaves exactly as if its local
  // input/time recording flush failed before request.json exists. Null means
  // off. Meaningful only with --save-state-protocol v2.
  const char *testFailSaveStateFlushOperation;
  // Test-only cap for the pre-publication flush fault above. Zero means the
  // fault stays persistent; a positive value disarms it after that many
  // injected failures. Valid only together with
  // testFailSaveStateFlushOperation.
  int32_t testFailSaveStateFlushMaxFailures;
  // Test-only save-state memory evidence. At every accepted v2 capture
  // boundary the engine logs input/time live segment lengths before/after the
  // segment cut plus process RSS. False means off.
  bool testSaveStateMemoryLog;
#if ENABLE_P1B_SPIKES
  // P1b Phase 0 spike: donor-slice graph dump writer. When both are set, the
  // post-full-frame boundary at the matching frameCount walks the live
  // global/instances/struct/statics/ds-grid object graph, encodes it through
  // the spike graph codec, writes the bytes to spikeGraphDumpPath, and
  // continues normally. Null/-1 means off. This writer remains output-only;
  // the inventory reader below intentionally uses a distinct input flag.
  const char *spikeGraphDumpPath;
  int32_t spikeGraphDumpFrame;
  // P1b Phase 0 spike: joint builtin reverse-identity + array owner-token
  // inventory. spikeBuiltinInventoryPath is the JSON OUTPUT path and
  // spikeGraphInputPath is the existing donor graph INPUT bytes; keeping the
  // reader flag distinct from spikeGraphDumpPath prevents accidental donor
  // overwrite. Null means off.
  const char *spikeBuiltinInventoryPath;
  const char *spikeGraphInputPath;
#endif
  enum GraphicsAPI renderer;
  YoYoOperatingSystem osType;
  int32_t windowWidth,
      windowHeight; // 0 = auto (gen8 default, or the console-native size for
                    // console os-types)
  float widescreenAspect; // "widescreen hack" target aspect ratio
                          // (width/height), 0 = disabled
  char **gameArgs;        // stb_ds array of owned strings, gameArgs[0] = runner
                          // executable path
  bool lazyRooms;
  StringBooleanEntry *eagerRooms; // stb_ds string-keyed set of room names
  bool lazyTextures;
  bool lazyAudio;
  DataWinLoadType loadType;
  int profilerFramesBetween; // 0 = disabled
#ifdef ENABLE_VM_OPCODE_PROFILER
  bool opcodeProfiler;
#endif
  bool disableLogColours;
#if defined(ENABLE_LEGACY_GL) || defined(ENABLE_MODERN_GL)
  enum GlTextureFormat glTextureFormat;
  enum GlSurfaceFormat glSurfaceFormat;
#endif
  bool fullscreen;
} CommandLineArgs;

bool platformInit(int32_t reqW, int32_t reqH, const char *title, bool headless,
                  bool fullscreen);
void platformInitFunctions(Runner *);
void platformExit(void);
void platformSwapBuffers(void);
void *platformGetProcAddress(const char *name);
bool platformHandleEvents(void);
#if defined(USE_SDL2) && !defined(PLATFORM_SWITCH)
// Test-only hook used by restore integration coverage. It queues a key event
// in the real SDL event queue so the ordinary platformHandleEvents pump must
// perform SDL keysym translation and RunnerKeyboard delivery. Returns false
// when the GML key has no SDL keysym mapping or SDL rejects the event.
bool platformTestPushKeyEvent(int32_t gmlKeyCode, bool keyDown);
#endif
void platformGetMousePos(double *xPos, double *yPos);
bool platformGetWindowSize(int32_t *outW, int32_t *outH);
bool platformGetScaledWindowSize(int32_t *outW, int32_t *outH);
void platformSetWindowSize(int32_t width, int32_t height);
void platformSetWindowTitle(const char *title);
void platformSleepUntil(uint64_t time);
bool platformGetWindowPosition(int32_t *outX, int32_t *outY);
void platformSetWindowPosition(int32_t x, int32_t y);
bool platformGetDisplaySize(int32_t *outW, int32_t *outH);
void platformSetVSync(bool enabled);

extern InputRecording *globalInputRecording;

// ===[ GL Versions ]===
static const struct {
  uint8_t major, minor;
  bool gles;
} GLCommon_versions[] = {
/* Desktop GL */
#ifndef DISABLE_DESKTOP_GL
    {4, 6, false},
    {4, 5, false},
    {4, 4, false},
    {4, 3, false},
    {4, 2, false},
    {4, 1, false},
    {4, 0, false},
    {3, 3, false},
    {3, 2, false},
    {3, 1, false},
    {3, 0, false},
    {2, 1, false},
    {2, 0, false},
#endif
#ifndef USE_GLFW2
    /* GLES */
    {3, 2, true},
    {3, 1, true},
    {3, 0, true},
    {2, 0, true},
#endif
};

#endif /* _BS_PLATFORMDEFS_H_ */
