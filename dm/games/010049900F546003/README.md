# Super Mario Galaxy (`010049900F546003`)

<!-- PEANUTS: provisional AArch32 architecture-prototype profile; not playable or supported yet. -->

Program 3 of Super Mario 3D All-Stars (`010049900F546000`), update 1.1.4 (v393216). The program is AArch32 (32-bit ARM): `main.npdm` metadata flags `0x002c0004` have bit 0 clear, so the 64-bit instruction flag is unset, and all modules are ELF32 NSO images (`MOD0` dynamic tables with ELF32 `REL` relocations: `ABS32`, `GLOB_DAT`, `RELATIVE` and `JUMP_SLOT`; no `DT_RELA`, no ELF64 modules, no Thumb code measured).

**Status: unsupported AArch32 architecture prototype. Not playable, not supported, no catalog entry and no readiness claim.** The profile records measured identity, modules, build IDs, code census, memory measurements and provisional bounds. It does not claim that startup, rendering, audio, input or gameplay works. No Thor or device run has been made; device validation is paused. The checks so far are the central Android host build, local Python tests and synthetic host tests.

## Profile and modules

- `program_of 010049900F546000`: the collection launcher owns the library row; Galaxy is selected from its menu.
- `arch 32`: the program needs the dedicated AArch32 path (`dm/tools/arm32_xlate.c`, ELF32 loader and 32-bit host bridges), never the ordinary AArch64 packer. `scripts/pack_android.py` refuses these programs on the `main.npdm` bit 0 check; `scripts/pack_android32.py` handles the AArch32 pack.
- `build v393216` names `main`, `subsdk0`, `subsdk1`, `subsdk2`, `subsdk3`, `subsdk4` and `sdk`. `rtld` is present in ExeFS but is not a loaded guest module; the host replaces it.

| Module | Image + BSS bytes | Build ID | Measured role clues |
|---|---:|---|---|
| `main` | 383,664,128 | `1f1cb275438e7b0fc6bb2b3ccc7edc77` | `nnMain`, 23 defined and 514 imported symbols; imports Hagi, `vk*`, `nn::oe`, `nn::os`, `nn::hid`, `nn::vi`, `nn::fs`, `nn::audio`, `movie` |
| `subsdk0` | 6,340,608 | `87513fab3620601795556b0b894b73ed` | movie and Android media stack |
| `subsdk1` | 8,294,400 | `ed41ac97838b20bd85a54e6d7a0f4263` | `glslc*` compiler exports |
| `subsdk2` | 32,768 | `4141d0a75c8cb4f44763b6485ea8a52c` | `nn::pcm` exports |
| `subsdk3` | 23,748,608 | `e9dd08f5194cddaeb8c67356fa5a9e98` | GL/EGL exports, three `vk_icd*` exports and `NvRm*` imports |
| `subsdk4` | 2,056,192 | `67cbf90b3f82394207d70ee2dc38a2af` | Vulkan loader/layer, 943 `vk*` exports |
| `sdk` | 17,907,712 | `1b311275604e09eb7edb18727a97e51c` | NintendoSDK, 25,144 defined symbols |
| `rtld` | 16,384 | `2606df10c754ec732561edbd79cafae1` | ExeFS only, not loaded as a guest module |

All eight ELF32 images carry `REL` and `JMPREL` (`PLTREL` = `DT_REL`) tables. Across the modules there are 324,498 relocations: 30,153 `ABS32`, 3,250 `GLOB_DAT`, 276,076 `RELATIVE` and 15,019 `JUMP_SLOT`. No other relocation types appear.

The program's dynamic symbol tables contain 1,301 unique imported names in 1,900 entries. Measured surfaces: `nn::oe` 16 names (all in `main`), `nn::os` 93 unique, `nn::fs` 26 unique, `nn::vi` 6 (all in `main`), `nn::audio` 23 unique with no input-capture import, `movie` 15 (all in `main`, implementations in `subsdk0`), `nn::hid` 32 (all in `main`), `nn::web` 22 (all in `main`, offline HTML session), and 100 `vk*` names (`main` imports 99 and `subsdk4` imports `vk_icdGetInstanceProcAddr`). No `nn::am` or `nn::nvdrv` imports are measured. NVN is imported only as `nvnBootstrapLoader` (`subsdk0`, `subsdk3`) and `nvnBootstrapLoaderInternal` (`subsdk3`); `main` imports neither.

## AArch32 code census

Whole-`.text` disassembly in ARM state (no Thumb instructions measured; every defined `STT_FUNC` symbol has bit 0 clear, and `arm32_thumb.py` finds no Thumb BLX roots):

| Measure | Total |
|---|---:|
| `.text` bytes | 40,727,488 |
| Instruction slots (decoded words less literal targets) | 9,973,692 |
| ARM instructions (estimate, undecodable words removed) | 9,960,843 |
| Thumb instructions | 0 |
| Undecodable words | 12,849 |
| VFP/NEON instructions (NEON subset) | 396,067 (69,737) |
| Valid SVC sites | 59, all in `sdk` syscall stubs (immediates 1 to 114) |
| Atomics (`ldrex`/`lda`, `strex`/`stl`, barriers/misc) | 27,369 |
| PC-relative literal loads | 209,394 |
| Indirect branches | 274,410 |
| Jump-table dispatch sequences | 3,838 |
| Direct `bl` calls | 530,506 |

