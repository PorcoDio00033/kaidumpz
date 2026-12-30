#include "app_internal.h"
#include <switch/crypto/sha256.h>

/* Installed-content resolution plus ExeFS and RomFS access. */

/* NCM content lookup ----------------------------------------------------- */

Result open_data_storage_by_path(FsStorage *out, const char *path,
                                 FsContentAttributes attributes,
                                 u32 proxy_type) {
    const struct {
        u8 attributes;
        u8 padding[3];
        u32 filesystem_type;
    } input = {
        attributes,
        {0},
        proxy_type,
    };
    char send_path[FS_MAX_PATH] = {0};
    size_t path_length = strnlen(path, sizeof(send_path));
    if (path_length >= sizeof(send_path))
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    memcpy(send_path, path, path_length + 1);
    Service *fsp = fsGetServiceSession();
    serviceAssumeDomain(fsp);
    return serviceDispatchIn(fsp, 206, input,
        .buffer_attrs = { SfBufferAttr_HipcPointer | SfBufferAttr_In },
        .buffers = { { send_path, sizeof(send_path) } },
        .out_num_objects = 1,
        .out_objects = &out->s,
    );
}

static Result get_content_attributes(NcmContentMetaDatabase *database,
                                     const NcmContentMetaKey *key,
                                     const NcmContentId *content_id,
                                     u8 content_type, u8 *out_attributes) {
    NcmContentInfo infos[64] = {0};
    s32 written = 0;
    Result result = ncmContentMetaDatabaseListContentInfo(
        database, &written, infos, 64, key, 0);
    if (R_FAILED(result)) return result;
    if (written > 64) written = 64;
    for (s32 i = 0; i < written; ++i) {
        if (infos[i].content_type == content_type &&
            !memcmp(&infos[i].content_id, content_id, sizeof(*content_id))) {
            *out_attributes = infos[i].attr & 0x0f;
            return 0;
        }
    }
    return MAKERESULT(Module_Libnx, LibnxError_NotFound);
}

/* Titles such as Switch 2 Editions carry more than one Program (the original
   game at index 0 and a native program at a higher index). When set, every
   Program lookup below selects exactly this index instead of the platform's
   preferred one. -1 restores the automatic choice. */
static int g_program_index_override = -1;

void set_program_index_override(int program_index) {
    g_program_index_override = program_index;
    log_line("program-index-override index=%d", program_index);
}

static Result select_installed_content(
    NcmContentMetaDatabase *database, u8 storage_id,
    const NcmContentMetaKey *key, u8 content_type,
    NcmContentId *out_content_id, u8 *out_attributes,
    u8 *out_platform, u8 *out_id_offset) {
    *out_attributes = 0;
    *out_platform = 0xff;
    *out_id_offset = 0;

    if (content_type == NcmContentType_Program &&
        g_program_index_override >= 0) {
        NcmContentInfo infos[64] = {0};
        s32 written = 0;
        Result list_result = ncmContentMetaDatabaseListContentInfo(
            database, &written, infos, 64, key, 0);
        if (R_SUCCEEDED(list_result)) {
            if (written > 64) written = 64;
            list_result = MAKERESULT(Module_Libnx, LibnxError_NotFound);
            for (s32 i = 0; i < written; ++i) {
                if (infos[i].content_type != content_type ||
                    infos[i].id_offset != g_program_index_override)
                    continue;
                *out_content_id = infos[i].content_id;
                *out_attributes = infos[i].attr & 0x0f;
                *out_id_offset = infos[i].id_offset;
                list_result = 0;
                break;
            }
        }
        log_line("selected-content-variant id=%016llX forced-id-offset=%d attributes=%u result=0x%08x",
                 (unsigned long long)key->id, g_program_index_override,
                 *out_attributes, list_result);
        return list_result;
    }

    Result platform_result = ncmContentMetaDatabaseGetPlatform(
        database, out_platform, key);
    if (R_FAILED(platform_result)) {
        log_line("selected-content-platform id=%016llX result=0x%08x",
                 (unsigned long long)key->id, platform_result);
    }

    /*
     * Switch 2 Edition content metadata can contain both the Switch 1 Program
     * at index 0 and a native Switch 2 Program at the platform offset (1).
     * Pure Switch 2 multi-program titles also report platform == 1 even though
     * Program 0 is already a Switch 2 program, so only prefer the platform
     * offset when Program 0 is not already a Switch 2 program.
     */
    if (content_type == NcmContentType_Program &&
        R_SUCCEEDED(platform_result)) {
        NcmContentInfo infos[64] = {0};
        s32 written = 0;
        Result list_result = ncmContentMetaDatabaseListContentInfo(
            database, &written, infos, 64, key, 0);
        if (R_SUCCEEDED(list_result)) {
            if (written > 64) written = 64;
            s32 first = -1;
            s32 index_zero = -1;
            s32 matching_platform = -1;
            s32 program_count = 0;
            for (s32 i = 0; i < written; ++i) {
                if (infos[i].content_type != content_type) continue;
                ++program_count;
                if (first < 0) first = i;
                if (infos[i].id_offset == 0 && index_zero < 0) index_zero = i;
                if (infos[i].id_offset == *out_platform &&
                    matching_platform < 0) {
                    matching_platform = i;
                }
            }

            const s32 primary = index_zero >= 0 ? index_zero : first;
            bool prefer_platform =
                matching_platform >= 0 &&
                (program_count == 1 || matching_platform == primary);
            if (!prefer_platform && matching_platform >= 0 && primary >= 0) {
                if (!is_switch2_title(key->id)) {
                    prefer_platform = true;
                } else {
                    NcmContentStorage check_storage = {0};
                    u64 primary_runtime_id = 0;
                    if (R_SUCCEEDED(ncmOpenContentStorage(&check_storage,
                                                          storage_id))) {
                        Result pid_res = ncmContentStorageGetProgramId(
                            &check_storage, &primary_runtime_id,
                            &infos[primary].content_id,
                            (FsContentAttributes)(infos[primary].attr & 0x0f));
                        ncmContentStorageClose(&check_storage);
                        if (R_SUCCEEDED(pid_res) && primary_runtime_id != 0 &&
                            !is_switch2_program_id(primary_runtime_id)) {
                            prefer_platform = true;
                        }
                    }
                }
            }

            s32 selected = prefer_platform ? matching_platform : primary;
            if (selected >= 0) {
                *out_content_id = infos[selected].content_id;
                *out_attributes = infos[selected].attr & 0x0f;
                *out_id_offset = infos[selected].id_offset;
                log_line("selected-content-variant id=%016llX platform=%u id-offset=%u attributes=%u candidates=%d match=%u",
                         (unsigned long long)key->id, *out_platform,
                         *out_id_offset, *out_attributes, written,
                         prefer_platform);
                return 0;
            }
        } else {
            log_line("selected-content-list id=%016llX result=0x%08x",
                     (unsigned long long)key->id, list_result);
        }
    }

    Result result = ncmContentMetaDatabaseGetContentIdByType(
        database, out_content_id, key, content_type);
    if (R_SUCCEEDED(result))
        result = get_content_attributes(database, key, out_content_id,
                                        content_type, out_attributes);
    log_line("selected-content-variant id=%016llX platform=%u id-offset=%u attributes=%u fallback=1 result=0x%08x",
             (unsigned long long)key->id, *out_platform, *out_id_offset,
             *out_attributes, result);
    return result;
}

static void bytes_to_hex(char *output, size_t output_size,
                         const void *input, size_t input_size) {
    const u8 *bytes = input;
    if (!output_size) return;
    size_t at = 0;
    for (size_t i = 0; i < input_size && at + 2 < output_size; ++i) {
        int written = snprintf(output + at, output_size - at, "%02X", bytes[i]);
        if (written != 2) break;
        at += 2;
    }
    output[at] = 0;
}

static Result resolve_location_path(Service *resolver, u32 command, u64 id,
                                    char *path, u8 attributes[16]) {
    struct {
        u8 attributes[16];
    } output = {{0}};
    Result result = serviceDispatchInOut(resolver, command, id, output,
        .buffer_attrs = {
            SfBufferAttr_HipcPointer | SfBufferAttr_Out |
            SfBufferAttr_FixedSize,
        },
        .buffers = { { path, FS_MAX_PATH } },
    );
    if (R_SUCCEEDED(result))
        memcpy(attributes, output.attributes, sizeof(output.attributes));
    return result;
}

static void log_location_resolvers(const char *label, u8 storage_id,
                                   u64 application_id, u64 runtime_id) {
    Result result = lrInitialize();
    log_result("exefs-diagnostic-lr-initialize", result);
    if (R_FAILED(result)) return;

    LrLocationResolver resolver = {0};
    result = lrOpenLocationResolver((NcmStorageId)storage_id, &resolver);
    log_line("exefs-diagnostic-lr-open label=%s storage=%u result=0x%08x",
             label, storage_id, result);
    if (R_SUCCEEDED(result)) {
        const u64 ids[] = {application_id, runtime_id};
        const char *kinds[] = {"application", "runtime"};
        for (size_t i = 0; i < 2; ++i) {
            if (i && ids[i] == ids[0]) continue;
            char path[FS_MAX_PATH] = {0};
            u8 path_attributes[16] = {0};
            Result path_result = resolve_location_path(
                &resolver.s, 0, ids[i], path, path_attributes);
            char attributes_hex[sizeof(path_attributes) * 2 + 1];
            bytes_to_hex(attributes_hex, sizeof(attributes_hex),
                         path_attributes, sizeof(path_attributes));
            log_line("exefs-diagnostic-lr-path label=%s kind=%s id=%016llX result=0x%08x attributes=%s path=%s",
                     label, kinds[i], (unsigned long long)ids[i], path_result,
                     attributes_hex,
                     R_SUCCEEDED(path_result) ? path : "(unavailable)");

            memset(path, 0, sizeof(path));
            memset(path_attributes, 0, sizeof(path_attributes));
            path_result = resolve_location_path(
                &resolver.s, 16, ids[i], path, path_attributes);
            bytes_to_hex(attributes_hex, sizeof(attributes_hex),
                         path_attributes, sizeof(path_attributes));
            log_line("exefs-diagnostic-lr-debug-path label=%s kind=%s id=%016llX result=0x%08x attributes=%s path=%s",
                     label, kinds[i], (unsigned long long)ids[i], path_result,
                     attributes_hex,
                     R_SUCCEEDED(path_result) ? path : "(unavailable)");
        }
        serviceClose(&resolver.s);
    }

    LrRegisteredLocationResolver registered = {0};
    result = lrOpenRegisteredLocationResolver(&registered);
    log_line("exefs-diagnostic-lr-open-registered label=%s result=0x%08x",
             label, result);
    if (R_SUCCEEDED(result)) {
        const u64 ids[] = {application_id, runtime_id};
        const char *kinds[] = {"application", "runtime"};
        for (size_t i = 0; i < 2; ++i) {
            if (i && ids[i] == ids[0]) continue;
            char path[FS_MAX_PATH] = {0};
            u8 path_attributes[16] = {0};
            Result path_result = resolve_location_path(
                &registered.s, 0, ids[i], path, path_attributes);
            char attributes_hex[sizeof(path_attributes) * 2 + 1];
            bytes_to_hex(attributes_hex, sizeof(attributes_hex),
                         path_attributes, sizeof(path_attributes));
            log_line("exefs-diagnostic-lr-registered-path label=%s kind=%s id=%016llX result=0x%08x attributes=%s path=%s",
                     label, kinds[i], (unsigned long long)ids[i], path_result,
                     attributes_hex,
                     R_SUCCEEDED(path_result) ? path : "(unavailable)");
        }
        serviceClose(&registered.s);
    }
    lrExit();
}

/* Preserves the actual installed NcmContentMetaKey (including install_type and
   Switch 2 metadata fields) from NCM instead of reconstructing it from NS. */
static bool resolve_live_meta_key(NcmContentMetaDatabase *database,
                                  const NsApplicationContentMetaStatus *status,
                                  NcmContentMetaKey *out_key) {
    memset(out_key, 0, sizeof(*out_key));
    if (database && status) {
        NcmContentMetaKey live = {0};
        if (R_SUCCEEDED(ncmContentMetaDatabaseGetLatestContentMetaKey(
                database, &live, status->application_id)) &&
            live.type == status->meta_type) {
            *out_key = live;
            return true;
        }
    }
    if (status) {
        out_key->id = status->application_id;
        out_key->version = status->version;
        out_key->type = status->meta_type;
        out_key->install_type = NcmContentInstallType_Full;
    }
    return false;
}

static void log_program_content_diagnostics(
    const char *label, const NsApplicationContentMetaStatus *status) {
    if (!status) {
        log_line("exefs-diagnostic-content label=%s status=absent", label);
        return;
    }

    log_line("exefs-diagnostic-content-begin label=%s id=%016llX meta-type=%u storage=%u rights-check=%u reserved=%u version=%u",
             label, (unsigned long long)status->application_id,
             status->meta_type, status->storageID, status->rights_check,
             status->reserved, status->version);

    Result result = ncmInitialize();
    log_result("exefs-diagnostic-ncm-initialize", result);
    if (R_FAILED(result)) return;

    NcmContentMetaKey key = {0};
    NcmContentMetaDatabase database = {0};
    result = ncmOpenContentMetaDatabase(&database, status->storageID);
    log_line("exefs-diagnostic-db-open label=%s storage=%u result=0x%08x",
             label, status->storageID, result);

    NcmContentInfo infos[64] = {0};
    s32 written = 0;
    if (R_SUCCEEDED(result)) {
        resolve_live_meta_key(&database, status, &key);
        u8 platform = 0xff;
        Result platform_result = ncmContentMetaDatabaseGetPlatform(
            &database, &platform, &key);
        log_line("exefs-diagnostic-platform label=%s result=0x%08x platform=%u",
                 label, platform_result, platform);

        u8 meta_attributes = 0;
        Result attributes_result = ncmContentMetaDatabaseGetAttributes(
            &database, &key, &meta_attributes);
        log_line("exefs-diagnostic-meta-attributes label=%s result=0x%08x attributes=%u",
                 label, attributes_result, meta_attributes);

        result = ncmContentMetaDatabaseListContentInfo(
            &database, &written, infos, 64, &key, 0);
        log_line("exefs-diagnostic-content-list label=%s result=0x%08x count=%d",
                 label, result, written);
        ncmContentMetaDatabaseClose(&database);
    }

    NcmContentStorage storage = {0};
    Result storage_result = R_SUCCEEDED(result)
        ? ncmOpenContentStorage(&storage, status->storageID) : result;
    log_line("exefs-diagnostic-storage-open label=%s storage=%u result=0x%08x",
             label, status->storageID, storage_result);

    if (R_SUCCEEDED(result)) {
        if (written > 64) written = 64;
        for (s32 i = 0; i < written; ++i) {
            NcmContentInfo *info = &infos[i];
            char content_id[sizeof(info->content_id) * 2 + 1];
            bytes_to_hex(content_id, sizeof(content_id),
                         &info->content_id, sizeof(info->content_id));
            u64 content_size = 0;
            ncmContentInfoSizeToU64(info, &content_size);
            log_line("exefs-diagnostic-content-info label=%s index=%d id=%s type=%u id-offset=%u attributes-raw=%u attributes=%u size=%llu",
                     label, i, content_id, info->content_type, info->id_offset,
                     info->attr, info->attr & 0x0f,
                     (unsigned long long)content_size);
            if (info->content_type != NcmContentType_Program ||
                R_FAILED(storage_result)) continue;

            char path[FS_MAX_PATH] = {0};
            Result path_result = ncmContentStorageGetPath(
                &storage, path, sizeof(path), &info->content_id);
            log_line("exefs-diagnostic-program-path label=%s id-offset=%u result=0x%08x path=%s",
                     label, info->id_offset, path_result,
                     R_SUCCEEDED(path_result) ? path : "(unavailable)");
            if (R_FAILED(path_result)) continue;

            FsContentAttributes attributes =
                (FsContentAttributes)(info->attr & 0x0f);
            u64 ncm_program_id = 0;
            Result ncm_program_result = ncmContentStorageGetProgramId(
                &storage, &ncm_program_id, &info->content_id, attributes);
            u64 fs_program_id = 0;
            Result fs_program_result = fsGetProgramId(
                &fs_program_id, path, attributes);
            log_line("exefs-diagnostic-program-id label=%s id-offset=%u ncm-result=0x%08x ncm=%016llX fs-result=0x%08x fs=%016llX application=%016llX",
                     label, info->id_offset, ncm_program_result,
                     (unsigned long long)ncm_program_id, fs_program_result,
                     (unsigned long long)fs_program_id,
                     (unsigned long long)status->application_id);

            NcmRightsId ncm_rights = {0};
            Result ncm_rights_result =
                ncmContentStorageGetRightsIdFromContentId(
                    &storage, &ncm_rights, &info->content_id, attributes);
            char ncm_rights_id[sizeof(ncm_rights.rights_id) * 2 + 1];
            bytes_to_hex(ncm_rights_id, sizeof(ncm_rights_id),
                         &ncm_rights.rights_id,
                         sizeof(ncm_rights.rights_id));
            log_line("exefs-diagnostic-ncm-rights label=%s result=0x%08x generation=%u id=%s",
                     label, ncm_rights_result, ncm_rights.key_generation,
                     ncm_rights_id);

            FsRightsId fs_rights = {0};
            u8 fs_generation = 0;
            Result fs_rights_result = fsGetRightsIdAndKeyGenerationByPath(
                path, attributes, &fs_generation, &fs_rights);
            char fs_rights_id[sizeof(fs_rights) * 2 + 1];
            bytes_to_hex(fs_rights_id, sizeof(fs_rights_id),
                         &fs_rights, sizeof(fs_rights));
            log_line("exefs-diagnostic-fs-rights label=%s result=0x%08x generation=%u id=%s",
                     label, fs_rights_result, fs_generation, fs_rights_id);

            u64 runtime_id = R_SUCCEEDED(ncm_program_result)
                ? ncm_program_id : fs_program_id;
            if (!runtime_id) runtime_id = status->application_id;
            log_location_resolvers(
                label, status->storageID, status->application_id, runtime_id);
        }
    }

    if (R_SUCCEEDED(storage_result)) ncmContentStorageClose(&storage);
    ncmExit();
    log_line("exefs-diagnostic-content-end label=%s", label);
}

/* Export rights ---------------------------------------------------------- */

static bool rights_id_is_zero(const FsRightsId *rights_id) {
    const u8 *bytes = (const u8 *)rights_id;
    for (size_t i = 0; i < sizeof(*rights_id); ++i)
        if (bytes[i]) return false;
    return true;
}

static Result dispatch_license_prepare(Service *es, const FsRightsId *rights_id,
                                       u32 generation) {
    return serviceDispatch(es, 503,
        .buffer_attrs = {
            SfBufferAttr_HipcMapAlias | SfBufferAttr_In,
            SfBufferAttr_HipcMapAlias | SfBufferAttr_In,
        },
        .buffers = {
            { rights_id, sizeof(*rights_id) },
            { &generation, sizeof(generation) },
        },
    );
}

