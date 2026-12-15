#include "snapshot/capture_semantic.h"

#include "data_win.h"
#include "runner.h"
#include "stb_ds.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static char g_captureSemanticError[CAPTURE_INSTANCES_ERROR_MESSAGE_CAP] = "";
static CaptureInstancesErrorCode g_captureSemanticErrorCode =
    CAPTURE_INSTANCES_ERROR_NONE;

const char *capture_semantic_last_error(void) { return g_captureSemanticError; }

CaptureInstancesErrorCode capture_semantic_last_error_code(void) {
  return g_captureSemanticErrorCode;
}

void capture_semantic_clear_last_error(void) {
  g_captureSemanticError[0] = '\0';
  g_captureSemanticErrorCode = CAPTURE_INSTANCES_ERROR_NONE;
}

static bool semantic_fail(CaptureInstancesError *error,
                          CaptureInstancesErrorCode code, const char *format,
                          ...) {
  char message[CAPTURE_INSTANCES_ERROR_MESSAGE_CAP];
  va_list args;
  va_start(args, format);
  vsnprintf(message, sizeof(message), format, args);
  va_end(args);
  snprintf(g_captureSemanticError, sizeof(g_captureSemanticError), "%s",
           message);
  g_captureSemanticErrorCode = code;
  if (error != nullptr) {
    error->code = code;
    snprintf(error->message, sizeof(error->message), "%s", message);
  }
  return false;
}

static bool semantic_fail_capture(CaptureInstancesError *error,
                                  const CaptureInstancesError *inner,
                                  const char *chunkName) {
  return semantic_fail(error, inner->code, "%s capture failed: %s", chunkName,
                       inner->message);
}

static void copy_meta_string(char *dest, size_t cap, const char *fallback,
                             const char *supplied) {
  const char *value =
      (supplied != nullptr && supplied[0] != '\0') ? supplied : fallback;
  snprintf(dest, cap, "%s", value != nullptr ? value : "unknown");
  if (dest[cap - 1] != '\0')
    dest[cap - 1] = '\0';
}

static void fill_meta(SemanticSnapshot *snapshot, Runner *runner,
                      const CaptureRequest *request) {
  memset(&snapshot->meta, 0, sizeof(snapshot->meta));
  snapshot->meta.schemaMajor = VSSNAP_SCHEMA_MAJOR;
  snapshot->meta.schemaMinor = VSSNAP_SCHEMA_MINOR;
  snapshot->meta.realWidth = VSSNAP_REAL_WIDTH_DESKTOP;
  snapshot->meta.captureFrame =
      runner->frameCount < 0 ? 0 : (uint64_t)runner->frameCount;
  snapshot->meta.semanticFeatureFlags = request->semanticFeatureFlags;
  memcpy(snapshot->meta.donorSha256, runner->dataWin->sha256, 32);
  copy_meta_string(snapshot->meta.engineCommit,
                   sizeof(snapshot->meta.engineCommit), "unknown",
                   request->engineCommit);
  char wadVersion[64];
  snprintf(wadVersion, sizeof(wadVersion), "%u",
           (unsigned)runner->dataWin->gen8.wadVersion);
  copy_meta_string(snapshot->meta.wadVersion, sizeof(snapshot->meta.wadVersion),
                   wadVersion, nullptr);
  copy_meta_string(snapshot->meta.captureLane,
                   sizeof(snapshot->meta.captureLane), "unknown",
                   request->captureLane);
  copy_meta_string(snapshot->meta.metaVisibility,
                   sizeof(snapshot->meta.metaVisibility), "invisible", nullptr);
  copy_meta_string(snapshot->meta.artifactProvenance,
                   sizeof(snapshot->meta.artifactProvenance),
                   "Runner_captureSemantic", request->artifactProvenance);
}

void SemanticSnapshot_free(SemanticSnapshot *snapshot) {
  if (snapshot == nullptr)
    return;
  free(snapshot->grphBytes);
  free(snapshot->instBytes);
  free(snapshot->dscrBytes);
  free(snapshot->fileBytes);
  free(snapshot->timeBytes);
  free(snapshot->inptBytes);
  free(snapshot->roomBytes);
  free(snapshot->vspcBytes);
  free(snapshot->digsBytes);
  free(snapshot->surfBytes);
  free(snapshot->audiBytes);
  free(snapshot->rndrBytes);
  vssnap_grph_free(snapshot->grph);
  vssnap_inst_free(snapshot->inst);
  vssnap_dscr_free(snapshot->dscr);
  vssnap_file_free(snapshot->file);
  vssnap_time_free(snapshot->time);
  vssnap_inpt_free(snapshot->inpt);
  vssnap_room_free(snapshot->room);
  vssnap_vspc_free(snapshot->vspc);
  vssnap_digs_free(snapshot->digs);
  vssnap_surf_free(snapshot->surf);
  vssnap_audi_free(snapshot->audi);
  vssnap_rndr_free(snapshot->rndr);
  free(snapshot);
}

static bool decode_semantic_payloads(SemanticSnapshot *snapshot,
                                     CaptureInstancesError *error) {
#define SEMANTIC_DECODE(label, expr)                                           \
  do {                                                                         \
    if (!(expr))                                                               \
      return semantic_fail(error, CAPTURE_INSTANCES_ERROR_WIRE,                \
                           label " payload failed strict wire decode");        \
  } while (0)
  SEMANTIC_DECODE("GRPH",
                  vssnap_grph_decode_wire(snapshot->grphBytes,
                                          snapshot->grphLen, &snapshot->grph));
  SEMANTIC_DECODE("INST",
                  vssnap_inst_decode_wire(snapshot->instBytes,
                                          snapshot->instLen, &snapshot->inst));
  SEMANTIC_DECODE("DSCR",
                  vssnap_dscr_decode_wire(snapshot->dscrBytes,
                                          snapshot->dscrLen, &snapshot->dscr));
  SEMANTIC_DECODE("FILE",
                  vssnap_file_decode_wire(snapshot->fileBytes,
                                          snapshot->fileLen, &snapshot->file));
  SEMANTIC_DECODE("TIME",
                  vssnap_time_decode_wire(snapshot->timeBytes,
                                          snapshot->timeLen, &snapshot->time));
  SEMANTIC_DECODE("INPT",
                  vssnap_inpt_decode_wire(snapshot->inptBytes,
                                          snapshot->inptLen, &snapshot->inpt));
  SEMANTIC_DECODE("ROOM",
                  vssnap_room_decode_wire(snapshot->roomBytes,
                                          snapshot->roomLen, &snapshot->room));
  SEMANTIC_DECODE("VSPC",
                  vssnap_vspc_decode_wire(snapshot->vspcBytes,
                                          snapshot->vspcLen, &snapshot->vspc));
#undef SEMANTIC_DECODE
  if (snapshot->surfBytes != nullptr || snapshot->surfLen != 0) {
    const char *surfReason = nullptr;
    if (!vssnap_surf_decode_wire_ex(snapshot->surfBytes, snapshot->surfLen,
                                    &snapshot->surf, &surfReason)) {
      return semantic_fail(error, CAPTURE_INSTANCES_ERROR_WIRE,
                           "SURF payload failed strict wire decode: %s",
                           surfReason != nullptr ? surfReason : "unknown");
    }
  }
  if (snapshot->audiBytes != nullptr || snapshot->audiLen != 0) {
    const char *audiReason = nullptr;
    if (!vssnap_audi_decode_wire_ex(snapshot->audiBytes, snapshot->audiLen,
                                    &snapshot->audi, &audiReason)) {
      return semantic_fail(error, CAPTURE_INSTANCES_ERROR_WIRE,
                           "AUDI payload failed strict wire decode: %s",
                           audiReason != nullptr ? audiReason : "unknown");
    }
  }
  if (snapshot->rndrBytes != nullptr || snapshot->rndrLen != 0) {
    const char *rndrReason = nullptr;
    if (!vssnap_rndr_decode_wire_ex(snapshot->rndrBytes, snapshot->rndrLen,
                                    &snapshot->rndr, &rndrReason)) {
      return semantic_fail(error, CAPTURE_INSTANCES_ERROR_WIRE,
                           "RNDR payload failed strict wire decode: %s",
                           rndrReason != nullptr ? rndrReason : "unknown");
    }
  }
  return true;
}

