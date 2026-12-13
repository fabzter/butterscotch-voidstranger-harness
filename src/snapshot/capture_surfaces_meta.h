#ifndef _BS_SNAPSHOT_CAPTURE_SURFACES_META_H_
#define _BS_SNAPSHOT_CAPTURE_SURFACES_META_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "snapshot/capture_semantic.h"

struct Runner;

/* Canonical SURF backend adapter. capture_surfaces_meta returns malloc-owned
 * canonical wire bytes in outBytes on success. install_surfaces_meta is a
 * no-op for snapshots without a decoded SURF object and otherwise requires a
 * renderer installSurfaceTable hook. context is currently unused. */
bool capture_surfaces_meta(struct Runner *runner, void *context,
                           uint8_t **outBytes, size_t *outLen,
                           CaptureInstancesError *error);
bool install_surfaces_meta(struct Runner *runner,
                           const SemanticSnapshot *snapshot, void *context,
                           CaptureInstancesError *error);

#endif /* _BS_SNAPSHOT_CAPTURE_SURFACES_META_H_ */
