#ifndef _BS_MA_AUDIO_SYSTEM_H_
#define _BS_MA_AUDIO_SYSTEM_H_

#include "common.h"
#include "audio_system.h"

#include "miniaudio.h"

#define MAX_SOUND_INSTANCES 128
#define SOUND_INSTANCE_ID_BASE 100000
#define MAX_AUDIO_STREAMS 32
// This is the index space that the native runner uses
#define AUDIO_STREAM_INDEX_BASE 300000
#define MAX_LISTENERS 4

typedef struct {
    bool active;
    bool pendingStart;
    int32_t soundIndex; // SOND resource that spawned this
    int32_t instanceId; // unique ID returned to GML
    ma_sound maSound; // miniaudio sound object
    ma_decoder decoder; // decoder for memory-based audio
    bool ownsDecoder; // true if decoder needs uninit
    float targetGain;
    float currentGain;
    float fadeTimeRemaining;
    float fadeTotalTime;
    float startGain;
    int32_t priority;
    // GML-owned pause state. Engine/runner pausing is tracked separately so
    // semantic capture can distinguish a user-paused voice from a voice that
    // is merely silent because the whole runner is paused.
    bool gmlPaused;
} SoundInstance;

typedef struct {
    bool active;
    char* filePath; // resolved file path (owned, freed on destroy)
    float initialGain;
    float initialPitch;
    float lengthSeconds;
} AudioStreamEntry;

typedef struct {
    AudioSystem base;
    ma_engine engine;
    ma_device device;
    // Null-device mode runs the real miniaudio node graph without an OS audio
    // device. maUpdate manually pumps this many deterministic PCM frames.
    bool noDevice;
    float* noDevicePcmBuffer;
    ma_uint64 noDevicePcmBufferFrames;
    ma_uint64 noDevicePumpedFrames;
    double noDeviceFractionalFrames;
    SoundInstance instances[MAX_SOUND_INSTANCES];
    int32_t nextInstanceCounter;
    FileSystem* fileSystem;
    AudioStreamEntry streams[MAX_AUDIO_STREAMS];
    ma_sound_group listenerGroups[MAX_LISTENERS];
    float listenerGains[MAX_LISTENERS];
    // Sparse parallel table for index-addressed audio-group loading. A set
    // entry means load was attempted, whether it produced a real DataWin, a
    // missing-file empty object, or a parse failure.
    bool* audioGroupLoadAttempted;
    bool enginePaused;
    // Restore fast-forward mode: GML-visible instance ids keep advancing, but
    // no finite realtime mixer voice is allocated until interactive handback.
    bool voiceAllocationSuppressed;
} MaAudioSystem;

MaAudioSystem* MaAudioSystem_create(DataWin* dataWin);
MaAudioSystem* MaAudioSystem_createNoDevice(DataWin* dataWin);

#endif /* _BS_MA_AUDIO_SYSTEM_H_ */
