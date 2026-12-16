#include <getopt.h>
#include <loop.h>

#include "../../vendor/tinyfd/tinyfiledialogs.h"
#include "path_utils.h"
#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif
static bool parseOsTypeArg(const char *s, YoYoOperatingSystem *out) {
  forEach(const OsTypeNameEntry, entry, OS_TYPE_NAMES, OS_TYPE_NAMES_COUNT) {
    if (strcmp(s, entry->name) == 0) {
      *out = entry->value;
      return true;
    }
  }
  return false;
}

static void printOsTypeNames(FILE *out) {
  forEachIndexed(const OsTypeNameEntry, entry, i, OS_TYPE_NAMES,
                 OS_TYPE_NAMES_COUNT) {
    fprintf(out, "%s%s", i > 0 ? ", " : "", entry->name);
  }
}

static bool validGenerationFramePattern(const char *pattern) {
  if (pattern == nullptr || pattern[0] == '\0')
    return false;
  int conversions = 0;
  for (const char *cursor = pattern; *cursor != '\0'; cursor++) {
    if (*cursor != '%')
      continue;
    if (cursor[1] == '%') {
      cursor++;
      continue;
    }
    if (cursor[1] != 'd')
      return false;
    conversions++;
    cursor++;
  }
  return conversions == 2;
}

static int scanScreenshotIntConversions(const char *pattern) {
  if (pattern == nullptr)
    return -1;
  int conversions = 0;
  for (const char *cursor = pattern; *cursor != '\0'; cursor++) {
    if (*cursor != '%')
      continue;
    cursor++;
    if (*cursor == '\0')
      return -1;
    if (*cursor == '%')
      continue;
    while (*cursor == '-' || *cursor == '+' || *cursor == '0' ||
           *cursor == ' ' || *cursor == '#') {
      cursor++;
    }
    if (*cursor == '*')
      return -1;
    while (*cursor >= '0' && *cursor <= '9')
      cursor++;
    if (*cursor == '.') {
      cursor++;
      if (*cursor == '*')
        return -1;
      while (*cursor >= '0' && *cursor <= '9')
        cursor++;
    }
    if (*cursor == 'h' || *cursor == 'l' || *cursor == 'j' || *cursor == 'z' ||
        *cursor == 't' || *cursor == 'L')
      return -1;
    if (*cursor != 'd' && *cursor != 'i')
      return -1;
    conversions++;
  }
  return conversions;
}

static bool validScreenshotPattern(const char *pattern) {
  if (pattern == nullptr || pattern[0] == '\0')
    return false;
  int conversions = scanScreenshotIntConversions(pattern);
  return conversions >= 0 && conversions <= 2;
}

static void printUsage(const char *argv0) {
  logInfo(
      "Usage: %s <path to data.win or game.unx>\n"
      "    --help                                 - Show this message\n"
#ifdef ENABLE_SCREENSHOTS
      "    --screenshot <filename>                - Specify the filename for "
      "screenshots\n"
      "    --screenshot-at-frame <frame>          - Take a screenshot at the "
      "specified frame\n"
      "    --screenshot-surfaces <filename>       - Take a screenshot of all "
      "surfaces at the specified frame\n"
      "    --screenshot-surfaces-at-frame <frame> - Specify the filename for "
      "surface screenshots\n"
#endif
#ifndef USE_GLFW2
      "    --headless                             - Launch without a window\n"
      "    --headless-audio-null                  - Launch headless with "
      "deterministic null-device audio\n"
#endif
      "    --print-rooms                          - Print all rooms in the "
      "game and exit\n"
      "    --print-objects                        - Print all objects in the "
      "game and exit\n"
      "    --print-shaders                        - Print all shaders in the "
      "game and exit\n"
      "    --print-declared-functions             - Print all declared "
      "functions in the game and exit\n"
      "    --print-unknown-functions              - Print all unknown "
      "functions used by the game and exit\n"
#ifdef ENABLE_VM_TRACING
      "    --trace-variable-reads                 - Trace variable reads\n"
      "    --trace-variable-writes                - Trace variable writes\n"
      "    --trace-function-calls                 - Trace function calls\n"
      "    --trace-alarms                         - Trace alarms\n"
      "    --trace-instance-lifecycles            - Trace instance creations "
      "and deletions\n"
      "    --trace-events                         - Trace events\n"
      "    --trace-collisions                     - Trace collisions between "
      "instances\n"
      "    --trace-event-inherited                - Trace event inherited "
      "calls\n"
      "    --trace-tiles                          - Trace drawn tiles\n"
      "    --trace-opcodes                        - Trace opcodes\n"
      "    --trace-stack                          - Trace stack\n"
#endif
      "    --trace-frames                         - Log frametimes\n"
      "    --always-log-unknown-functions         - Always log unknown "
      "function calls instead of once per script\n"
#ifdef ENABLE_VM_STUB_LOGS
      "    --always-log-stubbed-functions         - Always log stubbed "
      "function calls instead of once per script\n"
#endif
      "    --exit-at-frame <frame>                - Exit at the specified "
      "frame\n"
#ifdef ENABLE_VM_TRACING
      "    --trace-bytecode-after-frame <frame>   - Delay stack and opcode "
      "tracing until the specified frame\n"
#endif
      "    --dump-frame <frame>                   - Dump the runner state at "
      "the specified frame\n"
      "    --dump-frame-json <frame>              - Dump the runner state in "
      "json at the specified frame\n"
      "    --dump-frame-json-file <file>          - Specify an output file for "
      "runner state dumps\n"
      "    --speed <speed>                        - Set a normal speed "
      "multiplier\n"
      "    --fast-forward-speed <speed>           - Set a fast-forward speed "
      "multiplier\n"
      "    --seed <seed>                          - Test-only override for the "
      "boot random seed (interactive sessions normally use recorded/entropy "
      "provenance)\n"
      "    --playback-fallback-seed <seed>        - Internal deterministic "
      "fallback for legacy playback logs without boot RNG provenance\n"
      "    --debug                                - Enable debug mode\n"
      "    --disassemble <script>                 - Disassemble the specified "
      "script and print to console (* disassembles all)\n"
      "    --record-inputs <file>                 - Record keyboard, mouse, "
      "and gamepad inputs to a file\n"
      "    --playback-inputs <file>               - Playback input from file\n"
      "    --time-log <file>                      - Record or virtualize the "
      "per-frame time environment (mode follows input recording/playback)\n"
      "    --capture-semantic <file>            - Write one detached semantic "
      "VSSNAP1 artifact (requires --capture-semantic-frame)\n"
      "    --capture-semantic-frame <frame>     - Post-full-frame frame to "
      "capture (requires --capture-semantic)\n"
#if ENABLE_P1B_SPIKES
      "    --spike-graph-dump <file>              - P1b spike: write the "
      "donor-slice graph dump to a file (requires --spike-graph-dump-frame)\n"
      "    --spike-graph-dump-frame <frame>       - P1b spike: frame whose "
      "post-full-frame boundary is dumped (requires --spike-graph-dump)\n"
      "    --spike-builtin-inventory <file>         - P1b spike: write builtin "
      "reverse-identity + owner-token inventory JSON (requires "
      "--spike-graph-input)\n"
      "    --spike-graph-input <file>             - P1b spike: read an "
      "existing donor graph dump for inventory (requires "
      "--spike-builtin-inventory)\n"
#endif
      "    --save-state-dir <directory>           - Enable save-state "
      "slots/control plane (F9 snapshot, F10 load, F11 select)\n"
      "    --enable-autosave                      - Enable automatic autosave "
      "cadence (default; requires the v2 control plane when explicit)\n"
      "    --disable-autosave                     - Disable automatic autosave "
      "cadence for oracle and harness lanes\n"
      "    --test-fail-save-state-flush-operation <op> - Test-only persistent "
      "pre-publication recording-flush fault for snapshot|load|autosave\n"
      "    --test-fail-save-state-flush-max-failures <N> - Test-only disarm "
      "the injected flush fault after N failures (requires "
      "--test-fail-save-state-flush-operation)\n"
      "    --restore-slot <slot>                  - Fast-forward the recorded "
      "input/time tail, then hand back realtime interactive control\n"
      "    --meta-visibility <mode>               - Restore lineage "
      "visibility: invisible only in P1a (authentic is deferred to P1b and "
      "rejected)\n"
      "    --renderer <renderer>                  - Set the rendering API\n"
      "    --lazy-rooms                           - Lazily load rooms, "
      "increases load times but reduces memory usage\n"
      "    --fullscreen                           - Launch in fullscreen mode\n"
      "    --eager-room <rooms>                   - When --lazy-rooms is set, "
      "keep these rooms always in memory\n"
      "    --os-type <os>                         - Set the reported OS type\n"
      "    --window-size <dimentions>             - Set a custom window size\n"
      "    --widescreen-hack <aspect ratio>       - Set a custom aspect ratio\n"
      "    --profile-gml-scripts                  - Log which GML scripts are "
      "the heaviest in terms of time and executed instructions\n"
      "    --save-folder <directory>              - Set the directory will "
      "save files will be stored\n"
      "    --bundle-include-file <path>           - Declare a bundle-relative "
      "read-only Included File (repeatable). With --save-folder, only these "
      "paths may still be read from the bundle directory; every other "
      "relative read resolves inside the save folder exclusively\n"
      "    --game-args <args>                     - Arguments to pass to the "
      "game\n"
      "    --lazy-textures                        - Load textures into VRAM on "
      "first use, improving startup times\n"
#if defined(ENABLE_MODERN_GL) || defined(ENABLE_LEGACY_GL)
      "    --texture-format <format>              - Specify the texture format "
      "to use (default: 32bpp)\n"
      "    --surface-format <format>              - Specify the surface (FBO) "
      "format to use: 16bpp or 32bpp (default: follow --texture-format)\n"
#endif
      "    --lazy-audio                           - Load audio into RAM on "
      "first use, reducing memory usage\n"
      "    --load-type <type>                     - Specify how data.win is "
      "loaded, per-chunk or all at once\n"
      "    --disable-log-colours                  - Disable colours for "
      "warning, error, and debug logs\n"
      "    --disable-log-colors                   - Same as "
      "--disable-log-colours, but different spelling\n"
#ifdef ENABLE_VM_OPCODE_PROFILER
      "    --profile-opcodes                      - Rank which GML opcodes "
      "were executed the most\n"
#endif
      ,
      argv0);
}