static bool license_needs_export_context(Result result) {
    const u32 canonical = result & 0x3fffff;
    return canonical == 0x1491 || canonical == 0x691;
}

/* ES treats the first eight rights-id bytes as a big-endian title id. For
   an update or DLC that is the update/DLC id, not the owning application. */
static u64 rights_title_id(const FsRightsId *rights_id) {
    const u8 *rights = (const u8 *)rights_id;
    u64 title_id = 0;
    for (size_t i = 0; i < 8; ++i) title_id = (title_id << 8) | rights[i];
    return title_id;
}

static Result prepare_export_rights_context(Service *context, Service *es,
                                            u64 title_id) {
    Result result = 0;
    if (!serviceIsActive(context)) {
        result = serviceDispatch(es, 2001,
            .out_num_objects = 1,
            .out_objects = context,
        );
        log_result("license-context-create", result);
        if (R_FAILED(result)) return result;
    }

    /* The export context accepts the title id in little-endian form. */
    u8 rights_application[8] = {0};
    for (size_t i = 0; i < sizeof(rights_application); ++i)
        rights_application[i] = (u8)(title_id >> (8 * i));

    result = serviceDispatch(context, 2,
        .buffer_attrs = { SfBufferAttr_HipcMapAlias | SfBufferAttr_In },
        .buffers = { { rights_application, sizeof(rights_application) } },
    );
    log_result("license-context-select-title", result);
    if (R_FAILED(result)) return result;

    const u8 request_all_accounts = 1;
    u64 empty_account = 0;
    result = serviceDispatchIn(context, 17, request_all_accounts,
        .buffer_attrs = {
            SfBufferAttr_HipcMapAlias | SfBufferAttr_In,
            SfBufferAttr_HipcMapAlias | SfBufferAttr_In,
        },
        .buffers = {
            { rights_application, sizeof(rights_application) },
            { &empty_account, sizeof(empty_account) },
        },
    );
    log_result("license-context-request-accounts", result);
    if (R_FAILED(result)) return result;

    result = serviceDispatch(context, 3);
    log_result("license-context-evaluate", result);
    return result;
}

static Result prepare_installed_license(NcmContentStorage *storage,
                                        const NcmContentId *content_id,
                                        FsContentAttributes attributes) {
    NcmRightsId rights = {0};
    Result result = ncmContentStorageGetRightsIdFromContentId(
        storage, &rights, content_id, attributes);
    const u8 *id = (const u8 *)&rights.rights_id;
    log_line("license-rights result=0x%08x generation=%u present=%u id=%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X%02X",
             result, rights.key_generation,
             !rights_id_is_zero(&rights.rights_id),
             id[0], id[1], id[2], id[3], id[4], id[5], id[6], id[7],
             id[8], id[9], id[10], id[11], id[12], id[13], id[14], id[15]);
    if (R_FAILED(result) || rights_id_is_zero(&rights.rights_id)) return result;

    Service es = {0};
    result = smGetService(&es, "es");
    if (R_SUCCEEDED(result)) {
        u32 generation = rights.key_generation;
        result = dispatch_license_prepare(&es, &rights.rights_id, generation);
        log_result("license-prepare-initial", result);
        if (license_needs_export_context(result)) {
            /* First select the title named by the rights id (correct for
               digital base games). For updates and DLC that is not the
               owning application, so retry once with the application id in
               a separate context, leaving the first context untouched. */
            const u64 rights_title = rights_title_id(&rights.rights_id);
            const u64 application_id = g.count > 0
                ? g.applications[g.selected].record.application_id : 0;
            struct {
                Service *context;
                u64 title_id;
                const char *kind;
            } attempts[] = {
                { &g_license_context, rights_title, "rights-title" },
                { &g_license_application_context, application_id,
                  "application" },
            };
            const size_t attempt_count =
                application_id && application_id != rights_title ? 2 : 1;
            for (size_t i = 0; i < attempt_count; ++i) {
                log_line("license-context-attempt kind=%s title=%016llX",
                         attempts[i].kind,
                         (unsigned long long)attempts[i].title_id);
                Result context_result = prepare_export_rights_context(
                    attempts[i].context, &es, attempts[i].title_id);
                if (R_FAILED(context_result)) {
                    result = context_result;
                    continue;
                }
                result = dispatch_license_prepare(
                    &es, &rights.rights_id, generation);
                log_result("license-prepare-after-context", result);
                if (R_SUCCEEDED(result)) {
                    Result activate_result = serviceDispatch(
                        attempts[i].context, 102);
                    log_result("license-context-activate", activate_result);
                    if (R_FAILED(activate_result)) result = activate_result;
                    break;
                }
                if (!license_needs_export_context(result)) break;
            }
        }
        serviceClose(&es);
    }
    log_result("license-prepare", result);
    return result;
}

/* Control metadata ------------------------------------------------------- */

void title_from_nacp(Application *app, NacpStruct *nacp) {
    if (nacp->titles_data_format == 1) {
        const size_t compressed_size =
            nacp->lang_data.compressed_data.buffer_size;
        const size_t output_size = 32 * sizeof(NacpLanguageEntry);
        NacpLanguageEntry *entries =
            (compressed_size > 0 &&
             compressed_size <= sizeof(nacp->lang_data.compressed_data.buffer))
                ? calloc(1, output_size) : NULL;
        if (entries) {
            z_stream stream = {0};
            stream.next_in = nacp->lang_data.compressed_data.buffer;
            stream.avail_in = (uInt)compressed_size;
            stream.next_out = (Bytef *)entries;
            stream.avail_out = output_size;
            int zresult = inflateInit2(&stream, -15);
            if (zresult == Z_OK) zresult = inflate(&stream, Z_FINISH);
            inflateEnd(&stream);
            log_line("control-inflate title=%016llX zlib=%d input=%zu output=%lu",
                     (unsigned long long)app->record.application_id, zresult,
                     compressed_size,
                     (unsigned long)stream.total_out);
            if (zresult == Z_STREAM_END) {
                for (size_t i = 0; i < 32; ++i) {
                    if (!entries[i].name[0]) continue;
                    copy_display_text(app->title, sizeof(app->title), entries[i].name);
                    break;
                }
            }
            free(entries);
        }
    } else {
        NacpLanguageEntry *language = NULL;
        Result language_result = g.ns_active
            ? nsGetApplicationDesiredLanguage(nacp, &language)
            : MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
        if (R_FAILED(language_result) || !language || !language->name[0]) {
            language = NULL;
            if (R_FAILED(nacpGetLanguageEntry(nacp, &language)))
                language = NULL;
        }
        if (language && language->name[0]) {
            copy_display_text(app->title, sizeof(app->title), language->name);
        } else {
            /* nacpGetLanguageEntry calls setInitialize(), which can fail when
               running inside a host title without set service access. Fall
               back to the first populated NACP language slot. */
            for (size_t i = 0; i < 16; ++i) {
                if (!nacp->lang_data.lang[i].name[0]) continue;
                copy_display_text(app->title, sizeof(app->title),
                                  nacp->lang_data.lang[i].name);
                if (app->title[0]) break;
            }
        }
    }
    copy_display_text(app->version, sizeof(app->version), nacp->display_version);
}

/* Switch 2 Editions ship a control (NACP, icons) per program; this selects
   the one of the program at this id offset. 0 is the application's own. */
static u8 g_control_id_offset;
static bool g_control_base_only;

void set_control_id_offset(u8 id_offset) {
    g_control_id_offset = id_offset;
}

void set_control_base_only(bool base_only) {
    g_control_base_only = base_only;
}

static void record_required_aocs_from_nacp(const NacpStruct *nacp) {
    if (!g.collect_required_aocs || !nacp) return;
    u64 found[64] = {0};
    size_t count = nacp_collect_required_aoc_ids(
        (const uint8_t *)nacp, sizeof(*nacp), found, 64);
    for (size_t i = 0; i < count; ++i) {
        bool dup = false;
        for (size_t j = 0; j < g.required_aoc_count; ++j) {
            if (g.required_aoc_ids[j] == found[i]) {
                dup = true;
                break;
            }
        }
        if (!dup && g.required_aoc_count < MAX_META_STATUS) {
            g.required_aoc_ids[g.required_aoc_count++] = found[i];
            log_line("control-required-aoc id=%016llX",
                     (unsigned long long)found[i]);
        }
    }
}

static bool read_nacp_file(const char *path, NacpStruct *out) {
    FILE *file = fopen(path, "rb");
    if (!file) return false;
    memset(out, 0, sizeof(*out));
    size_t bytes = fread(out, 1, sizeof(*out), file);
    fclose(file);
    return bytes == sizeof(*out);
}

Result load_control_from_content(Application *app) {
    free(g.control_icon);
    g.control_icon = NULL;
    g.control_icon_size = 0;
    NsApplicationContentMetaStatus statuses[64] = {0};
    s32 count = 0;
    /* If load_details() already resolved the active Patch (or base Application
       when exporting base-only) for THIS title, try its exact storage first so
       Control NACP/icons match the exported binary. */
    if (g.count > 0 && &g.applications[g.selected] == app &&
        g.meta_application_id == app->record.application_id) {
        const NsApplicationContentMetaStatus *base_meta =
            find_program_status(NcmContentMetaType_Application);
        const NsApplicationContentMetaStatus *active_meta = g_control_base_only
            ? base_meta
            : find_active_patch_status(base_meta);
        if (!active_meta && !g_control_base_only) active_meta = base_meta;
        if (active_meta) statuses[count++] = *active_meta;
    }
    const s32 seed_count = count;
    s32 ns_written = 0;
    Result result = nsListApplicationContentMetaStatus(
        app->record.application_id, 0, statuses + seed_count,
        32 - seed_count, &ns_written);
    log_line("control-status-list title=%016llX result=0x%08x count=%d",
             (unsigned long long)app->record.application_id, result, ns_written);
    if (R_FAILED(result)) ns_written = 0;
    if (ns_written > 32 - seed_count) ns_written = 32 - seed_count;
    count += ns_written;
    const s32 ns_count = count;
    for (s32 i = seed_count; i < ns_count; ++i) {
        log_line("control-status title=%016llX index=%d status-id=%016llX type=%u storage=%u version=%u",
                 (unsigned long long)app->record.application_id, i - seed_count,
                 (unsigned long long)statuses[i].application_id,
                 statuses[i].meta_type, statuses[i].storageID,
                 statuses[i].version);
    }

    /* NS returns storageID=0 (None) for GameCard content, including on-card
       Switch 2 Edition updates (Patch) where /Acd_1/ lives, and can omit
       Patch entries when merging application records. Expand any storage=0
       Patch/Application entry across concrete storages, then add direct Patch
       + Application probes so NCM remains the source of truth. */
    const u8 probe_storages[] = {
        NcmStorageId_GameCard,
        NcmStorageId_SdCard,
        NcmStorageId_BuiltInUser,
    };
    for (s32 i = 0; i < ns_count; ++i) {
        if (statuses[i].storageID != NcmStorageId_None) continue;
        if (statuses[i].meta_type != NcmContentMetaType_Patch &&
            statuses[i].meta_type != NcmContentMetaType_Application)
            continue;
        for (size_t s = 0; s < sizeof(probe_storages) && count < 64; ++s) {
            bool dup = false;
            for (s32 j = 0; j < count; ++j) {
                if (statuses[j].application_id == statuses[i].application_id &&
                    statuses[j].meta_type == statuses[i].meta_type &&
                    statuses[j].storageID == probe_storages[s]) {
                    dup = true;
                    break;
                }
            }
            if (dup) continue;
            statuses[count] = statuses[i];
            statuses[count].storageID = probe_storages[s];
            ++count;
        }
    }
    const u64 patch_id = (app->record.application_id & ~0xfffULL) | 0x800ULL;
    const u64 s2_patch_id = (app->record.application_id >> 56) == 0x01
        ? (0x0400000000000000ULL |
           ((app->record.application_id & 0x00fffffffffff000ULL) | 0x800ULL))
        : 0;
    const struct {
        u64 id;
        u8 meta_type;
    } direct_probes[] = {
        { patch_id, NcmContentMetaType_Patch },
        { s2_patch_id, NcmContentMetaType_Patch },
        { app->record.application_id, NcmContentMetaType_Application },
    };
    for (size_t p = 0; p < sizeof(direct_probes) / sizeof(direct_probes[0]); ++p) {
        if (!direct_probes[p].id) continue;
        for (size_t i = 0; i < sizeof(probe_storages) && count < 64; ++i) {
            bool dup = false;
            for (s32 j = 0; j < count; ++j) {
                if (statuses[j].application_id == direct_probes[p].id &&
                    statuses[j].meta_type == direct_probes[p].meta_type &&
                    statuses[j].storageID == probe_storages[i]) {
                    dup = true;
                    break;
                }
            }
            if (dup) continue;
            statuses[count].meta_type = direct_probes[p].meta_type;
            statuses[count].storageID = probe_storages[i];
            statuses[count].application_id = direct_probes[p].id;
            ++count;
        }
    }

    result = ncmInitialize();
    if (R_FAILED(result)) return result;
    Result last = MAKERESULT(Module_Libnx, LibnxError_NotFound);
    const u8 wanted_types[] = {
        NcmContentMetaType_Patch,
        NcmContentMetaType_Application,
    };
    bool saw_patch_control = false;
    for (size_t wanted = 0; wanted < sizeof(wanted_types); ++wanted) {
      if (g_control_base_only &&
          wanted_types[wanted] == NcmContentMetaType_Patch)
          continue;
      bool loaded_wanted = false;
      for (s32 i = 0; i < count; ++i) {
        NsApplicationContentMetaStatus *status = &statuses[i];
        if (status->meta_type != wanted_types[wanted]) continue;
        if (status->storageID == NcmStorageId_None) continue;
        const u8 control_passes[2] = { 0, g_control_id_offset };
        const size_t control_pass_count = g_control_id_offset ? 2 : 1;
        bool loaded_control = false;
        for (size_t pass = 0; pass < control_pass_count && !loaded_control; ++pass) {
            const u8 cur_offset = control_passes[pass];
            const bool want_acd_only = (g_control_id_offset != 0 && pass == 0);
            NcmContentMetaDatabase database = {0};
            NcmContentStorage storage = {0};
            NcmContentId content_id = {0};
            NcmContentMetaKey key = {0};
            u8 content_attributes = 0;
            char path[FS_MAX_PATH] = {0};
            last = ncmOpenContentMetaDatabase(&database, status->storageID);
            if (R_SUCCEEDED(last)) {
                /* Preserve the actual installed key, including install_type and
                   platform-era fields, instead of reconstructing it from NS. */
                last = ncmContentMetaDatabaseGetLatestContentMetaKey(
                    &database, &key, status->application_id);
                if (R_SUCCEEDED(last) && key.type != status->meta_type)
                    last = MAKERESULT(Module_Libnx, LibnxError_NotFound);
                log_line("control-meta-key title=%016llX status-id=%016llX type=%u storage=%u offset=%u result=0x%08x key-type=%u install=%u version=%u",
                         (unsigned long long)app->record.application_id,
                         (unsigned long long)status->application_id,
                         status->meta_type, status->storageID, cur_offset,
                         last, key.type, key.install_type, key.version);
                if (R_SUCCEEDED(last)) {
                    if (cur_offset) {
                        last = ncmContentMetaDatabaseGetContentIdByTypeAndIdOffset(
                            &database, &content_id, &key,
                            NcmContentType_Control, cur_offset);
                    } else {
                        last = ncmContentMetaDatabaseGetContentIdByType(
                            &database, &content_id, &key,
                            NcmContentType_Control);
                    }
                }
                if (R_SUCCEEDED(last))
                    last = get_content_attributes(&database, &key, &content_id,
                                                  NcmContentType_Control,
                                                  &content_attributes);
                ncmContentMetaDatabaseClose(&database);
            }
            if (R_FAILED(last)) continue;
            last = ncmOpenContentStorage(&storage, status->storageID);
            if (R_SUCCEEDED(last)) {
                last = ncmContentStorageGetPath(&storage, path, sizeof(path), &content_id);
                ncmContentStorageClose(&storage);
            }
            log_line("control-path title=%016llX offset=%u result=0x%08x path=%s",
                     (unsigned long long)app->record.application_id, cur_offset,
                     last, R_SUCCEEDED(last) ? path : "(unavailable)");
            if (R_FAILED(last)) continue;

            FsStorage data_storage = {0};
            last = open_data_storage_by_path(
                &data_storage, path, (FsContentAttributes)content_attributes, 3);
            log_line("control-open-storage title=%016llX offset=%u attributes=%u result=0x%08x",
                     (unsigned long long)app->record.application_id, cur_offset,
                     content_attributes, last);
            if (R_FAILED(last)) continue;
            last = romfsMountFromStorage(data_storage, 0, "kdctl");
            if (R_FAILED(last)) continue;

            NacpStruct *root_nacp = malloc(sizeof(*root_nacp));
            NacpStruct *acd_nacp = malloc(sizeof(*acd_nacp));
            const char *icon_subdir = NULL;
            char acd_dir[24] = {0};
            if (!root_nacp || !acd_nacp) {
                last = MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
            } else if (!read_nacp_file("kdctl:/control.nacp", root_nacp)) {
                last = MAKERESULT(Module_Libnx, LibnxError_IoError);
            } else {
                if (status->meta_type == NcmContentMetaType_Patch)
                    saw_patch_control = true;
                const u8 acd_count =
                    root_nacp->application_control_data_condition.count;
                record_required_aocs_from_nacp(root_nacp);
                if (g.collect_required_aocs && acd_count >= 1) {
                    const u8 max_acd = acd_count > 8 ? 8 : acd_count;
                    for (u8 a = 1; a <= max_acd; ++a) {
                        char scan_path[64];
                        snprintf(scan_path, sizeof(scan_path),
                                 "kdctl:/Acd_%u/control.nacp", a);
                        if (read_nacp_file(scan_path, acd_nacp))
                            record_required_aocs_from_nacp(acd_nacp);
                    }
                }

                bool loaded_acd = false;
                if (g_control_id_offset) {
                    snprintf(acd_dir, sizeof(acd_dir), "Acd_%u",
                             g_control_id_offset);
                    char acd_path[64];
                    snprintf(acd_path, sizeof(acd_path), "kdctl:/%s/control.nacp",
                             acd_dir);
                    if (read_nacp_file(acd_path, acd_nacp)) {
                        memcpy(&g.control_data.nacp, acd_nacp,
                               sizeof(g.control_data.nacp));
                        icon_subdir = acd_dir;
                        loaded_acd = true;
                    }
                    log_line("control-acd title=%016llX offset=%u acd=%u count=%u loaded=%u",
                             (unsigned long long)app->record.application_id,
                             cur_offset, g_control_id_offset, acd_count,
                             (unsigned)loaded_acd);
                }
                if (loaded_acd) {
                    title_from_nacp(app, &g.control_data.nacp);
                    last = app->title[0] ? 0 : MAKERESULT(Module_Libnx, LibnxError_NotFound);
                } else if (want_acd_only) {
                    /* Try id_offset = g_control_id_offset on pass 1 first; if that
                       also fails, we'll fall back to root via catalog.c or pass 1. */
                    last = MAKERESULT(Module_Libnx, LibnxError_NotFound);
                } else {
                    memcpy(&g.control_data.nacp, root_nacp,
                           sizeof(g.control_data.nacp));
                    title_from_nacp(app, &g.control_data.nacp);
                    last = app->title[0] ? 0 : MAKERESULT(Module_Libnx, LibnxError_NotFound);
                }
            }
            free(acd_nacp);
            free(root_nacp);
            if (R_SUCCEEDED(last)) {
                g.control_icon_size = load_control_icon_from(icon_subdir);
                if (!g.control_icon_size && icon_subdir)
                    g.control_icon_size = load_control_icon_from(NULL);
                loaded_control = true;
            }
            romfsUnmount("kdctl");
        }
        if (loaded_control) {
            loaded_wanted = true;
            break;
        }
      }
      if (loaded_wanted) break;
      /* When a Patch Control NCA exists with only root control.nacp (no
         /Acd_N/ and no id_offset=N), stop here so the caller retries with
         g_control_id_offset=0 on the Patch rather than falling through to
         stale Base control data. */
      if (wanted_types[wanted] == NcmContentMetaType_Patch &&
          saw_patch_control && g_control_id_offset != 0) {
          last = MAKERESULT(Module_Libnx, LibnxError_NotFound);
          break;
      }
    }
    ncmExit();
    return last;
}