static bool validate_shape(const char *label, const char *reason,
                           CaptureInstancesError *error) {
  if (reason != nullptr) {
    return semantic_fail(error, CAPTURE_INSTANCES_ERROR_WIRE,
                         "%s wire shape invalid: %s", label, reason);
  }
  return true;
}

static bool validate_graph_ref(const VssnapGrph *grph, VssnapGraphRef ref,
                               uint8_t expectedKind, bool nullable,
                               const char *owner,
                               CaptureInstancesError *error) {
  if (ref.kind == VSSNAP_GRAPH_REF_NULL) {
    if (nullable)
      return true;
    return semantic_fail(error, CAPTURE_INSTANCES_ERROR_WIRE,
                         "%s has null graph ref", owner);
  }
  if (ref.kind != expectedKind) {
    return semantic_fail(error, CAPTURE_INSTANCES_ERROR_WIRE,
                         "%s graph ref kind %u != expected %u", owner, ref.kind,
                         expectedKind);
  }
  uint32_t count = 0;
  switch (ref.kind) {
  case VSSNAP_GRAPH_REF_ARRAY:
    count = grph->arrayCount;
    break;
  case VSSNAP_GRAPH_REF_METHOD:
    count = grph->methodCount;
    break;
  case VSSNAP_GRAPH_REF_STRUCT:
    count = grph->structCount;
    break;
  case VSSNAP_GRAPH_REF_INSTANCE:
    count = grph->instanceCount;
    break;
  default:
    count = 0;
    break;
  }
  if (ref.id >= count) {
    return semantic_fail(error, CAPTURE_INSTANCES_ERROR_WIRE,
                         "%s graph ref kind %u id %u out of bounds %u", owner,
                         ref.kind, ref.id, count);
  }
  return true;
}

static bool validate_wire_rvalue_refs(const VssnapGrph *grph,
                                      const VssnapWireRValue *value,
                                      const char *owner, unsigned depth,
                                      CaptureInstancesError *error);

static bool validate_wire_instance_refs(const VssnapGrph *grph,
                                        const VssnapWireInstance *instance,
                                        const char *owner, unsigned depth,
                                        CaptureInstancesError *error) {
  if (!validate_graph_ref(grph, instance->staticParent, VSSNAP_GRAPH_REF_STRUCT,
                          true, owner, error))
    return false;
  for (uint32_t i = 0; i < instance->selfVarCount; i++) {
    if (!validate_wire_rvalue_refs(grph, &instance->selfVars[i].value, owner,
                                   depth + 1, error))
      return false;
  }
  return true;
}

static bool validate_wire_rvalue_refs(const VssnapGrph *grph,
                                      const VssnapWireRValue *value,
                                      const char *owner, unsigned depth,
                                      CaptureInstancesError *error) {
  if (depth > 256) {
    return semantic_fail(error, CAPTURE_INSTANCES_ERROR_WIRE,
                         "%s reference validation depth exceeds fence", owner);
  }
  switch (value->type) {
  case VSSNAP_WIRE_RVALUE_ARRAY:
    return validate_graph_ref(grph, value->objectRef, VSSNAP_GRAPH_REF_ARRAY,
                              false, owner, error);
  case VSSNAP_WIRE_RVALUE_METHOD:
    return validate_graph_ref(grph, value->objectRef, VSSNAP_GRAPH_REF_METHOD,
                              false, owner, error);
  case VSSNAP_WIRE_RVALUE_STRUCT:
    return validate_graph_ref(grph, value->objectRef, VSSNAP_GRAPH_REF_STRUCT,
                              false, owner, error);
  default:
    return true;
  }
}

static bool validate_grph_internal_refs(const VssnapGrph *grph,
                                        CaptureInstancesError *error) {
  for (uint32_t a = 0; a < grph->arrayCount; a++) {
    const VssnapWireArray *array = &grph->arrays[a];
    for (uint64_t i = 0; i < array->cellCount; i++) {
      if (!validate_wire_rvalue_refs(grph, &array->cells[i], "GRPH array cell",
                                     0, error))
        return false;
    }
  }
  for (uint32_t i = 0; i < grph->structCount; i++) {
    if (!validate_wire_instance_refs(grph, &grph->structs[i], "GRPH struct", 0,
                                     error))
      return false;
  }
  for (uint32_t i = 0; i < grph->instanceCount; i++) {
    if (!validate_wire_instance_refs(grph, &grph->instances[i], "GRPH instance",
                                     0, error))
      return false;
  }
  return true;
}

static bool validate_dscr_rvalue_pool(const VssnapGrph *grph,
                                      const VssnapDscrRValuePoolSlot *slots,
                                      uint32_t count, const char *owner,
                                      CaptureInstancesError *error) {
  for (uint32_t s = 0; s < count; s++) {
    for (uint32_t i = 0; i < slots[s].itemCount; i++) {
      if (!validate_wire_rvalue_refs(grph, &slots[s].items[i], owner, 0, error))
        return false;
    }
  }
  return true;
}

static bool validate_dscr_refs(const VssnapGrph *grph, const VssnapDscr *dscr,
                               CaptureInstancesError *error) {
  if (!validate_dscr_rvalue_pool(grph, dscr->dsLists, dscr->dsListCount,
                                 "DSCR ds_list", error) ||
      !validate_dscr_rvalue_pool(grph, dscr->dsQueues, dscr->dsQueueCount,
                                 "DSCR ds_queue", error) ||
      !validate_dscr_rvalue_pool(grph, dscr->dsStacks, dscr->dsStackCount,
                                 "DSCR ds_stack", error))
    return false;
  for (uint32_t s = 0; s < dscr->dsPriorityCount; s++) {
    for (uint32_t i = 0; i < dscr->dsPriorities[s].itemCount; i++) {
      if (!validate_wire_rvalue_refs(grph, &dscr->dsPriorities[s].items[i].item,
                                     "DSCR ds_priority", 0, error))
        return false;
    }
  }
  for (uint32_t s = 0; s < dscr->dsGridCount; s++) {
    for (uint64_t i = 0; i < dscr->dsGrids[s].cellCount; i++) {
      if (!validate_wire_rvalue_refs(grph, &dscr->dsGrids[s].cells[i],
                                     "DSCR ds_grid", 0, error))
        return false;
    }
  }
  for (uint32_t s = 0; s < dscr->dsMapCount; s++) {
    for (uint32_t i = 0; i < dscr->dsMaps[s].entryCount; i++) {
      if (!validate_wire_rvalue_refs(grph, &dscr->dsMaps[s].entries[i].value,
                                     "DSCR ds_map", 0, error))
        return false;
    }
  }
  return true;
}

