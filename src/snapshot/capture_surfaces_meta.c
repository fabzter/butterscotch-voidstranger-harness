#include "snapshot/capture_surfaces_meta.h"

#include "runner.h"
#include "snapshot/capture_common.h"
#include "snapshot/capture_surfaces.h"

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

  VssnapSurf surf;
  if (!capture_surfaces_read_slot_map(runner, false, &surf, error))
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
  return capture_surfaces_install_slot_map(runner, surf, false, error);
}