/* RomFS ------------------------------------------------------------------ */

static bool result_is_missing_external_key(Result result);

static int romfs_failure_rank(Result result) {
    if (R_SUCCEEDED(result)) return -1;
    const u32 value = R_VALUE(result);
    if (value == 0x7d802) return 3;
    if (result_is_data_in_update(result)) return 2;
    if (value == 0x2ee202 ||
        value == R_VALUE(MAKERESULT(Module_Libnx, LibnxError_NotFound)))
        return 0;
    return 1;
}

Result prefer_romfs_failure(Result kept, Result candidate) {
    return romfs_failure_rank(candidate) > romfs_failure_rank(kept)
        ? candidate : kept;
}

/* Whether a storage starts with a RomFS header (its first field is the
   header size, 0x50). A base whose RomFS lives in its update can open but
   read as zeros, which romfsMountFromStorage reports as OutOfMemory. */
static bool storage_has_romfs_header(FsStorage *storage) {
    u64 header_size = 0;
    Result result = fsStorageRead(storage, 0, &header_size,
                                  sizeof(header_size));
    log_line("romfs-header-check result=0x%08x header-size=0x%llx", result,
             (unsigned long long)header_size);
    return R_SUCCEEDED(result) && header_size == 0x50;
}

static Result mount_explicit_program_content(u64 application_id,
                                             bool *romfs_device) {
    Result result = ncmInitialize();
    log_result("ncmInitialize", result);
    if (R_FAILED(result)) return result;

    /* An update's RomFS is a delta on top of the base RomFS. Opened on its
       own it can even mount, but every file that comes from the base then
       fails to read (EIO), so this route only uses the base, and reports
       that the update is missing. Merged RomFS needs the routes above. */
    Result last = MAKERESULT(Module_Libnx, LibnxError_NotFound);
    Result reported = 0;
    const NsApplicationContentMetaStatus *preferred_base =
        find_program_status(NcmContentMetaType_Application);
    bool update_failed = find_active_patch_status(preferred_base) != NULL;
    if (update_failed)
        log_line("romfs-explicit-skip-update reason=update-romfs-needs-base");

    const NsApplicationContentMetaStatus *candidates[MAX_META_STATUS];
    s32 candidate_count = 0;
    if (preferred_base) candidates[candidate_count++] = preferred_base;
    for (s32 i = 0; i < g.meta_count && candidate_count < MAX_META_STATUS; ++i) {
        if (g.meta[i].meta_type != NcmContentMetaType_Application) continue;
        if (&g.meta[i] == preferred_base) continue;
        candidates[candidate_count++] = &g.meta[i];
    }

    for (s32 i = 0; i < candidate_count; ++i) {
        const NsApplicationContentMetaStatus *status = candidates[i];
        const bool is_update = false;

        NcmContentMetaDatabase database = {0};
        NcmContentStorage storage = {0};
        NcmContentId content_id = {0};
        NcmContentMetaKey key = {0};
        u8 content_attributes = 0;
        char path[FS_MAX_PATH] = {0};

        last = ncmOpenContentMetaDatabase(&database, status->storageID);
        log_line("ncm-open-db type=%u storage=%u result=0x%08x",
                 status->meta_type, status->storageID, last);
        if (R_SUCCEEDED(last)) {
            resolve_live_meta_key(&database, status, &key);
            last = ncmContentMetaDatabaseGetContentIdByType(
                &database, &content_id, &key, NcmContentType_Program);
            if (R_SUCCEEDED(last))
                last = get_content_attributes(&database, &key, &content_id,
                                              NcmContentType_Program,
                                              &content_attributes);
            log_line("ncm-program-id type=%u version=%u result=0x%08x",
                     status->meta_type, status->version, last);
            ncmContentMetaDatabaseClose(&database);
        }
        if (R_FAILED(last)) {
            reported = prefer_romfs_failure(reported, last);
            if (is_update) update_failed = true;
            continue;
        }

        last = ncmOpenContentStorage(&storage, status->storageID);
        log_line("ncm-open-storage storage=%u result=0x%08x",
                 status->storageID, last);
        if (R_SUCCEEDED(last)) {
            last = ncmContentStorageGetPath(
                &storage, path, sizeof(path), &content_id);
            log_line("ncm-content-path result=0x%08x path=%s", last,
                     R_SUCCEEDED(last) ? path : "(unavailable)");
            if (R_FAILED(last)) ncmContentStorageClose(&storage);
        }
        if (R_FAILED(last)) {
            reported = prefer_romfs_failure(reported, last);
            if (is_update) update_failed = true;
            continue;
        }

        FsStorage data_storage = {0};
        last = open_data_storage_by_path(
            &data_storage, path, (FsContentAttributes)content_attributes, 1);
        log_line("fs-open-storage-path type=%u attributes=%u stage=before-license result=0x%08x",
                 status->meta_type, content_attributes, last);
        if (result_is_missing_external_key(last)) {
            Result license_result = prepare_installed_license(
                &storage, &content_id,
                (FsContentAttributes)content_attributes);
            if (R_FAILED(license_result))
                log_line("license preparation did not complete; trying FS open");
            last = open_data_storage_by_path(
                &data_storage, path,
                (FsContentAttributes)content_attributes, 1);
            log_line("fs-open-storage-path type=%u attributes=%u stage=after-license result=0x%08x",
                     status->meta_type, content_attributes, last);
        }
        ncmContentStorageClose(&storage);
        if (R_SUCCEEDED(last) && !is_update && update_failed &&
            !storage_has_romfs_header(&data_storage)) {
            fsStorageClose(&data_storage);
            last = MAKERESULT(Module_Libnx, KAIDUMP_ERROR_DATA_IN_UPDATE);
            log_line("romfs-base-empty: the base has no RomFS of its own; the game's data is only in the update");
            reported = prefer_romfs_failure(reported, last);
            continue;
        }
        if (R_SUCCEEDED(last)) {
            last = romfsMountFromStorage(data_storage, 0, "kdrom");
            log_line("romfs-storage-path type=%u result=0x%08x",
                     status->meta_type, last);
            if (R_SUCCEEDED(last)) {
                if (!is_update && update_failed) {
                    g.romfs_base_only = true;
                    log_line("romfs-warning base-only: the update RomFS could not be opened; this RomFS is the base version without the update");
                }
                *romfs_device = true;
                ncmExit();
                return 0;
            }
        }
        reported = prefer_romfs_failure(reported, last);

        FsFileSystem filesystem = {0};
        last = fsOpenFileSystemWithId(
            &filesystem, application_id, (FsFileSystemType)1,
            path, (FsContentAttributes)content_attributes);
        log_line("fs-open-content type=%u result=0x%08x",
                 status->meta_type, last);
        if (R_SUCCEEDED(last)) {
            int device = fsdevMountDevice("kdrom", filesystem);
            log_line("fsdev-mount-content device=%d", device);
            if (device >= 0) {
                if (!is_update && update_failed) {
                    g.romfs_base_only = true;
                    log_line("romfs-warning base-only: the update RomFS could not be opened; this RomFS is the base version without the update");
                }
                ncmExit();
                return 0;
            }
            last = MAKERESULT(
                Module_Libnx, LibnxError_TooManyDevOpTabs);
            log_result("fsdev-mount-content", last);
        }
        reported = prefer_romfs_failure(reported, last);
        if (is_update) update_failed = true;
    }
    ncmExit();
    if (R_FAILED(reported)) {
        log_line("romfs-explicit-failure reported=0x%08x canonical=0x%06x name=%s last=0x%08x",
                 reported, R_VALUE(reported), result_name(reported), last);
        return reported;
    }
    return last;
}

static Result mount_native_title_romfs(u64 application_id,
                                       bool *romfs_device);
static Result mount_self_title_romfs(u64 application_id,
                                     bool *romfs_device);
static Result mount_self_title_romfs_device(u64 application_id,
                                            bool *romfs_device,
                                            const char *device_name,
                                            bool check_header, bool base_only);

Result mount_title_romfs(u64 application_id, bool *romfs_device) {
    Result self_result = mount_self_title_romfs(application_id, romfs_device);
    log_line("romfs-self-title title=%016llX result=0x%08x",
             (unsigned long long)application_id, self_result);
    if (R_SUCCEEDED(self_result)) return 0;

    Result native_result = mount_native_title_romfs(
        application_id, romfs_device);
    log_line("romfs-native-title title=%016llX result=0x%08x",
             (unsigned long long)application_id, native_result);
    if (R_SUCCEEDED(native_result)) return 0;

    /* The remaining routes all open the application's first Program. For a
       non-zero Program (such as a Switch 2 Edition's program1 that exists in
       both base and update), fall back to the base Program when the update
       delta could not be merged. */
    if (g_program_index_override > 0) {
        const NsApplicationContentMetaStatus *base =
            find_program_status(NcmContentMetaType_Application);
        if (find_active_patch_status(base) && base) {
            Result base_result = mount_base_title_romfs(application_id,
                                                        romfs_device);
            log_line("romfs-native-base-fallback title=%016llX index=%d result=0x%08x",
                     (unsigned long long)application_id,
                     g_program_index_override, base_result);
            if (R_SUCCEEDED(base_result)) return 0;
        }
        return prefer_romfs_failure(native_result, self_result);
    }

    *romfs_device = true;
    Result result = romfsMountDataStorageFromProgram(application_id, "kdrom");
    log_line("romfs-program title=%016llX result=0x%08x",
             (unsigned long long)application_id, result);
    if (R_SUCCEEDED(result)) return result;

    FsFileSystem filesystem = {0};
    result = fsOpenFileSystemWithPatch(
        &filesystem, application_id, (FsFileSystemType)1);
    log_line("fs-open-patch title=%016llX result=0x%08x",
             (unsigned long long)application_id, result);
    if (R_SUCCEEDED(result)) {
        *romfs_device = false;
        int device = fsdevMountDevice("kdrom", filesystem);
        log_line("fsdev-mount-patch device=%d", device);
        if (device >= 0) return 0;
        result = MAKERESULT(Module_Libnx, LibnxError_TooManyDevOpTabs);
        log_result("fsdev-mount-patch", result);
    }

    *romfs_device = false;
    result = mount_explicit_program_content(application_id, romfs_device);
    if (R_SUCCEEDED(result)) return result;
    return prefer_romfs_failure(prefer_romfs_failure(result, native_result),
                                self_result);
}

Result mount_base_title_romfs(u64 application_id, bool *romfs_device) {
    if (g_program_index_override > 0) {
        const NsApplicationContentMetaStatus *base =
            find_program_status(NcmContentMetaType_Application);
        Result result = mount_base_program_romfs(application_id, base,
                                                 romfs_device);
        if (R_SUCCEEDED(result) && find_active_patch_status(base))
            g.romfs_base_only = true;
        log_line("romfs-base-program title=%016llX index=%d result=0x%08x",
                 (unsigned long long)application_id, g_program_index_override,
                 result);
        return result;
    }
    *romfs_device = false;
    Result result = mount_explicit_program_content(application_id,
                                                   romfs_device);
    log_line("romfs-base-title title=%016llX result=0x%08x",
             (unsigned long long)application_id, result);
    return result;
}

/* ExeFS ------------------------------------------------------------------ */

/* Logs whether the FsCodeInfo from a code-filesystem open was retained
   for dumping (NUP TLV 0x000B / tree codeinfo.bin) or dropped, with a
   SHA-256 fingerprint of the raw struct so dumps can be correlated
   without printing the 0x180-byte signature. Only called when a caller
   asked for the code info. */
static void log_code_info_retention(u64 program_id, const FsCodeInfo *code_info,
                                    FsCodeInfo *code_info_out, Result result) {
    const bool signed_ok = R_SUCCEEDED(result) && code_info->is_signed;
    const bool retained = signed_ok && code_info_out != NULL;
    char digest[SHA256_HASH_SIZE * 2 + 1];
    if (retained) {
        uint8_t hash[SHA256_HASH_SIZE];
        sha256CalculateHash(hash, code_info, sizeof(*code_info));
        for (size_t i = 0; i < sizeof(hash); ++i)
            snprintf(digest + i * 2, 3, "%02X", hash[i]);
    } else {
        snprintf(digest, sizeof(digest), "-");
    }
    log_line("exefs-codeinfo program=%016llX signed=%u result=0x%08x retained=%u size=%zu sha256=%s",
             (unsigned long long)program_id, (unsigned)code_info->is_signed,
             result, (unsigned)retained, sizeof(*code_info), digest);
}

static Result open_code_filesystem(FsFileSystem *out, u64 program_id,
                                   u8 storage_id, u8 attributes,
                                   FsCodeInfo *code_info_out) {
    const u64 started = armGetSystemTick();
    if (code_info_out) memset(code_info_out, 0, sizeof(*code_info_out));
    FsCodeInfo code_info = {0};
    Handle loader_override = smGetServiceOverride(smEncodeName("fsp-ldr"));
    log_line("exefs-fsldr-begin program=%016llX storage=%u attributes=%u override=%s handle=0x%x",
             (unsigned long long)program_id, storage_id, attributes,
             loader_override != INVALID_HANDLE ? "present" : "absent",
             loader_override);

    if (loader_override == INVALID_HANDLE) {
        Result result = MAKERESULT(Module_Libnx, LibnxError_NotInitialized);
        log_result("exefs-fsldr-missing-override", result);
        log_line("exefs-fsldr-finish program=%016llX storage=%u attributes=%u signed=0 result=0x%08x elapsed-us=%llu",
                 (unsigned long long)program_id, storage_id, attributes,
                 result,
                 (unsigned long long)(armTicksToNs(
                     armGetSystemTick() - started) / 1000));
        return result;
    }

    Result result = fsldrInitialize();
    log_result("exefs-fsldr-initialize", result);
    if (R_SUCCEEDED(result)) {
        result = fsldrOpenCodeFileSystem(
            &code_info, program_id, (NcmStorageId)storage_id, "",
            (FsContentAttributes)attributes, out);
        log_result("exefs-fsldr-open-code", result);
        if (R_FAILED(result)) fsldrExit();
    }
    log_line("exefs-fsldr-finish program=%016llX storage=%u attributes=%u signed=%u session=%s result=0x%08x elapsed-us=%llu",
             (unsigned long long)program_id, storage_id, attributes,
             code_info.is_signed, R_SUCCEEDED(result) ? "retained" : "released",
             result,
             (unsigned long long)(armTicksToNs(
                 armGetSystemTick() - started) / 1000));
    if (code_info_out) {
        if (R_SUCCEEDED(result) && code_info.is_signed)
            *code_info_out = code_info;
        log_code_info_retention(program_id, &code_info, code_info_out,
                                result);
    }
    return result;
}

void close_code_filesystem(FsFileSystem *filesystem) {
    fsFsClose(filesystem);
    fsldrExit();
    log_line("exefs-fsldr-session-released");
}

typedef struct {
    u64 runtime_id;
    u64 selected_id;
    u32 version;
    u8 storage_id;
    u8 attributes;
    u32 max_entries;
    bool confirmed;
} ExefsCountCache;

static ExefsCountCache g_exefs_count_cache[32];
static size_t g_exefs_count_cache_len;

static ExefsCountCache *find_exefs_count_cache(
    u64 runtime_id, u64 selected_id, u32 version, u8 storage_id,
    u8 attributes) {
    for (size_t i = 0; i < g_exefs_count_cache_len; ++i) {
        ExefsCountCache *c = &g_exefs_count_cache[i];
        if (c->runtime_id == runtime_id && c->selected_id == selected_id &&
            c->version == version && c->storage_id == storage_id &&
            c->attributes == attributes)
            return c;
    }
    if (g_exefs_count_cache_len <
        sizeof(g_exefs_count_cache) / sizeof(g_exefs_count_cache[0])) {
        ExefsCountCache *c = &g_exefs_count_cache[g_exefs_count_cache_len++];
        memset(c, 0, sizeof(*c));
        c->runtime_id = runtime_id;
        c->selected_id = selected_id;
        c->version = version;
        c->storage_id = storage_id;
        c->attributes = attributes;
        return c;
    }
    return NULL;
}

static void inspect_exefs_root(FsFileSystem *filesystem, u64 attempt,
                               u32 *out_entries, s64 *out_dir_count,
                               u32 *out_hidden) {
    if (out_entries) *out_entries = 0;
    if (out_dir_count) *out_dir_count = -1;
    if (out_hidden) *out_hidden = 0;

    FsDir directory = {0};
    Result result = fsFsOpenDirectory(
        filesystem, "/", FsDirOpenMode_ReadDirs | FsDirOpenMode_ReadFiles,
        &directory);
    log_line("exefs-diagnostic-root-open attempt=%llu result=0x%08x",
             (unsigned long long)attempt, result);
    if (R_FAILED(result)) return;

    s64 dir_count = -1;
    if (R_FAILED(fsDirGetEntryCount(&directory, &dir_count)))
        dir_count = -1;

    char seen[64][64];
    u32 entries = 0;
    for (; entries < 64; ++entries) {
        FsDirectoryEntry entry = {0};
        s64 count = 0;
        result = fsDirRead(&directory, &count, 1, &entry);
        if (R_FAILED(result) || count == 0) break;
        snprintf(seen[entries], sizeof(seen[entries]), "%.63s", entry.name);
        log_line("exefs-diagnostic-root-entry attempt=%llu index=%u type=%u size=%lld name=%s",
                 (unsigned long long)attempt, entries, entry.type,
                 (long long)entry.file_size, entry.name);
    }
    fsDirClose(&directory);

    /* Probe standard Switch subsdk0..subsdk9 names directly in case
       IDirectory::Read silently dropped tail entries on Switch 2. */
    u32 hidden = 0;
    for (int n = 0; n < 10; ++n) {
        char name[16];
        char path[20];
        snprintf(name, sizeof(name), "subsdk%d", n);
        snprintf(path, sizeof(path), "/subsdk%d", n);
        bool listed = false;
        for (u32 i = 0; i < entries; ++i) {
            if (!strcmp(seen[i], name)) {
                listed = true;
                break;
            }
        }
        if (listed) continue;
        FsDirEntryType entry_type = 0;
        if (R_SUCCEEDED(fsFsGetEntryType(filesystem, path, &entry_type))) {
            ++hidden;
            log_line("exefs-diagnostic-hidden-subsdk attempt=%llu name=%s type=%u",
                     (unsigned long long)attempt, name, (unsigned)entry_type);
        }
    }

    log_line("exefs-diagnostic-root-finish attempt=%llu result=0x%08x entries=%u dir-count=%lld hidden=%u truncated=%u",
             (unsigned long long)attempt, result, entries,
             (long long)dir_count, hidden, entries == 64);
    if (out_entries) *out_entries = entries;
    if (out_dir_count) *out_dir_count = dir_count;
    if (out_hidden) *out_hidden = hidden;
}