typedef struct {
  uint64_t key;
  uint8_t value;
} SemanticU64SetEntry;

static bool semantic_u64_set_add(SemanticU64SetEntry **set, uint64_t key) {
  if (hmgeti(*set, key) >= 0)
    return false;
  hmput(*set, key, 1);
  return true;
}

static uint64_t semantic_graph_ref_key(VssnapGraphRef ref) {
  return ((uint64_t)ref.kind << 32) | (uint64_t)ref.id;
}

static bool validate_numeric_instance_id(SemanticU64SetEntry **numericIds,
                                         const VssnapGrph *grph,
                                         VssnapGraphRef ref, const char *owner,
                                         CaptureInstancesError *error) {
  const VssnapWireInstance *object = nullptr;
  if (ref.kind == VSSNAP_GRAPH_REF_INSTANCE)
    object = &grph->instances[ref.id];
  else if (ref.kind == VSSNAP_GRAPH_REF_STRUCT)
    object = &grph->structs[ref.id];
  else
    return semantic_fail(error, CAPTURE_INSTANCES_ERROR_WIRE,
                         "%s numeric-id owner is not an object ref", owner);
  if (!semantic_u64_set_add(numericIds, object->instanceId)) {
    return semantic_fail(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                         "%s duplicates numeric instanceId %u across the "
                         "instancesById population",
                         owner, object->instanceId);
  }
  return true;
}

static bool validate_cross_chunk_refs(const SemanticSnapshot *snapshot,
                                      CaptureInstancesError *error) {
  if (!validate_grph_internal_refs(snapshot->grph, error))
    return false;
  const VssnapInst *inst = snapshot->inst;
  const VssnapRoom *room = snapshot->room;
  if (inst->frameCount < 0 ||
      (uint64_t)inst->frameCount != snapshot->meta.captureFrame) {
    return semantic_fail(
        error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
        "INST frameCount %d does not match META captureFrame %llu",
        inst->frameCount, (unsigned long long)snapshot->meta.captureFrame);
  }

  SemanticU64SetEntry *liveRefs = nullptr;
  SemanticU64SetEntry *structRefs = nullptr;
  SemanticU64SetEntry *savedRefs = nullptr;
  SemanticU64SetEntry *numericIds = nullptr;
  SemanticU64SetEntry *intraRefs = nullptr;
  bool ok = true;

#define CROSS_CHECK(expr)                                                      \
  do {                                                                         \
    if (!(expr)) {                                                             \
      ok = false;                                                              \
      goto done;                                                               \
    }                                                                          \
  } while (0)
#define CROSS_FAIL(code, ...)                                                  \
  do {                                                                         \
    semantic_fail(error, code, __VA_ARGS__);                                   \
    ok = false;                                                                \
    goto done;                                                                 \
  } while (0)

  for (uint32_t i = 0; i < inst->instanceCount; i++) {
    VssnapGraphRef ref = inst->instances[i];
    CROSS_CHECK(validate_graph_ref(snapshot->grph, ref,
                                   VSSNAP_GRAPH_REF_INSTANCE, false,
                                   "INST live instance", error));
    if (!semantic_u64_set_add(&liveRefs, semantic_graph_ref_key(ref))) {
      CROSS_FAIL(CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                 "duplicate graph ref inside INST instances");
    }
    CROSS_CHECK(validate_numeric_instance_id(&numericIds, snapshot->grph, ref,
                                             "INST live instance", error));
  }
  for (uint32_t i = 0; i < inst->structInstanceCount; i++) {
    VssnapGraphRef ref = inst->structInstances[i];
    CROSS_CHECK(validate_graph_ref(snapshot->grph, ref, VSSNAP_GRAPH_REF_STRUCT,
                                   false, "INST struct registry", error));
    if (!semantic_u64_set_add(&structRefs, semantic_graph_ref_key(ref))) {
      CROSS_FAIL(CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                 "duplicate graph ref inside INST structInstances");
    }
    CROSS_CHECK(validate_numeric_instance_id(&numericIds, snapshot->grph, ref,
                                             "INST struct registry", error));
  }
  for (uint32_t i = 0; i < inst->staticEntryCount; i++) {
    CROSS_CHECK(validate_graph_ref(
        snapshot->grph, inst->staticEntries[i].staticStruct,
        VSSNAP_GRAPH_REF_STRUCT, true, "INST static struct", error));
  }
  CROSS_CHECK(validate_graph_ref(snapshot->grph, inst->globalScopeInstance,
                                 VSSNAP_GRAPH_REF_STRUCT, false,
                                 "INST global scope", error));
  CROSS_CHECK(validate_dscr_refs(snapshot->grph, snapshot->dscr, error));
  if (snapshot->surf != nullptr &&
      snapshot->surf->applicationSurfaceId != inst->applicationSurfaceId) {
    CROSS_FAIL(CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
               "SURF applicationSurfaceId %d does not match INST "
               "applicationSurfaceId %d",
               snapshot->surf->applicationSurfaceId,
               inst->applicationSurfaceId);
  }

  for (uint32_t r = 0; r < room->savedRoomCount; r++) {
    const VssnapRoomSavedState *saved = &room->savedRooms[r];
    for (uint32_t i = 0; i < saved->instanceCount; i++) {
      VssnapGraphRef ref = saved->instances[i];
      CROSS_CHECK(validate_graph_ref(snapshot->grph, ref,
                                     VSSNAP_GRAPH_REF_INSTANCE, false,
                                     "ROOM saved-room instance", error));
      uint64_t key = semantic_graph_ref_key(ref);
      if (!semantic_u64_set_add(&intraRefs, key)) {
        CROSS_FAIL(CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                   "duplicate graph ref inside saved room %u instances", r);
      }
      if (hmgeti(liveRefs, key) >= 0) {
        CROSS_FAIL(CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                   "saved room %u aliases a live INST instance", r);
      }
      if (!semantic_u64_set_add(&savedRefs, key)) {
        CROSS_FAIL(CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                   "instance graph ref aliases across saved rooms");
      }
      CROSS_CHECK(validate_numeric_instance_id(
          &numericIds, snapshot->grph, ref, "ROOM saved-room instance", error));
    }
    hmfree(intraRefs);
    intraRefs = nullptr;
  }

done:
  hmfree(intraRefs);
  hmfree(liveRefs);
  hmfree(structRefs);
  hmfree(savedRefs);
  hmfree(numericIds);
#undef CROSS_CHECK
#undef CROSS_FAIL
  return ok;
}

