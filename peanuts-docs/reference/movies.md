# Movies

The SDK's movie library (`movie::Decoder`, `movie::Extractor`), which the host takes over in `dm/host/hle_movie.c`, and the games' movie players. Each entry: symptom, cause, fix, the games it was found on. The [symptom index](../agents/symptoms.md) lists every symptom.

## Decoder lifecycle

<!-- PEANUTS: SDK 1.3.1's movie module -->
### SDK 1.3.1's movie::Buffer getters without const

- **Symptom:** `FATAL movie: missing SDK symbol _ZNK5movie6Buffer4DataEv` and an abort (`CRASH sig=6`) when the game's first movie starts.
- **Cause:** SDK 1.3.1's movie module declares `movie::Buffer::Data`, `Capacity` and `Size` without `const` (`_ZN5movie6Buffer4DataEv`, subsdk4+0x2db30c), where later SDKs have `_ZNK…`: the same functions and calling convention under another mangled name. `hle_movie.c` looked up only the `const` names and stopped the game.
- **Fix:** `msym2` takes the `const` name, else the older one.
- **Found on:** [LEGO CITY UNDERCOVER](../../dm/games/010085500130A000/README.md#resolved) (SDK 1.3.1, H.264 movies in MP4): its opening movie plays.

### The SDK's hardware decoder opens nvdrv

- **Symptom:** abort in NVIDIA's video path (`NvRmChannelOpen` → `NvOsDrvOpen`).
- **Cause:** the SDK movie library's hardware decoder opens nvdrv directly.
- **Fix:** the host takes over `movie::Decoder` (`hle_movie.c`, [`movie::Decoder` taken over as a MediaCodec-style protocol](#moviedecoder-taken-over-as-a-mediacodec-style-protocol)); nvdrv opens fail (`hle_nvdrv.c`).

### `movie::Decoder` taken over as a MediaCodec-style protocol

- **Symptom:** the game waits forever at a movie (Engage's 94 s opening `S01F.webm`; frames keep presenting, nothing happens).
- **Cause:** Unity demuxes the WebM itself and feeds VP9 packets to `movie::Decoder`; with no working decoder the movie never ends.
- **Fix:** `movie::Decoder` is a thin wrapper over Android's MediaCodec, and its vtable entries are symbol relocations, so `HLE_FORCE` on each method also catches Unity's virtual calls. The host implements the protocol: four `nn::os` events (`DecoderEvents` = input available, output ready, format changed, error), input indices (`AcquireInputBufferIndex`, none = 0x1011; `GetInputBuffer` fills the client's `movie::Buffer`; `SendInputBufferForDecode(index, offset, size, µs, flags)`), output indices (`AcquireOutputBufferIndex`, none = 0x100e; one NV12 frame per packet copied into the buffer Unity allocated, w × h × 1.5; `ReleaseOutputBufferIndex`). `Buffer`, `MediaData` and events are handled through the SDK's own exported functions (`SetDataAndCapacity`, `SetRange`, `SetInt32`, `SetRect`, `SignalEvent`). Unity reads `width`, `height`, `crop`, `nv12-y-stride`, `nv12-y-offset`, `nv12-uv-offset` and `slice-height`. The guest thread that sends a packet or returns an output index waits for the decode and signals the events itself, because `SignalEvent` is guest code and cannot run on a host thread.
- **Found on:** [Fire Emblem Engage](../../dm/games/0100A6301214E000/README.md): when the movie ends the game continues to its title screen.
- **Note:** output slots, VP9 decoding and the output format keys are in their own entries ([Packets wait while every output slot is taken](#packets-wait-while-every-output-slot-is-taken), [VP9 on host threads with libvpx](#vp9-on-host-threads-with-libvpx), [Output format keys (`md_format`)](#output-format-keys-md_format)).

### Output format keys (`md_format`)

- **Symptom:** a movie in grey with vertical bands of colour, its luma sharp; or a read far outside guest memory at `main+0x344f74` on the first movie picture (CRI Sofdec2's NV12 → RGB conversion).
- **Cause:** the host never set `nv12-uv-stride` in the output format (Unity reads `nv12-uv-offset` only). CRIWARE's Sofdec hands its VP9 video to `movie::Decoder` in mode 1, NV12 into its own buffers, and draws the planes with its shaders; it reads `nv12-uv-stride` from the output format, and the bands were the top row's chroma: every chroma row was read from the first one. Catherine's Sofdec2 sends its H.264 through `movie::Decoder`, mode 1, output format 4; the player reads `nv12-y-stride`, `nv12-y-offset`, `nv12-uv-stride` and `nv12-uv-offset` from the output format and checks none of the results (`main+0x34e694`), so the chroma stride was stack garbage.
- **Fix:** the host now sets everything the SDK's `DecoderImpl::GetOutputBufferFormatFromDecoder` (SDK 19 `subsdk0+0x121f50`) does: also `nv12-uv-stride`, the luma (Y) stride as for any NV12 picture, `nv12-width` and `nv12-height` (`md_format` in `hle_movie.c`).
- **Found on:** [DRAGON QUEST VII Reimagined](../../dm/games/0100A9D01C446000/README.md) (the grey picture); [Catherine: Full Body](../../dm/games/0100BF00112C0000/README.md) (SDK 8.2.1, CRI middleware; one boot: the crash).

<!-- PEANUTS begin(upstream-candidate) -->
### `nv12-colorspace`: a player's YUV to RGB matrix

- **Symptom:** a movie draws black while its sound plays and the game keeps presenting frames; the log shows the H.264 decoder's pictures (`[movie] AVC output: …`) and `GetOutputBuffer` handing them out, and no red line.
- **Cause:** the player reads `nv12-colorspace` from the output format (`FindInt32`) and indexes its matrices by the key minus 1: 1 BT.601 limited range, 2 BT.601 full, 3 BT.709 limited, 4 BT.709 full. The host never set the key, so `FindInt32` left 0 and the player took its default matrix, all zeros (Kirby Star Allies 4.0.0a, `main+0x1529d8`, its matrices at `main+0x3b99f0`).
- **Fix:** `md_format` sets the key (`md_colorspace` in `hle_movie.c`) as the SDK does. In the SDK (Kirby Star Allies' `subsdk0`, SDK 4.4.1), NVMM's decoder picks the colour space from the H.264 VUI in `cbBeginSequence` (`+0x62f80`); `ACodec::sendFormatChange` passes it on as `hw-buf-ColorSpace`, and `movie::convertMessageToMediaData` (`+0x2d8c48`) sets the key to that value / 32 + 1, so 5 is BT.2020. The decoder takes BT.709 only when matrix_coefficients, colour_primaries and transfer_characteristics all say so (transfer 1 or 13), BT.2020 for matrix 9, and BT.601 otherwise, whatever the picture size; video_full_range_flag gives the range. The host reads the same fields from the SPS (`movie_vui.h`, `mavc_colour`; libvpx's picture for VP9), and a stream it has read nothing from is BT.601 limited. Android's MediaCodec is not asked: when a stream declares nothing it reports a default by size, BT.709 for HD, and Devil May Cry 3's HD movies drew red with 3 (#975). Their SPSs carry no VUI at all, so they now get 1; whether that player draws right with 1 or still needs 2 is open (#975). A `Configure` clears it for the new stream.
- **Found on:** Kirby Star Allies (`01007E3006DDA000`, profile in a pull request of its own; SDK 4.4.1, the opening movie, 1080p H.264); Devil May Cry 3 Special Edition (`01007B600D5BC000`, #975: no VUI, red with 3).
<!-- PEANUTS end -->

### SDK 4's `movie::Decoder` constructor without a priority

- **Symptom:** a call through a null pointer in the host's `movie::Decoder::Configure` right after `nnMain` starts the logos.
- **Cause:** SDK 4's `Decoder` constructor has no priority argument (`_ZN5movie7DecoderC1ENS_11DecoderTypeENS_19DecoderOutputFormatENS_11DecoderModeE`). The host took over only the four-argument one, so the SDK built its own decoder and the host's `Configure` read that object as its own.
- **Fix:** both forms are taken over now (`hle_movie.c`).
- **Found on:** [DARK SOULS: REMASTERED](../../dm/games/01004AB00A260000/README.md) (SDK 4.5.0; one boot).

### SDK 3's `movie::Decoder` constructor takes a type and a format only

- **Symptom:** a call through a null pointer in the host's `movie::Decoder::Configure` (`pc=0 lr=h_movie_Configure+…`) when the first movie starts; with only the constructor taken over, `[RED] movie: decoder type 1 output 3 mode 1 not supported by the host`.
- **Cause:** SDK 3.5.1's constructor is `Decoder(DecoderType, DecoderOutputFormat)` (`_ZN5movie7DecoderC1ENS_11DecoderTypeENS_19DecoderOutputFormatE`, `subsdk1+0x2de630`: it builds `DecoderImpl(type, format)`), a third form after [SDK 4's](#sdk-4s-moviedecoder-constructor-without-a-priority): the SDK built its own decoder, as on SDK 4. That SDK has no decoder mode: its decoders work on the CPU. And its output formats are numbered one lower than later SDKs': `DecoderImpl` keeps the format at +0xdc and the type at +0xe0, `ConvertDecoderOutputFormat` (`subsdk1+0x2dd16c`) converts format 2 to ARGB and copies format 3 out as NV12 with stride = width, the UV rows right after the Y rows, and `GetOutputBufferSize` (`subsdk1+0x2dcde8`) gives w × h × 4 for 2 and w × h × 1.5 for 3; format 1 is PCM16 as later. Its `GetOutputBufferSize` also puts 0x20, an alignment, in the second output, where SDK 4 and later put the decoder mode (Metroid Dread `subsdk0+0x11f308`: `str w8,[x2]` with the mode, 1 for the CPU).
- **Fix:** the two-argument constructor is taken over as a CPU-mode decoder (mode 1) with format 3 as NV12 and 2 as ABGR (`h_movie_Decoder3` in `hle_movie.c`), and its decoders report 0x20 as `GetOutputBufferSize`'s second output (`out_align`). The host's NV12 already has the SDK 3 layout (`md_nv12`).
- **Found on:** [Hyrule Warriors: Definitive Edition](../../dm/games/0100AE00096EA000/README.md) (SDK 3.5.1, H.264 MP4 movies through its own player): the title's background and the opening movie play.

### SDK 11's `movie::Decoder` base-object constructor with a priority

- **Symptom:** a call through a null pointer in the host's `movie::Decoder::Configure` right after the game starts its first movie (`CRASH sig=11 addr=0 pc=0 lr=libnxhost.so+… = h_movie_Configure`; the faulting `blr` goes through the unset `find_i32`).
- **Cause:** the engine is an NRO the game loads at run time, and that NRO builds its decoder through `Decoder::C2(DecoderType, DecoderOutputFormat, DecoderMode, int)` (`_ZN5movie7DecoderC2ENS_11DecoderTypeENS_19DecoderOutputFormatENS_11DecoderModeEi`), the base-object constructor with SDK 11's priority. The host takes over the SDK 4 forms ([SDK 4's](#sdk-4s-moviedecoder-constructor-without-a-priority)) but not this one, so the SDK built its own decoder and the host's `Configure` read that object as its own: `md_syms` never ran and its `find_i32` was null.
- **Fix:** `HLE_FORCE` on the four-argument `C2` with a handler of its own (`h_movie_Decoder4_c2_prio`; the macro derives the C name from the handler), the same body as the SDK 4 `C2`.
- **Found on:** Mario Golf: Super Rush (`0100C9C00E25C000`, profile in a pull request of its own; 4.0.0, SDK 11.4.0: the 1920x1080 AVC opening movie decodes, then the title and a match).
- **Check:** the run's log has `[movie] Configure: MediaData width 1920 height 1080` and `[movie] Start`, and no `UNIMPL` movie line. A registration is not unit-tested on its own; the decode paths are `t_movie_vpx` and `t_movie_avc`.

### The complete-object destructor

- **Cause:** the game calls the complete-object destructor `movie::Decoder::~Decoder` (`D1`); the SDK's own one destroyed the host object as a `DecoderImpl`.
- **Fix:** the host now takes it over too.
- **Found on:** [Metroid Dread](../../dm/games/010093801237C000/README.md).

### Client events read through the registered pointer

- **Symptom:** the first deferred signal crashed in `InternalCriticalSectionImplByHorizon::Enter` (DRAGON QUEST XI S).
- **Cause:** `RegisterClientEvents` copied the four event pointers, because Dread's struct had been overwritten by its second movie. DRAGON QUEST XI S (Unreal's Switch movie player, VP9 with 6-channel Vorbis) does the opposite: it registers its struct right after constructing the decoder (`main+0x39edab0`, through the decoder's vtable) and fills it later, so the copy held leftovers (`0xe00000010`). The SDK keeps only the pointer (`DecoderImpl::RegisterClientEvents` stores it at +0xd0) and reads the entry each time it signals, skipping a null one (`SendOutputBufferEventAvailableToClient` and the others, `subsdk0+0x1feb0`).
- **Fix:** the host now does the same (`md_event` in `hle_movie.c`). When the client's entry is not a readable, 8-byte aligned pointer, it falls back to the entry's value at registration if that was one (Dread's case), and otherwise logs a red line.
- **Found on:** [Metroid Dread](../../dm/games/010093801237C000/README.md); [DRAGON QUEST XI S](../../dm/games/01006C300E9F0000/README.md).

### `Flush`, `Stop` and `Start`

- **Fix:** as with MediaCodec, `Flush` announces nothing, and no input or output index is handed out while the decoder is stopped. The "input available" after `Start` is signalled about 2 ms later from a guest thread, as the SDK's codec thread would. Pending signals are dropped at `Stop`, `Flush` and destruction.
- **Found on:** [Metroid Dread](../../dm/games/010093801237C000/README.md): the game ends a movie with `Flush`, `Flush`, `Stop`, destroy, and calls `Start` after a `Flush` when it loops.

### Input indices returned by a flush while a client holds them

- **Symptom:** the process dies when an activity starts, 2 runs in 5, with no `CRASH` line: the run ends with exit 137 (SIGKILL), and `~/Library/Logs/DiagnosticReports/dmhost-*.ips` has `EXC_BREAKPOINT` in `_os_unfair_lock_corruption_abort` ← `pthread_mutex_destroy` ← `md_free` (the movie decoder's destructor).
- **Cause:** each activity's preview is an H.264 movie (`movie/Movie/*.mp4`) the game loops with Flush and Start, from four threads at once (`DM_MOVIE_TRACE=1` logs every decoder call with its thread). Its event thread acquired an input index while the control thread's Flush waited for the packet being decoded; the flush then returned that index to the free list, it was handed out a second time, two packets shared one buffer (VideoToolbox -12909 on the overwritten one, in exactly the runs that died), and a fifth pending packet wrote past `pend[]` into the decoder's `npend` and `dmu`.
- **Fix** (`hle_movie.c`): a send now claims an index a flush returned, and `pend[]` cannot overflow. Handing such an index out last was not enough (with three hosts running at once one run still sent an index twice): an index the client held across a flush is now withheld for 250 ms unless the client sends it first, and an acquire refused only for that announces input when the first one comes back, so a client that abandons its indices, as MediaCodec's rules expect, loses none.
- **Found on:** [Big Brain Academy: Brain vs. Brain](../../dm/games/0100620012D6E000/README.md) (SDK 11.4.3, its activity previews).

### End of stream is the last input until `Flush` or `Stop`

- **Symptom:** when the prologue movie was skipped, 2.25 GB were mapped within seconds, past the application pool, and the game crashed in its allocator (DRAGON QUEST XI S).
- **Cause:** DRAGON QUEST XI S's movie player sends an end-of-stream packet (length 0, time 0) for every input it gets once its extractor is done, until the game stops the movie. Each one became an end-of-stream output that the player turned into an audio sample.
- **Fix:** also as with MediaCodec, an input marked end-of-stream is the last until `Flush` / `Stop`: no input index is handed out or announced after it (`in_eos` in `hle_movie.c`).
- **Found on:** [Metroid Dread](../../dm/games/010093801237C000/README.md) (movie sub-list); [DRAGON QUEST XI S](../../dm/games/01006C300E9F0000/README.md).

### End-of-stream packets with no data, and deleted decoders

- **Symptom:** decoding the end-of-stream packet gave VideoToolbox −12909 and AudioToolbox −50.
- **Cause:** the game ends a stream with time −1 and the whole 4 MB input buffer as its length: that packet carries no data. It also deletes its decoders (`D0`).
- **Fix:** for `D0` the host frees the object with the game's `operator delete` after its own state.
- **Found on:** [Monster Hunter Rise](../../dm/games/0100B04011742000/README.md).

### H.264 drain at the end of a stream goes on with released slots

- **Symptom:** the game never leaves a movie that has played to its end; the last picture stays on screen.
- **Cause:** `DM_MOVIE_TRACE=1`: the end-of-stream packet came with H.264 pictures still in the reorder queue, its output went out as a black picture without the end-of-stream flag, and the queued pictures were to follow one per free output slot (the drain). Unity held all 16 video slots by then. `ReleaseOutputBufferIndex` decoded again only when packets were queued, and none were, so the drain never went on: no flag, and the game waited for the movie's end for good.
- **Fix:** a released slot now goes on with a drain too, and the end-of-stream packet's own output takes the first queued picture (`jflush`), so no black picture shows before a movie's last frames (`hle_movie.c`).
- **Found on:** [AI: THE SOMNIUM FILES](../../dm/games/010089B00D09C000/README.md) (Unity 2017.4: the 6 s Spike Chunsoft logo `StreamingAssets/Movie/al_titel_cl_sc_1k_30.mp4`, H.264 High, before the title).
- **Note:** the audio decoder was never affected: AAC has no reorder queue.

### A completed video batch needs another output event

- **Symptom:** the game freezes when it enters a cutscene (Super Mario Sunshine's first M graffiti), the last picture stays on screen while the music continues, and the log has no red line and no underrun. Hagi waits for a frame of the replacement movie (`EX128x144_q0.mp4`, frame 286) with 14 pictures plus an end-of-stream output ready in the host.
- **Cause:** the host announces ready video outputs with deferred events, and those events coalesce per decoder. Hagi takes one output per auto-cleared event. An AVC end-of-stream drain can queue several pictures while they become one notification, and once the client takes that one output there is no further input to trigger another notification, so the rest stay queued for good.
- **Fix:** after a successful video output acquisition, `h_movie_AcqOut` queues the output event again when more outputs are ready (`md_pump_ev` in `hle_movie.c`). Decoded pictures, times, packet order and end-of-stream flags are unchanged.
- **Found on:** [Super Mario Sunshine](../../dm/games/010049900F546002/README.md) (1.1.4); [issue #2990](https://github.com/seedds/nxnative/issues/2990) has the reporter's Mac diagnosis and the upstream fix.
- **Check:** `t_movie_avc`'s synthetic drain takes one output per event through every picture and the pictureless end-of-stream output, and checks that an empty or stopped queue schedules nothing.

### H.264 loops retain presentation order when timestamps restart

- **Symptom:** a looping tutorial loses B-frame presentation order after the first loop, without a `Flush` or end-of-stream packet.
- **Cause:** the reorder queue sorted every picture by PTS alone. When the next loop restarted PTS at its IDR, the previous loop's high-PTS tail stayed behind the new pictures and occupied their reorder lookahead.
- **Fix:** `hle_movie_avc.c` identifies an IDR once per access unit and tags the synchronous decode callback with its coded-sequence number. The queue sorts by sequence, then PTS; pictures from a completed sequence can leave without waiting for more lookahead. The current sequence retains its existing depth, EOS drains all pictures, and `Flush` discards the queue and resets sequence tracking. PTS values are unchanged.
- **Found on:** [Super Mario Odyssey](../../dm/games/0100000000010000/README.md), reported with source by zatteogit in [issue #889](https://github.com/seedds/nxnative/issues/889). The synthetic `t_movie_avc` regression feeds both Annex B and length-prefixed packets through the production parser and callback wiring, checking distinct picture identities over repeated loops, short sequences, Flush and EOS. It substitutes decompression. Separately, x264 B-frame clips (a single IDR with 3 or 1 B-frames, and 12-frame GOPs) looped three times through real VideoToolbox had 123 of 180 pictures in the wrong position before the fix and none after. Gameplay and playback rate were not checked on this code; the reporter's replay of the game's tracks and gameplay test ran on a modified local checkout. The existing fixed reorder depth and IDR `no_output_of_prior_pics_flag` handling are unchanged.

### No picture carries the end-of-stream flag

- **Symptom:** an anime or story movie ends on a black screen; the pause menu still works and skipping lets the game continue.
- **Cause:** at the end of an H.264 stream the host put the end-of-stream flag on the last picture of its reorder queue. CRI Sofdec2 drops an output flagged end-of-stream without showing it and waits for the picture it counted on: the movie never completes. Catherine's anime intro had 1,140 of its 1,141 pictures delivered, the last only with flag 4. The queue held pictures there for no reason too: `hle_movie_avc.c` held four for every non-Baseline stream, assuming B-frames, but Catherine's High-profile streams use SPS `pic_order_cnt_type = 2`, whose output order is the decode order (H.264 8.2.1.3).
- **Fix:** the drain hands out every queued picture without the flag, then one output without a picture carries it, with the end-of-stream packet's time (`md_pump` in `hle_movie.c`), as VP9 and Baseline streams whose end-of-stream packet has no data already ended. This holds for every H.264 stream, with or without B-frames. Separately, `avc_reorder_depth` reads the SPS through `pic_order_cnt_type` (emulation-prevention bytes removed, the High-profile chroma fields and scaling lists skipped): POC type 2 needs no reorder queue in any profile; other POC types keep a depth of 4 (0 for Baseline), as does an SPS cut short. No timeout or movie skip is involved; the intro delivers all 1,141 pictures and goes on to Golden Playhouse by itself.
- **Found on:** [Catherine: Full Body](../../dm/games/0100BF00112C0000/README.md) (1.0.1a, CRI Sofdec2, H.264 High, NV12).
- **Check:** `t_movie_avc` (`dm/host/tests`) runs the drain through `md_pump` with synthetic pictures, with all output slots free and with two, and checks the SPS reader (POC types, scaling lists, chroma formats, truncated input). The game's `smoke.tsv` lets its intro finish without a skip press. On the Mac from a fresh save, the host before this fix never closed the intro's decoder in 180 s; the drain alone (with the old reorder depth of 4) and the drain with POC type 2's depth of 0 both had all 1,141 pictures out and the decoder closed, and the latter's screenshot shows Golden Playhouse.
- **Open:** CRI hands the decoder zero timestamps, so the reorder queue, sorted by time, cannot reorder a CRI stream that has B-frames; none has been found yet. Catherine's later story movies and its movies on the iPhone have not been checked one by one.

## Output slots

### Output slot counts per decoder kind

A decoder hands out as many outputs as it has slots, and while every slot is taken it takes no input ([Packets wait while every output slot is taken](#packets-wait-while-every-output-slot-is-taken)). The counts now (`hle_movie.c`): `MD_NOUT` 64 for a Vorbis decoder (the most any decoder has), `MD_NOUT_AAC` 32 for AAC and `MD_NOUT_VIDEO` 16 for video; a slot is allocated when first used. Every decoder had 8 at first. The entries below raised them one game at a time, and each gives the counts of its time: audio 32 ([Audio decoders keep more outputs than a pre-decoding player fills](#audio-decoders-keep-more-outputs-than-a-pre-decoding-player-fills)), audio 64 ([Audio output slots for players that hold every output](#audio-output-slots-for-players-that-hold-every-output)), video 16 ([Video output slots: how far the extractor gets ahead](#video-output-slots-how-far-the-extractor-gets-ahead)) and AAC 32 ([AAC decoders offer at most 32 outputs](#aac-decoders-offer-at-most-32-outputs)).

### Packets wait while every output slot is taken

- **Fix:** while every output slot is taken, packets wait and their input indices are not returned, as with MediaCodec; dropping them instead lost frames.
- **Found on:** [Fire Emblem Engage](../../dm/games/0100A6301214E000/README.md).

### Audio decoders keep more outputs than a pre-decoding player fills

- **Symptom:** the opening movie never starts, in about half the boots (DRAGON QUEST XI S: a black screen and no sound from boot on).
- **Cause:** Square Enix's `UMediaPlayer` has two natives of its own, `StartPreDecoding` and `IsPreDecodingCompleted`. The opening's Blueprint polls the second once a frame and only then plays its Matinee, whose event key calls `Play`. Its Switch player (vtable `main+0x77921b8`, `IsPreDecodingCompleted` at `main+0x42d4d20`) is complete when every selected track has at least one decoded output queued. The player starts its clock and its decoders on the first `TickInput` after `StartPreDecoding`. The render thread's first fetch (`main+0x39f07d0`, the `+0x5c7` flag) takes every decoded picture and shows the newest. The host decoded all eight video outputs (to 236 ms) within 36 ms. Each Vorbis decoder's 8 outputs were full by then, because nothing consumes audio before `Play`, so the extractor waited for an audio input and no picture followed the ones the render thread took. The movie started only when the game thread's poll came between the first decoded picture and that fetch.
- **Fix:** audio decoders then kept 32 outputs (`MD_NOUT`) and video decoders 8, so video keeps flowing after the first fetch. Since then audio decoders have 64 (Monster Train 2), AAC ones 32 (`MD_NOUT_AAC`, Mario vs. Donkey Kong) and video ones 16 (`MD_NOUT_VIDEO`, Animal Crossing: New Horizons); see [Output slot counts per decoder kind](#output-slot-counts-per-decoder-kind).
- **Found on:** [DRAGON QUEST XI S](../../dm/games/01006C300E9F0000/README.md): 8 boots out of 8 start; [Monster Train 2](../../dm/games/010051701FB46000/README.md) (64).
- **Note:** to find such a gate: probe the player's `SetRate` (`DM_PROBE=main:<off>`) to see whether the game ever asks to play, then follow the Blueprint native that calls it (the `FNameNativePtrPair` tables give the names).

### Audio output slots for players that hold every output

- **Symptom:** a movie stays black after its first picture, the sound never starts, and the game keeps presenting frames.
- **Cause:** the player takes every output a decoder offers and starts playing only once it holds about half a second of audio. The host then gave each decoder 8 output slots (before DRAGON QUEST XI S's 32 for audio) and takes input only while one is free (as MediaCodec does). `DM_MOVIE_TRACE=1` (each line now names the decoder): Unity held all 8 audio outputs, the audio decoder kept the next 4 packets and handed out no input index, the video packets behind them in the file never came, and the video decoder had given out one picture (the host releases H.264 pictures once more than 4 are queued).
- **Fix:** slot counts per decoder kind, measured: 8 audio / 8 video and 8 audio / 32 video hang; 64 audio / 8 video plays, starting with 27 audio and 8 video outputs held (peak 30 audio). 32 audio slots hold that peak with two to spare, so audio decoders got 64 (`MD_NOUT`; a PCM slot is 128 KB, allocated when first used), and video kept 8 (`MD_NOUT_VIDEO`: a 1080p picture is 3 MB, 8 MB as RGBA).
- **Found on:** [Monster Train 2](../../dm/games/010051701FB46000/README.md) (its 90 s intro, `StreamingAssets/intro_fmv.mp4`: H.264 High with 2 reorder frames and AAC interleaved packet by packet, played by Unity 2022.3's movie player: `movie::Extractor` in `subsdk0` feeds both decoders from one thread in file order). The game's A, B and + do not skip this intro.
- **Note:** later changes: video decoders have 16 slots ([Video output slots: how far the extractor gets ahead](#video-output-slots-how-far-the-extractor-gets-ahead)) and AAC decoders 32 ([AAC decoders offer at most 32 outputs](#aac-decoders-offer-at-most-32-outputs)); Vorbis keeps 64. `hle_movie.c` now has `MD_NOUT` 64, `MD_NOUT_AAC` 32, `MD_NOUT_VIDEO` 16.

### Video output slots: how far the extractor gets ahead

- **Symptom:** a movie shows as a black screen with the loading icon, one picture every few seconds, while its sound decoder keeps up.
- **Cause:** this player also holds every output it is offered (16 of 16 video, 59 of 64 audio), so how far its extractor can get ahead of the picture on screen is the video slots plus the 4 queued packets. With 8 video slots that was 0.4 s, and the audio behind the next video packet, whose clock the player follows, ran dry: 86 pictures in 25 s. With 16 or 32 slots all 1,960 play at 30 fps.
- **Fix:** a video decoder now has 16 (`MD_NOUT_VIDEO`); a slot is allocated when first used, so the 8 more cost 24 MB of NV12 at 1080p only in a player that holds them all.
- **Found on:** [Animal Crossing: New Horizons](../../dm/games/01006F8002326000/README.md) (the in-flight movie `Movie/OpeningMovie.webm`, VP9 1080p and Vorbis through `movie::Extractor`).

### AAC decoders offer at most 32 outputs

- **Symptom:** a crash in the game's heap free (`sead::ExpHeap`) on a movie thread, a second into the first movie, at the same address every boot (`pc=main+0x42f980`, a free-list unlink through a link of 0x3f, `addr=0x47`).
- **Cause:** the game's movie player keeps the outputs it holds in a ring of 32 entries {u32 output index, u32 flags, u64 time} per track (`main+0xe93d4c`: 0x200 bytes) and pushes with no bounds check (`main+0xe94140`), and the host's audio decoder offered 64 outputs, so the 33rd outstanding one, index 63, went past the ring. The console's AAC decoder cannot offer more than 32, or the game would overflow there too.
- **Fix:** AAC decoders now have 32 outputs (`MD_NOUT_AAC`; Monster Train 2 peaked at 30 held), Vorbis keeps 64.
- **Found on:** [Mario vs. Donkey Kong](../../dm/games/0100B99019412000/README.md) (1.0.1, SDK 15.3.0: its opening movie `Movie/Cutscene01.mp4`, H.264 and AAC through `movie::Extractor`).
- **Check:** `DM_PROBE_WATCH` on the link broke the movie's file reads (the page also held a 64 KB read buffer, and `read()` into a protected page fails with EFAULT), so the movie stopped and nothing crashed; `DM_PROBE_POLL=<address>+8=3f` (a snapshot only at the change to that value) showed it being written right after the block was relinked, and the values around it were the ring's pairs.

### AAC output buffer size is one frame

- **Symptom:** the movie then froze on its first second, its sound decoder full and the game taking no more audio.
- **Cause:** the player opens an AudioOut of its own (`main+0xe92c2c`), sizes its buffers by the audio decoder's `GetOutputBufferSize`, decodes straight into them (`SetDataAndCapacity` with that size) and appends each whole, advancing its audio clock by size / 4 samples (`main+0xe92a74`). The host answered 128 KB, a bound for any Vorbis packet, so every 4 KB AAC frame played as 0.68 s and the clock crawled (a temporary log of `AppendAudioOutBuffer` showed 131,072-byte buffers).
- **Fix:** an AAC decoder now reports one frame: 1024 samples per channel, 2048 with SBR (object type 5 or 29 in the AudioSpecificConfig), which is what each output holds; Vorbis keeps the bound, its packets vary in length.
- **Found on:** [Mario vs. Donkey Kong](../../dm/games/0100B99019412000/README.md) (1.0.1, the same movie as in [AAC decoders offer at most 32 outputs](#aac-decoders-offer-at-most-32-outputs)).

### CPU-mode output buffers smaller than a frame

- **Symptom:** every movie draws as one flat colour while its sound plays; the log has `[RED] movie: client output buffer is 8 bytes, a frame needs …`.
- **Cause:** the SDK's CPU mode (`DecoderImpl::GetOutputBuffer`, SDK 12.3 `subsdk0+0x11c320`) writes the frame to `Buffer::Base()` without checking the capacity whenever its secure-output flag (`DecoderImpl+0x44`) is clear, and fails with 0x3f1 only when it is set. An engine can rely on that: it points the `movie::Buffer` at its own frame memory with a capacity of 8 and copies the planes out of that memory afterwards, never reading the Buffer back. The host refused such a buffer with 0x100b.
- **Fix:** `hle_movie.c` `GetOutputBuffer` writes the whole frame into a client buffer whatever capacity it states, as the SDK does (logged once), when the guest has mapped every page of it (`dm_guest_unmapped`); a frame that would reach unmapped pages, or a buffer with no memory, is refused as before. The secure-output flag is not modelled.
- **Found on:** [Dying Light Platinum Edition](../../dm/games/01008C8012920000/README.md) (Chrome Engine 6; its video thread `main+0x91188`), in reported runs on an AYN Odin 3: the intro movies play.

## Native-texture output

### Decoding into the client's NVN texture

- **Cause:** the decoder is created with output format 3 and mode 2 (`DecoderMode_NativeTexture`). The client's `movie::Buffer` then carries the `NVNtexture` object itself as its data, 8 bytes of capacity (an `RGBX8_SRGB` texture embedded in the game's texture pool entry, `main+0x226c98`), plus `SetNvnDev` / `SetNvnSync`.
- **Fix:** the host converts the VP9 picture to RGBA (BT.709 / BT.601 and range from the stream) and writes it into the texture's storage like `WriteTexels`, then marks the sync as signalled (`nvn_host_write_texture` / `nvn_host_signal_sync` in `hle_nvn.c`). The host writes the texture's block-linear storage on the CPU and the replay layer re-uploads the dirtied pages, as for `WriteTexels` ([nvn-objects.md](nvn-objects.md)).
- **Found on:** [Metroid Dread](../../dm/games/010093801237C000/README.md).

### SDK 4's `movie::Buffer` has no sync object

- **Symptom:** `FATAL movie: missing SDK symbol _ZNK5movie6Buffer10GetNvnSyncEv` at the first frame of the native-texture movie (H.264 into the game's RGBA texture, as in Monster Hunter Rise).
- **Cause:** SDK 4's `movie::Buffer` carries the texture object but no sync object.
- **Fix:** the lookup is optional now; the game reads the texture once `GetOutputBuffer` returns, which the CPU write satisfies.
- **Found on:** [DARK SOULS: REMASTERED](../../dm/games/01004AB00A260000/README.md) (SDK 4.5.0; one boot).

### Parameter sets in `Configure` made the H.264 decoder without RGBA

- **Symptom:** a native-texture movie shows as a strip of small grey copies at the top of the screen.
- **Cause:** the texture held NV12 bytes. In RGBA8, 405 rows of 1920 pixels are exactly a 1920×1080 NV12 frame, rows 0–270 the luma at video black (16) and rows 270–405 the chroma (128). This game's MP4 demuxer hands the parameter sets to `Configure` (`csd-0` / `csd-1`), which made the H.264 decoder there without switching it to RGBA, and the first packet then found it made.
- **Fix:** both paths now go through `md_avc_open` (`hle_movie.c`).
- **Found on:** [Absolum](../../dm/games/0100A83022A22000/README.md) (H.264 logos, FNA3D's `nx_video_player.cpp`: type 1, output 3, mode 2). Monster Hunter Rise's movies never brought parameter sets to `Configure`.

### Last picture kept across a flush and at end of stream

- **Symptom:** looping movie previews flash black at the end of every loop.
- **Cause:** the game reads the buffers of the end-of-stream output (no picture) and of an output it acquired before the flush, and the host painted its texture black for both.
- **Fix** (`hle_movie.c`): a flush now keeps each slot's last picture, and in native-texture mode an output with no picture leaves the texture as it was, as the SDK's GPU consumer has nothing to draw.
- **Found on:** [Big Brain Academy: Brain vs. Brain](../../dm/games/0100620012D6E000/README.md) (the same looped activity previews, Flush and Start).

### `GetOutputBuffer` returns the output index in native-texture mode

- **Symptom:** a native-texture movie freezes on its 16th picture while the game keeps running; `DM_MOVIE_TRACE=1` shows 16 `AcquireOutputBufferIndex` / `GetOutputBuffer` pairs and no `ReleaseOutputBufferIndex`.
- **Cause:** in native-texture mode (output 3, mode 2) the SDK's `DecoderImpl::GetOutputBuffer` calls `CopyOutputBufferToClientTextureAndRelease`, which renders the picture into the client's texture with MediaCodec's `renderOutputBufferAndRelease`: the index goes back to the decoder there, and a client need not release it. The host kept the slot until a release, so a client that never releases held all 16 video slots and the decoder stopped. A client that releases anyway gets success from the SDK, whose texture-mode `ReleaseOutputBufferIndex` turns MediaCodec's "not owned" (-13) into 0 (SDK 17.5.9 `subsdk0+0x123a0c`).
- **Fix** (`hle_movie.c`): the host tracks which output slots the client holds (taken by `AcquireOutputBufferIndex`, returned by a release or a flush). A texture-mode `GetOutputBuffer` returns its slot after writing the texture, and a release of a slot the client does not hold changes nothing and returns 0. Before, such a second release freed a slot the decoder might have filled again.
- **Found on:** [Super Mario Party Jamboree](../../dm/games/0100965017338000/README.md) (SDK 17.5.9: the opening movie and the mode previews). Metroid Dread (SDK 11.4.3) has the same copy-and-release and still releases each index itself, the case the second rule covers.

### A native-texture movie shows a picture 16 frames ahead, then goes back

- **Symptom:** a native-texture movie jumps ahead for one picture and returns: every 17 pictures, each exactly 16 ahead (one cycle of the video output slots), the picture before it never shown. Text burnt into the movie shows the line being typed half a second later for one frame.
- **Cause:** the host returned a native-texture slot inside `GetOutputBuffer` (the entry above), and returning a slot decodes the next queued packet into it within the call and signals the output event. The player's decoder thread acquired the slot again before its output thread's own `ReleaseOutputBufferIndex` for the old picture came, and that release then freed the new picture; the slot was filled once more, a cycle ahead. The SDK returns the index there too, but its hardware decoder fills it later, so the client's release always comes first.
- **Fix** (`hle_movie.c`, `md_rendered`): a slot written into the client's texture is kept until the client releases it, or, for a client that has never released a rendered slot itself (Super Mario Party Jamboree, Metroid Prime 4: Beyond), until its next `GetOutputBuffer`. A decoder learns which kind its client is at the client's first release of a rendered slot; the earlier slots are returned under the same lock that checks them.
- **Found on:** TSUKIHIME -A piece of blue glass moon- (010057A01E4D4000, no profile here; [GitHub issue #700](https://github.com/seedds/nxnative/issues/700): its prologue, a 1080p H.264 movie, `type 1 output 3 mode 2`) and [Metroid Dread](../../dm/games/010093801237C000/README.md#movies), whose movies jumped the same way (15 times in 75 s on the Mac before, none after).

### A BGRA8 client texture gets its movie with red and blue swapped

- **Symptom:** `[RED] movie: client texture format 0x9a is not RGBA8 / RGBX8 (sRGB included), writing in RGBA byte order`; a native-texture movie plays in the wrong colours, warm lamps blue.
- **Cause:** the SDK's consumer draws the decoded picture into the client's texture on the GPU, so it comes out right in any colour format. The host writes the bytes on the CPU, and wrote them in RGBA order whatever the texture's format was.
- **Fix** (`hle_movie.c`, `md_out_tex`): for BGRX8, BGRA8 and their sRGB forms (NVN formats 0x99 to 0x9C), the picture goes through a per-decoder copy with red and blue swapped. The slot's own picture stays RGBA, as a slot can be read twice.
- **Found on:** [TRIANGLE STRATEGY](../../dm/games/0100CC80140F8000/README.md) (the title screen's background movies; BGRA8).

## Demuxers and codecs

### `movie::Extractor` runs natively

- **Symptom:** the game crashed on a null right after the failed open.
- **Cause:** `movie::Extractor` (libwebm in `subsdk0`) runs natively. The host used to force `SetDataSource` to fail because Engage's Unity demuxes by itself.
- **Fix:** the host no longer forces `SetDataSource` to fail.
- **Found on:** [Metroid Dread](../../dm/games/010093801237C000/README.md).

### VP9 on host threads with libvpx

- **Fix:** VP9 packets are decoded with libvpx (`dm/third_party/libvpx`) on one host thread per decoder: guest threads run on the stacks the SDK gives them, too small for libvpx. Packets are decoded in arrival order from one queue.
- **Found on:** [Fire Emblem Engage](../../dm/games/0100A6301214E000/README.md).

### VP8 uses the same libvpx worker and output paths

- **Symptom:** VP8 WebM movies play black; `movie::Decoder` is created with decoder type 2.
- **Cause:** the host offered output slots for VP8 without decoding the packets, and its vendored libvpx included only the VP9 decoder.
- **Fix:** the same libvpx revision now includes its VP8 decoder. Type 2 selects `vpx_codec_vp8_dx`, type 3 selects VP9; both use the existing worker, NV12 conversion and native RGBA output. VP8 keyframe dimensions come from its ten-byte uncompressed header. Only decoded pictures and end-of-stream packets make an output ready.
- **Found on:** [Pokémon Brilliant Diamond](../../dm/games/0100000011D90000/README.md): logos and opening WebM movies. Decoding 3,182 packets over 106 seconds averaged about 1 ms per packet; making the picture visible also needed [zero initialization of depth textures](rendering.md#new-textures-start-as-zero). [Silver Pines](../../dm/games/0100D5B026844000/README.md): the Team17 logo and the title screen's animated background, 1920x1080.
- **Check:** `t_movie_vpx` decodes synthetic VP8 and VP9 keyframes through the real decoder, checking NV12 and RGBA pixels and a truncated VP8 header.

### H.264 into an RGBA texture and AAC through AudioToolbox

- H.264 (type 1) into the client's NVN texture (output 3 = RGBA, mode 2), with AAC 5.1 sound (type 4, PCM16). VideoToolbox decodes to BGRA for that mode (`mavc_set_rgba`), and AAC goes through AudioToolbox's converter with an MPEG-4 ES descriptor built from the AudioSpecificConfig in `csd-0` (as FFmpeg's AudioToolbox decoder does). Found on [Monster Hunter Rise](../../dm/games/0100B04011742000/README.md); its end-of-stream packets and decoder deletes are in [End-of-stream packets with no data, and deleted decoders](#end-of-stream-packets-with-no-data-and-deleted-decoders).

### Vorbis movie sound

- Movie sound in [The Legend of Zelda: Link's Awakening](../../dm/games/01006BB00C6F0000/README.md) (SDK 8.2.0): the decoder is asked for type 5 (Vorbis) with output format 1 (PCM16); see the other entries in this file and `hle_movie.c`.

### Vorbis output lengths at a window change

- **Symptom:** a movie with a Vorbis track starts clean, then crackles and stutters. The log has no underrun and no red line, and with `DM_AUDIO_DUMP` the game's mix has exact zeros in whole 512-sample blocks (mostly one or two at a time, 11 to 21 ms).
- **Cause:** at a change of window size `stb_vorbis` splits the samples differently from the specification: it ends a packet's samples at its window's `right_start`, which depends on the next window, not at the window's centre. With blocksizes 256 / 2048, a long window before a short one gave 1,472 samples instead of 1,024, and the short one 128 instead of 576. The total is the same, but those outputs did not match the distance to the next packet's time.
- **Fix:** `md_vorbis` keeps the decoded samples and each packet leaves with (previous blocksize + its blocksize) / 4 of them, the rest going with the next. The blocksizes come from the packets' mode numbers. Samples still kept after the last packet lie past the centre of its window, where the specification has none, so they are dropped. Handing out longer merged outputs instead was tried and made the sound much worse: the game's buffers are 8,192 bytes, and the outputs no longer matched the packets' times.
- **Found on:** [Super Smash Bros. Ultimate](../../dm/games/01006A800016E000/README.md) (13.0.5, Mac: [#768](https://github.com/seedds/nxnative/issues/768)).

### Vorbis sound stops for good after a Flush

- **Symptom:** a movie with a Vorbis track plays its first seconds with sound; after the game flushes and restarts it (a seek, a loop, or the app losing and regaining focus) the picture goes on but the sound does not come back, for the rest of the movie. The log shows `[movie] Flush`, `Flush`, `Start`, `Start` and no more `GetOutputBuffer … → PCM` lines. With `DM_AUDIO_DUMP`, the game's mix is real audio up to the flush and exact zeros from then on, so the AudioUnit is not at fault (0 underruns).
- **Cause:** `h_movie_Flush` called `stb_vorbis_flush_pushdata` on the Vorbis decoder, which puts it into its page search mode. The packets `md_vorbis` hands it afterwards (each wrapped as one whole Ogg page) gave no sample: in a test on a generated stream, none of the next 100 packets did, whether the stream went on or started again from its first packet.
- **Fix:** a Flush closes the Vorbis decoder, and the next packet opens it again from the headers (`md_vorbis_open`), as at the start of a stream. `t_movie_vpx` builds a small Vorbis stream, flushes twice and checks that the same samples come again.
- **Found on:** [Super Smash Bros. Ultimate](../../dm/games/01006A800016E000/README.md) (13.0.5, iPhone: the opening movie, after the app lost focus once. [#505](https://github.com/seedds/nxnative/issues/505) reported the same silence and was closed after a reinstall, with the app having been backgrounded once in the silent session).

## The Switch 2's decoder API

### `nn::codec` video decoders taken over

- **Symptom:** a Switch 2 game crashes when a movie starts: `nn::codec::video::Initialize` faults in the SDK (Donkey Kong Bananza: `sdk+0x2de99c`, after its first punch, when the guide movie starts), and before that `nv::InitCheck` aborts ([`hle_nv.c`](../../dm/gfx/hle_nv.c)). Later, when a second movie starts: `game called nn::diag abort: Result 0` in `nn::os::ClearSystemEvent` or `TryWaitSystemEvent` on the decoder's event.
- **Cause:** the Switch 2's SDK decodes video through `nn::codec` (H.264, AV1, VP8, VP9 decoders over a decoder service, decoder image pools, NV12 / RGBA readback), not `movie::Decoder`; every call goes to a service the host does not serve.
- **Fix:** `dm/host/hle_codec_video.c` takes the API over: VP8 and VP9 decoded with libvpx (the YUV conversions of `hle_movie.c`, `hle_movie_yuv.h`), H.264 with VideoToolbox (`hle_movie_avc.c`, its NV12 pictures kept as I420, the parameter sets an Initialize overload passes given to it first). The four decoder types (`Vp8`, `Vp9`, `H264`, `Av1DecoderType`) have one layout, their event at +8 in the SDK, so one host decoder serves them (`cv_dec_*`, each family's entry points by their SDK names), `Unregister…DecoderBuffer` included. The protocol as the SDK implements it (sdk 20.5.19 Ounce): one image pool per output picture, registered with the decoder under an index; registering puts the index in an 8-deep queue of acquirable buffers with a signalled sync handle. `Release…OutputBuffer` gives the buffer to the decoder to fill and puts it back in the queue at once, with a new sync handle that signals when a picture is in it; `Acquire…OutputBuffer` takes the oldest (description 3604 when the queue is empty). `Get…OutputBufferProperties` gives size, time and end of stream once the buffer is filled (3604 until then). `Submit…InputBuffer` takes a packet (3603 while the decoder cannot take more, the client retries after the submission-ready event). On the host, packets decode on the submitting thread; pictures go into released buffers in release order, up to 4 wait for one. The sync handles are the host's (16 bytes: magic, decoder, index, generation): `nn::gs::TryWaitNativeSync` answers them, and so do sync point events (`nn::syncpt::sdk`, whose library the graphics initialisation sets up, which the host replaces: `CreateSyncPointEvent` jumped through a null table). A sync point event holds a SystemEvent the host binds, linked into the client's MultiWait by the SDK's own `nn::os::InitializeMultiWaitHolder`, and is signalled when its buffer is filled. The decoder's submission-ready event lives in the decoder type and goes with the decoder: `FinalizeVp9Decoder` destroys it, as the SDK does. Kept, it stayed in the host's table of bound SystemEvents, so the next decoder made in the same memory, which the game had cleared, was not given an event, and `nn::os::ClearSystemEvent` / `TryWaitSystemEvent` aborted on the uninitialised one (Donkey Kong Bananza, about four minutes in, when its second movie starts: two `nn::diag` aborts with Result 0, from `main+0xe1a71c` and `main+0x18793a0`).
- **Check:** `make -C dm/host/tests GAME=<id> run` runs `t_codec_video` (AddressSanitizer and UBSan): the buffer queue and its results, sync handles and sync point events, NV12 / RGBA readback of a synthetic VP9 key frame, packets refused while 4 pictures wait, end of stream, flush, a pool finalized while its buffer is still registered, a decoder finalized and made again in the same cleared memory, a VP8 key frame, a 64×64 H.264 baseline key frame decoded by VideoToolbox (ffmpeg's libx264, SEI removed), an unregistered buffer and AV1's refused Initialize.
- **Found on:** [Donkey Kong Bananza](../../dm/games/040074A01BF12000/README.md): 101 guide movies (`Movie/*.webm`, VP9 960×540, no sound); its player reads the pictures as NV12 (`ReadDecoderOutputImageNv12`, output format 3).
- **Open:** AV1 (no decoder on the host: Initialize fails with a red line, so a client takes its error path instead of reaching the service), encrypted input, native image handles (the GPU route of decoded pictures), alias pools and the readback of part of a picture are not served (each prints a red line once). No game here plays VP8 or H.264 through this API yet: those paths are checked by the test only. Donkey Kong Bananza's player imports all four decoders; its movies are VP9.

### SDK 21's `nn::codec` entry points

- **Symptom:** a Switch 2 game on SDK 21 aborts when a movie starts: `game called nn::diag abort: Result 0, call site sdk+0x32f998`, the call site inside `nn::codec::InitializeVp9DecoderByTransferMemory` (Mario Kart World 1.8.0, sdk 21.4.0, when the player teleports on the map, about 2.5 minutes into a session); no `[codec]` line before it.
- **Cause:** SDK 21 renamed the calls that make things: the decoders' Initialize overloads became `Initialize…DecoderByTransferMemory` (a work buffer) and `…ByRemoteMemory` (none), each with an output mode; `MakeDecodeImagePreference` takes an `ImageTilingMode` and writes a 0x40-byte preference; `InitializeDecoderImagePool` lost its `CodecMode`; `Get…DecoderSubmissionReadyEvent` returns the event (the type's +8) instead of writing it out; the `Calculate…DecoderWorkBuffer` calls are gone and the decoder types are 0x260 bytes. The rest (Register, Acquire, Release, Submit, Finalize, the reads) kept their names. With only the 20.5 names taken over ([`nn::codec` video decoders taken over](#nncodec-video-decoders-taken-over)), the SDK's own Initialize ran, asked the decoder service the host does not serve, and the SDK aborted on its result (0x106c6f).
- **Fix:** `dm/host/hle_codec_video.c` takes the SDK 21 names over too and maps them onto the same host decoder (VP9, VP8, H.264; AV1 fails as before), pool and returned event; `InitializeDecoderAliasImagePool` fails with a red line (alias pools, the GPU route, are not served: before, the pool kept whatever was at its +0) and the HDR reads (`ReadDecoderOutputImageRgbaHdr`, `…HdrFloat`) clear their output with a red line. Arguments on the stack are taken as 64-bit slots, as the guest passes them under AAPCS64; Apple's arm64 ABI packs narrower ones, which made the existing H.264 Initialize with an output mode read its parameter sets from the wrong slot on the Mac (fixed with it).
- **Check:** `t_codec_video` (SDK 21 block): preference in a 0x40-byte slot, pool, `ByTransferMemory` and `ByRemoteMemory`, the returned event, a VP9 picture round trip, AV1's and the alias pool's refusals.
- **Found on:** [Mario Kart World](../../dm/games/0400C3F00006E000/README.md) 1.8.0, a user session on the phone (2026-11-03): the abort at a teleport on the map.
- **Open:** the teleport itself not yet replayed with the fix (the scripted runs do not reach it); HDR reads and alias pools.

### A movie ended by the host aborts the player

- **Symptom:** (Android, v0.2.0 candidate `android-rel-016`) Donkey Kong Bananza aborts when its second guide movie of a session starts: `[codec] movie bypass: signalling end-of-stream on decoder 1 (seq 2) at submit 4`, then `[codec] VP9 decoder 1: end of stream after 5 pictures` twice, then `game called nn::diag abort: Result 0, call site main+0xe1ae94` and `FATAL game aborted`, `CRASH sig=6`. The first movie of the session plays.
- **Cause:** a default-on "movie bypass" in `cv_dec_submit` (added 2026-11-07 in `a319e773`, with the Ocarina of Time work; not in v0.1.5) set the end-of-stream flag on the 5th packet of every decoder after the session's first (`seq >= 2`, so that opening movies end at once), and on every packet after that made another end-of-stream buffer with no picture. On the console the decoder reports an end of stream only for the packet the client flagged (the game's own end-of-stream packet is empty, sent when its `movie::Buffer` says the file is done: `main+0xe1a7c8`), once. Bananza's decoder wrapper (`main+0xe1ada0`, called through `main+0xe1ad8c`) lends each decoded picture to the movie's renderer from a list of at most 8 and, when a picture comes back, looks it up there and aborts (`nn::diag::detail::AbortImpl`, Result 0, at `main+0xe1ae90`; the logged call site is the return address after it) when it is not in the list. The renderer gives its pictures back after each step (`main+0x187b89c`, which also reads the end-of-stream flag of the last one and ends the clip) or before a seek or stop (`main+0x187b964`, after which `main+0x1878bf0` flushes the wrapper, `main+0xe1a580`, which takes every lent picture back). Ended twice in the middle of a file the player was still reading, the clip gave back a picture the wrapper no longer lent. The exact interleaving was read from the disassembly of build `e25c90c1…` only, not traced on the phone.
- **Fix** (`hle_codec_video.c`): no stream is ended by the host by default; every packet gives its pictures, and the end of stream comes only from the client's flag. The skip stays as an opt-in diagnostic (`DM_MOVIE_SKIP=all`, or `1` for the session's second decoder and later): it ends the stream once, on the packet it cut, and drops the packets the player still sends, with no picture and no second end of stream, until `Stop` / `Flush`. It is still not what the console does, and a player that checks its pictures can abort on it.
- **Check:** `t_codec_video`: a second decoder of the session takes 8 packets and gives 8 pictures and no end of stream; with `DM_MOVIE_SKIP=all` the 5th picture carries the only end of stream, the next packets give nothing, and a flush starts a new stream.
- **Found on:** [Donkey Kong Bananza](../../dm/games/040074A01BF12000/README.md) (update v458752, HONOR PNM-N49, Turnip, 77 s into a session); the bypass was added for [The Legend of Zelda: Ocarina of Time](../../dm/games/0400486024DEC000/README.md), whose 9,254-picture opening movie now plays in full (it can be skipped with `DM_MOVIE_SKIP=1`).

### Movie pictures late: decoding on the player's thread, AV1 on the CPU (Android)

- **Symptom:** (Android) a movie stutters while the game itself holds 60 fps (`[nvn] timing` frame p50 16.7 ms), worse as the phone warms up; the sound plays on. With `DM_CODEC_STATS=1` every 5 s of a stream logs `[codec] AV1 decoder N, 5.0 s: … packets decoded in p50 … (on the game's thread, dav1d); … pictures filled, the game took them every p50 … / max … ms (K gaps over 1.5x the median); the game found no picture M times; pictures waiting for a buffer …`: either many gaps with pictures waiting (the player held), or fewer than 300 pictures in 5 s and the game finding no picture hundreds of times (the decoder behind).
- **Cause:** two, one after the other. Packets decoded on the submitting thread, which is the movie player's: one slow decode (47 ms at the median, up to 234 ms on a phone at 2 GHz) held the player, which took none of the pictures already decoded meanwhile; its gaps reached 241-395 ms, each as long as the slowest decode before it. And AV1 went to dav1d on the CPU, which at 1920x1080 60 fps keeps up only while the CPU runs at full clocks: throttled, it gave 87-216 pictures in 5 s.
- **Fix:** each `nn::codec` decoder has a thread of its own (`hle_codec_video.c` `cv_worker`; `DM_CODEC_THREAD=0` decodes on the submitting thread as before): Submit copies the packet and returns, the thread decodes it and hands its pictures to released buffers; pictures waiting and packets not yet decoded count together against `CV_READY` / `CV_HOLD`, and the thread decodes a packet with the room left when it takes it (`CV_HOLD` less the pictures waiting) and raises the event only when room came back (Submit signalled for the packet already: a second signal per packet overran the count Mario Tennis Fever's player keeps); Stop / Flush and Finalize drop the queued packets and wait for a decode running (its pictures given up). AV1 on Android goes to the phone's hardware decoder through AMediaCodec `video/av01` (`hle_movie_av1.c`, `decode_mc`), configured from the stream's first sequence header (its av1C record as `csd-0`, as for VideoToolbox), NV12 output read through the format's stride, slice height and crop (`android/av_android.h`). Only a hardware decoder is taken: Android's software ones (`c2.android.*`, `OMX.google.*`) and a stream the decoder refuses stay on dav1d (`DM_AV1_DAV1D=1` keeps dav1d). MediaCodec gives a picture a few packets after its packet, so a picture carries its own packet's time (`mav1_set_time`, `mav1_picture.has_pts`) and the end of a stream drains the rest.
- **Check:** `t_codec_video` (the earlier blocks with `DM_CODEC_THREAD=0`; a new block on the decode thread: a picture after Submit returns, the refusal at `CV_HOLD` of pictures and packets together, a flush with packets queued, a finalize with packets queued); not yet run on a Mac for this change. On the phone, Ocarina of Time's four opening streams on `c2.qti.av1.decoder`: 300 pictures in every 5 s, 4.7-6.2 ms a packet, the game finding no picture 0-12 times a stream; the first two streams took 99.0 s for 5,947 pictures and 30.0 s for 1,800 (on time).
- **Found on:** [The Legend of Zelda: Ocarina of Time](../../dm/games/0400486024DEC000/README.md) on a Galaxy S25 (Snapdragon 8 Elite, Turnip): its 1920x1080 AV1 opening movies.
- **Open:** the long stream with the game's 3D scene behind it took 155.5 s for 9,254 pictures (1.3 s more than 60 fps): the player shows one picture a game frame and skips none, so frames the game itself misses there put the picture behind the sound; that is the game's own frame rate. A 10-bit stream on MediaCodec (P010) is not read: the host logs its colour format and gives no pictures. Each Stop / Flush closes the MediaCodec decoder and makes a new one at the next sequence header (`mav1_reset`) instead of `AMediaCodec_flush`; its cost has not been measured.

### H.264 pictures held back: one picture a packet, and a decoder keeping the whole DPB (Android)

<!-- PEANUTS begin (upstream-candidate): H.264 pictures without a packet of their own; the profile's avc_reorder -->
- **Symptom:** (Android) a 60 fps H.264 movie judders while the game holds 60 fps and the display shows every refresh: a screen recording finds a new picture only every 2-4 refreshes (24 a second). With `DM_MOVIE_TRACE=1` (the times from logcat) the player takes 2-4 pictures at once every 33-67 ms, 7-10 pictures behind the newest packet, and none is lost (`… packets in, … frames out` equal). A player that feeds one packet per picture and shows each on the frame it waits for can instead run the whole game at half speed around the video: Super Mario Sunshine's looping graffiti video ran its frame loop at 13.8 fps, the main thread in `TryWaitVideoReplaceTexture` (`main+0xc5b9c`).
- **Cause:** two, each hiding the other. `md_pump` handed out at most one picture a packet: MediaCodec gives none for a stream's first packets and then several at once, and that backlog stayed for the rest of the stream. And the stream's SPS has no VUI `bitstream_restriction`, so `max_num_reorder_frames` is the level's whole DPB (H.264 A.3.1, E.2.1: 6 pictures for 1600x900 at level 4.2): c2.qti.avc.decoder keeps that many before its first output (100 ms from packet to picture at the median). The player sends one P and three B pictures every 67 ms, just ahead of its playback, so the pictures came due or late and it showed the newest of each burst. MediaCodec's low latency, Android's software decoder (`c2.android.avc.decoder`), more input buffers and the GPU timestamp mode changed nothing.
- **Fix:** with no packet waiting, `md_pump` takes a picture the decoder already has for each free output slot, as the protocol's output event allows: nothing in it ties a picture to a packet (VideoToolbox's take keeps its reorder depth back, so on Apple this hands out nothing a packet's own take would not). The profile key `avc_reorder` (`0`, off, to `16`) gives MediaCodec the SPS with a `bitstream_restriction` whose `max_num_reorder_frames` is that bound (`av_android.h` `avc_sps_with_reorder`; an SPS with HRD parameters or its own restriction is left as it is). Too small a bound puts pictures out of order, so the bound is a profile value, set from the stream's measured reordering (the packets' times in decode order).
- **Check:** `t_android_av` (synthetic SPS pairs from an independent bit writer, libx264 SPS left alone, HRD, the limits); `t_movie_avc` `ahead` (pictures past the reorder depth leave with no packet waiting, none after end of stream; needs VideoToolbox, not yet run for this change). On the phone (AYN Thor, Turnip, display at 60 Hz), screen recordings of the title menu's camera ride, new pictures a second while it moves: 24 before, 25 with the bound alone, 31 with the pump change alone, 58.6 with both (Eden on the same phone: 58.4); packet to picture p50 100 → 37 ms; none of 1,700 pictures out of order. Super Mario Sunshine's graffiti video, game frames a second around it: 13.8 without the bound, 29.5 with `avc_reorder 3`.
- **Found on:** [Metroid Prime Remastered](../../dm/games/010012101468C000/README.md#movies): its title menu movie (1600x900, 60 fps, Main profile, level 4.2, one P then three B pictures); [Super Mario Sunshine](../../dm/games/010049900F546002/README.md): its 20 replacement movies all reorder by three pictures (`avc_reorder 3`, the graffiti's 512x576 video included), where the unlocked DPB ran the game at 13.8 fps and the bound at 29.5.
<!-- PEANUTS end -->

#### The host measures the bound

- **What:** the bound the profile key `avc_reorder` gave by hand, measured by the host for each H.264 stream on Android, so no game needs the key (retired). A stream qualifies when its SPS has pic_order_cnt_type 0, frame pictures only, no VUI `bitstream_restriction` and no HRD parameters, and its PPS belongs to that SPS (`av_android.h` `avc_rm_start`). Its first pictures are held in the host, as many as the level's DPB (`avc_level_dpb`: what c2.qti.avc.decoder keeps before its first output for such a stream anyway, so the first picture comes no later than before). Each one's PicOrderCnt is read from its first slice header (H.264 8.2.1.1), and its reorder depth is counted: the earlier pictures since the last IDR that follow it in output order, which is the definition of `max_num_reorder_frames` (E.2.1). The packets' times count the same way, and the larger count is used. Then the decoder is configured with the SPS carrying that bound (`avc_sps_with_bound`, `max_dec_frame_buffering` = reference frames + bound, within the DPB) and the held packets go in. A stream that ends inside the window is measured whole at its flush.
- **Left as before:** POC type 2 and Baseline (the low latency path, `avc_low_latency`), an SPS with its own bound or with HRD parameters, POC type 1, field pictures, an SPS or PPS that cannot be read, a slice header that cannot be read, a measured depth not below the DPB, and parameter sets that change while pictures are held. `DM_AVC_REORDER_AUTO=0` turns the measurement off.
- **Checked as it plays:** each picture after the window is counted again. One that goes past the bound logs `[RED] movie: AVC picture reordered by N, past the measured bound M`, and at the next IDR the decoder's pictures are drained and it is made again with the stream's own SPS. Pictures between the two may be out of order; that is the case the window did not see.
- **Not followed:** memory_management_control_operation 5 (a POC reset inside a stream); the packet times still count across it.
- **Log:** one line per stream, `[movie] AVC: reorder bound 1, measured over 6 pictures (POC 1, packet times 1; the level's DPB 6)`, or `[movie] AVC: reorder <what the decoder gets>: <why>`.
- **Check:** `t_android_av` (`t_reorder_measure`: SPS, PPS and slice headers from the test's own bit writer: which streams are measured, the level's DPB, I/P, one P then three B, a B pyramid, the packet times, pic_order_cnt_lsb wrapping, a second IDR, delta_pic_order_cnt_bottom, emulation prevention, what is not measured, the rewritten SPS read back); `t_android_mavc` (`movie_avc_android.c` on Linux against a stand-in MediaCodec: held pictures, the configured SPS, every picture out in presentation order, POC type 2, Baseline and an SPS with its own bound configured at their first packet with their own SPS, `DM_AVC_REORDER_AUTO=0`, a seek and new parameter sets while held, a deeper reorder after the window). On a phone: game run to follow.

### A packet refused while the decoder runs ahead of the player

- **Symptom:** `[RED] nn::codec VP9: a packet refused with 8 pictures waiting for a released buffer and 4 packets for the decode thread`, four times at a movie's start, with the movie playing.
- **Cause:** no fault by itself: the decoder ran ahead of a player that takes pictures at the movie's pace, and the full queue (`CV_HOLD`, pictures waiting and packets queued together) refused a packet with the protocol's busy result (description 3603). The SDK's movie library takes 3603 as busy, not as a failure (Super Mario Bros. Wonder's program 1, `subsdk0+0xfe00`: it becomes the library's own result `0x7a`; any other failure aborts). What does go wrong is a client that drops the refused packet (Mario Tennis Fever ignores the result): its pictures are lost, and the frames after it may decode corrupt until the next key frame. The old line could not tell the two apart.
- **Fix:** `hle_codec_video.c` `cv_dec_submit` logs the refusal as an ordinary `[codec] … ahead of the player` line (twice a run) and remembers the refused packet (its time and size); the next packet taken is checked against it, and only a different one gives `[RED] nn::codec VP9 decoder N: a refused packet (time …, … bytes) was not sent again; the client went on with another …`. Stop / Flush forget it.
- **The queue itself (2026-11-14):** pictures waiting and packets queued counted together against `CV_HOLD` (12), so 5 pictures and 7 packets refused every video packet, and the movie library's demuxer waited on the refused packet with the audio packets behind it in the file unread. Wonder's "playing while online" movie starved its `AudioOut` stream (`audio #1 … 1520 underruns` in 2,000 callbacks, about 1.2 blocks queued at a callback), and its player, which paces the pictures by the sound, stuttered. With the decode thread the packets now queue apart (`CV_QMAX` 64, the event down at `CV_QREADY` 56) and the thread decodes while the pictures have room (`CV_HOLD`), waiting for a release when they do not (`cv_worker`, woken by `drain_from`); without the thread (`DM_CODEC_THREAD=0`) the old count holds.
- **Check:** on the phone (Wonder's program 1, AYN Thor, Turnip, 2026-11-14): one `ahead of the player` line at the movie's start and no `[RED]` line, so its player sends the refused packet again. `t_codec_video` passes on the Mac (the decode-thread block: 12 pictures, then 64 packets, then a refusal). The movie's sound with the separate queue is not yet checked on the phone.
- **Found on:** [Super Mario Bros. Wonder - Nintendo Switch 2 Edition](../../dm/games/040015100B514001/README.md): a 960x540 VP9 movie early in the run (four one-picture pools).

### Green stripes at the top of a movie's first picture (Android, MediaCodec)

- **Symptom:** (Android) the first picture of every movie decoded by MediaCodec has green stripes along its top; the rest of the movie is right. The log has two `[movie] AV1 output:` lines at the start of each stream, the first with slice height 1088, the second with 1080, and `[movie] AV1 picture 1 of the stream: 3125760 bytes …` for 1920x1080.
- **Cause:** Qualcomm's AV1 decoder (`c2.qti.av1.decoder`) gives the first picture of a stream with its luma padded to 1088 rows and then only the picture's 540 chroma rows: 1920 × 1088 + 1920 × 540 = 3,125,760 bytes. `nx_yuv_bytes` counted chroma rows for the whole slice height (544), found the buffer short, and the copy fell back to a slice height of 1080, reading the chroma from the luma's zero padding: zero chroma is green, at the top of the picture. From the second picture on the decoder gives 1080 rows and the layout is right.
- **Fix:** `nx_yuv_bytes` counts the chroma rows the crop reads (`android/av_android.h`), not the slice height's, so the first picture keeps its slice height of 1088. The same layouts serve H.264 on MediaCodec (`movie_avc_android.c`). The first three pictures of a stream log their size, layout and the rows where the chroma would start under each slice height (`mc_keep`).
- **Check:** `dm/host/tests/t_android_av.c`: a picture padded to a slice height of 6 with only its own 2 chroma rows is taken at slice height 6 and its chroma read after the padding; one byte less is refused. On the phone: `needs 3125760` for the first picture, no stripes.
- **Found on:** [The Legend of Zelda: Ocarina of Time](../../dm/games/0400486024DEC000/README.md) on a Galaxy S25 (`c2.qti.av1.decoder`): the first picture of each opening movie.

### A hardware AV1 decoder that fails inside a stream (Android, MediaCodec)

- **Symptom:** (Android, reported on first plays of Ocarina of Time since v0.2.6; not reproduced here) the game stays at the movie right after the main menu: a black screen, the game at 60 fps, the movie never ends. In the log the stream's `[codec] AV1 decoder N: first picture …` line is missing, or the `DM_CODEC_STATS` lines show 0 pictures filled while packets go in; at most one `[RED] movie: … takes no input (first case)` or `… outputs colour format …, which the host cannot read`.
- **Cause:** `hle_movie_av1.c` read every negative result of `AMediaCodec_dequeueOutputBuffer` / `dequeueInputBuffer` as "no picture yet", so a decoder in its error state (or one whose resources were reclaimed) gave no picture for any later packet; an output colour format the host cannot read and a picture shorter than its format only logged a red line and dropped the picture. Nothing handed the stream to dav1d once it had started on MediaCodec, so the movie player waited for pictures that never came. Read from the code: on the test phone (SM8850, `c2.qti.av1.decoder`) the decoder never failed in eight first-play runs.
- **Fix:** `hle_movie_av1.c` `mc_fail`: an error code below -3 (`nx_mc_failed`), an unreadable output format, a short picture, no input buffer for a second, a unit larger than the input buffer, `queueInputBuffer` failing, or 32 packets in with no picture out (`MC_STALL`) hand the stream to dav1d. The packets since the stream's last key frame (the last unit with a sequence header; `android/av_android.h` `nx_mck`, up to 4,096 packets or 64 MiB) are decoded again on the CPU, the pictures MediaCodec had already given from them are dropped, the others wait behind the queued pictures with their own packets' times, and the stream stays on dav1d until `Stop` / `Flush`. The log says `[RED] movie: <decoder> failed at packet N of the stream (<why>, <code>): dav1d decodes the stream from its last key frame …`. A second failure in a session sends the session's later AV1 streams to dav1d from their start. `DM_AV1_MC_FAIL=<n>` (diagnostic) takes the decoder as failed at the n-th packet of each stream.
- **Check:** `dm/host/tests/t_android_av.c` (`t_mck`: the error codes, the packet list reset at a key frame, its cap, empty packets). On the phone (HONOR PNM-N49, SM8850, Ocarina of Time's new game, 2026-11-10): with `DM_AV1_MC_FAIL=200` on Qualcomm's driver and `DM_AV1_MC_FAIL=3` on Turnip v32, the title movie's stream and then the opening's fell back (`… 200 packets again, 197 of their pictures already given`, the second with `the session's later AV1 streams go to dav1d`), and the opening played on to its end of stream after 9,254 pictures, the Deku Tree scene after it; without the switch the hardware path played the opening to its end on both drivers, with no fall-back.
- **Found on:** [The Legend of Zelda: Ocarina of Time](../../dm/games/0400486024DEC000/README.md): its 1920x1080 AV1 opening movie, which a new game plays right after the main menu.
- **Open:** which phones' decoders fail, and how (no player log yet); a failure after more than 4,096 packets since a key frame resumes the pictures only at the next key frame. Seen beside it, with and without this change: the opening's end of stream came after 9,251, 9,252 or 9,253 of its 9,254 pictures in three of ten runs (11 pictures waiting for a buffer at most: the end-of-stream drain in `cv_decode` takes only up to `CV_HOLD` less those waiting, the rest stay in the decoder); the game went on.

## Movie players

### Unity's video planes and checking the movie path

- Unity's `Hidden/VideoDecode` samples luma as `.w` of an `R8` texture with the swizzle `(0, 0, 0, R)` (Unity's Alpha8) and chroma from an `RG8` texture at half size; both are CPU-written block-linear textures ([nvn-objects.md](nvn-objects.md)).
- **Check:** to check the movie path apart from the decoder, fill the frames with a gradient in `hle_movie.c`; it should appear on screen.
- **Found on:** [Fire Emblem Engage](../../dm/games/0100A6301214E000/README.md).
