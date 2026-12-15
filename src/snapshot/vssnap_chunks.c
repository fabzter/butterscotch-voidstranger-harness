#include "render_constants.h"
#include "snapshot/vssnap_wire.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* Strict UTF-8 validator copied intentionally into the dependency-free wire
 * layer. Wire strings are counted byte strings: no terminator is serialized
 * and embedded NUL bytes are malformed.
 */
static bool chunk_valid_utf8(const uint8_t *bytes, size_t len) {
  size_t i = 0;
  while (i < len) {
    uint8_t c = bytes[i];
    if (c < 0x80) {
      i++;
      continue;
    }
    size_t need = 0;
    uint32_t codepoint = 0;
    if ((c & 0xe0) == 0xc0) {
      need = 1;
      codepoint = c & 0x1f;
      if (codepoint == 0)
        return false;
    } else if ((c & 0xf0) == 0xe0) {
      need = 2;
      codepoint = c & 0x0f;
    } else if ((c & 0xf8) == 0xf0) {
      need = 3;
      codepoint = c & 0x07;
      if (codepoint > 4)
        return false;
    } else {
      return false;
    }
    if (i + need >= len)
      return false;
    for (size_t j = 1; j <= need; j++) {
      uint8_t cc = bytes[i + j];
      if ((cc & 0xc0) != 0x80)
        return false;
      codepoint = (codepoint << 6) | (uint32_t)(cc & 0x3f);
    }
    if ((need == 1 && codepoint < 0x80) || (need == 2 && codepoint < 0x800) ||
        (need == 3 && codepoint < 0x10000) || codepoint > 0x10ffff ||
        (codepoint >= 0xd800 && codepoint <= 0xdfff))
      return false;
    i += need + 1;
  }
  return true;
}

static bool chunk_bool(uint8_t value) { return value <= 1; }

static bool chunk_range_i32(int32_t value, int32_t min, int32_t max) {
  return value >= min && value <= max;
}

static bool chunk_finite_f64(double value) { return isfinite(value) != 0; }

static bool chunk_write_i32(VssnapWireWriter *writer, int32_t value) {
  return vssnap_wire_write_u32(writer, (uint32_t)value);
}

static bool chunk_write_counted_bytes(VssnapWireWriter *writer,
                                      const void *bytes, uint32_t length) {
  return vssnap_wire_write_u32(writer, length) &&
         vssnap_wire_write_bytes(writer, bytes, length);
}

typedef struct {
  VssnapWireReader reader;
  uint64_t memoryBytes;
  uint64_t memoryLimit;
  const char *failureReason;
} ChunkDecodeCtx;

static bool chunk_fail(ChunkDecodeCtx *ctx, const char *reason) {
  if (ctx->failureReason == NULL)
    ctx->failureReason = reason;
  ctx->reader.error = true;
  return false;
}

static void chunk_decode_init(ChunkDecodeCtx *ctx, const uint8_t *bytes,
                              size_t len, uint64_t memoryLimit) {
  memset(ctx, 0, sizeof(*ctx));
  vssnap_wire_reader_init(&ctx->reader, bytes, len);
  ctx->memoryLimit = memoryLimit;
}

static bool chunk_account(ChunkDecodeCtx *ctx, uint64_t bytes) {
  if (bytes > ctx->memoryLimit || ctx->memoryBytes > ctx->memoryLimit - bytes) {
    return chunk_fail(ctx, "decode memory/resource limit exceeded");
  }
  ctx->memoryBytes += bytes;
  return true;
}

static bool chunk_account_units(ChunkDecodeCtx *ctx, uint64_t count,
                                uint64_t unitCost) {
  if (unitCost != 0 && count > UINT64_MAX / unitCost) {
    return chunk_fail(ctx, "decode size arithmetic overflow");
  }
  return chunk_account(ctx, count * unitCost);
}

static void *chunk_calloc(ChunkDecodeCtx *ctx, size_t count, size_t size) {
  if (count == 0 || size == 0)
    return NULL;
  if (count > SIZE_MAX / size) {
    chunk_fail(ctx, "decode size arithmetic overflow");
    return NULL;
  }
  if (!chunk_account(ctx, (uint64_t)count * (uint64_t)size))
    return NULL;
  void *out = calloc(count, size);
  if (out == NULL) {
    chunk_fail(ctx, "decode allocation failed");
    return NULL;
  }
  return out;
}

static bool chunk_read_counted_string(ChunkDecodeCtx *ctx, char **outBytes,
                                      uint32_t *outLen) {
  uint32_t length = 0;
  if (!vssnap_wire_read_u32(&ctx->reader, &length))
    return false;
  if (!chunk_account(ctx, (uint64_t)length + 1u))
    return false;
  char *bytes = (char *)calloc((size_t)length + 1u, 1);
  if (bytes == NULL) {
    return chunk_fail(ctx, "decode allocation failed");
  }
  if (!vssnap_wire_read_bytes(&ctx->reader, bytes, length)) {
    free(bytes);
    return false;
  }
  if (memchr(bytes, 0, length) != NULL ||
      !chunk_valid_utf8((const uint8_t *)bytes, length)) {
    free(bytes);
    return chunk_fail(ctx, "invalid counted UTF-8/NUL string");
  }
  *outBytes = bytes;
  *outLen = length;
  return true;
}

static bool chunk_string_shape(const char *bytes, uint32_t length,
                               bool nullable) {
  if (length == 0)
    return nullable || bytes == NULL || bytes[0] == '\0';
  if (bytes == NULL)
    return false;
  if (memchr(bytes, 0, length) != NULL)
    return false;
  return chunk_valid_utf8((const uint8_t *)bytes, length);
}

static bool chunk_write_u8_array(VssnapWireWriter *writer,
                                 const uint8_t *values, size_t count) {
  for (size_t i = 0; i < count; i++) {
    if (!vssnap_wire_write_u8(writer, values[i]))
      return false;
  }
  return true;
}

static bool chunk_read_u8_array(VssnapWireReader *reader, uint8_t *values,
                                size_t count) {
  for (size_t i = 0; i < count; i++) {
    if (!vssnap_wire_read_u8(reader, &values[i]))
      return false;
  }
  return true;
}

static bool chunk_u8_array_bool_shape(const uint8_t *values, size_t count) {
  for (size_t i = 0; i < count; i++) {
    if (!chunk_bool(values[i]))
      return false;
  }
  return true;
}

/* ===[ DSCR codec ]=== */

static bool dscr_validate_rvalue_slot(const VssnapDscrRValuePoolSlot *slot,
                                      const char *field,
                                      const char **outReason) {
  if (!chunk_bool(slot->freed)) {
    *outReason = field;
    return false;
  }
  if (slot->itemCount > VSSNAP_DSCR_MAX_POOL_SLOTS) {
    *outReason = field;
    return false;
  }
  if (slot->freed) {
    if (slot->itemCount != 0 || slot->items != NULL) {
      *outReason = field;
      return false;
    }
  } else if (slot->itemCount != 0 && slot->items == NULL) {
    *outReason = field;
    return false;
  }
  return true;
}

const char *vssnap_dscr_validate_wire_shape(const VssnapDscr *dscr) {
  if (dscr == NULL)
    return "DSCR object is null";
  const uint32_t counts[8] = {dscr->dsListCount,  dscr->dsQueueCount,
                              dscr->dsStackCount, dscr->dsPriorityCount,
                              dscr->dsGridCount,  dscr->dsMapCount,
                              dscr->bufferCount,  dscr->mpGridCount};
  for (size_t i = 0; i < 8; i++) {
    if (counts[i] > VSSNAP_DSCR_MAX_POOL_SLOTS)
      return "pool count exceeds DSCR slot limit";
  }
  if ((dscr->dsListCount != 0) != (dscr->dsLists != NULL))
    return "dsLists count/pointer mismatch";
  if ((dscr->dsQueueCount != 0) != (dscr->dsQueues != NULL))
    return "dsQueues count/pointer mismatch";
  if ((dscr->dsStackCount != 0) != (dscr->dsStacks != NULL))
    return "dsStacks count/pointer mismatch";
  if ((dscr->dsPriorityCount != 0) != (dscr->dsPriorities != NULL))
    return "dsPriorities count/pointer mismatch";
  if ((dscr->dsGridCount != 0) != (dscr->dsGrids != NULL))
    return "dsGrids count/pointer mismatch";
  if ((dscr->dsMapCount != 0) != (dscr->dsMaps != NULL))
    return "dsMaps count/pointer mismatch";
  if ((dscr->bufferCount != 0) != (dscr->buffers != NULL))
    return "buffers count/pointer mismatch";
  if ((dscr->mpGridCount != 0) != (dscr->mpGrids != NULL))
    return "mpGrids count/pointer mismatch";

  const char *reason = NULL;
  for (uint32_t i = 0; i < dscr->dsListCount; i++) {
    if (!dscr_validate_rvalue_slot(&dscr->dsLists[i], "dsLists slot shape",
                                   &reason))
      return reason;
  }
  for (uint32_t i = 0; i < dscr->dsQueueCount; i++) {
    if (!dscr_validate_rvalue_slot(&dscr->dsQueues[i], "dsQueues slot shape",
                                   &reason))
      return reason;
  }
  for (uint32_t i = 0; i < dscr->dsStackCount; i++) {
    if (!dscr_validate_rvalue_slot(&dscr->dsStacks[i], "dsStacks slot shape",
                                   &reason))
      return reason;
  }
  for (uint32_t i = 0; i < dscr->dsPriorityCount; i++) {
    const VssnapDscrDsPrioritySlot *slot = &dscr->dsPriorities[i];
    if (!chunk_bool(slot->freed))
      return "dsPriorities.freed is not a bool";
    if (slot->freed) {
      if (slot->itemCount != 0 || slot->items != NULL)
        return "freed dsPriorities slot carries payload";
    } else if (slot->itemCount != 0 && slot->items == NULL) {
      return "dsPriorities itemCount/pointer mismatch";
    }
  }
  for (uint32_t i = 0; i < dscr->dsGridCount; i++) {
    const VssnapDscrDsGridSlot *slot = &dscr->dsGrids[i];
    if (!chunk_bool(slot->freed))
      return "dsGrids.freed is not a bool";
    if (slot->freed) {
      if (slot->width != 0 || slot->height != 0 || slot->cellCount != 0 ||
          slot->cells != NULL)
        return "freed dsGrids slot carries dimensions or cells";
    } else {
      if (slot->width < 0 || slot->height < 0)
        return "live dsGrids dimensions are negative";
      uint64_t expected =
          (uint64_t)(uint32_t)slot->width * (uint64_t)(uint32_t)slot->height;
      if (slot->cellCount != expected)
        return "dsGrids cellCount does not equal width*height";
      if (slot->cellCount != 0 && slot->cells == NULL)
        return "dsGrids nonzero cells pointer is null";
      if (slot->cellCount == 0 && slot->cells != NULL)
        return "dsGrids zero cells pointer is nonnull";
    }
  }
  for (uint32_t i = 0; i < dscr->dsMapCount; i++) {
    const VssnapDscrDsMapSlot *slot = &dscr->dsMaps[i];
    if (slot->entryCount != 0 && slot->entries == NULL)
      return "dsMaps entryCount/pointer mismatch";
    for (uint32_t j = 0; j < slot->entryCount; j++) {
      const VssnapDscrDsMapEntry *entry = &slot->entries[j];
      if (!chunk_string_shape(entry->key, entry->keyLength, false))
        return "dsMaps key is not valid counted UTF-8";
      for (uint32_t k = 0; k < j; k++) {
        const VssnapDscrDsMapEntry *prior = &slot->entries[k];
        if (prior->keyLength == entry->keyLength &&
            (entry->keyLength == 0 ||
             memcmp(prior->key, entry->key, entry->keyLength) == 0))
          return "duplicate ds_map key";
      }
    }
  }
  for (uint32_t i = 0; i < dscr->bufferCount; i++) {
    const VssnapDscrBufferSlot *slot = &dscr->buffers[i];
    if (!chunk_bool(slot->isValid))
      return "buffers.isValid is not a bool";
    if (slot->type < 0 || slot->type > 3)
      return "buffer type outside 0..3";
    if (slot->size < 0)
      return "buffer size is negative";
    if (slot->position < 0 || slot->position > slot->size)
      return "buffer position outside 0..size";
    if (slot->usedSize < 0 || slot->usedSize > slot->size)
      return "buffer usedSize outside 0..size";
    if (slot->alignment <= 0)
      return "buffer alignment is not positive";
    if (slot->isValid) {
      if (slot->byteLength != (uint64_t)(uint32_t)slot->size)
        return "valid buffer does not carry exactly size bytes";
      if (slot->byteLength != 0 && slot->bytes == NULL)
        return "valid buffer nonzero byte payload is null";
    } else if (slot->byteLength != 0 || slot->bytes != NULL) {
      return "tombstone buffer carries byte payload";
    }
  }
  for (uint32_t i = 0; i < dscr->mpGridCount; i++) {
    const VssnapDscrMpGridSlot *slot = &dscr->mpGrids[i];
    if (!chunk_bool(slot->inUse))
      return "mpGrids.inUse is not a bool";
    if (!chunk_finite_f64(slot->left) || !chunk_finite_f64(slot->top) ||
        !chunk_finite_f64(slot->cellWidth) ||
        !chunk_finite_f64(slot->cellHeight))
      return "mpGrids scalar is not finite";
    if (slot->inUse && (slot->hcells <= 0 || slot->vcells <= 0))
      return "live mpGrids dimensions are not positive";
    if (!slot->inUse && (slot->hcells < 0 || slot->vcells < 0))
      return "tombstone mpGrids dimensions are negative";
    uint64_t expected =
        (uint64_t)(uint32_t)slot->hcells * (uint64_t)(uint32_t)slot->vcells;
    if (slot->inUse) {
      if (slot->cellCount != expected || slot->cells == NULL)
        return "mpGrids cellCount does not equal hcells*vcells";
      for (uint64_t c = 0; c < slot->cellCount; c++) {
        if (slot->cells[c] > 1)
          return "mpGrids cell is not 0/1";
      }
    } else if (slot->cellCount != 0 || slot->cells != NULL) {
      return "tombstone mpGrids slot carries cells";
    }
  }
  return NULL;
}

static bool dscr_write_rvalue_slots(VssnapWireWriter *writer,
                                    const VssnapDscrRValuePoolSlot *slots,
                                    uint32_t count) {
  for (uint32_t i = 0; i < count; i++) {
    if (!vssnap_wire_write_u8(writer, slots[i].freed) ||
        !vssnap_wire_write_u32(writer, slots[i].itemCount))
      return false;
    for (uint32_t j = 0; j < slots[i].itemCount; j++) {
      if (!vssnap_wire_write_rvalue(writer, &slots[i].items[j]))
        return false;
    }
  }
  return true;
}

bool vssnap_dscr_encode_wire(const VssnapDscr *dscr, VssnapWireWriter *writer) {
  if (dscr == NULL || writer == NULL || writer->error ||
      vssnap_dscr_validate_wire_shape(dscr) != NULL) {
    if (writer != NULL)
      writer->error = true;
    return false;
  }
  if (!vssnap_wire_write_u32(writer, dscr->dsListCount) ||
      !vssnap_wire_write_u32(writer, dscr->dsQueueCount) ||
      !vssnap_wire_write_u32(writer, dscr->dsStackCount) ||
      !vssnap_wire_write_u32(writer, dscr->dsPriorityCount) ||
      !vssnap_wire_write_u32(writer, dscr->dsGridCount) ||
      !vssnap_wire_write_u32(writer, dscr->dsMapCount) ||
      !vssnap_wire_write_u32(writer, dscr->bufferCount) ||
      !vssnap_wire_write_u32(writer, dscr->mpGridCount) ||
      !vssnap_wire_write_u32(writer, 0))
    return false;

  if (!dscr_write_rvalue_slots(writer, dscr->dsLists, dscr->dsListCount) ||
      !dscr_write_rvalue_slots(writer, dscr->dsQueues, dscr->dsQueueCount) ||
      !dscr_write_rvalue_slots(writer, dscr->dsStacks, dscr->dsStackCount))
    return false;

  for (uint32_t i = 0; i < dscr->dsPriorityCount; i++) {
    const VssnapDscrDsPrioritySlot *slot = &dscr->dsPriorities[i];
    if (!vssnap_wire_write_u8(writer, slot->freed) ||
        !vssnap_wire_write_u32(writer, slot->itemCount))
      return false;
    for (uint32_t j = 0; j < slot->itemCount; j++) {
      if (!vssnap_wire_write_f64(writer, slot->items[j].depth) ||
          !vssnap_wire_write_rvalue(writer, &slot->items[j].item))
        return false;
    }
  }
  for (uint32_t i = 0; i < dscr->dsGridCount; i++) {
    const VssnapDscrDsGridSlot *slot = &dscr->dsGrids[i];
    if (!vssnap_wire_write_u8(writer, slot->freed) ||
        !chunk_write_i32(writer, slot->width) ||
        !chunk_write_i32(writer, slot->height) ||
        !vssnap_wire_write_u64(writer, slot->cellCount))
      return false;
    for (uint64_t j = 0; j < slot->cellCount; j++) {
      if (!vssnap_wire_write_rvalue(writer, &slot->cells[j]))
        return false;
    }
  }
  for (uint32_t i = 0; i < dscr->dsMapCount; i++) {
    const VssnapDscrDsMapSlot *slot = &dscr->dsMaps[i];
    if (!vssnap_wire_write_u32(writer, slot->entryCount))
      return false;
    for (uint32_t j = 0; j < slot->entryCount; j++) {
      const VssnapDscrDsMapEntry *entry = &slot->entries[j];
      if (!chunk_write_counted_bytes(writer, entry->key, entry->keyLength) ||
          !vssnap_wire_write_rvalue(writer, &entry->value))
        return false;
    }
  }
  for (uint32_t i = 0; i < dscr->bufferCount; i++) {
    const VssnapDscrBufferSlot *slot = &dscr->buffers[i];
    if (!vssnap_wire_write_u8(writer, slot->isValid) ||
        !chunk_write_i32(writer, slot->size) ||
        !chunk_write_i32(writer, slot->position) ||
        !chunk_write_i32(writer, slot->usedSize) ||
        !chunk_write_i32(writer, slot->alignment) ||
        !chunk_write_i32(writer, slot->type) ||
        !vssnap_wire_write_u64(writer, slot->byteLength) ||
        !vssnap_wire_write_bytes(writer, slot->bytes, (size_t)slot->byteLength))
      return false;
  }
  for (uint32_t i = 0; i < dscr->mpGridCount; i++) {
    const VssnapDscrMpGridSlot *slot = &dscr->mpGrids[i];
    if (!vssnap_wire_write_u8(writer, slot->inUse) ||
        !vssnap_wire_write_f64(writer, slot->left) ||
        !vssnap_wire_write_f64(writer, slot->top) ||
        !chunk_write_i32(writer, slot->hcells) ||
        !chunk_write_i32(writer, slot->vcells) ||
        !vssnap_wire_write_f64(writer, slot->cellWidth) ||
        !vssnap_wire_write_f64(writer, slot->cellHeight) ||
        !vssnap_wire_write_u64(writer, slot->cellCount) ||
        !vssnap_wire_write_bytes(writer, slot->cells, (size_t)slot->cellCount))
      return false;
  }
  return !writer->error;
}

