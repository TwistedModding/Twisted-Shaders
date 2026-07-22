# Shadow Cascade Pipeline (`iNumSplits`) — Reverse Engineering Map

RE of SkyrimSE.exe (AE 1.6.1170, unpacked, Ghidra addresses `0x14xxxxxxx`) answering:
why `iNumSplits:Display` = 3 and 4 misbehave, why 0 crashes, and everything needed to
support 1–4 cascades properly. Cross-checked against ENB's d3d11.dll.

All game functions below were renamed/commented in the shared Ghidra project
(SkyrimSE.exe.unpacked.exe) during this pass.

## TL;DR root causes

| iNumSplits | What happens | Root cause |
| --- | --- | --- |
| 1–2 | Works | Designed range (default 2) |
| 3 | Engine-correct, looks bad | Whole CPU+shader path genuinely supports 3. What users perceive as "bugged" is quality: one shared rasterizer depth bias for all cascades (heavy acne on the huge 3rd cascade), no cascade 1→2 blend (hard seam), and CS features only consuming 2 cascades. ENB "fixes" it only because its DetailedShadows filtering (`DirectShadowsQualityNear/Middle/Far` — exactly 3 tiers) replaces the worst part |
| 4 | Badly broken | `BSShadowDirectionalLight` has a **hard 3-slot layout**: `startDist[3]`@`+0x598`, `endDist[3]`@`+0x5A4`, sun timer@`+0x5B0`, moved flag@`+0x5B4`, object ends at `0x5B8`. The unclamped cascade loop writes `start[3]` → clobbers `end[0]`, and `end[3]` → clobbers the sun-update timer. Result: cascade selection collapses (cascade 1/3 never sampled) **and** the sun direction re-snaps every frame → shadow swimming. Additionally the shader only declares `ShadowMapProj[3]` and `EndSplitDistances.xyz` |
| 0 | Crash | `Renderer::CreateDepthStencilTarget`@`140e45180` never checks the `CreateTexture2D` HRESULT. `ArraySize = iNumSplits = 0` → creation fails → null texture/DSV/SRV → AV on first shadowmap clear/bind. (All CPU cascade loops are `!= 0`-guarded; the crash is purely the D3D resource path) |

`iNumSplits` is read exactly 3 times, all at init: `ShadowSceneNode::ctor`@`14149fbb0`
(passes the **raw INI value** as cascade count — no clamp anywhere) and twice in
`Renderer__CreateRenderTargets`@`1414cf210` (depth-stencil array sizes). Changing it
requires a restart.

## Full pipeline map

### 0. Resources (`Renderer__CreateRenderTargets`@`1414cf210`)

Depth-stencil targets (enum `RE::RENDER_TARGETS_DEPTHSTENCIL`):

| Idx | Name | Size | ArraySize | Role |
| --- | --- | --- | --- | --- |
| 2 | `kSHADOWMAPS_ESRAM` | `iShadowMapResolution`² | **`iNumSplits`** | Cascade render target *and* the texture sampled by the mask (t3/t4), slice = cascade index |
| 3 | `kVOLUMETRIC_LIGHTING_SHADOWMAPS_ESRAM` | res/8 ² | **`iNumSplits`** | VL raymarch shadowmaps |
| 4 | `kSHADOWMAPS` | res² | **8** | Slices 0–3: pool for spot/omni shadow lights (free-slice bitmask `gShadowmapSlicePoolMask`@`142035798`, init `0b1111`); slices 4–7: focus shadows (base slice constant 4 @`141ac07b0`) |

`Renderer::CreateDepthStencilTarget`@`140e45180`: per-target tables hold **8 slice DSVs**
(writable @entry+0x2020, read-only @+0x2060) — the engine's own per-target slice ceiling.
No HRESULT checks anywhere (the `iNumSplits=0` crash).

### 1. Object graph

`ShadowSceneNode::ctor`@`14149fbb0` → allocates `BSShadowDirectionalLight` (0x5B8 bytes,
stored at SSN`+0x210`), ctor@`141511650` passes `iNumSplits` → virtual 0x0B
`BSShadowLight::SetShadowMapCount`@`1414f02d0`, which resizes the
`BSTArray<ShadowmapDescriptor>`@`+0x148` (stride 0xF0) — the descriptor array itself is
**fully dynamic, any count**. Per descriptor: `NiCamera`@+0x40, `BSShaderAccumulator`@+0x48
(renderMode 0xE), `renderTarget`@+0x54, `shadowmapIndex`@+0x58, cull planes @+0x5C,
`unitsPerTexel`@+0xCC, viewport rect @+0xD0, `BSCullingProcess`(0x301F8 bytes!)@+0xE0.
CommonLib's `RE::BSShadowLight` header matches all of this. 4 inline focus descriptors
@`+0x160`. SSN also sizes a queue array to `iNumSplits + 8` (cascades + 8 kSHADOWMAPS
slices) — safe for any count.