static Result resolve_installed_content_impl(
    const NsApplicationContentMetaStatus *status, u8 content_type,
    char *path, size_t path_size, FsContentAttributes *attributes,
    bool prepare_license, u64 *runtime_program_id,
    u8 *runtime_program_index) {
    Result result = ncmInitialize();
    if (R_FAILED(result)) return result;

    NcmContentMetaDatabase database = {0};
    NcmContentStorage storage = {0};
    NcmContentId content_id = {0};
    NcmContentMetaKey key = {0};
    u8 content_attributes = 0;
    u8 content_platform = 0xff;
    u8 content_id_offset = 0;

    result = ncmOpenContentMetaDatabase(&database, status->storageID);
    if (R_SUCCEEDED(result)) {
        resolve_live_meta_key(&database, status, &key);
        result = select_installed_content(
            &database, status->storageID, &key, content_type, &content_id,
            &content_attributes, &content_platform, &content_id_offset);
        ncmContentMetaDatabaseClose(&database);
    }
    if (R_SUCCEEDED(result))
        result = ncmOpenContentStorage(&storage, status->storageID);
    if (R_SUCCEEDED(result)) {
        result = ncmContentStorageGetPath(
            &storage, path, path_size, &content_id);
        if (R_SUCCEEDED(result) && runtime_program_id) {
            Result program_result = ncmContentStorageGetProgramId(
                &storage, runtime_program_id, &content_id,
                (FsContentAttributes)content_attributes);
            log_line("selected-content-program-id content=%016llX runtime=%016llX result=0x%08x",
                     (unsigned long long)status->application_id,
                     (unsigned long long)(R_SUCCEEDED(program_result)
                         ? *runtime_program_id : 0),
                     program_result);
            if (R_FAILED(program_result)) *runtime_program_id = 0;
        }
        if (R_SUCCEEDED(result) && prepare_license) {
            Result license_result = prepare_installed_license(
                &storage, &content_id,
                (FsContentAttributes)content_attributes);
            if (R_FAILED(license_result))
                log_line("selected-content license preparation did not complete");
        }
        ncmContentStorageClose(&storage);
    }
    ncmExit();

    *attributes = (FsContentAttributes)content_attributes;
    if (runtime_program_index)
        *runtime_program_index = content_id_offset;
    log_line("selected-content-resolve id=%016llX meta-type=%u content-type=%u storage=%u version=%u platform=%u id-offset=%u attributes=%u prepare-license=%u result=0x%08x path=%s",
             (unsigned long long)status->application_id, status->meta_type,
             content_type, status->storageID, status->version,
             content_platform, content_id_offset, content_attributes,
             prepare_license, result,
             R_SUCCEEDED(result) ? path : "(unavailable)");
    return result;
}

Result resolve_installed_content(
    const NsApplicationContentMetaStatus *status, u8 content_type,
    char *path, size_t path_size, FsContentAttributes *attributes) {
    return resolve_installed_content_impl(
        status, content_type, path, path_size, attributes, true, NULL, NULL);
}

static Result resolve_installed_content_info(
    const NsApplicationContentMetaStatus *status, u8 content_type,
    char *path, size_t path_size, FsContentAttributes *attributes,
    u64 *runtime_program_id, u8 *runtime_program_index) {
    return resolve_installed_content_impl(
        status, content_type, path, path_size, attributes, false,
        runtime_program_id, runtime_program_index);
}

Result query_status_meta_info(const NsApplicationContentMetaStatus *status,
                              u8 *out_attributes, u8 *out_platform) {
    if (out_attributes) *out_attributes = 0;
    if (out_platform) *out_platform = 0;
    if (!status || status->storageID == NcmStorageId_None)
        return MAKERESULT(Module_Libnx, LibnxError_NotFound);

    Result result = ncmInitialize();
    if (R_FAILED(result)) return result;

    NcmContentMetaDatabase database = {0};
    result = ncmOpenContentMetaDatabase(&database, status->storageID);
    if (R_SUCCEEDED(result)) {
        NcmContentMetaKey key = {0};
        resolve_live_meta_key(&database, status, &key);
        if (out_attributes) {
            u8 attrs = 0;
            if (R_SUCCEEDED(ncmContentMetaDatabaseGetAttributes(
                    &database, &key, &attrs)))
                *out_attributes = attrs;
        }
        if (out_platform) {
            u8 platform = 0;
            if (R_SUCCEEDED(ncmContentMetaDatabaseGetPlatform(
                    &database, &platform, &key)))
                *out_platform = platform;
        }
        ncmContentMetaDatabaseClose(&database);
    }
    ncmExit();
    return result;
}

/* The installed status of this type with the highest version. NS can list
   an update that is no longer installed (no storage), and the console runs
   the newest installed one, so the choice rows (build_content_choices) and
   every export route use this same entry. On equal versions, prefer higher
   NCM platform (Switch 2 over Switch 1) or presence of a 0400... program. */
const NsApplicationContentMetaStatus *find_program_status(u8 meta_type) {
    const NsApplicationContentMetaStatus *found = NULL;
    for (s32 i = 0; i < g.meta_count; ++i) {
        if (g.meta[i].meta_type != meta_type ||
            g.meta[i].storageID == NcmStorageId_None)
            continue;
        if (!found || g.meta[i].version > found->version) {
            found = &g.meta[i];
        } else if (g.meta[i].version == found->version) {
            u8 cur_plat = 0, cand_plat = 0;
            query_status_meta_info(found, NULL, &cur_plat);
            query_status_meta_info(&g.meta[i], NULL, &cand_plat);
            if (cand_plat > cur_plat) {
                found = &g.meta[i];
            } else if (cand_plat == cur_plat) {
                GameProgramList cur_progs, cand_progs;
                load_status_programs(found, &cur_progs);
                load_status_programs(&g.meta[i], &cand_progs);
                bool cur_s2 = false, cand_s2 = false;
                for (int p = 0; p < cur_progs.count; ++p)
                    if (is_switch2_program_id(cur_progs.runtime_ids[p]))
                        cur_s2 = true;
                for (int p = 0; p < cand_progs.count; ++p)
                    if (is_switch2_program_id(cand_progs.runtime_ids[p]))
                        cand_s2 = true;
                if (cand_s2 && !cur_s2) found = &g.meta[i];
            }
        }
    }
    return found;
}

const NsApplicationContentMetaStatus *find_active_patch_status(
    const NsApplicationContentMetaStatus *base) {
    const NsApplicationContentMetaStatus *patch =
        find_program_status(NcmContentMetaType_Patch);
    return (patch && patch_is_active_over_base(base, patch)) ? patch : NULL;
}

/* DLC updates ------------------------------------------------------------ */

/* The installed DLC update (DataPatch) of a DLC, newest version. Its id is
   the DLC's + 0x800 (e.g. 010015100B515001 -> 010015100B515801). */
const NsApplicationContentMetaStatus *find_dlc_update(
    const NsApplicationContentMetaStatus *dlc) {
    if (!dlc || dlc->meta_type != NcmContentMetaType_AddOnContent)
        return NULL;
    const NsApplicationContentMetaStatus *found = NULL;
    for (s32 i = 0; i < g.meta_count; ++i) {
        const NsApplicationContentMetaStatus *status = &g.meta[i];
        if (status->meta_type != NcmContentMetaType_DataPatch ||
            status->storageID == NcmStorageId_None ||
            status->application_id != dlc->application_id + 0x800)
            continue;
        if (!found || status->version > found->version) found = status;
    }
    return found;
}

static s64 storage_size(FsStorage *storage) {
    s64 size = -1;
    if (R_FAILED(fsStorageGetSize(storage, &size))) size = -1;
    return size;
}

static Service g_self_fs;
static bool g_self_fs_active;
static Result open_self_filesystem_session(void);

static Result open_self_addon_storage(FsStorage *out, u64 data_id,
                                      NcmStorageId storage_id) {
    Result result = open_self_filesystem_session();
    if (R_FAILED(result)) return result;
    const struct {
        u8 storage_id;
        u8 pad[7];
        u64 data_id;
    } in = {
        .storage_id = (u8)storage_id,
        .pad = {0},
        .data_id = data_id,
    };
    return serviceDispatchIn(&g_self_fs, 202, in,
        .out_num_objects = 1,
        .out_objects = &out->s,
    );
}

/* When KaiDump is launched through the DLC's owning application, asking aoc:u
   to prepare the add-on index lets Horizon OS register any installed DataPatch
   for this process before fsp-srv opens the add-on storage. */
static bool prepare_self_aoc_for_dlc(const NsApplicationContentMetaStatus *dlc) {
    Handle aoc_handle = INVALID_HANDLE;
    Service aoc = {0};
    Result result = smGetServiceOriginal(&aoc_handle, smEncodeName("aoc:u"));
    if (R_SUCCEEDED(result)) {
        serviceCreate(&aoc, aoc_handle);
    } else {
        result = smGetService(&aoc, "aoc:u");
    }
    if (R_FAILED(result)) {
        log_line("dlc-update-aoc-open dlc=%016llX result=0x%08x",
                 (unsigned long long)dlc->application_id, result);
        return false;
    }

    const u64 pid_placeholder = 0;
    u64 base_id = 0;
    Result base_result = serviceDispatchInOut(&aoc, 5, pid_placeholder, base_id,
        .in_send_pid = true,
    );
    bool matched = false;
    if (R_SUCCEEDED(base_result) && base_id != 0 &&
        dlc->application_id > base_id &&
        (dlc->application_id - base_id) < 0x800ULL) {
        matched = true;
        const struct {
            s32 addon_index;
            u32 pad;
            u64 pid_placeholder;
        } in = {
            .addon_index = (s32)(dlc->application_id - base_id),
            .pad = 0,
            .pid_placeholder = 0,
        };
        Result prep_result = serviceDispatchIn(&aoc, 7, in,
            .in_send_pid = true,
        );
        log_line("dlc-update-aoc-prepare dlc=%016llX base=%016llX index=%d result=0x%08x",
                 (unsigned long long)dlc->application_id,
                 (unsigned long long)base_id, in.addon_index, prep_result);
    }

    serviceClose(&aoc);
    return matched;
}

/* One merge decision per DLC and export. A NUP or tree export mounts each
   source several times (planning, hashing, reading); the content must be
   the same every time, so the first decision is kept and later mounts
   reopen exactly that storage. */
typedef struct {
    u64 dlc_id;
    u32 version;
    bool merged;
    bool use_self_fs;
    bool hash_verified;
    u8 storage;
    s64 size;
    u8 prefix_hash[SHA256_HASH_SIZE];
} DlcUpdateDecision;
#define DLC_UPDATE_DECISIONS 256
#define DLC_PREFIX_HASH_BYTES (64 * 1024)
static DlcUpdateDecision g_dlc_update_decisions[DLC_UPDATE_DECISIONS];
static s32 g_dlc_update_decision_count;

void reset_dlc_update_decisions(void) {
    g_dlc_update_decision_count = 0;
}

static bool hash_storage_prefix(FsStorage *storage, s64 size,
                                u8 out[SHA256_HASH_SIZE]) {
    if (size <= 0) return false;
    size_t want = (size_t)(size > DLC_PREFIX_HASH_BYTES
                               ? DLC_PREFIX_HASH_BYTES : size);
    u8 *buffer = malloc(want);
    if (!buffer) return false;
    Result result = fsStorageRead(storage, 0, buffer, want);
    if (R_SUCCEEDED(result)) sha256CalculateHash(out, buffer, want);
    free(buffer);
    return R_SUCCEEDED(result);
}

static void remember_dlc_update(const NsApplicationContentMetaStatus *dlc,
                                const NsApplicationContentMetaStatus *patch,
                                bool merged, bool use_self_fs, u8 storage,
                                s64 size, const u8 *prefix_hash) {
    if (g_dlc_update_decision_count >= DLC_UPDATE_DECISIONS) {
        log_line("dlc-update-decision-not-cached dlc=%016llX",
                 (unsigned long long)dlc->application_id);
        return;
    }
    DlcUpdateDecision decision = {
        .dlc_id = dlc->application_id,
        .version = patch->version,
        .merged = merged,
        .use_self_fs = use_self_fs,
        .hash_verified = prefix_hash != NULL,
        .storage = storage,
        .size = size,
    };
    if (prefix_hash)
        memcpy(decision.prefix_hash, prefix_hash, sizeof(decision.prefix_hash));
    g_dlc_update_decisions[g_dlc_update_decision_count++] = decision;
}

static Result decide_patched_addon_storage(
    const NsApplicationContentMetaStatus *dlc,
    const NsApplicationContentMetaStatus *patch, FsStorage *out) {
    const Result not_merged = MAKERESULT(Module_Libnx, LibnxError_NotFound);
    const bool self_aoc = prepare_self_aoc_for_dlc(dlc);

    char patch_path[FS_MAX_PATH] = {0};
    FsContentAttributes patch_attributes = 0;
    /* Also prepares the update's license when it needs one. */
    Result result = resolve_installed_content(
        patch, NcmContentType_Data, patch_path, sizeof(patch_path),
        &patch_attributes);
    log_line("dlc-update-resolve dlc=%016llX update=%016llX version=%u storage=%u result=0x%08x path=%s",
             (unsigned long long)dlc->application_id,
             (unsigned long long)patch->application_id, patch->version,
             patch->storageID, result,
             R_SUCCEEDED(result) ? patch_path : "(unavailable)");
    if (R_FAILED(result) && !self_aoc) {
        remember_dlc_update(dlc, patch, false, false, 0, -1, NULL);
        return not_merged;
    }

    /* A DLC update is a delta on top of its DLC, like a game update. Opened
       on its own it reports the size of the updated DLC, but reads of data
       that comes from the DLC fail. When the patch NCA itself cannot be opened
       by path (e.g. missing external key on a Switch 2 DataPatch), the running
       game's own fsp-srv session can still return the merged storage; verify
       it differs from the plain DLC (size or 64 KiB prefix SHA-256) and is
       readable at both head and tail. */
    s64 base_size = -1;
    s64 patch_size = -1;
    u8 base_hash[SHA256_HASH_SIZE] = {0};
    bool have_base_hash = false;
    FsStorage probe = {0};
    Result base_result = fsOpenDataStorageByDataId(
        &probe, dlc->application_id, (NcmStorageId)dlc->storageID);
    if (R_SUCCEEDED(base_result)) {
        base_size = storage_size(&probe);
        if (base_size > 0)
            have_base_hash = hash_storage_prefix(&probe, base_size, base_hash);
        fsStorageClose(&probe);
    }
    Result patch_result = R_SUCCEEDED(result)
        ? open_data_storage_by_path(&probe, patch_path, patch_attributes,
                                    FsFileSystemType_ContentData)
        : result;
    if (R_SUCCEEDED(patch_result)) {
        patch_size = storage_size(&probe);
        fsStorageClose(&probe);
    }
    log_line("dlc-update-sizes dlc=%016llX base-result=0x%08x base=%lld update-result=0x%08x updated=%lld base-hash=%u",
             (unsigned long long)dlc->application_id, base_result,
             (long long)base_size, patch_result, (long long)patch_size,
             have_base_hash);
    const bool same_size = patch_size >= 0 && patch_size == base_size;
    if ((!self_aoc && patch_size < 0) || (same_size && !have_base_hash)) {
        /* Without a distinct updated size or a readable base prefix hash, a
           merged DLC cannot be told apart from the plain one. */
        log_line("dlc-update-unverifiable dlc=%016llX",
                 (unsigned long long)dlc->application_id);
        remember_dlc_update(dlc, patch, false, false, 0, -1, NULL);
        return not_merged;
    }

    /* Try the running game's own fsp-srv session first when matched via aoc:u,
       then fall back to the HEN fsp-srv session with no explicit storage. */
    const struct {
        bool use_self;
        u8 storage;
    } candidates[] = {
        { true,  NcmStorageId_None },
        { true,  NcmStorageId_Any },
        { true,  dlc->storageID },
        { false, NcmStorageId_Any },
        { false, NcmStorageId_None },
    };
    for (size_t i = 0; i < sizeof(candidates) / sizeof(candidates[0]); ++i) {
        if (candidates[i].use_self && !self_aoc) continue;
        FsStorage candidate = {0};
        result = candidates[i].use_self
            ? open_self_addon_storage(&candidate, dlc->application_id,
                                      (NcmStorageId)candidates[i].storage)
            : fsOpenDataStorageByDataId(&candidate, dlc->application_id,
                                        (NcmStorageId)candidates[i].storage);
        const s64 size = R_SUCCEEDED(result) ? storage_size(&candidate) : -1;
        u8 cand_hash[SHA256_HASH_SIZE] = {0};
        u8 tail_buf[64] = {0};
        bool hash_checked = false;
        Result tail_result = MAKERESULT(Module_Libnx, LibnxError_NotFound);
        if (R_SUCCEEDED(result) && size > 0) {
            hash_checked = hash_storage_prefix(&candidate, size, cand_hash);
            const size_t tail_len =
                (size_t)(size > (s64)sizeof(tail_buf) ? sizeof(tail_buf)
                                                      : (size_t)size);
            tail_result = fsStorageRead(&candidate, size - (s64)tail_len,
                                        tail_buf, tail_len);
        }
        const bool readable = hash_checked && R_SUCCEEDED(tail_result);
        const bool hash_diff = have_base_hash && hash_checked &&
            memcmp(cand_hash, base_hash, sizeof(cand_hash)) != 0;
        const bool differs = (base_size > 0 && size != base_size) || hash_diff;
        const bool merged = R_SUCCEEDED(result) && readable && size > 0 &&
            (patch_size > 0
                 ? (size == patch_size && (base_size < 0 || differs))
                 : differs);
        log_line("dlc-update-open mode=%s dlc=%016llX storage=%u result=0x%08x size=%lld same-size=%u hash-checked=%u hash-diff=%u merged=%u",
                 candidates[i].use_self ? "self" : "hen",
                 (unsigned long long)dlc->application_id,
                 candidates[i].storage, result, (long long)size,
                 same_size, hash_checked, hash_diff, merged);
        if (merged) {
            remember_dlc_update(dlc, patch, true, candidates[i].use_self,
                                candidates[i].storage, size,
                                hash_checked ? cand_hash : NULL);
            *out = candidate;
            return 0;
        }
        if (R_SUCCEEDED(result)) fsStorageClose(&candidate);
    }
    remember_dlc_update(dlc, patch, false, false, 0, -1, NULL);
    return not_merged;
}

