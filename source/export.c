#include "app_internal.h"

/* Archive preparation and SD, FTP, or USB export orchestration. */

/* Virtual archive sources ------------------------------------------------ */

typedef enum {
    MOUNT_PIN_UNDECIDED = 0,
    MOUNT_PIN_PATCHED,
    MOUNT_PIN_BASE_ONLY,
    MOUNT_PIN_ABSENT,
} MountVersionPin;

typedef struct {
    u32 source_id;
    u8 program_index;
    MountVersionPin primary_mode;
    MountVersionPin fallback_mode;
} MountPinEntry;

typedef struct {
    bool exefs_active;
    bool exefs_fsldr_active;
    bool romfs_active;
    bool romfs_device;
    bool romfs_combined_name;
    bool fallback_romfs_active;
    bool fallback_romfs_device;
    MountPinEntry pins[MAX_META_STATUS];
    size_t pin_count;
} NupMountContext;

static MountPinEntry *find_or_add_mount_pin(NupMountContext *context,
                                            u32 source_id,
                                            u8 program_index) {
    for (size_t i = 0; i < context->pin_count; ++i) {
        if (context->pins[i].source_id == source_id &&
            context->pins[i].program_index == program_index)
            return &context->pins[i];
    }
    if (context->pin_count >= MAX_META_STATUS) return NULL;
    MountPinEntry *entry = &context->pins[context->pin_count++];
    memset(entry, 0, sizeof(*entry));
    entry->source_id = source_id;
    entry->program_index = program_index;
    return entry;
}

static void log_nup_fallback_merge(void *user, uint64_t merged_files,
                                   uint64_t merged_bytes) {
    const NupInput *input = user;
    log_line("nup-fallback-romfs-merged id=%016llX program=%u fallback=%u files=%llu bytes=%llu",
             (unsigned long long)input->title_id, input->program_index,
             input->fallback_romfs_program_index,
             (unsigned long long)merged_files,
             (unsigned long long)merged_bytes);
}

static void log_nup_subsdk_skip(void *user, const char *name, uint64_t size,
                                const char *reason) {
    (void)user;
    log_line("exefs-skip-injected-subsdk name=%s size=%llu reason=%s",
             name ? name : "?", (unsigned long long)size,
             reason ? reason : "unknown");
}

static void unmount_nup_source(void *user) {
    NupMountContext *context = user;
    if (context->fallback_romfs_active) {
        unmount_fallback_program_romfs("kdrom0", context->fallback_romfs_device);
        context->fallback_romfs_active = false;
        context->fallback_romfs_device = false;
    }
    if (context->exefs_active) {
        fsdevUnmountDevice("kdnexe");
        context->exefs_active = false;
    }
    if (context->exefs_fsldr_active) {
        fsldrExit();
        context->exefs_fsldr_active = false;
        log_line("nup-exefs-fsldr-session-released");
    }
    if (context->romfs_active) {
        const char *name = context->romfs_combined_name ? "kdrom" : "kdnrom";
        unmount_title_romfs(name, context->romfs_device);
        context->romfs_active = false;
        context->romfs_combined_name = false;
    }
}

static void unmount_nup_exefs(NupMountContext *context) {
    if (context->exefs_active) {
        fsdevUnmountDevice("kdnexe");
        context->exefs_active = false;
    }
    if (context->exefs_fsldr_active) {
        fsldrExit();
        context->exefs_fsldr_active = false;
        log_line("nup-exefs-fsldr-session-released");
    }
}

static Result mount_nup_exefs_status(
    const NsApplicationContentMetaStatus *status,
    const NsApplicationContentMetaStatus *original_status,
    u64 program_id, NupMountContext *context, FsCodeInfo *code_info) {
    FsFileSystem filesystem = {0};
    Result result = open_title_exefs(
        &filesystem, program_id, status, original_status, code_info);
    if (R_SUCCEEDED(result)) {
        int device = fsdevMountDevice("kdnexe", filesystem);
        log_line("nup-exefs-mount device=%d", device);
        if (device >= 0) {
            context->exefs_active = true;
            context->exefs_fsldr_active = true;
            return 0;
        }
        fsldrExit();
        log_line("nup-exefs-fsldr-session-released-after-mount-failure");
        result = MAKERESULT(Module_Libnx, LibnxError_TooManyDevOpTabs);
    }
    return result;
}

static Result mount_nup_combined_exefs(
    const ContentChoice *choice, u8 program_index, bool force_base_only,
    bool allow_base_fallback, NupMountContext *context,
    bool *exefs_base_only, bool *patch_omits_program,
    FsCodeInfo *code_info) {
    *exefs_base_only = false;
    if (patch_omits_program) *patch_omits_program = false;
    Application *app = &g.applications[g.selected];
    s32 index = choice->update_index >= 0
        ? choice->update_index : choice->meta_index;
    const NsApplicationContentMetaStatus *original =
        index != choice->meta_index ? &g.meta[choice->meta_index] : NULL;
    if (original && program_index != PROGRAM_INDEX_AUTO &&
        !status_has_program_index(&g.meta[index], program_index)) {
        /* Patch CNMT does not override this program index (e.g. Switch 2
           Edition Patch carrying only program1 while program0 stays on base). */
        if (patch_omits_program) *patch_omits_program = true;
        return mount_nup_exefs_status(
            original, NULL, app->record.application_id, context, code_info);
    }
    if (force_base_only && original) {
        Result result = mount_nup_exefs_status(
            original, NULL, app->record.application_id, context, code_info);
        if (R_SUCCEEDED(result)) {
            g.exefs_base_only = true;
            *exefs_base_only = true;
        }
        return result;
    }
    Result result = mount_nup_exefs_status(
        &g.meta[index], original, app->record.application_id, context,
        code_info);
    if (R_FAILED(result) && original && allow_base_fallback &&
        !(R_MODULE(result) == Module_Libnx &&
          R_DESCRIPTION(result) == LibnxError_TooManyDevOpTabs)) {
        log_line("exefs-warning base-only: the update ExeFS could not be opened (0x%08x); using the base ExeFS",
                 result);
        result = mount_nup_exefs_status(
            original, NULL, app->record.application_id, context, code_info);
        if (R_SUCCEEDED(result)) {
            g.exefs_base_only = true;
            *exefs_base_only = true;
        }
    }
    return result;
}

static Result mount_nup_romfs_status(
    const NsApplicationContentMetaStatus *status, NupMountContext *context,
    const NsApplicationContentMetaStatus **merged_update) {
    *merged_update = NULL;
    bool addon = status->meta_type == NcmContentMetaType_AddOnContent ||
                 status->meta_type == NcmContentMetaType_DataPatch;
    u8 content_type = addon ? NcmContentType_Data : NcmContentType_Program;
    u32 proxy_type = addon ? FsFileSystemType_ContentData : 1;
    char path[FS_MAX_PATH] = {0};
    FsContentAttributes attributes = 0;
    Result result = resolve_installed_content(
        status, content_type, path, sizeof(path), &attributes);
    if (R_FAILED(result)) return result;

    FsStorage storage = {0};
    const NsApplicationContentMetaStatus *update = find_dlc_update(status);
    if (update) {
        result = open_patched_addon_storage(status, update, &storage);
        if (R_SUCCEEDED(result)) {
            Result mount_result = romfsMountFromStorage(storage, 0, "kdnrom");
            log_line("nup-romfs-mount-dlc-update id=%016llX version=%u result=0x%08x",
                     (unsigned long long)status->application_id,
                     update->version, mount_result);
            if (R_SUCCEEDED(mount_result)) {
                context->romfs_active = true;
                context->romfs_device = true;
                *merged_update = update;
                return 0;
            }
            /* Every mount of this source must give the same content (see
               open_patched_addon_storage), so do not switch versions.
               romfsMountFromStorage closes storage on mount failure. */
            return mount_result;
        }
        if (R_VALUE(result) !=
            R_VALUE(MAKERESULT(Module_Libnx, LibnxError_NotFound)))
            return result;
        log_line("dlc-update-warning not-included: the DLC update could not be merged; exporting the DLC without it");
        g.dlc_update_missing = true;
    }
    if (addon) {
        result = fsOpenDataStorageByDataId(
            &storage, status->application_id,
            (NcmStorageId)status->storageID);
        log_line("nup-romfs-open-data-id id=%016llX result=0x%08x",
                 (unsigned long long)status->application_id, result);
    } else {
        result = MAKERESULT(Module_Libnx, LibnxError_NotFound);
    }
    if (R_FAILED(result))
        result = open_data_storage_by_path(
            &storage, path, attributes, proxy_type);
    log_line("nup-romfs-open-storage id=%016llX type=%u result=0x%08x",
             (unsigned long long)status->application_id,
             status->meta_type, result);
    if (R_SUCCEEDED(result)) {
        Result mount_result = romfsMountFromStorage(storage, 0, "kdnrom");
        log_line("nup-romfs-mount-storage id=%016llX result=0x%08x",
                 (unsigned long long)status->application_id, mount_result);
        if (R_SUCCEEDED(mount_result)) {
            context->romfs_active = true;
            context->romfs_device = true;
            return 0;
        }
        /* romfsMountFromStorage closes storage on mount failure. */
        result = mount_result;
    }

    const Result storage_failure = result;
    FsFileSystem filesystem = {0};
    result = fsOpenFileSystemWithId(
        &filesystem, status->application_id,
        (FsFileSystemType)proxy_type, path, attributes);
    log_line("nup-romfs-open-filesystem id=%016llX type=%u result=0x%08x",
             (unsigned long long)status->application_id,
             status->meta_type, result);
    if (R_SUCCEEDED(result)) {
        int device = fsdevMountDevice("kdnrom", filesystem);
        log_line("nup-romfs-mount-filesystem device=%d", device);
        if (device >= 0) {
            context->romfs_active = true;
            context->romfs_device = false;
            return 0;
        }
        result = MAKERESULT(Module_Libnx, LibnxError_TooManyDevOpTabs);
    }
    return prefer_romfs_failure(storage_failure, result);
}

