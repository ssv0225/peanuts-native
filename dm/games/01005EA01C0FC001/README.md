# SONIC X SHADOW GENERATIONS - Sonic Generations (`01005EA01C0FC001`)

Program 1 of [SONIC X SHADOW GENERATIONS](../01005EA01C0FC000/README.md) (`01005EA01C0FC000`), update 1.1.0 (v131072), SDK 17.5.3. Program 0 (Shadow Generations) starts it from its game select with `oe::ExecuteProgram(1, <64 bytes>)`. Modules `main`, `subsdk0` (NintendoSDK_movie) and `sdk`, the latter two the same builds as program 0's. Its files are the classic Hedgehog Engine's split archives (`.00`-`.07`, `.pfd`), CRIWARE audio and movies.

## Status

Plays from SONIC X SHADOW GENERATIONS' card on an AYN Thor: its game select starts Sonic Generations in a new process, which reaches its intro and title screen at the game's own 30 fps (31.5 fps measured over 25 s), and holding B on that title ("Return to Game Select") starts program 0 again. No crash either way. It has no card of its own: one game, one card ([peanuts-docs/development/android/NUP.md](../../../peanuts-docs/development/android/NUP.md), Programs).

## Tested on

- AYN Thor (Snapdragon 8 Gen 2, Adreno 740, 16 GB, Android 13), Turnip 27.0.0-R2 (Mesa git-2648b2059f), 2026-12-09, SONIC X SHADOW GENERATIONS imported as one 20.0 GB `.nup` (program 1 as `program/1/update/131072`): Prepare on the phone built this program's pack after program 0's (4,893 shaders, 129.6 MiB); the switch from program 0 gave it the 64-byte launch parameter (`oe::TryPopLaunchParameter`) and previous program 0; the application's save. Qualcomm's own driver not run.

## Builds

| Version | `main` | Note |
|---|---|---|
| 1.1.0 (v131072) | `d91c6750…` | the profile's package build |

## How it is built and started

- **Import:** `nximport_cli nup` writes every program of the application into one `.nup`: this one as base and update packages of title ID + 1, read as `program/1/base` and `program/1/update/<version>`. The DLC are the application's.
- **Pack:** `pack_android.py <game>.nup --program 1`, and on the phone Prepare after program 0's job: `pack.tsv` gets `program 1`, `application 01005EA01C0FC000` (the save and add-ons are the application's) and each program's RomFS (`romfs_program`). 5,046 modules, all valid for spirv-val.
- **Start:** from program 0's game select (`oe::ExecuteProgram`, `ProgramSwitchActivity`); its "Return to Game Select" ends its process, which starts program 0 again.

## What it needs

| Setting | Where | Why |
|---|---|---|
| `mem_reserve 0x140000000`, `mem_alias 0x118000000`, `address_space 39`, `sys_resource 0x1000000` | `game.tsv` | the NPDM declares 16 MB of system resource and a 39-bit address space, and `main` sets a heap in a 5 GB block (survey guess) |
| `mem_used 0x7000000` | `game.tsv` | the modules are 100.7 MB before the rewrite, past the default 64 MB of used memory |
| `baseline 1` | `game.tsv` | run with default gate 1 on (`DM_VK_IMG_DECL_REMAKE`) |

## Files and shaders

- 3,114 RomFS files. 4,893 shaders (pixel 3,142, vertex 1,751): 4,884 from `raw/` and 9 in `main`; 5,253 variation pairs. The split from the `.nup` took 8.5 s on the PC. `shader_files.tsv` lists the 7 files a full split found shaders in (written with `DM_SPLIT_FILES`, its tables the profile's).

## Open

- Frame rate: [FPSLocker](https://github.com/masagrator/FPSLocker-Warehouse) has a 1.1.0 patch for this program (`D91C67509C6AED8D`), not yet a profile row; the game holds its own 30.
- Gameplay past the title screen (a stage), and Qualcomm's own driver.

On the release list from 0.2.0 (`peanuts/release-titles.txt`, so in the default APK) as a program of its game, which has the card. <!-- PEANUTS: on the 0.2.0 release list -->
