// test_audio_restore.c - focused semantic AUDI capture/realize oracle for the
// deterministic miniaudio null-device backend. The fixture uses in-memory WAV
// data and a minimal FileSystem/DataWin stub closure so restore-time audio
// group loading is exercised without the donor payload.

#include "audio_system.h"
#include "data_win.h"
#include "log.h"
#include "ma_audio_system.h"
#include "runner.h"
#include "snapshot/capture_audio.h"
#include "snapshot/vssnap_chunks_wire.h"
#include "stb_ds.h"

#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void platformLog(const logType type, const char *format, va_list va) {
  (void)type;
  vfprintf(stderr, format, va);
}

#define WAV_SAMPLE_RATE 48000
#define WAV_FRAMES 19200
#define WAV_BYTES (44 + WAV_FRAMES * 4)

typedef struct {
  DataWin dataWin;
  Sound sounds[3];
  AudioGroup groups[3];
  AudioEntry baseAudio[1];
  uint8_t wav0[WAV_BYTES];
  uint8_t wav2[WAV_BYTES];
  FileSystem fileSystem;
  FileSystemVtable fileSystemVtable;
  Runner runner;
  MaAudioSystem *ma;
  AudioSystem *audio;
} AudioRestoreFixture;

static const uint8_t *g_parseWav1 = nullptr;
static size_t g_parseWav1Len = 0;
static const uint8_t *g_parseWav2 = nullptr;
static size_t g_parseWav2Len = 0;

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

static size_t makeStereoPcmWav(uint8_t *out, int32_t salt) {
  memset(out, 0, WAV_BYTES);
  memcpy(out + 0, "RIFF", 4);
  writeU32LE(out + 4, 36 + WAV_FRAMES * 4);
  memcpy(out + 8, "WAVE", 4);
  memcpy(out + 12, "fmt ", 4);
  writeU32LE(out + 16, 16);
  writeU16LE(out + 20, 1);
  writeU16LE(out + 22, 2);
  writeU32LE(out + 24, WAV_SAMPLE_RATE);
  writeU32LE(out + 28, WAV_SAMPLE_RATE * 4);
  writeU16LE(out + 32, 4);
  writeU16LE(out + 34, 16);
  memcpy(out + 36, "data", 4);
  writeU32LE(out + 40, WAV_FRAMES * 4);
  for (uint32_t i = 0; i < WAV_FRAMES; i++) {
    int16_t sample = (int16_t)((i % 96) * 37 + salt);
    writeU16LE(out + 44 + i * 4, (uint16_t)sample);
    writeU16LE(out + 46 + i * 4, (uint16_t)sample);
  }
  return WAV_BYTES;
}

static char *testResolvePath(FileSystem *fs, const char *relativePath) {
  (void)fs;
  if (relativePath == nullptr)
    return nullptr;
  size_t len = strlen(relativePath);
  char *copy = (char *)malloc(len + 1);
  if (copy != nullptr)
    memcpy(copy, relativePath, len + 1);
  return copy;
}

static bool testFileExists(FileSystem *fs, const char *relativePath) {
  (void)fs;
  return relativePath != nullptr &&
         (strcmp(relativePath, "audiogroup1.dat") == 0 ||
          strcmp(relativePath, "audiogroup2.dat") == 0);
}

DataWin *DataWin_parse(const char *filePath, DataWinParserOptions options) {
  (void)options;
  const uint8_t *wav = nullptr;
  size_t wavLen = 0;
  if (filePath != nullptr && strstr(filePath, "audiogroup1.dat") != nullptr) {
    wav = g_parseWav1;
    wavLen = g_parseWav1Len;
  } else if (filePath != nullptr &&
             strstr(filePath, "audiogroup2.dat") != nullptr) {
    wav = g_parseWav2;
    wavLen = g_parseWav2Len;
  }
  free((void *)filePath);
  if (wav == nullptr || wavLen == 0)
    return nullptr;
  DataWin *dw = (DataWin *)calloc(1, sizeof(DataWin));
  AudioEntry *entries = (AudioEntry *)calloc(1, sizeof(AudioEntry));
  if (dw == nullptr || entries == nullptr) {
    free(entries);
    free(dw);
    return nullptr;
  }
  entries[0].present = true;
  entries[0].dataSize = (uint32_t)wavLen;
  entries[0].data = (uint8_t *)wav;
  dw->audo.count = 1;
  dw->audo.entries = entries;
  return dw;
}

