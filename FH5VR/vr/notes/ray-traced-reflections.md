# Ray-traced reflections in VR (FH5, FH6) - 2026-12-11

## Symptom
FH5, chrome / silver car paint and wet ground: each eye's reflection looks like the other eye's ("if you swapped
the eyes they would be right" - GrayHorizon). Steady while looking at the same scene; a streak on the trunk, a band at
the inner edge. FH6's ray tracing "never looked right in VR" either.

## Cause
The game's ray tracing: FH5 `DXRQuality` (UserConfigSelections), FH6 `RTReflectionQuality` / `RTGIQuality`.
With `DXRQuality=0` the artefact is gone. Screen-space reflections (`SSRQuality`) are not the cause.

## What the ray tracing does (rt_census, FH5)
- Per frame (= per eye): one full top-level acceleration structure rebuild (not an update, ~107 instances), a few
  hundred bottom-level builds per 5 s, and one `DispatchRays` at the full render size (2696x2680 here).
- `SetPipelineState1` is recorded on the right eye's frame. So the tracing itself is fresh and per eye.
- Most likely the denoise / temporal blend after it: it blends with the frame before (the other eye's in alternate-eye
  stereo) and reprojects with the game's "previous camera", which is also the other eye's.
- D3D12 ID3D12GraphicsCommandList4 vtable slots: BuildRaytracingAccelerationStructure 72, DispatchRays 76
  (75 is SetPipelineState1 - a first census hooked 71 / 75 by mistake).

## Tried - no visible change
| Test | What it did | Result |
|---|---|---|
| reflection_fix 1 | clear the 674x670 R11G11B10 colour pyramid after Present (FH6's SSR fix) | ran every frame, no change |
| reflection_fix 2 | black the pyramid right after its build, in the game's list | no change: it does not feed these reflections |
| reflection_fix 3 | give each eye the pyramid built a frame earlier | no change |
| reflection_history 1/2 | per-eye copies / clear of the quarter-size RGBA16F pair | scratch images, no change (first wide build ran out of memory - fixed by locking the size) |
| reflection_swap 1/2 | per-eye copies of every image one frame leaves for the next (~100, up to full size, 1.3 GB) | no change |
| canted=1 | render camera alone turned (game camera straight) | no change |
| prev_camera_fix | FH6 ssr_scan=7 port: find the per-view blocks (current view +0, previous +0xC0), search for the source of the previous camera, write this eye's own | 12 blocks, 31 candidate sources, none took the writes reliably (best 30 of 136) - never applied |

Frozen scan (external python, game suspended): per-view blocks hold the current view at +0 and the other eye's
(12.18 deg off = the eyes' cant) at +0xC0, its inverse at +320; also an exe global with it at +64.

The code for all of these is in `FH5VR/exp-rt-reflections-1211.patch` (untracked, against the 2026-12-11 19:00 commit).

## Decision
Not worth more time: few can afford ray tracing in VR. The mods switch it off at every start (game_settings), and
`ray_tracing=1` in the ini leaves the game's setting alone. A real fix would need each eye's own temporal history
AND each eye's own previous camera fed to the ray-traced pass; the previous camera's source was not found in FH5.
