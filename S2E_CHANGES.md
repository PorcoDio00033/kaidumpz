# KaiDump-s2e — Switch 2 Edition Changelog

Fork of [BlafKing/KaiDump](https://github.com/BlafKing/KaiDump) (`v1.1.1`)
focused on complete, reliable Nintendo Switch 2 Edition game card, eShop, and
`.nup` dumping.

## Version History

### v1.2.4 — Switch 2 23.0.1 NCM/ACD Fixes, Injected `subsdk` Stripper & LayeredFS Guard
- **Switch 2 23.0.1 `ns`/NCM metadata & Upgrade Pack support** (`source/catalog.c`, `source/content_access.c`, `source/program_select.c`):
  - Resolves `storageID=0` (`None`) entries returned by 23.0.1 `nsListApplicationContentMetaStatus` across `GameCard`/`SdCard`/`BuiltInUser` and supplements omitted `Patch`, `AddOnContent`, and `DataPatch` entries directly from NCM (`ncmContentMetaDatabaseListApplication` + `0400...800` / `GetPatchContentMetaId` probes).
  - Preserves live `NcmContentMetaKey` fields (including `install_type`) via `resolve_live_meta_key()`, handles `Compacted` (`0x04`) and Switch 2 platform/program upgrade supersession rules on game cards, and prefers higher platform / Switch 2 programs on equal-version ties in `find_program_status()`.
  - Added `nacp_collect_required_aoc_ids()` (`+0x3070`, `+0x33c0`, `+0x3448..+0x34d0`) to auto-preselect required AddOnContent / Switch 2 Edition Upgrade Packs on `SCREEN_DETAILS` (scanning root and `Acd_1..Acd_<count>` NACPs).
  - Added `/Acd_<N>/` control NACP + localized `icon_<Language>.dat` capture (`load_control_icon_from()` in `source/app.c`, `load_control_from_content()` in `source/content_access.c`), base-only Control NCA selection (`set_control_base_only()`), Patch-without-ACD fallthrough protection, and non-clobbering temporary `NsApplicationControlData` NS icon fallback in `source/catalog.c`.
- **Automatic ExeFS injected-`subsdk` stripper** (`source/program_select.c`, `source/nup.c`, `source/content_export.c`, `source/content_access.c`, `source/export.c`):
  - Strips kaiHEN's built-in `ldr:ro` process-registration stub (exact SHA-256 + structural LZ4-decompressed `NSO0` detector), any `/kaihen/subsdks*` plugins loaded from SD, and duplicate `subsdk0..subsdk9` slots across all 9 format/destination paths (NUP/TAR/Extracted × SD/FTP/USB), compacting remaining real `subsdk*` entries contiguously and unlinking stale tail `subsdk<N>` files on in-place Extracted-to-SD overwrites.
- **2-layer LayeredFS contamination guard** (`source/content_access.c`, `source/export.c`, `source/program_select.c`, `source/app.c`):
  - **Layer A**: Before dumping, `find_active_kaihen_overlay()` scans `sdmc:/kaihen/contents/<id>/` across the title's candidate IDs (selected game, base, update, runtime programs, DLCs, `& ~0xfff`, and `0100`/`0400` counterparts) for active overlays (`exefs.nsp`, `exefs.nsp.00`, `romfs.bin`, `romfs.bin.00`, `romfs.replace`, `exefs/main.npdm`, `romfs/`, `exefs/`) and refuses the dump until disabled or removed.
  - **Layer B**: In `open_title_exefs()`, `verify_exefs_npdm_program_id()` parses `/main.npdm` (`META` → `ACI0` `+0x10` `program_id`) via `npdm_parse_program_id()` and aborts with `KAIDUMP_ERROR_EXEFS_MISMATCH` on mismatch.
- **Automatic FAT32 multi-part split `.nup` export** (`source/nup.h`, `source/nup.c`, `source/export.c`):
  - Automatically falls back to `0xFFFF0000`-byte (4 GiB - 64 KiB) split parts (`<name>.nup.00`, `.nup.01`, ..., up to 100 parts) when a direct-to-SD `.nup` exceeds FAT32's single-file limit, while preserving single-file `.nup` output on exFAT and for archives `<= 4 GiB`.
  - Uses a single active `FILE *` handle and I/O buffer across part rollovers and prefix/metadata seeks (avoiding `setvbuf` aliasing and handle exhaustion), supports `All programs (2 NUPs)` SD exports, cleans stale single/split outputs on re-dump, removes all partial/0-byte split chunks on cancellation or error, and reports live part progress (`part X/Y`) and split completion status.
- **Switch 1, Switch 2, multi-program & upstream parity fixes** (`source/content_access.c`, `source/catalog.c`, `source/program_select.c`, `source/export.c`, `source/nup.h`, `source/nup.c`, `source/screens.c`, `source/main.c`):
  - **DLC DataPatch merging via running title**: Added `aoc:u` preparation + running-process `fsp-srv` add-on storage mounting (with 64 KiB prefix hash verification and clean session teardown on exit), and updated the DLC update result hint to direct users to hold **R** on the owning game.
  - **Uncompressed NACP title/icon fallback & GKC Base hint**: Falls back through `nsGetApplicationDesiredLanguage()`, `nacpGetLanguageEntry()`, and populated NACP language slots when a host lacks `set` access, and clarifies errors when `Base game` is selected on a stub/Game-Key Card.
  - **Multi-program SW1 & SW2 accuracy**: Fixed `preferred_nup_program_slot()` and `format_nup_program_suffix()` so homogeneous multi-program Switch 2 titles default to Program 0 and never collide on `[Switch2].nup` under `All programs`; unioned unmodified base programs for partial Patches across all multi-program titles; added `NupMount.title_id`/`title_id_set` so base-only fallbacks under unreadable index-0 Switch 2 updates stamp the real base `0100...` program ID; preserved `native_result` errors on index-0 native fallback; gated non-GameCard Patches with `patch_is_active_over_base()`; gated Switch 2 Edition Details labels on `is_switch2_edition_programs()`; fixed `open_title_exefs()` license retry continuation; and added Polish (`pl`) / Thai (`th`) NACP & icon language tags plus `ß` (`0x00DF`) ASCII folding.
- **Audit hardening & edge-case fixes** (`source/content_access.c`, `source/content_export.c`, `source/export.c`, `source/catalog.c`, `source/program_select.c`, `source/tar.c`, `source/mtp/mtp.c`, `source/virtual_tree.c`, `source/virtual_file.c`):
  - Prevented `mount_self_title_romfs()` from falling back to `program0` when an explicit `g_program_index_override` is missing in the selected meta.
  - Preserved `NcaExternalKeyNotFound` (`0x7d802`) errors in `open_title_exefs()` instead of clobbering them on storage fallback.
  - Gated base `exefs/` copy on `romfs_mounted` in `export_combined_program()`, verified base ExeFS availability in `probe_program_update()`, cleaned up 0-byte `.tar` files on early `tarWriteDirect()` failure, freed partial allocations on `mtp_init()` failure, guarded signed 64-bit seek overflow in virtual filesystems, clamped `ncmContentMetaDatabaseListContentInfo()` return counts, and added explicit `kept_count < 10` bounds in `filter_exefs_subsdks()`.
  - Tracked `g.meta_application_id` and zeroed stale `g.control_data` to prevent cross-title Control NACP/icon bleed, removed `fsFsClose()`/`fsStorageClose()` double-closes after failed mounts, and added `status_program_folders_with_base()` + `status_has_program_index()` for update-only `program1` Switch 2 Edition CNMTs.

### v1.2.3 — Automatic Switch 2 Edition Shared RomFS Merge (`program0` → `program1`) & Audit Hardening
- Added `switch2_edition_fallback_program()` in `source/program_select.c` (plus base-status fallback in `source/export.c` for update-only `program1` CNMTs) so `.nup` exports of a Switch 2 Edition's native Switch 2 program (`0400...`) automatically merge the companion Switch 1 program (`0100...`, preferring index `0`) while leaving Switch 1 dumps, Extracted/TAR exports, Switch 1 multi-game collections, and standalone Switch 2 titles untouched.
- Added `mount_fallback_program_romfs()` / `unmount_fallback_program_romfs()` in `source/content_access.c` to mount the companion program's RomFS under `"kdrom0"` alongside `"kdrom"` without clobbering `g_self_fs` or the active native program-index context, pinning Pass 1 base-only fallback across multi-pass / virtual MTP / FTP remounts (`fallback_pinned_base[]` in `source/export.c`) and surfacing clear missing/base-only warnings on `SCREEN_RESULT`.
- Fixed nested `TemporaryProgramIndexMap` re-registration in `source/content_access.c`.
- Added binary-search recursive `merge_directory()` and FAT32 `> 4 GiB` resize detection + 0-byte file cleanup in `source/nup.c`, and updated the Confirm-screen Switch 2 Edition notice in `source/screens.c`.

### v1.2.2 — Full S2E Control/Icons & ExeFS Completeness Guard
- Fixed `load_control_from_content()` in `source/content_access.c` to expand `storageID=0` (`None`) game card `Patch` and `Application` statuses across `GameCard`/`SdCard`/`BuiltInUser` (with `program0` fallback in `source/catalog.c`), ensuring Switch 2 `program1` `.nup` archives include the full `control.nacp` and localized icons.
- Added `inspect_exefs_root()` and automatic `open_code_filesystem()` retry (up to 6 retries with 50 ms pause, checking `fsDirGetEntryCount`, direct `subsdk0..subsdk9` probes, and a confirmed entry-count cache) in `source/content_access.c` to prevent intermittent Switch 2 game card ExeFS enumeration drops.

### v1.2.1 — Plain-ASCII Filenames & Selection Sync
- Added `ascii_fold()` in `source/catalog.c` so accented titles (such as `Café`) save under plain ASCII paths (`Cafe_ Example [0100000000000000]`) and remain visible across MTP, FTP, and host tools.
- Added `refresh_selected_programs()` so the `Program` picker always matches the actually checked choice (`Game` vs `Base game`), and clarified Details subtitles.

### v1.2.0 — Switch 2 Edition Multi-Program NUP Support
- Added `source/program_select.h` / `source/program_select.c` with Switch 2 native `program1` (`0400...`) default NUP selection and `All programs (2 NUPs)` dual-NUP SD export (`[Switch1].nup` + `[Switch2].nup`).
- Preserved `program1` ExeFS `exefs-index-map-keep` handling, added multi-program `CONTENT_BASE` export (`base_switch1/` + `base_switch2/`), full `program1` NUP metadata TLVs, and 64 KiB SHA-256 prefix verification for same-size DLC updates.
- Added 4-row `Output` screen with `Program` selector and Switch 2 Edition confirmation notice.

## Switch 2 Edition Compatibility Notes
- **Dual-program Switch 2 Edition game cards & eShop titles** (`program0` `0100...` + `program1` `0400...`) and **Switch 1 base + Switch 2 Edition Upgrade Pack titles**: launch KaiDump by holding **R** on the target game so both patched `program1` and patched `program0` RomFS mount via the running process session and merge into a self-contained `[Switch2].nup`.
- **Switch 1 multi-program collections, standalone Switch 2 titles, and Extracted/TAR exports**: unaffected (no RomFS merging).