/* Application metadata, built once per export and program: NUP meta TLVs,
   and the control.nacp / icon files of extracted and TAR output. The "full"
   variant (1) reads the active Control NCA (Patch when present) and emits
   display version; the base-only variant (0) reads the base Application
   Control NCA and still emits NUP_TLV_NACP while omitting display version so
   a base dump keeps its real NACP without claiming the update's version.
   Switch 2 Editions have a control per program, hence one cache per index. */
#define META_PROGRAMS 8
static uint8_t *g_nup_meta[2][META_PROGRAMS];
static size_t g_nup_meta_size[2][META_PROGRAMS];
static AppControlFiles g_app_files[2][META_PROGRAMS];
static bool g_nup_meta_built[2][META_PROGRAMS];

static void free_nup_meta(void) {
    for (int i = 0; i < 2; ++i) {
        for (int p = 0; p < META_PROGRAMS; ++p) {
            free(g_nup_meta[i][p]);
            g_nup_meta[i][p] = NULL;
            g_nup_meta_size[i][p] = 0;
            free_app_control_files(&g_app_files[i][p]);
            g_nup_meta_built[i][p] = false;
        }
    }
}

typedef struct {
    const uint8_t *meta;
    size_t meta_size;
    const AppControlFiles *files;
} AppMeta;

static bool select_app_meta(const ContentChoice *choice, bool base_only,
                            u8 program_index, AppMeta *out) {
    memset(out, 0, sizeof(*out));
    if (choice->kind != CONTENT_GAME && choice->kind != CONTENT_BASE)
        return false;
    if (program_index == PROGRAM_INDEX_AUTO) program_index = 0;
    if (program_index >= META_PROGRAMS) return false;
    const NsApplicationContentMetaStatus *base_status =
        find_program_status(NcmContentMetaType_Application);
    const NsApplicationContentMetaStatus *patch_status =
        find_program_status(NcmContentMetaType_Patch);
    const bool patch_active =
        patch_is_active_over_base(base_status, patch_status);
    const int full = !patch_active ||
                     (choice->kind == CONTENT_GAME && !base_only);
    if (!g_nup_meta_built[full][program_index]) {
        g_nup_meta_built[full][program_index] = true;
        build_nup_app_meta(full, program_index,
                           &g_nup_meta[full][program_index],
                           &g_nup_meta_size[full][program_index],
                           &g_app_files[full][program_index]);
    }
    out->meta = g_nup_meta[full][program_index];
    out->meta_size = g_nup_meta_size[full][program_index];
    out->files = &g_app_files[full][program_index];
    return true;
}

static void attach_nup_meta(const NupInput *input, const ContentChoice *choice,
                            bool base_only, NupMount *mount) {
    /* A NUP carries one base program (program 0 or Switch 2 program 1): attach
       the chosen program's own control metadata TLVs. Extracted and TAR output
       get the files of each program's own control instead of meta TLVs. */
    AppMeta app = {0};
    if (!select_app_meta(choice, base_only, input->program_index, &app))
        return;
    if (g.output_format == OUTPUT_NUP) {
        mount->meta = app.meta;
        mount->meta_size = app.meta_size;
    } else {
        mount->control_files = app.files->files;
        mount->control_file_count = app.files->count;
    }
}

/* Extracted to SD: writes the files that exist only in the export tree
   (control.nacp, icons, README.txt) next to the copied game files. */
static void write_tree_memory_files(const char *root, NupArchive *tree) {
    size_t written = 0;
    size_t failed = 0;
    const char *relative = NULL;
    const uint8_t *data = NULL;
    uint32_t size = 0;
    for (size_t i = 0;
         nupTreeMemoryFile(tree, i, &relative, &data, &size); ++i) {
        char path[640];
        const int length = snprintf(path, sizeof(path), "%s/%s", root,
                                    relative);
        FILE *file = NULL;
        bool ok = length > 0 && (size_t)length < sizeof(path);
        if (ok) {
            char parent[640];
            snprintf(parent, sizeof(parent), "%s", path);
            char *slash = strrchr(parent, '/');
            if (slash) *slash = 0;
            ok = ensure_directory(parent) == 0;
        }
        if (ok) file = fopen(path, "wb");
        ok = file && fwrite(data, 1, size, file) == size;
        if (file && fclose(file) != 0) ok = false;
        if (ok) {
            g.copied_bytes += size;
            ++g.copied_files;
            ++written;
        } else {
            ++failed;
            log_line("tree-memory-file-failed path=%s errno=%d", relative,
                     errno);
        }
    }
    log_line("tree-memory-files root=%s written=%zu failed=%zu", root,
             written, failed);
}

static u64 resolve_base_program_title_id(
    const NsApplicationContentMetaStatus *base_status, u8 program_index) {
    GameProgramList base_programs = {0};
    load_status_programs(base_status, &base_programs);
    if (program_index != PROGRAM_INDEX_AUTO) {
        for (int i = 0; i < base_programs.count; ++i) {
            if (base_programs.indices[i] == program_index &&
                base_programs.runtime_ids[i])
                return base_programs.runtime_ids[i];
        }
    }
    for (int i = 0; i < base_programs.count; ++i) {
        if (base_programs.indices[i] == 0 && base_programs.runtime_ids[i])
            return base_programs.runtime_ids[i];
    }
    if (base_programs.count > 0 && base_programs.runtime_ids[0])
        return base_programs.runtime_ids[0];
    return base_status->application_id;
}

/* Set when the failing choice is the standalone game-card Base game. */
static bool g_failed_choice_is_base;

