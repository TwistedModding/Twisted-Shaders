# Engine INI graphics settings — exposure audit

Audit of every shader/graphics-related setting in the STEP wiki INI references
([Skyrim INI](https://stepmodifications.org/wiki/Guide:Skyrim_INI),
[SkyrimSE SkyrimPrefs INI](https://stepmodifications.org/wiki/SkyrimSE:SkyrimPrefs_INI))
against what the Dynamic Settings feature can expose live. RE performed 2026-07-22 on
SkyrimSE 1.6.1170 (AE) and 1.5.97 (SE); all shipped Address Library ids were
reverse-mapped from traced RVAs on **both** binaries via the versionlib databases.

On AE 1.7.104 every shipped AE id still resolves to the same global: for each id, the set
of functions that reference its address was compared between 1.6.1170 and 1.7.104. They
match, differing only by a reference or two per id where 1.7 moved code into new functions.
GOG 1.6.1179 uses the AE ids and was not run.

Classification model (see `src/Features/DynamicSettings.h`):

- **Type A** — the render path reads the static `RE::Setting` value field every
  frame (or at each relevant object creation). Bound by name; version-independent.
- **Type B** — the engine copies the setting into a separate cached global; the
  entry binds the copy through a SE/AE Address Library id pair and mirrors the
  `RE::Setting` so engine cache refreshes don't undo the edit.
- **Init-baked** — read once into an object member or sized resource at startup;
  cannot be live without a dedicated hook (listed below as future work).
- **Dead** — no reader in the SE/AE binaries, or wiki-verified placebo.

## Exposed live

Shadows: `fShadowDistance`, `fFirstSliceDistance`, `fSunShadowUpdateTime`, `iNumSplits`,
`iShadowMaskQuarter` (engine auto-recreates the mask target on change), `iShadowMapResolution`.
Object fade & LOD: `fLODFadeOutMultObjects/Items/Actors/SkyCell`, `fMeshLODFadeBoundDefault`,
`fMeshLODFadePercentDefault`, `fDistanceMultiplier`, `fSkyCellRefFadeDistance` (registered
by the engine without a section suffix).
Terrain & snow: `fBlockLevel0/1Distance`, `fBlockMaximumDistance`, `fSplitDistanceMult`,
`fLODSnowThresholdAngle`, `fHDLODSnowThresholdAngle`, `fLandTextureTilingMult`,
`fProjectedUVDiffuseNormalTilingScale`, `fProjectedUVNormalDetailTilingScale`, `bDrawLandShadows`.
Trees: `fTreeLoadDistance`, `fMeshLODLevel1/2FadeTreeDistance`, `fUpdateBudget`,
`fLeafAnimDampenDistStart/End`, `uiMaxSkinnedTreesToRender`, `bRenderSkinnedTrees`,
`bTreesReceiveShadows`.
Grass: `fGrassStartFadeDistance`, `fGrassFadeRange`, `fGrassWindMagnitudeMin/Max`,
`fTexturePctThreshold`, `iMinGrassSize`, `iMaxGrassTypesPerTexure`, `bShadowsOnGrass`.
Lights: `fLightLODRange`.
Material fades: `fSpecularLODFadeStart/End`, `fEnvmapLODFadeStart/End`,
`fDecalLODFadeStart/End`, `fEyeEnvmapLODEnd`, `fRefractionLODFadeStart/End`.
Decals: `fDecalLifetime`, `iMaxDecalsPerFrame`, `iMaxSkinDecalsPerFrame`, `uMaxSkinDecals`.
Water: `fWadingWaterQuadSize`, `bUseWaterDisplacements`, `bUseWaterReflections`.
Sky & weather: `fSunBaseSize`, `fSunGlareSize`, `bPrecipitation`, `bUsePrecipitationOcclusion`.
Effects & post: `fGamma`, `iMaxDesired` (particles), `bLensFlare` (engine registers the
section as `ImageSpace`), `bDoRadialBlur`.

## Intentionally not exposed — Community Shaders already owns them

| Setting | Owner |
| --- | --- |
| `bUseTAA` | Upscaling feature drives vanilla TAA on/off |
| `bDoDepthOfField`, `fDynamicDOFBlurMultiplier` | Post Processing has its own depth of field |
| `bEnableImprovedSnow`, `bToggleSparkles` | `State.cpp` force-disables improved snow for the deferred pipeline |
| `bUse64bitsHDRRenderTarget` | HDR Display feature |
| `bVolumetricLightingEnable`, `iVolumetricLightingQuality` | Volumetric Lighting feature (own quality/enable per interior/exterior) |
| `fLightLODStartFade` | Light Limit Fix reads it for its own light fade |
| `bEnableLandFade` | Terrain Blending force-disables |

## Future work — live-tunable with a hook (fix-later candidates)

| Setting | Blocker / plan |
| --- | --- |
| `fSunUpdateThreshold` | Engine lazily caches `cos(threshold * K)` into a global (SE id 513810 / AE 391871, sentinel `< 0` re-derives). The K/cap constants are runtime-initialized, so a slider needs the transform verified live (Cheat Engine) or a re-derive trigger: write the Setting, then store `-1.0f` in the cache and let the next `BSShadowDirectionalLight` reset re-derive it. |
| `fMeshLODLevel1FadeDist`, `fMeshLODLevel2FadeDist` | The cacher (AE `0x14147aeb0` / SE `0x141290cf0`) fans each value out to a 10-slot render-global cluster (AE `0x14332a228..0x14332a280`). Cleanest fix: id-map the cacher function and call it after writing the Settings (it is side-effect-free — pure global copies). |
| `bSAOEnable`, `bScreenSpaceReflectionEnabled`, `bIBLFEnable` | Read once in `InitializeEffects` (AE `0x141482da0`) and copied into imagespace-effect object members. Live toggle needs the pass singletons (reachable from `ImageSpaceManager`) poked, or a re-init hook. |
| `iReflectionResolutionDivider` | Sizes SSR targets in `Renderer::CreateRenderTargets`; no dirty-check like the shadow mask's. Live change requires triggering target recreation. **Never allow 0 — division by zero crash.** |
| `fTreesMidLODSwitchDist` | Read once in the `BSTreeManager` ctor (prior RE). Needs a hook. |
| `uMaxDecals` | Lazily seeds a countdown global (`if (g == -1) g = uMaxDecals`); binding either side live would corrupt the budget accounting. Needs a trace of the countdown semantics. |

## Dead in SE/AE (wiki-flagged unused, RE-confirmed where noted)

No reader exists for the value field in either binary where noted with (RE).

- `bUseWaterDepth`, `bUseWaterRefractions` — SE prefs list them, but **zero readers in
  either binary** (RE). The SkyrimPrefs entries are placebo.
- `iShadowMapResolutionPrimary` — wiki-verified placebo; the game never parses it.
- Shadow fade family: `fShadowFadeTime`, `fShadowLOD{Default,Max,Min}StartFade`, `fShadowLODRange`.
- Specular-fade-distance family in `[Display]` (the working ones are in `[LightingShader]`):
  `fSpecularLOD{Default,Max,Min}StartFade`, `fSpecularLODRange`.
- Light fade bounds: `fLightLODDefaultStartFade`, `fLightLODMaxStartFade`*, `fLightLODMinStartFade`
  (*LLF lifts the max cap programmatically; the bound itself has no visual effect).
- Legacy shader toggles: `bAllow20HairShader`, `bAllow30Shaders`, `bAllowPartialPrecision`,
  `bCompileOnRender`, `bDo30VFog`, `bDoAmbientPass`, `bDoDiffusePass`, `bDoSpecularPass`,
  `bDoTexturePass`, `bForce1XShaders`, `bForceMultiPass`, `bUseSunbeams`, `bDoTestHDR`,
  `bDoTallGrassEffect`, `bDynamicWindowReflections`, `bEquippedTorchesCastShadows`,
  `bActorSelfShadowing`, `bDecalsOnSkinnedGeometry`, `bGrassPointLighting`.
- Water leftovers (Oblivion/FO3 era): `bAutoWaterSilhouetteReflections`,
  `bForceHigh/LowDetailReflections`, `bForceLowDetailWater`, `bReflectExplosions`,
  `bUseBulletWaterDisplacements`, `bUseWaterHiRes`, `bUseWaterLOD`, `bUseWaterReflectionBlur`,
  `bUseWaterShader`, `fExterior/InteriorWaterReflectionThreshold`, `fRefractionWaterPlaneBias`,
  `fSurfaceTileSize`, `fTileTextureDivisor`, `fWadingWaterTextureRes`, `fWaterGroupHeightRange`,
  `iWaterBlurAmount`, `iWaterNoiseResolution`, `sSurfaceTexture`,
  `uMaxExterior/InteriorWaterReflections`, `uSurfaceFPS`, `bUseWaterHDR` ([MAIN]).
- Cloud leftovers: `fCloudAtlasWidth`, `sCloudInstanceMesh` (Skyrim.ini);
  `fCloudLevel0/1/2Distance`, `fCloudNearFadeDistance` (prefs).
- SpeedTree section (Oblivion's tree system): `fLODTreeMipMapLODBias`, `fLocalTreeMipMapLODBias`.
- GethitShader section: `fBlockedTexOffset`, `fBlurAmmount`, `fHitTexOffset`.
- TerrainManager: `bDisplayCloudLOD`, `bKeepLowDetailTerrain`, `uDistantTreeBlockCacheSizePerCell`,
  `bShowLODInEditor`.
- Trees: `bForceFullDetail`, `bPickSkinnedTrees`.
- Weather: `bFogEnabled`, `fAlphaReduce`, `sBumpFadeColor`, `sEnvReduceColor`, `sLerpCloseColor`.
- LOD: `fLODLandDropAmount`, `fLODLandVerticalBias`, `fLODMultTrees`, `fLodDistance`.
- Grass: `fGrassDefaultStartFadeDistance`, `fWaveOffsetRange`.
- Misc: `iNPatchNOrder/POrder`, `uVideoDeviceIdentifierPart1-4`, `fScopeScissorAmount`,
  `iLastHDRSetting`, `bDecalMultithreaded`, `bCurrentCellOnly`.

These are candidates for *reimplementation as CS features* if any prove interesting
(e.g. a working `bActorSelfShadowing`, sunbeams, or water reflection blur), since the
INI plumbing still parses them — a feature could read the value and implement the
effect the engine dropped.

## Dangerous — never expose

| Setting | Hazard |
| --- | --- |
| `iRadialBlurLevel` | CTD when changed from default |
| `bImageSpaceEffects=0` | CTD |
| `bUseWater=0` | CTD |
| `bForcePow2Textures` | CTD on load |
| `bMTRendering` | hard freeze |
| `bBloodSplatterEnabled=0` | map menu CTD |
| `iReflectionResolutionDivider=0` | division-by-zero crash |
| `iGrassCellRadius` | must equal `(uGridsToLoad-1)/2`; any other value corrupts grass |
| `bAutoViewDistance` | bugged since release (distant scenery flashing) |

## Not graphics / out of scope

`[bLightAttenuation]` (per-light falloff constants: LightLimitFix owns light falloff in CS),
window/adapter settings (`iSize W/H`, `iAdapter`, `bFull Screen`, `bBorderless`,
`iVSyncPresentInterval`, `iPresentInterval` — startup-only), screenshot settings, FOV
settings (camera, not shader work), `iShaderPackageMemoryCap` (loader tuning; risky),
`fGammaMax/Min` (menu slider bounds only).
