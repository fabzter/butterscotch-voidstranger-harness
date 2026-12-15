#include "snapshot/vssnap_wire.h"

#include "snapshot/sha256.h"

#include <stdlib.h>
#include <string.h>

/* DIGS projections are deliberately private to this translation unit. The
 * committed DIGS chunk contains only their digests; the projection bytes are
 * canonical encoder output (or the explicit scalar sequences below), never a
 * second interchange format. Domain separation makes two channels incomparable
 * even when their projections happen to have the same byte shape. */

static bool digs_finish_hash(const char *domain, VssnapWireWriter *writer,
                             uint8_t out[32]) {
  if (writer->error)
    return false;
  Sha256 sha;
  sha256_init(&sha);
  sha256_update(&sha, domain, strlen(domain) + 1u);
  sha256_update(&sha, writer->bytes, writer->len);
  sha256_final(&sha, out);
  return true;
}

static bool digs_hash_grph(const VssnapGrph *grph, uint8_t out[32]) {
  VssnapWireWriter writer;
  vssnap_wire_writer_init(&writer);
  bool ok = vssnap_grph_encode_wire(grph, &writer) &&
            digs_finish_hash("VSSNAP1-DIGS-GRAPH-OBJECTS-v1", &writer, out);
  vssnap_wire_writer_free(&writer);
  return ok;
}

static bool digs_hash_dscr_projection(const VssnapDscr *projection,
                                      const char *domain, uint8_t out[32]) {
  VssnapWireWriter writer;
  vssnap_wire_writer_init(&writer);
  bool ok = vssnap_dscr_encode_wire(projection, &writer) &&
            digs_finish_hash(domain, &writer, out);
  vssnap_wire_writer_free(&writer);
  return ok;
}

static bool digs_hash_file(const VssnapFile *file, uint8_t out[32]) {
  VssnapWireWriter writer;
  vssnap_wire_writer_init(&writer);
  bool ok = vssnap_file_encode_wire(file, &writer) &&
            digs_finish_hash("VSSNAP1-DIGS-INI-v1", &writer, out);
  vssnap_wire_writer_free(&writer);
  return ok;
}

static bool digs_hash_input(const VssnapInpt *input, uint8_t out[32]) {
  /* jid is a host joystick binding assigned while rehydrating input devices;
   * it is not semantic save state and must not make otherwise identical
   * captures differ across machines or device enumeration order. */
  VssnapInpt projection = *input;
  for (uint32_t slot = 0; slot < VSSNAP_INPT_GAMEPAD_COUNT; slot++)
    projection.gamepads[slot].jid = 0;

  VssnapWireWriter writer;
  vssnap_wire_writer_init(&writer);
  bool ok = vssnap_inpt_encode_wire(&projection, &writer) &&
            digs_finish_hash("VSSNAP1-DIGS-INPUT-v1", &writer, out);
  vssnap_wire_writer_free(&writer);
  return ok;
}

static bool digs_hash_room_projection(const VssnapRoom *projection,
                                      const char *domain, uint8_t out[32]) {
  VssnapWireWriter writer;
  vssnap_wire_writer_init(&writer);
  bool ok = vssnap_room_encode_wire(projection, &writer) &&
            digs_finish_hash(domain, &writer, out);
  vssnap_wire_writer_free(&writer);
  return ok;
}

static bool digs_hash_inst_core(const VssnapInst *inst, uint8_t out[32]) {
  /* debugMode/freecam are serialized compatibility/tooling state, but they
   * are excluded from the vanilla-sim oracle by the Phase-1 plan. Everything
   * else in INST remains oracle-visible inventory/scalar state. */
  VssnapInst projection = *inst;
  projection.debugMode = 0;
  projection.freeCamPanX = 0.0f;
  projection.freeCamPanY = 0.0f;
  projection.freeCamZoom = 0.0f;

  VssnapWireWriter writer;
  vssnap_wire_writer_init(&writer);
  bool ok = vssnap_inst_encode_wire(&projection, &writer) &&
            digs_finish_hash("VSSNAP1-DIGS-INST-CORE-v1", &writer, out);
  vssnap_wire_writer_free(&writer);
  return ok;
}

