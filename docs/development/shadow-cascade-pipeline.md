# Shadow Cascade Pipeline (`iNumSplits`)

How the engine builds and samples the sun's shadow cascades, why `iNumSplits:Display` values
other than 1 and 2 misbehave in vanilla, and how `ShadowCascadeExtension` makes 1 to 4 work.

Addresses are AE 1.6.1170 (image base `0x140000000`) unless noted.

## Vanilla behaviour

| iNumSplits | What happens | Cause |
| --- | --- | --- |
| 1–2 | Works | Designed range (default 2) |
| 3 | Mask is correct, volumetric lighting is not | The volumetric lighting constant writer fills two cascade matrices while its shader selects up to three, and reads its furthest-split constant out of bounds. The mask only blends cascade 0 into 1, so the 1 to 2 boundary is a hard seam |
| 4 | Badly broken | `BSShadowDirectionalLight` ends with `startSplitDistances[3]`@`+0x598`, `endSplitDistances[3]`@`+0x5A4`, the sun interpolation timer@`+0x5B0` and a moved flag@`+0x5B4`; the object is `0x5B8` bytes. The uncapped cascade loop writes `start[3]` over `end[0]` and `end[3]` over the timer, so cascade selection collapses and the sun direction re-snaps every frame. The mask shader also only declares `ShadowMapProj[3]` |
| 0 | Crash | `Renderer::CreateDepthStencilTarget`@`140e45180` never checks `CreateTexture2D`. `ArraySize = 0` fails, and the null depth view is used on the first shadowmap clear |

`iNumSplits` is read three times, all at startup: `ShadowSceneNode::ctor`@`14149fbb0` passes
the raw INI value as the cascade count, and `Renderer::CreateRenderTargets`@`1414cf210` uses
it twice for depth-stencil array sizes. There is no clamp anywhere.

## Pipeline

### Resources (`Renderer::CreateRenderTargets`)

| `RENDER_TARGETS_DEPTHSTENCIL` | Size | ArraySize | Role |
| --- | --- | --- | --- |
| 2 `kSHADOWMAPS_ESRAM` | `iShadowMapResolution`² | `iNumSplits` | Cascade render target and the texture the mask samples (t3/t4); slice = cascade index |
| 3 `kVOLUMETRIC_LIGHTING_SHADOWMAPS_ESRAM` | res/8 ² | `iNumSplits` | Volumetric lighting shadowmaps |
| 4 `kSHADOWMAPS` | res² | 8 | Slices 0–3: pool for spot and omni lights. Slices 4–7: focus shadows |

Each target holds 8 slice views, which is the engine's own ceiling per target.

### Objects

`ShadowSceneNode::ctor` allocates the `BSShadowDirectionalLight` and passes `iNumSplits` to
its constructor@`141511650`, which resizes `BSTArray<ShadowmapDescriptor>`@`+0x148` (stride
`0xF0`). The descriptor array is dynamic and takes any count. The scene node also sizes a
shadowmap queue to `iNumSplits + 8`. The split-distance arrays at the tail of the directional
light are the only fixed-size cascade state in the engine.

### Per-frame cascade math (`BSShadowDirectionalLight::UpdateCamera`@`141512230`)

- Split fractions, for `count = shadowMapCount` (`+0x140`), uncapped:
  `frac[0] = min(fShadowDistance / count, max(fFirstSliceDistance, 500)) / fShadowDistance`,
  then a linear ramp to 1.
- Distances: `end[i] = 0.5 * (uniform + logarithmic) + fSplitOverlap`, `start[0] = near`,
  `start[i + 1] = end[i] - 2 * fSplitOverlap`.
- Per cascade: fit an orthographic volume to the sub-frustum corners, write the culling
  planes, snap the camera to texels.

`ShadowmapCascadeCullingFix` hooks the culling-plane call in this function.

### Accumulation and render

- Accumulation runs per cascade at the top of `Main::Draw`. Mask passes carry a
  cascade-visibility bitmask (`BSRenderPass+0x1D`).
- `BSShadowDirectionalLight::Render`@`141511d60` renders every cascade into target 3
  (volumetric lighting) and then into target 2, slice = cascade index. It stores the cascade
  index in `ShadowmapDescriptor::shadowmapIndex` right before each
  `BSShadowLight::RenderShadowmapDescriptor` call; `ShadowmapRasterizerFix` hooks the target 2
  calls and uses that index to pick a depth bias per cascade.

### Shadow mask

`BSUtilityShader::SetupTechnique`@`1414fa160` fills PerTechnique for `RENDER_SHADOWMASK`:

```
for (i = 0; i < shadowMapCount; i++)     // uncapped
    EndSplit[i]   = depth(end[i]);       // depth(d) = far * (d - near) / (d * (far - near))
    StartSplit[i] = depth(start[i]);
EndSplit[2] = EndSplit[count - 1];       // range cutoff
EndSplit[3] = count;
StartSplit[3] = 4;                       // first focus shadow slice in kSHADOWMAPS
```

`BSUtilityShader::WriteShadowProjections`@`1414fbd30` fills PerGeometry: for each cascade bit
in the pass, `ShadowMapProj[i] = transpose(descriptor[i].lightTransform + posAdjust)`, bounded
only by `shadowMapCount`. With 4 cascades it writes registers 25–27, past vanilla's
`ShadowMapProj[3]`.

