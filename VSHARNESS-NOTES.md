# vs-harness branch — VoidStrangerRecomp verification harness fork

This branch carries the local modifications that make butterscotch usable as the
VoidStrangerRecomp playback-diff harness (input playback, frame dumps, save
isolation, roomsweep instrumentation). The upstream remote is `origin`
(ButterscotchRunner/Butterscotch); `glitchedcode` is the fork this was cloned
from.

## REBASE CONTRACT

If you rebase this branch onto upstream main, you MUST verify the following
local fix survives — upstream PR #562 (commit `04425ce`, "Supposed depth fix")
may reintroduce the defect:

**`initRoom` in `src/runner.c` must apply layer depth/membership assignment to
ALL GMS2 blobs** (`DataWin_isVersionAtLeast(2,0,0,0)` with NO upper bound).
The upstream `< 2024.14` gate suppressed layer membership for >=2024.14 blobs,
leaving every instance on dynamic depth-0 layers; downstream, menu scroll-width
measurements also diverged (not an independent font bug — downstream of the
depth mislayering). Verification evidence: playback-diff PASS with zero harness
masks, byte-identical end-of-suite dumps, regression-clean on pre-2024.14 blobs
(see VoidStrangerRecomp `out/butterscotch-fix-report.md`, 2026-11-29).

After any rebase, re-run the differential gate in VoidStrangerRecomp
(`tools/verify/differential.sh`) — harness masks counting nonzero is the
tripwire.

## SECOND LOCAL MODIFICATION (2026-11-30): atomic log lines in cli/main.c

`platformLog` in `src/cli/main.c` now emits each logical line as ONE fprintf
(vsnprintf into an 8KB buffer, single write) instead of the upstream 3-4-call
colour/prefix/body sequence. Upstream's multi-call shape interleaves with
concurrent writers (the runner's own frame-timing output), producing fused or
prefix-chewed lines — observed: `Room changed: rm_0037 (room Debug: Going to
previous room...` — which makes room-transition sequences nondeterministically
unparseable and breaks the verification gate's room-sequence comparison.
glibc/musl lock stdio per-call, so single-call lines cannot interleave.

If you rebase onto upstream: keep this change. The downstream tolerant parser
(tools/tests/test_compile_feasibility.py garbled_room_re causal repair) is a
safety net for historical logs; new runs must not garble at all.

### refinement (same day): single-stream logging

The atomic-line fix alone was insufficient: upstream splits NORMAL->stdout,
DEBUG/WARNING/ERROR->stderr, and the verification driver redirects stderr into
stdout's file — two independently locked/buffered streams interleave even when
each individual write is atomic. `platformLog` now directs ALL types to stdout.
Both halves of this change are required together; keep them as one unit.
