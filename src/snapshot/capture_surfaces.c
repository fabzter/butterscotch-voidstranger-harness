#include "snapshot/capture_surfaces.h"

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

void capture_surfaces_free_slot_map(VssnapSurf *surf) {
  if (surf == nullptr)
    return;
  if (surf->slots != nullptr) {
    for (uint32_t i = 0; i < surf->slotCount; i++)
      free(surf->slots[i].pixels);
  }
  free(surf->slots);
  memset(surf, 0, sizeof(*surf));
}

static bool
capture_surfaces_validate_static_assets(Runner *runner, Renderer *renderer,
                                        CaptureInstancesError *error) {
  if (renderer->vtable->validateStaticAssetCounts == nullptr) {
    return capture_common_error(
        error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
        "SURF capture requires renderer validateStaticAssetCounts hook");
  }
  const char *validationError = nullptr;
  if (!renderer->vtable->validateStaticAssetCounts(renderer,
                                                   &validationError)) {
    if (validationError != nullptr && validationError[0] != '\0') {
      return capture_common_error(
          error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
          "SURF capture static asset validation failed: %s", validationError);
    }
    return capture_common_error(error,
                                CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                                "SURF capture static asset validation failed "
                                "without a named diagnostic");
  }

  const DataWin *dataWin =
      runner->dataWin != nullptr ? runner->dataWin : renderer->dataWin;
  if (dataWin == nullptr) {
    return capture_common_error(error,
                                CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                                "SURF capture requires data.win inventory");
  }
  if (dataWin->font.count != dataWin->originalFontCount) {
    return capture_common_error(
        error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
        "SURF capture data.win FONT count %u diverged from parse-time original "
        "%u",
        dataWin->font.count, dataWin->originalFontCount);
  }
  return true;
}

bool capture_surfaces_read_slot_map(Runner *runner, bool readPixels,
                                    VssnapSurf *outSurf,
                                    CaptureInstancesError *error) {
  if (outSurf != nullptr)
    memset(outSurf, 0, sizeof(*outSurf));
  if (runner == nullptr || outSurf == nullptr) {
    return capture_common_error(error, CAPTURE_INSTANCES_ERROR_INVALID_ARGUMENT,
                                "SURF capture invalid argument");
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
  if (!capture_surfaces_validate_static_assets(runner, renderer, error))
    return false;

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
  if (readPixels && slotCount != 0 &&
      renderer->vtable->surfaceGetPixels == nullptr) {
    return capture_common_error(
        error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
        "SURF pixel capture requires renderer surfaceGetPixels hook");
  }

  outSurf->slotCount = slotCount;
  outSurf->applicationSurfaceId = runner->applicationSurfaceId;
  if (slotCount != 0) {
    outSurf->slots =
        (VssnapSurfSlot *)calloc(slotCount, sizeof(*outSurf->slots));
    if (outSurf->slots == nullptr) {
      memset(outSurf, 0, sizeof(*outSurf));
      return capture_common_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
                                  "SURF capture slot table allocation failed");
    }
  }

  bool ok = false;
  uint64_t totalPixelBytes = 0;
  for (uint32_t i = 0; i < slotCount; i++) {
    VssnapSurfSlot *slot = &outSurf->slots[i];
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
      capture_common_error(
          error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
          "SURF capture slot %u has nonintegral or out-of-range dimensions", i);
      goto done;
    }
    slot->present = 1;
    slot->width = (uint32_t)width;
    slot->height = (uint32_t)height;

    if (readPixels) {
      uint64_t pixelBytes =
          (uint64_t)(uint32_t)width * (uint64_t)(uint32_t)height * UINT64_C(4);
      if (pixelBytes > VSSNAP_SURF_MAX_DECODE_PIXEL_BYTES - totalPixelBytes) {
        capture_common_error(
            error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
            "SURF capture slot %u exceeds the cumulative pixel byte cap", i);
        goto done;
      }
      slot->pixels = (uint8_t *)malloc((size_t)pixelBytes);
      if (slot->pixels == nullptr) {
        capture_common_error(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
                             "SURF capture slot %u pixel allocation failed", i);
        goto done;
      }
      if (!renderer->vtable->surfaceGetPixels(renderer, (int32_t)i,
                                              slot->pixels)) {
        capture_common_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                             "SURF capture surfaceGetPixels failed for slot %u",
                             i);
        goto done;
      }
      slot->pixelPayloadLength = pixelBytes;
      slot->hasPixels = 1;
      slot->mode = VSSNAP_SURF_MODE_PIXEL_RGBA8;
      totalPixelBytes += pixelBytes;
    }
  }

  const char *invalid = vssnap_surf_validate_wire_shape(outSurf);
  if (invalid != nullptr) {
    capture_common_error(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                         "SURF capture produced invalid wire shape: %s",
                         invalid);
    goto done;
  }
  ok = true;

