# SONIC X SHADOW GENERATIONS (`01005EA01C0FC000`)

Update 1.1.0 (v131072) over the base game, SDK 17.5.3. Hedgehog Engine 2 on NVN, CRIWARE audio and movies (`subsdk0` is NintendoSDK_movie). Modules `main`, `subsdk0` and `sdk`. The title has two programs: Shadow Generations (program 0, this profile) and Sonic Generations (program 1).

## Status

Shadow Generations plays on an AYN Thor: title, game select, the opening, Space Colony ARK act 1 with input, at the game's own 30 fps. Sonic Generations (the other half, program 1, `01005EA01C0FC001`) starts from the game select in a new process, and its "Return to Game Select" comes back here; one card for both ([peanuts-docs/development/android/NUP.md](../../../peanuts-docs/development/android/NUP.md), Programs).

## Tested on

- AYN Thor (Snapdragon 8 Gen 2, Adreno 740, 16 GB, Android 13), Turnip 27.0.0-R2 (Mesa git-2648b2059f): first launch prepared 4,468 programs in 100 s, the second skipped preparing (cache read whole); the four DLC given to the game, which said "New DLC content redeemed". Space Colony ARK: 30.0 fps, frame time p50 33.4 ms, GPU 17.5 ms a frame (about 480 draws), footprint 2.66 GB. Qualcomm's own driver not run.

## Builds

| Version | `main` | Note |
|---|---|---|
| 1.1.0 (v131072) | `c8cdbfd6…` | the profile's package build |

## Frame rate

The game holds 30 fps on the Switch. FPSLocker Warehouse's 1.1.0 row (`C8CDBFD621A6B29B`: the game's own FPS target, a float at `[main+0x3eab7b8]+0x14`) is the profile's `fpslocker` `target_f32` row, with `present_interval display` and a default limit of 60 (method D, [FPS-METHODS.md](../../../peanuts-docs/development/FPS-METHODS.md)). The engine steps by elapsed time: on an AYN Thor (Turnip 27.0.0-R2) in Space Colony ARK the stage timer ran at wall speed at every cap, over about 13.6 s each:

| Cap | Rendered fps | GPU p50 | Timer / wall |
|---|---|---|---|
| 20 | 20.1 | 20.9 ms | 13.55 / 13.62 s |
| 30 | 29.9 | 21.5 ms | 13.60 / 13.62 s |
| 40 | 39.7–40.0 | 19.1 ms | 13.57 / 13.63 s |
| 45 | 45.0–45.2 | 17.5 ms | 13.58 / 13.59 s |
| 60 (default) | 53.9–60 | 13.8–17.8 ms | 13.54 / 13.57 s |
| 120 | 54.5 (GPU-bound) | 17.5 ms | 13.63 / 13.62 s |

90 and 120 are not shown on the Thor's panel (59.8 Hz measured); the game stays at full speed uncapped. The Warehouse file also rescales six dynamic-resolution timing floats above 30 fps (it says the resolution can stick at 360p without them); that conditional write has no `fpslocker` kind and is not in the profile, and no stuck resolution was seen in these runs.

## What it needs

| Setting | Where | Why |
|---|---|---|
| `mem_reserve 0x140000000`, `mem_alias 0x118000000`, `address_space 39`, `sys_resource 0x1000000` | `game.tsv` | the NPDM declares 16 MB of system resource and a 39-bit address space, and `main` sets a heap in a 5 GB block (survey guess, not yet checked on a phone) |
| `mem_used 0x6000000` | `game.tsv` | the modules are 81.6 MB before the rewrite, past the default 64 MB of used memory; [Sonic Frontiers](https://github.com/igawa6/peanuts-native/pull/1680) (same engine) asserted in its memory system until used memory covered them |
| The PACx 405 envelope in `needle_shaders` | `shader_split.py` ([#1779](https://github.com/igawa6/peanuts-native/pull/1779)) | without it the split finds only the 1,022 shaders in `main` |
| The offline SSL reference count | `hle_net.c` ([#1780](https://github.com/igawa6/peanuts-native/pull/1780)) | the game drains SSL init references at startup; with a `Finalize` that always succeeded the loop never ended and the title screen stayed black |

## Files and shaders

- 857 RomFS files in the update: 529 `.pac` (PACx 405), 152 `.dds`, 75 `.acb`, 29 `.usm`.
- 6,201 shaders (compute 246, pixel 4,838, vertex 1,117): 5,179 from `raw/` and 1,022 from `main`; 4,468 variation pairs. The split from the `.nup` took 5.5 s on the PC.
- Targeted split (`DM_SPLIT_TARGETED=1`): 1 of 857 RomFS files read, 1.4 s against 5.5 s for the full split; its four tables match the full split's byte for byte.
- `shader_files.tsv` lists the file a full split found shaders in (written with `DM_SPLIT_FILES`, 6 s on the PC from the one-file `.nup`; its tables the profile's).

## Open

- Qualcomm's driver; the dynamic-resolution timing rows of the Warehouse file; prewarm seed.
- `unorm_tie_rtne` ([#1679](https://github.com/igawa6/peanuts-native/pull/1679), Sonic Frontiers) looks not needed: Space Colony ARK lit right out of direct light without it; not checked in other stages.

On the release list from 0.2.0 (`peanuts/release-titles.txt`, so in the default APK). <!-- PEANUTS: on the 0.2.0 release list -->