void vssnap_dscr_free(VssnapDscr *dscr) {
  if (dscr == NULL)
    return;
  if (dscr->dsLists != NULL) {
    for (uint32_t i = 0; i < dscr->dsListCount; i++)
      free(dscr->dsLists[i].items);
    free(dscr->dsLists);
  }
  if (dscr->dsQueues != NULL) {
    for (uint32_t i = 0; i < dscr->dsQueueCount; i++)
      free(dscr->dsQueues[i].items);
    free(dscr->dsQueues);
  }
  if (dscr->dsStacks != NULL) {
    for (uint32_t i = 0; i < dscr->dsStackCount; i++)
      free(dscr->dsStacks[i].items);
    free(dscr->dsStacks);
  }
  if (dscr->dsPriorities != NULL) {
    for (uint32_t i = 0; i < dscr->dsPriorityCount; i++)
      free(dscr->dsPriorities[i].items);
    free(dscr->dsPriorities);
  }
  if (dscr->dsGrids != NULL) {
    for (uint32_t i = 0; i < dscr->dsGridCount; i++)
      free(dscr->dsGrids[i].cells);
    free(dscr->dsGrids);
  }
  if (dscr->dsMaps != NULL) {
    for (uint32_t i = 0; i < dscr->dsMapCount; i++) {
      if (dscr->dsMaps[i].entries != NULL) {
        for (uint32_t j = 0; j < dscr->dsMaps[i].entryCount; j++)
          free(dscr->dsMaps[i].entries[j].key);
        free(dscr->dsMaps[i].entries);
      }
    }
    free(dscr->dsMaps);
  }
  if (dscr->buffers != NULL) {
    for (uint32_t i = 0; i < dscr->bufferCount; i++)
      free(dscr->buffers[i].bytes);
    free(dscr->buffers);
  }
  if (dscr->mpGrids != NULL) {
    for (uint32_t i = 0; i < dscr->mpGridCount; i++)
      free(dscr->mpGrids[i].cells);
    free(dscr->mpGrids);
  }
  free(dscr);
}

static bool dscr_read_rvalue_slots(ChunkDecodeCtx *ctx,
                                   VssnapDscrRValuePoolSlot *slots,
                                   uint32_t count) {
  if (!chunk_account_units(ctx, count, VSSNAP_DSCR_DECODE_RVALUE_COST_BYTES))
    return false;
  for (uint32_t i = 0; i < count; i++) {
    if (!vssnap_wire_read_u8(&ctx->reader, &slots[i].freed) ||
        !vssnap_wire_read_u32(&ctx->reader, &slots[i].itemCount))
      return false;
    if (!chunk_account_units(ctx, slots[i].itemCount,
                             VSSNAP_DSCR_DECODE_RVALUE_COST_BYTES))
      return false;
    if (slots[i].itemCount != 0) {
      slots[i].items = (VssnapWireRValue *)chunk_calloc(
          ctx, slots[i].itemCount, sizeof(VssnapWireRValue));
      if (slots[i].items == NULL)
        return false;
      for (uint32_t j = 0; j < slots[i].itemCount; j++) {
        if (!vssnap_wire_read_rvalue(&ctx->reader, &slots[i].items[j]))
          return false;
      }
    }
  }
  return true;
}

static bool dscr_duplicate_key_seen(const VssnapDscrDsMapSlot *slot,
                                    uint32_t index) {
  const VssnapDscrDsMapEntry *entry = &slot->entries[index];
  for (uint32_t i = 0; i < index; i++) {
    const VssnapDscrDsMapEntry *prior = &slot->entries[i];
    if (prior->keyLength == entry->keyLength &&
        (entry->keyLength == 0 ||
         memcmp(prior->key, entry->key, entry->keyLength) == 0))
      return true;
  }
  return false;
}

bool vssnap_dscr_decode_wire_ex(const uint8_t *bytes, size_t len,
                                VssnapDscr **outDscr, const char **outReason) {
  if (outReason != NULL)
    *outReason = NULL;
  if (outDscr == NULL) {
    if (outReason != NULL)
      *outReason = "decode output argument is null";
    return false;
  }
  *outDscr = NULL;
  ChunkDecodeCtx ctx;
  chunk_decode_init(&ctx, bytes, len, VSSNAP_DSCR_MAX_DECODE_MEMORY_BYTES);
  VssnapDscr *dscr = (VssnapDscr *)chunk_calloc(&ctx, 1, sizeof(VssnapDscr));
  if (dscr == NULL) {
    if (outReason != NULL)
      *outReason = ctx.failureReason != NULL ? ctx.failureReason
                                             : "decode allocation failed";
    return false;
  }
  bool ok = vssnap_wire_read_u32(&ctx.reader, &dscr->dsListCount) &&
            vssnap_wire_read_u32(&ctx.reader, &dscr->dsQueueCount) &&
            vssnap_wire_read_u32(&ctx.reader, &dscr->dsStackCount) &&
            vssnap_wire_read_u32(&ctx.reader, &dscr->dsPriorityCount) &&
            vssnap_wire_read_u32(&ctx.reader, &dscr->dsGridCount) &&
            vssnap_wire_read_u32(&ctx.reader, &dscr->dsMapCount) &&
            vssnap_wire_read_u32(&ctx.reader, &dscr->bufferCount) &&
            vssnap_wire_read_u32(&ctx.reader, &dscr->mpGridCount);
  uint32_t reserved0 = UINT32_MAX;
  ok = ok && vssnap_wire_read_u32(&ctx.reader, &reserved0);
  if (ok) {
    const uint32_t counts[8] = {dscr->dsListCount,  dscr->dsQueueCount,
                                dscr->dsStackCount, dscr->dsPriorityCount,
                                dscr->dsGridCount,  dscr->dsMapCount,
                                dscr->bufferCount,  dscr->mpGridCount};
    for (size_t i = 0; i < 8 && ok; i++) {
      if (counts[i] > VSSNAP_DSCR_MAX_POOL_SLOTS) {
        ok = chunk_fail(&ctx, "pool slot count exceeds decode fence");
      }
    }
  }
  if (ok) {
    uint64_t slots = (uint64_t)dscr->dsListCount + dscr->dsQueueCount +
                     dscr->dsStackCount + dscr->dsPriorityCount +
                     dscr->dsGridCount + dscr->dsMapCount + dscr->bufferCount +
                     dscr->mpGridCount;
    ok = chunk_account_units(&ctx, slots, VSSNAP_DSCR_DECODE_RVALUE_COST_BYTES);
  }
  if (ok && dscr->dsListCount != 0) {
    dscr->dsLists = (VssnapDscrRValuePoolSlot *)chunk_calloc(
        &ctx, dscr->dsListCount, sizeof(*dscr->dsLists));
    ok = dscr->dsLists != NULL;
  }
  if (ok && dscr->dsQueueCount != 0) {
    dscr->dsQueues = (VssnapDscrRValuePoolSlot *)chunk_calloc(
        &ctx, dscr->dsQueueCount, sizeof(*dscr->dsQueues));
    ok = dscr->dsQueues != NULL;
  }
  if (ok && dscr->dsStackCount != 0) {
    dscr->dsStacks = (VssnapDscrRValuePoolSlot *)chunk_calloc(
        &ctx, dscr->dsStackCount, sizeof(*dscr->dsStacks));
    ok = dscr->dsStacks != NULL;
  }
  if (ok && dscr->dsPriorityCount != 0) {
    dscr->dsPriorities = (VssnapDscrDsPrioritySlot *)chunk_calloc(
        &ctx, dscr->dsPriorityCount, sizeof(*dscr->dsPriorities));
    ok = dscr->dsPriorities != NULL;
  }
  if (ok && dscr->dsGridCount != 0) {
    dscr->dsGrids = (VssnapDscrDsGridSlot *)chunk_calloc(
        &ctx, dscr->dsGridCount, sizeof(*dscr->dsGrids));
    ok = dscr->dsGrids != NULL;
  }
  if (ok && dscr->dsMapCount != 0) {
    dscr->dsMaps = (VssnapDscrDsMapSlot *)chunk_calloc(&ctx, dscr->dsMapCount,
                                                       sizeof(*dscr->dsMaps));
    ok = dscr->dsMaps != NULL;
  }
  if (ok && dscr->bufferCount != 0) {
    dscr->buffers = (VssnapDscrBufferSlot *)chunk_calloc(
        &ctx, dscr->bufferCount, sizeof(*dscr->buffers));
    ok = dscr->buffers != NULL;
  }
  if (ok && dscr->mpGridCount != 0) {
    dscr->mpGrids = (VssnapDscrMpGridSlot *)chunk_calloc(
        &ctx, dscr->mpGridCount, sizeof(*dscr->mpGrids));
    ok = dscr->mpGrids != NULL;
  }

  ok = ok && dscr_read_rvalue_slots(&ctx, dscr->dsLists, dscr->dsListCount);
  ok = ok && dscr_read_rvalue_slots(&ctx, dscr->dsQueues, dscr->dsQueueCount);
  ok = ok && dscr_read_rvalue_slots(&ctx, dscr->dsStacks, dscr->dsStackCount);
  if (ok) {
    for (uint32_t i = 0; i < dscr->dsPriorityCount && ok; i++) {
      VssnapDscrDsPrioritySlot *slot = &dscr->dsPriorities[i];
      ok = vssnap_wire_read_u8(&ctx.reader, &slot->freed) &&
           vssnap_wire_read_u32(&ctx.reader, &slot->itemCount) &&
           chunk_account_units(&ctx, slot->itemCount,
                               VSSNAP_DSCR_DECODE_RVALUE_COST_BYTES);
      if (!ok)
        break;
      if (slot->itemCount != 0) {
        slot->items = (VssnapDscrDsPriorityItem *)chunk_calloc(
            &ctx, slot->itemCount, sizeof(*slot->items));
        ok = slot->items != NULL;
      }
      for (uint32_t j = 0; ok && j < slot->itemCount; j++) {
        ok = vssnap_wire_read_f64(&ctx.reader, &slot->items[j].depth) &&
             vssnap_wire_read_rvalue(&ctx.reader, &slot->items[j].item);
      }
    }
  }
  if (ok) {
    for (uint32_t i = 0; i < dscr->dsGridCount && ok; i++) {
      VssnapDscrDsGridSlot *slot = &dscr->dsGrids[i];
      uint32_t width = 0, height = 0;
      ok = vssnap_wire_read_u8(&ctx.reader, &slot->freed) &&
           vssnap_wire_read_u32(&ctx.reader, &width) &&
           vssnap_wire_read_u32(&ctx.reader, &height) &&
           vssnap_wire_read_u64(&ctx.reader, &slot->cellCount);
      slot->width = (int32_t)width;
      slot->height = (int32_t)height;
      ok = ok && chunk_account_units(&ctx, slot->cellCount,
                                     VSSNAP_DSCR_DECODE_RVALUE_COST_BYTES);
      if (!ok)
        break;
      if (slot->cellCount != 0) {
        if (slot->cellCount > SIZE_MAX / sizeof(VssnapWireRValue)) {
          ok = chunk_fail(&ctx, "decode size arithmetic overflow");
          break;
        }
        slot->cells = (VssnapWireRValue *)chunk_calloc(
            &ctx, (size_t)slot->cellCount, sizeof(VssnapWireRValue));
        ok = slot->cells != NULL;
      }
      for (uint64_t j = 0; ok && j < slot->cellCount; j++) {
        ok = vssnap_wire_read_rvalue(&ctx.reader, &slot->cells[j]);
      }
    }
  }
  if (ok) {
    for (uint32_t i = 0; i < dscr->dsMapCount && ok; i++) {
      VssnapDscrDsMapSlot *slot = &dscr->dsMaps[i];
      ok = vssnap_wire_read_u32(&ctx.reader, &slot->entryCount) &&
           chunk_account_units(&ctx, slot->entryCount,
                               VSSNAP_DSCR_DECODE_RVALUE_COST_BYTES);
      if (!ok)
        break;
      if (slot->entryCount != 0) {
        slot->entries = (VssnapDscrDsMapEntry *)chunk_calloc(
            &ctx, slot->entryCount, sizeof(*slot->entries));
        ok = slot->entries != NULL;
      }
      for (uint32_t j = 0; ok && j < slot->entryCount; j++) {
        ok = chunk_read_counted_string(&ctx, &slot->entries[j].key,
                                       &slot->entries[j].keyLength) &&
             vssnap_wire_read_rvalue(&ctx.reader, &slot->entries[j].value);
        if (ok && dscr_duplicate_key_seen(slot, j)) {
          ok = chunk_fail(&ctx, "duplicate ds_map key");
        }
      }
    }
  }
  if (ok) {
    for (uint32_t i = 0; i < dscr->bufferCount && ok; i++) {
      VssnapDscrBufferSlot *slot = &dscr->buffers[i];
      uint32_t size = 0, position = 0, usedSize = 0, alignment = 0, type = 0;
      ok = vssnap_wire_read_u8(&ctx.reader, &slot->isValid) &&
           vssnap_wire_read_u32(&ctx.reader, &size) &&
           vssnap_wire_read_u32(&ctx.reader, &position) &&
           vssnap_wire_read_u32(&ctx.reader, &usedSize) &&
           vssnap_wire_read_u32(&ctx.reader, &alignment) &&
           vssnap_wire_read_u32(&ctx.reader, &type) &&
           vssnap_wire_read_u64(&ctx.reader, &slot->byteLength) &&
           chunk_account(&ctx, slot->byteLength);
      slot->size = (int32_t)size;
      slot->position = (int32_t)position;
      slot->usedSize = (int32_t)usedSize;
      slot->alignment = (int32_t)alignment;
      slot->type = (int32_t)type;
      if (!ok)
        break;
      if (slot->byteLength != 0) {
        if (slot->byteLength > SIZE_MAX) {
          ok = chunk_fail(&ctx, "decode size arithmetic overflow");
          break;
        }
        slot->bytes =
            (uint8_t *)chunk_calloc(&ctx, (size_t)slot->byteLength, 1);
        ok = slot->bytes != NULL &&
             vssnap_wire_read_bytes(&ctx.reader, slot->bytes,
                                    (size_t)slot->byteLength);
      }
    }
  }
  if (ok) {
    for (uint32_t i = 0; i < dscr->mpGridCount && ok; i++) {
      VssnapDscrMpGridSlot *slot = &dscr->mpGrids[i];
      uint32_t hcells = 0, vcells = 0;
      ok = vssnap_wire_read_u8(&ctx.reader, &slot->inUse) &&
           vssnap_wire_read_f64(&ctx.reader, &slot->left) &&
           vssnap_wire_read_f64(&ctx.reader, &slot->top) &&
           vssnap_wire_read_u32(&ctx.reader, &hcells) &&
           vssnap_wire_read_u32(&ctx.reader, &vcells) &&
           vssnap_wire_read_f64(&ctx.reader, &slot->cellWidth) &&
           vssnap_wire_read_f64(&ctx.reader, &slot->cellHeight) &&
           vssnap_wire_read_u64(&ctx.reader, &slot->cellCount) &&
           chunk_account(&ctx, slot->cellCount);
      slot->hcells = (int32_t)hcells;
      slot->vcells = (int32_t)vcells;
      if (!ok)
        break;
      if (slot->cellCount != 0) {
        if (slot->cellCount > SIZE_MAX) {
          ok = chunk_fail(&ctx, "decode size arithmetic overflow");
          break;
        }
        slot->cells = (uint8_t *)chunk_calloc(&ctx, (size_t)slot->cellCount, 1);
        ok = slot->cells != NULL &&
             vssnap_wire_read_bytes(&ctx.reader, slot->cells,
                                    (size_t)slot->cellCount);
      }
    }
  }
  if (ok && reserved0 != 0) {
    ok = chunk_fail(&ctx, "DSCR reserved0 is nonzero");
  }
  if (ok && vssnap_wire_remaining(&ctx.reader) != 0) {
    ok = chunk_fail(&ctx, "trailing bytes after DSCR payload");
  }
  const char *validationReason =
      ok ? vssnap_dscr_validate_wire_shape(dscr) : NULL;
  if (validationReason != NULL) {
    ok = chunk_fail(&ctx, validationReason);
  }
  if (!ok) {
    if (outReason != NULL) {
      *outReason = ctx.failureReason != NULL
                       ? ctx.failureReason
                       : "truncated or malformed DSCR wire bytes";
    }
    vssnap_dscr_free(dscr);
    return false;
  }
  *outDscr = dscr;
  return true;
}

bool vssnap_dscr_decode_wire(const uint8_t *bytes, size_t len,
                             VssnapDscr **outDscr) {
  return vssnap_dscr_decode_wire_ex(bytes, len, outDscr, NULL);
}

/* ===[ FILE codec ]=== */

static const char *file_validate_ini(const VssnapFileIni *ini,
                                     const char *owner) {
  (void)owner;
  if (ini->sectionCount != 0 && ini->sections == NULL)
    return "INI sectionCount/pointer mismatch";
  for (uint32_t si = 0; si < ini->sectionCount; si++) {
    const VssnapFileIniSection *section = &ini->sections[si];
    if (!chunk_string_shape(section->name, section->nameLength, false))
      return "INI section name invalid UTF-8/NUL";
    if (section->keyCount != 0 && section->keys == NULL)
      return "INI keyCount/pointer mismatch";
    for (uint32_t ki = 0; ki < section->keyCount; ki++) {
      const VssnapFileIniKey *key = &section->keys[ki];
      if (!chunk_string_shape(key->key, key->keyLength, false))
        return "INI key invalid UTF-8/NUL";
      if (!chunk_string_shape(key->value, key->valueLength, true))
        return "INI value invalid UTF-8/NUL";
    }
  }
  return NULL;
}

static const char *file_validate_state(const VssnapFileIniState *state,
                                       bool cached) {
  if (!chunk_bool(state->present) || !chunk_bool(state->dirty) ||
      !chunk_bool(state->pathPresent))
    return "FILE present/dirty/pathPresent is not a bool";
  if (!state->present) {
    // ini_close leaves currentIniDirty untouched. That residual dirty bit is
    // ordinary engine state and must serialize exactly, so only INI payload
    // and path identity are impossible for an absent current INI.
    if (state->ini.sectionCount != 0)
      return "absent FILE state carries INI payload";
    if (state->pathPresent)
      return "absent FILE state carries a path";
  }
  if (cached && state->dirty)
    return "cachedIni dirty flag is nonzero";
  if (!state->pathPresent) {
    if (state->pathLength != 0)
      return "absent FILE path has nonzero length";
  } else if (!chunk_string_shape(state->path, state->pathLength, false)) {
    return "FILE path invalid UTF-8/NUL";
  }
  return file_validate_ini(&state->ini, cached ? "cachedIni" : "currentIni");
}

const char *vssnap_file_validate_wire_shape(const VssnapFile *file) {
  if (file == NULL)
    return "FILE object is null";
  const char *reason = file_validate_state(&file->current, false);
  if (reason != NULL)
    return reason;
  return file_validate_state(&file->cached, true);
}

