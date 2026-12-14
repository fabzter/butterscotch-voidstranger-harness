#ifndef BUTTERSCOTCH_SNAPSHOT_CAPTURE_RENDER_H
#define BUTTERSCOTCH_SNAPSHOT_CAPTURE_RENDER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "snapshot/capture_semantic.h"

struct Runner;

/* Layer-2 RNDR adapter. Capture reads only renderer base fields and renderer
 * vtable query hooks; install decodes the fixed-size wire object, validates its
 * canonical shape, and delegates all backend mutation to restoreRenderState. */
bool capture_render(struct Runner *runner, void *context, uint8_t **outBytes,
                    size_t *outLen, CaptureInstancesError *error);
bool install_render_state(struct Runner *runner,
                          const SemanticSnapshot *snapshot, void *context,
                          CaptureInstancesError *error);

#endif /* BUTTERSCOTCH_SNAPSHOT_CAPTURE_RENDER_H */