static bool canonical_equal(const uint8_t *expected, size_t expectedLen,
                            VssnapWireWriter *writer) {
  bool equal =
      !writer->error && writer->len == expectedLen &&
      (expectedLen == 0 || memcmp(writer->bytes, expected, expectedLen) == 0);
  vssnap_wire_writer_free(writer);
  return equal;
}

static bool validate_canonical_reencode(const SemanticSnapshot *snapshot,
                                        CaptureInstancesError *error) {
#define SEMANTIC_REENCODE(label, bytes, len, obj, encodeFn)                    \
  do {                                                                         \
    VssnapWireWriter writer;                                                   \
    vssnap_wire_writer_init(&writer);                                          \
    if (!encodeFn(obj, &writer)) {                                             \
      vssnap_wire_writer_free(&writer);                                        \
      return semantic_fail(error, CAPTURE_INSTANCES_ERROR_WIRE,                \
                           label " canonical re-encode failed");               \
    }                                                                          \
    if (!canonical_equal(bytes, len, &writer)) {                               \
      return semantic_fail(error, CAPTURE_INSTANCES_ERROR_WIRE,                \
                           label " canonical re-encode is not byte-equal");    \
    }                                                                          \
  } while (0)
  SEMANTIC_REENCODE("GRPH", snapshot->grphBytes, snapshot->grphLen,
                    snapshot->grph, vssnap_grph_encode_wire);
  SEMANTIC_REENCODE("INST", snapshot->instBytes, snapshot->instLen,
                    snapshot->inst, vssnap_inst_encode_wire);
  SEMANTIC_REENCODE("DSCR", snapshot->dscrBytes, snapshot->dscrLen,
                    snapshot->dscr, vssnap_dscr_encode_wire);
  SEMANTIC_REENCODE("FILE", snapshot->fileBytes, snapshot->fileLen,
                    snapshot->file, vssnap_file_encode_wire);
  SEMANTIC_REENCODE("TIME", snapshot->timeBytes, snapshot->timeLen,
                    snapshot->time, vssnap_time_encode_wire);
  SEMANTIC_REENCODE("INPT", snapshot->inptBytes, snapshot->inptLen,
                    snapshot->inpt, vssnap_inpt_encode_wire);
  SEMANTIC_REENCODE("ROOM", snapshot->roomBytes, snapshot->roomLen,
                    snapshot->room, vssnap_room_encode_wire);
  SEMANTIC_REENCODE("VSPC", snapshot->vspcBytes, snapshot->vspcLen,
                    snapshot->vspc, vssnap_vspc_encode_wire);
  if (snapshot->surf != nullptr) {
    SEMANTIC_REENCODE("SURF", snapshot->surfBytes, snapshot->surfLen,
                      snapshot->surf, vssnap_surf_encode_wire);
  }
  if (snapshot->audi != nullptr) {
    SEMANTIC_REENCODE("AUDI", snapshot->audiBytes, snapshot->audiLen,
                      snapshot->audi, vssnap_audi_encode_wire);
  }
  if (snapshot->rndr != nullptr) {
    SEMANTIC_REENCODE("RNDR", snapshot->rndrBytes, snapshot->rndrLen,
                      snapshot->rndr, vssnap_rndr_encode_wire);
  }
  SEMANTIC_REENCODE("DIGS", snapshot->digsBytes, snapshot->digsLen,
                    snapshot->digs, vssnap_digs_encode_wire);
#undef SEMANTIC_REENCODE
  return true;
}