Function symbol coverage is low in the stripped modules (`main` 0.0%, `subsdk1` 0.1%, `subsdk3` 1.3%; `subsdk0` 66.5%, `subsdk2` 76.3%, `subsdk4` 51.7%, `sdk` 70.8%), so the census is a whole-segment sweep and the ARM instruction count remains an estimate. No valid SVC site outside `sdk` was measured.

## Hagi configuration and runtime-code evidence

`romfs/hagi.config` (6,787 bytes) is the measured RomFS marker. Its settings describe NERD's Hagi Wii/GameCube emulation layer:

- `Cpu.Jit false`, `Cpu.JitFastPath true`, `Cpu.Patch true`, `Cpu.Mmu false`, `Cpu.Statifier true`, `Cpu.SyncMode "exact"`, `SyncEvents false`.
- `Audio.Hle true`, `Playback true`, `Statifier true`, `ChannelsExtension true`.
- `Boot.Emulate true`, `Boot.Retail false`, `DVDRoot` `data` with FourCC `NERD`, `Ipl` `data/boot/boot.elf`; that IPL file is absent from the program 3 RomFS.
- `Gpu.DirectRendering true`, `WideScreen true`, `Overscan true`, EFB/XFB bypasses enabled except `DiscardVertexBypass false`, and NX upscale 3 on console / 2 on handheld.
- `main` contains 44 unique `hagi/source/...` and `Flipper/...` source-path strings, including `Gekko.cpp`, `VirtualMachine.cpp`, `Loader.cpp`, `GcmMedia.cpp`, `AxFullProgram.cpp` and `VirtualFlipperRenderingBackendVulkan.cpp`. It has strings for `JitFastPath`, `Patch` and Gecko patch CLI options, but no measured symbol or string names a PowerPC/Gekko JIT, recompiler, dynarec, instruction-cache flush or self-modifying-code path. `mprotect` and `__clear_cache` imports appear only in `sdk`, not in `main`.

Whether `JitFastPath` or `Patch` writes guest PowerPC memory or generates executable host code at run time remains unknown; no runtime trace has been taken. The location of the Wii disc image and boot data is also unknown beyond the configuration paths.

Program 3's full RomFS in the collection `.nup` (selector `program/3/update/393216`) has 2,304 files, 104 directories and 2,367,028,749 bytes. The largest groups are `data/` (231 files, 1,248,684,384 bytes, including replacement movie files), `AudioRes/` (130 files, 774,374,496 bytes), `ObjectData/` (1,534 files, 181,611,616 bytes), `MovieData/` (9 files, 144,773,280 bytes), `StageData/` (279 files, 2,245,632 bytes) and `LayoutData/` (89 files, 1,353,568 bytes), plus language data and `hagi.config` at the root. The extracted work-folder program slice used for survey contains only `hagi.config`.

## Memory layout and AOT

Measured image spans, rounded to 64 KiB per module, total `0x1a5d0000` (about 421.8 MiB). `main` alone is `0x16df0000` (about 365.9 MiB), including a header BSS of `0x164bf760` (about 356.7 MiB) and a MOD0 BSS span of `0x164bea10`; total module BSS is 375,570,252 bytes. The fixed legacy AArch32 layout reserved only 124 MiB for modules (`0x00400000..0x08000000`) and could not load this set.

`arm32_layout_compute` (`dm/host/arm32.h`, called before mapping from `dm/host/loader.c` and from `dm/host/hle_arm32.c`) keeps the legacy layout for module spans up to 124 MiB and computes a dynamic layout for larger sets. Both layouts carry the dedicated 48 MiB host-blob mirror region at `0xfb000000..0xfe000000` (used for shared-font buffers) and are checked by `arm32_layout_validate` for non-empty regions, guest bounds and pairwise non-overlap. For this game's measured span:

| Region | Guest address range |
|---|---|
| Modules | `0x09000000..0x235d0000` (above the reserved HLE window) |
| TLS | `0x00400000..0x01400000` (16 MiB) |
| AUX | `0x01400000..0x06400000` (80 MiB) |
| HLE window and return sentinel | `0x08000000..0x09000000` (`arm32_entry.S` contract, 16 MiB reserved) |
| Stack | `0x235d0000..0x335d0000` (256 MiB; first 4 MiB of main stack committed) |
| Alias | `0x335d0000..0x435d0000` (256 MiB) |
| Heap | `0x435d0000..0xfb000000` (`0xb7a30000`, about 2,938 MiB) |
| Mirror | `0xfb000000..0xfe000000` (48 MiB, mapped read-write at runtime init) |
| Top guard | `0xfe000000..0x100000000` (32 MiB) |

The heap has about 75 MiB of headroom over `app_pool - image` with the profile's provisional `app_pool 0xCD500000`. In the legacy layout the heap also ends at the mirror region (`0x30000000..0xfb000000`, `0xcb000000`); the dynamic layout fails if the heap would start at or above the mirror. The host-blob mirror allocates from the layout's mirror range with 4 KiB alignment and overflow-safe bounds checks, and fails loudly if the region is unavailable or exhausted. The layout check passed non-overlap and bounds checks for small, measured and large module spans. TLS, AUX, stack and alias sizes are fixed; larger AArch32 module sets shrink the heap, and runtime-mapped AArch32 NROs would need a layout pre-scan or module slack (open). The profile's `mem_reserve 0x100000000`, `mem_alias 0x10000000`, `mem_stack 0x10000000` and `sys_resource 0` remain provisional bounds.

