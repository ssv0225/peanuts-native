# Generic NSO rewriter: Switch aarch64 module → an image that can execute natively on Apple systems.
# Usage: patch_nso.py <NSO file> <output dir> <module name> [--target apple|android]
# Rewrites (the Apple kernel modifies x18 and tpidr_el0; Horizon's thread area, svc and timers have no counterpart on Apple):
#   x18 read/write      → thread slot K18 (TSD, via tpidrro_el0; --target android: the block at [tpidr_el0 + 0x10], see "Targets")
#   mrs tpidr_el0       → read thread slot KTLS; msr tpidr_el0 → write KTLS
#   mrs tpidrro_el0     → read thread slot KTLR (Horizon ThreadLocalRegion pointer)
#   svc #n, mrs cntpct_el0 → host gate (gate address taken from thread slot KGATE; once in C, gates.tsv is looked up by return point)
#   sub sp, sp, xN      → xN rounded up to 16 first (Apple's kernel faults on a misaligned sp, Horizon does not; site_sp_align)
#   ldxr rt,[rn]; cbnz rt,<it>; stxr ws,rk,[rn]; cbnz ws,<it> with no dmb after it (a test-and-set lock acquire with no acquire ordering) → ldaxr (acquire_lock_sites; the games ran on the Switch's Cortex-A57 without the ordering, Apple cores need it)
#   Unity 2018's ThreadedStreamBuffer, in every module with the Unity 2018 version string and UnityGfxDeviceWorker: the plain ldr of one side's partner word after its stlr → ldar
#     (unity_tsb_sites, unity_tsb_on; any other module is left as it is; a profile's `rule unity_tsb` row only makes a module where nothing has the shape a [RED] line, or with a count one where fewer change)
#   a task ring of Batman: Arkham Knight's Unreal Engine 3 shape (items at [q], tail +0x18, head +0x1c, 16-bit indices), in a module where both its push and its pop are proven: dmb ishst / dmb ishld
#     in the place of a reload of the tail / the head (ue3_ring_sites; a profile's `rule ue3_task_ring <count>` row makes a module where fewer sites change a [RED] line)
#   Unreal Engine 3's GMalloc setup in main (the allocator's inlined constructor, 37 GB of pools) → b to its static guard's release, the host's allocator in the object (ue3_gmalloc_sites;
#     exactly one proven setup, or no change; a profile's `rule ue3_gmalloc` row makes a main where none is cut a [RED] line)
#   the completer of Trinity's per-frame rendezvous: dmb ish between its flag store and its load of the state word (trinity_completer_sites; exactly one such function in a module, or no change)
#   spin wait loops     → a copy whose back-edges pass a spin gate (the host yields there; a busy poll costs nothing on the Switch, see "Spin waits")
#   Registered cuts (CUTS of the patch files, restricted by NSO build ID, see "Registered patches"): before rewriting, the original bytes are asserted one by one and any mismatch aborts; results are listed in <name>.cuts.tsv
#   Function-matched cuts (MATCH_CUTS of the selected game's patches.py): unknown builds only, unique complete-function and direct-callee fingerprints, then original-byte assertions
#   Registered observation gates (OBS of the patch files, restricted by build ID): one instruction at the entry is replaced with "enter the host observation callback → execute the original instruction → jump back", so diagnostics modify zero code at runtime; listed in <name>.obs.tsv
# The key page only stores "actual key number × 8" at the end of the data segment, and patch code fetches thread slots indirectly through the key page: the loader may use any key number.
# Output: <name>.patched.bin (key page and patch area appended after the image at PATCH_OFF; when that would start beyond 112 MB the patch area sits before the base, see FAR; a text longer than a B reaches adds a second one after the image, see TWO), <name>.fixups.tsv (layout and key page index header), <name>.gates.tsv, <name>.sites.tsv, <name>.cuts.tsv, <name>.obs.tsv, <name>.changed.tsv (the text words whose instructions no longer run as the file has them)
import struct, re, sys, os, glob, shlex, types, importlib.util, multiprocessing, signal
from itertools import combinations
import capstone
if capstone.cs_version()[0] != 5:   # the rewriter uses Capstone 5's names (CS_ARCH_ARM64, ARM64_OP_*), which Capstone 6 renamed: see "Capstone API version" in docs/reference/rewriter.md
    sys.exit(f'[RED] Capstone {capstone.__version__} is unsupported; the rewriter requires Capstone 5.x. Run: {shlex.join([sys.executable, "-m", "pip", "install", "capstone>=5,<6"])}')
from capstone import *
from capstone.arm64 import ARM64_OP_IMM, ARM64_OP_MEM, ARM64_OP_REG
from array import array   # PEANUTS(upstream-candidate): spin_word and spin_rw_at (#120)
import nso, nso_asm
from nso_asm import *   # the instruction encoders (B, ADRP, LDRX, ...), shared with the per-build patch files

# The NSP script terminates a failed or cancelled rewrite with SIGTERM. Exit through the pool's context manager so it reaps the workers too.
signal.signal(signal.SIGTERM, lambda *_: sys.exit(143))
try: WORKERS = int(os.environ.get('DM_REWRITE_J') or os.cpu_count() or 1)
except ValueError: sys.exit('[RED] DM_REWRITE_J must be a positive integer')
if WORKERS < 1: sys.exit('[RED] DM_REWRITE_J must be a positive integer')

# Progress: "progress <done> 1000 <phase>" lines, the module's rewrite in thousandths, which pack_android.py --in-process (the phone's rewrite step) passes on to
# Prepare's bar. Each phase has a fixed share of the 1000 (PHASES: start, width), measured with one worker on large modules (docs/reference/packing.md
# "Prepare stays at 1 % while it rewrites the code"); a phase reports its own count inside its share. At most one line a second, plus each phase's start.
import time
# PEANUTS(upstream-candidate): measured again after dev 0.1.10's speed round (one worker, Super Mario Bros. Wonder's and Animal Crossing's main); before:
# load 30, x18 250, scan 80, functions 125, sites 15, spin 490, write 10. PEANUTS(upstream-candidate): and again with the spin wait search in C (spin_native); before:
# load 125, x18 23, scan 31, functions 207, sites 37, spin 555, write 22
PHASES = {'load': (0, 277), 'x18': (277, 45), 'scan': (322, 62), 'functions': (384, 437), 'sites': (821, 79), 'spin': (900, 51), 'write': (951, 49)}
_progress_at = [0.0, -1]
def progress(phase, done=0, total=1):
    start, width = PHASES[phase]
    v = start + width * min(done, total) // max(total, 1)
    now = time.monotonic()
    if v == _progress_at[1] or (done and now - _progress_at[0] < 1.0): return
    _progress_at[:] = [now, v]
    print(f'progress {v} 1000 {phase}', flush=True)
progress('load')

# Targets: where the rewritten code finds this thread's slots. apple (the default, the output as it always was): tpidrro_el0 is the pthread TSD array and a slot is
# tpidrro_el0 + key page entry (the key number × 8). android: Linux keeps tpidrro_el0 at 0 for arm64 tasks and tpidr_el0 is Bionic's thread pointer, whose TCB word 2
# (TLS_SLOT_APP, left to applications) holds the host's slot block (dm/host/plat/plat_android.c); a slot is [tpidr_el0 + 0x10] + key page entry (the slot's offset in the block).
# The android form is one instruction longer (ldr after the mrs); the loader refuses a module of the other target (fixups TARGET_ANDROID). android/PORTING.md "Thread slots"
ARGS = sys.argv[1:]
TARGET = 'apple'
if '--target' in ARGS:
    ti = ARGS.index('--target')
    if ti + 1 >= len(ARGS) or ARGS[ti + 1] not in ('apple', 'android'): sys.exit('[RED] --target takes apple or android')
    TARGET = ARGS[ti + 1]; del ARGS[ti:ti + 2]
# PEANUTS: --xmod <file> (scripts/pack_android.py, for a module of a build with code mods; "Cross-module branches" near the end of this file). Without it nothing below differs
XMOD = None
if '--xmod' in ARGS:
    xi = ARGS.index('--xmod')
    if xi + 1 >= len(ARGS): sys.exit('[RED] --xmod takes the layout file')
    XMOD = ARGS[xi + 1]; del ARGS[xi:xi + 2]
if len(ARGS) != 3: sys.exit('usage: patch_nso.py <NSO file> <output dir> <module name> [--target apple|android]')
src, outdir, NAME = ARGS
# An NSO, or an NRO (a module the game loads at run time with nn::ro, Super Smash Bros. Ultimate's fighter code), rewritten as an NSO of the same layout would be. nso.py checks the file
# against its header before anything is allocated (a damaged module stops here with a [RED] line)
MOD = nso.cli_read(src)
bss = MOD.bss
# Every jump between the patch area and the code is a B (±128 MB). A patch area appended after the image (with bss) cannot reach the code when it would start beyond 112 MB (leaving 16 MB for the patch area): Metroid Dread's main has about 1.8 GB of bss (the engine's static heap); Engage's main starts its patch area at about 103 MB and keeps it after the image.
# The patch area then sits FRONT bytes before the module base (PATCH_OFF is negative), and the output file holds only text + ro + data (FILE_IMAGE_LEN) followed by the patch area; the loader supplies zero pages for bss and the key page (IMAGE_SIZE is the whole image).
# The key page stays after bss (the patch area reaches it through ADRP, ±4 GB). Modules below the limit produce output byte-identical to before
NEAR_PATCH_OFF = ((((len(MOD.image) + bss + 0x3FFF) & ~0x3FFF) + 0x4000 + 0xFFFF) & ~0xFFFF)   # where an appended patch area would start (as in the else branch below)
FAR, FRONT = NEAR_PATCH_OFF > 0x7000000, 0x2000000
# A text segment that ends within 32 MB of the ±128 MB reach (Monster Hunter Rise: 125.3 MB of text) puts the patch area right before the base instead. Its stubs follow the sites in address
# order, so the last site's stub ends up about as far from it as the text is long. The first pass tries the gap that keeps every site in reach; when the patch area does not fit there
# (Monster Hunter Rise: 3.6 MB), the rewriter runs again with exactly the size it needs (DM_PATCH_FRONT, set only by that rerun) and B() checks every branch
BIG_TEXT = FAR and MOD.text_end + FRONT > 0x8000000 - 0x10000
# A text segment longer than the reach itself (EA SPORTS FC 27: 185.6 MB of text in main) leaves no gap before the base from which a B reaches its end, so the patch area is split in
# two (TWO): the front area before the base takes the sites below SPLIT, the back area right after the image (after bss, the key page and the frame step page, at BACK_OFF) takes
# the others. A site's stubs, and their branches back to it, stay in the area it belongs to; SPLIT keeps 1 MB of margin for a stub's exits past its site (a window's targets, a
# switch's cases). The front area starts at 16 MB; when its sites need more, the rewriter runs again with exactly that size (DM_PATCH_FRONT), and B() checks every branch
TWO = BIG_TEXT and MOD.text_end > 0x8000000 - 0x10000
if TWO: FRONT = int(os.environ.get('DM_PATCH_FRONT', '0'), 0) or 0x1000000
elif BIG_TEXT: FRONT = int(os.environ.get('DM_PATCH_FRONT', '0'), 0) or (0x8000000 - 0x10000 - MOD.text_end) & ~0xFFFF
SPLIT = 0x8000000 - FRONT - 0x100000 if TWO else None
IMG = MOD.image
ORIG_TEXT = bytes(IMG[:MOD.text_end])   # the text as the file has it, before any cut or site: <name>.changed.tsv compares against it
if not FAR: IMG.extend(bytes(bss))
TEXT_END = MOD.text_end
RO_OFF, DATA_OFF = MOD.segments[1][0], MOD.segments[2][0]
if FAR:
    FILE_IMAGE_LEN = (len(IMG) + 0x3FFF) & ~0x3FFF
    KEY_PAGE_OFF = (len(IMG) + bss + 0x3FFF) & ~0x3FFF
    IMAGE_SIZE, PATCH_OFF = KEY_PAGE_OFF + 0x4000, -FRONT
    BACK_OFF = (KEY_PAGE_OFF + 0x8000 + 0xFFFF) & ~0xFFFF if TWO else 0   # after the key page and the frame step page FRAME_STEP may take
else:
    KEY_PAGE_OFF = (len(IMG) + 0x3FFF) & ~0x3FFF
    IMG.extend(bytes(0x4000))
    PATCH_OFF = (len(IMG) + 0xFFFF) & ~0xFFFF
    IMAGE_SIZE = BACK_OFF = 0   # only the layout with the patch area before the base has them

# ---- Registered patches of particular builds, keyed by NSO build ID: dm/tools/sdk_patches.py (Nintendo SDK module builds, which several games can ship) and, for a game's own
# modules (its profile's builds), dm/games/<id>/patches.tsv (the tables as data rows, nso_match.py read_patch_table; dm/games/README.md) and dm/games/<id>/patches.py (code:
# a FRAME_STEP the step rows cannot express). The rewrite loads sdk_patches.py and the selected profile's (DM_GAME) own two files only, so a mistake in one game's file cannot change another game's rewrite
# (the rewrite key, scripts/pack_android.py rewrite_key, hashes the same files); a build ID claimed twice (in two files, for the same table) stops the rewrite.
# A file may define (patches.tsv: every table, with the same types; FRAME_STEP from its step_* rows):
#   CUTS = {build ID: [(offset, original bytes, new bytes, reason)]}: before rewriting, the original bytes are asserted one by one and any mismatch aborts (listed in <name>.cuts.tsv)
#   OBS = {build ID: [(offset, number, original instruction word, reason)]}: observation gates. Numbers match OBS_* in the host's hle.h; the original instruction must be position
#     independent (no PC-relative / branch / anything involving x18 or tpidr), asserted offline; when the host has no callback attached the gate block goes in and out once and returns
#   FRAME_STEP = {build ID: function(ctx)}: the frame step stubs of a main ("Frame step in whole vsyncs" below)
#   MATCH_CUTS = {module name: [nso_match rule, ...]}: fallback for modules without registered CUTS. Only the profile selected by DM_GAME participates; a derived profile uses
#     the repository's rules, an external-only provisional profile its own. Missing or ambiguous matches are reported and skipped; known builds retain their exact CUTS.
#     A rule of several functions applies whole or not at all. For such a module <name>.match.tsv lists the cuts of the profile's registered builds of it and each patch's result,
#     which the NSP script reports with the build (what an unregistered build lost)
#   sdk_patches.py's MATCH_CUTS are SDK-wide: every game's module of that name whose build has no CUTS, whatever the profile (a build that must keep Nintendo's code registers an
#     empty CUTS list). They are fixes of Nintendo's code that hold for any game on a platform with a small address space; a build without a reviewed implementation of one keeps
#     the original code, logged but not red (games without virtual address memory never reach it)
#   CAPABILITIES = {build ID: (name,...)}: verified main-build features exposed by fixups metadata to the launcher
#   VARIANT_CUTS = {variant: {build ID: [cuts as in CUTS]}}: an optional variant of the game (a native 4:3 mod: variant '43'), added to the build's CUTS only when
#     DM_PATCH_VARIANT names it. pack_android.py rewrites each module of a game.tsv `variant` row a second time with it into <pack>/<variant>/; the host loads
#     those modules from there with DM_PATCH_VARIANT=<variant> (loader.c), the launcher's Game settings › Aspect ratio
#   RULES = {rule name: reason}: the rewriter's rules the profile names, for every build of the game (patches.tsv `rule` rows; unity_tsb, Unity 2018's ThreadedStreamBuffer, runs on every Unity 2018 module anyway: the row asks for its [RED] check)
#   RULE_COUNTS = {rule name: count}: of a `rule <name> <count> <reason>` row, the loads the rule must change in the module it reaches; fewer give a [RED] line naming the shortfall (unity_tsb_red)
#   BINDING = [{what, now, goal, purpose, why[, blocked or kept][, checked]}]: not read here; each patch's binding now and the loosest it could have (dm/tools/docs_patches.py "Binding", docs/agents/game-patches.md)
PATCH_FILES = [os.path.join(os.path.dirname(os.path.abspath(__file__)), 'sdk_patches.py')]
# The selected profile: DM_GAME's folder name (pack_android.py, build_ipa_from_nsp.py and regress.py set it to the title ID). Without DM_GAME no game is selected and only
# sdk_patches.py is loaded (every caller that rewrites a game sets it; the rewriter's unit tests on made-up modules do not)
PATCH_GAME = os.path.basename(os.environ.get('DM_GAME', '').rstrip('/'))
PATCH_FILES += [p for f in ('patches.tsv', 'patches.py') for p in [os.path.join(os.path.dirname(os.path.abspath(__file__)), '../games', PATCH_GAME, f)] if PATCH_GAME and os.path.isfile(p)]
# Profiles outside the repository (DM_GAMES_DIR, folders separated by os.pathsep, which is ':' as in dm/games/game.py: the NSP script's provisional or derived profile of a game) may have
# a patches.tsv and patches.py of the selected profile too; they are loaded after the repository's, under the same rule (a build ID claimed twice stops the rewrite)
PATCH_FILES += [p for d in os.environ.get('DM_GAMES_DIR', '').split(os.pathsep) if d and PATCH_GAME for f in ('patches.tsv', 'patches.py') for p in [os.path.join(d, PATCH_GAME, f)] if os.path.isfile(p)]
patch_paths = {}
for path in PATCH_FILES: patch_paths.setdefault(os.path.realpath(path), path)   # repeated roots and symlinks name the same file, not competing build claims
PATCH_FILES = list(patch_paths.values())
def load_patches():
    tables, where = {'CUTS': {}, 'OBS': {}, 'FRAME_STEP': {}, 'MATCH_CUTS': {}, 'SDK_MATCH_CUTS': {}, 'CAPABILITIES': {}, 'VARIANT_CUTS': {}, 'RULES': {}, 'RULE_COUNTS': {}}, {}
    for n, path in enumerate(PATCH_FILES):
        if os.path.basename(path) == 'patches.tsv':   # data rows (nso_match.py read_patch_table: validated against the profile's game.tsv beside it)
            from nso_match import read_patch_table
            m = type('patch_table', (), read_patch_table(path))
        else:
            spec = importlib.util.spec_from_file_location(f'patches_{n}', path); m = importlib.util.module_from_spec(spec); spec.loader.exec_module(m)
        for kind, table in tables.items():
            if kind == 'SDK_MATCH_CUTS': continue
            if kind == 'MATCH_CUTS' and os.path.basename(path) == 'sdk_patches.py':   # SDK-wide
                tables['SDK_MATCH_CUTS'] = getattr(m, kind, {})
                continue
            if kind == 'MATCH_CUTS':
                profile = os.path.basename(os.path.dirname(path))
                roots = [os.path.join(os.path.dirname(os.path.abspath(__file__)), '../games')] + [d for d in os.environ.get('DM_GAMES_DIR', '').split(os.pathsep) if d]
                profile_dir = next((os.path.join(root, profile) for root in roots if os.path.isdir(os.path.join(root, profile))), None)
                if profile_dir and os.path.realpath(os.path.dirname(path)) != os.path.realpath(profile_dir): continue
                if getattr(m, kind, {}):   # repository rules win for derived profiles; otherwise use the first external root
                    assert profile not in table, f'{kind} of profile {profile} in both {where[kind, profile]} and {path}'
                    table[profile], where[kind, profile] = m.MATCH_CUTS, path
                continue
            if kind in ('RULES', 'RULE_COUNTS'):   # {rule name: reason} / {rule name: count} of the profile's `rule` rows (rewriter rules it names, not keyed by build: unity_tsb); named in two files, still one rule
                table.update(getattr(m, kind, {}))
                continue
            if kind == 'VARIANT_CUTS':   # {variant: {build ID: cuts}}
                for var, builds in getattr(m, kind, {}).items():
                    for bid, v in builds.items():
                        assert (var, bid) not in table, f'{kind} {var} of build {bid} in both {where[kind, var, bid]} and {path}'
                        table[var, bid], where[kind, var, bid] = v, path
                continue
            for bid, v in getattr(m, kind, {}).items():
                assert bid not in table, f'{kind} of build {bid} in both {where[kind, bid]} and {path}'
                table[bid], where[kind, bid] = v, path
    return tables, where
PATCHES, PATCH_WHERE = load_patches()
BUILD_ID = MOD.build_id[:0x10].hex()
# a main whose frame step reads the state page; step_* rows that never read it (nso_match.py frame_step_program reads_state) are stubs without a clock: no state page
FS_CLOCK = NAME == 'main' and BUILD_ID in PATCHES['FRAME_STEP'] and getattr(PATCHES['FRAME_STEP'][BUILD_ID], 'reads_state', True)
if not globals().get('FAR', True) and FS_CLOCK and KEY_PAGE_OFF + 0x8000 > PATCH_OFF:
    # PEANUTS(upstream-candidate): reserve the frame-step state page when KEY_PAGE_OFF lands 16K before a 64K boundary
    PATCH_OFF = (KEY_PAGE_OFF + 0x8000 + 0xFFFF) & ~0xFFFF
cuts = list(PATCHES['CUTS'].get(BUILD_ID, []))
VARIANT = os.environ.get('DM_PATCH_VARIANT', '')
if VARIANT:   # a game variant's cuts on top of the build's own (VARIANT_CUTS); a build without that variant is rewritten as it is
    vc = PATCHES['VARIANT_CUTS'].get((VARIANT, BUILD_ID))
    if vc is None: print(f'{NAME}: no {VARIANT} variant cuts for build {BUILD_ID}: rewritten without them')
    else:
        have = {c[0] for c in cuts}
        assert not have & {c[0] for c in vc}, f"variant {VARIANT} cuts overlap the build's own CUTS at {sorted(have & {c[0] for c in vc})}"
        cuts += vc; print(f'{NAME}: variant {VARIANT}: {len(vc)} cuts added')
if BUILD_ID not in PATCHES['CUTS']:
    from nso_match import resolve
    profile = os.path.basename(os.environ.get('DM_GAME', '').rstrip('/'))
    # the repository profile's build rows (a derived profile replaces them with its own version's): the builds of this module the game was brought up on, and what they had cut
    known, rows, own = [], [], set()
    try:
        if profile:
            with open(os.path.join(os.path.dirname(os.path.abspath(__file__)), '../games', profile, 'game.tsv'), encoding='utf-8') as f: rows = f.read().splitlines()
    except OSError: pass
    for row in rows:
        c = [x.strip() for x in row.split('\t')]
        if c[0] == 'build' and len(c) > 3:
            bid = dict(x.split('=', 1) for x in c[3:] if '=' in x).get(NAME)
            if bid: own.add(bid)
            if bid and bid != BUILD_ID and PATCHES['CUTS'].get(bid): known.append((bid, c[2], len(PATCHES['CUTS'][bid])))
    outcomes, sdk_outcomes = [], []
    cuts += resolve(IMG, TEXT_END, PATCHES['MATCH_CUTS'].get(profile, {}).get(NAME, []), outcomes=outcomes)
    cuts += resolve(IMG, TEXT_END, PATCHES['SDK_MATCH_CUTS'].get(NAME, []), outcomes=sdk_outcomes, red=False)
    if BUILD_ID not in own and (known or outcomes or sdk_outcomes):   # a build the game was brought up on lost nothing
        os.makedirs(outdir, exist_ok=True)
        with open(os.path.join(outdir, NAME + '.match.tsv'), 'w', encoding='utf-8', newline='\n') as f:
            f.write(f'# {NAME} {BUILD_ID}: not a registered build. registered: build ID, display version, cuts; patch (the game profile\'s) or sdk (SDK-wide): name, cut offsets or -, implementation or why not\n')
            for bid, disp, n in known: f.write(f'registered\t{bid}\t{disp}\t{n}\n')
            for kind, got in (('patch', outcomes), ('sdk', sdk_outcomes)):
                for name, offs, why in got: f.write(f'{kind}\t{name}\t{",".join(f"{o:#x}" for o in offs) if offs else "-"}\t{why}\n')
for off, ob, nb, why in cuts:
    ob, nb = bytes.fromhex(ob), bytes.fromhex(nb)
    assert len(ob) == len(nb) and IMG[off:off + len(ob)] == ob, f'cut original bytes mismatch {off:#x}: {bytes(IMG[off:off + len(ob)]).hex()}'
    IMG[off:off + len(nb)] = nb
# Key page indices are fixed; the key page content is written by the loader as "actual key number × 8".
KEYS = {'K18': 508, 'KTLS': 509, 'KTLR': 510, 'KGATE': 511}
KEY_INDEX = {k: i for i, k in enumerate(('K18', 'KTLS', 'KTLR', 'KGATE'))}

# ---- Unreal console variables in main (dm/tools/ue_cvar.py finds them by their registered names, without a build ID) ----
# The fixups table names each one's TAutoConsoleVariable (UE_CVAR:<name>); the host writes those the profile decides on (hle_fpslock.c, hle_uecvar.c)
import ue_cvar
UE_CVARS, ue_cvar_why = ue_cvar.find_all(bytes(IMG), TEXT_END, RO_OFF, DATA_OFF) if NAME == 'main' else ({}, [])
if UE_CVARS: print(f'{NAME}: Unreal console variables (ue_cvar.py): ' + ', '.join(f'{n} at {o:#x}' for n, o in UE_CVARS.items()))
for w in ue_cvar_why:
    if w.startswith('[RED] '): print(f'[RED] {NAME}: Unreal console variable {w[6:]}: the host cannot write it')

# ---- A target frame rate the game steps by (main: dm/tools/fps_target.py finds it by the code that reads and sets it, without a build ID) ----
# The fixups table names the global pointer and the field (FPS_TARGET_PTR, FPS_TARGET_FIELD); the host writes the profile's fps_target there (hle_fpslock.c)
import fps_target
FPS_TARGET_PTR, FPS_TARGET_FIELD, fps_target_why = fps_target.find(bytes(IMG), TEXT_END, RO_OFF, DATA_OFF) if NAME == 'main' else (None, None, '')
if FPS_TARGET_PTR is not None: print(f'{NAME}: {fps_target_why} (fps_target.py)')
elif fps_target_why.startswith('[RED] '): print(f'[RED] {NAME}: {fps_target_why[6:]}: the host cannot write it')

# ---- Unreal's FMallocBinned3 (any module: dm/tools/ue_malloc.py finds it by the engine's own name string, getter and vtable, without a build ID) ----
# Its constructor reserves 37 GB of address space for its pools. Its one call is cut, and observation gate OBS_UE_MALLOC goes on it (below), where x0 holds the object: the host gives
# the object its own allocator's vtable there (dm/host/hle_uemalloc.c), whose place and slot layout the fixups table names (UE_MALLOC_VT, UE_MALLOC_SLOT)
import ue_malloc
UE_CALLS, UE_VT, UE_SLOT, ue_why = ue_malloc.find(bytes(IMG), TEXT_END, RO_OFF, DATA_OFF)   # PEANUTS: every constructor call (#290)
UE_TLS = ue_malloc.tls_pair(bytes(IMG), TEXT_END, UE_CALLS) if UE_CALLS else None   # the thread-local allocator pair over the cut object (UE 5.8.1; hle_uemalloc.c)
UE_SELF = ue_malloc.self_stores(bytes(IMG), TEXT_END, UE_CALLS)   # GMalloc and the GOT slot of its fixed-location pointer, which the cut constructor would have set (UE 5.8.1)
if UE_CALLS:
    for call_off in UE_CALLS:
        cuts.append((call_off, bytes(IMG[call_off:call_off + 4]).hex(), struct.pack('<I', NOP).hex(), f'{ue_why}: the constructor call at {call_off:#x} → nop, gate OBS_UE_MALLOC on it (ue_malloc.py)'))
        struct.pack_into('<I', IMG, call_off, NOP)
    print(f'{NAME}: {ue_why}')
elif ue_why.startswith('[RED] '): print(f'[RED] {NAME}: {ue_why[6:]}: Unreal\'s own allocator runs')

# ---- Unreal Engine 3's GMalloc setup (main: ue3_gmalloc_sites finds it by its own code, without a build ID; rule ue3_gmalloc) ----
# Unreal Engine 3 with a backported binned allocator (Batman: Arkham Knight) makes its allocator once, under a static guard, in place in the bss, in the function behind GMalloc, which
# inlines the allocator's constructor: that reserves 1 GB for its tables and 37 GB for its pools (0x940000000), which a phone or an iPhone cannot give. There is no name to find
# (FMallocBinned3 above), so the setup is found by its code, each link proven or nothing is cut:
#   the guard's fast check  adrp xG; add (G); ldarb wK, [xG]; adrp xO; add (O, the object; or the object's pair first); tbz wK, #0, P   then F
#   its acquire          P: adrp x0; add (G); bl ACQ; adrp xO; add (O); cbz w0, F                                              then S, the construction
#   its release          R: adrp x0; add (G); bl REL; b F   (REL is not ACQ; the first such words after the 37 GB, which lies between S and R)
#   the construction     S: adrp xV; add (V); at most four words that neither jump, store nor write xV or xO; str xV, [xO]   (its first store: the vtable)
#   the 37 GB            movz xN, #0x4000, lsl #16; movk xN, #9, lsl #32, a bl within eight words
#   the vtable V         offset to top 0, exactly 25 slots of code (the next word 0), slot 0 the destructor (adrp; add of V; str to [x0]), slot 14 IsInternallyThreadSafe: mov w0, #1; ret
#                        and the slots the host replaces (QuantizeSize 3, Malloc 4, Realloc 5, Free 6, GetAllocationSize 20) five different functions, none a stub (ret, mov then ret) or a jump
#   F                    ldr xT, [xO]; adrp xA; str xO, [xA, #..] (GMalloc); ldr xT, [xT, #0x70] (slot 14); mov x0, xO; blr xT
# with xO one of x19-x28 (a call keeps it) and no direct branch to S. The cut is S → b R: past the construction and its __cxa_atexit destructor straight to the guard's
# release. F is the code every later call runs (the fast check falls through to it), and the cut reaches it with what the fast path has there: xO = O (set before the cbz, kept
# by the release call), the same sp and the same callee-saved registers (nothing between P and S writes them); a caller-saved register means nothing after the release call.
# The host puts its own allocator's vtable in the object before any guest code runs (dm/host/hle_uemalloc.c, layout UE3), from the fixups table (UE3_GMALLOC_OBJ, UE3_GMALLOC_VT,
# UE3_GMALLOC_CUT) or a profile's ue_malloc row; F then stores the object in GMalloc and asks slot 14 whether to wrap it in a thread-safe proxy, as on hardware. Exactly one setup
# in main is cut; two give a [RED] line and no cut, as does one beside an FMallocBinned3 (above). A profile's `rule ue3_gmalloc <count> <reason>` row makes a main where fewer
# are cut a [RED] line (ue3_gmalloc_red). Found in Batman: Arkham Knight 1.0.5's main at main+0x192ec14 (b main+0x192fea4), the cut its patches.tsv had until 2026-12-09
UE3_POOLS = (0xD2A80000, 0xF2C00120)   # movz xN, #0x4000, lsl #16; movk xN, #9, lsl #32 (| N): 0x940000000, the 37 GB UE3's allocator reserves for its pools
UE3_NSLOT = 25   # the slots of UE3's FMalloc vtable (dm/host/hle_uemalloc.c k_lay[UE3])
UE3_HOST_SLOTS = (3, 4, 5, 6, 20)   # QuantizeSize, Malloc, Realloc, Free, GetAllocationSize: the slots of the UE3 layout the host fills with its own functions (k_lay[UE3])
def ue3_gmalloc_sites(img, text_end, ro_off, data_off):
    """[(cut offset, b word, object, vtable, release)] of every UE3 GMalloc setup proven as the comment above says, by offset; the caller cuts only when there is exactly one"""
    from ue_malloc import adrp_page, is_adrp, relocated
    word = lambda a: struct.unpack_from('<I', img, a)[0] if 0 <= a and a + 4 <= text_end else None
    rel_ = []
    def q(a):   # the 64-bit value at a, its relative relocation applied
        if not rel_: rel_.append(relocated(img))
        return rel_[0].get(a, struct.unpack_from('<Q', img, a)[0]) if 0 <= a and a + 8 <= len(img) else None
    def addr(a, d):   # adrp xd at a and add xd, xd, #lo at a + 4: the address they make, else None
        w0, w1 = word(a), word(a + 4)
        if w0 is None or w1 is None or not is_adrp(w0, d) or w1 & 0xFFC003FF != 0x91000000 | d << 5 | d: return None
        return adrp_page(w0, a) + (w1 >> 10 & 0xFFF)
    def to(a, w, bits, shift):   # the target of the pc-relative branch w at a, its offset bits wide from bit shift
        d = w >> shift & (1 << bits) - 1
        return a + 4 * (d - ((d >> (bits - 1)) << bits))
    def bl_to(a):
        w = word(a); return to(a, w, 26, 0) if w is not None and w >> 26 == 0x25 else None
    def b_to(a):
        w = word(a); return to(a, w, 26, 0) if w is not None and w >> 26 == 0x05 else None
    targets_ = []
    def targeted(t):   # whether a direct branch or call of the text jumps to t (data in the text read as a branch can only refuse a site)
        if not targets_:
            out = set(); table = bytes(int(0x14 <= x <= 0x17 or 0x94 <= x <= 0x97 or x in (0x54, 0x34, 0x35, 0xB4, 0xB5, 0x36, 0x37, 0xB6, 0xB7)) for x in range(256))
            for k in re.finditer(b'\x01', bytes(img[3:text_end:4]).translate(table)):
                a = 4 * k.start(); w = word(a); b3 = w >> 24
                out.add(to(a, w, 26, 0) if b3 & 0x7C == 0x14 else to(a, w, 14, 5) if b3 & 0x7E == 0x36 else to(a, w, 19, 5))
            targets_.append(out)
        return t in targets_[0]
    from capstone import Cs, CS_ARCH_ARM64, CS_MODE_ARM, CS_GRP_JUMP, CS_GRP_CALL, CS_GRP_RET, CS_GRP_INT
    cs = Cs(CS_ARCH_ARM64, CS_MODE_ARM); cs.detail = True
    def plain(a, keep):   # the word at a neither jumps, calls, returns nor stores, and writes none of the registers keep (x numbers)
        i = next(cs.disasm(bytes(img[a:a + 4]), a), None)
        if i is None or any(i.group(g) for g in (CS_GRP_JUMP, CS_GRP_CALL, CS_GRP_RET, CS_GRP_INT)) or i.mnemonic.startswith(('st', 'cas', 'swp', 'ld', 'dc', 'b', 'msr', 'sys')): return False
        try: wr = {i.reg_name(r) for r in i.regs_access()[1]}
        except Exception: return False
        return not wr & {f'{p}{k}' for k in keep for p in 'xw'}
    def real(fn):   # the function at fn starts as a function of its own: not a stub that returns a constant, not a jump elsewhere
        w0, w1 = word(fn), word(fn + 4)
        if w0 is None or w0 == 0xD65F03C0 or w1 == 0xD65F03C0 and (w0 & 0x7F800000 == 0x52800000 or w0 & 0x7FE0FFE0 == 0x2A0003E0): return False   # ret; movz / mov wzr then ret
        i = next(cs.disasm(bytes(img[fn:fn + 4]), fn), None)
        return i is not None and i.mnemonic not in ('udf', 'brk', 'hlt') and not any(i.group(g) for g in (CS_GRP_JUMP, CS_GRP_CALL, CS_GRP_RET, CS_GRP_INT))
    def site(p):
        # the guard's release after the reservation: adrp x0, G; add x0, x0, #g; bl REL; b F (the first such words after it)
        r = next((a for a in range(p + 8, min(p + 0x10000, text_end - 16), 4) if addr(a, 0) is not None and bl_to(a + 8) is not None and b_to(a + 12) is not None), None)
        if r is None: return None
        g, rel_fn, f = addr(r, 0), bl_to(r + 8), b_to(r + 12)
        w = word(f - 4)   # tbz wK, #0, P: the guard's fast check falls through to F
        if w is None or w & 0xFFF80000 != 0x36000000: return None
        k, pa = w & 31, to(f - 4, w, 14, 5)
        ldarb = lambda a, n: word(a) is not None and word(a) & 0xFFFFFC00 == 0x08DFFC00 and word(a) >> 5 & 31 == n and word(a) & 31 == k
        for ga, la, oa in ((f - 24, f - 16, f - 12), (f - 16, f - 8, f - 24)):   # adrp xG; add; ldarb wK, [xG]; adrp xO; add; tbz, or the object's adrp and add first
            xg, xo = word(ga) & 31, word(oa) & 31
            if addr(ga, xg) == g and ldarb(la, xg) and addr(oa, xo) is not None: o = addr(oa, xo); break
        else: return None
        if not 19 <= xo <= 28 or xo in (xg, k): return None
        # the acquire: adrp x0, G; add x0, x0, #g; bl ACQ; adrp xO, O; add xO, xO, #o; cbz w0, F; the construction from S on
        acq, s = bl_to(pa + 8), pa + 24
        if addr(pa, 0) != g or acq is None or acq == rel_fn or addr(pa + 12, xo) != o or word(pa + 20) is None or word(pa + 20) & 0xFF00001F != 0x34000000 \
                or to(pa + 20, word(pa + 20), 19, 5) != f or not s < p < r or targeted(s): return None
        # the construction's first store: the vtable V into [xO] (adrp xV; add; at most four words that only compute; str xV, [xO])
        xv = word(s) & 31; v = addr(s, xv)
        if v is None or xv in (xo, 31): return None
        at = next((a for a in range(s + 8, s + 28, 4) if word(a) == 0xF9000000 | xo << 5 | xv), None)
        if at is None or not all(plain(a, (xv, xo)) for a in range(s + 8, at, 4)): return None
        # V: an address point with offset to top 0 and exactly UE3_NSLOT slots of code, slot 0 the destructor that stores V into [x0], slot 14 IsInternallyThreadSafe (mov w0, #1; ret)
        if v % 8 or o % 8 or v - 16 < ro_off or o < data_off or q(v - 16) != 0 or q(v + 8 * UE3_NSLOT) != 0: return None
        slots = [q(v + 8 * n) for n in range(UE3_NSLOT)]
        if not all(x and x % 4 == 0 and x < text_end for x in slots) or (word(slots[14]), word(slots[14] + 4)) != (0x52800020, 0xD65F03C0): return None
        if not any(addr(slots[0], d) == v and word(slots[0] + 8) == 0xF9000000 | d for d in range(31)): return None
        # the slots the host replaces (UE3_HOST_SLOTS: QuantizeSize, Malloc, Realloc, Free, GetAllocationSize) are the allocator's own functions: each its own, and none a stub
        # (ret, or mov w0 / x0, then ret: what the slots the host leaves hold), a branch or an undecodable word
        own = [slots[n] for n in UE3_HOST_SLOTS]
        if len(set(own)) != len(own) or not all(real(x) for x in own): return None
        # F: ldr xT, [xO]; adrp xA; str xO, [xA, #gm] (GMalloc); ldr xT, [xT, #0x70] (slot 14); mov x0, xO; blr xT
        t, a_ = word(f) & 31, word(f + 4) & 31
        if word(f) != 0xF9400000 | xo << 5 | t or not is_adrp(word(f + 4), a_) or word(f + 8) & 0xFFC003FF != 0xF9000000 | a_ << 5 | xo or len({t, a_, xo}) != 3 \
                or word(f + 12) != 0xF9400000 | 14 << 10 | t << 5 | t or word(f + 16) != 0xAA0003E0 | xo << 16 or word(f + 20) != 0xD63F0000 | t << 5: return None
        return s, 0x14000000 | (r - s) >> 2 & 0x3FFFFFF, o, v, r
    found = {}
    for n in range(31):
        needle = struct.pack('<II', UE3_POOLS[0] | n, UE3_POOLS[1] | n); p = img.find(needle, 0, text_end)
        while p >= 0:
            if p % 4 == 0 and any(bl_to(p + 8 + 4 * j) is not None for j in range(8)):   # the reservation: the size in xN, a call within eight words
                c = site(p)
                if c: found[c[0]] = c
            p = img.find(needle, p + 1, text_end)
    return sorted(found.values())