static bool validate_semantic_snapshot(const SemanticSnapshot *snapshot,
                                       CaptureInstancesError *error) {
  if (snapshot == nullptr)
    return semantic_fail(error, CAPTURE_INSTANCES_ERROR_INVALID_ARGUMENT,
                         "semantic snapshot is null");
  const bool surfBit = (snapshot->meta.semanticFeatureFlags &
                        VSSNAP_SEMANTIC_FEATURE_SURFACE_METADATA) != 0;
  const bool hasSurf = snapshot->surfBytes != nullptr ||
                       snapshot->surfLen != 0 || snapshot->surf != nullptr;
  if (surfBit != hasSurf) {
    return semantic_fail(error, CAPTURE_INSTANCES_ERROR_WIRE,
                         "semanticFeatureFlags bit0/SURF coherence violation: "
                         "bit %s but SURF is %s",
                         surfBit ? "set" : "clear",
                         hasSurf ? "present" : "absent");
  }
  const bool pixelBit = (snapshot->meta.semanticFeatureFlags &
                         VSSNAP_SEMANTIC_FEATURE_SURFACE_PIXELS) != 0;
  if (pixelBit && !surfBit) {
    return semantic_fail(error, CAPTURE_INSTANCES_ERROR_WIRE,
                         "semanticFeatureFlags 0x2 surface-pixel bit requires "
                         "bit0 surface metadata to be set");
  }
  if (hasSurf && (snapshot->surfBytes == nullptr || snapshot->surfLen == 0 ||
                  snapshot->surf == nullptr)) {
    return semantic_fail(error, CAPTURE_INSTANCES_ERROR_WIRE,
                         "SURF byte/object coherence violation: canonical "
                         "bytes and decoded object must both be present");
  }
  if (snapshot->surf != nullptr) {
    for (uint32_t i = 0; i < snapshot->surf->slotCount; i++) {
      const VssnapSurfSlot *slot = &snapshot->surf->slots[i];
      if (slot->present == 0)
        continue;
      if (pixelBit && slot->mode != VSSNAP_SURF_MODE_PIXEL_RGBA8) {
        return semantic_fail(
            error, CAPTURE_INSTANCES_ERROR_WIRE,
            "semanticFeatureFlags surface-pixel bit set but live slot %u "
            "encodes metadata-only mode 0",
            i);
      }
      if (!pixelBit && slot->mode != VSSNAP_SURF_MODE_METADATA_ONLY) {
        return semantic_fail(
            error, CAPTURE_INSTANCES_ERROR_WIRE,
            "semanticFeatureFlags surface-pixel bit clear but live slot %u "
            "encodes pixel mode 1",
            i);
      }
    }
  }
  const bool rndrBit = (snapshot->meta.semanticFeatureFlags &
                        VSSNAP_SEMANTIC_FEATURE_RENDER_STATE) != 0;
  const bool hasRndr = snapshot->rndrBytes != nullptr ||
                       snapshot->rndrLen != 0 || snapshot->rndr != nullptr;
  if (rndrBit != hasRndr) {
    return semantic_fail(error, CAPTURE_INSTANCES_ERROR_WIRE,
                         "semanticFeatureFlags bit2/RNDR coherence violation: "
                         "bit %s but RNDR is %s",
                         rndrBit ? "set" : "clear",
                         hasRndr ? "present" : "absent");
  }
  if (hasRndr && (snapshot->rndrBytes == nullptr || snapshot->rndrLen == 0 ||
                  snapshot->rndr == nullptr)) {
    return semantic_fail(error, CAPTURE_INSTANCES_ERROR_WIRE,
                         "RNDR byte/object coherence violation: canonical "
                         "bytes and decoded object must both be present");
  }
  const bool audiBit = (snapshot->meta.semanticFeatureFlags &
                        VSSNAP_SEMANTIC_FEATURE_AUDIO_STATE) != 0;
  const bool hasAudi = snapshot->audiBytes != nullptr ||
                       snapshot->audiLen != 0 || snapshot->audi != nullptr;
  if (audiBit != hasAudi) {
    return semantic_fail(error, CAPTURE_INSTANCES_ERROR_WIRE,
                         "semanticFeatureFlags bit3/AUDI coherence violation in "
                         "the optional SURF/RNDR/AUDI media table: bit %s but "
                         "AUDI is %s, so the snapshot is neither a legacy "
                         "SURF/RNDR-only layout nor a bit3-authorized AUDI layout",
                         audiBit ? "set" : "clear",
                         hasAudi ? "present" : "absent");
  }
  if (hasAudi && (snapshot->audiBytes == nullptr || snapshot->audiLen == 0 ||
                  snapshot->audi == nullptr)) {
    return semantic_fail(error, CAPTURE_INSTANCES_ERROR_WIRE,
                         "AUDI byte/object coherence violation: canonical "
                         "bytes and decoded object must both be present");
  }
  if (!validate_shape("INST", vssnap_inst_validate_wire_shape(snapshot->inst),
                      error) ||
      !validate_shape("DSCR", vssnap_dscr_validate_wire_shape(snapshot->dscr),
                      error) ||
      !validate_shape("FILE", vssnap_file_validate_wire_shape(snapshot->file),
                      error) ||
      !validate_shape("TIME", vssnap_time_validate_wire_shape(snapshot->time),
                      error) ||
      !validate_shape("INPT", vssnap_inpt_validate_wire_shape(snapshot->inpt),
                      error) ||
      !validate_shape("ROOM", vssnap_room_validate_wire_shape(snapshot->room),
                      error) ||
      !validate_shape("VSPC", vssnap_vspc_validate_wire_shape(snapshot->vspc),
                      error) ||
      !validate_shape("DIGS", vssnap_digs_validate_wire_shape(snapshot->digs),
                      error))
    return false;
  if (snapshot->surf != nullptr &&
      !validate_shape("SURF", vssnap_surf_validate_wire_shape(snapshot->surf),
                      error))
    return false;
  if (snapshot->audi != nullptr &&
      !validate_shape("AUDI", vssnap_audi_validate_wire_shape(snapshot->audi),
                      error))
    return false;
  if (snapshot->rndr != nullptr &&
      !validate_shape("RNDR", vssnap_rndr_validate_wire_shape(snapshot->rndr),
                      error))
    return false;
  if (!validate_cross_chunk_refs(snapshot, error))
    return false;
  if (!validate_canonical_reencode(snapshot, error))
    return false;
  VssnapDigsSource source;
  memset(&source, 0, sizeof(source));
  source.grph = snapshot->grph;
  source.inst = snapshot->inst;
  source.dscr = snapshot->dscr;
  source.file = snapshot->file;
  source.time = snapshot->time;
  source.inpt = snapshot->inpt;
  source.room = snapshot->room;
  source.vspc = snapshot->vspc;
  source.surf = snapshot->surf;
  source.rndr = snapshot->rndr;
  source.audi = snapshot->audi;
  source.semanticFeatureFlags = snapshot->meta.semanticFeatureFlags;
  VssnapDigs recomputed;
  memset(&recomputed, 0, sizeof(recomputed));
  if (!vssnap_digs_compute(&source, &recomputed)) {
    return semantic_fail(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                         "DIGS recomputation failed");
  }
  if (recomputed.presentMask != snapshot->digs->presentMask ||
      memcmp(recomputed.digests, snapshot->digs->digests,
             sizeof(recomputed.digests)) != 0) {
    return semantic_fail(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                         "DIGS chunk does not match decoded semantic state");
  }
  return true;
}

static bool decode_and_encode_digs(SemanticSnapshot *snapshot,
                                   CaptureInstancesError *error) {
  VssnapDigsSource source;
  memset(&source, 0, sizeof(source));
  source.grph = snapshot->grph;
  source.inst = snapshot->inst;
  source.dscr = snapshot->dscr;
  source.file = snapshot->file;
  source.time = snapshot->time;
  source.inpt = snapshot->inpt;
  source.room = snapshot->room;
  source.vspc = snapshot->vspc;
  source.surf = snapshot->surf;
  source.rndr = snapshot->rndr;
  source.audi = snapshot->audi;
  source.semanticFeatureFlags = snapshot->meta.semanticFeatureFlags;
  VssnapDigs computed;
  memset(&computed, 0, sizeof(computed));
  if (!vssnap_digs_compute(&source, &computed)) {
    return semantic_fail(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                         "DIGS computation failed");
  }
  VssnapWireWriter writer;
  vssnap_wire_writer_init(&writer);
  if (!vssnap_digs_encode_wire(&computed, &writer) || writer.error) {
    vssnap_wire_writer_free(&writer);
    return semantic_fail(error, CAPTURE_INSTANCES_ERROR_WIRE,
                         "DIGS canonical encode failed");
  }
  snapshot->digsBytes = writer.bytes;
  snapshot->digsLen = writer.len;
  writer.bytes = nullptr;
  vssnap_wire_writer_free(&writer);
  if (!vssnap_digs_decode_wire(snapshot->digsBytes, snapshot->digsLen,
                               &snapshot->digs)) {
    return semantic_fail(error, CAPTURE_INSTANCES_ERROR_WIRE,
                         "DIGS canonical decode failed");
  }
  return true;
}

