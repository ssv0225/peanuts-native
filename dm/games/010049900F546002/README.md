# Super Mario Sunshine (`010049900F546002`)

<!-- PEANUTS: provisional Android profile of program 2 of Super Mario 3D All-Stars. -->

Program 2 of Super Mario 3D All-Stars (`010049900F546000`), update 1.1.4 (v393216). NERD's Hagi layer: the GameCube's PowerPC code is statically recompiled to arm64 in an LZ4-packed NRO (`data/gekko/MarioSunshine/nx/MarioSunshine.nrolz`, loaded through `nn::ro`), and `main` imports Vulkan directly (96 functions).

Update 1.1.4 is Nintendo's third Switch 2 compatibility patch (October 2025); it is a backwards-compatibility update, not a Switch 2 Edition: the modules are still SDK 9.5.1 and the renderer is still the same Hagi on NintendoSDK Vulkan.

**Status: runs on Android (AYN Thor, Turnip).** The title screen, the file select and the first level render at 30 fps, the intro movie decodes and plays, and audio runs. The pause menu page works in the launcher's WebView and matches upstream's Mac rendering: the 1280x720 layout fitted to the screen, the selected item's gold underline, both guide pages with their images and button icons, and Continue.

What the survey reports (`010049900F546002_survey/survey.md`):

- SDK 9.5.1, components `NintendoSDK_Vulkan-9_5_1`, `NintendoSDK_OpenGL-9_5_1`, `NintendoSDK_movie-9_5_1`.
- Modules `main rtld sdk subsdk0 subsdk1 subsdk2`; `subsdk0` is the movie SDK, `subsdk1` OpenGL and `subsdk2` Vulkan. The profile loads `main subsdk0 sdk`; `main` takes nothing from the other two that the host does not supply.
- RomFS 62 files, 1.24 GB: `data/video_replace` (20 movies), `data/lazy_texture_replace` (28 PNGs), `MarioSunshine/Super_Mario_Sunshine_Stardust-trimmed.gcm`, `data/gekko/MarioSunshine/nx/MarioSunshine.nrolz`, 1 `.nrr`.
- `main.npdm` program ID `010049900F546002`, 8 MB of system resource (virtual address memory).

## What it needs

| Setting | Where | Why |
|---|---|---|
| `guest_vulkan b21e3733e11d6fcf1a8d57ce51bef4a5` | [`game.tsv`](game.tsv) | the guest's own Vulkan goes to the phone's loader and driver; no NVN shader library |
| `modules main subsdk0 sdk` | [`game.tsv`](game.tsv) | `subsdk1` / `subsdk2` are the OpenGL and Vulkan SDK modules the host replaces |
| 6 GB layout: `mem_reserve 0x180000000`, `mem_alias 0x110000000`, `mem_stack 0x10000000`, `app_pool 0x50000000`, `sys_resource 0x800000` | `game.tsv` | Hagi's 4 GB + 2 MB GameCube region and 64 MB coroutine stacks fit a 4.25 GB alias region |
| `patches.py` cut at `main+0x151214` and `main+0x151398` | [`patches.py`](patches.py) | Hagi's coroutine stack region 1 GB → 64 MB, so both regions fit the alias region |
| `launch_param lang8 f32:0.5 f32:1` | `game.tsv` | intended fallback encoding of the 16-byte launch parameter (a language code and two volumes, 0.5 and 1 for Sunshine); declaration only until the direct-launch path encodes it, while menu launches receive the game's real bytes from `oe::ExecuteProgram` |
| `op_mode handheld` | `game.tsv` | Hagi maps the Wii pointer to the touch screen in handheld mode |
| `avc_reorder 3` | `game.tsv` | the replacement videos' measured reordering, three pictures ([a decoder keeping the whole DPB](../../../peanuts-docs/reference/movies.md#h264-pictures-held-back-one-picture-a-packet-and-a-decoder-keeping-the-whole-dpb-android)) |