def ue3_gmalloc_red(changed, found, named, want=None):
    """What a [RED] line says for `found` setups proven and `changed` cut, when the profile names rule ue3_gmalloc (named) with its row's count (want); None when nothing is wrong"""
    if found > 1: return f'{found} GMalloc setups have the shape: none cut'
    if named and changed < (want or 1): return f'the profile asks for {want or 1} GMalloc setup cut, {changed} cut' if changed or found else 'no GMalloc setup has the shape it knows: none cut'
    return None
UE3_GMALLOC = None   # (object, vtable, cut) of the setup cut, for the fixups table
if NAME == 'main':
    g3 = ue3_gmalloc_sites(bytes(IMG), TEXT_END, RO_OFF, DATA_OFF) if re.search(rb'[\x00-\x1e]\x00\xa8\xd2[\x20-\x3e]\x01\xc0\xf2', bytes(IMG[:TEXT_END])) else []
    if len(g3) == 1 and not UE_CALLS:
        s3, w3, o3, v3, r3 = g3[0]
        cuts.append((s3, bytes(IMG[s3:s3 + 4]).hex(), struct.pack('<I', w3).hex(), f'UE3 GMalloc setup (rule ue3_gmalloc): the inlined allocator constructor at {s3:#x} → b {r3:#x} (the guard\'s release); object {o3:#x}, vtable {v3:#x}'))
        struct.pack_into('<I', IMG, s3, w3); UE3_GMALLOC = (o3, v3, s3)
        print(f'{NAME}: UE3 GMalloc setup (rule ue3_gmalloc): {s3:#x} → b {r3:#x}, the host allocator in the object at {o3:#x} (vtable {v3:#x})')
    red = ue3_gmalloc_red(1 if UE3_GMALLOC else 0, len(g3), 'ue3_gmalloc' in PATCHES['RULES'], PATCHES['RULE_COUNTS'].get('ue3_gmalloc'))
    if g3 and UE_CALLS: red = 'a GMalloc setup beside an FMallocBinned3: none cut'
    if red: print(f'[RED] {NAME}: rule ue3_gmalloc: {red}: Unreal\'s own allocator runs')

# ---- Unreal's engine address region (main: dm/tools/ue_region.py finds the store of its size right before nninitStartup reserves it, without a build ID) ----
# Observation gate OBS_UE_REGION goes on that store (below), the size register in the gate number's upper bits: the host gives the region what the alias region has room for there
# (dm/host/hle_svc.c "Unreal's engine region"), where the engine would ask for 62 GB (16 GB in Unreal Engine 4.18)
import ue_region
UE_REGION, UE_REGION_REG, UE_REGION_X1, ue_region_why = ue_region.find(bytes(IMG), TEXT_END, RO_OFF, DATA_OFF) if NAME == 'main' else (None, None, None, '')
if UE_REGION is not None: print(f'{NAME}: {ue_region_why}')
elif ue_region_why.startswith('[RED] '): print(f'[RED] {NAME}: {ue_region_why[6:]}: the engine asks for its whole default region')

# ---- sead's frame-rate controller (main: nso_code.sead_find finds its sdiv of 60 by the interval by the controller's own code, without a build ID) ----
# For a profile that opts in (game.tsv fps_decouple sead, read with the build rows: pack_android.py build_rows keys them), observation gate OBS_SEAD_RATE goes on that sdiv
# (below), its registers in the gate number's upper bits: the host makes the rate the measured one there (hle_fpslock.c sead_rate), so the game keeps its speed at any frame
# rate. Another game's main is searched too and the site logged, its code left as it is: whether a game steps its world by that rate is checked per game. A build's own OBS
# row for the gate (its patches.py) is taken instead of the search, after the same checks of the place
from nso_code import OBS_SEAD_RATE, sead_check, sead_find, sead_param
SEAD_RATE = SEAD_REGS = None
if NAME == 'main':
    def profile_rows(key):
        prof = os.path.basename(os.environ.get('DM_GAME', '').rstrip('/'))
        try:
            with open(os.path.join(os.path.dirname(os.path.abspath(__file__)), '../games', prof, 'game.tsv'), encoding='utf-8') as f:
                return [c[1:] for c in ([x.strip() for x in r.split('\t')] for r in f.read().splitlines()) if c[0] == key] if prof else []
        except OSError: return []
    sead_on = ['sead'] in profile_rows('fps_decouple')
    own = [(o, oid) for o, oid, _, _ in PATCHES['OBS'].get(BUILD_ID, []) if oid & 0xff == OBS_SEAD_RATE]
    for o, oid in own:
        regs, why = sead_check(bytes(IMG), TEXT_END, o)
        assert sead_on, f'{NAME} {BUILD_ID}: an OBS row for sead\'s frame-rate controller at {o:#x}, but the profile has no fps_decouple sead'
        assert regs and sead_param(regs) == oid >> 8, f'{NAME} {BUILD_ID}: the OBS row for sead\'s frame-rate controller at {o:#x}: {why or "its registers are not the site\'s"}'
        print(f'{NAME}: sead\'s frame-rate controller: 60 / interval at {o:#x} (the build\'s OBS row)')
    if not own:
        off, regs, sead_why = sead_find(bytes(IMG), TEXT_END)
        if sead_why.startswith('[RED] '): print(f'[RED] {NAME}: {sead_why[6:]}: the game\'s speed keeps following its present interval' if sead_on else f'{NAME}: {sead_why[6:]}')
        elif off is not None and sead_on: SEAD_RATE, SEAD_REGS = off, regs; print(f'{NAME}: {sead_why}')
        elif off is not None: print(f'{NAME}: sead rate site found at main+{off:#x}; not used: the profile has no fps_decouple sead')

md = Cs(CS_ARCH_ARM64, CS_MODE_ARM); md.detail = True
patch = bytearray(); fix = []; gates = []; stats = {}
patch_front, patch_back, PATCH_BASE = patch, bytearray(), PATCH_OFF   # the area emit() writes into and its offset: the front one unless TWO puts a site in the back one
def use_area(a):
    """Emit what follows into the patch area that reaches the code at offset a (TWO: the back area from SPLIT on)"""
    global patch, PATCH_BASE
    patch, PATCH_BASE = (patch_back, BACK_OFF) if TWO and a >= SPLIT else (patch_front, PATCH_OFF)
def stat(k): stats[k] = stats.get(k, 0) + 1
def here(): return PATCH_BASE + len(patch)
def emit(w, kind=None):
    if kind: fix.append((len(patch), kind))
    patch.extend(struct.pack('<I', w & 0xFFFFFFFF))

def emit_key_addr(reg, kind):
    fix.append((len(patch), kind)); emit(ADRP(reg, here(), KEY_PAGE_OFF)); emit(LDRX(reg, reg, KEY_INDEX[kind]))

def emit_tp(reg):
    """reg = this thread's slot base (Targets above): mrs tpidrro_el0, or on android mrs tpidr_el0; ldr reg,[reg,#0x10]"""
    if TARGET == 'android': emit(MRS_TPIDR(reg)); emit(LDRX(reg, reg, 2))
    else: emit(MRS_TPIDRRO(reg))

def emit_slot_addr(base, key_reg, kind):
    emit_key_addr(key_reg, kind); emit(ADDR(base, base, key_reg))

# ---- Encoders: dm/tools/nso_asm.py (imported above) ----

def dis(w, addr):
    l = list(md.disasm(struct.pack('<I', w), addr)); assert len(l) == 1, hex(w)
    return l[0]
def regset(ins):
    r, w = ins.regs_access()
    return {ins.reg_name(x) for x in r}, {ins.reg_name(x) for x in w}
def num(name):
    m = re.fullmatch(r'[xw](\d+)', name or ''); return int(m.group(1)) if m else None
def has18(ins): return re.search(r'\b[xw]18\b', ins.op_str) is not None
def regs_in(ins):
    s = {int(n) for n in re.findall(r'\b[xw](\d+)\b', ins.op_str)}
    try:
        rd, wr = regset(ins); s |= {num(n) for n in rd | wr} - {None}
    except Exception: pass
    return s
def pick(avoid, n=2):
    out = [r for r in range(0, 16) if r not in avoid and r != 18][:n]; assert len(out) == n; return out

def subst(ins, S):
    """x18/w18 → xS/wS: only the 4 register field positions are changed, verified against the disassembly text."""
    w = struct.unpack('<I', ins.bytes)[0]
    want = re.sub(r'\b([xw])18\b', lambda m: f'{m.group(1)}{S}', ins.op_str)
    pos = [p for p in (0, 5, 10, 16) if (w >> p) & 31 == 18]
    for k in range(len(pos), 0, -1):
        for c in combinations(pos, k):
            nw = w
            for p in c: nw = (nw & ~(31 << p)) | (S << p)
            try: dd = dis(nw, ins.address)
            except AssertionError: continue
            if dd.mnemonic == ins.mnemonic and dd.op_str == want: return nw
    raise RuntimeError(f'subst fail {ins.address:x} {ins.mnemonic} {ins.op_str}')

# ---- Rewrite blocks of each kind ----
def sp_delta(ins):
    """The amount an instruction writes back to sp (pre-index [sp, #i]! / post-index [sp], #i); returns 0 if sp is not written back."""
    m = re.search(r'\[sp, #(-?(?:0x)?[0-9a-f]+)\]!', ins.op_str)
    if m: return int(m.group(1), 0)
    m = re.search(r'\[sp\], #(-?(?:0x)?[0-9a-f]+)$', ins.op_str)
    if m: return int(m.group(1), 0)
    assert not re.match(r'(sp|wsp),', ins.op_str), f'writes sp: {ins.address:x} {ins.op_str}'
    return 0

def site_plain(ins):
    S, T = pick(regs_in(ins))
    dlt = sp_delta(ins)
    save = -16 if dlt == 0 else -112          # Instructions that modify sp write below sp, so the scratch save is placed deep in the reserved area
    assert dlt == 0 or dlt >= -96, f'sp delta {dlt} at {ins.address:x}'
    start = here()
    emit(STP(S, T, 31, save)); emit_tp(T); emit_slot_addr(T, S, 'K18'); emit(LDRX(S, T))
    emit(subst(ins, S))
    emit(STRX(S, T))                 # Always write back: capstone can miss reporting a write (the adds w18 instance)
    emit(LDP(S, T, 31, save - dlt)); emit(B(here(), ins.address + 4))
    return start

def select_x18(ins):
    """A CSEL with one guest x18 source and a normal register destination (nxnative upstream 0b5fd602, issue #2623)."""
    word = struct.unpack('<I', ins.bytes)[0]
    rd, rn, rm, cond = word & 31, (word >> 5) & 31, (word >> 16) & 31, (word >> 12) & 15
    if word & 0x7FE00C00 != 0x1A800000 or rd in (18, 31) or (rn == 18) == (rm == 18) or cond >= 14: return None
    return rd, (rm if rn == 18 else rn), (cond ^ (rn == 18)), bool(word >> 31)


# Only these instructions can carry a proof of a dead register across them. The first operand of a writer is a full xN/wN definition unless the instruction
# also reads it (including as an address register). A wN definition zeros the high half of xN. Stores, compares and NOP can never end a register's lifetime.
SELECT_WRITES = set('adr adrp add adds and ands asr bic csel eor ldr ldrb ldrh ldrsb ldrsh ldrsw ldur lsl lsr mov movn movz mul orn orr sbfx sub subs ubfx'.split())
SELECT_READS = {'cmp', 'cmn', 'tst', 'nop', 'str', 'strb', 'strh', 'stur', 'sturb', 'sturh'}


def select_scratch(at, by_address, function_end, rd):
    """One dead AAPCS64 temporary for a select, or None. The old value must be overwritten before a read on every path, or reach a normal return
    inside the same unwind function. Keep x0-x8, callee-saved registers and LR out of the search. Calls, unknown instructions, outgoing branches and
    an exhausted search budget give no proof."""
    budget = 64

    def dead_after(pc, pending):
        nonlocal budget
        if not pending or budget == 0 or pc >= function_end or (ins := by_address.get(pc)) is None: return set()
        budget -= 1
        m = ins.mnemonic
        if m == 'ret' and not ins.op_str: return pending
        if m == 'b': return dead_after(ins.operands[-1].imm, pending)
        if m.startswith('b.') or m in ('cbz', 'cbnz', 'tbz', 'tbnz'):
            pending = pending - regs_in(ins)
            return dead_after(pc + 4, pending) & dead_after(ins.operands[-1].imm, pending)
        if m not in SELECT_WRITES and m not in SELECT_READS: return set()
        dead = set()
        if m in SELECT_WRITES and not ins.writeback:
            dst, _, sources = ins.op_str.partition(',')
            dst_n = num(dst)
            if dst_n in pending:
                reads, _ = regset(ins)
                if not any(num(name) == dst_n for name in reads | set(re.findall(r'\b[xw]\d+\b', sources))):
                    dead.add(dst_n)
        return dead | dead_after(pc + 4, pending - regs_in(ins))

    return min(dead_after(at + 4, set(range(9, 18)) - {rd}), default=None)


def MOVX(rd, rm): return 0xAA0003E0 | (rm << 16) | rd   # mov xd, xm (and 0x7FFFFFFF: mov wd, wm)


def site_select(ins, args, temp):
    """Split CSEL on its original flags. Only the arm selecting x18 needs the key page. In that arm the destination's old value is dead, so the
    destination and one dead temporary can load K18 without touching the guest stack: Sunshine's pitch resampler frees sp while its phase table is
    live below it, and a scratch save at [sp-16, sp) overwrote the last phase entries (nxnative issue #2623, upstream 0b5fd602)."""
    rd, other, other_cond, wide = args
    start, skip = here(), len(patch)
    emit(NOP)  # filled with the conditional branch once the other arm's address is known
    emit_tp(temp); emit_slot_addr(temp, rd, 'K18')
    emit(LDRX(rd, temp) if wide else 0xB9400000 | (temp << 5) | rd)  # ldr wD,[xT] zero-extends the result
    emit(B(here(), ins.address + 4))
    struct.pack_into('<I', patch, skip, BEQ(start, here()) | other_cond)
    if not wide or rd != other: emit(MOVX(rd, other) if wide else MOVX(rd, other) & 0x7FFFFFFF)
    emit(B(here(), ins.address + 4))
    return start


def site_sp(ins):
    """Destination is sp and a source is x18 (Engage's alloca: mov x18, sp; sub x18, x18, x0; mov sp, x18). site_plain saves its scratch relative to the old sp and would restore it relative to the new one:
    copy the old sp into T first, and after the instruction restore S / T relative to T (without writeback, ldp may use the base register as a destination). x18 is not written, so the slot is not written back"""
    S, T = pick(regs_in(ins))
    start = here()
    emit(STP(S, T, 31, -16)); emit_tp(T); emit_slot_addr(T, S, 'K18'); emit(LDRX(S, T))
    emit(ADDI(T, 31, 0))             # mov T, sp (in add immediate, 31 is sp)
    emit(subst(ins, S))
    emit(LDP(S, T, T, -16)); emit(B(here(), ins.address + 4))
    return start

def site_sp_align(ins, n):
    """sub sp, sp, xN (no shift): Horizon leaves stack alignment checking off for user code, Apple's kernel does not, so an sp that is not 16-byte aligned faults (SIGBUS) at the next sp-based access.
    Paper Mario: The Thousand-Year Door's script call bridges (main+0x17c140 and five more beside it, hand-written) reserve the callee's stack arguments as their sizes add up (4 for one int)
    and give the area back with add sp, sp, xN: the callee's first stp faulted. xN is rounded up to 16 first, which the add then gives back too. Compiled code keeps such sizes 16-aligned, so
    there it changes nothing; of the 22 games' modules on hand only Paper Mario's main has the form"""
    start = here()
    emit(ADDI(n, n, 15)); emit(0x927CEC00 | n << 5 | n)   # add xN, xN, #15; and xN, xN, #~15
    emit(struct.unpack('<I', ins.bytes)[0]); emit(B(here(), ins.address + 4))
    return start

def site_cond(ins):
    w = struct.unpack('<I', ins.bytes)[0]
    S, T = pick(regs_in(ins))
    tgt = ins.operands[-1].imm
    start = here()
    emit(STP(S, T, 31, -16)); emit_tp(T); emit_slot_addr(T, S, 'K18'); emit(LDRX(S, T))
    m = ins.mnemonic
    taken = here() + 4 * 3
    off = (taken - here()) >> 2
    nw = ((w & 0xFF000000) | ((off & 0x7FFFF) << 5) | S) if m in ('cbz', 'cbnz') else ((w & 0xFFF80000) | ((off & 0x3FFF) << 5) | S)
    pc = here(); emit(nw)
    dd = dis(nw, pc); assert dd.mnemonic == m and dd.operands[-1].imm == taken
    emit(LDP(S, T, 31, -16)); emit(B(here(), ins.address + 4))
    assert here() == taken
    emit(LDP(S, T, 31, -16)); emit(B(here(), tgt))
    return start

def site_pcrel(ins):
    tgt = ins.operands[1].imm
    S, T = pick(set())
    start = here()
    emit(STP(S, T, 31, -16)); emit_tp(T); emit_slot_addr(T, S, 'K18')   # S first serves as a temporary for the key page offset; the next instruction then loads the target value
    pc = here(); emit(ADRP(S, pc, tgt))
    if ins.mnemonic == 'adr': emit(ADDI(S, S, tgt & 0xFFF))
    emit(STRX(S, T))
    emit(LDP(S, T, 31, -16)); emit(B(here(), ins.address + 4))
    return start

def site_br(ins, base, count):
    """Jump table br x18: target = base + 4i. Stash x16 in the red zone → equally spaced landing pads → restore x16 → original target."""
    start = here()
    emit(STUR(16, 31, -16)); emit(STUR(17, 31, -24))   # x16 / x17 are temporary registers that can stay live within a function; save them to the red zone before borrowing
    emit_tp(16); emit_slot_addr(16, 17, 'K18'); emit(LDRX(16, 16)); emit(LDUR(17, 31, -24))
    padbase = start + 4 * 24
    delta = padbase - base
    op = ADDI if delta >= 0 else SUBI; dl = abs(delta)
    ops = []; hi, lo = dl >> 12, dl & 0xFFF
    while hi: h = min(hi, 0xFFF); ops.append(op(16, 16, h, 1)); hi -= h
    if lo: ops.append(op(16, 16, lo, 0))
    assert len(ops) <= 12
    for o in ops: emit(o)
    emit(BR(16))
    while here() < padbase: emit(NOP)
    tails = padbase + 4 * count
    for i in range(count): emit(B(here(), tails + 8 * i))
    for i in range(count):
        emit(0xF85F0000 | (31 << 5) | 16)      # ldur x16,[sp,#-16]
        emit(B(here(), base + 4 * i))
    return start

def site_br_tab(ins, targets):
    """Offset-table br x18 (ldrsw x18,[xB,x18,lsl #2]; add x18,x18,xB): target = table base + signed entry; the table is constant, so all targets are read at rewrite time.
    x16 = guest x18, compared with each target in turn (adrp + add put the target address in x17); on a match restore x16 / x17 and jump to the original target; no match → brk (the original bounds check already stops out-of-range indices)"""
    start = here()
    emit(STUR(16, 31, -16)); emit(STUR(17, 31, -24))   # as in site_br: save x16 / x17 to the red zone before borrowing
    emit_tp(16); emit_slot_addr(16, 17, 'K18'); emit(LDRX(16, 16))
    uniq = sorted(set(targets))
    pads = here() + 4 * (4 * len(uniq) + 1)
    for k, t in enumerate(uniq):
        emit(ADRP(17, here(), t)); emit(ADDI(17, 17, t & 0xFFF)); emit(CMPR(16, 17)); emit(BEQ(here(), pads + 12 * k))
    emit(BRK(0x18))
    for t in uniq:
        emit(LDUR(16, 31, -16)); emit(LDUR(17, 31, -24)); emit(B(here(), t))
    return start

def site_blr(ins):
    """blr x18 (Engage main+0x9ff324): x16 = guest x18, x30 = the instruction after the original blr, br x16. At a call site x16 / x17 are intra-procedure-call temporaries under the calling convention, so they need no saving;
    the return address is the original one, so the callee returns straight there (IL2CPP's C++ exceptions look up unwind tables by return address and must not stop in the patch area)"""
    start = here()
    emit_tp(16); emit_slot_addr(16, 17, 'K18'); emit(LDRX(16, 16))
    ret = ins.address + 4
    emit(ADRP(30, here(), ret)); emit(ADDI(30, 30, ret & 0xFFF)); emit(BR(16))
    return start

def site_br_call(ins):
    """br x18 as an indirect tail call (tail_call): x16 = guest x18, br x16. As at site_blr, x16 / x17 are intra-procedure-call temporaries at a call, and x30 keeps the caller's return address"""
    start = here()
    emit_tp(16); emit_slot_addr(16, 17, 'K18'); emit(LDRX(16, 16)); emit(BR(16))
    return start

def site_sysreg_x18(ins, source, dest):
    """PEANUTS: move between virtual slots when an MRS/MSR names guest x18."""
    value, addr, key = 16, 17, 15
    start = here()
    emit(STP(value, addr, 31, -16)); emit(STUR(key, 31, -24))
    emit_tp(addr); emit_slot_addr(addr, key, source); emit(LDRX(value, addr))
    emit_tp(addr); emit_slot_addr(addr, key, dest); emit(STRX(value, addr))
    emit(LDUR(key, 31, -24)); emit(LDP(value, addr, 31, -16))
    emit(B(here(), ins.address + 4))
    return start

def site_sysreg_read(ins, kind):
    """mrs xN, tpidr_el0 / tpidrro_el0 → xN = thread slot value."""
    N = ins.bytes[0] & 31
    if N == 18: return site_sysreg_x18(ins, kind, 'K18')   # PEANUTS: live x18 is reserved by the host
    tmp = 16 if N != 16 else 17
    start = here()
    emit(STUR(tmp, 31, -16)); emit_tp(N); emit_slot_addr(N, tmp, kind); emit(LDRX(N, N)); emit(LDUR(tmp, 31, -16))   # tmp is saved by borrowing the red zone
    emit(B(here(), ins.address + 4))
    return start

def site_tpidr_write(ins):
    N = struct.unpack('<I', ins.bytes)[0] & 31
    if N == 18: return site_sysreg_x18(ins, 'K18', 'KTLS')   # PEANUTS: read the guest slot, not the live host register
    (T,) = pick({N}, 1)
    start = here()
    emit(0xF81F0000 | (31 << 5) | T)           # stur xT,[sp,#-16]
    tmp = next(x for x in (16, 17) if x not in (N, T))
    emit(STUR(tmp, 31, -24)); emit_tp(T); emit_slot_addr(T, tmp, 'KTLS'); emit(STRX(N, T)); emit(LDUR(tmp, 31, -24))
    emit(0xF85F0000 | (31 << 5) | T)           # ldur xT,[sp,#-16]
    emit(B(here(), ins.address + 4))
    return start

def emit_gate_call():
    """Common section of a gate block (right after stp x29,x30,[sp,#-16]! and before blr x30): x30 = the gate address in thread slot KGATE.
        Fetching the slot through the key page needs a second register to be borrowed; x29 is borrowed and then immediately restored from the stack: the x29 saved by _dm_gate must be
        the guest's original value, since the crash backtrace walks the x29 chain."""
    emit_tp(30); emit_slot_addr(30, 29, 'KGATE'); emit(LDRX(30, 30)); emit(LDRX(29, 31))

def emit_registered_gate(kind, arg, off):
    """Call the host and continue in this stub. gates.tsv keys the call by the address of its ldp."""
    emit(STP_PRE(29, 30, 31, -16))
    emit_gate_call()
    emit(BLR(30))
    ret = here()
    emit(LDP_POST(29, 30, 31, 16))
    gates.append((ret, kind, arg, off))

def site_gate(ins, kind, arg):
    """svc / mrs cntpct_el0 → host gate. The gate address is taken from thread slot KGATE."""
    start = here()
    emit_registered_gate(kind, arg, ins.address)
    emit(B(here(), ins.address + 4))
    return start

def site_obs(off, oid, word):
    """Observation gate: original entry instruction → enter the host gate (arg = observation number) → restore x29/x30 → execute the original instruction → jump back to off+4.
        The first half of the gate block is word-for-word isomorphic with site_gate; dm_gate saves x0–x28 and the flags in its frame and restores them, so a register keeps its value unless the callback writes it
        (OBS_STDALLOC_INIT's x2, OBS_UE_REGION's size). Any instruction that can be relocated takes one"""
    ins = dis(word, off)
    assert ins.mnemonic not in ('adr', 'adrp', 'b', 'bl', 'br', 'blr', 'ret', 'cbz', 'cbnz', 'tbz', 'tbnz') and not ins.mnemonic.startswith('b.') \
        and not (ins.mnemonic.startswith('ldr') and '[' not in ins.op_str) and not has18(ins), f'observation gate original instruction cannot be relocated {off:#x} {ins.mnemonic} {ins.op_str}'
    start = here()
    emit(STP_PRE(29, 30, 31, -16))
    emit_gate_call()
    emit(BLR(30))
    ret = here()
    emit(LDP_POST(29, 30, 31, 16))
    emit(word)
    emit(B(here(), off + 4))
    gates.append((ret, 'obs', oid, off))
    return start

# ---- Exclusive windows ----
EXCL_LD = ('ldxr', 'ldaxr', 'ldxp', 'ldaxp', 'ldxrb', 'ldaxrb', 'ldxrh', 'ldaxrh')
EXCL_ST = ('stxr', 'stlxr', 'stxp', 'stlxp', 'stxrb', 'stlxrb', 'stxrh', 'stlxrh')
def find_windows(insl):
    out = []
    for i, ins in enumerate(insl):
        if ins.mnemonic not in EXCL_LD: continue
        j = i
        while j < len(insl) and insl[j].mnemonic not in EXCL_ST: j += 1
        if j >= len(insl) or j - i >= 16: continue
        # Another exclusive load before the store: this one has no store of its own (a retry block, see retry_block); spanning both would merge two sequences
        # (Tears of the Kingdom main+0x5a4674: ldxr w18; cmp; b.eq <stxr of 0x5a427c>; ...; 0x5a469c: ldxr w13; and; stxr; cbnz, a loop other code branches to)
        if any(x.mnemonic in EXCL_LD for x in insl[i + 1:j]): continue
        if j + 1 < len(insl) and insl[j + 1].mnemonic in ('cbz', 'cbnz'): j += 1
        seg = insl[i:j + 1]
        if any(has18(x) for x in seg): out.append(seg)
    return out

def window_adrp(x, S, pc):
    """An adrp inside a window, copied to pc: the same page from the copy's address (x18 as its stand-in S). Pikmin 4 1.1.1 main+0x43da140 (Unreal Engine 4.26.2): ldaxr x9,[x9]; cmp; b.ne;
    adrp x10 + add x10 (the same address again for the store); mov x18,x26; stlxr w9,x8,[x10]; …; cbnz w9"""
    rd = num(x.reg_name(x.operands[0].reg))
    return ADRP(S if rd == 18 else rd, pc, x.operands[1].imm)

def site_window(seg):
    used = set()
    for x in seg: used |= regs_in(x)
    S, T = pick(used)
    lo, hi = seg[0].address, seg[-1].address + 4
    start = here()
    emit(STP(S, T, 31, -16)); emit_tp(T); emit_slot_addr(T, S, 'K18'); emit(LDRX(S, T))
    copy0 = here(); n = len(seg)
    # Exit stubs: the first stub right after the window must be the fall-through one (after the last window instruction, hi); targets of branches leaving the window come after it.
    # Previously the fall-through stub came last: as soon as a window contains a conditional branch out (e.g. ldxr; cmp; b.ne out; stxr; cbnz), a successful stxr fell into the
    # first branch-out stub, i.e. took the "compare not equal" path (SMBW main 0x81c40: the enqueue retried forever, the tail index filled up without storing a single task, and the job system hung). D2R's windows had no branch out, so it never hit this.
    exits = copy0 + 4 * n + 16
    ex_targets = []; words = []
    branches = ('b', 'cbz', 'cbnz', 'tbz', 'tbnz')  # PEANUTS(upstream-candidate): in-window branches and clrex exits
    for k, x in enumerate(seg):
        w = struct.unpack('<I', x.bytes)[0]
        if has18(x): w = subst(x, S)
        m = x.mnemonic
        if m in branches or m.startswith('b.'):  # PEANUTS (PR #164)
            tgt = x.operands[-1].imm
            if lo <= tgt < hi: newt = copy0 + (tgt - lo)
            else: ex_targets.append(tgt); newt = exits + 16 * (len(ex_targets) - 1)
            pc = copy0 + 4 * k; off = (newt - pc) >> 2
            if m == 'b':
                # PEANUTS(upstream-candidate): an exit from the load/store span must execute clrex, not jump past it.
                assert lo <= tgt < hi or (k and seg[k - 1].mnemonic == 'clrex' and not any(
                    y.operands[-1].imm == x.address for y in seg if y.mnemonic in branches or y.mnemonic.startswith('b.'))), hex(x.address)
                w = B(pc, newt)
            elif m in ('tbz', 'tbnz'): w = (w & 0xFFF8001F) | ((off & 0x3FFF) << 5)
            else: w = (w & 0xFF00001F) | ((off & 0x7FFFF) << 5)
            dd = dis(w, pc); assert dd.operands[-1].imm == newt and dd.mnemonic == m
        elif m == 'adrp': w = window_adrp(x, S, copy0 + 4 * k)
        else:
            assert m not in ('adr', 'bl', 'br', 'blr', 'ret') and not (m == 'ldr' and '[' not in x.op_str), hex(x.address)  # PEANUTS (PR #164)
        words.append(w)
    for w in words: emit(w)
    for t in [hi] + ex_targets:   # fall-through first
        emit(STRX(S, T)); emit(LDP(S, T, 31, -16)); emit(B(here(), t)); emit(NOP)
    return start, lo, hi

