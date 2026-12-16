// test_loop_reconciliation.c - blackbox end-to-end proof of the v2 semantic
// restore loop reconciliation: frame-count continuity, recorder reload
// lineage, consumed[] rewind immunity, held-input neutralization, and the
// capture-restore-capture round trip. The harness forks the real engine
// binary against the donor game and drives the six-step v2 restore handshake
// from an in-process controller thread over the control-directory file
// protocol, exactly like the Python control plane.

#include "input_recording.h"
#include "json_reader.h"
#include "log.h"
#include "snapshot/vssnap.h"
#include "stb_ds.h"

#include <errno.h>
#include <fcntl.h>
#include <math.h>
#include <pthread.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/types.h>

#ifndef _WIN32
#include <signal.h>
#include <sys/wait.h>
#include <unistd.h>
#endif

void platformLog(const logType type, const char *format, va_list va) {
  (void)type;
  vfprintf(stderr, format, va);
}

#define CHECK(cond, ...)                                                       \
  do {                                                                         \
    if (!(cond)) {                                                             \
      fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                     \
      fprintf(stderr, __VA_ARGS__);                                            \
      fputc('\n', stderr);                                                     \
      return false;                                                            \
    }                                                                          \
  } while (0)

#define CHECK_MAIN(cond, ...)                                                  \
  do {                                                                         \
    if (!(cond)) {                                                             \
      fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__);                     \
      fprintf(stderr, __VA_ARGS__);                                            \
      fputc('\n', stderr);                                                     \
      return 1;                                                                \
    }                                                                          \
  } while (0)

#ifndef LOOP_RECON_ENGINE_BIN
#define LOOP_RECON_ENGINE_BIN "butterscotch"
#endif
#ifndef LOOP_RECON_DONOR_DIR
#define LOOP_RECON_DONOR_DIR "../original"
#endif
#ifndef LOOP_RECON_INPUTS
#define LOOP_RECON_INPUTS "../tests/corpus/mid-battle-inputs.v2.json"
#endif
#ifndef LOOP_RECON_TIMELOG
#define LOOP_RECON_TIMELOG "../tests/corpus/mid-battle-time.v2.json"
#endif
#ifndef LOOP_RECON_OUT_DIR
#define LOOP_RECON_OUT_DIR "loop-recon-e2e"
#endif

/* ====[ small utilities ]==== */

