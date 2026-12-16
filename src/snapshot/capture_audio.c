#include "snapshot/capture_audio.h"

#include "runner.h"
#include "snapshot/capture_common.h"
#include "stb_ds.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

static bool audi_error(CaptureInstancesError *error,
                       CaptureInstancesErrorCode code, const char *message) {
  return capture_common_error(error, code, "%s", message);
}

static bool audi_capabilities_complete(const AudioSystem *audio) {
  return audio != NULL && audio->vtable != NULL &&
         audio->vtable->suspend != NULL && audio->vtable->resume != NULL &&
         audio->vtable->stopAll != NULL &&
         audio->vtable->stopSound != NULL &&
         audio->vtable->getTrackPositions != NULL &&
         audio->vtable->groupLoad != NULL &&
         audio->vtable->groupIsLoaded != NULL &&
         audio->vtable->groupIsUsable != NULL &&
         audio->vtable->playSoundWithInstanceId != NULL &&
         audio->vtable->setTrackPosition != NULL &&
         audio->vtable->setSoundPitch != NULL &&
         audio->vtable->pauseSound != NULL &&
         audio->vtable->getNextInstanceCounter != NULL &&
         audio->vtable->setNextInstanceCounter != NULL &&
         audio->vtable->getListenerPosition != NULL &&
         audio->vtable->getListenerGain != NULL &&
         audio->vtable->setMasterGainForListener != NULL &&
         audio->vtable->setMasterGain != NULL &&
         audio->vtable->setListenerPosition != NULL &&
         audio->vtable->getGroupGainState != NULL &&
         audio->vtable->setGroupGainState != NULL &&
         audio->vtable->getLoadedAudioGroupMask != NULL &&
         audio->vtable->getVoiceGmlPaused != NULL &&
         audio->vtable->setEnginePaused != NULL &&
         audio->vtable->setVoiceFadeState != NULL;
}

static void audi_free(VssnapAudi *audi) {
  if (audi == NULL)
    return;
  free(audi->voices);
  free(audi->groupGains);
  free(audi);
}

static bool audi_validate_donor_voice(const DataWin *donor,
                                      const VssnapAudiVoice *voice,
                                      const char **outWhy) {
  if (donor == NULL || donor->sond.sounds == NULL || voice->soundIndex < 0 ||
      (uint32_t)voice->soundIndex >= donor->sond.count) {
    *outWhy = "AUDI voice soundIndex is outside donor SOND";
    return false;
  }
  const Sound *sound = &donor->sond.sounds[voice->soundIndex];
  uint32_t agrpCount = donor->agrp.count == 0 ? 1u : donor->agrp.count;
  if (sound->audioGroup < 0 || (uint32_t)sound->audioGroup >= agrpCount) {
    *outWhy = "AUDI voice audio group is outside donor AGRP";
    return false;
  }
  return true;
}

static bool audi_validate_donor_state(const DataWin *donor,
                                      const VssnapAudi *audi,
                                      const char **outWhy) {
  uint32_t agrpCount =
      donor != NULL && donor->agrp.count != 0 ? donor->agrp.count : 1u;
  if (audi->groupCount != agrpCount) {
    *outWhy = "AUDI groupCount disagrees with donor AGRP";
    return false;
  }
  for (uint32_t i = 1; i < audi->groupCount && i < 64; i++) {
    if ((audi->loadedAudioGroupMask & (UINT64_C(1) << i)) != 0 &&
        (donor == NULL || donor->agrp.audioGroups == NULL ||
         i >= donor->agrp.count)) {
      *outWhy = "AUDI loaded group bit is outside donor AGRP";
      return false;
    }
  }
  for (uint32_t i = 0; i < audi->voiceCount; i++) {
    if (!audi_validate_donor_voice(donor, &audi->voices[i], outWhy))
      return false;
  }
  return true;
}