static bool file_write_ini(VssnapWireWriter *writer, const VssnapFileIni *ini) {
  if (!vssnap_wire_write_u32(writer, ini->sectionCount))
    return false;
  for (uint32_t si = 0; si < ini->sectionCount; si++) {
    const VssnapFileIniSection *section = &ini->sections[si];
    if (!chunk_write_counted_bytes(writer, section->name,
                                   section->nameLength) ||
        !vssnap_wire_write_u32(writer, section->keyCount))
      return false;
    for (uint32_t ki = 0; ki < section->keyCount; ki++) {
      const VssnapFileIniKey *key = &section->keys[ki];
      if (!chunk_write_counted_bytes(writer, key->key, key->keyLength) ||
          !chunk_write_counted_bytes(writer, key->value, key->valueLength))
        return false;
    }
  }
  return true;
}

static bool file_write_state(VssnapWireWriter *writer,
                             const VssnapFileIniState *state) {
  if (!vssnap_wire_write_u8(writer, state->present) ||
      !vssnap_wire_write_u8(writer, state->dirty) ||
      !vssnap_wire_write_u8(writer, state->pathPresent) ||
      !chunk_write_counted_bytes(writer, state->path,
                                 state->pathPresent ? state->pathLength : 0))
    return false;
  return file_write_ini(writer, &state->ini);
}

bool vssnap_file_encode_wire(const VssnapFile *file, VssnapWireWriter *writer) {
  if (file == NULL || writer == NULL || writer->error ||
      vssnap_file_validate_wire_shape(file) != NULL) {
    if (writer != NULL)
      writer->error = true;
    return false;
  }
  if (!file_write_state(writer, &file->current) ||
      !file_write_state(writer, &file->cached) ||
      !vssnap_wire_write_u32(writer, 0))
    return false;
  return !writer->error;
}

static void file_free_ini(VssnapFileIni *ini) {
  if (ini->sections == NULL)
    return;
  for (uint32_t si = 0; si < ini->sectionCount; si++) {
    VssnapFileIniSection *section = &ini->sections[si];
    if (section->keys != NULL) {
      for (uint32_t ki = 0; ki < section->keyCount; ki++) {
        free(section->keys[ki].key);
        free(section->keys[ki].value);
      }
      free(section->keys);
    }
    free(section->name);
  }
  free(ini->sections);
  ini->sections = NULL;
}

static void file_free_state(VssnapFileIniState *state) {
  free(state->path);
  state->path = NULL;
  file_free_ini(&state->ini);
}

void vssnap_file_free(VssnapFile *file) {
  if (file == NULL)
    return;
  file_free_state(&file->current);
  file_free_state(&file->cached);
  free(file);
}

static bool file_read_ini(ChunkDecodeCtx *ctx, VssnapFileIni *ini) {
  if (!vssnap_wire_read_u32(&ctx->reader, &ini->sectionCount) ||
      !chunk_account_units(ctx, ini->sectionCount, 128))
    return false;
  if (ini->sectionCount != 0) {
    ini->sections = (VssnapFileIniSection *)chunk_calloc(
        ctx, ini->sectionCount, sizeof(*ini->sections));
    if (ini->sections == NULL)
      return false;
  }
  for (uint32_t si = 0; si < ini->sectionCount; si++) {
    VssnapFileIniSection *section = &ini->sections[si];
    if (!chunk_read_counted_string(ctx, &section->name, &section->nameLength) ||
        !vssnap_wire_read_u32(&ctx->reader, &section->keyCount) ||
        !chunk_account_units(ctx, section->keyCount, 128))
      return false;
    if (section->keyCount != 0) {
      section->keys = (VssnapFileIniKey *)chunk_calloc(ctx, section->keyCount,
                                                       sizeof(*section->keys));
      if (section->keys == NULL)
        return false;
    }
    for (uint32_t ki = 0; ki < section->keyCount; ki++) {
      if (!chunk_read_counted_string(ctx, &section->keys[ki].key,
                                     &section->keys[ki].keyLength) ||
          !chunk_read_counted_string(ctx, &section->keys[ki].value,
                                     &section->keys[ki].valueLength))
        return false;
    }
  }
  return true;
}

static bool file_read_state(ChunkDecodeCtx *ctx, VssnapFileIniState *state) {
  if (!vssnap_wire_read_u8(&ctx->reader, &state->present) ||
      !vssnap_wire_read_u8(&ctx->reader, &state->dirty) ||
      !vssnap_wire_read_u8(&ctx->reader, &state->pathPresent) ||
      !chunk_read_counted_string(ctx, &state->path, &state->pathLength))
    return false;
  return file_read_ini(ctx, &state->ini);
}

bool vssnap_file_decode_wire_ex(const uint8_t *bytes, size_t len,
                                VssnapFile **outFile, const char **outReason) {
  if (outReason != NULL)
    *outReason = NULL;
  if (outFile == NULL) {
    if (outReason != NULL)
      *outReason = "FILE decode output argument is null";
    return false;
  }
  if (bytes == NULL && len != 0) {
    if (outReason != NULL)
      *outReason = "FILE input bytes are null";
    return false;
  }
  *outFile = NULL;
  ChunkDecodeCtx ctx;
  chunk_decode_init(&ctx, bytes, len, VSSNAP_FILE_MAX_DECODE_MEMORY_BYTES);
  VssnapFile *file = (VssnapFile *)chunk_calloc(&ctx, 1, sizeof(VssnapFile));
  if (file == NULL) {
    if (outReason != NULL)
      *outReason = ctx.failureReason != NULL ? ctx.failureReason
                                             : "FILE decode allocation failed";
    return false;
  }
  uint32_t reserved0 = UINT32_MAX;
  bool ok = file_read_state(&ctx, &file->current) &&
            file_read_state(&ctx, &file->cached) &&
            vssnap_wire_read_u32(&ctx.reader, &reserved0) && reserved0 == 0 &&
            vssnap_wire_remaining(&ctx.reader) == 0 && !ctx.reader.error &&
            vssnap_file_validate_wire_shape(file) == NULL;
  if (!ok) {
    const char *shapeReason = vssnap_file_validate_wire_shape(file);
    const char *reason = ctx.failureReason;
    if (reason == NULL && ctx.reader.error)
      reason = "FILE wire payload truncated or malformed";
    if (reason == NULL && reserved0 != 0)
      reason = "FILE reserved0 is nonzero";
    if (reason == NULL && vssnap_wire_remaining(&ctx.reader) != 0)
      reason = "FILE trailing bytes";
    if (reason == NULL)
      reason = shapeReason != NULL ? shapeReason
                                   : "FILE decoded logical shape invalid";
    if (outReason != NULL)
      *outReason = reason;
    vssnap_file_free(file);
    return false;
  }
  *outFile = file;
  return true;
}

bool vssnap_file_decode_wire(const uint8_t *bytes, size_t len,
                             VssnapFile **outFile) {
  return vssnap_file_decode_wire_ex(bytes, len, outFile, NULL);
}

/* ===[ TIME codec ]=== */

const char *vssnap_time_validate_wire_shape(const VssnapTime *timeValue) {
  if (timeValue == NULL)
    return "TIME object is null";
  if (!chunk_finite_f64(timeValue->deltaTime))
    return "deltaTime is not finite";
  if (!chunk_finite_f64(timeValue->osTimeMs))
    return "osTimeMs is not finite";
  if (!chunk_finite_f64(timeValue->gameSpeedOverride))
    return "gameSpeedOverride is not finite";
  if (!chunk_finite_f64(timeValue->fps))
    return "fps is not finite";
  if (!chunk_finite_f64(timeValue->fpsReal))
    return "fpsReal is not finite";
  if (timeValue->randomIndex >= VSSNAP_TIME_RANDOM_STATE_COUNT)
    return "randomIndex outside 0..15";
  if (!chunk_bool(timeValue->randomizeEntropyEnabled))
    return "randomizeEntropyEnabled is not a bool";
  return NULL;
}

bool vssnap_time_encode_wire(const VssnapTime *timeValue,
                             VssnapWireWriter *writer) {
  if (timeValue == NULL || writer == NULL || writer->error ||
      vssnap_time_validate_wire_shape(timeValue) != NULL) {
    if (writer != NULL)
      writer->error = true;
    return false;
  }
  if (!vssnap_wire_write_f64(writer, timeValue->deltaTime) ||
      !vssnap_wire_write_f64(writer, timeValue->osTimeMs) ||
      !vssnap_wire_write_u64(writer, timeValue->sessionTimeNanos))
    return false;
  for (size_t i = 0; i < VSSNAP_TIME_RANDOM_STATE_COUNT; i++) {
    if (!vssnap_wire_write_u32(writer, timeValue->randomState[i]))
      return false;
  }
  if (!vssnap_wire_write_u32(writer, timeValue->randomIndex) ||
      !vssnap_wire_write_u32(writer, timeValue->initialRandomSeed) ||
      !vssnap_wire_write_u8(writer, timeValue->randomizeEntropyEnabled) ||
      !vssnap_wire_write_f64(writer, timeValue->gameSpeedOverride) ||
      !vssnap_wire_write_f64(writer, timeValue->fps) ||
      !vssnap_wire_write_f64(writer, timeValue->fpsReal) ||
      !vssnap_wire_write_u32(writer, 0))
    return false;
  return !writer->error;
}

void vssnap_time_free(VssnapTime *timeValue) { free(timeValue); }

bool vssnap_time_decode_wire_ex(const uint8_t *bytes, size_t len,
                                VssnapTime **outTime, const char **outReason) {
  if (outReason != NULL)
    *outReason = NULL;
  if (outTime == NULL) {
    if (outReason != NULL)
      *outReason = "TIME decode output argument is null";
    return false;
  }
  if (bytes == NULL && len != 0) {
    if (outReason != NULL)
      *outReason = "TIME input bytes are null";
    return false;
  }
  *outTime = NULL;
  VssnapWireReader reader;
  vssnap_wire_reader_init(&reader, bytes, len);
  VssnapTime *timeValue = (VssnapTime *)calloc(1, sizeof(VssnapTime));
  if (timeValue == NULL) {
    if (outReason != NULL)
      *outReason = "TIME decode allocation failed";
    return false;
  }
  uint32_t reserved0 = UINT32_MAX;
  bool ok = vssnap_wire_read_f64(&reader, &timeValue->deltaTime) &&
            vssnap_wire_read_f64(&reader, &timeValue->osTimeMs) &&
            vssnap_wire_read_u64(&reader, &timeValue->sessionTimeNanos);
  for (size_t i = 0; ok && i < VSSNAP_TIME_RANDOM_STATE_COUNT; i++) {
    ok = vssnap_wire_read_u32(&reader, &timeValue->randomState[i]);
  }
  ok = ok && vssnap_wire_read_u32(&reader, &timeValue->randomIndex) &&
       vssnap_wire_read_u32(&reader, &timeValue->initialRandomSeed) &&
       vssnap_wire_read_u8(&reader, &timeValue->randomizeEntropyEnabled) &&
       vssnap_wire_read_f64(&reader, &timeValue->gameSpeedOverride) &&
       vssnap_wire_read_f64(&reader, &timeValue->fps) &&
       vssnap_wire_read_f64(&reader, &timeValue->fpsReal) &&
       vssnap_wire_read_u32(&reader, &reserved0) && reserved0 == 0 &&
       vssnap_wire_remaining(&reader) == 0 && !reader.error &&
       vssnap_time_validate_wire_shape(timeValue) == NULL;
  if (!ok) {
    const char *shapeReason = vssnap_time_validate_wire_shape(timeValue);
    const char *reason = NULL;
    if (reader.error)
      reason = "TIME wire payload truncated or malformed";
    else if (reserved0 != 0)
      reason = "TIME reserved0 is nonzero";
    else if (vssnap_wire_remaining(&reader) != 0)
      reason = "TIME trailing bytes";
    else
      reason = shapeReason != NULL ? shapeReason
                                   : "TIME decoded logical shape invalid";
    if (outReason != NULL)
      *outReason = reason;
    free(timeValue);
    return false;
  }
  *outTime = timeValue;
  return true;
}

bool vssnap_time_decode_wire(const uint8_t *bytes, size_t len,
                             VssnapTime **outTime) {
  return vssnap_time_decode_wire_ex(bytes, len, outTime, NULL);
}

/* ===[ INPT codec ]=== */

const char *vssnap_inpt_validate_wire_shape(const VssnapInpt *input) {
  if (input == NULL)
    return "INPT object is null";
  if (!chunk_u8_array_bool_shape(input->keyboard.keyDown,
                                 VSSNAP_INPT_KEY_COUNT) ||
      !chunk_u8_array_bool_shape(input->keyboard.keyPressed,
                                 VSSNAP_INPT_KEY_COUNT) ||
      !chunk_u8_array_bool_shape(input->keyboard.keyReleased,
                                 VSSNAP_INPT_KEY_COUNT))
    return "keyboard bool array contains non-bool byte";
  if (input->keyboard.stringLength >= VSSNAP_INPT_KEYBOARD_STRING_CAP)
    return "keyboard string length outside cap";
  if (!chunk_string_shape(input->keyboard.string, input->keyboard.stringLength,
                          true))
    return "keyboard string invalid UTF-8/NUL";
  if (!chunk_u8_array_bool_shape(input->mouse.buttonDown,
                                 VSSNAP_INPT_MOUSE_BUTTON_COUNT) ||
      !chunk_u8_array_bool_shape(input->mouse.buttonPressed,
                                 VSSNAP_INPT_MOUSE_BUTTON_COUNT) ||
      !chunk_u8_array_bool_shape(input->mouse.buttonReleased,
                                 VSSNAP_INPT_MOUSE_BUTTON_COUNT) ||
      !chunk_bool(input->mouse.wheelUp) || !chunk_bool(input->mouse.wheelDown))
    return "mouse bool state contains non-bool byte";
  if (input->connectedCount < 0 ||
      input->connectedCount > (int32_t)VSSNAP_INPT_GAMEPAD_COUNT)
    return "gamepad connectedCount outside 0..16";
  for (size_t slot = 0; slot < VSSNAP_INPT_GAMEPAD_COUNT; slot++) {
    const VssnapInptGamepad *pad = &input->gamepads[slot];
    if (!chunk_bool(pad->connectedPrev) || !chunk_bool(pad->connected))
      return "gamepad connected flag non-bool";
    if (pad->descriptionLength >= VSSNAP_INPT_GAMEPAD_DESCRIPTION_CAP)
      return "gamepad description length outside cap";
    if (!chunk_string_shape(pad->description, pad->descriptionLength, true))
      return "gamepad description invalid UTF-8/NUL";
    if (pad->guidLength >= VSSNAP_INPT_GAMEPAD_GUID_CAP)
      return "gamepad guid length outside cap";
    if (!chunk_string_shape(pad->guid, pad->guidLength, true))
      return "gamepad guid invalid UTF-8/NUL";
    if (!chunk_u8_array_bool_shape(pad->buttonDownPrev,
                                   VSSNAP_INPT_GAMEPAD_BUTTON_COUNT) ||
        !chunk_u8_array_bool_shape(pad->buttonDown,
                                   VSSNAP_INPT_GAMEPAD_BUTTON_COUNT) ||
        !chunk_u8_array_bool_shape(pad->buttonPressed,
                                   VSSNAP_INPT_GAMEPAD_BUTTON_COUNT) ||
        !chunk_u8_array_bool_shape(pad->buttonReleased,
                                   VSSNAP_INPT_GAMEPAD_BUTTON_COUNT))
      return "gamepad bool array contains non-bool byte";
  }
  return NULL;
}

bool vssnap_inpt_encode_wire(const VssnapInpt *input,
                             VssnapWireWriter *writer) {
  if (input == NULL || writer == NULL || writer->error ||
      vssnap_inpt_validate_wire_shape(input) != NULL) {
    if (writer != NULL)
      writer->error = true;
    return false;
  }
  if (!chunk_write_u8_array(writer, input->keyboard.keyDown,
                            VSSNAP_INPT_KEY_COUNT) ||
      !chunk_write_u8_array(writer, input->keyboard.keyPressed,
                            VSSNAP_INPT_KEY_COUNT) ||
      !chunk_write_u8_array(writer, input->keyboard.keyReleased,
                            VSSNAP_INPT_KEY_COUNT))
    return false;
  for (size_t i = 0; i < VSSNAP_INPT_KEY_COUNT; i++) {
    if (!chunk_write_i32(writer, input->keyboard.keyMap[i]))
      return false;
  }
  if (!chunk_write_i32(writer, input->keyboard.lastKey) ||
      !chunk_write_i32(writer, input->keyboard.lastNonSaveStateKey) ||
      !vssnap_wire_write_bytes(writer, input->keyboard.lastChar, 2) ||
      !chunk_write_counted_bytes(writer, input->keyboard.string,
                                 input->keyboard.stringLength))
    return false;

  const double mouseDoubles[] = {
      input->mouse.screenX,     input->mouse.screenY, input->mouse.normalizedX,
      input->mouse.normalizedY, input->mouse.roomX,   input->mouse.roomY};
  for (size_t i = 0; i < sizeof(mouseDoubles) / sizeof(mouseDoubles[0]); i++) {
    if (!vssnap_wire_write_f64(writer, mouseDoubles[i]))
      return false;
  }
  if (!chunk_write_u8_array(writer, input->mouse.buttonDown,
                            VSSNAP_INPT_MOUSE_BUTTON_COUNT) ||
      !chunk_write_u8_array(writer, input->mouse.buttonPressed,
                            VSSNAP_INPT_MOUSE_BUTTON_COUNT) ||
      !chunk_write_u8_array(writer, input->mouse.buttonReleased,
                            VSSNAP_INPT_MOUSE_BUTTON_COUNT) ||
      !vssnap_wire_write_u8(writer, input->mouse.wheelUp) ||
      !vssnap_wire_write_u8(writer, input->mouse.wheelDown) ||
      !chunk_write_i32(writer, input->mouse.currentButton) ||
      !chunk_write_i32(writer, input->mouse.lastButton) ||
      !chunk_write_i32(writer, input->connectedCount))
    return false;

  for (size_t slot = 0; slot < VSSNAP_INPT_GAMEPAD_COUNT; slot++) {
    const VssnapInptGamepad *pad = &input->gamepads[slot];
    if (!vssnap_wire_write_u8(writer, pad->connectedPrev) ||
        !vssnap_wire_write_u8(writer, pad->connected) ||
        !chunk_write_i32(writer, pad->jid) ||
        !chunk_write_counted_bytes(writer, pad->description,
                                   pad->descriptionLength) ||
        !chunk_write_counted_bytes(writer, pad->guid, pad->guidLength) ||
        !chunk_write_u8_array(writer, pad->buttonDownPrev,
                              VSSNAP_INPT_GAMEPAD_BUTTON_COUNT) ||
        !chunk_write_u8_array(writer, pad->buttonDown,
                              VSSNAP_INPT_GAMEPAD_BUTTON_COUNT) ||
        !chunk_write_u8_array(writer, pad->buttonPressed,
                              VSSNAP_INPT_GAMEPAD_BUTTON_COUNT) ||
        !chunk_write_u8_array(writer, pad->buttonReleased,
                              VSSNAP_INPT_GAMEPAD_BUTTON_COUNT))
      return false;
    for (size_t i = 0; i < VSSNAP_INPT_GAMEPAD_BUTTON_COUNT; i++) {
      if (!vssnap_wire_write_f32(writer, pad->buttonValue[i]))
        return false;
    }
    for (size_t i = 0; i < VSSNAP_INPT_GAMEPAD_AXIS_COUNT; i++) {
      if (!vssnap_wire_write_f32(writer, pad->axisValue[i]))
        return false;
    }
    if (!vssnap_wire_write_f32(writer, pad->deadzone) ||
        !vssnap_wire_write_f32(writer, pad->triggerThreshold))
      return false;
  }
  if (!vssnap_wire_write_u32(writer, 0))
    return false;
  return !writer->error;
}