static Result mount_nup_source(const NupInput *input, NupMount *mount,
                               void *user) {
    NupMountContext *context = user;
    unmount_nup_source(context);
    if (input->source_id >= (u32)g.choice_count)
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    MountPinEntry *pin = find_or_add_mount_pin(
        context, input->source_id, input->program_index);
    if (!pin) return MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
    ContentChoice *choice = &g.choices[input->source_id];
    NsApplicationContentMetaStatus *status = &g.meta[choice->meta_index];
    Result result = 0;
    bool base_only = false;
    FsCodeInfo captured_code_info = {0};

    if (choice->kind == CONTENT_GAME) {
        const bool pinned_base = pin->primary_mode == MOUNT_PIN_BASE_ONLY;
        const bool pinned_patched = pin->primary_mode == MOUNT_PIN_PATCHED;
        set_program_index_override(
            input->program_index == PROGRAM_INDEX_AUTO
                ? -1 : input->program_index);
        bool exefs_base_only = false;
        bool patch_omits_program = false;
        result = mount_nup_combined_exefs(choice, input->program_index,
                                          pinned_base, !pinned_patched,
                                          context, &exefs_base_only,
                                          &patch_omits_program,
                                          &captured_code_info);
        if (R_FAILED(result) && pinned_patched) {
            log_line("nup-primary-exefs-remount-failed choice=%u program=%u result=0x%08x",
                     input->source_id, input->program_index, result);
        }
        if (R_SUCCEEDED(result)) {
            const bool was_base_only = g.romfs_base_only;
            g.romfs_base_only = false;
            bool romfs_device = false;
            const u64 application_id =
                g.applications[g.selected].record.application_id;
            if (patch_omits_program) {
                result = mount_base_title_romfs(application_id,
                                                &romfs_device);
                base_only = true;
            } else if (exefs_base_only || pinned_base) {
                if (exefs_base_only && !pinned_base) {
                    /* The update's RomFS would not match the base ExeFS. */
                    log_line("romfs-warning base-only: the update ExeFS is unavailable; using the base RomFS to match");
                }
                result = mount_base_title_romfs(application_id,
                                                &romfs_device);
                if (choice->update_index >= 0) g.romfs_base_only = true;
                base_only = true;
            } else {
                result = mount_title_romfs(application_id, &romfs_device);
            }
            const bool romfs_base_only =
                !patch_omits_program && choice->update_index >= 0 &&
                g.romfs_base_only;
            g.romfs_base_only = was_base_only || romfs_base_only;
            if (R_SUCCEEDED(result)) {
                context->romfs_active = true;
                context->romfs_device = romfs_device;
                context->romfs_combined_name = true;
                snprintf(mount->romfs, sizeof(mount->romfs), "kdrom:/");
            }
            if (R_SUCCEEDED(result) && romfs_base_only && !exefs_base_only &&
                !pinned_base && choice->update_index >= 0) {
                if (pinned_patched) {
                    log_line("nup-primary-romfs-version-drift choice=%u program=%u: pinned patched but mount degraded to base-only",
                             input->source_id, input->program_index);
                    result = MAKERESULT(Module_Libnx, LibnxError_IoError);
                } else {
                    /* Base RomFS with the update's ExeFS would be a mismatched
                       game, so export the base version consistently. */
                    log_line("exefs-warning base-only: the update RomFS is unavailable; using the base ExeFS to match");
                    unmount_nup_exefs(context);
                    result = mount_nup_exefs_status(
                        &g.meta[choice->meta_index], NULL,
                        g.applications[g.selected].record.application_id,
                        context, &captured_code_info);
                    if (R_SUCCEEDED(result)) g.exefs_base_only = true;
                    base_only = true;
                }
            }
        }
        set_program_index_override(-1);
        if (R_SUCCEEDED(result) && pin->primary_mode == MOUNT_PIN_UNDECIDED) {
            pin->primary_mode = (base_only || choice->update_index < 0)
                ? MOUNT_PIN_BASE_ONLY : MOUNT_PIN_PATCHED;
        }
    } else {
        const bool is_base = choice->kind == CONTENT_BASE;
        const bool base_extra_program =
            is_base && input->program_index != PROGRAM_INDEX_AUTO &&
            input->program_index > 0;
        if (is_base) {
            set_program_index_override(
                input->program_index == PROGRAM_INDEX_AUTO
                    ? -1 : input->program_index);
            result = mount_nup_exefs_status(
                status, NULL,
                g.applications[g.selected].record.application_id, context,
                &captured_code_info);
        }
        const NsApplicationContentMetaStatus *merged_update = NULL;
        if (R_SUCCEEDED(result)) {
            if (base_extra_program) {
                bool romfs_device = false;
                result = mount_base_program_romfs(
                    g.applications[g.selected].record.application_id,
                    status, &romfs_device);
                if (R_SUCCEEDED(result)) {
                    context->romfs_active = true;
                    context->romfs_device = romfs_device;
                    context->romfs_combined_name = true;
                    snprintf(mount->romfs, sizeof(mount->romfs), "kdrom:/");
                }
            } else {
                result = mount_nup_romfs_status(status, context, &merged_update);
                if (R_SUCCEEDED(result))
                    snprintf(mount->romfs, sizeof(mount->romfs), "kdnrom:/");
            }
        }
        if (is_base) set_program_index_override(-1);
        if (R_SUCCEEDED(result) && merged_update) {
            /* The package is the DLC as updated. */
            mount->version = merged_update->version;
            mount->version_set = true;
        }
    }
    /* A Switch 2 Edition program whose RomFS is self-contained must not
       get the companion Switch 1 RomFS merged in. Probe both routes here,
       after the primary RomFS is mounted; probe_program_standalone logs
       both results and only skips on agreement. */
    bool standalone_skip = false;
    if (R_SUCCEEDED(result) && input->has_fallback_romfs &&
        context->romfs_active && pin->fallback_mode != MOUNT_PIN_ABSENT) {
        /* The probe must evaluate the meta the primary RomFS actually
           mounted: a base-only primary (pinned, degraded, or a Base
           choice) mounted the base program, not the Patch. The fallback
           pin below only governs the companion mount, not the primary. */
        const bool primary_base_only =
            base_only || choice->kind == CONTENT_BASE;
        standalone_skip = probe_program_standalone(
            g.applications[g.selected].record.application_id,
            input->title_id, input->program_index, primary_base_only);
    }
    if (!standalone_skip && R_SUCCEEDED(result) && input->has_fallback_romfs &&
        context->romfs_active && pin->fallback_mode != MOUNT_PIN_ABSENT) {
        bool fallback_device = false;
        bool fallback_used_base = false;
        const bool fallback_pinned_patched =
            pin->fallback_mode == MOUNT_PIN_PATCHED;
        const bool fallback_pinned_base =
            pin->fallback_mode == MOUNT_PIN_BASE_ONLY;
        const bool fallback_base_only =
            base_only || choice->kind == CONTENT_BASE || fallback_pinned_base;
        if (fallback_pinned_patched && fallback_base_only) {
            log_line("nup-fallback-romfs-version-drift program=%u: pinned patched but base-only requested",
                     input->fallback_romfs_program_index);
            result = MAKERESULT(Module_Libnx, LibnxError_IoError);
        } else {
            Result fallback_result = mount_fallback_program_romfs(
                g.applications[g.selected].record.application_id,
                input->fallback_romfs_program_index, fallback_base_only,
                "kdrom0", &fallback_device, &fallback_used_base);
            if (R_SUCCEEDED(fallback_result)) {
                context->fallback_romfs_active = true;
                context->fallback_romfs_device = fallback_device;
                if (fallback_pinned_patched && fallback_used_base) {
                    log_line("nup-fallback-romfs-version-drift program=%u: pinned patched but mount degraded to base-only",
                             input->fallback_romfs_program_index);
                    result = MAKERESULT(Module_Libnx, LibnxError_IoError);
                } else {
                    if (pin->fallback_mode == MOUNT_PIN_UNDECIDED) {
                        pin->fallback_mode =
                            (fallback_base_only || fallback_used_base)
                                ? MOUNT_PIN_BASE_ONLY : MOUNT_PIN_PATCHED;
                    }
                    if (fallback_used_base) g.fallback_romfs_base_only = true;
                    snprintf(mount->fallback_romfs,
                             sizeof(mount->fallback_romfs), "kdrom0:/");
                    mount->report_fallback_merge = log_nup_fallback_merge;
                    mount->report_fallback_merge_user = (void *)input;
                    log_line("nup-fallback-romfs-mounted program=%u base-only=%u used-base=%u mode=%u device=kdrom0:/",
                             input->fallback_romfs_program_index,
                             (unsigned)fallback_base_only,
                             (unsigned)fallback_used_base,
                             (unsigned)pin->fallback_mode);
                }
            } else if (pin->fallback_mode != MOUNT_PIN_UNDECIDED) {
                log_line("nup-fallback-romfs-remount-failed program=%u base-only=%u mode=%u result=0x%08x",
                         input->fallback_romfs_program_index,
                         (unsigned)fallback_base_only,
                         (unsigned)pin->fallback_mode, fallback_result);
                result = fallback_result;
            } else {
                pin->fallback_mode = MOUNT_PIN_ABSENT;
                g.fallback_romfs_missing = true;
                log_line("nup-fallback-romfs-warning program=%u base-only=%u result=0x%08x: shared Switch 1 RomFS could not be mounted; continuing with Switch 2 RomFS only",
                         input->fallback_romfs_program_index,
                         (unsigned)fallback_base_only, fallback_result);
            }
        }
    }
    if (R_SUCCEEDED(result) && captured_code_info.is_signed) {
        mount->code_info = captured_code_info;
        mount->code_info_signed = true;
        log_line("nup-codeinfo-captured choice=%u kind=%u program=%u mode=%s size=%zu",
                 input->source_id, choice->kind, input->program_index,
                 g.output_format == OUTPUT_NUP ? "nup"
                     : g.output_format == OUTPUT_TAR ? "tar" : "extracted",
                 sizeof(captured_code_info));
    } else if (R_SUCCEEDED(result) && context->exefs_active) {
        /* An ExeFS was mounted but its open was unsigned: no codeinfo TLV
           or tree sidecar will be emitted for this package. */
        log_line("nup-codeinfo-omitted choice=%u kind=%u program=%u mode=%s reason=unsigned",
                 input->source_id, choice->kind, input->program_index,
                 g.output_format == OUTPUT_NUP ? "nup"
                     : g.output_format == OUTPUT_TAR ? "tar" : "extracted");
    }
    if (R_SUCCEEDED(result) && context->exefs_active) {
        snprintf(mount->exefs, sizeof(mount->exefs), "kdnexe:/");
        mount->exefs_subsdk_plugins = &g.kaihen_subsdks;
        mount->report_subsdk_skip = log_nup_subsdk_skip;
        mount->report_subsdk_skip_user = NULL;
    }
    if (R_SUCCEEDED(result)) attach_nup_meta(input, choice, base_only, mount);
    if (R_SUCCEEDED(result) && base_only && choice->update_index >= 0) {
        /* The package holds the base game, not the update's version or
           (for Switch 1 titles with an index-0 Switch 2 update) program ID. */
        const NsApplicationContentMetaStatus *base_status =
            &g.meta[choice->meta_index];
        mount->version = base_status->version;
        mount->version_set = true;
        mount->title_id = resolve_base_program_title_id(
            base_status, input->program_index);
        mount->title_id_set = true;
    }
    if (R_FAILED(result)) {
        if (choice->kind == CONTENT_BASE) g_failed_choice_is_base = true;
        unmount_nup_source(context);
    }
    log_line("nup-source-mount choice=%u kind=%u id=%016llX result=0x%08x exefs=%s romfs=%s fallback=%s",
             input->source_id, choice->kind,
             (unsigned long long)(mount->title_id_set
                                      ? mount->title_id : input->title_id),
             result,
             mount->exefs[0] ? mount->exefs : "-",
             mount->romfs[0] ? mount->romfs : "-",
             mount->fallback_romfs[0] ? mount->fallback_romfs : "-");
    return result;
}

