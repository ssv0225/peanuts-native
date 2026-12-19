# libnxhost.so: the Horizon host (dm/host) and the parts of dm/gfx that are not Metal, for Android arm64-v8a, API 33+ (peanuts-docs/development/android/PORTING.md).
# Configure with the NDK's toolchain file and a game profile (there is no default game, as in dm/host/Makefile):
#   cmake -S android/host -B <build> -G Ninja -DCMAKE_TOOLCHAIN_FILE=$NDK/build/cmake/android.toolchain.cmake -DANDROID_ABI=arm64-v8a -DANDROID_PLATFORM=33 -DGAME=<title ID>
#   cmake --build <build>
# The launcher APK builds one host per game instead: -DNX_GAMES=<title ID>,<title ID>,… makes libnxhost_<title ID>.so for each (the same sources, each with its own
# profile header), and no plain nxhost or nxreplay (android/app/src/main/cpp/CMakeLists.txt links a libnxlaunch_<title ID>.so to each)
# The Apple-only sources are left out. NVN replays on Vulkan (dm/gfx/vk_android); audio output, AAC, H.264 and input are Android implementations (dm/host/android,
# dm/host/plat/movie_avc_android.c). The rest of their entry points are the Vulkan replay's (dm/gfx/vk_android; what it does not do yet logs [RED] lines).
cmake_minimum_required(VERSION 3.22)
project(nxhost C ASM)

if(NOT ANDROID OR NOT CMAKE_ANDROID_ARCH_ABI STREQUAL "arm64-v8a")
  message(FATAL_ERROR "libnxhost is built for Android arm64-v8a only: use the NDK toolchain file with -DANDROID_ABI=arm64-v8a")
endif()
option(NX_GENERIC_HOST "PEANUTS: one libnxhost.so that loads any title's profile at run time (-PnxGenericHost=true), instead of one host per title" OFF)
if(NX_GENERIC_HOST)
  # no GAME / NX_GAMES needed: the generic host is not built for any one title
elseif(NX_GAMES)
  string(REPLACE "," ";" NX_GAME_LIST "${NX_GAMES}")
elseif(NOT GAME)
  message(FATAL_ERROR "GAME is not set: -DGAME=<base game title ID> (the profiles are in dm/games), -DNX_GAMES=<title ID>,… for one host per game, or -DNX_GENERIC_HOST=ON")
endif()
find_package(Python3 REQUIRED COMPONENTS Interpreter)