SemanticSnapshot *Runner_captureSemantic(Runner *runner,
                                         const CaptureRequest *request) {
  capture_semantic_clear_last_error();
  CaptureInstancesError *error = request != nullptr ? request->error : nullptr;
  if (error != nullptr) {
    error->code = CAPTURE_INSTANCES_ERROR_NONE;
    error->message[0] = '\0';
  }
  if (runner == nullptr || request == nullptr || runner->vmContext == nullptr ||
      runner->dataWin == nullptr ||
      runner->vmContext->dataWin != runner->dataWin) {
    semantic_fail(
        error, CAPTURE_INSTANCES_ERROR_INVALID_ARGUMENT,
        "Runner_captureSemantic runner/request/backreference argument invalid");
    return nullptr;
  }
  const bool surfaceFeatureBit =
      (request->semanticFeatureFlags &
       VSSNAP_SEMANTIC_FEATURE_SURFACE_METADATA) != 0;
  const bool surfaceCallbackPresent = request->surfaceCallback != nullptr;
  if (surfaceFeatureBit != surfaceCallbackPresent) {
    semantic_fail(error, CAPTURE_INSTANCES_ERROR_INVALID_ARGUMENT,
                  "surface feature-bit coherence violation: "
                  "semanticFeatureFlags bit0 is %s but surfaceCallback is %s",
                  surfaceFeatureBit ? "set" : "clear",
                  surfaceCallbackPresent ? "non-null" : "null");
    return nullptr;
  }
  const bool renderFeatureBit =
      (request->semanticFeatureFlags & VSSNAP_SEMANTIC_FEATURE_RENDER_STATE) !=
      0;
  const bool renderCallbackPresent = request->renderCallback != nullptr;
  if (renderFeatureBit != renderCallbackPresent) {
    semantic_fail(error, CAPTURE_INSTANCES_ERROR_INVALID_ARGUMENT,
                  "render feature-bit coherence violation: "
                  "semanticFeatureFlags bit2 is %s but renderCallback is %s",
                  renderFeatureBit ? "set" : "clear",
                  renderCallbackPresent ? "non-null" : "null");
    return nullptr;
  }
  const bool audioFeatureBit =
      (request->semanticFeatureFlags & VSSNAP_SEMANTIC_FEATURE_AUDIO_STATE) != 0;
  const bool audioCallbackPresent = request->audioCallback != nullptr;
  if (audioFeatureBit != audioCallbackPresent) {
    semantic_fail(error, CAPTURE_INSTANCES_ERROR_INVALID_ARGUMENT,
                  "audio feature-bit coherence violation: "
                  "semanticFeatureFlags bit3 is %s but audioCallback is %s",
                  audioFeatureBit ? "set" : "clear",
                  audioCallbackPresent ? "non-null" : "null");
    return nullptr;
  }
  if (!runner->dataWin->hasSha256) {
    semantic_fail(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                  "donor data.win SHA-256 is unavailable");
    return nullptr;
  }

  const char *quiescence = capture_instances_check_quiescence(runner);
  if (quiescence != nullptr) {
    const bool fixedInvariant =
        strcmp(quiescence, "audioOutputSuppressed == false") == 0 ||
        strcmp(quiescence, "observedRandomizeSeeds empty") == 0;
    semantic_fail(
        error,
        fixedInvariant ? CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE
                       : CAPTURE_INSTANCES_ERROR_QUIESCENCE,
        fixedInvariant
            ? "fixed capture invariant failed before semantic capture: %s"
            : "quiescence predicate failed before semantic capture: %s",
        quiescence);
    return nullptr;
  }
  const char *unsupported = capture_unsupported_find_active(runner);
  if (unsupported != nullptr) {
    semantic_fail(
        error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
        "unsupported active feature family before semantic capture: %s",
        unsupported);
    return nullptr;
  }

  SemanticSnapshot *snapshot =
      (SemanticSnapshot *)calloc(1, sizeof(SemanticSnapshot));
  if (snapshot == nullptr) {
    semantic_fail(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
                  "out of memory allocating semantic snapshot");
    return nullptr;
  }
  GraphEncoder *encoder =
      GraphEncoder_create(runner->vmContext, runner->dataWin);
  if (encoder == nullptr) {
    semantic_fail(error, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
                  "GraphEncoder_create failed");
    SemanticSnapshot_free(snapshot);
    return nullptr;
  }

  CaptureInstancesError inner = {0};
  bool ok = capture_instances(runner, encoder, &snapshot->instBytes,
                              &snapshot->instLen, &inner);
  if (!ok)
    semantic_fail_capture(error, &inner, "INST");
  if (ok) {
    memset(&inner, 0, sizeof(inner));
    ok = capture_pools(runner, encoder, &snapshot->dscrBytes,
                       &snapshot->dscrLen, &inner);
    if (!ok)
      semantic_fail_capture(error, &inner, "DSCR");
  }
  if (ok) {
    memset(&inner, 0, sizeof(inner));
    ok = capture_file(runner, &snapshot->fileBytes, &snapshot->fileLen, &inner);
    if (!ok)
      semantic_fail_capture(error, &inner, "FILE");
  }
  if (ok) {
    memset(&inner, 0, sizeof(inner));
    ok = capture_time(runner, &snapshot->timeBytes, &snapshot->timeLen, &inner);
    if (!ok)
      semantic_fail_capture(error, &inner, "TIME");
  }
  if (ok) {
    memset(&inner, 0, sizeof(inner));
    ok =
        capture_input(runner, &snapshot->inptBytes, &snapshot->inptLen, &inner);
    if (!ok)
      semantic_fail_capture(error, &inner, "INPT");
  }
  if (ok) {
    memset(&inner, 0, sizeof(inner));
    ok = capture_layers(runner, encoder, &snapshot->roomBytes,
                        &snapshot->roomLen, &inner);
    if (!ok)
      semantic_fail_capture(error, &inner, "ROOM");
  }
  if (ok) {
    memset(&inner, 0, sizeof(inner));
    ok = capture_vspc(runner, &snapshot->vspcBytes, &snapshot->vspcLen, &inner);
    if (!ok)
      semantic_fail_capture(error, &inner, "VSPC");
  }
  if (ok && surfaceFeatureBit) {
    memset(&inner, 0, sizeof(inner));
    uint8_t *surfBytes = nullptr;
    size_t surfLen = 0;
    bool callbackOk = request->surfaceCallback(
        runner, request->surfaceCallbackContext, &surfBytes, &surfLen, &inner);
    if (!callbackOk) {
      CaptureInstancesErrorCode code =
          inner.code != CAPTURE_INSTANCES_ERROR_NONE
              ? inner.code
              : CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE;
      if (inner.message[0] != '\0') {
        semantic_fail(error, code, "SURF capture failed: %s", inner.message);
      } else {
        semantic_fail(
            error, code,
            "SURF surface callback failed without a named diagnostic");
      }
      ok = false;
    } else if (surfBytes == nullptr || surfLen == 0) {
      free(surfBytes);
      semantic_fail(
          error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
          "SURF surface callback returned success without emitted bytes");
      ok = false;
    } else {
      snapshot->surfBytes = surfBytes;
      snapshot->surfLen = surfLen;
    }
  }
  if (ok && renderFeatureBit) {
    memset(&inner, 0, sizeof(inner));
    uint8_t *rndrBytes = nullptr;
    size_t rndrLen = 0;
    bool callbackOk = request->renderCallback(
        runner, request->renderCallbackContext, &rndrBytes, &rndrLen, &inner);
    if (!callbackOk) {
      CaptureInstancesErrorCode code =
          inner.code != CAPTURE_INSTANCES_ERROR_NONE
              ? inner.code
              : CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE;
      if (inner.message[0] != '\0') {
        semantic_fail(error, code, "RNDR capture failed: %s", inner.message);
      } else {
        semantic_fail(error, code,
                      "RNDR render callback failed without a named diagnostic");
      }
      ok = false;
    } else if (rndrBytes == nullptr || rndrLen == 0) {
      free(rndrBytes);
      semantic_fail(
          error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
          "RNDR render callback returned success without emitted bytes");
      ok = false;
    } else {
      snapshot->rndrBytes = rndrBytes;
      snapshot->rndrLen = rndrLen;
    }
  }
  if (ok && audioFeatureBit) {
    memset(&inner, 0, sizeof(inner));
    uint8_t *audiBytes = nullptr;
    size_t audiLen = 0;
    bool callbackOk = request->audioCallback(
        runner, request->audioCallbackContext, &audiBytes, &audiLen, &inner);
    if (!callbackOk) {
      CaptureInstancesErrorCode code =
          inner.code != CAPTURE_INSTANCES_ERROR_NONE
              ? inner.code
              : CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE;
      if (inner.message[0] != '\0') {
        semantic_fail(error, code, "AUDI capture failed: %s", inner.message);
      } else {
        semantic_fail(error, code,
                      "AUDI audio callback failed without a named diagnostic");
      }
      ok = false;
    } else if (audiBytes == nullptr || audiLen == 0) {
      free(audiBytes);
      semantic_fail(error, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                    "AUDI audio callback returned success without emitted bytes");
      ok = false;
    } else {
      snapshot->audiBytes = audiBytes;
      snapshot->audiLen = audiLen;
    }
  }
  if (ok && !GraphEncoder_buildGRPH(encoder, &snapshot->grphBytes,
                                    &snapshot->grphLen)) {
    semantic_fail(error, CAPTURE_INSTANCES_ERROR_GRAPH, "GRPH build failed: %s",
                  GraphEncoder_error(encoder));
    ok = false;
  }
  if (getenv("VSA_MEASURE_STRG") != nullptr) {
    GraphEncoderStrgStats strgStats;
    GraphEncoder_getStrgStats(encoder, &strgStats);
    fprintf(stderr, "\nSTRG_LOOKUP_MEASURE calls=%llu probes=%llu nanos=%llu\n",
            (unsigned long long)strgStats.lookupCount,
            (unsigned long long)strgStats.probeCount,
            (unsigned long long)strgStats.lookupNanos);
  }
  GraphEncoder_free(encoder);
  if (!ok) {
    SemanticSnapshot_free(snapshot);
    return nullptr;
  }

  fill_meta(snapshot, runner, request);
  if (!decode_semantic_payloads(snapshot, error) ||
      !decode_and_encode_digs(snapshot, error) ||
      !validate_semantic_snapshot(snapshot, error)) {
    SemanticSnapshot_free(snapshot);
    return nullptr;
  }
  capture_semantic_clear_last_error();
  return snapshot;
}