typedef struct {
    PadState *pad;
    const char *message;
    const NupWriteInfo *write_info;
} NupUiContext;

/* Set when an FTP server itself fails (start-up or socket error), as
   opposed to the dump being prepared. */
static bool g_ftp_server_failed;

/* Per-export tracking for SD NUP split output and cleanup status. */
static bool g_nup_split_used;
static uint32_t g_nup_split_parts;
static bool g_nup_multi_export;
static uint32_t g_nup_completed_files;
static bool g_nup_last_cleaned_up;

/* Shared progress callbacks --------------------------------------------- */

static bool nup_cancelled(void *user) {
    NupUiContext *context = user;
    if (context->write_info && context->write_info->split &&
        context->write_info->total_parts > 1 && g.progress_total_bytes) {
        char detail[192];
        snprintf(detail, sizeof(detail), "%s (part %u/%u)",
                 context->message,
                 context->write_info->active_part + 1,
                 context->write_info->total_parts);
        progress_tick(detail);
    } else {
        progress_tick(g.progress_total_bytes ? context->message : NULL);
    }
    return dump_cancelled(context->pad);
}

/* A B press is reported once (edge-triggered), so remember it: every later
   check in the same server session must also see the server as stopped. */
static bool g_ftp_stop_requested;

static bool ftp_stopped(void *user) {
    if (!g_ftp_stop_requested)
        g_ftp_stop_requested = dump_cancelled((PadState *)user);
    return g_ftp_stop_requested;
}

/* Extracted-file FTP counts files sent; archive FTP keeps the archive's
   own file count for the result screen. */
static bool g_ftp_counts_files;

static void ftp_status(void *user, const char *status, uint64_t transferred,
                       uint64_t files) {
    (void)user;
    if (status) {
        log_line("ftp-status message=%s transferred=%llu files=%llu", status,
                 (unsigned long long)transferred, (unsigned long long)files);
        if (!strncmp(status, "ftp://", 6))
            snprintf(g.ftp_address, sizeof(g.ftp_address), "%s", status);
        else
            snprintf(g.status, sizeof(g.status), "%s", status);
    }
    g.copied_bytes = transferred;
    if (g_ftp_counts_files) g.copied_files = files;
    g.screen = SCREEN_FTP;
    draw_ftp();
}

static size_t build_nup_inputs_filtered(NupInput *inputs, size_t capacity,
                                        u8 forced_program_index,
                                        bool include_dlc) {
    Application *app = &g.applications[g.selected];
    /* NUP SPEC §3.1.2 allows one base package per container. Game already
       contains the base, so a NUP skips a separately selected Base game;
       extracted and TAR output keep both in game/ and base/. */
    bool game_selected = false;
    for (s32 i = 0; i < g.choice_count; ++i)
        if (g.choices[i].selected && g.choices[i].kind == CONTENT_GAME)
            game_selected = true;
    size_t count = 0;
    for (s32 i = 0; i < g.choice_count && count < capacity; ++i) {
        ContentChoice *choice = &g.choices[i];
        if (!choice->selected) continue;
        if (choice->kind == CONTENT_DLC && !include_dlc) continue;
        if (choice->kind == CONTENT_BASE && game_selected &&
            g.output_format == OUTPUT_NUP) {
            log_line("nup-input-skip-base reason=game-selected");
            continue;
        }
        NsApplicationContentMetaStatus *meta = &g.meta[choice->meta_index];
        NupInput *input = &inputs[count];
        memset(input, 0, sizeof(*input));
        input->source_id = (u32)i;
        input->program_index = PROGRAM_INDEX_AUTO;
        if (choice->kind == CONTENT_GAME || choice->kind == CONTENT_BASE) {
            const bool is_game = choice->kind == CONTENT_GAME;
            const NsApplicationContentMetaStatus *program_status =
                is_game && choice->update_index >= 0
                    ? &g.meta[choice->update_index] : meta;
            const u64 default_title_id = is_game
                ? app->record.application_id : meta->application_id;
            const u32 version = program_status->version;
            const u8 default_layout = is_game
                ? NUP_LAYOUT_GAME : NUP_LAYOUT_BASE;

            if (g.output_format == OUTPUT_NUP) {
                GameProgramList programs;
                load_status_programs_with_base(
                    program_status,
                    is_game && choice->update_index >= 0 &&
                        choice->update_index != choice->meta_index
                        ? meta : NULL,
                    &programs);
                ProgramPlanInput planned[MAX_GAME_PROGRAMS];
                u8 chosen_program = PROGRAM_INDEX_AUTO;
                size_t planned_count = plan_program_inputs(
                    planned, MAX_GAME_PROGRAMS, (u32)i, default_title_id,
                    version, NUP_KIND_BASE, default_layout,
                    NUP_LAYOUT_GAME_PROGRAM, true, &programs,
                    forced_program_index, &chosen_program);
                if ((programs.count > 1 ||
                     (planned_count && planned[0].has_fallback_romfs)) &&
                    planned_count) {
                    log_line("nup-input-select-program kind=%s index=%u title=%016llX count=%d fallback=%d",
                             is_game ? "game" : "base", chosen_program,
                             (unsigned long long)planned[0].title_id,
                             programs.count,
                             planned[0].has_fallback_romfs
                                 ? (int)planned[0].fallback_romfs_program_index
                                 : -1);
                }
                for (size_t p = 0; p < planned_count && count < capacity; ++p) {
                    NupInput *slot = &inputs[count++];
                    memset(slot, 0, sizeof(*slot));
                    slot->title_id = planned[p].title_id;
                    slot->version = planned[p].version;
                    slot->source_id = planned[p].source_id;
                    slot->kind = planned[p].kind;
                    slot->layout = planned[p].layout;
                    slot->program_index = planned[p].program_index;
                    slot->has_fallback_romfs = planned[p].has_fallback_romfs;
                    slot->fallback_romfs_program_index =
                        planned[p].fallback_romfs_program_index;
                }
                continue;
            }

            /* Extracted and TAR output: one input per program, each in its own
               folder (game_switch1/ + game_switch2/ or base_switch1/ +
               base_switch2/ for Switch 2 Editions). */
            input->title_id = default_title_id;
            input->version = version;
            input->kind = NUP_KIND_BASE;
            input->layout = default_layout;

            u8 programs[MAX_GAME_PROGRAMS] = {0};
            char folders[MAX_GAME_PROGRAMS][GAME_FOLDER_SIZE] = {{0}};
            s32 program_count = status_program_folders_with_base(
                program_status, is_game && choice->update_index >= 0 ? meta : NULL,
                is_game ? "game" : "base",
                programs, folders, MAX_GAME_PROGRAMS);
            if (program_count > 1) {
                const NupInput base_input = *input;
                for (s32 p = 0; p < program_count && count < capacity; ++p) {
                    inputs[count] = base_input;
                    inputs[count].program_index = programs[p];
                    inputs[count].layout = NUP_LAYOUT_FOLDER;
                    memcpy(inputs[count].folder, folders[p],
                           sizeof(inputs[count].folder));
                    inputs[count].folder[sizeof(inputs[count].folder) - 1] = 0;
                    ++count;
                }
                continue;
            }
        } else {
            input->title_id = meta->application_id;
            input->version = meta->version;
            input->kind = NUP_KIND_ADDON;
            input->layout = NUP_LAYOUT_DLC;
        }
        ++count;
    }
    return count;
}

static size_t build_nup_inputs(NupInput *inputs, size_t capacity) {
    return build_nup_inputs_filtered(inputs, capacity, g.nup_program_index,
                                     true);
}

static Result nup_ftp_read(void *file, uint64_t offset, void *buffer,
                           size_t size, size_t *bytes_read) {
    return nupArchiveRead((NupArchive *)file, offset, buffer, size, bytes_read);
}

static Result tar_ftp_read(void *file, uint64_t offset, void *buffer,
                           size_t size, size_t *bytes_read) {
    return tarArchiveRead((TarArchive *)file, offset, buffer, size, bytes_read);
}