AOT translation (`dm/tools/arm32_xlate.c`) produces `.bin`, `.tr.bin`, `.tr.idx` and `.fixups.tsv` per module. `.tr.idx` carries the `AR32` version 1 header, dense per-word text offsets and optional sorted Thumb `(pc|1, offset)` pairs. Host modules are mapped read-write at 64 KiB-aligned guest bases; translated AArch64 code lives in separate host executable memory with a 16 KiB read-only meta page at `tr_base - 0x4000` holding the guest base. Thumb interworking is implemented even though no Thumb code was measured here, and Thumb fallback traps carry the original Thumb instruction PC rather than a biased block offset. The survey translated one real `main` function at `main+0x45fd1c` (488 bytes, 122 ARM instructions) to 16,384 bytes of AArch64 with 122 lowered and 0 fallback, producing a 504-byte `.tr.idx`; no device execution of it has been run.

## Host bridges and loader

The host has AArch32 adaptations for module mapping, relocation, layout, crash attribution, guest pointers, structures and callbacks:

- `dm/host/loader.c` sums module spans, initializes the layout, maps modules, relocates ELF32 imports and resolves undefined `vk*` imports through the AArch32 adapter before cross-module/HLE fallback.
- `dm/host/crash.c` maps 32-bit guest addresses into `g_guest32_base`, names translated PCs as `module.tr+offset`, and prints guest `r0` to `r12`, guest SP/LR, a 32-bit FP chain and a 32-bit stack scan. `dm/host/probe.c` refuses `DM_PROBE`/`WATCH`/`POLL`/devtools on AArch32 with a `[RED]` line (A64-only).
- `AArch32` guest ABI conversions cover 8-byte `struct timespec` and 44-byte `struct tm` (`hle_time.c`), 4-byte guest handles/pointers and hidden `r0` sret returns, guest-allocation of events in the guest32 AUX region, and guest callbacks through `arm32_call`/`arm32_call6` (for example `hle_oe.c`, `hle_os.c`, `hle_ro.c`, `hle_net.c`, `hle_glslc.c`, `hle_offline.c`, `hle_misc.c`, `hle_friends.c`, `hle_sdk16.c`, `hle_account.c`).
- EGL handle bridges (`hle_arm32.c`) convert 64-bit host `EGLDisplay`/`EGLConfig`/`EGLContext`/`EGLSurface` pointers to 32-bit opaque tokens (`0xE0000000 | type << 24 | generation << 16 | slot << 4`, 4096 slots, 8-bit reuse generation). Tokens deduplicate by type and host value; displays and configs are kept, contexts and surfaces are released on successful destroy, and invalid, stale or mismatched tokens resolve to NULL while 0 remains `EGL_NO_*`. All EGL handle-bearing bridge entries use custom wrappers; `eglChooseConfig` interns every returned config without a 32-config cap, and `eglQueryString` duplicates its string into the guest AUX pool.
- `dm/tools/gen_arm32_bridges.py` generates the AArch32 bridge table from host HLE declarations, including `HLE_FORCE` and `HLE_FORCE_BIG` and literal reason strings, and classifies pointer-to-pointer parameters as guest input pointers (`P`) unless listed as host-out parameters in `OUT_PP_PARAMS` (`Q`). `hle_nv.c` uses literal reason strings so its hooks generate, and the manual NNV allocator bridges in `hle_arm32.c` use the real mangled names (`nv20` and `nv28`). The Android CMake build generates the header and assembles `arm32_entry.S`; the Mac/A64 Makefile leaves out the Android-only `hle_arm32.c` backend and uses `arm32.h`'s weak fallbacks.
- The generic marshaller in `hle_arm32.c` validates signature format and return type, bounds its integer and floating-point argument arrays, and stops before invocation on argument shapes its call prototypes cannot carry (`nf > 4`, or mixed `nf > 0 && ni > 4`); all 1,890 current bridge signatures pass that scan.
- Audio layout adaptations: `hle_audio.c` verifies from the program 3 AArch32 SDK that `nn::audio::AudioOutBuffer` is 0x28 bytes with the same field offsets as A64 (`next` at `+0x00`, 32-bit data pointer at `+0x08`, `buffer_size` at `+0x10`, `data_size` at `+0x18`, 32-bit `data_offset` at `+0x20` followed by 4 bytes of padding). The A32 path writes 32-bit low words plus zero high words for pointer, capacity and size, writes only the 4-byte `data_offset` and never touches the padding; A64 is unchanged. `hle_audren.c` verifies the A32 `AudioRenderSystem` update lock as `nn::os::MutexType` at `+0x124` through the ARM `Update` prologue and PLT GOT slot (`LockMutex` or `SdkMutexType::Lock`), and the `AudioRendererImpl` to `AudioRenderSystem` offset as `+0x30` from the ARM `add` immediate before the first branch; if either probe cannot prove the offset it logs `[RED]` and returns failure without reading A64 offsets. A32 Span `AudioRenderSystem` layout is not verified and fails closed with `[RED]` and `RES_FAIL`; A32 `size_t` `j`-mangled SDK names use the `gsym_a32` fallback.
- Remaining AArch32 bridge gaps measured on program 3: `nn::fs::MountHost` (imported by `subsdk4`) has no HLE or bridge entry; the SDK A32 implementation would make an `fsp-srv` service call that `hle_sf.c` does not serve. `nn::audio::GetAudioOutPlayedSampleCount` (imported by `subsdk0`) has no HLE; the SDK A32 path looks up its AudioOut in an SDK registry the host `OpenDefaultAudioOut` does not populate, so a call would likely dereference invalid guest memory. `nvnBootstrapLoaderInternal` (imported by `subsdk3`) has no bridge or implementation (likely dead on the guest Vulkan path, unproven). Shared built-in font functions (`nn::pl`) write A64 host pointers and struct layouts and are not AArch32-safe; program 3 does not import `nn::pl`, and the shared-font address queries it does import are wrapped through the dedicated mirror region. `hle_table.c` `swhle` entries are not scanned by the bridge generator, though program 3's `sdk` defines its libc time symbols; template touch bridges exist for `<1>` and `<16>` only, which covers this program's imports. The bridge generator skips the in-process audio renderer's `HLE_FORCE` hooks for A32 (`SKIP_FORCE`, because they call 64-bit `guest_sym` symbols); `hle_audren.c` has A32 aliases and probes, but enabling those forced hooks would need generator and A32 mangled hook names beyond the current table.
- These bridges and host fixes are checked by compilation, the local Python tests (`test_gen_arm32_bridges.py`, `test_host_headers.py`, `test_arm32_thumb.py`, `test_nso_syms.py`) and source audit; no device log exists.