void vssnap_inpt_free(VssnapInpt *input) {
  if (input == NULL)
    return;
  free(input->keyboard.string);
  for (size_t slot = 0; slot < VSSNAP_INPT_GAMEPAD_COUNT; slot++) {
    free(input->gamepads[slot].description);
    free(input->gamepads[slot].guid);
  }
  free(input);
}

bool vssnap_inpt_decode_wire_ex(const uint8_t *bytes, size_t len,
                                VssnapInpt **outInput, const char **outReason) {
  if (outReason != NULL)
    *outReason = NULL;
  if (outInput == NULL) {
    if (outReason != NULL)
      *outReason = "INPT decode output argument is null";
    return false;
  }
  if (bytes == NULL && len != 0) {
    if (outReason != NULL)
      *outReason = "INPT input bytes are null";
    return false;
  }
  *outInput = NULL;
  VssnapWireReader reader;
  vssnap_wire_reader_init(&reader, bytes, len);
  VssnapInpt *input = (VssnapInpt *)calloc(1, sizeof(VssnapInpt));
  if (input == NULL) {
    if (outReason != NULL)
      *outReason = "INPT decode allocation failed";
    return false;
  }
  bool ok = chunk_read_u8_array(&reader, input->keyboard.keyDown,
                                VSSNAP_INPT_KEY_COUNT) &&
            chunk_read_u8_array(&reader, input->keyboard.keyPressed,
                                VSSNAP_INPT_KEY_COUNT) &&
            chunk_read_u8_array(&reader, input->keyboard.keyReleased,
                                VSSNAP_INPT_KEY_COUNT);
  for (size_t i = 0; ok && i < VSSNAP_INPT_KEY_COUNT; i++) {
    uint32_t raw = 0;
    ok = vssnap_wire_read_u32(&reader, &raw);
    input->keyboard.keyMap[i] = (int32_t)raw;
  }
  uint32_t raw = 0;
  ok = ok && vssnap_wire_read_u32(&reader, &raw);
  input->keyboard.lastKey = (int32_t)raw;
  ok = ok && vssnap_wire_read_u32(&reader, &raw);
  input->keyboard.lastNonSaveStateKey = (int32_t)raw;
  ok = ok && vssnap_wire_read_bytes(&reader, input->keyboard.lastChar, 2) &&
       vssnap_wire_read_u32(&reader, &input->keyboard.stringLength);
  if (ok && input->keyboard.stringLength < VSSNAP_INPT_KEYBOARD_STRING_CAP) {
    input->keyboard.string =
        (char *)calloc((size_t)input->keyboard.stringLength + 1u, 1);
    ok = input->keyboard.string != NULL &&
         vssnap_wire_read_bytes(&reader, input->keyboard.string,
                                input->keyboard.stringLength);
  } else if (ok) {
    ok = false;
  }

  double *mouseDoubles[] = {
      &input->mouse.screenX,     &input->mouse.screenY,
      &input->mouse.normalizedX, &input->mouse.normalizedY,
      &input->mouse.roomX,       &input->mouse.roomY};
  for (size_t i = 0; ok && i < sizeof(mouseDoubles) / sizeof(mouseDoubles[0]);
       i++) {
    ok = vssnap_wire_read_f64(&reader, mouseDoubles[i]);
  }
  ok = ok &&
       chunk_read_u8_array(&reader, input->mouse.buttonDown,
                           VSSNAP_INPT_MOUSE_BUTTON_COUNT) &&
       chunk_read_u8_array(&reader, input->mouse.buttonPressed,
                           VSSNAP_INPT_MOUSE_BUTTON_COUNT) &&
       chunk_read_u8_array(&reader, input->mouse.buttonReleased,
                           VSSNAP_INPT_MOUSE_BUTTON_COUNT) &&
       vssnap_wire_read_u8(&reader, &input->mouse.wheelUp) &&
       vssnap_wire_read_u8(&reader, &input->mouse.wheelDown) &&
       vssnap_wire_read_u32(&reader, &raw);
  input->mouse.currentButton = (int32_t)raw;
  ok = ok && vssnap_wire_read_u32(&reader, &raw);
  input->mouse.lastButton = (int32_t)raw;
  ok = ok && vssnap_wire_read_u32(&reader, &raw);
  input->connectedCount = (int32_t)raw;

  for (size_t slot = 0; ok && slot < VSSNAP_INPT_GAMEPAD_COUNT; slot++) {
    VssnapInptGamepad *pad = &input->gamepads[slot];
    ok = vssnap_wire_read_u8(&reader, &pad->connectedPrev) &&
         vssnap_wire_read_u8(&reader, &pad->connected) &&
         vssnap_wire_read_u32(&reader, &raw);
    pad->jid = (int32_t)raw;
    ok = ok && vssnap_wire_read_u32(&reader, &pad->descriptionLength);
    if (ok && pad->descriptionLength < VSSNAP_INPT_GAMEPAD_DESCRIPTION_CAP) {
      pad->description = (char *)calloc((size_t)pad->descriptionLength + 1u, 1);
      ok = pad->description != NULL &&
           vssnap_wire_read_bytes(&reader, pad->description,
                                  pad->descriptionLength);
    } else if (ok) {
      ok = false;
    }
    ok = ok && vssnap_wire_read_u32(&reader, &pad->guidLength);
    if (ok && pad->guidLength < VSSNAP_INPT_GAMEPAD_GUID_CAP) {
      pad->guid = (char *)calloc((size_t)pad->guidLength + 1u, 1);
      ok = pad->guid != NULL &&
           vssnap_wire_read_bytes(&reader, pad->guid, pad->guidLength);
    } else if (ok) {
      ok = false;
    }
    ok = ok &&
         chunk_read_u8_array(&reader, pad->buttonDownPrev,
                             VSSNAP_INPT_GAMEPAD_BUTTON_COUNT) &&
         chunk_read_u8_array(&reader, pad->buttonDown,
                             VSSNAP_INPT_GAMEPAD_BUTTON_COUNT) &&
         chunk_read_u8_array(&reader, pad->buttonPressed,
                             VSSNAP_INPT_GAMEPAD_BUTTON_COUNT) &&
         chunk_read_u8_array(&reader, pad->buttonReleased,
                             VSSNAP_INPT_GAMEPAD_BUTTON_COUNT);
    for (size_t i = 0; ok && i < VSSNAP_INPT_GAMEPAD_BUTTON_COUNT; i++) {
      ok = vssnap_wire_read_f32(&reader, &pad->buttonValue[i]);
    }
    for (size_t i = 0; ok && i < VSSNAP_INPT_GAMEPAD_AXIS_COUNT; i++) {
      ok = vssnap_wire_read_f32(&reader, &pad->axisValue[i]);
    }
    ok = ok && vssnap_wire_read_f32(&reader, &pad->deadzone) &&
         vssnap_wire_read_f32(&reader, &pad->triggerThreshold);
  }
  uint32_t reserved0 = UINT32_MAX;
  ok = ok && vssnap_wire_read_u32(&reader, &reserved0) && reserved0 == 0 &&
       vssnap_wire_remaining(&reader) == 0 && !reader.error &&
       vssnap_inpt_validate_wire_shape(input) == NULL;
  if (!ok) {
    const char *shapeReason = vssnap_inpt_validate_wire_shape(input);
    const char *reason = NULL;
    if (reader.error)
      reason = "INPT wire payload truncated or malformed";
    else if (reserved0 != 0)
      reason = "INPT reserved0 is nonzero";
    else if (vssnap_wire_remaining(&reader) != 0)
      reason = "INPT trailing bytes";
    else
      reason = shapeReason != NULL ? shapeReason
                                   : "INPT decoded logical shape invalid";
    if (outReason != NULL)
      *outReason = reason;
    vssnap_inpt_free(input);
    return false;
  }
  *outInput = input;
  return true;
}

bool vssnap_inpt_decode_wire(const uint8_t *bytes, size_t len,
                             VssnapInpt **outInput) {
  return vssnap_inpt_decode_wire_ex(bytes, len, outInput, NULL);
}

/* ===[ ROOM codec ]=== */

#define ROOM_ELEMENT_BACKGROUND 1u
#define ROOM_ELEMENT_INSTANCE 2u
#define ROOM_ELEMENT_SPRITE 4u
#define ROOM_ELEMENT_TILEMAP 5u
#define ROOM_ELEMENT_TILE 7u

static bool room_write_i32(VssnapWireWriter *writer, int32_t value) {
  return chunk_write_i32(writer, value);
}

static bool room_read_i32(VssnapWireReader *reader, int32_t *out) {
  uint32_t raw = 0;
  if (!vssnap_wire_read_u32(reader, &raw))
    return false;
  *out = (int32_t)raw;
  return true;
}

static bool room_write_rebind(VssnapWireWriter *writer,
                              const VssnapRoomRebind *rebind) {
  return vssnap_wire_write_u8(writer, rebind->present) &&
         room_write_i32(writer, rebind->roomIndex) &&
         vssnap_wire_write_u32(writer, rebind->layerId) &&
         vssnap_wire_write_u32(writer, rebind->elementIndex);
}

static bool room_read_rebind(VssnapWireReader *reader,
                             VssnapRoomRebind *rebind) {
  return vssnap_wire_read_u8(reader, &rebind->present) &&
         room_read_i32(reader, &rebind->roomIndex) &&
         vssnap_wire_read_u32(reader, &rebind->layerId) &&
         vssnap_wire_read_u32(reader, &rebind->elementIndex);
}

static const char *room_rebind_shape(const VssnapRoomRebind *rebind) {
  if (!chunk_bool(rebind->present))
    return "rebind present is not a bool";
  if (!rebind->present) {
    if (rebind->roomIndex != 0 || rebind->layerId != 0 ||
        rebind->elementIndex != 0) {
      return "absent rebind key payload is nonzero";
    }
  } else if (rebind->roomIndex < 0) {
    return "rebind roomIndex is negative";
  }
  return NULL;
}

static const char *room_view_shape(const VssnapRoomView *view) {
  if (!chunk_bool(view->enabled))
    return "view enabled is not a bool";
  return NULL;
}

static const char *room_camera_shape(const VssnapRoomCamera *camera) {
  if (!chunk_bool(camera->allocated))
    return "camera allocated is not a bool";
  if (!chunk_finite_f64(camera->viewX))
    return "camera viewX is not finite";
  if (!chunk_finite_f64(camera->viewY))
    return "camera viewY is not finite";
  if (!chunk_finite_f64(camera->viewAngle))
    return "camera viewAngle is not finite";
  for (int i = 0; i < 16; i++) {
    if (!chunk_finite_f64(camera->viewMatrix[i]))
      return "camera viewMatrix entry is not finite";
  }
  for (int i = 0; i < 16; i++) {
    if (!chunk_finite_f64(camera->projectionMatrix[i]))
      return "camera projectionMatrix entry is not finite";
  }
  return NULL;
}

static const char *
room_background_shape(const VssnapRoomBackground *background) {
  if (!chunk_bool(background->visible) || !chunk_bool(background->foreground) ||
      !chunk_bool(background->tileX) || !chunk_bool(background->tileY) ||
      !chunk_bool(background->stretch))
    return "background bool shape malformed";
  if (!chunk_finite_f64(background->x))
    return "background x is not finite";
  if (!chunk_finite_f64(background->y))
    return "background y is not finite";
  if (!chunk_finite_f64(background->speedX))
    return "background speedX is not finite";
  if (!chunk_finite_f64(background->speedY))
    return "background speedY is not finite";
  if (!chunk_finite_f64(background->xScale))
    return "background xScale is not finite";
  if (!chunk_finite_f64(background->yScale))
    return "background yScale is not finite";
  if (!chunk_finite_f64(background->alpha))
    return "background alpha is not finite";
  return NULL;
}

static const char *
room_background_element_shape(const VssnapRoomBackgroundElement *element) {
  if (!chunk_bool(element->visible) || !chunk_bool(element->hTiled) ||
      !chunk_bool(element->vTiled) || !chunk_bool(element->stretch)) {
    return "background element bool shape malformed";
  }
  if (!chunk_finite_f64(element->xScale))
    return "background element xScale is not finite";
  if (!chunk_finite_f64(element->yScale))
    return "background element yScale is not finite";
  if (!chunk_finite_f64(element->alpha))
    return "background element alpha is not finite";
  if (!chunk_finite_f64(element->xOffset))
    return "background element xOffset is not finite";
  if (!chunk_finite_f64(element->yOffset))
    return "background element yOffset is not finite";
  return NULL;
}

static const char *room_tile_layers_shape(const VssnapRoomTileLayer *layers,
                                          uint32_t count) {
  for (uint32_t i = 1; i < count; i++) {
    if (layers[i - 1].depth >= layers[i].depth)
      return "tileLayerMap not ascending-depth canonical order";
  }
  for (uint32_t i = 0; i < count; i++) {
    if (!chunk_bool(layers[i].visible))
      return "tileLayer visible is not a bool";
    if (!chunk_finite_f64(layers[i].offsetX))
      return "tileLayer offsetX is not finite";
    if (!chunk_finite_f64(layers[i].offsetY))
      return "tileLayer offsetY is not finite";
  }
  return NULL;
}

static const char *room_tile_shape(const VssnapRoomTile *tile) {
  if (!chunk_bool(tile->useSpriteDefinition))
    return "tile useSpriteDefinition is not a bool";
  if (!chunk_finite_f64(tile->scaleX))
    return "tile scaleX is not finite";
  if (!chunk_finite_f64(tile->scaleY))
    return "tile scaleY is not finite";
  if (!chunk_finite_f64(tile->alpha))
    return "tile alpha is not finite";
  return NULL;
}

static const char *
room_sprite_element_shape(const VssnapRoomSpriteElement *sprite) {
  if (!chunk_finite_f64(sprite->scaleX))
    return "sprite element scaleX is not finite";
  if (!chunk_finite_f64(sprite->scaleY))
    return "sprite element scaleY is not finite";
  if (!chunk_finite_f64(sprite->animationSpeed))
    return "sprite element animationSpeed is not finite";
  if (!chunk_finite_f64(sprite->frameIndex))
    return "sprite element frameIndex is not finite";
  if (!chunk_finite_f64(sprite->rotation))
    return "sprite element rotation is not finite";
  return NULL;
}

static const char *room_element_shape(const VssnapRoomElement *element) {
  if (!chunk_bool(element->visible))
    return "element visible is not a bool";
  if (!chunk_bool(element->backgroundPresent))
    return "element backgroundPresent is not a bool";
  if (!chunk_bool(element->spritePresent))
    return "element spritePresent is not a bool";
  if (!chunk_bool(element->tilePresent))
    return "element tilePresent is not a bool";
  if (!chunk_bool(element->tilemapPresent))
    return "element tilemapPresent is not a bool";
  if (!chunk_bool(element->instanceLive))
    return "element instanceLive is not a bool";
  if (!chunk_finite_f64(element->alpha))
    return "element alpha is not finite";
  bool isBackground = element->type == ROOM_ELEMENT_BACKGROUND;
  bool isInstance = element->type == ROOM_ELEMENT_INSTANCE;
  bool isSprite = element->type == ROOM_ELEMENT_SPRITE;
  bool isTilemap = element->type == ROOM_ELEMENT_TILEMAP;
  bool isTile = element->type == ROOM_ELEMENT_TILE;
  if (!isBackground && !isInstance && !isSprite && !isTilemap && !isTile)
    return "element type is not a valid layerelementtype";
  if (element->backgroundPresent != (uint8_t)isBackground ||
      element->spritePresent != (uint8_t)isSprite ||
      element->tilePresent != (uint8_t)isTile ||
      element->tilemapPresent != (uint8_t)isTilemap)
    return "element present flags do not match its type";
  if (!isInstance && (element->instanceId != 0 || element->instanceLive != 0))
    return "non-instance element carries instance payload";
  if (element->tileProvenance >
      VSSNAP_ROOM_TILE_PROVENANCE_OWNED_PERSISTED_PARSED) {
    return "tile provenance is not a valid tri-state";
  }
  if (!isTile &&
      element->tileProvenance != VSSNAP_ROOM_TILE_PROVENANCE_BORROWED_PARSED) {
    return "non-tile element carries nonzero tile provenance";
  }
  if (isBackground) {
    const char *invalid = room_background_element_shape(&element->background);
    if (invalid != NULL)
      return invalid;
  }
  if (isSprite) {
    if (element->sprite.nameKind != VSSNAP_ROOM_SPRITE_NAME_NULL &&
        element->sprite.nameKind != VSSNAP_ROOM_SPRITE_NAME_BORROWED)
      return "sprite name kind is not valid";
    if (element->sprite.nameKind == VSSNAP_ROOM_SPRITE_NAME_NULL) {
      if (element->sprite.nameRebind.present != 0)
        return "null-named sprite carries a rebind key";
    } else if (element->sprite.nameRebind.present != 1) {
      return "borrowed-named sprite is missing its rebind key";
    }
    const char *invalid = room_rebind_shape(&element->sprite.nameRebind);
    if (invalid != NULL)
      return invalid;
    invalid = room_sprite_element_shape(&element->sprite);
    if (invalid != NULL)
      return invalid;
  }
  if (isTile) {
    const char *invalid = room_tile_shape(&element->tile);
    if (invalid != NULL)
      return invalid;
    invalid = room_rebind_shape(&element->tileRebind);
    if (invalid != NULL)
      return invalid;
    if (element->tileProvenance ==
        VSSNAP_ROOM_TILE_PROVENANCE_BORROWED_PARSED) {
      if (element->tileRebind.present != 1)
        return "borrowed tile element is missing its rebind key";
    } else if (element->tileRebind.present != 0) {
      return "owned tile element carries a rebind key";
    }
  }
  if (isTilemap) {
    const char *invalid = room_rebind_shape(&element->tilemap.rebind);
    if (invalid != NULL)
      return invalid;
    if (element->tilemap.rebind.present != 1)
      return "tilemap element is missing its rebind key";
    // Zero dimensions are legitimate when consistent: an empty authored tile
    // layer (no tileset) serializes as tilesX/tilesY zero with zero cells and
    // a null payload. Consistency is dimensional agreement, not nonzero size.
    uint64_t expected =
        (uint64_t)element->tilemap.tilesX * (uint64_t)element->tilemap.tilesY;
    if (element->tilemap.cellCount != expected)
      return "tilemap cellCount does not match dimensions";
    if (expected != 0 && element->tilemap.tileData == NULL)
      return "tilemap tileData is null";
  }
  return NULL;
}