def retry_block(insl, k, wseg):
    """The branch insl[k] lands in the middle of window wseg. Accepted only when it ends an out-of-line retry block that re-enters the window at its store-exclusive:
    an exclusive load, then instructions that do not branch, then this branch. Tears of the Kingdom main+0x18598: ldxr w17,[x10]; cmp w15,w17; b.eq 0x181fc,
    where 0x181fc is the stxr w17,w18,[x10] of the window 0x181ec..0x18200, whose failed stxr branches back to 0x18598 (same shape at 0x185e8 → 0x18244).
    Returns (the retry block, the window from that store on), or None"""
    t = insl[k].operands[-1].imm
    tail = [y for y in wseg if y.address >= t]
    if not tail or tail[0].mnemonic not in EXCL_ST: return None
    for p in range(k - 1, max(-1, k - 8), -1):
        q = insl[p]
        if q.mnemonic in EXCL_LD: return insl[p:k + 1], tail
        if q.mnemonic in ('b', 'bl', 'br', 'blr', 'ret', 'cbz', 'cbnz', 'tbz', 'tbnz') or q.mnemonic.startswith('b.') or q.mnemonic in EXCL_ST: return None
    return None

def site_retry_window(parts):
    """A retry block (see retry_block) gets a patch copy of its own: it cannot jump into the window's copy, because the x18 stand-in would have to be loaded
    between its exclusive load and the store. parts = [(retry block, its fall-through), (window from the store on, the window's fall-through)] are copied one
    after the other under one prologue, each followed by its fall-through stub; branches to any copied instruction (between the parts, and the failed store's
    branch back to the retry block's head) stay inside the copy, every other target leaves through an exit stub as in site_window"""
    used = set()
    for seg, _ in parts:
        for x in seg: used |= regs_in(x)
    S, T = pick(used)
    start = here()
    emit(STP(S, T, 31, -16)); emit_tp(T); emit_slot_addr(T, S, 'K18'); emit(LDRX(S, T))
    pos, at = {}, here()
    for seg, _ in parts:
        for x in seg: pos[x.address] = at; at += 4
        at += 16
    exits, ex_targets = at, []
    for seg, ft in parts:
        for x in seg:
            w = struct.unpack('<I', x.bytes)[0]
            if has18(x): w = subst(x, S)
            m, pc = x.mnemonic, here()
            if m in ('cbz', 'cbnz', 'tbz', 'tbnz') or m.startswith('b.'):
                tgt = x.operands[-1].imm
                if tgt not in pos and tgt not in ex_targets: ex_targets.append(tgt)
                newt = pos[tgt] if tgt in pos else exits + 16 * ex_targets.index(tgt)
                off = (newt - pc) >> 2
                if m in ('tbz', 'tbnz'): w = (w & 0xFFF8001F) | ((off & 0x3FFF) << 5)
                else: w = (w & 0xFF00001F) | ((off & 0x7FFFF) << 5)
                dd = dis(w, pc); assert dd.operands[-1].imm == newt and dd.mnemonic == m
            elif m == 'adrp': w = window_adrp(x, S, pc)
            else:
                assert m not in ('adr', 'adrp', 'b', 'bl', 'br', 'blr', 'ret') and not (m == 'ldr' and '[' not in x.op_str), hex(x.address)
            emit(w)
        emit(STRX(S, T)); emit(LDP(S, T, 31, -16)); emit(B(here(), ft)); emit(NOP)
    for t in ex_targets:
        emit(STRX(S, T)); emit(LDP(S, T, 31, -16)); emit(B(here(), t)); emit(NOP)
    return start

# ---- Function boundaries (eh_frame_hdr) ----
m0 = struct.unpack_from('<I', IMG, 4)[0]
assert IMG[m0:m0 + 4] == b'MOD0'
ehs = m0 + struct.unpack_from('<i', IMG, m0 + 16)[0]
def rd(o, enc):
    fmt, app = enc & 0xF, enc & 0x70
    v, sz = {0x3: (struct.unpack_from('<I', IMG, o)[0], 4), 0xB: (struct.unpack_from('<i', IMG, o)[0], 4),
             0x4: (struct.unpack_from('<Q', IMG, o)[0], 8)}[fmt]
    if app == 0x10: v += o
    if app == 0x30: v += ehs
    return v, sz
starts = set()
# PEANUTS: a module without the table (MOD0's eh_frame_hdr start and end are the same offset: a mod's own subsdk built without one, as Luminescent's subsdk1
# for Pokemon Brilliant Diamond) has no function starts to read; the bytes at ehs are then MOD0 itself and reading them as a table stopped the rewrite
# (KeyError: 15). func_range() works without starts
if struct.unpack_from('<i', IMG, m0 + 16)[0] != struct.unpack_from('<i', IMG, m0 + 20)[0]:
    _, penc, cenc, tenc = IMG[ehs:ehs + 4]
    o = ehs + 4
    _, s = rd(o, penc); o += s
    nfde, s = rd(o, cenc); o += s
    for _ in range(nfde):
        a, s = rd(o, tenc); o += s
        _, s = rd(o, tenc); o += s
        starts.add(a)
starts = sorted(x for x in starts if x < TEXT_END)

# ---- Linear scan to find all rewrite points (not relying on register read/write reports) ----
# Data blocks in the text (nso_code.py: Absolum's main starts with 1.7 MB of them) are not code: words there that read as rewrite sites are left alone
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import nso_code
# PEANUTS(upstream-candidate): defined before the data blocks, which count in them too. The x18 scan and the spin wait search only read the original image, so they can run in worker processes.
# PEANUTS(upstream-candidate) begin
def in_forks(fn, jobs, phase=None):
    """in_parallel by os.fork where multiprocessing cannot run: WORKERS children, child i computing jobs i, i + n, i + 2n, ..., its results pickled back through a
    pipe; a progress line for phase as each child is done. A child that fails or ends without its results fails the call; any error here (a stop: the tool is
    interrupted) kills the children first. Forked from the process's one Python thread: a child only computes, writes its pipe, flushes what it printed and
    leaves with os._exit (no atexit; the buffers it inherited were flushed before the fork). The heap is frozen while the children run (gc.freeze): a collection
    in a child walks every object it inherited and copies its pages, which a model of the phone's rewrite (1 GB of objects, two children) took from 1.06 to
    2.4 GB. The children follow the worker's CPUs and nice (follow_parent_cpus: nxpack_worker's game-yield watch reaches only the worker's own threads)"""
    import gc, pickle, warnings
    n = min(WORKERS, len(jobs)); kids = []
    sys.stdout.flush(); sys.stderr.flush()
    gc.freeze()
    try:
        for i in range(n):
            r, w = os.pipe()
            try:
                with warnings.catch_warnings():
                    warnings.filterwarnings('ignore', r'This process .* is multi-threaded', DeprecationWarning)   # a native helper thread (nxpack_worker's yield watch) holds no Python state
                    pid = os.fork()
            except BaseException:   # no fork (no memory for another process): its pipe goes with it
                os.close(r); os.close(w)
                raise
            if pid == 0:
                try:
                    os.close(r)
                    follow_parent_cpus()
                    try: data = pickle.dumps((True, [(k, fn(*jobs[k])) for k in range(i, len(jobs), n)]))
                    except BaseException as e: data = pickle.dumps((False, f'{type(e).__name__}: {e}'))
                    with os.fdopen(w, 'wb') as f: f.write(data)
                    sys.stdout.flush(); sys.stderr.flush()
                finally: os._exit(0)
            os.close(w); kids.append([pid, r])
        out, bad = [None] * len(jobs), None
        for done, kid in enumerate(kids, 1):
            with os.fdopen(kid[1], 'rb') as f:
                kid[1] = None
                data = f.read()
            os.waitpid(kid[0], 0); kid[0] = None
            try: ok, res = pickle.loads(data)
            except Exception: ok, res = False, f'a rewrite worker ended without its results ({len(data)} bytes)'
            if not ok: bad = bad or res; continue
            for k, v in res: out[k] = v
            if phase: progress(phase, done, n)
        if bad: raise RuntimeError(f'a rewrite worker failed: {bad}')
        return out
    finally:
        gc.unfreeze()
        for pid, r in kids:   # left only when something above failed
            if r is not None:
                try: os.close(r)
                except OSError: pass
            if pid is not None:
                try: os.kill(pid, signal.SIGKILL); os.waitpid(pid, 0)
                except OSError: pass


def follow_parent_cpus():
    """In a child of in_forks: every 2 s, the CPUs and the nice value of its parent (nxpack_worker's game-yield watch, pack_worker.c yield_watch, moves the
    worker's own threads to the slow cores and lowers their priority when a game starts; a child is a process of its own, which stayed on every core beside the
    game: found in review). A nice value that cannot go down again stays, as pack_worker.c's own restore; the CPUs come back"""
    if not hasattr(os, 'sched_setaffinity'): return
    import threading, time

    def watch(parent=os.getppid(), me=os.getpid()):   # (me: the child's main thread, which computes; 0 would be this thread alone on Linux)
        while True:
            try: os.sched_setaffinity(me, os.sched_getaffinity(parent))
            except OSError: pass
            try: os.setpriority(os.PRIO_PROCESS, me, os.getpriority(os.PRIO_PROCESS, parent))
            except OSError: pass
            time.sleep(2)
    threading.Thread(target=watch, daemon=True).start()
# PEANUTS end
def in_serial(fn, jobs, phase=None):
    out = []
    for i, job in enumerate(jobs):
        out.append(fn(*job))
        if phase: progress(phase, i + 1, len(jobs))
    return out

def in_parallel(fn, jobs, phase=None):
    """Returns [fn(*job) for job in jobs], computed in forked worker processes (in this process, with progress lines for phase, with one worker or no fork).
    The workers are forked on each call, so they see the module's state as it is at that point."""
    if WORKERS < 2 or len(jobs) < 2:
        return in_serial(fn, jobs, phase)
    if 'fork' not in multiprocessing.get_all_start_methods():   # PEANUTS(upstream-candidate): Windows, spawned workers (in_spawned)
        return in_spawned(fn, jobs, phase)
    # PEANUTS(upstream-candidate) begin: a Python without _multiprocessing (the phone's embedded CPython: multiprocessing's Pool cannot start there) forks its workers
    # itself (in_forks); the same results in the same order
    try: import _multiprocessing   # noqa: F401
    except ImportError: return in_forks(fn, jobs, phase)
    # PEANUTS end
    with fork_pool(min(WORKERS, len(jobs))) as pool:
        return pool.starmap(fn, jobs)

def fork_pool(n):
    """in_parallel's pool of n forked workers. A SIGTERM while the workers start waits until each has its own (pool_worker)"""
    mask = signal.pthread_sigmask(signal.SIG_BLOCK, {signal.SIGTERM})
    try: return multiprocessing.get_context('fork').Pool(n, pool_worker)
    finally: signal.pthread_sigmask(signal.SIG_SETMASK, mask)

def pool_worker():
    """A pool worker takes the system's SIGTERM, which ends it, instead of the script's handler. The pool's terminate() at the end of every `with`
    sends each worker SIGTERM while it waits for its next task: with the handler, a worker raised SystemExit at that point, could wait for ever on a
    lock it held, and the rewrite never ended."""
    signal.signal(signal.SIGTERM, signal.SIG_DFL)
    signal.pthread_sigmask(signal.SIG_UNBLOCK, {signal.SIGTERM})

def in_spawned(fn, jobs, phase=None):
    """PEANUTS(upstream-candidate): in_parallel where there is no fork (Windows). A spawned worker cannot import this script, whose top level is the rewrite
    itself, so it builds the script's namespace from its definitions and the globals fn reads, sent from here (rewrite_pool.py); the same results as forked
    workers. Before, Windows ran these phases in one process: a large Unreal main took over 10 minutes with every other thread idle"""
    import rewrite_pool
    data, redo = rewrite_pool.state(fn, globals())
    main = sys.modules['__main__']
    had = main.__dict__.pop('__file__', None)   # spawn would run the script again in each worker (as __mp_main__); without __file__ it leaves __main__ alone
    try:
        pool = multiprocessing.get_context('spawn').Pool(min(WORKERS, len(jobs)), rewrite_pool.init, (os.path.abspath(__file__ if had is None else had), sys.path, data, redo))
    finally:
        if had is not None: main.__file__ = had
    with pool:
        out = []
        for i, r in enumerate(pool.imap(rewrite_pool.call_job, [(fn.__name__, job) for job in jobs])):
            out.append(r)
            if phase: progress(phase, i + 1, len(jobs))
        return out

def undecodable_piece(s, e):
    """PEANUTS(upstream-candidate): nso_code.count_undecodable on one piece of a data block search, for in_parallel"""
    return nso_code.count_undecodable(IMG, s, e, md)
