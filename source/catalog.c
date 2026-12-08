#include "app_internal.h"

/* Title discovery and presentation metadata. */

void copy_display_text(char *out, size_t out_size, const char *input) {
    size_t at = 0;
    if (!out_size) return;
    while (*input && at + 1 < out_size) {
        u32 codepoint = 0;
        ssize_t consumed = decode_utf8(&codepoint, (const u8 *)input);
        if (consumed <= 0) {
            codepoint = '?';
            consumed = 1;
        }
        if (codepoint < 0x20 || codepoint == 0x7f) codepoint = ' ';
        if ((codepoint >= 0x2010 && codepoint <= 0x2015) ||
            codepoint == 0x2212) codepoint = '-';
        else if (codepoint == 0x2018 || codepoint == 0x2019)
            codepoint = '\'';
        else if (codepoint == 0x201c || codepoint == 0x201d)
            codepoint = '"';
        if (codepoint == 0x2026 && at + 3 < out_size) {
            out[at++] = '.';
            out[at++] = '.';
            out[at++] = '.';
        } else if (codepoint <= 0x7f) {
            out[at++] = (char)codepoint;
        } else {
            if (at + (size_t)consumed >= out_size) break;
            memcpy(out + at, input, (size_t)consumed);
            at += (size_t)consumed;
        }
        input += consumed;
    }
    while (at && out[at - 1] == ' ') --at;
    out[at] = 0;
}

/* Maps common accented/typographic Unicode characters to plain ASCII so
   output folders and files remain visible in kaiHEN/OunceMTP/OunceShell/FTP
   listings (which hide non-ASCII directory entries). Returns 0 to skip, or
   the number of ASCII characters written into out (1 or 2). */
static size_t ascii_fold(u32 cp, char out[2]) {
    if (cp <= 0x7f) {
        out[0] = (char)cp;
        return 1;
    }
    if (cp == 0x00DF) {
        out[0] = 's';
        out[1] = 's';
        return 2;
    }
    char c = 0;
    switch (cp) {
        case 0x00C0: case 0x00C1: case 0x00C2: case 0x00C3:
        case 0x00C4: case 0x00C5: c = 'A'; break;
        case 0x00E0: case 0x00E1: case 0x00E2: case 0x00E3:
        case 0x00E4: case 0x00E5: c = 'a'; break;
        case 0x00C7: c = 'C'; break;
        case 0x00E7: c = 'c'; break;
        case 0x00C8: case 0x00C9: case 0x00CA: case 0x00CB: c = 'E'; break;
        case 0x00E8: case 0x00E9: case 0x00EA: case 0x00EB: c = 'e'; break;
        case 0x00CC: case 0x00CD: case 0x00CE: case 0x00CF: c = 'I'; break;
        case 0x00EC: case 0x00ED: case 0x00EE: case 0x00EF: c = 'i'; break;
        case 0x00D1: c = 'N'; break;
        case 0x00F1: c = 'n'; break;
        case 0x00D2: case 0x00D3: case 0x00D4: case 0x00D5:
        case 0x00D6: case 0x00D8: c = 'O'; break;
        case 0x00F2: case 0x00F3: case 0x00F4: case 0x00F5:
        case 0x00F6: case 0x00F8: c = 'o'; break;
        case 0x00D9: case 0x00DA: case 0x00DB: case 0x00DC: c = 'U'; break;
        case 0x00F9: case 0x00FA: case 0x00FB: case 0x00FC: c = 'u'; break;
        case 0x00DD: case 0x0178: c = 'Y'; break;
        case 0x00FD: case 0x00FF: c = 'y'; break;
        case 0x2010: case 0x2011: case 0x2012: case 0x2013:
        case 0x2014: case 0x2015: case 0x2212: c = '-'; break;
        case 0x2018: case 0x2019: c = '\''; break;
        case 0x201C: case 0x201D: c = '_'; break;
        case 0x00A0: c = ' '; break;
        default: return 0;
    }
    out[0] = c;
    return 1;
}

void build_output_name(const Application *app, const char *extension,
                              char *output, size_t output_size) {
    const char *input = app->title[0] ? app->title : "Title unavailable";
    char safe_title[201];
    size_t at = 0;
    while (*input && at + 1 < sizeof(safe_title)) {
        u32 codepoint = 0;
        ssize_t consumed = decode_utf8(&codepoint, (const u8 *)input);
        if (consumed <= 0) {
            codepoint = '_';
            consumed = 1;
        }
        char folded[2];
        size_t folded_len = ascii_fold(codepoint, folded);
        for (size_t i = 0; i < folded_len && at + 1 < sizeof(safe_title); ++i) {
            char value = folded[i];
            if ((unsigned char)value < 0x20 || value == 0x7f ||
                strchr("<>:\"/\\|?*", value))
                value = '_';
            safe_title[at++] = value;
        }
        input += consumed;
    }
    while (at && (safe_title[at - 1] == ' ' || safe_title[at - 1] == '.'))
        --at;
    safe_title[at] = 0;
    if (!safe_title[0]) snprintf(safe_title, sizeof(safe_title), "Title");
    snprintf(output, output_size, "%s [%016llX]%s", safe_title,
             (unsigned long long)app->record.application_id,
             extension ? extension : "");
}

static Result load_control_from_readonly_ns(Application *app) {
    Service ns = {0};
    Service reader = {0};
    Result result = smGetService(&ns, "ns:ro");
    if (R_FAILED(result)) result = smGetService(&ns, "ns:am2");
    if (R_FAILED(result)) {
        log_result("control-readonly-service", result);
        return result;
    }
    result = serviceDispatch(&ns, 7989,
        .out_num_objects = 1,
        .out_objects = &reader,
    );
    serviceClose(&ns);
    if (R_FAILED(result)) {
        log_result("control-readonly-open", result);
        return result;
    }

    const size_t buffer_size = 0x24000;
    void *buffer = calloc(1, buffer_size);
    if (!buffer) {
        serviceClose(&reader);
        return MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
    }
    const struct {
        u8 source;
        u8 padding[7];
        u64 application_id;
    } input = {
        NsApplicationControlSource_Storage,
        {0},
        app->record.application_id,
    };
    result = serviceDispatchIn(&reader, 0, input,
        .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_Out },
        .buffers = { { buffer, buffer_size } },
    );
    log_line("control-readonly title=%016llX result=0x%08x",
             (unsigned long long)app->record.application_id, result);
    if (R_SUCCEEDED(result)) title_from_nacp(app, (NacpStruct *)buffer);
    free(buffer);
    serviceClose(&reader);
    return R_SUCCEEDED(result) && app->title[0]
        ? 0 : (R_FAILED(result) ? result
                               : MAKERESULT(Module_Libnx, LibnxError_NotFound));
}

