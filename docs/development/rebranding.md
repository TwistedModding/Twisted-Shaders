# Twisted Shaders rebranding

Status and decision log for rebranding this fork from Community Shaders to
**Twisted Shaders** (repo: `TwistedModding/Twisted-Shaders`). The approach follows
the playbook alandtse/open-shaders used in `4625f5be5` ("chore: rebrand as Open
Shaders") and `e0a16890d` ("refactor(ui): update Open Shaders branding"):
**rebrand the display layer, keep every compatibility-bearing identifier.**

## Deliberately unchanged (compatibility)

These are load-bearing names that mods, tools, and existing user installs depend
on. open-shaders kept all of them too; do not rename without a migration plan.

| Identifier | Why it stays |
| --- | --- |
| `project(CommunityShaders)` in CMakeLists.txt → `CommunityShaders.dll` | Other mods and tools DLL-check this name; changing it breaks every dependent and orphans users' `Disable at Boot` state |
| `Data/SKSE/Plugins/CommunityShaders/` (settings, themes, translations, overrides) | Users' existing settings/themes migrate automatically only if the path is stable |
| `Data/Interface/CommunityShaders/` (icons, fonts, cursors) | Same as above; also referenced by theme packs |
| `Documents/.../SKSE/CommunityShaders.log` | SKSE logging convention keyed to plugin name |
| `CommunityShaders_ImGui.ini` | ImGui layout persistence |
| devbench tool prefixes `communityshaders.*` | External MCP/REST clients are keyed to these (open-shaders did rebrand theirs to `openshaders.*`; if we follow, register the new prefix and keep the old one as an alias) |
| Feature `.ini` names / versioning infra | Version-audit + cache-invalidation machinery |
| Upstream GitHub issue links in comments | They document upstream issues; they are citations, not branding |
| ShadowCasterManager port attribution ("for Community Shaders by the Community Shaders team") | Credit for who did the port — history, not branding |

## Done (display layer)

- `src/` user-visible strings: "Community Shaders" → "Twisted Shaders"
  (menu title, home page, FAQ, message boxes, feature summaries, devbench tool
  descriptions, doc comments). "Restart CS" / "this CS version" → spelled-out
  Twisted Shaders; "CS shaders match vanilla" → "custom shaders" (mirrors
  open-shaders e0a16890d).
- `en.json` regenerated via `tools/extract-i18n.py --write`; ru/ja/zh_CN values
  containing the literal brand swapped (brand names are untranslated in all
  locales, so a literal replace is safe).
- Theme JSONs: Description/Author → Twisted Shaders Team.
- README: fork-appropriate badges, "About this fork" attribution section,
  upstream naming-convention table, clone URLs.
- Upstream CS logo assets **deleted** (`Interface/.../Community Shaders Logo/`,
  `Themes/Light/cs-logo.png`): the logo is personal-use-only, unmodified-form-only,
  and not licensed for redistribution — same reason open-shaders removed it.
  `IconLoader` now looks for an optional drop-in at
  `Interface/CommunityShaders/Icons/Twisted Shaders Logo/ts-logo.png`
  (+ `Monochrome/ts-logo.png`); missing files skip the logo gracefully.

## Open items (need a decision or an asset)

1. **Logo art** — provide `ts-logo.png` (+ monochrome variant) and drop it into
   the path above; the menu header then shows it automatically.
2. **Discord link** — `src/Menu/HomePageRenderer.h` `DISCORD_URL` still points at
   the upstream CS Discord (`discord.com/invite/nkrQybAsyy`). Swap for the
   Twisted Modding invite (or remove the button).
3. **CI workflows** (`.github/workflows/`) — nexus-upload, release-build,
   maint-discord-notify, maint-cleanup-releases still reference upstream repos,
   Nexus mod IDs, and Discord webhooks. open-shaders' approach (`c02c50fe4`):
   gate steps on `github.repository == 'TwistedModding/Twisted-Shaders'` and
   re-point secrets/IDs. Needs the fork's Nexus mod ID + webhook secrets, so this
   is a separate pass.
4. **devbench prefix** — decide whether to add `twistedshaders.*` aliases
   alongside `communityshaders.*` (see table above).
5. **`.claude/CLAUDE.md` / `AI-INSTRUCTIONS.md`** — still describe upstream
   branch/release processes (semantic-release on community-shaders org). Rewrite
   once the fork's own release process exists.
6. **Docker section in README** — image/dir names still say
   `skyrim-community-shaders`; harmless (local names), rename at leisure.
7. **`docs/` and wiki links** — assorted upstream wiki links remain; retarget if
   the fork grows its own wiki.
8. **Nexus/mod-page name** — out of repo scope, but the in-game update checker
   (if any) and packaging names in CMake (`Package-*`, AIO zip names) derive from
   `PROJECT_NAME` and will still say CommunityShaders. Rename only the archive
   *filenames* if desired — not `project()` itself (see table).
