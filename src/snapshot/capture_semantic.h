#ifndef _BS_SNAPSHOT_CAPTURE_SEMANTIC_H_
#define _BS_SNAPSHOT_CAPTURE_SEMANTIC_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "snapshot/capture_file.h"
#include "snapshot/capture_input.h"
#include "snapshot/capture_layers.h"
#include "snapshot/capture_pools.h"
#include "snapshot/capture_time.h"
#include "snapshot/capture_vspc.h"
#include "snapshot/vssnap.h"
#include "snapshot/vssnap_chunks_wire.h"

struct Runner;
struct DataWin;

/* semanticFeatureFlags bit 0: the artifact carries the optional SURF
 * surface-metadata chunk. The bit is artifact metadata only; it does not
 * change DIGS ownership in Phase 2. */
#define VSSNAP_SEMANTIC_FEATURE_SURFACE_METADATA UINT64_C(0x0000000000000001)

/* Backend media callbacks emit one canonical chunk payload. On success the
 * callback transfers ownership of a malloc/calloc-allocated byte buffer to the
 * semantic snapshot and returns true; on failure it leaves the outputs null/0
 * and fills error with a named diagnostic. Phase 2 uses this channel for SURF
 * metadata only; Phase 3 pixel readback reuses the same ownership contract.
 */
typedef bool (*CaptureSemanticBackendCallback)(struct Runner *runner,
                                               void *context,
                                               uint8_t **outBytes,
                                               size_t *outLen,
                                               CaptureInstancesError *error);

typedef struct {
  const char *captureLane;
  const char *artifactProvenance;
  const char *engineCommit;
  uint64_t semanticFeatureFlags;
  CaptureInstancesError *error;
  CaptureSemanticBackendCallback surfaceCallback;
  void *surfaceCallbackContext;
  CaptureSemanticBackendCallback audioCallback;
  void *audioCallbackContext;
} CaptureRequest;

/* Detached semantic snapshot. The byte slices are the canonical committed
 * chunk payloads; the decoded pointers are their logical POD forms. All memory
 * is owned by the snapshot and released by SemanticSnapshot_free. */
typedef struct {
  VssnapMeta meta;

  uint8_t *grphBytes;
  size_t grphLen;
  uint8_t *instBytes;
  size_t instLen;
  uint8_t *dscrBytes;
  size_t dscrLen;
  uint8_t *fileBytes;
  size_t fileLen;
  uint8_t *timeBytes;
  size_t timeLen;
  uint8_t *inptBytes;
  size_t inptLen;
  uint8_t *roomBytes;
  size_t roomLen;
  uint8_t *vspcBytes;
  size_t vspcLen;
  uint8_t *digsBytes;
  size_t digsLen;
  uint8_t *surfBytes;
  size_t surfLen;

  VssnapGrph *grph;
  VssnapInst *inst;
  VssnapDscr *dscr;
  VssnapFile *file;
  VssnapTime *time;
  VssnapInpt *inpt;
  VssnapRoom *room;
  VssnapVspc *vspc;
  VssnapDigs *digs;
  VssnapSurf *surf;
} SemanticSnapshot;

SemanticSnapshot *Runner_captureSemantic(struct Runner *runner,
                                         const CaptureRequest *request);
bool vssnap_write_semantic(const char *path, const SemanticSnapshot *snapshot);
SemanticSnapshot *vssnap_read_semantic(const char *path,
                                       const struct DataWin *donor);
void SemanticSnapshot_free(SemanticSnapshot *snapshot);

/* Process-local diagnostic string for the most recent semantic capture/read/
 * write failure. CaptureRequest.error remains the preferred caller-owned
 * channel for Runner_captureSemantic. */
const char *capture_semantic_last_error(void);
CaptureInstancesErrorCode capture_semantic_last_error_code(void);
void capture_semantic_clear_last_error(void);

#endif /* _BS_SNAPSHOT_CAPTURE_SEMANTIC_H_ */