static const char *
room_runtime_layer_shape(const VssnapRoomRuntimeLayer *layer) {
  if (!chunk_bool(layer->automaticDepth) || !chunk_bool(layer->visible) ||
      !chunk_bool(layer->dynamic)) {
    return "runtime layer bool shape malformed";
  }
  if (!chunk_finite_f64(layer->xOffset))
    return "runtime layer xOffset is not finite";
  if (!chunk_finite_f64(layer->yOffset))
    return "runtime layer yOffset is not finite";
  if (!chunk_finite_f64(layer->hSpeed))
    return "runtime layer hSpeed is not finite";
  if (!chunk_finite_f64(layer->vSpeed))
    return "runtime layer vSpeed is not finite";
  if (!chunk_string_shape(layer->dynamicName, layer->dynamicNameLength, true))
    return "runtime layer dynamicName shape malformed";
  if (layer->elementCount != 0 && layer->elements == NULL)
    return "runtime layer elements count/pointer mismatch";
  for (uint32_t i = 0; i < layer->elementCount; i++) {
    const char *invalid = room_element_shape(&layer->elements[i]);
    if (invalid != NULL)
      return invalid;
  }
  return NULL;
}

static const char *room_saved_state_shape(const VssnapRoomSavedState *state) {
  if (!chunk_bool(state->drawBackgroundColor) ||
      !chunk_bool(state->viewsEnabled))
    return "saved room bool shape malformed";
  const char *invalid =
      room_tile_layers_shape(state->tileLayers, state->tileLayerCount);
  if (invalid != NULL)
    return invalid;
  if ((state->tileLayerCount != 0) != (state->tileLayers != NULL))
    return "saved room tileLayers count/pointer mismatch";
  if ((state->runtimeLayerCount != 0) != (state->runtimeLayers != NULL))
    return "saved room runtimeLayers count/pointer mismatch";
  if ((state->instanceCount != 0) != (state->instances != NULL))
    return "saved room instances count/pointer mismatch";
  for (uint32_t i = 0; i < state->runtimeLayerCount; i++) {
    invalid = room_runtime_layer_shape(&state->runtimeLayers[i]);
    if (invalid != NULL)
      return invalid;
  }
  for (uint32_t i = 0; i < state->instanceCount; i++) {
    if (state->instances[i].kind != VSSNAP_GRAPH_REF_INSTANCE)
      return "saved room instance ref is not an INSTANCE ref";
  }
  for (size_t i = 0; i < VSSNAP_ROOM_VIEW_COUNT; i++) {
    invalid = room_view_shape(&state->views[i]);
    if (invalid != NULL)
      return invalid;
  }
  for (size_t i = 0; i < VSSNAP_ROOM_BACKGROUND_COUNT; i++) {
    invalid = room_background_shape(&state->backgrounds[i]);
    if (invalid != NULL)
      return invalid;
  }
  for (size_t i = 0; i < VSSNAP_ROOM_DEFAULT_CAMERA_COUNT; i++) {
    invalid = room_camera_shape(&state->defaultCameras[i]);
    if (invalid != NULL)
      return invalid;
  }
  return NULL;
}

const char *vssnap_room_validate_wire_shape(const VssnapRoom *room) {
  if (room == NULL)
    return "ROOM object is null";
  if (!chunk_bool(room->drawBackgroundColor) || !chunk_bool(room->viewsEnabled))
    return "ROOM bool scalar malformed";
  if ((room->tileLayerCount != 0) != (room->tileLayers != NULL))
    return "tileLayers count/pointer mismatch";
  if ((room->runtimeLayerCount != 0) != (room->runtimeLayers != NULL))
    return "runtimeLayers count/pointer mismatch";
  if ((room->savedRoomCount != 0) != (room->savedRooms != NULL))
    return "savedRooms count/pointer mismatch";
  const char *invalid =
      room_tile_layers_shape(room->tileLayers, room->tileLayerCount);
  if (invalid != NULL)
    return invalid;
  for (uint32_t i = 0; i < room->runtimeLayerCount; i++) {
    invalid = room_runtime_layer_shape(&room->runtimeLayers[i]);
    if (invalid != NULL)
      return invalid;
  }
  for (size_t i = 0; i < VSSNAP_ROOM_VIEW_COUNT; i++) {
    invalid = room_view_shape(&room->views[i]);
    if (invalid != NULL)
      return invalid;
  }
  for (size_t i = 0; i < VSSNAP_ROOM_BACKGROUND_COUNT; i++) {
    invalid = room_background_shape(&room->backgrounds[i]);
    if (invalid != NULL)
      return invalid;
  }
  for (size_t i = 0; i < VSSNAP_ROOM_DEFAULT_CAMERA_COUNT; i++) {
    invalid = room_camera_shape(&room->defaultCameras[i]);
    if (invalid != NULL)
      return invalid;
  }
  for (size_t i = 0; i < VSSNAP_ROOM_USER_CAMERA_COUNT; i++) {
    invalid = room_camera_shape(&room->userCameras[i]);
    if (invalid != NULL)
      return invalid;
  }
  invalid = room_camera_shape(&room->surfaceCamera);
  if (invalid != NULL)
    return invalid;
  invalid = room_camera_shape(&room->guiCamera);
  if (invalid != NULL)
    return invalid;
  for (uint32_t i = 0; i < room->savedRoomCount; i++) {
    invalid = room_saved_state_shape(&room->savedRooms[i]);
    if (invalid != NULL)
      return invalid;
    if (i != 0 &&
        room->savedRooms[i - 1].roomIndex >= room->savedRooms[i].roomIndex)
      return "savedRooms not ascending roomIndex canonical order";
  }
  return NULL;
}

static bool room_write_view(VssnapWireWriter *writer,
                            const VssnapRoomView *view) {
  return vssnap_wire_write_u8(writer, view->enabled) &&
         room_write_i32(writer, view->portX) &&
         room_write_i32(writer, view->portY) &&
         room_write_i32(writer, view->portWidth) &&
         room_write_i32(writer, view->portHeight) &&
         room_write_i32(writer, view->cameraId) &&
         room_write_i32(writer, view->surfaceId);
}

static bool room_read_view(VssnapWireReader *reader, VssnapRoomView *view) {
  return vssnap_wire_read_u8(reader, &view->enabled) &&
         room_read_i32(reader, &view->portX) &&
         room_read_i32(reader, &view->portY) &&
         room_read_i32(reader, &view->portWidth) &&
         room_read_i32(reader, &view->portHeight) &&
         room_read_i32(reader, &view->cameraId) &&
         room_read_i32(reader, &view->surfaceId);
}

static bool room_write_camera(VssnapWireWriter *writer,
                              const VssnapRoomCamera *camera) {
  if (!vssnap_wire_write_u8(writer, camera->allocated) ||
      !vssnap_wire_write_f32(writer, camera->viewX) ||
      !vssnap_wire_write_f32(writer, camera->viewY) ||
      !room_write_i32(writer, camera->viewWidth) ||
      !room_write_i32(writer, camera->viewHeight) ||
      !vssnap_wire_write_u32(writer, camera->borderX) ||
      !vssnap_wire_write_u32(writer, camera->borderY) ||
      !room_write_i32(writer, camera->speedX) ||
      !room_write_i32(writer, camera->speedY) ||
      !room_write_i32(writer, camera->objectId) ||
      !vssnap_wire_write_f32(writer, camera->viewAngle))
    return false;
  for (size_t i = 0; i < 16; i++) {
    if (!vssnap_wire_write_f32(writer, camera->viewMatrix[i]))
      return false;
  }
  for (size_t i = 0; i < 16; i++) {
    if (!vssnap_wire_write_f32(writer, camera->projectionMatrix[i]))
      return false;
  }
  return true;
}

static bool room_read_camera(VssnapWireReader *reader,
                             VssnapRoomCamera *camera) {
  if (!vssnap_wire_read_u8(reader, &camera->allocated) ||
      !vssnap_wire_read_f32(reader, &camera->viewX) ||
      !vssnap_wire_read_f32(reader, &camera->viewY) ||
      !room_read_i32(reader, &camera->viewWidth) ||
      !room_read_i32(reader, &camera->viewHeight) ||
      !vssnap_wire_read_u32(reader, &camera->borderX) ||
      !vssnap_wire_read_u32(reader, &camera->borderY) ||
      !room_read_i32(reader, &camera->speedX) ||
      !room_read_i32(reader, &camera->speedY) ||
      !room_read_i32(reader, &camera->objectId) ||
      !vssnap_wire_read_f32(reader, &camera->viewAngle))
    return false;
  for (size_t i = 0; i < 16; i++) {
    if (!vssnap_wire_read_f32(reader, &camera->viewMatrix[i]))
      return false;
  }
  for (size_t i = 0; i < 16; i++) {
    if (!vssnap_wire_read_f32(reader, &camera->projectionMatrix[i]))
      return false;
  }
  return true;
}

static bool room_write_background(VssnapWireWriter *writer,
                                  const VssnapRoomBackground *background) {
  return vssnap_wire_write_u8(writer, background->visible) &&
         vssnap_wire_write_u8(writer, background->foreground) &&
         room_write_i32(writer, background->backgroundIndex) &&
         vssnap_wire_write_f32(writer, background->x) &&
         vssnap_wire_write_f32(writer, background->y) &&
         vssnap_wire_write_u8(writer, background->tileX) &&
         vssnap_wire_write_u8(writer, background->tileY) &&
         vssnap_wire_write_f32(writer, background->speedX) &&
         vssnap_wire_write_f32(writer, background->speedY) &&
         vssnap_wire_write_f32(writer, background->xScale) &&
         vssnap_wire_write_f32(writer, background->yScale) &&
         vssnap_wire_write_u8(writer, background->stretch) &&
         vssnap_wire_write_f32(writer, background->alpha);
}

static bool room_read_background(VssnapWireReader *reader,
                                 VssnapRoomBackground *background) {
  return vssnap_wire_read_u8(reader, &background->visible) &&
         vssnap_wire_read_u8(reader, &background->foreground) &&
         room_read_i32(reader, &background->backgroundIndex) &&
         vssnap_wire_read_f32(reader, &background->x) &&
         vssnap_wire_read_f32(reader, &background->y) &&
         vssnap_wire_read_u8(reader, &background->tileX) &&
         vssnap_wire_read_u8(reader, &background->tileY) &&
         vssnap_wire_read_f32(reader, &background->speedX) &&
         vssnap_wire_read_f32(reader, &background->speedY) &&
         vssnap_wire_read_f32(reader, &background->xScale) &&
         vssnap_wire_read_f32(reader, &background->yScale) &&
         vssnap_wire_read_u8(reader, &background->stretch) &&
         vssnap_wire_read_f32(reader, &background->alpha);
}

static bool room_write_tile_layer(VssnapWireWriter *writer,
                                  const VssnapRoomTileLayer *layer) {
  return room_write_i32(writer, layer->depth) &&
         vssnap_wire_write_u8(writer, layer->visible) &&
         vssnap_wire_write_f32(writer, layer->offsetX) &&
         vssnap_wire_write_f32(writer, layer->offsetY);
}

static bool room_read_tile_layer(VssnapWireReader *reader,
                                 VssnapRoomTileLayer *layer) {
  return room_read_i32(reader, &layer->depth) &&
         vssnap_wire_read_u8(reader, &layer->visible) &&
         vssnap_wire_read_f32(reader, &layer->offsetX) &&
         vssnap_wire_read_f32(reader, &layer->offsetY);
}

static bool room_write_tile(VssnapWireWriter *writer,
                            const VssnapRoomTile *tile) {
  return room_write_i32(writer, tile->x) && room_write_i32(writer, tile->y) &&
         vssnap_wire_write_u8(writer, tile->useSpriteDefinition) &&
         room_write_i32(writer, tile->backgroundDefinition) &&
         room_write_i32(writer, tile->sourceX) &&
         room_write_i32(writer, tile->sourceY) &&
         vssnap_wire_write_u32(writer, tile->width) &&
         vssnap_wire_write_u32(writer, tile->height) &&
         room_write_i32(writer, tile->tileDepth) &&
         vssnap_wire_write_u32(writer, tile->instanceID) &&
         vssnap_wire_write_f32(writer, tile->scaleX) &&
         vssnap_wire_write_f32(writer, tile->scaleY) &&
         vssnap_wire_write_u32(writer, tile->color) &&
         vssnap_wire_write_f32(writer, tile->alpha);
}

static bool room_read_tile(VssnapWireReader *reader, VssnapRoomTile *tile) {
  return room_read_i32(reader, &tile->x) && room_read_i32(reader, &tile->y) &&
         vssnap_wire_read_u8(reader, &tile->useSpriteDefinition) &&
         room_read_i32(reader, &tile->backgroundDefinition) &&
         room_read_i32(reader, &tile->sourceX) &&
         room_read_i32(reader, &tile->sourceY) &&
         vssnap_wire_read_u32(reader, &tile->width) &&
         vssnap_wire_read_u32(reader, &tile->height) &&
         room_read_i32(reader, &tile->tileDepth) &&
         vssnap_wire_read_u32(reader, &tile->instanceID) &&
         vssnap_wire_read_f32(reader, &tile->scaleX) &&
         vssnap_wire_read_f32(reader, &tile->scaleY) &&
         vssnap_wire_read_u32(reader, &tile->color) &&
         vssnap_wire_read_f32(reader, &tile->alpha);
}

static bool
room_write_background_element(VssnapWireWriter *writer,
                              const VssnapRoomBackgroundElement *element) {
  return room_write_i32(writer, element->spriteIndex) &&
         vssnap_wire_write_u8(writer, element->visible) &&
         vssnap_wire_write_u8(writer, element->hTiled) &&
         vssnap_wire_write_u8(writer, element->vTiled) &&
         vssnap_wire_write_u8(writer, element->stretch) &&
         vssnap_wire_write_f32(writer, element->xScale) &&
         vssnap_wire_write_f32(writer, element->yScale) &&
         vssnap_wire_write_u32(writer, element->blend) &&
         vssnap_wire_write_f32(writer, element->alpha) &&
         vssnap_wire_write_f32(writer, element->xOffset) &&
         vssnap_wire_write_f32(writer, element->yOffset) &&
         room_write_i32(writer, element->imageIndex);
}

static bool room_read_background_element(VssnapWireReader *reader,
                                         VssnapRoomBackgroundElement *element) {
  return room_read_i32(reader, &element->spriteIndex) &&
         vssnap_wire_read_u8(reader, &element->visible) &&
         vssnap_wire_read_u8(reader, &element->hTiled) &&
         vssnap_wire_read_u8(reader, &element->vTiled) &&
         vssnap_wire_read_u8(reader, &element->stretch) &&
         vssnap_wire_read_f32(reader, &element->xScale) &&
         vssnap_wire_read_f32(reader, &element->yScale) &&
         vssnap_wire_read_u32(reader, &element->blend) &&
         vssnap_wire_read_f32(reader, &element->alpha) &&
         vssnap_wire_read_f32(reader, &element->xOffset) &&
         vssnap_wire_read_f32(reader, &element->yOffset) &&
         room_read_i32(reader, &element->imageIndex);
}

static bool room_write_sprite_element(VssnapWireWriter *writer,
                                      const VssnapRoomSpriteElement *sprite) {
  return vssnap_wire_write_u8(writer, sprite->nameKind) &&
         room_write_rebind(writer, &sprite->nameRebind) &&
         room_write_i32(writer, sprite->spriteIndex) &&
         room_write_i32(writer, sprite->x) &&
         room_write_i32(writer, sprite->y) &&
         vssnap_wire_write_f32(writer, sprite->scaleX) &&
         vssnap_wire_write_f32(writer, sprite->scaleY) &&
         vssnap_wire_write_u32(writer, sprite->color) &&
         vssnap_wire_write_f32(writer, sprite->animationSpeed) &&
         vssnap_wire_write_u32(writer, sprite->animationSpeedType) &&
         vssnap_wire_write_f32(writer, sprite->frameIndex) &&
         vssnap_wire_write_f32(writer, sprite->rotation);
}

static bool room_read_sprite_element(VssnapWireReader *reader,
                                     VssnapRoomSpriteElement *sprite) {
  return vssnap_wire_read_u8(reader, &sprite->nameKind) &&
         room_read_rebind(reader, &sprite->nameRebind) &&
         room_read_i32(reader, &sprite->spriteIndex) &&
         room_read_i32(reader, &sprite->x) &&
         room_read_i32(reader, &sprite->y) &&
         vssnap_wire_read_f32(reader, &sprite->scaleX) &&
         vssnap_wire_read_f32(reader, &sprite->scaleY) &&
         vssnap_wire_read_u32(reader, &sprite->color) &&
         vssnap_wire_read_f32(reader, &sprite->animationSpeed) &&
         vssnap_wire_read_u32(reader, &sprite->animationSpeedType) &&
         vssnap_wire_read_f32(reader, &sprite->frameIndex) &&
         vssnap_wire_read_f32(reader, &sprite->rotation);
}

static bool room_write_tilemap(VssnapWireWriter *writer,
                               const VssnapRoomTilemapData *tilemap) {
  if (!room_write_rebind(writer, &tilemap->rebind) ||
      !room_write_i32(writer, tilemap->backgroundIndex) ||
      !vssnap_wire_write_u32(writer, tilemap->tilesX) ||
      !vssnap_wire_write_u32(writer, tilemap->tilesY) ||
      !vssnap_wire_write_u64(writer, tilemap->cellCount))
    return false;
  for (uint64_t i = 0; i < tilemap->cellCount; i++) {
    if (!vssnap_wire_write_u32(writer, tilemap->tileData[i]))
      return false;
  }
  return true;
}

static bool room_read_tilemap(ChunkDecodeCtx *ctx,
                              VssnapRoomTilemapData *tilemap) {
  if (!room_read_rebind(&ctx->reader, &tilemap->rebind) ||
      !room_read_i32(&ctx->reader, &tilemap->backgroundIndex) ||
      !vssnap_wire_read_u32(&ctx->reader, &tilemap->tilesX) ||
      !vssnap_wire_read_u32(&ctx->reader, &tilemap->tilesY) ||
      !vssnap_wire_read_u64(&ctx->reader, &tilemap->cellCount) ||
      !chunk_account_units(ctx, tilemap->cellCount, 4))
    return false;
  if (tilemap->cellCount != 0) {
    if (tilemap->cellCount > SIZE_MAX / sizeof(uint32_t))
      return false;
    tilemap->tileData = (uint32_t *)chunk_calloc(
        ctx, (size_t)tilemap->cellCount, sizeof(uint32_t));
    if (tilemap->tileData == NULL)
      return false;
  }
  for (uint64_t i = 0; i < tilemap->cellCount; i++) {
    if (!vssnap_wire_read_u32(&ctx->reader, &tilemap->tileData[i]))
      return false;
  }
  return true;
}

static bool room_write_element(VssnapWireWriter *writer,
                               const VssnapRoomElement *element) {
  if (!vssnap_wire_write_u32(writer, element->id) ||
      !vssnap_wire_write_u8(writer, element->type) ||
      !vssnap_wire_write_u8(writer, element->visible) ||
      !vssnap_wire_write_f32(writer, element->alpha) ||
      !vssnap_wire_write_u32(writer, element->blend) ||
      !vssnap_wire_write_u8(writer, element->backgroundPresent) ||
      !vssnap_wire_write_u8(writer, element->spritePresent) ||
      !vssnap_wire_write_u8(writer, element->tilePresent) ||
      !vssnap_wire_write_u8(writer, element->tileProvenance) ||
      !vssnap_wire_write_u8(writer, element->tilemapPresent) ||
      !vssnap_wire_write_u8(writer, element->instanceLive) ||
      !room_write_i32(writer, element->instanceId))
    return false;
  if (element->backgroundPresent &&
      !room_write_background_element(writer, &element->background))
    return false;
  if (element->spritePresent &&
      !room_write_sprite_element(writer, &element->sprite))
    return false;
  if (element->tilePresent) {
    if (!room_write_rebind(writer, &element->tileRebind) ||
        !room_write_tile(writer, &element->tile))
      return false;
  }
  if (element->tilemapPresent && !room_write_tilemap(writer, &element->tilemap))
    return false;
  return true;
}