done:
  if (!ok)
    capture_surfaces_free_slot_map(outSurf);
  return ok;
}

bool capture_surfaces(Runner *runner, void *context, uint8_t **outBytes,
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
                                "capture_surfaces invalid argument");
  }

  VssnapSurf surf;
  if (!capture_surfaces_read_slot_map(runner, true, &surf, error))
    return false;

  VssnapWireWriter writer;
  vssnap_wire_writer_init(&writer);
  if (!vssnap_surf_encode_wire(&surf, &writer)) {
    capture_surfaces_free_slot_map(&surf);
    vssnap_wire_writer_free(&writer);
    return capture_common_error(error, CAPTURE_INSTANCES_ERROR_WIRE,
                                "SURF wire encode failed");
  }
  capture_surfaces_free_slot_map(&surf);
  return capture_common_finish_writer(&writer, outBytes, outLen, error, "SURF");
}

bool capture_surfaces_translate_install_slots(
    const VssnapSurf *surf, bool includePixels,
    RendererSurfaceInstallSlot **outSlots, CaptureInstancesError *error) {
  if (outSlots != nullptr)
    *outSlots = nullptr;
  if (surf == nullptr || outSlots == nullptr) {
    return capture_common_error(
        error, CAPTURE_INSTANCES_ERROR_INVALID_ARGUMENT,
        "SURF install slot translation invalid argument");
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
    if (slot->mode == VSSNAP_SURF_MODE_PIXEL_RGBA8) {
      if (!includePixels) {
        free(installSlots);
        return capture_common_error(
            error, CAPTURE_INSTANCES_ERROR_WIRE,
            "SURF metadata-only install rejects pixel payload in slot %u", i);
      }
      installSlots[i].pixels = slot->pixels;
      installSlots[i].pixelLength = slot->pixelPayloadLength;
    } else if (slot->mode != VSSNAP_SURF_MODE_METADATA_ONLY) {
      free(installSlots);
      return capture_common_error(
          error, CAPTURE_INSTANCES_ERROR_WIRE,
          "SURF install slot %u has unsupported payload mode %u", i,
          (uint32_t)slot->mode);
    }
  }

  *outSlots = installSlots;
  return true;
}

bool capture_surfaces_install_slot_map(Runner *runner, const VssnapSurf *surf,
                                       bool includePixels,
                                       CaptureInstancesError *error) {
  if (runner == nullptr || surf == nullptr) {
    return capture_common_error(error, CAPTURE_INSTANCES_ERROR_INVALID_ARGUMENT,
                                "SURF install invalid argument");
  }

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
  if (!capture_surfaces_translate_install_slots(surf, includePixels,
                                                &installSlots, error))
    return false;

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

bool install_surfaces(Runner *runner, const SemanticSnapshot *snapshot,
                      void *context, CaptureInstancesError *error) {
  (void)context;
  if (error != nullptr) {
    error->code = CAPTURE_INSTANCES_ERROR_NONE;
    error->message[0] = '\0';
  }
  if (runner == nullptr || snapshot == nullptr) {
    return capture_common_error(error, CAPTURE_INSTANCES_ERROR_INVALID_ARGUMENT,
                                "install_surfaces invalid argument");
  }
  const VssnapSurf *surf = snapshot->surf;
  if (surf == nullptr)
    return true;
  return capture_surfaces_install_slot_map(runner, surf, true, error);
}
