# Shader Development Workflow

## Quick Reference

```bash
# Fast shader-only deployment (recommended for dev iteration)
cmake --build build/ALL --target COPY_SHADERS

# Full deployment (DLL + tests + shaders)
cmake --build build/ALL --target DEPLOY_ALL

# Prove an HLSL refactor changed no behavior (compares compiled DXBC vs a git ref)
pwsh tools/verify-shader-refactor.ps1 package/Shaders/Foo.hlsl   # or tools/verify-shader-refactor.sh
```

## Verifying refactors

`tools/verify-shader-refactor.ps1` (bash wrapper: `tools/verify-shader-refactor.sh`)
compiles a shader from a base git ref and from the working tree across the
`HDR_OUTPUT` permutations, then compares the compiled bytecode. The base
ref's whole include tree is materialized (via `git archive`), so the base compiles
against base-ref `.hlsli` headers and the working tree against working headers — a
refactor that also edits a shared header is compared correctly, not masked:

-   **IDENTICAL** SHA-256 of the `.cso` ⇒ the refactor is a provable no-op (fxc emits
    no timestamps without `/Zi`, so identical source ⇒ identical bytes).
-   **DIFFERS** ⇒ it dumps and diffs the `/Fc` assembly so a legitimate-but-non-identical
    change can be reviewed.

Exit codes: `0` all identical, `2` some differ, `1` compile error. Defaults to comparing
the working tree against `merge-base(HEAD, origin/dev)`; pass `-BaseRef <ref>` to override.
Requires `fxc.exe` from the Windows SDK. The permutation sweep is strong evidence, not the
full `shader-validation.yaml` matrix — pass `-Permutations` for exotic define combos.

## Fast iteration, without paying a full shader recompile

Three separate mechanisms interact here; picking the wrong one is what makes
iteration feel slow.

### Pick the narrowest build for what you changed

| What changed               | Command                                                                     | Cost                                                       |
| -------------------------- | --------------------------------------------------------------------------- | ---------------------------------------------------------- |
| C++ only, no in-game test  | `cmake --build --preset Dev-Fast`                                           | fastest; never deploys                                     |
| C++, needs an in-game test | build the `CommunityShaders` target under a `*-WITH-AUTO-DEPLOYMENT` preset | DLL+PDB only, via POST_BUILD; does not touch shaders/tests |
| Shader only                | `cmake --build <dir> --target COPY_SHADERS`                                 | content-diffed, no DLL/tests                               |
| Everything (pre-push)      | `cmake --build <dir> --target DEPLOY_ALL`                                   | DLL + shaders + tests                                      |

There is no separate `DEPLOY_DLL` target: building just the `CommunityShaders`
target under an auto-deploy preset already deploys only the DLL/PDB via its own
`POST_BUILD` step, without pulling in `PREPARE_AIO`/`COPY_SHADERS`.

### Why a branch switch used to recompile every shader in-game

The runtime disk cache (`src/ShaderCache.cpp`) checks a manifest-recorded XXH3
content digest of a shader's source (and its transitive `#include` closure)
against the compiled cache blob, falling back to an mtime comparison only when
no digest is on record yet (a cache built before the manifest existed). This is
already correct in principle, since an untouched file's content never changes
its digest and never re-triggers, regardless of mtime. Historically (before the
digest existed) the check was mtime-only, and the problem was one hop upstream: deploying the
staged AIO shader tree into the game's `Data/Shaders` folder used `robocopy`'s
timestamp/size comparison, which can't tell "same content, different mtime"
apart from "actually changed." `CMakeLists.txt` compensated for this
(`#2251`) by wiping the entire staged AIO tree (Shaders included) whenever
`git rev-parse --short HEAD` changed, forcing every file to a fresh mtime so a
legitimately-changed file always won that comparison against a stale
manually-installed one. The side effect: switching branches (or committing)
gave every unchanged shader a fresh mtime too, so the game recompiled
everything on next launch regardless of whether that shader actually differed
between the two branches.

