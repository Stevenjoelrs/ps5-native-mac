# REVIEW_MEDIA — independent review of the media + savedata libraries

Scope (runtime master b5ccaf7): 205e2de SaveData, a0ca007 media layer (AudioToolbox/VideoToolbox, FFmpeg dlopen,
vendored LibAtrac9), 0cb0ec3 Ngs2, 2f654ba Ajm, b5ccaf7 AvPlayer (native MP4 demuxer). Branch `review-media`.

References: AnyPS5 (`anyps5-ref`), shadPS4 (savedata.cpp/.h, avplayer.h + error, ajm.h + error, ngs2.h + error),
Kyty (`KytyPS5/src/libs`: libSaveData.cpp, avPlayer.cpp), `nid.py`. Game code could not be checked in this review, so every "the title uses X" claim
below comes from the eboot import list, not from disassembly.

Severity: **H** = wrong behaviour on a path the title reaches or memory safety on title input; **M** = wrong ABI /
behaviour on a reachable but less likely path, or a host-safety issue; **L** = cosmetic, unreachable by this title,
or already failing loudly. H/M items are fixed, one commit each, each with a test.

## Fixed

| ID | Sev | Commit | Finding | Test |
|----|-----|--------|---------|------|
| D1 | H | 4d9eb66 | **MP4 demuxer: file-supplied sample counts drove allocations.** A constant-size `stsz` (`sizes.assign(n, c)`), `stz2` (`reserve(n)`) or a `trun` without per-sample fields could claim 2^32 samples in a few bytes: 16+ GB allocation (ASan OOM on an early fuzz input) or a 4-billion-iteration loop pushing samples. Movie files come from the title's own package, so this is robustness rather than attack surface, but a damaged or unusual file took the process down instead of failing `AddSource`. Now a played track holds at most 2^24 samples, a constant `stsz` must fit in the file (expanded after the sample entry is known, so `stsz` before `stsd` still works), `stz2` needs the bytes its count implies, `trun` samples are checked against the file as they are read, and runs of unplayed tracks are skipped. | `avplayer_mp4_demuxer_refuses_hostile_sample_counts` |
| S1 | M | c8adb34 | **`SceSaveDataMemoryData` was 24 bytes; the SDK struct is 64** (buf, bufSize, offset, `reserved[40]`; shadPS4 and Kyty agree). `sceSaveDataSetSaveDataMemory2` and `Get2` with `data_num > 1` read entry ≥ 1 at the wrong stride. The memory functions are not eboot imports. | `savedata_memory_set_reads_every_entry_of_an_array` |
| S2 | M | ca81f07 | **`SceSaveDataTitleId` was 12 bytes (`pad[2]`, inherited from AnyPS5); the SDK struct is 16** (`pad[6]`; shadPS4 and Kyty). This moved `SaveDataEvent::dir_name` from +32 to +28, made the event 100 bytes instead of 104, and copied 4 bytes short of the title id out of Backup/Delete/Search conditions. `static_assert`s added. | `savedata_backup_event_layout_and_nid` (raw offsets) |
| S3 | M | a9ca201 | **Guest title id used unchecked as a host path component.** `Delete` and `DirNameSearch` built `<savedata>/<user>/<title id>/…` from the condition's title id, so `..` reached outside the title's area and `Delete` then `remove_all`ed it on the host. Title ids are now letters and digits only, otherwise `SCE_SAVE_DATA_ERROR_PARAMETER`. Dir names were already restricted. | `savedata_title_id_cannot_leave_the_savedata_root` |
| S4 | L→fixed | de464b4 | **NID typo:** `sceSaveDataBackup` was exported as `Z1JA8-iJt3k`; the real NID is `z1JA8-iJt3k` (nid.py, shadPS4, Kyty). It is the only mismatch among the 119 NIDs checked across the five libraries. Backup is not an eboot import. | same test, calls through the `z1JA8-iJt3k` export |

Verification (private build copy, `ninja -j2`): ASan, full suite **278/278**. savedata 10/10 (7 before),
avplayer 8/8 (7 before), ajm 4/4, ngs2 8/8, media 3/3. TSan (`setarch -R`): avplayer, ngs2, ajm, media and savedata
are all green with **0 ThreadSanitizer warnings**. Demuxer mutation fuzz: a harness in `build/fuzz/fuzz.cpp`
(untracked) runs ASan + UBSan over 8,000 mutated inputs from the two fixture clips (bit flips, 0/FFFFFFFF words,
truncation, deletion, duplication). The first run hit D1; after the fix, all three seeds are clean.

## Open (not fixed: needs game code or a decision)