static Result create_selected_nup(const char *root, PadState *pad) {
    Application *app = &g.applications[g.selected];
    refresh_selected_programs();
    if (ensure_directory(root) != 0)
        return MAKERESULT(Module_Libnx, LibnxError_IoError);

    if (g.nup_program_index == PROGRAM_INDEX_ALL &&
        g.game_programs.count > 1) {
        g_nup_multi_export = true;
        const int preferred_slot = preferred_nup_program_slot(
            &g.game_programs, app->record.application_id);
        uint64_t total_files = 0;
        uint64_t total_bytes = 0;
        char base_name[256];
        build_output_name(app, "", base_name, sizeof(base_name));

        for (int slot = 0; slot < g.game_programs.count; ++slot) {
            NupInput inputs[MAX_META_STATUS];
            size_t count = build_nup_inputs_filtered(
                inputs, MAX_META_STATUS, g.game_programs.indices[slot],
                slot == preferred_slot);
            if (!count) continue;

            char suffix[32];
            format_nup_program_suffix(&g.game_programs, slot,
                                      suffix, sizeof(suffix));
            char output[640];
            snprintf(output, sizeof(output), "%s/%s%s.nup",
                     root, base_name, suffix);

            char label[64];
            format_nup_program_label(&g.game_programs, slot,
                                     label, sizeof(label));
            char message[128];
            snprintf(message, sizeof(message),
                     "Writing %s NUP to SD (%d/%d)...",
                     label, slot + 1, g.game_programs.count);
            NupMountContext mount_context = {0};
            NupWriteInfo write_info = {0};
            NupUiContext ui_context = {
                .pad = pad,
                .message = message,
                .write_info = &write_info,
            };
            g.copied_bytes = 0;
            g.copied_files = 0;
            g.progress_total_bytes = 0;
            draw_progress(message);
            Result result = nupCreateDirect(
                output, inputs, count, mount_nup_source, unmount_nup_source,
                &mount_context, g_copy_buffer, COPY_BUFFER_SIZE,
                nup_cancelled, &ui_context, &g.progress_total_bytes,
                &g.copied_bytes, &g.copied_files, &write_info);
            total_files += g.copied_files;
            total_bytes += g.copied_bytes;
            log_line("nup-create-multi slot=%d path=%s split=%u parts=%u result=0x%08x packages=%zu files=%llu bytes=%llu",
                     slot, output, write_info.split ? 1u : 0u,
                     write_info.part_count, result, count,
                     (unsigned long long)g.copied_files,
                     (unsigned long long)g.copied_bytes);
            if (R_FAILED(result)) {
                g_nup_last_cleaned_up = write_info.cleaned_up;
                g.copied_files = total_files;
                g.copied_bytes = total_bytes;
                return result;
            }
            ++g_nup_completed_files;
            if (write_info.split) {
                g_nup_split_used = true;
                g_nup_split_parts += write_info.part_count;
            }
        }
        g.copied_files = total_files;
        g.copied_bytes = total_bytes;
        return 0;
    }

    NupInput inputs[MAX_META_STATUS];
    size_t count = build_nup_inputs(inputs, MAX_META_STATUS);
    if (!count) return MAKERESULT(Module_Libnx, LibnxError_BadInput);

    char output[576];
    char name[256];
    build_output_name(app, ".nup", name, sizeof(name));
    snprintf(output, sizeof(output), "%s/%s", root, name);
    NupMountContext mount_context = {0};
    NupWriteInfo write_info = {0};
    NupUiContext ui_context = {
        .pad = pad,
        .message = "Writing NUP directly to SD...",
        .write_info = &write_info,
    };
    draw_progress("Inventorying NUP contents...");
    Result result = nupCreateDirect(
        output, inputs, count, mount_nup_source, unmount_nup_source,
        &mount_context, g_copy_buffer, COPY_BUFFER_SIZE,
        nup_cancelled, &ui_context, &g.progress_total_bytes,
        &g.copied_bytes, &g.copied_files, &write_info);
    log_line("nup-create path=%s split=%u parts=%u result=0x%08x packages=%zu files=%llu bytes=%llu",
             output, write_info.split ? 1u : 0u, write_info.part_count,
             result, count, (unsigned long long)g.copied_files,
             (unsigned long long)g.copied_bytes);
    if (R_SUCCEEDED(result)) {
        g_nup_completed_files = 1;
        g_nup_split_used = write_info.split;
        g_nup_split_parts = write_info.part_count;
    } else {
        g_nup_last_cleaned_up = write_info.cleaned_up;
    }
    return result;
}

/* NUP output ------------------------------------------------------------- */

static Result serve_selected_nup(PadState *pad) {
    Application *app = &g.applications[g.selected];
    NupInput inputs[MAX_META_STATUS];
    size_t count = build_nup_inputs(inputs, MAX_META_STATUS);
    if (!count) return MAKERESULT(Module_Libnx, LibnxError_BadInput);

    NupMountContext mount_context = {0};
    NupUiContext ui_context = {
        .pad = pad,
        .message = "Hashing content for virtual NUP...",
    };
    NupArchive *archive = NULL;
    draw_progress("Inventorying virtual NUP contents...");
    Result result = nupPrepareVirtual(
        &archive, inputs, count, mount_nup_source, unmount_nup_source,
        &mount_context, g_copy_buffer, COPY_BUFFER_SIZE,
        nup_cancelled, &ui_context, &g.progress_total_bytes,
        &g.copied_bytes, &g.copied_files);
    log_line("nup-virtual-prepare result=0x%08x packages=%zu files=%llu hashed=%llu size=%llu",
             result, count, (unsigned long long)g.copied_files,
             (unsigned long long)g.copied_bytes,
             (unsigned long long)nupArchiveSize(archive));
    if (R_FAILED(result)) return result;

    char name[256];
    build_output_name(app, ".nup", name, sizeof(name));
    g.copied_bytes = 0;
    g.ftp_address[0] = 0;
    snprintf(g.status, sizeof(g.status), "Starting virtual read-only FTP...");
    g.screen = SCREEN_FTP;
    draw_ftp();
    result = ftpServeVirtualFile(
        name, nupArchiveSize(archive), archive, nup_ftp_read, 5000,
        ftp_stopped, ftp_status, pad);
    if (R_FAILED(result)) g_ftp_server_failed = true;
    log_line("ftp-finish virtual=%s result=0x%08x transferred=%llu",
             name, result, (unsigned long long)g.copied_bytes);
    nupArchiveClose(archive);
    g.screen = SCREEN_RESULT;
    if (R_SUCCEEDED(result))
        snprintf(g.status, sizeof(g.status),
                 "FTP server stopped; no dump data was written to SD");
    return result;
}

/* USB MTP ---------------------------------------------------------------- */

static void usb_worker_main(void *argument) {
    mtp_run();
    nupArchiveDeactivate((NupArchive *)argument);
}

static void log_usb_activity(void) {
    app_status_t status;
    status_snapshot(&status);
    log_line("usb-status state=%u speed-mps=%u done=%llu total=%llu to-pc=%llu files=%u error=%s",
             status.state, status.usb_speed_mps,
             (unsigned long long)status.done,
             (unsigned long long)status.total,
             (unsigned long long)status.bytes_to_pc,
             status.files_to_pc,
             status.error[0] ? status.error : "-");
    u32 first = status.log_head > STATUS_LOG_LINES
        ? status.log_head - STATUS_LOG_LINES : 0;
    for (u32 i = first; i < status.log_head; ++i)
        log_line("usb-activity %s", status.log[i % STATUS_LOG_LINES]);
}