static bool write_one_chunk(VssnapWriter *writer, const char fourcc[4],
                            const uint8_t *bytes, size_t len) {
  return vssnap_writer_add_chunk(writer, fourcc, VSSNAP_CHUNK_SCHEMA_VERSION,
                                 bytes, len) == VSSNAP_OK;
}

bool vssnap_write_semantic(const char *path, const SemanticSnapshot *snapshot) {
  capture_semantic_clear_last_error();
  if (path == nullptr || snapshot == nullptr) {
    semantic_fail(nullptr, CAPTURE_INSTANCES_ERROR_INVALID_ARGUMENT,
                  "vssnap_write_semantic argument is null");
    return false;
  }
  if (!validate_semantic_snapshot(snapshot, nullptr))
    return false;
  VssnapWriter *writer = vssnap_writer_create(path, &snapshot->meta);
  if (writer == nullptr) {
    semantic_fail(nullptr, CAPTURE_INSTANCES_ERROR_INVALID_ARGUMENT,
                  "VSSNAP writer create failed: %s", vssnap_last_diagnostic());
    return false;
  }
  bool ok =
      write_one_chunk(writer, "INST", snapshot->instBytes, snapshot->instLen) &&
      write_one_chunk(writer, "DSCR", snapshot->dscrBytes, snapshot->dscrLen) &&
      write_one_chunk(writer, "FILE", snapshot->fileBytes, snapshot->fileLen) &&
      write_one_chunk(writer, "TIME", snapshot->timeBytes, snapshot->timeLen) &&
      write_one_chunk(writer, "INPT", snapshot->inptBytes, snapshot->inptLen) &&
      write_one_chunk(writer, "ROOM", snapshot->roomBytes, snapshot->roomLen) &&
      write_one_chunk(writer, "VSPC", snapshot->vspcBytes, snapshot->vspcLen) &&
      write_one_chunk(writer, "DIGS", snapshot->digsBytes, snapshot->digsLen) &&
      (snapshot->surf == nullptr ||
       write_one_chunk(writer, "SURF", snapshot->surfBytes,
                       snapshot->surfLen)) &&
      (snapshot->audi == nullptr ||
       write_one_chunk(writer, "AUDI", snapshot->audiBytes,
                       snapshot->audiLen)) &&
      (snapshot->rndr == nullptr ||
       write_one_chunk(writer, "RNDR", snapshot->rndrBytes,
                       snapshot->rndrLen)) &&
      write_one_chunk(writer, "GRPH", snapshot->grphBytes, snapshot->grphLen);
  VssnapError commitError = VSSNAP_OK;
  if (ok)
    commitError = vssnap_writer_commit(writer);
  if (!ok || commitError != VSSNAP_OK) {
    semantic_fail(nullptr, CAPTURE_INSTANCES_ERROR_INVALID_ARGUMENT,
                  "VSSNAP write failed: %s", vssnap_last_diagnostic());
    vssnap_writer_free(writer);
    return false;
  }
  vssnap_writer_free(writer);
  capture_semantic_clear_last_error();
  return true;
}

static bool fetch_chunk(VssnapReader *reader, const char fourcc[4],
                        uint8_t **outBytes, size_t *outLen) {
  uint32_t schema = 0;
  if (vssnap_reader_chunk(reader, fourcc, outBytes, outLen, &schema) !=
      VSSNAP_OK)
    return false;
  if (schema != VSSNAP_CHUNK_SCHEMA_VERSION) {
    /* Named diagnostic here, not at the caller: the read itself succeeded,
     * so vssnap_last_diagnostic() carries nothing about this failure and a
     * caller-side format would print a stale/empty diagnostic. */
    return semantic_fail(nullptr, CAPTURE_INSTANCES_ERROR_WIRE,
                         "chunk %c%c%c%c schema version %u != supported %u",
                         fourcc[0], fourcc[1], fourcc[2], fourcc[3], schema,
                         VSSNAP_CHUNK_SCHEMA_VERSION);
  }
  return true;
}