**In this fork** the AIO-staging -> game-folder hop is still `robocopy`-based
(upstream open-shaders #321's `SyncShaderDeploy.cmake` was not ported), so a
branch switch can still refresh shader mtimes. The manifest digest makes that
harmless for the runtime cache: a content-identical shader hashes the same and
is not recompiled, regardless of its mtime.

### The two in-game toggles

Independent of the build-side fix above, two menu settings control the
runtime cache's own staleness check:

-   **Skip Unchanged Shaders** (`SettingsTabRenderer`, default on): the
    mtime fallback described above, used only when no manifest digest is on
    record yet for a given blob.
-   **File Watcher** (`AdvancedSettingsRenderer`, default off): watches
    `Data\Shaders` for real filesystem write events (`efsw`) instead of
    re-stat-ing on demand. It tracks a shader's real mtime _at the moment a
    write event fires_, so it only reacts to files that were actually
    (re)written, so a content-identical deploy that the sync script correctly
    skips produces no write event and no false recompile, while a genuinely changed
    shader produces exactly one event and one targeted recompile. This is why
    the content-based deploy hop above and FileWatcher compose correctly with
    no FileWatcher-side change needed: FileWatcher was already only as good as
    the write events it's fed, and those are now accurate.

### Routine version bumps no longer force a full recompile

`ValidateDiskCache` used to wipe the entire disk cache (`DeleteDiskCache()`) on
_any_ `PluginVersion` mismatch in `Data/ShaderCache/Info.ini`, i.e. every single
release, whether or not that release actually touched a shader. Since the
manifest digest is now authoritative for individual blob staleness, a
`PluginVersion` bump with every feature's enabled/version state unchanged keeps
the existing cache instead (logged as `Plugin version changed with no
feature-state changes; keeping disk cache`); each shader still gets
individually re-validated against its content digest on the next request, so a
release that genuinely changed a shader still recompiles exactly that shader,
not the whole cache. `EnabledFlip`/`FeatureVersion` mismatches keep their prior
partial-invalidation behavior unchanged.

One consequence: a shader file removed or renamed by an upstream sync no longer
gets swept away by an incidental full wipe on the next version bump. A
`PruneOrphanedShaderCacheEntries()` pass runs whenever `ValidateDiskCache`
decides to keep the cache across a version mismatch, removing manifest entries
(and their blob files) whose source `.hlsl` no longer exists under
`Data/Shaders`.

### Branch-swap A/B testing without paying any recompile tax

Even with the fix above, a branch switch that _does_ change a shader still
correctly triggers exactly one recompile for that shader, which is expected, not a
bug. To A/B two branches with zero recompile risk at all:

-   **Prefer a runtime toggle over a branch switch** when comparing a
    feature flag, not a code change: flip it via `communityshaders.feature set` /
    devbench with the game closed, or in-menu. Zero files touched.
-   **Use a separate build directory (or worktree) per branch** when you
    genuinely need two different branches built: each directory's own
    `git-head.stamp` never changes as long as you don't switch branches
    _inside_ it, so the non-shader wipe never triggers between A/B runs.
    Building from a `.claude/worktrees/`-style path hits Windows `MAX_PATH` on
    FidelityFX's generated permutation headers; `subst` a drive letter to the
    worktree root first.

## Overview

Two deployment targets for different workflows:

-   **`COPY_SHADERS`** - Fast shader-only deployment (seconds)
-   **`DEPLOY_ALL`** - Full build + tests + deployment (minutes)

### Requirements

-   Must have `AUTO_PLUGIN_DEPLOYMENT=ON` in your CMake preset
-   Must have `CommunityShadersOutputDir` environment variable set to your Skyrim directory

### Usage

#### Manual

```bash
# Fast iteration: Only copy changed shaders to game directory
cmake --build build/ALL --target COPY_SHADERS

# Or in Visual Studio: Right-click "COPY_SHADERS" target -> Build

# Full deployment (same as running cmake --build with no target):
cmake --build build/ALL --target DEPLOY_ALL
```

#### Automatic (VSCode)

You can configure VSCode to automatically deploy shaders when you save `.hlsl` or `.hlsli` files using the [RunOnSave](https://marketplace.visualstudio.com/items?itemName=emeraldwalk.RunOnSave) extension.

**See [VSCode Setup](../development/vscode-setup.md) for complete configuration instructions.**

### Prerequisites

1. Run `cmake --preset ALL-WITH-AUTO-DEPLOYMENT` at least once to create build directory
2. Set `CommunityShadersOutputDir` environment variable to your Skyrim `Data` directory
3. Ensure `AUTO_PLUGIN_DEPLOYMENT=ON` in your CMake preset

### What COPY_SHADERS does now

1. ✅ Transforms shaders from source layout → game layout (via AIO staging)
2. ✅ Copies only changed shader files (incremental robocopy)
3. ✅ Deploys to `$CommunityShadersOutputDir/Shaders`
4. ❌ Does NOT build the DLL
5. ❌ Does NOT run shader tests
6. ❌ Does NOT deploy non-shader files

### Target Comparison

| Target            | Builds DLL | Runs Tests | Copies Shaders | Use Case              |
| ----------------- | ---------- | ---------- | -------------- | --------------------- |
| `COPY_SHADERS`    | ❌         | ❌         | ✅             | Fast shader iteration |
| `DEPLOY_ALL`      | ✅         | ✅         | ✅             | Full deployment       |
| `prepare_shaders` | ❌         | ✅         | ✅ (AIO only)  | CI validation         |
