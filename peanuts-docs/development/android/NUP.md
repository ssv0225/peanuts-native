# NUP support (branch android-nup)

Play and prepare a game straight from one `.nup` file (github.com/a55uka/nup, SPEC.md at commit 92089de3, format 1.0-draft),
with no unpacking. The `.nup` is only ever read by the app and the pack tools: it is the user's dump. The one tool that writes to it is
[`scripts/nup_meta.py`](#setting-an-icon), and only when the user runs it. The rewritten code goes into the
pack as it does for a folder.

## The format in one paragraph

Superblock (0x80) at 0, then the TOC (packages, dirs, files, children, string pool; SHA-256 in the superblock), then the
blob region. A package is `base` (kind 0), `update` (1, one per version) or `addon` (2, own title ID); each has an
`exefs_dir` and a `romfs_dir` (0xFFFFFFFF = none). Each file is one extent, 16-byte aligned, codec 0 (raw) or 1 (one zstd
frame for the whole file, content size in the frame header). Equal files may share one extent. An update package holds a
full RomFS (as `updates/<version>/romfs` does in a folder dump): no layering is needed.

## Naming a package: `<file>.nup:<selector>`

Everywhere a path to a RomFS (or an ExeFS) is given, a `.nup` package is named as the file's path, a colon, and:

| selector | package |
|---|---|
| `base` | the base package |
| `update/<decimal version>` | the update of that NCM version, e.g. `update/458752` |
| `addon/<16 hex digits>` | the add-on of that title ID (lower case), e.g. `addon/040074a01bf13001` |

The path is split at the last `.nup:`. Without a selector (`game.nup`), the RomFS is the highest-version update's, or the
base's when there is none. A selector naming no package is an error.

### Programs

A multi-program application (one game, more than one program: SONIC X SHADOW GENERATIONS, whose program 1 is Sonic
Generations) keeps every program in one `.nup`. Program N's base and update are base and update packages (kinds 0 and 1)
whose title ID is the application's (or its update's) plus N, as the console numbers them; the format is unchanged. The
importer (`nximport_cli nup`) takes each program index the CNMTs list (a content record's id offset, byte 0x37) and writes
its packages beside program 0's, each update's RomFS patched over its own program's base, and leaves a program's base out
when its update carries the whole program, as for program 0. When an update patches a program whose base is not among the
inputs, that program's update is left out, with a line on the importer's standard error saying so. `nximport_cli nup --program <n>` writes program n alone, as a game of its own.

| selector | package |
|---|---|
| `program/<n>/base` | program n's base (n 1 to 15) |
| `program/<n>/update/<decimal version>` | program n's update |

`base`, `update/<version>` and no selector keep naming program 0's packages, so a `.nup` with other programs reads as
before wherever program 0 is asked for (the library card, its icon and version, the pack). In the tree, `program/<n>/` is a
folder beside `base/` and `update/`. A program's pack is made from the same `.nup`:
`scripts/pack_android.py <game>.nup --program <n>` takes program n's newest package, writes it to `<program ID>-work/
android-pack` (the application's save and add-ons: pack.tsv's `application` row) and names each program's RomFS
(`romfs_program`). On the phone, `oe::ExecuteProgram(n)` starts the card's own game with program n's pack (`Edition.program`,
from the app's `packs/<program ID>` or beside the game) in a new process, and leaving program n (its `ExitProcess`) starts
program 0 again.

Before any A64 parser or the rewriter reads a program's code, the ordinary Android packer checks `main.npdm`'s 64-bit
instruction flag: an AArch32 program (Super Mario 3D All-Stars' program 3, Super Mario Galaxy) is refused with an error
saying it needs its dedicated AArch32 path. The phone's own Prepare builds them too (`PackService.nextProgram`, `Ondevice.programDue`): after the game's
own job, or when the game's own pack already fits, each program the app has a profile for and that has no pack in `packs/`
or beside the game gets a job of its own (`Job.program`: the same steps on `program/<n>/`, `--program n`). The library
keeps one card, the application's.

A collection is the exception: an application whose program 0 has no profile and whose other programs have one (Kingdom
Hearts HD 1.5+2.5 ReMIX, `010090C022978000`: its menu is program 0, Kingdom Hearts Final Mix and Kingdom Hearts II Final
Mix are programs 1 and 3). Each of those programs is a card of its own, played from the same `.nup` with its own pack
(`Pack.nupMembers`): Add game adds a card per game, the library lists a title per game and none for the menu
(`LibraryScanner.probe`), and Home keeps the cards apart though they name one file (`GameList.otherProgram`). The desktop
builder packs each of them from the one `.nup` (`peanuts_build.py` `members`: `pack_android.py --program n` for each, the
packs pushed beside the `.nup`). The phone's Prepare builds the game whose card is built (`Upstream.collectionProgram`: the
job of its program, `DumpCheck.checkProgram`, never program 0's) and no other: `PackService.nextProgram` chains nothing after
a collection's game, an "Already built" one starts no other game's build (`Prepare.startProgramDue`), and the finished game is listed as its own card (`Ondevice.addGame`). An NSP or XCI of a collection gives
the same cards (`LibraryScanner.collection`: the importer's probe names the application only, so its games are the programs the
app has profiles for); a Build of one imports the whole application into one `.nup`, `<application ID>/<application ID>.nup`
in the game folder (`BuildService.importId`, never direct NSP mode), which the collection's other games then build from
without importing again (with a Build folder set, each game's folder there gets a `.nup` of its own). An update or add-on
of the collection in a file of its own goes to each game's card too, and a new import of the `.nup` marks every game's pack
stale (`markPacksStale`). A collection's game gets no `PN_BUILD_ID`: the `.nup`'s main is the menu's (`GameEnv.ensureBuildId`). Home and the game page keep the games of one `.nup` apart (`GamePagePort.listed`, Remove), as the
list does. A game still mounts the menu's RomFS through its pack's `romfs_program 0` row: Kingdom
Hearts reads `rom:/Switch/SettingMenu/WIN` from it (`Mare.pkg`), and crashes in `sdk` at the start without it.

A package stands where a package folder of a folder dump would (`base/`, `updates/<v>/`, `dlc/<tid>/<n>/`), and a path inside
it may follow the selector, as inside that folder: `game.nup:update/458752/romfs`, `game.nup:update/458752/exefs/main`,
`game.nup:addon/040074a01bf13001/romfs`. The selector's own form is fixed (`base`, `update/<digits>`, `addon/<16 hex>`), so
the rest after it is unambiguous. Tools take these wherever they take the matching folder path. The host's `DM_ROMFS` takes
`<file>.nup:<selector>/romfs` (also `<file>.nup:<selector>` and plain `<file>.nup`, both meaning that package's RomFS), and
`pack.tsv` writes the full `/romfs` form.

### Offline HTML pages

A base or update package can carry its HtmlDocument trees under `html/` at the package root, beside `exefs/` and `romfs/`:
each retained document is `html/html<N>/html-document/...`, numbered 1 to N from the package's HtmlDocument records for that
program in CNMT order (the id offset in those records selects the program; the number is the document's ordinal, not its id
offset). `nximport_cli nup` fills the tree from the package's own HtmlDocument NCAs: a base package carries the base's
documents, an update package carries its own (an update document that is a BKTR patch is stored patched over the matching
base document), and an update package never carries the base's documents. A package with no HtmlDocument record has no
`html/` tree, which is a supported absence.

`scripts/pack_android.py` mirrors the selected version and program's exact package `html/` tree into `<pack>/html/`, replacing
changed files and removing stale content (and removing `<pack>/html/` when the selected package has no tree); `pack.tsv` has
no HTML row. `GameActivity` sets `DM_HTML` to the canonical `<pack>/html` path and protects it, so user lines cannot point the
web view elsewhere. The host looks for `html-document` and `html<N>/html-document` under `DM_HTML`; the Android WebView
serves the page when the requested document resolves under one of those folders, and a missing tree or page logs
`not found (DM_HTML)` and continues with the host's stand-in. `peanuts/scripts/nup-extract.py` extracts the tree beside `exefs/` and `romfs/` for program 0
(`base/html`, `updates/<v>/html`) and under `program/<n>/` for other programs (`base/program/<n>/html`,
`updates/<v>/program/<n>/html`); `--exefs-only` and `--heads` leave it out. `dm/tools/nup_pack.py` packs a folder dump's
`html/` beside each package's `exefs/` and `romfs/`.

## Host (dm/host/hle_fs.c, dm/host/nup_image.h)

- `DM_ROMFS` may be `<file>.nup` or `<file>.nup:<selector>`. The mount reads the TOC, checks it, and maps the chosen
  package's `romfs_dir` subtree onto the same in-memory index a RomFS image (DMROMFS1) uses, so lookups, listings and
  sizes are shared code.
- Reads: a raw file is read with pread at its extent. A zstd file is decompressed whole into memory when the game opens
  it, held until it is closed, then kept in a least-recently-used cache of `DM_NUP_CACHE_MB` (default 128). No cache on
  disk: in Donkey Kong Bananza the compressed files are 5.6 GiB that zstd shrinks by only 13 %, so a disk cache would give
  back what compression saved; the largest is 53 MiB and only 8 are over 16 MiB (one decompresses in tens of ms).
- zstd: `DM_NUP_ZSTD` (android/host/CMakeLists.txt, the unit tests) links dm/third_party/zstd. The Mac and iOS hosts are
  built without it: raw files read, a compressed file fails to open with a red line.
- Tests: `make -C dm/host/tests GAME=<id> run` (t_fs "NUP container": a .nup written in C from the spec). Against a real
  dump: `build/t_nup_dump <file>.nup:<selector>/romfs <that package's RomFS folder>` reads every file through hle_fs.c and
  compares it (DKB update 458752: 77,342 files, 8.55 GiB, all equal; base and DLC too).
- `DM_AOC_DIR/<index>.nup` (a file or a symbolic link to the `.nup`): add-on content `<index>` is the addon package whose
  title ID's low 12 bits equal `<index>` (pack_android.py's index is `tid - app - 0x1000`, the same number). Checked
  before `<index>.img` and `<index>/`. The add-on list (`hle_misc.c` `aoc_load`) counts `<index>.nup` as it counts `<index>.img`
  (before 2026-11-08 it skipped it, so a `.nup` game's add-on was linked but not reported as owned).

## A .nup used where it is

Without All files access an Android app can open a file the user picked only through its provider, by a descriptor; no path
works (`/proc/self/fd/<n>` reopened by path is not reliable on every provider). So a `.nup` picked with the system file picker
(android/README.md, "A .nup used where it is") is read by descriptor everywhere:

- Host: a spec's file part may be `fd:<n>/<name>` in place of a path (`nup_image.h` `nup_fd_spec`, `nup_open_file`): descriptor
  `<n>`, which the launcher opened (`PickedNup.detachedFd`) and keeps for the process's life; each image opens its own duplicate
  (`F_DUPFD_CLOEXEC`), reads with pread only (the position the duplicates share never matters) and closes it with the image; a
  descriptor that is not open is refused. `<name>` is for messages. `DM_ROMFS=fd:<n>/<name>:update/<v>/romfs`; the add-on link
  `DM_AOC_DIR/<index>.nup` is a symbolic link whose target is `fd:<n>/<name>` (nothing is there: `aoc_dir` reads it with
  readlink). Tests: t_fs "NUP container" (an update and a zstd file through the descriptor, its position unmoved, the add-on
  link, a closed descriptor refused).
- Tools: `DM_NUP_FD=<fd>:<path>` (`nup.py` `fd_of`, `open_fd`, `stat`): that path, compared after realpath, is read through a
  duplicate of `<fd>` whether or not anything is there, so `pack_android.py`, `pack_dump.py` and `shader_split.py` take the
  stand-in path as any `.nup` path. The phone's packer sets it per run (`PackService`); empty means none. Tests: test_nup.py
  `Descriptor` (the trees, streams and mmap, pack_dump.scan, and pack_android.py's pack equal to the file's own).
- Launcher: `Nup.Source` (a channel read by position, its size, its cache key) for every read; `Nup.opener` (`PickedNup`,
  installed by `NxApp` in every process) answers for the stand-in paths `files/picked/<key>/<name>`. Tests: NupJvmTest
  `picked` (the stand-in read through an opener, its DM_ROMFS and add-on link in the host's form, a lost file).

## Tools (Python: dm/tools/nup.py and its users)

- `dm/tools/nup.py`: reader. Checks a `.nup` per SPEC §6.1 (TOC SHA-256 before any TOC value is used, bounds, no overlapping
  extents but shared ones, sorted acyclic directories; unknown codec, kind, flags refused), lists packages, resolves selectors,
  and gives walk / list / stat / read and seekable streams. zstd: in memory up to 64 MiB (a read near the start decodes only that far), streamed above that, a temp file in
  `$DM_TEMP` only when a caller needs a descriptor for mmap. CLI: `packages`, `ls`, `cat`, `verify`.
- `dm/tools/romfs.py` (`Path`, `open`, `os`, `mmap` for paths inside images) is the access layer: a path with `.nup:` goes to
  a NUP view, so `shader_split.py`, `romfs_image.py` and `pack_dump.py` (scan, pack_version, pack_dlc) take `.nup` paths with
  no code of their own. `<file>.nup:` with an empty selector is the container root (folders `base`, `update/<v>`,
  `addon/<tid>`); a path naming a missing package is not found.
- zstd module: `compression.zstd` (Python 3.14: bananative-env on the Mac, the phone's CPython 3.14.6), else
  `backports.zstd`; imported at the first compressed file, so a raw-only `.nup` needs none.
- The rewriter reads plain files: `pack_android.py` copies a NUP module into the pack's `.nup-src/<module>/` for
  `patch_nso.py` and deletes it after (`rewriter_src`). `nso.py` and the other `REWRITER` files are unchanged, so the rewrite
  key is the same for a folder and a `.nup` of it, and packs made before this branch keep their modules.
- `pack.tsv` written for a `.nup` game: `romfs` = `<name>.nup:update/<version>/romfs` (or `:base/romfs`), and each `aoc`
  line's path = `<name>.nup:addon/<tid>/romfs`, relative to the folder that holds the `.nup`. The pack goes to
  `<title ID>-work/android-pack` next to the `.nup`, as next to a game folder.
- A `.nup` has no `.listing` files (SPEC §6.3), so its file count differs from a folder dump's (DKB update: 77,342 against
  80,273); the shader split's output is the same.
- `dm/tools/nup_pack.py`: a small clean-room writer, for test fixtures (a folder dump → `.nup`), not for users.
- Tests: `python -m unittest dm/tools/tests/test_nup.py` (bananative-env). On DKB, `pack_android.py` from the folder and from
  the `.nup` (`--in-process`, the phone's path) give byte-identical modules, tables and keys; `shader_split.py` gives the
  same package and tables (22,852 shaders).

## App (android/app)

- The extension is lower case: tools and host split at `.nup:`; the app refuses `.NUP` with "rename it to .nup".
- Library scans recognize a standalone update package (flag 1) as a playable game source when the `.nup` has no base package. <!-- PEANUTS: skyhong2002, PR #185 -->
- Add game asks "a folder" or "a .nup file" (system file picker, turned into its /storage path with All files access; a
  document with no such path, from Recent or Downloads, and every pick without All files access, is used where it is:
  [A .nup used where it is](#a-nup-used-where-it-is)). A picked folder holding `.nup` files (or dump subfolders) adds
  all of them (`PackFind.gamesIn`; a title without a profile in this APK is named in the summary). adb: `--es game <file.nup>`, or
  `--es add_game <file.nup or folder>` for Add game's own path. A `.nup`'s pack is looked for beside it and in `<title ID>-work/<any name>`
  of its folder and up to three folders above it (`PackFind`).
- `Nup.java` reads the superblock and TOC (SHA-256 checked, cached by path, size and mtime), `Zstd.java` is a pure-Java zstd
  frame decoder (RFC 8878, no dictionaries) for main.npdm, NSO build IDs and the rewrite key check: the launcher process
  loads no native code.
- GameActivity: `DM_ROMFS` = the game's own `.nup` + pack.tsv's selector + `/romfs` (only the selector is taken, so a
  renamed `.nup` still plays; a pack made from a folder falls back to `update/<pack version>` or `base`). `DM_AOC_DIR/<index>.nup`
  links to the game's own `.nup` when it holds that add-on, else to the `.nup` the aoc row names, else the game's own.
- Prepare on the phone (PackService) passes `<N>` (the `.nup`) to pack_android.py and `<N>:update/<v>/romfs`,
  `<N>:update/<v>/exefs/main` (`<N>:base/…` for version 0) to shader_split.py. It takes any of three layouts (`DumpLayout`): the base alone with its ExeFS and RomFS (a game whose build is its base), an update alone that carries the whole game, or both; a version's ExeFS and RomFS are its own, else the base's, and the version is the one whose modules are a profile build, found by build ID wherever it is. A `.nup` of another build is refused with what it holds and the build this app supports. DumpCheck checks the TOC hash,
  the version's main / main.npdm / RomFS, each module's build ID and the profile's `romfs_check` rows (`RomfsCheck`: the RomFS is that version's data).
- Readiness: a "Game files" row per game (a `.nup` must open and pass its TOC hash).
- Tests: `NupJvmTest` (javac + java, no Gradle runner yet; see its header): 293 checks on a synthetic `.nup`, 30 on the
  real DKB one.

## A plaintext NSP, read where it is

NSP Box (github.com/smarkyie/NSP-Box) writes a game or a DLC as an NSP of unsigned, unencrypted NCAs (a PFS0; no keys). The app reads one where it is, as it reads a
`.nup`, with no copy and no unpacking: its files are byte ranges of the NSP (the NCAs' sections are stored plain), so each reader makes the TOC of a NUP file from
the NSP and goes on as for a `.nup`. Names are the same with `.nsp` (`game.nsp:update/131072/romfs`). Not read: an encrypted (retail) NCA, a patch or delta
record, an NCA no record names; the refusal says which.

- Package of a game NSP: `update/<version>` (a base-less update, flag 1: the NSP is a whole snapshot of that version, the update already laid over the base) or
  `base` for version 0; of a DLC NSP: `addon/<title ID>`. Version and title ID come from the content meta record (CNMT), the program ID from `main.npdm`.
- **DLC and other versions are found by content, not by name or folder layout**: an NSP of the same game in the game's folder (a DLC whose ID is the game's + 0x1000 +
  an index of 1 to 2000, or a game snapshot of the same program ID) is one of its companions, whatever it is called (`Nup.companions`, `pack_dump.nup_scan`). Add game
  lists the newest game NSP of a folder only. `pack.tsv` rows name the file that holds each version and add-on (`other.nsp:update/<v>/romfs`); the host's
  `DM_AOC_DIR/<index>.nsp` links to the DLC's NSP. A picked file without All files access has no folder to look in: it is used alone.
- Readers: `dm/tools/nsp.py` (`nup_toc`; `nup.py` takes a file starting with `PFS0` as a synthetic NUP: no TOC hash, any alignment), `dm/host/nsp_toc.h` (the host:
  RomFS only), `Nsp.java` (the launcher: ExeFS and RomFS). NSP Box's own NCAs are checked by `nsp.py --verify` / `scripts/nsp_extract.py` (SHA-256 of each NCA against
  its name and record); the in-place readers check structure and bounds, not content hashes (a damaged file is the user's to notice, as a `.nup` read by the host).
- Tests: `dm/tools/tests/test_nsp.py` (a writer of the layout written from nsp.py's header, the Python view, `pack_dump.scan` with DLC and versions beside,
  `t_nup_dump` against the folder `nsp_extract.py` unpacks to, the launcher's `NspJvmTest`); NSP-Box's own writer's NSP was checked by hand against all three.

## Setting an icon

A `.nup` shows an icon, title and publisher on the game cards only if its package carries a meta block (the app reads it: `Nup.gameMeta`). Packs that
lack one can be given it in place, with no unpacking: `python3 scripts/nup_meta.py <file.nup> --icon image.png [--title T] [--version V] [--publisher P]`
(`--show` lists what a file holds). The icon is a JPEG or PNG, 256x256. The new block goes to the end of the file; only the package record, the TOC SHA-256 and
the superblock's file size are rewritten (a few KiB), and the records the block already had are kept. The old block stays as dead bytes, and setting what is
already there changes nothing. An error part way restores the file; a killed run's leftover bytes are cut off by the next run. For a copy on a phone, patch the Mac's copy, then write only its head (superblock and TOC) and the
appended tail into the phone's file (adb push, then `dd conv=notrunc`, the tail first).
Tests: `dm/tools/tests/test_nup_meta.py`.

## Test data

Tested with a `040074A01BF12000` dump (base, update 458752, add-on `040074a01bf13001`) as an official `.nup` and as a folder,
and a `0400C3F00006E000` 1.8.0 dump (base only) as a `.nup` written by `dm/tools/nup_pack.py` (2026-11-05, on the phone: both
reach their level from the `.nup` with no Prepare). Dump folders and test `.nup` files belong on the dump drive, not in the
repository; a `.nup` is a full-size copy of a dump, so mind the free space before writing one.