static bool digs_hash_vspc(const VssnapVspc *vspc, uint8_t out[32]) {
  VssnapWireWriter writer;
  vssnap_wire_writer_init(&writer);
  bool ok = vssnap_vspc_encode_wire(vspc, &writer) &&
            digs_finish_hash("VSSNAP1-DIGS-VSPC-v1", &writer, out);
  vssnap_wire_writer_free(&writer);
  return ok;
}

static bool digs_write_i32(VssnapWireWriter *writer, int32_t value) {
  return vssnap_wire_write_u32(writer, (uint32_t)value);
}

static bool digs_hash_statics(const VssnapInst *inst, uint8_t out[32]) {
  VssnapWireWriter writer;
  vssnap_wire_writer_init(&writer);
  bool ok = vssnap_wire_write_graph_ref(&writer, inst->globalScopeInstance) &&
            vssnap_wire_write_u32(&writer, inst->structInstanceCount);
  for (uint32_t i = 0; ok && i < inst->structInstanceCount; i++) {
    ok = vssnap_wire_write_graph_ref(&writer, inst->structInstances[i]);
  }
  ok = ok && vssnap_wire_write_u32(&writer, inst->staticEntryCount);
  for (uint32_t i = 0; ok && i < inst->staticEntryCount; i++) {
    const VssnapInstStaticEntry *entry = &inst->staticEntries[i];
    ok = digs_write_i32(&writer, entry->codeIndex) &&
         vssnap_wire_write_u8(&writer, entry->staticInitialized) &&
         vssnap_wire_write_graph_ref(&writer, entry->staticStruct);
  }
  ok = ok && digs_finish_hash("VSSNAP1-DIGS-STATICS-v1", &writer, out);
  vssnap_wire_writer_free(&writer);
  return ok;
}

static bool digs_hash_rng(const VssnapTime *timeValue, uint8_t out[32]) {
  VssnapWireWriter writer;
  vssnap_wire_writer_init(&writer);
  bool ok = true;
  for (size_t i = 0; i < VSSNAP_TIME_RANDOM_STATE_COUNT; i++) {
    ok = ok && vssnap_wire_write_u32(&writer, timeValue->randomState[i]);
  }
  ok = ok && vssnap_wire_write_u32(&writer, timeValue->randomIndex) &&
       vssnap_wire_write_u32(&writer, timeValue->initialRandomSeed) &&
       vssnap_wire_write_u8(&writer, timeValue->randomizeEntropyEnabled) &&
       digs_finish_hash("VSSNAP1-DIGS-RNG-v1", &writer, out);
  vssnap_wire_writer_free(&writer);
  return ok;
}

static bool digs_hash_time_base(const VssnapTime *timeValue, uint8_t out[32]) {
  /* fps/fpsReal are host measurements of the capture lane, not logical sim
   * time. The oracle channel is the reproducible time base only. */
  VssnapWireWriter writer;
  vssnap_wire_writer_init(&writer);
  bool ok = vssnap_wire_write_f64(&writer, timeValue->deltaTime) &&
            vssnap_wire_write_f64(&writer, timeValue->osTimeMs) &&
            vssnap_wire_write_u64(&writer, timeValue->sessionTimeNanos) &&
            vssnap_wire_write_f64(&writer, timeValue->gameSpeedOverride) &&
            digs_finish_hash("VSSNAP1-DIGS-TIME-BASE-v1", &writer, out);
  vssnap_wire_writer_free(&writer);
  return ok;
}

/* Era channels hash the canonical wire encode of the era object under their
 * own domain separators. Emission is keyed off semanticFeatureFlags only;
 * these helpers just encode and hash. */
static bool digs_hash_surface(const VssnapSurf *surf, uint8_t out[32]) {
  if (surf == NULL)
    return false;
  VssnapWireWriter writer;
  vssnap_wire_writer_init(&writer);
  bool ok = vssnap_surf_encode_wire(surf, &writer) &&
            digs_finish_hash("VSSNAP1-DIGS-SURFACE-v1", &writer, out);
  vssnap_wire_writer_free(&writer);
  return ok;
}