bool capture_audio(Runner *runner, void *context, uint8_t **outBytes,
                   size_t *outLen, CaptureInstancesError *error) {
  (void)context;
  if (error != NULL) {
    error->code = CAPTURE_INSTANCES_ERROR_NONE;
    error->message[0] = '\0';
  }
  if (outBytes != NULL)
    *outBytes = NULL;
  if (outLen != NULL)
    *outLen = 0;
  if (runner == NULL || outBytes == NULL || outLen == NULL)
    return audi_error(error, CAPTURE_INSTANCES_ERROR_INVALID_ARGUMENT,
                      "capture_audio invalid argument");
  AudioSystem *audio = runner->audioSystem;
  if (!audi_capabilities_complete(audio))
    return audi_error(
        error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
        "AUDI capture requires complete exact-state audio capability hooks");
  if (audio->fmodSystem != NULL)
    return audi_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                      "AUDI capture hard-fails while fmodSystem is non-null");
  if (audio->vtable->hasActiveStreams != NULL &&
      audio->vtable->hasActiveStreams(audio))
    return audi_error(
        error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
        "AUDI stream table is hard-unsupported in the initial era");
  DataWin *donor = runner->dataWin;
  if (donor == NULL)
    return audi_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                      "AUDI capture requires donor DataWin");

  VssnapAudi *audi = calloc(1, sizeof(*audi));
  if (audi == NULL)
    return audi_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                      "AUDI capture allocation failed");
  audi->groupCount = donor->agrp.count == 0 ? 1u : donor->agrp.count;
  if (audi->groupCount > VSSNAP_AUDI_MAX_GROUPS) {
    audi_free(audi);
    return audi_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                      "AUDI donor group count exceeds wire cap");
  }
  audi->groupGains = calloc(audi->groupCount, sizeof(*audi->groupGains));
  if (audi->groupGains == NULL) {
    audi_free(audi);
    return audi_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                      "AUDI group table allocation failed");
  }

  int32_t voiceCount = 0;
  AudioTrackPosition backendPositions[VSSNAP_AUDI_MAX_VOICES];
  AudioTrackPosition *positions = NULL;
  bool positionsAreVirtual = runner->virtualAudioPositionsActive;
  if (positionsAreVirtual) {
    voiceCount = (int32_t)arrlen(runner->virtualAudioPositions);
    positions = runner->virtualAudioPositions;
  } else {
    if (audio->vtable->getTrackPositions == NULL) {
      audi_free(audi);
      return audi_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                        "AUDI capture requires track-position enumeration");
    }
    voiceCount = audio->vtable->getTrackPositions(audio, backendPositions,
                                                  VSSNAP_AUDI_MAX_VOICES);
    positions = backendPositions;
  }
  if (voiceCount < 0 || voiceCount > (int32_t)VSSNAP_AUDI_MAX_VOICES) {
    audi_free(audi);
    return audi_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                      "AUDI voice count exceeds wire cap");
  }
  audi->voiceCount = (uint32_t)voiceCount;
  if (voiceCount != 0) {
    audi->voices = calloc((size_t)voiceCount, sizeof(*audi->voices));
    if (audi->voices == NULL) {
      audi_free(audi);
      return audi_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                        "AUDI voice table allocation failed");
    }
  }

  for (int32_t i = 0; i < voiceCount; i++) {
    const AudioTrackPosition *position = &positions[i];
    if (position->soundIndex < 0 ||
        position->soundIndex >= VSSNAP_AUDI_STREAM_INDEX_BASE) {
      audi_free(audi);
      return audi_error(
          error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
          "AUDI stream voices are hard-unsupported in the initial era");
    }
    VssnapAudiVoice *voice = &audi->voices[i];
    voice->instanceId = position->instanceId;
    voice->soundIndex = position->soundIndex;
    voice->positionSeconds = position->positionSeconds;
    voice->playing = position->playing ? 1u : 0u;
    if (!positionsAreVirtual) {
      bool gmlPaused = false;
      if (!audio->vtable->getVoiceGmlPaused(audio, position->instanceId,
                                            &gmlPaused)) {
        audi_free(audi);
        return audi_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                          "AUDI capture could not observe GML pause state");
      }
      voice->playing = gmlPaused ? 0u : 1u;
    }
    voice->looping = position->looping ? 1u : 0u;
    voice->gain = position->gain;
    voice->pitch = position->pitch;
    voice->fadeStartGain = position->fadeStartGain;
    voice->fadeTargetGain = position->fadeTargetGain;
    voice->fadeTimeRemainingSeconds = position->fadeTimeRemainingSeconds;
    voice->fadeTotalTimeSeconds = position->fadeTotalTimeSeconds;
    const char *why = NULL;
    if (!audi_validate_donor_voice(donor, voice, &why)) {
      audi_free(audi);
      return capture_common_error(
          error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE, "%s", why);
    }
  }

  audi->loadedAudioGroupMask = audio->vtable->getLoadedAudioGroupMask(audio);
  audi->nextInstanceCounter = audio->vtable->getNextInstanceCounter(audio);
  audi->lastMusicInstance = runner->lastMusicInstance;
  if (!audio->vtable->getListenerPosition(audio, &audi->listenerX,
                                          &audi->listenerY, &audi->listenerZ)) {
    audi_free(audi);
    return audi_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                      "AUDI listener position unavailable");
  }
  for (uint32_t i = 0; i < VSSNAP_AUDI_LISTENER_COUNT; i++) {
    if (!audio->vtable->getListenerGain(audio, (int32_t)i,
                                        &audi->listenerGains[i])) {
      audi_free(audi);
      return audi_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                        "AUDI listener gain unavailable");
    }
  }
  audi->requestedMasterGain = runner->requestedMasterGain;
  for (uint32_t i = 0; i < audi->groupCount; i++) {
    AudioGroupGain group = {0};
    if (audio->groupGains != NULL && i < audio->groupGainCount &&
        audio->vtable->getGroupGainState(audio, (int32_t)i, &group)) {
      audi->groupGains[i].current = group.current;
      audi->groupGains[i].start = group.start;
      audi->groupGains[i].target = group.target;
      audi->groupGains[i].timeRemaining = group.timeRemaining;
      audi->groupGains[i].totalTime = group.totalTime;
    } else {
      audi->groupGains[i].current = 1.0f;
      audi->groupGains[i].start = 1.0f;
      audi->groupGains[i].target = 1.0f;
    }
  }

  const char *validation = vssnap_audi_validate_wire_shape(audi);
  if (validation != NULL) {
    audi_free(audi);
    return capture_common_error(
        error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
        "AUDI capture validation failed: %s", validation);
  }
  VssnapWireWriter writer;
  vssnap_wire_writer_init(&writer);
  if (!vssnap_audi_encode_wire(audi, &writer)) {
    audi_free(audi);
    vssnap_wire_writer_free(&writer);
    return audi_error(error, CAPTURE_INSTANCES_ERROR_WIRE,
                      "AUDI wire encode failed");
  }
  audi_free(audi);
  return capture_common_finish_writer(&writer, outBytes, outLen, error, "AUDI");
}

