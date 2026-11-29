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