static bool room_read_element(ChunkDecodeCtx *ctx, VssnapRoomElement *element) {
  if (!vssnap_wire_read_u32(&ctx->reader, &element->id) ||
      !vssnap_wire_read_u8(&ctx->reader, &element->type) ||
      !vssnap_wire_read_u8(&ctx->reader, &element->visible) ||
      !vssnap_wire_read_f32(&ctx->reader, &element->alpha) ||
      !vssnap_wire_read_u32(&ctx->reader, &element->blend) ||
      !vssnap_wire_read_u8(&ctx->reader, &element->backgroundPresent) ||
      !vssnap_wire_read_u8(&ctx->reader, &element->spritePresent) ||
      !vssnap_wire_read_u8(&ctx->reader, &element->tilePresent) ||
      !vssnap_wire_read_u8(&ctx->reader, &element->tileProvenance) ||
      !vssnap_wire_read_u8(&ctx->reader, &element->tilemapPresent) ||
      !vssnap_wire_read_u8(&ctx->reader, &element->instanceLive) ||
      !room_read_i32(&ctx->reader, &element->instanceId))
    return false;
  if (element->backgroundPresent &&
      !room_read_background_element(&ctx->reader, &element->background))
    return false;
  if (element->spritePresent &&
      !room_read_sprite_element(&ctx->reader, &element->sprite))
    return false;
  if (element->tilePresent) {
    if (!room_read_rebind(&ctx->reader, &element->tileRebind) ||
        !room_read_tile(&ctx->reader, &element->tile))
      return false;
  }
  if (element->tilemapPresent && !room_read_tilemap(ctx, &element->tilemap))
    return false;
  return true;
}

static bool room_write_runtime_layer(VssnapWireWriter *writer,
                                     const VssnapRoomRuntimeLayer *layer) {
  if (!vssnap_wire_write_u32(writer, layer->id) ||
      !room_write_i32(writer, layer->depth) ||
      !vssnap_wire_write_u32(writer, layer->drawOrder) ||
      !vssnap_wire_write_u8(writer, layer->automaticDepth) ||
      !vssnap_wire_write_u8(writer, layer->visible) ||
      !vssnap_wire_write_f32(writer, layer->xOffset) ||
      !vssnap_wire_write_f32(writer, layer->yOffset) ||
      !vssnap_wire_write_f32(writer, layer->hSpeed) ||
      !vssnap_wire_write_f32(writer, layer->vSpeed) ||
      !vssnap_wire_write_u8(writer, layer->dynamic) ||
      !chunk_write_counted_bytes(writer, layer->dynamicName,
                                 layer->dynamicNameLength) ||
      !room_write_i32(writer, layer->beginScript) ||
      !room_write_i32(writer, layer->endScript) ||
      !room_write_i32(writer, layer->shaderIndex) ||
      !vssnap_wire_write_u32(writer, layer->elementCount))
    return false;
  for (uint32_t i = 0; i < layer->elementCount; i++) {
    if (!room_write_element(writer, &layer->elements[i]))
      return false;
  }
  return true;
}

static bool room_read_runtime_layer(ChunkDecodeCtx *ctx,
                                    VssnapRoomRuntimeLayer *layer) {
  if (!vssnap_wire_read_u32(&ctx->reader, &layer->id) ||
      !room_read_i32(&ctx->reader, &layer->depth) ||
      !vssnap_wire_read_u32(&ctx->reader, &layer->drawOrder) ||
      !vssnap_wire_read_u8(&ctx->reader, &layer->automaticDepth) ||
      !vssnap_wire_read_u8(&ctx->reader, &layer->visible) ||
      !vssnap_wire_read_f32(&ctx->reader, &layer->xOffset) ||
      !vssnap_wire_read_f32(&ctx->reader, &layer->yOffset) ||
      !vssnap_wire_read_f32(&ctx->reader, &layer->hSpeed) ||
      !vssnap_wire_read_f32(&ctx->reader, &layer->vSpeed) ||
      !vssnap_wire_read_u8(&ctx->reader, &layer->dynamic) ||
      !chunk_read_counted_string(ctx, &layer->dynamicName,
                                 &layer->dynamicNameLength) ||
      !room_read_i32(&ctx->reader, &layer->beginScript) ||
      !room_read_i32(&ctx->reader, &layer->endScript) ||
      !room_read_i32(&ctx->reader, &layer->shaderIndex) ||
      !vssnap_wire_read_u32(&ctx->reader, &layer->elementCount) ||
      !chunk_account_units(ctx, layer->elementCount, 96))
    return false;
  if (layer->elementCount != 0) {
    layer->elements = (VssnapRoomElement *)chunk_calloc(
        ctx, layer->elementCount, sizeof(*layer->elements));
    if (layer->elements == NULL)
      return false;
  }
  for (uint32_t i = 0; i < layer->elementCount; i++) {
    if (!room_read_element(ctx, &layer->elements[i]))
      return false;
  }
  return true;
}

static bool room_write_fixed_visual_state(
    VssnapWireWriter *writer,
    const VssnapRoomView views[VSSNAP_ROOM_VIEW_COUNT],
    const VssnapRoomBackground backgrounds[VSSNAP_ROOM_BACKGROUND_COUNT],
    const VssnapRoomCamera defaultCameras[VSSNAP_ROOM_DEFAULT_CAMERA_COUNT]) {
  for (size_t i = 0; i < VSSNAP_ROOM_VIEW_COUNT; i++) {
    if (!room_write_view(writer, &views[i]))
      return false;
  }
  for (size_t i = 0; i < VSSNAP_ROOM_BACKGROUND_COUNT; i++) {
    if (!room_write_background(writer, &backgrounds[i]))
      return false;
  }
  for (size_t i = 0; i < VSSNAP_ROOM_DEFAULT_CAMERA_COUNT; i++) {
    if (!room_write_camera(writer, &defaultCameras[i]))
      return false;
  }
  return true;
}

static bool room_read_fixed_visual_state(
    ChunkDecodeCtx *ctx, VssnapRoomView views[VSSNAP_ROOM_VIEW_COUNT],
    VssnapRoomBackground backgrounds[VSSNAP_ROOM_BACKGROUND_COUNT],
    VssnapRoomCamera defaultCameras[VSSNAP_ROOM_DEFAULT_CAMERA_COUNT]) {
  for (size_t i = 0; i < VSSNAP_ROOM_VIEW_COUNT; i++) {
    if (!room_read_view(&ctx->reader, &views[i]))
      return false;
  }
  for (size_t i = 0; i < VSSNAP_ROOM_BACKGROUND_COUNT; i++) {
    if (!room_read_background(&ctx->reader, &backgrounds[i]))
      return false;
  }
  for (size_t i = 0; i < VSSNAP_ROOM_DEFAULT_CAMERA_COUNT; i++) {
    if (!room_read_camera(&ctx->reader, &defaultCameras[i]))
      return false;
  }
  return true;
}

static bool room_write_saved_state(VssnapWireWriter *writer,
                                   const VssnapRoomSavedState *state) {
  if (!vssnap_wire_write_u32(writer, state->roomIndex) ||
      !vssnap_wire_write_u32(writer, state->backgroundColor) ||
      !vssnap_wire_write_u8(writer, state->drawBackgroundColor) ||
      !vssnap_wire_write_u8(writer, state->viewsEnabled) ||
      !vssnap_wire_write_u32(writer, state->tileLayerCount) ||
      !vssnap_wire_write_u32(writer, state->runtimeLayerCount) ||
      !vssnap_wire_write_u32(writer, state->instanceCount) ||
      !vssnap_wire_write_u32(writer, 0))
    return false;
  for (uint32_t i = 0; i < state->tileLayerCount; i++) {
    if (!room_write_tile_layer(writer, &state->tileLayers[i]))
      return false;
  }
  if (!room_write_fixed_visual_state(writer, state->views, state->backgrounds,
                                     state->defaultCameras))
    return false;
  for (uint32_t i = 0; i < state->runtimeLayerCount; i++) {
    if (!room_write_runtime_layer(writer, &state->runtimeLayers[i]))
      return false;
  }
  for (uint32_t i = 0; i < state->instanceCount; i++) {
    if (!vssnap_wire_write_graph_ref(writer, state->instances[i]))
      return false;
  }
  return true;
}

static bool room_read_saved_state(ChunkDecodeCtx *ctx,
                                  VssnapRoomSavedState *state) {
  uint32_t reserved0 = UINT32_MAX;
  if (!vssnap_wire_read_u32(&ctx->reader, &state->roomIndex) ||
      !vssnap_wire_read_u32(&ctx->reader, &state->backgroundColor) ||
      !vssnap_wire_read_u8(&ctx->reader, &state->drawBackgroundColor) ||
      !vssnap_wire_read_u8(&ctx->reader, &state->viewsEnabled) ||
      !vssnap_wire_read_u32(&ctx->reader, &state->tileLayerCount) ||
      !vssnap_wire_read_u32(&ctx->reader, &state->runtimeLayerCount) ||
      !vssnap_wire_read_u32(&ctx->reader, &state->instanceCount) ||
      !vssnap_wire_read_u32(&ctx->reader, &reserved0) || reserved0 != 0 ||
      !chunk_account_units(ctx, state->tileLayerCount, 24) ||
      !chunk_account_units(ctx, state->runtimeLayerCount, 256) ||
      !chunk_account_units(ctx, state->instanceCount, 8))
    return false;
  if (state->tileLayerCount != 0) {
    state->tileLayers = (VssnapRoomTileLayer *)chunk_calloc(
        ctx, state->tileLayerCount, sizeof(*state->tileLayers));
    if (state->tileLayers == NULL)
      return false;
  }
  for (uint32_t i = 0; i < state->tileLayerCount; i++) {
    if (!room_read_tile_layer(&ctx->reader, &state->tileLayers[i]))
      return false;
  }
  if (!room_read_fixed_visual_state(ctx, state->views, state->backgrounds,
                                    state->defaultCameras))
    return false;
  if (state->runtimeLayerCount != 0) {
    state->runtimeLayers = (VssnapRoomRuntimeLayer *)chunk_calloc(
        ctx, state->runtimeLayerCount, sizeof(*state->runtimeLayers));
    if (state->runtimeLayers == NULL)
      return false;
  }
  for (uint32_t i = 0; i < state->runtimeLayerCount; i++) {
    if (!room_read_runtime_layer(ctx, &state->runtimeLayers[i]))
      return false;
  }
  if (state->instanceCount != 0) {
    state->instances = (VssnapGraphRef *)chunk_calloc(
        ctx, state->instanceCount, sizeof(*state->instances));
    if (state->instances == NULL)
      return false;
  }
  for (uint32_t i = 0; i < state->instanceCount; i++) {
    if (!vssnap_wire_read_graph_ref(&ctx->reader, &state->instances[i]))
      return false;
  }
  return true;
}

bool vssnap_room_encode_wire(const VssnapRoom *room, VssnapWireWriter *writer) {
  if (room == NULL || writer == NULL || writer->error ||
      vssnap_room_validate_wire_shape(room) != NULL) {
    if (writer != NULL)
      writer->error = true;
    return false;
  }
  if (!room_write_i32(writer, room->currentRoomIndex) ||
      !room_write_i32(writer, room->currentRoomOrderPosition) ||
      !vssnap_wire_write_u32(writer, room->backgroundColor) ||
      !vssnap_wire_write_u8(writer, room->drawBackgroundColor) ||
      !vssnap_wire_write_u8(writer, room->viewsEnabled) ||
      !vssnap_wire_write_u32(writer, room->nextLayerId) ||
      !vssnap_wire_write_u32(writer, room->nextLayerDrawOrder) ||
      !vssnap_wire_write_u32(writer, room->tileLayerCount) ||
      !vssnap_wire_write_u32(writer, room->runtimeLayerCount) ||
      !vssnap_wire_write_u32(writer, room->savedRoomCount) ||
      !vssnap_wire_write_u32(writer, 0))
    return false;
  for (uint32_t i = 0; i < room->tileLayerCount; i++) {
    if (!room_write_tile_layer(writer, &room->tileLayers[i]))
      return false;
  }
  if (!room_write_fixed_visual_state(writer, room->views, room->backgrounds,
                                     room->defaultCameras))
    return false;
  for (size_t i = 0; i < VSSNAP_ROOM_USER_CAMERA_COUNT; i++) {
    if (!room_write_camera(writer, &room->userCameras[i]))
      return false;
  }
  if (!room_write_camera(writer, &room->surfaceCamera) ||
      !room_write_camera(writer, &room->guiCamera))
    return false;
  for (uint32_t i = 0; i < room->runtimeLayerCount; i++) {
    if (!room_write_runtime_layer(writer, &room->runtimeLayers[i]))
      return false;
  }
  for (uint32_t i = 0; i < room->savedRoomCount; i++) {
    if (!room_write_saved_state(writer, &room->savedRooms[i]))
      return false;
  }
  return !writer->error;
}

static void room_free_elements(VssnapRoomElement *elements, uint32_t count) {
  if (elements == NULL)
    return;
  for (uint32_t i = 0; i < count; i++)
    free(elements[i].tilemap.tileData);
  free(elements);
}

static void room_free_runtime_layers(VssnapRoomRuntimeLayer *layers,
                                     uint32_t count) {
  if (layers == NULL)
    return;
  for (uint32_t i = 0; i < count; i++) {
    free(layers[i].dynamicName);
    room_free_elements(layers[i].elements, layers[i].elementCount);
  }
  free(layers);
}

static void room_free_saved_states(VssnapRoomSavedState *states,
                                   uint32_t count) {
  if (states == NULL)
    return;
  for (uint32_t i = 0; i < count; i++) {
    free(states[i].tileLayers);
    room_free_runtime_layers(states[i].runtimeLayers,
                             states[i].runtimeLayerCount);
    free(states[i].instances);
  }
  free(states);
}

void vssnap_room_free(VssnapRoom *room) {
  if (room == NULL)
    return;
  free(room->tileLayers);
  room_free_runtime_layers(room->runtimeLayers, room->runtimeLayerCount);
  room_free_saved_states(room->savedRooms, room->savedRoomCount);
  free(room);
}

bool vssnap_room_decode_wire_ex(const uint8_t *bytes, size_t len,
                                VssnapRoom **outRoom, const char **outReason) {
  if (outReason != NULL)
    *outReason = NULL;
  if (outRoom == NULL) {
    if (outReason != NULL)
      *outReason = "ROOM decode output argument is null";
    return false;
  }
  if (bytes == NULL && len != 0) {
    if (outReason != NULL)
      *outReason = "ROOM input bytes are null";
    return false;
  }
  *outRoom = NULL;
  ChunkDecodeCtx ctx;
  chunk_decode_init(&ctx, bytes, len, VSSNAP_ROOM_MAX_DECODE_MEMORY_BYTES);
  VssnapRoom *room = (VssnapRoom *)chunk_calloc(&ctx, 1, sizeof(VssnapRoom));
  if (room == NULL) {
    if (outReason != NULL)
      *outReason = ctx.failureReason != NULL ? ctx.failureReason
                                             : "ROOM decode allocation failed";
    return false;
  }
  uint32_t reserved0 = UINT32_MAX;
  bool ok = room_read_i32(&ctx.reader, &room->currentRoomIndex) &&
            room_read_i32(&ctx.reader, &room->currentRoomOrderPosition) &&
            vssnap_wire_read_u32(&ctx.reader, &room->backgroundColor) &&
            vssnap_wire_read_u8(&ctx.reader, &room->drawBackgroundColor) &&
            vssnap_wire_read_u8(&ctx.reader, &room->viewsEnabled) &&
            vssnap_wire_read_u32(&ctx.reader, &room->nextLayerId) &&
            vssnap_wire_read_u32(&ctx.reader, &room->nextLayerDrawOrder) &&
            vssnap_wire_read_u32(&ctx.reader, &room->tileLayerCount) &&
            vssnap_wire_read_u32(&ctx.reader, &room->runtimeLayerCount) &&
            vssnap_wire_read_u32(&ctx.reader, &room->savedRoomCount) &&
            vssnap_wire_read_u32(&ctx.reader, &reserved0) && reserved0 == 0 &&
            chunk_account_units(&ctx, room->tileLayerCount, 24) &&
            chunk_account_units(&ctx, room->runtimeLayerCount, 256) &&
            chunk_account_units(&ctx, room->savedRoomCount, 512);
  if (ok && room->tileLayerCount != 0) {
    room->tileLayers = (VssnapRoomTileLayer *)chunk_calloc(
        &ctx, room->tileLayerCount, sizeof(*room->tileLayers));
    ok = room->tileLayers != NULL;
  }
  for (uint32_t i = 0; ok && i < room->tileLayerCount; i++) {
    ok = room_read_tile_layer(&ctx.reader, &room->tileLayers[i]);
  }
  ok = ok && room_read_fixed_visual_state(&ctx, room->views, room->backgrounds,
                                          room->defaultCameras);
  for (size_t i = 0; ok && i < VSSNAP_ROOM_USER_CAMERA_COUNT; i++) {
    ok = room_read_camera(&ctx.reader, &room->userCameras[i]);
  }
  ok = ok && room_read_camera(&ctx.reader, &room->surfaceCamera) &&
       room_read_camera(&ctx.reader, &room->guiCamera);
  if (ok && room->runtimeLayerCount != 0) {
    room->runtimeLayers = (VssnapRoomRuntimeLayer *)chunk_calloc(
        &ctx, room->runtimeLayerCount, sizeof(*room->runtimeLayers));
    ok = room->runtimeLayers != NULL;
  }
  for (uint32_t i = 0; ok && i < room->runtimeLayerCount; i++) {
    ok = room_read_runtime_layer(&ctx, &room->runtimeLayers[i]);
  }
  if (ok && room->savedRoomCount != 0) {
    room->savedRooms = (VssnapRoomSavedState *)chunk_calloc(
        &ctx, room->savedRoomCount, sizeof(*room->savedRooms));
    ok = room->savedRooms != NULL;
  }
  for (uint32_t i = 0; ok && i < room->savedRoomCount; i++) {
    ok = room_read_saved_state(&ctx, &room->savedRooms[i]);
  }
  ok = ok && vssnap_wire_remaining(&ctx.reader) == 0 && !ctx.reader.error &&
       vssnap_room_validate_wire_shape(room) == NULL;
  if (!ok) {
    const char *shapeReason = vssnap_room_validate_wire_shape(room);
    const char *reason = ctx.failureReason;
    if (reason == NULL && ctx.reader.error)
      reason = "ROOM wire payload truncated or malformed";
    if (reason == NULL && reserved0 != 0)
      reason = "ROOM reserved0 is nonzero";
    if (reason == NULL && vssnap_wire_remaining(&ctx.reader) != 0)
      reason = "ROOM trailing bytes";
    if (reason == NULL)
      reason = shapeReason != NULL ? shapeReason
                                   : "ROOM decoded logical shape invalid";
    if (outReason != NULL)
      *outReason = reason;
    vssnap_room_free(room);
    return false;
  }
  *outRoom = room;
  return true;
}