static void load_metadata(Application *app) {
    if (app->metadata_loaded || !g.ns_active) return;

    app->metadata_loaded = true;
    u64 actual_size = 0;
    memset(&g.control_data, 0, sizeof(g.control_data));
    app->metadata_result = nsGetApplicationControlData(
        NsApplicationControlSource_Storage,
        app->record.application_id,
        &g.control_data,
        sizeof(g.control_data),
        &actual_size);
    if (R_FAILED(app->metadata_result) && hosversionAtLeast(19, 0, 0)) {
        u32 unknown = 0;
        memset(&g.control_data, 0, sizeof(g.control_data));
        app->metadata_result = nsGetApplicationControlData2(
            NsApplicationControlSource_Storage,
            app->record.application_id,
            &g.control_data,
            sizeof(g.control_data),
            0,
            1,
            &actual_size,
            &unknown);
        log_line("control2 title=%016llX acd=1 result=0x%08x size=%llu unknown=%u",
                 (unsigned long long)app->record.application_id,
                 app->metadata_result, (unsigned long long)actual_size, unknown);
    }
    log_line("control title=%016llX result=0x%08x size=%llu format=%u",
             (unsigned long long)app->record.application_id,
             app->metadata_result, (unsigned long long)actual_size,
             R_SUCCEEDED(app->metadata_result) ? g.control_data.nacp.titles_data_format : 0);
    if (R_FAILED(app->metadata_result) || actual_size < sizeof(NacpStruct)) {
        Result readonly_result = load_control_from_readonly_ns(app);
        if (R_SUCCEEDED(readonly_result)) {
            log_line("control-readonly-name title=%016llX name=%s",
                     (unsigned long long)app->record.application_id, app->title);
            return;
        }
        Result content_result = load_control_from_content(app);
        log_line("control-content title=%016llX result=0x%08x name=%s",
                 (unsigned long long)app->record.application_id,
                 content_result, app->title[0] ? app->title : "(unavailable)");
        return;
    }

    NacpLanguageEntry *language = NULL;
    Result language_result = nsGetApplicationDesiredLanguage(
        &g.control_data.nacp, &language);
    if (R_FAILED(language_result)) {
        language_result = nacpGetLanguageEntry(&g.control_data.nacp, &language);
    }
    if (!app->title[0] && R_SUCCEEDED(language_result) && language) {
        copy_display_text(app->title, sizeof(app->title), language->name);
    }
    if (!app->title[0]) {
        title_from_nacp(app, &g.control_data.nacp);
    }
    copy_display_text(app->version, sizeof(app->version),
                      g.control_data.nacp.display_version);
    log_line("control-language title=%016llX result=0x%08x name=%s",
             (unsigned long long)app->record.application_id, language_result,
             app->title[0] ? app->title : "(unavailable)");
}

static void load_title_list(void) {
    g.title_list_result = MAKERESULT(Module_Libnx, LibnxError_IncompatSysVer);
    if (g.count <= 0 || hosversionBefore(20, 0, 0)) return;

    const size_t entry_bytes = (size_t)g.count * sizeof(NacpLanguageEntry);
    size_t buffer_size = entry_bytes + (size_t)g.count * sizeof(u64) +
                         sizeof(NsApplicationControlData);
    buffer_size = (buffer_size + 0xfff) & ~(size_t)0xfff;
    void *buffer = aligned_alloc(0x1000, buffer_size);
    u64 *ids = malloc((size_t)g.count * sizeof(*ids));
    if (!buffer || !ids) {
        g.title_list_result = MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
        free(buffer);
        free(ids);
        log_result("title-list allocation", g.title_list_result);
        return;
    }
    memset(buffer, 0, buffer_size);
    for (s32 i = 0; i < g.count; ++i) ids[i] = g.applications[i].record.application_id;

    AsyncValue value = {0};
    g.title_list_result = nsListApplicationTitle2(
        &value, NsApplicationControlSource_Storage, ids, g.count, buffer, buffer_size);
    s32 offset = -1;
    u64 value_size = 0;
    if (R_SUCCEEDED(g.title_list_result))
        g.title_list_result = asyncValueWait(&value, UINT64_MAX);
    if (R_SUCCEEDED(g.title_list_result))
        g.title_list_result = asyncValueGetSize(&value, &value_size);
    if (R_SUCCEEDED(g.title_list_result) && value_size < entry_bytes)
        g.title_list_result = MAKERESULT(Module_Libnx, LibnxError_BadInput);
    if (R_SUCCEEDED(g.title_list_result))
        g.title_list_result = asyncValueGet(&value, &offset, sizeof(offset));

    if (R_SUCCEEDED(g.title_list_result) && offset >= 0 &&
        (size_t)offset <= buffer_size && entry_bytes <= buffer_size - (size_t)offset) {
        NacpLanguageEntry *entries = (NacpLanguageEntry *)((u8 *)buffer + offset);
        s32 named = 0;
        for (s32 i = 0; i < g.count; ++i)
            copy_display_text(g.applications[i].title,
                              sizeof(g.applications[i].title), entries[i].name);
        for (s32 i = 0; i < g.count; ++i)
            if (g.applications[i].title[0]) ++named;
        log_line("title-list supplied names=%d/%d", named, g.count);
    } else if (R_SUCCEEDED(g.title_list_result)) {
        g.title_list_result = MAKERESULT(Module_Libnx, LibnxError_BadInput);
    }
    log_line("title-list result=0x%08x count=%d buffer=%zu value=%llu offset=%d",
             g.title_list_result, g.count, buffer_size,
             (unsigned long long)value_size, offset);
    if (serviceIsActive(&value.s)) asyncValueClose(&value);
    free(ids);
    free(buffer);
}

static int compare_applications(const void *left, const void *right) {
    const Application *a = left;
    const Application *b = right;
    if (!a->title[0] || !b->title[0]) {
        if (a->title[0] != b->title[0]) return a->title[0] ? -1 : 1;
    } else {
        const unsigned char *a_text = (const unsigned char *)a->title;
        const unsigned char *b_text = (const unsigned char *)b->title;
        while (*a_text && *b_text) {
            unsigned char a_value = *a_text;
            unsigned char b_value = *b_text;
            if (a_value < 0x80) a_value = (unsigned char)tolower(a_value);
            if (b_value < 0x80) b_value = (unsigned char)tolower(b_value);
            if (a_value != b_value) return a_value < b_value ? -1 : 1;
            ++a_text;
            ++b_text;
        }
        if (*a_text != *b_text) return *a_text ? 1 : -1;
        int exact = strcmp(a->title, b->title);
        if (exact) return exact;
    }
    if (a->record.application_id == b->record.application_id) return 0;
    return a->record.application_id < b->record.application_id ? -1 : 1;
}

static void sort_applications(void) {
    if (g.count > 1)
        qsort(g.applications, (size_t)g.count,
              sizeof(g.applications[0]), compare_applications);
    log_line("application-sort count=%d", g.count);
}

void load_visible_metadata(void) {
    if (g.count <= 0) return;
    s32 first = (g.selected / ROWS_PER_PAGE) * ROWS_PER_PAGE;
    s32 last = first + ROWS_PER_PAGE;
    if (last > g.count) last = g.count;
    for (s32 i = first; i < last; ++i) load_metadata(&g.applications[i]);
}