static bool file_exists(const char *path) {
  struct stat st;
  return stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

static void mkdirs(const char *path) {
  char copy[4096];
  size_t length = strlen(path);
  if (length == 0 || length >= sizeof(copy))
    return;
  memcpy(copy, path, length + 1);
  for (char *cursor = copy + 1; *cursor != '\0'; cursor++) {
    if (*cursor == '/') {
      *cursor = '\0';
      mkdir(copy, 0755);
      *cursor = '/';
    }
  }
  mkdir(copy, 0755);
}

static bool copy_file(const char *src, const char *dst) {
  FILE *in = fopen(src, "rb");
  if (in == nullptr)
    return false;
  FILE *out = fopen(dst, "wb");
  if (out == nullptr) {
    fclose(in);
    return false;
  }
  char buffer[16384];
  size_t readCount;
  bool ok = true;
  while ((readCount = fread(buffer, 1, sizeof(buffer), in)) > 0) {
    if (fwrite(buffer, 1, readCount, out) != readCount) {
      ok = false;
      break;
    }
  }
  if (fclose(out) != 0)
    ok = false;
  fclose(in);
  return ok;
}

static char *read_entire_file(const char *path, size_t *outLen) {
  FILE *file = fopen(path, "rb");
  if (file == nullptr)
    return nullptr;
  if (fseek(file, 0, SEEK_END) != 0) {
    fclose(file);
    return nullptr;
  }
  long size = ftell(file);
  if (size < 0 || fseek(file, 0, SEEK_SET) != 0) {
    fclose(file);
    return nullptr;
  }
  char *contents = (char *)malloc((size_t)size + 1);
  if (fread(contents, 1, (size_t)size, file) != (size_t)size) {
    free(contents);
    fclose(file);
    return nullptr;
  }
  fclose(file);
  contents[size] = '\0';
  if (outLen != nullptr)
    *outLen = (size_t)size;
  return contents;
}

static void write_file_atomic(const char *finalPath, const char *contents) {
  char tempPath[4096];
  snprintf(tempPath, sizeof(tempPath), "%s.tmp", finalPath);
  FILE *file = fopen(tempPath, "wb");
  if (file == nullptr)
    return;
  fputs(contents, file);
  if (fclose(file) != 0) {
    remove(tempPath);
    return;
  }
  if (rename(tempPath, finalPath) != 0) {
    remove(finalPath);
    rename(tempPath, finalPath);
  }
}

/* Minimal flat JSON string/number field extraction for controller-facing
 * parsing of engine-written control files. The engine emission format is a
 * single flat object; control files the harness itself writes are flat too. */
static bool json_extract_string(const char *json, const char *key, char *out,
                                size_t outSize) {
  char pattern[128];
  snprintf(pattern, sizeof(pattern), "\"%s\":", key);
  const char *hit = strstr(json, pattern);
  if (hit == nullptr) {
    // The engine writer emits no space; tolerate one for robustness.
    snprintf(pattern, sizeof(pattern), "\"%s\": ", key);
    hit = strstr(json, pattern);
  }
  if (hit == nullptr)
    return false;
  const char *cursor = strchr(hit + strlen(pattern), '"');
  if (cursor == nullptr)
    return false;
  cursor++;
  const char *end = strchr(cursor, '"');
  if (end == nullptr)
    return false;
  size_t length = (size_t)(end - cursor);
  if (length >= outSize)
    length = outSize - 1;
  memcpy(out, cursor, length);
  out[length] = '\0';
  return true;
}

static bool json_extract_int(const char *json, const char *key,
                             long long *out) {
  char pattern[128];
  snprintf(pattern, sizeof(pattern), "\"%s\":", key);
  const char *hit = strstr(json, pattern);
  if (hit == nullptr) {
    snprintf(pattern, sizeof(pattern), "\"%s\": ", key);
    hit = strstr(json, pattern);
  }
  if (hit == nullptr)
    return false;
  const char *cursor = hit + strlen(pattern);
  char *endPtr = nullptr;
  long long value = strtoll(cursor, &endPtr, 10);
  if (endPtr == cursor)
    return false;
  *out = value;
  return true;
}

/* ====[ controller thread ]==== */

#define MAX_OP_LOG 64
#define MAX_SLOT_NAME 64

typedef struct {
  char operation[16];
  char slot[MAX_SLOT_NAME];
  long long frameCount;
  long long runnerFrame;
} ControllerOp;

typedef struct {
  char controlDir[4096];
  char slotsDir[4096];
  volatile int stop;
  volatile int failed;
  ControllerOp ops[MAX_OP_LOG];
  volatile int opCount;
  pthread_mutex_t lock;
} ControllerState;

static void controller_log_op(ControllerState *state, const char *operation,
                              const char *slot, long long frameCount,
                              long long runnerFrame) {
  pthread_mutex_lock(&state->lock);
  if (state->opCount < MAX_OP_LOG) {
    ControllerOp *op = &state->ops[state->opCount];
    snprintf(op->operation, sizeof(op->operation), "%s", operation);
    snprintf(op->slot, sizeof(op->slot), "%s", slot != nullptr ? slot : "");
    op->frameCount = frameCount;
    op->runnerFrame = runnerFrame;
    state->opCount++;
  }
  pthread_mutex_unlock(&state->lock);
}

static int controller_count_op(ControllerState *state, const char *operation,
                               const char *slot) {
  pthread_mutex_lock(&state->lock);
  int count = 0;
  for (int i = 0; i < state->opCount; i++) {
    if (strcmp(state->ops[i].operation, operation) == 0 &&
        (slot == nullptr || strcmp(state->ops[i].slot, slot) == 0)) {
      count++;
    }
  }
  pthread_mutex_unlock(&state->lock);
  return count;
}

static void controller_write_correlated(ControllerState *state,
                                        const char *leaf, const char *requestId,
                                        const char *operation) {
  char path[4096];
  snprintf(path, sizeof(path), "%s/%s", state->controlDir, leaf);
  char body[2048];
  snprintf(body, sizeof(body),
           "{\"version\":2,\"request_id\":\"%s\",\"operation\":\"%s\"}\n",
           requestId, operation);
  write_file_atomic(path, body);
}

/* Wait for one correlated engine-produced handshake file to appear and then
 * vanish-cleanup semantics: the harness deletes what it consumes, mirroring
 * the Python controller. Returns true when found before the deadline. */
static bool controller_wait_file(ControllerState *state, const char *leaf,
                                 const char *requestId, const char *operation,
                                 int timeoutMs) {
  char path[4096];
  snprintf(path, sizeof(path), "%s/%s", state->controlDir, leaf);
  int waited = 0;
  while (waited < timeoutMs && !state->stop) {
    if (file_exists(path)) {
      size_t len = 0;
      char *contents = (char *)read_entire_file(path, &len);
      if (contents != nullptr) {
        char id[128];
        char op[32];
        bool idOk = json_extract_string(contents, "request_id", id, sizeof(id));
        bool opOk = json_extract_string(contents, "operation", op, sizeof(op));
        free(contents);
        if (idOk && opOk && strcmp(id, requestId) == 0 &&
            strcmp(op, operation) == 0) {
          remove(path);
          return true;
        }
      }
    }
    usleep(4000);
    waited += 4;
  }
  return false;
}

static void controller_handle_capture(
    ControllerState *state, const char *operation, const char *requestId,
    const char *slot, const char *stagingPath, const char *inputLog,
    const char *timeLog, long long frameCount, long long runnerFrame) {
  char slotDir[4096];
  snprintf(slotDir, sizeof(slotDir), "%s/%s", state->slotsDir, slot);
  mkdirs(slotDir);

  char dst[4096];
  bool ok = true;
  if (stagingPath != nullptr && stagingPath[0] != '\0') {
    snprintf(dst, sizeof(dst), "%s/semantic.vssnap", slotDir);
    ok = copy_file(stagingPath, dst);
  }
  if (ok && inputLog != nullptr && inputLog[0] != '\0') {
    snprintf(dst, sizeof(dst), "%s/input_recording.json", slotDir);
    ok = copy_file(inputLog, dst);
  }
  if (ok && timeLog != nullptr && timeLog[0] != '\0') {
    snprintf(dst, sizeof(dst), "%s/time_log.json", slotDir);
    ok = copy_file(timeLog, dst);
  }
  if (ok) {
    snprintf(dst, sizeof(dst), "%s/frame_count.txt", slotDir);
    char frameText[64];
    snprintf(frameText, sizeof(frameText), "%lld\n", frameCount);
    write_file_atomic(dst, frameText);
  }
  if (ok) {
    controller_log_op(state, operation, slot, frameCount, runnerFrame);
    controller_write_correlated(state, "response.ok", requestId, operation);
  } else {
    state->failed = 1;
    controller_write_correlated(state, "response.error", requestId, operation);
  }
}

static void controller_handle_load(ControllerState *state,
                                   const char *requestId, const char *slot,
                                   long long frameCount,
                                   long long runnerFrame) {
  char slotDir[4096];
  snprintf(slotDir, sizeof(slotDir), "%s/%s", state->slotsDir, slot);
  char semanticPath[4096];
  char inputPath[4096];
  char timePath[4096];
  snprintf(semanticPath, sizeof(semanticPath), "%s/semantic.vssnap", slotDir);
  snprintf(inputPath, sizeof(inputPath), "%s/input_recording.json", slotDir);
  snprintf(timePath, sizeof(timePath), "%s/time_log.json", slotDir);
  if (!file_exists(semanticPath) || !file_exists(inputPath) ||
      !file_exists(timePath)) {
    state->failed = 1;
    controller_write_correlated(state, "response.error", requestId, "load");
    return;
  }

  char checkpointId[128];
  snprintf(checkpointId, sizeof(checkpointId), "%s-checkpoint", slot);
  char planPath[4096];
  snprintf(planPath, sizeof(planPath), "%s/restore_plan.json",
           state->controlDir);
  char plan[8192];
  snprintf(
      plan, sizeof(plan),
      "{\"version\":2,\"request_id\":\"%s\",\"operation\":\"load\",\"slot_id\":"
      "\"%s\","
      "\"checkpoint_id\":\"%s\",\"semantic_object_path\":\"%s\","
      "\"sandbox_generation_id\":\"gen-harness-1\",\"meta_mode\":\"invisible\","
      "\"input_recording_path\":\"%s\",\"time_log_path\":\"%s\"}\n",
      requestId, slot, checkpointId, semanticPath, inputPath, timePath);
  write_file_atomic(planPath, plan);

  if (!controller_wait_file(state, "restore_decoded.ok", requestId, "load",
                            30000)) {
    state->failed = 1;
    return;
  }
  controller_write_correlated(state, "sandbox_swapped.ok", requestId, "load");
  if (!controller_wait_file(state, "restore_committed.ok", requestId, "load",
                            30000)) {
    state->failed = 1;
    return;
  }
  controller_log_op(state, "load", slot, frameCount, runnerFrame);
  controller_write_correlated(state, "response.ok", requestId, "load");
}

static void *controller_thread_main(void *opaque) {
  ControllerState *state = (ControllerState *)opaque;
  char requestPath[4096];
  snprintf(requestPath, sizeof(requestPath), "%s/request.json",
           state->controlDir);
  while (!state->stop) {
    if (file_exists(requestPath)) {
      size_t len = 0;
      char *contents = (char *)read_entire_file(requestPath, &len);
      if (contents != nullptr && len > 0) {
        char operation[32] = {0};
        char requestId[128] = {0};
        char slot[MAX_SLOT_NAME] = {0};
        char staging[4096] = {0};
        char inputLog[4096] = {0};
        char timeLog[4096] = {0};
        long long frameCount = -1;
        long long runnerFrame = -1;
        bool opOk = json_extract_string(contents, "operation", operation,
                                        sizeof(operation));
        bool idOk = json_extract_string(contents, "request_id", requestId,
                                        sizeof(requestId));
        json_extract_string(contents, "selected_slot", slot, sizeof(slot));
        json_extract_string(contents, "semantic_object_path", staging,
                            sizeof(staging));
        json_extract_string(contents, "input_log", inputLog, sizeof(inputLog));
        json_extract_string(contents, "time_log", timeLog, sizeof(timeLog));
        json_extract_int(contents, "frame_count", &frameCount);
        json_extract_int(contents, "runner_frame", &runnerFrame);
        if (opOk && idOk) {
          // Consume the request before answering: the protocol is
          // single-request-at-a-time and the engine never publishes
          // a second request while one is active.
          remove(requestPath);
          if (strcmp(operation, "snapshot") == 0 ||
              strcmp(operation, "autosave") == 0) {
            controller_handle_capture(state, operation, requestId, slot,
                                      staging, inputLog, timeLog, frameCount,
                                      runnerFrame);
          } else if (strcmp(operation, "select") == 0) {
            controller_log_op(state, "select", slot, frameCount, runnerFrame);
            controller_write_correlated(state, "response.ok", requestId,
                                        operation);
          } else if (strcmp(operation, "load") == 0) {
            controller_handle_load(state, requestId, slot, frameCount,
                                   runnerFrame);
          } else {
            state->failed = 1;
          }
        } else {
          free(contents);
          usleep(4000);
          continue;
        }
        free(contents);
        continue;
      }
    }
    usleep(4000);
  }
  return nullptr;
}

static bool controller_start(ControllerState *state, const char *controlDir,
                             const char *slotsDir) {
  memset(state, 0, sizeof(*state));
  snprintf(state->controlDir, sizeof(state->controlDir), "%s", controlDir);
  snprintf(state->slotsDir, sizeof(state->slotsDir), "%s", slotsDir);
  pthread_mutex_init(&state->lock, nullptr);
  pthread_t thread;
  if (pthread_create(&thread, nullptr, controller_thread_main, state) != 0)
    return false;
  pthread_detach(thread);
  return true;
}

static void controller_stop(ControllerState *state) {
  state->stop = 1;
  // Give the thread a moment to leave a blocking file wait.
  usleep(50000);
  pthread_mutex_destroy(&state->lock);
}

/* ====[ engine child driver ]==== */

// Scans a run log for a needle; used to pin that hermetic save-area reads
// never hid donor-faithful data during the lane (the positive-list splice is
// load-bearing, not decorative).
static bool log_contains(const char *path, const char *needle) {
  FILE *f = fopen(path, "rb");
  if (f == nullptr)
    return false;
  fseek(f, 0, SEEK_END);
  long size = ftell(f);
  fseek(f, 0, SEEK_SET);
  if (size <= 0 || size > 64 * 1024 * 1024) {
    fclose(f);
    return false;
  }
  char *buf = (char *)malloc((size_t)size + 1);
  if (buf == nullptr) {
    fclose(f);
    return false;
  }
  size_t got = fread(buf, 1, (size_t)size, f);
  fclose(f);
  buf[got] = ' ';
  bool found = strstr(buf, needle) != nullptr;
  free(buf);
  return found;
}

typedef struct {
  const char *argv[64];
  int argc;
} EngineArgs;

static void engine_arg(EngineArgs *args, const char *value) {
  args->argv[args->argc++] = value;
}

static int spawn_engine(EngineArgs *args, const char *runLogPath,
                        int timeoutMs) {
  unlink(runLogPath);
  int logFd = open(runLogPath, O_WRONLY | O_CREAT | O_TRUNC, 0644);
  if (logFd < 0)
    return -1;
  pid_t pid = fork();
  if (pid < 0) {
    close(logFd);
    return -1;
  }
  if (pid == 0) {
    dup2(logFd, STDOUT_FILENO);
    dup2(logFd, STDERR_FILENO);
    if (chdir(LOOP_RECON_DONOR_DIR) != 0)
      _exit(127);
    execv(LOOP_RECON_ENGINE_BIN, (char *const *)args->argv);
    _exit(127);
  }
  close(logFd);
  int status = 0;
  int waitedMs = 0;
  while (true) {
    pid_t result = waitpid(pid, &status, WNOHANG);
    if (result == pid)
      break;
    if (result < 0)
      return -1;
    if (waitedMs >= timeoutMs) {
      kill(pid, SIGKILL);
      waitpid(pid, &status, 0);
      return -1;
    }
    usleep(20000);
    waitedMs += 20;
  }
  if (!WIFEXITED(status))
    return -1;
  return WEXITSTATUS(status);
}

/* ====[ recording analysis helpers ]==== */

/* Segmented lineage proof helpers. The recorder no longer carries a full
 * 0..N-1 prefix after a restore: each accepted capture owns exactly one
 * immutable absolute-key segment, and the live file owns only the uncut tail.
 * These helpers scan the writer-produced JSON containers byte-wise, verify
 * that a chain of slot-specific segments covers 0..expected-1 exactly once,
 * and reconstruct the canonical dense-v2 monolith by concatenating the exact
 * frame-object byte slices. Strictly parsing that reconstruction with the
 * production player is the non-vacuous proof that no frames were lost,
 * duplicated, reordered, or spliced across the rewind lineage. */

typedef struct {
  int32_t frame;
  char *objectBytes;
  size_t objectLen;
} RecordingFrameSlice;

typedef struct {
  char *prefixBytes;
  size_t prefixLen;
  RecordingFrameSlice slices[4096];
  int32_t sliceCount;
} RecordingSegmentSlices;

static void recording_segment_slices_free(RecordingSegmentSlices *slices) {
  if (slices == nullptr)
    return;
  free(slices->prefixBytes);
  slices->prefixBytes = nullptr;
  for (int32_t i = 0; i < slices->sliceCount; i++) {
    free(slices->slices[i].objectBytes);
    slices->slices[i].objectBytes = nullptr;
  }
  slices->sliceCount = 0;
}

/* Extract the byte span through the opening brace of "frames" as the
 * canonical prefix (this carries version plus, for time logs, boot/init
 * provenance) and each frame object as an exact byte slice. The scanner is
 * generic JSON object matching rather than a line-format assumption, but it
 * deliberately preserves the exact object bytes instead of reserializing. */
static bool recording_segment_extract_slices(const char *path,
                                             RecordingSegmentSlices *out) {
  memset(out, 0, sizeof(*out));
  size_t len = 0;
  char *contents = (char *)read_entire_file(path, &len);
  if (contents == nullptr)
    return false;
  char *framesKey = strstr(contents, "\"frames\":{");
  if (framesKey == nullptr) {
    free(contents);
    return false;
  }
  size_t openOffset = (size_t)(framesKey - contents) + strlen("\"frames\":");
  if (openOffset >= len || contents[openOffset] != '{') {
    free(contents);
    return false;
  }
  out->prefixLen = openOffset + 1;
  out->prefixBytes = (char *)malloc(out->prefixLen + 1);
  if (out->prefixBytes == nullptr) {
    free(contents);
    return false;
  }
  memcpy(out->prefixBytes, contents, out->prefixLen);
  out->prefixBytes[out->prefixLen] = '\0';

  size_t pos = out->prefixLen;
  while (pos < len) {
    while (pos < len && (contents[pos] == ' ' || contents[pos] == '\n' ||
                         contents[pos] == '\r' || contents[pos] == '\t'))
      pos++;
    if (pos < len && contents[pos] == '}')
      break;
    if (pos >= len || contents[pos] != '"')
      goto fail;
    pos++;
    size_t keyStart = pos;
    while (pos < len && contents[pos] >= '0' && contents[pos] <= '9')
      pos++;
    if (pos == keyStart || pos >= len || contents[pos] != '"')
      goto fail;
    char keyText[32];
    size_t keyLen = pos - keyStart;
    if (keyLen == 0 || keyLen >= sizeof(keyText))
      goto fail;
    memcpy(keyText, contents + keyStart, keyLen);
    keyText[keyLen] = '\0';
    pos++;
    while (pos < len && (contents[pos] == ' ' || contents[pos] == '\n' ||
                         contents[pos] == '\r' || contents[pos] == '\t'))
      pos++;
    if (pos >= len || contents[pos] != ':')
      goto fail;
    pos++;
    while (pos < len && (contents[pos] == ' ' || contents[pos] == '\n' ||
                         contents[pos] == '\r' || contents[pos] == '\t'))
      pos++;
    if (pos >= len || contents[pos] != '{' || out->sliceCount >= 4096)
      goto fail;

    size_t objectStart = pos;
    int depth = 0;
    bool inString = false;
    bool escaped = false;
    while (pos < len) {
      char c = contents[pos++];
      if (inString) {
        if (escaped) {
          escaped = false;
        } else if (c == '\\') {
          escaped = true;
        } else if (c == '"') {
          inString = false;
        }
        continue;
      }
      if (c == '"') {
        inString = true;
      } else if (c == '{') {
        depth++;
      } else if (c == '}') {
        depth--;
        if (depth == 0)
          break;
      }
    }
    if (depth != 0)
      goto fail;
    size_t objectLen = pos - objectStart;
    long frame = strtol(keyText, nullptr, 10);
    out->slices[out->sliceCount].frame = (int32_t)frame;
    out->slices[out->sliceCount].objectBytes = (char *)malloc(objectLen + 1);
    if (out->slices[out->sliceCount].objectBytes == nullptr)
      goto fail;
    memcpy(out->slices[out->sliceCount].objectBytes, contents + objectStart,
           objectLen);
    out->slices[out->sliceCount].objectBytes[objectLen] = '\0';
    out->slices[out->sliceCount].objectLen = objectLen;
    out->sliceCount++;

    while (pos < len && (contents[pos] == ' ' || contents[pos] == '\n' ||
                         contents[pos] == '\r' || contents[pos] == '\t'))
      pos++;
    if (pos < len && contents[pos] == ',') {
      pos++;
      continue;
    }
    if (pos < len && contents[pos] == '}')
      break;
    goto fail;
  }
  free(contents);
  return true;

fail:
  free(contents);
  recording_segment_slices_free(out);
  return false;
}

/* Validate a chain of absolute-key segments and write the canonical dense-v2
 * monolith they uniquely determine. Contiguity starts at key zero, so a
 * foreign-branch tail, overlap, gap, duplicate, or missing live tail all fail
 * before any byte is emitted. */
static bool write_stitched_recording(const char *outputPath,
                                     const char *const *segmentPaths,
                                     int32_t segmentCount,
                                     int32_t expectedFrameCount) {
  if (segmentCount <= 0 || segmentCount > 8)
    return false;
  RecordingSegmentSlices segments[8];
  memset(segments, 0, sizeof(segments));
  bool ok = false;
  int32_t nextFrame = 0;
  for (int32_t segmentIndex = 0; segmentIndex < segmentCount; segmentIndex++) {
    if (!recording_segment_extract_slices(segmentPaths[segmentIndex],
                                          &segments[segmentIndex]))
      goto done;
    if (segmentIndex > 0 &&
        (segments[segmentIndex].prefixLen != segments[0].prefixLen ||
         memcmp(segments[segmentIndex].prefixBytes, segments[0].prefixBytes,
                segments[0].prefixLen) != 0))
      goto done;
    for (int32_t sliceIndex = 0; sliceIndex < segments[segmentIndex].sliceCount;
         sliceIndex++) {
      if (segments[segmentIndex].slices[sliceIndex].frame != nextFrame)
        goto done;
      nextFrame++;
    }
  }
  if (nextFrame != expectedFrameCount)
    goto done;

  FILE *out = fopen(outputPath, "wb");
  if (out == nullptr)
    goto done;
  if (fwrite(segments[0].prefixBytes, 1, segments[0].prefixLen, out) !=
      segments[0].prefixLen) {
    fclose(out);
    goto done;
  }
  bool firstFrame = true;
  for (int32_t segmentIndex = 0; segmentIndex < segmentCount; segmentIndex++) {
    for (int32_t sliceIndex = 0; sliceIndex < segments[segmentIndex].sliceCount;
         sliceIndex++) {
      RecordingFrameSlice *slice = &segments[segmentIndex].slices[sliceIndex];
      if (!firstFrame)
        fputc(',', out);
      firstFrame = false;
      fprintf(out, "\"%d\":", (int)slice->frame);
      if (fwrite(slice->objectBytes, 1, slice->objectLen, out) !=
          slice->objectLen) {
        fclose(out);
        goto done;
      }
    }
  }
  fputs("}}\n", out);
  if (fclose(out) != 0)
    goto done;
  ok = true;

done:
  for (int32_t segmentIndex = 0; segmentIndex < segmentCount; segmentIndex++)
    recording_segment_slices_free(&segments[segmentIndex]);
  return ok;
}

/* Structural per-frame edge lookup: does the recorded frame carry keyCode in
 * its keysReleased or keysPressed array? Uses the production parser so the
 * proof runs against the real container validation. */
static bool frame_has_key_edge(InputRecording *recording, int32_t frameIndex,
                               int32_t keyCode, bool pressed) {
  // InputRecording_tryCreatePlayer loads the artifact into the playback
  // arrays; that IS the recorded lineage for a completed run.
  if (recording == nullptr || frameIndex < 0 ||
      frameIndex >= recording->playbackFrameCount) {
    return false;
  }
  InputFrame *frame = &recording->playbackFrames[frameIndex];
  int32_t *edges = pressed ? frame->keysPressed : frame->keysReleased;
  repeat(arrlen(edges), i) {
    if (edges[i] == keyCode)
      return true;
  }
  return false;
}

static int32_t recording_frame_count(const char *path) {
  InputRecording *recording = InputRecording_tryCreatePlayer(path, nullptr);
  if (recording == nullptr)
    return -1;
  // A live-recorded artifact parses as playback frames here; the count is
  // what matters, plus the per-frame edge arrays.
  int32_t count = recording->playbackFrameCount;
  InputRecording_free(recording);
  return count;
}

/* ====[ scenarios ]==== */

#ifndef _WIN32

/* Scenario A: cross-branch rewind.
 *
 * save slotB@f50, save slotA@f100, load slotB@f110 (rewind 110 -> 50), replay,
 * load slotA@f115 (forward jump -> 100), play to exit. Proves:
 *  - exactly one request per op reaches the controller (consumed[] rewind
 *    immunity: inputFrameCount crosses 50/100/110 a second time post-rewind
 *    without re-firing)
 *  - slotB/slotA/slotC plus the live tail form one exact contiguous
 *    absolute-key recording chain (no foreign-branch splice, loss, overlap,
 *    or duplication), and their exact frame bytes reconstruct a strict
 *    dense-v2 monolith
 *  - post-restore request frame_count == runner_frame continuity
 *    (inputFrameCount == runner->frameCount reconciliation)
 *  - capture-restore-capture round trip: the slotC artifact captured after
 *    the final restore is a valid 11-chunk SURF artifact at frame 120
 */
static bool test_cross_branch_rewind(void) {
  char rootTemplate[] = "/tmp/loop-recon-a-XXXXXX";
  char *root = mkdtemp(rootTemplate);
  CHECK(root != nullptr, "scenario A mkdtemp failed");
  char saveStateDir[4096];
  char controlDir[4096];
  char slotsDir[4096];
  char saveFolder[4096];
  char liveInput[4096];
  char liveTime[4096];
  char runLog[4096];
  snprintf(saveStateDir, sizeof(saveStateDir), "%s/savestate", root);
  snprintf(controlDir, sizeof(controlDir), "%s/control", saveStateDir);
  snprintf(slotsDir, sizeof(slotsDir), "%s/slots", saveStateDir);
  snprintf(saveFolder, sizeof(saveFolder), "%s/savefolder", root);
  snprintf(liveInput, sizeof(liveInput), "%s/live-input.json", root);
  snprintf(liveTime, sizeof(liveTime), "%s/live-time.json", root);
  snprintf(runLog, sizeof(runLog), "%s/engine.log", root);
  mkdirs(controlDir);
  mkdirs(saveFolder);

  ControllerState controller;
  CHECK(controller_start(&controller, controlDir, slotsDir),
        "scenario A controller thread failed to start");

  EngineArgs args = {0};
  engine_arg(&args, LOOP_RECON_ENGINE_BIN);
  engine_arg(&args, "data.win");
  engine_arg(&args, "--playback-inputs");
  engine_arg(&args, LOOP_RECON_INPUTS);
  engine_arg(&args, "--record-inputs");
  engine_arg(&args, liveInput);
  engine_arg(&args, "--time-log");
  engine_arg(&args, liveTime);
  engine_arg(&args, "--headless");
  engine_arg(&args, "--seed");
  engine_arg(&args, "1337");
  engine_arg(&args, "--save-state-dir");
  engine_arg(&args, saveStateDir);
  engine_arg(&args, "--save-state-protocol");
  engine_arg(&args, "v2");
  engine_arg(&args, "--disable-autosave");
  engine_arg(&args, "--save-folder");
  engine_arg(&args, saveFolder);
  // Donor-faithful positive inventory: every shipped read-only Included File
  // must stay readable or hermetic save-area reads hide it. Mirrored from
  // session/donor.py DONOR_BUNDLE_INCLUDE_FILES; test_donor_inventory.py
  // pins this splice against drift.
  engine_arg(&args, "--bundle-include-file");
  engine_arg(&args, "voidstranger_data.csv");
  engine_arg(&args, "--bundle-include-file");
  engine_arg(&args, "audiogroup1.dat");
  engine_arg(&args, "--bundle-include-file");
  engine_arg(&args, "audiogroup2.dat");
  engine_arg(&args, "--test-save-state-control-request");
  engine_arg(&args, "snapshot:slotB@50");
  engine_arg(&args, "--test-save-state-control-request");
  engine_arg(&args, "snapshot:slotA@100");
  engine_arg(&args, "--test-save-state-control-request");
  engine_arg(&args, "load:slotB@110");
  engine_arg(&args, "--test-save-state-control-request");
  engine_arg(&args, "load:slotA@115");
  engine_arg(&args, "--test-save-state-control-request");
  engine_arg(&args, "snapshot:slotC@120");
  engine_arg(&args, "--exit-at-frame");
  engine_arg(&args, "125");
  args.argv[args.argc] = nullptr;

  int exitCode = spawn_engine(&args, runLog, 240000);
  controller_stop(&controller);
  CHECK(exitCode == 0, "scenario A engine exit code %d (see %s)", exitCode,
        runLog);
  CHECK(!controller.failed, "scenario A controller flagged failure (see %s)",
        runLog);
  CHECK(!log_contains(runLog, "hiding bundle file"),
        "scenario A run hid bundle files the game reads - the "
        "--bundle-include-file positive-list splice is missing or incomplete "
        "(see %s)",
        runLog);

  CHECK(controller_count_op(&controller, "snapshot", "slotB") == 1,
        "scenario A snapshot slotB fired %d times (consumed[] rewind immunity "
        "broken)",
        controller_count_op(&controller, "snapshot", "slotB"));
  CHECK(controller_count_op(&controller, "snapshot", "slotA") == 1,
        "scenario A snapshot slotA fired %d times",
        controller_count_op(&controller, "snapshot", "slotA"));
  CHECK(controller_count_op(&controller, "load", "slotB") == 1,
        "scenario A load slotB fired %d times (rewind across the load boundary "
        "re-fired the op)",
        controller_count_op(&controller, "load", "slotB"));
  CHECK(controller_count_op(&controller, "load", "slotA") == 1,
        "scenario A load slotA fired %d times",
        controller_count_op(&controller, "load", "slotA"));
  CHECK(controller_count_op(&controller, "snapshot", "slotC") == 1,
        "scenario A snapshot slotC fired %d times",
        controller_count_op(&controller, "snapshot", "slotC"));

  // Frame-count continuity: the slotC capture happened after both restores.
  // inputFrameCount == runner->frameCount means the capture request reports
  // frame_count 120 == runner_frame 120; any reconciliation lag would
  // surface as a smaller frame_count inherited from the pre-restore process
  // counter or as a divergence between the two fields.
  bool foundC = false;
  for (int i = 0; i < controller.opCount; i++) {
    if (strcmp(controller.ops[i].operation, "snapshot") == 0 &&
        strcmp(controller.ops[i].slot, "slotC") == 0) {
      foundC = true;
      CHECK(controller.ops[i].frameCount == 120,
            "scenario A slotC request frame_count %lld != 120 (inputFrameCount "
            "reconciliation wrong)",
            controller.ops[i].frameCount);
      CHECK(controller.ops[i].runnerFrame == 120,
            "scenario A slotC request runner_frame %lld != 120",
            controller.ops[i].runnerFrame);
    }
  }
  CHECK(foundC, "scenario A slotC capture request missing from controller log");

  // Segmented recorder lineage: accepted captures own immutable absolute-key
  // segments and the live path owns only the uncut tail. slotB is 0..49,
  // slotA is 50..99, slotC is 100..119, and the live tail is 120..124. Their
  // exact frame-object bytes must stitch into one strict contiguous dense-v2
  // monolith; a rewind splice, overlap, gap, duplicate, missing tail, or a
  // re-anchor at the wrong frame breaks that chain.
  char firstSegmentInput[4096];
  char checkpointInput[4096];
  char continuationInput[4096];
  char firstSegmentTime[4096];
  char checkpointTime[4096];
  char continuationTime[4096];
  char stitchedInput[4096];
  char stitchedTime[4096];
  snprintf(firstSegmentInput, sizeof(firstSegmentInput),
           "%s/slots/slotB/input_recording.json", saveStateDir);
  snprintf(checkpointInput, sizeof(checkpointInput),
           "%s/slots/slotA/input_recording.json", saveStateDir);
  snprintf(continuationInput, sizeof(continuationInput),
           "%s/slots/slotC/input_recording.json", saveStateDir);
  snprintf(firstSegmentTime, sizeof(firstSegmentTime),
           "%s/slots/slotB/time_log.json", saveStateDir);
  snprintf(checkpointTime, sizeof(checkpointTime),
           "%s/slots/slotA/time_log.json", saveStateDir);
  snprintf(continuationTime, sizeof(continuationTime),
           "%s/slots/slotC/time_log.json", saveStateDir);
  snprintf(stitchedInput, sizeof(stitchedInput), "%s/stitched-input.json",
           root);
  snprintf(stitchedTime, sizeof(stitchedTime), "%s/stitched-time.json", root);
  const char *inputSegments[] = {firstSegmentInput, checkpointInput,
                                 continuationInput, liveInput};
  const char *timeSegments[] = {firstSegmentTime, checkpointTime,
                                continuationTime, liveTime};
  CHECK(file_exists(firstSegmentInput),
        "scenario A slotB checkpoint input segment missing");
  CHECK(file_exists(checkpointInput),
        "scenario A slotA checkpoint input segment missing");
  CHECK(file_exists(continuationInput),
        "scenario A slotC checkpoint input segment missing");
  CHECK(file_exists(firstSegmentTime),
        "scenario A slotB checkpoint time segment missing");
  CHECK(file_exists(checkpointTime),
        "scenario A slotA checkpoint time segment missing");
  CHECK(file_exists(continuationTime),
        "scenario A slotC checkpoint time segment missing");
  CHECK(write_stitched_recording(stitchedInput, inputSegments, 4, 125),
        "scenario A input segments do not form the exact contiguous 0..124 "
        "lineage (splice, loss, overlap, duplicate, or wrong re-anchor)");
  CHECK(write_stitched_recording(stitchedTime, timeSegments, 4, 125),
        "scenario A time segments do not form the exact contiguous 0..124 "
        "lineage (splice, loss, overlap, duplicate, or wrong re-anchor)");

  // Strict production parses are the non-vacuous oracle for the stitched
  // reconstructions: canonical dense keys, internal frame ordering, input edge
  // shape, and time init/random-seed continuity are all validated there.
  int32_t finalCount = recording_frame_count(stitchedInput);
  CHECK(finalCount == 125,
        "scenario A stitched input recording strict count %d != 125",
        (int)finalCount);
  TimeRecording *stitchedTimeRecording =
      TimeRecording_tryCreatePlayer(stitchedTime, nullptr);
  CHECK(stitchedTimeRecording != nullptr,
        "scenario A stitched time recording failed strict parse");
  int32_t finalTimeCount = stitchedTimeRecording->playbackFrameCount;
  TimeRecording_free(stitchedTimeRecording);
  CHECK(finalTimeCount == 125,
        "scenario A stitched time recording strict count %d != 125",
        (int)finalTimeCount);

  // Capture-restore-capture round trip: slotC's artifact is a valid
  // 12-chunk semantic container whose SURF and RNDR chunks are present and
  // whose META captureFrame is the restored-then-continued frame 120.
  char slotCArtifact[4096];
  snprintf(slotCArtifact, sizeof(slotCArtifact),
           "%s/slots/slotC/semantic.vssnap", saveStateDir);
  VssnapReader *reader = vssnap_reader_open(slotCArtifact);
  CHECK(reader != nullptr,
        "scenario A slotC artifact failed container validation: %s",
        vssnap_last_diagnostic());
  const VssnapMeta *meta = vssnap_reader_meta(reader);
  CHECK(
      (meta->semanticFeatureFlags & (VSSNAP_SEMANTIC_FEATURE_SURFACE_METADATA |
                                     VSSNAP_SEMANTIC_FEATURE_SURFACE_PIXELS |
                                     VSSNAP_SEMANTIC_FEATURE_RENDER_STATE)) ==
          (VSSNAP_SEMANTIC_FEATURE_SURFACE_METADATA |
           VSSNAP_SEMANTIC_FEATURE_SURFACE_PIXELS |
           VSSNAP_SEMANTIC_FEATURE_RENDER_STATE),
      "scenario A slotC artifact semantic feature flags 0x%llx lack "
      "SURF-pixels plus RNDR",
      (unsigned long long)meta->semanticFeatureFlags);
  CHECK(vssnap_reader_chunk_count(reader) == 12,
        "scenario A slotC artifact chunk count %u != 12 (SURF+RNDR capture "
        "lane regression)",
        vssnap_reader_chunk_count(reader));
  VssnapChunkInfo surfInfo;
  CHECK(vssnap_reader_chunk_info(reader, "SURF", &surfInfo),
        "scenario A slotC artifact carries no SURF chunk");
  VssnapChunkInfo rndrInfo;
  CHECK(vssnap_reader_chunk_info(reader, "RNDR", &rndrInfo),
        "scenario A slotC artifact carries no RNDR chunk");
  CHECK(meta->captureFrame == 120,
        "scenario A slotC META captureFrame %llu != 120",
        (unsigned long long)meta->captureFrame);
  vssnap_reader_close(reader);
  return true;
}

/* Scenario B: held-input neutralization.
 *
 * The corpus holds key 33 down continuously from frame 10 well past frame
 * 100, so the slotA capture at f100 serializes keyDown[33] = true. The commit
 * arms neutralization from that serialized INPT state; the first stepped
 * continuation frame must neutralize the stuck key and emit exactly one
 * release edge, while a physical key injected through the real SDL pump on
 * the next frame survives neutralization.
 */
static bool test_held_input_neutralization(void) {
#ifndef LOOP_RECON_INPUT_PUMP_SDL2
  // This scenario injects physical keys through the real SDL2 event pump via
  // --test-post-handback-input-key, which cli/args.c rejects at startup on
  // every other backend. Skip honestly instead of failing structurally.
  fprintf(stderr,
          "skip - held_input_neutralization requires the desktop SDL2 input "
          "pump (this build: no LOOP_RECON_INPUT_PUMP_SDL2)\n");
  return true;
#endif
  char rootTemplate[] = "/tmp/loop-recon-b-XXXXXX";
  char *root = mkdtemp(rootTemplate);
  CHECK(root != nullptr, "scenario B mkdtemp failed");
  char saveStateDir[4096];
  char controlDir[4096];
  char slotsDir[4096];
  char saveFolder[4096];
  char liveInput[4096];
  char liveTime[4096];
  char runLog[4096];
  snprintf(saveStateDir, sizeof(saveStateDir), "%s/savestate", root);
  snprintf(controlDir, sizeof(controlDir), "%s/control", saveStateDir);
  snprintf(slotsDir, sizeof(slotsDir), "%s/slots", saveStateDir);
  snprintf(saveFolder, sizeof(saveFolder), "%s/savefolder", root);
  snprintf(liveInput, sizeof(liveInput), "%s/live-input.json", root);
  snprintf(liveTime, sizeof(liveTime), "%s/live-time.json", root);
  snprintf(runLog, sizeof(runLog), "%s/engine.log", root);
  mkdirs(controlDir);
  mkdirs(saveFolder);

  ControllerState controller;
  CHECK(controller_start(&controller, controlDir, slotsDir),
        "scenario B controller thread failed to start");

  EngineArgs args = {0};
  engine_arg(&args, LOOP_RECON_ENGINE_BIN);
  engine_arg(&args, "data.win");
  engine_arg(&args, "--playback-inputs");
  engine_arg(&args, LOOP_RECON_INPUTS);
  engine_arg(&args, "--record-inputs");
  engine_arg(&args, liveInput);
  engine_arg(&args, "--time-log");
  engine_arg(&args, liveTime);
  engine_arg(&args, "--headless");
  engine_arg(&args, "--seed");
  engine_arg(&args, "1337");
  engine_arg(&args, "--save-state-dir");
  engine_arg(&args, saveStateDir);
  engine_arg(&args, "--save-state-protocol");
  engine_arg(&args, "v2");
  engine_arg(&args, "--disable-autosave");
  engine_arg(&args, "--save-folder");
  engine_arg(&args, saveFolder);
  // Donor-faithful positive inventory: every shipped read-only Included File
  // must stay readable or hermetic save-area reads hide it. Mirrored from
  // session/donor.py DONOR_BUNDLE_INCLUDE_FILES; test_donor_inventory.py
  // pins this splice against drift.
  engine_arg(&args, "--bundle-include-file");
  engine_arg(&args, "voidstranger_data.csv");
  engine_arg(&args, "--bundle-include-file");
  engine_arg(&args, "audiogroup1.dat");
  engine_arg(&args, "--bundle-include-file");
  engine_arg(&args, "audiogroup2.dat");
  engine_arg(&args, "--test-save-state-control-request");
  engine_arg(&args, "snapshot:slotA@100");
  engine_arg(&args, "--test-save-state-control-request");
  engine_arg(&args, "load:slotA@110");
  // Inject physical key 65 ('A') through the real SDL event pump starting
  // one frame after the handback boundary, held for two frames. The probe
  // proves the pump-order contract: neutralize runs BEFORE the live pump,
  // so physical input delivered on the continuation frames survives.
  engine_arg(&args, "--test-post-handback-input-key");
  engine_arg(&args, "65");
  engine_arg(&args, "--test-post-handback-input-start-frame");
  engine_arg(&args, "1");
  engine_arg(&args, "--test-post-handback-input-hold-frames");
  engine_arg(&args, "2");
  engine_arg(&args, "--exit-at-frame");
  engine_arg(&args, "125");
  args.argv[args.argc] = nullptr;

  int exitCode = spawn_engine(&args, runLog, 240000);
  controller_stop(&controller);
  CHECK(exitCode == 0, "scenario B engine exit code %d (see %s)", exitCode,
        runLog);
  CHECK(!controller.failed, "scenario B controller flagged failure (see %s)",
        runLog);
  CHECK(!log_contains(runLog, "hiding bundle file"),
        "scenario B run hid bundle files the game reads - the "
        "--bundle-include-file positive-list splice is missing or incomplete "
        "(see %s)",
        runLog);
  CHECK(controller_count_op(&controller, "load", "slotA") == 1,
        "scenario B load slotA fired %d times",
        controller_count_op(&controller, "load", "slotA"));

  char checkpointInput[4096];
  char stitchedInput[4096];
  snprintf(checkpointInput, sizeof(checkpointInput),
           "%s/slots/slotA/input_recording.json", saveStateDir);
  snprintf(stitchedInput, sizeof(stitchedInput), "%s/stitched-input.json",
           root);
  const char *inputSegments[] = {checkpointInput, liveInput};
  CHECK(write_stitched_recording(stitchedInput, inputSegments, 2, 125),
        "scenario B checkpoint plus live input segments do not form the exact "
        "contiguous 0..124 lineage");
  InputRecording *recording =
      InputRecording_tryCreatePlayer(stitchedInput, nullptr);
  CHECK(recording != nullptr,
        "scenario B stitched input recording failed strict parse");
  int32_t count = recording->playbackFrameCount;
  CHECK(
      count == 125,
      "scenario B stitched input recording holds %d frames, expected 125",
      (int)count);

  // Frame 100 is the first stepped frame of the restored continuation:
  // exactly one release edge for the snapshot-held key 33, emitted before
  // the N+1 step. The edge must be in frame 100's recorded truth (and
  // survive RunnerKeyboard_beginFrame, which is what makes it observable
  // here at all).
  CHECK(count > 100, "scenario B recording too short for frame-100 assertions");
  CHECK(frame_has_key_edge(recording, 100, 33, false),
        "scenario B frame 100 carries no release edge for snapshot-held key 33 "
        "(neutralization missing or consumed on a non-stepped spin)");
  // No pressed edge for key 33 may appear in the continuation: the key is
  // not physically held in headless replay, so neutralization is the only
  // truthful transition.
  bool spuriousPress = false;
  for (int32_t frame = 100; frame < count && frame < 125; frame++) {
    if (frame_has_key_edge(recording, frame, 33, true))
      spuriousPress = true;
  }
  CHECK(!spuriousPress,
        "scenario B continuation carries a spurious pressed edge for key 33");
  // Exactly one release edge across the whole continuation: a double
  // neutralization (playback-end transition over the semantic one) would
  // erase or duplicate it.
  int releaseEdges = 0;
  for (int32_t frame = 100; frame < count; frame++) {
    if (frame_has_key_edge(recording, frame, 33, false))
      releaseEdges++;
  }
  CHECK(releaseEdges == 1,
        "scenario B continuation carries %d release edges for key 33, expected "
        "exactly 1",
        releaseEdges);

  // Pump-order proof: the probe key injected through the SDL event layer is
  // delivered by the live pump AFTER neutralize ran, so its pressed edge
  // survives in the continuation. Injection queues at elapsed == 1 during
  // frame N+1's step processing; the pump of frame N+2 delivers it.
  bool probePressed = false;
  for (int32_t frame = 101; frame < count && frame <= 106; frame++) {
    if (frame_has_key_edge(recording, frame, 65, true))
      probePressed = true;
  }
  CHECK(probePressed,
        "scenario B physical probe key 65 never lands in frames 101..106 "
        "(neutralization erased live pumped input - pump order broken)");

  InputRecording_free(recording);
  return true;
}

/* Scenario D: blackbox production audio wiring.
 *
 * Same control-plane lane as scenario A but launched with
 * --headless-audio-null, i.e. the real MaAudioSystem miniaudio backend in
 * null-device mode - the only blackbox lane where capture_audio_backend_capable
 * is true. Proves loop.c's production wiring end-to-end:
 *  - snapshot capture offers the AUDI adapter: slot artifacts carry the
 *    audio feature bit and a real AUDI chunk (13th chunk), at both the
 *    pre-restore (slotA) and the post-restore (slotB) capture points
 *  - the v2 restore handshake prepares+installs the AUDI chunk against the
 *    production media hooks without a fault: the engine exits 0 after the
 *    load and the continuation captures again
 * A revert of loop.c's AUDI offer (or of the install staging) fails this
 * scenario; scenario A's plain --headless lane cannot see either regression
 * because NoopAudioSystem is incapable by design.
 */
static bool test_audio_null_device_wiring(void) {
#ifndef LOOP_RECON_AUDIO_NULL_MINIAUDIO
  fprintf(stderr, "skip - scenario D requires a miniaudio build "
                  "(AUDIO_BACKEND=miniaudio)\n");
  return true;
#else
  char rootTemplate[] = "/tmp/loop-recon-d-XXXXXX";
  char *root = mkdtemp(rootTemplate);
  CHECK(root != nullptr, "scenario D mkdtemp failed");
  char saveStateDir[4096];
  char controlDir[4096];
  char slotsDir[4096];
  char saveFolder[4096];
  char liveInput[4096];
  char liveTime[4096];
  char runLog[4096];
  snprintf(saveStateDir, sizeof(saveStateDir), "%s/savestate", root);
  snprintf(controlDir, sizeof(controlDir), "%s/control", saveStateDir);
  snprintf(slotsDir, sizeof(slotsDir), "%s/slots", saveStateDir);
  snprintf(saveFolder, sizeof(saveFolder), "%s/savefolder", root);
  snprintf(liveInput, sizeof(liveInput), "%s/live-input.json", root);
  snprintf(liveTime, sizeof(liveTime), "%s/live-time.json", root);
  snprintf(runLog, sizeof(runLog), "%s/engine.log", root);
  mkdirs(controlDir);
  mkdirs(saveFolder);

  ControllerState controller;
  CHECK(controller_start(&controller, controlDir, slotsDir),
        "scenario D controller thread failed to start");

  EngineArgs args = {0};
  engine_arg(&args, LOOP_RECON_ENGINE_BIN);
  engine_arg(&args, "data.win");
  engine_arg(&args, "--playback-inputs");
  engine_arg(&args, LOOP_RECON_INPUTS);
  engine_arg(&args, "--record-inputs");
  engine_arg(&args, liveInput);
  engine_arg(&args, "--time-log");
  engine_arg(&args, liveTime);
  engine_arg(&args, "--headless-audio-null");
  engine_arg(&args, "--seed");
  engine_arg(&args, "1337");
  engine_arg(&args, "--save-state-dir");
  engine_arg(&args, saveStateDir);
  engine_arg(&args, "--save-state-protocol");
  engine_arg(&args, "v2");
  engine_arg(&args, "--disable-autosave");
  engine_arg(&args, "--save-folder");
  engine_arg(&args, saveFolder);
  engine_arg(&args, "--bundle-include-file");
  engine_arg(&args, "voidstranger_data.csv");
  engine_arg(&args, "--bundle-include-file");
  engine_arg(&args, "audiogroup1.dat");
  engine_arg(&args, "--bundle-include-file");
  engine_arg(&args, "audiogroup2.dat");
  engine_arg(&args, "--test-save-state-control-request");
  engine_arg(&args, "snapshot:slotA@100");
  engine_arg(&args, "--test-save-state-control-request");
  engine_arg(&args, "load:slotA@110");
  engine_arg(&args, "--test-save-state-control-request");
  engine_arg(&args, "snapshot:slotB@120");
  engine_arg(&args, "--exit-at-frame");
  engine_arg(&args, "125");
  args.argv[args.argc] = nullptr;

  int exitCode = spawn_engine(&args, runLog, 240000);
  controller_stop(&controller);
  CHECK(exitCode == 0,
        "scenario D engine exit code %d: the v2 restore with an AUDI-bearing "
        "artifact failed against the capable null-device backend (see %s)",
        exitCode, runLog);
  CHECK(!controller.failed, "scenario D controller flagged failure (see %s)",
        runLog);

  CHECK(controller_count_op(&controller, "snapshot", "slotA") == 1,
        "scenario D snapshot slotA fired %d times",
        controller_count_op(&controller, "snapshot", "slotA"));
  CHECK(controller_count_op(&controller, "load", "slotA") == 1,
        "scenario D load slotA fired %d times",
        controller_count_op(&controller, "load", "slotA"));
  CHECK(controller_count_op(&controller, "snapshot", "slotB") == 1,
        "scenario D snapshot slotB fired %d times",
        controller_count_op(&controller, "snapshot", "slotB"));

  // Production capture wiring proof: BOTH the pre-restore capture and the
  // post-restore continuation capture must carry the audio feature bit, a
  // 13-chunk directory and a real AUDI chunk. A revert of loop.c's
  // capture_audio_backend_capable offer drops all three silently - the
  // restore handshake still succeeds with audio-less artifacts, so nothing
  // else in the suite would notice.
  const char *slots[2] = {"slotA", "slotB"};
  for (int s = 0; s < 2; s++) {
    char artifactPath[4096];
    snprintf(artifactPath, sizeof(artifactPath), "%s/slots/%s/semantic.vssnap",
             saveStateDir, slots[s]);
    VssnapReader *reader = vssnap_reader_open(artifactPath);
    CHECK(reader != nullptr,
          "scenario D %s artifact failed container validation: %s", slots[s],
          vssnap_last_diagnostic());
    const VssnapMeta *meta = vssnap_reader_meta(reader);
    CHECK((meta->semanticFeatureFlags & VSSNAP_SEMANTIC_FEATURE_AUDIO_STATE) ==
              VSSNAP_SEMANTIC_FEATURE_AUDIO_STATE,
          "scenario D %s artifact semantic feature flags 0x%llx lack "
          "AUDIO_STATE - production capture wiring did not offer the AUDI "
          "adapter on the capable backend",
          slots[s], (unsigned long long)meta->semanticFeatureFlags);
    CHECK(vssnap_reader_chunk_count(reader) == 13,
          "scenario D %s artifact chunk count %u != 13 (AUDI missing from "
          "the production artifact)",
          slots[s], vssnap_reader_chunk_count(reader));
    VssnapChunkInfo audiInfo;
    CHECK(vssnap_reader_chunk_info(reader, "AUDI", &audiInfo),
          "scenario D %s artifact carries no AUDI chunk", slots[s]);
    CHECK(audiInfo.uncompressedSize > 0,
          "scenario D %s AUDI chunk is empty", slots[s]);
    vssnap_reader_close(reader);
  }

  // Production install wiring proof: the load at frame 110 restored slotA's
  // AUDI-bearing artifact and the run continued deterministically to frame
  // 125; the META captureFrame of the post-restore capture is the proof.
  char slotBArtifact[4096];
  snprintf(slotBArtifact, sizeof(slotBArtifact),
           "%s/slots/slotB/semantic.vssnap", saveStateDir);
  VssnapReader *reader = vssnap_reader_open(slotBArtifact);
  CHECK(reader != nullptr, "scenario D slotB artifact reopen failed");
  const VssnapMeta *meta = vssnap_reader_meta(reader);
  CHECK(meta->captureFrame == 120,
        "scenario D slotB META captureFrame %llu != 120 (post-restore "
        "continuation wrong)",
        (unsigned long long)meta->captureFrame);
  vssnap_reader_close(reader);
  return true;
#endif
}

#else
static bool test_cross_branch_rewind(void) {
  fprintf(stderr,
          "skip - loop reconciliation blackbox requires POSIX fork/exec\n");
  return true;
}
static bool test_held_input_neutralization(void) {
  fprintf(stderr,
          "skip - loop reconciliation blackbox requires POSIX fork/exec\n");
  return true;
}
/* Scenario D stub: see the posix branch. */
static bool test_audio_null_device_wiring(void) {
  fprintf(stderr,
          "skip - loop reconciliation blackbox requires POSIX fork/exec\n");
  return true;
}

#endif

int main(void) {
  struct {
    const char *name;
    bool (*fn)(void);
  } tests[] = {
      {"cross_branch_rewind", test_cross_branch_rewind},
      {"held_input_neutralization", test_held_input_neutralization},
      {"audio_null_device_wiring", test_audio_null_device_wiring},
  };
  int failures = 0;
  for (size_t i = 0; i < sizeof(tests) / sizeof(tests[0]); i++) {
    fprintf(stderr, "run %s\n", tests[i].name);
    if (!tests[i].fn()) {
      fprintf(stderr, "FAIL %s\n", tests[i].name);
      failures++;
    }
  }
  if (failures != 0) {
    fprintf(stderr, "%d test(s) failed\n", failures);
    return 1;
  }
  fprintf(stderr, "ok\n");
  return 0;
}