static Result run_usb_server(PadState *pad, NupArchive *archive,
                             const char *root_path, const char *description,
                             void (*unmount_virtual)(void)) {
    Result result = 0;
    status_init();
    g_usb_stop = 0;
    tp_set_stop_flag(&g_usb_stop);
    tp_set_serial("KAIDUMP0001");
    const mtp_config_t config = {
        .root_path = root_path,
        .storage_desc = description,
        .manufacturer = "KaiDump contributors",
        .model = "KaiDump",
        .friendly_name = "KaiDump",
        .version = "KaiDump " KAIDUMP_VERSION,
        .serial = "KAIDUMP0001",
        .stop = &g_usb_stop,
    };

    bool mtp_ready = mtp_init(&config);
    log_line("usb-mtp-init ready=%u", mtp_ready ? 1u : 0u);
    bool transport_ready = false;
    bool thread_created = false;
    bool thread_running = false;
    if (!mtp_ready) {
        result = MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
        status_set_error("Could not allocate the USB transfer buffers.");
    } else if (tp_init() != TP_OK) {
        result = tp_last_result();
        if (R_SUCCEEDED(result))
            result = MAKERESULT(Module_Libnx, LibnxError_IoError);
        log_line("usb-transport-init step=%s result=0x%08x",
                 tp_last_step(), result);
        status_set_error("USB setup failed at %s (0x%08x).",
                         tp_last_step(), result);
    } else {
        transport_ready = true;
        log_line("usb-transport-init step=%s result=0x%08x",
                 tp_last_step(), tp_last_result());
        result = threadCreate(&g_usb_thread, usb_worker_main, archive, NULL,
                              0x20000, 0x2B, -2);
        thread_created = R_SUCCEEDED(result);
        if (thread_created) {
            result = threadStart(&g_usb_thread);
            thread_running = R_SUCCEEDED(result);
        }
        if (R_FAILED(result))
            status_set_error("Could not start the USB transfer thread (0x%08x).",
                             result);
    }

    if (thread_running) {
        appletSetMediaPlaybackState(true);
        g.copied_bytes = 0;
        g.screen = SCREEN_USB;
        draw_usb();
        while (appletMainLoop()) {
            uiPumpEvents();
            padUpdate(pad);
            if (buttons_pressed(pad) & HidNpadButton_B) break;
            app_status_t status;
            status_snapshot(&status);
            g.copied_bytes = status.bytes_to_pc;
            if (status.state == ST_TRANSFER)
                g.copied_bytes += status.done;
            draw_usb();
            svcSleepThread(16000000ull);
        }
        g_usb_stop = 1;
        log_line("usb-shutdown stop-requested");
        threadWaitForExit(&g_usb_thread);
        thread_running = false;
        log_line("usb-shutdown worker-exited");
        log_usb_activity();
        result = 0;
    }

    g_usb_stop = 1;
    if (thread_running) threadWaitForExit(&g_usb_thread);
    if (thread_created) {
        threadClose(&g_usb_thread);
        log_line("usb-shutdown thread-closed");
    }
    if (transport_ready) {
        tp_exit();
        log_line("usb-shutdown transport-closed");
    }
    if (mtp_ready) {
        mtp_exit();
        log_line("usb-shutdown mtp-closed");
    }
    unmount_virtual();
    log_line("usb-shutdown virtual-output-unmounted");
    nupArchiveClose(archive);
    log_line("usb-shutdown archive-closed");
    appletSetMediaPlaybackState(false);
    g.screen = SCREEN_RESULT;
    if (R_SUCCEEDED(result))
        snprintf(g.status, sizeof(g.status),
                 "USB server stopped; no dump data was written to SD");
    return result;
}

static Result serve_selected_usb(PadState *pad) {
    Application *app = &g.applications[g.selected];
    NupInput inputs[MAX_META_STATUS];
    size_t count = build_nup_inputs(inputs, MAX_META_STATUS);
    if (!count) return MAKERESULT(Module_Libnx, LibnxError_BadInput);

    NupMountContext mount_context = {0};
    NupUiContext ui_context = {
        .pad = pad,
        .message = "Hashing content for virtual USB NUP...",
    };
    NupArchive *archive = NULL;
    draw_progress("Inventorying virtual USB NUP contents...");
    Result result = nupPrepareVirtual(
        &archive, inputs, count, mount_nup_source, unmount_nup_source,
        &mount_context, g_copy_buffer, COPY_BUFFER_SIZE,
        nup_cancelled, &ui_context, &g.progress_total_bytes,
        &g.copied_bytes, &g.copied_files);
    log_line("nup-usb-prepare result=0x%08x packages=%zu files=%llu hashed=%llu size=%llu",
             result, count, (unsigned long long)g.copied_files,
             (unsigned long long)g.copied_bytes,
             (unsigned long long)nupArchiveSize(archive));
    if (R_FAILED(result)) return result;

    char name[256];
    build_output_name(app, ".nup", name, sizeof(name));
    result = virtualFileMount(
        "kdnup", name, nupArchiveSize(archive), archive, nup_ftp_read);
    log_result("usb-virtual-file-mount", result);
    if (R_FAILED(result)) {
        nupArchiveClose(archive);
        return result;
    }
    return run_usb_server(pad, archive, "kdnup:",
                          "KaiDump virtual NUP", virtualFileUnmount);
}

static Result prepare_selected_tree(PadState *pad, NupArchive **archive,
                                    NupMountContext *mount_context,
                                    const char *message) {
    NupInput inputs[MAX_META_STATUS];
    size_t count = build_nup_inputs(inputs, MAX_META_STATUS);
    if (!count) return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    NupUiContext ui_context = {
        .pad = pad,
        .message = message,
    };
    g.copied_files = 0;
    draw_progress(message);
    Result result = nupPrepareTree(
        archive, inputs, count, mount_nup_source, unmount_nup_source,
        mount_context, nup_cancelled, &ui_context, &g.copied_files);
    log_line("content-tree-prepare result=0x%08x packages=%zu files=%llu size=%llu",
             result, count, (unsigned long long)g.copied_files,
             (unsigned long long)nupTreeTotalSize(*archive));
    return result;
}

static Result serve_selected_extracted_ftp(PadState *pad) {
    NupMountContext mount_context = {0};
    NupArchive *archive = NULL;
    Result result = prepare_selected_tree(
        pad, &archive, &mount_context, "Inventorying extracted files...");
    if (R_FAILED(result)) return result;
    result = virtualTreeMount("kdtree", archive);
    log_result("ftp-virtual-tree-mount", result);
    if (R_FAILED(result)) {
        nupArchiveClose(archive);
        return result;
    }

    g.copied_bytes = 0;
    g.copied_files = 0;
    g_ftp_counts_files = true;
    g.ftp_address[0] = 0;
    snprintf(g.status, sizeof(g.status), "Starting extracted-file FTP...");
    g.screen = SCREEN_FTP;
    draw_ftp();
    result = ftpServeDirectory("kdtree:", 5000, ftp_stopped,
                               ftp_status, pad);
    if (R_FAILED(result)) g_ftp_server_failed = true;
    g_ftp_counts_files = false;
    log_line("ftp-finish extracted result=0x%08x transferred=%llu files=%llu",
             result, (unsigned long long)g.copied_bytes,
             (unsigned long long)g.copied_files);
    virtualTreeUnmount();
    nupArchiveClose(archive);
    g.screen = SCREEN_RESULT;
    if (R_SUCCEEDED(result))
        snprintf(g.status, sizeof(g.status),
                 "FTP server stopped; no dump data was written to SD");
    return result;
}

static Result serve_selected_extracted_usb(PadState *pad) {
    NupMountContext mount_context = {0};
    NupArchive *archive = NULL;
    Result result = prepare_selected_tree(
        pad, &archive, &mount_context, "Inventorying extracted files...");
    if (R_FAILED(result)) return result;
    result = virtualTreeMount("kdtree", archive);
    log_result("usb-virtual-tree-mount", result);
    if (R_FAILED(result)) {
        nupArchiveClose(archive);
        return result;
    }
    return run_usb_server(pad, archive, "kdtree:",
                          "KaiDump extracted files", virtualTreeUnmount);
}

static Result prepare_selected_tar(PadState *pad, NupArchive **tree,
                                   TarArchive **tar,
                                   NupMountContext *mount_context) {
    Result result = prepare_selected_tree(
        pad, tree, mount_context, "Inventorying TAR contents...");
    if (R_SUCCEEDED(result)) result = tarPrepare(tar, *tree);
    log_line("tar-prepare result=0x%08x files=%llu size=%llu",
             result, (unsigned long long)g.copied_files,
             (unsigned long long)tarArchiveSize(*tar));
    if (R_FAILED(result) && *tree) {
        nupArchiveClose(*tree);
        *tree = NULL;
    }
    return result;
}

static Result create_selected_tar(const char *root, PadState *pad) {
    Application *app = &g.applications[g.selected];
    if (ensure_directory(root) != 0)
        return MAKERESULT(Module_Libnx, LibnxError_IoError);
    NupMountContext mount_context = {0};
    NupArchive *tree = NULL;
    TarArchive *tar = NULL;
    Result result = prepare_selected_tar(pad, &tree, &tar, &mount_context);
    if (R_FAILED(result)) return result;

    char output[576];
    char name[256];
    build_output_name(app, ".tar", name, sizeof(name));
    snprintf(output, sizeof(output), "%s/%s", root, name);
    NupUiContext ui_context = {
        .pad = pad,
        .message = "Writing TAR directly to SD...",
    };
    progress_set_labels("FILES IN ARCHIVE", "ARCHIVE WRITTEN");
    g.copied_bytes = 0;
    g.progress_total_bytes = tarArchiveSize(tar);
    draw_progress(ui_context.message);
    result = tarWriteDirect(output, tar, g_copy_buffer, COPY_BUFFER_SIZE,
                            nup_cancelled, &ui_context, &g.copied_bytes);
    log_line("tar-create path=%s result=0x%08x files=%llu bytes=%llu",
             output, result, (unsigned long long)g.copied_files,
             (unsigned long long)g.copied_bytes);
    tarArchiveClose(tar);
    nupArchiveClose(tree);
    return result;
}