void DataWin_free(DataWin *dataWin) {
  if (dataWin == nullptr)
    return;
  free(dataWin->audo.entries);
  free(dataWin);
}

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

static bool fixtureInit(AudioRestoreFixture *fixture) {
  memset(fixture, 0, sizeof(*fixture));
  makeStereoPcmWav(fixture->wav0, -1200);
  makeStereoPcmWav(fixture->wav2, 900);

  fixture->baseAudio[0].present = true;
  fixture->baseAudio[0].dataSize = WAV_BYTES;
  fixture->baseAudio[0].data = fixture->wav0;
  fixture->dataWin.audo.count = 1;
  fixture->dataWin.audo.entries = fixture->baseAudio;

  fixture->sounds[0] = (Sound){.present = true,
                               .name = "snd_base_loop",
                               .flags = AUDIO_ENTRY_FLAG_IS_EMBEDDED,
                               .type = ".wav",
                               .file = "snd_base_loop",
                               .volume = 0.80f,
                               .pitch = 1.0f,
                               .audioGroup = 0,
                               .audioFile = 0};
  fixture->sounds[1] = (Sound){.present = true,
                               .name = "snd_group_one",
                               .flags = AUDIO_ENTRY_FLAG_IS_EMBEDDED,
                               .type = ".wav",
                               .file = "snd_group_one",
                               .volume = 1.0f,
                               .pitch = 1.0f,
                               .audioGroup = 1,
                               .audioFile = 0};
  fixture->sounds[2] = (Sound){.present = true,
                               .name = "snd_group_two",
                               .flags = AUDIO_ENTRY_FLAG_IS_EMBEDDED,
                               .type = ".wav",
                               .file = "snd_group_two",
                               .volume = 0.65f,
                               .pitch = 1.0f,
                               .audioGroup = 2,
                               .audioFile = 0};
  fixture->dataWin.sond.count = 3;
  fixture->dataWin.sond.sounds = fixture->sounds;
  fixture->groups[0] =
      (AudioGroup){.present = true, .name = "audiogroup_default"};
  fixture->groups[1] =
      (AudioGroup){.present = true, .name = "audiogroup_music"};
  fixture->groups[2] =
      (AudioGroup){.present = true, .name = "audiogroup_soundeffects"};
  fixture->dataWin.agrp.count = 3;
  fixture->dataWin.agrp.audioGroups = fixture->groups;

  fixture->fileSystemVtable.resolvePath = testResolvePath;
  fixture->fileSystemVtable.fileExists = testFileExists;
  fixture->fileSystem.vtable = &fixture->fileSystemVtable;

  fixture->ma = MaAudioSystem_createNoDevice(&fixture->dataWin);
  if (fixture->ma == nullptr)
    return false;
  fixture->audio = (AudioSystem *)fixture->ma;
  fixture->audio->vtable->init(fixture->audio, &fixture->dataWin,
                               &fixture->fileSystem);
  memset(&fixture->runner, 0, sizeof(fixture->runner));
  fixture->runner.dataWin = &fixture->dataWin;
  fixture->runner.audioSystem = fixture->audio;
  fixture->runner.requestedMasterGain = 1.0f;
  fixture->runner.lastMusicInstance = -1;
  fixture->runner.virtualAudioPositionsActive = false;
  return true;
}

static void fixtureDestroy(AudioRestoreFixture *fixture) {
  if (fixture != nullptr && fixture->audio != nullptr)
    fixture->audio->vtable->destroy(fixture->audio);
  if (fixture != nullptr)
    fixture->audio = nullptr;
}