## SVC, HIPC and thread adaptations

- **SVC memory and info queries:** `hle_svc.c` reports AArch32 `QueryMemory` regions in the guest layout: modules through `module_of`/`query_module_memory`, TLS (`0x0C` ThreadLocal), AUX (`5` Heap, including the `I_UserExcAddr` page), the committed 4 MiB main stack (`0xB` Stack) with the rest of the 256 MiB stack region free, the HLE window (`1` Reserved, permission 0), mapped `MapMemory`/`MapPhysicalMemory`/alias/heap pages, and A32 free spans bounded by layout regions (`arm32_free_span`). Address 0 is treated as the start of the guest window, and `hle_arm32.c` converts `MemoryInfo.base` from a host pointer to a 32-bit guest offset. `GetInfo` converts address-valued types (2 alias, 4 heap, 12 ASLR, 14 stack, 20 user exception) to 32-bit guest addresses; type 19 (`I_InitProcIdRange`) returns 0 and type 20 (`I_UserExcAddr`) allocates a page in the AUX pool. `GetInfo` stack region address/size report the 256 MiB stack layout, matching Horizon region semantics, while `QueryMemory` reports the committed 4 MiB stack and free runs in the rest. The dedicated mirror region is not yet classified by `arm32_free_span` (open).
- **HIPC descriptors and replies:** `hle_sf.c` verifies from the program 3 AArch32 SDK that the HIPC header, special header, descriptor sizes, data words and receive-list order are identical to A64, with 32-bit descriptor addresses in the address word and A64 high-address fields zero. Request parsing maps X, A/B and receive-list addresses through `sf_a32_ptr`; replies write copied and moved handles independently at `+0x0c`/`+0x10` with both counts, set the data-word count for the handle words, and align the CMIF part to the next 16-byte boundary (`+0x10` for zero or one handle, `+0x20` for two). Raw `sf_req.in` bytes remain in guest format; services that interpret pointers inside raw CMIF payloads must handle 32-bit guest addresses themselves.
- **Threads and pause/context:** `dm.h` `dm_arm32_tr_lookup` reverse-maps a host PC in translated AArch32 code (ARM words and sorted Thumb entries) to its guest `.text` PC, and `hle_thread.c` `guest_code_pc` recognizes AArch64 module PCs, companion helper ranges and AArch32 translated PCs for pause and preemption. AArch32 signal capture maps guest `r0` to `r12`, SP/LR/PC, CPSR (NZCV, Q/GE, user mode and Thumb state), `d0` to `d31` from `q0` to `q15`, FPSCR and TPIDRURW; `ThreadContext` uses the 0x158-byte AArch32 layout. `GetThreadContext3` converts its 32-bit guest output pointer, returns `R_BAD_STATE` when no exact AArch32 context exists, and returns `0xCC01` for a null pointer. `svc_thread` wraps the SVCs handled by `svc_thread_impl` with `arm32_svc_enter`/`arm32_svc_leave` to capture entry context, acknowledge a pending pause and wait at SVC exit while paused; `dm_guest_stopped_in` handles 32-bit contexts and stack words.
- **Checks:** `t_sf_a32` (44 checks) and `t_sf` (16 checks) pass; `t_sf_a32` is wired into `dm/host/tests/Makefile` (`run` and `sf-a32`). The existing A64 tests `t_peanuts_stopworld` and `t_pause_native_wait` pass. A synthetic AArch32 thread test checked reverse mapping, signal and SVC capture, the 0x158-byte context and the 0x33 pointer conversion; no real-code or device run exists.