Result open_patched_addon_storage(const NsApplicationContentMetaStatus *dlc,
                                  const NsApplicationContentMetaStatus *patch,
                                  FsStorage *out) {
    const DlcUpdateDecision *decision = NULL;
    for (s32 i = 0; i < g_dlc_update_decision_count && !decision; ++i)
        if (g_dlc_update_decisions[i].dlc_id == dlc->application_id &&
            g_dlc_update_decisions[i].version == patch->version)
            decision = &g_dlc_update_decisions[i];
    if (!decision) return decide_patched_addon_storage(dlc, patch, out);
    if (!decision->merged)
        return MAKERESULT(Module_Libnx, LibnxError_NotFound);

    /* Merged before in this export: it must be merged again, or the export
       would mix two versions of this DLC. */
    FsStorage storage = {0};
    Result result = decision->use_self_fs
        ? open_self_addon_storage(&storage, dlc->application_id,
                                  (NcmStorageId)decision->storage)
        : fsOpenDataStorageByDataId(&storage, dlc->application_id,
                                    (NcmStorageId)decision->storage);
    const s64 size = R_SUCCEEDED(result) ? storage_size(&storage) : -1;
    bool matches = R_SUCCEEDED(result) && size == decision->size;
    if (matches && decision->hash_verified) {
        u8 hash[SHA256_HASH_SIZE] = {0};
        matches = hash_storage_prefix(&storage, size, hash) &&
                  memcmp(hash, decision->prefix_hash, sizeof(hash)) == 0;
    }
    if (matches) {
        *out = storage;
        return 0;
    }
    log_line("dlc-update-reopen-failed mode=%s dlc=%016llX storage=%u result=0x%08x size=%lld expected=%lld",
             decision->use_self_fs ? "self" : "hen",
             (unsigned long long)dlc->application_id, decision->storage,
             result, (long long)size, (long long)decision->size);
    if (R_SUCCEEDED(result)) fsStorageClose(&storage);
    return MAKERESULT(Module_Libnx, LibnxError_IoError);
}

static bool result_is_missing_external_key(Result result) {
    return (result & 0x3fffff) == 0x7d802;
}

static s32 list_program_indices(const NsApplicationContentMetaStatus *status,
                                u8 *out, s32 capacity) {
    if (!status || capacity <= 0) return 0;
    Result result = ncmInitialize();
    if (R_FAILED(result)) return 0;

    s32 count = 0;
    NcmContentMetaDatabase database = {0};
    result = ncmOpenContentMetaDatabase(&database, status->storageID);
    if (R_SUCCEEDED(result)) {
        NcmContentMetaKey key = {0};
        resolve_live_meta_key(&database, status, &key);
        NcmContentInfo infos[64] = {0};
        s32 written = 0;
        result = ncmContentMetaDatabaseListContentInfo(
            &database, &written, infos, 64, &key, 0);
        if (written > 64) written = 64;
        for (s32 i = 0; R_SUCCEEDED(result) && i < written; ++i) {
            if (infos[i].content_type != NcmContentType_Program) continue;
            const u8 index = infos[i].id_offset;
            s32 at = 0;
            while (at < count && out[at] < index) ++at;
            if (at < count && out[at] == index) continue;
            if (count >= capacity) break;
            memmove(&out[at + 1], &out[at], (size_t)(count - at));
            out[at] = index;
            ++count;
        }
        ncmContentMetaDatabaseClose(&database);
    }
    ncmExit();
    log_line("program-indices id=%016llX type=%u result=0x%08x count=%d",
             (unsigned long long)status->application_id, status->meta_type,
             result, count);
    return R_SUCCEEDED(result) ? count : 0;
}

s32 game_program_indices(u8 *out, s32 capacity) {
    const NsApplicationContentMetaStatus *base =
        find_program_status(NcmContentMetaType_Application);
    const NsApplicationContentMetaStatus *update =
        find_active_patch_status(base);
    return list_program_indices(update ? update : base, out, capacity);
}

void load_status_programs(const NsApplicationContentMetaStatus *status,
                          GameProgramList *out) {
    memset(out, 0, sizeof(*out));
    out->platform = PROGRAM_PLATFORM_UNKNOWN;
    if (!status || status->storageID == NcmStorageId_None) return;

    Result result = ncmInitialize();
    if (R_FAILED(result)) return;

    NcmContentMetaKey key = {0};
    NcmContentId content_ids[MAX_GAME_PROGRAMS] = {0};
    u8 attrs[MAX_GAME_PROGRAMS] = {0};
    NcmContentMetaDatabase database = {0};
    result = ncmOpenContentMetaDatabase(&database, status->storageID);
    if (R_SUCCEEDED(result)) {
        resolve_live_meta_key(&database, status, &key);
        u8 platform = PROGRAM_PLATFORM_UNKNOWN;
        if (R_SUCCEEDED(ncmContentMetaDatabaseGetPlatform(
                &database, &platform, &key)))
            out->platform = platform;

        NcmContentInfo infos[64] = {0};
        s32 written = 0;
        result = ncmContentMetaDatabaseListContentInfo(
            &database, &written, infos, 64, &key, 0);
        if (written > 64) written = 64;
        for (s32 i = 0; R_SUCCEEDED(result) && i < written; ++i) {
            if (infos[i].content_type != NcmContentType_Program) continue;
            const u8 index = infos[i].id_offset;
            int at = 0;
            while (at < out->count && out->indices[at] < index) ++at;
            if (at < out->count && out->indices[at] == index) continue;
            if (out->count >= MAX_GAME_PROGRAMS) break;
            for (int j = out->count; j > at; --j) {
                out->indices[j] = out->indices[j - 1];
                content_ids[j] = content_ids[j - 1];
                attrs[j] = attrs[j - 1];
            }
            out->indices[at] = index;
            content_ids[at] = infos[i].content_id;
            attrs[at] = infos[i].attr & 0x0f;
            ++out->count;
        }
        ncmContentMetaDatabaseClose(&database);
    }

    if (R_SUCCEEDED(result) && out->count > 0) {
        NcmContentStorage storage = {0};
        if (R_SUCCEEDED(ncmOpenContentStorage(&storage, status->storageID))) {
            for (int i = 0; i < out->count; ++i) {
                u64 runtime_id = 0;
                Result id_result = ncmContentStorageGetProgramId(
                    &storage, &runtime_id, &content_ids[i],
                    (FsContentAttributes)attrs[i]);
                if (R_SUCCEEDED(id_result)) out->runtime_ids[i] = runtime_id;
                log_line("program-info id=%016llX type=%u index=%u runtime=%016llX result=0x%08x",
                         (unsigned long long)status->application_id,
                         status->meta_type, out->indices[i],
                         (unsigned long long)out->runtime_ids[i], id_result);
            }
            ncmContentStorageClose(&storage);
        }
    } else if (R_FAILED(result)) {
        out->count = 0;
    }
    ncmExit();
}

void load_status_programs_with_base(
    const NsApplicationContentMetaStatus *status,
    const NsApplicationContentMetaStatus *base,
    GameProgramList *out) {
    load_status_programs(status, out);
    /* If a Patch CNMT only modifies a subset of programs (e.g. a Switch 2
       Edition Patch with only program1, or a partial multi-program Patch),
       union all base program indices absent from status in sorted order so
       program selectors, S2E RomFS merge, and exports never drop untouched
       base programs. */
    if (!base || base == status || out->count >= MAX_GAME_PROGRAMS)
        return;

    GameProgramList base_programs;
    load_status_programs(base, &base_programs);
    if (base_programs.count <= 0) return;

    if (out->platform == PROGRAM_PLATFORM_UNKNOWN &&
        base_programs.platform != PROGRAM_PLATFORM_UNKNOWN)
        out->platform = base_programs.platform;

    for (int b = 0; b < base_programs.count && out->count < MAX_GAME_PROGRAMS;
         ++b) {
        const u8 extra = base_programs.indices[b];
        bool exists = false;
        for (int i = 0; i < out->count; ++i) {
            if (out->indices[i] == extra) {
                exists = true;
                break;
            }
        }
        if (exists) continue;

        const u64 extra_rid = base_programs.runtime_ids[b];
        int at = 0;
        while (at < out->count && out->indices[at] < extra) ++at;
        for (int j = out->count; j > at; --j) {
            out->indices[j] = out->indices[j - 1];
            out->runtime_ids[j] = out->runtime_ids[j - 1];
        }
        out->indices[at] = extra;
        out->runtime_ids[at] = extra_rid;
        ++out->count;
        log_line("status-programs-union status=%016llX base-index=%u base-runtime=%016llX",
                 (unsigned long long)(status ? status->application_id : 0),
                 extra, (unsigned long long)extra_rid);
    }
}

static u64 program_runtime_id(const NsApplicationContentMetaStatus *status,
                              int program_index, u8 *out_index);

bool status_has_program_index(const NsApplicationContentMetaStatus *status,
                              u8 program_index) {
    if (!status || status->storageID == NcmStorageId_None) return false;
    u8 indices[MAX_GAME_PROGRAMS] = {0};
    s32 count = list_program_indices(status, indices, MAX_GAME_PROGRAMS);
    for (s32 i = 0; i < count; ++i)
        if (indices[i] == program_index) return true;
    return false;
}

s32 status_program_folders_with_base(
    const NsApplicationContentMetaStatus *status,
    const NsApplicationContentMetaStatus *base,
    const char *prefix, u8 *programs,
    char (*folders)[GAME_FOLDER_SIZE], s32 capacity) {
    s32 count = list_program_indices(status, programs, capacity);
    /* If a Patch CNMT only modifies a subset of programs, union all base
       program indices absent from status in sorted order so TAR/Extracted
       output keeps every untouched base program folder. */
    if (base && base != status && count < capacity) {
        u8 base_programs[MAX_GAME_PROGRAMS] = {0};
        const s32 base_count = list_program_indices(
            base, base_programs, MAX_GAME_PROGRAMS);
        for (s32 b = 0; b < base_count && count < capacity; ++b) {
            const u8 extra = base_programs[b];
            bool exists = false;
            for (s32 i = 0; i < count; ++i) {
                if (programs[i] == extra) {
                    exists = true;
                    break;
                }
            }
            if (exists) continue;
            s32 at = 0;
            while (at < count && programs[at] < extra) ++at;
            memmove(&programs[at + 1], &programs[at], (size_t)(count - at));
            programs[at] = extra;
            ++count;
            log_line("game-program-union prefix=%s status=%016llX base-index=%u",
                     prefix,
                     (unsigned long long)(status ? status->application_id : 0),
                     extra);
        }
    }

    if (count <= 1) {
        if (capacity > 0) {
            if (count < 1) programs[0] = 0;
            snprintf(folders[0], GAME_FOLDER_SIZE, "%s", prefix);
        }
        return count < 1 ? 1 : count;
    }

    u8 platform[8] = {0};
    bool switch1 = false;
    bool switch2 = false;
    for (s32 i = 0; i < count && i < 8; ++i) {
        u64 id = status ? program_runtime_id(status, programs[i], NULL) : 0;
        if (!id && base && base != status)
            id = program_runtime_id(base, programs[i], NULL);
        platform[i] = (u8)(id >> 56);
        if (platform[i] == 0x01) switch1 = true;
        if (platform[i] == 0x04) switch2 = true;
        log_line("game-program prefix=%s index=%u program=%016llX",
                 prefix, programs[i], (unsigned long long)id);
    }

    /* Switch 2 Editions carry the Switch 1 game (01...) and a separate
       Switch 2 program (04...), so name them after the platform. Other
       multi-program titles keep <prefix>/ with <prefix>/program<N>/. */
    bool used1 = false;
    bool used2 = false;
    for (s32 i = 0; i < count; ++i) {
        if (switch1 && switch2 && i < 8 && platform[i] == 0x01 && !used1) {
            snprintf(folders[i], GAME_FOLDER_SIZE, "%s_switch1", prefix);
            used1 = true;
        } else if (switch1 && switch2 && i < 8 && platform[i] == 0x04 &&
                   !used2) {
            snprintf(folders[i], GAME_FOLDER_SIZE, "%s_switch2", prefix);
            used2 = true;
        } else if (switch1 && switch2) {
            snprintf(folders[i], GAME_FOLDER_SIZE, "%s_program%u",
                     prefix, programs[i]);
        } else if (programs[i]) {
            snprintf(folders[i], GAME_FOLDER_SIZE, "%s/program%u",
                     prefix, programs[i]);
        } else {
            snprintf(folders[i], GAME_FOLDER_SIZE, "%s", prefix);
        }
    }
    return count;
}

s32 status_program_folders(const NsApplicationContentMetaStatus *status,
                           const char *prefix, u8 *programs,
                           char (*folders)[GAME_FOLDER_SIZE], s32 capacity) {
    return status_program_folders_with_base(status, NULL, prefix, programs,
                                            folders, capacity);
}

s32 game_program_folders(u8 *programs, char (*folders)[GAME_FOLDER_SIZE],
                         s32 capacity) {
    const NsApplicationContentMetaStatus *base =
        find_program_status(NcmContentMetaType_Application);
    const NsApplicationContentMetaStatus *update =
        find_active_patch_status(base);
    const NsApplicationContentMetaStatus *status = update ? update : base;
    return status_program_folders_with_base(
        status, update ? base : NULL, "game", programs, folders, capacity);
}

typedef struct {
    LrRegisteredLocationResolver resolver;
    u64 program_id;
    u64 owner_id;
    bool lr_initialized;
    bool resolver_open;
    bool registered;
    bool had_previous;
    char previous_path[FS_MAX_PATH];
    u8 previous_attributes[16];
} TemporaryProgramLocation;

typedef struct {
    u64 program_id;
    u64 base_program_id;
    u8 program_index;
    u8 flags;
    u8 reserved[14];
} ProgramIndexMapEntry;

typedef struct {
    ProgramIndexMapEntry previous[32];
    s32 previous_count;
    bool registered;
    u64 mapped_app_id;
    u64 mapped_runtime_id;
    u8 mapped_program_index;
} TemporaryProgramIndexMap;

static TemporaryProgramIndexMap g_romfs_program_index_map;
static bool g_romfs_native_context_active;

static Result set_program_index_map(
    const ProgramIndexMapEntry *entries, s32 count) {
    Service *fsp = fsGetServiceSession();
    serviceAssumeDomain(fsp);
    return serviceDispatchIn(fsp, 810, count,
        .buffer_attrs = {SfBufferAttr_HipcMapAlias | SfBufferAttr_In},
        .buffers = {{entries, (size_t)count * sizeof(*entries)}},
    );
}

static void add_program_index_map_entry(
    ProgramIndexMapEntry *entries, s32 *count, s32 capacity,
    u64 program_id, u64 base_program_id, u8 program_index) {
    for (s32 i = 0; i < *count; ++i) {
        if (entries[i].program_id != program_id) continue;
        entries[i].base_program_id = base_program_id;
        entries[i].program_index = program_index;
        return;
    }
    if (*count >= capacity) return;
    entries[*count].program_id = program_id;
    entries[*count].base_program_id = base_program_id;
    entries[*count].program_index = program_index;
    ++*count;
}

static Result begin_temporary_program_index_map(
    TemporaryProgramIndexMap *map, u64 application_id,
    u64 runtime_program_id, u8 program_index) {
    memset(map, 0, sizeof(*map));

    /* Reuse the active RomFS native program-index map when ExeFS needs the
       same mapping while kdrom is still mounted (avoids nested map collision
       and avoids wiping g_romfs_program_index_map on ExeFS cleanup). */
    if (map != &g_romfs_program_index_map && g_romfs_native_context_active &&
        g_romfs_program_index_map.registered &&
        g_romfs_program_index_map.mapped_app_id == application_id &&
        g_romfs_program_index_map.mapped_runtime_id == runtime_program_id &&
        g_romfs_program_index_map.mapped_program_index == program_index) {
        log_line("exefs-index-map-reuse application=%016llX runtime=%016llX index=%u",
                 (unsigned long long)application_id,
                 (unsigned long long)runtime_program_id, program_index);
        return 0;
    }

    u64 own_program_id = 0;
    Result result = svcGetInfo(
        &own_program_id, InfoType_ProgramId, CUR_PROCESS_HANDLE, 0);
    log_line("exefs-index-map-own-program result=0x%08x id=%016llX",
             result, (unsigned long long)own_program_id);
    if (R_FAILED(result)) return result;

    /* When kaiHEN was started through this game, KaiDump runs as one of its
     * Programs and FS already holds the game's own map, with every Program
     * at its index. It cannot be read back, so replacing it would lose it:
     * restoring would then point index 0 at KaiDump's own Program, and every
     * later open by index would return that Program's RomFS. */
    const u64 title_mask = 0x0000fffffffff000ULL;
    if ((own_program_id & title_mask) == (application_id & title_mask)) {
        log_line("exefs-index-map-keep own-program=%016llX application=%016llX",
                 (unsigned long long)own_program_id,
                 (unsigned long long)application_id);
        return 0;
    }

    u32 current_index = 0;
    u32 current_count = 0;
    result = fsGetProgramIndexForAccessLog(
        &current_index, &current_count);
    log_line("exefs-index-map-current result=0x%08x index=%u count=%u",
             result, current_index, current_count);
    if (R_FAILED(result)) {
        if ((result & 0x3fffff) != 0x320002) return result;
        current_index = 0;
        current_count = 1;
        log_line("exefs-index-map-current-unavailable assuming-current-homebrew index=0 count=1");
    }
    if (current_count > 1 || (current_count && current_index != 0)) {
        result = MAKERESULT(Module_Libnx, LibnxError_BadInput);
        log_result("exefs-index-map-current-invalid", result);
        return result;
    }

    /* FS does not expose the complete map, so only replace a map that is
     * empty or contains this single, index-zero homebrew process. */
    u64 current_base_id = own_program_id;
    map->previous_count = (s32)current_count;
    for (u32 i = 0; i < current_count; ++i) {
        map->previous[i].program_id = current_base_id + i;
        map->previous[i].base_program_id = current_base_id;
        map->previous[i].program_index = (u8)i;
    }

    ProgramIndexMapEntry active[34] = {0};
    s32 active_count = map->previous_count;
    memcpy(active, map->previous,
           (size_t)map->previous_count * sizeof(*active));
    add_program_index_map_entry(
        active, &active_count, 34, application_id, application_id, 0);
    add_program_index_map_entry(
        active, &active_count, 34, runtime_program_id, application_id,
        program_index);

    result = set_program_index_map(active, active_count);
    log_line("exefs-index-map-register application=%016llX runtime=%016llX index=%u previous=%d active=%d result=0x%08x",
             (unsigned long long)application_id,
             (unsigned long long)runtime_program_id, program_index,
             map->previous_count, active_count, result);
    if (R_SUCCEEDED(result)) {
        map->registered = true;
        map->mapped_app_id = application_id;
        map->mapped_runtime_id = runtime_program_id;
        map->mapped_program_index = program_index;
    }
    return result;
}

