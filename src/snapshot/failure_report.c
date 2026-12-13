#include "snapshot/failure_report.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <time.h>

#ifdef _WIN32
#include <direct.h>
#endif

#include "gettime.h"
#include "log.h"
#include "snapshot/sha256.h"
#include "utils.h"

/* The report/dump writers below deliberately accept only the caller-owned
 * decoded snapshot. A post-teardown runner has currentRoom == nullptr and its
 * instance pools already freed; reaching into it here (for example through
 * Runner_dumpStateJson, which dereferences currentRoom at runner.c:4997)
 * segfaults the exact failure path that exists to be observable. */

static void failure_report_hex(const uint8_t *bytes, size_t len, char *out,
                               size_t outSize) {
  static const char digits[] = "0123456789abcdef";
  size_t needed = len * 2 + 1;
  if (outSize < needed) {
    if (outSize > 0)
      out[0] = '\0';
    return;
  }
  for (size_t i = 0; i < len; i++) {
    out[i * 2] = digits[bytes[i] >> 4];
    out[i * 2 + 1] = digits[bytes[i] & 0x0F];
  }
  out[len * 2] = '\0';
}

static void failure_report_write_json_string(FILE *file, const char *value) {
  fputc('"', file);
  if (value != nullptr) {
    for (const unsigned char *cursor = (const unsigned char *)value;
         *cursor != '\0'; cursor++) {
      switch (*cursor) {
      case '"':
        fputs("\\\"", file);
        break;
      case '\\':
        fputs("\\\\", file);
        break;
      case '\b':
        fputs("\\b", file);
        break;
      case '\f':
        fputs("\\f", file);
        break;
      case '\n':
        fputs("\\n", file);
        break;
      case '\r':
        fputs("\\r", file);
        break;
      case '\t':
        fputs("\\t", file);
        break;
      default:
        if (*cursor < 0x20)
          fprintf(file, "\\u%04x", (unsigned int)*cursor);
        else
          fputc(*cursor, file);
        break;
      }
    }
  }
  fputc('"', file);
}

static bool failure_report_mkdir(const char *path) {
#ifdef _WIN32
  if (_mkdir(path) == 0)
    return true;
#else
  if (mkdir(path, 0755) == 0)
    return true;
#endif
  struct stat st;
  return stat(path, &st) == 0 && (st.st_mode & S_IFMT) == S_IFDIR;
}

/* Recursive best-effort mkdir -p for the small fixed failure tree layout. */
static bool failure_report_mkpath(const char *path) {
  char copy[1024];
  size_t len = strlen(path);
  if (len >= sizeof(copy))
    return false;
  memcpy(copy, path, len + 1);
  for (char *cursor = copy + 1; *cursor != '\0'; cursor++) {
    if (*cursor == '/') {
      *cursor = '\0';
      if (!failure_report_mkdir(copy))
        return false;
      *cursor = '/';
    }
  }
  return failure_report_mkdir(copy);
}

static char *failure_report_join(const char *directory, const char *leaf) {
  size_t length = strlen(directory) + strlen(leaf) + 2;
  char *path = (char *)safeMalloc(length);
  snprintf(path, length, "%s/%s", directory, leaf);
  return path;
}

static bool failure_report_sha256_file(const char *path, uint8_t out32[32]) {
  FILE *file = fopen(path, "rb");
  if (file == nullptr)
    return false;
  Sha256 ctx;
  sha256_init(&ctx);
  uint8_t buffer[16384];
  size_t bytesRead;
  while ((bytesRead = fread(buffer, 1, sizeof(buffer), file)) > 0) {
    sha256_update(&ctx, buffer, bytesRead);
  }
  bool ok = ferror(file) == 0;
  fclose(file);
  if (!ok)
    return false;
  sha256_final(&ctx, out32);
  return true;
}

typedef struct {
  const char *fourcc;
  const uint8_t *bytes;
  size_t len;
} FailureChunkSlice;

