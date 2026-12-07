# Super Mario 3D All-Stars (`010049900F546000`)

<!-- PEANUTS: a Peanuts Native profile for the collection launcher. -->

**Status: the launcher runs on update 1.1.4: the title screen, the tile menu with its movies and soundtrack player, and input, at 60 fps on the Thor. Selecting a game calls `oe::ExecuteProgram` and ends the launcher (the host runs one program, no handoff), so the player is back in the library. The three games are separate programs (`010049900F546001` to `010049900F546003`) and this profile does not cover them.**

- SDK 10.8.1, NVN, Nintendo sead / agl / gsys, NintendoWare G3d / Ui2d / Vfx2 / Atk / Font. Modules `main`, `subsdk0` (NintendoSDK_movie) and `sdk`.
- RomFS: 260 files, 1.15 GB. Shaders: 3,900 (3,067 pixel, 833 vertex; 550 variation pairs), from the `.zs` containers under `Lib/agl`, `Lib/gsys`, `ShaderData`, `Shader` and `Layout`, plus 40 in `main`.
- `main` sets a heap of the pool minus 64 MB. The profile reserves 4 GB: `mem_reserve 0x100000000`, `mem_alias 0x10000000`, `mem_stack 0x10000000`, `app_pool 0xCD500000`.
- The launcher imports `nn::oe::ExecuteProgram`; the host runs one program, so selecting a game logs the call and ends the launcher (`dm_host_shutdown`), and the player is back in the library. The launch handoff is not implemented, so the three games cannot be started from the menu yet.
- **Resolved: the menu was black while the game rendered at 60 fps.** The menu wraps its clears in NVN conditional rendering, and without `render_cond on` the host runs every clear each frame, wiping what the UI pass drew. The profile key `render_cond	on` fixes it ([Conditional rendering evaluated at replay](../../../docs/reference/rendering.md#conditional-rendering-evaluated-at-replay)). The same-pass gamma draw over each tile's movie (agl's `021631192bc452b6`) needs no key: the replay ends a pass before a draw that samples its own attachment, and the tiles render.