static bool digs_hash_renderer(const VssnapRndr *rndr, uint8_t out[32]) {
  if (rndr == NULL)
    return false;
  VssnapWireWriter writer;
  vssnap_wire_writer_init(&writer);
  bool ok = vssnap_rndr_encode_wire(rndr, &writer) &&
            digs_finish_hash("VSSNAP1-DIGS-RENDERER-v1", &writer, out);
  vssnap_wire_writer_free(&writer);
  return ok;
}

static bool digs_hash_audio(const VssnapAudi *audi, uint8_t out[32]) {
  if (audi == NULL)
    return false;
  VssnapWireWriter writer;
  vssnap_wire_writer_init(&writer);
  bool ok = vssnap_audi_encode_wire(audi, &writer) &&
            digs_finish_hash("VSSNAP1-DIGS-AUDIO-v1", &writer, out);
  vssnap_wire_writer_free(&writer);
  return ok;
}

static bool digs_compute_channel(const VssnapDigsSource *source,
                                 VssnapDigsChannel channel, uint8_t out[32]) {
  switch (channel) {
  case VSSNAP_DIGS_CHANNEL_GRAPH_OBJECTS:
    return digs_hash_grph(source->grph, out);
  case VSSNAP_DIGS_CHANNEL_STATICS:
    return digs_hash_statics(source->inst, out);
  case VSSNAP_DIGS_CHANNEL_DS_POOLS: {
    VssnapDscr projection = *source->dscr;
    projection.bufferCount = 0;
    projection.buffers = NULL;
    projection.mpGridCount = 0;
    projection.mpGrids = NULL;
    return digs_hash_dscr_projection(&projection, "VSSNAP1-DIGS-DS-POOLS-v1",
                                     out);
  }
  case VSSNAP_DIGS_CHANNEL_BUFFERS: {
    VssnapDscr projection;
    memset(&projection, 0, sizeof(projection));
    projection.bufferCount = source->dscr->bufferCount;
    projection.buffers = source->dscr->buffers;
    return digs_hash_dscr_projection(&projection, "VSSNAP1-DIGS-BUFFERS-v1",
                                     out);
  }
  case VSSNAP_DIGS_CHANNEL_MP_GRIDS: {
    VssnapDscr projection;
    memset(&projection, 0, sizeof(projection));
    projection.mpGridCount = source->dscr->mpGridCount;
    projection.mpGrids = source->dscr->mpGrids;
    return digs_hash_dscr_projection(&projection, "VSSNAP1-DIGS-MP-GRIDS-v1",
                                     out);
  }
  case VSSNAP_DIGS_CHANNEL_RNG:
    return digs_hash_rng(source->time, out);
  case VSSNAP_DIGS_CHANNEL_INI:
    return digs_hash_file(source->file, out);
  case VSSNAP_DIGS_CHANNEL_INPUT:
    return digs_hash_input(source->inpt, out);
  case VSSNAP_DIGS_CHANNEL_ROOM_LAYERS: {
    VssnapRoom projection = *source->room;
    projection.savedRoomCount = 0;
    projection.savedRooms = NULL;
    return digs_hash_room_projection(&projection, "VSSNAP1-DIGS-ROOM-LAYERS-v1",
                                     out);
  }
  case VSSNAP_DIGS_CHANNEL_PERSISTENT_ROOMS: {
    VssnapRoom projection;
    memset(&projection, 0, sizeof(projection));
    projection.savedRoomCount = source->room->savedRoomCount;
    projection.savedRooms = source->room->savedRooms;
    return digs_hash_room_projection(&projection,
                                     "VSSNAP1-DIGS-PERSISTENT-ROOMS-v1", out);
  }
  case VSSNAP_DIGS_CHANNEL_INST_CORE:
    return digs_hash_inst_core(source->inst, out);
  case VSSNAP_DIGS_CHANNEL_TIME_BASE:
    return digs_hash_time_base(source->time, out);
  case VSSNAP_DIGS_CHANNEL_VSPC:
    return digs_hash_vspc(source->vspc, out);
  case VSSNAP_DIGS_CHANNEL_SURFACE_FUTURE:
    return digs_hash_surface(source->surf, out);
  case VSSNAP_DIGS_CHANNEL_AUDIO_FUTURE:
    return digs_hash_audio(source->audi, out);
  case VSSNAP_DIGS_CHANNEL_RENDERER_FUTURE:
    return digs_hash_renderer(source->rndr, out);
  }
  return false;
}