bool vssnap_room_decode_wire(const uint8_t *bytes, size_t len,
                             VssnapRoom **outRoom) {
  return vssnap_room_decode_wire_ex(bytes, len, outRoom, NULL);
}

/* ===[ VSPC codec ]=== */

const char *vssnap_vspc_validate_wire_shape(const VssnapVspc *vspc) {
  if (vspc == NULL)
    return "VSPC object is null";
  if (!chunk_bool(vspc->present))
    return "VSPC present is not a bool";
  if (!vspc->present) {
    for (size_t i = 0; i < 32; i++) {
      if (vspc->sha256[i] != 0)
        return "VSPC absent digest is nonzero";
    }
  }
  return NULL;
}

bool vssnap_vspc_encode_wire(const VssnapVspc *vspc, VssnapWireWriter *writer) {
  if (vspc == NULL || writer == NULL || writer->error ||
      vssnap_vspc_validate_wire_shape(vspc) != NULL) {
    if (writer != NULL)
      writer->error = true;
    return false;
  }
  return vssnap_wire_write_u8(writer, vspc->present) &&
         vssnap_wire_write_bytes(writer, vspc->sha256, 32) && !writer->error;
}

void vssnap_vspc_free(VssnapVspc *vspc) { free(vspc); }

bool vssnap_vspc_decode_wire_ex(const uint8_t *bytes, size_t len,
                                VssnapVspc **outVspc, const char **outReason) {
  if (outReason != NULL)
    *outReason = NULL;
  if (outVspc == NULL) {
    if (outReason != NULL)
      *outReason = "VSPC decode output argument is null";
    return false;
  }
  *outVspc = NULL;
  if (bytes == NULL && len != 0) {
    if (outReason != NULL)
      *outReason = "VSPC input bytes are null";
    return false;
  }
  if (len != VSSNAP_VSPC_WIRE_SIZE) {
    if (outReason != NULL)
      *outReason = "VSPC wire payload length mismatch";
    return false;
  }
  VssnapVspc *vspc = (VssnapVspc *)calloc(1, sizeof(VssnapVspc));
  if (vspc == NULL) {
    if (outReason != NULL)
      *outReason = "VSPC decode allocation failed";
    return false;
  }
  vspc->present = bytes[0];
  memcpy(vspc->sha256, bytes + 1, 32);
  const char *shapeReason = vssnap_vspc_validate_wire_shape(vspc);
  if (shapeReason != NULL) {
    if (outReason != NULL)
      *outReason = shapeReason;
    free(vspc);
    return false;
  }
  *outVspc = vspc;
  return true;
}

bool vssnap_vspc_decode_wire(const uint8_t *bytes, size_t len,
                             VssnapVspc **outVspc) {
  return vssnap_vspc_decode_wire_ex(bytes, len, outVspc, NULL);
}
/* ===[ SURF codec ]=== */

/* Validates the fixed 23-byte record fields of one slot. Used inline by the
 * decoder as fixed fields arrive and by the object shape validator, so the
 * wire shape rules cannot drift between the two paths. */
static const char *surf_validate_slot_fixed(const VssnapSurfSlot *slot,
                                            uint32_t index) {
  if (slot->surfaceId != index)
    return "SURF slot surfaceId does not equal slot index";
  if (!chunk_bool(slot->present) || !chunk_bool(slot->hasPixels)) {
    return "SURF slot present/hasPixels bool payload invalid";
  }
  if (slot->present == 0) {
    if (slot->width != 0 || slot->height != 0 || slot->hasPixels != 0 ||
        slot->mode != 0 || slot->pixelPayloadLength != 0) {
      return "SURF tombstone requires zero "
             "width/height/hasPixels/mode/pixelPayloadLength";
    }
    return NULL;
  }
  if (slot->mode != VSSNAP_SURF_MODE_METADATA_ONLY &&
      slot->mode != VSSNAP_SURF_MODE_PIXEL_RGBA8) {
    return "SURF slot mode is unsupported";
  }
  if (slot->mode == VSSNAP_SURF_MODE_METADATA_ONLY) {
    if (slot->hasPixels != 0 || slot->pixelPayloadLength != 0) {
      return "SURF metadata-only mode requires hasPixels == 0 and "
             "pixelPayloadLength == 0";
    }
    return NULL;
  }
  if (slot->hasPixels == 0) {
    return "SURF live mode 1 pixel slot requires hasPixels == 1";
  }
  {
    uint64_t expected = 0;
    uint64_t w = slot->width;
    uint64_t h = slot->height;
    if (w != 0 && h != 0) {
      if (h > UINT64_MAX / w)
        return "SURF slot pixel byte count overflow";
      uint64_t pixelCount = w * h;
      if (pixelCount > UINT64_MAX / 4u)
        return "SURF slot pixel byte count overflow";
      expected = pixelCount * 4u;
    }
    if (slot->pixelPayloadLength != expected) {
      return "SURF slot pixelPayloadLength does not equal width*height*4";
    }
  }
  return NULL;
}

const char *vssnap_surf_validate_wire_shape(const VssnapSurf *surf) {
  if (surf == NULL)
    return "SURF object is null";
  if (surf->slotCount > VSSNAP_SURF_MAX_SLOTS)
    return "SURF slotCount exceeds cap 65536";
  if (surf->slotCount != 0 && surf->slots == NULL)
    return "SURF slot table pointer is null";
  uint64_t cumulativePixelBytes = 0;
  for (uint32_t i = 0; i < surf->slotCount; i++) {
    const VssnapSurfSlot *slot = &surf->slots[i];
    const char *reason = surf_validate_slot_fixed(slot, i);
    if (reason != NULL)
      return reason;
    if ((slot->pixels == NULL) != (slot->pixelPayloadLength == 0)) {
      return "SURF slot pixels pointer does not match pixelPayloadLength";
    }
    if (slot->pixelPayloadLength >
        VSSNAP_SURF_MAX_DECODE_PIXEL_BYTES - cumulativePixelBytes) {
      return "SURF cumulative pixel payload exceeds decode cap 64 MiB";
    }
    cumulativePixelBytes += slot->pixelPayloadLength;
  }
  if (surf->applicationSurfaceId < -1) {
    return "SURF applicationSurfaceId is negative below -1";
  }
  if (surf->applicationSurfaceId >= 0) {
    if ((uint64_t)(uint32_t)surf->applicationSurfaceId >=
        (uint64_t)surf->slotCount) {
      return "SURF applicationSurfaceId is out of bounds";
    }
    const VssnapSurfSlot *target = &surf->slots[surf->applicationSurfaceId];
    if (target->present != 1) {
      return "SURF applicationSurfaceId does not target a present slot";
    }
    if (target->width == 0 || target->height == 0) {
      return "SURF applicationSurfaceId target slot does not have positive "
             "dims";
    }
  }
  return NULL;
}

bool vssnap_surf_encode_wire(const VssnapSurf *surf, VssnapWireWriter *writer) {
  if (vssnap_surf_validate_wire_shape(surf) != NULL)
    return false;
  if (!vssnap_wire_write_u32(writer, surf->slotCount))
    return false;
  if (!vssnap_wire_write_u32(writer, (uint32_t)surf->applicationSurfaceId))
    return false;
  for (uint32_t i = 0; i < surf->slotCount; i++) {
    const VssnapSurfSlot *slot = &surf->slots[i];
    if (!vssnap_wire_write_u32(writer, slot->surfaceId) ||
        !vssnap_wire_write_u32(writer, slot->width) ||
        !vssnap_wire_write_u32(writer, slot->height) ||
        !vssnap_wire_write_u64(writer, slot->pixelPayloadLength) ||
        !vssnap_wire_write_u8(writer, slot->present) ||
        !vssnap_wire_write_u8(writer, slot->hasPixels) ||
        !vssnap_wire_write_u8(writer, slot->mode)) {
      return false;
    }
    if (slot->pixelPayloadLength != 0 &&
        !vssnap_wire_write_bytes(writer, slot->pixels,
                                 (size_t)slot->pixelPayloadLength)) {
      return false;
    }
  }
  return !writer->error;
}

void vssnap_surf_free(VssnapSurf *surf) {
  if (surf == NULL)
    return;
  if (surf->slots != NULL) {
    for (uint32_t i = 0; i < surf->slotCount; i++) {
      free(surf->slots[i].pixels);
    }
  }
  free(surf->slots);
  free(surf);
}

bool vssnap_surf_decode_wire(const uint8_t *bytes, size_t len,
                             VssnapSurf **outSurf) {
  return vssnap_surf_decode_wire_ex(bytes, len, outSurf, NULL);
}

bool vssnap_surf_decode_wire_ex(const uint8_t *bytes, size_t len,
                                VssnapSurf **outSurf, const char **outReason) {
  if (outReason != NULL)
    *outReason = "unknown SURF decode failure";
  if (bytes == NULL || outSurf == NULL) {
    if (outReason != NULL)
      *outReason = "SURF decode argument is null";
    return false;
  }
  *outSurf = NULL;
  VssnapWireReader reader;
  vssnap_wire_reader_init(&reader, bytes, len);
  uint32_t slotCount = 0;
  uint32_t applicationRaw = 0;
  if (!vssnap_wire_read_u32(&reader, &slotCount) ||
      !vssnap_wire_read_u32(&reader, &applicationRaw)) {
    if (outReason != NULL)
      *outReason = "SURF header truncated";
    return false;
  }
  if (slotCount > VSSNAP_SURF_MAX_SLOTS) {
    if (outReason != NULL)
      *outReason = "SURF slotCount exceeds cap 65536";
    return false;
  }
  VssnapSurf *surf = calloc(1, sizeof(*surf));
  if (surf == NULL) {
    if (outReason != NULL)
      *outReason = "SURF allocation failed";
    return false;
  }
  surf->slotCount = slotCount;
  surf->applicationSurfaceId = (int32_t)applicationRaw;
  if (slotCount != 0) {
    surf->slots = calloc(slotCount, sizeof(*surf->slots));
    if (surf->slots == NULL) {
      free(surf);
      if (outReason != NULL)
        *outReason = "SURF slot table allocation failed";
      return false;
    }
  }
  uint64_t cumulativePixelBytes = 0;
  const char *failure = NULL;
  for (uint32_t i = 0; i < slotCount && failure == NULL; i++) {
    VssnapSurfSlot *slot = &surf->slots[i];
    if (!vssnap_wire_read_u32(&reader, &slot->surfaceId) ||
        !vssnap_wire_read_u32(&reader, &slot->width) ||
        !vssnap_wire_read_u32(&reader, &slot->height) ||
        !vssnap_wire_read_u64(&reader, &slot->pixelPayloadLength) ||
        !vssnap_wire_read_u8(&reader, &slot->present) ||
        !vssnap_wire_read_u8(&reader, &slot->hasPixels) ||
        !vssnap_wire_read_u8(&reader, &slot->mode)) {
      failure = "SURF payload truncated";
      break;
    }
    failure = surf_validate_slot_fixed(slot, i);
    if (failure != NULL)
      break;
    failure = NULL;
    /* The cumulative pixel cap fires before the payload truncation check:
     * an over-cap artifact is hostile regardless of how many payload bytes
     * the file happens to carry. */
    if (slot->pixelPayloadLength >
        VSSNAP_SURF_MAX_DECODE_PIXEL_BYTES - cumulativePixelBytes) {
      failure = "SURF cumulative pixel payload exceeds decode cap 64 MiB";
      break;
    }
    cumulativePixelBytes += slot->pixelPayloadLength;
    if (slot->pixelPayloadLength != 0) {
      if ((uint64_t)vssnap_wire_remaining(&reader) < slot->pixelPayloadLength) {
        failure = "SURF payload truncated";
        break;
      }
      slot->pixels = malloc((size_t)slot->pixelPayloadLength);
      if (slot->pixels == NULL) {
        failure = "SURF pixel payload allocation failed";
        break;
      }
      if (!vssnap_wire_read_bytes(&reader, slot->pixels,
                                  (size_t)slot->pixelPayloadLength)) {
        failure = "SURF payload truncated";
        break;
      }
    }
  }
  if (failure == NULL)
    failure = vssnap_surf_validate_wire_shape(surf);
  if (failure == NULL && vssnap_wire_remaining(&reader) != 0) {
    failure = "SURF trailing bytes after payload";
  }
  if (failure != NULL) {
    vssnap_surf_free(surf);
    if (outReason != NULL)
      *outReason = failure;
    return false;
  }
  *outSurf = surf;
  return true;
}

/* ===[ RNDR codec ]=== */

static bool rndr_matrices_finite(const VssnapRndr *rndr) {
  for (uint32_t m = 0; m < VSSNAP_RNDR_MATRIX_COUNT; m++) {
    for (uint32_t i = 0; i < 16u; i++) {
      if (!isfinite((double)rndr->gmlMatrices[m][i]))
        return false;
    }
  }
  return true;
}

const char *vssnap_rndr_validate_wire_shape(const VssnapRndr *rndr) {
  if (rndr == NULL)
    return "RNDR object is null";
  if (!chunk_bool(rndr->texFilter))
    return "RNDR texFilter bool payload invalid";
  if (!chunk_bool(rndr->legacyTextureCoordinates))
    return "RNDR legacyTextureCoordinates bool payload invalid";
  if (!chunk_bool(rndr->blendEnable))
    return "RNDR blendEnable bool payload invalid";
  if (!chunk_bool(rndr->colorWriteR))
    return "RNDR colorWriteR bool payload invalid";
  if (!chunk_bool(rndr->colorWriteG))
    return "RNDR colorWriteG bool payload invalid";
  if (!chunk_bool(rndr->colorWriteB))
    return "RNDR colorWriteB bool payload invalid";
  if (!chunk_bool(rndr->colorWriteA))
    return "RNDR colorWriteA bool payload invalid";
  if (!chunk_bool(rndr->alphaTestEnable))
    return "RNDR alphaTestEnable bool payload invalid";
  if (!chunk_bool(rndr->fogEnable))
    return "RNDR fogEnable bool payload invalid";
  if (!chunk_bool(rndr->depthTestEnable))
    return "RNDR depthTestEnable bool payload invalid";
  if (!chunk_bool(rndr->depthWriteEnable))
    return "RNDR depthWriteEnable bool payload invalid";
  if (!chunk_bool(rndr->depthCullEnable))
    return "RNDR depthCullEnable bool payload invalid";
  if (!chunk_range_i32(rndr->drawHalign, fa_left, fa_right))
    return "RNDR drawHalign enum payload invalid";
  if (!chunk_range_i32(rndr->drawValign, fa_top, fa_bottom))
    return "RNDR drawValign enum payload invalid";
  if (!chunk_range_i32(rndr->blendMode, bm_complex, bm_reverse_subtract))
    return "RNDR blendMode enum payload invalid";
  if (!chunk_range_i32(rndr->blendSFactor, bm_zero, bm_src_alpha_sat))
    return "RNDR blendSFactor enum payload invalid";
  if (!chunk_range_i32(rndr->blendDFactor, bm_zero, bm_src_alpha_sat))
    return "RNDR blendDFactor enum payload invalid";
  if (!chunk_range_i32(rndr->blendSFactorAlpha, bm_zero, bm_src_alpha_sat))
    return "RNDR blendSFactorAlpha enum payload invalid";
  if (!chunk_range_i32(rndr->blendDFactorAlpha, bm_zero, bm_src_alpha_sat))
    return "RNDR blendDFactorAlpha enum payload invalid";
  if (!chunk_range_i32(rndr->blendEquation, bm_eq_add, bm_eq_reverse_subtract))
    return "RNDR blendEquation enum payload invalid";
  if (!isfinite((double)rndr->drawAlpha))
    return "RNDR drawAlpha is not finite";
  if (!isfinite((double)rndr->drawDepth))
    return "RNDR drawDepth is not finite";
  if (!isfinite((double)rndr->alphaTestRef))
    return "RNDR alphaTestRef is not finite";
  if (!isfinite((double)rndr->fogStart))
    return "RNDR fogStart is not finite";
  if (!isfinite((double)rndr->fogEnd))
    return "RNDR fogEnd is not finite";
  if (!rndr_matrices_finite(rndr))
    return "RNDR gmlMatrices entry is not finite";
  if (rndr->currentShader != -1)
    return "RNDR currentShader must be exactly -1 in this phase";
  return NULL;
}

bool vssnap_rndr_encode_wire(const VssnapRndr *rndr, VssnapWireWriter *writer) {
  if (vssnap_rndr_validate_wire_shape(rndr) != NULL)
    return false;
  if (!vssnap_wire_write_u32(writer, rndr->drawColor) ||
      !vssnap_wire_write_f32(writer, rndr->drawAlpha) ||
      !chunk_write_i32(writer, rndr->drawFont) ||
      !chunk_write_i32(writer, rndr->drawHalign) ||
      !chunk_write_i32(writer, rndr->drawValign) ||
      !chunk_write_i32(writer, rndr->circlePrecision)) {
    return false;
  }
  for (uint32_t m = 0; m < VSSNAP_RNDR_MATRIX_COUNT; m++) {
    for (uint32_t i = 0; i < 16u; i++) {
      if (!vssnap_wire_write_f32(writer, rndr->gmlMatrices[m][i]))
        return false;
    }
  }
  if (!chunk_write_i32(writer, rndr->currentShader) ||
      !vssnap_wire_write_u8(writer, rndr->texFilter) ||
      !chunk_write_i32(writer, rndr->cameraCurrent) ||
      !vssnap_wire_write_f32(writer, rndr->drawDepth) ||
      !vssnap_wire_write_u8(writer, rndr->legacyTextureCoordinates) ||
      !vssnap_wire_write_u8(writer, rndr->blendEnable) ||
      !chunk_write_i32(writer, rndr->blendMode) ||
      !chunk_write_i32(writer, rndr->blendSFactor) ||
      !chunk_write_i32(writer, rndr->blendDFactor) ||
      !chunk_write_i32(writer, rndr->blendSFactorAlpha) ||
      !chunk_write_i32(writer, rndr->blendDFactorAlpha) ||
      !chunk_write_i32(writer, rndr->blendEquation) ||
      !vssnap_wire_write_u8(writer, rndr->colorWriteR) ||
      !vssnap_wire_write_u8(writer, rndr->colorWriteG) ||
      !vssnap_wire_write_u8(writer, rndr->colorWriteB) ||
      !vssnap_wire_write_u8(writer, rndr->colorWriteA) ||
      !vssnap_wire_write_u8(writer, rndr->alphaTestEnable) ||
      !vssnap_wire_write_f32(writer, rndr->alphaTestRef) ||
      !vssnap_wire_write_u8(writer, rndr->fogEnable) ||
      !vssnap_wire_write_u32(writer, rndr->fogColor) ||
      !vssnap_wire_write_f32(writer, rndr->fogStart) ||
      !vssnap_wire_write_f32(writer, rndr->fogEnd) ||
      !vssnap_wire_write_u8(writer, rndr->depthTestEnable) ||
      !vssnap_wire_write_u8(writer, rndr->depthWriteEnable) ||
      !vssnap_wire_write_u8(writer, rndr->depthCullEnable)) {
    return false;
  }
  return !writer->error;
}