bool realize_audio(Runner *runner, const SemanticSnapshot *snapshot,
                   void *context, CaptureInstancesError *error) {
  (void)context;
  if (error != NULL) {
    error->code = CAPTURE_INSTANCES_ERROR_NONE;
    error->message[0] = '\0';
  }
  if (runner == NULL || snapshot == NULL || snapshot->audi == NULL)
    return audi_error(error, CAPTURE_INSTANCES_ERROR_INVALID_ARGUMENT,
                      "realize_audio invalid argument");
  const VssnapAudi *audi = snapshot->audi;
  const char *validation = vssnap_audi_validate_wire_shape(audi);
  if (validation != NULL)
    return capture_common_error(
        error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
        "AUDI realize validation failed: %s", validation);
  AudioSystem *audio = runner->audioSystem;
  if (!audi_capabilities_complete(audio))
    return audi_error(
        error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
        "AUDI restore requires complete exact-state audio capability hooks");
  if (audio->fmodSystem != NULL)
    return audi_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                      "AUDI restore hard-fails while fmodSystem is non-null");
  if (audio->vtable->hasActiveStreams != NULL &&
      audio->vtable->hasActiveStreams(audio))
    return audi_error(
        error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
        "AUDI stream table is hard-unsupported in the initial era");
  const char *donorWhy = NULL;
  if (!audi_validate_donor_state(runner->dataWin, audi, &donorWhy))
    return capture_common_error(
        error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE, "%s", donorWhy);

  // Mutation begins only after decode, schema, capability, donor-reference,
  // stream, and FMOD validation have all succeeded. Stop the physical backend
  // before replacing its semantic population; voices absent from AUDI must not
  // survive a restore.
  audio->vtable->suspend(audio);
  AudioTrackPosition physical[VSSNAP_AUDI_MAX_VOICES];
  int32_t physicalCount = audio->vtable->getTrackPositions(
      audio, physical, VSSNAP_AUDI_MAX_VOICES);
  for (int32_t i = 0; i < physicalCount && i < (int32_t)VSSNAP_AUDI_MAX_VOICES; i++)
    audio->vtable->stopSound(audio, physical[i].instanceId);
  audio->vtable->stopAll(audio);

  for (uint32_t group = 1; group < audi->groupCount && group < 64; group++) {
    if ((audi->loadedAudioGroupMask & (UINT64_C(1) << group)) == 0)
      continue;
    audio->vtable->groupLoad(audio, (int32_t)group);
    if (!audio->vtable->groupIsLoaded(audio, (int32_t)group)) {
      audio->vtable->resume(audio);
      return audi_error(
          error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
          "AUDI restore could not materialize a serialized loaded group");
    }
  }

  int32_t requiredCounter = audi->nextInstanceCounter;
  for (uint32_t i = 0; i < audi->voiceCount; i++) {
    const VssnapAudiVoice *voice = &audi->voices[i];
    int32_t instanceId = audio->vtable->playSoundWithInstanceId(
        audio, voice->soundIndex, 0, voice->looping != 0, voice->instanceId);
    if (instanceId != voice->instanceId) {
      audio->vtable->resume(audio);
      return audi_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                        "AUDI explicit-id voice realization failed");
    }
    audio->vtable->setTrackPosition(audio, instanceId, voice->positionSeconds);
    audio->vtable->setSoundPitch(audio, instanceId, voice->pitch);
    AudioTrackPosition exact = {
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
    if (!audio->vtable->setVoiceFadeState(audio, instanceId, &exact)) {
      audio->vtable->resume(audio);
      return audi_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                        "AUDI exact voice fade-state realization failed");
    }
    if (!voice->playing)
      audio->vtable->pauseSound(audio, instanceId);
    int32_t required = AudioSystem_reconcileNextInstanceCounterAfterRealization(
        0, voice->instanceId, VSSNAP_AUDI_INSTANCE_ID_BASE);
    if (required > requiredCounter)
      requiredCounter = required;
  }
  if (!audio->vtable->setNextInstanceCounter(audio, requiredCounter)) {
    audio->vtable->resume(audio);
    return audi_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                      "AUDI next-instance-counter reconciliation failed");
  }

  for (uint32_t i = 0; i < audi->groupCount; i++) {
    AudioGroupGain group = {
        .current = audi->groupGains[i].current,
        .start = audi->groupGains[i].start,
        .target = audi->groupGains[i].target,
        .timeRemaining = audi->groupGains[i].timeRemaining,
        .totalTime = audi->groupGains[i].totalTime,
    };
    if (!audio->vtable->setGroupGainState(audio, (int32_t)i, &group)) {
      audio->vtable->resume(audio);
      return audi_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                        "AUDI exact group gain-state realization failed");
    }
  }
  audio->vtable->setListenerPosition(audio, audi->listenerX, audi->listenerY,
                                     audi->listenerZ);
  for (uint32_t i = 0; i < VSSNAP_AUDI_LISTENER_COUNT; i++)
    audio->vtable->setMasterGainForListener(audio, audi->listenerGains[i],
                                            (int32_t)i);
  float masterGain =
      runner->audioOutputSuppressed ? 0.0f : audi->requestedMasterGain;
  audio->vtable->setMasterGain(audio, masterGain);
  runner->requestedMasterGain = audi->requestedMasterGain;
  runner->lastMusicInstance = audi->lastMusicInstance;
  audio->vtable->resume(audio);
  if (error != NULL)
    error->code = CAPTURE_INSTANCES_ERROR_NONE;
  return true;
}
