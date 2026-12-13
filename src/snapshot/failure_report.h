#ifndef BUTTERSCOTCH_SNAPSHOT_FAILURE_REPORT_H
#define BUTTERSCOTCH_SNAPSHOT_FAILURE_REPORT_H

#include <stdbool.h>
#include <stddef.h>

#include "snapshot/capture_semantic.h"

/* D8 post-teardown failure evidence. Writes
 * <saveStateDir>/failures/<stamp>/report.json plus dump.json. Every serialized
 * byte is sourced from the caller-owned decoded SemanticSnapshot — NEVER from
 * the live Runner, which at this point is torn down (currentRoom == nullptr)
 * and would segfault any Runner_dumpStateJson-style traversal.
 *
 * outDirPath (when non-null) receives the written failures/<stamp> directory.
 * Returns false when the evidence could not be written; the D8 control-plane
 * notification must still fire either way. */
bool FailureReport_writeSemanticInstallFailure(
    const char *saveStateDir, const char *slotId, const char *checkpointId,
    const char *stage, const char *invariant, const char *engineCommit,
    const SemanticSnapshot *snapshot, const char *artifactPath,
    char *outDirPath, size_t outDirPathSize);

#endif /* BUTTERSCOTCH_SNAPSHOT_FAILURE_REPORT_H */