static Result discover_accessible_applications(void) {
    Result result = ncmInitialize();
    log_result("inventory-ncm-initialize", result);
    if (R_FAILED(result)) return result;

    const u8 storages[] = {
        NcmStorageId_BuiltInUser,
        NcmStorageId_SdCard,
        NcmStorageId_GameCard,
    };
    bool opened_any = false;
    Result last = MAKERESULT(Module_Libnx, LibnxError_NotFound);
    for (size_t storage_index = 0;
         storage_index < sizeof(storages); ++storage_index) {
        NcmContentMetaDatabase database = {0};
        last = ncmOpenContentMetaDatabase(&database, storages[storage_index]);
        log_line("inventory-open storage=%u result=0x%08x",
                 storages[storage_index], last);
        if (R_FAILED(last)) continue;
        opened_any = true;

        NcmContentMetaKey keys[MAX_APPLICATIONS] = {0};
        s32 total = 0;
        s32 written = 0;
        last = ncmContentMetaDatabaseList(
            &database, &total, &written, keys, MAX_APPLICATIONS,
            NcmContentMetaType_Application, 0, 0, UINT64_MAX,
            NcmContentInstallType_Full);
        log_line("inventory-list storage=%u result=0x%08x total=%d written=%d",
                 storages[storage_index], last, total, written);
        if (R_SUCCEEDED(last)) {
            if (written > MAX_APPLICATIONS) written = MAX_APPLICATIONS;
            for (s32 i = 0; i < written && g.count < MAX_APPLICATIONS; ++i) {
                bool duplicate = false;
                for (s32 existing = 0; existing < g.count; ++existing) {
                    if (g.applications[existing].record.application_id == keys[i].id) {
                        if (storages[storage_index] == NcmStorageId_GameCard) {
                            g.applications[existing].base_storage =
                                NcmStorageId_GameCard;
                            g.applications[existing].base_version =
                                keys[i].version;
                        }
                        duplicate = true;
                        break;
                    }
                }
                if (duplicate) continue;
                Application *app = &g.applications[g.count++];
                app->record.application_id = keys[i].id;
                app->base_storage = storages[storage_index];
                app->base_version = keys[i].version;
                log_line("inventory-add title=%016llX storage=%u version=%u",
                         (unsigned long long)keys[i].id,
                         storages[storage_index], keys[i].version);
            }
        }
        ncmContentMetaDatabaseClose(&database);
    }
    ncmExit();
    if (g.count > 0) return 0;
    return opened_any ? last : MAKERESULT(Module_Libnx, LibnxError_NotFound);
}

void refresh_applications(void) {
    close_ns();
    uiClearThumbnails();
    memset(g.applications, 0, sizeof(g.applications));
    memset(g.grid_icon_loaded, 0, sizeof(g.grid_icon_loaded));
    g.grid_icon_first = -1;
    g.count = 0;
    g.selected = 0;
    g.meta_count = 0;
    g.meta_application_id = 0;
    g.list_result = 0;
    g.screen = SCREEN_TITLES;

    g.init_result = nsInitialize();
    log_result("nsInitialize", g.init_result);
    if (R_FAILED(g.init_result)) return;
    g.ns_active = true;

    g.list_result = discover_accessible_applications();
    if (R_FAILED(g.list_result)) {
        g.count = 0;
        return;
    }
    log_line("accessible-application-list result=0x%08x count=%d",
             g.list_result, g.count);
    load_title_list();
    for (s32 i = 0; i < g.count; ++i) {
        if (!g.applications[i].title[0])
            load_metadata(&g.applications[i]);
    }
    sort_applications();
    load_visible_metadata();
}

const char *storage_name(u8 id) {
    switch (id) {
        case NcmStorageId_GameCard: return "Game card";
        case NcmStorageId_BuiltInSystem: return "System";
        case NcmStorageId_BuiltInUser: return "Internal";
        case NcmStorageId_SdCard: return "SD card";
        default: return "Unknown";
    }
}

static void add_content_choice(ContentKind kind, s32 meta_index,
                               s32 update_index, bool selected) {
    if (g.choice_count >= MAX_META_STATUS) return;
    g.choices[g.choice_count++] = (ContentChoice){
        .kind = kind,
        .meta_index = meta_index,
        .update_index = update_index,
        .selected = selected,
    };
}

static bool is_required_aoc_id(u64 aoc_id) {
    for (size_t i = 0; i < g.required_aoc_count; ++i)
        if (g.required_aoc_ids[i] == aoc_id) return true;
    if (!g.required_aoc_count) {
        u64 found[64] = {0};
        size_t count = nacp_collect_required_aoc_ids(
            (const uint8_t *)&g.control_data.nacp,
            sizeof(g.control_data.nacp), found, 64);
        for (size_t i = 0; i < count; ++i)
            if (found[i] == aoc_id) return true;
    }
    return false;
}

static bool status_has_switch2_program(
    const NsApplicationContentMetaStatus *status) {
    GameProgramList programs;
    load_status_programs(status, &programs);
    for (int i = 0; i < programs.count; ++i)
        if (is_switch2_program_id(programs.runtime_ids[i])) return true;
    return false;
}

bool patch_is_active_over_base(const NsApplicationContentMetaStatus *base,
                               const NsApplicationContentMetaStatus *patch) {
    if (!patch) return false;
    if (!base) return true;
    if (patch->version > base->version) return true;

    u8 base_attrs = 0, base_platform = 0;
    u8 update_attrs = 0, update_platform = 0;
    query_status_meta_info(base, &base_attrs, &base_platform);
    query_status_meta_info(patch, &update_attrs, &update_platform);
    const bool base_compacted =
        (base_attrs & NcmContentMetaAttribute_Compacted) != 0;
    bool s2_upgrade = update_platform > base_platform;
    if (!s2_upgrade) {
        s2_upgrade = status_has_switch2_program(patch) &&
                     !status_has_switch2_program(base);
    }
    if (base_compacted || s2_upgrade) {
        log_line("content-update-active-override update=%u base=%u base-attrs=0x%02x base-platform=%u update-platform=%u s2-upgrade=%u",
                 patch->version, base->version, base_attrs, base_platform,
                 update_platform, (unsigned)s2_upgrade);
        return true;
    }
    log_line("content-update-superseded update=%u base=%u base-attrs=0x%02x base-platform=%u update-platform=%u",
             patch->version, base->version, base_attrs, base_platform,
             update_platform);
    return false;
}

