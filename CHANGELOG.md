# Changelog

All notable changes to **Arise Core** will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/).

## [Unreleased]

### Added
- **Static World Props (`aoc_world_props`):** Replicates plain-Actor camp tents, crates, and watchtowers (`design/world-props.json`, `test_world_props`).
- **Lawless Open-Ocean Extension (`config/lawless.json`):** Configurable open-ocean lawless zone enforcement across unpainted open sea.
- **Server-Owned Recipe Cost Patches (`config/recipe-cost-patches.json`):** Generic validated substitution layer for null-item general crafting costs (`CraftingRecipeCatalog::apply_general_cost_patches`, `rcosts:` mod-channel endpoint).

### Fixed
- **Synchronized Clock in Unix Time (migration `233`):** The clock (Unix time less a fixed epoch) passed 2^24 on 2026-12-20, past which the client's float cast of absolute times (processing jobs, cooldowns, timers) loses whole seconds; migration `232` moved the epoch, which would have to be repeated every few months. The server now keeps Unix time in memory and in the database, and the codecs state each absolute time on the client's clock (`GameClock::to_client`), whose epoch is chosen as the server starts (it reads 1e7 at boot, exact in a float for about 78 days of uptime). The login `ClientSetTime` is always sent twice so a client open across a restart takes the lower clock, and the game date and hour carry on. Migration `233` moves every stored clock time to Unix once (`0`/`-1` kept), including the treasure pile and node relic expirations `232` did not reach; processing-job state blobs convert on load (format 2 -> 3), from either side of `232`. `test_game_clock` joins the standalone suite.
- **Combat:** Isolate `EmoteGroup` abilities from `DefaultGroup` casts (`montage_group_of`).
- **World:** Spawn Befallen Forge crafting and metalworking stations, and add Carphin back-entrance river path and tower backup restricted volumes.

## [0.1.0] - 2026-12-18

### Added
- **Standalone C++20 Server Engine (`aoc_server`, `tether_server`):** Compiles and runs independently with `-DAOC_ENABLE_PRIVATE_MODULES=OFF` and zero external or private repository dependencies.
- **Inverted-Wrapper Module Seams (`cmake/AocModules.cmake`):** Optional compile-time discovery via `AOC_MODULE_DIRS` with clean link-time no-op fallbacks for anti-cheat, telemetry, drop logging, shop, UDP tunnel, and client-mod channels.
- **Namespaced PostgreSQL Migrations:** `public.schema_version` upgraded to `(module, version)` (Migration `229` through `231`) with `aoc_register_module_migrations(...)`, allowing external modules to maintain independent SQL migration sequences.
- **Layered Runtime Configuration:** Repeatable `--config-overlay <dir>` / `AOC_CONFIG_OVERLAYS` support plus field-level layered merging for `items-tuning.json` (`ItemsTuning::load_layered`), and optional `-DAOC_GAME_DATA_DIR` deployment wiring.
- **Standalone Test Suite (`aoc_standalone_tests`):** 19 self-contained unit and link-check tests (`ctest -L '^standalone$'`) that pass without retail game data, captures, or a database, alongside the ASan/UBSan wire `sanitize` suite.
- **Fail-Closed Publication Audit (`scripts/audit_public_core.py --strict-re`):** Enforced in GitHub Actions CI to prevent proprietary assets, captures, private keys, or RE dumps from entering the repository, with optional `--extra-deny` / `AOC_AUDIT_EXTRA_DENY` support for downstream operators.
- **World-Boss & Gameplay Runtime:** Includes `TumokMushroomService` (`test_tumok_mushroom_service`), Firebrand/Tumok combat and phasing fixes, Corsair/Caravel weapon deck dismounts, Halls of Judication & Befallen Forge restricted volumes, interrupted NPC cast null-montage handling, ground-AoE clipping protection, Rogue single-target sweep guards, and Money-tier wallet normalization into Copper.
- **Licensing & Community Health:** Official PolyForm Noncommercial License 1.0.0 (`LICENSE`), `CONTRIBUTING.md`, `SECURITY.md`, `CODE_OF_CONDUCT.md`, and structured GitHub Issue/PR templates.
