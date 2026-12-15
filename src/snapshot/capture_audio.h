#ifndef BUTTERSCOTCH_SNAPSHOT_CAPTURE_AUDIO_H
#define BUTTERSCOTCH_SNAPSHOT_CAPTURE_AUDIO_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "snapshot/capture_semantic.h"

struct Runner;

/* Layer-3 semantic audio adapter. capture_audio emits canonical AUDI bytes;
 * realize_audio validates, mutates, and reconciles the concrete audio backend
 * from an already-decoded semantic snapshot. install.c invokes only this
 * callback; no audio-backend calls belong to layer 2. */
bool capture_audio(struct Runner *runner, void *context, uint8_t **outBytes,
                   size_t *outLen, CaptureInstancesError *error);
bool realize_audio(struct Runner *runner, const SemanticSnapshot *snapshot,
                   void *context, CaptureInstancesError *error);

#endif /* BUTTERSCOTCH_SNAPSHOT_CAPTURE_AUDIO_H */