static void build_content_choices(void) {
    g.choice_count = 0;
    /* The same entries the export routes use: installed, newest version.
       An update NS still lists without storage cannot be read, so it must
       not turn the game into "Base + installed update". */
    const NsApplicationContentMetaStatus *base_status =
        find_program_status(NcmContentMetaType_Application);
    const NsApplicationContentMetaStatus *update_status =
        find_program_status(NcmContentMetaType_Patch);
    s32 base = base_status ? (s32)(base_status - g.meta) : -1;
    s32 update = update_status ? (s32)(update_status - g.meta) : -1;
    for (s32 i = 0; i < g.meta_count && base < 0; ++i) {
        /* Keep a base NS lists without storage as before: the export
           routes still look it up through NCM. */
        if (g.meta[i].meta_type == NcmContentMetaType_Application) base = i;
    }
    for (s32 i = 0; i < g.meta_count; ++i) {
        if (g.meta[i].meta_type == NcmContentMetaType_Patch &&
            &g.meta[i] != update_status)
            log_line("content-update-ignored id=%016llX version=%u storage=%u",
                     (unsigned long long)g.meta[i].application_id,
                     g.meta[i].version, g.meta[i].storageID);
    }

    bool game_card = base >= 0 &&
                     g.applications[g.selected].base_storage ==
                         NcmStorageId_GameCard;
    if (game_card) {
        /* An update's RomFS is a delta on top of the base RomFS, so it can
           only be read merged with the base. Offer the merged game, plus the
           untouched game card as an option. Match Switch 2 23.0.1 ns
           supersession rules: a Patch is active when update.version >
           base.version, OR base has Compacted attribute (0x04), OR the Patch
           upgrades to Switch 2 platform / 0400... */
        const bool update_newer =
            update >= 0 &&
            patch_is_active_over_base(&g.meta[base], &g.meta[update]);
        if (update_newer) add_content_choice(CONTENT_GAME, base, update, true);
        add_content_choice(CONTENT_BASE, base, -1, !update_newer);
    } else if (base >= 0) {
        const bool update_active =
            update >= 0 &&
            patch_is_active_over_base(&g.meta[base], &g.meta[update]);
        add_content_choice(CONTENT_GAME, base, update_active ? update : -1,
                           true);
    } else if (update >= 0) {
        add_content_choice(CONTENT_GAME, update, update, true);
    }

    for (s32 i = 0; i < g.meta_count; ++i) {
        const NsApplicationContentMetaStatus *status = &g.meta[i];
        if (status->meta_type == NcmContentMetaType_DataPatch) {
            /* Like a game update, a DLC update only holds changes on top of
               its DLC: it is merged into its DLC's row, never offered alone. */
            log_line("content-dlc-update id=%016llX version=%u storage=%u",
                     (unsigned long long)status->application_id,
                     status->version, status->storageID);
            continue;
        }
        if (status->meta_type != NcmContentMetaType_AddOnContent) continue;
        if (status->storageID == NcmStorageId_None) {
            /* Listed by NS but not installed, and not on the inserted card. */
            log_line("content-dlc-unavailable id=%016llX",
                     (unsigned long long)status->application_id);
            continue;
        }
        const NsApplicationContentMetaStatus *dlc_update =
            find_dlc_update(status);
        const bool preselect = is_required_aoc_id(status->application_id);
        if (preselect)
            log_line("content-dlc-preselect id=%016llX reason=nacp-required-aoc",
                     (unsigned long long)status->application_id);
        add_content_choice(CONTENT_DLC, i,
                           dlc_update ? (s32)(dlc_update - g.meta) : -1,
                           preselect);
    }
    log_line("content-choices count=%d base=%d update=%d game-card=%u",
             g.choice_count, base, update, game_card);
}

static void load_selected_icon(Application *app) {
    uiClearImage();
    g.selected_icon_loaded = false;
    if (!g.ns_active) return;

    if (g.control_icon_size) {
        g.selected_icon_loaded = uiSetJpegImage(
            g.control_icon, g.control_icon_size);
        log_line("details-icon title=%016llX source=content size=%zu loaded=%u",
                 (unsigned long long)app->record.application_id,
                 g.control_icon_size, g.selected_icon_loaded);
        if (g.selected_icon_loaded) return;
    }

    u64 actual_size = 0;
    Result result = nsGetApplicationControlData(
        NsApplicationControlSource_Storage, app->record.application_id,
        &g.control_data, sizeof(g.control_data), &actual_size);
    if (R_FAILED(result) && hosversionAtLeast(19, 0, 0)) {
        u32 unknown = 0;
        result = nsGetApplicationControlData2(
            NsApplicationControlSource_Storage, app->record.application_id,
            &g.control_data, sizeof(g.control_data), 0, 1,
            &actual_size, &unknown);
    }
    size_t icon_size = actual_size > sizeof(NacpStruct)
        ? (size_t)(actual_size - sizeof(NacpStruct)) : 0;
    if (icon_size > sizeof(g.control_data.icon))
        icon_size = sizeof(g.control_data.icon);
    bool loaded = R_SUCCEEDED(result) &&
                  uiSetJpegImage(g.control_data.icon, icon_size);
    g.selected_icon_loaded = loaded;
    log_line("details-icon title=%016llX source=ns result=0x%08x size=%zu loaded=%u",
             (unsigned long long)app->record.application_id,
             result, icon_size, loaded);
}

static bool load_grid_icon(Application *app, int slot) {
    u64 actual_size = 0;
    Result result = nsGetApplicationControlData(
        NsApplicationControlSource_Storage, app->record.application_id,
        &g.control_data, sizeof(g.control_data), &actual_size);
    if (R_FAILED(result) && hosversionAtLeast(19, 0, 0)) {
        u32 unknown = 0;
        result = nsGetApplicationControlData2(
            NsApplicationControlSource_Storage, app->record.application_id,
            &g.control_data, sizeof(g.control_data), 0, 1,
            &actual_size, &unknown);
    }
    size_t icon_size = actual_size > sizeof(NacpStruct)
        ? (size_t)(actual_size - sizeof(NacpStruct)) : 0;
    if (icon_size > sizeof(g.control_data.icon))
        icon_size = sizeof(g.control_data.icon);
    bool loaded = R_SUCCEEDED(result) && icon_size &&
                  uiSetJpegThumbnail(slot, g.control_data.icon, icon_size);
    const char *source = "ns";

    if (!loaded) {
        result = load_control_from_content(app);
        source = "content";
        loaded = R_SUCCEEDED(result) && g.control_icon_size &&
                 uiSetJpegThumbnail(slot, g.control_icon,
                                    g.control_icon_size);
    }
    log_line("grid-icon slot=%d title=%016llX source=%s result=0x%08x size=%zu loaded=%u",
             slot, (unsigned long long)app->record.application_id,
             source, result,
             source[0] == 'n' ? icon_size : g.control_icon_size, loaded);
    return loaded;
}

void load_grid_icons(void) {
    if (!g.title_grid || g.count <= 0) return;
    s32 first = (g.selected / ROWS_PER_PAGE) * ROWS_PER_PAGE;
    if (g.grid_icon_first == first) return;

    uiClearThumbnails();
    memset(g.grid_icon_loaded, 0, sizeof(g.grid_icon_loaded));
    g.grid_icon_first = first;
    s32 last = first + ROWS_PER_PAGE;
    if (last > g.count) last = g.count;
    for (s32 i = first; i < last; ++i) {
        int slot = i - first;
        g.grid_icon_loaded[slot] = load_grid_icon(&g.applications[i], slot);
    }
}

static bool meta_belongs_to_app(u64 owner_id, u64 app_id) {
    if (owner_id == app_id) return true;
    const u64 title_mask = 0x00fffffffffff000ULL;
    const u8 app_prefix = (u8)(app_id >> 56);
    const u8 owner_prefix = (u8)(owner_id >> 56);
    return ((app_prefix == 0x01 && owner_prefix == 0x04) ||
            (app_prefix == 0x04 && owner_prefix == 0x01)) &&
           (owner_id & title_mask) == (app_id & title_mask);
}

static void add_unique_probe_id(u64 *ids, size_t *count, size_t capacity,
                                u64 id) {
    if (!id || *count >= capacity) return;
    for (size_t i = 0; i < *count; ++i)
        if (ids[i] == id) return;
    ids[(*count)++] = id;
}