static bool failure_report_write_report(
    const char *path, const char *slotId, const char *checkpointId,
    const char *stage, const char *invariant, const char *engineCommit,
    const SemanticSnapshot *snapshot, const char *artifactPath, uint64_t stamp,
    size_t chunkCount, size_t totalChunkBytes) {
  FILE *file = fopen(path, "wb");
  if (file == nullptr)
    return false;

  uint8_t artifactDigest[32];
  bool hasArtifactDigest =
      artifactPath != nullptr &&
      failure_report_sha256_file(artifactPath, artifactDigest);
  char artifactHex[65];
  artifactHex[0] = '\0';
  if (hasArtifactDigest)
    failure_report_hex(artifactDigest, 32, artifactHex, sizeof(artifactHex));
  char donorHex[65];
  failure_report_hex(snapshot != nullptr ? snapshot->meta.donorSha256
                                         : (const uint8_t[32]){0},
                     32, donorHex, sizeof(donorHex));

  int32_t instanceCount = snapshot != nullptr && snapshot->inst != nullptr
                              ? (int32_t)snapshot->inst->instanceCount
                              : -1;
  int32_t frameCount = snapshot != nullptr && snapshot->inst != nullptr
                           ? snapshot->inst->frameCount
                           : -1;
  int32_t roomIndex = snapshot != nullptr && snapshot->room != nullptr
                          ? snapshot->room->currentRoomIndex
                          : -1;
  uint64_t captureFrame = snapshot != nullptr ? snapshot->meta.captureFrame : 0;
  uint32_t schemaMajor = snapshot != nullptr ? snapshot->meta.schemaMajor : 0;
  uint32_t schemaMinor = snapshot != nullptr ? snapshot->meta.schemaMinor : 0;

  fputs("{\"version\":1,\"slot_id\":", file);
  failure_report_write_json_string(file, slotId);
  fputs(",\"checkpoint_id\":", file);
  failure_report_write_json_string(file, checkpointId);
  fputs(",\"stage\":", file);
  failure_report_write_json_string(file, stage);
  fputs(",\"invariant\":", file);
  failure_report_write_json_string(file, invariant);
  fputs(",\"engine_version\":", file);
  failure_report_write_json_string(file, engineCommit);
  fprintf(file, ",\"schema_major\":%u,\"schema_minor\":%u",
          (unsigned)schemaMajor, (unsigned)schemaMinor);
  fprintf(file, ",\"capture_frame\":%llu,\"failure_stamp\":%llu",
          (unsigned long long)captureFrame, (unsigned long long)stamp);
  fputs(",\"artifact_sha256\":", file);
  failure_report_write_json_string(file, hasArtifactDigest ? artifactHex : "");
  fputs(",\"donor_sha256\":", file);
  failure_report_write_json_string(file, donorHex);
  fprintf(file,
          ",\"prepared_inventory\":{\"instance_count\":%d,\"frame_count\":%d,"
          "\"current_room_index\":%d,"
          "\"chunk_count\":%zu,\"total_chunk_bytes\":%zu}",
          (int)instanceCount, (int)frameCount, (int)roomIndex, chunkCount,
          totalChunkBytes);
  fputs("}\n", file);
  return fclose(file) == 0;
}

static bool failure_report_write_dump(const char *path,
                                      const SemanticSnapshot *snapshot,
                                      const FailureChunkSlice *chunks,
                                      size_t chunkCount) {
  FILE *file = fopen(path, "wb");
  if (file == nullptr)
    return false;

  /* The dump is the prepared snapshot's inventory serialized from its decoded
   * POD forms and committed byte slices. It is intentionally self-describing
   * so a torn-down reproduction needs no live engine to be interpretable. */
  fputs("{\"version\":1,\"meta\":{", file);
  if (snapshot != nullptr) {
    char donorHex[65];
    failure_report_hex(snapshot->meta.donorSha256, 32, donorHex,
                       sizeof(donorHex));
    fprintf(file,
            "\"schema_major\":%u,\"schema_minor\":%u,\"capture_frame\":%llu,"
            "\"semantic_feature_flags\":%llu",
            (unsigned)snapshot->meta.schemaMajor,
            (unsigned)snapshot->meta.schemaMinor,
            (unsigned long long)snapshot->meta.captureFrame,
            (unsigned long long)snapshot->meta.semanticFeatureFlags);
    fputs(",\"donor_sha256\":", file);
    failure_report_write_json_string(file, donorHex);
    fputs(",\"engine_commit\":", file);
    failure_report_write_json_string(file, snapshot->meta.engineCommit);
    fputs(",\"capture_lane\":", file);
    failure_report_write_json_string(file, snapshot->meta.captureLane);
  }
  fputs("}", file);

  if (snapshot != nullptr && snapshot->inst != nullptr) {
    fprintf(file,
            ",\"instances\":{\"instance_count\":%u,\"static_entry_count\":%u,"
            "\"frame_count\":%d}",
            (unsigned)snapshot->inst->instanceCount,
            (unsigned)snapshot->inst->staticEntryCount,
            snapshot->inst->frameCount);
  }
  if (snapshot != nullptr && snapshot->room != nullptr) {
    fprintf(file, ",\"room\":{\"current_room_index\":%d}",
            snapshot->room->currentRoomIndex);
  }

  fputs(",\"chunks\":[", file);
  for (size_t i = 0; i < chunkCount; i++) {
    uint8_t digest[32];
    char hex[65];
    sha256(chunks[i].bytes, chunks[i].len, digest);
    failure_report_hex(digest, 32, hex, sizeof(hex));
    fprintf(file, "%s{\"fourcc\":", i == 0 ? "" : ",");
    failure_report_write_json_string(file, chunks[i].fourcc);
    fprintf(file, ",\"bytes\":%zu,\"sha256\":", chunks[i].len);
    failure_report_write_json_string(file, hex);
    fputs("}", file);
  }
  fputs("]}\n", file);
  return fclose(file) == 0;
}

