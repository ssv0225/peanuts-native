# libnximport — Peanuts Native's importer (nximport.h), plain C11. Two ways in:
#   - the app's native build adds this folder (android/app/src/main/cpp/CMakeLists.txt, one PEANUTS hook line, see HOOKS.md): target `nximport`,
#     a shared library libnximport.so with the JNI (dev.peanuts.importer.Native), 16 KB page aligned like the host's libraries;
#   - standalone on a PC for the tests: cmake -S dm/peanuts/import -B build && cmake --build build → nximport_cli (and libnximport.so).
#   - standalone on Windows with MinGW-w64 GCC (MSYS2 UCRT64 or WinLibs): cmake -G "MinGW Makefiles" -S dm/peanuts/import -B build; MSVC is not supported.
#     No libnximport there (its hidden-visibility export has no use on Windows): nximport_cli, comp_test, zip_test, crypto_test and lz4_test, linked -static so the .exe runs alone.
#     Needs zlib with its static library there too (MSYS2: mingw-w64-ucrt-x86_64-zlib).
cmake_minimum_required(VERSION 3.22)
project(nximport C)
set(CMAKE_C_STANDARD 11)
set(CMAKE_C_STANDARD_REQUIRED ON)
# zstd's decoder (dm/third_party/zstd, BSD, as vendored for the host): the NCZs of .nsz / .xcz files (nx_ncz.c). Its functions stay inside the library:
# no default visibility of their own, so -fvisibility=hidden covers them (another library of the app with its own zstd never meets this one)
get_filename_component(NX_ZSTD ${CMAKE_CURRENT_SOURCE_DIR}/../../third_party/zstd/zstddeclib.c ABSOLUTE)
set_source_files_properties(${NX_ZSTD} PROPERTIES COMPILE_OPTIONS "-w" COMPILE_DEFINITIONS "ZSTDLIB_VISIBLE=;ZSTDERRORLIB_VISIBLE=")
set(NXIMPORT_SOURCES
    ${CMAKE_CURRENT_SOURCE_DIR}/nx_crypto.c
    ${CMAKE_CURRENT_SOURCE_DIR}/nx_lz4.c
    ${CMAKE_CURRENT_SOURCE_DIR}/nx_nca.c
    ${CMAKE_CURRENT_SOURCE_DIR}/nx_ncz.c
    ${CMAKE_CURRENT_SOURCE_DIR}/nx_verify.c
    ${CMAKE_CURRENT_SOURCE_DIR}/nx_icon.c
    ${CMAKE_CURRENT_SOURCE_DIR}/nx_zip.c
    ${CMAKE_CURRENT_SOURCE_DIR}/nx_direct.c
    ${CMAKE_CURRENT_SOURCE_DIR}/nximport.c
    ${NX_ZSTD})
if(ANDROID)
  add_library(nximport SHARED ${NXIMPORT_SOURCES} ${CMAKE_CURRENT_SOURCE_DIR}/nximport_jni.c)
  target_link_options(nximport PRIVATE -Wl,--no-undefined -Wl,-z,max-page-size=16384 -Wl,-z,common-page-size=16384)
  target_link_libraries(nximport PRIVATE log z)   # z: zlib, for a deflated member of a firmware .zip (nx_zip.c / nximport.c font_try_zip_deflate); the NDK ships it
