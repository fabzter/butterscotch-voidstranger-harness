#ifndef _BS_RESTORE_FILE_STATE_H_
#define _BS_RESTORE_FILE_STATE_H_

#include "runner.h"

// Drop every cached/open external-file view before the first interactive
// restore frame. The orchestrating parent atomically replaces the sandbox
// while the engine is paused at the exact handback boundary; bytes cached from
// the replay boot lineage would otherwise continue to win over the restored
// endpoint lineage.
void Runner_invalidateExternalFileState(Runner* runner);

#endif /* _BS_RESTORE_FILE_STATE_H_ */