## Guest Vulkan adapter

The primary render path is guest Vulkan, not NVN. `main` imports 99 `vk*` procedures, all 99 defined by `subsdk4`; `subsdk4` defines 943 `vk*` exports (193 named entry points plus generated extension trampolines), its only `vk*` import is `vk_icdGetInstanceProcAddr` from `subsdk3`, and `subsdk3` defines the three `vk_icd*` interface symbols. `main` also strings `VK_KHR_surface`, `VK_KHR_swapchain`, `VK_LAYER_NN_vi_swapchain`, `VK_NN_vi_surface` and `vulkan.nss`, and imports six `nn::vi` symbols. No AArch32 Vulkan headers or `vulkan.nss` binary are present in the program files; A32 layout facts were checked against the vendored Vulkan headers compiled for armv7, where non-dispatchable handles are 64-bit.

The host adapter is `dm/gfx/vk_android/vka_a32.c` with `vka_a32.h`, `vka_a32_layout.h`, `vka_a32_host.c` and `tests/vka_a32_test.c`. It converts ILP32 guest calls to the LP64 host and has handlers for all 99 Galaxy `main` import names, including `vkCreateRenderPass` and `vkCreateGraphicsPipelines`; dynamic lookup normalizes KHR/core aliases, unknown names and extensions beyond the 99 import names return 0/NULL with `[vk]`/`[RED]` logging. When the adapter is enabled, undefined `vk*` imports are resolved through `vka_a32_import_token_strict`: an unsupported `vk*` import gets a dedicated failing token that logs `[RED]` and returns `VK_ERROR_INITIALIZATION_FAILED` instead of falling through to a generic slot that returns `VK_SUCCESS`.

Dispatchable handles (`VkInstance`, `VkPhysicalDevice`, `VkDevice`, `VkQueue`, `VkCommandBuffer`) are opaque 32-bit tokens in `0xF0000000..` with a 256-token stride and an 8-bit reuse generation; non-dispatchable handles pass through as `uint64_t`. Token entries record their kind and owning instance, physical device, device or command pool, so stale tokens fail resolution. Destroying a command pool releases its command-buffer tokens; destroying a device releases the device, queue and command-buffer tokens, unmaps active mapped-memory records for that device and calls the host broker's `device_destroy`; destroying an instance releases its instance-owned tokens; shutdown unmaps remaining active mappings and releases remaining device records. `vkGetDeviceProcAddr` resolves instance-scope fallbacks from the device's owning instance rather than a global last-instance, and requested KHR aliases are retained on the token for host alias lookup. Covered output pointers are validated before host object creation, and a failed output write rolls back a newly created token.

Covered structure layouts use the `vka32_*` ILP32 definitions in `vka_a32_layout.h`, including modeled `VkPhysicalDeviceProperties`, limits and sparse properties with static size/offset assertions. Covered input pNext chains use a whitelist (`VkPhysicalDeviceFeatures2`, `VkPhysicalDeviceDescriptorIndexingFeatures`, `VkPhysicalDeviceVulkan12Features`, `VkMemoryDedicatedAllocateInfo`, `VkExportMemoryAllocateInfo`, `VkExternalMemoryBufferCreateInfo`, `VkExternalMemoryImageCreateInfo`, `VkMemoryAllocateFlagsInfo`); output pNext covers `VkMemoryDedicatedRequirements` for `vkGetImageMemoryRequirements2`. An unknown pNext fails with a `[RED]` line and `VK_ERROR_INITIALIZATION_FAILED`; the synthetic test covers render pass and graphics pipeline failures. Structure-specific pNext chains such as pipeline creation feedback, render-pass multiview/input-attachment aspect, tessellation domain origin and extension pipeline state are not covered yet.

Mapped memory uses the broker in `vka_a32_host.c`, which installs `map_memory`, `unmap_memory`, `sync_memory` and `device_destroy` hooks. At device creation the adapter detects `VK_KHR_map_memory_2`, `VK_EXT_map_memory_placed` and `VkPhysicalDeviceMapMemoryPlacedFeaturesEXT.memoryMapPlaced` on the physical device and injects the extensions and feature into the host `VkDeviceCreateInfo`. The broker first tries a placed whole-allocation map at a synthetic address in the reserved 4 GiB guest window (taken from layout-safe gaps), verifies that the driver returned the exact requested address (a wrong-address success is unmapped and rejected), and restores the reservation to `PROT_NONE` when unmapped. If placed mapping is unavailable or unusable and the memory type is not `HOST_COHERENT`, it maps a guest-window shadow with host `vkMapMemory` and mirrors ranges on flush/invalidate through `sync_memory`; `HOST_COHERENT` memory without placed mapping, missing memory properties or host map failure returns `VK_ERROR_MEMORY_MAP_FAILED` with a `[RED]` line. Without a `map_memory` hook the legacy path translates only host mappings already inside the 4 GiB guest window and unmaps them on any failure after a successful map. `VK_WHOLE_SIZE` is resolved from allocation sizes tracked at `vkAllocateMemory`; the map record table is capped at 128 entries and fails honestly when full; `vkFreeMemory` drops allocation tracking and cleans any surviving map record. Synthetic placed or shadow address capacity comes from the layout gaps, about 51 MiB in the small layout and 63 MiB in the large layout; exhaustion fails with `[RED]` and `VK_ERROR_MEMORY_MAP_FAILED`, and a larger capacity would need a dedicated reserved guest range.