static void upsert_ncm_meta(const NcmContentMetaKey *key, u8 storage_id,
                            const char *source) {
    if (!key || storage_id == NcmStorageId_None) return;
    for (s32 i = 0; i < g.meta_count; ++i) {
        if (g.meta[i].application_id == key->id &&
            g.meta[i].meta_type == key->type &&
            g.meta[i].storageID == storage_id) {
            if (key->version > g.meta[i].version)
                g.meta[i].version = key->version;
            return;
        }
    }
    for (s32 i = 0; i < g.meta_count; ++i) {
        if (g.meta[i].application_id == key->id &&
            g.meta[i].meta_type == key->type &&
            g.meta[i].storageID == NcmStorageId_None) {
            log_line("details-ncm-resolve source=%s id=%016llX type=%u storage=%u ns-version=%u ncm-version=%u install=%u",
                     source, (unsigned long long)key->id, key->type,
                     storage_id, g.meta[i].version, key->version,
                     key->install_type);
            g.meta[i].storageID = storage_id;
            g.meta[i].version = key->version;
            return;
        }
    }
    if (g.meta_count >= MAX_META_STATUS) return;
    g.meta[g.meta_count++] = (NsApplicationContentMetaStatus){
        .meta_type = key->type,
        .storageID = storage_id,
        .version = key->version,
        .application_id = key->id,
    };
    log_line("details-ncm-supplement source=%s id=%016llX type=%u storage=%u version=%u install=%u",
             source, (unsigned long long)key->id, key->type, storage_id,
             key->version, key->install_type);
}

/* Switch 2 23.0.1 nsListApplicationContentMetaStatus returns storageID=0 for
   GameCard-only metas and omits some Patch/AOC entries when merging records.
   Resolve storageID=0 entries across GameCard/SdCard/BuiltInUser and directly
   query NCM for Patch, AddOnContent, and DataPatch belonging to this
   application. */
static void resolve_and_supplement_meta_from_ncm(const Application *app) {
    Result result = ncmInitialize();
    log_result("details-ncm-initialize", result);
    if (R_FAILED(result)) return;

    const u64 app_id = app->record.application_id;
    const u8 storages[] = {
        NcmStorageId_GameCard,
        NcmStorageId_SdCard,
        NcmStorageId_BuiltInUser,
    };
    const NcmContentMetaType list_types[] = {
        NcmContentMetaType_Patch,
        NcmContentMetaType_AddOnContent,
        NcmContentMetaType_DataPatch,
    };

    /* Direct Patch key candidates shared across all storages: standard |0x800,
       0400 companion, and any base CNMT GetPatchContentMetaId discovered in
       Pass 1. */
    u64 patch_ids[8] = {0};
    size_t patch_id_count = 0;
    add_unique_probe_id(patch_ids, &patch_id_count, 8,
                        (app_id & ~0xfffULL) | 0x800ULL);
    if ((app_id >> 56) == 0x01) {
        add_unique_probe_id(
            patch_ids, &patch_id_count, 8,
            0x0400000000000000ULL |
                ((app_id & 0x00fffffffffff000ULL) | 0x800ULL));
    }

    bool db_available[sizeof(storages)] = {false};

    /* Pass 1: resolve storageID=0, collect GetPatchContentMetaId from every
       base storage, and run ListApplication for Patch/AddOnContent/DataPatch. */
    for (size_t s = 0; s < sizeof(storages); ++s) {
        const u8 storage_id = storages[s];
        NcmContentMetaDatabase database = {0};
        result = ncmOpenContentMetaDatabase(&database, storage_id);
        log_line("details-ncm-open storage=%u result=0x%08x",
                 storage_id, result);
        if (R_FAILED(result)) continue;
        db_available[s] = true;

        /* 1. Resolve any existing NS entry with storageID == None. */
        for (s32 i = 0; i < g.meta_count; ++i) {
            NsApplicationContentMetaStatus *status = &g.meta[i];
            if (status->storageID != NcmStorageId_None) continue;
            NcmContentMetaKey key = {0};
            Result key_result = ncmContentMetaDatabaseGetLatestContentMetaKey(
                &database, &key, status->application_id);
            const bool match = R_SUCCEEDED(key_result) &&
                               key.type == status->meta_type;
            log_line("details-ncm-probe storage=%u id=%016llX type=%u result=0x%08x found-type=%u install=%u ns-version=%u ncm-version=%u match=%u",
                     storage_id, (unsigned long long)status->application_id,
                     status->meta_type, key_result,
                     R_SUCCEEDED(key_result) ? key.type : 0,
                     R_SUCCEEDED(key_result) ? key.install_type : 0,
                     status->version,
                     R_SUCCEEDED(key_result) ? key.version : 0, match);
            if (!match) continue;
            status->storageID = storage_id;
            status->version = key.version;
        }

        /* 2. Collect base CNMT's GetPatchContentMetaId so Pass 2 can probe
              it on every storage (e.g. GameCard base + SD/NAND patch). */
        NcmContentMetaKey base_key = {0};
        if (R_SUCCEEDED(ncmContentMetaDatabaseGetLatestContentMetaKey(
                &database, &base_key, app_id)) &&
            base_key.type == NcmContentMetaType_Application) {
            u64 ncm_patch_id = 0;
            if (R_SUCCEEDED(ncmContentMetaDatabaseGetPatchContentMetaId(
                    &database, &ncm_patch_id, &base_key)) &&
                ncm_patch_id) {
                add_unique_probe_id(patch_ids, &patch_id_count, 8,
                                    ncm_patch_id);
            }
        }

        /* 3. ListApplication for Patch / AddOnContent / DataPatch owned by
              this application (recovers anything NS stripped). */
        for (size_t t = 0; t < sizeof(list_types) / sizeof(list_types[0]); ++t) {
            s32 cap = 512;
            s32 total = 0;
            s32 written = 0;
            NcmApplicationContentMetaKey *list =
                malloc((size_t)cap * sizeof(*list));
            if (!list) continue;
            Result list_res = ncmContentMetaDatabaseListApplication(
                &database, &total, &written, list, cap, list_types[t]);
            if (R_SUCCEEDED(list_res) && total > cap && total <= 8192) {
                NcmApplicationContentMetaKey *grown =
                    realloc(list, (size_t)total * sizeof(*list));
                if (grown) {
                    list = grown;
                    cap = total;
                    written = 0;
                    list_res = ncmContentMetaDatabaseListApplication(
                        &database, &total, &written, list, cap, list_types[t]);
                }
            }
            if (R_SUCCEEDED(list_res)) {
                if (written > cap) written = cap;
                for (s32 k = 0; k < written; ++k) {
                    if (meta_belongs_to_app(list[k].application_id, app_id))
                        upsert_ncm_meta(&list[k].key, storage_id, "list-app");
                }
            }
            free(list);
        }

        ncmContentMetaDatabaseClose(&database);
    }

    /* Pass 2: direct-probe all collected Patch IDs and every discovered
       AddOnContent's +0x800 DataPatch ID across all available storages. */
    const s32 discovered_count = g.meta_count;
    for (size_t s = 0; s < sizeof(storages); ++s) {
        if (!db_available[s]) continue;
        const u8 storage_id = storages[s];
        NcmContentMetaDatabase database = {0};
        if (R_FAILED(ncmOpenContentMetaDatabase(&database, storage_id)))
            continue;

        for (size_t p = 0; p < patch_id_count; ++p) {
            NcmContentMetaKey key = {0};
            if (R_SUCCEEDED(ncmContentMetaDatabaseGetLatestContentMetaKey(
                    &database, &key, patch_ids[p])) &&
                key.type == NcmContentMetaType_Patch) {
                upsert_ncm_meta(&key, storage_id, "patch-key");
            }
        }

        for (s32 i = 0; i < discovered_count; ++i) {
            if (g.meta[i].meta_type != NcmContentMetaType_AddOnContent)
                continue;
            NcmContentMetaKey key = {0};
            const u64 dp_id = g.meta[i].application_id + 0x800ULL;
            if (R_SUCCEEDED(ncmContentMetaDatabaseGetLatestContentMetaKey(
                    &database, &key, dp_id)) &&
                key.type == NcmContentMetaType_DataPatch) {
                upsert_ncm_meta(&key, storage_id, "datapatch-key");
            }
        }

        ncmContentMetaDatabaseClose(&database);
    }
    ncmExit();
}

