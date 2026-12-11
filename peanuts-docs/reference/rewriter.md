# Rewriter

The NSO rewriter (`dm/tools/patch_nso.py`) and its per-build tables (`dm/tools/sdk_patches.tsv` rows, which `dm/tools/sdk_patches.py` reads, a profile's `patches.tsv` rows and `patches.py` code). Each entry: symptom, cause, fix, the games it was found on. The [symptom index](../agents/symptoms.md) lists every symptom.

## Disassembler dependencies

### Capstone API version

- **Symptom:** `NameError: name 'CS_ARCH_ARM64' is not defined` at the start of `patch_nso.py`; now `[RED] Capstone 6.… is unsupported` from the NSP script or `patch_nso.py`.
- **Cause:** Capstone 6 renames the architecture to `CS_ARCH_AARCH64` and the operand constants (`ARM64_OP_*`); the rewriter uses the Capstone 5 API. PyPI's Capstone 6 releases are pre-releases (6.0.0a…), so a plain `pip install capstone` gets 5.x; a `--pre` install or another package's requirement brings in 6.
- **Fix:** install `capstone>=5,<6` (README and CI). `patch_nso.py` checks the major version (`cs_version()`) before it disassembles anything, and the NSP script checks it before building or surveying, so the extraction is not wasted; both print the install command for the Python that runs them. Capstone 6 is not supported.
- **Found on:** [Celeste](../../dm/games/01002B30028F6000/README.md#found-on-this-game).

## Patches across updates

### Function-matched cuts for unregistered builds

- **Symptom:** an updated game loses a needed cut because its NSO build ID changed, although the relevant code still matches a verified version; the rewriter reports `[RED] function patch ... skipped` when that match cannot be established, and the NSP script ends with `[RED] main: no function patch carries the registered builds' fixes to this build` or `[RED] main: function patches not applied` (Super Smash Bros. Ultimate 13.0.1: a static-initialiser abort in `nninitStartup`, GitHub issue #375).
- **Cause:** fixed-address `CUTS` correctly apply only to their registered builds. Copying an old address, or matching a short instruction sequence, does not identify the updated function.
- **Fix:** a profile can opt individual cuts into `MATCH_CUTS` (`match` rows of its `patches.tsv`, [format](../../dm/games/README.md)). The shared matcher, `dm/tools/nso_match.py`, selects a unique complete unwind function by length and SHA-256 fingerprint. It retains constants, registers and internal branch destinations; normalizes relocation addresses; and checks the normalized bodies of direct callees or their imported symbol names. Original bytes are checked again before a cut is applied. Missing boundaries, unknown callees, changed code and ambiguous matches produce a red diagnostic and no cut. Every locator fails closed this way, and a new one must too: exactly one match with its assumptions checked, or no change (`dm_ue_cvar` in the host as well: a console variable whose name is registered twice is not written). That is what makes a looser binding safe on builds nobody has seen ([Binding](../agents/game-patches.md#binding)). Overlapping rules stop the rewrite. Every accepted cut is recorded in `<module>.cuts.tsv` with `[function match]` in its reason. Rules with the same `name` are one patch's reviewed implementations, for a function a build changed (another size, or the cut at another offset in it). Exactly one of them must match: the log names the implementation that did, and a red line appears only when none matches or more than one does. Before this, each implementation logged a red line on every build it did not match.
  - **A patch of several functions** (`{'name', 'functions': [{'size', 'fingerprints', 'cuts'}, ...]}`) applies whole or not at all: every function must match exactly once, at distinct places, or none of its cuts applies, and the red line names each function that did not match. Use it when the cuts depend on each other, as a constant used in several functions does (a region size, the place it derives, the bound checks of its end): applying some of them leaves code that disagrees about the layout, which fails later and less clearly than the original abort. Before this, rules were independent, so a constant split over several functions could not be enrolled safely.
  - **What an unregistered build kept:** for a module whose build is not registered, the rewriter writes `<module>.match.tsv`: the cuts of the registered builds of that module (the repository profile's `build` rows) and each patch's result. The NSP script reports it with the build: a red line when registered cuts have no function patch at all, or when a patch did not apply; the build itself goes on, since a derived profile is best-effort.
- **SDK-wide patches:** `dm/tools/sdk_patches.py`'s `MATCH_CUTS` (`{'sdk': [rule, ...]}`) apply to every game's `sdk` of a build with no `CUTS`, whatever the profile; a build that must keep Nintendo's code registers an empty `CUTS` list (a `keep` row in `dm/tools/sdk_patches.tsv`). Before, they skipped a build the selected profile's `build` rows name, which kept a registered row for every such build even where the rules gave the same cuts (18 builds' rows were removed when that changed). A patch that finds no reviewed implementation is logged as a plain line and listed by the NSP script without red, since a module may not need it ([The SDK's address-region node area](memory.md#the-sdks-address-region-node-area)). The NSP script's rewrite step keys its reuse on the profile's `build` rows as well. A callee that is one of the SDK's system call wrappers (`svc #n; ret`, assembly with no unwind entry) is identified by its call number.
- **Scope:** the profile selected by `DM_GAME`, keyed by module name. A derived profile still uses that repository profile's rules, even when the repository has no matching rules or patch file; an external-only provisional profile can supply its own. External files cannot replace or enroll a repository profile's matching rules. Other games' rules never participate. A build with registered `CUTS` uses those instead, including an explicitly empty list. SDK patches, observation gates, frame-step stubs and fixed host addresses retain their existing build-ID gates. The rewrite cache includes the selected profile's patch file even for unknown builds, the selected game ID and the matching tool. Repeated search roots or symlinks to the same patch file are loaded and counted once; distinct files claiming the same build still stop the rewrite.
- **Limits:** this is an opt-in code-identity check, not automatic compatibility for every game update. Direct callee bodies are checked one level deep; their callees, indirect-call targets and external data layouts are not proven unchanged. Enroll only a cut whose assumptions remain valid under those changes. Prefer fixing the general host behavior when possible. A replacement must contain no PC-relative instruction; relocated branch replacements need a different mechanism. Failure leaves the game potentially without its workaround, and stays visible in the rewrite log.
- **Found on:** [Super Mario Bros. Wonder](../../dm/games/010015100B514000/README.md#memory), whose former resource-heap allowance was missing on 1.0.1. The shared matcher remains, but Wonder's allowance and matching rule were later removed after the general command-record fix described in its game note. Same-name implementations: [Taiko Risshiden V DX](../../dm/games/0100346017304000/README.md#frame-rate), whose frame-limiter cut has one implementation for 1.1.1 and one for the base game, where the function is shorter. A patch of several functions: [Super Smash Bros. Ultimate](../../dm/games/01006A800016E000/README.md#memory), whose 11 engine-region cuts lay in four functions (gone since the profile states its 39-bit address space and the alias region is the Switch's 64 GB). SDK-wide: the AddressRegionManager node area and the 2 MB alignment of large regions (SDK 20's), from the SDK builds of 20 games ([The SDK's address-region node area](memory.md#the-sdks-address-region-node-area)).

To enroll a cut for any game's own module:

1. Start from a verified fixed cut and its original NSO. Run `python3 dm/tools/nso_match.py <module.nso> <offset> <old hex> <new hex> <reason>` with the tools' Python environment. It emits a rule containing `name`, `size`, `fingerprints` and function-relative `cuts`, and rejects an ambiguous reference. For cuts that must apply together, `python3 dm/tools/nso_match.py <module.nso> --registered <name>` makes one patch of every cut registered for that NSO's build ID, grouped by function. Keep game files and scratch outputs in the game's NSP work folder.
2. Check the function and callees in another known build using `nso_fnmap.py` and disassembly. Check that the cut still has the same effect. `Image.match_patch(rule)` must resolve the reviewed locations. If a reviewed implementation differs, generate its fingerprint separately; combine fingerprints only when function size and relative cuts agree, and otherwise add the implementation as another rule under the same name. Retain exact `CUTS` for known builds.
3. Add the rule as `match` / `match_function` / `match_cut` rows for `main` (or the appropriate non-SDK module) in that game's `patches.tsv` (the JSON `nso_match.py` prints: `name`, `size`, `fingerprints` and each cut; [format](../../dm/games/README.md)). Record the evidence and remaining runtime validation in the game's note. Do not transplant a workaround into unrelated games.
4. Verify an unregistered build-ID copy through the rewriter, comparing its output with the known fixed cut, and run `test_nso_match.py`, `test_patches.py` and `test_nro_pack.py`. The matching tests use synthetic modules from two profiles to check relocation, rejection and isolation without game files.

### Cheats carried across game updates

- **Symptom:** after a game update, the Cheats menu lists only `Cheats for build … (another version of the game)`, and nothing runs. Or a cheat file converted to the new build by hand writes into the wrong place: a table instead of a variable, or code that moved.
- **Cause:** Atmosphère cheats name fixed offsets into the main NSO, valid for the one build the file is named after. An update moves code and data by different amounts in different parts of the image; a single shift is a guess.
- **Fix:** `scripts/cheat_anchor.py` anchors each address to the game's code and compiles the cheats for any build ([Cheats that survive game updates](../development/development.md#cheats-that-survive-game-updates)):
  - data through the adrp pairs (and relocated `.data` slots) that reference the nearest address at or below it;
  - code sites through `nso_match.py`'s function fingerprints, then the tool's own fallbacks (the body digest, then a unique masked window), with a code site's original words always checked;
  - ASM code caves through the padding before the read-only data.

  The result is plain Atmosphère text, so it runs on any engine.
- **Found on:**
  - FINAL FANTASY CRYSTAL CHRONICLES Remastered Edition: the 1.0.1 cheatslips file, anchored on the cartridge's `main`, compiles to exactly the hand-verified +0x43680 on 1.0.3 (12 of 12 cheats, 4 of 4 references each). The 1.0.3 file (5 ASM cheats with a code cave, 7 stat cheats, Mog's fatigue) compiles back to identical writes on 1.0.3 and to all 18 entries on the cartridge's build (code sites: 4 exact, 3 by body digest, 2 by window).
  - [13 Sentinels: Aegis Rim](../../dm/games/01003FC01670C000/README.md#cheats): a 1.10 Ryujinx list compiles back to identical writes and to 1.00, where every site lies 0x330 lower and the hook site was found by its body digest.

### Build-gated stubs without a frame clock

- **Symptom:** a verified main build needs one instruction replaced by a short sequence that does not fit at its address (a branch to code in the patch area), with no frame pacing. Written as `patches.tsv` `step_*` rows, the build gets `FPS_STATE_OFF` in its fixups and a reserved state page, which can move the patch area.
- **Cause:** `patch_nso.py` reserved the frame step state page for every main with a `FRAME_STEP`, whether its stubs read the page or not.
- **Fix:** `nso_match.py` `frame_step_program` marks whether the rows read the state page (`step_adrp ... state`, `step_render_scale`, `step_reloc_site`). Only such a frame step gets the page and `FPS_STATE_OFF`. Rows that never read it are written through the same byte-checked sites, puts and patch area, with no state page, and the [patch index](../agents/game-patches.md) lists their sites as stubs ([dm/games/README.md](../../dm/games/README.md), `patches.tsv`). Every profile's step rows on `dev` read the page, so their rewrite is unchanged.
- **Found on:** [Pikmin 4](../../dm/games/0100B7C00933A000/README.md#frame-rate): the 2.0.0 cutscene fade's time conversion, proposed as rows instead of `patches.py` code.

## Jump tables

### Offset jump tables through x18 read at rewrite time

- **Symptom:** `jump table <addr>` assertion in `patch_nso.py`, in a Unity / IL2CPP `main`.
- **Cause:** the compiler used `x18` for jump-table shapes other than the ones the rewriter knew. One of them is an offset table: `ldrsw x18, [xB, x18, lsl #2]; add x18, x18, xB; br x18`. (The same `main` also uses `x18` for an indirect call and an `alloca`: see [Indirect calls through x18](#indirect-calls-through-x18) and [Stack pointer writes through x18](#stack-pointer-writes-through-x18).)
- **Fix:** the rewriter reads the offset table's targets at rewrite time (`site_br_tab` in `patch_nso.py`).
- **Found on:** [Fire Emblem Engage](../../dm/games/0100A6301214E000/README.md) `main`: 7 jump tables (beside 1 call and 1 `sp` write).
- **Check:** [Super Mario Bros. Wonder](../../dm/games/010015100B514000/README.md)'s output stays byte-identical.

<!-- PEANUTS(upstream-candidate): scheduled offset jump tables -->
### Offset jump tables with a distant unsigned guard

- **Symptom:** `AssertionError: jump table 7a352c` in `patch_nso.py`.
- **Cause:** the compiler scheduled independent instructions between the unsigned bounds check, the signed offset load and the indirect branch. The check fell outside the short search window.
- **Fix:** the last resolver follows the reaching register and flag definitions back from `br x18`. A local 32-bit index definition or a full-width comparison proves the index fits the unsigned `cmp; …; b.hi` guard. The resolver follows an `adrp` plus immediate `add` to the read-only table, adds each signed 32-bit entry to the table base and checks that every destination decodes inside the unwind function. It checks the dispatch for intervening control flow and rejects direct branches or resolved tables that would bypass its setup. Older resolvers retain priority.
- **Found on:** Resident Evil 6 (provisional profile, v131072, SDK 6.5.0), `main+0x7a352c`.

### Offset jump tables with the bounds check on another register

- **Symptom:** `jump table <addr>` assertion in `patch_nso.py`, in a `subsdk`.
- **Cause:** the offset-table form `ldrsw x18, [xB, xI, lsl #2]; add x18, x18, xB; br x18` with the bounds check on another register: the index in `w0` (`sub w0, w18, #0xd1; cmp w0, #0x31`), a copy (`cmp w21, #7; …; mov w18, w21`) or a masked copy (`and w16, w18, #0x3f; cmp w16, #0xe; …; and x18, x18, #0x3f`). The entry may also be loaded into another register, with only the `add` writing `x18` (Cuphead, Unity 2017.4: `cmp w17, #7; ldrsw x17, [x15, x17, lsl #2]; add x18, x17, x15`).
- **Fix:** `jump_offsets` follows `mov` copies back to the `cmp` and accepts a check on the same `and` of the same, unchanged source.
- **Found on:** [The Legend of Zelda: Link's Awakening](../../dm/games/01006BB00C6F0000/README.md) (GLSLC and movie modules); [Cuphead](../../dm/games/0100A5C00D162000/README.md) (the entry loaded into another register).
- **Check:** [Fire Emblem Engage](../../dm/games/0100A6301214E000/README.md)'s output stayed byte-identical.

### Index copied before the bounds check

- **Symptom:** `jump table <addr>` assertion where the index is a copy made before the check (`mov w0,w18`, then 41 instructions holding two other jump tables on `x0`, then `cmp w18,#4; b.hi; ldrsw x18,[x11,x0,lsl #2]; add x18,x18,x11; br x18`).
- **Cause:** every other form follows copies made after the bounds check.
- **Fix:** `check_before_copy` accepts the `cmp` and `b.hi` right before the load when a `mov wI, wS` is the last writer of both registers; capstone lists a `cmp`'s first operand as written, which the search skips. The search follows the function boundary rather than an arbitrary instruction count, stopping at undecodable gaps and calls that can clobber either register. It runs only when every other form has failed.
- **Found on:** [DRAGON QUEST XI S: Echoes of an Elusive Age – Definitive Edition](../../dm/games/01006C300E9F0000/README.md) `main+0x2dd8cd0`; [Mario + Rabbids Kingdom Battle](../../dm/games/010067300059A000/README.md) `subsdk0+0x7340b8`, whose copy is 71 instructions before the load, across two switches preserving both registers (beyond the former 64-instruction limit).
- **Note:** before fixing one site, a census of all of them saves a run per site: a copy of `patch_nso.py` whose assert prints and continues found this one alone among the 25,508 `x18` sites. That `main` has no unwind entries for its first 70 MB, so the rewriter disassembles them as one function and takes 6 minutes (see [Long functions analysed in pieces](#long-functions-analysed-in-pieces)).

### The same bounds check on every path into the load

- **Symptom:** `AssertionError: jump table <addr>` at a `ldrsw x18,[xB,xI,lsl #2]; add x18,x18,xB; br x18` reached by more than one bounds check: two `b.ls` after `cmp w18,#4` and the fall-through of a third `cmp w18,#4; b.hi`, with the index copied before them all. <!-- PEANUTS -->
- **Cause:** `check_before_copy` walks back in address order from the load and stops at a block in between that writes `x18` on its way out of the function, though no path into the load passes through it. <!-- PEANUTS -->
- **Fix:** `jump_guarded_paths`, tried after every other form so their sites come out the same: every edge into the load must be a guard of one register against one bound, and every path back from each guard (direct branches, fall-through, and the function's other switches, each a table of known targets) must meet `mov wI, wS` before a write of either register, a call or the function's start. Tests: `test_jump_copies.py` `GuardedPaths`. <!-- PEANUTS -->
- **Found on:** Spyro Reignited Trilogy 1.01 (`010077B00E046000`) `main+0x22eb86c`, five targets; its `main`, `subsdk0` and `sdk` rewrite on the PC and on the phone. <!-- PEANUTS -->

### 64-bit bounds check of the index

- **Symptom:** `jump table <addr>` assertion in `patch_nso.py` on an offset table whose index is checked with a 64-bit compare (`cmp x22, #0x10; …; b.hi; adrp x18 + add x18; mov x0, x18; ldrsw x18, [x0, x22, lsl #2]; add x18, x18, x0; br x18`).
- **Cause:** `jump_offsets` took only a 32-bit `cmp wI, #N` as the bounds check. A 64-bit compare bounds the index as well (the load uses the whole `xI`); here the table base also reaches the load through a copy, so only the far-base pass reads it.
- **Fix:** in its last pass (`far_base`), `jump_offsets` accepts `cmp xI, #N` on the index too. The earlier passes are unchanged, so modules that rewrote before come out the same.
- **Found on:** [OCTOPATH TRAVELER](../../dm/games/010057D006492000/README.md) `main+0x1676f58` (1.0.5), the only such site in that `main`.

### Index zero-extended after a 32-bit bounds check

- **Symptom:** `jump table <addr>` assertion in `patch_nso.py` where the index is made with a 64-bit `and` by `0xffffffff` after the check (`cmp w8, #4; b.hi; and x18, x8, #0xffffffff; ldrsw x18, [x16, x18, lsl #2]; add x18, x18, x16; br x18`).
- **Cause:** `jump_offsets` took the `and` as a mask and looked for the same mask on the checked register, which has none, so no form matched.
- **Fix:** a 64-bit `and` with `0xffffffff` zero-extends the source's low 32 bits. `jump_zero_extended` recognizes a 32-bit `cmp` of that source followed by `b.hi` out of the dispatch. The source stays unchanged up to the mask, the index up to the load, the loaded entry and base up to the add, and `x18` up to the branch. Calls, system calls, traps, other intervening control flow, undecodable gaps, and known entries past the check are rejected; the table must fit in the image and every target must be a decoded instruction outside the guarded run (or its check).
- **Check:** this is a separate fallback after every earlier recognizer fails. Adding the rule inside `jump_offsets` before its existing searches could change a previously recognized table's extent by selecting a nearer compare. The fallback preserves those earlier results; synthetic full-rewriter tests cover both the new five-entry form and an existing eight-entry match with a nearer five-entry check.
- **Found on:** Mario Tennis Aces (0100BDE00862A000) `main+0x35837c` (1.0.0), a five-entry table whose targets all lie in the function ([PR #778](https://github.com/seedds/nxnative/pull/778)). The contributor reported that `main`, `subsdk0` and `sdk` rewrite with zero-extension recognition; gameplay validation remains open.

### Index masked in the block that branches to the dispatch

- **Symptom:** `jump table <addr>` assertion in a Unity / IL2CPP `main` whose dispatch checks a fresh mask of another register than the one it indexes with.
- **Cause:** the dispatch block masks the source again for its bounds check, while the index register was masked from the same source in the block that branches to it: `and x6,x17,#0x7ff; ubfx w18,w17,#0xb,#2; cbz w18,L`, then `L: and w18,w17,#0x7ff; cmp w18,#3; b.hi; ldrsw x18,[x27,x6,lsl #2]; add x18,x18,x27; br x18`, with the base `x27` from an `adrp` + `add` about 1,500 instructions back. A sibling builds its base inside the block and moves registers before the `br` (`adrp x24` + `add`, a `mov`, the load and the add, then 10 register moves). No copy links the two registers, so `jump_offsets` and `check_before_copy` find no check.
- **Fix:** `jump_masked_pred` accepts the site when the block (at most 32 instructions) is `and wC,wS,#M; cmp wC,#N; b.hi` followed by straight-line code holding the load and the add; it is entered by branches alone (the instruction before it is `b` / `br` / `ret`, no branch lands inside it after its `and`, no jump table already resolved in the function reaches it); every branch into it follows, on a straight-line path, `and xI,xS,#M` with the check's source and mask; and the index, the base and `x18` are unchanged where the form needs them. The base is found as `far_base` finds it and every target must be an instruction of the function. It runs only after every other form has failed.
- **Guards (resolved):** direct calls and resolved jump tables must not enter between a predecessor's mask and its branch, since that bypasses the index assignment; direct calls into the dispatch are refused too. Undecodable words break either straight-line run, and table targets must be decoded instruction addresses, not just aligned addresses inside the function. The base uses `copied_base`, which follows `adrp` + `add` and register copies while rejecting 32-bit writes that destroy a 64-bit base.
- **Found on:** FINAL FANTASY CRYSTAL CHRONICLES Remastered Edition 1.0.0 (Unity 2018.4.2f1, SDK 8.2.1) `main+0x2d103cc` and `+0x2d10590`, in one function; the same form in its update 1.0.3.
- **Check:** it runs only where the rewriter asserted before, so modules that rewrote before come out the same; other games' modules were not on hand to compare.

### Zero-guarded complemented jump-table index

- **Symptom:** `jump table 6eea88` or `jump table 6eeac0` assertion in `patch_nso.py` on Return of the Obra Dinn 1.0.1.
- **Cause:** Unity's IL2CPP output uses `tst w15,#7; b.eq exit; mvn w15,w15; and x15,x15,#7; ldrsw x15,[xB,x15,lsl #2]; add x18,x15,xB; br x18`. The zero test excludes one masked value before complementing it: the reachable indices are 0–6, so the table holds seven entries. Treating the `tst` immediate as a `cmp` bound reads an eighth word from the next table, introducing a target the guest cannot reach through this dispatch.
- **Fix:** the last fallback, `jump_masked_not`, accepts this contiguous guard / complement / low-bit-mask form, reads exactly the mask's number of entries, follows the table base through `copied_base`, and requires decoded instruction targets in the function. It rejects intervening register writes or control flow, direct branches / calls and already resolved tables entering after the guard, and its own table targets bypassing the guard. Earlier recognizers are unchanged.
- **Found on:** [Return of the Obra Dinn](../../dm/games/010032E00E6E2000/README.md) 1.0.1 (`main` build `9e93a6566aaa27418dd2435d8d5dffe5`), two dispatches in the function at `main+0x6ee8c0`.
- **Check:** `dm/tools/tests/test_jump_copies.py` exercises the exact seven-entry extent with an invalid next word, mismatched guards / masks / sources, register clobbers, incoming edges, undecodable words and invalid targets. The extracted update's two sites resolve to seven targets each; this is static verification, with gameplay validation recorded in the game note.

### Offset table base set far back in the function

- **Symptom:** `jump table <addr>` assertion on an offset table whose base was set far back (`cmp w18,#5; b.hi; ldrsw x18,[x24,x18,lsl #2]; add x18,x18,x24; br x18`).
- **Cause:** the function's first block loads six table bases with `adrp` + `add` into registers that its loop keeps (`x24` 441 instructions before this load), and a later block one more (`x3`, 549 before the load at `+0x6db70c`); `jump_offsets` follows the base's writer chain 256 instructions back. The function-wide search that `jump_adr_offsets` uses for a hoisted base (the one `adrp` + `add` pair that fits) found two for `x3`, the other a local table of a `br x17` further on.
- **Fix:** where nothing writes the base in those 256, its last attempt (`far_base`) follows the chain to the function's start (`table_base` `far`), through no call when the base is caller-saved, and accepts the table only when every target is an instruction of the function. It runs only where every other form has failed.
- **Found on:** ASTRAL CHAIN 1.0.1 (SDK 6) `main+0x6db4a0`: three of that `main`'s five `br x18` sites need it.
- **Check:** modules that rewrote before come out the same (Tears of the Kingdom, Age of Calamity, Cuphead, DARK SOULS: REMASTERED, Luigi's Mansion 3 and Metroid Dread `main`s: byte-identical).

### Far table base passed through other registers

- **Symptom:** `jump table <addr>` assertion on an offset table whose base was set far back and moved through other registers (`ldrb w18,[x14]; sub w18,w18,#1; cmp w18,#6; b.hi; ldrsw x18,[x7,x18,lsl #2]; add x18,x18,x7; br x18`).
- **Cause:** `x7` is built by `adrp` + `add` 688 instructions before, then parked in `x30` around a loop (`mov x30,x7` … `mov x7,x30`), so the far chain meets a `mov` and stops; the function-wide search finds a second `adrp x7` + `add` pair (another table further on) whose seven targets also lie in the function.
- **Fix:** the last attempt now follows register copies back to the `adrp` + `add` (`copied_base`, through no call while the register followed is caller-saved; the same target check). It runs only where the rewriter asserted before.
- **Found on:** [Super Smash Bros. Ultimate](../../dm/games/01006A800016E000/README.md) 13.0.5 (SDK 8.2.1) `main+0x2b74458`: that `main`'s only unhandled site.
- **Check:** [Mario Kart 8 Deluxe](../../dm/games/0100152000022000/README.md)'s three modules and Smash's `sdk` and movie module come out byte-identical.

### Offset table base initialized after the dispatch

- **Symptom:** `jump table ae95f8` assertion in `patch_nso.py` while rewriting Blasphemous 1.0.8.
- **Cause:** the function enters an initialization block later in address order, then branches backward to `cmp w18,#9; b.hi; ldrsw x18,[x17,x18,lsl #2]; add x18,x18,x17; br x18`. The `adrp x17` / `add x17,x17,#lo` pair is after the dispatch, so the backward writer searches find no base.
- **Fix:** a final `jump_offsets` fallback uses `forward_table_base` only when that adjacent full-width pair is the base register's sole initialization in the function. It rejects other writes, calls that can clobber the base, known branches or table targets entering the add without its adrp, out-of-image tables and targets that are not decoded instructions of the function. Earlier recognizers are unchanged.
- **Found on:** [Blasphemous](../../dm/games/0100698009C6E000/README.md), `main+0xae95f8`, ten table-relative targets.
- **Check:** `dm/tools/tests/test_jump_copies.py` covers the exact table extent, base clobbers, incoming edges, undecodable targets and out-of-image tables. The extracted function resolves to the ten targets read directly from its table.

### Offset tables relative to an adr

- **Symptom:** `jump table <addr>` assertion, entries relative to an `adr`.
- **Cause:** `cmp wI, #N; b.hi; …; adr x18, #L; ldrsw xE, [xT, xI, lsl #2]; add x18, x18, xE; br x18`: target = L + entry, not table + entry.
- **Fix:** `jump_adr_offsets`, tried only where the table-relative form is not found. The bounds check can be on a register copied into the index (`mov w16, w15`), and the table base can be built far from the dispatch; then every `adrp` + `add` pair in the function that builds that register is tried, and a table is accepted only if exactly one makes every target an instruction of the function.
- **Found on:** [The Legend of Zelda: Tears of the Kingdom](../../dm/games/0100F2C0115B6000/README.md) `main+0x393bb0` and others.

### ADR-relative jump tables with 64-bit bounds

- **Symptom:** `AssertionError: jump table 30ee50c` while rewriting an ADR-relative dispatch with `cmp x9,#4`.
- **Cause:** `jump_adr_offsets` recognized only 32-bit bounds comparisons, although a comparison of the full 64-bit index also bounds the table. Its backward copy tracking could also retain a destination whose old value had been overwritten.
- **Fix:** accept either comparison width for the tracked index. When following a 32-bit index copy backward, replace the destination with its source, so an earlier check of the overwritten destination cannot justify the load. Other writes still invalidate the match; table and target validation are unchanged.
- **Found on:** [DRAGON QUEST I & II HD-2D Remake](../../dm/games/0100D7C01F254000/README.md), `main+0x30ee50c` (five targets).
- **Check:** `dm/tools/tests/test_jump_copies.py` exercises both comparison widths, unrelated checks, overwritten indices and a bounds check on the copied source with real AArch64 instructions.
- **Open:** as in the existing 32-bit form, this recognizer assumes the comparison has an effective unsigned bounds guard; it does not prove guard/flag validity or that every incoming path passes the check. This game's actual dispatch has `b.hi` with unchanged flags. Validating those branches remains separate from this fix.

### Byte tables indexed by x30 (capstone register names)

- **Symptom:** `jump table <addr>` assertion on a byte table indexed by x30 (`adr x18, #L; ldrb w30, [x14, x12]; add x18, x18, x30, lsl #2; br x18`).
- **Cause:** capstone names x30 `lr` (and x29 `fp`), so the index register looked like no register and the `ldrb` never matched.
- **Fix:** the byte / halfword table check maps those names back to 30 / 29.
- **Found on:** [Hyrule Warriors: Age of Calamity](../../dm/games/01002B00111A2000/README.md) `main+0x138216c`.

### Byte tables whose add is far from the br

- **Symptom:** `jump table <addr>` assertion on a byte table whose `add` is far from the `br` (`adr x18,#L; ldrb w0,[x17,x15]; add x18,x18,x0,lsl #2`, then 17 register moves before `br x18`).
- **Cause:** the byte / halfword search looked 16 instructions back.
- **Fix:** `jump_bytes_far` looks 32 back, requires that nothing writes x18 between the `add` and the `br`, and runs only when every other form has failed, so sites that rewrote before come out the same.
- **Found on:** [Octopath Traveler 0](../../dm/games/01005270232F2000/README.md) `main+0x37f9bc8`: one of the 12 `br x18` sites in this `main`.
- **Note:** a census of all the `br x18` sites first (each shape within 16 / 32 / 48 instructions) saves a 12-minute rewrite per site.

### A TLS access uses the guest x18 register
<!-- PEANUTS: Guest TLS register handling. -->

- **Symptom:** a rewritten TLS load faults at an unmapped low address after the game executes `mrs x18, tpidr_el0`.
- **Cause:** the system-register rewrite put the guest TLS pointer in the real `x18`. Later rewritten instructions loaded `x18` from the guest's saved slot, which still held the previous value.
- **Fix:** `patch_nso.py` transfers between the guest register slot and the TLS slot when an MRS or MSR names `x18`. The stub preserves the host's `x18` and the scratch registers.
- **Found on:** [Demon Slayer 2](../../dm/games/0100AD80208A8000/README.md#startup-rewrite) 1.80, `main+0x23f5ec0`.

### Indirect calls through x18

- **Symptom:** `jump table <addr>` assertion in `patch_nso.py`, in a Unity / IL2CPP `main`, at a `blr x18`.
- **Cause:** the compiler made an indirect call through `x18` (`blr x18`).
- **Fix:** the rewriter calls through `x16` with the original return address, so C++ unwinding still finds its frames (`site_blr`).
- **Found on:** [Fire Emblem Engage](../../dm/games/0100A6301214E000/README.md) `main`: 1 call (beside 7 jump tables and 1 `sp` write).
- **Check:** [Super Mario Bros. Wonder](../../dm/games/010015100B514000/README.md)'s output stays byte-identical.

### Indirect tail calls through x18 in IL2CPP thunks

- **Symptom:** `jump table <addr>` assertion on a `br x18` with no table in front of it.
- **Cause:** not a jump table but an indirect tail call: an IL2CPP thunk loads the method pointer with `ldr x18, [x0, #0x18]`, moves its stack arguments with every other scratch register (`ldr x16, [sp]`, `ldp x17, x15, [sp, #8]`, …) and ends with `br x18`.
- **Fix:** when neither table form is found, the last write of `x18` is a plain load and the `br` ends the function, it becomes `x16 = guest x18; br x16` (`tail_call` / `site_br_call`; at a call `x16` / `x17` are free, as for `blr x18`). It is tried only where the rewriter used to stop.
- **Found on:** [Ace Attorney Investigations Collection](../../dm/games/010005501E68C000/README.md) (Unity 2022.3 IL2CPP): `main+0x1d271bc` and `+0x204ebec`.
- **Check:** every module the rewriter accepted before comes out byte-identical.

### Loaded method-pointer tail call before an error block

- **Symptom:** `jump table 53e9c` while rewriting Warm Snow 2.1.4's Unity IL2CPP `main`, or `jump table 108bb70` on Ori and the Blind Forest: Definitive Edition.
- **Cause:** a framed IL2CPP method loads a method pointer into `x18` (`ldr`, or `ldp` with the next field), moves its arguments, restores its frame and executes `br x18`, with code after the `br`: error blocks in a small thunk, the function's other paths in a larger one. The terminal-tail recognizer requires the jump to end the function.
- **Fix:** keep the terminal rule, which proves no frame, unchanged. For a `br x18` with code after it, `tail_call` proves that the frame is gone, because a jump inside a function needs that function's frame. A wrong accept turns a jump table into a call without any error, so what is not proven stays at `jump table <addr>`. It holds for both frames:
  - **Pointer:** the last write of `x18` is `ldr x18, [xN, #imm]` or `ldp x18, xM, [xN, #imm]`.
  - **The path to the `br`:** no call or jump after that load or the frame restore, whichever is first, no branch or store after the restore, and no branch from anywhere lands past the restore. A guard may land before it: real code skips a reload of the pointer that way.
  - **Frame registers:** nothing else on the way writes `sp`, `x29` or `x30`, except that `x29` may be set once to the saved pair's address, and no branch re-enters the frame's setup.
  - **Stack stores:** a fixed offset from `sp` or the set `x29`, whose bytes stay clear of the saved pair; a register offset or writeback is rejected, and so is any exclusive or atomic access, whatever its base, which the rule does not model.
  - **After the `br`:** no branch comes back to the `br` or ahead of it, and no direct call lands in the function.
  - **A 16-byte thunk** (`stp x29, x30, [sp, #-0x10]!; mov x29, sp`, restored by the instruction before the `br`) proves more, as Warm Snow's does: no calls, no stores through other bases, every guard goes to the code after the `br`, at least one does, and that code is error blocks that hold a call out of the function, end in a call, a trap or a branch among themselves, and hold no `ret`, `br` or `blr`.
  - **A function** (`sub sp, sp, #N` first, `add sp, sp, #N` right before the `br`, `x29, x30` saved to and restored from one slot inside the N bytes) is ordinary compiled code: its body may branch, loop and call, as IL2CPP's lazy init does, its stores through other bases cannot be proven apart from its callees' and are allowed, and any of its other paths may follow the `br`. A jump through another register in its body has unknown targets and is rejected.
- **Found on:** Warm Snow 2.1.4, `main` build `306fc054203275803dcbceba7fb7c392`, at `+0x53e9c`. Ori and the Blind Forest: Definitive Edition, `main` build `228b944fcb08ae56180369be66727558`, at `+0x108bb70`, `+0x108ca70`, `+0x13ff8f0`, `+0x14008a0`.
- **Check:** `dm/tools/tests/test_tail_call.py` covers both forms and rejects each broken proof with synthetic AArch64 instructions; no game assets are required by the tests. The function form was measured on real framed tail calls through other registers in Unity mains, whose shapes it must accept.

## Exclusive windows

### Exit stub order in exclusive windows

- **Symptom:** job system hangs; a queue claims thousands of tasks but every slot is empty.
- **Cause:** in an `ldxr … cmp … b.ne out … stxr … cbnz` window, the rewritten stub emitted its exits in the wrong order, so successful stores took the failure path.
- **Fix:** emit the fall-through exit first (`patch_nso.py` `site_window`).
- **Found on:** [Super Mario Bros. Wonder](../../dm/games/010015100B514000/README.md): 82 such windows. D2R had no such windows.

### Out-of-line retry blocks of atomic updates

- **Symptom:** `branch into window <addr>` assertion.
- **Cause:** the compiler moved an atomic update's retry path out of line: the failed `stxr` branches to a block `ldxr; cmp; b.eq <the stxr>` that re-enters the window at its store. That block cannot jump into the window's patch copy (the `x18` stand-in would be loaded between its exclusive load and the store).
- **Fix:** the retry block gets a copy of its own: the retry block and the window's tail from the store on, under one prologue (`retry_block` / `site_retry_window`).
- **Found on:** [The Legend of Zelda: Tears of the Kingdom](../../dm/games/0100F2C0115B6000/README.md) 1.4.3 `main`, 8 sites.

### A window never spans a second exclusive load

- **Symptom:** branches to an `ldxr … stxr` loop's head landed mid-window.
- **Cause:** before this rule, a retry block's `ldxr` opened a window that ran on into the next, unrelated `ldxr … stxr` loop (`main+0x5a4674`).
- **Fix:** a window never spans a second exclusive load.
- **Found on:** [The Legend of Zelda: Tears of the Kingdom](../../dm/games/0100F2C0115B6000/README.md) 1.4.3 `main` (with [Out-of-line retry blocks of atomic updates](#out-of-line-retry-blocks-of-atomic-updates)).

### A local branch inside an exclusive window

- **Symptom:** `retry block overlaps a window` when rewriting Trails in the Sky 2nd Chapter 1.0.3. <!-- PEANUTS(upstream-candidate) -->
- **Cause:** The zero-value branch goes straight to the same window's store-exclusive. The nonzero path clears the reservation with `clrex` and skips the store. The rewriter classified the local branch as an out-of-line retry.
- **Fix:** Keep the zero-value branch inside the relocated window. Route the unconditional skip through an exit stub only when no branch can bypass its `clrex`. Outside branches still cannot enter a window midstream except through the existing retry-block rule.
- **Check:** `test_exclusive_window.py` inspects the emitted Android code for both paths and rejects external entry and branches that bypass `clrex`.

### adrp inside an exclusive window

- **Symptom:** `AssertionError: 0x…` in `site_window` on an `adrp` inside an exclusive window (`ldaxr x9,[x9]; cmp x9,x25; b.ne out; adrp x10 + add x10` (the same address again, for the store); `mov x18,x26; stlxr w9,x8,[x10]`, then loads and `cbnz w9` back).
- **Cause:** a window that uses x18 is copied into the patch area, and an `adrp` there would build another page.
- **Fix:** it is re-encoded for the copy's address with the same target page (x18 as its stand-in), in both window copiers (`window_adrp`).
- **Found on:** [Pikmin 4](../../dm/games/0100B7C00933A000/README.md) 1.1.1 (Unreal Engine 4.26.2) `main+0x43da14c`.
- **Check:** only windows that stopped the rewrite change, so every other module rewrites byte for byte as before.

## Patch area reach

### Halfword jump table landing pads sized to the largest entry

- **Symptom:** `B()` assertion at a spin wait: a branch into the patch area beyond the ±128 MB a `b` reaches.
- **Cause:** each halfword jump table (`ldrh wE, [xT, xI, lsl #1]; …; adr x18, #L; add x18, x18, xE, lsl #2; br x18`) got a landing pad for every one of the 65,536 values an entry can hold (768 KB a table), whatever the switch's size: that `main` has 51 of them, 40 MB, and the spin-wait stubs placed after them were out of reach.
- **Fix:** `half_count` reads the table as `jump_adr_offsets` does (the index's bounds check, following register copies, then the base from `adrp` + `add`, or the one candidate in the function whose every target is an instruction of it) and pads only up to its largest entry; a table it cannot read keeps all 65,536 (7 of the 51). The patch area went from 42 MB to 7.9 MB.
- **Found on:** [Animal Crossing: New Horizons](../../dm/games/01006F8002326000/README.md) 3.0.3 `main`, 63 MB of text.
- **Check:** in the other titles' modules only such tables changed: one in the `sdk` of several SDK 11–20 builds (936 to 1,320 pads), 1 to 6 in some `main`s (Tears of the Kingdom, Breath of the Wild, Silksong, Monster Hunter Rise, Absolum, STEINS;GATE RE:BOOT) and one in some movie and middleware `subsdk`s.

### Patch area before the module base for a large bss

- **Symptom:** `B()` range assertion in `patch_nso.py` (`site_plain`), only for one module.
- **Cause:** its bss is 1.8 GB, the engine's static heap, so a patch area appended after the image starts 1.9 GB from the code and no `B` (±128 MB) reaches it.
- **Fix:** when an appended patch area would start beyond 112 MB, the rewriter puts it 32 MB *before* the module base (negative `PATCH_OFF`). `patched.bin` then holds only text + ro + data (`FILE_IMAGE_LEN`) followed by the patch bytes, and the loader maps the bss and the key page as zero pages (`IMAGE_SIZE`). The Mac loader, the iOS embedding (`gen_embed.py`: no bss in the executable) and `QueryMemory` handle both layouts.
- **Found on:** [Metroid Dread](../../dm/games/010093801237C000/README.md) `main`.
- **Check:** Mario's and Engage's output is byte-identical to before.

### Frame-step state with a front patch area

- **Symptom:** `frame step state page` assertion when a `FRAME_STEP` profile is added to a module with a large BSS.
- **Cause:** frame-state allocation required a patch area after the image, although the stubs can address the state page through ADRP with either layout.
- **Fix:** for a front patch area, reserve a zero-filled 16 KB state page immediately after the key page by extending `IMAGE_SIZE`. The existing Mac and iOS loaders map it with the BSS; no padding is added to the game binary. Ordinary modules retain their existing layout.
- **Found on:** [ASTRAL CHAIN](../../dm/games/01007300020FA000/README.md#frame-rate).

### Code written for other addresses, moved into the patch area

- **Symptom:** a community frame-rate mod's helpers live in the game's own code caves (padding, empty functions) and its hooks branch there; copying them there overwrites game code, and a profile that moved them with its own `patches.py` could not come as a build kit (kits carry no code).
- **Cause:** a moved instruction that reads the PC (a branch, `adr`, `adrp`, a conditional branch) means something else at a new address, and a conditional branch may not reach from there.
- **Fix:** `dm/tools/nso_asm.py` `relocate` re-encodes each such instruction for its new address: `b`, `bl` and `adrp` stay one word, `adr` becomes `adrp` + `add`, `b.cond`, `cbz`/`cbnz` and `tbz`/`tbnz` become the inverted condition skipping a `b`. The size goes by the instruction's class, never by the distance, so a whole block lays out before its first word is written (forward branches included) and the same rows give the same code wherever the patch area is; a branch to a moved word follows it, one to any other address stays. Anything it cannot move exactly is refused: loads from a literal, `bc.cond`, `b.al`/`b.nv`, an `adrp` of a page holding moved code, a target out of reach, a word that would fall through to a word that is no longer after it. Profiles use it through `patches.tsv` rows (`step_reloc_block`, `step_reloc_alias`, `step_reloc_site`; [format](../../dm/games/README.md)). It lives in `nso_asm.py` because a new file in the rewrite key's file list would rewrite every pack.
- **Found on:** [ASTRAL CHAIN](../../dm/games/01007300020FA000/README.md#frame-rate) 1.0.1: 531 helper words (158 of them PC-relative) and 112 hooks.
- **Check:** the rows emit the same words, sites and puts as the former `patches.py` at six patch-area positions and state offsets, the ASTRAL CHAIN layout among them (before the base, state at `main+0xccec000`); `test_nso_reloc.py` covers each instruction class and each refusal, and runs moved code against the original under unicorn when it is installed.

### Patch area right before the base for a long text

- **Symptom:** `B()` range assertion, then `patch area of … bytes does not fit in the … before the base`.
- **Cause:** with the patch area 32 MB before the base, sites near the end of the text are more than 128 MB away.
- **Fix:** when the text ends within 32 MB of the reach (`BIG_TEXT`), the patch area goes right before the base: the stubs follow the sites in address order, so each site's stub is about as far from it as the text is long. The first pass tries the gap that keeps every site in reach (2.6 MB here); when the patch area is larger (3.6 MB, 34,322 sites), the rewriter runs itself again with exactly that size (`DM_PATCH_FRONT`, set only by the rerun) and `B()` checks every branch.
- **Found on:** [Monster Hunter Rise](../../dm/games/0100B04011742000/README.md) `main`: 125.3 MB of text.

### Two patch areas for a text longer than a branch reaches

- **Symptom:** `main: patch area of 0x6b9d38 bytes does not fit in -0x39c0000 before the base; rewriting again with 0x6c0000`, then a `B()` range assertion in `site_window`: the gap before the base came out negative.
- **Cause:** a text longer than the ±128 MB a `b` reaches has no place for one patch area from which every site is in reach: before the base the last sites are too far, after the image the first ones.
- **Fix:** such a module (`TWO` in `patch_nso.py`: the text alone ends past the reach) gets two patch areas. The front one, 16 MB before the base, takes the sites below `SPLIT` (128 MB less the front area and 1 MB of margin for a stub's exits past its site); the back one, right after bss, the key page and the frame step page (`BACK_OFF`, 64 KB aligned), takes the others. A site's stubs and their branches back stay in its own area (`use_area`); when the front sites need more room, the rewriter runs again with exactly that size, and `B()` checks every branch. The file is the image, the front area padded to 16 KB, then the back area; `fixups.tsv` adds `BACK_OFF` and `BACK_LEN`, and `IMAGE_SIZE` covers the back area. The Mac loader copies it to `BACK_OFF` and seals it read-only and executable, the iOS embedding gives it a fourth section (`gen_embed.py`: `__TEXT,__dm<name>x2`) that the loader remaps there, and `svcQueryMemory` reports it as CodeData+RX like a patch area after the image (data and bss end at it). A module that does not need it is rewritten byte for byte as before.
- **Found on:** [EA SPORTS FC 27](../../dm/games/0100C49025D3E000/README.md) `main` (1.8d.310c): 185.6 MB of text, 177,058 sites; 3.9 MB of stubs in front and 3.2 MB at `BACK_OFF` `0xdec0000`.

## Cuts and observation gates

### Observation gates on any relocatable instruction

- **Symptom:** `observation gate neither at a function entry nor after a bl`; `observation gate neither at a function entry, after a bl nor before a call` on an epilogue.
- **Cause:** the rewriter assumed the host may change x9–x17 in a gate. So a gate was placed only where they carry nothing: a function entry, after a `bl`, or (from 2026-10-22, `scratch_dead`) where the straight-line code ahead writes them before reading them. The assumption never held. Since the first host, the gate frame (`dm/host/entry.S`, `_dm_gate`) has saved x0–x28, the vector registers and the flags and restored them, and the gate block borrows only x29 and x30, which it restores from the stack.
- **Fix:** since 2026-10-31 there is no placement rule: any instruction `site_obs` can relocate takes a gate. A register changes only when the callback writes it (`OBS_STDALLOC_INIT`'s x2, `OBS_UE_REGION`'s size register and x1).
- **Found on:**
  - [DRAGON QUEST VII Reimagined](../../dm/games/0100A9D01C446000/README.md): the gate on `mov x0, x19` at `main+0x32758e4`, after a cut `bl` and an `adrp`.
  - [Pikmin 4](../../dm/games/0100B7C00933A000/README.md): the gate on `ldp x29, x30, [sp, #0x10]` right after the cut allocator constructor call, `main+0x353f78c`.
  - Both gates were removed on 2026-10-30: the engine-wide allocator rule puts its gate on the cut call itself ([Unreal's FMallocBinned3 replaced by the host allocator](memory.md#unreals-fmallocbinned3-replaced-by-the-host-allocator)).
  - The engine region's gate sits on a store that reads x10 (`str x1, [x10, #0x280]`, Octopath Traveler 0 `main+0x12e20`), which the old rule refused: [Unreal's engine address region and its options](memory.md#unreals-engine-address-region-and-its-options).
- **Note:** the gate table takes the original instruction as a word value (`aa1303e0`), the cut table as bytes (`e00313aa`).

## Functions, unwind entries and data in text

### Code before the first unwind entry is one function

- **Symptom:** `jump table <addr>` assertion on an ordinary byte table near the start of the text (`adr x18; ldrb w0,[x17,x16]; add x18,x18,x0,lsl #2; br x18`).
- **Cause:** the module has no unwind entry before `main+0x6a75d4`, and `func_of` made every site before the first FDE a function of one instruction, so no form saw the `adr` in front of the `br`.
- **Fix:** the text before the first FDE is now one function, from the end of the data block before it (or the text's start), as a gap between two FDEs already was (`func_of`).
- **Found on:** [FINAL FANTASY RESONANCE](../../dm/games/0100606026F12000/README.md) 1.0.1 `main` (Unreal Engine 5.6.1): `main+0x219234`.
- **Check:** of the 120 modules of 33 games on hand, only DRAGON QUEST VII Reimagined's `main` has other `x18` sites there (110 before `+0xb310`, none in a window or a `br x18`), and its rewrite is byte-identical.

### Long functions analysed in pieces

- **Symptom:** the rewrite never finishes, the Mac swaps, the rewriter's footprint reaches 100 GB.
- **Cause:** a stretch without FDEs is one function to `func_of`, and its detailed disassembly costs about 880 bytes an instruction once built (2.6 KB while capstone builds it): 21.6 million instructions. In FINAL FANTASY RESONANCE's `main`, 82 MB at `main+0x6c4f88`–`+0x59220c0` and the 6.65 MB before the first FDE have no unwind entries. Octopath Traveler 0 (71 MB), DRAGON QUEST XI S (68 MB) and DRAGON QUEST VII Reimagined (two of 23 MB) have such stretches too; they got through on a quieter Mac with the compressor and swap.
- **Fix:** a function longer than 256 KB is now analysed in pieces (`pieces` in `patch_nso.py`), cut only right after a `ret` / `br` / `b` where no conditional branch and no `b` within 64 KB crosses, so a window, a jump table's bounds check and table base, and a retry block stay in one piece. After all pieces, every farther `b` / `bl` and every jump table target is checked against the windows and retry blocks of all pieces. Counting `b` up to 1 MB left only 21,385 cut points in the 82 MB (tail calls between neighbours) and pieces of up to 6.5 MB; with 64 KB there are 185,228, and no piece is over 256 KB (the two stretches: 28 and 344 pieces). The rewrite then takes 13 minutes at about 2.7 GB resident on a loaded Mac.
- **Found on:** [FINAL FANTASY RESONANCE](../../dm/games/0100606026F12000/README.md) 1.0.1 `main`; also [Octopath Traveler 0](../../dm/games/01005270232F2000/README.md), [DRAGON QUEST XI S: Echoes of an Elusive Age – Definitive Edition](../../dm/games/01006C300E9F0000/README.md), [DRAGON QUEST VII Reimagined](../../dm/games/0100A9D01C446000/README.md).
- **Check:** DRAGON QUEST VII Reimagined's `main` came out byte-identical to its rewrite by the previous `patch_nso.py`. FINAL FANTASY RESONANCE's came out the same as with `b` counted up to 1 MB (3 and 136 pieces), and DRAGON QUEST XI S's (292 pieces) and Octopath Traveler 0's the same as with 1 MB pieces and `b` within 256 KB (75 pieces for DQ XI S), so the analysis does not depend on where the cuts fall.

### Disassembly goes on after undecodable words

- **Symptom:** `KeyError` at `site_br` for a `br x18` that is an ordinary byte jump table.
- **Cause:** capstone stops at the first word it cannot decode, and the function held a trap word (`0xe7ffdefe`, `main+0x6b34540`) before the jump table, so the table was never analysed.
- **Fix:** function disassembly now goes on after undecodable words (`disasm_fn`).
- **Found on:** [Monster Hunter Rise](../../dm/games/0100B04011742000/README.md) `main+0x6b346d0`.

### Data blocks at the start of the text

- **Symptom:** `RuntimeError: 788 ldr x18, #0xd1eb0` in `patch_nso.py`, or any rewrite site in data.
- **Cause:** the text segment starts with 1.7 MB of data (`main+0x0`–`+0x1b5000`, high-entropy, no FDE covers it, and no `adrp` or relocation points into it): 62% of its words do not decode, and 6,858 of the rest read as instructions that use `x18`, plus three "`svc`" words with numbers such as `#0x91e7`. The linear sweep rewrote them all.
- **Fix:** `dm/tools/nso_code.py` finds such data blocks: a stretch of at least 4 KB between the `.eh_frame` FDE ranges in which more than a quarter of the words do not decode. The sweep skips them (`DATA_BLOCKS`, logged as `data blocks left alone`), and so does `insn_census.py`, whose counts then match the rewriter's again (11,744 `x18` sites in Absolum's `main`). Code without unwind information is still swept: it decodes (Absolum's zlib at `main+0x75261c`, libunwind's register restore at `main+0x28dbd4`).
- **Found on:** [Absolum](../../dm/games/0100A83022A22000/README.md) `main` (.NET NativeAOT).
- **Check:** no module of the 19 other games on hand has a data block, and their rewrites are byte-identical.

### NRO metadata inside the text segment

- **Symptom:** `RuntimeError: 44 ldr x18, #0xfffffffffff40370` while rewriting an NRO.
- **Cause:** an NRO's text segment includes its metadata header. The arbitrary build ID at `+0x40` can decode as instructions; `magic_0898_2015.nro` contains a literal load into `x18` at `+0x44`. The ordinary 4 KB data-gap heuristic cannot exclude this 120-byte header.
- **Fix:** `nso_code.data_blocks` explicitly excludes `+8..+0x80` when the image has the `NRO0` header. The initial entry branch and MOD0 pointer remain intact, and scanning resumes at the first possible function. NSO scanning is unchanged.
- **Found on:** [FINAL FANTASY X/X-2 HD Remaster](../../dm/games/0100BC300CB48000/README.md), 1,432 registered NROs.
- **Check:** `test_nro_header.py` runs the real rewriter on synthetic NROs whose build IDs decode as an `x18` load or `br x18`, checks the header byte-for-byte, and checks that an actual `x18` instruction immediately after it is rewritten. Code before the first unwind entry is covered too: per-function analysis must not reenter the header even when the linear scans exclude it.

## Stack and system registers

### Stack pointer writes through x18

- **Symptom:** `jump table <addr>` assertion in `patch_nso.py`, in a Unity / IL2CPP `main`, at an `alloca` (`mov sp, x18`).
- **Cause:** the compiler wrote `sp` from `x18` for an `alloca` (`mov sp, x18`).
- **Fix:** the rewriter restores its scratch registers relative to the old `sp` (`site_sp`).
- **Found on:** [Fire Emblem Engage](../../dm/games/0100A6301214E000/README.md) `main`: 1 `sp` write (beside 7 jump tables and 1 call).
- **Check:** [Super Mario Bros. Wonder](../../dm/games/010015100B514000/README.md)'s output stays byte-identical.

### Stack arguments reserved with sub sp, sp, xN

- **Symptom:** `CRASH sig=10 addr=0` on an `stp` relative to `sp`, with `sp` not a multiple of 16 (`main+0x2bbba4`, `sub sp, sp, #0xc0` then `stp d15, d14, [sp, #0x60]` with sp ending in `…9dc`).
- **Cause:** Horizon leaves stack alignment checking off for user code; Apple's kernel faults on an sp-based access while sp is misaligned. The game's script engine calls native functions through six hand-written bridges (`main+0x17c140` and five more beside it): each reserves the callee's stack arguments with `sub sp, sp, x19`, x19 being their sizes added up (4 for one int, `[x0 + 0x238]`), and gives them back with `add sp, sp, x19` after the call, so the callee ran with sp 4 bytes off.
- **Fix:** the rewriter now sends every `sub sp, sp, xN` (extended-register form, no shift) through a stub that rounds xN up to 16 first (`site_sp_align`); the `add` then gives back the same amount. Compiled code keeps such sizes 16-aligned, so there it changes nothing. `insn_census.py` counts the sites as `sub sp, sp, xN`.
- **Found on:** [Paper Mario: The Thousand-Year Door](../../dm/games/0100ECD018EBE000/README.md) `main` (its AngelScript call bridges).
- **Check:** of the 22 games' modules on hand only this `main` has the form (6 sites), so every other rewrite is byte-identical.

### An x18 scratch spill overwrites a live stack temporary

- **Symptom:** Super Mario Sunshine's audio is distorted, crackly and low fidelity in 3D scenes and in its own menus, while cutscene audio is clean. The PCM the game submits already carries it: the reporter captured the game's `AppendAudioOutBuffer` call before the host queues it and the AudioUnit callback after the host pulls it, then aligned 718,422 stereo frames that matched byte for byte, and playing that recording still sounded crackly. No clipping, no dropouts, no callback interval above 5.058 ms. The front pair of the six-channel mix has the artifact, so it is not the host's 5.1 fold, and stereo output does not fix it ([#2623](https://github.com/seedds/nxnative/issues/2623)).
- **Cause:** Hagi's pitch resampler reserves 160 bytes below `sp` for 80 u16 phase indices (`main+0x752c8`, address kept in `x15`) and restores `sp` at `+0x75328` before it has finished reading that table. The `csel x11,x11,x18,gt` at `+0x753bc` was rewritten through `site_plain`, whose scratch save at `[sp-16, sp)` lands on phase entries 72..79 and corrupts the coefficient lookups near the end of every 80-sample voice block.
- **Fix:** `site_select` splits an `x18` conditional select on its original flags: the arm that selects `x18` loads K18 through the destination and one temporary proven dead, so it touches no guest stack at all; the other arm needs no memory. `select_scratch` proves a register dead with a bounded walk (64 instructions) that must reach a write before any read on every path, or a normal return inside the same unwind function; when the proof fails the site keeps the plain rewrite. The implementation follows upstream [0b5fd6020093407af8bb5ad166e78e00bd2b7242](https://github.com/seedds/nxnative/commit/0b5fd6020093407af8bb5ad166e78e00bd2b7242) ([issue #2623](https://github.com/seedds/nxnative/issues/2623)). It is used for both Apple and Android targets: `emit_tp` reads `tpidrro_el0` on Apple and loads the slot base through `[tpidr_el0 + 0x10]` on Android; neither form spills to the guest stack.
- **Found on:** [Super Mario Sunshine](../../dm/games/010049900F546002/README.md) `main` 1.1.4 (`b21e3733…`): 11 select sites, `+0x753bc` among them, the resampler's replay matching the original PCM in 30/30 cases, and the crackle gone on the Thor with the default six-channel output.
- **Check:** `dm/tools/tests/test_x18_select.py` covers recognition, the block never naming `sp`, the branch structure and the dead-register proof. `patch_nso.py` reports the sites as `select` in its stats line.

### System register reads that macOS traps

- **Symptom:** SIGILL / trap on a system register read.
- **Cause:** a newer SDK reads a register macOS traps (`CTR_EL0` in SDK 16's `FlushDataCache`).
- **Fix:** rewrite to a constant (`patch_nso.py`, the `ctr` site kind).

### Key page entry 0 on Android

- **Symptom:** every Android boot stops right after `thread slots: tpidr_el0 + 0x10 → K18 +0 …` with `FATAL main: key page entry 0 is 0 (host key not created) -- the game would read TSD slot 0`.
- **Cause:** the loader's check after `install_key_page` took an entry of 0 for a pthread key that was never created, which holds only on Apple (entry = key × 8). With `--target android` the entries are the slots' offsets in the thread's slot block (`plat_slots_t`), and K18's offset is 0 by design ([peanuts-docs/development/android/PORTING.md, Thread slots](../development/android/PORTING.md#thread-slots)).
- **Fix:** the zero check runs on Apple only (`loader.c`); on both platforms the loader now checks that no two slots share an entry.
- **Found on:** [Donkey Kong Bananza](../../dm/games/040074A01BF12000/README.md), the first game booted on Android (arm64 emulator).

## Relocations and module layout

### Packed relative relocations (DT_RELR)

- **Symptom:** every pointer in `.data` / the GOT is a module offset, crashes everywhere.
- **Cause:** SDK 20 modules pack their relative relocations as `DT_RELR` (tag 36, size tag 35): `main` has 223,994 of them and its `DT_RELA` only symbol relocations. Each 8-byte entry is either an even offset (relocate it, move to the next slot) or an odd bitmap whose bits 1–63 stand for the following 63 slots; the addend is the slot's own value.
- **Fix:** `relr_apply` in `loader.c`; `DM_LOADHASH` and `nvn_slots_got.py` read it too. The loader's log line counts them as `relr=`.
- **Found on:** [The Legend of Zelda: Breath of the Wild](../../dm/games/01007EF00011E000/README.md) 1.9.0 (SDK 20).

### Regression rewrites register copied profiles twice

- **Symptom:** `regress.py check` stops before gameplay with `CUTS of build ... in both ...`, naming a revision profile and its copied harness profile.
- **Cause:** shader builds use a writable profile copy for generated tables. Passing that copy to the rewriter exposes its `patches.py` alongside the revision's original, registering every cut twice.
- **Fix:** registered games rewrite with the revision's original profile; provisional games retain their external profile path. Shader builds continue using their writable copies. The harness regression covers both selections.
- **Found on:** [NieR:Automata geometry review](../../dm/games/010056B015FE8000/README.md#geometry-optimization-review), when comparing rewrites after reconciling PRs #336 and #416.

<!-- PEANUTS(upstream-candidate) begin -->
### Frame-step state page collides with PATCH_OFF near a 64 KiB boundary

- **Symptom:** `patch_nso.py` aborts with `AssertionError: frame step state page` when rewriting a `main` module that registers `FRAME_STEP` in `patches.py` and uses a near patch area (`PATCH_OFF > 0`). <!-- PEANUTS(upstream-candidate) -->
- **Cause:** in the non-`FAR` branch, `patch_nso.py` extends `IMG` by `0x4000` for `KEY_PAGE_OFF` and rounds `PATCH_OFF` up to `64 KiB` (`(len(IMG) + 0xFFFF) & ~0xFFFF`). When `KEY_PAGE_OFF` lands `16 KiB` before a `64 KiB` boundary (`0x...c000`), `PATCH_OFF` lands at `KEY_PAGE_OFF + 0x4000`, leaving zero room for `FS_STATE_OFF` (`KEY_PAGE_OFF + 0x4000`).
- **Fix:** when `not FAR`, `NAME == 'main'`, `BUILD_ID in PATCHES['FRAME_STEP']`, and `KEY_PAGE_OFF + 0x8000 > PATCH_OFF`, bump `PATCH_OFF` to `(KEY_PAGE_OFF + 0x8000 + 0xFFFF) & ~0xFFFF` so the `16 KiB` state page precedes `PATCH_OFF` while keeping every module without `FRAME_STEP` (or already clearing it) byte-identical.
- **Found on:** DARK SOULS: REMASTERED 1.0.3 (`main` `df3766a2bb651a3e822828abf10b6f7b`: `KEY_PAGE_OFF` `0x55ec000`, `FPS_STATE_OFF` `0x55f0000`, bumped `PATCH_OFF` `0x5600000`).
- **Check:** `dm/tools/tests/test_framestep_state_page.py` rewrites a synthetic NSO whose `KEY_PAGE_OFF` lands at `0xc000`, verifying `PATCH_OFF` stays `0x10000` without `FRAME_STEP` and advances to `0x20000` (`FPS_STATE_OFF` `0x10000`) with `FRAME_STEP`.
<!-- PEANUTS(upstream-candidate) end -->

## Rewriter performance

### Parallel scans preserve rewrite output

- **Symptom:** packing spends most of the rewrite step on the x18 scan and the spin-wait search, using one core per module. Cancelling a parallel rewrite can leave its workers running; `DM_REWRITE_J=0` or a negative value can silently omit spin gates, and the NSP script can ignore an explicit worker limit.
- **Cause:** both searches analyse an unchanged image, but ran sequentially. A default SIGTERM exits without unwinding the pool's context manager. The spin search's job count assumed a positive worker count, and the NSP script always replaced the caller's setting with its automatic budget.
- **Fix:** `patch_nso.py` scans code ranges in 1 MB pieces and distributes spin candidates across forked workers. Each pool inherits the image and analysis state at that pass; workers return addresses, and the parent rebuilds accepted spin regions in address order before emitting patches. SIGTERM exits through Python's cleanup so the pool terminates and joins its children. `DM_REWRITE_J` must be a positive integer (`1` runs serially), checked before loading modules; the NSP script honours an explicit value and otherwise chooses its budget from the core and module counts. These changes apply to every NSO and NRO; patch selection and runtime semantics stay the same.
- **Found on:** [Breath of the Wild](../../dm/games/01007EF00011E000/README.md#found-on-this-game).
- **Check:** synthetic tests cover SIGTERM during active pool jobs, invalid counts and explicit worker limits through the packing script. The original speed measurements and module comparisons are in [PR #761](https://github.com/seedds/nxnative/pull/761); their timings are contributor measurements, not local regression results. Local game validation is recorded in Breath of the Wild's note; other games and NROs have no new local runtime validation here.

### A rewrite that never ends after its last pool job

- **Symptom:** a rewrite with two or more workers now and then never ends on a PC: the work is done, and one worker process waits for ever with one thread on a lock, its parent waiting for it. The tool tests that rewrite with workers (`test_jump_copies.py`, `test_nro_header.py`) then hold a CI job until its time limit.
- **Cause:** the SIGTERM handler at the top of `patch_nso.py` (`sys.exit(143)`, so that a cancelled rewrite unwinds its pool) is inherited by the forked pool workers. Every `with Pool` ends with `terminate()`, which sends each worker SIGTERM while it waits for its next task; the worker then raised `SystemExit` at that point and could wait for ever on a lock it held. The phone's rewrite is not affected: without `_multiprocessing` it forks its own workers (`in_forks`).
- **Fix:** the pool's workers start with the system's SIGTERM (`pool_worker`, the pool's initializer), so `terminate()` ends them; SIGTERM is blocked while the pool forks them (`fork_pool`), so one sent meanwhile reaches each worker after it has its own, and the parent through its handler. A cancelled rewrite still unwinds the pool as before. Output and patch selection are unchanged. The file before it (#1937's) is not kept in `dm/tools/rewriter_equiv/`: it was only on dev, in no release, so a pack made with it rewrites once; a pack made with an earlier rewriter whose file is kept there still counts as current.
- **Found on:** the tool tests on Linux (WSL2, Ubuntu 24.04, Python 3.14.4), with two to eight workers.
- **Check:** `test_rewrite_parallel.py` ends 100 pools of eight workers while they wait: before the fix it failed 5 runs of 5 (three hangs, two workers leaving through the script's handler), after it passes in about 2 s. `test_nro_header.py` and `test_jump_copies.py` with `DM_REWRITE_J` 2 to 8 hung in 18 of 140 runs before (from 3 workers on), in 0 of 700 after. The rewrite of Super Mario Odyssey's `main` (base and update) and of Tomodachi Life: Living the Dream's `main` (base and update) and `sdk`, `--target android`, is byte-identical to the earlier rewriter's (SHA-256 of every output file except `build_src.sha256`) with one, four and eight workers.

### One decode per word in the spin wait search and the x18 scan

- **Symptom:** with one worker (the phone's rewrite, and every phase but x18 and spin on any machine) a large `main` spent most of its rewrite in two phases: Super Mario Bros. Wonder's 29 MB `main` took 57 s, of which the spin wait search 28 s and the x18 scan 13.5 s; on a phone such a module took 5 to 6 minutes.
- **Cause:** the spin wait search kept its decoded words for one head only (`spin_dec`, emptied for each of about 200,000 heads, so that it would not hold gigabytes of capstone objects), and the next head, a few words on, decoded the same words again: 1.77 million detailed decodes for Wonder's `main`, most of the phase's time spent in capstone's Python wrapper. `spin_lock` decoded six words for every word the search reached, and `spin_region1`'s searches (up to ten per head) each ran `spin_quick` again. The x18 scan decoded every word of the text to find the 0.3 % that name x18.
- **Fix:** what the search reads of a word (`spin_kind`, the branch target, `spin_store`, the mnemonic's class for `spin_lock`, and `spin_rw` for the words that reach a back-edge) is decoded once per process and kept in two arrays of 16-bit indices into the distinct values (`spin_word`, `spin_rw_at`: two bytes per text word each, about 17 MB for Wonder's `main`; no capstone objects are kept). Most words are decoded without details, 16 at a time (`spin_word_lite`: the values from the mnemonic and operand text); stores, SVE vector bases, MOPS operands and any branch whose printed target differs from its bits are decoded with details. `spin_lock` and `spin_rmw` decode their later words only where the first word and the bits of the others allow their sequence; `spin_quick` runs once per head and reads a 13-bit class table; `prune` walks the edges backward. A spin job is a run of neighbouring heads, so that a worker's arrays serve them. The x18 scan tests the four register fields of every word on the bytes at once and decodes only the words with a field of 17 or 18; the instruction scan and `acquire_lock_sites` look only at the words whose bytes can match.
- **Check:** Super Mario Bros. Wonder's `main` and `sdk`, Animal Crossing's `main` (update v2228224) and Mario Kart 8 Deluxe's `main` (update v1441792) are byte-identical (SHA-256 of every output file except `build_src.sha256`) to the earlier rewriter's, with one, four and eight workers. `spin_word_lite` gives `spin_word_make`'s value for every text word of those modules and for 16 million random words, and the x18 prefilter finds the same offsets as decoding every word in both. Wall time (one, four workers; a 32-thread PC): Wonder `main` 55 to 29 s and 23 to 14 s, `sdk` 11 to 6 s and 5 to 3 s, Animal Crossing `main` 94 to 52 s and 37 to 22 s, Mario Kart 8 Deluxe `main` 17 to 9 s and 7 to 4 s. Peak memory is the same (Wonder `main` 593 MB, Animal Crossing `main` 1.0 GB). Wonder's `main` with one worker by phase: load 3.6 s, x18 0.6 s, scan 0.9 s, functions 5.5 s, sites 0.7 s, spin 18 s; `PHASES` has the new shares. The rewriter file before it is in `dm/tools/rewriter_equiv` (`patch_nso.py.d98ba837b4c1`), so existing packs stay current. Tests: `test_spin_waits.py`, `test_acquire_lock.py`, `peanuts/tests/test_rewrite_forks.py`.

### The spin wait search in C

- **Symptom:** after the one-decode change above, the spin wait search was still the largest phase of a large `main`'s rewrite with one worker (the phone's): Super Mario Bros. Wonder's `main` spent 18 of its 29 s there on a PC, most of it in capstone's Python wrapper (the detailed decodes for `spin_rw`'s register lists, about 300,000 words) and in the search itself (the node dictionaries, `walk`, the live registers). On an AYN Thor the rewrite (78 s for Wonder) is the build's critical path. <!-- PEANUTS(upstream-candidate) -->
- **Cause:** a Python loop over about 200,000 candidate heads, each running up to ten searches over its words.
- **Fix:** `libdmsh_rwspin` (`dm/tools/rwspin_native/rwspin.c`, loaded through `ctypes` by `patch_nso.py` `spin_native`) answers, for each head of a job, whether `spin_region` finds a region: `spin_quick`, `spin_region`'s two searches and `spin_region1` (nodes, `prune`, `walk`, the live registers) transliterated. The words are decoded from their bits for the classes that give capstone's values (integer data processing, loads and stores, branches, barriers and hints: 96-97 % of the text words of the modules below); `spin_rmw` and `spin_lock` are decided there where every word they read has an encoding checked the same way. Any other word or sequence is asked from `patch_nso.py` through a callback (`spin_native_ask`, which answers with `spin_word`, `spin_rw_at`, `spin_rmw` and `spin_lock`). The regions of the heads that have one are then built by `spin_region` in Python as before, so the output is the Python's. `find_spin_regions` makes the library's state (a copy of the text, the touched words, the data blocks) before the workers fork, so forked workers and `in_forks` children share it. Which library: `DM_REWRITE_NATIVE` (unset: the APK's `libdmsh_rwspin.so` on Android, elsewhere one compiled from `rwspin.c` into `DM_REWRITE_NATIVE_CACHE`, default `~/.cache/dmsh_rwspin`; `0`: the Python search; a path: that library). Without a library (no C compiler), or when a question cannot be answered, the Python search runs. The library carries `rwspin.c`'s SHA-256, and `patch_nso.py` names it (`RWSPIN_SHA`) and refuses any other: `rwspin.c` decides which heads have a region, so changing it changes `patch_nso.py` and with it the rewrite key, without a new file in `REWRITER`. `PHASES` has the new shares.
- **Check:** Super Mario Bros. Wonder's `main` and `sdk`, Animal Crossing's `main` (update v2228224) and Mario Kart 8 Deluxe's `main` (update v1441792) are byte-identical (SHA-256 of every output file except `build_src.sha256`) to the earlier rewriter's with the library and with `DM_REWRITE_NATIVE=0`, with one, four and eight workers, and through `in_forks` (a Python without `_multiprocessing`, four workers). The decoder gives `spin_word_make`'s and `spin_rw`'s values (capstone) for every text word it decodes of those four modules (28 million words, 1.1 million left to capstone) and of 12 million random words (4.5 million decoded; 4 million of them at offset 0, where branches reach below the text); `spin_rmw` and `spin_lock` give the Python's result at every text address of the four modules where the C decides (4.7 million) and over 6 million generated words of lock, release, exclusive add and test loop sequences with their fields and branch offsets now and then wrong. Wall time on a shared 32-thread PC (best of two to three runs, one and four workers): Wonder `main` 27 to 12 s and 11 to 7 s, `sdk` 6 to 3 s and 3.5 to 2.8 s, Animal Crossing `main` 55 to 22 s and 20 to 13 s, Mario Kart 8 Deluxe `main` 6.6 to 2.6 s and 3.1 to 1.9 s; peak memory the same (Wonder `main` 595 MB, Animal Crossing `main` 1.0 GB). Wonder's `main` with one worker by phase: load 3.4 s, x18 0.5 s, scan 0.8 s, functions 4.9 s, sites 0.7 s, spin 0.7 s (was 18 s), write 0.6 s. The rewriter file before it is in `dm/tools/rewriter_equiv` (`patch_nso.py.5b7e6a2af704`), so existing packs stay current. Tests: `dm/tools/tests/test_rwspin.py` (the decoder against capstone on generated words, `spin_rmw` and `spin_lock` on generated lock sequences, the same heads with a region on generated loops, `RWSPIN_SHA`), `test_spin_waits.py`, `peanuts/tests/test_rewrite_forks.py`.

## Checking a rewriter change

Rewrite every extracted module of every title with the old and the new `patch_nso.py` and compare all outputs; only `build_src.sha256` (the rewriter's own hash) may differ for titles the change is not meant for.