get_filename_component(ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../.." ABSOLUTE)
set(HOST ${ROOT}/dm/host)
set(GFX ${ROOT}/dm/gfx)
set(TP ${ROOT}/dm/third_party)
set(GEN ${CMAKE_CURRENT_BINARY_DIR}/gen)

# Mach-O assembly → ELF assembly (macho_asm_to_elf.py), so the Apple sources stay as they are
set(ASM_IN ${HOST}/entry.S ${HOST}/arm32_entry.S ${GFX}/nvn/nvn_entry.S ${GFX}/nvn/nvn_thunks.S)
set(ASM_OUT)
foreach(s ${ASM_IN})
  get_filename_component(n ${s} NAME_WE)
  set(o ${GEN}/asm/${n}.S)
  add_custom_command(OUTPUT ${o}
    COMMAND ${CMAKE_COMMAND} -E make_directory ${GEN}/asm
    COMMAND ${Python3_EXECUTABLE} ${CMAKE_CURRENT_SOURCE_DIR}/macho_asm_to_elf.py ${s} ${o}
    DEPENDS ${s} ${CMAKE_CURRENT_SOURCE_DIR}/macho_asm_to_elf.py)
  list(APPEND ASM_OUT ${o})
endforeach()

# The host: every C file of dm/host but the Apple-only ones (the same wildcard as the Makefile, so a new hle_*.c needs no change here)
file(GLOB HOST_C CONFIGURE_DEPENDS ${HOST}/*.c)
list(REMOVE_ITEM HOST_C ${HOST}/hle_movie_avc.c)   # VideoToolbox: dm/host/plat/movie_avc_android.c stands in
list(APPEND HOST_C ${HOST}/plat/plat_android.c ${HOST}/plat/movie_avc_android.c ${HOST}/plat/front_android.c)
# Local wireless (nn::ldn) over IP: pokopia-native's portable co-op module, wired by dm/host/hle_coop.c and inert unless DM_COOP is set. The module is a pinned
# third-party source the tree vendors separately (dm/third_party/pokopia-coop by default; -DNX_COOP_VENDOR_DIR=<dir> builds against a copy elsewhere). Where it is absent
# the host builds as before: NX_COOP_VENDOR=0, dm_coop_node() is NULL and every hook keeps its offline answer
# Tested dependency: Dittobyte/Recompia runtime/third_party/pokopia-coop at 75dae2f2ccdada74e6b8ba12ea7de30560a84221.
# Preserve the MIT originals' notices and Recompia extension attribution. Vendoring/licence changes are a separate maintainer-owned version bump.
set(NX_COOP_VENDOR_DIR "${ROOT}/dm/peanuts/coop" CACHE PATH "The portable co-op module's sources (coop.h and its .c files)")   # PEANUTS: Peanuts Co-op
if(NOT EXISTS "${NX_COOP_VENDOR_DIR}/coop.h" AND EXISTS "${ROOT}/dm/peanuts/coop/coop.h")   # PEANUTS: a build tree configured with an earlier default
  set(NX_COOP_VENDOR_DIR "${ROOT}/dm/peanuts/coop" CACHE PATH "The portable co-op module's sources (coop.h and its .c files)" FORCE)   # PEANUTS
endif()   # PEANUTS
set(NX_COOP_VENDOR 0)
if(EXISTS "${NX_COOP_VENDOR_DIR}/coop.h")
  set(COOP_C)
  if(NOT EXISTS "${NX_COOP_VENDOR_DIR}/coop_int.h")
    message(FATAL_ERROR "Incomplete co-op module: missing coop_int.h in NX_COOP_VENDOR_DIR")
  endif()
  foreach(part ldn vnet mpnet plat auth disc)
    if(NOT EXISTS "${NX_COOP_VENDOR_DIR}/coop_${part}.c")
      message(FATAL_ERROR "Incomplete co-op module: missing coop_${part}.c in NX_COOP_VENDOR_DIR")
    endif()
    list(APPEND COOP_C "${NX_COOP_VENDOR_DIR}/coop_${part}.c")
  endforeach()
  list(APPEND HOST_C ${COOP_C})
  set(NX_COOP_VENDOR 1)
else()
  message(STATUS "co-op module not found at ${NX_COOP_VENDOR_DIR}: local wireless stays offline (NX_COOP_VENDOR=0)")
endif()
# Audio (AAudio, in hle_audio.c), AAC and H.264 (AMediaCodec), input, motion, rumble and the JNI bindings: dm/host/android
file(GLOB HOST_ANDROID_C CONFIGURE_DEPENDS ${HOST}/android/*.c)
list(APPEND HOST_C ${HOST_ANDROID_C})
list(APPEND HOST_C ${ROOT}/dm/peanuts/peanuts.c)   # PEANUTS: the companion's reader (PEANUTS.md)
list(APPEND HOST_C ${ROOT}/dm/peanuts/peanuts_nup.c)   # PEANUTS: the companion runtime's RomFS provider over a .nup (peanuts_nup.h)
list(APPEND HOST_C ${ROOT}/dm/peanuts/peanuts_services.c)   # PEANUTS: the host's side of the companion runtime's battery, frame totals and add-on content (rt/shim/shim_services.cpp)
list(APPEND HOST_C ${ROOT}/dm/peanuts/peanuts_graph.c)   # PEANUTS: the overlay graph's bars painted by the host on every game frame (Bridge.graphRect)
list(APPEND HOST_C ${ROOT}/dm/peanuts/peanuts_frametime.c)   # PEANUTS: the time between the game's presented frames, for the launcher's frame-time graph (Bridge.frameTimes)
list(APPEND HOST_C ${ROOT}/dm/peanuts/peanuts_audiosync.c)   # PEANUTS: the audio renderer's output follows the game's pace (peanuts_audiosync.h)
list(APPEND HOST_C ${ROOT}/dm/peanuts/peanuts_audiovoice.c)   # PEANUTS: the game's voice play-state changes for the audio follower (peanuts_audiovoice.c)
list(APPEND HOST_C ${ROOT}/dm/peanuts/peanuts_gpufloor.c)   # PEANUTS: the GPU clock floor on "highest only" KGSL kernels and an earlier first part (peanuts_gpufloor.c)
list(APPEND HOST_C ${ROOT}/dm/peanuts/peanuts_amiibo.c)   # PEANUTS: amiibo placed from the app, for a game the player turned it on for (PN_AMIIBO below: dm/host/loader.c asks it first)
list(APPEND HOST_C ${ROOT}/dm/peanuts/peanuts_shaderwatch.c)   # PEANUTS: Smoother next start: the prewarm list's counts for the Peanuts tab (Bridge.shaderWatch)
list(APPEND HOST_C ${ROOT}/dm/peanuts/peanuts_local.c)   # PEANUTS: Peanuts Local, the room up to the app and the host's kick (Bridge.localRoom / localKick; peanuts_local.h)
# PEANUTS begin: the RomFS read straight from the player's dumps (DM_ROMFS=nsp:..., dm/peanuts/peanuts_nsp.h, DM_NSP_DIRECT below): the image over the dumps and
# the three files of the importer that read them (keys, containers, NCA sections, AES, LZ4; dm/peanuts/import). Their AES and SHA paths for arm64 are picked at
# run time and carry their own target attributes, so no file needs a flag for them; -O2 as the importer's own build (the cipher and the decoder are the cost of a read)
set(NSP_C ${ROOT}/dm/peanuts/peanuts_nsp.c ${ROOT}/dm/peanuts/import/nx_nca.c ${ROOT}/dm/peanuts/import/nx_crypto.c ${ROOT}/dm/peanuts/import/nx_lz4.c)
set_source_files_properties(${NSP_C} PROPERTIES COMPILE_OPTIONS -O2)
list(APPEND HOST_C ${NSP_C})
# PEANUTS end
file(GLOB PN_NET_C CONFIGURE_DEPENDS ${ROOT}/dm/peanuts/net/*.c)   # PEANUTS: online play on Nextendo Network (PN_ONLINE=1, dm/peanuts/net), with Mbed TLS (dm/peanuts/third_party/mbedtls)
file(GLOB PN_MBEDTLS_C CONFIGURE_DEPENDS ${ROOT}/dm/peanuts/third_party/mbedtls/library/*.c)   # PEANUTS: see above
set_source_files_properties(${PN_MBEDTLS_C} PROPERTIES COMPILE_OPTIONS "-O2;-w")   # PEANUTS: third-party code, as the others here
set_source_files_properties(${PN_NET_C} ${PN_MBEDTLS_C} PROPERTIES INCLUDE_DIRECTORIES "${ROOT}/dm/peanuts/third_party/mbedtls/include;${ROOT}/dm/peanuts/net" COMPILE_DEFINITIONS "MBEDTLS_USER_CONFIG_FILE=\"pn_mbedtls_config.h\"")   # PEANUTS: one configuration for the library and its users
list(APPEND HOST_C ${PN_NET_C} ${PN_MBEDTLS_C})   # PEANUTS: see above
add_subdirectory(${ROOT}/dm/peanuts/rt ${CMAKE_CURRENT_BINARY_DIR}/peanuts_rt)   # PEANUTS: the companion runtime (C++), linked into every host below
# Mod libraries: each folder dm/mods/<name> is libpn_mod_<name>.so of its own (its .c files; its tests/ stay out), beside the host in the APK. The host links
# none of them: it opens one only for an observation gate that the loaded modules name and nothing serves (dm/host/hle_mod.c, dm_mod.h), from the names given
# here (DM_MOD_LIBS). A library reaches the host only through dm_mod.h's table, so it links against libc and libm alone
file(GLOB NX_MOD_DIRS LIST_DIRECTORIES true CONFIGURE_DEPENDS ${ROOT}/dm/mods/*)
set(NX_MOD_LIBS)
foreach(d ${NX_MOD_DIRS})
  if(IS_DIRECTORY ${d})
    get_filename_component(m ${d} NAME)
    file(GLOB MOD_C CONFIGURE_DEPENDS ${d}/*.c)
    add_library(pn_mod_${m} SHARED ${MOD_C})
    target_include_directories(pn_mod_${m} PRIVATE ${HOST})   # dm_mod.h and dm_input.h only
    target_compile_definitions(pn_mod_${m} PRIVATE _GNU_SOURCE)
    target_compile_options(pn_mod_${m} PRIVATE -O1 -g -Wall -Wno-unused-function -fvisibility=hidden)
    target_link_options(pn_mod_${m} PRIVATE -Wl,--no-undefined)
    target_link_libraries(pn_mod_${m} PRIVATE m)
    list(APPEND NX_MOD_LIBS libpn_mod_${m}.so)
  endif()
endforeach()
string(REPLACE ";" ":" NX_MOD_LIBS_STR "${NX_MOD_LIBS}")
set_source_files_properties(${HOST}/hle_mod.c PROPERTIES COMPILE_DEFINITIONS "DM_MOD_LIBS=\"${NX_MOD_LIBS_STR}\"")
# dm/gfx without Metal: the NVN front (hle_nvn.c and its C helpers), nn::vi, nvdrv, the CPU texture code; the Vulkan replay (dm/gfx/vk_android) answers for the rest
file(GLOB GFX_C CONFIGURE_DEPENDS ${GFX}/*.c ${GFX}/nvn/*.c ${GFX}/tex/*.c ${GFX}/vk_android/*.c)   # vk_android: the NVN → Vulkan replay
# Lossless Scaling frame generation (dm/gfx/vk_android/lsfg, ported from Eden): GPL-3.0-or-later, so a libnxhost.so built with it (the default) is GPL-3.0-or-later as a whole
# (android/README.md, android/NOTICE.md). -DNX_LSFG=OFF (Gradle -PnxLsfg=false) leaves it out: the rest of nxnative is MIT, and vka_framegen.c then reports "not in this build"
option(NX_LSFG "Lossless Scaling frame generation (GPL-3.0-or-later)" ON)
if(NX_LSFG)
  file(GLOB LSFG_C CONFIGURE_DEPENDS ${GFX}/vk_android/lsfg/*.c)
  list(APPEND GFX_C ${LSFG_C})
endif()

# AArch32 (32-bit ARM) HLE / NVN / OpenGL ABI bridges: generated from the host's HLE tables and headers (dm/tools/gen_arm32_bridges.py)
set(ARM32_BRIDGES_H ${GEN}/arm32_bridges_gen.h)
add_custom_command(OUTPUT ${ARM32_BRIDGES_H}
  COMMAND ${Python3_EXECUTABLE} ${ROOT}/dm/tools/gen_arm32_bridges.py ${ARM32_BRIDGES_H}
  DEPENDS ${ROOT}/dm/tools/gen_arm32_bridges.py ${HOST_C} ${GFX_C}
  COMMENT "AArch32 HLE bridges")
# libvpx (VP8 / VP9 movies), as the Makefile builds it: its arm64 configuration is plain NEON C
file(GLOB_RECURSE VPX_C CONFIGURE_DEPENDS ${TP}/libvpx/*.c)
add_library(vpx STATIC ${VPX_C})
target_include_directories(vpx PRIVATE ${TP}/libvpx ${TP}/libvpx/config)
target_compile_options(vpx PRIVATE -O2 -w)

# zstd's decompressor (one file, dm/third_party/zstd): the Vulkan replay's shader library stores its SPIR-V modules as zstd frames (vka_shlib.c)
add_library(zstddec STATIC ${TP}/zstd/zstddeclib.c)
target_compile_options(zstddec PRIVATE -O2 -w -fvisibility=hidden)

# dav1d (AV1 movies, dm/third_party/dav1d): C sources and per-bit-depth wrappers
file(GLOB DAV1D_C CONFIGURE_DEPENDS ${TP}/dav1d/src/*.c ${TP}/dav1d/config/tmpl/*.c)
list(FILTER DAV1D_C EXCLUDE REGEX "_tmpl\\.c$")
list(APPEND DAV1D_C ${TP}/dav1d/src/arm/cpu.c)
# and its arm64 assembly (the NEON / dotprod / i8mm / SVE kernels, picked at run time by src/arm/cpu.c), with dav1d_config/config.h ahead of the vendored config, whose non-Apple
# block turns the assembly off: C only, a 2560x1440 AV1 frame of Fire Emblem Fortune's Weave's heaviest movie (NR14_00, 50-73 Mbit/s) took 18-21 ms of the submitting thread on the Pad 3
file(GLOB DAV1D_S CONFIGURE_DEPENDS ${TP}/dav1d/src/arm/64/*.S)
list(FILTER DAV1D_S EXCLUDE REGEX "(_tmpl|/util)\\.S$")
add_library(dav1d STATIC ${DAV1D_C} ${DAV1D_S})
target_include_directories(dav1d PRIVATE ${CMAKE_CURRENT_SOURCE_DIR}/dav1d_config ${TP}/dav1d ${TP}/dav1d/include ${TP}/dav1d/config)
target_compile_options(dav1d PRIVATE -O2 -w -fvisibility=hidden)
target_compile_definitions(dav1d PRIVATE _GNU_SOURCE)

# One host: target <tgt> with the profile of <game> compiled in. The game profile header, as dm/host/Makefile makes it (game.py header), goes into gen/<game>
function(nxhost_add tgt game)
  set(GAME_H ${GEN}/${game}/game_profile.h)
  add_custom_command(OUTPUT ${GAME_H}
    COMMAND ${Python3_EXECUTABLE} ${ROOT}/dm/games/game.py header ${game} ${GAME_H}
    DEPENDS ${ROOT}/dm/games/${game}/game.tsv ${ROOT}/dm/games/game.py
    COMMENT "game profile ${game}")
  # The profile's prewarm seed list (vk_prewarm.bin, when it has one) as bytes for the Vulkan replay (vka_pso.c pw_load; dm/gfx/vk_android/vka_pwlist.h). A target that runs at
  # every build (a seed file added after CMake configured would not be seen by a DEPENDS list); game.py writes the header only when it changes
  set(SEED_H ${GEN}/${game}/vk_prewarm_seed.h)
  add_custom_target(${tgt}_seed COMMAND ${Python3_EXECUTABLE} ${ROOT}/dm/games/game.py seed ${game} ${SEED_H} BYPRODUCTS ${SEED_H} COMMENT "prewarm seed ${game}")
  add_library(${tgt} SHARED ${HOST_C} ${GFX_C} ${ASM_OUT} ${GAME_H} ${SEED_H} ${ARM32_BRIDGES_H})
  add_dependencies(${tgt} ${tgt}_seed)
  target_link_libraries(${tgt} PRIVATE peanuts_rt)   # PEANUTS: the companion runtime
  set_target_properties(${tgt} PROPERTIES LINKER_LANGUAGE CXX)   # PEANUTS: link with the C++ driver so libc++ comes in (the host is C)
  target_include_directories(${tgt} PRIVATE ${GEN}/${game} ${GEN} ${GFX}/nvn/include ${TP}/vulkan-headers/include ${TP}/libvpx ${TP}/libvpx/config ${TP}/dav1d/include ${TP}/stb_vorbis ${HOST} ${NX_COOP_VENDOR_DIR})
  # DM_NUP_ZSTD: compressed files of a NUP container are decompressed with zstddec (dm/host/nup_image.h)
  target_compile_definitions(${tgt} PRIVATE _GNU_SOURCE DM_NUP_ZSTD DM_NSP_DIRECT PN_AMIIBO NX_COOP_VENDOR=${NX_COOP_VENDOR} $<$<BOOL:${NX_LSFG}>:NX_LSFG>)   # PEANUTS: DM_NSP_DIRECT (the reader of dumps is linked: NSP_C above), PN_AMIIBO (loader.c's hook into peanuts_amiibo.c)
  # As the Mac host (-O1 -g -Wall -Wno-unused-function). Hidden visibility: the assembly reaches C symbols with adrp, which a shared library allows only for symbols it binds itself
  # -Wno-format: the host prints uint64_t with %ll* (unsigned long long on Darwin, unsigned long on Linux: the same 64 bits)
  target_compile_options(${tgt} PRIVATE -O1 -g -Wall -Wno-unused-function -Wno-format -fvisibility=hidden)
  # The replay's draw path runs per draw (thousands a frame): -O2 there (the rest stays at the Mac host's -O1, a later option wins)
  file(GLOB VKA_C ${GFX}/vk_android/*.c)
  set_source_files_properties(${VKA_C} PROPERTIES COMPILE_OPTIONS -O2)
  target_link_options(${tgt} PRIVATE -Wl,-Bsymbolic -Wl,--no-undefined -Wl,--error-limit=0 -Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/libnxhost.map)
  set_target_properties(${tgt} PROPERTIES LINK_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/libnxhost.map)
  target_link_libraries(${tgt} PRIVATE vpx dav1d zstddec aaudio mediandk android log m dl z)   # libvulkan.so is opened at run time (vka_dev.c)
endfunction()

# PEANUTS: one libnxhost.so for every title (-PnxGenericHost=true), no per-title game_profile.h/vk_prewarm_seed.h custom
# command: the include path points at dm/peanuts/profile's fixed stand-ins instead (game_profile_generic.h, vk_prewarm_seed_generic.h, both named
# game_profile.h / vk_prewarm_seed.h on that path so dm.h's #include "game_profile.h" and vka_pso.c's #include "vk_prewarm_seed.h" need no edit), and
# dm/peanuts/profile/profile_rt.c (the runtime loader) plus a schema stamp (one per build, not per title) are compiled in.
function(nxhost_add_generic tgt)
  set(PROFILE_DIR ${ROOT}/dm/peanuts/profile)
  set(GEN_INC ${GEN}/generic)
  # configure_file (not file(COPY)) re-runs whenever the source changes, even on an incremental build with no reconfigure, so editing
  # game_profile_generic.h/vk_prewarm_seed_generic.h cannot silently leave a stale copy on the include path (found in review).
  configure_file(${PROFILE_DIR}/game_profile_generic.h ${GEN_INC}/game_profile.h COPYONLY)
  configure_file(${PROFILE_DIR}/vk_prewarm_seed_generic.h ${GEN_INC}/vk_prewarm_seed.h COPYONLY)
  set(SCHEMA_H ${GEN}/schema_stamp.h)
  add_custom_command(OUTPUT ${SCHEMA_H}
    COMMAND ${Python3_EXECUTABLE} ${PROFILE_DIR}/gen_runtime_profile.py schema-stamp ${SCHEMA_H}
    DEPENDS ${PROFILE_DIR}/gen_runtime_profile.py ${ROOT}/dm/games/game.py
    COMMENT "generic host schema stamp")
  add_library(${tgt} SHARED ${HOST_C} ${GFX_C} ${ASM_OUT} ${PROFILE_DIR}/profile_rt.c ${SCHEMA_H} ${ARM32_BRIDGES_H})
  target_link_libraries(${tgt} PRIVATE peanuts_rt)
  set_target_properties(${tgt} PROPERTIES LINKER_LANGUAGE CXX)
  target_include_directories(${tgt} PRIVATE ${GEN_INC} ${GEN} ${PROFILE_DIR} ${GFX}/nvn/include ${TP}/vulkan-headers/include ${TP}/libvpx ${TP}/libvpx/config ${TP}/dav1d/include ${TP}/stb_vorbis ${HOST} ${NX_COOP_VENDOR_DIR})   # (the co-op module, as the per-title hosts)
  target_compile_definitions(${tgt} PRIVATE _GNU_SOURCE DM_NUP_ZSTD DM_NSP_DIRECT PN_AMIIBO NX_COOP_VENDOR=${NX_COOP_VENDOR} $<$<BOOL:${NX_LSFG}>:NX_LSFG>)   # PEANUTS: DM_NSP_DIRECT (the reader of dumps is linked: NSP_C above), PN_AMIIBO (loader.c's hook into peanuts_amiibo.c)
  target_compile_options(${tgt} PRIVATE -O1 -g -Wall -Wno-unused-function -Wno-format -fvisibility=hidden)
  file(GLOB VKA_C ${GFX}/vk_android/*.c)
  set_source_files_properties(${VKA_C} PROPERTIES COMPILE_OPTIONS -O2)
  target_link_options(${tgt} PRIVATE -Wl,-Bsymbolic -Wl,--no-undefined -Wl,--error-limit=0 -Wl,--version-script=${CMAKE_CURRENT_SOURCE_DIR}/libnxhost.map)
  set_target_properties(${tgt} PROPERTIES LINK_DEPENDS ${CMAKE_CURRENT_SOURCE_DIR}/libnxhost.map)
  target_link_libraries(${tgt} PRIVATE vpx dav1d zstddec aaudio mediandk android log m dl z)
endfunction()

if(NX_GENERIC_HOST)
  nxhost_add_generic(nxhost)
elseif(NX_GAMES)
  foreach(g ${NX_GAME_LIST})
    if(NOT g MATCHES "^[0-9A-F]+$" OR NOT EXISTS ${ROOT}/dm/games/${g}/game.tsv)
      message(FATAL_ERROR "NX_GAMES: ${g} is not a profile in dm/games")
    endif()
    nxhost_add(nxhost_${g} ${g})
  endforeach()
else()
  nxhost_add(nxhost ${GAME})
endif()

# Custom GPU drivers (DM_VK_DRIVER, android/README.md "Custom GPU drivers"): libadrenotools and liblinkernsbypass (BSD-2-Clause, dm/third_party/libadrenotools), as Eden loads Turnip.
# libnxadreno.so is the loader; libhook_impl.so and libmain_hook.so are the hooks it loads into a linker namespace of its own (they must keep these names). The host opens
# libnxadreno.so only when DM_VK_DRIVER names a driver (vka_driver.c): linkernsbypass's constructor patches dlopen's page, so the system driver path loads none of this
enable_language(CXX)
set(ADT ${TP}/libadrenotools)
add_library(nx_linkernsbypass STATIC ${ADT}/lib/linkernsbypass/android_linker_ns.cpp ${ADT}/lib/linkernsbypass/elf_soname_patcher.cpp)
target_include_directories(nx_linkernsbypass PUBLIC ${ADT}/lib/linkernsbypass)
target_compile_options(nx_linkernsbypass PRIVATE -O2 -w -fPIC)
add_library(nxadreno SHARED ${ADT}/src/driver.cpp)
target_include_directories(nxadreno PRIVATE ${ADT}/include ${ADT})
target_compile_options(nxadreno PRIVATE -O2 -w)
target_link_libraries(nxadreno PRIVATE nx_linkernsbypass android log dl)
add_library(hook_impl SHARED ${ADT}/src/hook/hook_impl.cpp ${CMAKE_CURRENT_SOURCE_DIR}/adreno_binder_compat.c)
target_include_directories(hook_impl PRIVATE ${ADT}/include)
target_compile_options(hook_impl PRIVATE -O2 -w)
# Each driver namespace preloads hook_impl, not main_hook. Its Binder annotation
# must be in that namespace's global lookup group to satisfy a driver's imports.
target_link_options(hook_impl PRIVATE -Wl,-z,global)
set_target_properties(hook_impl PROPERTIES CXX_VISIBILITY_PRESET hidden)
target_link_libraries(hook_impl PRIVATE nx_linkernsbypass android log dl)
add_library(main_hook SHARED ${ADT}/src/hook/main_hook.c)
target_include_directories(main_hook PRIVATE ${ADT}/include)
target_compile_options(main_hook PRIVATE -O2 -w)
target_link_options(main_hook PRIVATE -Wl,-z,global)
target_link_libraries(main_hook PRIVATE hook_impl)

# nxreplay: the frame replayer, an executable for adb shell (pushed beside libnxhost.so, run with LD_LIBRARY_PATH; peanuts-docs/development/android/TESTING.md "Frame capture and replay"). Gradle does not
# build it (the APK does not carry it): cmake --build <build> --target nxreplay
if(NOT NX_GAMES)
  add_executable(nxreplay EXCLUDE_FROM_ALL nxreplay.c)
  target_link_libraries(nxreplay PRIVATE nxhost)
endif()