static Result serve_selected_tar_ftp(PadState *pad) {
    Application *app = &g.applications[g.selected];
    NupMountContext mount_context = {0};
    NupArchive *tree = NULL;
    TarArchive *tar = NULL;
    Result result = prepare_selected_tar(pad, &tree, &tar, &mount_context);
    if (R_FAILED(result)) return result;
    progress_set_labels("FILES IN ARCHIVE", "DATA TRANSFERRED");

    char name[256];
    build_output_name(app, ".tar", name, sizeof(name));
    g.copied_bytes = 0;
    g.ftp_address[0] = 0;
    snprintf(g.status, sizeof(g.status), "Starting virtual read-only TAR FTP...");
    g.screen = SCREEN_FTP;
    draw_ftp();
    result = ftpServeVirtualFile(
        name, tarArchiveSize(tar), tar, tar_ftp_read, 5000,
        ftp_stopped, ftp_status, pad);
    if (R_FAILED(result)) g_ftp_server_failed = true;
    log_line("ftp-finish virtual-tar=%s result=0x%08x transferred=%llu",
             name, result, (unsigned long long)g.copied_bytes);
    tarArchiveClose(tar);
    nupArchiveClose(tree);
    g.screen = SCREEN_RESULT;
    if (R_SUCCEEDED(result))
        snprintf(g.status, sizeof(g.status),
                 "FTP server stopped; no dump data was written to SD");
    return result;
}

static Result serve_selected_tar_usb(PadState *pad) {
    Application *app = &g.applications[g.selected];
    NupMountContext mount_context = {0};
    NupArchive *tree = NULL;
    TarArchive *tar = NULL;
    Result result = prepare_selected_tar(pad, &tree, &tar, &mount_context);
    if (R_FAILED(result)) return result;
    progress_set_labels("FILES IN ARCHIVE", "DATA TRANSFERRED");

    char name[256];
    build_output_name(app, ".tar", name, sizeof(name));
    result = virtualFileMount(
        "kdtar", name, tarArchiveSize(tar), tar, tar_ftp_read);
    log_result("usb-virtual-tar-mount", result);
    if (R_FAILED(result)) {
        tarArchiveClose(tar);
        nupArchiveClose(tree);
        return result;
    }
    result = run_usb_server(pad, tree, "kdtar:",
                            "KaiDump virtual TAR", virtualFileUnmount);
    tarArchiveClose(tar);
    return result;
}

KnownProblem known_problem_for_result(Result result) {
    if (result_is_data_in_update(result)) return KNOWN_PROBLEM_DATA_IN_UPDATE;
    if (R_VALUE(result) == 0x7d802) return KNOWN_PROBLEM_LICENSE;
    return KNOWN_PROBLEM_UNKNOWN;
}

void explain_known_problem(KnownProblem problem, bool self_matched,
                           char *out, size_t size) {
    if (problem == KNOWN_PROBLEM_UNKNOWN) {
        snprintf(out, size,
                 "This is not a known limitation, so please report it and include KaiDump.log.");
        return;
    }
    const char *cause =
        problem == KNOWN_PROBLEM_UPDATE_UNREADABLE
            ? "The console only applies an update while its game is running."
        : problem == KNOWN_PROBLEM_DATA_IN_UPDATE
            ? "The installed base version is incomplete without its update."
            : "This game's license can only be loaded while the game is running.";
    if (!self_matched)
        snprintf(out, size,
                 "%s To %s, hold R while launching this game (SW2/S2E/64-bit SW1 on kaiHEN 20261201+), then open KaiDump.",
                 cause,
                 problem == KNOWN_PROBLEM_UPDATE_UNREADABLE
                     ? "include the update" : "dump it");
    else
        snprintf(out, size,
                 "This should work with kaiHEN started through this game, so please report it and include KaiDump.log.");
}