The vanilla mask shader selects among cascades 0–2 and blends only 0 into 1. The volumetric
lighting compute shader has the same three-cascade design.

## The fix

[`ShadowCascadeExtension`](../../src/EngineFixes/ShadowCascadeExtension.cpp), with shader and
shader cache changes.

1. **Split-array relocation.** The directional light's allocation grows from `0x5B8` to
   `0x5D8`, and each instruction that touches the split arrays (6 in `UpdateCamera`, 2 in
   `SetupTechnique`, 2 in the volumetric lighting writer) has its displacement rewritten to
   4-slot arrays at `+0x5B8` and `+0x5C8`, behind the timer. Every site is compared against the
   expected instruction before anything is written; on a mismatch nothing is patched and the
   count is limited to 3.
2. **Setting clamp.** `iNumSplits:Display` is clamped to `[1..4]` (`[1..3]` unpatched) at
   install and again in the `BSShaderRenderTargets_Create` hook, since the game loads its INIs
   after plugins install.
3. **Boot at the maximum.** The `iNumSplits` read in `ShadowSceneNode::ctor` becomes a
   constant 4, and the setting is forced to 4 while the render targets are created. The
   descriptor array, shadowmap queue and depth-stencil arrays are always sized for 4 cascades,
   so the count can change later without reallocating. The cost is two extra shadowmap slices
   in memory when fewer cascades are in use.
4. **Live count.** `EnforceCascadeCount` writes the setting into `shadowMapCount`, the field
   every engine loop reads. It runs in the `IDXGISwapChain::Present` hook and nowhere else: a
   mid-frame change leaves already-accumulated render passes in the dropped cascades, the pass
   pool recycles them, and a later grow renders the stale lists (use-after-free, no crash log).
   A cascade added by a grow fades in over 0.25 s.
5. **Shadow data buffer (t98).** `Deferred::DirectionalShadowLightData` carries four
   projections, the split planes as view-space distances and as post-projection depths, the
   fade weights and the cascade count. `Common/DirectionalShadowData.hlsli` is its only HLSL
   declaration; shaders with their own register layout set
   `DIRECTIONAL_SHADOW_LIGHTS_REGISTER` before including it.
6. **Shadow mask.** `Utility.hlsl` declares `ShadowMapProj[4]`, takes the split planes from
   t98 (the engine constants cannot express cascade 2's end with four cascades) and blends
   across every cascade boundary. Until the buffer describes the current count it falls back
   to the engine constants.
7. **Constant buffer pools.** The engine's pools are fixed arrays indexed by buffer size in
   registers: 20 PerTechnique, 10 PerMaterial, 28 PerGeometry. The four-matrix mask buffer is
   exactly 28 registers, one past the pool, so `ShaderCache` gives out-of-pool sizes their own
   buffer. The spot and paraboloid mask permutations were already 28 registers.
8. **Volumetric lighting.** A hook after the engine's constant writer adds the third cascade
   matrix and the correct split constants. The shader keeps three cascades; with four, its
   shadows end at cascade 2's far plane.
9. **Rasterizer bias.** `ShadowmapRasterizerFix` reads the cascade index from the descriptor
   and has a bias for the fourth cascade.

The count is set in the Dynamic Settings feature (`iNumSplits:Display`).

### Limits

- Volumetric Shadows stores two cascades, one per mip. It uses cascades 0 and 1 whatever the
  count, so its range shrinks as more cascades divide the same shadow distance, and it is off
  with one cascade.
- Skylighting probes and Exponential Height Fog use every cascade.

### Runtimes

| Runtime | Patch tables | Checked |
| --- | --- | --- |
| SE 1.5.97 | own offsets | Offsets taken from an unpacked binary; not re-checked by the tool here because Steam encrypts the executable on disk |
| AE 1.6.1170 | AE offsets | `tools/find-shadow-cascade-sites.py` against an unpacked binary |
| GOG 1.6.1179 | AE offsets | Not run (no install). The six patched functions have the same extents as 1.6.1170 in the Address Library, and the only build-specific bytes are checked by target instead of by value |
| AE 1.7.104 | 1.7.99+ offsets | `tools/find-shadow-cascade-sites.py` against the shipped executable |

On any other executable the instruction check fails and the count stays within the vanilla 3.

`tools/find-shadow-cascade-sites.py <SkyrimSE.exe> <address library .bin>` prints the sites
for an executable, for comparing with the tables when a new version ships.

## IDs

| Thing | SE / AE ID |
| --- | --- |
| `BSShadowDirectionalLight::UpdateCamera` | 101499 / 108496 |
| `BSShadowDirectionalLight::Render` | 101495 / 108489 |
| `BSShadowDirectionalLight::ctor` | 101491 / 108485 |
| `ShadowSceneNode::ctor` | 99686 / 106320 |
| `BSUtilityShader::SetupTechnique` | 100976 / 107759 |
| Volumetric lighting constant writer | 100310 / 107027 (called from 100308 / 107025 `+0x9`, and on AE from 107023 `+0x1F3`) |
| Volumetric lighting constant staging block | 527948 / 414886 |
| `iNumSplits:Display` value | 513757 / 391727 |
| `fSplitOverlap` | 513805 / 391863 |
