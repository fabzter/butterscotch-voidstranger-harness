#ifndef BUTTERSCOTCH_SNAPSHOT_TEARDOWN_H
#define BUTTERSCOTCH_SNAPSHOT_TEARDOWN_H

#include <stddef.h>
#include <stdint.h>

struct Runner;

typedef struct {
  size_t arraysFreed;
  size_t arraysLeaked;
  size_t methodsFreed;
  size_t methodsLeaked;
  size_t structsFreed;
  size_t structsLeaked;
  int64_t leakedRefcountSum;
  int64_t leakedStructRefcountSum;
} SemanticTeardownResult;

/* Ordered semantic-world teardown.  This is intentionally distinct from
 * Runner_reset: it destroys the current world while preserving session-long
 * donor/resource tables, so a pre-staged semantic install can be transferred
 * into the same Runner without fallible post-teardown cache construction. */
void Runner_teardownSemanticWorld(struct Runner *runner,
                                  SemanticTeardownResult *outResult);

#endif /* BUTTERSCOTCH_SNAPSHOT_TEARDOWN_H */