void dump_title(PadState *pad) {
    Application *app = &g.applications[g.selected];
    g.copied_bytes = 0;
    g.copied_files = 0;
    sourceIoResetError();
    g.status[0] = 0;
    g.screen = SCREEN_RESULT;
    g.romfs_base_only = false;
    g_ftp_server_failed = false;
    g_failed_choice_is_base = false;
    g_nup_split_used = false;
    g_nup_split_parts = 0;
    g_nup_multi_export = false;
    g_nup_completed_files = 0;
    g_nup_last_cleaned_up = false;
    free_nup_meta();
    g_ftp_stop_requested = false;
    g.exefs_base_only = false;
    g.romfs_self_matched = false;
    g.dlc_update_missing = false;
    g.fallback_romfs_missing = false;
    g.fallback_romfs_base_only = false;
    reset_dlc_update_decisions();
    load_kaihen_subsdk_set(&g.kaihen_subsdks);

    log_line("export-start title=%016llX name=%s mode=%s destination=%s icons=%u choices=%d selected=%d",
             (unsigned long long)app->record.application_id,
             app->title[0] ? app->title : "(unavailable)",
             g.output_format == OUTPUT_NUP ? "nup"
                 : g.output_format == OUTPUT_TAR ? "tar" : "extracted",
             g.usb_enabled ? "usb" : g.ftp_enabled ? "ftp" : "sd",
             g.icons_disabled ? 0 : 1,
             g.choice_count,
             selected_content_count());
    for (s32 i = 0; i < g.choice_count; ++i) {
        const ContentChoice *choice = &g.choices[i];
        const NsApplicationContentMetaStatus *meta =
            choice->meta_index >= 0 && choice->meta_index < g.meta_count
                ? &g.meta[choice->meta_index] : NULL;
        const NsApplicationContentMetaStatus *update =
            choice->update_index >= 0 && choice->update_index < g.meta_count
                ? &g.meta[choice->update_index] : NULL;
        log_line("export-choice index=%d selected=%u kind=%u meta-index=%d update-index=%d id=%016llX meta-type=%u storage=%u version=%u update-id=%016llX update-storage=%u update-version=%u",
                 i, choice->selected, choice->kind, choice->meta_index,
                 choice->update_index,
                 (unsigned long long)(meta ? meta->application_id : 0),
                 meta ? meta->meta_type : 0, meta ? meta->storageID : 0,
                 meta ? meta->version : 0,
                 (unsigned long long)(update ? update->application_id : 0),
                 update ? update->storageID : 0,
                 update ? update->version : 0);
    }

    if (!hosversionIsKaiHEN()) {
        g.dump_result = MAKERESULT(Module_Libnx, LibnxError_NotFound);
        snprintf(g.status, sizeof(g.status), "kaiHEN was not detected; dump refused");
        log_line("romfs-refused title=%016llX reason=no-kaiHEN",
                 (unsigned long long)app->record.application_id);
        return;
    }
    char overlay_path[256] = {0};
    if (find_active_kaihen_overlay(app->record.application_id,
                                   overlay_path, sizeof(overlay_path))) {
        g.dump_result = MAKERESULT(Module_Libnx, KAIDUMP_ERROR_KAIHEN_OVERLAY);
        snprintf(g.status, sizeof(g.status),
                 "Active LayeredFS overlay found (%s). Disable or remove it before dumping.",
                 overlay_path);
        log_line("export-refused reason=kaihen-contents-overlay path=%s",
                 overlay_path);
        return;
    }
    if (g.ftp_enabled) {
        refresh_ftp_availability();
        if (!g.ftp_available) {
            g.dump_result = g.ftp_network_result;
            snprintf(g.status, sizeof(g.status),
                     "FTP unavailable; connect the console to a local network");
            log_result("ftp-network-required", g.dump_result);
            return;
        }
    }
    g_copy_buffer = malloc(COPY_BUFFER_SIZE);
    if (!g_copy_buffer) {
        g.dump_result = MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
        snprintf(g.status, sizeof(g.status), "Could not allocate the 1 MiB copy buffer");
        log_line("romfs-refused title=%016llX reason=out-of-memory",
                 (unsigned long long)app->record.application_id);
        return;
    }

    progress_begin("Preparing selected content...");

    char root[320];
    char output_name[256];
    build_output_name(app, "", output_name, sizeof(output_name));
    snprintf(root, sizeof(root),
             "sdmc:/switch/KaiDump/dumps/%s", output_name);
    g.dump_result = 0;
    int completed = selected_content_count();
    if (g.usb_enabled) {
        g.dump_result = g.output_format == OUTPUT_NUP
            ? serve_selected_usb(pad)
            : g.output_format == OUTPUT_TAR
                ? serve_selected_tar_usb(pad)
                : serve_selected_extracted_usb(pad);
    } else if (g.ftp_enabled) {
        g.dump_result = g.output_format == OUTPUT_NUP
            ? serve_selected_nup(pad)
            : g.output_format == OUTPUT_TAR
                ? serve_selected_tar_ftp(pad)
                : serve_selected_extracted_ftp(pad);
    } else if (g.output_format == OUTPUT_NUP) {
        g.dump_result = create_selected_nup(root, pad);
    } else if (g.output_format == OUTPUT_TAR) {
        g.dump_result = create_selected_tar(root, pad);
    } else {
        completed = 0;
        NupMountContext measure_context = {0};
        NupArchive *measure_tree = NULL;
        g.dump_result = prepare_selected_tree(
            pad, &measure_tree, &measure_context,
            "Inventorying extracted files...");
        if (R_SUCCEEDED(g.dump_result)) {
            g.progress_total_bytes = nupTreeTotalSize(measure_tree);
            nupArchiveDeactivate(measure_tree);
            g.copied_bytes = 0;
            g.copied_files = 0;
            draw_progress("Starting extracted copy...");
            for (s32 i = 0; i < g.choice_count; ++i) {
                ContentChoice *choice = &g.choices[i];
                if (!choice->selected) continue;
                Result result = choice->kind == CONTENT_GAME
                    ? export_combined_game(app->record.application_id, root, pad)
                    : export_selected_content(&g.meta[choice->meta_index], root, pad);
                if (R_FAILED(result)) {
                    if (choice->kind == CONTENT_BASE)
                        g_failed_choice_is_base = true;
                    g.dump_result = result;
                    break;
                }
                ++completed;
            }
            if (R_SUCCEEDED(g.dump_result))
                write_tree_memory_files(root, measure_tree);
        }
        nupArchiveClose(measure_tree);
    }
    g.progress_active = false;
    if (R_SUCCEEDED(g.dump_result)) {
        if (!g.ftp_enabled && !g.usb_enabled) {
            if (g.output_format == OUTPUT_NUP && g_nup_split_used) {
                if (!g_nup_multi_export && g_nup_split_parts > 1) {
                    snprintf(g.status, sizeof(g.status),
                             "%d selected content package%s archived as split NUP (%u parts: .00-.%02u)",
                             completed, completed == 1 ? "" : "s",
                             g_nup_split_parts, g_nup_split_parts - 1);
                } else {
                    snprintf(g.status, sizeof(g.status),
                             "%d selected content package%s archived as NUP (split for FAT32 into .00+ parts)",
                             completed, completed == 1 ? "" : "s");
                }
            } else {
                snprintf(g.status, sizeof(g.status),
                         g.output_format == OUTPUT_NUP
                             ? "%d selected content package%s archived as NUP"
                             : g.output_format == OUTPUT_TAR
                                 ? "%d selected content package%s archived as TAR"
                                 : "%d selected content package%s exported successfully",
                         completed, completed == 1 ? "" : "s");
            }
        }
        if (g.romfs_base_only || g.exefs_base_only) {
            char explanation[224];
            explain_known_problem(KNOWN_PROBLEM_UPDATE_UNREADABLE,
                                  g.romfs_self_matched, explanation,
                                  sizeof(explanation));
            snprintf(g.status, sizeof(g.status),
                     "Only the base version was exported. %s", explanation);
        } else if (g.fallback_romfs_missing) {
            snprintf(g.status, sizeof(g.status),
                     g.romfs_self_matched
                         ? "Exported without shared Switch 1 RomFS data; the companion Switch 1 program could not be mounted."
                         : "Exported without shared Switch 1 RomFS data. Launch KaiDump by holding R on this Switch 2 Edition game to include shared audio and assets.");
        } else if (g.fallback_romfs_base_only) {
            snprintf(g.status, sizeof(g.status),
                     g.romfs_self_matched
                         ? "Shared Switch 1 RomFS used the base version because the update's Switch 1 data could not be opened."
                         : "Shared Switch 1 RomFS used the base version because the update's Switch 1 data could not be opened. Launch KaiDump by holding R on this game for full patched data.");
        } else if (g.dlc_update_missing) {
            snprintf(g.status, sizeof(g.status),
                     g.romfs_self_matched
                         ? "Some DLC was exported without its DLC update; the console did not expose the merged add-on data."
                         : "Some DLC was exported without its DLC update. Hold R while launching this game to open KaiDump and include DLC updates.");
        }
    } else if (R_MODULE(g.dump_result) == Module_Libnx &&
               R_DESCRIPTION(g.dump_result) == KAIDUMP_ERROR_CANCELED) {
        if (g.ftp_enabled || g.usb_enabled) {
            snprintf(g.status, sizeof(g.status),
                     "Cancelled; no dump data was written to SD");
        } else if (g.output_format == OUTPUT_NUP && g_nup_last_cleaned_up) {
            snprintf(g.status, sizeof(g.status),
                     g_nup_completed_files > 0
                         ? "Cancelled; completed NUP was kept; incomplete output was removed"
                         : "Cancelled; incomplete output was removed");
        } else {
            snprintf(g.status, sizeof(g.status),
                     "Cancelled; partial output was kept");
        }
    } else if (sourceIoHadReadError()) {
        snprintf(g.status, sizeof(g.status),
                 "RomFS read failed; retry or verify the installed game data");
    } else if (R_MODULE(g.dump_result) == Module_Libnx &&
               R_DESCRIPTION(g.dump_result) == TAR_ERROR_FAT32_LIMIT) {
        snprintf(g.status, sizeof(g.status),
                 "The SD card is FAT32 and cannot store this TAR; use FTP, USB, or Extracted Files");
    } else if (R_MODULE(g.dump_result) == Module_Libnx &&
               R_DESCRIPTION(g.dump_result) ==
                   KAIDUMP_ERROR_EXEFS_MISMATCH) {
        snprintf(g.status, sizeof(g.status),
                 "ExeFS program ID mismatch; unswap or disable any active LayeredFS overlay before dumping");
    } else if (R_MODULE(g.dump_result) == Module_Libnx &&
               R_DESCRIPTION(g.dump_result) ==
                   KAIDUMP_ERROR_FAT32_FILE_LIMIT) {
        snprintf(g.status, sizeof(g.status),
                 "The SD card cannot store this file because it is larger than 4 GiB; use exFAT, FTP, or USB");
    } else {
        char code[16];
        format_result_code(code, sizeof(code), g.dump_result);
        const KnownProblem problem =
            known_problem_for_result(g.dump_result);
        if (g_failed_choice_is_base &&
            problem == KNOWN_PROBLEM_DATA_IN_UPDATE &&
            find_program_status(NcmContentMetaType_Patch)) {
            snprintf(g.status, sizeof(g.status),
                     "Base game on this game card has no standalone data (%s). Deselect Base game and export Game with its update instead.",
                     code);
            log_line("export-retry-hint title=%016llX reason=base-card-no-data switch2=%u self-match=%u",
                     (unsigned long long)app->record.application_id,
                     is_switch2_title(app->record.application_id),
                     g.romfs_self_matched);
        } else if ((problem == KNOWN_PROBLEM_DATA_IN_UPDATE &&
                    find_program_status(NcmContentMetaType_Patch)) ||
                   problem == KNOWN_PROBLEM_LICENSE) {
            /* Expected: the base is incomplete without its unreadable
               update (Hogwarts Legacy, Dave the Diver), or the game's
               license only loads while it runs. Say why, not "see log". */
            char explanation[224];
            explain_known_problem(problem, g.romfs_self_matched,
                                  explanation, sizeof(explanation));
            snprintf(g.status, sizeof(g.status),
                     "This game could not be dumped (%s). %s", code,
                     explanation);
            log_line("export-retry-hint title=%016llX reason=%s switch2=%u self-match=%u",
                     (unsigned long long)app->record.application_id,
                     problem == KNOWN_PROBLEM_LICENSE ? "license"
                                                      : "data-in-update",
                     is_switch2_title(app->record.application_id),
                     g.romfs_self_matched);
        } else if (g_ftp_server_failed) {
            snprintf(g.status, sizeof(g.status),
                     g.ftp_address[0]
                         ? "FTP server stopped with an error (%s); see KaiDump.log"
                         : "FTP server could not start (%s); see KaiDump.log",
                     code);
        } else if (g.ftp_enabled || g.usb_enabled) {
            /* Nothing is written to SD for FTP or USB, so nothing was kept. */
            snprintf(g.status, sizeof(g.status),
                     "Export failed (%s); nothing was written to SD", code);
        } else if ((!g.copied_files && !g.copied_bytes) ||
                   (g.output_format == OUTPUT_NUP && g_nup_last_cleaned_up &&
                    !g_nup_completed_files)) {
            snprintf(g.status, sizeof(g.status),
                     "Export failed (%s); nothing was written", code);
        } else if (g.output_format == OUTPUT_NUP && g_nup_last_cleaned_up &&
                   g_nup_completed_files > 0) {
            snprintf(g.status, sizeof(g.status),
                     "One content section failed (%s); completed NUP was kept",
                     code);
        } else {
            snprintf(g.status, sizeof(g.status),
                     "One content section failed (%s); successful output was kept",
                     code);
        }
    }
    free(g_copy_buffer);
    g_copy_buffer = NULL;
    free_nup_meta();
    log_line("export-finish result=0x%08x packages=%d files=%llu bytes=%llu status=%s",
             g.dump_result, completed, (unsigned long long)g.copied_files,
             (unsigned long long)g.copied_bytes, g.status);
}