bool vssnap_digs_compute(const VssnapDigsSource *source, VssnapDigs *outDigs) {
  if (source == NULL || outDigs == NULL || source->grph == NULL ||
      source->inst == NULL || source->dscr == NULL || source->file == NULL ||
      source->time == NULL || source->inpt == NULL || source->room == NULL ||
      source->vspc == NULL)
    return false;
  memset(outDigs, 0, sizeof(*outDigs));
  for (uint32_t channel = 0; channel <= VSSNAP_DIGS_CHANNEL_VSPC; channel++) {
    if (!digs_compute_channel(source, (VssnapDigsChannel)channel,
                              outDigs->digests[channel])) {
      memset(outDigs, 0, sizeof(*outDigs));
      return false;
    }
    outDigs->presentMask |= UINT32_C(1) << channel;
  }
  /* Era channels emit by feature flag only, never by runtime content: the
   * declared semanticFeatureFlags are the single oracle for what the capture
   * intended to carry. A set bit without the object fails closed rather than
   * silently emitting a zero digest. */
  if ((source->semanticFeatureFlags & VSSNAP_SEMANTIC_FEATURE_SURFACE_PIXELS) !=
      0) {
    if (source->surf == NULL ||
        !digs_compute_channel(
            source, VSSNAP_DIGS_CHANNEL_SURFACE_FUTURE,
            outDigs->digests[VSSNAP_DIGS_CHANNEL_SURFACE_FUTURE])) {
      memset(outDigs, 0, sizeof(*outDigs));
      return false;
    }
    outDigs->presentMask |= UINT32_C(1) << VSSNAP_DIGS_CHANNEL_SURFACE_FUTURE;
  }
  if ((source->semanticFeatureFlags & VSSNAP_SEMANTIC_FEATURE_RENDER_STATE) !=
      0) {
    if (source->rndr == NULL ||
        !digs_compute_channel(
            source, VSSNAP_DIGS_CHANNEL_RENDERER_FUTURE,
            outDigs->digests[VSSNAP_DIGS_CHANNEL_RENDERER_FUTURE])) {
      memset(outDigs, 0, sizeof(*outDigs));
      return false;
    }
    outDigs->presentMask |= UINT32_C(1) << VSSNAP_DIGS_CHANNEL_RENDERER_FUTURE;
  }
  if ((source->semanticFeatureFlags & VSSNAP_SEMANTIC_FEATURE_AUDIO_STATE) != 0) {
    if (source->audi == NULL ||
        !digs_compute_channel(source, VSSNAP_DIGS_CHANNEL_AUDIO_FUTURE,
                              outDigs->digests[VSSNAP_DIGS_CHANNEL_AUDIO_FUTURE])) {
      return false;
    }
    outDigs->presentMask |= UINT32_C(1) << VSSNAP_DIGS_CHANNEL_AUDIO_FUTURE;
  }

  return true;
}

const char *vssnap_digs_channel_name(uint32_t channel) {
  /* Canonical DIGS channel-name table. These names are oracle contract keys
   * shared by the snapdump JSON renderer and the engine post-frame sidecar
   * writer; the python oracle tests pin them exactly, era slots included. */
  static const char *const names[VSSNAP_DIGS_CHANNEL_COUNT] = {
      "graph_objects", "statics", "ds_pools", "buffers", "mp_grids", "rng",
      "ini", "input", "room_layers", "persistent_rooms", "inst_core",
      "time_base", "vspc", "surface_future", "audio_future", "renderer_future"};
  if (channel >= VSSNAP_DIGS_CHANNEL_COUNT)
    return NULL;
  return names[channel];
}