else()
  find_package(Threads REQUIRED)   # the writer's pipeline (pthreads; bionic has them in libc)
  find_package(ZLIB REQUIRED)      # a deflated member of a firmware .zip (nximport.c font_try_zip_deflate)
  add_library(nximport SHARED ${NXIMPORT_SOURCES})
  target_link_libraries(nximport PRIVATE Threads::Threads ZLIB::ZLIB)
  if(WIN32)
    target_compile_definitions(nximport PRIVATE NXIMPORT_BUILDING_DLL)
    target_link_options(nximport PRIVATE -static-libgcc -Wl,-Bstatic -lpthread -lz -Wl,-Bdynamic)
  endif()
  add_executable(nximport_cli ${CMAKE_CURRENT_SOURCE_DIR}/nximport_cli.c ${NXIMPORT_SOURCES})   # the sources themselves: its ncainfo command uses the internals
  target_include_directories(nximport_cli PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  target_link_libraries(nximport_cli PRIVATE Threads::Threads ZLIB::ZLIB)
  target_compile_options(nximport_cli PRIVATE -O2 -Wall -Wextra -Wno-unused-parameter -Wno-unused-function -Wno-misleading-indentation)
  add_executable(comp_test ${CMAKE_CURRENT_SOURCE_DIR}/tests/comp_test.c ${NXIMPORT_SOURCES})   # the compression layer against the reference LZ4 (tests/comp_check.py)
  target_include_directories(comp_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  target_link_libraries(comp_test PRIVATE Threads::Threads ZLIB::ZLIB)
  target_compile_options(comp_test PRIVATE -O2 -Wall -Wextra -Wno-unused-parameter -Wno-unused-function -Wno-misleading-indentation)
  add_executable(zip_test ${CMAKE_CURRENT_SOURCE_DIR}/tests/zip_test.c ${CMAKE_CURRENT_SOURCE_DIR}/nx_zip.c ${CMAKE_CURRENT_SOURCE_DIR}/nx_crypto.c ${CMAKE_CURRENT_SOURCE_DIR}/nx_nca.c ${CMAKE_CURRENT_SOURCE_DIR}/nx_lz4.c)   # nx_zip.c against a synthetic fixture (tests/make_zip_fixture.py); the rest only for nx_err/nx_pread_all (nx_nca.c references nx_lz4_decompress even unused here), no keys needed
  target_include_directories(zip_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  target_link_libraries(zip_test PRIVATE Threads::Threads ZLIB::ZLIB)   # Threads: nx_nca.c's shared cache of decoded entries has locks
  target_compile_options(zip_test PRIVATE -O2 -Wall -Wextra -Wno-unused-parameter -Wno-unused-function -Wno-misleading-indentation)
  # the AES and LZ4 routines alone: known answers, the hardware cipher against the portable one, the LZ4 decoder against the plain one it replaced
  # (tests/nx_selftest.h); no keys and no game needed: ctest, or run them by hand (once under -DCMAKE_C_FLAGS=-fsanitize=address,undefined)
  add_executable(crypto_test ${CMAKE_CURRENT_SOURCE_DIR}/tests/crypto_test.c ${CMAKE_CURRENT_SOURCE_DIR}/nx_crypto.c)
  add_executable(lz4_test ${CMAKE_CURRENT_SOURCE_DIR}/tests/lz4_test.c ${CMAKE_CURRENT_SOURCE_DIR}/nx_lz4.c)
  foreach(t crypto_test lz4_test)
    target_include_directories(${t} PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_compile_definitions(${t} PRIVATE NX_TEST_HOOKS)   # nx_aes_test_portable (and, below, the shared cache's size and counters): in the test programs only
    target_compile_options(${t} PRIVATE -O2 -Wall -Wextra -Wno-unused-parameter -Wno-unused-function -Wno-misleading-indentation)
    if(WIN32)
      target_link_options(${t} PRIVATE -static)
    endif()
  endforeach()
  enable_testing()
  add_test(NAME crypto_test COMMAND crypto_test)
  add_test(NAME lz4_test COMMAND lz4_test)
  add_executable(direct_test ${CMAKE_CURRENT_SOURCE_DIR}/tests/direct_test.c ${NXIMPORT_SOURCES})
  target_include_directories(direct_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
  target_link_libraries(direct_test PRIVATE Threads::Threads ZLIB::ZLIB)
  target_compile_options(direct_test PRIVATE -O2 -Wall -Wextra -Wno-unused-parameter -Wno-unused-function -Wno-misleading-indentation)
  if(WIN32)
    target_link_options(direct_test PRIVATE -static)
  endif()
  add_test(NAME direct_test COMMAND direct_test)
  if(NOT WIN32)
    add_executable(font_test ${CMAKE_CURRENT_SOURCE_DIR}/tests/font_test.c ${NXIMPORT_SOURCES})
    target_include_directories(font_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(font_test PRIVATE Threads::Threads ZLIB::ZLIB)
    target_compile_options(font_test PRIVATE -O2 -Wall -Wextra -Wno-unused-parameter -Wno-unused-function -Wno-misleading-indentation)
    add_test(NAME font_test COMMAND font_test)
    # the meta blocks the .nup writer puts in (issue #158): dumps with control data written by the test (tests/nsp_fixture.h), no game data; also run by
    # peanuts/tests/test_nup_icon.py, which reads its .nups with dm/tools/nup.py and the launcher's Nup
    add_executable(nup_meta_test ${CMAKE_CURRENT_SOURCE_DIR}/tests/nup_meta_test.c ${NXIMPORT_SOURCES})
    target_include_directories(nup_meta_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(nup_meta_test PRIVATE Threads::Threads ZLIB::ZLIB)
    target_compile_options(nup_meta_test PRIVATE -O2 -Wall -Wextra -Wno-unused-parameter -Wno-unused-function -Wno-misleading-indentation)
    add_test(NAME nup_meta_test COMMAND nup_meta_test)
    # .nsz / .xcz (nx_ncz.c): the fixture's dumps written again with NCZs (tests/ncz_fixture.h), every .nup against the uncompressed dumps', damaged
    # files and Stop; no game data. Really compressed frames through the system's libzstd.so.1 (dlopen) when it is there, else raw and RLE ones
    add_executable(ncz_test ${CMAKE_CURRENT_SOURCE_DIR}/tests/ncz_test.c ${NXIMPORT_SOURCES})
    target_include_directories(ncz_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(ncz_test PRIVATE Threads::Threads ZLIB::ZLIB ${CMAKE_DL_LIBS})
    target_compile_options(ncz_test PRIVATE -O2 -Wall -Wextra -Wno-unused-parameter -Wno-unused-function -Wno-misleading-indentation)
    target_compile_definitions(ncz_test PRIVATE NX_TEST_HOOKS)   # nx_ncz_test_unlinked_refuses (issue #829)
    add_test(NAME ncz_test COMMAND ncz_test)
    # A plain NCA checked against its own hash layers (nx_verify.c, GitHub issue #561): the fixture's dumps with IVFC and PFS0 hash layers import, every block
    # of the patched RomFS is checked, and damaged copies (cut short, a byte flipped in the base, the update, a hash level, an fs header) are refused; no game data
    add_executable(verify_test ${CMAKE_CURRENT_SOURCE_DIR}/tests/verify_test.c ${NXIMPORT_SOURCES})
    target_include_directories(verify_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(verify_test PRIVATE Threads::Threads ZLIB::ZLIB ${CMAKE_DL_LIBS})
    target_compile_options(verify_test PRIVATE -O2 -Wall -Wextra -Wno-unused-parameter -Wno-unused-function -Wno-misleading-indentation)
    add_test(NAME verify_test COMMAND verify_test)
    # what goes into a .nup by the player's choice (nximport_write_nup_take, issue #867): tests/take_test.c, over the same dumps
    add_executable(take_test ${CMAKE_CURRENT_SOURCE_DIR}/tests/take_test.c ${NXIMPORT_SOURCES})
    target_include_directories(take_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(take_test PRIVATE Threads::Threads ZLIB::ZLIB ${CMAKE_DL_LIBS})
    target_compile_options(take_test PRIVATE -O2 -Wall -Wextra -Wno-unused-parameter -Wno-unused-function -Wno-misleading-indentation)
    add_test(NAME take_test COMMAND take_test)
    # a multi-program application's programs, a .nup each (nximport_set_program): tests/program_test.c, a synthetic base of three programs; no game data
    add_executable(program_test ${CMAKE_CURRENT_SOURCE_DIR}/tests/program_test.c ${NXIMPORT_SOURCES})
    target_include_directories(program_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(program_test PRIVATE Threads::Threads ZLIB::ZLIB ${CMAKE_DL_LIBS})
    target_compile_options(program_test PRIVATE -O2 -Wall -Wextra -Wno-unused-parameter -Wno-unused-function -Wno-misleading-indentation)
    add_test(NAME program_test COMMAND program_test)
    # per-program HtmlDocument content in .nup packages: synthetic multi-program base and update dumps with plain, patched and NCZ documents; no game data
    add_executable(program_html_test ${CMAKE_CURRENT_SOURCE_DIR}/tests/program_html_test.c ${NXIMPORT_SOURCES})
    target_include_directories(program_html_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(program_html_test PRIVATE Threads::Threads ZLIB::ZLIB ${CMAKE_DL_LIBS})
    target_compile_options(program_html_test PRIVATE -O2 -Wall -Wextra -Wno-unused-parameter -Wno-unused-function -Wno-misleading-indentation)
    add_test(NAME program_html_test COMMAND program_html_test)
    # keys a prod.keys derives from its master keys (issue #1427): a DLC whose meta NCA is of a key generation the file does not list; no game data
    add_executable(keys_test ${CMAKE_CURRENT_SOURCE_DIR}/tests/keys_test.c ${NXIMPORT_SOURCES})
    target_include_directories(keys_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(keys_test PRIVATE Threads::Threads ZLIB::ZLIB ${CMAKE_DL_LIBS})
    target_compile_options(keys_test PRIVATE -O2 -Wall -Wextra -Wno-unused-parameter -Wno-unused-function -Wno-misleading-indentation)
    add_test(NAME keys_test COMMAND keys_test)
    # A game card's XCI with update, normal, secure and logo partitions (GitHub issue #280): the game is taken from secure only; no game data
    add_executable(xci_test ${CMAKE_CURRENT_SOURCE_DIR}/tests/xci_test.c ${NXIMPORT_SOURCES})
    target_include_directories(xci_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR})
    target_link_libraries(xci_test PRIVATE Threads::Threads ZLIB::ZLIB ${CMAKE_DL_LIBS})
    target_compile_options(xci_test PRIVATE -O2 -Wall -Wextra -Wno-unused-parameter -Wno-unused-function -Wno-misleading-indentation)
    add_test(NAME xci_test COMMAND xci_test)
  endif()
  # The RomFS read straight from dumps at run time (dm/peanuts/peanuts_nsp.c; peanuts-docs/development/NSP-DIRECT.md), on x86-64 Linux:
  #   nsp_test     no game data: dumps written by the test with made-up keys (tests/nsp_fixture.h), read through the importer, through the host's file system
  #                (dm/host/hle_fs.c, the file as it is) beside the .nup the importer makes of them, and through the companion runtime's provider
  #   nsp_compare  a real game both ways, every byte compared; skipped unless NSP_CMP_KEYS, NSP_CMP_BASE and NSP_CMP_NUP name the files (tests/nsp_compare.c)
  # The host's headers refuse any target but Apple and Android arm64 (dm/host/plat/plat.h): the units that include them are compiled as if for Android arm64
  # (declarations only, as dm/peanuts/rt's nup_test does), and the host functions hle_fs.c calls are stood in by the test. dm.h wants a game profile header:
  # any profile does (the test sets its own title), so one is generated for the first game of dm/games' list.
  if(CMAKE_SYSTEM_NAME STREQUAL "Linux" AND CMAKE_SYSTEM_PROCESSOR MATCHES "x86_64|AMD64")
    find_package(Python3 REQUIRED COMPONENTS Interpreter)
    get_filename_component(NSP_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/../../.." ABSOLUTE)
    set(NSP_GAME 0100000000010000)
    set(NSP_GEN ${CMAKE_CURRENT_BINARY_DIR}/nsp_test_gen)
    add_custom_command(OUTPUT ${NSP_GEN}/game_profile.h
      COMMAND ${CMAKE_COMMAND} -E make_directory ${NSP_GEN}
      COMMAND ${Python3_EXECUTABLE} ${NSP_ROOT}/dm/games/game.py header ${NSP_GAME} ${NSP_GEN}/game_profile.h
      DEPENDS ${NSP_ROOT}/dm/games/${NSP_GAME}/game.tsv ${NSP_ROOT}/dm/games/game.py
      COMMENT "game profile ${NSP_GAME} for nsp_test")
    set(NSP_AS_HOST "DM_NUP_ZSTD;DM_NSP_DIRECT;_GNU_SOURCE;__ANDROID__=1;__aarch64__=1;_ASM_X86_SIGCONTEXT_H")
    set(NSP_HOST_UNITS ${CMAKE_CURRENT_SOURCE_DIR}/tests/nsp_test.c ${CMAKE_CURRENT_SOURCE_DIR}/tests/nsp_compare.c ${NSP_ROOT}/dm/host/save_sync.c)
    set_source_files_properties(${NSP_HOST_UNITS} PROPERTIES COMPILE_DEFINITIONS "${NSP_AS_HOST}" COMPILE_OPTIONS "-Wno-unused-function;-Wno-format")
    set_source_files_properties(${CMAKE_CURRENT_SOURCE_DIR}/../peanuts_nup.c PROPERTIES COMPILE_DEFINITIONS "${NSP_AS_HOST};PN_NUP_HOST_TEST" COMPILE_OPTIONS "-Wno-unused-function")
    set_source_files_properties(${CMAKE_CURRENT_SOURCE_DIR}/../peanuts_nsp.c PROPERTIES COMPILE_DEFINITIONS "DM_NSP_DIRECT" COMPILE_OPTIONS "-Wall;-Wextra;-Wno-unused-function")
    add_executable(nsp_test ${CMAKE_CURRENT_SOURCE_DIR}/tests/nsp_test.c ${NSP_GEN}/game_profile.h ${CMAKE_CURRENT_SOURCE_DIR}/../peanuts_nsp.c ${CMAKE_CURRENT_SOURCE_DIR}/../peanuts_nup.c
                   ${NSP_ROOT}/dm/host/save_sync.c ${NXIMPORT_SOURCES})   # NXIMPORT_SOURCES has zstd's decoder
    target_include_directories(nsp_test PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${NSP_ROOT}/dm/host ${NSP_GEN} ${NSP_ROOT}/dm/games/${NSP_GAME})
    add_executable(nsp_compare ${CMAKE_CURRENT_SOURCE_DIR}/tests/nsp_compare.c ${CMAKE_CURRENT_SOURCE_DIR}/../peanuts_nsp.c ${NXIMPORT_SOURCES})
    target_include_directories(nsp_compare PRIVATE ${CMAKE_CURRENT_SOURCE_DIR} ${NSP_ROOT}/dm/host)
    foreach(t nsp_test nsp_compare)
      target_link_libraries(${t} PRIVATE Threads::Threads ZLIB::ZLIB)
      target_compile_definitions(${t} PRIVATE NX_TEST_HOOKS)
      target_compile_options(${t} PRIVATE -O2 -g)
    endforeach()
    add_test(NAME nsp_test COMMAND nsp_test)
    add_test(NAME nsp_compare COMMAND nsp_compare)
  endif()
  if(WIN32)
    # MinGW's DLLs (libgcc, winpthread) and zlib are linked in, so the .exe files run from any folder (zlib's static library must be installed: MSYS2's zlib package has it)
    target_link_options(nximport_cli PRIVATE -static)
    target_link_options(comp_test PRIVATE -static)
    target_link_options(zip_test PRIVATE -static)
  endif()
endif()
if(TARGET nximport)
  target_include_directories(nximport PUBLIC ${CMAKE_CURRENT_SOURCE_DIR})
  target_compile_options(nximport PRIVATE -O2 -Wall -Wextra -Wno-unused-parameter -Wno-unused-function -Wno-misleading-indentation -fvisibility=hidden)
endif()
# exported: the nximport.h API (NXIMPORT_API) and the JNI (JNIEXPORT); the nx_* internals stay hidden