static Result end_temporary_program_index_map(
    TemporaryProgramIndexMap *map) {
    if (!map->registered) return 0;
    Result result = set_program_index_map(
        map->previous, map->previous_count);
    log_line("exefs-index-map-restore count=%d result=0x%08x",
             map->previous_count, result);
    memset(map, 0, sizeof(*map));
    return result;
}

static TemporaryProgramLocation g_romfs_program_location;

static Result begin_temporary_program_location(
    TemporaryProgramLocation *location, u64 program_id, u64 owner_id,
    const char *path, u8 attributes);
static Result end_temporary_program_location(
    TemporaryProgramLocation *location);

static void end_native_romfs_context(void) {
    if (!g_romfs_native_context_active) return;
    Result map_result = end_temporary_program_index_map(
        &g_romfs_program_index_map);
    if (R_FAILED(map_result))
        log_result("romfs-index-map-cleanup", map_result);
    Result location_result = end_temporary_program_location(
        &g_romfs_program_location);
    if (R_FAILED(location_result))
        log_result("romfs-location-cleanup", location_result);
    g_romfs_native_context_active = false;
}

static Result mount_native_status_romfs(
    u64 application_id, const NsApplicationContentMetaStatus *selected,
    const NsApplicationContentMetaStatus *base, bool allow_patch,
    bool *romfs_device) {
    end_native_romfs_context();

    if (!selected)
        return MAKERESULT(Module_Libnx, LibnxError_NotFound);

    char path[FS_MAX_PATH] = {0};
    FsContentAttributes attributes = 0;
    u64 runtime_program_id = 0;
    u8 program_index = 0;
    Result result = resolve_installed_content_info(
        selected, NcmContentType_Program, path, sizeof(path), &attributes,
        &runtime_program_id, &program_index);
    log_line("romfs-native-resolve application=%016llX runtime=%016llX index=%u attributes=%u result=0x%08x path=%s",
             (unsigned long long)application_id,
             (unsigned long long)runtime_program_id, program_index,
             attributes, result, R_SUCCEEDED(result) ? path : "(unavailable)");
    if (R_FAILED(result)) return result;

    /* Ordinary titles already have a working system location. This route is
     * for Programs with a native runtime ID of their own: the Switch 2
     * program of a Switch 2 Edition (index 1), or a Switch 1 game whose
     * update replaces its program with a Switch 2 one at index 0. */
    if (!runtime_program_id || runtime_program_id == application_id)
        return MAKERESULT(Module_Libnx, LibnxError_NotFound);

    result = begin_temporary_program_location(
        &g_romfs_program_location, runtime_program_id, application_id,
        path, (u8)attributes);
    if (R_FAILED(result)) return result;
    g_romfs_native_context_active = true;

    /* Index 0 belongs to the application itself, so it needs no entry. */
    if (program_index) {
        result = begin_temporary_program_index_map(
            &g_romfs_program_index_map, application_id, runtime_program_id,
            program_index);
        if (R_FAILED(result)) {
            end_native_romfs_context();
            return result;
        }
    }

    FsFileSystem filesystem = {0};
    bool selected_license_prepared = false;
    if (allow_patch) {
        result = fsOpenFileSystemWithPatch(
            &filesystem, runtime_program_id, (FsFileSystemType)1);
        log_line("romfs-native-open-patch runtime=%016llX result=0x%08x",
                 (unsigned long long)runtime_program_id, result);
        const NsApplicationContentMetaStatus *licenses[] = {
            selected,
            (base && base != selected) ? base : NULL,
        };
        for (size_t i = 0;
             i < sizeof(licenses) / sizeof(licenses[0]) &&
                 result_is_missing_external_key(result);
             ++i) {
            const NsApplicationContentMetaStatus *license = licenses[i];
            if (!license) continue;
            char license_path[FS_MAX_PATH] = {0};
            FsContentAttributes license_attributes = 0;
            Result prepare_result = resolve_installed_content(
                license, NcmContentType_Program, license_path,
                sizeof(license_path), &license_attributes);
            if (license == selected) selected_license_prepared = true;
            log_line("romfs-native-license-retry stage=patch source=%016llX type=%u result=0x%08x",
                     (unsigned long long)license->application_id,
                     license->meta_type, prepare_result);
            if (R_FAILED(prepare_result)) continue;
            result = fsOpenFileSystemWithPatch(
                &filesystem, runtime_program_id, (FsFileSystemType)1);
            log_line("romfs-native-open-patch-retry source=%016llX runtime=%016llX result=0x%08x",
                     (unsigned long long)license->application_id,
                     (unsigned long long)runtime_program_id, result);
        }
        if (R_FAILED(result) && base) {
            /* The fallbacks below open the selected Program on its own. When the
               base has this Program too (same runtime program ID), the update's
               is only the delta on top of it: it can mount, but every file that
               comes from the base fails to read. A Program the update adds, even
               at an index the base uses for another program, is complete, so it
               may still be opened alone. */
            u8 base_programs[8] = {0};
            const s32 base_count = list_program_indices(base, base_programs, 8);
            bool base_has_program = false;
            for (s32 i = 0; i < base_count && !base_has_program; ++i)
                if (program_runtime_id(base, base_programs[i], NULL) ==
                    runtime_program_id)
                    base_has_program = true;
            log_line("romfs-native-update-program index=%u runtime=%016llX base-has-program=%u",
                     program_index, (unsigned long long)runtime_program_id,
                     base_has_program);
            if (base_has_program) {
                log_line("romfs-native-skip-update-only reason=update-romfs-needs-base");
                end_native_romfs_context();
                return result;
            }
        }
    } else {
        result = MAKERESULT(Module_Libnx, LibnxError_NotFound);
    }
    if (R_FAILED(result)) {
        Result id_result = fsOpenFileSystemWithId(
            &filesystem, runtime_program_id, (FsFileSystemType)1,
            path, attributes);
        log_line("romfs-native-open-id runtime=%016llX result=0x%08x",
                 (unsigned long long)runtime_program_id, id_result);
        if (result_is_missing_external_key(id_result) &&
            !selected_license_prepared) {
            selected_license_prepared = true;
            char license_path[FS_MAX_PATH] = {0};
            FsContentAttributes license_attributes = 0;
            Result prepare_result = resolve_installed_content(
                selected, NcmContentType_Program, license_path,
                sizeof(license_path), &license_attributes);
            log_line("romfs-native-license-retry stage=id source=%016llX type=%u result=0x%08x",
                     (unsigned long long)selected->application_id,
                     selected->meta_type, prepare_result);
            if (R_SUCCEEDED(prepare_result)) {
                id_result = fsOpenFileSystemWithId(
                    &filesystem, runtime_program_id, (FsFileSystemType)1,
                    path, attributes);
                log_line("romfs-native-open-id-retry runtime=%016llX result=0x%08x",
                         (unsigned long long)runtime_program_id, id_result);
            }
        }
        result = R_SUCCEEDED(id_result)
            ? 0
            : (allow_patch ? prefer_romfs_failure(result, id_result)
                           : id_result);
    }
    if (R_SUCCEEDED(result)) {
        int device = fsdevMountDevice("kdrom", filesystem);
        log_line("romfs-native-mount-filesystem device=%d", device);
        if (device >= 0) {
            *romfs_device = false;
            return 0;
        }
        /* fsdevMountDevice closes filesystem on failure. */
        result = MAKERESULT(Module_Libnx, LibnxError_TooManyDevOpTabs);
    }

    FsStorage storage = {0};
    Result storage_result = open_data_storage_by_path(
        &storage, path, attributes, 1);
    log_line("romfs-native-open-storage runtime=%016llX result=0x%08x",
             (unsigned long long)runtime_program_id, storage_result);
    if (result_is_missing_external_key(storage_result) &&
        !selected_license_prepared) {
        selected_license_prepared = true;
        char license_path[FS_MAX_PATH] = {0};
        FsContentAttributes license_attributes = 0;
        Result prepare_result = resolve_installed_content(
            selected, NcmContentType_Program, license_path,
            sizeof(license_path), &license_attributes);
        log_line("romfs-native-license-retry stage=storage source=%016llX type=%u result=0x%08x",
                 (unsigned long long)selected->application_id,
                 selected->meta_type, prepare_result);
        if (R_SUCCEEDED(prepare_result)) {
            storage_result = open_data_storage_by_path(
                &storage, path, attributes, 1);
            log_line("romfs-native-open-storage-retry runtime=%016llX result=0x%08x",
                     (unsigned long long)runtime_program_id, storage_result);
        }
    }
    if (R_SUCCEEDED(storage_result)) {
        storage_result = romfsMountFromStorage(storage, 0, "kdrom");
        log_line("romfs-native-mount-storage result=0x%08x",
                 storage_result);
        if (R_SUCCEEDED(storage_result)) {
            *romfs_device = true;
            return 0;
        }
        /* romfsMountFromStorage closes storage on mount failure. */
    }

    end_native_romfs_context();
    return prefer_romfs_failure(result, storage_result);
}

static Result mount_native_title_romfs(u64 application_id,
                                       bool *romfs_device) {
    const NsApplicationContentMetaStatus *base =
        find_program_status(NcmContentMetaType_Application);
    const NsApplicationContentMetaStatus *update =
        find_active_patch_status(base);
    const NsApplicationContentMetaStatus *selected = update ? update : base;
    return mount_native_status_romfs(
        application_id, selected, selected == update ? base : NULL,
        true, romfs_device);
}

Result mount_base_program_romfs(u64 application_id,
                                const NsApplicationContentMetaStatus *status,
                                bool *romfs_device) {
    if (!status) return MAKERESULT(Module_Libnx, LibnxError_NotFound);
    return mount_native_status_romfs(
        application_id, status, NULL, false, romfs_device);
}

/* When KaiDump is launched through the selected game, g_self_fs lets FS
 * return the same patched RomFS/DLC that the running game sees. This is useful
 * for titles whose update key cannot be prepared through ES. */
static u8 g_self_own_program_index;

void close_self_filesystem_session(void) {
    if (!g_self_fs_active) return;
    serviceClose(&g_self_fs);
    g_self_fs_active = false;
    g_self_own_program_index = 0;
    log_line("romfs-self-session-closed");
}

static Result open_self_filesystem_session(void) {
    if (g_self_fs_active) return 0;

    Handle session = INVALID_HANDLE;
    Result result = smGetServiceOriginal(&session, smEncodeName("fsp-srv"));
    log_line("romfs-self-session-open result=0x%08x", result);
    if (R_FAILED(result)) return result;

    serviceCreate(&g_self_fs, session);
    const u64 pid_placeholder = 0;
    result = serviceDispatchIn(&g_self_fs, 1, pid_placeholder,
        .in_send_pid = true,
    );
    log_result("romfs-self-set-current-process", result);
    if (R_FAILED(result)) {
        serviceClose(&g_self_fs);
        return result;
    }

    g_self_fs_active = true;
    return 0;
}

static Result open_self_data_storage(FsStorage *out, bool current_program,
                                     u8 program_index) {
    Result result = open_self_filesystem_session();
    if (R_FAILED(result)) return result;

    if (current_program) {
        result = serviceDispatch(&g_self_fs, 200,
            .out_num_objects = 1,
            .out_objects = &out->s,
        );
        log_result("romfs-self-open-current-process", result);
        if (R_SUCCEEDED(result)) return 0;
    }

    Result index_result = serviceDispatchIn(&g_self_fs, 205, program_index,
        .out_num_objects = 1,
        .out_objects = &out->s,
    );
    log_line("romfs-self-open-program-index index=%u result=0x%08x",
             program_index, index_result);
    return R_SUCCEEDED(index_result) || !current_program ? index_result
                                                         : result;
}

/* Runtime program id of the Program at a given index (or the automatic
   choice for -1). */
static u64 program_runtime_id(const NsApplicationContentMetaStatus *status,
                              int program_index, u8 *out_index) {
    const int previous = g_program_index_override;
    g_program_index_override = program_index;
    char path[FS_MAX_PATH] = {0};
    FsContentAttributes attributes = 0;
    u64 runtime_program_id = 0;
    u8 resolved_index = 0;
    Result result = resolve_installed_content_info(
        status, NcmContentType_Program, path, sizeof(path), &attributes,
        &runtime_program_id, &resolved_index);
    g_program_index_override = previous;
    if (out_index) *out_index = resolved_index;
    return R_SUCCEEDED(result) ? runtime_program_id : 0;
}

static Result mount_self_title_romfs_device(u64 application_id,
                                            bool *romfs_device,
                                            const char *device_name,
                                            bool check_header, bool base_only) {
    if (!device_name || !device_name[0] || !romfs_device)
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    close_self_filesystem_session();
    g.romfs_self_matched = false;

    u64 process_program_id = 0;
    Result id_result = svcGetInfo(&process_program_id, InfoType_ProgramId,
                                  CUR_PROCESS_HANDLE, 0);
    if (R_FAILED(id_result)) process_program_id = 0;

    const NsApplicationContentMetaStatus *base =
        find_program_status(NcmContentMetaType_Application);
    const NsApplicationContentMetaStatus *update =
        find_active_patch_status(base);
    /* A base-only primary mounted the base program, not the Patch: probe
       that same meta, not the update. */
    const NsApplicationContentMetaStatus *selected =
        base_only ? base : (update ? update : base);

    /* The Program this export wants, and the one KaiDump is running as. */
    u8 wanted_index = g_program_index_override >= 0
        ? (u8)g_program_index_override : 0;
    u64 wanted_runtime = selected
        ? program_runtime_id(selected, g_program_index_override,
                             &wanted_index)
        : 0;
    if (g_program_index_override >= 0 && !wanted_runtime) {
        log_line("romfs-self-check process=%016llX id-result=0x%08x application=%016llX wanted-index=%d missing-in-selected",
                 (unsigned long long)process_program_id, id_result,
                 (unsigned long long)application_id,
                 g_program_index_override);
        return MAKERESULT(Module_Libnx, LibnxError_NotFound);
    }
    bool matches = false;
    u8 own_index = 0;
    if (process_program_id && process_program_id == wanted_runtime) {
        matches = true;
        own_index = wanted_index;
    } else if (process_program_id && selected) {
        u8 indices[8] = {0};
        s32 count = list_program_indices(selected, indices, 8);
        for (s32 i = 0; i < count && !matches; ++i) {
            if (program_runtime_id(selected, indices[i], NULL) !=
                process_program_id)
                continue;
            matches = true;
            own_index = indices[i];
        }
        if (!matches && selected == update && base) {
            u8 base_indices[8] = {0};
            s32 base_count = list_program_indices(base, base_indices, 8);
            for (s32 i = 0; i < base_count && !matches; ++i) {
                if (program_runtime_id(base, base_indices[i], NULL) !=
                    process_program_id)
                    continue;
                matches = true;
                own_index = base_indices[i];
            }
        }
    }

    log_line("romfs-self-check process=%016llX id-result=0x%08x application=%016llX runtime=%016llX wanted-index=%u own-index=%u match=%u",
             (unsigned long long)process_program_id, id_result,
             (unsigned long long)application_id,
             (unsigned long long)wanted_runtime, wanted_index, own_index,
             matches);
    if (!matches) return MAKERESULT(Module_Libnx, LibnxError_NotFound);
    g.romfs_self_matched = true;
    g_self_own_program_index = own_index;

    FsStorage storage = {0};
    /* With check_header, skip cmd 200: it returns the merged RomFS built
       for the running process, which has a header even when this program's
       own RomFS is a delta. The header check must see the by-index cmd 205
       storage instead. */
    Result result = open_self_data_storage(
        &storage, wanted_index == own_index && !check_header, wanted_index);
    if (R_SUCCEEDED(result)) {
        s64 size = 0;
        Result size_result = fsStorageGetSize(&storage, &size);
        log_line("romfs-self-storage size-result=0x%08x size=%lld",
                 size_result, (long long)size);
        if (check_header && !storage_has_romfs_header(&storage)) {
            /* A patch/BKTR RomFS has no RomFS header of its own: it is a
               delta over another program, not a self-contained RomFS. */
            fsStorageClose(&storage);
            result = MAKERESULT(Module_Libnx, LibnxError_BadInput);
            log_line("romfs-self-header-check device=%s result=0x%08x: patch RomFS, not self-contained",
                     device_name, result);
            close_self_filesystem_session();
            return result;
        }
        result = romfsMountFromStorage(storage, 0, device_name);
        log_line("romfs-self-mount device=%s result=0x%08x", device_name,
                 result);
        if (R_SUCCEEDED(result)) {
            *romfs_device = true;
            return 0;
        }
    }

    close_self_filesystem_session();
    return result;
}

static Result mount_self_title_romfs(u64 application_id,
                                     bool *romfs_device) {
    return mount_self_title_romfs_device(application_id, romfs_device,
                                         "kdrom", false, false);
}

/* Route 2 of the standalone check: classify the chosen program's content
   entry in the active meta (Patch when installed, else Application). A
   Program entry in the base meta is full. In a Patch meta it is a delta
   when the base meta already carries a program with the same runtime ID,
   and full when the Patch adds that program (the same distinction
   mount_native_status_romfs() already relies on). Reuses the existing
   content-info resolution; no new NCM/FS calls. */
static StandaloneContentType probe_standalone_content_type(
    u8 program_index, bool base_only) {
    const NsApplicationContentMetaStatus *base =
        find_program_status(NcmContentMetaType_Application);
    const NsApplicationContentMetaStatus *update =
        find_active_patch_status(base);
    /* A base-only primary mounted the base program, not the Patch: classify
       the base entry, not the update's. */
    const NsApplicationContentMetaStatus *selected =
        base_only ? base : (update ? update : base);
    if (!selected) return STANDALONE_TYPE_UNKNOWN;

    char path[FS_MAX_PATH] = {0};
    FsContentAttributes attributes = 0;
    u64 runtime_id = 0;
    u8 resolved_index = 0;
    const int previous = g_program_index_override;
    g_program_index_override = program_index;
    Result result = resolve_installed_content_info(
        selected, NcmContentType_Program, path, sizeof(path), &attributes,
        &runtime_id, &resolved_index);
    g_program_index_override = previous;
    if (R_FAILED(result) || !runtime_id) return STANDALONE_TYPE_UNKNOWN;
    if (selected->meta_type == NcmContentMetaType_Application)
        return STANDALONE_TYPE_FULL;
    if (selected->meta_type != NcmContentMetaType_Patch || !base ||
        base == selected)
        return STANDALONE_TYPE_UNKNOWN;
    u8 indices[8] = {0};
    const s32 count = list_program_indices(base, indices, 8);
    /* list_program_indices returns 0 on a scan failure as well as on a
       genuinely empty base meta, and program_runtime_id returns 0 on a
       resolution failure: neither can prove the Patch entry is full, so
       fail closed to UNKNOWN (merge) instead of falling through to FULL. */
    if (count <= 0) return STANDALONE_TYPE_UNKNOWN;
    for (s32 i = 0; i < count; ++i) {
        const u64 base_id = program_runtime_id(base, indices[i], NULL);
        if (!base_id) return STANDALONE_TYPE_UNKNOWN;
        if (base_id == runtime_id) return STANDALONE_TYPE_PATCH;
    }
    return STANDALONE_TYPE_FULL;
}