void vssnap_rndr_free(VssnapRndr *rndr) { free(rndr); }

bool vssnap_rndr_decode_wire(const uint8_t *bytes, size_t len,
                             VssnapRndr **outRndr) {
  return vssnap_rndr_decode_wire_ex(bytes, len, outRndr, NULL);
}

bool vssnap_rndr_decode_wire_ex(const uint8_t *bytes, size_t len,
                                VssnapRndr **outRndr, const char **outReason) {
  if (outReason != NULL)
    *outReason = "unknown RNDR decode failure";
  if (bytes == NULL || outRndr == NULL) {
    if (outReason != NULL)
      *outReason = "RNDR decode argument is null";
    return false;
  }
  *outRndr = NULL;
  if (len != (size_t)VSSNAP_RNDR_WIRE_SIZE) {
    if (outReason != NULL)
      *outReason = "RNDR payload length must be exactly 408 bytes";
    return false;
  }
  VssnapRndr *rndr = calloc(1, sizeof(*rndr));
  if (rndr == NULL) {
    if (outReason != NULL)
      *outReason = "RNDR allocation failed";
    return false;
  }
  VssnapWireReader reader;
  vssnap_wire_reader_init(&reader, bytes, len);
  uint32_t drawFontRaw = 0;
  uint32_t drawHalignRaw = 0;
  uint32_t drawValignRaw = 0;
  uint32_t circlePrecisionRaw = 0;
  uint32_t currentShaderRaw = 0;
  uint32_t cameraCurrentRaw = 0;
  uint32_t blendModeRaw = 0;
  uint32_t blendSFactorRaw = 0;
  uint32_t blendDFactorRaw = 0;
  uint32_t blendSFactorAlphaRaw = 0;
  uint32_t blendDFactorAlphaRaw = 0;
  uint32_t blendEquationRaw = 0;
  bool readOk = vssnap_wire_read_u32(&reader, &rndr->drawColor) &&
                vssnap_wire_read_f32(&reader, &rndr->drawAlpha) &&
                vssnap_wire_read_u32(&reader, &drawFontRaw) &&
                vssnap_wire_read_u32(&reader, &drawHalignRaw) &&
                vssnap_wire_read_u32(&reader, &drawValignRaw) &&
                vssnap_wire_read_u32(&reader, &circlePrecisionRaw);
  if (readOk) {
    for (uint32_t m = 0; m < VSSNAP_RNDR_MATRIX_COUNT && readOk; m++) {
      for (uint32_t i = 0; i < 16u && readOk; i++) {
        readOk = vssnap_wire_read_f32(&reader, &rndr->gmlMatrices[m][i]);
      }
    }
  }
  readOk = readOk && vssnap_wire_read_u32(&reader, &currentShaderRaw) &&
           vssnap_wire_read_u8(&reader, &rndr->texFilter) &&
           vssnap_wire_read_u32(&reader, &cameraCurrentRaw) &&
           vssnap_wire_read_f32(&reader, &rndr->drawDepth) &&
           vssnap_wire_read_u8(&reader, &rndr->legacyTextureCoordinates) &&
           vssnap_wire_read_u8(&reader, &rndr->blendEnable) &&
           vssnap_wire_read_u32(&reader, &blendModeRaw) &&
           vssnap_wire_read_u32(&reader, &blendSFactorRaw) &&
           vssnap_wire_read_u32(&reader, &blendDFactorRaw) &&
           vssnap_wire_read_u32(&reader, &blendSFactorAlphaRaw) &&
           vssnap_wire_read_u32(&reader, &blendDFactorAlphaRaw) &&
           vssnap_wire_read_u32(&reader, &blendEquationRaw) &&
           vssnap_wire_read_u8(&reader, &rndr->colorWriteR) &&
           vssnap_wire_read_u8(&reader, &rndr->colorWriteG) &&
           vssnap_wire_read_u8(&reader, &rndr->colorWriteB) &&
           vssnap_wire_read_u8(&reader, &rndr->colorWriteA) &&
           vssnap_wire_read_u8(&reader, &rndr->alphaTestEnable) &&
           vssnap_wire_read_f32(&reader, &rndr->alphaTestRef) &&
           vssnap_wire_read_u8(&reader, &rndr->fogEnable) &&
           vssnap_wire_read_u32(&reader, &rndr->fogColor) &&
           vssnap_wire_read_f32(&reader, &rndr->fogStart) &&
           vssnap_wire_read_f32(&reader, &rndr->fogEnd) &&
           vssnap_wire_read_u8(&reader, &rndr->depthTestEnable) &&
           vssnap_wire_read_u8(&reader, &rndr->depthWriteEnable) &&
           vssnap_wire_read_u8(&reader, &rndr->depthCullEnable);
  if (!readOk) {
    free(rndr);
    if (outReason != NULL)
      *outReason = "RNDR payload truncated";
    return false;
  }
  rndr->drawFont = (int32_t)drawFontRaw;
  rndr->drawHalign = (int32_t)drawHalignRaw;
  rndr->drawValign = (int32_t)drawValignRaw;
  rndr->circlePrecision = (int32_t)circlePrecisionRaw;
  rndr->currentShader = (int32_t)currentShaderRaw;
  rndr->cameraCurrent = (int32_t)cameraCurrentRaw;
  rndr->blendMode = (int32_t)blendModeRaw;
  rndr->blendSFactor = (int32_t)blendSFactorRaw;
  rndr->blendDFactor = (int32_t)blendDFactorRaw;
  rndr->blendSFactorAlpha = (int32_t)blendSFactorAlphaRaw;
  rndr->blendDFactorAlpha = (int32_t)blendDFactorAlphaRaw;
  rndr->blendEquation = (int32_t)blendEquationRaw;
  const char *failure = vssnap_rndr_validate_wire_shape(rndr);
  if (failure != NULL) {
    free(rndr);
    if (outReason != NULL)
      *outReason = failure;
    return false;
  }
  *outRndr = rndr;
  return true;
}


/* ===[ AUDI codec ]=== */

static bool audi_finite(float value) { return isfinite((double)value); }

static bool audi_voice_fade_valid(const VssnapAudiVoice *voice) {
  if (!audi_finite(voice->fadeStartGain) ||
      !audi_finite(voice->fadeTargetGain) ||
      !audi_finite(voice->fadeTimeRemainingSeconds) ||
      !audi_finite(voice->fadeTotalTimeSeconds))
    return false;
  if (voice->fadeTimeRemainingSeconds < 0.0f ||
      voice->fadeTotalTimeSeconds < 0.0f)
    return false;
  if (voice->fadeTimeRemainingSeconds > 0.0f) {
    return voice->fadeTotalTimeSeconds > 0.0f &&
           voice->fadeTimeRemainingSeconds <= voice->fadeTotalTimeSeconds;
  }
  return voice->fadeTotalTimeSeconds == 0.0f;
}

const char *vssnap_audi_validate_wire_shape(const VssnapAudi *audi) {
  if (audi == NULL)
    return "AUDI object is null";
  if (audi->voiceCount > VSSNAP_AUDI_MAX_VOICES)
    return "AUDI voiceCount exceeds decode cap";
  if (audi->groupCount == 0 || audi->groupCount > VSSNAP_AUDI_MAX_GROUPS)
    return "AUDI groupCount outside 1..64";
  if (audi->voiceCount != 0 && audi->voices == NULL)
    return "AUDI voiceCount nonzero with null voice table";
  if (audi->groupGains == NULL)
    return "AUDI group gain table is null";
  if (audi->nextInstanceCounter < 0)
    return "AUDI nextInstanceCounter is negative";
  if (audi->lastMusicInstance < -1 ||
      (audi->lastMusicInstance >= 0 &&
       (audi->lastMusicInstance < VSSNAP_AUDI_INSTANCE_ID_BASE ||
        audi->lastMusicInstance >= VSSNAP_AUDI_STREAM_INDEX_BASE)))
    return "AUDI lastMusicInstance outside native voice handle space";
  if ((audi->loadedAudioGroupMask & UINT64_C(1)) == 0)
    return "AUDI loadedAudioGroupMask lacks required base group bit";
  if (audi->groupCount < 64 &&
      (audi->loadedAudioGroupMask >> audi->groupCount) != 0)
    return "AUDI loadedAudioGroupMask has bits outside groupCount";
  if (!audi_finite(audi->listenerX) || !audi_finite(audi->listenerY) ||
      !audi_finite(audi->listenerZ) ||
      !audi_finite(audi->requestedMasterGain))
    return "AUDI listener/master scalar is not finite";
  for (uint32_t i = 0; i < VSSNAP_AUDI_LISTENER_COUNT; i++) {
    if (!audi_finite(audi->listenerGains[i]))
      return "AUDI listener gain is not finite";
  }
  for (uint32_t i = 0; i < audi->voiceCount; i++) {
    const VssnapAudiVoice *voice = &audi->voices[i];
    if (voice->instanceId < VSSNAP_AUDI_INSTANCE_ID_BASE ||
        voice->instanceId >= VSSNAP_AUDI_STREAM_INDEX_BASE)
      return "AUDI voice instanceId outside native voice handle space";
    if (voice->soundIndex < 0 ||
        voice->soundIndex >= VSSNAP_AUDI_STREAM_INDEX_BASE)
      return "AUDI voice soundIndex is negative or a stream handle";
    if (!chunk_bool(voice->playing) || !chunk_bool(voice->looping))
      return "AUDI voice bool payload invalid";
    if (!audi_finite(voice->positionSeconds) || voice->positionSeconds < 0.0f)
      return "AUDI voice positionSeconds invalid";
    if (!audi_finite(voice->gain) || !audi_finite(voice->pitch))
      return "AUDI voice gain/pitch is not finite";
    if (!audi_voice_fade_valid(voice))
      return "AUDI voice fade tuple invalid";
    for (uint32_t j = i + 1; j < audi->voiceCount; j++) {
      if (audi->voices[j].instanceId == voice->instanceId)
        return "AUDI duplicate voice instanceId";
    }
  }
  for (uint32_t i = 0; i < audi->groupCount; i++) {
    const VssnapAudiGroupGain *gain = &audi->groupGains[i];
    if (!audi_finite(gain->current) || !audi_finite(gain->start) ||
        !audi_finite(gain->target) || !audi_finite(gain->timeRemaining) ||
        !audi_finite(gain->totalTime))
      return "AUDI group gain tuple is not finite";
    if (gain->timeRemaining < 0.0f || gain->totalTime < 0.0f)
      return "AUDI group gain fade time is negative";
    if (gain->timeRemaining > gain->totalTime)
      return "AUDI group gain remaining time exceeds total time";
    if (gain->timeRemaining > 0.0f && gain->totalTime == 0.0f)
      return "AUDI group gain active fade lacks total time";
  }
  return NULL;
}

bool vssnap_audi_encode_wire(const VssnapAudi *audi, VssnapWireWriter *writer) {
  if (writer == NULL || vssnap_audi_validate_wire_shape(audi) != NULL)
    return false;
  if (!vssnap_wire_write_u32(writer, audi->voiceCount) ||
      !vssnap_wire_write_u32(writer, audi->groupCount) ||
      !vssnap_wire_write_u64(writer, audi->loadedAudioGroupMask) ||
      !chunk_write_i32(writer, audi->nextInstanceCounter) ||
      !chunk_write_i32(writer, audi->lastMusicInstance) ||
      !vssnap_wire_write_f32(writer, audi->listenerX) ||
      !vssnap_wire_write_f32(writer, audi->listenerY) ||
      !vssnap_wire_write_f32(writer, audi->listenerZ))
    return false;
  for (uint32_t i = 0; i < VSSNAP_AUDI_LISTENER_COUNT; i++) {
    if (!vssnap_wire_write_f32(writer, audi->listenerGains[i]))
      return false;
  }
  if (!vssnap_wire_write_f32(writer, audi->requestedMasterGain))
    return false;
  for (uint32_t i = 0; i < audi->voiceCount; i++) {
    const VssnapAudiVoice *voice = &audi->voices[i];
    if (!chunk_write_i32(writer, voice->instanceId) ||
        !chunk_write_i32(writer, voice->soundIndex) ||
        !vssnap_wire_write_f32(writer, voice->positionSeconds) ||
        !vssnap_wire_write_u8(writer, voice->playing) ||
        !vssnap_wire_write_u8(writer, voice->looping) ||
        !vssnap_wire_write_f32(writer, voice->gain) ||
        !vssnap_wire_write_f32(writer, voice->pitch) ||
        !vssnap_wire_write_f32(writer, voice->fadeStartGain) ||
        !vssnap_wire_write_f32(writer, voice->fadeTargetGain) ||
        !vssnap_wire_write_f32(writer, voice->fadeTimeRemainingSeconds) ||
        !vssnap_wire_write_f32(writer, voice->fadeTotalTimeSeconds))
      return false;
  }
  for (uint32_t i = 0; i < audi->groupCount; i++) {
    const VssnapAudiGroupGain *gain = &audi->groupGains[i];
    if (!vssnap_wire_write_f32(writer, gain->current) ||
        !vssnap_wire_write_f32(writer, gain->start) ||
        !vssnap_wire_write_f32(writer, gain->target) ||
        !vssnap_wire_write_f32(writer, gain->timeRemaining) ||
        !vssnap_wire_write_f32(writer, gain->totalTime))
      return false;
  }
  return !writer->error;
}

void vssnap_audi_free(VssnapAudi *audi) {
  if (audi == NULL)
    return;
  free(audi->voices);
  free(audi->groupGains);
  free(audi);
}

bool vssnap_audi_decode_wire(const uint8_t *bytes, size_t len,
                             VssnapAudi **outAudi) {
  return vssnap_audi_decode_wire_ex(bytes, len, outAudi, NULL);
}

bool vssnap_audi_decode_wire_ex(const uint8_t *bytes, size_t len,
                                VssnapAudi **outAudi,
                                const char **outReason) {
  if (outReason != NULL)
    *outReason = "unknown AUDI decode failure";
  if (bytes == NULL || outAudi == NULL) {
    if (outReason != NULL)
      *outReason = "AUDI decode argument is null";
    return false;
  }
  *outAudi = NULL;
  if (len > VSSNAP_AUDI_MAX_DECODE_BYTES) {
    if (outReason != NULL)
      *outReason = "AUDI payload exceeds decode byte cap";
    return false;
  }
  if (len < 56u) {
    if (outReason != NULL)
      *outReason = "AUDI payload truncated";
    return false;
  }

  VssnapWireReader reader;
  vssnap_wire_reader_init(&reader, bytes, len);
  uint32_t voiceCount = 0;
  uint32_t groupCount = 0;
  if (!vssnap_wire_read_u32(&reader, &voiceCount) ||
      !vssnap_wire_read_u32(&reader, &groupCount)) {
    if (outReason != NULL)
      *outReason = "AUDI payload truncated";
    return false;
  }
  if (voiceCount > VSSNAP_AUDI_MAX_VOICES || groupCount == 0 ||
      groupCount > VSSNAP_AUDI_MAX_GROUPS) {
    if (outReason != NULL)
      *outReason = "AUDI counts exceed schema caps";
    return false;
  }
  uint64_t expected = UINT64_C(56) + (uint64_t)voiceCount * UINT64_C(38) +
                      (uint64_t)groupCount * UINT64_C(20);
  if ((uint64_t)len != expected) {
    if (outReason != NULL)
      *outReason = "AUDI payload length does not exactly match counts";
    return false;
  }

  VssnapAudi *audi = calloc(1, sizeof(*audi));
  if (audi == NULL) {
    if (outReason != NULL)
      *outReason = "AUDI allocation failed";
    return false;
  }
  audi->voiceCount = voiceCount;
  audi->groupCount = groupCount;
  if (voiceCount != 0) {
    audi->voices = calloc(voiceCount, sizeof(*audi->voices));
  }
  audi->groupGains = calloc(groupCount, sizeof(*audi->groupGains));
  if ((voiceCount != 0 && audi->voices == NULL) || audi->groupGains == NULL) {
    vssnap_audi_free(audi);
    if (outReason != NULL)
      *outReason = "AUDI table allocation failed";
    return false;
  }

  uint32_t nextCounterRaw = 0;
  uint32_t lastMusicRaw = 0;
  bool readOk = vssnap_wire_read_u64(&reader, &audi->loadedAudioGroupMask) &&
                vssnap_wire_read_u32(&reader, &nextCounterRaw) &&
                vssnap_wire_read_u32(&reader, &lastMusicRaw) &&
                vssnap_wire_read_f32(&reader, &audi->listenerX) &&
                vssnap_wire_read_f32(&reader, &audi->listenerY) &&
                vssnap_wire_read_f32(&reader, &audi->listenerZ);
  for (uint32_t i = 0; readOk && i < VSSNAP_AUDI_LISTENER_COUNT; i++)
    readOk = vssnap_wire_read_f32(&reader, &audi->listenerGains[i]);
  readOk = readOk &&
           vssnap_wire_read_f32(&reader, &audi->requestedMasterGain);
  for (uint32_t i = 0; readOk && i < voiceCount; i++) {
    VssnapAudiVoice *voice = &audi->voices[i];
    uint32_t instanceRaw = 0;
    uint32_t soundRaw = 0;
    readOk = vssnap_wire_read_u32(&reader, &instanceRaw) &&
             vssnap_wire_read_u32(&reader, &soundRaw) &&
             vssnap_wire_read_f32(&reader, &voice->positionSeconds) &&
             vssnap_wire_read_u8(&reader, &voice->playing) &&
             vssnap_wire_read_u8(&reader, &voice->looping) &&
             vssnap_wire_read_f32(&reader, &voice->gain) &&
             vssnap_wire_read_f32(&reader, &voice->pitch) &&
             vssnap_wire_read_f32(&reader, &voice->fadeStartGain) &&
             vssnap_wire_read_f32(&reader, &voice->fadeTargetGain) &&
             vssnap_wire_read_f32(&reader, &voice->fadeTimeRemainingSeconds) &&
             vssnap_wire_read_f32(&reader, &voice->fadeTotalTimeSeconds);
    voice->instanceId = (int32_t)instanceRaw;
    voice->soundIndex = (int32_t)soundRaw;
  }
  for (uint32_t i = 0; readOk && i < groupCount; i++) {
    VssnapAudiGroupGain *gain = &audi->groupGains[i];
    readOk = vssnap_wire_read_f32(&reader, &gain->current) &&
             vssnap_wire_read_f32(&reader, &gain->start) &&
             vssnap_wire_read_f32(&reader, &gain->target) &&
             vssnap_wire_read_f32(&reader, &gain->timeRemaining) &&
             vssnap_wire_read_f32(&reader, &gain->totalTime);
  }
  if (!readOk) {
    vssnap_audi_free(audi);
    if (outReason != NULL)
      *outReason = "AUDI payload truncated";
    return false;
  }
  audi->nextInstanceCounter = (int32_t)nextCounterRaw;
  audi->lastMusicInstance = (int32_t)lastMusicRaw;
  const char *failure = vssnap_audi_validate_wire_shape(audi);
  if (failure != NULL) {
    vssnap_audi_free(audi);
    if (outReason != NULL)
      *outReason = failure;
    return false;
  }
  *outAudi = audi;
  return true;
}