## Android bring-up

- **Runs:** `nnMain` reaches the RomFS, loads the `.nrolz` through `nn::ro`, initializes Hagi, creates its Vulkan instance and device, and presents through the guest Vulkan proxy (`dm/gfx/vk_android/vka_guest.c`). The title screen, the file select and the first level are at 30 fps; the intro movie (H.264) and audio play.
- **Skinning:** Hagi's models take their matrices from a uniform buffer descriptor array at a per-vertex index, which the shaders did not mark `NonUniform`; part of the seagulls and of Mario drew as giant flat triangles ([a descriptor array read at a per-vertex index without NonUniform](../../../peanuts-docs/reference/rendering.md#a-descriptor-array-read-at-a-per-vertex-index-without-nonuniform-guest-vulkan)). The host marks the guest's uniform and storage buffer descriptor-array reads and enables the device's non-uniform indexing.
- **Layouts (resolved on Turnip):** the sky and distant scenery render correctly with the host's shader layout normalization ([an illegal Hagi layout decoration](../../../peanuts-docs/reference/rendering.md#an-illegal-hagi-layout-decoration-arraystride-on-a-member-matrixstride-without-an-orientation-guest-vulkan)).
- **Surface:** Hagi is a console-first Vulkan client. It validates its swapchain against the surface it queried before the Android window exists, and it asks for `preTransform` `INHERIT`. The guest answers therefore come from the VI layer's contract, not the driver's ([the VI layer's contract](../../../peanuts-docs/reference/rendering.md#the-surface-contract-is-the-vi-layer-not-the-drivers-guest-vulkan)).
- **Swapchain:** Android gives 4 images where Sunshine asks for 2; the guest keeps its 2 proxy images and the host presents the Android image each acquire took ([more Android images than the guest asked for](../../../peanuts-docs/reference/rendering.md#more-android-images-than-the-guest-asked-for-guest-vulkan)). The real swapchain is the window's (1920x1080), and the present blit scales the guest's 1280x720 into it ([the Android swapchain is the window's](../../../peanuts-docs/reference/rendering.md#the-android-swapchain-is-the-windows-and-the-present-copy-scales-guest-vulkan)).
- **Pause menu:** the launcher's pause page is an `nn::web` offline page, started hidden at boot and shown when the player suspends (Minus, or the game's own suspend). The selected package's HtmlDocument tree is packed into the pack's `html/` folder (`<pack>/html/html1/html-document/launcher_pause_menu.htdocs/...`; the launcher sets protected `DM_HTML=<pack>/html`), with no staged tree beside the RomFS. The launcher's WebView (`WebPause`, the committed `assets/web_pause.js`) shows that tree; input goes through the same Button mapping as the game (DOM A and arrows, gamepad B / − / +), and the page's callback URL returns `continue` or `return_to_launcher` with exit reason 3. `return_to_launcher` makes the game call `oe::ExecuteProgram(0)`, which returns to the collection menu through the program relay ([Starting another program of the application](../../../peanuts-docs/reference/services.md#starting-another-program-of-the-application)). Its layout is the Switch's 1280x720 fitted to the screen, its focus is the gold underline (no Android focus box), both guides show their images and the extension font's button icons, and the top-folder fallback serves the stylesheet's `../../img/` requests ([the offline page's layout, focus ring and font](../../../peanuts-docs/reference/services.md#an-offline-page-lays-out-at-the-phones-width-and-takes-the-browsers-focus-ring)). Verified on the Thor on Turnip from the pack tree: the page loads from `<pack>/html/html1/html-document`, both guides show their images and icons, and Continue returns `/continue`. Reopening the page after Continue and choosing Return to title selection is not yet verified on the Thor from the pack tree.
- **Input:** works with the connected controller and with `DM_CTL` (`ctl.txt`); synthetic `adb shell input keyevent` events carry no gamepad source and do not reach the host, so a driver script uses `sendevent` on the pad or `DM_CTL`.
- **Cutscene transitions (resolved):** the host re-arms the video output event while another output remains, so entering the first M graffiti plays through all 14 pictures and the movie's end-of-stream output ([a completed video batch needs another output event](../../../peanuts-docs/reference/movies.md#a-completed-video-batch-needs-another-output-event)).
- **Movies:** the replacement videos decode through `subsdk0` and the host's MediaCodec path. Around the graffiti the game ran at 13.8 fps: its looping 512x576 video (`EX128x144_q0.mp4`, 30 fps) has no VUI `bitstream_restriction`, `c2.qti.avc.decoder` kept the level's whole DPB, and the video-replace player sends one packet per picture, so the frame loop waited for each one ([a decoder keeping the whole DPB](../../../peanuts-docs/reference/movies.md#h264-pictures-held-back-one-picture-a-packet-and-a-decoder-keeping-the-whole-dpb-android)). `avc_reorder 3`, the stream's own reordering (all 20 replacement movies reorder by three pictures), gives the bound; 29.5 fps there.
- **Open:** a run on the system driver (Adreno draws nothing: it lacks the placed memory maps).

## Found on this game

- [The surface contract is the VI layer, not the driver's](../../../peanuts-docs/reference/rendering.md#the-surface-contract-is-the-vi-layer-not-the-drivers-guest-vulkan).
- [The offline page closes at once (the host's stand-in)](../../../peanuts-docs/reference/services.md#the-offline-page-closes-at-once-the-hosts-stand-in).
- [An offline page lays out at the phone's width and takes the browser's focus ring](../../../peanuts-docs/reference/services.md#an-offline-page-lays-out-at-the-phones-width-and-takes-the-browsers-focus-ring).
- [More Android images than the guest asked for](../../../peanuts-docs/reference/rendering.md#more-android-images-than-the-guest-asked-for-guest-vulkan).
- [The Android swapchain is the window's, and the present copy scales](../../../peanuts-docs/reference/rendering.md#the-android-swapchain-is-the-windows-and-the-present-copy-scales-guest-vulkan).
- [A descriptor array read at a per-vertex index without NonUniform](../../../peanuts-docs/reference/rendering.md#a-descriptor-array-read-at-a-per-vertex-index-without-nonuniform-guest-vulkan).
- [An illegal Hagi layout decoration](../../../peanuts-docs/reference/rendering.md#an-illegal-hagi-layout-decoration-arraystride-on-a-member-matrixstride-without-an-orientation-guest-vulkan).
- [An x18 scratch spill overwrites a live stack temporary](../../../peanuts-docs/reference/rewriter.md#an-x18-scratch-spill-overwrites-a-live-stack-temporary) (the pitch resampler's phase table; the audio crackle).
- [A completed video batch needs another output event](../../../peanuts-docs/reference/movies.md#a-completed-video-batch-needs-another-output-event) (the freeze entering the first M graffiti).
- [H.264 pictures held back: one picture a packet, and a decoder keeping the whole DPB](../../../peanuts-docs/reference/movies.md#h264-pictures-held-back-one-picture-a-packet-and-a-decoder-keeping-the-whole-dpb-android) (`avc_reorder 3`; the graffiti video's 13.8 fps).
- [Loading NROs with `ro::LoadModule`](../../../peanuts-docs/reference/services.md#loading-nros-with-roloadmodule) (`.nrolz`).

## Packing

The pack is built from the game's own dump with `scripts/pack_android.py --program 2` (the program 2 tree under `updates/<version>/`, beside the launcher's), and it carries no shader library: the guest's own Vulkan goes to the phone's driver. It packs beside the launcher and into one multi-program `.nup` or APK as `programs` in `010049900F546000` ([Programs](../../../peanuts-docs/development/android/NUP.md#programs)); the collection menu starts it through `oe::ExecuteProgram`.