void refresh_selected_programs(void) {
    const NsApplicationContentMetaStatus *prog_status = NULL;
    const NsApplicationContentMetaStatus *base_status = NULL;
    for (s32 i = 0; i < g.choice_count; ++i) {
        if (!g.choices[i].selected || g.choices[i].kind != CONTENT_GAME)
            continue;
        if (g.choices[i].update_index >= 0) {
            prog_status = &g.meta[g.choices[i].update_index];
            base_status = &g.meta[g.choices[i].meta_index];
        } else {
            prog_status = &g.meta[g.choices[i].meta_index];
        }
        break;
    }
    if (!prog_status) {
        for (s32 i = 0; i < g.choice_count; ++i) {
            if (!g.choices[i].selected || g.choices[i].kind != CONTENT_BASE)
                continue;
            prog_status = &g.meta[g.choices[i].meta_index];
            break;
        }
    }
    load_status_programs_with_base(prog_status, base_status, &g.game_programs);
    if (g.game_programs.count <= 1) {
        g.nup_program_index = PROGRAM_INDEX_AUTO;
    } else if (g.nup_program_index != PROGRAM_INDEX_AUTO &&
               g.nup_program_index != PROGRAM_INDEX_ALL) {
        bool found = false;
        for (int i = 0; i < g.game_programs.count; ++i)
            if (g.game_programs.indices[i] == g.nup_program_index) found = true;
        if (!found) g.nup_program_index = PROGRAM_INDEX_AUTO;
    }
}

void load_details(void) {
    if (g.count <= 0) return;
    Application *app = &g.applications[g.selected];
    if (app->metadata_loaded)
        memset(&g.control_data, 0, sizeof(g.control_data));
    load_metadata(app);
    g.meta_count = 0;
    g.meta_application_id = app->record.application_id;
    g.required_aoc_count = 0;
    memset(g.required_aoc_ids, 0, sizeof(g.required_aoc_ids));
    g.details_result = nsListApplicationContentMetaStatus(
        app->record.application_id, 0, g.meta, MAX_META_STATUS, &g.meta_count);
    if (R_FAILED(g.details_result)) g.meta_count = 0;
    if (g.meta_count > MAX_META_STATUS) g.meta_count = MAX_META_STATUS;
    for (s32 i = 0; i < g.meta_count; ++i) {
        log_line("details-ns-meta index=%d id=%016llX type=%u storage=%u version=%u",
                 i, (unsigned long long)g.meta[i].application_id,
                 g.meta[i].meta_type, g.meta[i].storageID, g.meta[i].version);
        if (g.meta[i].meta_type == NcmContentMetaType_Application &&
            g.meta[i].storageID == NcmStorageId_None && app->base_storage) {
            log_line("details-base-storage title=%016llX ns=%u inventory=%u ns-version=%u inventory-version=%u",
                     (unsigned long long)app->record.application_id,
                     g.meta[i].storageID, app->base_storage,
                     g.meta[i].version, app->base_version);
            g.meta[i].storageID = app->base_storage;
            /* NS does not know where this base lives, so its version may be
               stale too; NCM lookups need the version actually on storage. */
            g.meta[i].version = app->base_version;
        }
    }
    if (g.meta_count == 0 && app->base_storage) {
        g.meta[g.meta_count++] = (NsApplicationContentMetaStatus){
            .meta_type = NcmContentMetaType_Application,
            .storageID = app->base_storage,
            .version = app->base_version,
            .application_id = app->record.application_id,
        };
    }
    resolve_and_supplement_meta_from_ncm(app);
    if (R_FAILED(g.details_result) && g.meta_count > 0) g.details_result = 0;
    for (s32 i = 0; i < g.meta_count; ++i) {
        log_line("details-meta index=%d id=%016llX type=%u storage=%u version=%u",
                 i, (unsigned long long)g.meta[i].application_id,
                 g.meta[i].meta_type, g.meta[i].storageID, g.meta[i].version);
    }
    const NsApplicationContentMetaStatus *base_meta =
        find_program_status(NcmContentMetaType_Application);
    const NsApplicationContentMetaStatus *patch_meta =
        find_program_status(NcmContentMetaType_Patch);
    const bool patch_active = patch_is_active_over_base(base_meta, patch_meta);
    g.collect_required_aocs = true;
    set_control_base_only(patch_meta && !patch_active);
    Result current_control = load_control_from_content(app);
    set_control_base_only(false);
    g.collect_required_aocs = false;
    log_line("details-current-control title=%016llX result=0x%08x version=%s icon=%zu required-aocs=%zu",
             (unsigned long long)app->record.application_id,
             current_control, app->version[0] ? app->version : "(unavailable)",
             g.control_icon_size, g.required_aoc_count);
    g.content_cursor = 0;
    build_content_choices();
    g.nup_program_index = PROGRAM_INDEX_AUTO;
    refresh_selected_programs();
    /* Tell before the dump whether the installed update can be included,
       so nobody waits for a dump that cannot contain it. */
    g.update_check = UPDATE_CHECK_NONE;
    g.update_popup = false;
    for (s32 i = 0; i < g.choice_count; ++i) {
        if (g.choices[i].kind != CONTENT_GAME ||
            g.choices[i].update_index < 0)
            continue;
        draw_busy("Checking the installed update",
                  "Testing whether this game's update can be read...");
        check_game_update();
        g.update_popup = g.update_check == UPDATE_CHECK_BASE_ONLY ||
                         g.update_check == UPDATE_CHECK_FAILS;
        break;
    }
    load_selected_icon(app);
    g.screen = SCREEN_DETAILS;
    log_line("details title=%016llX result=0x%08x count=%d",
             (unsigned long long)app->record.application_id,
             g.details_result, g.meta_count);
}

/* NUP application metadata (SPEC §5; type numbers in nup.h) ---------------- */

/* NACP language index -> BCP-47 tag (SPEC Appendix B + Switch 2 pl/th). */
static const char *const g_nacp_language_tags[] = {
    "en-us", "en-gb", "ja", "fr", "de", "es-419", "es", "it",
    "nl", "fr-ca", "pt", "ru", "ko", "zh-hant", "zh-hans", "pt-br",
    "pl", "th",
};

typedef struct {
    uint8_t *data;
    size_t size;
    size_t capacity;
    bool failed;
} MetaBuffer;

