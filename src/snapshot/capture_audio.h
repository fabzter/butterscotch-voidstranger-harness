#ifndef BUTTERSCOTCH_SNAPSHOT_CAPTURE_AUDIO_H
#define BUTTERSCOTCH_SNAPSHOT_CAPTURE_AUDIO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "snapshot/capture_semantic.h"
#include "snapshot/vssnap_chunks_wire.h"
struct Runner;
struct DataWin;
typedef struct AudioSystem AudioSystem;

/* Restore-time staging for prevalidated audio group parses. Layer-3
 * prepare_audio_install fills this with detached group parses (decode-before-
 * commit); realize_audio installs them atomically into the backend during
 * post-commit realization. Ownership: entries belong to the staging object
 * until realize_audio transfers them into the backend (which nulls the entry);
 * entries never consumed (aborted/failed installs) are released by
 * AudioInstallStaging_clear. The struct is caller-owned and must outlive the
 * prepare -> commit window it services. */
typedef struct {
  struct DataWin *groups[VSSNAP_AUDI_MAX_GROUPS];
  uint64_t stagedMask;
} AudioInstallStaging;

void AudioInstallStaging_init(AudioInstallStaging *staging);
void AudioInstallStaging_clear(AudioInstallStaging *staging);

/* Whether a backend carries the complete exact-state hook set AUDI capture
 * and restore require. Production capture wiring uses this to offer the AUDI
 * feature bit only on capable lanes; incapable lanes keep producing the
 * pre-AUDI artifact shape rather than hard-failing every capture. */
bool capture_audio_backend_capable(const AudioSystem *audio);

/* Layer-3 semantic audio adapter. capture_audio emits canonical AUDI bytes;
 * prepare_audio_install validates and stages audio group dependencies before
 * memory commit; quiesce_audio suspends and stops every physical voice before
 * memory commit; realize_audio recreates the exact semantic audio state after
 * commit. install.c invokes only these callbacks; no audio-backend calls
 * belong to layer 2. The three install hooks share one AudioInstallStaging
 * object passed as their context. */
bool capture_audio(struct Runner *runner, void *context, uint8_t **outBytes,
                   size_t *outLen, CaptureInstancesError *error);
bool prepare_audio_install(struct Runner *runner,
                           const SemanticSnapshot *snapshot, void *context,
                           CaptureInstancesError *error);
bool quiesce_audio(struct Runner *runner, const SemanticSnapshot *snapshot,
                   void *context, CaptureInstancesError *error);
bool realize_audio(struct Runner *runner, const SemanticSnapshot *snapshot,
                   void *context, CaptureInstancesError *error);

#endif /* BUTTERSCOTCH_SNAPSHOT_CAPTURE_AUDIO_H */
