// test_audio_null_device.c - deterministic hermetic miniaudio null-device
// proof. The direct backend harness drives fixed frame deltas through two
// independent noDevice instances and compares observable voice state
// bit-for-bit. The POSIX blackbox harness additionally proves that CLI backend
// selection keeps plain --headless on NoopAudioSystem while
// --headless-audio-null selects miniaudio and parses AUDO.

#include "data_win.h"
#include "log.h"
#include "ma_audio_system.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>

#ifndef _WIN32
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

void platformLog(const logType type, const char *format, va_list va) {
  (void)type;
  vfprintf(stderr, format, va);
}

// The encoded-voice harness never reaches the DataWin or FMOD paths, but the
// miniaudio translation unit references these symbols unconditionally. Keep
// minimal linkage stubs local to this focused test instead of pulling the full
// runner closure into the target.
DataWin *DataWin_parse(const char *filePath, DataWinParserOptions options) {
  (void)filePath;
  (void)options;
  return nullptr;
}

void DataWin_free(DataWin *dataWin) { free(dataWin); }

bool DataWin_isVersionAtLeast(const DataWin *dw, uint32_t major, uint32_t minor,
                              uint32_t release, uint32_t build) {
  (void)dw;
  (void)major;
  (void)minor;
  (void)release;
  (void)build;
  return false;
}

void DataWin_loadAudoIfNeeded(DataWin *dw, uint32_t audioEntryId) {
  (void)dw;
  (void)audioEntryId;
}

void Fmod_audioDestroy(AudioSystem *audio) {
  if (audio != nullptr)
    audio->fmodSystem = nullptr;
}

#define CHECK(cond, ...)                                                       \
  do {                                                                         \
    if (!(cond)) {                                                             \
      fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                     \
      fprintf(stderr, __VA_ARGS__);                                            \
      fputc('\n', stderr);                                                     \
      return false;                                                            \
    }                                                                          \
  } while (0)

#ifndef AUDIO_NULL_ENGINE_BIN
#define AUDIO_NULL_ENGINE_BIN "butterscotch"
#endif
#ifndef AUDIO_NULL_DONOR_DIR
#define AUDIO_NULL_DONOR_DIR "../original"
#endif
#ifndef AUDIO_NULL_OUT_DIR
#define AUDIO_NULL_OUT_DIR "audio-null-e2e"
#endif

#define WAV_SAMPLE_RATE 48000
#define WAV_FRAMES 19200
#define WAV_BYTES (44 + WAV_FRAMES * 4)
#define PROBE_UPDATE_COUNT 6

typedef struct {
  bool deviceIsNull;
  uint32_t engineChannels;
  uint32_t engineSampleRate;
  int32_t voiceId;
  int32_t counts[PROBE_UPDATE_COUNT];
  int32_t instanceIds[PROBE_UPDATE_COUNT];
  uint64_t pumpedFrames[PROBE_UPDATE_COUNT];
  uint32_t positionBits[PROBE_UPDATE_COUNT];
  uint32_t gainBits[PROBE_UPDATE_COUNT];
  uint32_t pitchBits[PROBE_UPDATE_COUNT];
  bool playing[PROBE_UPDATE_COUNT];
  bool looping[PROBE_UPDATE_COUNT];
} NullDeviceProbe;

static void writeU16LE(uint8_t *out, uint16_t value) {
  out[0] = (uint8_t)(value & 0xff);
  out[1] = (uint8_t)((value >> 8) & 0xff);
}

static void writeU32LE(uint8_t *out, uint32_t value) {
  out[0] = (uint8_t)(value & 0xff);
  out[1] = (uint8_t)((value >> 8) & 0xff);
  out[2] = (uint8_t)((value >> 16) & 0xff);
  out[3] = (uint8_t)((value >> 24) & 0xff);
}