SemanticSnapshot *vssnap_read_semantic(const char *path, const DataWin *donor) {
  capture_semantic_clear_last_error();
  if (path == nullptr || donor == nullptr || !donor->hasSha256) {
    semantic_fail(
        nullptr, CAPTURE_INSTANCES_ERROR_INVALID_ARGUMENT,
        "vssnap_read_semantic requires a path and donor with computed SHA-256");
    return nullptr;
  }
  VssnapReader *reader = vssnap_reader_open(path);
  if (reader == nullptr) {
    semantic_fail(nullptr, CAPTURE_INSTANCES_ERROR_INVALID_ARGUMENT,
                  "VSSNAP container validation failed: %s",
                  vssnap_last_diagnostic());
    return nullptr;
  }
  if (vssnap_reader_validate_donor(reader, donor->sha256) != VSSNAP_OK) {
    semantic_fail(nullptr, CAPTURE_INSTANCES_ERROR_INCONSISTENT_STATE,
                  "VSSNAP donor validation failed: %s",
                  vssnap_last_diagnostic());
    vssnap_reader_close(reader);
    return nullptr;
  }
  const uint32_t chunkCount = vssnap_reader_chunk_count(reader);
  VssnapChunkInfo surfInfo;
  const bool hasSurfChunk = vssnap_reader_chunk_info(reader, "SURF", &surfInfo);
  VssnapChunkInfo rndrInfo;
  const bool hasRndrChunk = vssnap_reader_chunk_info(reader, "RNDR", &rndrInfo);
  VssnapChunkInfo audiInfo;
  const bool hasAudiChunk = vssnap_reader_chunk_info(reader, "AUDI", &audiInfo);
  const uint64_t featureFlags =
      vssnap_reader_meta(reader)->semanticFeatureFlags;
  const bool surfBit =
      (featureFlags & VSSNAP_SEMANTIC_FEATURE_SURFACE_METADATA) != 0;
  const bool pixelBit =
      (featureFlags & VSSNAP_SEMANTIC_FEATURE_SURFACE_PIXELS) != 0;
  const bool rndrBit =
      (featureFlags & VSSNAP_SEMANTIC_FEATURE_RENDER_STATE) != 0;
  const bool audiBit =
      (featureFlags & VSSNAP_SEMANTIC_FEATURE_AUDIO_STATE) != 0;
  /* Era truth table, coherence order fixed so diagnostics are stable:
   * 1. the pixel bit is meaningless without the surface bit, 2/3. each era
   * bit must match its chunk presence exactly, 4. the total chunk count is
   * exactly the invariant nine plus GRPH plus one per present optional era
   * chunk. Unassigned high bits never participate. */
  if (pixelBit && !surfBit) {
    semantic_fail(nullptr, CAPTURE_INSTANCES_ERROR_WIRE,
                  "semanticFeatureFlags 0x2 surface-pixel bit requires bit0 "
                  "surface metadata to be set");
    vssnap_reader_close(reader);
    return nullptr;
  }
  if (surfBit != hasSurfChunk) {
    semantic_fail(nullptr, CAPTURE_INSTANCES_ERROR_WIRE,
                  "semanticFeatureFlags bit0/SURF coherence violation: bit %s "
                  "but SURF chunk is %s",
                  surfBit ? "set" : "clear",
                  hasSurfChunk ? "present" : "absent");
    vssnap_reader_close(reader);
    return nullptr;
  }
  if (rndrBit != hasRndrChunk) {
    semantic_fail(nullptr, CAPTURE_INSTANCES_ERROR_WIRE,
                  "semanticFeatureFlags bit2/RNDR coherence violation: bit %s "
                  "but RNDR chunk is %s",
                  rndrBit ? "set" : "clear",
                  hasRndrChunk ? "present" : "absent");
    vssnap_reader_close(reader);
    return nullptr;
  }
  if (audiBit != hasAudiChunk) {
    semantic_fail(nullptr, CAPTURE_INSTANCES_ERROR_WIRE,
                  "semanticFeatureFlags bit3/AUDI coherence violation in the "
                  "optional SURF/RNDR/AUDI media table: bit %s but AUDI chunk "
                  "is %s, so the artifact is neither a legacy SURF/RNDR-only "
                  "layout nor a bit3-authorized AUDI layout",
                  audiBit ? "set" : "clear",
                  hasAudiChunk ? "present" : "absent");
    vssnap_reader_close(reader);
    return nullptr;
  }
  {
    const uint32_t expectedCount =
        10u + (surfBit ? 1u : 0u) + (rndrBit ? 1u : 0u) +
        (audiBit ? 1u : 0u);
    if (chunkCount != expectedCount) {
      semantic_fail(nullptr, CAPTURE_INSTANCES_ERROR_WIRE,
                    "semantic VSSNAP chunk count %u disagrees with the "
                    "semanticFeatureFlags SURF/RNDR/AUDI bits (expected %u)",
                    chunkCount, expectedCount);
      vssnap_reader_close(reader);
      return nullptr;
    }
  }
  VssnapChunkInfo finalInfo;
  if (!vssnap_reader_chunk_info_at(reader, chunkCount - 1, &finalInfo) ||
      memcmp(finalInfo.fourcc, "GRPH", 4) != 0) {
    semantic_fail(nullptr, CAPTURE_INSTANCES_ERROR_WIRE,
                  "semantic VSSNAP physical order violation: GRPH is not "
                  "physically final");
    vssnap_reader_close(reader);
    return nullptr;
  }

  SemanticSnapshot *snapshot =
      (SemanticSnapshot *)calloc(1, sizeof(SemanticSnapshot));
  if (snapshot == nullptr) {
    semantic_fail(nullptr, CAPTURE_INSTANCES_ERROR_OUT_OF_MEMORY,
                  "out of memory allocating semantic snapshot");
    vssnap_reader_close(reader);
    return nullptr;
  }
  snapshot->meta = *vssnap_reader_meta(reader);
  /* GRPH is deliberately fetched first by fourcc. Directory order is a
   * physical write concern only; decode must not depend on it. */
  bool ok =
      fetch_chunk(reader, "GRPH", &snapshot->grphBytes, &snapshot->grphLen) &&
      fetch_chunk(reader, "INST", &snapshot->instBytes, &snapshot->instLen) &&
      fetch_chunk(reader, "DSCR", &snapshot->dscrBytes, &snapshot->dscrLen) &&
      fetch_chunk(reader, "FILE", &snapshot->fileBytes, &snapshot->fileLen) &&
      fetch_chunk(reader, "TIME", &snapshot->timeBytes, &snapshot->timeLen) &&
      fetch_chunk(reader, "INPT", &snapshot->inptBytes, &snapshot->inptLen) &&
      fetch_chunk(reader, "ROOM", &snapshot->roomBytes, &snapshot->roomLen) &&
      fetch_chunk(reader, "VSPC", &snapshot->vspcBytes, &snapshot->vspcLen) &&
      fetch_chunk(reader, "DIGS", &snapshot->digsBytes, &snapshot->digsLen) &&
      (!hasSurfChunk ||
       fetch_chunk(reader, "SURF", &snapshot->surfBytes, &snapshot->surfLen)) &&
      (!hasRndrChunk ||
       fetch_chunk(reader, "RNDR", &snapshot->rndrBytes, &snapshot->rndrLen)) &&
      (!hasAudiChunk ||
       fetch_chunk(reader, "AUDI", &snapshot->audiBytes, &snapshot->audiLen));
  vssnap_reader_close(reader);
  if (!ok) {
    if (g_captureSemanticError[0] == '\0') {
      semantic_fail(
          nullptr, CAPTURE_INSTANCES_ERROR_WIRE,
          "semantic VSSNAP is missing a required chunk or chunk schema: %s",
          vssnap_last_diagnostic());
    }
    SemanticSnapshot_free(snapshot);
    return nullptr;
  }
  if (!decode_semantic_payloads(snapshot, nullptr) ||
      !vssnap_digs_decode_wire(snapshot->digsBytes, snapshot->digsLen,
                               &snapshot->digs)) {
    if (g_captureSemanticError[0] == '\0') {
      semantic_fail(nullptr, CAPTURE_INSTANCES_ERROR_WIRE,
                    "semantic payload strict decode failed");
    }
    SemanticSnapshot_free(snapshot);
    return nullptr;
  }
  if (!validate_semantic_snapshot(snapshot, nullptr)) {
    SemanticSnapshot_free(snapshot);
    return nullptr;
  }
  capture_semantic_clear_last_error();
  return snapshot;
}