/* Runs both standalone routes for a Switch 2 Edition program whose
   fallback merge was planned, and logs both results unconditionally.
   Returns true only when both routes agree the program is standalone,
   so the caller skips the companion RomFS merge. Route 1 probes the
   program's own RomFS through the self-route mount on a scratch device
   ("kdprobe"), unmounting it afterwards, so the primary "kdrom" mount
   and the fallback mount are undisturbed. The self-route mount closes
   and reopens the self-FS session as it goes, so the probe restores the
   (active, matched, own-index) triple it found on entry. */
bool probe_program_standalone(u64 application_id, u64 runtime_id,
                              u8 program_index, bool base_only) {
    if (program_index == PROGRAM_INDEX_AUTO ||
        program_index == PROGRAM_INDEX_ALL) {
        log_line("standalone-check id=%016llX type=unknown mount=unknown",
                 (unsigned long long)runtime_id);
        return false;
    }
    const StandaloneContentType type =
        probe_standalone_content_type(program_index, base_only);

    const bool active_before = g_self_fs_active;
    const bool matched_before = g.romfs_self_matched;
    const u8 own_before = g_self_own_program_index;
    const int previous = g_program_index_override;
    g_program_index_override = program_index;
    bool probe_device = false;
    const Result probe_result = mount_self_title_romfs_device(
        application_id, &probe_device, "kdprobe", true, base_only);
    g_program_index_override = previous;
    /* mount_self_title_romfs_device closes the session on entry and
       leaves it closed on most failure paths (open on success), so
       restore the active flag together with the bookkeeping it resets:
       a closed session here would make the fallback skip its self route
       and a stale own-index would make it use cmd 200 for the wrong
       program. Restore after any close/open so the reset own-index
       (0) cannot overwrite own_before. */
    if (active_before && !g_self_fs_active) {
        const Result restore_result = open_self_filesystem_session();
        if (R_FAILED(restore_result))
            log_line("standalone-check self-session-restore result=0x%08x",
                     restore_result);
    } else if (!active_before && g_self_fs_active) {
        close_self_filesystem_session();
    }
    /* Only restore the matched/own-index bookkeeping when the session is
       back in its entry state: restoring it after a failed reopen would
       claim a live self-route match with no session open. */
    if (g_self_fs_active == active_before) {
        g.romfs_self_matched = matched_before;
        g_self_own_program_index = own_before;
    }

    StandaloneMountResult mount = STANDALONE_MOUNT_FAIL;
    if (R_SUCCEEDED(probe_result)) {
        mount = STANDALONE_MOUNT_OK;
        if (probe_device) romfsUnmount("kdprobe");
        else fsdevUnmountDevice("kdprobe");
    } else if (R_VALUE(probe_result) ==
               R_VALUE(MAKERESULT(Module_Libnx, LibnxError_NotFound))) {
        /* NotFound is the self-route's "not launched through this title"
           (or program absent from the selected meta) signal: the mount
           route could not probe at all, which is inconclusive, not a
           conclusive failure. Header-check and mount failures stay FAIL. */
        mount = STANDALONE_MOUNT_UNKNOWN;
    }
    log_line("standalone-check id=%016llX type=%s mount=%s",
             (unsigned long long)runtime_id,
             standalone_content_type_name(type),
             standalone_mount_result_name(mount));
    if (standalone_fallback_decision(type, mount) ==
        STANDALONE_DECISION_SKIP_FALLBACK) {
        log_line("standalone-program1-skip-fallback id=%016llX type=%s mount=%s",
                 (unsigned long long)runtime_id,
                 standalone_content_type_name(type),
                 standalone_mount_result_name(mount));
        return true;
    }
    if ((type == STANDALONE_TYPE_FULL && mount == STANDALONE_MOUNT_FAIL) ||
        (type == STANDALONE_TYPE_PATCH && mount == STANDALONE_MOUNT_OK)) {
        log_line("standalone-check-disagree id=%016llX type=%s mount=%s",
                 (unsigned long long)runtime_id,
                 standalone_content_type_name(type),
                 standalone_mount_result_name(mount));
    }
    return false;
}

void unmount_title_romfs(const char *name, bool romfs_device) {
    if (romfs_device) romfsUnmount(name);
    else fsdevUnmountDevice(name);
    end_native_romfs_context();
    close_self_filesystem_session();
}

void unmount_fallback_program_romfs(const char *device_name,
                                    bool romfs_device) {
    if (!device_name || !device_name[0]) return;
    if (romfs_device) romfsUnmount(device_name);
    else fsdevUnmountDevice(device_name);
}

Result mount_fallback_program_romfs(u64 application_id, u8 program_index,
                                    bool base_only, const char *device_name,
                                    bool *romfs_device,
                                    bool *fallback_base_only) {
    if (!device_name || !device_name[0] || !romfs_device)
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    *romfs_device = false;
    if (fallback_base_only) *fallback_base_only = false;

    Result last = MAKERESULT(Module_Libnx, LibnxError_NotFound);

    /* 1. When KaiDump is running inside the Switch 2 Edition title and the
          primary RomFS already opened g_self_fs, reuse that same session to
          open the companion program's patched RomFS via cmd 205 (or 200). */
    if (!base_only && g_self_fs_active) {
        FsStorage storage = {0};
        Result result = open_self_data_storage(
            &storage, program_index == g_self_own_program_index, program_index);
        if (R_SUCCEEDED(result)) {
            Result mount_result = romfsMountFromStorage(storage, 0, device_name);
            log_line("romfs-fallback-self-mount index=%u device=%s result=0x%08x",
                     program_index, device_name, mount_result);
            if (R_SUCCEEDED(mount_result)) {
                *romfs_device = true;
                return 0;
            }
            /* romfsMountFromStorage closes storage on mount failure. */
            last = mount_result;
        } else {
            last = result;
        }
    }

    /* 2. Non-self patched route for program 0 (does not touch g_self_fs or
          g_romfs_native_context_active). */
    if (!base_only && program_index == 0) {
        Result result = romfsMountDataStorageFromProgram(
            application_id, device_name);
        log_line("romfs-fallback-program title=%016llX device=%s result=0x%08x",
                 (unsigned long long)application_id, device_name, result);
        if (R_SUCCEEDED(result)) {
            *romfs_device = true;
            return 0;
        }
        last = prefer_romfs_failure(last, result);

        FsFileSystem filesystem = {0};
        result = fsOpenFileSystemWithPatch(
            &filesystem, application_id, (FsFileSystemType)1);
        log_line("romfs-fallback-patch title=%016llX device=%s result=0x%08x",
                 (unsigned long long)application_id, device_name, result);
        if (R_SUCCEEDED(result)) {
            int device = fsdevMountDevice(device_name, filesystem);
            log_line("romfs-fallback-patch-mount device=%d", device);
            if (device >= 0) {
                *romfs_device = false;
                return 0;
            }
            /* fsdevMountDevice closes filesystem on failure. */
            last = MAKERESULT(Module_Libnx, LibnxError_TooManyDevOpTabs);
        } else {
            last = prefer_romfs_failure(last, result);
        }
    }

    /* 3. Direct base-NCA fallback (Application only — never open a delta Patch
          NCA standalone). Prepares ES license for digital/eShop titles and
          signals fallback_base_only when a Patch also modifies this program. */
    const NsApplicationContentMetaStatus *target =
        find_program_status(NcmContentMetaType_Application);
    const NsApplicationContentMetaStatus *patch =
        find_active_patch_status(target);
    if (!target) return last;

    const bool patch_modifies_fallback = !base_only && patch &&
        status_has_program_index(patch, program_index);

    char path[FS_MAX_PATH] = {0};
    FsContentAttributes attributes = 0;
    u64 runtime_program_id = 0;
    const int previous = g_program_index_override;
    g_program_index_override = program_index;
    Result result = resolve_installed_content_impl(
        target, NcmContentType_Program, path, sizeof(path), &attributes,
        true, &runtime_program_id, NULL);
    g_program_index_override = previous;
    log_line("romfs-fallback-resolve index=%u runtime=%016llX result=0x%08x path=%s",
             program_index, (unsigned long long)runtime_program_id, result,
             R_SUCCEEDED(result) ? path : "(unavailable)");
    if (R_FAILED(result)) return prefer_romfs_failure(last, result);

    FsStorage storage = {0};
    result = open_data_storage_by_path(&storage, path, attributes, 1);
    log_line("romfs-fallback-open-storage index=%u result=0x%08x",
             program_index, result);
    if (R_SUCCEEDED(result) && patch && !storage_has_romfs_header(&storage)) {
        fsStorageClose(&storage);
        result = MAKERESULT(Module_Libnx, KAIDUMP_ERROR_DATA_IN_UPDATE);
        log_line("romfs-fallback-base-empty: companion program0 base has no RomFS header");
    }
    if (R_SUCCEEDED(result)) {
        Result mount_result = romfsMountFromStorage(storage, 0, device_name);
        log_line("romfs-fallback-mount-storage device=%s result=0x%08x",
                 device_name, mount_result);
        if (R_SUCCEEDED(mount_result)) {
            if (patch_modifies_fallback) {
                if (fallback_base_only) *fallback_base_only = true;
                log_line("romfs-fallback-warning base-only: patched program%u could not be opened; using base program%u",
                         program_index, program_index);
            }
            *romfs_device = true;
            return 0;
        }
        /* romfsMountFromStorage closes storage on mount failure. */
        last = prefer_romfs_failure(last, mount_result);
    } else {
        last = prefer_romfs_failure(last, result);
    }

    if (R_VALUE(result) ==
        R_VALUE(MAKERESULT(Module_Libnx, KAIDUMP_ERROR_DATA_IN_UPDATE)))
        return prefer_romfs_failure(last, result);

    FsFileSystem filesystem = {0};
    result = fsOpenFileSystemWithId(
        &filesystem, runtime_program_id ? runtime_program_id : application_id,
        (FsFileSystemType)1, path, attributes);
    log_line("romfs-fallback-open-fs index=%u result=0x%08x",
             program_index, result);
    if (R_SUCCEEDED(result)) {
        int device = fsdevMountDevice(device_name, filesystem);
        log_line("romfs-fallback-mount-fs device=%d", device);
        if (device >= 0) {
            if (patch_modifies_fallback) {
                if (fallback_base_only) *fallback_base_only = true;
                log_line("romfs-fallback-warning base-only: patched program%u could not be opened; using base program%u",
                         program_index, program_index);
            }
            *romfs_device = false;
            return 0;
        }
        /* fsdevMountDevice closes filesystem on failure. */
        return MAKERESULT(Module_Libnx, LibnxError_TooManyDevOpTabs);
    }
    return prefer_romfs_failure(last, result);
}

static bool result_is_missing_program_location(Result result) {
    u32 value = result & 0x3fffff;
    return value == 0x408 || value == 0x1408;
}

static Result write_registered_program_location(
    LrRegisteredLocationResolver *resolver, u64 program_id, u64 owner_id,
    const char *path, const u8 attributes[16]) {
    struct {
        u64 program_id;
        u64 owner_id;
        u8 attributes[16];
    } input = {
        .program_id = program_id,
        .owner_id = owner_id,
    };
    memcpy(input.attributes, attributes, sizeof(input.attributes));
    char send_path[FS_MAX_PATH] = {0};
    size_t path_length = strnlen(path, sizeof(send_path));
    if (path_length >= sizeof(send_path))
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    memcpy(send_path, path, path_length + 1);

    return serviceDispatchIn(&resolver->s, 1, input,
        .buffer_attrs = {SfBufferAttr_HipcPointer | SfBufferAttr_In},
        .buffers = {{send_path, sizeof(send_path)}},
    );
}

static Result end_temporary_program_location(
    TemporaryProgramLocation *location);

static Result begin_temporary_program_location(
    TemporaryProgramLocation *location, u64 program_id, u64 owner_id,
    const char *path, u8 attributes) {
    memset(location, 0, sizeof(*location));
    location->program_id = program_id;
    location->owner_id = owner_id;

    Result result = lrInitialize();
    log_result("exefs-location-initialize", result);
    if (R_FAILED(result)) return result;
    location->lr_initialized = true;

    result = lrOpenRegisteredLocationResolver(&location->resolver);
    log_result("exefs-location-open-registered", result);
    if (R_FAILED(result)) goto fail;
    location->resolver_open = true;

    Result previous_result = resolve_location_path(
        &location->resolver.s, 0, program_id, location->previous_path,
        location->previous_attributes);
    if (R_SUCCEEDED(previous_result)) {
        location->had_previous = true;
        log_line("exefs-location-previous program=%016llX attributes=%u path=%s",
                 (unsigned long long)program_id,
                 location->previous_attributes[0], location->previous_path);
    } else if (result_is_missing_program_location(previous_result)) {
        log_line("exefs-location-previous program=%016llX absent result=0x%08x",
                 (unsigned long long)program_id, previous_result);
    } else {
        result = previous_result;
        log_result("exefs-location-read-previous", result);
        goto fail;
    }

    u8 location_attributes[16] = {attributes};
    result = write_registered_program_location(
        &location->resolver, program_id, owner_id, path,
        location_attributes);
    log_line("exefs-location-register program=%016llX owner=%016llX attributes=%u result=0x%08x path=%s",
             (unsigned long long)program_id,
             (unsigned long long)owner_id, attributes, result, path);
    if (R_FAILED(result)) goto fail;
    location->registered = true;

    char verified_path[FS_MAX_PATH] = {0};
    u8 verified_attributes[16] = {0};
    result = resolve_location_path(
        &location->resolver.s, 0, program_id, verified_path,
        verified_attributes);
    log_line("exefs-location-verify program=%016llX attributes=%u result=0x%08x path=%s",
             (unsigned long long)program_id, verified_attributes[0], result,
             R_SUCCEEDED(result) ? verified_path : "(unavailable)");
    if (R_SUCCEEDED(result)) return 0;

fail:
    if (location->registered) {
        Result failure = result;
        end_temporary_program_location(location);
        return failure;
    }
    if (location->resolver_open) {
        serviceClose(&location->resolver.s);
        location->resolver_open = false;
    }
    if (location->lr_initialized) {
        lrExit();
        location->lr_initialized = false;
    }
    return result;
}

static Result end_temporary_program_location(
    TemporaryProgramLocation *location) {
    Result result = 0;
    if (location->registered && location->resolver_open) {
        if (location->had_previous) {
            result = write_registered_program_location(
                &location->resolver, location->program_id,
                location->owner_id, location->previous_path,
                location->previous_attributes);
            log_line("exefs-location-restore program=%016llX attributes=%u result=0x%08x path=%s",
                     (unsigned long long)location->program_id,
                     location->previous_attributes[0], result,
                     location->previous_path);
        } else {
            result = serviceDispatchIn(
                &location->resolver.s, 2, location->program_id);
            log_line("exefs-location-unregister program=%016llX result=0x%08x",
                     (unsigned long long)location->program_id, result);
        }
    }
    if (location->resolver_open)
        serviceClose(&location->resolver.s);
    if (location->lr_initialized)
        lrExit();
    memset(location, 0, sizeof(*location));
    return result;
}

/* Registered program locations ---------------------------------------------
 * fsp-ldr resolves a program through the RegisteredLocationResolver before
 * the storage's own resolver. NS registers the running game's program there
 * (pointing at its update), and an update's Program keeps the application's
 * program id, so without a registration of our own the wrong NCA is opened:
 *  - an update's ExeFS would come from the base game, and
 *  - while launched through the game, the base ExeFS would come from the
 *    update (with the base's attributes, failing 2002-4058).
 * Register the selected NCA for the duration of the open and restore the
 * previous registration afterwards. */
static bool registered_location_conflicts(u64 program_id, const char *path) {
    if (R_FAILED(lrInitialize())) return false;
    bool conflict = false;
    LrRegisteredLocationResolver resolver = {0};
    if (R_SUCCEEDED(lrOpenRegisteredLocationResolver(&resolver))) {
        char current[FS_MAX_PATH] = {0};
        u8 current_attributes[16] = {0};
        Result result = resolve_location_path(
            &resolver.s, 0, program_id, current, current_attributes);
        conflict = R_SUCCEEDED(result) && strcmp(current, path);
        log_line("exefs-registered-location program=%016llX result=0x%08x conflict=%u path=%s",
                 (unsigned long long)program_id, result, conflict,
                 R_SUCCEEDED(result) ? current : "(none)");
        serviceClose(&resolver.s);
    }
    lrExit();
    return conflict;
}

/* Verifies that the opened ExeFS /main.npdm ACI0 program ID matches the
   expected runtime program ID, catching unpatched LayeredFS exefs.nsp /
   exefs/main.npdm redirects or LocationResolver misrouting. */
static Result verify_exefs_npdm_program_id(FsFileSystem *filesystem,
                                           u64 expected_runtime_id,
                                           bool exact_match,
                                           u64 attempt) {
    FsFile file = {0};
    Result open_res = fsFsOpenFile(filesystem, "/main.npdm",
                                   FsOpenMode_Read, &file);
    if (R_FAILED(open_res)) {
        log_line("exefs-npdm-open-failed attempt=%llu expected=%016llX result=0x%08x",
                 (unsigned long long)attempt,
                 (unsigned long long)expected_runtime_id, open_res);
        return 0;
    }
    s64 npdm_size = 0;
    Result size_res = fsFileGetSize(&file, &npdm_size);
    if (R_FAILED(size_res) || npdm_size < 0x80 || npdm_size > 256 * 1024) {
        fsFileClose(&file);
        log_line("exefs-npdm-size-skip attempt=%llu result=0x%08x size=%lld",
                 (unsigned long long)attempt, size_res, (long long)npdm_size);
        return 0;
    }
    uint8_t *buf = malloc((size_t)npdm_size);
    if (!buf) {
        fsFileClose(&file);
        return 0;
    }
    u64 got = 0;
    Result read_res = fsFileRead(&file, 0, buf, (u64)npdm_size,
                                 FsReadOption_None, &got);
    fsFileClose(&file);
    if (R_FAILED(read_res) || got != (u64)npdm_size) {
        free(buf);
        log_line("exefs-npdm-read-skip attempt=%llu result=0x%08x got=%llu size=%lld",
                 (unsigned long long)attempt, read_res,
                 (unsigned long long)got, (long long)npdm_size);
        return 0;
    }

    uint64_t npdm_program_id = 0;
    char npdm_name[24] = {0};
    bool parsed = npdm_parse_program_id(buf, (size_t)npdm_size,
                                        &npdm_program_id,
                                        npdm_name, sizeof(npdm_name));
    free(buf);
    if (!parsed) {
        log_line("exefs-npdm-parse-failed attempt=%llu expected=%016llX size=%lld",
                 (unsigned long long)attempt,
                 (unsigned long long)expected_runtime_id,
                 (long long)npdm_size);
        return 0;
    }

    const bool matched = exact_match
        ? (npdm_program_id == expected_runtime_id)
        : ((npdm_program_id & ~0xfffULL) == (expected_runtime_id & ~0xfffULL));
    log_line("exefs-npdm-verify attempt=%llu expected=%016llX actual=%016llX exact=%u matched=%u name=%s",
             (unsigned long long)attempt,
             (unsigned long long)expected_runtime_id,
             (unsigned long long)npdm_program_id,
             (unsigned)exact_match, (unsigned)matched,
             npdm_name[0] ? npdm_name : "(empty)");
    if (!matched) {
        log_line("exefs-npdm-mismatch attempt=%llu expected=%016llX actual=%016llX name=%s",
                 (unsigned long long)attempt,
                 (unsigned long long)expected_runtime_id,
                 (unsigned long long)npdm_program_id,
                 npdm_name[0] ? npdm_name : "(empty)");
        return MAKERESULT(Module_Libnx, KAIDUMP_ERROR_EXEFS_MISMATCH);
    }
    return 0;
}