static size_t makeStereoPcmWav(uint8_t *out, size_t capacity) {
  if (capacity < WAV_BYTES)
    return 0;
  memset(out, 0, WAV_BYTES);
  memcpy(out + 0, "RIFF", 4);
  writeU32LE(out + 4, 36 + WAV_FRAMES * 4);
  memcpy(out + 8, "WAVE", 4);
  memcpy(out + 12, "fmt ", 4);
  writeU32LE(out + 16, 16);
  writeU16LE(out + 20, 1); // PCM
  writeU16LE(out + 22, 2); // stereo, matching the fixed engine format
  writeU32LE(out + 24, WAV_SAMPLE_RATE);
  writeU32LE(out + 28, WAV_SAMPLE_RATE * 4);
  writeU16LE(out + 32, 4);
  writeU16LE(out + 34, 16);
  memcpy(out + 36, "data", 4);
  writeU32LE(out + 40, WAV_FRAMES * 4);
  for (uint32_t i = 0; i < WAV_FRAMES; i++) {
    // A nonzero but trivially deterministic waveform. The mixer output is not
    // oracle state here; the voice cursor is.
    int16_t sample = (int16_t)((i % 96) * 100 - 4800);
    writeU16LE(out + 44 + i * 4, (uint16_t)sample);
    writeU16LE(out + 46 + i * 4, (uint16_t)sample);
  }
  return WAV_BYTES;
}

static uint32_t floatBits(float value) {
  uint32_t bits;
  memcpy(&bits, &value, sizeof(bits));
  return bits;
}

static bool runNullDeviceProbe(NullDeviceProbe *probe) {
  memset(probe, 0, sizeof(*probe));
  uint8_t wav[WAV_BYTES];
  size_t wavBytes = makeStereoPcmWav(wav, sizeof(wav));
  CHECK(wavBytes == WAV_BYTES, "synthetic WAV generation failed");

  DataWin dataWin;
  memset(&dataWin, 0, sizeof(dataWin));
  MaAudioSystem *ma = MaAudioSystem_createNoDevice(&dataWin);
  CHECK(ma != nullptr, "MaAudioSystem_createNoDevice returned null");
  AudioSystem *audio = (AudioSystem *)ma;
  audio->vtable->init(audio, &dataWin, nullptr);

  probe->deviceIsNull = ma_engine_get_device(&ma->engine) == nullptr;
  probe->engineChannels = ma_engine_get_channels(&ma->engine);
  probe->engineSampleRate = ma_engine_get_sample_rate(&ma->engine);
  probe->voiceId = audio->vtable->playEncoded(audio, wav, wavBytes, true);
  CHECK(probe->voiceId >= 0, "encoded looping voice failed to start: %d",
        probe->voiceId);

  static const float deltas[PROBE_UPDATE_COUNT] = {
      1.0f / 60.0f, 1.0f / 60.0f, 0.004f, 0.020f, 0.100f, 1.0f / 30.0f,
  };

  for (int32_t frame = 0; frame < PROBE_UPDATE_COUNT; frame++) {
    if (frame == 3) {
      // noDevice has no realtime device to stop or start. These calls must be
      // safe no-ops rather than NULL-device dereferences.
      audio->vtable->suspend(audio);
      audio->vtable->resume(audio);
    }
    audio->vtable->update(audio, deltas[frame]);
    probe->pumpedFrames[frame] = (uint64_t)ma->noDevicePumpedFrames;

    AudioTrackPosition positions[4];
    memset(positions, 0, sizeof(positions));
    int32_t count = audio->vtable->getTrackPositions(audio, positions, 4);
    probe->counts[frame] = count;
    if (count > 0) {
      probe->instanceIds[frame] = positions[0].instanceId;
      probe->positionBits[frame] = floatBits(positions[0].positionSeconds);
      probe->gainBits[frame] = floatBits(positions[0].gain);
      probe->pitchBits[frame] = floatBits(positions[0].pitch);
      probe->playing[frame] = positions[0].playing;
      probe->looping[frame] = positions[0].looping;
    }
  }

  audio->vtable->destroy(audio);
  return true;
}