const char *vssnap_digs_validate_wire_shape(const VssnapDigs *digs) {
  if (digs == NULL)
    return "DIGS object is null";
  if ((digs->presentMask & ~UINT32_C(0xffff)) != 0)
    return "DIGS presentMask has bits outside the 16-slot table";
  return NULL;
}

bool vssnap_digs_encode_wire(const VssnapDigs *digs, VssnapWireWriter *writer) {
  if (digs == NULL || writer == NULL || writer->error ||
      vssnap_digs_validate_wire_shape(digs) != NULL) {
    if (writer != NULL)
      writer->error = true;
    return false;
  }
  if (!vssnap_wire_write_u32(writer, VSSNAP_DIGS_WIRE_VERSION) ||
      !vssnap_wire_write_u32(writer, VSSNAP_DIGS_CHANNEL_COUNT) ||
      !vssnap_wire_write_u32(writer, digs->presentMask) ||
      !vssnap_wire_write_u32(writer, 0))
    return false;
  for (size_t i = 0; i < VSSNAP_DIGS_CHANNEL_COUNT; i++) {
    if (!vssnap_wire_write_bytes(writer, digs->digests[i], 32))
      return false;
  }
  return !writer->error;
}

bool vssnap_digs_decode_wire_ex(const uint8_t *bytes, size_t len,
                                VssnapDigs **outDigs, const char **outReason) {
  if (outReason != NULL)
    *outReason = NULL;
  if (outDigs == NULL) {
    if (outReason != NULL)
      *outReason = "DIGS decode output argument is null";
    return false;
  }
  *outDigs = NULL;
  if (bytes == NULL && len != 0) {
    if (outReason != NULL)
      *outReason = "DIGS input bytes are null";
    return false;
  }
  VssnapWireReader reader;
  vssnap_wire_reader_init(&reader, bytes, len);
  uint32_t version = 0;
  uint32_t channelCount = 0;
  uint32_t reserved = 0;
  VssnapDigs *digs = (VssnapDigs *)calloc(1, sizeof(VssnapDigs));
  if (digs == NULL) {
    if (outReason != NULL)
      *outReason = "DIGS decode allocation failed";
    return false;
  }
  bool ok = vssnap_wire_read_u32(&reader, &version) &&
            vssnap_wire_read_u32(&reader, &channelCount) &&
            vssnap_wire_read_u32(&reader, &digs->presentMask) &&
            vssnap_wire_read_u32(&reader, &reserved);
  for (size_t i = 0; ok && i < VSSNAP_DIGS_CHANNEL_COUNT; i++) {
    ok = vssnap_wire_read_bytes(&reader, digs->digests[i], 32);
  }
  ok = ok && version == VSSNAP_DIGS_WIRE_VERSION &&
       channelCount == VSSNAP_DIGS_CHANNEL_COUNT && reserved == 0 &&
       vssnap_wire_remaining(&reader) == 0 &&
       vssnap_digs_validate_wire_shape(digs) == NULL;
  if (!ok) {
    const char *shapeReason = vssnap_digs_validate_wire_shape(digs);
    const char *reason = NULL;
    if (reader.error)
      reason = "DIGS wire payload truncated or malformed";
    else if (version != VSSNAP_DIGS_WIRE_VERSION)
      reason = "DIGS unsupported wire version";
    else if (channelCount != VSSNAP_DIGS_CHANNEL_COUNT)
      reason = "DIGS channel count mismatch";
    else if (reserved != 0)
      reason = "DIGS reserved field is nonzero";
    else if (vssnap_wire_remaining(&reader) != 0)
      reason = "DIGS trailing bytes";
    else
      reason = shapeReason != NULL ? shapeReason
                                   : "DIGS decoded logical shape invalid";
    if (outReason != NULL)
      *outReason = reason;
    free(digs);
    return false;
  }
  *outDigs = digs;
  return true;
}

bool vssnap_digs_decode_wire(const uint8_t *bytes, size_t len,
                             VssnapDigs **outDigs) {
  return vssnap_digs_decode_wire_ex(bytes, len, outDigs, NULL);
}

void vssnap_digs_free(VssnapDigs *digs) { free(digs); }