**The only fixed-size cascade state in the engine** is the directional light tail:

```
+0x560 cached sun dir      +0x578 main shadow NiCamera   +0x580 BSTArray<cull procs>
+0x598 float startDist[3]  +0x5A4 float endDist[3]
+0x5B0 sun-update timer    +0x5B4 cameraMoved flag       sizeof == 0x5B8
```

### 2. Per-frame cascade math (`BSShadowDirectionalLight::UpdateCamera`@`141512230`, 9.8 KB)

- Sun handling: `bDisableShadowJumps` off → timer-based snap (`fSunUpdateThreshold`,
  `fSunStaticTimeUpdateScale`, timer @`+0x5B0`); on → `InterpolateSunDirection`@`1415148c0`
  (also reads the timer).
- Split fractions (count = `+0x140`, **unclamped loop**):
  `frac[0] = min(fShadowDistance/count, max(fFirstSliceDistance, 500)) / fShadowDistance`,
  then linear ramp to 1.0. Stack buffer holds 5 fractions.
- Distances: `end[i] = 0.5 * (uniform + logarithmic) + fSplitOverlap` (the classic
  "practical split scheme"; constants 0.5@`141ad285c`, 2.0@`141ad288c`),
  `start[0] = camNear`, `start[i+1] = end[i] − 2·fSplitOverlap`.
- Per cascade: fit ortho volume to the 8 sub-frustum corners
  (`FitCascadeVolumeToPoints`@`141514c10`), write cull planes into the descriptor's
  culling process, texel-snap the camera using `unitsPerTexel` (skipped when
  `bDirShadowMapFullViewPort`), lazily create camera + accumulator.

This function is where **count=4 corrupts memory** (see TL;DR). Note the repo's
`ShadowmapCascadeCullingFix` already hooks the culling-plane call inside this function
(RelocationID 101499/108496) to fix the fSplitOverlap culling gap.

### 3. Accumulation & render

- `BSShadowDirectionalLight::Accumulate` → `AccumulateCascades`@`141511c80`: per cascade
  sets accumulator light index/mask (`1 << globalLightIndex`, 0 past bit 31 — the overflow
  LLF already guards) → `BSShadowLight::AccumulateShadowmapCulling`@`1414f0920`.
- Pass building `GetRenderPasses_ShadowMapOrMask`@`1414af030`: loops
  `shadowMapCount + 4` shadowmaps (cascades + 4 focus); mask passes carry a per-pass
  **cascade-visibility bitmask byte** (`BSRenderPass+0x1D`, bit per cascade the geometry
  intersects; later passes via virtual 0x0D `GetPassExtraParam`). All count-dynamic.
- `BSShadowDirectionalLight::Render`@`141511d60`:
  1. if `iEnableShadowCastingFlag == 2`: every cascade → target 3 (VL), slice i
  2. every cascade → target 2 (ESRAM), slice i
  3. focus: inline descriptors → target 4, slice 4+i
  Each via `BSShadowLight::RenderShadowmapDescriptor`@`1414f0cf0` (binds DSV slice, clears,
  draws accumulated geometry; **also** the spot/omni slice-pool allocator, and writes the
  final `lightTransform` (view·proj) into descriptor+0x00). The repo's
  `ShadowmapCascadeRasterizerFix` hooks these calls (RelocationID 101495/108489 + 0xC6)
  to inject per-cascade depth bias — vanilla shares **one** bias for all cascades.

### 4. Shadow mask (sampling) — the real shader-side limits

`BSUtilityShader::SetupTechnique`@`1414fa160`, RENDER_SHADOWMASK branch, fills
PerTechnique (b0):

```
for (i = 0; i < shadowMapCount; i++)          // UNCAPPED, writes into float4s
    EndSplit[i]  = depth(end[i]);             // depth(d) = far(d−near)/(d(far−near))
    StartSplit[i]= depth(start[i]);
EndSplit[2] = EndSplit[count−1];              // range cutoff  (count==0 → reads [-1]!)
EndSplit[3] = (float)count;                   // cascade count
StartSplit[3] = 4.0;                          // focus base slice in kSHADOWMAPS
```