static bool probeVoiceBitsEqual(const NullDeviceProbe *a,
                                const NullDeviceProbe *b, int32_t frame) {
  return a->counts[frame] == b->counts[frame] &&
         a->instanceIds[frame] == b->instanceIds[frame] &&
         a->pumpedFrames[frame] == b->pumpedFrames[frame] &&
         a->positionBits[frame] == b->positionBits[frame] &&
         a->gainBits[frame] == b->gainBits[frame] &&
         a->pitchBits[frame] == b->pitchBits[frame] &&
         a->playing[frame] == b->playing[frame] &&
         a->looping[frame] == b->looping[frame];
}

static bool testNullDeviceDeterministic(void) {
  NullDeviceProbe first;
  NullDeviceProbe second;
  CHECK(runNullDeviceProbe(&first), "first null-device probe failed");
  CHECK(runNullDeviceProbe(&second), "second null-device probe failed");

  CHECK(first.deviceIsNull, "noDevice engine unexpectedly owns a device");
  CHECK(second.deviceIsNull,
        "second noDevice engine unexpectedly owns a device");
  CHECK(first.engineChannels == 2, "noDevice channels: got %u, want fixed 2",
        first.engineChannels);
  CHECK(first.engineSampleRate == WAV_SAMPLE_RATE,
        "noDevice sample rate: got %u, want fixed %d", first.engineSampleRate,
        WAV_SAMPLE_RATE);
  CHECK(first.engineChannels == second.engineChannels &&
            first.engineSampleRate == second.engineSampleRate,
        "engine format differs across identical noDevice instances");
  CHECK(first.voiceId == second.voiceId,
        "voice ids differ across identical noDevice runs: %d vs %d",
        first.voiceId, second.voiceId);

  // The mixed cadence deliberately crosses fractional PCM-frame boundaries:
  // per-frame rounding would drop one output frame at cumulative time 2752,
  // while the required phase accumulator preserves the exact long-run count
  // 9152. The backend's pumped-frame counter measures output frames pulled by
  // maUpdate. Sound cursors additionally include the pinned 480-frame mixer
  // quantum readahead, so their exact oracle is the output count rounded up
  // to a quantum boundary rather than the output count itself.
  static const uint32_t expectedOutputFrames[PROBE_UPDATE_COUNT] = {
      800, 1600, 1792, 2752, 7552, 9152,
  };
  static const uint32_t expectedCursorFrames[PROBE_UPDATE_COUNT] = {
      960, 1920, 1920, 2880, 7680, 9600,
  };
  bool observedForwardMotion = false;
  for (int32_t frame = 0; frame < PROBE_UPDATE_COUNT; frame++) {
    CHECK(probeVoiceBitsEqual(&first, &second, frame),
          "voice state mismatch at probe frame %d: count %d/%d positionBits "
          "0x%08x/0x%08x",
          frame, first.counts[frame], second.counts[frame],
          first.positionBits[frame], second.positionBits[frame]);
    CHECK(first.pumpedFrames[frame] == expectedOutputFrames[frame],
          "probe frame %d pumped frames %llu, want exact output frame %u",
          frame, (unsigned long long)first.pumpedFrames[frame],
          expectedOutputFrames[frame]);
    float expectedPosition =
        (float)expectedCursorFrames[frame] / (float)WAV_SAMPLE_RATE;
    CHECK(first.positionBits[frame] == floatBits(expectedPosition),
          "probe frame %d cursor bits 0x%08x, want cache-readahead frame %u "
          "bits 0x%08x",
          frame, first.positionBits[frame], expectedCursorFrames[frame],
          floatBits(expectedPosition));
    CHECK(first.counts[frame] == 1,
          "probe frame %d has %d active voices, want exactly one", frame,
          first.counts[frame]);
    CHECK(first.instanceIds[frame] == first.voiceId,
          "probe frame %d observes instance %d, want started voice %d", frame,
          first.instanceIds[frame], first.voiceId);
    CHECK(first.playing[frame], "probe frame %d voice is not playing", frame);
    CHECK(first.looping[frame], "probe frame %d voice is not looping", frame);
    if (frame > 0 && first.positionBits[frame] != first.positionBits[0])
      observedForwardMotion = true;
  }

  float firstPosition = 0.0f;
  uint32_t firstPositionBits = first.positionBits[0];
  memcpy(&firstPosition, &firstPositionBits, sizeof(firstPosition));
  CHECK(firstPosition > 0.010f && firstPosition < 0.025f,
        "first fixed 1/60s pump produced implausible cursor %.9f",
        firstPosition);
  CHECK(observedForwardMotion,
        "voice cursor never advanced across the fixed update sequence");
  return true;
}

