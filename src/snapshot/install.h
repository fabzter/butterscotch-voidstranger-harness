#ifndef BUTTERSCOTCH_SNAPSHOT_INSTALL_H
#define BUTTERSCOTCH_SNAPSHOT_INSTALL_H

#include <stdbool.h>
#include <stdint.h>

#include "snapshot/capture_semantic.h"
#include "snapshot/vssnap_wire.h"

struct Runner;
struct PreparedSemanticSnapshot;

/* Backend media realization hooks are injected by the layer-3 adapters. They
 * are deliberately part of the install plan so layer 2 remains backend-neutral.
 * Commit invokes installSurfaces first and installRenderState only after it
 * succeeds; audio realization remains a later-phase hook. */
typedef bool (*InstallSemanticCallback)(struct Runner *runner,
                                        const SemanticSnapshot *snapshot,
                                        void *context,
                                        CaptureInstancesError *error);

typedef struct {
  InstallSemanticCallback installSurfaces;
  void *installSurfacesContext;
  InstallSemanticCallback installRenderState;
  void *installRenderStateContext;
  InstallSemanticCallback realizeAudio;
  void *realizeAudioContext;
} InstallPlan;

typedef enum {
  INSTALL_RESULT_OK = 0,
  INSTALL_RESULT_INVALID_ARGUMENT,
  INSTALL_RESULT_BACKEND_FAILURE,
  INSTALL_RESULT_INCONSISTENT_STATE
} InstallResultCode;

typedef struct {
  InstallResultCode code;
  char message[384];
} InstallResult;

/* Step 3 of the restore handshake.  Performs every fallible decode,
 * validation, and staging allocation.  The live runner is not mutated. */
struct PreparedSemanticSnapshot *Runner_prepareSemanticInstall(
    struct Runner *runner, const SemanticSnapshot *snapshot,
    const InstallPlan *plan, CaptureInstancesError *outError);

/* Step 5.  Consumes the prepared object in all outcomes: on success it is
 * emptied by ownership transfer; on failure it is released internally. */
InstallResult
Runner_commitSemanticInstall(struct Runner *runner,
                             struct PreparedSemanticSnapshot *prepared,
                             const InstallPlan *plan);

/* Failure-path release for a prepared object that was never committed. */
void PreparedSemanticSnapshot_free(struct PreparedSemanticSnapshot *prepared);

/* Writes explicit virtual-time release anchors for a semantic install. Unlike
 * Runner_rebaseVirtualTimeRelease this intentionally accepts a still frame-
 * locked runner: the restore controller chooses both anchors at the handback
 * boundary, while the frame lock itself remains owned by the release path. */
void SemanticInstall_rebaseVirtualTimeRelease(
    struct Runner *runner, uint64_t realtimeAnchorNanos,
    uint64_t monotonicAnchorNanos);

/* Test-only fault injection selector for the handshake stage matrix. The
 * stage string is one of "preflight", "staging", "post-teardown", or
 * "surface-alloc" (the decode stage is injected at the vssnap_read_semantic
 * call site); nullptr clears. Production runs never call this. */
void SemanticInstall_setTestFaultStage(const char *stage);

#endif /* BUTTERSCOTCH_SNAPSHOT_INSTALL_H */