void parseCommandLineArgs(CommandLineArgs *args, int argc, char *argv[]) {
  ZERO_STRUCT(*args);

  static struct option longOptions[] = {
      {"help", no_argument, nullptr, 'H'},
#ifdef ENABLE_SCREENSHOTS
      {"screenshot", required_argument, nullptr, 's'},
      {"screenshot-at-frame", required_argument, nullptr, 'f'},
      {"screenshot-surfaces", required_argument, nullptr, 'U'},
      {"screenshot-surfaces-at-frame", required_argument, nullptr, 'V'},
#endif
      {"headless", no_argument, nullptr, 'h'},
      {"headless-audio-null", no_argument, nullptr, 1040},
      {"print-rooms", no_argument, nullptr, 'r'},
      {"print-objects", no_argument, nullptr, 'b'},
      {"print-shaders", no_argument, nullptr, 998},
      {"print-declared-functions", no_argument, nullptr, 'p'},
      {"print-unknown-functions", no_argument, nullptr, 'u'},
#ifdef ENABLE_VM_TRACING
      {"trace-variable-reads", required_argument, nullptr, 'R'},
      {"trace-variable-writes", required_argument, nullptr, 'W'},
      {"trace-function-calls", required_argument, nullptr, 'c'},
      {"trace-alarms", required_argument, nullptr, 'a'},
      {"trace-instance-lifecycles", required_argument, nullptr, 'l'},
      {"trace-events", required_argument, nullptr, 'e'},
      {"trace-collisions", required_argument, nullptr, 'C'},
      {"trace-event-inherited", no_argument, nullptr, 'E'},
      {"trace-tiles", required_argument, nullptr, 'T'},
      {"trace-opcodes", required_argument, nullptr, 'o'},
      {"trace-stack", required_argument, nullptr, 'S'},
#endif
      {"trace-frames", no_argument, nullptr, 'k'},
      {"always-log-unknown-functions", no_argument, nullptr, 'y'},
#ifdef ENABLE_VM_STUB_LOGS
      {"always-log-stubbed-functions", no_argument, nullptr, 'Y'},
#endif
      {"exit-at-frame", required_argument, nullptr, 'x'},
#ifdef ENABLE_VM_TRACING
      {"trace-bytecode-after-frame", required_argument, nullptr, 'F'},
#endif
      {"dump-frame", required_argument, nullptr, 'd'},
      {"dump-frame-json", required_argument, nullptr, 'j'},
      {"dump-frame-json-file", required_argument, nullptr, 'J'},
      {"speed", required_argument, nullptr, 'M'},
      {"fast-forward-speed", required_argument, nullptr, 'X'},
      {"seed", required_argument, nullptr, 'Z'},
      {"playback-fallback-seed", required_argument, nullptr, 1021},
      {"debug", no_argument, nullptr, 'D'},
      {"disassemble", required_argument, nullptr, 'A'},
      {"record-inputs", required_argument, nullptr, 'I'},
      {"playback-inputs", required_argument, nullptr, 'P'},
      {"time-log", required_argument, nullptr, 1005},
      {"restore-slot", required_argument, nullptr, 1006},
      {"meta-visibility", required_argument, nullptr, 1007},
      {"restore-handshake", required_argument, nullptr, 1008},
      {"restore-ack-timeout-ms", required_argument, nullptr, 1009},
      {"test-restore-ini-probe-file", required_argument, nullptr, 1010},
      {"test-restore-ini-probe-section", required_argument, nullptr, 1011},
      {"test-restore-ini-probe-key", required_argument, nullptr, 1012},
      {"test-post-handback-input-key", required_argument, nullptr, 1013},
      {"test-post-handback-input-start-frame", required_argument, nullptr,
       1014},
      {"test-post-handback-input-hold-frames", required_argument, nullptr,
       1015},
      {"save-state-dir", required_argument, nullptr, 1016},
      {"test-save-state-control-request", required_argument, nullptr, 1017},
      {"test-deterministic-continuation-time", no_argument, nullptr, 1018},
      {"test-oracle-freeze-at-frame", required_argument, nullptr, 1019},
      {"test-legacy-debug-keys", no_argument, nullptr, 1020},
      {"capture-semantic", required_argument, nullptr, 1026},
      {"capture-semantic-frame", required_argument, nullptr, 1027},
      {"save-state-protocol", required_argument, nullptr, 1028},
      {"test-fail-semantic-install-stage", required_argument, nullptr, 1029},
      {"test-fail-save-state-flush-operation", required_argument, nullptr,
       1030},
      {"test-fail-save-state-flush-max-failures", required_argument, nullptr,
       1044},
      {"restore-semantic-snapshot", required_argument, nullptr, 1031},
      {"dump-post-frame-json", required_argument, nullptr, 1032},
      {"dump-post-frame-json-file", required_argument, nullptr, 1033},
      {"dump-post-frame-digs-file", required_argument, nullptr, 1034},
      {"semantic-seed-input-recording", required_argument, nullptr, 1035},
      {"semantic-seed-time-log", required_argument, nullptr, 1036},
      {"test-enable-autosave-trigger", no_argument, nullptr, 1037},
      {"enable-autosave", no_argument, nullptr, 1042},
      {"disable-autosave", no_argument, nullptr, 1043},
      {"semantic-cold-start-ready-file", required_argument, nullptr, 1038},
      {"bundle-include-file", required_argument, nullptr, 1039},
      {"test-save-state-memory-log", no_argument, nullptr, 1041},
#if ENABLE_P1B_SPIKES
      {"spike-graph-dump", required_argument, nullptr, 1022},
      {"spike-graph-dump-frame", required_argument, nullptr, 1023},
      {"spike-builtin-inventory", required_argument, nullptr, 1024},
      {"spike-graph-input", required_argument, nullptr, 1025},
#endif
      {"renderer", required_argument, nullptr, 'g'},
      {"fullscreen", no_argument, nullptr, 4101},
      {"lazy-rooms", no_argument, nullptr, 'z'},
      {"eager-room", required_argument, nullptr, 'G'},
      {"os-type", required_argument, nullptr, 'O'},
      {"window-size", required_argument, nullptr, 'w'},
      {"widescreen-hack", optional_argument, nullptr, 1000},
      {"profile-gml-scripts", required_argument, nullptr, 'q'},
      {"save-folder", required_argument, nullptr, 'B'},
      {"game-args", required_argument, nullptr, 'N'},
      {"lazy-textures", no_argument, nullptr, 'L'},
#if defined(ENABLE_MODERN_GL) || defined(ENABLE_LEGACY_GL)
      {"texture-format", required_argument, nullptr, 'v'},
      {"surface-format", required_argument, nullptr, 1004},
#endif
      {"lazy-audio", no_argument, nullptr, 'K'},
      {"load-type", required_argument, nullptr, 999},
      {"disable-log-colours", no_argument, nullptr, 1003},
      {"disable-log-colors", no_argument, nullptr, 1003},
#ifdef ENABLE_VM_OPCODE_PROFILER
      {"profile-opcodes", no_argument, nullptr, 'Q'},
#endif
      {nullptr, 0, nullptr, 0}};

#ifdef ENABLE_SCREENSHOTS
  args->screenshotFrames = nullptr;
#endif
  args->exitAtFrame = -1;
  args->captureSemanticFrame = -1;
  args->saveStateProtocolVersion = 1;
  args->autosaveEnabled = true;
  args->autosaveExplicitlyEnabled = false;
  args->testFailSaveStateFlushOperation = nullptr;
  args->testFailSaveStateFlushMaxFailures = 0;
#if ENABLE_P1B_SPIKES
  args->spikeGraphDumpFrame = -1;
#endif
  args->restoreSlot = -1;
  args->metaVisibility = META_VISIBILITY_INVISIBLE;
  args->restoreAckTimeoutMs = 15000;
  args->testPostHandbackInputKey = -1;
  args->testPostHandbackInputStartFrame = -1;
  args->testPostHandbackInputHoldFrames = 0;
#ifdef ENABLE_VM_TRACING
  args->traceBytecodeAfterFrame = 0;
#endif
  args->speedMultiplier = 1.0;
  args->fastForwardSpeed = 0.0;
  args->osType = OS_WINDOWS;
  args->profilerFramesBetween = 0;
  args->loadType = DATAWINLOADTYPE_LOAD_IN_MEMORY_AHEAD_OF_TIME;
  args->disableLogColours = !isatty(1); // 1 == stdout
  // TODO: detect available driver features
  // at runtime to improve defaults.
#if defined(ENABLE_MODERN_GL)
  args->renderer = MODERN_GL;
#elif defined(ENABLE_LEGACY_GL)
  args->renderer = LEGACY_GL;
#elif defined(ENABLE_SW_RENDERER)
  args->renderer = SOFTWARE;
#else
  args->renderer = NOOP;
#endif

  // We need this if we run the parseCommandLineArgs on the same process twice
  optind = 0;
  bool metaVisibilityExplicit = false;
  int opt;
  while ((opt = getopt_long(argc, argv, "", longOptions, nullptr)) != -1) {
    switch (opt) {
    case 'H':
      printUsage(argv[0]);
      exit(0);
#ifdef ENABLE_SCREENSHOTS
    case 's':
      args->screenshotPattern = optarg;
      break;
    case 'f': {
      char *endPtr;
      int frame = strtol(optarg, &endPtr, 10);
      if (*endPtr != '\0' || 0 > frame) {
        logError("Invalid frame number '%s'\n", optarg);
        exit(1);
      }

      hmput(args->screenshotFrames, frame, true);
      break;
    }
    case 'U':
      args->screenshotSurfacesPattern = optarg;
      break;
    case 'V': {
      char *endPtr;
      int frame = strtol(optarg, &endPtr, 10);
      if (*endPtr != '\0' || 0 > frame) {
        logError(
            "Invalid frame number '%s' for --screenshot-surfaces-at-frame\n",
            optarg);
        exit(1);
      }
      hmput(args->screenshotSurfacesFrames, frame, true);
      break;
    }
#endif
    case 'h':
      args->headless = true;
      break;
    case 1040:
      args->headless = true;
      args->headlessAudioNull = true;
      break;
    case 'r':
      args->printRooms = true;
      break;
    case 'b':
      args->printObjects = true;
      break;
    case 998: {
      args->printShaders = true;
      break;
    }
    case 'p':
      args->printDeclaredFunctions = true;
      break;
    case 'u':
      args->printUnknownFunctions = true;
      break;
    case 'L':
      args->lazyTextures = true;
      break;
    case 'K':
      args->lazyAudio = true;
      break;
#if defined(ENABLE_LEGACY_GL) || defined(ENABLE_MODERN_GL)
    case 'v':
      if (strcmp(optarg, "16bpp") == 0) {
        args->glTextureFormat = GL_TEXTURE_FORMAT_RGBA4;
      } else if (strcmp(optarg, "32bpp") == 0) {
        args->glTextureFormat = GL_TEXTURE_FORMAT_RGBA;
      } else {
#if !(defined(PLATFORM_ANDROID) || defined(PLATFORM_VITA) ||                   \
      defined(PLATFORM_SWITCH) || defined(PLATFORM_WEB))
        if (strcmp(optarg, "compressed") == 0) {
          args->glTextureFormat = GL_TEXTURE_FORMAT_COMPRESSED_RGBA;
        }
#endif
      }
      break;
    case 1004:
      if (strcmp(optarg, "16bpp") == 0) {
        args->glSurfaceFormat = GL_SURFACE_FORMAT_RGBA4;
      } else if (strcmp(optarg, "32bpp") == 0) {
        args->glSurfaceFormat = GL_SURFACE_FORMAT_RGBA;
      }
      break;
#endif
#ifdef ENABLE_VM_TRACING
    case 'R':
      shput(args->varReadsToBeTraced, optarg, true);
      break;
    case 'W':
      shput(args->varWritesToBeTraced, optarg, true);
      break;
    case 'c':
      shput(args->functionCallsToBeTraced, optarg, true);
      break;
    case 'a':
      shput(args->alarmsToBeTraced, optarg, true);
      break;
    case 'l':
      shput(args->instanceLifecyclesToBeTraced, optarg, true);
      break;
    case 'e':
      shput(args->eventsToBeTraced, optarg, true);
      break;
    case 'C':
      shput(args->collisionsToBeTraced, optarg, true);
      break;
    case 'o':
      shput(args->opcodesToBeTraced, optarg, true);
      break;
    case 'S':
      shput(args->stackToBeTraced, optarg, true);
      break;
#endif
    case 'k':
      args->traceFrames = true;
      break;
    case 'y':
      args->alwaysLogUnknownFunctions = true;
      break;
#ifdef ENABLE_VM_STUB_LOGS
    case 'Y':
      args->alwaysLogStubbedFunctions = true;
      break;
#endif
    case 'x': {
      char *endPtr;
      int frame = strtol(optarg, &endPtr, 10);
      if (*endPtr != '\0' || 0 > frame) {
        logError("Invalid frame number '%s' for --exit-at-frame\n", optarg);
        exit(1);
      }
      args->exitAtFrame = frame;
      break;
    }
#ifdef ENABLE_VM_TRACING
    case 'F': {
      char *endPtr;
      int frame = strtol(optarg, &endPtr, 10);
      if (*endPtr != '\0' || 0 > frame) {
        logError("Invalid frame number '%s' for --trace-bytecode-after-frame\n",
                 optarg);
        exit(1);
      }
      args->traceBytecodeAfterFrame = frame;
      break;
    }
#endif
    case 'd': {
      char *endPtr;
      int frame = strtol(optarg, &endPtr, 10);
      if (*endPtr != '\0' || 0 > frame) {
        logError("Invalid frame number '%s' for --dump-frame\n", optarg);
        exit(1);
      }
      hmput(args->dumpFrames, frame, true);
      break;
    }
    case 'j': {
      char *endPtr;
      int frame = strtol(optarg, &endPtr, 10);
      if (*endPtr != '\0' || 0 > frame) {
        logError("Invalid frame number '%s' for --dump-frame-json\n", optarg);
        exit(1);
      }
      hmput(args->dumpJsonFrames, frame, true);
      break;
    }
    case 'J':
      args->dumpJsonFilePattern = optarg;
      break;
    case 'M': {
      char *endPtr;
      double speed = strtod(optarg, &endPtr);
      if (*endPtr != '\0' || speed <= 0.0) {
        logError("Invalid speed multiplier '%s' for --speed (must be > 0)\n",
                 optarg);
        exit(1);
      }
      args->speedMultiplier = speed;
      break;
    }
    case 'X': {
      char *endPtr;
      double speed = strtod(optarg, &endPtr);
      if (*endPtr != '\0' || speed <= 0.0) {
        logError("Invalid speed '%s' for --fast-forward-speed (must be > 0)\n",
                 optarg);
        exit(1);
      }
      args->fastForwardSpeed = speed;
      break;
    }
    case 'D':
      args->debug = true;
      break;
    case 'g':
      if (strcmp(optarg, "modern-gl") == 0)
        args->renderer = MODERN_GL;
      else if (strcmp(optarg, "legacy-gl") == 0)
        args->renderer = LEGACY_GL;
      else if (strcmp(optarg, "software") == 0)
        args->renderer = SOFTWARE;
      else if (strcmp(optarg, "noop") == 0)
        args->renderer = NOOP;
      else {
        logError("Unknown renderer: %s!\n", optarg);
        exit(1);
      }
      break;
    case 4101:
      args->fullscreen = true;
      break;
    case 'z':
      args->lazyRooms = true;
      break;
    case 'G':
      shput(args->eagerRooms, optarg, true);
      break;
    case 'A':
      shput(args->disassemble, optarg, true);
      break;
#ifdef ENABLE_VM_TRACING
    case 'T':
      shput(args->tilesToBeTraced, optarg, true);
      break;
#endif
    case 'E':
      args->traceEventInherited = true;
      break;
    case 'Z': {
      char *endPtr;
      int seedVal = strtol(optarg, &endPtr, 10);
      if (*endPtr != '\0') {
        logError("Invalid seed value '%s' for --seed\n", optarg);
        exit(1);
      }
      args->seed = seedVal;
      args->hasSeed = true;
      break;
    }
    case 1021: {
      char *endPtr;
      long long seedVal = strtoll(optarg, &endPtr, 10);
      if (*endPtr != '\0' || seedVal < 0 || seedVal > 0xffffffffLL) {
        logError("Invalid seed value '%s' for --playback-fallback-seed\n",
                 optarg);
        exit(1);
      }
      args->playbackFallbackSeed = (int)seedVal;
      args->hasPlaybackFallbackSeed = true;
      break;
    }
    case 'I':
      args->recordInputsPath = optarg;
      break;
    case 'P':
      args->playbackInputsPath = optarg;
      break;
    case 1005:
      args->timeLogPath = optarg;
      break;
    case 1006: {
      char *endPtr;
      int slot = strtol(optarg, &endPtr, 10);
      if (*endPtr != '\0' || slot < 0) {
        logError("Invalid slot number '%s' for --restore-slot\n", optarg);
        exit(1);
      }
      args->restoreSlot = slot;
      break;
    }
    case 1007:
      if (strcmp(optarg, "invisible") == 0) {
        args->metaVisibility = META_VISIBILITY_INVISIBLE;
      } else if (strcmp(optarg, "authentic") == 0) {
        logError("--meta-visibility authentic is deferred to P1b semantic "
                 "snapshots; use invisible (the P1a default)\n");
        exit(1);
      } else {
        logError("Invalid --meta-visibility value '%s' (P1a supports only "
                 "invisible; authentic is deferred to P1b)\n",
                 optarg);
        exit(1);
      }
      metaVisibilityExplicit = true;
      break;
    case 1008:
      args->restoreHandshakePath = optarg;
      break;
    case 1009: {
      char *endPtr;
      long timeout = strtol(optarg, &endPtr, 10);
      if (*endPtr != '\0' || timeout <= 0 || timeout > 3600000L) {
        logError("Invalid timeout '%s' for --restore-ack-timeout-ms (expected "
                 "1..3600000)\n",
                 optarg);
        exit(1);
      }
      args->restoreAckTimeoutMs = (int32_t)timeout;
      break;
    }
    case 1010:
      args->testRestoreIniProbeFile = optarg;
      break;
    case 1011:
      args->testRestoreIniProbeSection = optarg;
      break;
    case 1012:
      args->testRestoreIniProbeKey = optarg;
      break;
    case 1013: {
      char *endPtr;
      long key = strtol(optarg, &endPtr, 10);
      if (*endPtr != '\0' || key < 0 || key > 255) {
        logError("Invalid key '%s' for --test-post-handback-input-key "
                 "(expected 0..255)\n",
                 optarg);
        exit(1);
      }
      args->testPostHandbackInputKey = (int32_t)key;
      break;
    }
    case 1014: {
      char *endPtr;
      long frame = strtol(optarg, &endPtr, 10);
      if (*endPtr != '\0' || frame < 0 || frame > 1000000L) {
        logError(
            "Invalid frame '%s' for --test-post-handback-input-start-frame "
            "(expected 0..1000000)\n",
            optarg);
        exit(1);
      }
      args->testPostHandbackInputStartFrame = (int32_t)frame;
      break;
    }
    case 1015: {
      char *endPtr;
      long frames = strtol(optarg, &endPtr, 10);
      if (*endPtr != '\0' || frames <= 0 || frames > 1000000L) {
        logError(
            "Invalid frame count '%s' for "
            "--test-post-handback-input-hold-frames (expected 1..1000000)\n",
            optarg);
        exit(1);
      }
      args->testPostHandbackInputHoldFrames = (int32_t)frames;
      break;
    }
    case 1016:
      args->saveStateDir = optarg;
      break;
    case 1017:
      arrput(args->testSaveStateControlRequests, safeStrdup(optarg));
      break;
    case 1018:
      args->testDeterministicContinuationTime = true;
      break;
    case 1019: {
      char *endPtr;
      long frame = strtol(optarg, &endPtr, 10);
      if (*endPtr != '\0' || frame <= 0 || frame > INT32_MAX) {
        logError("Invalid frame '%s' for --test-oracle-freeze-at-frame "
                 "(expected 1..%d)\n",
                 optarg, INT32_MAX);
        exit(1);
      }
      args->testOracleFreezeAtFrame = (int32_t)frame;
      break;
    }
    case 1020:
      args->testLegacyDebugKeys = true;
      break;
    case 1026:
      args->captureSemanticPath = optarg;
      break;
    case 1027: {
      char *endPtr;
      long frame = strtol(optarg, &endPtr, 10);
      if (*endPtr != '\0' || frame <= 0 || frame > INT32_MAX) {
        logError("Invalid frame '%s' for --capture-semantic-frame (expected "
                 "1..%d)\n",
                 optarg, INT32_MAX);
        exit(1);
      }
      args->captureSemanticFrame = (int32_t)frame;
      break;
    }
    case 1028:
      if (strcmp(optarg, "v1") == 0) {
        args->saveStateProtocolVersion = 1;
      } else if (strcmp(optarg, "v2") == 0) {
        args->saveStateProtocolVersion = 2;
      } else {
        logError(
            "Invalid --save-state-protocol value '%s' (expected v1 or v2)\n",
            optarg);
        exit(1);
      }
      break;
    case 1029:
      if (strcmp(optarg, "decode") != 0 && strcmp(optarg, "preflight") != 0 &&
          strcmp(optarg, "staging") != 0 &&
          strcmp(optarg, "post-teardown") != 0 &&
          strcmp(optarg, "surface-alloc") != 0 &&
          strcmp(optarg, "audio-realize") != 0) {
        logError(
            "Invalid --test-fail-semantic-install-stage value '%s' "
            "(expected decode|preflight|staging|post-teardown|surface-alloc|"
            "audio-realize)\n",
            optarg);
        exit(1);
      }
      args->testFailSemanticInstallStage = optarg;
      break;
    case 1030:
      if (strcmp(optarg, "snapshot") != 0 && strcmp(optarg, "load") != 0 &&
          strcmp(optarg, "autosave") != 0) {
        logError("Invalid --test-fail-save-state-flush-operation value '%s' "
                 "(expected snapshot|load|autosave)\n",
                 optarg);
        exit(1);
      }
      args->testFailSaveStateFlushOperation = optarg;
      break;
    case 1044: {
      char *endPtr;
      long failures = strtol(optarg, &endPtr, 10);
      if (*endPtr != '\0' || failures < 1 || failures > INT32_MAX) {
        logError("Invalid --test-fail-save-state-flush-max-failures value "
                 "'%s' (expected 1..%d)\n",
                 optarg, INT32_MAX);
        exit(1);
      }
      args->testFailSaveStateFlushMaxFailures = (int32_t)failures;
      break;
    }
    case 1031:
      args->restoreSemanticSnapshotPath = optarg;
      break;
    case 1041:
      args->testSaveStateMemoryLog = true;
      break;
    case 1032: {
      char *endPtr;
      long frame = strtol(optarg, &endPtr, 10);
      if (*endPtr != '\0' || frame < 0 || frame > INT32_MAX) {
        logError(
            "Invalid frame '%s' for --dump-post-frame-json (expected 0..%d)\n",
            optarg, INT32_MAX);
        exit(1);
      }
      int32_t dumpPostFrame = (int32_t)frame;
      hmput(args->dumpPostFrameJsonFrames, dumpPostFrame, true);
      break;
    }
    case 1033:
      args->dumpPostFrameJsonFilePattern = optarg;
      break;
    case 1034:
      args->dumpPostFrameDigsFilePattern = optarg;
      break;
    case 1035:
      args->semanticSeedInputRecordingPath = optarg;
      break;
    case 1038:
      args->semanticColdStartReadyFilePath = optarg;
      break;
    case 1036:
      args->semanticSeedTimeLogPath = optarg;
      break;
    case 1037:
      // Compatibility alias from the Phase 2 test-only integration. It now
      // means exactly the same thing as --enable-autosave.
      args->autosaveEnabled = true;
      args->autosaveExplicitlyEnabled = true;
      break;
    case 1042:
      args->autosaveEnabled = true;
      args->autosaveExplicitlyEnabled = true;
      break;
    case 1043:
      args->autosaveEnabled = false;
      args->autosaveExplicitlyEnabled = false;
      break;
    case 1039: {
      if (optarg[0] == '\0') {
        logError("--bundle-include-file requires a nonempty bundle-relative "
                 "path\n");
        exit(1);
      }
      // Validate the declaration lexically at the command line: it must be a
      // bundle-RELATIVE path whose traversal never escapes the bundle root.
      // Both '/' and '\\' are separators (the overlay canonicalizes
      // backslashes). An escaping or absolute declaration is harness-author
      // error - it can never name bundle content - so fail fast rather than
      // letting the overlay quietly drop it at configure time.
      bool invalid = optarg[0] == '/';
      int depth = 0;
      const char *cursor = optarg;
      while (!invalid && *cursor != '\0') {
        while (*cursor == '/' || *cursor == '\\')
          cursor++;
        if (*cursor == '\0')
          break;
        const char *start = cursor;
        while (*cursor != '\0' && *cursor != '/' && *cursor != '\\')
          cursor++;
        size_t len = (size_t)(cursor - start);
        if (len == 1 && start[0] == '.')
          continue;
        if (len == 2 && start[0] == '.' && start[1] == '.') {
          depth--;
          if (depth < 0)
            invalid = true;
          continue;
        }
        depth++;
      }
      if (invalid) {
        logError("--bundle-include-file entry '%s' is not a bundle-relative "
                 "path contained inside the bundle root (absolute or escaping "
                 "traversal can never name bundle content)\n",
                 optarg);
        exit(1);
      }
      arrput(args->bundleIncludeFiles, safeStrdup(optarg));
      break;
    }
#if ENABLE_P1B_SPIKES
    case 1022:
      args->spikeGraphDumpPath = optarg;
      break;
    case 1023: {
      char *endPtr;
      long frame = strtol(optarg, &endPtr, 10);
      if (*endPtr != '\0' || frame <= 0 || frame > INT32_MAX) {
        logError("Invalid frame '%s' for --spike-graph-dump-frame (expected "
                 "1..%d)\n",
                 optarg, INT32_MAX);
        exit(1);
      }
      args->spikeGraphDumpFrame = (int32_t)frame;
      break;
    }
    case 1024:
      args->spikeBuiltinInventoryPath = optarg;
      break;
    case 1025:
      args->spikeGraphInputPath = optarg;
      break;
#endif
    case 'q': {
      char *endPtr;
      int framesBetween = strtol(optarg, &endPtr, 10);
      if (*endPtr != '\0' || framesBetween <= 0) {
        logError("Invalid frame count '%s' for --profile-gml-scripts (must be "
                 "> 0)\n",
                 optarg);
        exit(1);
      }
      args->profilerFramesBetween = framesBetween;
      break;
    }
    case 'B':
      args->saveFolder = optarg;
      break;
    case 'N': {
      repeat(arrlen(args->gameArgs), i) { free(args->gameArgs[i]); }
      arrfree(args->gameArgs);
      args->gameArgs = extractRunnerArguments(optarg);
      break;
    }
#ifdef ENABLE_VM_OPCODE_PROFILER
    case 'Q':
      args->opcodeProfiler = true;
      break;
#endif
    case 'O':
      if (!parseOsTypeArg(optarg, &args->osType)) {
        logError("Invalid --os-type value '%s' (expected: ", optarg);
        printOsTypeNames(stderr);
        logError(")\n");
        exit(1);
      }
      break;
    case 'w': {
      int32_t w = 0, h = 0;
      if (sscanf(optarg, "%dx%d", &w, &h) != 2 || 0 >= w || 0 >= h) {
        logError(
            "Invalid --window-size value '%s' (expected WxH, e.g. 960x544)\n",
            optarg);
        exit(1);
      }
      args->windowWidth = w;
      args->windowHeight = h;
      break;
    }
    case 999: {
      if (strcmp(optarg, "load-in-memory-ahead-of-time") == 0) {
        args->loadType = DATAWINLOADTYPE_LOAD_IN_MEMORY_AHEAD_OF_TIME;
      } else if (strcmp(optarg, "map-file") == 0) {
        args->loadType = DATAWINLOADTYPE_MAP_FILE;
      } else if (strcmp(optarg, "load-per-chunk") == 0) {
        args->loadType = DATAWINLOADTYPE_LOAD_PER_CHUNK;
      } else {
        logError("Unknown load type '%s'\n", optarg);
        exit(1);
      }
      break;
    }
    case 1000: {
      if (optarg == nullptr) {
        args->widescreenAspect = 16.0f / 9.0f;
        break;
      }
      int aw = 0, ah = 0;
      double ratio = 0.0;
      char *endPtr;
      if (sscanf(optarg, "%d:%d", &aw, &ah) == 2 && aw > 0 && ah > 0) {
        args->widescreenAspect = (float)aw / (float)ah;
      } else if ((ratio = strtod(optarg, &endPtr)),
                 *endPtr == '\0' && ratio > 0.0) {
        args->widescreenAspect = (float)ratio;
      } else {
        logError("Invalid --widescreen-hack value '%s' (expected W:H like "
                 "16:9, or a decimal like 1.7778)\n",
                 optarg);
        exit(1);
      }
      break;
    }
    case 1003:
      args->disableLogColours = true;
      break;
    default:
      printUsage(argv[0]);
      exit(1);
    }
  }

  if (optind >= argc) {
    const char *defaultDataWinPaths[4] = {
        "data.win", "assets/game.unx", "assets/game.droid",
        "../Resources/game.ios"}; // default WAD paths for
                                  // Windows/Linux/Android/macOS
    static char resolvedPath[2048];

    char baseDir[2048] = {0};
    strncpy(baseDir, argv[0], sizeof(baseDir) - 1);

    bsGetDirname(baseDir);
    repeat(4, i) {
      snprintf(resolvedPath, sizeof(resolvedPath), "%s%s", baseDir,
               defaultDataWinPaths[i]);
      if (access(resolvedPath, F_OK) == 0) {
        args->dataWinPath = resolvedPath;
        break;
      }
    }

#ifdef ENABLE_FILE_PICKER
    if (args->dataWinPath == nullptr) {
      char const *filterPatterns[] = {"*.win", "*.ios", "*.unx", "*.droid",
                                      "*.psp"};

      char *path =
          tinyfd_openFileDialog("Select GameMaker: Studio WAD File", nullptr, 5,
                                filterPatterns, nullptr, false);
      args->dataWinPath = path;
    }
#endif
    if (args->dataWinPath == nullptr) {
      printUsage(argv[0]);
      exit(1);
    }
  } else {
    args->dataWinPath = argv[optind];
  }

  if (args->restoreSlot >= 0) {
    if (args->playbackInputsPath == nullptr || args->timeLogPath == nullptr) {
      logError("--restore-slot requires --playback-inputs and --time-log\n");
      exit(1);
    }
    // Restore ownership of the sandbox file tree lives in the Python
    // orchestrator. Without its ready/ack handshake the engine would only
    // fast-forward memory while silently leaving boot-lineage files live.
    if (args->restoreHandshakePath == nullptr) {
      logError("--restore-slot requires --restore-handshake (launch through "
               "session.restore)\n");
      exit(1);
    }
  }
  if (args->restoreHandshakePath != nullptr) {
    if (args->restoreSlot < 0) {
      logError("--restore-handshake requires --restore-slot\n");
      exit(1);
    }
    if (args->restoreHandshakePath[0] == '\0') {
      logError("--restore-handshake requires a nonempty path prefix\n");
      exit(1);
    }
  }
  if (metaVisibilityExplicit && args->restoreSlot < 0) {
    logError("--meta-visibility requires --restore-slot\n");
    exit(1);
  }

  int iniProbePartCount = 0;
  if (args->testRestoreIniProbeFile != nullptr)
    iniProbePartCount++;
  if (args->testRestoreIniProbeSection != nullptr)
    iniProbePartCount++;
  if (args->testRestoreIniProbeKey != nullptr)
    iniProbePartCount++;
  if (iniProbePartCount != 0 && iniProbePartCount != 3) {
    logError("--test-restore-ini-probe-file, --test-restore-ini-probe-section, "
             "and --test-restore-ini-probe-key must be used together\n");
    exit(1);
  }
  if (iniProbePartCount == 3) {
    if (args->restoreSlot < 0) {
      logError("--test-restore-ini-probe-file requires --restore-slot\n");
      exit(1);
    }
    if (args->testRestoreIniProbeFile[0] == '\0' ||
        args->testRestoreIniProbeSection[0] == '\0' ||
        args->testRestoreIniProbeKey[0] == '\0') {
      logError(
          "test restore INI probe file, section, and key must be nonempty\n");
      exit(1);
    }
  }
  bool inputProbePartial = args->testPostHandbackInputKey >= 0 ||
                           args->testPostHandbackInputStartFrame >= 0 ||
                           args->testPostHandbackInputHoldFrames > 0;
  bool inputProbeComplete = args->testPostHandbackInputKey >= 0 &&
                            args->testPostHandbackInputStartFrame >= 0 &&
                            args->testPostHandbackInputHoldFrames > 0;
  if (inputProbePartial && !inputProbeComplete) {
    logError("--test-post-handback-input-key, "
             "--test-post-handback-input-start-frame, and "
             "--test-post-handback-input-hold-frames must be used together\n");
    exit(1);
  }
  if (inputProbeComplete && args->restoreSlot < 0 &&
      !(args->saveStateDir != nullptr && args->saveStateProtocolVersion == 2)) {
    logError("--test-post-handback-input-key requires --restore-slot or the "
             "v2 save-state control plane\n");
    exit(1);
  }