static bool captureFixtureAudio(AudioRestoreFixture *fixture,
                                uint8_t **outBytes, size_t *outLen,
                                CaptureInstancesError *error) {
  return capture_audio(&fixture->runner, nullptr, outBytes, outLen, error);
}

static bool buildSemanticSnapshot(const uint8_t *bytes, size_t len,
                                  SemanticSnapshot *snapshot) {
  memset(snapshot, 0, sizeof(*snapshot));
  snapshot->audiBytes = (uint8_t *)malloc(len);
  if (snapshot->audiBytes == nullptr)
    return false;
  memcpy(snapshot->audiBytes, bytes, len);
  snapshot->audiLen = len;
  return vssnap_audi_decode_wire(bytes, len, &snapshot->audi);
}

static void freeSemanticSnapshotShallow(SemanticSnapshot *snapshot) {
  if (snapshot == nullptr)
    return;
  free(snapshot->audiBytes);
  vssnap_audi_free(snapshot->audi);
  memset(snapshot, 0, sizeof(*snapshot));
}

static bool prepareSourceScene(AudioRestoreFixture *fixture, bool enginePaused,
                               int32_t outIds[3]) {
  AudioSystem *audio = fixture->audio;
  audio->vtable->groupLoad(audio, 2);
  CHECK(audio->vtable->groupIsLoaded(audio, 2),
        "source audio group 2 did not load");

  int32_t voiceA = audio->vtable->playSound(audio, 0, 10, true);
  int32_t voiceB = audio->vtable->playSound(audio, 0, 20, true);
  int32_t voiceC = audio->vtable->playSound(audio, 2, 30, false);
  CHECK(voiceA == 100000 && voiceB == 100002 && voiceC == 100004,
        "unexpected fixture voice ids %d/%d/%d", voiceA, voiceB, voiceC);
  outIds[0] = voiceA;
  outIds[1] = voiceB;
  outIds[2] = voiceC;

  audio->vtable->update(audio, 1.0f / 60.0f);
  audio->vtable->update(audio, 1.0f / 60.0f);
  audio->vtable->setSoundGain(audio, voiceA, 0.25f, 2000);
  audio->vtable->update(audio, 1.0f / 60.0f);
  audio->vtable->setSoundPitch(audio, voiceB, 0.75f);
  // A GML-paused voice still owns its exact linear-fade tuple. Pausing must
  // not canonicalize that state away: semantic restore is voice-exact, not
  // merely audible-state-exact.
  audio->vtable->setSoundGain(audio, voiceB, 0.30f, 1000);
  audio->vtable->pauseSound(audio, voiceB);
  audio->vtable->setSoundGain(audio, voiceC, 0.40f, 0);
  audio->vtable->setListenerPosition(audio, 1.0f, 2.0f, 3.0f);
  audio->vtable->setMasterGainForListener(audio, 0.70f, 0);
  audio->vtable->setMasterGainForListener(audio, 0.50f, 2);
  audio->vtable->setGroupGain(audio, 2, 0.55f, 1500);
  fixture->runner.requestedMasterGain = 0.65f;
  fixture->runner.lastMusicInstance = voiceA;
  audio->vtable->setMasterGain(audio, 0.65f);
  audio->vtable->update(audio, 1.0f / 60.0f);

  if (enginePaused) {
    fixture->runner.paused = true;
    CHECK(audio->vtable->setEnginePaused != nullptr,
          "miniaudio backend lacks engine-pause capability");
    audio->vtable->setEnginePaused(audio, true);
  }
  return true;
}

