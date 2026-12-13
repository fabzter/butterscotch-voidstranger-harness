#include "snapshot/capture_surfaces_meta.h"

#include "runner.h"
#include "snapshot/capture_common.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

static bool capture_surfaces_dimension(float value, int32_t *outValue) {
  if (!isfinite((double)value))
    return false;
  double asDouble = (double)value;
  if (asDouble < 1.0 || asDouble > (double)INT32_MAX)
    return false;
  int32_t asInt = (int32_t)asDouble;
  if ((double)asInt != asDouble)
    return false;
  *outValue = asInt;
  return true;
}

bool capture_surfaces_meta(Runner *runner, void *context, uint8_t **outBytes,
                           size_t *outLen, CaptureInstancesError *error) {
  (void)context;
  if (error != nullptr) {
    error->code = CAPTURE_INSTANCES_ERROR_NONE;
    error->message[0] = '\0';
  }
  if (outBytes != nullptr)
    *outBytes = nullptr;
  if (outLen != nullptr)
    *outLen = 0;
  if (runner == nullptr || outBytes == nullptr || outLen == nullptr) {
    return capture_common_error(error, CAPTURE_INSTANCES_ERROR_INVALID_ARGUMENT,
                                "capture_surfaces_meta invalid argument");
  }
  Renderer *renderer = runner->renderer;
  if (renderer == nullptr || renderer->vtable == nullptr) {
    return capture_common_error(error,
                                CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                                "SURF capture requires a runner renderer");
  }
  if (renderer->vtable->surfaceSlotCount == nullptr) {
    return capture_common_error(
        error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
        "SURF capture requires renderer surfaceSlotCount hook");
  }

  uint32_t slotCount = renderer->vtable->surfaceSlotCount(renderer);
  if (slotCount > VSSNAP_SURF_MAX_SLOTS) {
    return capture_common_error(
        error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
        "SURF capture renderer slot count %u exceeds cap %u", slotCount,
        (uint32_t)VSSNAP_SURF_MAX_SLOTS);
  }
  if (slotCount != 0 && (renderer->vtable->surfaceExists == nullptr ||
                         renderer->vtable->getSurfaceWidth == nullptr ||
                         renderer->vtable->getSurfaceHeight == nullptr)) {
    return capture_common_error(
        error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
        "SURF capture requires renderer surface enumeration hooks");
  }

  VssnapSurf surf;
  memset(&surf, 0, sizeof(surf));
  surf.slotCount = slotCount;
  surf.applicationSurfaceId = runner->applicationSurfaceId;
  if (slotCount != 0) {
    surf.slots = (VssnapSurfSlot *)calloc(slotCount, sizeof(*surf.slots));
    if (surf.slots == nullptr) {
      return capture_common_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
                                  "SURF capture slot table allocation failed");
    }
  }

  for (uint32_t i = 0; i < slotCount; i++) {
    VssnapSurfSlot *slot = &surf.slots[i];
    slot->surfaceId = i;
    slot->mode = VSSNAP_SURF_MODE_METADATA_ONLY;
    if (!renderer->vtable->surfaceExists(renderer, (int32_t)i))
      continue;

    int32_t width = 0;
    int32_t height = 0;
    if (!capture_surfaces_dimension(
            renderer->vtable->getSurfaceWidth(renderer, (int32_t)i), &width) ||
        !capture_surfaces_dimension(
            renderer->vtable->getSurfaceHeight(renderer, (int32_t)i),
            &height)) {
      free(surf.slots);
      return capture_common_error(
          error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
          "SURF capture slot %u has nonintegral or out-of-range dimensions", i);
    }
    slot->present = 1;
    slot->width = (uint32_t)width;
    slot->height = (uint32_t)height;
  }

  const char *invalid = vssnap_surf_validate_wire_shape(&surf);
  if (invalid != nullptr) {
    free(surf.slots);
    return capture_common_error(
        error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
        "SURF capture produced invalid wire shape: %s", invalid);
  }

  VssnapWireWriter writer;
  vssnap_wire_writer_init(&writer);
  if (!vssnap_surf_encode_wire(&surf, &writer)) {
    free(surf.slots);
    vssnap_wire_writer_free(&writer);
    return capture_common_error(error, CAPTURE_INSTANCES_ERROR_WIRE,
                                "SURF wire encode failed");
  }
  free(surf.slots);
  return capture_common_finish_writer(&writer, outBytes, outLen, error, "SURF");
}

bool install_surfaces_meta(Runner *runner, const SemanticSnapshot *snapshot,
                           void *context, CaptureInstancesError *error) {
  (void)context;
  if (error != nullptr) {
    error->code = CAPTURE_INSTANCES_ERROR_NONE;
    error->message[0] = '\0';
  }
  if (runner == nullptr || snapshot == nullptr) {
    return capture_common_error(error, CAPTURE_INSTANCES_ERROR_INVALID_ARGUMENT,
                                "install_surfaces_meta invalid argument");
  }
  const VssnapSurf *surf = snapshot->surf;
  if (surf == nullptr)
    return true;

  const char *invalid = vssnap_surf_validate_wire_shape(surf);
  if (invalid != nullptr) {
    return capture_common_error(error, CAPTURE_INSTANCES_ERROR_WIRE,
                                "SURF install rejected invalid wire shape: %s",
                                invalid);
  }
  Renderer *renderer = runner->renderer;
  if (renderer == nullptr || renderer->vtable == nullptr ||
      renderer->vtable->installSurfaceTable == nullptr) {
    return capture_common_error(
        error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
        "SURF install requires renderer installSurfaceTable hook");
  }

  RendererSurfaceInstallSlot *installSlots = nullptr;
  if (surf->slotCount != 0) {
    installSlots = (RendererSurfaceInstallSlot *)calloc(surf->slotCount,
                                                        sizeof(*installSlots));
    if (installSlots == nullptr) {
      return capture_common_error(
          error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
          "SURF install slot translation allocation failed");
    }
  }
  for (uint32_t i = 0; i < surf->slotCount; i++) {
    const VssnapSurfSlot *slot = &surf->slots[i];
    installSlots[i].present = slot->present != 0;
    if (!installSlots[i].present)
      continue;
    if (slot->width == 0 || slot->height == 0 ||
        slot->width > (uint32_t)INT32_MAX ||
        slot->height > (uint32_t)INT32_MAX) {
      free(installSlots);
      return capture_common_error(
          error, CAPTURE_INSTANCES_ERROR_WIRE,
          "SURF install slot %u has zero or out-of-range dimensions", i);
    }
    installSlots[i].width = (int32_t)slot->width;
    installSlots[i].height = (int32_t)slot->height;
  }

  const char *backendError = nullptr;
  bool ok = renderer->vtable->installSurfaceTable(
      renderer, installSlots, surf->slotCount, surf->applicationSurfaceId,
      &backendError);
  free(installSlots);
  if (!ok) {
    if (backendError != nullptr && backendError[0] != '\0') {
      return capture_common_error(
          error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
          "SURF renderer install failed: %s", backendError);
    }
    return capture_common_error(
        error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
        "SURF renderer install failed without a named diagnostic");
  }
  return true;
}
