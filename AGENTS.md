# Match Ledger product guide

Match Ledger is its own repository, checked out in Wolper at `runtime/products/matchledger/`. This guide complements Wolper's root `AGENTS.md` and applies to every source file and subagent working inside Match Ledger. Commit Match Ledger changes here first, then the submodule commit in Wolper.

## Directory layout

Organize all sources under `src/` by domain rather than flat in `src/`:

- `src/Product/` — Product composition, extension entry points, settings persistence, quality presets, and live match runtime orchestration.
- `src/Support/` — Product-wide internal utilities shared across domains: string/text helpers (`MatchLedgerText.h`), 3D math and coordinate conversions (`MatchLedgerMath.h`), Win32 file/UTF-8 helpers (`MatchLedgerFileUtil.h`), DLL-pinned background worker (`MatchLedgerWorker.h`), UpkTool/MCTS JSON query helpers (`MatchLedgerUpkQuery.h`), image/GLB decoding, and optional profiling probes.
- `src/Model/` — Match data model, stream records and containers, aim and pellet analysis, play-of-the-game scoring, play director, stateless playback evaluation, and the cheat check's interface (`MatchLedgerCombat.h`) with its placeholder.
- `src/Capture/` — Live Unreal Engine 3 memory readers and actor/pawn inspection. Fire modes are read by the shared `runtime/src/Game/FireModes`.
- `src/Storage/` — Binary stream file I/O, JSON storage/serialization, live recorder, archive index, the Tempest client ID, and the report interface (`MatchLedgerReports.h`) with its placeholder.
- `src/Anticheat/` — Game facts the cheat check and the replay share: device catalogue, equip points, and flash event layout.
- `src/Assets/` — Game file worker (`UpkTool`), UPK package object reader, game shader reader, shared material/shader binding utilities (`MatchLedgerMaterialUtil`), champion models/looks/moves/assets/anim-trees/scripts/weapons/pieces, and objective maps.
- `src/Audio/` — Wwise sound bank indexing, sound event capture, sound playback, and output-rate/ducking control; for the browser viewer and the sound of saved clips, the sound package reader (`MatchLedgerWwiseBank`), a small Wwise (`MatchLedgerSoundEngine`) behind the same `WwiseApi::Wwise` table the player drives in game, and its mixer (`MatchLedgerSoundMixer`), on the browser's audio thread there.
- `src/FightView/` — 3D fight replay renderer, shared D3D11 resource utilities (`MatchLedgerD3D11Util`), shaders, camera/geometry, targets/post-process, actor models, pose/aim solvers, particle effects (load/sim/GPU), map scene/look/light/effects, shot flight, and killcam layer.
- `src/Hud/` — Shared SWF bit/tag reader (`MatchLedgerSwfBits.h`), SWF vector shapes, movie art, HUD art, HUD fonts, and titles.
- `src/Ui/` — ImGui pages, shared UI state/common helpers/widgets, 2D in-game HUD overlays, 3D fight scene assembly, replay HUD overlay, replay page, killcam overlay, and POTG overlay.

- `src/Web/` — The browser replay viewer's entry point (the `web` preset only): the in-game page on the canvas, matches handed over by the page, start-up and settings. Its page is `web/index.html`.

Keep `src/` clean: do not add new top-level files directly in `src/`. Place each new file in its owning domain directory.

## Cheat check

The cheat check's rules (card rules and triggers, the anticheat capture, model, runtime, state and worker, aim habits,
early respawns, and the combat judging behind `MatchLedgerCombat.h`) and its reports (queue and upload, with
`docs/ReportApi.md`) live in a private repository, cloned at `cheatcheck/` with the same domain folders and ignored
here. Its `CheatCheck.cmake` lists its sources for the manifest. Without that folder,
`src/Model/MatchLedgerCombatPlaceholder.cpp` and `src/Storage/MatchLedgerReportsPlaceholder.cpp` stand in: no one is
checked, nothing is reportable, and the Cheat check page says the build has none. Code in `src/` includes only those
two interfaces, never a header from `cheatcheck/`, and both builds must compile. A cheat check change is committed
in its own repository only; nothing here records its version.

## Browser viewer

The `web` preset compiles the same sources with emscripten (manifest lists `WOLPER_MATCH_LEDGER_WEB_*`). Windows
and browser code stay in the same `.cpp` behind `#ifdef _WIN32` (the clang-built libraries list sources by stem); files
only the browser builds stay out of the Windows lists. The in-game D3D11 renderer runs on `runtime/src/Web/D3D11`. Keep the
Windows build's behaviour unchanged by any split. JavaScript inside `EM_JS` must survive clang-format: no `!==`,
`===` or arrow functions there. `docs/BrowserViewer.md` describes the viewer, how to serve it and its measured
performance; keep its figures current when they change.

## Includes and boundaries