static void meta_append(MetaBuffer *buffer, const void *data, size_t size) {
    if (buffer->failed || !size) return;
    if (buffer->size + size > buffer->capacity) {
        size_t capacity = buffer->capacity ? buffer->capacity : 4096;
        while (capacity < buffer->size + size) capacity *= 2;
        uint8_t *grown = realloc(buffer->data, capacity);
        if (!grown) {
            buffer->failed = true;
            return;
        }
        buffer->data = grown;
        buffer->capacity = capacity;
    }
    memcpy(buffer->data + buffer->size, data, size);
    buffer->size += size;
}

static void meta_tlv(MetaBuffer *buffer, uint16_t type, const void *data,
                     uint32_t size) {
    const uint8_t header[8] = {
        (uint8_t)type, (uint8_t)(type >> 8), 0, 0,
        (uint8_t)size, (uint8_t)(size >> 8), (uint8_t)(size >> 16),
        (uint8_t)(size >> 24),
    };
    meta_append(buffer, header, sizeof(header));
    meta_append(buffer, data, size);
}

static bool build_app_meta(bool include_version, u8 program_index,
                           uint8_t **out_meta, size_t *out_size,
                           AppControlFiles *files);

void free_app_control_files(AppControlFiles *files) {
    free(files->storage);
    memset(files, 0, sizeof(*files));
}

/* control.nacp, then every icon the control data has under its own name.
   Without a per-language icon list (NS route), the one icon is written as
   the American English one. */
static void collect_control_files(AppControlFiles *files,
                                  const NacpStruct *nacp,
                                  const uint8_t *icon, size_t icon_size) {
    memset(files, 0, sizeof(*files));
    const bool icons = !g.icons_disabled;
    size_t total = nacp ? sizeof(*nacp) : 0;
    if (icons && g_control_icon_count) {
        for (int i = 0; i < g_control_icon_count; ++i)
            total += g_control_icons[i].size;
    } else if (icons) {
        total += icon_size;
    }
    if (!total) return;
    files->storage = malloc(total);
    if (!files->storage) {
        log_line("control-files-alloc-failed size=%zu", total);
        return;
    }
    size_t at = 0;
    if (nacp) {
        NupControlFile *file = &files->files[files->count++];
        snprintf(file->name, sizeof(file->name), "control.nacp");
        memcpy(files->storage + at, nacp, sizeof(*nacp));
        file->data = files->storage + at;
        file->size = sizeof(*nacp);
        at += sizeof(*nacp);
    }
    for (int i = 0; icons && i < g_control_icon_count &&
                    files->count < NUP_MAX_CONTROL_FILES; ++i) {
        NupControlFile *file = &files->files[files->count++];
        snprintf(file->name, sizeof(file->name), "icon_%.47s.dat",
                 g_control_icons[i].language);
        memcpy(files->storage + at, g_control_icons[i].data,
               g_control_icons[i].size);
        file->data = files->storage + at;
        file->size = (uint32_t)g_control_icons[i].size;
        at += g_control_icons[i].size;
    }
    if (icons && !g_control_icon_count && icon_size) {
        NupControlFile *file = &files->files[files->count++];
        snprintf(file->name, sizeof(file->name), "icon_AmericanEnglish.dat");
        memcpy(files->storage + at, icon, icon_size);
        file->data = files->storage + at;
        file->size = (uint32_t)icon_size;
    }
}

bool build_nup_app_meta(bool include_version, u8 program_index,
                        uint8_t **out_meta, size_t *out_size,
                        AppControlFiles *files) {
    *out_meta = NULL;
    *out_size = 0;
    if (files) memset(files, 0, sizeof(*files));
    if (g.count <= 0) return false;
    if (!program_index && include_version)
        return build_app_meta(include_version, 0, out_meta, out_size, files);

    /* Another program's control (or a base-only control when an update is
       installed) replaces the title, version, and NACP the details screen
       shows, so keep and restore them. */
    Application *app = &g.applications[g.selected];
    char title[sizeof(app->title)];
    char version[sizeof(app->version)];
    memcpy(title, app->title, sizeof(title));
    memcpy(version, app->version, sizeof(version));
    NacpStruct *nacp = malloc(sizeof(*nacp));
    if (nacp) memcpy(nacp, &g.control_data.nacp, sizeof(*nacp));
    bool built = build_app_meta(include_version, program_index, out_meta,
                                out_size, files);
    memcpy(app->title, title, sizeof(title));
    memcpy(app->version, version, sizeof(version));
    if (nacp) {
        memcpy(&g.control_data.nacp, nacp, sizeof(*nacp));
        free(nacp);
    }
    return built;
}