| ID | Sev | Finding |
|----|-----|---------|
| A1 | M (unresolved) | **AvPlayer stream type values disagree across references.** Port and AnyPS5: Video=1, Audio=0, TimedText=2. shadPS4: Video=0, Audio=1, TimedText=2. Kyty: Unknown=0, Video=1, Audio=2, TimedText=3. `sceAvPlayerGetStreamInfo` (d8FcbzfAdQw) is an eboot import, so if the title picks streams by type, the wrong mapping would enable audio as video. **Not changed**, because none of the three references can be taken as ground truth without the title's own code. Next step when the Mac is reachable: read the title's caller of d8FcbzfAdQw and the constant it compares `type` against. |
| A2 | L | **AvPlayer struct sizes vary across references.** `AvPlayerStreamInfo` is 32 bytes in the port and Kyty; shadPS4 adds `start_time` (40). `AvPlayerVideoEx` has a u32 framerate at +16 in the port and shadPS4; Kyty has `reserved[4]` there and a double framerate at +48. The port writes no more than the smaller layout, so a larger guest struct only misses fields. Resolve together with A1. |
| A3 | L | `PostInitData` puts `video_decoder_init` at +4 in the port and shadPS4, +8 in Kyty. Harmless, because only `demux_video_buffer_size` is read. |
| J1 | L (placeholder) | `sceAjmBatchJobGetStatistics` (eboot import) answers with zeroed statistics (result 0, engine usage 0). That is plausible for a host with no ACP, but it is a placeholder: tracked as P-AJM-STATS on tracker. |
| J2 | L | `sceAjmBatchJobSetResampleParametersEx` throws `std::runtime_error` for `ratio_change_per_sample != 0`. This fails loudly and is covered by the existing unsupported-paths policy (P-NGS2-THROWS covers the Ngs2 equivalents: looped ATRAC9 and multi-loop waveforms). |
| P1 | L | A guest event callback that calls `sceAvPlayerClose` on its own player would join the controller thread from itself (`std::system_error`). AnyPS5 and shadPS4 have the same shape, and the SDK forbids it. Noted only. |
| L1 | info | `regen_missing_imports.py` mapped `prx/libSceSaveData` to module `libSceSaveData`, but the title imports `libSceSaveData_native`, so the generated missing-import list listed 11 SaveData imports as missing although they are implemented. Fixed in the native repo (DIR_MODULE). Whether the **loader** binds `libSceSaveData_native` to our module by NID or by module name is outside this review; the loader team should confirm. |

## Checked and fine

- **NIDs:** 119 exported NIDs across SaveData, Ajm, Ngs2 and AvPlayer were checked against nid.py. Only S4 mismatched. All 11 SaveData_native, 20 Ajm, 15 Ngs2 and 22 AvPlayer eboot imports resolve to real implementations, including GetStreamInfo, GetVideoDataEx, InitEx and PostInit.
- **Error codes:** AvPlayer and Ajm values match shadPS4 `avplayer_error.h` / `ajm_error.h`. Ngs2 and SaveData codes were not compared value by value in this review.
- **Placeholders already tracked or failing loudly:** AvPlayer HLS goes through `NotImplemented` and aborts loudly. SaveData RDONLY is tracked as P-SAVEDATA-RDONLY. `DirNameSearchPs4` returning 0 hits and `TransferringMount` returning NOT_FOUND are deliberate (no PS4 saves on this host). Ngs2 throws are tracked as P-NGS2-THROWS.
- **VideoToolbox / CoreFoundation lifetimes** (`platform/macos/media_macos.cpp`): the CFNumber is released after `CFDictionarySetValue` retains it, and the attributes after `VTDecompressionSessionCreate`. The block buffer wraps the decoder's own copy with `kCFAllocatorNull`, and the decode is synchronous so the copy outlives it. The block is released after `CMSampleBufferCreateReady` retains it, and the sample buffer after `DecodeFrame`. The session is invalidated and then released before the format description. The frameworks are opened with `dlopen` from their absolute `/System/Library/Frameworks` paths, and a missing symbol leaves the decoder unavailable (`Err::Unsupported`) rather than crashing. One minor gap: `CFDictionaryCreateMutable` returning null is not checked.
- **FFmpeg dlopen fallback** (`platform/linux/media_linux.cpp`): it opens the versioned sonames `libavutil.so.59`, `libavcodec.so.61` and `libswscale.so.8` (FFmpeg 7.x, matching the vendored headers). Any missing library or symbol makes the backend unavailable, reported once and not crashing. This is the Linux CI path only; macOS uses AudioToolbox/VideoToolbox.
- **AvPlayer threads:** the controller and demuxer are GuestThreads, because they call guest replacements. The decoder threads are host `std::thread`s and touch only host state and pre-allocated buffers. All guest allocations happen in `Start`/`Stop` on guest threads. TSan is clean.
- **Ngs2:** one recursive mutex guards all system, rack and voice state, rendering is synchronous on the caller's thread, and TSan is clean.

## Files

- runtime (`review-media` → master): `prx/libSceAvPlayer/src/Mp4Demuxer.cpp`, `prx/common/include/SceTypes.hpp`,
  `prx/libSceSaveData/SaveData.cpp`, `prx/tests/test_avplayer.cpp`, `prx/tests/test_savedata.cpp`, this file.
  No new sources, so no `prx/tools/sources.sh` change.
- native repo: `tools/regen_missing_imports.py` (DIR_MODULE `libSceSaveData` → `libSceSaveData_native`), the regenerated
  the missing-import list and the tracker.
