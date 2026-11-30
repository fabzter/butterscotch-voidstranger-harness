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

## PIXEL VERIFICATION NOTES (2026-11-30): framebuffer capture provenance

Phase-2 pixel verification in VoidStrangerRecomp (`tools/verify/playback_diff.py`)
captures the rendered framebuffer during playback using **upstream's own**
`--screenshot <pattern>` / `--screenshot-at-frame <N>` mechanism — NO local
fork modification was needed. The capture hook (src/loop.c, inside
`#ifdef ENABLE_SCREENSHOTS`) sits after `Runner_drawGUI` and the debug overlay,
before `platformSwapBuffers()` — i.e. completed-frame content of the default
framebuffer, read back with `glReadPixels` RGBA, written as PNG with `flipY`
and alpha forced opaque. `--screenshot-at-frame` keys on `runner->frameCount`,
which is frame-exact under input playback.

Rebase requirements beyond the contract above:

1. The capture hook's position (post-drawGUI, pre-present) must survive —
   capturing pre-drawGUI would drop HUD/text overlays from verification.
2. Headless rendering must stay active (loop.c "headless mode keeps rendering
   active") — captures are pure black otherwise.
3. `stb_image_write` availability in cli builds (stb_impl.c) must survive.

Calibration fact (2026-11-30): same-binary, same-input back-to-back full-suite
captures are BYTE-IDENTICAL at all 30 probe frames (8.7M pixels, zero
self-noise) on this host/GPU. The comparison tolerance in playback_diff.py is
insurance only. If a rebase touches the GL pipeline (batching order, matrix
flips, renderer state), re-run the calibration pair before trusting a PASS.