#if !defined(USE_SDL2) || defined(PLATFORM_SWITCH)
  if (inputProbeComplete) {
    logError(
        "--test-post-handback-input-key requires the desktop SDL2 backend\n");
    exit(1);
  }
#endif
  if (hmlen(args->dumpPostFrameJsonFrames) == 0 &&
      (args->dumpPostFrameJsonFilePattern != nullptr ||
       args->dumpPostFrameDigsFilePattern != nullptr)) {
    logError("post-frame dump file patterns require at least one "
             "--dump-post-frame-json frame\n");
    exit(1);
  }
  if (args->dumpPostFrameJsonFilePattern != nullptr &&
      !validGenerationFramePattern(args->dumpPostFrameJsonFilePattern)) {
    logError(
        "--dump-post-frame-json-file must contain exactly two %%d conversions "
        "in generation,frame order and no other percent conversions except "
        "%%\n");
    exit(1);
  }
  if (args->dumpPostFrameDigsFilePattern != nullptr &&
      !validGenerationFramePattern(args->dumpPostFrameDigsFilePattern)) {
    logError(
        "--dump-post-frame-digs-file must contain exactly two %%d conversions "
        "in generation,frame order and no other percent conversions except "
        "%%\n");
    exit(1);
  }

  int semanticColdStartPartCount = 0;
  if (args->restoreSemanticSnapshotPath != nullptr)
    semanticColdStartPartCount++;
  if (args->semanticSeedInputRecordingPath != nullptr)
    semanticColdStartPartCount++;
  if (args->semanticSeedTimeLogPath != nullptr)
    semanticColdStartPartCount++;
  if (args->semanticColdStartReadyFilePath != nullptr &&
      semanticColdStartPartCount != 3) {
    logError("--semantic-cold-start-ready-file requires the complete semantic "
             "cold-start flag triple\n");
    exit(1);
  }
  if (semanticColdStartPartCount != 0 && semanticColdStartPartCount != 3) {
    logError(
        "--restore-semantic-snapshot, --semantic-seed-input-recording, and "
        "--semantic-seed-time-log must be used together\n");
    exit(1);
  }
  if (semanticColdStartPartCount == 3) {
    if (args->restoreSemanticSnapshotPath[0] == '\0' ||
        args->semanticSeedInputRecordingPath[0] == '\0' ||
        args->semanticSeedTimeLogPath[0] == '\0') {
      logError("semantic cold-start snapshot and seed recording paths must be "
               "nonempty\n");
      exit(1);
    }
    if (args->semanticColdStartReadyFilePath != nullptr &&
        args->semanticColdStartReadyFilePath[0] == '\0') {
      logError("--semantic-cold-start-ready-file must be nonempty\n");
      exit(1);
    }
    if (!args->headless) {
      logError("--restore-semantic-snapshot is supported only in "
               "headless/NoopAudioSystem Phase 2 lanes\n");
      exit(1);
    }
    if (args->playbackInputsPath != nullptr) {
      logError("--restore-semantic-snapshot must not be combined with "
               "--playback-inputs; "
               "use the explicit semantic seed artifacts\n");
      exit(1);
    }
    if (args->restoreSlot >= 0) {
      logError("--restore-semantic-snapshot must not be combined with "
               "--restore-slot\n");
      exit(1);
    }
    if (args->saveStateDir == nullptr || args->saveStateProtocolVersion != 2) {
      logError("--restore-semantic-snapshot requires the v2 save-state control "
               "plane\n");
      exit(1);
    }
  }
  if (args->autosaveExplicitlyEnabled &&
      !(args->saveStateDir != nullptr && args->saveStateProtocolVersion == 2)) {
    logError("--enable-autosave requires the v2 save-state control plane "
             "(the legacy --test-enable-autosave-trigger alias has the same "
             "requirement)\n");
    exit(1);
  }

  bool semanticColdStart = args->restoreSemanticSnapshotPath != nullptr;
  if (args->testDeterministicContinuationTime &&
      !(args->playbackInputsPath != nullptr && args->timeLogPath != nullptr) &&
      !(semanticColdStart && args->semanticSeedInputRecordingPath != nullptr &&
        args->semanticSeedTimeLogPath != nullptr)) {
    logError("--test-deterministic-continuation-time requires either "
             "--playback-inputs and --time-log or the semantic cold-start seed "
             "pair\n");
    exit(1);
  }
  if (args->testOracleFreezeAtFrame > 0 &&
      args->playbackInputsPath == nullptr && !semanticColdStart) {
    logError("--test-oracle-freeze-at-frame requires --playback-inputs or "
             "semantic cold-start\n");
    exit(1);
  }
  if (args->saveStateDir != nullptr) {
    if (args->saveStateDir[0] == '\0') {
      logError("--save-state-dir requires a nonempty directory\n");
      exit(1);
    }
    if (args->recordInputsPath == nullptr || args->timeLogPath == nullptr) {
      logError("--save-state-dir requires --record-inputs and --time-log so "
               "slots have replayable tails\n");
      exit(1);
    }
  }
  if (arrlen(args->bundleIncludeFiles) > 0 && args->saveFolder == nullptr) {
    logError("--bundle-include-file requires --save-folder (without an "
             "explicit save folder the save area IS the bundle directory, so "
             "every bundle file is already readable)\n");
    exit(1);
  }
  repeat(arrlen(args->testSaveStateControlRequests), requestIndex) {
    const char *request = args->testSaveStateControlRequests[requestIndex];
    // Grammar: op[:slot]@boundary. v1 accepts the legacy scalar ops with no
    // slot parameter and a positive boundary; v2 accepts the semantic ops
    // with an optional [A-Za-z0-9_-]+ slot parameter and boundary >= 0 so a
    // paused frame-zero capture boundary is representable.
    const char *at = strchr(request, '@');
    bool shapeValid = false;
    bool operationValid = false;
    bool slotValid = true;
    size_t operationLength = 0;
    if (at != nullptr && strchr(at + 1, '@') == nullptr) {
      operationLength = (size_t)(at - request);
      const char *colon = memchr(request, ':', operationLength);
      size_t opNameLength =
          colon != nullptr ? (size_t)(colon - request) : operationLength;
      shapeValid = opNameLength > 0;
      if (shapeValid && colon != nullptr) {
        size_t slotLength = operationLength - opNameLength - 1;
        if (slotLength == 0) {
          slotValid = false;
        }
        for (size_t i = 0; slotValid && i < slotLength; i++) {
          char c = colon[1 + i];
          slotValid = (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
                      (c >= '0' && c <= '9') || c == '-' || c == '_';
        }
      }
      if (shapeValid) {
        if (args->saveStateProtocolVersion == 2) {
          operationValid =
              (opNameLength == strlen("snapshot") &&
               strncmp(request, "snapshot", opNameLength) == 0) ||
              (opNameLength == strlen("load") &&
               strncmp(request, "load", opNameLength) == 0) ||
              (opNameLength == strlen("select") &&
               strncmp(request, "select", opNameLength) == 0) ||
              (opNameLength == strlen("autosave") &&
               strncmp(request, "autosave", opNameLength) == 0) ||
              (colon == nullptr && opNameLength == strlen("pause") &&
               strncmp(request, "pause", opNameLength) == 0);
        } else {
          operationValid =
              colon == nullptr &&
              ((opNameLength == strlen("quicksave") &&
                strncmp(request, "quicksave", opNameLength) == 0) ||
               (opNameLength == strlen("quickload") &&
                strncmp(request, "quickload", opNameLength) == 0) ||
               (opNameLength == strlen("rewind") &&
                strncmp(request, "rewind", opNameLength) == 0));
        }
      }
    }
    char *endPtr = nullptr;
    long boundary = at != nullptr ? strtol(at + 1, &endPtr, 10) : -1;
    long minimumBoundary = args->saveStateProtocolVersion == 2 ? 0 : 1;
    if (!operationValid || !slotValid || endPtr == at + 1 || *endPtr != '\0' ||
        boundary < minimumBoundary || boundary > 1000000L) {
      logError("Invalid test save-state control request '%s' for "
               "--save-state-protocol v%d "
               "(v1: quicksave|quickload|rewind@input-frame-count 1..1000000; "
               "v2: snapshot|load|select|autosave[:slot]@input-frame-count "
               "0..1000000 "
               "or harness-only pause@input-frame-count)\n",
               request, args->saveStateProtocolVersion);
      exit(1);
    }
    if (args->saveStateDir == nullptr) {
      logError("--test-save-state-control-request requires --save-state-dir\n");
      exit(1);
    }
  }

  if (args->testFailSemanticInstallStage != nullptr &&
      args->saveStateDir == nullptr) {
    logError("--test-fail-semantic-install-stage requires --save-state-dir\n");
    exit(1);
  }

  if (args->testFailSaveStateFlushOperation != nullptr &&
      args->saveStateDir == nullptr) {
    logError(
        "--test-fail-save-state-flush-operation requires --save-state-dir\n");
    exit(1);
  }
  if (args->testFailSaveStateFlushMaxFailures > 0 &&
      args->testFailSaveStateFlushOperation == nullptr) {
    logError("--test-fail-save-state-flush-max-failures requires "
             "--test-fail-save-state-flush-operation\n");
    exit(1);
  }

  if (args->testSaveStateMemoryLog &&
      (args->saveStateDir == nullptr || args->saveStateProtocolVersion != 2)) {
    logError("--test-save-state-memory-log requires --save-state-dir and "
             "--save-state-protocol v2\n");
    exit(1);
  }

  if ((args->captureSemanticPath != nullptr) !=
      (args->captureSemanticFrame >= 0)) {
    logError("--capture-semantic and --capture-semantic-frame must be used "
             "together\n");
    exit(1);
  }
  if (args->captureSemanticPath != nullptr &&
      args->captureSemanticPath[0] == '\0') {
    logError("--capture-semantic requires a nonempty path\n");
    exit(1);
  }
#ifdef ENABLE_SCREENSHOTS
  if (args->screenshotPattern != nullptr &&
      !validScreenshotPattern(args->screenshotPattern)) {
    logError("--screenshot must contain zero, one, or two supported %%d/%%i "
             "conversions; two conversions mean generation,frame\n");
    exit(1);
  }
  if (hmlen(args->screenshotFrames) > 0 && args->screenshotPattern == nullptr) {
    logError("--screenshot-at-frame requires --screenshot to be set\n");
    exit(1);
  }

  if (hmlen(args->screenshotSurfacesFrames) > 0 &&
      args->screenshotSurfacesPattern == nullptr) {
    logError("--screenshot-surfaces-at-frame requires --screenshot-surfaces to "
             "be set\n");
    exit(1);
  }
#endif

#if ENABLE_P1B_SPIKES
  if ((args->spikeGraphDumpPath != nullptr) !=
      (args->spikeGraphDumpFrame >= 0)) {
    logError("--spike-graph-dump and --spike-graph-dump-frame must be used "
             "together\n");
    exit(1);
  }
  if (args->spikeGraphDumpPath != nullptr &&
      args->spikeGraphDumpPath[0] == '\0') {
    logError("--spike-graph-dump requires a nonempty path\n");
    exit(1);
  }
  if ((args->spikeBuiltinInventoryPath != nullptr) !=
      (args->spikeGraphInputPath != nullptr)) {
    logError("--spike-builtin-inventory and --spike-graph-input must be used "
             "together\n");
    exit(1);
  }
  if (args->spikeBuiltinInventoryPath != nullptr &&
      args->spikeBuiltinInventoryPath[0] == '\0') {
    logError("--spike-builtin-inventory requires a nonempty path\n");
    exit(1);
  }
  if (args->spikeGraphInputPath != nullptr &&
      args->spikeGraphInputPath[0] == '\0') {
    logError("--spike-graph-input requires a nonempty path\n");
    exit(1);
  }
  if (args->spikeBuiltinInventoryPath != nullptr &&
      args->spikeGraphInputPath != nullptr &&
      paths_refer_to_same_file(args->spikeGraphInputPath,
                               args->spikeBuiltinInventoryPath)) {
    logError("--spike-builtin-inventory must not name the same file as "
             "--spike-graph-input\n");
    exit(1);
  }
#endif

  if (args->headless && args->speedMultiplier != 1.0) {
    logError("You can't set the speed multiplier while running in headless "
             "mode! Headless mode always run in real time\n");
    exit(1);
  }
}