static bool testAudioRoundTrip(bool enginePaused) {
  AudioRestoreFixture source;
  AudioRestoreFixture target;
  CHECK(fixtureInit(&source), "source fixture init failed");
  CHECK(fixtureInit(&target), "target fixture init failed");

  int32_t ids[3] = {0, 0, 0};
  bool sourceReady = prepareSourceScene(&source, enginePaused, ids);
  if (!sourceReady) {
    fixtureDestroy(&source);
    fixtureDestroy(&target);
    return false;
  }

  CaptureInstancesError error;
  memset(&error, 0, sizeof(error));
  uint8_t *captured = nullptr;
  size_t capturedLen = 0;
  bool ok = captureFixtureAudio(&source, &captured, &capturedLen, &error);
  CHECK(ok, "AUDI capture failed: %s", error.message);
  CHECK(captured != nullptr && capturedLen > 0,
        "AUDI capture returned no canonical bytes");

  SemanticSnapshot snapshot;
  CHECK(buildSemanticSnapshot(captured, capturedLen, &snapshot),
        "captured AUDI bytes failed strict decode");

  CHECK(snapshot.audi != nullptr &&
            vssnap_audi_validate_wire_shape(snapshot.audi) == nullptr,
        "captured AUDI object failed strict shape validation");
  {
    VssnapWireWriter canonical;
    vssnap_wire_writer_init(&canonical);
    CHECK(vssnap_audi_encode_wire(snapshot.audi, &canonical),
          "captured AUDI object failed canonical re-encode");
    CHECK(canonical.len == capturedLen &&
              memcmp(canonical.bytes, captured, capturedLen) == 0,
          "captured AUDI bytes are not canonical re-encode fixed points");
    vssnap_wire_writer_free(&canonical);

    VssnapAudi mutated = *snapshot.audi;
    VssnapAudiVoice voiceCopies[3];
    memcpy(voiceCopies, snapshot.audi->voices, sizeof(voiceCopies));
    mutated.voices = voiceCopies;
    voiceCopies[1].instanceId = voiceCopies[0].instanceId;
    CHECK(vssnap_audi_validate_wire_shape(&mutated) != nullptr,
          "duplicate voice instanceId passed AUDI validation");
    memcpy(voiceCopies, snapshot.audi->voices, sizeof(voiceCopies));
    voiceCopies[0].soundIndex = VSSNAP_AUDI_STREAM_INDEX_BASE;
    CHECK(vssnap_audi_validate_wire_shape(&mutated) != nullptr,
          "stream soundIndex passed AUDI validation");
    memcpy(voiceCopies, snapshot.audi->voices, sizeof(voiceCopies));
    voiceCopies[0].playing = 2;
    CHECK(vssnap_audi_validate_wire_shape(&mutated) != nullptr,
          "non-canonical voice bool passed AUDI validation");
  }

  // A stale pre-restore voice proves realization clears the physical table
  // rather than layering restored voices over it.
  int32_t stale = target.audio->vtable->playSound(target.audio, 0, 0, true);
  CHECK(stale >= 0, "target stale voice failed to start");
  // runner->paused is the INST-restored semantic state; realize_audio itself
  // must propagate it into backend enginePaused (no manual backend pre-seed).
  target.runner.paused = enginePaused;

  // The composed install protocol: prevalidation stages group parses before
  // the commit boundary, quiescence stops the stale physical population, and
  // realization consumes the staging atomically.
  AudioInstallStaging staging;
  AudioInstallStaging_init(&staging);
  memset(&error, 0, sizeof(error));
  ok = prepare_audio_install(&target.runner, &snapshot, &staging, &error);
  CHECK(ok, "AUDI prepare failed: %s", error.message);
  memset(&error, 0, sizeof(error));
  ok = quiesce_audio(&target.runner, &snapshot, &staging, &error);
  CHECK(ok, "AUDI quiesce failed: %s", error.message);
  memset(&error, 0, sizeof(error));
  ok = realize_audio(&target.runner, &snapshot, &staging, &error);
  CHECK(ok, "AUDI realize failed: %s", error.message);
  CHECK(staging.groups[2] == nullptr && (staging.stagedMask & 4u) == 0,
        "realize did not consume the staged group-2 parse");
  AudioInstallStaging_clear(&staging);
  CHECK(target.audio->vtable->groupIsLoaded(target.audio, 2),
        "cold restore did not preload sparse audio group 2");
  CHECK(arrlen(target.audio->audioGroups) == 3,
        "group table length %d after sparse load, want exactly 3",
        (int32_t)arrlen(target.audio->audioGroups));
  CHECK(target.audio->audioGroups[1] == nullptr,
        "sparse group hole at index 1 was not preserved");
  CHECK(target.audio->audioGroups[2] != nullptr,
        "sparse group index 2 is null after restore preload");

  uint8_t *roundTrip = nullptr;
  size_t roundTripLen = 0;
  memset(&error, 0, sizeof(error));
  ok = captureFixtureAudio(&target, &roundTrip, &roundTripLen, &error);
  CHECK(ok, "post-restore AUDI capture failed: %s", error.message);
  CHECK(roundTripLen == capturedLen &&
            memcmp(roundTrip, captured, capturedLen) == 0,
        "AUDI round-trip bytes differ: %zu vs %zu", roundTripLen, capturedLen);

  bool gmlPaused = false;
  CHECK(target.audio->vtable->getVoiceGmlPaused(target.audio, ids[0],
                                                &gmlPaused) &&
            !gmlPaused,
        "voice A unexpectedly carries GML pause after restore");
  CHECK(target.audio->vtable->getVoiceGmlPaused(target.audio, ids[1],
                                                &gmlPaused) &&
            gmlPaused,
        "voice B lost GML pause across restore");
  if (enginePaused) {
    CHECK(!target.audio->vtable->isPlaying(target.audio, ids[0]),
          "engine-paused voice A is physically playing before resume");
    target.audio->vtable->setEnginePaused(target.audio, false);
    CHECK(target.audio->vtable->isPlaying(target.audio, ids[0]),
          "voice A did not physically resume after engine unpause");
    CHECK(!target.audio->vtable->isPlaying(target.audio, ids[1]),
          "GML-paused voice B physically resumed with the engine");
  }

  int32_t nextId = target.audio->vtable->playSound(target.audio, 0, 0, true);
  CHECK(nextId == 100006,
        "counter reconciliation allowed collision or divergence: got %d",
        nextId);

  target.audio->fmodSystem = (struct FmodSystem *)(uintptr_t)1;
  memset(&error, 0, sizeof(error));
  CHECK(!realize_audio(&target.runner, &snapshot, nullptr, &error),
        "realize unexpectedly accepted non-null fmodSystem");
  CHECK(strstr(error.message, "fmodSystem") != nullptr,
        "fmod failure lacks named diagnostic: %s", error.message);
  target.audio->fmodSystem = nullptr;

  uint8_t *trailing = (uint8_t *)malloc(capturedLen + 1);
  CHECK(trailing != nullptr, "trailing mutation allocation failed");
  memcpy(trailing, captured, capturedLen);
  trailing[capturedLen] = 0;
  VssnapAudi *malformed = nullptr;
  CHECK(!vssnap_audi_decode_wire(trailing, capturedLen + 1, &malformed),
        "AUDI decoder accepted trailing bytes");
  free(trailing);

  free(roundTrip);
  freeSemanticSnapshotShallow(&snapshot);
  free(captured);
  fixtureDestroy(&source);
  fixtureDestroy(&target);
  return true;
}

int main(void) {
  static uint8_t group1Wav[WAV_BYTES];
  makeStereoPcmWav(group1Wav, -300);
  g_parseWav1 = group1Wav;
  g_parseWav1Len = WAV_BYTES; // parseable, but never loaded: the sparse hole
  static uint8_t group2Wav[WAV_BYTES];
  makeStereoPcmWav(group2Wav, 900);
  g_parseWav2 = group2Wav;
  g_parseWav2Len = WAV_BYTES;

  if (!testAudioRoundTrip(false))
    return 1;
  if (!testAudioRoundTrip(true))
    return 1;
  printf("audio_restore: PASS\n");
  return 0;
}