The profile has no `guest_vulkan` row. With the current profile the adapter stays disabled, logs one `[vk] arm32 guest Vulkan: disabled (...)` line and leaves `vk*` imports on the guest `subsdk4`/generic path without opening the Android Vulkan loader. Enabling Galaxy requires a `guest_vulkan` row and launcher/pack authorization; when enabled, adapter import resolution runs before guest `subsdk4`, and whether to keep `subsdk4` as an ICD boundary or skip it like other guest Vulkan games is undecided.

Verification for the adapter: the synthetic host test passes (`vka_a32_test: PASS (red_logs=20 normal_logs=3)`), also with AddressSanitizer and UndefinedBehaviorSanitizer; `make -C dm/host/tests GAME=010049900F546003 vka-a32` builds and runs `t_vka_a32` and the armv7 layout check (`vka_a32 layout check: PASS` with `armv7a-linux-androideabi21-clang`); `t_vka_a32` and the layout check are wired into `dm/host/tests/Makefile` (`run`, `vka-a32`, `vka-a32-layout`); the adapter compiles clean for `aarch64-linux-android21`; the central Android host build succeeded after the final adapter, handle-lifecycle and mapped-memory fixes. No device run has been made.

Adapter limits and open decisions: enabling Galaxy requires a `guest_vulkan` row and launcher/pack authorization; when enabled, adapter token resolution runs before guest `subsdk4`, so mixed adapter/`subsdk4` handles are untested if any path falls back to `subsdk4`; whether to keep `subsdk4` as an ICD boundary or skip it like other guest Vulkan games is undecided; `vkCreateComputePipelines` is not in Galaxy's import set; the structure-specific pNext chains above, unknown extension procedures and the mapped-memory synthetic address capacity remain open.

## Pack contract

`scripts/pack_android32.py` packs the program from the collection `.nup` with `--program 3`, `--out` (outside the repository) and `--xlate <arm32_xlate>`:

- It selects the `program/3/update/393216` package, reads `main.npdm` program ID `010049900F546003` (application `010049900F546000`, index 3), checks the NPDM `META` header, metadata bit 0 clear and that the ACI0 program ID matches, requires the profile's `arch 32` row, and checks that every module in the profile's `modules` row exists in the package's ExeFS. It then runs `dm/tools/arm32_thumb.py <arm32_xlate> <module> <out>/<module>` per module.
- It derives each module's build ID from its NSO header (`NSO0` bytes `0x40..0x4f`) and writes those IDs in `pack.tsv`; it does not compare them with the profile's `build` rows.
- It writes per module `.bin`, `.tr.bin`, `.tr.idx`, `.fixups.tsv` and `.android.key` (`sha256(original ExeFS module) + " arch32"`), copies `game.tsv`, and writes `pack.tsv` with `format 1`, `target android`, `arch 32`, `title_id`, `name`, `version`, `modules`, one `build` row per module, the `romfs` path, `program 3`, `application`, `romfs_program` rows for application RomFS (`program 0`) and program 3 RomFS as paths relative to the folder holding the `.nup`, and a `packer` row (repository commit, with `+dirty` if the tree has changes).
- A pack from the collection `.nup` is 37 files (216 MB): five artifacts for each of the seven modules (35 total), plus `pack.tsv` and `game.tsv`. The temporary `.a32-src-*` folder is removed after packing, and no generated game data goes into the repository.
- The pack has not been installed or run on a device, and launcher pack-install and run validation has not been done. Its `arch32` key contract matches `PackCheck.codeNow`'s `arch 32` path in the launcher code. Ordinary `scripts/pack_android.py` refuses AArch32 programs on the NPDM flag check.

## Found on this game