Binds t3/t4 = ESRAM depth SRV (cascades), t6 = kSHADOWMAPS SRV (focus).

`BSUtilityShader::SetupGeometry`@`1414fae40` → `WriteShadowProjections`@`1414fbd30` fills
PerGeometry (b2): for each cascade bit in `pass+0x1D` (bounded only by `shadowMapCount`):
`ShadowMapProj[i] = transpose(descriptor[i].lightTransform + posAdjust)` at stride 12
floats — **count=4 writes c25–c27, past the shader's declared `ShadowMapProj[3]`**
(c16–c24) into the mapped cbuffer ring. Focus → `FocusShadowMapProj[0..3]`.
`ShadowLightParam.yz = shadowBiasScale · k · fShadowDirectionalBiasScale` (single bias
for all cascades — sampling side).

Shader (`package/Shaders/Utility.hlsl`, faithful vanilla transcription):

```hlsl
float4x3 ShadowMapProj[3];                       // exactly 3 matrix slots
if (EndSplitDistances.z >= depth) {              // .z = last cascade end (forced by CPU)
    cascade = 0;
    if (2.5 < EndSplitDistances.w && EndSplitDistances.y < depth) cascade = 2;
    else if (EndSplitDistances.x < depth)                          cascade = 1;
    ...sample t3/t4 slice `cascade`...
    // blend exists ONLY between cascade 0 → 1 (StartSplitDistances.y)
}
```

So the shader ceiling is **3 cascades** (selection tests indices 0–2, 3 matrix slots,
distances in one float4 with .w = count). The vanilla VL raymarch CS
(`ISVolumetricLightingGenerateCS.hlsl`) has the same 3-cascade design
(`ShadowMapProj[3]`, `EndSplitDistances float3`, `ShadowMapCount >= 3` gate).

### 5. ENB (d3d11.dll) findings

ENB does **not** patch the game's cascade code and has no references to `iNumSplits` or
the game's shadow cbuffer names. It wraps the D3D11 device, observes the game's constant
uploads, and applies its own shadow filtering. Its parameter set models exactly three
directional tiers: `DirectShadowsQualityNear/Middle/Far` (plus
`DetailedShadowQuality`, `ShadowQuality`). Conclusion: "iNumSplits=3 works with ENB"
because the engine's 3-cascade data path is already correct and ENB's filtering replaces
vanilla's weakest part (shared depth bias / PCF quality). ENB does nothing for 4 splits.

## What "supporting all of them properly" requires

**iNumSplits=0** — decide semantics: either treat as "shadows off" (skip the directional
shadow render + mask and clamp resource ArraySize to 1), or simply clamp the INI to
[1..4] at the `ShadowSceneNode::ctor` read and both `CreateRenderTargets` reads. Clamping
is one hook / three patch sites and is the sane default.

**iNumSplits=3** — engine already correct. Repo work is quality:
1. `ShadowmapCascadeRasterizerFix` already provides per-cascade bias for 3 cascades
   (`maxCascades = 3`, tuned descriptors) — the actual fix for the perceived vanilla bug.
2. Optional: add a cascade 1→2 blend in `Utility.hlsl` (mirror the existing 0→1 blend).
3. Extend `Deferred::CopyShadowLightData` + `DirectionalShadowLightData`
   (`Common/ShadowSampling.hlsli`, t98) from the current hard-coded **2** cascades
   (`ShadowProj[2]`, `float2` split distances) to 4, so CS features (water, effect,
   VL, LLF `t99` sampling) use all cascades.