- Include Match Ledger headers with domain-qualified paths from `src/` (for example, `#include "Support/MatchLedgerText.h"`, `#include "Model/MatchLedgerModel.h"`). Never use `../` relative paths.
- Keep `#pragma once` on every header.
- Include only what the file directly uses. Prefer forward declarations in headers when a full type is not needed.
- Keep heavy 3D/D3D11/asset headers out of non-3D UI and model headers.
- Preserve include order (`format/.clang-format` sets `SortIncludes: Never`): own header first, then Win32/D3D system headers in required dependency order, then standard library headers, then local Match Ledger headers, then shared `runtime/src/` headers.

## C++20 style, spacing, and readability

Follow `format/.clang-format` (checked by `format/format.ps1 -Check`), plus these readability rules that clang-format leaves to authors:

- **Vertical spacing**: Put one blank line between top-level functions, structs/classes, namespaces, and distinct logical phases inside functions. Never pack functions or unrelated statements back-to-back with zero blank lines.
- **Declarations**: Put non-trivial constants, struct fields, and file-scope variables one per line instead of comma-packing unrelated declarations on a single line.
- **Function size and flow**: Keep functions focused on one job. Use guard clauses and early returns to stay shallow. Avoid variable shadowing across nested scopes.
- **Initialization and safety**: Value-initialize local `std::array` and POD aggregates (`{}`) to avoid uninitialized-use warnings (`/W4`, C4701). Use RAII (`ComPtr`, unique handles, smart pointers) for all OS, D3D11, and memory resources.
- **Const-correctness**: Pass read-only inputs by `const&` (or `std::string_view` / `std::span`), mark non-mutating methods `const`, and avoid exposing mutable globals in headers.
- **Performance**: Respect `AGENTS.md` feature-cost rules. Keep per-frame presentation-thread paths free of avoidable mutex acquisitions, allocations, and redundant work.

## Deduplication rules

Before writing any helper in an anonymous namespace, check the shared utilities first:

- Text (`Lower`, `LastName`, `Contains`, `SameName`, `Utf8FromWide`) -> `Support/MatchLedgerText.h`
- 3D math, coordinate swizzle (`ToMap` / `ToEngine`), float16, smoothstep -> `Support/MatchLedgerMath.h`
- Win32 RAII file handle, `ReadWholeFile`, atomic temp-file replace -> `Support/MatchLedgerFileUtil.h`
- DLL-pinned background worker thread -> `Support/MatchLedgerWorker.h`
- Work of one picture shared out over several threads -> `Support/MatchLedgerCrew.h`
- Lock over what those threads read all the time and seldom write -> `Support/MatchLedgerReadersMutex.h`
- UpkTool/MCTS JSON queries (`Ask`, `IntOf`, `FloatOf`, `TextOf`, `RowOf`, `RowsOf`, `OpenTables`, `FindObject`, `ExtractExport`, JSON property helpers) -> `Support/MatchLedgerUpkQuery.h`
- Shared material/shader binding and blend helpers -> `Assets/MatchLedgerMaterialUtil.h`
- Shared D3D11 sampler sets, immutable/dynamic buffers, `StoredImage` SRV upload, blend states, global constants, `DrawBinder` (skips binds already made) -> `FightView/MatchLedgerD3D11Util.h`
- Shared SWF bit/tag reading -> `Hud/MatchLedgerSwfBits.h`

## Kept loads

What a load makes of the game's files (map look, champion bodies and clips, effects, HUD icons) is kept on disk through `Assets/MatchLedgerBaked.h` and read back by later builds too. A change that makes a load come out differently from the same game files, as a fix to how a mesh or a clip is baked, raises `Baked::Edition` in the same change; so does one that only reorders a kept struct's fields. A field added, removed or retyped needs no raise. Of the game's own textures only the place in its `.tfc` files is kept, unless the game lies on a hard disk (`StoredImage::Place`).

## Comments

- Write comments only for non-obvious *why*, wire-format/engine invariants, threading contracts, or tricky workarounds.
- Do not write comments that restate what the next line of code does, narrate obvious control flow, or duplicate explanations already present elsewhere.
- Remove stale, contradictory, or dead-feature comments whenever code changes.

## Build and obfuscation constraints

- Release packages obfuscate only the private cheat check (`WolperMatchLedgerSensitive`). Public code goes into `WolperMatchLedgerPublic`, built by the same clang-cl without the passes, which nearly double the time of a replay picture.
- Every `.cpp` listed in one of these two libraries must have a **unique filename stem** across all subdirectories because its object is written to `${TARGET}.obf/${_name}.obj`.
- Keep the cheat check's `CONSTENC` and `FLATTEN` lists aligned with source stems.
- Validate every code or layout change with `format/format.ps1 -Check` and both release scripts (`.\build-tempest.ps1` and `.\build-public-tempest.ps1`).
