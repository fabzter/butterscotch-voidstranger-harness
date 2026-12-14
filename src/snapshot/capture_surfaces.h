#ifndef BUTTERSCOTCH_SNAPSHOT_CAPTURE_SURFACES_H
#define BUTTERSCOTCH_SNAPSHOT_CAPTURE_SURFACES_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "renderer.h"
#include "snapshot/capture_semantic.h"

struct Runner;

/* Pixel-bearing SURF adapter. capture_surfaces emits canonical mode-1 slots
 * through the renderer's surfaceGetPixels hook; install_surfaces accepts both
 * legacy mode-0 and pixel-bearing mode-1 wire shapes and forwards transient
 * pixel pointers to the renderer's atomic installSurfaceTable hook. */
bool capture_surfaces(struct Runner *runner, void *context, uint8_t **outBytes,
                      size_t *outLen, CaptureInstancesError *error);
bool install_surfaces(struct Runner *runner, const SemanticSnapshot *snapshot,
                      void *context, CaptureInstancesError *error);

/* Shared internals used by the metadata-only compatibility adapter. These are
 * layer-2 helpers only: they speak the renderer vtable contract and never name
 * a concrete backend. */
bool capture_surfaces_read_slot_map(struct Runner *runner, bool readPixels,
                                    VssnapSurf *outSurf,
                                    CaptureInstancesError *error);
void capture_surfaces_free_slot_map(VssnapSurf *surf);
bool capture_surfaces_translate_install_slots(
    const VssnapSurf *surf, bool includePixels,
    RendererSurfaceInstallSlot **outSlots, CaptureInstancesError *error);
bool capture_surfaces_install_slot_map(struct Runner *runner,
                                       const VssnapSurf *surf,
                                       bool includePixels,
                                       CaptureInstancesError *error);

#endif /* BUTTERSCOTCH_SNAPSHOT_CAPTURE_SURFACES_H */