Result open_title_exefs(
    FsFileSystem *out, u64 program_id,
    const NsApplicationContentMetaStatus *selected,
    const NsApplicationContentMetaStatus *original,
    FsCodeInfo *code_info) {
    if (code_info) memset(code_info, 0, sizeof(*code_info));
    if (!out || !selected)
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);

    const u64 attempt = ++g_exefs_attempt;
    const u64 started = armGetSystemTick();
    log_line("exefs-diagnostic-attempt-begin attempt=%llu application=%016llX selected=%016llX selected-type=%u original=%016llX original-type=%u",
             (unsigned long long)attempt, (unsigned long long)program_id,
             (unsigned long long)selected->application_id,
             selected->meta_type,
             (unsigned long long)(original ? original->application_id : 0),
             original ? original->meta_type : 0);
    log_program_content_diagnostics("selected", selected);
    log_program_content_diagnostics("original", original);

    char path[FS_MAX_PATH] = {0};
    FsContentAttributes attributes = 0;
    u64 runtime_program_id = 0;
    u8 runtime_program_index = 0;
    Result result = resolve_installed_content_info(
        selected, NcmContentType_Program,
        path, sizeof(path), &attributes, &runtime_program_id,
        &runtime_program_index);
    if (R_FAILED(result)) {
        log_line("exefs-diagnostic-attempt-finish attempt=%llu stage=resolve result=0x%08x elapsed-us=%llu",
                 (unsigned long long)attempt, result,
                 (unsigned long long)(armTicksToNs(
                     armGetSystemTick() - started) / 1000));
        return result;
    }
    const bool runtime_id_resolved = runtime_program_id != 0;
    if (!runtime_program_id) runtime_program_id = program_id;

    TemporaryProgramLocation location = {0};
    TemporaryProgramIndexMap index_map = {0};
    bool location_active = runtime_program_id != program_id;
    if (location_active) {
        result = begin_temporary_program_location(
            &location, runtime_program_id, program_id, path, (u8)attributes);
        if (R_FAILED(result)) {
            log_line("exefs-diagnostic-attempt-finish attempt=%llu stage=location-register result=0x%08x elapsed-us=%llu",
                     (unsigned long long)attempt, result,
                     (unsigned long long)(armTicksToNs(
                         armGetSystemTick() - started) / 1000));
            return result;
        }

        /* Index 0 belongs to the application itself, so it needs no entry
           (a second index-0 entry would only conflict with it). */
        result = runtime_program_index
            ? begin_temporary_program_index_map(
                  &index_map, program_id, runtime_program_id,
                  runtime_program_index)
            : 0;
        if (R_FAILED(result)) {
            Result cleanup_result = end_temporary_program_location(&location);
            if (R_FAILED(cleanup_result))
                log_result("exefs-location-cleanup", cleanup_result);
            log_line("exefs-diagnostic-attempt-finish attempt=%llu stage=index-map result=0x%08x elapsed-us=%llu",
                     (unsigned long long)attempt, result,
                     (unsigned long long)(armTicksToNs(
                         armGetSystemTick() - started) / 1000));
            return result;
        }
    }

    /* Try selected->storageID first (the actual storage holding selected's NCA,
       e.g. SdCard/BuiltInUser for a Patch over a GameCard base); fall back to
       original->storageID only if opening on selected->storageID fails. */
    u8 storage_id = (u8)(selected->storageID != NcmStorageId_None
                             ? selected->storageID
                             : (original ? original->storageID : 0));
    u8 fallback_storage_id =
        (original && original->storageID != NcmStorageId_None &&
         original->storageID != storage_id)
            ? (u8)original->storageID : 0;

    TemporaryProgramLocation code_location = {0};
    bool code_location_active = false;
    if (!location_active &&
        ((original && selected->meta_type == NcmContentMetaType_Patch) ||
         registered_location_conflicts(runtime_program_id, path))) {
        result = begin_temporary_program_location(
            &code_location, runtime_program_id, program_id, path,
            (u8)attributes);
        if (R_FAILED(result)) {
            /* Opening without it would return another NCA's ExeFS. */
            log_line("exefs-diagnostic-attempt-finish attempt=%llu stage=code-location result=0x%08x elapsed-us=%llu",
                     (unsigned long long)attempt, result,
                     (unsigned long long)(armTicksToNs(
                         armGetSystemTick() - started) / 1000));
            return result;
        }
        code_location_active = true;
    }

    const u8 open_storages[2] = { storage_id, fallback_storage_id };
    const size_t open_storage_count = fallback_storage_id ? 2 : 1;
    result = MAKERESULT(Module_Libnx, LibnxError_NotFound);
    for (size_t s = 0; s < open_storage_count; ++s) {
        storage_id = open_storages[s];
        if (s > 0) {
            log_line("exefs-open-code-storage-fallback application=%016llX runtime=%016llX from=%u to=%u prev=0x%08x",
                     (unsigned long long)program_id,
                     (unsigned long long)runtime_program_id,
                     open_storages[0], storage_id, result);
        }
        result = open_code_filesystem(
            out, runtime_program_id, storage_id, (u8)attributes, code_info);
        log_line("exefs-open-code application=%016llX runtime=%016llX selected=%016llX storage=%u attributes=%u result=0x%08x",
                 (unsigned long long)program_id,
                 (unsigned long long)runtime_program_id,
                 (unsigned long long)selected->application_id,
                 storage_id, attributes, result);

        const NsApplicationContentMetaStatus *licenses[] = {
            selected,
            original != selected ? original : NULL,
        };
        for (size_t i = 0;
             i < sizeof(licenses) / sizeof(licenses[0]) &&
                 result_is_missing_external_key(result);
             ++i) {
            const NsApplicationContentMetaStatus *license = licenses[i];
            if (!license) continue;

            char license_path[FS_MAX_PATH] = {0};
            FsContentAttributes license_attributes = 0;
            Result prepare_result = resolve_installed_content(
                license, NcmContentType_Program,
                license_path, sizeof(license_path), &license_attributes);
            log_line("exefs-license-retry attempt=%llu source=%016llX type=%u attributes=%u path=%s result=0x%08x",
                     (unsigned long long)attempt,
                     (unsigned long long)license->application_id,
                     license->meta_type, license_attributes,
                     R_SUCCEEDED(prepare_result) ? license_path : "(unavailable)",
                     prepare_result);
            if (R_FAILED(prepare_result)) continue;

            result = open_code_filesystem(
                out, runtime_program_id, storage_id, (u8)attributes, code_info);
            log_line("exefs-open-code-retry source=%016llX application=%016llX runtime=%016llX result=0x%08x",
                     (unsigned long long)license->application_id,
                     (unsigned long long)program_id,
                     (unsigned long long)runtime_program_id, result);
        }
        if (R_SUCCEEDED(result) || result_is_missing_external_key(result))
            break;
    }
    if (R_SUCCEEDED(result)) {
        ExefsCountCache *cache = find_exefs_count_cache(
            runtime_program_id, selected->application_id,
            selected->version, storage_id, (u8)attributes);
        u32 entries = 0;
        s64 dir_count = -1;
        u32 hidden = 0;
        inspect_exefs_root(out, attempt, &entries, &dir_count, &hidden);
        if (cache && entries > cache->max_entries)
            cache->max_entries = entries;

        /* Switch 2 fsp-ldr/GameCard OpenCodeFileSystem can intermittently
           return an IFileSystem whose root directory drops tail subsdk*
           entries. Re-open until we get a confirmed, non-truncated view. */
        for (int retry = 0; retry < 6; ++retry) {
            const u32 known = cache ? cache->max_entries : entries;
            const bool truncated =
                hidden > 0 ||
                (dir_count > 0 && entries < (u32)dir_count) ||
                (known > 0 && entries < known);
            const bool need_confirm = cache && !cache->confirmed && entries > 0;
            if (!truncated && !need_confirm) break;

            log_line("exefs-truncated-retry attempt=%llu retry=%d entries=%u dir-count=%lld known=%u hidden=%u confirmed=%u",
                     (unsigned long long)attempt, retry + 1, entries,
                     (long long)dir_count, known, hidden,
                     cache ? (unsigned)cache->confirmed : 1u);
            close_code_filesystem(out);
            svcSleepThread(50000000ULL);
            result = open_code_filesystem(
                out, runtime_program_id, storage_id, (u8)attributes, code_info);
            if (R_FAILED(result)) break;
            inspect_exefs_root(out, attempt, &entries, &dir_count, &hidden);
            if (cache) {
                if (entries > cache->max_entries) {
                    cache->max_entries = entries;
                    cache->confirmed = false;
                } else if (hidden == 0 &&
                           (dir_count <= 0 || entries >= (u32)dir_count) &&
                           entries == cache->max_entries && entries > 0) {
                    cache->confirmed = true;
                }
            }
        }
        if (R_SUCCEEDED(result)) {
            const u32 known = cache ? cache->max_entries : entries;
            const bool still_truncated =
                hidden > 0 ||
                (dir_count > 0 && entries < (u32)dir_count) ||
                (known > 0 && entries < known);
            if (still_truncated) {
                log_line("exefs-truncated-abort attempt=%llu entries=%u dir-count=%lld known=%u hidden=%u",
                         (unsigned long long)attempt, entries,
                         (long long)dir_count, known, hidden);
                close_code_filesystem(out);
                result = MAKERESULT(Module_Libnx, LibnxError_IoError);
            } else {
                Result verify_result = verify_exefs_npdm_program_id(
                    out, runtime_program_id, runtime_id_resolved, attempt);
                if (R_FAILED(verify_result)) {
                    close_code_filesystem(out);
                    result = verify_result;
                }
            }
        }
    }
    if (code_location_active) {
        Result code_cleanup = end_temporary_program_location(&code_location);
        if (R_FAILED(code_cleanup))
            log_result("exefs-code-location-cleanup", code_cleanup);
    }
    if (location_active) {
        Result map_cleanup_result = end_temporary_program_index_map(&index_map);
        if (R_FAILED(map_cleanup_result))
            log_result("exefs-index-map-cleanup", map_cleanup_result);
        Result cleanup_result = end_temporary_program_location(&location);
        if (R_FAILED(cleanup_result))
            log_result("exefs-location-cleanup", cleanup_result);
    }
    log_line("exefs-diagnostic-attempt-finish attempt=%llu stage=open result=0x%08x canonical=0x%06x name=%s elapsed-us=%llu",
             (unsigned long long)attempt, result, R_VALUE(result),
             result_name(result),
             (unsigned long long)(armTicksToNs(
                 armGetSystemTick() - started) / 1000));
    return result;
}

static bool hash_sd_plugin_file(const char *path, uint64_t *out_size,
                                uint8_t out_sha256[SUBSDK_HASH_SIZE]) {
    FILE *file = fopen(path, "rb");
    if (!file) return false;
    uint8_t *buf = malloc(64 * 1024);
    if (!buf) {
        fclose(file);
        return false;
    }
    Sha256Context ctx;
    sha256ContextCreate(&ctx);
    uint64_t total = 0;
    bool ok = true;
    for (;;) {
        size_t got = fread(buf, 1, 64 * 1024, file);
        if (got > 0) {
            sha256ContextUpdate(&ctx, buf, got);
            total += got;
        }
        if (got < 64 * 1024) {
            if (ferror(file)) ok = false;
            break;
        }
    }
    free(buf);
    fclose(file);
    if (!ok || !total) return false;
    sha256ContextGetHash(&ctx, out_sha256);
    if (out_size) *out_size = total;
    return true;
}

void load_kaihen_subsdk_set(KaihenSubsdkSet *out) {
    if (!out) return;
    memset(out, 0, sizeof(*out));
    static const char *const dirs[] = {
        "sdmc:/kaihen/subsdks",
        "sdmc:/kaihen/subsdks-sw1",
    };
    for (size_t d = 0;
         d < sizeof(dirs) / sizeof(dirs[0]) && out->count < MAX_KAIHEN_SUBSDKS;
         ++d) {
        DIR *dir = opendir(dirs[d]);
        if (!dir) continue;
        struct dirent *entry;
        while ((entry = readdir(dir)) != NULL &&
               out->count < MAX_KAIHEN_SUBSDKS) {
            if (is_skippable_plugin_filename(entry->d_name)) continue;
            char path[FS_MAX_PATH];
            int len = snprintf(path, sizeof(path), "%s/%s", dirs[d],
                               entry->d_name);
            if (len < 0 || (size_t)len >= sizeof(path)) continue;
            struct stat st;
            if (stat(path, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0)
                continue;
            uint64_t file_size = 0;
            uint8_t digest[SUBSDK_HASH_SIZE] = {0};
            if (!hash_sd_plugin_file(path, &file_size, digest)) continue;
            kaihen_subsdk_set_add(out, file_size, digest);
            log_line("kaihen-subsdk-loaded path=%s size=%llu",
                     path, (unsigned long long)file_size);
        }
        closedir(dir);
    }
    log_line("kaihen-subsdk-scan count=%zu", out->count);
}

static void add_overlay_candidate_id(u64 *ids, size_t *count, size_t capacity,
                                     u64 id) {
    if (!id) return;
    u64 variants[4] = {0};
    size_t n = 0;
    variants[n++] = id;
    variants[n++] = id & ~0xfffULL;
    const u8 prefix = (u8)(id >> 56);
    if (prefix == 0x01 || prefix == 0x04) {
        const u64 alt_prefix = (prefix == 0x01)
            ? 0x0400000000000000ULL : 0x0100000000000000ULL;
        const u64 alt = alt_prefix | (id & 0x00ffffffffffffffULL);
        variants[n++] = alt;
        variants[n++] = alt & ~0xfffULL;
    }
    for (size_t v = 0; v < n; ++v) {
        bool dup = false;
        for (size_t i = 0; i < *count; ++i) {
            if (ids[i] == variants[v]) {
                dup = true;
                break;
            }
        }
        if (!dup && *count < capacity) ids[(*count)++] = variants[v];
    }
}

bool find_active_kaihen_overlay(u64 application_id, char *out_path,
                                size_t out_path_size) {
    if (out_path && out_path_size) out_path[0] = 0;

    u64 ids[128] = {0};
    size_t id_count = 0;
    add_overlay_candidate_id(ids, &id_count, 128, application_id);

    for (int i = 0; i < g.game_programs.count; ++i)
        add_overlay_candidate_id(ids, &id_count, 128,
                                 g.game_programs.runtime_ids[i]);

    for (s32 i = 0; i < g.choice_count; ++i) {
        const ContentChoice *choice = &g.choices[i];
        if (!choice->selected) continue;
        if (choice->kind != CONTENT_GAME && choice->kind != CONTENT_BASE)
            continue;
        if (choice->meta_index >= 0 && choice->meta_index < g.meta_count) {
            const NsApplicationContentMetaStatus *m = &g.meta[choice->meta_index];
            add_overlay_candidate_id(ids, &id_count, 128, m->application_id);
            GameProgramList progs;
            load_status_programs(m, &progs);
            for (int p = 0; p < progs.count; ++p)
                add_overlay_candidate_id(ids, &id_count, 128,
                                         progs.runtime_ids[p]);
        }
        if (choice->update_index >= 0 && choice->update_index < g.meta_count) {
            const NsApplicationContentMetaStatus *u = &g.meta[choice->update_index];
            add_overlay_candidate_id(ids, &id_count, 128, u->application_id);
            GameProgramList uprogs;
            load_status_programs(u, &uprogs);
            for (int p = 0; p < uprogs.count; ++p)
                add_overlay_candidate_id(ids, &id_count, 128,
                                         uprogs.runtime_ids[p]);
        }
    }

    for (s32 i = 0; i < g.choice_count; ++i) {
        const ContentChoice *choice = &g.choices[i];
        if (!choice->selected || choice->kind != CONTENT_DLC) continue;
        if (choice->meta_index >= 0 && choice->meta_index < g.meta_count)
            add_overlay_candidate_id(ids, &id_count, 128,
                                     g.meta[choice->meta_index].application_id);
        if (choice->update_index >= 0 && choice->update_index < g.meta_count)
            add_overlay_candidate_id(ids, &id_count, 128,
                                     g.meta[choice->update_index].application_id);
    }

    static const char *const markers[] = {
        "exefs.nsp",
        "exefs.nsp.00",
        "romfs.bin",
        "romfs.bin.00",
        "romfs.replace",
        "exefs/main.npdm",
        /* SeedSwap HOME installs: code_verification.bin is written for
           every such install. standin.seedswap is written too when a
           stand-in module is injected into exefs (HOME installs via
           home_install, hosts via host_dress); refuse on either
           rather than dump a donor-fitted main.npdm and donor code
           info. */
        "code_verification.bin",
        "standin.seedswap",
    };

    for (size_t i = 0; i < id_count; ++i) {
        char dir[128];
        snprintf(dir, sizeof(dir), "sdmc:/kaihen/contents/%016llx",
                 (unsigned long long)ids[i]);
        struct stat st;
        if (stat(dir, &st) != 0 || !S_ISDIR(st.st_mode)) continue;

        for (size_t m = 0; m < sizeof(markers) / sizeof(markers[0]); ++m) {
            char path[256];
            int len = snprintf(path, sizeof(path), "%s/%s", dir, markers[m]);
            if (len < 0 || (size_t)len >= sizeof(path)) continue;
            if (stat(path, &st) == 0) {
                if (out_path && out_path_size)
                    snprintf(out_path, out_path_size, "%s", path);
                return true;
            }
        }

        static const char *const overlay_dirs[] = { "romfs", "exefs" };
        for (size_t d = 0; d < sizeof(overlay_dirs) / sizeof(overlay_dirs[0]); ++d) {
            char sub[256];
            int len = snprintf(sub, sizeof(sub), "%s/%s", dir, overlay_dirs[d]);
            if (len < 0 || (size_t)len >= sizeof(sub)) continue;
            DIR *sub_dir = opendir(sub);
            if (!sub_dir) continue;
            bool has_entry = false;
            struct dirent *entry;
            while ((entry = readdir(sub_dir)) != NULL) {
                if (is_skippable_plugin_filename(entry->d_name)) continue;
                has_entry = true;
                break;
            }
            closedir(sub_dir);
            if (has_entry) {
                if (out_path && out_path_size)
                    snprintf(out_path, out_path_size, "%s", sub);
                return true;
            }
        }
    }
    return false;
}
