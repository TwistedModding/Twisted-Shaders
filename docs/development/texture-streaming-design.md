# Engine texture streaming: design and recommendation

Status: implemented in `src/Features/VRAMSaver/TextureStream.cpp`, off by default, as a port of the streamer in
[Skyrim Performance Solution](https://github.com/dnai92/skyrimPerformanceSolution) (GPL-3.0). It replaces the texture object,
judges need by distance and runs only while video memory is short. The feedback pass below is not built.

What follows is the investigation that came before it, 2026-11-30. Its recommendation not to build a streamer was for an
instance that already ran Skyrim Performance Solution. The figures come from the logs of `C:\Twisted Skyrim` at that time.
The SE 1.5.97 loader it lists as unknown is ID 75721.

## Recommendation

Do not build a texture streamer into this mod now. Three findings decide it:

1. The test instance already runs two of them. **SPS Texture Streaming 1.0.75** shrinks far
   textures in VRAM and reloads them on approach; **Faster Textures 1.0.3** loads textures small
   and upgrades them in the background. Both hook the same engine DDS loader a third streamer
   would need, and they hand textures to each other through a private tag. A third system
   replacing the same texture objects is the conflict SPS itself documents with Texture Downscaler
   ("black textures were reported with both"). A streamer here would have to switch itself off
   beside any of the three, so on this instance it would never run.
2. The scheme in the brief (full mip chain allocated, tail uploaded, `SetResourceMinLOD`) saves
   nothing. Measured on the RTX 4090, below.
3. VRAM is not short on this machine. SPS reported 52 to 54 % of the budget in the loaded scene
   and, in its budget mode, shrank nothing. A correct streamer has no work to do here; lowering
   the figure further buys no frame time.

If the goal is a lower VRAM figure on this instance today, SPS already has the switch:
`bBudgetMode = false` in `SPS.ini` makes it shrink by distance regardless of pressure. That is a
change to the owner's instance and was not made.

If the owner wants a streamer in this mod anyway (for users who do not run SPS), the design
below is what I would build, and what is still missing before it can be built.

## What the existing mods hook

Read from their logs (`Documents\My Games\Skyrim Special Edition\SKSE\SPS.log`,
`FasterTextures.log`) and from strings in their DLLs. Verified facts unless marked.

| Mod | Hook | Purpose |
| --- | --- | --- |
| SPS | Detour on the engine DDS loader, Address Library ID 77533 (AE numbering) | create the texture at the size it last needed |
| SPS | `BSShaderResourceManager` vtable slot at 0xD0 | remember which texture the next loader call belongs to |
| SPS | `PlayerCharacter::Update` vfunc 0xAD | scan the scene, 0.4 ms per frame |
| SPS | `IDXGISwapChain::Present` | swap textures between frames |
| Faster Textures | "texture creation" and "drawing" (sites not named in its log) | load the mip tail first |
| Faster Textures | `Present`, patched "in a table of CommunityShaders.dll" | upload budget per frame, swaps |

Faster Textures chains into this mod's own Present pointer table, so any change to how this
mod hooks Present can break it. Its mip tails live in `Base Game\FasterTextures Cache`
(3.5 GiB, 9238 textures). SPS streams only textures that came straight from a DDS file and
excludes by path: `interface\`, `\maps\`, `mapmarker`, `\lod\`, `terrain\`, `fonts\`, `book`,
`\sky\`, `effects\`, `cubemaps\`, plus clothing, armor and `actors\character\` unless opted in.

## 1. Where the engine creates the texture

Ghidra MCP was unreachable for the whole session (connection refused, retried twice). The
1.7.104 executable on disk is not encrypted, so that runtime was checked by disassembling it
directly; the others could not be.

| Runtime | Loader (stream to texture) | Status |
| --- | --- | --- |
| 1.7.104 | ID 77533, RVA 0x101EE90 | verified by disassembly |
| AE 1.6.1170 | ID 77533, RVA 0xE59520 | ID resolves; no executable here to check. SPS reports in-game use of this ID on 1.6.1170 |
| GOG 1.6.1179 | ID 77533, RVA 0xE5B020 | not run (no install); ID resolves, not checked |
| SE 1.5.97 | unknown | open. ID 75724 (RVA 0xD7DFF0) is a guess from the offset between neighbouring SE/AE ID pairs and must not be used unverified |

What the 1.7.104 code shows: the function at 0x101EE90 reads the whole stream, checks the
`DDS ` magic and the 0x7C header size, and calls 0x101F570, which is the DirectXTK
`CreateTextureFromDDS` shape (it calls `ID3D11Device::GetFeatureLevel` and retries with a size
cap). That calls 0x101F230, which issues `CreateTexture2D` at 0x101F3B1 and
`CreateShaderResourceView` at 0x101F504. The result lands in `NiSourceTexture::rendererTexture`
(`BSGraphics::Texture`: resource, SRV, width, height, mips).

A hook that needs no per-runtime address exists: `ID3D11Device` vtable slots 5 and 7. It sees
every texture, but not its path, so it still needs the engine side to classify. Path-level
entry already in CommonLib: `BSShaderManager::GetTexture`, `RELOCATION_ID(98986, 105640)`.

## 2. Scheme

Measured with a standalone D3D11 program on the RTX 4090 (driver 32.0.16.2101): 64 textures,
4096x4096 BC7, 13 mips, only the 1024x1024 tail needed. Figures are
`IDXGIAdapter3::QueryVideoMemoryInfo` current usage of the test process.

| How the texture is held | Per texture | Saving |
| --- | --- | --- |
| Full chain, all mips uploaded | 21.38 MiB | baseline |
| Full chain, all uploaded, then `SetResourceMinLOD(2)` | 20.04 MiB | 6 %, cause not established |
| Full chain, only the tail uploaded, `SetResourceMinLOD(2)` | 21.38 MiB | none |
| Separate texture holding only the tail | 1.38 MiB | 94 % |
| Tiled resource (tier 2), only the tail mapped | 1.38 MiB | 94 % |

The allocation is committed whole at creation; the clamp changes what may be sampled, not what
is resident. That rules the brief's example out.

Remaining candidates:

- **Replace the texture object** (what SPS, Faster Textures and UE4's D3D11 path do). Create a
  texture with fewer or more mips on a worker thread, swap `rendererTexture` contents between
  frames, release the old one. Works on every driver. Costs: both copies exist during a swap;
  anything holding the old SRV keeps the old texture alive and stale; `CreateTexture2D` with
  large initial data can hitch if it lands on the render thread.
- **Tiled resources.** The texture keeps its identity, mips are mapped and unmapped in 64 KiB
  tiles, nothing downstream sees a pointer change. Costs: needs D3D11.2 and tiled-resource
  support; the texture cannot be immutable or created with data; reads of unmapped tiles are
  undefined on tier 1; any other mod that copies or maps engine textures (RaceMenu overlays,
  the three streamers) meets a resource type it was never tested with; few shipped D3D11 games
  exercised these driver paths.
- **Dropping the top mip for good** of textures judged distant. No machinery, but the judgement
  is made at load and the texture is wrong the moment the player walks up to it. Only correct
  with reload, which makes it the first scheme.

Recommended: replace the texture object. It is the only scheme with a track record in this
game, and the stale-SRV cost is bounded by listing the consumers (section 3). Tiled resources
are the better engine design and measured well, but the driver and third-party exposure is not
worth it for a first version.

Demand estimate. A streamer is only invisible if it knows which mip the GPU wants:

- Distance and bound size per geometry, with a safety factor (SPS uses 2.0). Cheap, needs no
  shader change, but it does not know UV density, so a tiled wall can be judged too small.
- A feedback pass. This mod replaces the lighting shaders, so it can write the mip level the
  hardware would pick, per texture set, into a small buffer and read it back. Exact for what is
  on screen; one to two frames late; blind to what is off screen. This is the one thing this
  mod can do that the existing streamers cannot.

Build order if built: distance estimate first, feedback as a second source that can only raise
a texture's level, never lower it.

No scheme can meet "never shows a lower mip than the GPU would have sampled" as an absolute:
between demand and upload there is always file read and upload time. It can be met in steady
state and bounded elsewhere (section 4).

## 3. Telling textures apart

Structural, decided at creation:

- Only textures that come through the DDS loader. Render targets, facegen tints built at run
  time, dynamic cubemaps and this mod's own resources never do.
- Only plain 2D: no cube flag, array size 1, more than `skip + 1` mips, longer edge above the
  minimum (1024 is SPS's floor).
- Only when the saving beats the reload cost (Faster Textures uses 256 KiB).

By path, as both existing mods do: UI (`interface\`, `fonts\`, `loadscreen`), maps and markers,
LOD atlases (`\lod\`, `terrain\`), sky, effects, cubemaps, books, `actors\character\` (bodies,
faces, hair, pre-baked facegen), and armor or clothing whenever a mod that copies those
textures at load is present (RaceMenu, Material Swapper Framework). Unnamed textures stay whole.

In this repository, code that keeps or reads an engine texture's SRV or texels outside the
normal bind path, and so must either be excluded by texture or made to re-read after a swap:
`LODShadows.cpp:723` (holds a `com_ptr` to the SRV), `LandscapeSeamsFix.cpp:149`,
`GrassBucketCulling.cpp:101`, `FurShells.cpp:637`, `UnifiedWater/Flowmap.cpp`,
`CSEditor/Weather/PrecipitationWidget.cpp`. TruePBR and Terrain Helper bind through
`rendererTexture` each draw and need nothing.

## 4. Failure modes

| Case | Why it shows | Bound |
| --- | --- | --- |
| Fast camera turn | none if demand is distance to the camera, not visibility | estimate ignores view direction; feedback may only raise |
| Walking or riding up to an object | upgrade starts late | upgrade when the needed size passes half the held size, not when it exceeds it; demote only after seconds of lower demand |
| Fast travel, cell load, save load | everything needed at once | hold the loading screen until every texture within the near radius is at its level |
| Cutscene or scripted camera cut, no loading screen | camera jumps to textures held small | cannot be made zero. Bounded by never dropping below a floor (1024) and by upgrading nearest first. Worst case is one to a few frames of a 1024 texture where a 4096 was due |
| Kill cam, zoom, scope, photo mode | FOV change raises demand without movement | include FOV in the estimate |
| Texture reused near and far | far instance asks low | level is the maximum over all users |
| VRAM not tight | shrinking gains nothing and risks the above | budget mode by default: do nothing until free budget falls under a reserve |
| Disk slower than movement | upgrades queue up | RAM cache of recently dropped mips; per-frame upload cap |

## 5. Expected saving

Estimate, from one scene (the save loaded in the logged session), not a measurement of a
prototype:

- Faster Textures logged 1290 textures at 4661 MiB full size for that load. By its rules 449
  of them were streamable, about 1343 MiB (29 %); the rest was excluded by path or too small.
- SPS logged the process at 52 to 54 % of its budget. I did not read the budget itself; on a
  24 GiB card it is usually near 23 GiB, which puts the process around 12 GiB. Textures are
  then well under half of it.
- Ceiling: every streamable texture two mips down saves about 1.26 GiB. That never happens,
  because near textures stay whole.
- Plausible steady state with distance-only shrinking: 0.4 to 0.8 GiB, 3 to 7 % of the process.
  With budget mode on a 24 GiB card: zero, by design.

The saving matters on 8 to 12 GiB cards with 4K texture sets. It can be measured on this
instance without new code by flipping SPS to `bBudgetMode = false` and comparing the VRAM
figure in the same scene.

## What is open before a prototype

- SE 1.5.97 loader address: needs Ghidra or a 1.5.97 executable.
- AE 1.6.1170 and GOG 1.6.1179: the ID resolves but was not checked against code.
- Coexistence: with SPS and Faster Textures enabled the feature must stay off, so it cannot be
  tested on `C:\Twisted Skyrim` without disabling both.
- Owner decision: whether a third streamer is wanted at all.