bool FailureReport_writeSemanticInstallFailure(
    const char *saveStateDir, const char *slotId, const char *checkpointId,
    const char *stage, const char *invariant, const char *engineCommit,
    const SemanticSnapshot *snapshot, const char *artifactPath,
    char *outDirPath, size_t outDirPathSize) {
  if (saveStateDir == nullptr)
    return false;

  uint64_t stamp = nowRealtimeNanos();
  char stampLeaf[64];
  snprintf(stampLeaf, sizeof(stampLeaf), "%llu", (unsigned long long)stamp);
  char *failuresRoot = failure_report_join(saveStateDir, "failures");
  char *failureDir = failure_report_join(failuresRoot, stampLeaf);
  bool ok = failure_report_mkpath(failureDir);
  if (!ok) {
    logError("SaveState: could not create failure report directory %s\n",
             failureDir);
    free(failuresRoot);
    free(failureDir);
    return false;
  }

  const FailureChunkSlice chunks[] = {
      {"GRPH", snapshot != nullptr ? snapshot->grphBytes : nullptr,
       snapshot != nullptr ? snapshot->grphLen : 0},
      {"INST", snapshot != nullptr ? snapshot->instBytes : nullptr,
       snapshot != nullptr ? snapshot->instLen : 0},
      {"DSCR", snapshot != nullptr ? snapshot->dscrBytes : nullptr,
       snapshot != nullptr ? snapshot->dscrLen : 0},
      {"FILE", snapshot != nullptr ? snapshot->fileBytes : nullptr,
       snapshot != nullptr ? snapshot->fileLen : 0},
      {"TIME", snapshot != nullptr ? snapshot->timeBytes : nullptr,
       snapshot != nullptr ? snapshot->timeLen : 0},
      {"INPT", snapshot != nullptr ? snapshot->inptBytes : nullptr,
       snapshot != nullptr ? snapshot->inptLen : 0},
      {"ROOM", snapshot != nullptr ? snapshot->roomBytes : nullptr,
       snapshot != nullptr ? snapshot->roomLen : 0},
      {"VSPC", snapshot != nullptr ? snapshot->vspcBytes : nullptr,
       snapshot != nullptr ? snapshot->vspcLen : 0},
      {"DIGS", snapshot != nullptr ? snapshot->digsBytes : nullptr,
       snapshot != nullptr ? snapshot->digsLen : 0},
  };
  size_t chunkCount = sizeof(chunks) / sizeof(chunks[0]);
  size_t totalChunkBytes = 0;
  for (size_t i = 0; i < chunkCount; i++)
    totalChunkBytes += chunks[i].len;

  char *reportPath = failure_report_join(failureDir, "report.json");
  char *dumpPath = failure_report_join(failureDir, "dump.json");
  bool reportOk = failure_report_write_report(
      reportPath, slotId, checkpointId, stage, invariant, engineCommit,
      snapshot, artifactPath, stamp, chunkCount, totalChunkBytes);
  bool dumpOk =
      failure_report_write_dump(dumpPath, snapshot, chunks, chunkCount);
  if (!reportOk || !dumpOk) {
    logError("SaveState: failure report write incomplete under %s\n",
             failureDir);
  } else {
    logInfo("SaveState: wrote semantic install failure report at %s\n",
            failureDir);
  }

  if (outDirPath != nullptr && outDirPathSize > 0) {
    snprintf(outDirPath, outDirPathSize, "%s", failureDir);
  }
  free(reportPath);
  free(dumpPath);
  free(failuresRoot);
  free(failureDir);
  return reportOk && dumpOk;
}