static bool build_app_meta(bool include_version, u8 program_index,
                           uint8_t **out_meta, size_t *out_size,
                           AppControlFiles *files) {
    Application *app = &g.applications[g.selected];

    /* The content route works for Switch 2 titles; NS for older ones.
       Switch 2 Editions keep a control per program (id offset). When
       exporting base-only (include_version == false), read the base
       Application Control NCA so NACP matches the base binary. */
    const uint8_t *icon = NULL;
    size_t icon_size = 0;
    bool nacp_valid = false;
    const NsApplicationContentMetaStatus *base_meta =
        find_program_status(NcmContentMetaType_Application);
    const NsApplicationContentMetaStatus *patch_meta =
        find_program_status(NcmContentMetaType_Patch);
    const bool use_base_control =
        !include_version ||
        (patch_meta && !patch_is_active_over_base(base_meta, patch_meta));
    g_capture_control_icons = true;
    set_control_base_only(use_base_control);
    set_control_id_offset(program_index);
    Result result = load_control_from_content(app);
    if (R_FAILED(result) && program_index) {
        free_control_icons();
        set_control_id_offset(0);
        result = load_control_from_content(app);
    }
    set_control_id_offset(0);
    set_control_base_only(false);
    g_capture_control_icons = false;
    if (R_FAILED(result)) free_control_icons();
    if (R_SUCCEEDED(result)) {
        nacp_valid = true;
        if (g.control_icon && g.control_icon_size) {
            icon = g.control_icon;
            icon_size = g.control_icon_size;
        }
        /* The default icon (TLV 0x0003) is the American English one. */
        for (int i = 0; i < g_control_icon_count; ++i) {
            if (strcmp(g_control_icons[i].language, "AmericanEnglish"))
                continue;
            icon = g_control_icons[i].data;
            icon_size = g_control_icons[i].size;
        }
    }
    if (!icon && (include_version || !nacp_valid)) {
        NsApplicationControlData *ns_control = calloc(1, sizeof(*ns_control));
        u64 actual = 0;
        Result ns_result = MAKERESULT(Module_Libnx, LibnxError_NotFound);
        if (ns_control) {
            if (program_index && hosversionAtLeast(19, 0, 0)) {
                u32 unknown = 0;
                ns_result = nsGetApplicationControlData2(
                    NsApplicationControlSource_Storage,
                    app->record.application_id,
                    ns_control, sizeof(*ns_control), 0, program_index,
                    &actual, &unknown);
            }
            if (R_FAILED(ns_result)) {
                ns_result = nsGetApplicationControlData(
                    NsApplicationControlSource_Storage,
                    app->record.application_id,
                    ns_control, sizeof(*ns_control), &actual);
            }
            if (R_FAILED(ns_result) && !program_index &&
                hosversionAtLeast(19, 0, 0)) {
                u32 unknown = 0;
                ns_result = nsGetApplicationControlData2(
                    NsApplicationControlSource_Storage,
                    app->record.application_id,
                    ns_control, sizeof(*ns_control), 0, 1,
                    &actual, &unknown);
            }
            if (R_SUCCEEDED(ns_result) && actual >= sizeof(ns_control->nacp)) {
                if (!nacp_valid) {
                    memcpy(&g.control_data.nacp, &ns_control->nacp,
                           sizeof(g.control_data.nacp));
                    nacp_valid = true;
                }
                size_t size = (size_t)(actual - sizeof(ns_control->nacp));
                if (size > sizeof(g.control_data.icon))
                    size = sizeof(g.control_data.icon);
                if (size) {
                    memcpy(g.control_data.icon, ns_control->icon, size);
                    icon = g.control_data.icon;
                    icon_size = size;
                }
            }
            free(ns_control);
        }
    }
    NacpStruct *nacp = &g.control_data.nacp;

    /* Per-language names: plain (16 entries) in older NACPs, zlib-compressed
       (32 entries) when titles_data_format is 1. */
    NacpLanguageEntry *entries = NULL;
    NacpLanguageEntry *inflated = NULL;
    int entry_count = 0;
    if (nacp_valid && nacp->titles_data_format == 1) {
        const size_t compressed_size = nacp->lang_data.compressed_data.buffer_size;
        const size_t output_size = 32 * sizeof(NacpLanguageEntry);
        if (compressed_size > 0 &&
            compressed_size <= sizeof(nacp->lang_data.compressed_data.buffer)) {
            inflated = calloc(1, output_size);
        }
        if (inflated) {
            z_stream stream = {0};
            stream.next_in = nacp->lang_data.compressed_data.buffer;
            stream.avail_in = (uInt)compressed_size;
            stream.next_out = (Bytef *)inflated;
            stream.avail_out = output_size;
            int zresult = inflateInit2(&stream, -15);
            if (zresult == Z_OK) zresult = inflate(&stream, Z_FINISH);
            inflateEnd(&stream);
            if (zresult == Z_STREAM_END) {
                entries = inflated;
                entry_count = 32;
            }
        }
    } else if (nacp_valid) {
        entries = nacp->lang_data.lang;
        entry_count = (int)(sizeof(nacp->lang_data.lang) /
                            sizeof(nacp->lang_data.lang[0]));
    }

    const NacpLanguageEntry *primary = NULL;
    for (int i = 0; entries && i < entry_count && !primary; ++i)
        if (entries[i].name[0]) primary = &entries[i];

    MetaBuffer buffer = {0};
    if (nacp_valid)
        meta_tlv(&buffer, NUP_TLV_NACP, nacp, sizeof(*nacp));
    if (icon_size) meta_tlv(&buffer, NUP_TLV_ICON, icon, (uint32_t)icon_size);
    size_t version_length = nacp_valid
        ? strnlen(nacp->display_version, sizeof(nacp->display_version)) : 0;
    if (include_version && version_length)
        meta_tlv(&buffer, NUP_TLV_DISPLAY_VERSION, nacp->display_version,
                 (uint32_t)version_length);
    if (primary) {
        meta_tlv(&buffer, NUP_TLV_TITLE_NAME, primary->name,
                 (uint32_t)strnlen(primary->name, sizeof(primary->name)));
    } else if (app->title[0]) {
        meta_tlv(&buffer, NUP_TLV_TITLE_NAME, app->title, (uint32_t)strlen(app->title));
    }
    if (primary && primary->author[0])
        meta_tlv(&buffer, NUP_TLV_PUBLISHER, primary->author,
                 (uint32_t)strnlen(primary->author, sizeof(primary->author)));

    /* Localized titles: lang_len, lang, data_len (u32 LE), data. */
    MetaBuffer localized = {0};
    int languages = 0;
    const int tag_count =
        (int)(sizeof(g_nacp_language_tags) / sizeof(g_nacp_language_tags[0]));
    const int localized_count =
        entry_count < tag_count ? entry_count : tag_count;
    for (int i = 0; entries && i < localized_count; ++i) {
        size_t length = strnlen(entries[i].name, sizeof(entries[i].name));
        if (!length) continue;
        const char *tag = g_nacp_language_tags[i];
        const uint8_t tag_length = (uint8_t)strlen(tag);
        const uint8_t size[4] = {
            (uint8_t)length, (uint8_t)(length >> 8), (uint8_t)(length >> 16),
            (uint8_t)(length >> 24),
        };
        meta_append(&localized, &tag_length, 1);
        meta_append(&localized, tag, tag_length);
        meta_append(&localized, size, sizeof(size));
        meta_append(&localized, entries[i].name, length);
        ++languages;
    }
    if (languages && !localized.failed)
        meta_tlv(&buffer, NUP_TLV_LOCALIZED_TITLES, localized.data, (uint32_t)localized.size);
    free(localized.data);
    free(inflated);

    /* Localized icons: the same record layout, with the image bytes. */
    MetaBuffer localized_icons = {0};
    int icon_languages = 0;
    for (int i = 0; !g.icons_disabled && i < g_control_icon_count; ++i) {
        const ControlIcon *control_icon = &g_control_icons[i];
        /* A language without a known tag keeps its name as a BCP-47
           private-use tag (x-...), so no icon is left out. */
        char private_tag[64];
        const char *tag = nupLanguageTag(control_icon->language);
        if (!tag) {
            int at = snprintf(private_tag, sizeof(private_tag), "x-");
            for (const char *c = control_icon->language;
                 *c && at < (int)sizeof(private_tag) - 1; ++c)
                private_tag[at++] = (*c >= 'A' && *c <= 'Z')
                    ? (char)(*c - 'A' + 'a') : *c;
            private_tag[at] = 0;
            tag = private_tag;
            log_line("nup-meta-icon-private-tag language=%s tag=%s",
                     control_icon->language, tag);
        }
        const uint8_t tag_length = (uint8_t)strlen(tag);
        const uint32_t length = (uint32_t)control_icon->size;
        const uint8_t size[4] = {
            (uint8_t)length, (uint8_t)(length >> 8), (uint8_t)(length >> 16),
            (uint8_t)(length >> 24),
        };
        meta_append(&localized_icons, &tag_length, 1);
        meta_append(&localized_icons, tag, tag_length);
        meta_append(&localized_icons, size, sizeof(size));
        meta_append(&localized_icons, control_icon->data, length);
        ++icon_languages;
    }
    if (icon_languages && !localized_icons.failed)
        meta_tlv(&buffer, NUP_TLV_LOCALIZED_ICONS, localized_icons.data,
                 (uint32_t)localized_icons.size);
    free(localized_icons.data);

    log_line("nup-meta title=%016llX program=%u base-only=%u content=0x%08x nacp=%u icon=%zu version=%u languages=%d icons=%d size=%zu failed=%u",
             (unsigned long long)app->record.application_id, program_index,
             (unsigned)!include_version, result,
             nacp_valid, icon_size, include_version && version_length,
             languages, icon_languages, buffer.size, buffer.failed);
    if (files)
        collect_control_files(files, nacp_valid ? nacp : NULL,
                              icon, icon_size);
    free_control_icons();
    if (buffer.failed || !buffer.size) {
        free(buffer.data);
        return false;
    }
    *out_meta = buffer.data;
    *out_size = buffer.size;
    return true;
}