**iNumSplits=4** — needs engine surgery, all of it hookable from this repo:
1. **Split-distance storage**: the 3-slot arrays at `+0x598/+0x5A4` overflow. Options:
   (a) hook `UpdateCamera` (already partially hooked by CullingFix) and maintain our own
   `start[4]/end[4]` side table keyed by light, writing only 3 back to the engine fields;
   or (b) replace `UpdateCamera` wholesale (large but we already RE'd 100% of it).
   The sun timer at `+0x5B0` must never be written by split math.
2. **Constant upload**: replace/augment the RENDER_SHADOWMASK path of
   `BSUtilityShader::SetupTechnique` + `WriteShadowProjections` (or post-write our own
   cbuffer slots): 4 end/start distances (needs a second float4 or reuse of
   FocusShadowFadeParam-adjacent space) and `ShadowMapProj[4]`.
3. **Mask shader**: we own `Utility.hlsl` — declare `ShadowMapProj[4]`, extend selection
   to index 3 (`3.5 < count && EndSplit.z < depth`), add a 4th distance channel, keep
   `StartSplitDistances.w = 4` untouched (focus). Same for
   `ISVolumetricLightingGenerateCS.hlsl` and the repo's own `ShadowSampling.hlsli`.
4. **Resources are already fine**: ESRAM targets get `iNumSplits` slices automatically;
   kSHADOWMAPS layout (4 pool + 4 focus) is untouched by cascade count; DSV tables hold 8.
5. **RasterizerFix**: bump `maxCascades` to 4 and add a 4th bias descriptor.
6. Pass building, accumulation, render loops, per-pass cascade bitmask: already
   count-dynamic, nothing to do.

## Implementation (July 2026): full 4-cascade support

Shipped as the `ShadowCascadeExtension` engine fix
([src/EngineFixes/ShadowCascadeExtension.cpp](../../src/EngineFixes/ShadowCascadeExtension.cpp))
plus shader/feature updates. SE 1.5.97 and AE 1.6.1170 verified; other builds fail the
byte-verification and gracefully clamp to 3; VR clamps to 3 (its object layout differs).

1. **Split-array relocation** — the `BSShadowDirectionalLight` allocation grows
   0x5B8→0x5D8 and every engine instruction touching `startSplitDistances` /
   `endSplitDistances` (6 sites in UpdateCamera, 2 in SetupTechnique, 2 in the VL writer)
   is displacement-patched to relocated 4-slot arrays at `+0x5B8`/`+0x5C8` — behind the
   sun timer instead of before it. Every site is memcmp-verified against the expected
   instruction bytes before any write (all-or-nothing transaction). A thunk on the ctor
   call clamps the count and zeroes the new arrays.
2. **INI clamp** — `iNumSplits:Display` clamps to [1..4] (or [1..3] unpatched/VR) at
   install and again in the `BSShaderRenderTargets_Create` hook right before the engine
   sizes the shadowmap depth-stencil arrays; this also kills the `iNumSplits=0` crash.
3. **t98 carries the full cascade set** — `DirectionalShadowLightData` widened to
   `ShadowProj[4]` + 4-lane world-space split distances + depth-space equivalents +
   `CascadeCount`. `Deferred::CopyShadowLightData` reads splits through
   `ShadowCascadeExtension::GetSplitDistances` (relocation-aware).
4. **Shadow mask** — `Utility.hlsl` RENDER_SHADOWMASK declares `ShadowMapProj[4]`
   (engine's own `WriteShadowProjections` fills all four by reflection), selects among up
   to 4 cascades using the t98 depth-space planes (fallback to engine constants until the
   first upload), and blends across *every* adjacent cascade boundary (vanilla only
   blended 0→1).
5. **Constant-buffer pool bypass** — the engine's PerGeometry pool has 28 entries
   (max 27 registers); `ShadowMapProj[4]` makes the mask PerGeometry exactly 28 registers,
   so ShaderCache now provides private constant buffers for out-of-pool sizes. This also
   fixed a latent bug: the spot/paraboloid mask permutations (`float4x4 ShadowMapProj[3]`,
   also 28 registers) were silently getting an out-of-bounds pool pointer; they now
   declare `[1]` (only `[0]` was ever used) and fit the pool.
6. **Volumetric lighting fix (vanilla bug, count>=3)** — the engine's VL constant writer
   fills only `min(count, 2)` cascade matrices while the raymarch CS selects up to 3, and
   computes its furthest-split constant with an out-of-bounds read. A post-hook writes the
   cascade-2 matrix + correct split constants. VL stays 3-cascade (its cbuffer has no room
   for a 4th matrix without growing the engine's staging block); with 4 cascades VL fog
   shadows end at cascade 2's far plane.
7. **Feature consumers** — LLF `GetDirectionalShadow`, Exponential Height Fog and
   Skylighting probes now select cascades via the shared `SelectShadowCascades` helper
   (ShadowSampling.hlsli) driven by `CascadeCount`. Volumetric Shadows (VSM) intentionally
   stays 2-cascade — its mip-per-cascade pipeline is a separate project.
8. **Rasterizer bias** — `ShadowmapCascadeRasterizerFix` gained a 4th per-cascade bias.

Additional IDs used by the implementation: SSN ctor 99686/106320,
BSShadowDirectionalLight ctor 101491/108485, SetupTechnique 100976/107759, VL writer
100310/107027 (callers 100308+0x9 / 107025+0x9, AE-only second site 107023+0x1F3), VL
staging block 527948/414886.

## Runtime-configurable cascade count (July 2026)

The count is switchable in game (Dynamic Settings → `iNumSplits:Display`,
IDs 513757/391727 = the Setting's value field) without recreating any resources:

- **Boot at the maximum**: when the extension patches are live, the `iNumSplits` read in
  `ShadowSceneNode::ctor` is rewritten to a constant 4 (`MOV EBP,4`; sizes both the
  descriptor array and the count+8 shadowmap queue), and an
  `AllocationSizeOverride` RAII in the `BSShaderRenderTargets_Create` hook forces the
  Setting to 4 while the depth-stencil arrays are sized. Cost: the ESRAM shadowmap
  arrays always hold 4 slices (~64 MB/slice at 4096²).
- **Per-frame enforcement**: `ShadowCascadeExtension::EnforceCascadeCount` writes the
  Setting value into `BSShadowLight::shadowMapCount` — the field every engine loop
  (camera update, accumulation, render, constant upload) reads per use. Descriptors are
  never created or destroyed at runtime; shrunk cascades idle.
- **Frame-boundary constraint (learned the hard way)**: the write happens in the
  `IDXGISwapChain::Present` hook, next to `State::Reset()`. Shadow *accumulation* runs at
  the top of `Main::Draw`, so switching mid-frame strands accumulated `BSRenderPass`
  lists in shrunk cascades; the passes dangle when the per-frame pass pool recycles, and
  a later grow renders the stale lists — a use-after-free crash with no crashlog. At
  Present, every accumulator has been drained by this frame's renders and the next
  frame's culling jobs have not been dispatched, so any grow/shrink sequence is safe.
- On unverified builds (no patches) the runtime range is capped at the boot count
  (growing past it would index past the boot-sized ShadowSceneNode queue); on VR the
  extension is inactive and the same mechanism allows [1..boot] switching.

## Key addresses / IDs (AE 1.6.1170 static)

| Thing | Address | Notes |
| --- | --- | --- |
| `Setting iNumSplits:Display` | `1420357E8` (value `+8`) | read @`14149fea0`, `1414cfb78`, `1414cfbb6` |
| `Setting fSplitOverlap` | `142035C80` | RelocationID 513805/391863 |
| `Setting fShadowDistance` / `fFirstSliceDistance` | `142035BF0` / `142035C08` | 8000 / 1250 |
| `Setting fShadowDirectionalBiasScale` | `142035CB0` | 0.3 |
| `ShadowSceneNode::ctor` | `14149FBB0` | dirLight alloc 0x5B8 |
| `BSShadowDirectionalLight::ctor` | `141511650` | count passed raw in EDX |
| `BSShadowLight::SetShadowMapCount` (vf 0x0B) | `1414F02D0` | dynamic descriptor array |
| `BSShadowDirectionalLight::UpdateCamera` (vf 0x10) | `141512230` | = repo "SetFrameCamera" 101499/108496 |
| `BSShadowDirectionalLight::Render` (vf 0x0A) | `141511D60` | = repo "RenderShadowmaps" 101495/108489 |
| `BSShadowLight::RenderShadowmapDescriptor` | `1414F0CF0` | slice pool + lightTransform |
| `GetRenderPasses_ShadowMapOrMask` | `1414AF030` | pass cascade bitmask +0x1D |
| `BSUtilityShader::SetupTechnique` | `1414FA160` | EndSplit/StartSplit packing |
| `BSUtilityShader::WriteShadowProjections` | `1414FBD30` | ShadowMapProj writer |
| `Renderer::CreateRenderTargets` | `1414CF210` | was misnamed CalculateAndDrawShadowCasterLights |
| `Renderer::CreateDepthStencilTarget` | `140E45180` | unchecked HRESULT, 8-slice DSV tables |
| Focus base slice constant (4) | `141AC07B0` | `StartSplitDistances.w` |
| kSHADOWMAPS slice pool bitmask | `142035798` | init `0b1111` |
