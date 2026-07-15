# Custom DoF — debugging handoff

## Symptom

Custom Depth of Field works on a **minimal** Skyrim setup but does **nothing** on a
**fully-modded** setup:

- No blur is ever applied, even when focused.
- The debug views (`DebugCoC`, `DebugDepth`) show nothing — the screen is unchanged.

The fact that **debug modes also do nothing** is the key clue: the debug visualisations are
written *inside* the composite pass of `CustomDoF::Draw()`. If they don't appear, **`Draw()` is
not running at all** on the modded setup. This is an invocation / hook problem, not a blur-math or
focus problem.

## How the feature is invoked (read this first)

`CustomDoF::Draw()` is **not** called from a per-frame update. It is triggered by hooking the
**vanilla HDR tonemap image-space shader**. See `src/Features/CustomDoF.cpp` →
`PostPostLoad()` (~line 659):

1. `Main_HDRTonemap_Render` (thunk on the ImageSpaceManager render call, `RelocationID(99023,105674)`)
   records *which render target* the tonemap will sample this frame (kMAIN, or kMAIN_COPY when
   Refraction rerouted it). It does **not** run the DoF.
2. `BSIS_HDRTonemapBlendCinematic_SetupTechnique` and `...Fade_SetupTechnique` — vfunc `0x2` on
   `VTABLE_BSImagespaceShaderHDRTonemapBlendCinematic[0]` and the `...Fade` variant — call
   `globals::features::customDoF.Draw()`.

So **`Draw()` only runs when the game actually executes the vanilla HDR tonemap technique.**

`Draw()` itself (~line 395) early-outs on `if (!settings.Enabled || !ShadersOK()) return;` then runs
the compute chain and (for debug views) writes the visualisation into the composite output.

## Leading hypothesis (investigate in this order)

1. **An ENB-class post-process replaces/skips the vanilla HDR tonemap, so `SetupTechnique` never
   fires.** A fully-modded setup almost certainly runs ENB (or this fork's `Effect11` ENB-extender
   doing the tonemap). If the vanilla `BSImagespaceShaderHDRTonemapBlendCinematic` technique is
   never set up, the hook never calls `Draw()`. This matches "works minimal, dead when modded".
   - **Verify:** add a `logger::info` at the top of `BSIS_HDRTonemapBlendCinematic_SetupTechnique::thunk`
     and `...Fade::thunk`. On the modded setup, check `CommunityShaders.log` — if the line never
     prints, the technique isn't running and the hook is the problem.
   - **Note the interaction with `Effect11`:** CustomDoF is intentionally registered *after*
     `effect11` in `Feature.cpp` (`Feature::GetFeatureList`) so its thunk wraps outermost "even when
     effect11 replaces the vanilla tonemap." Confirm that ordering still holds and that `effect11`'s
     own tonemap path actually routes through the hooked SetupTechnique on the modded setup.
2. **`ShadersOK()` is false on the modded setup** → `Draw()` returns immediately. `ShadersOK()`
   requires all 7 compute shaders compiled (`focusCS, cocCS, downsampleCS, bokehCS, gaussianCS,
   compositeCS, chromaCS`). If shader compilation failed (e.g. a modded shader package shadowing
   `Data/Shaders/CustomDoF/*`), DoF silently no-ops. The settings panel prints
   "Compute shaders failed to compile" when this happens — check it on the modded setup.
   - **Verify:** check `CommunityShaders.log` for `[CustomDoF] Failed to compile ...`.
3. **A different tonemap variant runs.** Only `HDRTonemapBlendCinematic` and `...CinematicFade` are
   hooked. If the modded setup drives a different image-space tonemap technique/vtable, neither
   thunk fires. Enumerate which HDR tonemap shader the modded load actually uses.
4. **The recorded source RT is wrong/empty when modded.** If `Main_HDRTonemap_Render` doesn't record
   a source (different render path), `Draw()` may sample the wrong RT. Less likely to explain *dead
   debug views* (debug writes regardless of source), but check after ruling out 1–3.

## Pipeline (for when invocation is confirmed working)

Compute chain in `Draw()`, all in `features/Custom Depth of Field/Shaders/CustomDoF/`:

1. **FocusCS** (1x1) — auto/manual focus distance, ADOF-style weighted depth average + temporal pull.
2. **CoCCS** (full res) — signed circle of confusion (neg = near, pos = far) from depth vs focus.
3. **DownsampleCS** (half res) — colour → half-res, pack CoC into alpha.
4. **BokehCS** (half res) — polygonal bokeh gather, rings scale with CoC.
5. **GaussianCS** ×2 (half res, per-axis) — smooth the bokeh rings.
6. **CompositeCS** (full res) — blend sharp original ↔ blurred by CoC. **Debug views are written here.**
7. **ChromaticAberrationCS** (full res) — optional fringing, writes back to kMAIN.

Constants are built in `BuildConstants()` (`CustomDoF.cpp` ~314). Depth is the kMAIN depth that
`Upscaling::UpscaleDepth` reconstructs to full output resolution (`depthIsFullRes`); the ADOF
normalised-depth space uses `DepthLinearizeRatio` (default 3000, matching ENB) — see
`Shaders/CustomDoF/Common.hlsli` `LinearizeDepth`.

Vanilla DoF is disabled while active via `ForceDisableVanillaDoF()` (`bDoDepthOfField:Imagespace`).

## Settings / debug

- `DebugCoC` → composite renders CoC (blue=near, red=far, grey=in-focus).
- `DebugDepth` → composite renders ADOF-normalised depth heatmap (white iso-line=focus plane).
- Both are produced *inside* `CompositeCS`, i.e. only when `Draw()` runs. Dead debug ⇒ `Draw()` not running.

## Git state (branch `customdof`)

```
7a7e176b3  fix(shaders): repair dangling refs inherited from effect11sh2 base
ce7512f6f  fix: complete VR removal on effect11sh2 base
b8a53b29a  Merge origin/dev into customdof
eae842751  feat(dof): add Custom Depth of Field on effect11sh2
```

- Based on `origin/effect11sh2` (which shipped a half-applied VR removal; the two `fix:` commits
  complete it so the branch builds).
- C++ build and `prepare_shaders`/`hlslkit` validation are green. Runtime shader compile is the real
  test — `hlslkit`'s config matrix does not exercise every permutation.
- Backup of the original session state: branch `backup/session-start-snapshot`.

## Key files

| Concern | File |
|---|---|
| Invocation / hooks | `src/Features/CustomDoF.cpp` → `PostPostLoad`, `*_SetupTechnique::thunk`, `Main_HDRTonemap_Render::thunk` |
| Per-frame entry | `src/Features/CustomDoF.cpp` → `Draw()` (~395) |
| Constants | `src/Features/CustomDoF.cpp` → `BuildConstants()` (~314) |
| Settings + UI | `src/Features/CustomDoF.h` (`Settings`), `CustomDoF.cpp` → `DrawSettings()` |
| Registration | `src/Feature.cpp` (after `effect11`), `src/Globals.cpp/.h` |
| Shaders | `features/Custom Depth of Field/Shaders/CustomDoF/*.hlsl(i)` |
| Shared math | `features/Custom Depth of Field/Shaders/CustomDoF/Common.hlsli` |
