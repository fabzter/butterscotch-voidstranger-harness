#include "snapshot/install.h"

#include <stdio.h>
#include <string.h>

/* Test-only fault injection for the restore-handshake stage matrix. The
 * stage string is process-global because the CLI parse layer, the control
 * boundary, and backend adapters live in different translation units;
 * production runs never set it. "preflight" and "staging" fail the prepare
 * pipeline at their stage boundaries; "post-teardown" fails commit at entry;
 * "surface-alloc" fails after ownership transfer before surface realization;
 * "audio-realize" fails inside the post-transfer audio realization adapter at
 * its production explicit-id voice failure branch. */
static char installTestFaultStage[32] = "";

void SemanticInstall_setTestFaultStage(const char *stage) {
  if (stage == nullptr) {
    installTestFaultStage[0] = '\0';
    return;
  }
  snprintf(installTestFaultStage, sizeof(installTestFaultStage), "%s", stage);
}

bool SemanticInstall_testFaultActive(const char *stage) {
  return stage != nullptr && installTestFaultStage[0] != '\0' &&
         strcmp(installTestFaultStage, stage) == 0;
}