- [A large AArch32 module set overflows the fixed module region](../../../docs/reference/arm.md#a-large-aarch32-module-set-overflows-the-fixed-module-region) (measured layout, mirror region and `arm32_layout_compute`).
- [AArch32 HLE bridges are missing for generated hook forms](../../../docs/reference/arm.md#aarch32-hle-bridges-are-missing-for-generated-hook-forms) (`HLE_FORCE_BIG`, literal reasons, pointer-to-pointer classification, manual NNV allocator symbols).
- [AArch32 bridges need 32-bit handle, pointer and structure conversions](../../../docs/reference/arm.md#aarch32-bridges-need-32-bit-handle-pointer-and-structure-conversions) (EGL opaque tokens, ABI conversions and marshaller checks).
- [AArch32 SVC memory and info results need 32-bit layout conversion](../../../docs/reference/arm.md#aarch32-svc-memory-and-info-results-need-32-bit-layout-conversion) (`QueryMemory` regions and `GetInfo` pointer conversion).
- [AArch32 HIPC requests and compound-handle replies need 32-bit descriptor addresses](../../../docs/reference/arm.md#aarch32-hipc-requests-and-compound-handle-replies-need-32-bit-descriptor-addresses) (descriptor pointer conversion and reply alignment).
- [AArch32 translated threads need reverse mapping and 32-bit ThreadContext capture](../../../docs/reference/arm.md#aarch32-translated-threads-need-reverse-mapping-and-32-bit-threadcontext-capture) (pause, SVC wrap and 0x158-byte context).
- [AArch32 audio layouts must be verified from the AArch32 SDK](../../../docs/reference/arm.md#aarch32-audio-layouts-must-be-verified-from-the-aarch32-sdk) (`AudioOutBuffer` fields and renderer probes, fail-closed Span).
- [AArch32 guest Vulkan needs the ILP32 adapter and the profile's guest_vulkan row](../../../docs/reference/arm.md#aarch32-guest-vulkan-needs-the-ilp32-adapter-and-the-profiles-guest_vulkan-row) (99 imports, mapped-memory broker, handle lifecycles and gating).

## Open

- Enable and measure guest Vulkan on this profile: `guest_vulkan` row absent, adapter disabled by default, `subsdk4` boundary decision, uncovered pNext chains (pipeline creation feedback, render-pass multiview/input-attachment aspect, tessellation domain origin, extension pipeline state), extension procedures beyond the covered 99 import names, and mapped-memory synthetic address capacity of about 51 MiB in the small layout and 63 MiB in the large layout (a dedicated guest range would be needed for more).
- Resolve the remaining program 3 service gaps before any runtime claim: `nn::fs::MountHost` (`fsp-srv` service not served), `nn::audio::GetAudioOutPlayedSampleCount` (no A32 AudioOut registry HLE), `nvnBootstrapLoaderInternal` (no bridge or implementation; likely dead on guest Vulkan, unproven), `hle_table.c` `swhle` bridge coverage, template touch bridges for sizes other than `<1>`/`<16>`, `nn::pl` A32 layout safety (not imported by this program), and the A32 audio renderer hooks skipped by the bridge generator.
- A32 audio gaps: `AudioRenderSystem` Span layout is not verified and fails closed; `GetAudioOutPlayedSampleCount` has no HLE; the in-process renderer `HLE_FORCE` hooks are not generated for A32.
- A32 SVC and thread limits: `QueryMemory`/`arm32_free_span` does not yet classify the dedicated mirror region as mapped read-write; SVC pause coverage is limited to the SVCs wrapped by `svc_thread_impl` (memory SVCs, `nn::sf` IPC `0x21`/`0x22` dispatched by `arm32_svc_dispatch`, and `Break` run as host code and a pause re-signals until return to translated code); native HLE waits without big-stack context are not reported paused; `ThreadContext.fpexc` is reported as 0; a mid-block pause can catch a multi-instruction guest instruction between host instructions (resumption is safe, exact boundaries would need translator landing pads or single-step).
- Determine Hagi runtime code-generation behavior (`JitFastPath`, `Patch`) and where the absent `data/boot/boot.elf` and Wii disc image come from.
- Add layout slack or a pre-scan for runtime-mapped AArch32 NROs; keep BSS sparse and lazily committed and budget committed memory.
- Test and real-code gate: the synthetic tests and central host build are local checks only; no real game code has executed these A32 paths and no Thor or device validation on the system driver and Turnip has been made (validation is paused). Launcher pack-install and run validation also has not been done.

## Bring-up on the Thor (AArch32 prototype)

Current state, measured on the test app `dev.nxnative.android.mario3d`:

- The collection `.nup` plays in place: the pack's `romfs_program` rows of a `.nup` game resolve to `<the
  .nup>:program/3/update/393216/romfs`, the host mounts it (`fs NUP ...: 2408 entries`) and
  `Pack.playableIdOf` gives the card program 3's ID (`Pack.programIdOf` reads each package's `main.npdm`).
  No extracted RomFS is needed on the phone.
- `nnMain` runs: the heap layout (address space type 2, `addr_space 2`), the save mount, `nvn::InitializeGraphics`,
  HID and `oe::SetFocusHandlingMode` all pass; the 32 SVCs inside `nnMain` return without a `[RED]` line.
- The game then aborts in its own startup: `nnMain` (`main+0x459aa8`) runs Hagi's application `main`
  object (`main+0x67779c` `blx r2`), which reaches `main+0x67ca98`, a no-argument SDK error veneer that
  traps with `nn::Result` `0x097b2ad1` (module 209, the SDK's own). The frame chain at the trap (the
  host prints it, `arm32_dump_guest`) is `0x67ca9c -> 0x67b8c4 -> 0x486c38 -> 0x6777a0 -> 0x67a608 ->
  0x459aa8 -> sdk+0xdac48`.
- The application's init aborts there, which is why not one file under `data/` is opened yet. The cause
  is open: the veneer's slot at `main+0x4838c8` still holds its own instruction, so its value is stale,
  and `main+0x67ca7c` takes the veneer branch when its own call returns 0 (Ghidra on
  `main+0x67ca48`/`main+0x4838c8` is the next step).
- Not started: host serving of the AArch32 imports from `sdk.bin` (the host's own bridges cover `sdk`'s
  imports, so a service reached through a null object fails in the SDK's own bookkeeping first), the
  `nn::diag::Log()` sink, and the shader library (`[RED] vk: no shader library ... nothing is drawn`).

## Upstream: Galaxy's startup assert and the guest Vulkan gate

Upstream Peanuts ships Galaxy as a game of its own, `010099C022B96000` (base + 1.3.1, main
`9d08cadcbcc1cea428381745291f8bc2`), and its note (`dm/games/010099C022B96000/README.md`) records this
game's first startup failure and its fix: the game draws with Vulkan through Hagi, not NVN, and before it
makes a swapchain it checks the surface against what a VI surface reports, asserting at `main+0x4d26e0`
when the surface does not list `preTransform` INHERIT (the phone's Android surface offers INHERIT only).
The fix is the `guest_vulkan` gate: the game's own `vk*` code goes to the phone's driver through
`dm/gfx/vk_android/vka_guest.c` instead of the NVN replay, and the guest surface limits are made to look
like a Switch's (upstream #1290, #2818; profiles #2181/#2822). Nightly changes were also needed (pipeline
database, short sleeps, `InitializeTouchScreen(int, int)`, `vi::SetLayerCrop` crop).

For the collection build (`010049900F546003`, program 3, main `1f1cb275438e7b0fc6bb2b3ccc7edc77`) this
profile has no `guest_vulkan` row, so `vka_a32_host.c` logs `arm32 guest Vulkan: disabled` and the game's
`vk*` imports stay on the generic path. The abort here (`nnMain` -> Hagi application `main` -> `main+0x67ca98`)
is therefore the expected first-Vulkan failure of a Hagi build without the gate, not a missing SFC service:
`main+0x67ca84` builds the failure as `0x8000000 | (209 << 21) | 0x7b2ad1` (module 209, `0x7b2ad1`).

Set: `game.tsv` now has `guest_vulkan 1f1cb275438e7b0fc6bb2b3ccc7edc77` (the launcher's `vulkan:<build>`
input and `Pack.embeddedShaders` accept it). Runs on the Thor with the gate:

- The AArch32 adapter is enabled (`arm32 guest Vulkan: AArch32 adapter enabled`), the loader opens, the
  guest's `vkCreateInstance` asks for `VK_LAYER_NN_vi_swapchain` (dropped: the host maps VI surfaces
  itself) and gets `VK_SUCCESS`, and the instance's functions resolve.
- `vkGetInstanceProcAddr(global) vkEnumerateInstanceVersion` first reached the Android loader's trampoline
  as NULL and the loader dereferenced it (`libvulkan.so+0x1f11c`); the adapter now answers that name with
  the host's global entry (`vka_a32.c`, h_vkGetInstanceProcAddr), as the KHR aliases of core instance
  functions already went to their core token.
## Android bring-up (AArch32): booted

**Status: boots and is playable on the Thor** (Turnip). `nnMain` reaches Hagi's engine init, creates the
Vulkan instance, device, surface and swapchain through the AArch32 guest-Vulkan adapter, submits, and
presents; the title reaches play.

`main` is 32-bit: its NPDM flags word (offset `0xC`) is `0x2c0004`, bit 0 clear. Sunshine
(`010049900F546002`) in the same cartridge is AArch64 (`0x2c0017`, bit 0 set) and its profile therefore uses
the ordinary 64-bit path. Galaxy's PowerPC game code is statified into `main`, so the whole game runs through
the AOT translator (`dm/tools/arm32_xlate.c`, `scripts/pack_android32.py`); the pack's `.tr.bin`/`.tr.idx` are
built at pack time, so a translator change reaches the device only after the pack is regenerated and pushed.

The blockers, in the order they were found (each one is a general AArch32 mechanism, not a Galaxy rule):

| Fault site | Cause | Fix |
|---|---|---|
| `main+0x67f6c4` (`blx r1` = `0xf0e5dc94`) | the adapter answered `vka32` calls with raw host pointers; a 32-bit word cannot hold one | `vka_a32.c` answers `vkEnumerateInstanceVersion` with a handler and hands the guest tokens |
| `main+0x523554` | `vst4.32 {dN[0]..}, [r1]!` (single lane from four registers) untranslated | `arm32_xlate.c` single-lane structure store |
| `main+0x5238bc` … `0x5238c4` | `vaddl` / `vabdl` (and the rest of the long add/sub family) untranslated | `arm32_xlate.c` long add/sub family |
| `main+0x5238cc`, `0x523684` | `vabd` (same length) and `vhadd`/`vrhadd`/`vhsub` untranslated | `arm32_xlate.c` |
| `main+0x5e4924` | `aese.8 q1,q13` / `aesmc.8 q1,q1`: an ARMv8-A AES round (Hagi decrypts Wii content), which Capstone also refuses in ARM mode | `arm32_xlate.c` AESE/AESD/AESMC/AESIMC |

The A32 host adapters needed nothing for Galaxy: every SVC number its logs show has an explicit A32 case.

Module list: `main subsdk0 sdk`. `subsdk1`-`subsdk4` are GLSLC, `nn::pcm` and NVIDIA's OpenGL and Vulkan
drivers, which the host supplies; with `subsdk4` loaded its `vk_icdGetInstanceProcAddr` became a failing stub
in the adapter. Measured: dropping it removed those stub lines but did not by itself produce a frame.

`arm32_xlate --probe <guest offset>` (host slot `dm.probe`) logs the registers at one guest instruction and
still executes it; it is for sites a direct branch reaches, where an observation gate cannot be placed.