DATA_BLOCKS = nso_code.data_blocks(IMG, TEXT_END, md, lambda pieces: in_parallel(undecodable_piece, pieces, 'load'))   # PEANUTS(upstream-candidate): in worker processes
CODE_RANGES = list(zip([0] + [e for _, e in DATA_BLOCKS], [s for s, _ in DATA_BLOCKS] + [TEXT_END]))
LDXR_B = tuple(bytes(int(x & m == v) for x in range(256)) for m, v in ((0xFC, 0x7C), (0xFF, 0x5F), (0xBF, 0x88)))   # PEANUTS(upstream-candidate): bytes 1-3 of an ldxr
def acquire_lock_sites(img, ranges):
    """Offsets of exclusive test-and-set lock acquires without acquire ordering: ldxr rt,[rn]; cbnz rt,<the ldxr>; stxr ws,rk,[rn]; cbnz ws,<the ldxr> (w or x, rk not zero), not followed by
    dmb ish / dmb ishld (Tears of the Kingdom's and Super Mario Bros. Wonder's locks of this shape all are, which orders them already). Armv8 lets the loads after such a lock be satisfied
    before it is held; the games ran on the Switch's Cortex-A57 without that showing, Apple cores do it, so two threads take the same queue item (Breath of the Wild 1.6.0 main: 412 of this shape counted without the barrier check,
    the job queue pop at main+0x13a0784 ran one job on two threads, see docs/reference/threads.md). Nintendo's own SDK locks use ldaxr"""
    out = []
    for s, e in ranges:
        # PEANUTS(upstream-candidate): the ldxr words found on the bytes at once (each byte of w & 0xbffffc00 == 0x885f7c00 through a table, the tables' results
        # and-ed as big integers), in address order as before; before, every word of the text went through this loop
        n = max(0, (e - 12 - s + 3) // 4); t = bytes(img[s:s + 4 * n])
        f = lambda k, tab: int.from_bytes(t[k::4].translate(tab), 'little')
        m = f(1, LDXR_B[0]) & f(2, LDXR_B[1]) & f(3, LDXR_B[2])
        for o in (s + 4 * k.start() for k in re.finditer(b'\x01', m.to_bytes(n, 'little'))):
            w = struct.unpack_from('<I', img, o)[0]
            if w & 0xBFFFFC00 != 0x885F7C00: continue
            c1, st, c2 = struct.unpack_from('<III', img, o + 4)
            rt, rn, rs, rk = w & 31, w >> 5 & 31, st >> 16 & 31, st & 31
            cbnz = lambda x, r, back: x & 0x7F00001F == 0x35000000 | r and x >> 5 & 0x7FFFF == 0x80000 - back   # cbnz r, <the ldxr>: back words
            fenced = o + 20 <= e and struct.unpack_from('<I', img, o + 16)[0] in (0xD5033BBF, 0xD50339BF)   # dmb ish, dmb ishld right after the loop
            if cbnz(c1, rt, 1) and cbnz(c2, rs, 3) and st & 0xBFE0FC00 == 0x88007C00 and st >> 5 & 31 == rn and rk != 31 and rs not in (rn, rk) and not fenced:
                out.append(o)
    return out
for o in acquire_lock_sites(IMG, CODE_RANGES):
    struct.pack_into('<I', IMG, o, struct.unpack_from('<I', IMG, o)[0] | 0x8000)   # ldxr → ldaxr
    stat('acquire_lock')
# Unity 2018's ThreadedStreamBuffer, the ring buffer every Unity worker thread is fed through (UnityGfxDeviceWorker, BatchDeleteObjects, ...), wakes a sleeping side with a
# Dekker handshake on two words: one side stores its word with a store-release (stlr) and then loads the other side's with a plain ldr. AArch64 lets that plain load complete
# before the store is visible, so both sides can read the old value and neither wakes the other (Pokémon Mystery Dungeon DX on the AYN Thor, FINAL FANTASY CRYSTAL CHRONICLES
# Remastered on Apple cores: the game stops with no frame and no crash; their patches.tsv rows and docs/reference/threads.md). The four word pairs (the store's field, the load's):
# the reader's "sleeping" flag +0x118 and the write position +0x80, the writer's "sleeping" flag +0xd8 and the read position +0x40, each in both orders. A load-acquire (ldar) is
# ordered after an earlier store-release, so the load becomes one; it reads the same word, so the code does nothing else differently. On for every module with the Unity 2018
# fingerprint (unity_tsb_on), whatever the profile: the race is the engine's, and a load-acquire only adds ordering. A profile's `rule unity_tsb` row (PATCHES['RULES']) names the
# rule for its game: a module where no load has the shape then gives a [RED] line instead of a count of 0; with a count (`rule unity_tsb <count> <reason>`, RULE_COUNTS) a
# module where the rule changes fewer loads than that gives one naming the shortfall (unity_tsb_red)
UNITY_VERSION = re.compile(rb'20[0-9]{2}\.[0-9]+\.[0-9]+[abfp][0-9]+')
def unity_2018_version(img):
    """The Unity version string ('2018.4.23f1') of a module that carries Unity 2018: the UnityGfxDeviceWorker thread name, and a 2018 version first among the version strings; else None"""
    if img.find(b'UnityGfxDeviceWorker') < 0: return None
    m = UNITY_VERSION.search(img)
    return m.group().decode() if m and m.group().startswith(b'2018.') else None
UNITY_TSB_PAIRS = {0x118: 0x80, 0x80: 0x118, 0xD8: 0x40, 0x40: 0xD8}   # the field a side stores (stlr), the partner field it loads after it
STLR_W_B = (bytes(int(x & 0xFC == 0xFC) for x in range(256)), bytes(int(x == 0x9F) for x in range(256)), bytes(int(x == 0x88) for x in range(256)))   # bytes 1-3 of an stlr w
BRANCH_B3 = bytes(int(0x14 <= x <= 0x17 or x in (0x54, 0x34, 0x35, 0xB4, 0xB5, 0x36, 0x37, 0xB6, 0xB7)) for x in range(256))   # byte 3 of b, b.cond, cbz / cbnz, tbz / tbnz
def unity_tsb_sites(img, ranges, ordered=None):
    """Offsets of the plain loads of Unity 2018's ThreadedStreamBuffer handshake (UNITY_TSB_PAIRS):
      add xN, xB, #F1 (one to three words before); stlr wS, [xN]; ... add xM, xB, #F2; ... ldr wT, [xM]
    (F1, F2) one of the four pairs. Forward from the stlr at most 16 words, through a conditional branch (its fall-through), never past another branch, a call or a return, a write to
    xB, or a word some direct branch (b, b.cond, cbz / cbnz, tbz / tbnz) jumps to; between the add and the ldr nothing else touches xM. An ldar there instead (Monster Sanctuary's
    Unity 2018.4.23 has its two "going to sleep" loads as ldar already) goes to ordered when given. Pokémon Mystery Dungeon DX main 1.0.0: 080140b9 ldr w8,[x8] after
    add x8, x19, #0x118 (the rows' original words)"""
    from capstone import Cs, CS_ARCH_ARM64, CS_MODE_ARM, CS_GRP_JUMP, CS_GRP_CALL, CS_GRP_RET, CS_GRP_INT
    cs = Cs(CS_ARCH_ARM64, CS_MODE_ARM); cs.detail = True
    word = lambda o: struct.unpack_from('<I', img, o)[0]
    add = lambda w: w & 0xFFC00000 == 0x91000000   # add xd, xn, #imm12 (no shift)
    def look(o):
        """(conditional branch, other control flow, registers read, registers written) of the word at o; an undecodable word stops like control flow"""
        i = next(cs.disasm(bytes(img[o:o + 4]), o), None)
        if i is None: return False, True, set(), set()
        nums = lambda rs: {int(n[1:]) for n in (i.reg_name(r) for r in rs) if n and n[0] in 'xw' and n[1:].isdigit()}
        try: rd, wr = i.regs_access()
        except Exception: return False, True, set(), set()
        flow = any(i.group(g) for g in (CS_GRP_JUMP, CS_GRP_CALL, CS_GRP_RET, CS_GRP_INT))
        cond = flow and (i.mnemonic.startswith('b.') or i.mnemonic in ('cbz', 'cbnz', 'tbz', 'tbnz'))
        return cond, flow and not cond, nums(rd), nums(wr)
    hits = []   # (stlr offset, load offset, already ldar)
    for s, e in ranges:
        n = max(0, (e - s) // 4); t = bytes(img[s:s + 4 * n])
        f = lambda k, tab: int.from_bytes(t[k::4].translate(tab), 'little')
        m = f(1, STLR_W_B[0]) & f(2, STLR_W_B[1]) & f(3, STLR_W_B[2])
        for o in (s + 4 * k.start() for k in re.finditer(b'\x01', m.to_bytes(n, 'little'))):
            w = word(o); rn = w >> 5 & 31
            if w & 0xFFFFFC00 != 0x889FFC00 or rn == 31: continue
            at = None
            for p in range(o - 4, max(s, o - 12) - 4, -4):   # the add that made xN, one to three words back
                q = word(p)
                if add(q) and q & 31 == rn: at = p; break
                if rn in look(p)[3]: break
            if at is None: continue
            q = word(at); base, f1 = q >> 5 & 31, q >> 10 & 0xFFF
            if f1 not in UNITY_TSB_PAIRS or base in (rn, 31) or any(base in look(p)[3] for p in range(at + 4, o, 4)): continue
            f2, xm = UNITY_TSB_PAIRS[f1], None
            for a in range(o + 4, min(o + 68, e), 4):
                q = word(a)
                if xm is not None and q & 0xFFFFFFE0 in (0xB9400000 | xm << 5, 0x88DFFC00 | xm << 5):   # ldr wT,[xM] (no offset) or ldar wT,[xM]
                    hits.append((o, a, q & 0xFFFFFFE0 == 0x88DFFC00 | xm << 5)); break
                if xm is None and add(q) and q >> 5 & 31 == base and q >> 10 & 0xFFF == f2 and q & 31 not in (base, 31):
                    xm = q & 31; continue
                cond, flow, rd, wr = look(a)
                if flow or base in wr or (xm is not None and xm in rd | wr): break
    if hits:   # a word between the stlr and the load that a branch jumps to: a path that did not store reaches the load
        inside = {a for o, l, _ in hits for a in range(o + 4, l + 4, 4)}
        near = []   # within 1 MB of a window every direct branch can reach it (b.cond, cbz / cbnz: ±1 MB, tbz / tbnz: ±32 KB); further away only a b (±128 MB)
        for a in sorted(inside):
            if near and a - 0x100000 <= near[-1][1]: near[-1][1] = a + 0x100000
            else: near.append([a - 0x100000, a + 0x100000])
        targets = set()
        for s, e in ranges:
            n = max(0, (e - s) // 4); t3 = bytes(img[s + 3:s + 4 * n:4])
            ks = {k.start() for k in re.finditer(rb'[\x14-\x17]', t3)}   # every b
            for lo, hi in near:
                lo, hi = max(lo, s) - s >> 2, min(hi, s + 4 * n) - s >> 2
                if lo < hi: ks.update(lo + k.start() for k in re.finditer(b'\x01', t3[lo:hi].translate(BRANCH_B3)))
            for k in ks:
                o = s + 4 * k; w = word(o); b3 = w >> 24
                if 0x14 <= b3 <= 0x17: d = w & 0x3FFFFFF; d -= (d >> 25) << 26
                elif b3 & 0x7E == 0x36: d = w >> 5 & 0x3FFF; d -= (d >> 13) << 14
                else: d = w >> 5 & 0x7FFFF; d -= (d >> 18) << 19
                if o + 4 * d in inside: targets.add(o + 4 * d)
        hits = [h for h in hits if not any(a in targets for a in range(h[0] + 4, h[1] + 4, 4))]
    if ordered is not None: ordered.extend(sorted({l for _, l, done in hits if done}))
    return sorted({l for _, l, done in hits if not done})
def unity_tsb_on(version, rules):
    """(change the loads, a [RED] line when none has the shape) for a module of Unity version (None without the Unity 2018 fingerprint) and the profile's RULES"""
    return bool(version), bool(version) and 'unity_tsb' in rules
def unity_tsb_red(changed, ordered, named, want=None):
    """What a [RED] line says for a Unity 2018 module whose rule changed `changed` loads and found `ordered` already ldar, the profile naming the rule (named) and
    the count its row asks for (want, None without one); None when nothing is wrong. Without a count only a module where no load has the shape is wrong"""
    if not named: return None
    if want is not None and changed < want: return f'the profile asks for {want} loads changed, {changed} changed: {want - changed} short'
    if want is None and not changed and not ordered: return 'no ThreadedStreamBuffer handshake load has the shape it knows: none changed'
    return None
def ldar_word(w):
    """ldr wT,[xM] (no offset) → ldar wT,[xM]: the same registers (080140b9 → 08fddf88)"""
    return 0x88DFFC00 | (w & 0x3FF)
UNITY_2018 = unity_2018_version(IMG)
if UNITY_2018:
    tsb_ordered = []
    tsb = unity_tsb_sites(IMG, CODE_RANGES, tsb_ordered)
    tsb_on, tsb_named = unity_tsb_on(UNITY_2018, PATCHES['RULES'])
    if tsb_on:
        for o in tsb:
            struct.pack_into('<I', IMG, o, ldar_word(struct.unpack_from('<I', IMG, o)[0]))
            stat('unity_tsb')
    red = unity_tsb_red(len(tsb) if tsb_on else 0, len(tsb_ordered), tsb_named, PATCHES['RULE_COUNTS'].get('unity_tsb'))
    if red: print(f'[RED] {NAME}: Unity {UNITY_2018}: rule unity_tsb: {red}')
    else: print(f'{NAME}: Unity {UNITY_2018} ThreadedStreamBuffer: {len(tsb)} plain loads after a store-release → ldar (rule unity_tsb), {len(tsb_ordered)} ldar already')
# The task ring of Batman: Arkham Knight's Unreal Engine 3 (rule ue3_task_ring; docs/reference/threads.md "Lock-free queues published without barriers"): items in 8-byte slots at [q],
# the tail at q+0x18, the head at q+0x1c, 16-bit indices. The push stores the item, then the new tail, with plain stores (no lock on that side when the queue's +0x10 is set); the pop
# (under the queue's mutex) reads the tail, then the item, with no barrier between. Apple's and the phones' cores make the stores visible, and satisfy the loads, out of order where the
# Switch's Cortex-A57 practically never does, so a worker can see the new tail with the slot's old null and drop the item: the task never runs and its waiter waits for good.
# The fix is pull request #340's, as the profile's cut rows had it until 2026-12-09 (dm/tools/tests/ue3_task_ring_listed.tsv): a store barrier between the push's two stores and a load
# barrier between the pop's two loads, each in the place of a reload of the tail or the head whose value a register still holds:
#   push  and xT, xT, #0xffff; str xI, [xR, xT, lsl #3]; ldr wC, [xQ, #0x18]; add wC, wC, #1; str wC, [xQ, #0x18]
#      →  and xS, xT, #0xffff; str xI, [xR, xS, lsl #3]; dmb ishst;           add wC, wT, #1; (the same)
#   pop   ldr xB, [xQ]; X; ldr wH, [xQ, #0x1c]; and xH, xH, #0xffff; ldr xD, [xB, xH, lsl #3]
#      →  dmb ishld;    X; and xH, xB, #0xffff; ldr xB, [xQ];        (the same)
# Each site is taken only where the rewrite is proven to compute what the code did, in the module itself (ue3_ring_sites): the register that replaces the reload was loaded from that
# same field of xQ (ldr or ldp) on a straight path with no store, no write of xQ and no jump into it from elsewhere; in the push, xT and the scratch xS (the lowest free of x9-x15,
# registers no call keeps) are not read again on any path before they are written, a call or a return; in the pop, X neither reads nor writes xB nor writes xH or xQ, and stores
# nothing. A module where both halves are proven (at least one push and one pop: the ring itself is the fingerprint, as no Unreal Engine 3 string of the game's main is recorded)
# gets every proven site; any other module is left as it is. A profile's `rule ue3_task_ring <count> <reason>` row makes a module where fewer sites change a [RED] line (ue3_ring_red)
RING_TAIL = 0x18   # the tail's field; the head's is RING_HEAD
RING_HEAD = 0x1C
DMB_ISHST = 0xD5033ABF   # dmb ishst; DMB_ISHLD: dmb ishld
DMB_ISHLD = 0xD50339BF
def ring_and(d, n): return 0x92403C00 | n << 5 | d   # and xd, xn, #0xffff
def ring_ldr_w(t, n, off): return 0xB9400000 | off // 4 << 10 | n << 5 | t   # ldr wt, [xn, #off]
def ring_str_w(t, n, off): return 0xB9000000 | off // 4 << 10 | n << 5 | t   # str wt, [xn, #off]
def ring_add1(d, n): return 0x11000400 | n << 5 | d   # add wd, wn, #1
def ring_str_x(t, n, m): return 0xF8207800 | m << 16 | n << 5 | t   # str xt, [xn, xm, lsl #3]
def ring_ldr_x(t, n, m): return 0xF8607800 | m << 16 | n << 5 | t   # ldr xt, [xn, xm, lsl #3]
def ring_ldr_q(t, n): return 0xF9400000 | n << 5 | t   # ldr xt, [xn]
def ue3_ring_sites(img, ranges):
    """[(kind 'push' or 'pop', offset of its first word, [(offset, new word), ...])] of the task ring's proven sites (the comment above), or [] when the module does not have both halves"""
    from capstone import Cs, CS_ARCH_ARM64, CS_MODE_ARM, CS_GRP_JUMP, CS_GRP_CALL, CS_GRP_RET, CS_GRP_INT
    from capstone.arm64 import ARM64_OP_MEM, ARM64_OP_REG
    cs = Cs(CS_ARCH_ARM64, CS_MODE_ARM); cs.detail = True
    word = lambda o: struct.unpack_from('<I', img, o)[0]
    within = lambda o: any(s <= o and o + 4 <= e for s, e in ranges)
    def look(o):
        """(mnemonic, kind: 'flow' / 'cond' / 'call' / 'ret' / 'jump' / 'store' / '', registers read, registers written) of the word at o; None when it does not decode"""
        i = next(cs.disasm(bytes(img[o:o + 4]), o), None)
        if i is None: return None
        try: rd, wr = i.regs_access()
        except Exception: return None
        nums = lambda rs: {int(n[1:]) for n in (i.reg_name(r) for r in rs) if n and n[0] in 'xw' and n[1:].isdigit()}
        m = i.mnemonic
        # Capstone 5's access lists are not to be trusted alone (cmp w8, w9 gives w8 as written and not read): every register an operand names after the first, and every address
        # register, is read too; the first is read as well by a compare, a test, a conditional branch, a store and the instructions that keep part of it, and a compare writes none
        ops = list(i.operands); rd, wr = nums(rd), nums(wr)
        regs = lambda o: [o.reg] if o.type == ARM64_OP_REG else [r for r in (o.mem.base, o.mem.index) if r] if o.type == ARM64_OP_MEM else []
        rd |= nums([r for o in ops[1:] for r in regs(o)] + [r for o in ops[:1] if o.type == ARM64_OP_MEM for r in regs(o)])
        keeps = m in ('cmp', 'cmn', 'tst', 'ccmp', 'ccmn', 'movk', 'bfi', 'bfxil', 'bfm', 'bfc', 'cbz', 'cbnz', 'tbz', 'tbnz')
        if ops and (keeps or m.startswith(('st', 'cas', 'swp'))): rd |= nums(regs(ops[0]))
        if m in ('cmp', 'cmn', 'tst', 'ccmp', 'ccmn'): wr -= nums(regs(ops[0])) if ops else set()
        if i.group(CS_GRP_RET): k = 'ret'
        elif i.group(CS_GRP_CALL): k = 'call'
        elif m.startswith('b.') or m in ('cbz', 'cbnz', 'tbz', 'tbnz'): k = 'cond'
        elif m == 'b': k = 'jump'
        elif i.group(CS_GRP_JUMP) or i.group(CS_GRP_INT) or m in ('brk', 'hlt', 'udf', 'eret'): k = 'flow'
        elif m.startswith(('st', 'cas', 'swp', 'dc')) or re.match(r'ld(add|clr|eor|set|smax|smin|umax|umin)', m): k = 'store'
        else: k = ''
        return m, k, rd, wr
    refs_ = []
    def refs():
        """{target: [(offset, a bl)]} of every direct branch and call in the code ranges (b, bl, b.cond, cbz / cbnz, tbz / tbnz), made once when first asked"""
        if not refs_:
            out = {}; table = bytes(int(v or 0x94 <= x <= 0x97) for x, v in enumerate(BRANCH_B3))
            for s, e in ranges:
                n = max(0, (e - s) // 4)
                for k in re.finditer(b'\x01', bytes(img[s + 3:s + 4 * n:4]).translate(table)):
                    a = s + 4 * k.start(); w = word(a); b3 = w >> 24
                    if 0x14 <= b3 <= 0x17 or 0x94 <= b3 <= 0x97: d = w & 0x3FFFFFF; d -= (d >> 25) << 26
                    elif b3 & 0x7E == 0x36: d = w >> 5 & 0x3FFF; d -= (d >> 13) << 14
                    else: d = w >> 5 & 0x7FFFF; d -= (d >> 18) << 19
                    out.setdefault(a + 4 * d, []).append((a, b3 >= 0x94))
            refs_.append(out)
        return refs_[0]
    starts_ = []
    def function_of(o):
        """(start, end) around o between the words some bl calls (the function o is in, or a run of functions only called indirectly), at most 64 KB each way"""
        if not starts_: starts_.append(sorted(t for t, r in refs().items() if any(c for _, c in r)))
        import bisect
        st = starts_[0]; k = bisect.bisect_right(st, o)
        return max(st[k - 1] if k else 0, o - 0x10000), min(st[k] if k < len(st) else o + 0x10000, o + 0x10000)
    def loaded(at, reg, q, off):
        """(the offset of the load that put field q+off in wreg on the path before at (ldr, or ldp with wreg at off), the offsets of the path after it, the one jump
        it takes as (branch, target) or None), or None. The path runs back through fall-throughs; where the word before has none (a b, a ret), it continues once from the
        one direct branch that reaches the word, when nothing else jumps or calls there, the branch is in the same function (function_of) and that function has no
        indirect jump (br: a jump table could reach the word)"""
        path, hop, cur, a = [], None, at, at - 4
        for _ in range(32):
            if not within(a): return None
            w = word(a)
            if w == ring_ldr_w(reg, q, off): return a, path, hop
            if w & 0xFFC00000 == 0x29400000 and w >> 5 & 31 == q:   # ldp wt, wt2, [xq, #imm]
                imm = ((w >> 15 & 0x7F) ^ 0x40) - 0x40 << 2; t, t2 = w & 31, w >> 10 & 31
                if t != t2 and q not in (t, t2) and (t == reg and imm == off or t2 == reg and imm + 4 == off): return a, path, hop
            i = look(a)
            if i is not None and i[1] in ('jump', 'ret') and hop is None and a + 4 == cur:   # cur is reached only by a branch
                r = refs().get(cur, [])
                lo, hi = function_of(cur)
                if len(r) != 1 or r[0][1] or not lo <= r[0][0] < hi or any(word(o) & 0xFFFFFC1F == 0xD61F0000 for o in range(lo - lo % 4, hi, 4) if within(o)): return None
                hop = (r[0][0], cur); a = r[0][0]; i = look(a)
                if i is None or i[1] not in ('cond', 'jump'): return None
                path.append(a); cur = a; a -= 4; continue
            if i is None or i[1] not in ('', 'cond') or reg in i[3] or q in i[3]: return None
            path.append(a); cur = a; a -= 4
        return None
    def dead(start, regs, budget=256):
        """Whether none of regs (of x9-x15) is read on any path from start before it is written, a call or a return; a b to a word some bl calls is a tail call"""
        todo, seen = [(start, frozenset(regs))], set()
        while todo:
            a, live = todo.pop()
            if not live or (a, live) in seen: continue
            seen.add((a, live))
            if len(seen) > budget or not within(a): return False
            i = look(a)
            if i is None or live & i[2] or i[1] == 'flow': return False
            if i[1] in ('call', 'ret'): continue
            live = live - i[3]
            if i[1] in ('jump', 'cond'):
                w = word(a)
                if i[1] == 'jump' or w >> 24 in range(0x14, 0x18): d = w & 0x3FFFFFF; d -= (d >> 25) << 26
                elif w >> 25 & 0x3F == 0x1B: d = w >> 5 & 0x3FFF; d -= (d >> 13) << 14   # tbz / tbnz
                else: d = w >> 5 & 0x7FFFF; d -= (d >> 18) << 19   # b.cond, cbz / cbnz
                if i[1] == 'jump' and any(c for _, c in refs().get(a + 4 * d, [])): continue   # a tail call: a function start, which no call keeps x9-x15 for
                todo.append((a + 4 * d, live))
                if i[1] == 'jump': continue
            todo.append((a + 4, live))
        return True
    found = []   # (kind, first word, the window's offsets, the one jump into it that is allowed or None, [(offset, new word)])
    for s, e in ranges:
        for t in range(9, 16):   # the push: and xT, xT, #0xffff with xT one of x9-x15
            needle = struct.pack('<I', ring_and(t, t)); p = img.find(needle, s, e - 20)
            while p >= 0:
                if p % 4 == 0:
                    st, ld, ad, st2 = word(p + 4), word(p + 8), word(p + 12), word(p + 16)
                    i_, r, q, c = st & 31, st >> 5 & 31, ld >> 5 & 31, ld & 31
                    if st == ring_str_x(i_, r, t) and ld == ring_ldr_w(c, q, RING_TAIL) and ad == ring_add1(c, c) and st2 == ring_str_w(c, q, RING_TAIL) \
                            and 31 not in (i_, r, q, c) and len({t, r, q}) == 3 and t != i_ and c not in (q, t, r):
                        sx = next((x for x in range(9, 16) if x not in (t, i_, r, q, c)), None)
                        src = loaded(p, t, q, RING_TAIL)
                        if sx is not None and src is not None and dead(p + 20, (t, sx)):
                            found.append(('push', p, set(src[1]) | set(range(p, p + 20, 4)), src[2], [(p, ring_and(sx, t)), (p + 4, ring_str_x(i_, r, sx)), (p + 8, DMB_ISHST), (p + 12, ring_add1(c, t))]))
                p = img.find(needle, p + 1, e - 20)
        for h in range(0, 31):   # the pop: ldr wH, [xQ, #0x1c]; and xH, xH, #0xffff
            needle = struct.pack('<I', ring_and(h, h)); p = img.find(needle, max(s, 12), e - 8)
            while p >= 0:
                a = p - 12   # the pop's first word: ldr xB, [xQ]
                if p % 4 == 0:
                    lq, ld, li = word(a), word(p - 4), word(p + 4)
                    b_, q, x = lq & 31, lq >> 5 & 31, look(a + 4)
                    if lq == ring_ldr_q(b_, q) and ld == ring_ldr_w(h, q, RING_HEAD) and li & 0xFFFFFFE0 == ring_ldr_x(0, b_, h) and 31 not in (b_, q) and len({b_, q, h}) == 3 \
                            and x is not None and x[1] == '' and b_ not in x[2] | x[3] and not {h, q} & x[3]:
                        src = loaded(a, b_, q, RING_HEAD)
                        if src is not None:
                            found.append(('pop', a, set(src[1]) | set(range(a, a + 16, 4)), src[2], [(a, DMB_ISHLD), (a + 8, ring_and(h, b_)), (a + 12, ring_ldr_q(b_, q))]))
                p = img.find(needle, p + 1, e - 8)
    if not {'push', 'pop'} <= {f[0] for f in found}: return []
    # another path that jumps into a window (between the load that gave the register and the last rewritten word, the one jump the path takes aside) did not load it:
    # such a site is left
    found = [f for f in found if all(f[3] is not None and o == f[3][1] and [x for x, _ in refs()[o]] == [f[3][0]] for o in f[2] if o in refs())]
    if not {'push', 'pop'} <= {f[0] for f in found}: return []
    return [(k, a, words) for k, a, _, _, words in sorted(found, key=lambda f: f[1])]
def ue3_ring_red(changed, named, want=None):
    """What a [RED] line says when the profile names rule ue3_task_ring (named) with the count its row asks for (want) and `changed` sites changed; None when nothing is wrong"""
    if not named: return None
    if want is not None and changed < want: return f'the profile asks for {want} sites changed, {changed} changed: {want - changed} short'
    if want is None and not changed: return 'no push and pop of the task ring have the shape it knows: none changed'
    return None
ring = ue3_ring_sites(IMG, CODE_RANGES)
for kind, at, words in ring:
    for o, w in words: struct.pack_into('<I', IMG, o, w)
    stat('ue3_task_ring')
red = ue3_ring_red(len(ring), 'ue3_task_ring' in PATCHES['RULES'], PATCHES['RULE_COUNTS'].get('ue3_task_ring'))
if red: print(f'[RED] {NAME}: rule ue3_task_ring: {red}')
elif ring: print(f'{NAME}: task ring (rule ue3_task_ring): ' + ', '.join(f'{k} at {a:#x}' for k, a, _ in ring) + ': dmb ishst / dmb ishld in the place of a reload')
def trinity_completer_sites(img, ranges):
    """Offsets of the completer of Trinity's per-frame rendezvous (Game Freak; Pokémon Scarlet 1.0.0 main+0x28f872c, 4.0.0 main+0x2d0010c):
      stp x29,x30,[sp,#-0x20]!; stp x20,x19,[sp,#0x10]; mov x29,sp; ldr x8,[x0,#imm]; mov w9,#1; strb w9,[x8,#A]; ldrb w9,[x8,#A+1]; cbz w9,..;
      ldr x20,[x8,#B]; add x9,x20,#C; ldar w8,[x9]; cmp w8,#2; b.ne ..
    It sets the release flag with the plain strb and returns without a wake if the state word (ldar) is 2. A load-acquire does not order an earlier plain store, so the flag can stay
    invisible while main resets the state to 0, reads the flag as 0 and parks for good (GitHub issue #1250, docs/reference/threads.md). The frame holds only the saved registers, so nothing
    in the function reads x29 (ported from nxnative 7550be15)"""
    out, needle = [], struct.pack('<II', 0x88DFFD28, 0x7100091F)   # ldar w8,[x9]; cmp w8,#2
    for s, e in ranges:
        o = img.find(needle, s, e)
        while o >= 0:
            f = o - 40
            if o % 4 == 0 and f >= s and o + 12 <= e:
                w = struct.unpack_from('<13I', img, f)
                if w[:3] == (0xA9BE7BFD, 0xA9014FF4, 0x910003FD) and w[3] & 0xFFC003FF == 0xF9400008 and w[4] == 0x52800029 and w[5] & 0xFFC003FF == 0x39000109 and \
                        w[6] & 0xFFC003FF == 0x39400109 and w[6] >> 10 & 0xFFF == (w[5] >> 10 & 0xFFF) + 1 and w[7] & 0xFF00001F == 0x34000009 and w[8] & 0xFFC003FF == 0xF9400114 and \
                        w[9] & 0xFFC003FF == 0x91000289 and w[12] & 0xFF00001F == 0x54000001:
                    out.append(f)
            o = img.find(needle, o + 4, e)
    return out
def trinity_completer_barrier(img, f):
    """The frame pointer's mov gives up its word: the ldr, the mov and the strb move up one and dmb ish follows the strb. Backtraces skip this frame, and nothing in it reads x29"""
    struct.pack_into('<4I', img, f + 8, *struct.unpack_from('<3I', img, f + 12), 0xD5033BBF)
trinity = trinity_completer_sites(IMG, CODE_RANGES)
if len(trinity) > 1: print(f'[RED] {NAME}: {len(trinity)} functions have the shape of Trinity\'s rendezvous completer, so none gets its barrier: ' + ', '.join(hex(o) for o in trinity))
elif trinity:
    trinity_completer_barrier(IMG, trinity[0])
    stat('trinity_completer')
md_lite = Cs(CS_ARCH_ARM64, CS_MODE_ARM)   # no details: the x18 scan reads only the operand text
R18 = re.compile(r'\b[xw]18\b')
# PEANUTS(upstream-candidate) begin: x18_words decodes only the words that can name x18. A general register is a 5-bit field at bits 0, 5, 10 or 16 of the
# word (Rd / Rt, Rn, Ra / Rt2, Rm / Rs); a word with none of them 18 (or 17: the second register of a pair such as casp's, which is printed but not encoded)
# cannot print x18 / w18. The fields are tested on the word's bytes all at once (bytes.translate, big integer and / or), and the words left are decoded
# together, 16 KB at a time, as before (at other addresses: only a pc-relative target, never a register, depends on the address). The same offsets as
# decoding every word (Super Mario Bros. Wonder's main and sdk, Animal Crossing's and Mario Kart 8 Deluxe's main, 16 million random words); before, this
# phase decoded every word of the text (Wonder main, one worker: 13.5 s of 57 s, now 0.6 s)
X18_F = (bytes(int(x & 0x1F in (17, 18)) for x in range(256)),           # bits 0-4 (first byte)
         bytes(int(x >> 2 & 0x1F in (17, 18)) for x in range(256)),      # bits 10-14 (second byte)
         bytes(int(x >> 5 in (1, 2)) for x in range(256)),               # bits 5-7 of bits 5-9 (first byte): 18 = 0b10010, 17 = 0b10001
         bytes(int(x & 3 == 2) for x in range(256)))                     # bits 8-9 (second byte)
def x18_words(lo, hi):
    """offsets in [lo, hi) of the instructions whose operands name x18 / w18 (as has18). Decoded 16 KB at a time without details, going on after a word capstone cannot decode:
    a third of the time of decoding one word at a time with details (Paper Mario: The Thousand-Year Door main, 437 sites in 300,000 words either way)"""
    n = (hi - lo) // 4; t = bytes(IMG[lo:lo + 4 * n])
    b0, b1, b2 = t[0::4], t[1::4], t[2::4]
    f = lambda b, tab: int.from_bytes(b.translate(tab), 'little')
    m = f(b0, X18_F[0]) | f(b1, X18_F[1]) | f(b2, X18_F[0]) | (f(b0, X18_F[2]) & f(b1, X18_F[3]))
    idx = [k.start() for k in re.finditer(b'\x01', m.to_bytes(n, 'little'))]   # the words that can name x18
    buf = b''.join([t[4 * i:4 * i + 4] for i in idx]); n = len(idx)
    out, p = set(), 0
    while p < n:   # buf word by word as the text before: going on after a word capstone cannot decode
        end = min(n, p + 0x1000); last = p - 1
        for addr, size, mn, op in md_lite.disasm_lite(buf[4 * p:4 * end], 4 * p):
            last = addr >> 2
            if R18.search(op): out.add(lo + 4 * idx[last])
        p = last + 1 if last + 1 >= end else last + 2   # the chunk is done, or the word after the last decoded one is no instruction
    return out
# PEANUTS end
# PEANUTS(upstream-candidate): in_serial, in_parallel and in_spawned are defined before the data blocks now (they count in them too)
def find_x18_words():
    """x18_words over all the code, in 1 MB pieces"""
    pieces = []
    for start, end in CODE_RANGES:
        for lo in range(start, end, 0x100000):
            pieces.append((lo, min(lo + 0x100000, end)))
    words = set()
    for found in in_parallel(x18_words, pieces, 'x18'):
        words |= found
    return words

progress('x18')
x18 = find_x18_words()
kinds = {}
# Spin wait candidates (see "Spin waits" below): backward direct branches (b, b.cond, cbz / cbnz, tbz / tbnz) at most SPIN_WIN bytes back, by target
SPIN_WIN, SPIN_TOPS = 512, {0x16, 0x17, 0x54, 0x34, 0x35, 0xB4, 0xB5, 0x36, 0x37, 0xB6, 0xB7}
SCAN_TOPS = bytes(int(t in SPIN_TOPS or t in (0xD4, 0xD5, 0xCB)) for t in range(256))   # PEANUTS(upstream-candidate): scan_piece's words
import bisect
x18_sorted = sorted(x18)
spin_cand = {}
# PEANUTS(upstream-candidate): the scan in 1 MB pieces in worker processes (in_parallel), merged in address order, so kinds and spin_cand have the same
# entries in the same order as the scan word by word in one process (before: the whole text in one Python loop, serial)
def scan_piece(lo, hi):
    """([(offset, kind)], [(spin target, branch offset)]) of the words in [lo, hi), in address order"""
    kl, spin = [], []
    # PEANUTS(upstream-candidate): only the words below can add anything: a top byte of SPIN_TOPS, of svc (0xd4), mrs / msr (0xd5) or sub sp (0xcb), or an
    # x18 word. They are found on the bytes at once (bytes.translate), in address order as before; before, every word went through this loop
    n = (hi - lo + 3) // 4
    cand = {lo + 4 * k.start() for k in re.finditer(b'\x01', bytes(IMG[lo + 3:lo + 4 * n:4]).translate(SCAN_TOPS))}
    for o in sorted(cand.union(x18_sorted[bisect.bisect_left(x18_sorted, lo):bisect.bisect_left(x18_sorted, hi)])):
        w = struct.unpack_from('<I', IMG, o)[0]
        if w >> 24 in SPIN_TOPS:
            t = w >> 24
            if t in (0x16, 0x17): d = ((w & 0x3FFFFFF) - (1 << 26)) * 4
            elif t & 0x7E == 0x36: d = (((w >> 5) & 0x3FFF) - (1 << 14)) * 4 if w & 0x40000 else 4
            elif t == 0x54: d = (((w >> 5) & 0x7FFFF) - (1 << 19)) * 4 if w & 0x800000 and not w & 0x10 else 4
            else: d = (((w >> 5) & 0x7FFFF) - (1 << 19)) * 4 if w & 0x800000 else 4
            if -SPIN_WIN <= d <= 0: spin.append((o + d, o))
        if w & 0xFFE0001F == 0xD4000001: kl.append((o, ('svc', (w >> 5) & 0xFFFF))); continue
        if w & 0xFFFFFFE0 == 0xD53BD040: kl.append((o, ('tpidr_r', None))); continue
        if w & 0xFFFFFFE0 == 0xD51BD040: kl.append((o, ('tpidr_w', None))); continue
        if w & 0xFFFFFFE0 == 0xD53BD060: kl.append((o, ('tpidrro_r', None))); continue
        if w & 0xFFFFFFE0 == 0xD53BE020: kl.append((o, ('cntpct', w & 31))); continue
        if w & 0xFFFFFFE0 == 0xD53BE040: kl.append((o, ('cntvct', w & 31))); continue
        # mrs xN, ctr_el0 (cache type): the Apple kernel does not expose it to user mode (SIGILL); SDK 16's nn::os::FlushDataCache reads it for the cache line size
        if w & 0xFFFFFFE0 == 0xD53B0020: kl.append((o, ('ctr', w & 31))); continue
        # sub sp, sp, xN (extended register, LSL #0): sp may end up misaligned, which Horizon allows and Apple's kernel does not (site_sp_align); with x18 it is an x18 site (site_sp)
        if w & 0xFFE0FFFF == 0xCB2063FF and (w >> 16) & 31 != 18: kl.append((o, ('sp_align', (w >> 16) & 31))); continue
        if o in x18: kl.append((o, ('x18', None)))
    return kl, spin
progress('scan')
for kl, spin in in_parallel(scan_piece, [(lo, min(lo + 0x100000, e)) for s, e in CODE_RANGES for lo in range(s, e, 0x100000)], 'scan'):
    for o, k in kl: kinds[o] = k
    for t, o in spin: spin_cand.setdefault(t, []).append(o)

# Take the instruction table per function, find the windows and jump tables
import bisect
def func_of(a):
    """The function holding a: from the FDE start at or before it to the next one. Code before the first FDE is one function as well, from the end of the data block before it (or the text's
    start) to the first FDE: FINAL FANTASY RESONANCE 1.0.1 main (Unreal Engine 5.6.1) has no unwind entry before main+0x6a75d4, and each of its sites there used to be a function of one
    instruction, so the byte jump table at main+0x219234 (adr x18; ldrb w0,[x17,x16]; add x18,x18,x0,lsl #2; br x18) was never seen. Of the 120 modules of 33 games on hand, only one other has x18
    sites before its first FDE (DRAGON QUEST VII Reimagined main, 110 before +0xb310, none in an exclusive window or a br x18), so every other rewrite is byte-identical"""
    i = bisect.bisect_right(starts, a) - 1
    if i >= 0: return (starts[i], starts[i + 1] if i + 1 < len(starts) else TEXT_END)
    return (max((e for s, e in DATA_BLOCKS if e <= a), default=0), starts[0]) if starts else (a, a + 4)
done = set(); windows = []; jumps = {}; tabjumps = {}; tailcalls = set(); retries = []
def check_before_copy(insl, ctx, ld, idx, rb=None):   # PEANUTS(upstream-candidate): allow table-base adrp/add between b.hi and ldrsw (Crash N. Sane Trilogy)
    # PEANUTS(upstream-candidate) begin: the table base (adrp rb, #page; add rb, rb, #imm) may come between the b.hi and the load (Crash Bandicoot N. Sane Trilogy)
    """The index copied from the checked register before the check, far back (DRAGON QUEST XI S main+0x2dd8cd0: mov w0,w18, then 41 instructions with two other jump tables on x0, then
    cmp w18,#4; b.hi; ldrsw x18,[x11,x0,lsl #2]; add x18,x18,x11; br x18). Accepted when the cmp and its b.hi come right before the load (or table-base adrp/add) and the mov is the last writer of the index and of the
    checked register before them. Kingdom Battle's GLSLC (subsdk0+0x7340b8) copies w17 into w18 71 instructions before the load, across two switches that preserve both registers: an arbitrary
    64-instruction limit missed that copy. Follow the writers to the function's start, stopping at calls that can clobber either register or at gaps in decoded code. Blocks in between that branch out
    and back (main+0x2dd8ce0 → main+0x2dd8cb8) write neither. Tried only when every other form has failed (jump_offsets copy_first), so sites that rewrote before come out the same:
    the one br x18 of its kind among the 25,508 x18 sites of that main. → the cmp, or None"""
    k = ctx.index(ld)
    b_idx = k - 1
    def table_base(p):   # adrp rb, #page or add rb, rb, #imm: nothing else that writes rb (add x9, x9, x10 is not a table base)
        if p.mnemonic == 'adrp': return re.fullmatch(rf'{rb}, #(0x[0-9a-f]+|\d+)', p.op_str)
        return p.mnemonic == 'add' and re.fullmatch(rf'{rb}, {rb}, #(0x[0-9a-f]+|\d+)', p.op_str)
    while b_idx >= 1 and rb and table_base(ctx[b_idx]):
        b_idx -= 1
    if b_idx < 1 or ctx[b_idx].mnemonic != 'b.hi' or ctx[b_idx - 1].mnemonic != 'cmp': return None
    m = re.fullmatch(r'(w\d+), #(0x[0-9a-f]+|\d+)', ctx[b_idx - 1].op_str)
    if not m: return None
    src, kl = m.group(1), insl.index(ctx[b_idx - 1])
    def writes(p):   # capstone lists a compare's first operand as written (cmp w18,#4 at main+0x2dd8c30); it only sets the flags
        return set() if p.mnemonic in ('cmp', 'cmn', 'tst') else {'w' + p.reg_name(r)[1:] for r in p.regs_access()[1]}
    for q in range(kl - 1, -1, -1):
        p = insl[q]
        if p.address + 4 != insl[q + 1].address: return None
        if p.mnemonic in ('bl', 'blr') and any(int(r[1:]) <= 18 for r in idx | {src}): return None
        mm = re.fullmatch(r'(w\d+), (w\d+)', p.op_str) if p.mnemonic == 'mov' else None
        if mm and mm.group(1) in idx and mm.group(2) == src: break
        if writes(p) & (idx | {src}): return None
    else: return None
    return ctx[b_idx - 1]
    # PEANUTS end
def jump_offsets(insl, j, copy_first=False, far_base=False, forward_base=False):
    """The br x18 is preceded by the offset-table form (Engage main+0x12eec94): cmp w18,#N; b.hi; ldrsw x18,[xB,x18,lsl #2]; add x18,x18,xB.
    The index may be another register, and the bounds check may be on a register copied into it: Link's Awakening's GLSLC (subsdk0+0x1be6e8) has
    sub w0,w18,#0xd1; cmp w0,#0x31; b.hi; ldrsw x18,[x17,x0,lsl #2], its movie module (subsdk1+0xae9a4) cmp w21,#7; b.hi; ...; mov w18,w21; ldrsw x18,[x4,x18,lsl #2].
    The entry may also be loaded into another register and only the add writes x18: Cuphead (Unity 2017.4, main+0x1bb872c) has cmp w17,#7; ldrsw x17,[x15,x17,lsl #2]; add x18,x17,x15
    (found by armyja, GitHub pull request #1).
    For the table base xB, search back for the nearest writer: it must be add xB,xB,#lo, and the writer before it must be adrp xB. With far_base, a base that nothing writes in those
    256 instructions was set further back, and its writer chain is followed to the function's start (table_base far), every target an instruction of the function: ASTRAL CHAIN main+0x6db498
    and +0x6db70c load bases set 441 and 549 instructions before, x24 in the function's first block and x3 after it, which the loop around their dispatches keeps. A function-wide search
    for the one adrp + add pair that fits (table_cands, as jump_adr_offsets does) finds two for x3 there, the other a table of its own further on. Returns all targets, or None if not recognized"""
    ctx = insl[max(0, j - 16):j]
    add = next((p for p in reversed(ctx) if p.mnemonic == 'add' and re.fullmatch(r'x18, x\d+, x\d+', p.op_str)), None)
    if not add: return None
    _, t, rb = add.op_str.split(', ')   # t = the loaded entry, rb = the table base
    ld = next((p for p in reversed(ctx) if p.mnemonic == 'ldrsw' and re.fullmatch(rf'{t}, \[{rb}, x(\d+), lsl #2\]', p.op_str)), None)
    if not ld: return None
    # GLSLC subsdk0+0x2f403c checks a masked copy instead: and w16,w18,#0x3f; cmp w16,#0xe; b.hi; ...; and x18,x18,#0x3f; ldrsw x18,[x15,x18,lsl #2]
    idx = {'w' + re.fullmatch(rf'{t}, \[{rb}, x(\d+), lsl #2\]', ld.op_str).group(1)}   # pyright: ignore[reportOptionalMemberAccess]  # ld was chosen by this match
    masked = None   # (source, mask, position) when the index is "source & mask"
    k0 = ctx.index(ld); cmp = None
    def wname(r): return 'w' + r[1:]
    for i in range(k0 - 1, -1, -1):   # walk back from the load: follow register copies into the index, stop at the bounds check
        p = ctx[i]
        m = re.fullmatch(r'(w\d+), (w\d+)', p.op_str) if p.mnemonic == 'mov' else None
        if m and m.group(1) in idx: idx.add(m.group(2)); continue
        m = re.fullmatch(r'([wx]\d+), ([wx]\d+), #(0x[0-9a-f]+|\d+)', p.op_str) if p.mnemonic == 'and' else None
        if m and wname(m.group(1)) in idx and masked is None: masked = (wname(m.group(2)), int(m.group(3), 0), i); continue
        # A 64-bit check of the index bounds it as well (OCTOPATH TRAVELER 1.0.5 main+0x1676f30: cmp x22,#0x10; ...; b.hi; adrp x18 + add x18; mov x0,x18; ldrsw x18,[x0,x22,lsl #2];
        # add x18,x18,x0, the base copied, so only far_base reads it); taken only in the last attempt, so sites that rewrote before come out the same
        m = re.fullmatch(r'([wx]\d+), #(0x[0-9a-f]+|\d+)' if far_base else r'(w\d+), #(0x[0-9a-f]+|\d+)', p.op_str) if p.mnemonic == 'cmp' else None
        if not m: continue
        if wname(m.group(1)) in idx: cmp = p; break
        if masked:   # the checked register must be "the same source & the same mask", with the source unchanged up to the index's and
            for q in range(i - 1, -1, -1):
                w = [wname(ctx[q].reg_name(r)) for r in ctx[q].regs_access()[1]]
                if wname(m.group(1)) not in w: continue
                mm = re.fullmatch(r'([wx]\d+), ([wx]\d+), #(0x[0-9a-f]+|\d+)', ctx[q].op_str) if ctx[q].mnemonic == 'and' else None
                if mm and wname(mm.group(2)) == masked[0] and int(mm.group(3), 0) == masked[1] and \
                   not any(masked[0] in [wname(ctx[z].reg_name(r)) for r in ctx[z].regs_access()[1]] for z in range(q + 1, masked[2])):
                    cmp = p
                break
            if cmp: break
    if not cmp and copy_first: cmp = check_before_copy(insl, ctx, ld, idx, rb)   # PEANUTS(upstream-candidate): pass table base register rb
    if not cmp: return None
    n = int(cmp.op_str.split('#')[1], 0) + 1
    k = insl.index(ld); lo = page = None
    for p in reversed(insl[max(0, k - 256):k]):   # the writer chain of the table base
        _, w = p.regs_access()
        if not any(p.reg_name(r) == rb for r in w): continue
        if lo is None and p.mnemonic == 'add' and re.fullmatch(rf'{rb}, {rb}, #(0x[0-9a-f]+|\d+)', p.op_str): lo = int(p.op_str.split('#')[1], 0); continue
        if lo is not None and p.mnemonic == 'adrp' and p.op_str.startswith(rb + ','): page = p.operands[1].imm
        break
    else:
        if lo is None and far_base:   # nothing writes the base in the window
            tb = table_base(insl, k, rb, far=True)
            if tb is None: tb = copied_base(insl, k, rb)   # built further back and copied on its way (below)
            if tb is None and forward_base: tb = forward_table_base(insl, k, rb, n)
            if tb is None or tb + 4 * n > len(IMG): return None
            t = [tb + struct.unpack_from('<i', IMG, tb + 4 * i)[0] for i in range(n)]
            fa, fb = insl[0].address, insl[-1].address + 4
            return t if all(fa <= x < fb and x % 4 == 0 for x in t) else None
    if page is None and far_base:
        # The base was built further back and passed through other registers on its way (Super Smash Bros. Ultimate 13.0.5 main+0x2b74458: adrp x7 + add x7,x7,#0x40c
        # 688 instructions before, then mov x30,x7 ... mov x7,x30 around a loop), so the walk back meets a mov. Follow the copies back to the function's start (copied_base);
        # every target must be an instruction of this function. A function-wide search for the one adrp + add pair (table_cands) finds two for x7 there, the other a table of its own
        # further on. Only the last attempt (far_base) gets here, i.e. only a site the rewriter could not handle before
        tb = copied_base(insl, k, rb)
        if tb is None or tb + 4 * n > len(IMG): return None
        t = [tb + struct.unpack_from('<i', IMG, tb + 4 * i)[0] for i in range(n)]
        fa, fb = insl[0].address, insl[-1].address + 4
        return t if all(fa <= x < fb and x % 4 == 0 for x in t) else None
    if page is None: return None
    tb = page + lo
    return [tb + struct.unpack_from('<i', IMG, tb + 4 * i)[0] for i in range(n)]
def jump_zero_extended(insl, j):
    """cmp wS,#N; b.hi exit; and xI,xS,#0xffffffff; ldrsw xE,[xB,xI,lsl #2]; add x18,xE,xB; br x18.
    Mario Tennis Aces 1.0.0 main+0x35837c zero-extends the checked value rather than checking another masked copy. Require straight-line data flow from the guard to the br,
    with no entry past the check, and decoded targets outside that run. Tried after every older recognizer, so previously recognized tables keep their targets."""
    ctx = insl[max(0, j - 16):j + 1]
    add = next((p for p in reversed(ctx[:-1]) if p.mnemonic == 'add' and re.fullmatch(r'x18, x\d+, x\d+', p.op_str)), None)
    if not add: return None
    _, ent, base = add.op_str.split(', '); ka = ctx.index(add)
    ld = next((p for p in reversed(ctx[:ka]) if p.mnemonic == 'ldrsw' and re.fullmatch(rf'{ent}, \[{base}, x\d+, lsl #2\]', p.op_str)), None)
    if not ld: return None
    kl = ctx.index(ld); idx = ld.op_str.split(', ')[2]
    if base in (ent, idx): return None
    mask = next((p for p in reversed(ctx[:kl]) if p.mnemonic == 'and' and re.fullmatch(rf'{idx}, x\d+, #0xffffffff', p.op_str)), None)
    if not mask: return None
    km = ctx.index(mask); src = mask.op_str.split(', ')[1]
    check = next((p for p in reversed(ctx[:km]) if p.mnemonic == 'cmp' and re.fullmatch(rf'w{src[1:]}, #(0x[0-9a-f]+|\d+)', p.op_str)), None)
    if not check: return None
    kc = ctx.index(check); branch = ctx[kc + 1]
    if branch.mnemonic != 'b.hi': return None
    run = ctx[kc:]; head, end = check.address, insl[j].address
    if any(b.address != a.address + 4 for a, b in zip(run, run[1:])): return None
    if head <= branch.operands[0].imm <= end: return None
    # Calls and system calls can overwrite registers without appearing in Capstone's register writes. Reject control flow and traps after the guard.
    if any(p.mnemonic in ('b', 'bl', 'br', 'blr', 'ret', 'cbz', 'cbnz', 'tbz', 'tbnz', 'svc', 'hvc', 'smc', 'brk', 'hlt', 'eret', 'drps') or p.mnemonic.startswith('b.') for p in ctx[kc + 2:-1]): return None
    def writes(p, reg):   # Capstone lists a compare's first operand as written; only its flags change.
        names = [p.reg_name(r) for r in p.regs_access()[1]]
        return p.mnemonic not in ('cmp', 'cmn', 'tst') and any(name is None or name in (reg, 'w' + reg[1:], {'x29': 'fp', 'x30': 'lr'}.get(reg)) for name in names)
    if any(writes(p, src) for p in ctx[kc + 2:km]) or any(writes(p, idx) for p in ctx[km + 1:kl]) or \
       any(writes(p, ent) or writes(p, base) for p in ctx[kl + 1:ka]) or any(writes(p, 'x18') for p in ctx[ka + 1:-1]): return None
    for p in insl:
        if p.mnemonic in ('b', 'bl', 'cbz', 'cbnz', 'tbz', 'tbnz') or p.mnemonic.startswith('b.'):
            if head < p.operands[-1].imm <= end: return None
    if any(head < t <= end for targets in tabjumps.values() for t in targets): return None
    if any(b <= end and b + 4 * width > head + 4 for b, width in jumps.values()): return None
    tb = copied_base(insl, insl.index(ld), base); n = int(check.op_str.split('#')[1], 0) + 1
    if tb is None or tb < 0 or tb + 4 * n > len(IMG): return None
    targets = [tb + struct.unpack_from('<i', IMG, tb + 4 * i)[0] for i in range(n)]
    addresses = {p.address for p in insl}
    return targets if all(t in addresses and not head < t <= end for t in targets) else None
# PEANUTS(upstream-candidate): prove offset tables whose scheduled dispatch exceeds the short lookback.
def jump_scheduled_offsets(insl, j, image, ro, function):
    """Recognize a local unsigned guard and signed, table-relative word entries."""
    if function is None: return None
    fa, fb = function
    ctx = insl[max(0, j - 48):j + 1]
    if ctx[-1].mnemonic != 'br' or ctx[-1].op_str != 'x18': return None

    def writes(p, reg):
        aliases = {reg, 'w' + reg[1:]}
        if reg in ('x29', 'x30'): aliases.add('fp' if reg == 'x29' else 'lr')
        return p.mnemonic not in ('cmp', 'cmn', 'tst') and any(p.reg_name(r) in aliases for r in p.regs_access()[1])

    def writer(reg, before):
        return next((k for k in range(before - 1, -1, -1) if writes(ctx[k], reg)), -1)

    ka = writer('x18', len(ctx) - 1)
    if ka < 0: return None
    add = re.fullmatch(r'x18, (x\d+), (x\d+)', ctx[ka].op_str) if ctx[ka].mnemonic == 'add' else None
    if not add: return None
    ent, base = add.groups()
    kl = writer(ent, ka)
    base_end = ka
    # PEANUTS(upstream-candidate): allow a register copy of the table base (mov xB2, xB) between ldrsw and add (Persona 5 Strikers 1.0.0 main+0x496f20).
    if kl >= 0 and ctx[kl].mnemonic == 'ldrsw':
        kbc = writer(base, ka)
        mc = re.fullmatch(rf'{base}, (x\d+)', ctx[kbc].op_str) if kbc > kl and ctx[kbc].mnemonic == 'mov' else None
        if mc:
            base, base_end = mc.group(1), kbc
    load = re.fullmatch(rf'{ent}, \[{base}, (x\d+), lsl #2\]', ctx[kl].op_str) if kl >= 0 and ctx[kl].mnemonic == 'ldrsw' else None
    if not load: return None
    idx = load.group(1)
    kb = writer(base, base_end)  # PEANUTS: stop before the table-base register copy when present
    if not 0 <= kb < kl: return None
    low = re.fullmatch(rf'{base}, {base}, #(0x[0-9a-f]+|\d+)', ctx[kb].op_str) if ctx[kb].mnemonic == 'add' else None
    kp = writer(base, kb)
    if not low or kp < 0 or ctx[kp].mnemonic != 'adrp': return None
    kg = next((k for k in range(kl - 1, -1, -1) if ctx[k].mnemonic == 'b.hi'), -1)
    if kg < 0: return None
    def writes_flags(p):
        # Capstone 5 omits NZCV writes for these instructions.
        return p.mnemonic in ('msr', 'cfinv', 'rmif', 'setf8', 'setf16') or any(p.reg_name(r) == 'nzcv' for r in p.regs_access()[1])

    kc = next((k for k in range(kg - 1, -1, -1) if writes_flags(ctx[k])), -1)
    bound = re.fullmatch(rf'([wx]){idx[1:]}, #(0x[0-9a-f]+|\d+)', ctx[kc].op_str) if kc >= 0 and ctx[kc].mnemonic == 'cmp' else None
    ki = writer(idx, kl)
    if not bound or ki >= kc: return None
    # A W comparison bounds an X index only if its upper half is known zero.
    if bound.group(1) == 'w' and (ki < 0 or not any(ctx[ki].reg_name(r) == 'w' + idx[1:] for r in ctx[ki].regs_access()[1])):
        return None
    start = min(kc, kp, ki) if bound.group(1) == 'w' else min(kc, kp)
    run = ctx[start:]
    head, end = run[0].address, ctx[-1].address
    if not fa <= head <= end < fb: return None
    if any(b.address != a.address + 4 for a, b in zip(run, run[1:])): return None
    control_flow = {CS_GRP_JUMP, CS_GRP_CALL, CS_GRP_RET, CS_GRP_INT, CS_GRP_IRET}
    if any(control_flow.intersection(p.groups) or p.mnemonic.startswith('bc.') or
           p.mnemonic in ('svc', 'hvc', 'smc', 'brk', 'hlt', 'eret', 'drps', 'udf')
           for k, p in enumerate(run[:-1], start) if k != kg): return None
    for p in insl:
        if p.mnemonic in ('b', 'bl', 'cbz', 'cbnz', 'tbz', 'tbnz') or p.mnemonic.startswith(('b.', 'bc.')):
            if head < p.operands[-1].imm <= end: return None
    table = ctx[kp].operands[1].imm + int(low.group(1), 0)
    count = int(bound.group(2), 0) + 1
    ro_start, ro_size = ro
    if not ro_start <= table <= table + 4 * count <= min(ro_start + ro_size, len(image)): return None
    targets = [table + struct.unpack_from('<i', image, table + 4 * i)[0] for i in range(count)]
    addresses = {p.address for p in insl if fa <= p.address < fb}
    if not all(t in addresses and not head < t <= end for t in targets): return None
    return targets, head


def jump_guarded_paths(insl, j):   # PEANUTS(upstream-candidate): Spyro Reignited Trilogy 1.01 main+0x22eb86c
    """ldrsw xE,[xB,xI,lsl #2]; add x18,xE,xB; br x18, with the bounds check on each path into the load: Spyro Reignited Trilogy 1.01 (Unreal Engine 4.20) main+0x22eb864 is
    reached by two b.ls after cmp w18,#4 and by the fall-through of a third cmp w18,#4; b.hi, and its index was copied far before (mov w0,w18 at +0x22eb7a0, ahead of another
    switch on x0). The address-order walk of check_before_copy stops at a block in between that writes x18 and leaves the function's switch (+0x22eb844). Accepted when every edge
    into the load is such a guard of one register against one bound, and every path back from each guard (direct branches, fall-through, and the function's other switches, each of which
    must be a table of known targets) meets mov wI,wS before a write of either register, a call or the function's start. Tried after every older recognizer, so their sites come out the same"""
    if j < 3: return None
    ld, add = insl[j - 2], insl[j - 1]
    if ld.address + 4 != add.address or add.address + 4 != insl[j].address: return None
    m = re.fullmatch(r'x18, (x\d+), (x\d+)', add.op_str) if add.mnemonic == 'add' else None
    if not m: return None
    ent, rb = m.groups()
    mm = re.fullmatch(rf'{ent}, \[{rb}, x(\d+), lsl #2\]', ld.op_str) if ld.mnemonic == 'ldrsw' else None
    if not mm or rb == ent: return None
    ix, k, L = int(mm.group(1)), j - 2, ld.address
    def branch(p): return p.mnemonic in ('b', 'cbz', 'cbnz', 'tbz', 'tbnz') or p.mnemonic.startswith('b.')
    preds = {}
    for i, p in enumerate(insl):
        if branch(p): preds.setdefault(p.operands[-1].imm, []).append(i)
    def regs_written(p):   # general register numbers p writes, -1 for one capstone cannot name (a compare only sets the flags; capstone names x29 / x30 fp / lr)
        if p.mnemonic in ('cmp', 'cmn', 'tst'): return set()
        out = set()
        for r in p.regs_access()[1]:
            name = {'fp': 'x29', 'lr': 'x30'}.get(p.reg_name(r), p.reg_name(r))
            if not name: out.add(-1)
            elif name[0] in 'wx' and name[1:].isdigit(): out.add(int(name[1:]))   # the flags (nzcv of ands at +0x22eb808), sp, vector registers: not the index
        return out
    def plain_table(i):
        """Targets of the function's other indirect branch at insl[i] in the plain form, a contiguous [mov wI,wS;] cmp wS,#N; b.hi; ldrsw xE,[xB,xI,lsl #2]; add xD,xE,xB; br xD
        with nothing entering past its check (the switch on x0 at +0x22eb7b4, on x18 at +0x22eb720), or a br x18 already resolved; None when not proven"""
        if insl[i].op_str == 'x18' and insl[i].address in tabjumps: return set(tabjumps[insl[i].address])
        if insl[i].op_str == 'x18' and insl[i].address in jumps: base, width = jumps[insl[i].address]; return {base + 4 * z for z in range(width)}   # adr x18; add x18,x18,xI,lsl #2
        if i < 4 or any(b.address != a.address + 4 for a, b in zip(insl[i - 4:i], insl[i - 3:i + 1])): return None
        cm, bh, l2, a2 = insl[i - 4:i]
        ma = re.fullmatch(r'(x\d+), (x\d+), (x\d+)', a2.op_str) if a2.mnemonic == 'add' else None
        if not ma or ma.group(1) != insl[i].op_str or ma.group(2) == ma.group(3): return None
        ml = re.fullmatch(rf'{ma.group(2)}, \[{ma.group(3)}, x(\d+), lsl #2\]', l2.op_str) if l2.mnemonic == 'ldrsw' else None
        mc = re.fullmatch(r'w(\d+), #(0x[0-9a-f]+|\d+)', cm.op_str) if cm.mnemonic == 'cmp' else None
        if not ml or not mc or bh.mnemonic != 'b.hi': return None
        first = cm.address
        if int(ml.group(1)) != int(mc.group(1)):
            mv = insl[i - 5] if i >= 5 and insl[i - 5].address + 4 == cm.address else None
            if mv is None or mv.mnemonic != 'mov' or mv.op_str != f'w{ml.group(1)}, w{mc.group(1)}': return None
            first = mv.address
        if any(first < t <= insl[i].address for t in preds): return None   # an entry that passes by the copy or the check
        tb = table_base(insl, i - 2, ma.group(3), far=True)
        if tb is None: tb = copied_base(insl, i - 2, ma.group(3))
        n2 = int(mc.group(2), 0) + 1
        if tb is None or tb < 0 or tb + 4 * n2 > len(IMG): return None
        return {tb + struct.unpack_from('<i', IMG, tb + 4 * z)[0] for z in range(n2)}
    # every other indirect branch of the function must be a table whose targets are known: each is a predecessor of its targets (and of nothing else)
    tables = []
    for i, p in enumerate(insl):
        if p.mnemonic == 'br' and i != j:
            t = plain_table(i)
            if t is None: return None
            tables.append((i, t))
    for i, t in tables:
        for x in t: preds.setdefault(x, []).append(i)
    if any(t in (add.address, insl[j].address) for t in preds): return None   # nothing enters between the load and the br
    guards = []   # the cmp of each edge into the load
    for i in preds.get(L, []):
        if insl[i].mnemonic != 'b.ls' or i == 0 or insl[i - 1].mnemonic != 'cmp' or insl[i - 1].address + 4 != insl[i].address: return None
        guards.append(i - 1)
    prev = insl[k - 1] if k > 0 and insl[k - 1].address + 4 == L else None
    if prev is not None and prev.mnemonic not in ('b', 'br', 'ret'):   # the load is also reached by falling through
        if prev.mnemonic != 'b.hi' or k < 2 or insl[k - 2].mnemonic != 'cmp' or insl[k - 2].address + 4 != prev.address: return None
        guards.append(k - 2)
    if len(guards) < 2 or len({insl[g].op_str for g in guards}) != 1: return None   # a single guard is the older recognizers' form
    gm = re.fullmatch(r'w(\d+), #(0x[0-9a-f]+|\d+)', insl[guards[0]].op_str)
    if not gm: return None
    src, n = int(gm.group(1)), int(gm.group(2), 0) + 1
    if any(L in t for t in tabjumps.values()): return None
    if src != ix:
        copy = re.compile(rf'w{ix}, w{src}')
        seen, work = set(), list(guards)   # from each guard itself: its own predecessors, not the word before it in address order
        while work:
            i = work.pop()
            if i < 0: return None   # the function's start
            if i in seen: continue
            seen.add(i); p = insl[i]
            if p.mnemonic == 'mov' and copy.fullmatch(p.op_str): continue   # this path copies the checked register into the index
            if p.mnemonic in ('bl', 'blr', 'svc', 'hvc', 'smc'): return None
            if regs_written(p) & {ix, src, -1}: return None
            back = list(preds.get(p.address, []))
            if i > 0 and insl[i - 1].address + 4 == p.address and insl[i - 1].mnemonic not in ('b', 'br', 'ret', 'brk'): back.append(i - 1)
            if not back: return None   # reached by nothing known: the function's start, or code after a gap
            work.extend(back)
    tb = table_base(insl, k, rb, far=True)
    if tb is None: tb = copied_base(insl, k, rb)
    if tb is None or tb < 0 or tb + 4 * n > len(IMG): return None
    targets = [tb + struct.unpack_from('<i', IMG, tb + 4 * z)[0] for z in range(n)]
    addresses = {p.address for p in insl}
    return targets if all(t in addresses and t not in (add.address, insl[j].address) for t in targets) else None
def forward_table_base(insl, k, rb, n):
    """A loop's base initialized after its dispatch in address order (Blasphemous 1.0.8 main+0xae95f8: x17 is set at +0xae96dc, then the block branches backward).
    Used only after every older recognizer failed. Require exactly two writers of the full base in the function, an adjacent adrp + add after the load, no call that can clobber it,
    and no known entry into the add that bypasses the adrp. Other values, 32-bit writes and multiple initializations are unproven and refused."""
    if k < 2 or k + 2 >= len(insl): return None
    guard, branch, load, add, jump = insl[k - 2:k + 3]
    m = re.fullmatch(rf'(x\d+), \[{rb}, x(\d+), lsl #2\]', load.op_str)
    if load.mnemonic != 'ldrsw' or not m or guard.mnemonic != 'cmp': return None
    bound = re.fullmatch(rf'w{m.group(2)}, #(0x[0-9a-f]+|\d+)', guard.op_str)
    if not bound or int(bound.group(1), 0) != n - 1: return None
    if branch.mnemonic != 'b.hi' or add.mnemonic != 'add' or add.op_str != f'x18, {m.group(1)}, {rb}' or jump.mnemonic != 'br' or jump.op_str != 'x18': return None
    if any(b.address != a.address + 4 for a, b in zip(insl[k - 2:k + 3], insl[k - 1:k + 3])): return None
    protected = {p.address for p in insl[k - 1:k + 3]}
    if any(p.mnemonic in ('bl', 'blr') for p in insl) and int(rb[1:]) <= 18: return None
    base_names = {rb, 'w' + rb[1:]} | {alias for alias, reg in {'lr': 'x30', 'fp': 'x29'}.items() if reg == rb}
    writers = [(i, p) for i, p in enumerate(insl) if p.mnemonic not in ('cmp', 'cmn', 'tst') and
               any(p.reg_name(r) in base_names for r in p.regs_access()[1])]
    if len(writers) != 2: return None
    (i, p), (_, q) = writers
    if i <= k or q.address != p.address + 4 or p.mnemonic != 'adrp' or not p.op_str.startswith(rb + ','): return None
    m = re.fullmatch(rf'{rb}, {rb}, #(0x[0-9a-f]+|\d+)', q.op_str) if q.mnemonic == 'add' else None
    if not m: return None
    protected.add(q.address)
    for x in insl:
        if x.mnemonic in ('b', 'bl', 'cbz', 'cbnz', 'tbz', 'tbnz') or x.mnemonic.startswith('b.'):
            if x.operands[-1].imm in protected: return None
    if any(protected.intersection(targets) for targets in tabjumps.values()): return None
    if any(any(base <= x < base + 4 * width for x in protected) for base, width in jumps.values()): return None
    tb = p.operands[1].imm + int(m.group(1), 0)
    if not 0 <= tb <= len(IMG) - 4 * n: return None
    targets = {tb + struct.unpack_from('<i', IMG, tb + 4 * z)[0] for z in range(n)}
    return tb if not protected.intersection(targets) and targets <= {x.address for x in insl} else None
def table_base(insl, k, rb, far=False):
    """Address the table-base register rb holds at insl[k]: its writer chain before k must be add rb,rb,#lo after adrp rb (as in jump_offsets); None otherwise.
    The chain is searched 256 instructions back, or with far to the function's start, through no call when rb is caller-saved (capstone lists only x30 as a call's write; a call between
    means the code before it in address order is not the path that set rb)"""
    lo = None
    for p in reversed(insl[0 if far else max(0, k - 256):k]):
        if far and p.mnemonic in ('bl', 'blr') and num(rb) <= 18: return None   # pyright: ignore[reportOptionalOperand]  # a table base register, always xN
        _, w = p.regs_access()
        if not any(p.reg_name(r) == rb for r in w): continue
        if lo is None and p.mnemonic == 'add' and re.fullmatch(rf'{rb}, {rb}, #(0x[0-9a-f]+|\d+)', p.op_str): lo = int(p.op_str.split('#')[1], 0); continue
        if lo is not None and p.mnemonic == 'adrp' and p.op_str.startswith(rb + ','): return p.operands[1].imm + lo
        return None
    return None
def copied_base(insl, k, rb):
    """Address rb holds at insl[k] when it was built by adrp + add and then only copied between registers (mov xD, xS): the writer chain is walked back in address order to the
    function's start, switching to the source register at each copy, through no call while the register followed is caller-saved; None for any other writer"""
    canon = {'lr': 'x30', 'fp': 'x29'}   # capstone's reg_name calls x30 lr and x29 fp
    lo, r = None, canon.get(rb, rb)
    for p in reversed(insl[:k]):
        if p.mnemonic in ('bl', 'blr') and num(r) <= 18: return None   # pyright: ignore[reportOptionalOperand]  # a table base register, always xN
        _, w = p.regs_access()
        # A write to wN zeroes the upper half of xN too; it is a clobber, never a copy of the 64-bit base.
        if not any(canon.get(p.reg_name(x), p.reg_name(x)).replace('w', 'x', 1) == r for x in w): continue
        ops = [canon.get(o, o) for o in p.op_str.split(', ')]
        if lo is None and p.mnemonic == 'mov' and len(ops) == 2 and ops[0] == r and re.fullmatch(r'x\d+', ops[1]): r = ops[1]; continue
        if lo is None and p.mnemonic == 'add' and len(ops) == 3 and ops[:2] == [r, r] and re.fullmatch(r'#(0x[0-9a-f]+|\d+)', ops[2]): lo = int(ops[2][1:], 0); continue
        if lo is not None and p.mnemonic == 'adrp' and ops[0] == r: return p.operands[1].imm + lo
        return None
    return None
def jump_masked_not(insl, j):
    """A zero-guarded complemented index: tst wS,#M; b.eq exit; mvn wS,wS; and xI,xS,#M; ldrsw xE,[xB,xI,lsl #2]; add x18,xE,xB; br x18.
    Return of the Obra Dinn 1.0.1 main+0x6eea88 / +0x6eeac0 (Unity 2017.4) has seven entries, not eight: M is 7, the tst excludes zero, and the complement maps 1..7 to 6..0.
    Read exactly M entries for a contiguous low-bit mask, only after the older recognizers fail. Straight-line data flow and no entry past the guard are required."""
    ctx = insl[max(0, j - 16):j + 1]
    add = next((p for p in reversed(ctx[:-1]) if p.mnemonic == 'add' and re.fullmatch(r'x18, x\d+, x\d+', p.op_str)), None)
    if not add: return None
    _, ent, base = add.op_str.split(', '); ka = ctx.index(add)
    ld = next((p for p in reversed(ctx[:ka]) if p.mnemonic == 'ldrsw' and re.fullmatch(rf'{ent}, \[{base}, x\d+, lsl #2\]', p.op_str)), None)
    if not ld: return None
    kl = ctx.index(ld); idx = ld.op_str.split(', ')[2]
    if base in (ent, idx): return None
    mask = next((p for p in reversed(ctx[:kl]) if p.mnemonic == 'and' and re.fullmatch(rf'{idx}, x\d+, #(0x[0-9a-f]+|\d+)', p.op_str)), None)
    if not mask: return None
    km = ctx.index(mask)
    if km < 3: return None
    _, src, imm = mask.op_str.split(', '); n = int(imm[1:], 0)
    if not n or n & (n + 1) or n > 0xffffffff: return None
    test, branch, invert = ctx[km - 3:km]
    if test.mnemonic != 'tst' or test.op_str != f'w{src[1:]}, {imm}' or branch.mnemonic != 'b.eq' or \
       invert.mnemonic != 'mvn' or invert.op_str != f'w{src[1:]}, w{src[1:]}': return None
    run = ctx[km - 3:]
    if any(b.address != a.address + 4 for a, b in zip(run, run[1:])): return None
    head, end = test.address, insl[j].address
    if head <= branch.operands[0].imm <= end: return None
    def writes(p, reg):
        if p.mnemonic in ('cmp', 'cmn', 'tst'): return False
        if p.mnemonic in ('bl', 'blr') and int(reg[1:]) <= 18: return True
        return any(p.reg_name(r).replace('w', 'x', 1) == reg for r in p.regs_access()[1])
    if any(writes(p, idx) for p in ctx[km + 1:kl]) or any(writes(p, ent) for p in ctx[kl + 1:ka]) or \
       any(writes(p, base) for p in ctx[kl + 1:ka + 1]) or any(writes(p, 'x18') for p in ctx[ka + 1:-1]): return None
    if any(p.mnemonic in ('b', 'bl', 'br', 'blr', 'ret', 'cbz', 'cbnz', 'tbz', 'tbnz') or p.mnemonic.startswith('b.') for p in ctx[km + 1:-1]): return None
    for p in insl:
        if p.mnemonic in ('b', 'bl', 'cbz', 'cbnz', 'tbz', 'tbnz') or p.mnemonic.startswith('b.'):
            if head < p.operands[-1].imm <= end: return None
    if any(head < t <= end for targets in tabjumps.values() for t in targets): return None
    if any(b <= end and b + 4 * width > head + 4 for b, width in jumps.values()): return None
    tb = copied_base(insl, insl.index(ld), base)
    if tb is None or tb < 0 or tb + 4 * n > len(IMG): return None
    targets = [tb + struct.unpack_from('<i', IMG, tb + 4 * i)[0] for i in range(n)]
    addresses = {p.address for p in insl}
    return targets if all(t in addresses and not head < t <= end for t in targets) else None
def jump_adr_offsets(insl, j):
    """Entries relative to an adr rather than to the table (Tears of the Kingdom main+0x393bb0): cmp w0,#5; b.hi; ...; adr x18,#L; ldrsw x1,[x17,x0,lsl #2];
    add x18,x18,x1; br x18 → target = L + entry, with the table base x17 from adrp + add. Tried only where jump_offsets finds nothing. Returns all targets, or None if not recognized"""
    ctx = insl[max(0, j - 16):j]
    add = next((p for p in reversed(ctx) if p.mnemonic == 'add' and re.fullmatch(r'x18, x\d+, x\d+', p.op_str)), None)
    if not add: return None
    ka = ctx.index(add); ops = add.op_str.split(', ')[1:]
    for e, a in (ops, ops[::-1]):   # e = the loaded entry, a = the adr base
        ld = next((p for p in reversed(ctx[:ka]) if p.mnemonic == 'ldrsw' and re.fullmatch(rf'{e}, \[x\d+, x\d+, lsl #2\]', p.op_str)), None)
        wa = next((p for p in reversed(ctx[:ka]) if any(p.reg_name(r) == a for r in p.regs_access()[1])), None)   # the nearest writer of a
        if not ld or not wa or wa.mnemonic != 'adr': continue
        tb_reg, ix = re.fullmatch(rf'{e}, \[(x\d+), x(\d+), lsl #2\]', ld.op_str).groups()
        idx, cmp = {'w' + ix}, None   # the index and the registers copied into it (main+0x596d30: cmp w15,#8; b.hi; mov w16,w15; ...; ldrsw x0,[x17,x16,lsl #2])
        for p in reversed(ctx[:ctx.index(ld)]):   # walk back from the load to the bounds check
            m = re.fullmatch(r'(w\d+), (w\d+)', p.op_str) if p.mnemonic == 'mov' else None
            if m and m.group(1) in idx: idx.remove(m.group(1)); idx.add(m.group(2)); continue
            # A check of the full xN index bounds the same table (DRAGON QUEST I & II main+0x30ee50c: cmp x9,#4).
            m = re.fullmatch(r'([wx]\d+), #(0x[0-9a-f]+|\d+)', p.op_str) if p.mnemonic == 'cmp' else None
            if m and 'w' + m.group(1)[1:] in idx: cmp = p; break
            # the index changes after the check; only general registers count: Mario Kart World main+0xea494 loads ldr s1,[x18,#0xc] between the check of w1 and the load, and s1 is not w1
            if any(p.reg_name(r)[0] in 'wx' and 'w' + p.reg_name(r)[1:] in idx for r in p.regs_access()[1]): return None
        if cmp is None: return None
        n, at = int(cmp.op_str.split('#')[1], 0) + 1, wa.operands[1].imm
        def targets(tb): return [at + struct.unpack_from('<i', IMG, tb + 4 * i)[0] for i in range(n)] if 0 <= tb and tb + 4 * n <= len(IMG) else None
        tb = table_base(insl, insl.index(ld), tb_reg)
        if tb is not None: return targets(tb)
        # The base register was loaded further away (main+0x5f2a9c: hoisted out of the dispatch block): take every adrp + add pair in the function that builds it,
        # and accept the table only if exactly one candidate makes every target an instruction of this function
        fa, fb = insl[0].address, insl[-1].address + 4
        ok = [tb for tb in table_cands(insl, tb_reg) if (t := targets(tb)) and all(fa <= x < fb and x % 4 == 0 for x in t)]
        return targets(ok[0]) if len(ok) == 1 else None
    return None
def table_cands(insl, rb):
    """Every address an adrp rb + add rb,rb,#lo pair in the function builds, sorted"""
    cands = set()
    for k, p in enumerate(insl):
        if p.mnemonic != 'adrp' or not p.op_str.startswith(rb + ','): continue
        q = next((x for x in insl[k + 1:k + 9] if any(x.reg_name(r) == rb for r in x.regs_access()[1])), None)
        m = re.fullmatch(rf'{rb}, {rb}, #(0x[0-9a-f]+|\d+)', q.op_str) if q is not None and q.mnemonic == 'add' else None
        if m: cands.add(p.operands[1].imm + int(m.group(1), 0))
    return sorted(cands)
def masked_table(insl, j, fa, fb):
    """An offset table whose bound is checked on a masked copy of the index and whose index is masked again from the source (DRAGON BALL FighterZ main+0x252b78,
    Unreal Engine 4 on SDK 4.5: and w18,w8,#0xffff; cmp w18,#0x10; b.hi L; and x18,x8,#0xffff; ldrsw x18,[x14,x18,lsl #2]; add x18,x18,x14; br x18). jump_solver
    keeps the bound on w18 only, so the re-masked x18 reads as 65,536 entries. → the targets, or None: the same register and mask on both, the b.hi right after the
    cmp, the table base an adrp + add in the 16 instructions before, every target an instruction of [fa, fb)"""
    ctx = insl[max(0, j - 16):j]
    if len(ctx) < 4: return None
    ld, ad = ctx[-2], ctx[-1]
    m = re.fullmatch(r'x18, \[(x\d+), x18, lsl #2\]', ld.op_str) if ld.mnemonic == 'ldrsw' else None
    if not m or ad.mnemonic != 'add' or ad.op_str != f'x18, x18, {m[1]}': return None
    tb_reg = m[1]
    mk = next((p for p in reversed(ctx[:-2]) if p.mnemonic == 'and' and p.op_str.startswith('x18, x')), None)
    mm = re.fullmatch(r'x18, x(\d+), #(0x[0-9a-f]+|\d+)', mk.op_str) if mk else None
    if not mm: return None
    src, mask = mm[1], int(mm[2], 0)
    k = ctx.index(mk); n = None
    for a, b, c in zip(ctx[:k], ctx[1:k], ctx[2:k]):
        ma = re.fullmatch(r'(w\d+), w(\d+), #(0x[0-9a-f]+|\d+)', a.op_str) if a.mnemonic == 'and' else None
        if not ma or ma[2] != src or int(ma[3], 0) != mask: continue
        mc = re.fullmatch(rf'{ma[1]}, #(0x[0-9a-f]+|\d+)', b.op_str) if b.mnemonic == 'cmp' else None
        if mc and c.mnemonic == 'b.hi': n = int(mc[1], 0) + 1
    if not n or n > 4096: return None
    page = lo = None
    for p in reversed(ctx[:-2]):
        if lo is None and p.mnemonic == 'add' and p.op_str.startswith(f'{tb_reg}, {tb_reg}, #'): lo = p.operands[2].imm
        elif lo is not None and p.mnemonic == 'adrp' and p.op_str.startswith(f'{tb_reg}, '): page = p.operands[1].imm; break
    if page is None: return None
    tb = page + lo
    if tb < 0 or tb + 4 * n > len(IMG): return None
    tgt = [tb + struct.unpack_from('<i', IMG, tb + 4 * i)[0] for i in range(n)]
    at = {p.address for p in insl}
    if not all(fa <= t < fb and t in at for t in tgt): return None
    print(f'jump table {insl[j].address:x}: {n} entries from a masked index (masked_table)')
    return tgt
def jump_masked_pred(insl, j):
    """The offset-table form whose bounds check is on a masked copy of the index made in the block itself, while the index register was masked in the one block that branches here
    (FINAL FANTASY CRYSTAL CHRONICLES Remastered Edition 1.0.0 main+0x2d103cc: and x6,x17,#0x7ff; ubfx w18,w17,#0xb,#2; cbz w18,#0x2d103b8 at main+0x2d1024c, then at main+0x2d103b8
    and w18,w17,#0x7ff; cmp w18,#3; b.hi; ldrsw x18,[x27,x6,lsl #2]; add x18,x18,x27; br x18, with x27 from adrp + add 1,500 instructions back). Its neighbour main+0x2d10590
    (predecessor main+0x2d102d4: and x6,x17,#0x7ff; ...; cbz w18,#0x2d10548) builds the base and moves registers inside the block: and w18,w17,#0x7ff; cmp w18,#3; b.hi; adrp x24 +
    add x24,x24,#0x88c; mov x22,x30; ldrsw x18,[x24,x6,lsl #2]; add x18,x18,x24; then 10 register moves before br x18. The two ands give the same value (a mask below 2^32 makes the
    64-bit and equal to the zero-extended 32-bit one), so the check bounds the index. Accepted only when the block, at most 32 instructions, is and wC,wS,#M; cmp wC,#N; b.hi, then
    straight-line code (no branch, call or return) holding the ldrsw and the add, with the index unchanged from the b.hi to the load, the base unchanged and x18 untouched from the load
    to the add and x18 untouched from the add to the br; the block is entered by branches alone (the instruction before it is b / br / ret, and no branch lands inside it after its and, nor any jump table already resolved in the function anywhere in it),
    and every branch to it follows, within its own straight-line run, "and xI, xS, #M" with the check's source and mask and neither register written in between. The table base is found
    as jump_offsets' far_base finds it, and every target must be an instruction of the function. Tried only after every other form has failed, so sites that rewrote before come out
    the same. Returns all targets, or None if not recognized"""
    def is_branch(p): return p.mnemonic in ('b', 'cbz', 'cbnz', 'tbz', 'tbnz') or p.mnemonic.startswith('b.')
    def is_cf(p): return is_branch(p) or p.mnemonic in ('br', 'blr', 'bl', 'ret')
    def writes(p):   # capstone lists a compare's first operand as written; it only sets the flags
        return set() if p.mnemonic in ('cmp', 'cmn', 'tst') else {num({'lr': 'x30', 'fp': 'x29'}.get(p.reg_name(r), p.reg_name(r))) for r in p.regs_access()[1]}
    kh = next((q for q in range(j - 1, max(0, j - 32) - 1, -1) if is_cf(insl[q])), None)   # the block's b.hi: the nearest control flow before the br
    if kh is None or kh < 3 or insl[kh].mnemonic != 'b.hi': return None
    k, a_, c_ = kh - 2, insl[kh - 2], insl[kh - 1]
    ma = re.fullmatch(r'(w\d+), (w\d+), #(0x[0-9a-f]+|\d+)', a_.op_str) if a_.mnemonic == 'and' else None
    mc = re.fullmatch(r'(w\d+), #(0x[0-9a-f]+|\d+)', c_.op_str) if c_.mnemonic == 'cmp' else None
    if not (ma and mc and ma.group(1) == mc.group(1)): return None
    if any(insl[q + 1].address != insl[q].address + 4 for q in range(k - 1, j)): return None   # an undecodable word may hide a write or a branch
    kl = next((q for q in range(kh + 1, j) if insl[q].mnemonic == 'ldrsw' and insl[q].op_str.startswith('x18, ')), None)
    ml = re.fullmatch(r'x18, \[(x\d+), x(\d+), lsl #2\]', insl[kl].op_str) if kl is not None else None
    if not ml: return None
    rb, ix = ml.group(1), int(ml.group(2))
    src, mask, n = num(ma.group(2)), int(ma.group(3), 0), int(mc.group(2), 0) + 1
    if ix in (src, num(ma.group(1)), 18) or num(rb) in (ix, 18) or mask >> 32: return None
    if any(ix in writes(p) for p in insl[kh + 1:kl]): return None   # the index changes between the check and the load
    ka = next((q for q in range(kl + 1, j) if 18 in writes(insl[q])), None)   # the first write of x18 after the load must be the add
    if ka is None or insl[ka].mnemonic != 'add' or insl[ka].op_str != f'x18, x18, {rb}': return None
    if any(num(rb) in writes(p) for p in insl[kl + 1:ka]) or any(18 in writes(p) for p in insl[ka + 1:j]): return None
    if insl[k - 1].mnemonic not in ('b', 'br', 'ret'): return None   # no fall-through into the block
    brs = [q for q, p in enumerate(insl) if (is_branch(p) or p.mnemonic == 'bl') and p.operands[-1].type == ARM64_OP_IMM]
    into = {insl[q].operands[-1].imm for q in brs}
    if any(p.address in into for p in insl[k + 1:j + 1]): return None   # a branch into the block past its and
    tabs = {t for tgt in tabjumps.values() for t in tgt}   # a jump table already resolved in this function may land anywhere in the block, with any index value
    def table_target(a): return a in tabs or any(b <= a < b + 4 * w for b, w in jumps.values())
    if any(table_target(p.address) for p in insl[k:j + 1]): return None
    preds = [q for q in brs if insl[q].operands[-1].imm == a_.address]
    if not preds or any(insl[q].mnemonic == 'bl' for q in preds): return None
    for q in preds:   # each predecessor must have masked the index the same way, in its own straight-line run
        for i in range(q - 1, max(0, q - 16) - 1, -1):
            p = insl[i]
            m = re.fullmatch(r'([xw]\d+), ([xw]\d+), #(0x[0-9a-f]+|\d+)', p.op_str) if p.mnemonic == 'and' else None
            if m and num(m.group(1)) == ix:
                if num(m.group(2)) != src or int(m.group(3), 0) != mask: return None
                if any(x.address in into or table_target(x.address) for x in insl[i + 1:q + 1]): return None   # a direct branch, call or table must not bypass the mask
                if any(insl[z + 1].address != insl[z].address + 4 for z in range(i, q)): return None
                break
            if is_cf(p) or writes(p) & {ix, src}: return None
        else: return None
    tb = copied_base(insl, kl, rb)   # follows adrp + add too, rejecting wN clobbers of xN and calls through volatile bases
    if tb is None or tb < 0 or tb + 4 * n > len(IMG): return None
    t = [tb + struct.unpack_from('<i', IMG, tb + 4 * i)[0] for i in range(n)]
    addresses = {p.address for p in insl}
    return t if all(x in addresses for x in t) else None
def tail_call_at_end(insl, j):
    """The br x18 is an indirect tail call, not a jump table: the last write of x18 before it is a plain pointer load and the br ends the function. Ace Attorney Investigations Collection
    (Unity 2022.3 IL2CPP) main+0x1d271bc: ldr x18,[x0,#0x18]; ...; ldr x16,[sp]; ...; br x18, a thunk that moves stack arguments and jumps to the method pointer at +0x18"""
    if j + 1 != len(insl): return False
    for p in reversed(insl[:j]):
        if 'x18' not in [p.reg_name(r) for r in p.regs_access()[1]]: continue
        return p.mnemonic == 'ldr' and bool(re.fullmatch(r'x18, \[(x\d+|sp)(, #(0x[0-9a-f]+|\d+))?\]', p.op_str))
    return False
def tail_call(insl, j):
    """Keep the terminal rule, which proves no frame. A br x18 with code after it is a tail call only when the frame is provably gone: a jump inside a function needs that function's frame.
    A wrong accept is silent, where a rejection stops at `jump table <addr>`, so anything not proven here is rejected. Two forms (Warm Snow and Ori and the Blind Forest, Unity IL2CPP):
    a 16-byte thunk, stp x29,x30,[sp,#-0x10]!; mov x29,sp, only guards and argument moves, its error blocks after the br; or an ordinary function, sub sp,sp,#N first and add sp,sp,#N right
    before the br, the pair saved to and restored from one slot, whose body may branch and call (lazy init, loops) and whose other paths may follow the br. Either way nothing writes sp, x29
    or x30 on the way, no stack store touches the pair, and from the restore to the br every path runs straight"""
    if j + 1 == len(insl): return tail_call_at_end(insl, j)
    if j < 4 or any(b.address != a.address + 4 for a, b in zip(insl, insl[1:])): return False
    writes = lambda p: {p.reg_name(r) for r in p.regs_access()[1]}
    cond = lambda p: p.mnemonic in ('cbz', 'cbnz', 'tbz', 'tbnz') or p.mnemonic.startswith('b.')
    # The last write of x18 is a plain pointer load
    load = next((k for k in range(j - 1, -1, -1) if writes(insl[k]) & {'x18', 'w18'}), None)
    if load is None or insl[load].mnemonic not in ('ldr', 'ldp') or not re.fullmatch(r'x18, (x\d+, )?\[(x\d+|sp)(, #(0x[0-9a-f]+|\d+))?\]', insl[load].op_str): return False
    # The frame. disp is the saved pair's offset from sp
    thunk = insl[0].mnemonic == 'stp' and insl[0].op_str == 'x29, x30, [sp, #-0x10]!'
    if thunk:
        if insl[1].mnemonic != 'mov' or insl[1].op_str != 'x29, sp': return False
        if insl[j - 1].mnemonic != 'ldp' or insl[j - 1].op_str != 'x29, x30, [sp], #0x10': return False
        restore, start, disp, saved, fp_set = j - 1, 2, 0, True, True
    else:
        sub, add = (re.fullmatch(r'sp, sp, #(0x[0-9a-f]+|\d+)', p.op_str) if p.mnemonic == m else None for p, m in ((insl[0], 'sub'), (insl[j - 1], 'add')))
        if not sub or not add or int(sub[1], 0) != int(add[1], 0): return False
        restore = next((k for k in range(j - 2, 0, -1) if insl[k].mnemonic == 'ldp' and re.fullmatch(r'x29, x30, \[sp(, #(0x[0-9a-f]+|\d+))?\]', insl[k].op_str)), None)
        if restore is None: return False
        disp = insl[restore].operands[-1].mem.disp
        if disp < 0 or disp + 16 > int(sub[1], 0): return False
        start, saved, fp_set = 1, False, False
    tail = min(load, restore)   # no call or jump from here on
    after_br = insl[j].address
    setup_end = insl[start].address   # no branch re-enters the frame's setup: raised as the setup is walked
    targets = []
    guarded = False
    for k in range(start, j - 1):   # the body and the epilogue; j - 1 is the frame's last restore or add sp
        p = insl[k]
        if k == restore: continue
        if cond(p) or p.mnemonic == 'b':
            t = p.operands[-1].imm
            if not saved or k >= restore or p.mnemonic == 'b' and k >= tail: return False
            if t > after_br: guarded = True
            elif thunk: return False
            targets.append(t)
            continue
        if p.mnemonic in ('bl', 'blr'):
            # A saved x30, and x18 not live across the call
            if thunk or not saved or k >= tail: return False
            continue
        if p.mnemonic in ('br', 'ret', 'udf', 'brk', 'hlt', 'svc', 'hvc', 'smc', 'msr', 'sys', 'dc', 'ic'): return False
        w = writes(p)
        if w & {'sp', 'wsp', 'lr', 'x30', 'w30'}: return False
        if w & {'fp', 'x29', 'w29'}:
            sets_fp = p.op_str == 'x29, sp' and not disp if p.mnemonic == 'mov' else p.mnemonic == 'add' and p.op_str.startswith('x29, sp, #') and p.operands[2].imm == disp
            if k > restore or fp_set or not saved or not sets_fp: return False
            fp_set = True
            setup_end = insl[k + 1].address
            continue
        if not saved and p.mnemonic == 'stp' and p.op_str == insl[restore].op_str:
            saved = True
            setup_end = insl[k + 1].address
            continue
        if '[' not in p.op_str or p.mnemonic.startswith(('ldr', 'ldur', 'ldp', 'ldar', 'prfm')): continue
        # regs_access does not report memory writes, so a stack store's bytes are checked against the saved pair. A register offset is unproven. A store through another base can
        # alias it only through a pointer to the frame's own pair, which no compiled code holds; a function that calls out cannot prove that of its callees either, so only the thunk rejects them
        if k > restore or p.mnemonic not in ('str', 'strb', 'strh', 'stur', 'sturb', 'sturh', 'stp') or p.writeback: return False
        mem = p.operands[-1].mem
        base = p.reg_name(mem.base)
        if base not in ('sp', 'fp', 'x29'):
            if thunk: return False
            continue
        if mem.index or base != 'sp' and not fp_set: return False
        at = mem.disp + (disp if base != 'sp' else 0)
        size = {'b': 1, 'h': 2}.get(p.mnemonic[-1]) or {'x': 8, 'w': 4, 'q': 16, 'd': 8, 's': 4, 'h': 2, 'b': 1}.get(p.reg_name(p.operands[0].reg)[0], 8)
        if p.mnemonic == 'stp': size *= 2
        if at < 0 or at < disp + 16 and at + size > disp: return False
    if not saved: return False
    # What follows the br never comes back to a place whose stack it cannot vouch for. A thunk's is error blocks entered by a guard, leaving through a call or a trap; a function's may be any of its other paths
    suffix = insl[j + 1:]
    leaves = False
    for p in suffix:
        if p.mnemonic == 'bl':
            if insl[0].address <= p.operands[-1].imm <= insl[-1].address: return False
            leaves = True
        elif (cond(p) or p.mnemonic == 'b') and p.operands[-1].imm <= after_br: return False
    if thunk and (not guarded or not leaves or suffix[-1].mnemonic not in ('bl', 'udf', 'b') or any(p.mnemonic in ('ret', 'br', 'blr') for p in suffix)): return False
    # Nothing re-enters the frame's setup, or lands past the restore: the frame's end is what the proof rests on. A guard may skip a reload of x18 (Subnautica main+0x24f210 through x2)
    return not any(t < setup_end or insl[restore].address < t <= after_br for t in targets)

def jump_bytes_far(insl, j):
    """The byte / halfword table form with its add further back (Octopath Traveler 0 main+0x37f9bc8: adr x18,#L; ldrb w0,[x17,x15]; add x18,x18,x0,lsl #2, then 17 register moves before br x18).
    Up to 32 instructions back, and x18 must not change between the add and the br. Tried only where the 16-instruction search and the offset forms find nothing. Returns (base, width) or None"""
    ctx = insl[max(0, j - 32):j]
    for k in range(len(ctx) - 1, -1, -1):
        p = ctx[k]
        if p.mnemonic == 'add' and p.op_str.startswith('x18, x18,') and 'lsl #2' in p.op_str: break
        if any(p.reg_name(r) == 'x18' for r in p.regs_access()[1]): return None
    else: return None
    rn = p.reg_name(p.operands[2].reg); idx = {'lr': 30, 'fp': 29}.get(rn, num(rn))
    base = next((q.operands[1].imm for q in reversed(ctx[:k]) if q.mnemonic == 'adr' and q.op_str.startswith('x18,')), None)
    ld = next((q for q in reversed(ctx[:k]) if q.mnemonic in ('ldrb', 'ldrsb', 'ldrh', 'ldrsh') and num(q.reg_name(q.operands[0].reg)) == idx), None)
    if base is None or ld is None: return None
    return base, 256 if ld.mnemonic in ('ldrb', 'ldrsb') else half_count(insl, ld, base) or 65536
def half_count(insl, ld, base):
    """Landing pads a halfword table needs (ldrh wE,[xT,xI,lsl #1]; ...; adr x18,#L; add x18,x18,xE,lsl #2; br x18: target = L + 4 × entry). site_br gives every possible entry a pad,
    65,536 of them (768 KB), whatever the switch's size: Animal Crossing: New Horizons 3.0.3 main has 51 such tables, 40 MB, which put its patch area's end beyond the ±128 MB a B reaches
    (a B() assertion at its spin waits), and Tears of the Kingdom's main has 11. The table is read as jump_adr_offsets reads one: the index's bounds check (following register copies),
    then the table base from adrp + add, or the one candidate in the function whose every target is an instruction of it → the largest entry + 1, or None (all 65,536, as before).
    Byte tables keep their 256 pads (3 KB)"""
    m = re.fullmatch(r'w\d+, \[(x\d+), [wx](\d+), (?:lsl|uxtw) #1\]', ld.op_str) if ld.mnemonic == 'ldrh' else None
    if not m: return None
    tb_reg, k = m.group(1), insl.index(ld)
    idx, cmp = {'w' + m.group(2)}, None
    for p in reversed(insl[max(0, k - 32):k]):   # walk back from the load to the bounds check
        mm = re.fullmatch(r'(w\d+), (w\d+)', p.op_str) if p.mnemonic == 'mov' else None
        if mm and mm.group(1) in idx: idx.add(mm.group(2)); continue
        mm = re.fullmatch(r'(w\d+), #(0x[0-9a-f]+|\d+)', p.op_str) if p.mnemonic == 'cmp' else None
        if mm and mm.group(1) in idx: cmp = p; break
        if any('w' + p.reg_name(r)[1:] in idx for r in p.regs_access()[1]): return None   # the index changes after the check
    kc = insl.index(cmp) if cmp is not None else -1
    if kc < 0 or insl[kc + 1].mnemonic not in ('b.hi', 'b.hs', 'b.cs'): return None   # only a compare that guards the dispatch bounds the index (b.hs: one entry more than needed)
    n = int(cmp.op_str.split('#')[1], 0) + 1
    fa, fb = insl[0].address, insl[-1].address + 4
    def entries(tb): return struct.unpack_from(f'<{n}H', IMG, tb) if 0 <= tb and tb + 2 * n <= len(IMG) else None
    def fits(e): return e is not None and all(fa <= base + 4 * x < fb for x in e)
    tb = table_base(insl, k, tb_reg)
    if tb is None:
        ok = [c for c in table_cands(insl, tb_reg) if fits(entries(c))]
        tb = ok[0] if len(ok) == 1 else None
    e = entries(tb) if tb is not None else None
    return max(e) + 1 if fits(e) else None
def disasm_fn(fa, fb):
    """A function's instructions. Capstone stops at the first word it cannot decode, so go on after it: Monster Hunter Rise main+0x6b34540 is a trap word (0xe7ffdefe)
    in the middle of a function, and the br x18 jump table after it (main+0x6b346d0) was never seen"""
    out, a = [], fa
    while a < fb:
        l = list(md.disasm(bytes(IMG[a:fb]), a))
        out += l; a = (l[-1].address + 4 if l else a) + 4
    return out
# Text with no unwind entry is one function to func_of. FINAL FANTASY RESONANCE 1.0.1 main (Unreal Engine 5.6.1) has 82 MB of it (main+0x6c5008 to +0x59220c0) beside the 6.65 MB before its
# first FDE: disassembled with details at once, it took 100 GB of memory and the rewrite never finished on a 16 GB Mac. A function longer than BIG_FN is analysed in pieces of about PIECE
# bytes, cut only right after an unconditional ret / br / b where no conditional branch and no b within ±PIECE_B crosses: a window, a jump table's context (the bounds check's branch
# and the table base before it) and a retry block reach each other by fall-through or by such branches, so each lies within one piece. Farther b / bl that cross a cut (calls and
# tail calls) are checked once every piece is done: none may land inside a window or a retry block (far_into). With b up to 1 MB counted, tail calls between neighbouring functions left
# 21,385 cut points in that 82 MB and pieces of up to 6.5 MB (about 4 GB while disassembled); with 64 KB, 185,228 points and none over PIECE
BIG_FN, PIECE, PIECE_B = 0x40000, 0x40000, 0x10000
def pieces(fa, fb):
    """[(start, end)] covering [fa, fb), and the far b / bl in it as [(site, target)]"""
    from array import array
    n = (fb - fa) // 4
    w = memoryview(bytes(IMG[fa:fa + 4 * n])).cast('I')
    cross = array('i', bytes(4 * (n + 2))); far = []
    for i in range(n):
        x = w[i]; t = x >> 24
        if t == 0x54 and not x & 0x10 or t & 0x7E == 0x34: d = (x >> 5) & 0x7FFFF; d -= (d & 0x40000) << 1   # b.cond, cbz / cbnz
        elif t & 0x7E == 0x36: d = (x >> 5) & 0x3FFF; d -= (d & 0x2000) << 1                                  # tbz / tbnz
        elif t & 0x7C == 0x14:                                                                                # b, bl
            d = x & 0x3FFFFFF; d -= (d & 0x2000000) << 1
            if t & 0x80 or 4 * abs(d) > PIECE_B: far.append((fa + 4 * i, fa + 4 * (i + d))); continue
        else: continue
        lo, hi = max(min(i, i + d), -1), min(max(i, i + d), n)   # the branch crosses the cut before instruction k when lo < k <= hi
        cross[lo + 1] += 1; cross[hi + 1] -= 1
    cand, c = [], 0
    for k in range(n):
        c += cross[k]
        x = w[k - 1] if k else 0
        if k and not c and (x & 0xFFFFFC1F in (0xD65F0000, 0xD61F0000) or x >> 26 == 0x05): cand.append(k)   # after ret / br / b, nothing crossing
    cuts, s = [], 0
    while s + PIECE // 4 < n:
        j = bisect.bisect_right(cand, s + PIECE // 4) - 1
        if j < 0 or cand[j] <= s: j = bisect.bisect_right(cand, s + PIECE // 4)
        if j >= len(cand): break
        s = cand[j]; cuts.append(s)
    b = [0] + cuts + [n]
    return [(fa + 4 * p, fa + 4 * q) for p, q in zip(b, b[1:])], far
funcs = sorted({func_of(a) for a, (k, _) in kinds.items() if k == 'x18'})
far_into, rmid_all = [], set()
if any(fb - fa > BIG_FN for fa, fb in funcs):
    sites18 = sorted(a for a, (k, _) in kinds.items() if k == 'x18'); split = []
    for fa, fb in funcs:
        if fb - fa <= BIG_FN: split.append((fa, fb)); continue
        ps, far = pieces(fa, fb); far_into += far
        split += [(p, q) for p, q in ps if bisect.bisect_left(sites18, p) < bisect.bisect_left(sites18, q)]   # the pieces that hold x18 sites
        print(f'function {fa:#x}..{fb:#x} ({(fb - fa) / 2**20:.2f} MB, no unwind entries) analysed in {len(ps)} pieces')
    funcs = split
# PEANUTS(upstream-candidate): the functions in worker processes (in_parallel). Each is analysed on its own and returns addresses, not capstone objects; the
# results are taken in the functions' order, and what crosses functions is done here as before: the windows and retry blocks decoded again (dis), the checks
# against every earlier function's windows and retry blocks, the jump tables merged in order. A few jump table forms (jump_masked_pred, jump_masked_not,
# jump_zero_extended, forward_table_base) read the tables found in earlier functions: a worker notes any read of its tables (Tracked), and such a function is
# analysed again here with every earlier table, so the output is the same as one process's. Before: every function in one process (Minecraft Dungeons II main)
MAIN_PID = os.getpid()
class Tracked(dict):
    """jumps / tabjumps in a worker: notes a read of the whole table (read), which in one process would also see the earlier functions' tables"""
    read = False
    def values(self): self.read = True; return super().values()
    def items(self): self.read = True; return super().items()
    def keys(self): self.read = True; return super().keys()
    def __iter__(self): self.read = True; return super().__iter__()
# PEANUTS(upstream-candidate): actual unwind extents for the scheduled resolver.
scheduled_bounds = None
select_ends = None   # nxnative 0b5fd602: unwind extents for the stack-free x18 CSEL rewrite

def analyse_fn(fa, fb):
    """One function's windows (addresses), retry blocks ([(addresses, fall-through)] pairs), retry block interiors, tail call br, jump tables [(br, entry)] in order, and
    whether it read the tables of other functions (a worker only)"""
    global jumps, tabjumps, scheduled_bounds, select_ends  # PEANUTS(upstream-candidate)
    if os.getpid() != MAIN_PID: jumps, tabjumps = Tracked(), Tracked()   # a worker: only this function's tables, and a note of any read (Tracked)
    own_j, own_t = len(jumps), len(tabjumps)
    insl = disasm_fn(fa, fb)
    ws = find_windows(insl)
    done, tails, rets = set(), [], []
    scheduled_dispatches = {}  # PEANUTS(upstream-candidate): return dispatch windows to the parent
    selects = {}               # nxnative 0b5fd602: x18 CSELs rewritten without a guest stack spill
    by_address = None
    for wseg in ws:
        done |= {x.address for x in wseg}
    for j, ins in enumerate(insl):
        if ins.mnemonic == 'csel' and ins.address not in done:
            if select_ends is None: select_ends = dict(nso_code.fde_ranges(IMG))
            fe = select_ends.get(fa)
            if fe is not None and ins.address < fe <= fb:
                if arg := select_x18(ins):
                    if by_address is None: by_address = {p.address: p for p in insl}
                    t = select_scratch(ins.address, by_address, fe, arg[0])
                    if t is not None: selects[ins.address] = arg, t
        if ins.mnemonic == 'br' and ins.op_str == 'x18':
            base = width = None
            # 16 instructions back, as for the offset-table form: Hades main+0x1135d0 has six vector moves between the add and the br, which put its adr x18 nine back
            ctx = insl[max(0, j - 16):j]
            for p in reversed(ctx):
                if p.mnemonic == 'adr' and p.op_str.startswith('x18,'): base = p.operands[1].imm; break
            for p in reversed(ctx):
                if p.mnemonic == 'add' and p.op_str.startswith('x18, x18,') and 'lsl #2' in p.op_str:
                    # capstone names x30 'lr' (and x29 'fp'): Age of Calamity main+0x1382160 indexes with add x18,x18,x30,lsl #2 after ldrb w30,[x14,x12]
                    rn = p.reg_name(p.operands[2].reg); idx = {'lr': 30, 'fp': 29}.get(rn, num(rn))
                    for q in reversed(ctx):
                        if q.mnemonic in ('ldrb', 'ldrsb') and num(q.reg_name(q.operands[0].reg)) == idx: width = 256
                        if q.mnemonic in ('ldrh', 'ldrsh') and num(q.reg_name(q.operands[0].reg)) == idx: width = half_count(insl, q, base) or 65536 if base else 65536
                        if width: break
                    break
            if not (base and width):
                tgt = jump_offsets(insl, j) or jump_adr_offsets(insl, j)
                if not tgt and tail_call(insl, j): tails.append(ins.address); continue   # PEANUTS(upstream-candidate): analyse_fn returns them
                if not tgt and (far := jump_bytes_far(insl, j)): jumps[ins.address] = far; continue
                if not tgt: tgt = jump_offsets(insl, j, copy_first=True, far_base=True)   # the index copied before the check (check_before_copy) or the base set far back, only where every other form failed
                if not tgt: tgt = jump_masked_pred(insl, j)   # the check on a masked copy made in the block, the index masked in the block that branches to it
                if not tgt: tgt = jump_masked_not(insl, j)   # a complemented low-bit index with its zero case branched away: exactly mask entries
                if not tgt: tgt = jump_offsets(insl, j, copy_first=True, far_base=True, forward_base=True)   # a unique base initialized in a later block that branches backward
                if not tgt: tgt = jump_zero_extended(insl, j)   # a 32-bit checked value zero-extended into the index, with its full path to the br verified
                # PEANUTS(upstream-candidate): require a real unwind extent for scheduled dispatches.
                if not tgt:
                    if scheduled_bounds is None:
                        scheduled_bounds = dict(nso_code.fde_ranges(IMG))
                    fn_start, _ = func_of(ins.address)
                    fn_end = scheduled_bounds.get(fn_start)
                    bounds = (fn_start, fn_end) if fn_end is not None else None
                    if scheduled := jump_scheduled_offsets(insl, j, IMG, MOD.segments[1], bounds):
                        tgt, scheduled_dispatches[ins.address] = scheduled
                if not tgt: tgt = jump_guarded_paths(insl, j)   # PEANUTS(upstream-candidate): the same bounds check on each path into the load, the index copied before them all
                if not tgt: tgt = masked_table(insl, j, 0, len(IMG))   # DRAGON BALL FighterZ 1.33 main+0x252b78: the bound on a masked copy, the index masked again from the source
                assert tgt, f'jump table {ins.address:x}'
                tabjumps[ins.address] = tgt; continue
            jumps[ins.address] = (base, width)
    # No branch from outside may enter the middle of a window, except an out-of-line retry onto its store-exclusive (retry_block).  # PEANUTS (PR #164)
    inwin = {x.address for wseg in ws for x in wseg}; heads = {wseg[0].address for wseg in ws}
    rmid = set()
    for k, x in enumerate(insl):
        if x.mnemonic in ('b', 'bl', 'cbz', 'cbnz', 'tbz', 'tbnz') or x.mnemonic.startswith('b.'):
            t = x.operands[-1].imm
            if t in inwin and t not in heads:
                wseg = next(w for w in ws if any(y.address == t for y in w))
                if x.mnemonic != 'bl' and wseg[0].address <= x.address <= wseg[-1].address: continue  # PEANUTS(upstream-candidate): local jump is relocated within the copy
                rb = retry_block(insl, k, wseg) if x.mnemonic not in ('b', 'bl') else None
                assert rb, f'branch into window {x.address:x}'
                assert not any(y.address in done for y in rb[0]), f'retry block overlaps a window {rb[0][0].address:x}'
                rets.append([([y.address for y in rb[0]], x.address + 4), ([y.address for y in rb[1]], wseg[-1].address + 4)])   # PEANUTS(upstream-candidate): addresses (analyse_fn)
                done |= {y.address for y in rb[0]}; rmid |= {y.address for y in rb[0][1:]}
    for x in insl:
        if x.mnemonic in ('b', 'bl', 'cbz', 'cbnz', 'tbz', 'tbnz') or x.mnemonic.startswith('b.'):
            assert x.operands[-1].imm not in rmid, f'branch into retry block {x.address:x}'
    jl, tl = list(dict.items(jumps))[own_j:], list(dict.items(tabjumps))[own_t:]   # this function's tables, in the order found (dict.items: not a read Tracked notes)
    return [[x.address for x in w] for w in ws], rets, rmid, tails, jl, tl, getattr(jumps, 'read', False) or getattr(tabjumps, 'read', False), scheduled_dispatches, selects  # PEANUTS(upstream-candidate)
progress('functions')   # PEANUTS(upstream-candidate): analyse_fn in workers, what crosses functions here (above)
scheduled_dispatches = {}  # PEANUTS(upstream-candidate): merge worker results before global validation
selects = {}               # nxnative 0b5fd602: x18 CSELs with a proven dead scratch register
for (fa, fb), r in zip(funcs, in_parallel(analyse_fn, funcs, 'functions')):
    if r[6]: r = analyse_fn(fa, fb)   # it read the jump tables: again with every earlier function's (jumps, tabjumps are this process's now)
    wl, rets, rmid, tails, jl, tl, _, scheduled, sel = r  # PEANUTS(upstream-candidate)
    scheduled_dispatches.update(scheduled)  # PEANUTS(upstream-candidate)
    selects.update(sel)   # nxnative 0b5fd602
    ws = [[dis(struct.unpack_from('<I', IMG, a)[0], a) for a in w] for w in wl]
    for wseg in ws:
        windows.append(wseg); done |= {x.address for x in wseg}
    for (rb, ft), (tail, wft) in rets:
        assert not any(y in done for y in rb), f'retry block overlaps a window {rb[0]:x}'
        retries.append([([dis(struct.unpack_from('<I', IMG, a)[0], a) for a in rb], ft), ([dis(struct.unpack_from('<I', IMG, a)[0], a) for a in tail], wft)])
        done |= set(rb)
    for k, v in jl: jumps[k] = v
    for k, v in tl: tabjumps[k] = v
    tailcalls.update(tails)
    inwin = {a for w in wl for a in w}; heads = {w[0] for w in wl}
    for a_, tgt in tabjumps.items():
        if fa <= a_ < fb: assert not any(t in inwin and t not in heads for t in tgt), f'jump table target into window {a_:x}'
    rmid_all |= rmid
if far_into:   # functions analysed in pieces (pieces above): their far b / bl, and every jump table's targets (a cut may follow a br x18), may not land inside a window or a retry block
    win_mid = {x.address for wseg in windows for x in wseg[1:]}
    for at, to in far_into: assert to not in win_mid and to not in rmid_all, f'far branch into a window or retry block {at:x}'
    for at, tgt in tabjumps.items(): assert not any(t in win_mid or t in rmid_all for t in tgt), f'jump table target into a window or retry block {at:x}'

# PEANUTS(upstream-candidate): a later table must not enter a scheduled dispatch past its guard setup.
for end, head in scheduled_dispatches.items():
    assert not any(head < t <= end for targets in tabjumps.values() for t in targets), f'jump table enters scheduled dispatch {end:x}'
    assert not any(base <= end and base + 4 * width > head + 4 for base, width in jumps.values()), f'jump table enters scheduled dispatch {end:x}'
if scheduled_dispatches:
    protected = {at for end, head in scheduled_dispatches.items() for at in range(head + 4, end + 4, 4)}
    # A direct branch or call in another function can also bypass the guard.
    for start, end in CODE_RANGES:
        for (word,), at in zip(struct.iter_unpack('<I', memoryview(IMG)[start:end]), range(start, end, 4)):
            if word & 0x7C000000 == 0x14000000: disp, sign = word & 0x3FFFFFF, 1 << 25  # b / bl
            elif word >> 24 == 0x54 or word & 0x7E000000 == 0x34000000:  # b.cond / bc.cond / cbz / cbnz
                disp, sign = (word >> 5) & 0x7FFFF, 1 << 18
            elif word & 0x7E000000 == 0x36000000: disp, sign = (word >> 5) & 0x3FFF, 1 << 13  # tbz / tbnz
            else: continue
            target = at + 4 * ((disp ^ sign) - sign)
            assert target not in protected, f'branch {at:x} enters scheduled dispatch at {target:x}'
    print('scheduled offset jump tables: ' + ', '.join(f'{at:x}' for at in scheduled_dispatches))

def put_branch(at, to): struct.pack_into('<I', IMG, at, B(at, to))
for wseg in windows:
    use_area(wseg[0].address); st, lo, hi = site_window(wseg); stat('window'); put_branch(lo, st)
for parts in retries:
    use_area(parts[0][0][0].address); st = site_retry_window(parts); stat('retry_window'); put_branch(parts[0][0][0].address, st)
progress('sites')
for n_site, a in enumerate(sorted(kinds)):
    if not n_site & 0x3FFF: progress('sites', n_site, len(kinds))
    if a in done: continue
    use_area(a)
    k, arg = kinds[a]
    ins = dis(struct.unpack_from('<I', IMG, a)[0], a)
    if k == 'x18':
        m = ins.mnemonic
        if m == 'br' and a in tailcalls: st = site_br_call(ins); stat('br_call')
        elif m == 'br': st = site_br_tab(ins, tabjumps[a]) if a in tabjumps else site_br(ins, *jumps[a]); stat('br')
        elif m in ('cbz', 'cbnz', 'tbz', 'tbnz'): st = site_cond(ins); stat('cond')
        elif m in ('adr', 'adrp'): st = site_pcrel(ins); stat('pcrel')
        elif m == 'blr': st = site_blr(ins); stat('blr')
        elif re.match(r'(sp|wsp),', ins.op_str): st = site_sp(ins); stat('sp')
        elif a in selects: st = site_select(ins, *selects[a]); stat('select')   # nxnative 0b5fd602
        elif m in ('ret', 'b', 'bl') or (m == 'ldr' and '[' not in ins.op_str): raise RuntimeError(f'{a:x} {m} {ins.op_str}')
        else: st = site_plain(ins); stat('plain')
    elif k == 'tpidr_r': st = site_sysreg_read(ins, 'KTLS'); stat(k)
    elif k == 'tpidrro_r': st = site_sysreg_read(ins, 'KTLR'); stat(k)
    elif k == 'tpidr_w': st = site_tpidr_write(ins); stat(k)
    elif k == 'svc': st = site_gate(ins, 'svc', arg); stat(k)
    elif k in ('cntpct', 'cntvct'): st = site_gate(ins, k, arg); stat(k)
    elif k == 'sp_align': st = site_sp_align(ins, arg); stat(k)
    elif k == 'ctr':   # replaced in place by a constant: DminLine = 4 (64-byte lines); movz xN, #4, lsl #16
        assert arg != 18, f'{a:x} mrs x18, ctr_el0'
        struct.pack_into('<I', IMG, a, 0xD2A00080 | arg); stat(k); continue
    put_branch(a, st)

obs = list(PATCHES['OBS'].get(BUILD_ID, []))
for off, oid, ow, why in obs:
    w = struct.unpack_from('<I', IMG, off)[0]
    assert f'{w:08x}' == ow, f'observation gate original instruction mismatch {off:#x}: {w:08x}'
    # Any instruction site_obs can relocate: the gate frame saves x0–x28 and the flags and restores them (dm/host/entry.S), so the code around it sees its registers as they were
    # unless the callback writes one
    assert off < TEXT_END and off not in kinds and not any(lo <= off < hi for wseg in windows for lo, hi in [(wseg[0].address, wseg[-1].address + 4)]), f'observation gate conflicts with a rewrite site {off:#x}'
    use_area(off); put_branch(off, site_obs(off, oid, w)); stat('obs')

# ---- Address regions (every module that defines the SDK's VammManager: sdk) ----
# Three observation gates, found by the SDK's own symbols in any build, let the host keep the table of address regions (hle_svc.c "Address regions"): the alias region space each takes,
# who asked for it and how much of it is used. They only read registers. VammManager::AllocateAddressRegion(this, uintptr_t *out, size_t size): at its entry the size (x2) and the caller's
# frames; at the one store of the region's address through out (copied from x1 in its prologue: str xA, [xB]) the address, A passed in the gate number's upper bits;
# VammManager::FreeAddressRegion(this, address): at its entry. A build where one of them is not found that way gets none of them (logged); the host then has no region table
OBS_UE_MALLOC, OBS_REGION_ASK, OBS_REGION_GOT, OBS_REGION_FREE, OBS_STDALLOC_INIT, OBS_UE_REGION = 21, 22, 23, 24, 25, 26   # dm/host/dm.h
def region_gates():
    from nso_syms import defined
    sym = defined(IMG)
    ask, free = sym.get('_ZN2nn2os6detail11VammManager21AllocateAddressRegionEPmm'), sym.get('_ZN2nn2os6detail11VammManager17FreeAddressRegionEm')
    if not ask or not free: return [], None
    from nso_code import out_store
    try: got, reg = out_store(IMG, ask[0], ask[1], md)
    except ValueError as e: return [], str(e)
    sites = [(ask[0], OBS_REGION_ASK, 'VammManager::AllocateAddressRegion entry: the size in x2'),
             (got, OBS_REGION_GOT | reg << 8, f'VammManager::AllocateAddressRegion: the new region\'s address in x{reg}, stored through the out pointer'),
             (free[0], OBS_REGION_FREE, 'VammManager::FreeAddressRegion entry: the address in x1')]
    for off, _, _ in sites:
        if off >= TEXT_END or off in kinds or any(lo <= off < hi for wseg in windows for lo, hi in [(wseg[0].address, wseg[-1].address + 4)]):
            return [], f'no observation gate possible at {off:#x}'
    return [(off, oid, f'{struct.unpack_from("<I", IMG, off)[0]:08x}', why) for off, oid, why in sites], None
region_obs, why_not = region_gates()
if why_not: print(f'{NAME}: no address region gates: {why_not}')
# nn::mem::StandardAllocator::Initialize(this, void *address, size_t size[, bool]): at its entry the host gives a region of virtual address memory (address null) no more address space
# than the alias region has room for (hle_svc.c "StandardAllocator's address space"): the SDK lays the region out from the size, so it holds all the way down. Both overloads (one may
# tail-call the other: the second sees the size already given). It writes x2, as the engine region's gate below writes its size
def stdalloc_gates():
    from nso_syms import defined
    sym = defined(IMG)
    out = []
    for name in ('_ZN2nn3mem17StandardAllocator10InitializeEPvm', '_ZN2nn3mem17StandardAllocator10InitializeEPvmb'):
        if name not in sym: continue
        off = sym[name][0]
        if off >= TEXT_END or off in kinds or any(lo <= off < hi for wseg in windows for lo, hi in [(wseg[0].address, wseg[-1].address + 4)]):
            print(f'{NAME}: no StandardAllocator gate at {off:#x}: a rewrite site'); continue
        out.append((off, OBS_STDALLOC_INIT, f'{struct.unpack_from("<I", IMG, off)[0]:08x}', f'StandardAllocator::Initialize(void *, size_t{", bool" if name.endswith("b") else ""}) entry: the size in x2, capped when the address in x1 is null'))
    return out
region_obs += stdalloc_gates()
# Unreal's FMallocBinned3 (above): the gate on the cut constructor call, a nop now; x0 is the object (the gate number's upper bits name the register, 0)
if UE_CALLS:   # PEANUTS: every constructor call (#290)
    for call_off in UE_CALLS:
        assert call_off not in kinds and not any(lo <= call_off < hi for wseg in windows for lo, hi in [(wseg[0].address, wseg[-1].address + 4)]), f'FMallocBinned3 gate conflicts with a rewrite site {call_off:#x}'
        region_obs.append((call_off, OBS_UE_MALLOC, f'{NOP:08x}', 'FMallocBinned3 constructor call (cut): the object in x0; the host puts its allocator\'s vtable in (hle_uemalloc.c)'))
# Unreal's engine region (above): the gate on the store of its size, which the callback changes in that register and x1, the size the call asks for
if UE_REGION is not None:
    assert UE_REGION_REG is not None, 'engine region gate has no size register'
    assert UE_REGION not in kinds and not any(lo <= UE_REGION < hi for wseg in windows for lo, hi in [(wseg[0].address, wseg[-1].address + 4)]), f'engine region gate conflicts with a rewrite site {UE_REGION:#x}'
    region_obs.append((UE_REGION, OBS_UE_REGION | UE_REGION_REG << 8, f'{struct.unpack_from("<I", IMG, UE_REGION)[0]:08x}',
                       f'Unreal\'s engine region: its size in x{UE_REGION_REG}, stored before nninitStartup reserves it; the host gives what the alias region has room for (hle_svc.c)'))
    if UE_REGION_X1 is not None:   # the request's size set again after the store (TRIANGLE STRATEGY): mov x1, xS, so it takes what the gate gave S
        assert UE_REGION_X1 not in kinds and not any(lo <= UE_REGION_X1 < hi for wseg in windows for lo, hi in [(wseg[0].address, wseg[-1].address + 4)]), f'engine region size conflicts with a rewrite site {UE_REGION_X1:#x}'
        struct.pack_into('<I', IMG, UE_REGION_X1, 0xAA0003E1 | UE_REGION_REG << 16)
# sead's frame-rate controller (above): the gate on its sdiv, the dividend, the divisor and the controller's registers in the gate number's upper bits
if SEAD_RATE is not None:
    assert SEAD_RATE not in kinds and not any(lo <= SEAD_RATE < hi for wseg in windows for lo, hi in [(wseg[0].address, wseg[-1].address + 4)]), f'frame-rate controller gate conflicts with a rewrite site {SEAD_RATE:#x}'
    region_obs.append((SEAD_RATE, OBS_SEAD_RATE | sead_param(SEAD_REGS) << 8, f'{struct.unpack_from("<I", IMG, SEAD_RATE)[0]:08x}',
                       f'sead\'s frame-rate controller: 60 / interval (w{SEAD_REGS[0]} / w{SEAD_REGS[1]}, the controller in x{SEAD_REGS[2]}); the host makes it the measured rate (hle_fpslock.c sead_rate)'))
for off, oid, ow, why in region_obs: use_area(off); put_branch(off, site_obs(off, oid, int(ow, 16))); stat('obs')
obs += region_obs

# ---- Frame step in whole vsyncs (the mains whose patch file has FRAME_STEP: The Legend of Zelda: Tears of the Kingdom 1.4.3, Breath of the Wild 1.9.0, Hyrule Warriors: Age of Calamity 1.3.0,
# Paper Mario: The Thousand-Year Door 1.0.1 and ASTRAL CHAIN 1.0.1; host only) ----
# The games step their game time by a whole number of vsyncs (1/60 s) per frame that their own interval logic picks. With the stubs the host picks it (hle_nvn.c fstep_tick,
# nvn_fstep.h): the step is the number of vsyncs the host keeps the frame on screen (1 = 60 fps, 2 = 30 when 60 does not hold), plus one while the game is behind real time after
# a late frame, so motion is even and game time = real time. The steps stay values the games' own logic uses (1 to 3). Age of Calamity's updates are not held by the presents:
# its stubs run them at the cap, and the host only paces its presents (its patches.tsv).
# State page = the page after the key page (zero in the file, read-write in both loaders): +0 float target fps written by the loader (fps_target, DM_FPS_TARGET; 0 = every stub
# runs the original instructions), +4 30 fps movie/cinematic flag, +8 double lead (TOTK), +0x10 float render scale (TOTK, BotW), +0x18 double game seconds (TOTK),
# +0x20 u32 step in vsyncs (host; 0 = not decided yet), +0x24 u32 a step the game fixes itself (BotW's VFR override; 0 = none), +0x28 u32 AoC's vsyncs per update, marked by
# its first stub (0 = off), +0x30 u64 vsyncs stepped (the stubs; logged by the host to check the game's speed). Ocarina's opt-in patches use +0x38 for flags
# and +0x40 for the previous guest tick. Stub bodies assembled with clang
# A build's stubs are FRAME_STEP[build ID](ctx), from its patches.tsv step rows or its patches.py: ctx.here() / ctx.emit(word) assemble into the patch area, ctx.site(offset, original bytes) asserts a site and that it is
# no rewrite site, ctx.put(offset, words, reason) writes it (listed with the cuts), ctx.state is the state page's offset, and ctx.render_scale = 1 marks a render-scale stub
# step_* rows that never read the state page (no step_adrp of it, step_render_scale or step_reloc_site) are stubs without a frame clock: the same sites, puts and
# patch area, but no state page is reserved and the fixups name none (no FPS_STATE_OFF), so a build-gated code fix that does not fit at its site can be rows too
FRAME_STEP = PATCHES['FRAME_STEP']
FS_STATE_OFF = 0
RENDER_SCALE = 0   # 1 = the build has a render-scale stub (state +0x10): the fixups table says so (RENDER_SCALE), and the iOS launcher offers the setting (dm/games/settings.tsv)
OOT_PATCHES = 0
LIMIT_STATE = 0    # expose the selected host limit without enabling whole-vsync pacing
USE_FS_STATE = 0   # 1 = a stub reads ctx.state (or sets render_scale / limit_only); omit FPS_STATE_OFF for helper-only stubs
if FS_CLOCK:
    FS_STATE_OFF = KEY_PAGE_OFF + 0x4000
    if FAR:
        # The loader supplies zero-filled BSS/key pages for a front patch area.
        # Reserve the frame state after the key page there too; stubs reach it by ADRP.
        IMAGE_SIZE = FS_STATE_OFF + 0x4000
    assert FS_STATE_OFF % 0x1000 == 0 and (FAR or FS_STATE_OFF + 0x48 <= PATCH_OFF) and not any(IMG[FS_STATE_OFF:]), 'frame step state page'
def fs_site(off, orig):
    ob = bytes.fromhex(orig)
    assert IMG[off:off + len(ob)] == ob, f'frame step original bytes mismatch {off:#x}: {bytes(IMG[off:off + len(ob)]).hex()}'
    for o in range(off, off + len(ob), 4):
        assert o not in kinds and not any(seg[0].address <= o < seg[-1].address + 4 for seg in windows), f'frame step site is a rewrite site {o:#x}'
def fs_put(off, words, why, kind='frame_step'):
    old = bytes(IMG[off:off + 4 * len(words)])
    for i, w in enumerate(words): struct.pack_into('<I', IMG, off + 4 * i, w)
    cuts.append((off, old.hex(), bytes(IMG[off:off + 4 * len(words)]).hex(), why)); stat(kind)
class _FsCtx:   # tracks whether a build's FRAME_STEP stubs read the frame-step state page
    def __init__(self):
        self.here, self.emit, self.site, self.put = here, emit, fs_site, fs_put
        self.render_scale = self.oot_patches = self.limit_only = self.used_state = 0
        self.counter = lambda reg, off: emit_registered_gate('cntpct', reg, off)
        self.build_id = MOD.build_id.hex()
    @property
    def state(self):
        self.used_state = 1
        return FS_STATE_OFF
if FS_STATE_OFF:   # the build's stubs (FRAME_STEP of its patch file)
    use_area(0); fs = _FsCtx()
    FRAME_STEP[BUILD_ID](fs); RENDER_SCALE = fs.render_scale; OOT_PATCHES = fs.oot_patches; LIMIT_STATE = fs.limit_only
    USE_FS_STATE = fs.used_state or RENDER_SCALE or LIMIT_STATE   # a patches.py FRAME_STEP may still never read the page: no FPS_STATE_OFF for it
    # step_* rows: reserving the page (FS_CLOCK, from nso_match.py reads_state) and naming it to the host (USE_FS_STATE, from what the stubs did) agree
    assert not hasattr(FRAME_STEP[BUILD_ID], 'reads_state') or FRAME_STEP[BUILD_ID].reads_state == bool(USE_FS_STATE), 'frame step reads_state'
elif NAME == 'main' and BUILD_ID in FRAME_STEP:   # stubs without a clock: the same sites and patch area, no state page, nothing for the host's frame step (ctx.state is None)
    use_area(0); FRAME_STEP[BUILD_ID](types.SimpleNamespace(here=here, emit=emit, site=fs_site, put=lambda off, words, why: fs_put(off, words, why, 'stub'), state=None,
                                                            render_scale=0, build_id=MOD.build_id.hex()))

# ---- Spin waits (every module) ----
# A guest loop that polls memory until another thread changes it fills only its own core on the Switch, where any higher-priority thread pinned there preempts it, so the
# spin costs the game nothing; on the host it takes a whole core from the threads doing the work. Paper Mario: The Thousand-Year Door's gfx::ParallelManager workers
# (main+0xa8e680, three, pinned at priority 45) poll their job list this way while a batch is pending; on an iPhone Rogueport ran at 24 fps with the three at 94% of a core each.
# A loop counts as a spin wait only when it provably cannot leave by itself. From its head T, every pass along the region R (the paths from T back to T, within SPIN_WIN bytes
# after T) runs only loads, register and flag arithmetic, direct branches and barriers: no store, call, SVC, system register or event wait; and no register or flag that is
# live at T is written in R (no counter, cursor or delay). One exception: an exclusive add of a constant (ld(a)xr; add/sub #k; st(l)xr; cbnz) that every path back to T
# undoes on the same address (a worker that registers with a job, sees it finished and backs out). Three more let a poll that takes a spin lock to look at the state it waits
# for count too (spin_lock, spin_store): a lock taken (an exclusive test-and-set retried until its store succeeds) and released (an exclusive compare-and-clear, or a store-release
# of zero) on the same address on every path back to T; a test loop on a word (load, compare with a constant, branch back to the load) inside R; and stores whose value and
# address registers R never writes, at most SPIN_STORES of them and only beside a load (see below). Every loop the search took without these still counts as before, the
# same region over the same back-edges or a wider one over more. Breath of the Wild's job queue (main+0xef62dc) is such a poll: the first item of some jobs is for the
# thread of core 0, and the others wait until it is taken, taking and releasing the queue's lock on every pass; polled at full speed by two workers, the lock went back and
# forth between their cores, and the main thread, whose item it was, lost nearly every exclusive store to them (CPU frames of 30-200 ms with three cores spinning there).
# Such a pass leaves memory and registers as it found them (a pass with stores, from its last state change on), so only another thread can end the loop, and a pause
# there changes only timing. R is copied into the patch area; the original back-edges jump to the copy (no pause on the first pass, so a
# single retry costs nothing), the copy's back-edges go through a spin gate, which the host takes as a yield with the yield back-off (hle_thread.c dm_spin_wait), and exits
# from the copy go back to the original code. The gate keeps every register and the flags (entry.S)
SPIN_PATHS, SPIN_STEPS, SPIN_STORES = 256, 4096, 4   # complete paths back to T; search steps (R itself lies within SPIN_WIN bytes)
# Stores in a region: each writes a fixed value to a fixed address, so the words they write can hold only their first values or the stored ones, and the registers at T are the
# same on every pass: with at most SPIN_STORES of them a loop can change its own state only a few hundred passes at most (each a cycle of a few instructions), then its passes
# repeat, and only another thread ends it. The gate polls on for its first 2 ms, so a loop that ends by itself never sleeps there
SPIN_LSE = ('ldadd', 'ldclr', 'ldeor', 'ldset', 'ldsmax', 'ldsmin', 'ldumax', 'ldumin')
SPIN_BAD = {'bl', 'blr', 'br', 'ret', 'eret', 'svc', 'hvc', 'smc', 'brk', 'hlt', 'udf', 'mrs', 'msr', 'sys', 'sysl', 'wfe', 'wfi', 'sev', 'sevl', 'clrex', 'dc', 'ic', 'at',
            'tlbi', 'drps', 'dcps1', 'dcps2', 'dcps3', 'blraa', 'blrab', 'blraaz', 'blrabz', 'braa', 'brab', 'braaz', 'brabz', 'retaa', 'retab', 'eretaa', 'eretab'}
spin_dec = {}
def spin_ins(a):
    if a not in spin_dec: spin_dec[a] = next(md.disasm(bytes(IMG[a:a + 4]), a), None)
    return spin_dec[a]
def spin_norm(n):
    n = {'fp': 'x29', 'lr': 'x30', 'wsp': 'sp'}.get(n, n)
    if n in ('wzr', 'xzr'): return None
    m = re.fullmatch(r'[wx](\d+)', n)
    if m: return 'x' + m.group(1)
    m = re.fullmatch(r'[bhsdqv](\d+)', n)
    return 'v' + m.group(1) if m else n
spin_rns = {}
def spin_rn(ins, r):
    """PEANUTS(upstream-candidate): spin_norm(ins.reg_name(r)), kept by register number (the name is capstone's for the number)"""
    if r not in spin_rns: spin_rns[r] = spin_norm(ins.reg_name(r))
    return spin_rns[r]
def spin_rw(ins):
    """(registers read, registers written), w / x and the vector views merged. Capstone's own lists are not enough: it lists a compare's first operand as written and the flags
    as read by cbz / tbz, and leaves out the destination of adds (sdk+0x31033c in Paper Mario: The Thousand-Year Door, adds w9,w9,#8; b.ne: a counted loop). So every register
    operand counts as well: operand 0 written and the others read, or for a load all of them written (its address registers are in capstone's reads)"""
    m = ins.mnemonic
    regs = [spin_rn(ins, o.reg) for o in ins.operands if o.type == ARM64_OP_REG]   # PEANUTS(upstream-candidate): spin_rn, names cached (#120)
    ops = set(regs) - {None}
    if m in ('cbz', 'cbnz', 'tbz', 'tbnz'): return ops, set()
    if m.startswith('b.'): return {'nzcv'}, set()
    if m == 'b': return set(), set()
    if m in ('cmp', 'cmn', 'tst', 'fcmp', 'fcmpe'): return ops, {'nzcv'}
    if m in ('ccmp', 'ccmn', 'fccmp', 'fccmpe'): return ops | {'nzcv'}, {'nzcv'}
    r, w = ins.regs_access()
    r, w = {spin_rn(ins, x) for x in r} - {None}, {spin_rn(ins, x) for x in w} - {None}   # PEANUTS(upstream-candidate): spin_rn (#120)
    if m.startswith(('ld', 'prfm', 'prfum')): return r, w | ops
    return r | (set(regs[1:]) - {None}), w | (set(regs[:1]) - {None})
def spin_kind(ins):
    """'br' direct branch, 'pc' adr / adrp, 'ok' a load or register / flag arithmetic, None anything else"""
    if ins is None: return None
    m = ins.mnemonic
    if m in ('b', 'cbz', 'cbnz', 'tbz', 'tbnz') or m.startswith('b.'): return 'br'
    if m in ('adr', 'adrp'): return 'pc'
    if m in SPIN_BAD or m.startswith(('st', 'cas', 'swp') + SPIN_LSE): return None
    mem = any(o.type == ARM64_OP_MEM for o in ins.operands)
    if m.startswith(('ld', 'prfm', 'prfum')): return 'ok' if mem else None   # no memory operand: a pc-relative literal load
    return None if mem else 'ok'
# PEANUTS(upstream-candidate) begin: what the search reads of a single word, decoded once per process (spin_word, spin_rw_at) and kept in two arrays of 16-bit
# indices into the distinct values (two bytes a word of the text each), not as capstone objects: the decode cache of one head (spin_dec) held every word its
# searches reached, and the next head, a few words on, decoded the same words again (Super Mario Bros. Wonder main: 1.77 million detailed decodes; its spin phase
# took 28 s with one worker, now 18 s). The values are the ones spin_kind, spin_store and spin_rw give for the decoded word, so the search finds the same regions
spin_wix = spin_rwix = None
spin_wtab, spin_wids, spin_rwtab, spin_rwids = [None], {}, [None], {}
SPIN_LOCK0 = {'ldxr': 1, 'ldaxr': 1, 'stlr': 1, 'ldr': 2, 'ldrb': 2, 'ldrh': 2}   # the first instructions of spin_lock's sequences (2: only the test loop's)
SPIN_MEM = re.compile(r'(?:^|\s)\[')   # a memory operand in capstone's text: a bracket at the start of an operand (a lane index, v1.d[1], follows its register)
SPIN_STR = ('str', 'strb', 'strh', 'stur', 'sturb', 'sturh')   # spin_store's mnemonics: their values need the decoded operands
def spin_bt(w, a):
    """the target of the direct branch word w at a (b / bl, b.cond, cbz / cbnz, tbz / tbnz) from its bits"""
    t = w >> 24
    if t & 0x7C == 0x14: d = w & 0x3FFFFFF; d -= (d & 0x2000000) << 1
    elif t & 0x7E == 0x36: d = (w >> 5) & 0x3FFF; d -= (d & 0x2000) << 1
    else: d = (w >> 5) & 0x7FFFF; d -= (d & 0x40000) << 1
    return a + 4 * d
def spin_cached(a, ix, tab, ids, make):
    """ix[a / 4]'s value from tab, made by make(the word decoded) the first time (values beyond 65,535 distinct ones, or a word outside the text, are not kept)"""
    ok = 0 <= a < TEXT_END and not a & 3
    if ok and ix[a >> 2]: return tab[ix[a >> 2]]
    v = make(spin_ins(a), a)
    if ok:
        k = ids.get(v)
        if k is None and len(tab) < 0x10000: k = ids[v] = len(tab); tab.append(v)
        if k: ix[a >> 2] = k
    return v
def spin_word_make(x, a):
    k = spin_kind(x)
    if k == 'br':
        tgt = x.operands[-1].imm
        tgt = None if tgt == spin_bt(struct.unpack('<I', x.bytes)[0], a) else tgt - a   # None: the target from the word's bits (spin_bt)
    else: tgt = None
    return (k, tgt, x is not None and x.mnemonic == 'b', spin_store(x), x is not None and x.mnemonic.startswith('ld'), SPIN_LOCK0.get(x.mnemonic, 0) if x is not None else 0)
def spin_word_lite(m, op, w, a):
    """spin_word_make's value from the mnemonic and operand text alone (capstone without details, a third of the time), or None where that needs the operands:
    spin_store's mnemonics, a branch whose printed target is not spin_bt's, and a memory operand other than a load's from a general register base. A memory
    operand is the one printed in brackets (SPIN_MEM, spin_kind). The same values as spin_word_make for every word of the code of Super Mario Bros. Wonder's
    main and sdk, Animal Crossing's and Mario Kart 8 Deluxe's main, and of 16 million random words"""
    if m in SPIN_STR: return None
    if m in ('b', 'cbz', 'cbnz', 'tbz', 'tbnz') or m.startswith('b.'):
        k = 'br'
        if not op.rpartition('#')[2].startswith('0x') or int(op.rpartition('#')[2], 16) != spin_bt(w, a): return None
    elif m in ('adr', 'adrp'): k = 'pc'
    elif m in SPIN_BAD or m.startswith(('st', 'cas', 'swp') + SPIN_LSE): k = None
    elif not SPIN_MEM.search(op): k = None if m.startswith(('ld', 'prfm', 'prfum')) else 'ok'   # a load with no memory operand: from a pc-relative literal
    elif m.startswith(('ld', 'prfm', 'prfum')) and '[z' not in op: k = 'ok'
    else: return None   # a memory operand capstone may not list as one: the SVE vector bases ([z1.d]), the MOPS set / cpy operands ([x0]!)
    return (k, None, m == 'b', None, m.startswith('ld'), SPIN_LOCK0.get(m, 0))
def spin_word(a):
    """(spin_kind, the branch target's offset from a or None for spin_bt's, an unconditional b, spin_store, a mnemonic ld*, SPIN_LOCK0's number of the mnemonic) of the
    word at a. A word not yet known is decoded without details with the next 15 (spin_word_lite), all those it gives kept; the rest with details (spin_cached)"""
    global spin_wix
    if spin_wix is None: spin_wix = array('H', [0]) * (TEXT_END >> 2)
    if 0 <= a < TEXT_END and not a & 3:
        k = spin_wix[a >> 2]
        if k: return spin_wtab[k]
        for addr, size, mn, op in md_lite.disasm_lite(bytes(IMG[a:min(a + 64, TEXT_END)]), a):
            i = addr >> 2
            if spin_wix[i]: continue
            v = spin_word_lite(mn, op, struct.unpack_from('<I', IMG, addr)[0], addr)
            if v is None: continue
            k = spin_wids.get(v)
            if k is None and len(spin_wtab) < 0x10000: k = spin_wids[v] = len(spin_wtab); spin_wtab.append(v)
            if k: spin_wix[i] = k
        k = spin_wix[a >> 2]
        if k: return spin_wtab[k]
    return spin_cached(a, spin_wix, spin_wtab, spin_wids, spin_word_make)
def spin_rw_at(a):
    """spin_rw of the word at a, as frozensets"""
    global spin_rwix
    if spin_rwix is None: spin_rwix = array('H', [0]) * (TEXT_END >> 2)
    return spin_cached(a, spin_rwix, spin_rwtab, spin_rwids, lambda x, a: tuple(frozenset(r) for r in spin_rw(x)))
# PEANUTS end
def spin_rmw(a):
    """ld(a)xr wA,[xN]; add|sub wB,wA,#k; st(l)xr wS,wB,[xN]; cbnz wS,<the load> at a → (xN, ±k, registers written, the four instructions), or None"""
    l = [spin_ins(a + 4 * i) for i in range(4)]
    if None in l or l[0].mnemonic not in ('ldxr', 'ldaxr') or l[1].mnemonic not in ('add', 'sub') or l[2].mnemonic not in ('stxr', 'stlxr') or l[3].mnemonic != 'cbnz': return None
    r = lambda x, i: x.reg_name(x.operands[i].reg)
    if len(l[1].operands) != 3 or l[1].operands[2].type != ARM64_OP_IMM or 'lsl' in l[1].op_str: return None
    base = l[0].operands[1].mem
    if base.disp or base.index or l[2].operands[2].mem.base != base.base or l[2].operands[2].mem.disp: return None
    if r(l[1], 1) != r(l[0], 0) or r(l[2], 1) != r(l[1], 0) or r(l[3], 0) != r(l[2], 0) or l[3].operands[1].imm != a: return None
    k = l[1].operands[2].imm * (1 if l[1].mnemonic == 'add' else -1)
    return spin_norm(l[0].reg_name(base.base)), k, {spin_norm(r(l[0], 0)), spin_norm(r(l[1], 0)), spin_norm(r(l[2], 0))} - {None}, l
def spin_lock(a):
    """An exclusive spin lock sequence or a test loop entered at a → (kind, xN, its instructions, how many of them come before a, how many from a on, registers read, registers written)
    'acq'  ld(a)xr wA,[xN]; cbz wA,+16; clrex; b <the load>; st(l)xr wS,wK,[xN]; cbnz wS,<the load>    test-and-set, retried until the store succeeds (wK not zero)
    'rel'  clrex; ld(a)xr wA,[xN]; cmp wA,#k; b.ne <the clrex>; st(l)xr wS,wzr,[xN]; cbnz wS,<the load>  compare-and-clear, entered at the load; or stlr wzr,[xN]
    'tst'  ldr|ldrb|ldrh wA,[xN{,#imm}]; cmp wA,#k; b.eq|b.ne <the load>                                 a test loop that only another thread ends"""
    # PEANUTS(upstream-candidate): the words after the first are decoded only for a first word that can start a sequence of them, and the test loop's only
    # where its third word is a b.cond (top byte 0x54); before, all six for every word the search reached
    l = [spin_ins(a)]
    if l[0] is None: return None
    r = lambda x, i: x.reg_name(x.operands[i].reg)
    plain = lambda x, i: x.operands[i].type == ARM64_OP_MEM and not x.operands[i].mem.index and not x.operands[i].mem.disp
    m0 = l[0].mnemonic
    # PEANUTS(upstream-candidate): the later words decoded only where the bits allow the sequence (#120)
    if m0 in ('ldxr', 'ldaxr'): l += [spin_ins(a + 4 * i) for i in range(1, 6)]
    elif m0 in ('ldr', 'ldrb', 'ldrh') and IMG[a + 4] & 0x1F == 0x1F and IMG[a + 11] == 0x54: l += [spin_ins(a + 4), spin_ins(a + 8), None, None, None]   # cmp: Rd is zr
    else: l += [None] * 5   # (read below only for a stlr, which looks at its own word alone)
    if m0 in ('ldxr', 'ldaxr') and None not in l and r(l[0], 0).startswith('w') and plain(l[0], 1):
        base = l[0].operands[1].mem.base; bn = spin_norm(l[0].reg_name(base))
        if (l[1].mnemonic == 'cbz' and r(l[1], 0) == r(l[0], 0) and l[1].operands[1].imm == a + 16 and l[2].mnemonic == 'clrex' and l[3].mnemonic == 'b' and l[3].operands[0].imm == a
                and l[4].mnemonic in ('stxr', 'stlxr') and plain(l[4], 2) and l[4].operands[2].mem.base == base and r(l[4], 1) not in ('wzr', 'xzr')
                and l[5].mnemonic == 'cbnz' and r(l[5], 0) == r(l[4], 0) and l[5].operands[1].imm == a):
            return ('acq', bn, l, 0, 6, {bn, spin_norm(r(l[4], 1))}, {spin_norm(r(l[0], 0)), spin_norm(r(l[4], 0))})
        p = spin_ins(a - 4)
        if (p is not None and p.mnemonic == 'clrex' and l[1].mnemonic == 'cmp' and r(l[1], 0) == r(l[0], 0) and l[1].operands[1].type == ARM64_OP_IMM
                and l[2].mnemonic == 'b.ne' and l[2].operands[0].imm == a - 4 and l[3].mnemonic in ('stxr', 'stlxr') and r(l[3], 1) == 'wzr'
                and plain(l[3], 2) and l[3].operands[2].mem.base == base and l[4].mnemonic == 'cbnz' and r(l[4], 0) == r(l[3], 0) and l[4].operands[1].imm == a):
            return ('rel', bn, [p] + l[:5], 1, 5, {bn}, {spin_norm(r(l[0], 0)), spin_norm(r(l[3], 0)), 'nzcv'})
    if m0 == 'stlr' and len(l[0].operands) == 2 and r(l[0], 0) in ('wzr', 'xzr') and plain(l[0], 1):
        bn = spin_norm(l[0].reg_name(l[0].operands[1].mem.base)); return ('rel', bn, l[:1], 0, 1, {bn}, set())
    if (m0 in ('ldr', 'ldrb', 'ldrh') and None not in l[:3] and len(l[0].operands) == 2 and r(l[0], 0).startswith('w') and l[0].operands[1].type == ARM64_OP_MEM
            and not l[0].operands[1].mem.index and not l[0].writeback and l[1].mnemonic == 'cmp' and r(l[1], 0) == r(l[0], 0) and l[1].operands[1].type == ARM64_OP_IMM
            and l[2].mnemonic in ('b.eq', 'b.ne') and l[2].operands[0].imm == a):
        bn = spin_norm(l[0].reg_name(l[0].operands[1].mem.base)); return ('tst', bn, l[:3], 0, 3, {bn}, {spin_norm(r(l[0], 0)), 'nzcv'})
    return None
def spin_store(ins):
    """str / strb / strh / stur / sturb / sturh of a w register or zr to [xN{,#imm}] (no writeback, no register offset) → (value register or None for zr, base register), or None"""
    if ins is None or ins.mnemonic not in ('str', 'strb', 'strh', 'stur', 'sturb', 'sturh') or ins.writeback or len(ins.operands) != 2: return None
    v, o = ins.operands
    if v.type != ARM64_OP_REG or o.type != ARM64_OP_MEM or o.mem.index: return None
    vn = ins.reg_name(v.reg)
    if not (vn.startswith('w') or vn in ('xzr',)): return None
    return (spin_norm(vn), spin_norm(ins.reg_name(o.mem.base)))
def spin_rebranch(ins, pc, tgt):
    """the direct branch ins re-encoded at pc with target tgt"""
    w = struct.unpack('<I', ins.bytes)[0]; off = tgt - pc
    if ins.mnemonic == 'b': return B(pc, tgt)
    if ins.mnemonic in ('tbz', 'tbnz'):
        assert -(1 << 15) <= off < (1 << 15) and off % 4 == 0, f'spin wait tbz out of range {pc:#x}'
        return (w & ~(0x3FFF << 5)) | (((off >> 2) & 0x3FFF) << 5)
    assert -(1 << 20) <= off < (1 << 20) and off % 4 == 0, f'spin wait branch out of range {pc:#x}'
    return (w & ~(0x7FFFF << 5)) | (((off >> 2) & 0x7FFFF) << 5)
spin_touched = set(kinds) | done | {o for off, oid, ow, why in obs for o in (off,)} | {o for off, ob, nb, why in cuts for o in range(off, off + len(ob) // 2, 4)}
# Instruction words that end every path through them, told apart by their encoding alone: bl; br / blr / ret; svc / brk; str / strb / strh and the vector str (unsigned offset;
# unscaled, pre / post-index; register offset); stp / stnp; ldadd and the other LSE atomics. Exclusive stores are left to the full check (the exclusive add), and so are the pre /
# post-index loads: a seqlock read in SDK 15's nn::time (sdk+0x3d3270) moves a base it sets again on each pass
SPIN_STOP = ((0xFC000000, 0x94000000), (0xFE000000, 0xD6000000), (0xFF000000, 0xD4000000), (0x3FC00000, 0x39000000), (0x3FC00000, 0x3D000000), (0x3FC00000, 0x3D800000),
             (0x3FE00000, 0x38000000), (0x3FE00C00, 0x38200800), (0x3FE00000, 0x3C000000), (0x3FE00000, 0x3C800000), (0x3A400000, 0x28000000), (0x3F200C00, 0x38200000))
def spin_quick_class(w):
    """spin_quick's class of the word w: 1 b / bl, 2 b.cond / cbz / cbnz, 3 tbz / tbnz, 4 a word of SPIN_STOP, 0 any other"""
    t = w >> 24
    if 0x14 <= t <= 0x17: return 1
    if t == 0x54 or t & 0x7E == 0x34: return 2
    if t & 0x7E == 0x36: return 3
    if any(w & m == v for m, v in SPIN_STOP) and not (w & 0xBFC00000 in (0xB9000000, 0x39000000, 0x79000000) or w & 0xBFE00C00 in (0xB8000000, 0x38000000, 0x78000000)): return 4   # str / strb / strh (immediate, unscaled) may store the same on every pass
    return 0
# PEANUTS(upstream-candidate): spin_quick_class reads only bits 10-11 and 21-31 of a word (every mask above), so it is a table of those 13 bits
SPIN_QK = bytes(spin_quick_class((k >> 2) << 21 | (k & 3) << 10) for k in range(1 << 13))
def spin_quick(T, hi):
    """a back-edge to T can be reached from T without passing a word of SPIN_STOP (only such heads get the full check, which decodes)"""
    seen, todo = set(), [T]
    while todo:
        a = todo.pop()
        if a in seen or not T <= a <= hi: continue
        seen.add(a); w = struct.unpack_from('<I', IMG, a)[0]; c = SPIN_QK[(w >> 21) << 2 | (w >> 10) & 3]   # PEANUTS(upstream-candidate): the word's class (SPIN_QK)
        if c == 1: succ = (a + (((w & 0x3FFFFFF) ^ 0x2000000) - 0x2000000) * 4,)
        elif c == 2: succ = (a + ((((w >> 5) & 0x7FFFF) ^ 0x40000) - 0x40000) * 4, a + 4)
        elif c == 3: succ = (a + ((((w >> 5) & 0x3FFF) ^ 0x2000) - 0x2000) * 4, a + 4)
        elif c == 4: continue
        else: succ = (a + 4,)
        if T in succ: return True
        todo.extend(succ)
    return False
class SpinNo(Exception): pass
def spin_region(T, bes):
    """the spin wait region with head T (bes: the backward branches to T found by the scan) → dict, or None. A store whose value or address a pass changes is no part of a region:
    the paths through it are dropped and the region is found again without them (a poll that takes its item once the wait is over stores the new cursor there). When the paths
    through stores bring in a register that a pass changes, the region is looked for once more with every store ending its path, as before stores could be part of one"""
    # The decode cache serves one head's searches (up to ten over the same code). Kept for every head it held a detailed capstone instruction
    # for every word any search reached, gigabytes on a large main (Mario Kart World), and on a phone capstone ran out of memory (CS_ERR_MEM)
    # PEANUTS(upstream-candidate): it holds only the words spin_lock, spin_rmw and spin_rw_at decode now (the search reads spin_word), and serves the next heads
    # too, emptied when it has 4096
    if len(spin_dec) >= 4096: spin_dec.clear()
    hi = max(bes)   # PEANUTS(upstream-candidate): checked once here, not in each of spin_region1's searches (the same T and hi)
    if any(s < hi + 4 and T < e for s, e in DATA_BLOCKS) or not spin_quick(T, hi): return None
    ban = set()
    for _ in range(8):
        g = spin_region1(T, bes, ban, True)
        if not isinstance(g, set): break
        ban |= g
    old = spin_region1(T, bes, set(), False)   # the region without stores, which the search took before: the wider one only when it covers its back-edges
    g = g if isinstance(g, dict) and (not old or old['valid'] <= g['valid']) else old
    if g:   # PEANUTS(upstream-candidate): the single-word nodes get their instructions now (spin_emit), the search read spin_word's values
        for a, n in g['nodes'].items():
            if n['ins'] == [None]: n['ins'] = [spin_ins(a)]
    return g
def spin_region1(T, bes, ban, stores):
    hi = max(bes)
    nodes, back, bad, inner = {}, set(), set(), set()
    todo = [T]
    while todo:
        a = todo.pop()
        if a in nodes or a in bad: continue
        if a in ban: bad.add(a); continue
        rmw = spin_rmw(a) if a + 12 <= hi and struct.unpack_from('<I', IMG, a)[0] & 0x3FE00000 == 0x08400000 and IMG[a + 15] & 0x7F == 0x35 else None   # ldxr / ldaxr ... cbnz (PEANUTS(upstream-candidate): the cbnz's top byte, 0x35 / 0xb5)
        wd = spin_word(a)   # PEANUTS(upstream-candidate): this word's values, decoded once per process (spin_word)
        lk = spin_lock(a) if not rmw and (wd[5] == 1 or wd[5] == 2 and IMG[a + 11] == 0x54 and IMG[a + 4] & 0x1F == 0x1F) else None   # (else spin_lock is None: its first word's mnemonic, the test loop's cmp and b.cond)
        if lk and lk[0] == 'tst' and a == T: lk = None   # the region's own test loop
        if rmw:
            n = {'kind': 'rmw', 'base': rmw[0], 'k': rmw[1], 'ins': rmw[3], 'uses': {rmw[0]}, 'defs': rmw[2], 'succ': [a + 16]}
        elif lk:
            n = {'kind': lk[0], 'base': lk[1], 'k': {'acq': 1, 'rel': -1, 'tst': 0}[lk[0]], 'ins': lk[2], 'pre': lk[3], 'uses': lk[5], 'defs': lk[6], 'succ': [a + 4 * lk[4]]}
        elif stores and wd[3]:   # PEANUTS(upstream-candidate): single words from spin_word; 'ins' [None] until spin_region returns the region
            st = wd[3]; n = {'kind': 'stc', 'st': st, 'ins': [None], 'uses': {st[1]} | ({st[0]} - {None}), 'defs': set(), 'succ': [a + 4]}
        else:
            k = wd[0]
            if k is None: bad.add(a); continue
            if k == 'br':
                t = spin_bt(struct.unpack_from('<I', IMG, a)[0], a) if wd[1] is None else a + wd[1]
                succ = [t] if wd[2] else [t, a + 4]
            else: succ = [a + 4]
            n = {'kind': k, 'ins': [None], 'succ': succ, 'ld': wd[4]}
        pre = n.get('pre', 0)
        if any(a + 4 * (i - pre) in spin_touched for i in range(len(n['ins']))): bad.add(a); continue
        nodes[a] = n
        if n['kind'] == 'rmw': inner |= {a + 4, a + 8, a + 12}
        if n['kind'] in ('acq', 'rel', 'tst'): inner |= {a + 4 * (i - pre) for i in range(len(n['ins']))} - {a}
        for s in n['succ']:
            if s == T: back.add(a)
            elif T < s <= hi: todo.append(s)
    if not back or inner & set(nodes) or any(s in inner for n in nodes.values() for s in n['succ']): return None
    pred = {}   # PEANUTS(upstream-candidate): prune walks the edges backward (before: every node again until nothing changed; the same set)
    for a, n in nodes.items():
        for s in n['succ']:
            if s != T: pred.setdefault(s, []).append(a)
    def prune(ends):
        """ends and every node that reaches one of them without passing T"""
        keep, todo = set(ends), list(ends)
        while todo:
            for p in pred.get(todo.pop(), ()):
                if p not in keep: keep.add(p); todo.append(p)
        return keep
    R = prune(back)
    for a in R:
        if 'uses' not in nodes[a]: nodes[a]['uses'], nodes[a]['defs'] = spin_rw_at(a)   # PEANUTS(upstream-candidate): decoded once per process
    # every path from T to a back-edge: no inner cycle, and the exclusive adds on each address (a register between two writes to it) sum to 0
    bad_back, cnt = set(), [0, 0]
    def walk(a, onpath, ver, delta):
        cnt[1] += 1
        if cnt[1] > SPIN_STEPS: raise SpinNo
        n = nodes[a]
        if n['kind'] in ('rmw', 'acq', 'rel'):   # exclusive adds and lock / unlock pairs, each kind on its own
            key = (n['kind'] != 'rmw', n['base'], ver.get(n['base'], 0)); delta = dict(delta); delta[key] = delta.get(key, 0) + n['k']
            if n['kind'] != 'rmw' and not 0 <= delta[key] <= 1: raise SpinNo   # a release before its acquire or a second acquire: not a lock this pass takes once
        if n['defs']: ver = dict(ver); ver.update({r: ver.get(r, 0) + 1 for r in n['defs']})
        for s in n['succ']:
            if s == T:
                cnt[0] += 1
                if cnt[0] > SPIN_PATHS: raise SpinNo
                if any(delta.values()): bad_back.add(a)
            elif s in R:
                if s in onpath: raise SpinNo
                walk(s, onpath | {s}, ver, delta)
    try: walk(T, {T}, {}, {})
    except SpinNo: return None
    valid = back - bad_back
    if not valid: return None
    R = prune(valid)
    # no state carried from one pass to the next: nothing live at T is written in R
    live, more = {a: set() for a in R}, True
    while more:
        more = False
        for a in sorted(R, reverse=True):
            n, out = nodes[a], set()
            for s in n['succ']:
                if s == T: out |= live[T] if a in valid else set()
                elif s in R: out |= live[s]
            new = n['uses'] | (out - n['defs'])
            if new != live[a]: live[a] = new; more = True
    defs = set().union(*(nodes[a]['defs'] for a in R))
    if any(nodes[a]['kind'] == 'stc' for a in R) and not any(nodes[a]['kind'] in ('rmw', 'acq', 'rel', 'tst') or nodes[a].get('ld') for a in R): return None   # stores and nothing polled; PEANUTS(upstream-candidate): 'ld' kept by spin_word (#120)
    vary = {a for a in R if nodes[a]['kind'] == 'stc' and nodes[a]['uses'] & defs}   # a store's value and address must come from registers no pass writes
    if vary: return vary
    if sum(nodes[a]['kind'] == 'stc' for a in R) > SPIN_STORES: return None
    if live[T] & defs: return None
    return {'T': T, 'R': sorted(R), 'nodes': nodes, 'valid': valid}
def spin_emit(g):
    T, R, nodes, valid = g['T'], g['R'], g['nodes'], g['valid']
    use_area(T); cpy, fixes, tramp = {}, [], {}
    for i, a in enumerate(R):
        n = nodes[a]; cpy[a] = here(); x = n['ins'][0]
        if n['kind'] == 'rmw':
            for y in n['ins'][:3]: emit(struct.unpack('<I', y.bytes)[0])
            fixes.append((len(patch), n['ins'][3], a)); emit(0)         # retry: the copy's exclusive load
        elif n['kind'] in ('acq', 'rel'):   # copied as they are: their branches stay inside the sequence
            cpy[a] = here() + 4 * n['pre']
            for y in n['ins']: emit(struct.unpack('<I', y.bytes)[0])
        elif n['kind'] == 'tst':   # its branch back goes to the original loop, which passes its own spin gate when it is a spin wait itself
            for y in n['ins'][:2]: emit(struct.unpack('<I', y.bytes)[0])
            fixes.append((len(patch), n['ins'][2], ('orig', a))); emit(0)
        elif n['kind'] == 'pc':
            rd, tgt = num(spin_norm(x.reg_name(x.operands[0].reg))), x.operands[1].imm
            emit(ADRP(rd, here(), tgt))
            if x.mnemonic == 'adr': emit(ADDI(rd, rd, tgt & 0xFFF))
        elif n['kind'] == 'br': fixes.append((len(patch), x, None)); emit(0)
        else: emit(struct.unpack('<I', x.bytes)[0])
        if not (n['kind'] == 'br' and x.mnemonic == 'b'):
            ft = a + 4 * (len(n['ins']) - n.get('pre', 0))
            if not (i + 1 < len(R) and R[i + 1] == ft): fixes.append((len(patch), None, ft)); emit(0)   # the next instruction is not the next one copied
    pause = here()
    emit(STP_PRE(29, 30, 31, -16)); emit_gate_call(); emit(BLR(30)); ret = here(); emit(LDP_POST(29, 30, 31, 16))
    gates.append((ret, 'spin', 0, T)); emit(B(here(), cpy[T]))
    def out(t):   # an exit taken by a conditional branch: through a b next to the copy
        if t not in tramp: tramp[t] = here(); emit(B(here(), t))
        return tramp[t]
    for idx, x, info in fixes:
        pc = PATCH_BASE + idx
        if x is None: w = B(pc, cpy.get(info, info))
        elif isinstance(info, tuple): w = spin_rebranch(x, pc, out(info[1]))
        elif info is not None: w = spin_rebranch(x, pc, cpy[info])
        else:
            t, cond = x.operands[-1].imm, x.mnemonic != 'b'
            d = pause if t == T and x.address in valid else cpy[t] if t in cpy and t != T else out(t) if cond else t
            w = spin_rebranch(x, pc, d)
        struct.pack_into('<I', patch, idx, w)
    for b in sorted(valid):   # the original back-edges enter the copy
        x = nodes[b]['ins'][0]
        if x.mnemonic == 'b': put_branch(b, cpy[T])
        else: st = here(); emit(spin_rebranch(x, here(), cpy[T])); emit(B(here(), b + 4)); put_branch(b, st)
    stat('spin')
spin_heads = sorted(spin_cand)

# PEANUTS(upstream-candidate) begin: the search over the heads in C (rwspin_native/rwspin.c, libdmsh_rwspin through ctypes; docs/reference/rewriter.md "The spin
# wait search in C"). It tells which heads have a region, as spin_region would (the same nodes, prune, walk and live registers, transliterated); the regions
# of those heads are then built here by spin_region, as before, so the output is the Python's. Words are decoded there from their bits for the classes that
# give capstone's values (every text word of Super Mario Bros. Wonder's main and sdk, Animal Crossing's and Mario Kart 8 Deluxe's main, and millions of random
# words: dm/tools/tests/test_rwspin.py); any other word, spin_rmw and spin_lock are asked from here (spin_native_ask). Which library (DM_REWRITE_NATIVE):
# unset, on Android libdmsh_rwspin.so (the APK's lib/), elsewhere one built from rwspin.c with the C compiler into a cache folder named after the source's
# SHA-256 (DM_REWRITE_NATIVE_CACHE, default ~/.cache/dmsh_rwspin; built once, by cc or CC); 0 = none (the Python search below); a path = that library. The
# library must carry RWSPIN_SHA, rwspin.c's SHA-256 written here: rwspin.c decides which heads have a region, so a change to it changes this file and with
# it the rewrite key (scripts/pack_android.py rewrite_keys). Without a library, or when the Python cannot answer a question, the Python search runs: the same output
RWSPIN_SHA = '4df593054538f5ade627a76180627035d19d43b967281cd31493774865c1e6ff'
RWSPIN_C = os.path.join(os.path.dirname(os.path.abspath(__file__)), 'rwspin_native', 'rwspin.c')
spin_nat = {}
def spin_native_lib():
    """(the library through ctypes or None, why not)"""
    import ctypes, hashlib, subprocess, tempfile
    want = os.environ.get('DM_REWRITE_NATIVE')
    if want == '0': return None, 'DM_REWRITE_NATIVE=0'
    if want: path = want
    elif sys.platform == 'android': path = 'libdmsh_rwspin.so'
    else:
        try:
            with open(RWSPIN_C, 'rb') as f: sha = hashlib.sha256(f.read()).hexdigest()
        except OSError: return None, 'no rwspin.c'
        if sha != RWSPIN_SHA: return None, 'rwspin.c is not the one patch_nso.py names (RWSPIN_SHA)'
        ext = '.dylib' if sys.platform == 'darwin' else '.dll' if sys.platform == 'win32' else '.so'
        cache = os.environ.get('DM_REWRITE_NATIVE_CACHE') or os.path.join(os.path.expanduser('~'), '.cache', 'dmsh_rwspin')
        path = os.path.join(cache, sha[:16], 'libdmsh_rwspin' + ext)
        if not os.path.exists(path):   # as rwspin_native/build.sh does
            flags = ['-shared', '-fPIC', '-O2', '-std=gnu11', '-fvisibility=hidden', f'-DRWS_SOURCE="{sha}"'] + (['-undefined', 'dynamic_lookup'] if sys.platform == 'darwin' else [])
            try:
                os.makedirs(os.path.dirname(path), exist_ok=True)
                fd, tmp = tempfile.mkstemp(dir=os.path.dirname(path), suffix='.tmp'); os.close(fd)
                try:
                    subprocess.run([os.environ.get('CC') or 'cc', *flags, '-o', tmp, RWSPIN_C], check=True, capture_output=True)
                    os.replace(tmp, path)
                finally:
                    if os.path.exists(tmp): os.unlink(tmp)
            except (OSError, subprocess.CalledProcessError) as e: return None, f'no C compiler build ({type(e).__name__})'
    try: L = ctypes.CDLL(path)
    except OSError as e: return None, f'{path}: {e}'
    L.rws_source.restype = ctypes.c_char_p
    if L.rws_source().decode() != RWSPIN_SHA: return None, f'{path} was not built from the rwspin.c patch_nso.py names (RWSPIN_SHA)'
    L.ask_t = ctypes.CFUNCTYPE(ctypes.c_int, ctypes.c_int, ctypes.c_int64, ctypes.POINTER(ctypes.c_int64))
    P = ctypes.POINTER(ctypes.c_int64)
    L.rws_new.argtypes = [ctypes.c_char_p, ctypes.c_int64, ctypes.c_int64, P, ctypes.c_int64, P, ctypes.c_int, ctypes.c_char_p, ctypes.c_int, ctypes.c_int, ctypes.c_int, L.ask_t]
    L.rws_new.restype = ctypes.c_void_p
    L.rws_free.argtypes, L.rws_free.restype = [ctypes.c_void_p], None
    L.rws_heads.argtypes, L.rws_heads.restype = [ctypes.c_void_p, P, ctypes.c_int64, P, P, P], ctypes.c_int64
    L.rws_asked.argtypes, L.rws_asked.restype = [ctypes.c_void_p, P], None
    L.rws_word.argtypes, L.rws_word.restype = [ctypes.c_uint32, P], ctypes.c_int
    return L, ''
SPIN_NREG = {**{f'x{i}': i for i in range(31)}, 'sp': 31, **{f'v{i}': 32 + i for i in range(32)}, 'nzcv': 64}   # rwspin.c's register bits
def spin_native_reg(r):
    """r's bit (a name beyond rwspin.c's gets the next one; past 127, OverflowError: the job is searched here)"""
    if r not in SPIN_NREG:
        if len(SPIN_NREG) >= 128: raise OverflowError('more than 128 register names')
        SPIN_NREG[r] = len(SPIN_NREG)
    return SPIN_NREG[r]
def spin_native_mask(rs, out, at):
    """the register set rs (names, None left out) as two 64-bit words at out[at], out[at + 1]"""
    m = 0
    for r in rs:
        if r is not None: m |= 1 << spin_native_reg(r)
    for i in (0, 1): v = m >> 64 * i & 0xFFFFFFFFFFFFFFFF; out[at + i] = v - (v >> 63 << 64)
def spin_native_ask(mode, a, out):
    """rwspin.c's question about the word at a, answered with this file's functions: 0 spin_word, 1 spin_rw_at, 2 spin_rmw, 3 spin_lock → 0, or 1 (no answer)"""
    try:
        if len(spin_dec) >= 4096: spin_dec.clear()   # (as spin_region)
        if mode == 0:
            k, tgt, b, st, ld, l0 = spin_word(a)
            if tgt is not None and not -1 << 63 <= tgt < 1 << 63: raise OverflowError('a branch target beyond 64 bits')
            out[0] = {None: 0, 'br': 1, 'pc': 2, 'ok': 3}[k]; out[1] = tgt is not None; out[2] = tgt or 0; out[3] = bool(b)
            out[4] = st is not None; out[5] = -1 if st is None or st[0] is None else spin_native_reg(st[0]); out[6] = -1 if st is None else spin_native_reg(st[1])
            out[7] = bool(ld); out[8] = l0
        elif mode == 1:
            r, w = spin_rw_at(a); spin_native_mask(r, out, 0); spin_native_mask(w, out, 2)
        elif mode == 2:
            m = spin_rmw(a); out[0] = m is not None
            if m: out[1] = spin_native_reg(m[0]); out[2] = m[1]; spin_native_mask(m[2], out, 3)
        else:
            lk = spin_lock(a); out[0] = lk is not None
            if lk:
                out[1] = {'acq': 1, 'rel': 2, 'tst': 3}[lk[0]]; out[2] = spin_native_reg(lk[1]); out[3] = len(lk[2]); out[4] = lk[3]; out[5] = lk[4]
                spin_native_mask(lk[5], out, 6); spin_native_mask(lk[6], out, 8)
        return 0
    except BaseException as e:   # (a callback cannot raise: kept for spin_heads_with_region, which raises it again when it is no error of the answer)
        spin_nat['raised'] = e
        return 1
def spin_native():
    """this process's library state (made on the first call: the text, the touched words, the data blocks), or None"""
    if 'st' not in spin_nat:
        import ctypes
        spin_nat['st'] = None
        L, spin_nat['why'] = spin_native_lib()
        if L is not None:
            n = min(len(IMG), TEXT_END + 64); t = sorted(o for o in spin_touched if 0 <= o < n)
            P = lambda v: (ctypes.c_int64 * max(1, len(v)))(*v)
            spin_nat['ask'] = L.ask_t(spin_native_ask)   # (kept: the library calls it)
            st = L.rws_new(bytes(IMG[:n]), n, TEXT_END, P(t), len(t), P([x for b in DATA_BLOCKS for x in b]), len(DATA_BLOCKS), SPIN_QK, SPIN_PATHS, SPIN_STEPS, SPIN_STORES, spin_nat['ask'])
            if st: spin_nat['lib'], spin_nat['st'] = L, st
            else: spin_nat['why'] = 'rws_new failed'
        if spin_nat['st'] is None and os.environ.get('DM_REWRITE_NATIVE') != '0': print(f'spin wait search: in Python ({spin_nat["why"]})', flush=True)
    return spin_nat['st']
def spin_native_free():
    if spin_nat.get('st'): spin_nat['lib'].rws_free(spin_nat['st'])
    spin_nat.clear(); spin_nat['st'] = None; spin_nat['why'] = 'freed'
# PEANUTS end

def spin_heads_with_region(lo, hi):
    st = spin_native()   # PEANUTS(upstream-candidate): in C (above) when the library is there
    if st:
        import ctypes
        heads = spin_heads[lo:hi]; off = [0]; bes = []
        for T in heads: bes += spin_cand[T]; off.append(len(bes))
        A = lambda v: (ctypes.c_int64 * max(1, len(v)))(*v)
        out = A(heads); spin_nat.pop('raised', None)
        n = spin_nat['lib'].rws_heads(st, A(heads), len(heads), A(bes), A(off), out)
        if n >= 0: return list(out[:n])
        e = spin_nat.pop('raised', None)
        if e is not None and not isinstance(e, Exception): raise e   # a stop (SIGTERM's SystemExit, KeyboardInterrupt) during a question
    return [T for T in spin_heads[lo:hi] if spin_region(T, spin_cand[T])]

def find_spin_regions():
    """spin_region for every candidate head that has one, in address order. Each job takes a run of neighbouring heads (PEANUTS(upstream-candidate);
    before, every nth head, so the slow stretches of code were spread across the workers). A region holds capstone objects, which can't be sent back from a worker, so the workers
    only say which heads have one and the regions are built again here."""
    # PEANUTS(upstream-candidate): a job is a run of neighbouring heads, whose searches read the same words (spin_word decodes each once per process); before,
    # every nth head, which a worker's cache could not share. 32 jobs a worker (in_forks deals them out in turn, Pool hands them out as workers finish) spread the slow stretches
    step = min(32 * WORKERS if WORKERS > 1 else 64, len(spin_heads))   # one worker: 64 jobs only for finer progress lines (the regions are sorted below either way)
    heads = []
    cut = [len(spin_heads) * k // step for k in range(step + 1)] if step else []
    spin_native()   # PEANUTS(upstream-candidate): the library's state made before the workers fork, which share it
    for found in in_parallel(spin_heads_with_region, list(zip(cut, cut[1:])), 'spin'):
        heads += found
    spin_native_free()   # PEANUTS(upstream-candidate)
    return [spin_region(T, spin_cand[T]) for T in sorted(heads)]

progress('spin')
spin_regions = find_spin_regions()   # all found on the unchanged image first: emitting patches back-edges
spin_sites = [(g['T'], sorted(g['valid']), sum(len(g['nodes'][a]['ins']) for a in g['R'])) for g in spin_regions]
for g in spin_regions: spin_emit(g)
if os.environ.get('DM_SPIN_LIST'):
    for T, bes, n in spin_sites: print(f'{NAME} spin wait {T:#x} ({n} instructions), back-edges ' + ' '.join(f'{b:#x}' for b in bes))

progress('write')
os.makedirs(outdir, exist_ok=True)
P = lambda ext: os.path.join(outdir, f'{NAME}.{ext}')
patch = patch_front
BACK_LEN = (len(patch_back) + 0x3FFF) & ~0x3FFF
if FAR:   # patch area before the base: file = text + ro + data (padded to 16K) + patch area (TWO: the front area padded to 16K, then the back area, padded to 16K)
    if BIG_TEXT and len(patch) > FRONT - 0x4000 and 'DM_PATCH_FRONT' not in os.environ:
        need = (len(patch) + 0x4000 + 0xFFFF) & ~0xFFFF
        print(f'{NAME}: patch area of {len(patch):#x} bytes does not fit in {FRONT:#x} before the base; rewriting again with {need:#x}', flush=True)
        if os.environ.get('DM_IN_PROCESS'):   # PEANUTS: run inside the app's process (pack_android.run_in_process): no exec there; it runs this again with the variable, after this run is undone
            sys.exit({'rerun_env': {'DM_PATCH_FRONT': hex(need)}})
        if os.name == 'nt':   # Windows has no exec: os.execve starts a new process and ends this one, and the caller would take this one's exit as the rewrite's
            import subprocess; sys.exit(subprocess.call([sys.executable] + sys.argv, env=dict(os.environ, DM_PATCH_FRONT=hex(need))))
        os.execve(sys.executable, [sys.executable] + sys.argv, dict(os.environ, DM_PATCH_FRONT=hex(need)))
    assert len(patch) <= FRONT - 0x4000, f'patch area of {len(patch):#x} bytes does not fit in the {FRONT:#x} before the base'
    if TWO:
        assert IMAGE_SIZE <= BACK_OFF, 'back patch area overlaps the key page or the frame step page'
        IMAGE_SIZE = BACK_OFF + BACK_LEN
        patch = patch + bytearray(-len(patch) & 0x3FFF) + patch_back + bytearray(BACK_LEN - len(patch_back))
    open(P('patched.bin'), 'wb').write(IMG + bytearray(FILE_IMAGE_LEN - len(IMG)) + patch)
else:
    open(P('patched.bin'), 'wb').write(IMG + bytearray(PATCH_OFF - len(IMG)) + patch)
import hashlib
with open(os.path.join(outdir, 'build_src.sha256'), 'w', encoding='utf-8', newline='\n') as f:   # the same for every module: the rewriter and every patch file, by path from dm/tools
    for src_ in (os.path.abspath(__file__), nso.__file__, nso_code.__file__, nso_asm.__file__, ue_cvar.__file__, ue_malloc.__file__, fps_target.__file__, ue_region.__file__, os.path.join(os.path.dirname(ue_malloc.__file__), 'loader_census.py'), *PATCH_FILES): f.write(hashlib.sha256(open(src_, 'rb').read()).hexdigest() + f'  {os.path.relpath(os.path.abspath(src_), os.path.dirname(os.path.abspath(__file__))).replace(os.sep, "/")}\n')
with open(P('fixups.tsv'), 'w', encoding='utf-8', newline='\n') as f:
    f.write(f'# PATCH_OFF\t{PATCH_OFF:#x}\n# KEY_PAGE_OFF\t{KEY_PAGE_OFF:#x}\n# KEY_PAGE_SIZE\t0x4000\n# TEXT_END\t{TEXT_END:#x}\n# RO_OFF\t{RO_OFF:#x}\n# DATA_OFF\t{DATA_OFF:#x}\n')
    if FAR: f.write(f'# IMAGE_SIZE\t{IMAGE_SIZE:#x}\n# FILE_IMAGE_LEN\t{FILE_IMAGE_LEN:#x}\n')   # patch area before the base (negative PATCH_OFF): whole image size, length of the image part of the file
    if TWO: f.write(f'# BACK_OFF\t{BACK_OFF:#x}\n# BACK_LEN\t{BACK_LEN:#x}\n')   # the back patch area (TWO): its offset in the image, and its length, the last bytes of the file
    for k in KEY_INDEX: f.write(f'# KEY_{k}_IDX\t{KEY_INDEX[k]}\n')
    if TARGET == 'android': f.write('# TARGET_ANDROID\t1\n')   # the slot base of Targets above: an Apple host refuses this module, an Android host every other
    if FS_STATE_OFF and USE_FS_STATE:
        key = 'FPS_LIMIT_STATE_OFF' if LIMIT_STATE else 'FPS_STATE_OFF'
        f.write(f'# {key}\t{FS_STATE_OFF:#x}\n')
    if OOT_PATCHES: f.write('# OOT_PATCHES\t1\n')
    if UE_SELF[0]: f.write(f'# UE_MALLOC_SELF\t{UE_SELF[0]:#x}\n# UE_MALLOC_SELF_PTR\t{UE_SELF[1]:#x}\n')   # what the cut constructor would have published (ue_malloc.self_stores)
    if UE_TLS: f.write(f'# UE_TLS_ALLOC\t{UE_TLS[0]:#x}\n# UE_TLS_FREE\t{UE_TLS[1]:#x}\n')   # the thread-local allocator pair over the cut object (ue_malloc.tls_pair)
    if UE_CALLS: f.write(f'# UE_MALLOC_VT\t{UE_VT:#x}\n# UE_MALLOC_SLOT\t{UE_SLOT:#x}\n')   # PEANUTS: UE_CALLS. Unreal's FMallocBinned3 (ue_malloc.py): its vtable and the slot of its name getter, which names the slot layout
    if UE3_GMALLOC: f.write(f'# UE3_GMALLOC_OBJ\t{UE3_GMALLOC[0]:#x}\n# UE3_GMALLOC_VT\t{UE3_GMALLOC[1]:#x}\n# UE3_GMALLOC_CUT\t{UE3_GMALLOC[2]:#x}\n')   # UE3's GMalloc setup cut (rule ue3_gmalloc): the object, its vtable and the cut, for the host's allocator (hle_uemalloc.c)
    if FPS_TARGET_PTR is not None: f.write(f'# FPS_TARGET_PTR\t{FPS_TARGET_PTR:#x}\n# FPS_TARGET_FIELD\t{FPS_TARGET_FIELD:#x}\n')   # a target frame rate the game steps by (fps_target.py)
    for n, o in UE_CVARS.items(): f.write(f'# UE_CVAR:{n}\t{o:#x}\n')   # Unreal console variables (ue_cvar.py): the TAutoConsoleVariable registered under each name
    if RENDER_SCALE: f.write('# RENDER_SCALE\t1\n')   # a render-scale stub reads state +0x10 (the loader ignores the key; dm/games/settings.py offers the setting by it)
    if NAME == 'main':
        for capability in PATCHES['CAPABILITIES'].get(BUILD_ID, ()):
            assert re.fullmatch(r'[A-Z][A-Z0-9_]*', capability), f'invalid capability {capability}'
            f.write(f'# {capability}\t1\n')
    f.write(f'# BUILD_ID\t{BUILD_ID}\n')   # the host identifies the build by it: features with hard-coded addresses only run on the build they belong to
with open(P('gates.tsv'), 'w', encoding='utf-8', newline='\n') as f:
    for ret, k, arg, orig in gates: f.write(f'{ret:#x}\t{k}\t{arg}\t{orig:#x}\n')
with open(P('sites.tsv'), 'w', encoding='utf-8', newline='\n') as f:
    for a in sorted(kinds):
        if a not in done: f.write(f'{a:#x}\t{kinds[a][0]}\n')
    for wseg in windows: f.write(f'{wseg[0].address:#x}\tW\t{wseg[-1].address + 4:#x}\n')
    for a, (b, c) in jumps.items(): f.write(f'{a:#x}\tJ\t{b:#x}\t{c}\n')
    for a, tgt in tabjumps.items(): f.write(f'{a:#x}\tT\t' + ' '.join(f'{t:#x}' for t in tgt) + '\n')   # offset-table jump and all its targets
    for t, bes, n in spin_sites: f.write(f'{t:#x}\tS\t' + ' '.join(f'{b:#x}' for b in bes) + '\n')   # spin wait: its head and the back-edges that enter its copy
with open(P('cuts.tsv'), 'w', encoding='utf-8', newline='\n') as f:
    f.write(f'# BUILD_ID\t{BUILD_ID}\n')
    for off, ob, nb, why in cuts: f.write(f'{off:#x}\t{ob}\t{nb}\t{why}\n')   # Columns: offset, original bytes, new bytes, reason
# The text words whose instructions no longer run as the file has them: every word this rewriter changed (sites, cuts, lock
# acquires, jump tables), the windows whose copies in the patch area run instead, and the spin waits' instructions, which run
# from their copies after the first pass. Runs of offset and length; the host's cheat engine refuses a write into any of them
# (hle_cheats.c main_write_pages: a cheat's instruction there would undo a site or never run)
def changed_runs():
    words = set()
    for o in range(0, TEXT_END, 0x1000):   # whole blocks first: almost all of the text is unchanged
        if IMG[o:o + 0x1000] != ORIG_TEXT[o:o + 0x1000]:
            words.update(w for w in range(o, min(o + 0x1000, TEXT_END), 4) if IMG[w:w + 4] != ORIG_TEXT[w:w + 4])
    for wseg in windows: words.update(range(wseg[0].address, wseg[-1].address + 4, 4))
    for g in spin_regions:
        for a in g['R']:
            n = g['nodes'][a]; pre = n.get('pre', 0)
            words.update(a + 4 * (i - pre) for i in range(len(n['ins'])))
    runs = []
    for w in sorted(words):
        if runs and runs[-1][0] + runs[-1][1] == w: runs[-1][1] += 4
        else: runs.append([w, 4])
    return runs
with open(P('changed.tsv'), 'w', encoding='utf-8', newline='\n') as f:
    f.write(f'# BUILD_ID\t{BUILD_ID}\n')
    for off, n in changed_runs(): f.write(f'{off:#x}\t{n:#x}\n')   # Columns: offset, length in bytes
# PEANUTS: <name>.orig.bin: the file's own bytes of those runs, one after the other in the table's order. A companion package's module reads the game's code to check
# that it is the build it knows (a hash of a function's bytes) and to take addresses from its instructions; the Peanuts companion host gives it these bytes in place of the
# rewritten ones (dm/peanuts/peanuts.c rt_orig). Fire Emblem: Three Houses' companion found 2 of its 42 map functions changed (x18 sites) and showed no monastery map
with open(P('orig.bin'), 'wb') as f:
    for off, n in changed_runs(): f.write(ORIG_TEXT[off:off + n])
with open(P('obs.tsv'), 'w', encoding='utf-8', newline='\n') as f:
    f.write(f'# BUILD_ID\t{BUILD_ID}\n')
    for off, oid, ow, why in obs: f.write(f'{off:#x}\t{oid}\t{ow}\t{why}\n')
# PEANUTS begin: cross-module branches (--xmod). A code mod made for the console may branch straight from one module into another: Luminescent Platinum for Pokemon
# Brilliant Diamond 1.3.0 patches 106 b / bl into main that go to its own subsdk1, and that module calls main 1,228 times the same way, each at the distance the two have on
# the console, where rtld puts every module right after the one before it. The host's modules stand farther apart (each carries its key page and patch area), so the loader
# aims each such branch again once it knows the bases (dm/host/loader.c xmod_apply), from <name>.xmod.tsv: the instruction's offset in this image, b or bl, the module it
# goes to and the offset there. The layout file (dm/tools/xmod.py write_layout) has tab-separated rows:
#   module <name> <offset from main on the console> <text length> <size on the console>   every module of the build, in the console's order
#   scan all | scan sites, then site <offset> rows   where to look: all the code (a module the mod supplies), or only the words a patch changed (the game's own module:
#                                                    a word of its data that reads as a far branch is never one)
#   in <offset> <from>                               an offset of this module that another module branches to
#   inptr <offset> <from>                            an offset of this module that another module keeps the address of
# A branch that leaves this module and lands in no other module's code stops the rewrite, and so does one this rewriter moved (a site, a window, a spin wait's copy:
# the loader patches the word where the file has it) and one that comes in at the middle of a window or a retry block, whose instructions run from their copy.
# Addresses kept as data are listed too, as ptr rows (scan all only: a module the mod supplies): a relocation that makes an address outside the module (xmod.py
# far_pointers; that mod's subsdk1 has 116 in its GOT, for the globals and functions of main it uses) is a pointer into another module at the console's distance. The slot is
# where the file has it (this rewriter moves no data and no relocation table), the loader stores the real address there after it has relocated the module. One
# that lands in no module stops the rewrite; one into another module's code follows the rule of a branch coming in; one into its data or bss needs nothing: the
# image keeps the file's offsets up to the end of bss, and the key page and the patch area come after
def xmod_table():
    mods, sites, scan, incoming, n_inptr = {}, [], None, [], 0
    with open(XMOD, encoding='utf-8') as f:
        for line in f.read().splitlines():
            c = line.split('\t')
            if c[0] == 'module': mods[c[1]] = (int(c[2], 16), int(c[3], 16), int(c[4], 16))
            elif c[0] == 'scan': scan = c[1]
            elif c[0] == 'site': sites.append(int(c[1], 16))
            elif c[0] in ('in', 'inptr'): incoming.append((int(c[1], 16), c[2])); n_inptr += c[0] == 'inptr'
    if NAME not in mods or scan not in ('all', 'sites'): sys.exit(f'[RED] {NAME}: {XMOD} is not a cross-module layout of this module')
    own, _, size = mods[NAME]
    moved = {w for off, n in changed_runs() for w in range(off, off + n, 4)} | done
    rows, far, other = [], [], 0
    for o in sorted(sites) if scan == 'sites' else (o for s, e in CODE_RANGES for o in range(s, e & ~3, 4)):
        if o < 0 or o + 4 > TEXT_END or o & 3: continue
        w = struct.unpack_from('<I', ORIG_TEXT, o)[0]
        if w & 0x7C000000 != 0x14000000:   # not b / bl: count what else points out of the module by its own position
            if w & 0x1F000000 == 0x10000000:   # adr, adrp
                d = ((w >> 5) & 0x7FFFF) << 2 | (w >> 29) & 3; d -= (d & 0x100000) << 1
                t = (o & ~0xFFF) + (d << 12) if w >> 31 else o + d
            elif w & 0x3B000000 == 0x18000000: d = (w >> 5) & 0x7FFFF; t = o + 4 * (d - ((d & 0x40000) << 1))   # ldr literal
            else: continue
            other += not 0 <= t < size
            continue
        d = w & 0x3FFFFFF; t = o + 4 * (d - ((d & 0x2000000) << 1))
        if 0 <= t < size: continue
        kind = 'bl' if w >> 31 else 'b'
        to = next((m for m, (at, text, _) in mods.items() if m != NAME and at <= own + t < at + text), None)
        if to is None: far.append(f'{NAME}+{o:#x} {kind} to {NAME}{t:+#x} (main{own + t:+#x} on the console): in no module\'s code'); continue
        if o in moved: far.append(f'{NAME}+{o:#x} {kind} to {to}+{own + t - mods[to][0]:#x}: the rewriter moved this instruction (a rewrite site, a window or a spin wait)'); continue
        assert bytes(IMG[o:o + 4]) == ORIG_TEXT[o:o + 4], f'{o:#x}'
        rows.append((o, kind, to, own + t - mods[to][0]))
    ptrs = []
    if scan == 'all':
        import xmod
        img_end = MOD.segments[2][0] + MOD.segments[2][1]   # text + ro + data, as the file has them: where a relocation's slot can be
        for o, t in xmod.far_pointers(IMG[:img_end], size):
            to = next((m for m, (at, _, msize) in mods.items() if m != NAME and at <= own + t < at + msize), None)
            if to is None: far.append(f'{NAME}+{o:#x} holds the address {NAME}{t:+#x} (main{own + t:+#x} on the console): in no module'); continue
            if o & 7 or not TEXT_END <= o <= img_end - 8: far.append(f'{NAME}+{o:#x} holds the address of {to}+{own + t - mods[to][0]:#x}: the slot is not a word of the module\'s data'); continue
            ptrs.append((o, 'ptr', to, own + t - mods[to][0]))
    win_mid = {x.address for wseg in windows for x in wseg[1:]}
    for t, frm in incoming:
        if t in win_mid or t in rmid_all: far.append(f'{frm} branches or points to {NAME}+{t:#x}: the middle of a window or retry block, which runs from its copy')
    if far:
        for line in far[:20]: print(f'[RED] cross-module branch: {line}')
        sys.exit(f'[RED] {NAME}: {len(far)} cross-module branches or pointers cannot be kept ({len(rows) + len(ptrs)} can): the build with this mod is refused')
    with open(P('xmod.tsv'), 'w', encoding='utf-8', newline='\n') as f:
        f.write(f'# BUILD_ID\t{BUILD_ID}\n')
        for o, kind, to, t in rows + ptrs: f.write(f'{o:#x}\t{kind}\t{to}\t{t:#x}\n')   # Columns: offset in this image, b or bl or ptr (a data word holding an address), the module it goes to, offset there
    into = {m: sum(1 for r in rows if r[2] == m) for m in mods}
    n_site = sum(1 for t, _ in incoming if t < TEXT_END and bytes(IMG[t:t + 4]) != ORIG_TEXT[t:t + 4])
    pinto = {m: (sum(1 for r in ptrs if r[2] == m), sum(1 for r in ptrs if r[2] == m and r[3] < mods[m][1])) for m in mods}
    print(f'{NAME}: xmod: {len(rows)} branches out' + ''.join(f', {n} into {m}' for m, n in into.items() if n) + f'; {len(incoming) - n_inptr} come in, {n_site} of them at a rewritten instruction (its stub runs)'
          + (f'; {len(ptrs)} pointers out' + ''.join(f', {n} into {m} ({c} of them into its code)' for m, (n, c) in pinto.items() if n) if ptrs else '') + (f'; {n_inptr} pointers come in' if n_inptr else ''))
    if other: print(f'[RED] {NAME}: {other} adr / adrp / ldr literal words point outside the module by their own position: not re-aimed (data in the code, or the mod reads another module that way)')
if XMOD: xmod_table()
# PEANUTS end
print(NAME, stats, 'cuts', len(cuts), 'obs', len(obs), 'patch', len(patch_front) + len(patch_back), 'PATCH_OFF', hex(PATCH_OFF), *(('BACK_OFF', hex(BACK_OFF), 'back', len(patch_back)) if TWO else ()), 'slot_refs', len(fix), 'gates', len(gates))
if DATA_BLOCKS: print(NAME, 'data blocks left alone:', ', '.join(f'{s:#x}..{e:#x}' for s, e in DATA_BLOCKS))