#ifndef _WIN32

static bool fileExists(const char *path) {
  struct stat st;
  return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

static void mkdirs(const char *path) {
  char copy[4096];
  size_t length = strlen(path);
  if (length == 0 || length >= sizeof(copy))
    return;
  memcpy(copy, path, length + 1);
  for (char *cursor = copy + 1; *cursor != '\0'; cursor++) {
    if (*cursor == '/') {
      *cursor = '\0';
      mkdir(copy, 0755);
      *cursor = '/';
    }
  }
  mkdir(copy, 0755);
}

static char *readEntireFile(const char *path) {
  FILE *file = fopen(path, "rb");
  if (file == nullptr)
    return nullptr;
  if (fseek(file, 0, SEEK_END) != 0) {
    fclose(file);
    return nullptr;
  }
  long size = ftell(file);
  if (size < 0 || fseek(file, 0, SEEK_SET) != 0) {
    fclose(file);
    return nullptr;
  }
  char *contents = (char *)malloc((size_t)size + 1);
  if (contents == nullptr) {
    fclose(file);
    return nullptr;
  }
  if (fread(contents, 1, (size_t)size, file) != (size_t)size) {
    free(contents);
    fclose(file);
    return nullptr;
  }
  fclose(file);
  contents[size] = '\0';
  return contents;
}

typedef struct {
  const char *argv[24];
  int32_t argc;
} EngineArgs;

static void engineArg(EngineArgs *args, const char *value) {
  if (args->argc + 2 < (int32_t)(sizeof(args->argv) / sizeof(args->argv[0]))) {
    args->argv[args->argc++] = value;
    args->argv[args->argc] = nullptr;
  }
}

static int spawnEngine(EngineArgs *args, const char *logPath, int timeoutMs) {
  unlink(logPath);
  int logFd = open(logPath, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (logFd < 0)
    return -1;
  pid_t pid = fork();
  if (pid < 0) {
    close(logFd);
    return -1;
  }
  if (pid == 0) {
    dup2(logFd, STDOUT_FILENO);
    dup2(logFd, STDERR_FILENO);
    if (chdir(AUDIO_NULL_DONOR_DIR) != 0)
      _exit(127);
    execv(AUDIO_NULL_ENGINE_BIN, (char *const *)args->argv);
    _exit(127);
  }
  close(logFd);

  int status = 0;
  int waitedMs = 0;
  while (true) {
    pid_t result = waitpid(pid, &status, WNOHANG);
    if (result == pid)
      break;
    if (result < 0)
      return -1;
    if (waitedMs >= timeoutMs) {
      kill(pid, SIGKILL);
      waitpid(pid, &status, 0);
      return 124;
    }
    usleep(10000);
    waitedMs += 10;
  }
  if (WIFEXITED(status))
    return WEXITSTATUS(status);
  return 125;
}

static bool runEngineSelectionCase(bool useNullFlag, bool includeHeadless,
                                   const char *caseName, char *outLog,
                                   size_t outLogSize) {
  char runDir[4096];
  char saveDir[4096];
  char logPath[4096];
  snprintf(runDir, sizeof(runDir), "%s/%s-%ld", AUDIO_NULL_OUT_DIR, caseName,
           (long)getpid());
  snprintf(saveDir, sizeof(saveDir), "%s/save", runDir);
  snprintf(logPath, sizeof(logPath), "%s/engine.log", runDir);
  mkdirs(saveDir);

  EngineArgs args = {0};
  engineArg(&args, AUDIO_NULL_ENGINE_BIN);
  engineArg(&args, "data.win");
  if (includeHeadless)
    engineArg(&args, "--headless");
  if (useNullFlag)
    engineArg(&args, "--headless-audio-null");
  engineArg(&args, "--seed");
  engineArg(&args, "1337");
  engineArg(&args, "--save-folder");
  engineArg(&args, saveDir);
  engineArg(&args, "--exit-at-frame");
  engineArg(&args, "2");
  engineArg(&args, "--disable-log-colours");

  int exitCode = spawnEngine(&args, logPath, 30000);
  if (outLogSize > 0) {
    snprintf(outLog, outLogSize, "%s", logPath);
  }
  if (exitCode != 0) {
    fprintf(stderr, "%s engine exit code %d; log at %s\n", caseName, exitCode,
            logPath);
    return false;
  }
  return fileExists(logPath);
}

static bool logContains(const char *path, const char *needle) {
  char *contents = readEntireFile(path);
  if (contents == nullptr)
    return false;
  bool found = strstr(contents, needle) != nullptr;
  free(contents);
  return found;
}

static bool testHeadlessCliSelection(void) {
  char plainLog[4096] = {0};
  char nullLog[4096] = {0};
  CHECK(runEngineSelectionCase(false, true, "plain-headless", plainLog,
                               sizeof(plainLog)),
        "plain --headless engine run failed");
  CHECK(runEngineSelectionCase(true, true, "null-audio", nullLog,
                               sizeof(nullLog)),
        "--headless --headless-audio-null engine run failed");
  char impliedLog[4096] = {0};
  CHECK(runEngineSelectionCase(true, false, "implied-headless", impliedLog,
                               sizeof(impliedLog)),
        "lone --headless-audio-null engine run failed");

  CHECK(!logContains(plainLog, "Audio: miniaudio engine initialized"),
        "plain --headless initialized miniaudio; regression invariant broken "
        "(log %s)",
        plainLog);
  CHECK(logContains(plainLog, "Unknown chunk: AUDO"),
        "plain --headless no longer shows the legacy unparsed-AUDO evidence "
        "(log %s)",
        plainLog);

  CHECK(
      logContains(nullLog, "Audio: miniaudio engine initialized (null device)"),
      "--headless-audio-null did not initialize the real null-device "
      "miniaudio backend (log %s)",
      nullLog);
  CHECK(!logContains(nullLog, "Unknown chunk: AUDO"),
        "--headless-audio-null left AUDO unparsed (log %s)", nullLog);
  CHECK(!logContains(nullLog, "Failed to initialize playback device"),
        "--headless-audio-null attempted host playback-device initialization "
        "(log %s)",
        nullLog);
  CHECK(logContains(impliedLog,
                    "Audio: miniaudio engine initialized (null device)"),
        "lone --headless-audio-null did not imply --headless and initialize "
        "the null-device miniaudio backend (log %s)",
        impliedLog);
  CHECK(!logContains(impliedLog, "Unknown chunk: AUDO"),
        "lone --headless-audio-null left AUDO unparsed (log %s)", impliedLog);
  return true;
}

#else

static bool testHeadlessCliSelection(void) {
  fprintf(stderr, "skip - CLI blackbox requires POSIX fork/exec\n");
  return true;
}

#endif

int main(void) {
  struct {
    const char *name;
    bool (*fn)(void);
  } tests[] = {
      {"null_device_deterministic", testNullDeviceDeterministic},
      {"headless_cli_selection", testHeadlessCliSelection},
  };

  int failures = 0;
  for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
    bool ok = tests[i].fn();
    fprintf(stderr, "%s: %s\n", tests[i].name, ok ? "PASS" : "FAIL");
    if (!ok)
      failures++;
  }
  if (failures != 0) {
    fprintf(stderr, "%d test(s) failed\n", failures);
    return 1;
  }
  return 0;
}
