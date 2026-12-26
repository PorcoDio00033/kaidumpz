#include "nup.h"
#include "source_io.h"

#include <dirent.h>
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <sys/stat.h>
#ifdef __SWITCH__
#include <sys/statvfs.h>
#endif

#include <switch/crypto/sha256.h>

void log_line(const char *format, ...);

#define NUP_HEADER_SIZE 0x80
#define NUP_NO_DIR UINT32_MAX
#define NUP_ALIGN 16
#define NUP_CANCELED MAKERESULT(Module_Libnx, 200)
#define NUP_FAT32_LIMIT MAKERESULT(Module_Libnx, 202)

typedef struct {
    bool directory;
    uint32_t index;
    char *name;
} PlanChild;

typedef struct {
    char *name;
    PlanChild *children;
    size_t child_count;
    size_t child_capacity;
    uint32_t first_child;
    uint32_t name_offset;
} PlanDir;

typedef struct {
    char *name;
    char *path;
    uint64_t size;
    uint64_t extent_offset;
    uint64_t extent_size;
    uint8_t hash[32];
    uint32_t name_offset;
    uint32_t package_index;
    uint64_t source_offset;
    bool external;
} PlanFile;

typedef struct {
    uint64_t title_id;
    uint32_t root_dir;
    uint32_t exefs_dir;
    uint32_t romfs_dir;
    uint32_t version;
    uint32_t first_file;
    uint32_t file_count;
    uint8_t kind;
    uint8_t flags;
    uint8_t *meta;
    size_t meta_size;
    uint64_t meta_offset;
    /* Copies of NupMount.control_files; data points into control_data. */
    NupControlFile *control_files;
    size_t control_file_count;
    uint8_t *control_data;
    /* Signed FsCodeInfo for this package's program, copied from the
       mount. Tree output writes it as codeinfo.bin; .nup output carries
       it in the package meta instead (build_package_meta). */
    FsCodeInfo code_info;
    bool code_info_signed;
} PlanPackage;

typedef struct {
    NupInput *inputs;
    PlanPackage *packages;
    size_t package_count;
    PlanDir *dirs;
    size_t dir_count;
    size_t dir_capacity;
    PlanFile *files;
    size_t file_count;
    size_t file_capacity;
    uint64_t toc_size;
    uint64_t blob_offset;
    uint64_t blob_end;
    uint64_t file_size;
} Plan;

typedef struct {
    char *path;
    uint64_t size;
    uint32_t file_index;
    /* Files that only exist in the tree (control.nacp, icon): their bytes,
       owned by the plan's package meta. NULL for files from the sources. */
    const uint8_t *data;
    uint32_t parent;
    uint32_t *children;
    size_t child_count;
    size_t child_capacity;
    bool directory;
} TreeEntry;

typedef struct __attribute__((packed)) {
    uint8_t magic[4];
    uint16_t header_size;
    uint16_t header_version;
    uint64_t toc_offset;
    uint64_t toc_size;
    uint8_t toc_hash[32];
    uint64_t blob_offset;
    uint64_t file_size;
    uint32_t package_count;
    uint32_t flags;
    uint8_t uuid[16];
    uint8_t reserved[32];
} NupHeader;

typedef struct __attribute__((packed)) {
    uint8_t magic[4];
    uint32_t package_count;
    uint64_t dir_count;
    uint64_t file_count;
    uint64_t string_pool_offset;
    uint64_t string_pool_size;
    uint64_t reserved;
} NupTocHeader;

typedef struct __attribute__((packed)) {
    uint64_t title_id;
    uint32_t root_dir;
    uint32_t exefs_dir;
    uint32_t romfs_dir;
    uint32_t version;
    uint8_t kind;
    uint8_t flags;
    uint16_t reserved;
    uint32_t reserved2;
    uint64_t meta_offset;
    uint32_t meta_size;
    uint8_t reserved3[20];
} NupPackageRecord;

typedef struct __attribute__((packed)) {
    uint32_t name_offset;
    uint32_t name_length;
    uint32_t first_child;
    uint32_t child_count;
    uint64_t reserved;
} NupDirRecord;

typedef struct __attribute__((packed)) {
    uint32_t name_offset;
    uint32_t name_length;
    uint64_t size;
    uint64_t extent_offset;
    uint64_t extent_size;
    uint8_t hash[32];
    uint8_t codec;
    uint8_t codec_flags;
    uint16_t reserved2;
    uint8_t reserved3[12];
} NupFileRecord;

_Static_assert(sizeof(NupHeader) == 0x80, "NUP header size");
_Static_assert(sizeof(NupTocHeader) == 0x30, "NUP TOC header size");
_Static_assert(sizeof(NupPackageRecord) == 0x40, "NUP package size");
_Static_assert(sizeof(NupDirRecord) == 0x18, "NUP directory size");
_Static_assert(sizeof(NupFileRecord) == 0x50, "NUP file size");

struct NupArchive {
    Plan plan;
    uint8_t *prefix;
    size_t prefix_size;
    NupMountCallback mount;
    NupUnmountCallback unmount;
    void *mount_user;
    int active_package;
    FILE *active_file;
    uint32_t active_file_index;
    uint64_t active_file_position;
    NupMount active_mount;
    TreeEntry *tree;
    size_t tree_count;
    size_t tree_capacity;
    uint64_t tree_total_size;
};

static Result io_error(void) {
    return MAKERESULT(Module_Libnx, LibnxError_IoError);
}

static uint64_t align_up(uint64_t value, uint64_t alignment) {
    return (value + alignment - 1) & ~(alignment - 1);
}

static char *join_path(const char *parent, const char *name) {
    size_t parent_length = strlen(parent);
    size_t name_length = strlen(name);
    bool slash = parent_length && parent[parent_length - 1] != '/';
    char *path = malloc(parent_length + slash + name_length + 1);
    if (!path) return NULL;
    memcpy(path, parent, parent_length);
    if (slash) path[parent_length++] = '/';
    memcpy(path + parent_length, name, name_length + 1);
    return path;
}

static bool grow_array(void **array, size_t *capacity, size_t wanted,
                       size_t element_size) {
    if (*capacity >= wanted) return true;
    size_t next = *capacity ? *capacity * 2 : 32;
    while (next < wanted) next *= 2;
    void *grown = realloc(*array, next * element_size);
    if (!grown) return false;
    *array = grown;
    *capacity = next;
    return true;
}

static Result add_directory(Plan *plan, const char *name, uint32_t *out_index) {
    if (!grow_array((void **)&plan->dirs, &plan->dir_capacity,
                    plan->dir_count + 1, sizeof(*plan->dirs)))
        return MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
    uint32_t index = (uint32_t)plan->dir_count++;
    plan->dirs[index] = (PlanDir){.name = strdup(name)};
    if (!plan->dirs[index].name)
        return MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
    *out_index = index;
    return 0;
}

static bool add_child(PlanDir *dir, bool directory, uint32_t index,
                      const char *name) {
    if (!grow_array((void **)&dir->children, &dir->child_capacity,
                    dir->child_count + 1, sizeof(*dir->children))) return false;
    PlanChild *child = &dir->children[dir->child_count++];
    child->directory = directory;
    child->index = index;
    child->name = strdup(name);
    return child->name != NULL;
}

static int child_compare(const void *left, const void *right) {
    const PlanChild *a = left;
    const PlanChild *b = right;
    return strcmp(a->name, b->name);
}

static Result scan_directory(Plan *plan, const char *path, const char *name,
                             uint32_t package_index,
                             NupCancelCallback cancelled, void *cancel_user,
                             uint32_t *out_index) {
    uint32_t dir_index = 0;
    Result result = add_directory(plan, name, &dir_index);
    if (R_FAILED(result)) return result;

    DIR *directory = opendir(path);
    if (!directory) return io_error();
    struct dirent *entry;
    while ((entry = readdir(directory)) != NULL) {
        if (cancelled && cancelled(cancel_user)) {
            result = NUP_CANCELED;
            break;
        }
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
        char *child_path = join_path(path, entry->d_name);
        if (!child_path) {
            result = MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
            break;
        }
        struct stat info;
        if (stat(child_path, &info) != 0) {
            free(child_path);
            result = io_error();
            break;
        }
        if (S_ISDIR(info.st_mode)) {
            uint32_t child_index = 0;
            result = scan_directory(plan, child_path, entry->d_name,
                                    package_index, cancelled, cancel_user,
                                    &child_index);
            if (R_SUCCEEDED(result) &&
                !add_child(&plan->dirs[dir_index], true, child_index,
                           entry->d_name))
                result = MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
            free(child_path);
        } else if (S_ISREG(info.st_mode)) {
            if (!grow_array((void **)&plan->files, &plan->file_capacity,
                            plan->file_count + 1, sizeof(*plan->files))) {
                free(child_path);
                result = MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
                break;
            }
            uint32_t file_index = (uint32_t)plan->file_count++;
            plan->files[file_index] = (PlanFile){
                .name = strdup(entry->d_name),
                .path = child_path,
                .size = (uint64_t)info.st_size,
                .package_index = package_index,
            };
            if (!plan->files[file_index].name ||
                !add_child(&plan->dirs[dir_index], false, file_index,
                           entry->d_name))
                result = MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
        } else {
            free(child_path);
        }
        if (R_FAILED(result)) break;
    }
    closedir(directory);
    if (R_SUCCEEDED(result) && plan->dirs[dir_index].child_count > 1)
        qsort(plan->dirs[dir_index].children,
              plan->dirs[dir_index].child_count,
              sizeof(*plan->dirs[dir_index].children), child_compare);
    if (R_SUCCEEDED(result)) *out_index = dir_index;
    return result;
}

typedef struct {
    char *name;
    char *path;
    uint64_t size;
    uint8_t sha256[SUBSDK_HASH_SIZE];
    bool has_digest;
    bool is_kaihen_builtin;
} ExefsCandidate;

static Result hash_exefs_candidate(const char *path, uint64_t size,
                                   uint8_t out_sha256[SUBSDK_HASH_SIZE],
                                   bool *out_has_digest,
                                   bool *out_is_kaihen_builtin,
                                   NupCancelCallback cancelled,
                                   void *cancel_user) {
    *out_has_digest = false;
    *out_is_kaihen_builtin = false;
    if (!size) return 0;
    FILE *file = fopen(path, "rb");
    if (!file) return io_error();
    uint8_t *buf = malloc(64 * 1024);
    if (!buf) {
        fclose(file);
        return MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
    }
    Sha256Context ctx;
    sha256ContextCreate(&ctx);
    uint64_t offset = 0;
    Result result = 0;
    while (offset < size) {
        if (cancelled && cancelled(cancel_user)) {
            result = NUP_CANCELED;
            break;
        }
        size_t chunk = (size - offset > 64 * 1024)
            ? 64 * 1024 : (size_t)(size - offset);
        result = sourceReadExact(file, path, offset, buf, chunk);
        if (R_FAILED(result)) break;
        sha256ContextUpdate(&ctx, buf, chunk);
        offset += chunk;
    }
    if (R_SUCCEEDED(result)) {
        sha256ContextGetHash(&ctx, out_sha256);
        *out_has_digest = true;
        if (size <= KAIHEN_BUILTIN_SUBSDK_MAX_SIZE && offset == size)
            *out_is_kaihen_builtin =
                is_kaihen_builtin_subsdk_nso(buf, (size_t)size);
    }
    free(buf);
    fclose(file);
    return result;
}

/* Scans an ExeFS root directory, stripping any subsdk0..subsdk9 matching
   kaiHEN's /kaihen/subsdks* plugins or duplicating an earlier kept subsdk*,
   and keeping remaining real subsdk* names contiguous. */
static Result scan_exefs_directory(Plan *plan, const NupMount *view,
                                   uint32_t package_index,
                                   NupCancelCallback cancelled,
                                   void *cancel_user, uint32_t *out_index) {
    uint32_t dir_index = 0;
    Result result = add_directory(plan, "exefs", &dir_index);
    if (R_FAILED(result)) return result;

    DIR *directory = opendir(view->exefs);
    if (!directory) return io_error();

    ExefsCandidate *candidates = NULL;
    size_t candidate_count = 0;
    size_t candidate_capacity = 0;

    struct dirent *entry;
    while ((entry = readdir(directory)) != NULL) {
        if (cancelled && cancelled(cancel_user)) {
            result = NUP_CANCELED;
            break;
        }
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, ".."))
            continue;
        char *child_path = join_path(view->exefs, entry->d_name);
        if (!child_path) {
            result = MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
            break;
        }
        struct stat info;
        if (stat(child_path, &info) != 0) {
            free(child_path);
            result = io_error();
            break;
        }
        if (S_ISDIR(info.st_mode)) {
            uint32_t child_index = 0;
            result = scan_directory(plan, child_path, entry->d_name,
                                    package_index, cancelled, cancel_user,
                                    &child_index);
            if (R_SUCCEEDED(result) &&
                !add_child(&plan->dirs[dir_index], true, child_index,
                           entry->d_name))
                result = MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
            free(child_path);
        } else if (S_ISREG(info.st_mode)) {
            if (!grow_array((void **)&candidates, &candidate_capacity,
                            candidate_count + 1, sizeof(*candidates))) {
                free(child_path);
                result = MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
                break;
            }
            ExefsCandidate *cand = &candidates[candidate_count++];
            memset(cand, 0, sizeof(*cand));
            cand->name = strdup(entry->d_name);
            cand->path = child_path;
            cand->size = (uint64_t)info.st_size;
            if (!cand->name) {
                result = MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
                break;
            }
            if (is_exefs_subsdk_name(cand->name)) {
                result = hash_exefs_candidate(cand->path, cand->size,
                                              cand->sha256, &cand->has_digest,
                                              &cand->is_kaihen_builtin,
                                              cancelled, cancel_user);
            }
        } else {
            free(child_path);
        }
        if (R_FAILED(result)) break;
    }
    closedir(directory);

    ExefsSubsdkEntry *filter_in = NULL;
    ExefsSubsdkDecision *decisions = NULL;
    if (R_SUCCEEDED(result) && candidate_count > 0) {
        filter_in = calloc(candidate_count, sizeof(*filter_in));
        decisions = calloc(candidate_count, sizeof(*decisions));
        if (!filter_in || !decisions) {
            result = MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
        } else {
            for (size_t i = 0; i < candidate_count; ++i) {
                filter_in[i].name = candidates[i].name;
                filter_in[i].size = candidates[i].size;
                memcpy(filter_in[i].sha256, candidates[i].sha256,
                       SUBSDK_HASH_SIZE);
                filter_in[i].has_digest = candidates[i].has_digest;
                filter_in[i].is_kaihen_builtin = candidates[i].is_kaihen_builtin;
            }
            filter_exefs_subsdks(filter_in, candidate_count,
                                 view->exefs_subsdk_plugins, decisions);

            for (size_t i = 0; i < candidate_count; ++i) {
                if (decisions[i].action != EXEFS_SUBSDK_KEEP) {
                    if (view->report_subsdk_skip) {
                        const char *reason =
                            decisions[i].action == EXEFS_SUBSDK_SKIP_KAIHEN_BUILTIN
                                ? "kaihen-builtin"
                                : decisions[i].action == EXEFS_SUBSDK_SKIP_KAIHEN
                                    ? "kaihen-subsdk" : "duplicate";
                        view->report_subsdk_skip(view->report_subsdk_skip_user,
                                                 candidates[i].name,
                                                 candidates[i].size, reason);
                    }
                    continue;
                }
                const char *out_name = decisions[i].output_name[0]
                    ? decisions[i].output_name : candidates[i].name;
                if (!grow_array((void **)&plan->files, &plan->file_capacity,
                                plan->file_count + 1, sizeof(*plan->files))) {
                    result = MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
                    break;
                }
                uint32_t file_index = (uint32_t)plan->file_count++;
                plan->files[file_index] = (PlanFile){
                    .name = strdup(out_name),
                    .path = candidates[i].path,
                    .size = candidates[i].size,
                    .package_index = package_index,
                };
                candidates[i].path = NULL;
                if (!plan->files[file_index].name ||
                    !add_child(&plan->dirs[dir_index], false, file_index,
                               out_name)) {
                    result = MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
                    break;
                }
            }
        }
    }

    free(filter_in);
    free(decisions);
    for (size_t i = 0; i < candidate_count; ++i) {
        free(candidates[i].name);
        free(candidates[i].path);
    }
    free(candidates);

    if (R_SUCCEEDED(result) && plan->dirs[dir_index].child_count > 1)
        qsort(plan->dirs[dir_index].children,
              plan->dirs[dir_index].child_count,
              sizeof(*plan->dirs[dir_index].children), child_compare);
    if (R_SUCCEEDED(result)) *out_index = dir_index;
    return result;
}

static bool sd_free_space(uint64_t *available) {
#ifdef __SWITCH__
    struct statvfs info;
    if (statvfs("sdmc:/", &info) != 0 || !info.f_frsize ||
        info.f_bavail > UINT64_MAX / info.f_frsize)
        return false;
    *available = (uint64_t)info.f_bavail * info.f_frsize;
    return true;
#else
    (void)available;
    return false;
#endif
}

static bool is_fat32_resize_limit(uint64_t size, int resize_errno) {
    if (size <= NUP_SPLIT_PART_SIZE) return false;
    if (resize_errno == ENOSPC) return false;
    uint64_t available = 0;
    const bool space_known = sd_free_space(&available);
    if (space_known && available < size) return false;
    return resize_errno == EFBIG || (space_known && available >= size);
}

static Result merge_directory(Plan *plan, uint32_t dir_index, const char *path,
                              uint32_t package_index,
                              NupCancelCallback cancelled, void *cancel_user,
                              uint64_t *merged_files, uint64_t *merged_bytes) {
    DIR *directory = opendir(path);
    if (!directory) return io_error();

    /* Primary children[0..primary_count-1] are already lexicographically sorted
       by scan_directory(), enabling O(log N) lookup without linear scans. */
    const size_t primary_count = plan->dirs[dir_index].child_count;

    Result result = 0;
    struct dirent *entry;
    while ((entry = readdir(directory)) != NULL) {
        if (cancelled && cancelled(cancel_user)) {
            result = NUP_CANCELED;
            break;
        }
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
        char *child_path = join_path(path, entry->d_name);
        if (!child_path) {
            result = MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
            break;
        }
        struct stat info;
        if (stat(child_path, &info) != 0) {
            free(child_path);
            result = io_error();
            break;
        }

        bool found = false;
        bool existing_is_dir = false;
        uint32_t existing_index = 0;
        if (primary_count) {
            const PlanChild *children = plan->dirs[dir_index].children;
            size_t low = 0;
            size_t high = primary_count;
            while (low < high) {
                size_t mid = low + (high - low) / 2;
                int cmp = strcmp(children[mid].name, entry->d_name);
                if (cmp == 0) {
                    found = true;
                    existing_is_dir = children[mid].directory;
                    existing_index = children[mid].index;
                    break;
                }
                if (cmp < 0) low = mid + 1;
                else high = mid;
            }
        }

        if (S_ISDIR(info.st_mode)) {
            if (found) {
                if (existing_is_dir) {
                    result = merge_directory(
                        plan, existing_index, child_path, package_index,
                        cancelled, cancel_user, merged_files, merged_bytes);
                }
                free(child_path);
            } else {
                uint32_t child_index = 0;
                result = add_directory(plan, entry->d_name, &child_index);
                if (R_SUCCEEDED(result)) {
                    result = merge_directory(
                        plan, child_index, child_path, package_index,
                        cancelled, cancel_user, merged_files, merged_bytes);
                }
                if (R_SUCCEEDED(result) &&
                    !add_child(&plan->dirs[dir_index], true, child_index,
                               entry->d_name)) {
                    result = MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
                }
                free(child_path);
            }
        } else if (S_ISREG(info.st_mode)) {
            if (found) {
                free(child_path);
            } else {
                if (!grow_array((void **)&plan->files, &plan->file_capacity,
                                plan->file_count + 1, sizeof(*plan->files))) {
                    free(child_path);
                    result = MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
                    break;
                }
                uint32_t file_index = (uint32_t)plan->file_count++;
                plan->files[file_index] = (PlanFile){
                    .name = strdup(entry->d_name),
                    .path = child_path,
                    .size = (uint64_t)info.st_size,
                    .package_index = package_index,
                };
                if (!plan->files[file_index].name ||
                    !add_child(&plan->dirs[dir_index], false, file_index,
                               entry->d_name)) {
                    result = MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
                } else {
                    if (merged_files) ++*merged_files;
                    if (merged_bytes) *merged_bytes += (uint64_t)info.st_size;
                }
            }
        } else {
            free(child_path);
        }
        if (R_FAILED(result)) break;
    }
    closedir(directory);
    if (R_SUCCEEDED(result) && plan->dirs[dir_index].child_count > 1)
        qsort(plan->dirs[dir_index].children,
              plan->dirs[dir_index].child_count,
              sizeof(*plan->dirs[dir_index].children), child_compare);
    return result;
}

static Result scan_external_exefs(Plan *plan, const NupMount *view,
                                  uint32_t package_index,
                                  uint32_t *out_index) {
    uint32_t dir_index = 0;
    Result result = add_directory(plan, "exefs", &dir_index);
    if (R_FAILED(result)) return result;

    for (size_t i = 0; i < view->exefs_file_count; ++i) {
        const NupExternalFile *source = &view->exefs_files[i];
        if (!source->name || !source->name[0] || strchr(source->name, '/') ||
            strchr(source->name, '\\') || !strcmp(source->name, ".") ||
            !strcmp(source->name, ".."))
            return MAKERESULT(Module_Libnx, LibnxError_BadInput);
        if (!grow_array((void **)&plan->files, &plan->file_capacity,
                        plan->file_count + 1, sizeof(*plan->files)))
            return MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
        uint32_t file_index = (uint32_t)plan->file_count++;
        plan->files[file_index] = (PlanFile){
            .name = strdup(source->name),
            .size = source->size,
            .package_index = package_index,
            .source_offset = source->source_offset,
            .external = true,
        };
        if (!plan->files[file_index].name ||
            !add_child(&plan->dirs[dir_index], false, file_index,
                       source->name))
            return MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
    }
    if (plan->dirs[dir_index].child_count > 1)
        qsort(plan->dirs[dir_index].children,
              plan->dirs[dir_index].child_count,
              sizeof(*plan->dirs[dir_index].children), child_compare);
    *out_index = dir_index;
    return 0;
}

/* Package meta blocks (SPEC §5) ------------------------------------------
 * A TLV list per package, stored after the blob region like the reference
 * packer does. Records are sorted by type; for a type that appears twice the
 * package-level record (NPDM, build ID, provenance) wins. */
#define NUP_NPDM_MAX_SIZE (256 * 1024)
#define NUP_META_MAX_RECORDS 32

typedef struct {
    uint16_t type;
    const uint8_t *data;
    uint32_t size;
} MetaRecord;

/* Size of an ExeFS file of the mounted package, or false if it is absent. */
static bool exefs_file_size(const NupMount *view, const char *name,
                            uint64_t *size, uint64_t *source_offset) {
    if (view->exefs[0]) {
        char *path = join_path(view->exefs, name);
        if (!path) return false;
        struct stat st;
        bool found = stat(path, &st) == 0 && !S_ISDIR(st.st_mode);
        free(path);
        if (found) *size = (uint64_t)st.st_size;
        return found;
    }
    for (size_t i = 0; i < view->exefs_file_count; ++i) {
        if (!view->exefs_files[i].name ||
            strcmp(view->exefs_files[i].name, name))
            continue;
        *size = view->exefs_files[i].size;
        *source_offset = view->exefs_files[i].source_offset;
        return true;
    }
    return false;
}

static bool read_exefs_file(const NupMount *view, const char *name,
                            void *buffer, size_t size) {
    uint64_t file_size = 0;
    uint64_t source_offset = 0;
    if (!exefs_file_size(view, name, &file_size, &source_offset) ||
        file_size < size)
        return false;
    if (view->exefs[0]) {
        char *path = join_path(view->exefs, name);
        if (!path) return false;
        FILE *file = fopen(path, "rb");
        free(path);
        if (!file) return false;
        bool ok = fread(buffer, 1, size, file) == size;
        fclose(file);
        return ok;
    }
    if (!view->read_exefs) return false;
    size_t got = 0;
    return R_SUCCEEDED(view->read_exefs(view->read_exefs_user, source_offset,
                                        buffer, size, &got)) && got == size;
}

static void add_meta_record(MetaRecord *records, size_t *count,
                            uint16_t type, const void *data, uint32_t size) {
    if (*count >= NUP_META_MAX_RECORDS) return;
    records[(*count)++] = (MetaRecord){type, data, size};
}

static Result build_package_meta(PlanPackage *package, const NupMount *view) {
    MetaRecord records[NUP_META_MAX_RECORDS];
    size_t count = 0;

    uint8_t *npdm = NULL;
    uint64_t npdm_size = 0;
    uint64_t unused_offset = 0;
    if (exefs_file_size(view, "main.npdm", &npdm_size, &unused_offset) &&
        npdm_size && npdm_size <= NUP_NPDM_MAX_SIZE) {
        npdm = malloc((size_t)npdm_size);
        if (npdm && read_exefs_file(view, "main.npdm", npdm, (size_t)npdm_size))
            add_meta_record(records, &count, NUP_TLV_NPDM, npdm,
                            (uint32_t)npdm_size);
    }

    /* Build ID = ModuleId, bytes 0x40..0x60 of main (NSO0 or NRO0). */
    uint8_t header[0x60];
    if (read_exefs_file(view, "main", header, sizeof(header)) &&
        (!memcmp(header, "NSO0", 4) || !memcmp(header + 0x10, "NRO0", 4)))
        add_meta_record(records, &count, NUP_TLV_BUILD_ID, header + 0x40, 0x20);

    static const char source_dump[] = "KaiDump";
    add_meta_record(records, &count, NUP_TLV_SOURCE_DUMP, source_dump,
                    sizeof(source_dump) - 1);

    /* Signed FsCodeInfo for this program, as returned by the fsp-ldr
       code-filesystem open. Package-level, so it wins over any duplicate
       in view->meta below. Omitted when the open was unsigned. */
    if (view->code_info_signed && view->code_info.is_signed) {
        add_meta_record(records, &count, NUP_TLV_CODEINFO,
                        &view->code_info,
                        (uint32_t)sizeof(view->code_info));
        log_line("nup-codeinfo-tlv title=%016llX size=%zu",
                 (unsigned long long)package->title_id,
                 sizeof(view->code_info));
    }

    const uint8_t *extra = view->meta;
    for (size_t at = 0; extra && at + 8 <= view->meta_size;) {
        uint16_t type = (uint16_t)(extra[at] | extra[at + 1] << 8);
        uint32_t size = (uint32_t)extra[at + 4] | (uint32_t)extra[at + 5] << 8 |
                        (uint32_t)extra[at + 6] << 16 |
                        (uint32_t)extra[at + 7] << 24;
        if (size > view->meta_size - at - 8) break;
        add_meta_record(records, &count, type, extra + at + 8, size);
        at += 8 + (size_t)size;
    }

    /* Stable insertion sort by type, then drop later duplicates. */
    for (size_t i = 1; i < count; ++i) {
        MetaRecord record = records[i];
        size_t j = i;
        while (j && records[j - 1].type > record.type) {
            records[j] = records[j - 1];
            --j;
        }
        records[j] = record;
    }
    size_t total = 0;
    for (size_t i = 0; i < count; ++i)
        if (!i || records[i].type != records[i - 1].type)
            total += 8 + records[i].size;

    Result result = 0;
    uint8_t *block = total ? malloc(total) : NULL;
    if (total && !block) {
        result = MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
    } else {
        size_t at = 0;
        for (size_t i = 0; i < count; ++i) {
            if (i && records[i].type == records[i - 1].type) continue;
            const MetaRecord *record = &records[i];
            block[at + 0] = (uint8_t)record->type;
            block[at + 1] = (uint8_t)(record->type >> 8);
            block[at + 2] = block[at + 3] = 0;
            for (int b = 0; b < 4; ++b)
                block[at + 4 + b] = (uint8_t)(record->size >> (8 * b));
            memcpy(block + at + 8, record->data, record->size);
            at += 8 + record->size;
        }
        package->meta = block;
        package->meta_size = total;
    }
    free(npdm);
    return result;
}

/* Copies from the meta region (after the blob region) into output. */
static size_t read_meta_region(const Plan *plan, uint64_t offset,
                               uint8_t *output, size_t size) {
    for (size_t i = 0; i < plan->package_count; ++i) {
        const PlanPackage *package = &plan->packages[i];
        if (!package->meta_size || offset < package->meta_offset ||
            offset >= package->meta_offset + package->meta_size)
            continue;
        uint64_t within = offset - package->meta_offset;
        size_t amount = package->meta_size - within > size
            ? size : (size_t)(package->meta_size - within);
        memcpy(output, package->meta + within, amount);
        return amount;
    }
    memset(output, 0, size);
    return size;
}

bool nupMetaFind(const void *meta, size_t meta_size, uint16_t type,
                 const uint8_t **data, uint32_t *size) {
    const uint8_t *block = meta;
    size_t at = 0;
    while (block && at + 8 <= meta_size) {
        const uint16_t record_type = (uint16_t)(block[at] | block[at + 1] << 8);
        const uint32_t record_size = (uint32_t)block[at + 4] |
            (uint32_t)block[at + 5] << 8 | (uint32_t)block[at + 6] << 16 |
            (uint32_t)block[at + 7] << 24;
        if (record_size > meta_size - at - 8) break;
        if (record_type == type) {
            *data = block + at + 8;
            *size = record_size;
            return true;
        }
        at += 8 + (size_t)record_size;
    }
    return false;
}

/* NACP languages (icon_<Name>.dat in the control data) and the BCP-47
   tags NUP uses for them (SPEC Appendix B). */
static const struct {
    const char *name;
    const char *tag;
} g_nup_languages[] = {
    {"AmericanEnglish", "en-us"},    {"BritishEnglish", "en-gb"},
    {"Japanese", "ja"},              {"French", "fr"},
    {"German", "de"},                {"LatinAmericanSpanish", "es-419"},
    {"Spanish", "es"},               {"Italian", "it"},
    {"Dutch", "nl"},                 {"CanadianFrench", "fr-ca"},
    {"Portuguese", "pt"},            {"Russian", "ru"},
    {"Korean", "ko"},                {"TraditionalChinese", "zh-hant"},
    {"SimplifiedChinese", "zh-hans"}, {"BrazilianPortuguese", "pt-br"},
    {"Polish", "pl"},                {"Thai", "th"},
};
#define NUP_LANGUAGE_COUNT \
    (sizeof(g_nup_languages) / sizeof(g_nup_languages[0]))

const char *nupLanguageTag(const char *name) {
    for (size_t i = 0; i < NUP_LANGUAGE_COUNT; ++i)
        if (!strcmp(g_nup_languages[i].name, name))
            return g_nup_languages[i].tag;
    return NULL;
}

static Result copy_control_files(PlanPackage *package, const NupMount *view) {
    if (!view->control_files || !view->control_file_count) return 0;
    size_t total = 0;
    for (size_t i = 0; i < view->control_file_count; ++i)
        total += view->control_files[i].size;
    package->control_files =
        calloc(view->control_file_count, sizeof(*package->control_files));
    package->control_data = total ? malloc(total) : NULL;
    if (!package->control_files || (total && !package->control_data))
        return MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
    size_t at = 0;
    for (size_t i = 0; i < view->control_file_count; ++i) {
        const NupControlFile *file = &view->control_files[i];
        NupControlFile *copy = &package->control_files[i];
        memcpy(copy->name, file->name, sizeof(copy->name));
        copy->name[sizeof(copy->name) - 1] = 0;
        if (file->size) memcpy(package->control_data + at, file->data, file->size);
        copy->data = package->control_data + at;
        copy->size = file->size;
        at += file->size;
    }
    package->control_file_count = view->control_file_count;
    return 0;
}

static void free_plan(Plan *plan) {
    for (size_t i = 0; i < plan->dir_count; ++i) {
        free(plan->dirs[i].name);
        for (size_t j = 0; j < plan->dirs[i].child_count; ++j)
            free(plan->dirs[i].children[j].name);
        free(plan->dirs[i].children);
    }
    for (size_t i = 0; i < plan->file_count; ++i) {
        free(plan->files[i].name);
        free(plan->files[i].path);
    }
    for (size_t i = 0; plan->packages && i < plan->package_count; ++i) {
        free(plan->packages[i].meta);
        free(plan->packages[i].control_files);
        free(plan->packages[i].control_data);
    }
    free(plan->inputs);
    free(plan->packages);
    free(plan->dirs);
    free(plan->files);
    memset(plan, 0, sizeof(*plan));
}

static Result scan_sources(Plan *plan, const NupInput *inputs,
                           size_t input_count, NupMountCallback mount,
                           NupUnmountCallback unmount, void *mount_user,
                           NupCancelCallback cancelled, void *cancel_user) {
    plan->inputs = calloc(input_count, sizeof(*plan->inputs));
    plan->packages = calloc(input_count, sizeof(*plan->packages));
    if (!plan->inputs || !plan->packages)
        return MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
    memcpy(plan->inputs, inputs, input_count * sizeof(*inputs));
    plan->package_count = input_count;

    Result result = 0;
    for (size_t i = 0; i < input_count; ++i) {
        if (cancelled && cancelled(cancel_user)) return NUP_CANCELED;
        uint32_t root = 0;
        result = add_directory(plan, "", &root);
        if (R_FAILED(result)) return result;
        PlanPackage *package = &plan->packages[i];
        *package = (PlanPackage){
            .title_id = inputs[i].title_id,
            .root_dir = root,
            .exefs_dir = NUP_NO_DIR,
            .romfs_dir = NUP_NO_DIR,
            .version = inputs[i].version,
            .first_file = (uint32_t)plan->file_count,
            .kind = inputs[i].kind,
            .flags = inputs[i].flags,
        };

        NupMount view = {0};
        result = mount(&plan->inputs[i], &view, mount_user);
        if (R_SUCCEEDED(result) && view.version_set)
            package->version = view.version;
        if (R_SUCCEEDED(result) && view.title_id_set)
            package->title_id = view.title_id;
        if (R_SUCCEEDED(result) && view.exefs[0]) {
            result = scan_exefs_directory(plan, &view, (uint32_t)i,
                                          cancelled, cancel_user,
                                          &package->exefs_dir);
            if (R_SUCCEEDED(result) &&
                !add_child(&plan->dirs[root], true, package->exefs_dir,
                           "exefs"))
                result = MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
        } else if (R_SUCCEEDED(result) && view.exefs_file_count &&
                   view.read_exefs) {
            result = scan_external_exefs(plan, &view, (uint32_t)i,
                                         &package->exefs_dir);
            if (R_SUCCEEDED(result) &&
                !add_child(&plan->dirs[root], true, package->exefs_dir,
                           "exefs"))
                result = MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
        }
        if (R_SUCCEEDED(result) && view.romfs[0]) {
            result = scan_directory(plan, view.romfs, "romfs", (uint32_t)i,
                                    cancelled, cancel_user,
                                    &package->romfs_dir);
            if (R_SUCCEEDED(result) &&
                !add_child(&plan->dirs[root], true, package->romfs_dir,
                           "romfs"))
                result = MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
        }
        if (R_SUCCEEDED(result) && view.fallback_romfs[0]) {
            uint64_t merged_files = 0;
            uint64_t merged_bytes = 0;
            if (package->romfs_dir == NUP_NO_DIR) {
                result = add_directory(plan, "romfs", &package->romfs_dir);
                if (R_SUCCEEDED(result) &&
                    !add_child(&plan->dirs[root], true, package->romfs_dir,
                               "romfs"))
                    result = MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
            }
            if (R_SUCCEEDED(result)) {
                result = merge_directory(
                    plan, package->romfs_dir, view.fallback_romfs, (uint32_t)i,
                    cancelled, cancel_user, &merged_files, &merged_bytes);
            }
            if (R_SUCCEEDED(result) && view.report_fallback_merge) {
                view.report_fallback_merge(
                    view.report_fallback_merge_user, merged_files,
                    merged_bytes);
            }
        }
        if (R_SUCCEEDED(result) && view.code_info_signed &&
            view.code_info.is_signed) {
            package->code_info = view.code_info;
            package->code_info_signed = true;
            log_line("nup-codeinfo-retained package=%zu title=%016llX size=%zu",
                     i, (unsigned long long)package->title_id,
                     sizeof(package->code_info));
        }
        if (R_SUCCEEDED(result))
            result = build_package_meta(package, &view);
        if (R_SUCCEEDED(result))
            result = copy_control_files(package, &view);
        unmount(mount_user);
        if (R_FAILED(result)) return result;
        if (!view.exefs[0] && !view.exefs_file_count && !view.romfs[0] &&
            !view.fallback_romfs[0])
            return MAKERESULT(Module_Libnx, LibnxError_NotFound);
        package->file_count = (uint32_t)plan->file_count - package->first_file;
        if (plan->dirs[root].child_count > 1)
            qsort(plan->dirs[root].children, plan->dirs[root].child_count,
                  sizeof(*plan->dirs[root].children), child_compare);
    }

    uint64_t child_count = 0;
    uint64_t string_size = 0;
    for (size_t i = 0; i < plan->dir_count; ++i) {
        child_count += plan->dirs[i].child_count;
        string_size += strlen(plan->dirs[i].name);
    }
    for (size_t i = 0; i < plan->file_count; ++i)
        string_size += strlen(plan->files[i].name);
    plan->toc_size = sizeof(NupTocHeader) +
        plan->package_count * sizeof(NupPackageRecord) +
        plan->dir_count * sizeof(NupDirRecord) +
        plan->file_count * sizeof(NupFileRecord) +
        child_count * sizeof(uint32_t) + string_size;
    plan->blob_offset = align_up(NUP_HEADER_SIZE + plan->toc_size, NUP_ALIGN);

    uint64_t position = plan->blob_offset;
    for (size_t i = 0; i < plan->file_count; ++i) {
        PlanFile *file = &plan->files[i];
        if (file->size) position = align_up(position, NUP_ALIGN);
        file->extent_offset = position;
        file->extent_size = file->size;
        position += file->size;
    }
    plan->blob_end = position;
    for (size_t i = 0; i < plan->package_count; ++i) {
        PlanPackage *package = &plan->packages[i];
        if (!package->meta_size) continue;
        package->meta_offset = position;
        position += package->meta_size;
    }
    plan->file_size = position;
    return 0;
}

static int tree_compare(const void *left, const void *right) {
    const TreeEntry *a = left;
    const TreeEntry *b = right;
    return strcmp(a->path, b->path);
}

static Result tree_add(NupArchive *archive, const char *path, bool directory,
                       uint64_t size, uint32_t file_index) {
    if (!grow_array((void **)&archive->tree, &archive->tree_capacity,
                    archive->tree_count + 1, sizeof(*archive->tree)))
        return MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
    char *copy = strdup(path);
    if (!copy) return MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
    archive->tree[archive->tree_count++] = (TreeEntry){
        .path = copy,
        .size = size,
        .file_index = file_index,
        .parent = UINT32_MAX,
        .directory = directory,
    };
    if (!directory) archive->tree_total_size += size;
    return 0;
}

static Result tree_add_memory(NupArchive *archive, const char *path,
                              const uint8_t *data, uint32_t size) {
    Result result = tree_add(archive, path, false, size, UINT32_MAX);
    if (R_SUCCEEDED(result))
        archive->tree[archive->tree_count - 1].data = data;
    return result;
}

/* Emulators read an extracted game's name, version and icons from
   control.nacp and icon_<Language>.dat next to its exefs/ and romfs/. */
static Result tree_add_control_files(NupArchive *archive,
                                     const PlanPackage *package,
                                     const char *prefix) {
    const NupControlFile *files = package->control_files;
    const size_t count = package->control_file_count;
    Result result = 0;
    for (size_t i = 0; R_SUCCEEDED(result) && i < count; ++i) {
        char path[FS_MAX_PATH];
        const int length = snprintf(path, sizeof(path), "%s/%s", prefix,
                                    files[i].name);
        if (length < 0 || (size_t)length >= sizeof(path))
            return MAKERESULT(Module_Libnx, LibnxError_BadInput);
        result = tree_add_memory(archive, path, files[i].data, files[i].size);
    }
    return result;
}

/* The signed FsCodeInfo of a program package, as a raw codeinfo.bin next
   to its exefs/ and romfs/ (like control.nacp). Same bytes as the .nup
   TLV 0x000B payload, without the TLV header. Unsigned opens have no
   code_info_signed and produce no file. */
static Result tree_add_codeinfo(NupArchive *archive,
                                const PlanPackage *package,
                                const char *prefix) {
    if (!package->code_info_signed || !package->code_info.is_signed)
        return 0;
    char path[FS_MAX_PATH];
    const int length = snprintf(path, sizeof(path), "%s/codeinfo.bin",
                                prefix);
    if (length < 0 || (size_t)length >= sizeof(path))
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    Result result = tree_add_memory(archive, path,
                                    (const uint8_t *)&package->code_info,
                                    (uint32_t)sizeof(package->code_info));
    if (R_SUCCEEDED(result))
        log_line("nup-codeinfo-file path=%s size=%zu", path,
                 sizeof(package->code_info));
    return result;
}

static char *tree_join(const char *parent, const char *name) {
    size_t parent_size = strlen(parent);
    size_t name_size = strlen(name);
    size_t total = parent_size + (parent_size ? 1 : 0) + name_size + 1;
    if (total > FS_MAX_PATH) return NULL;
    char *path = malloc(total);
    if (!path) return NULL;
    memcpy(path, parent, parent_size);
    if (parent_size) path[parent_size++] = '/';
    memcpy(path + parent_size, name, name_size + 1);
    return path;
}

static Result tree_add_parents(NupArchive *archive, const char *path) {
    char work[FS_MAX_PATH];
    if (snprintf(work, sizeof(work), "%s", path) >= (int)sizeof(work))
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    for (char *at = work; *at; ++at) {
        if (*at != '/') continue;
        *at = 0;
        Result result = tree_add(archive, work, true, 0, UINT32_MAX);
        *at = '/';
        if (R_FAILED(result)) return result;
    }
    return tree_add(archive, work, true, 0, UINT32_MAX);
}

static Result tree_walk_directory(NupArchive *archive, uint32_t dir_index,
                                  const char *parent) {
    PlanDir *directory = &archive->plan.dirs[dir_index];
    for (size_t i = 0; i < directory->child_count; ++i) {
        PlanChild *child = &directory->children[i];
        char *path = tree_join(parent, child->name);
        if (!path) return MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
        Result result;
        if (child->directory) {
            result = tree_add(archive, path, true, 0, UINT32_MAX);
            if (R_SUCCEEDED(result))
                result = tree_walk_directory(archive, child->index, path);
        } else {
            PlanFile *file = &archive->plan.files[child->index];
            result = tree_add(archive, path, false, file->size, child->index);
        }
        free(path);
        if (R_FAILED(result)) return result;
    }
    return 0;
}

static const char *tree_path(const TreeEntry *entry) {
    return entry ? entry->path : "";
}

static size_t tree_find_index(const NupArchive *archive, const char *path) {
    size_t low = 0;
    size_t high = archive->tree_count;
    while (low < high) {
        size_t middle = low + (high - low) / 2;
        int order = strcmp(archive->tree[middle].path, path);
        if (order < 0) low = middle + 1;
        else high = middle;
    }
    return low < archive->tree_count &&
           !strcmp(archive->tree[low].path, path) ? low : SIZE_MAX;
}

static bool tree_has_editions(const NupArchive *archive) {
    for (size_t i = 0; i < archive->plan.package_count; ++i) {
        const NupInput *input = &archive->plan.inputs[i];
        if (input->layout == NUP_LAYOUT_FOLDER &&
            !strncmp(input->folder, "game_switch2", 12))
            return true;
    }
    return false;
}

static Result build_tree(NupArchive *archive) {
    Result result = tree_add(archive, "", true, 0, UINT32_MAX);
    for (size_t i = 0; R_SUCCEEDED(result) && i < archive->plan.package_count;
         ++i) {
        const NupInput *input = &archive->plan.inputs[i];
        char prefix[128];
        uint8_t layout = input->layout;
        if (layout == NUP_LAYOUT_UNSPECIFIED) {
            layout = input->kind == NUP_KIND_UPDATE ? NUP_LAYOUT_UPDATE
                : input->kind == NUP_KIND_ADDON ||
                  input->kind == NUP_KIND_ADDON_UPDATE ? NUP_LAYOUT_DLC
                : NUP_LAYOUT_BASE;
        }
        if (layout == NUP_LAYOUT_FOLDER && input->folder[0])
            snprintf(prefix, sizeof(prefix), "%.*s",
                     (int)sizeof(input->folder), input->folder);
        else if (layout == NUP_LAYOUT_GAME)
            snprintf(prefix, sizeof(prefix), "game");
        else if (layout == NUP_LAYOUT_GAME_PROGRAM)
            snprintf(prefix, sizeof(prefix), "game/program%u",
                     input->program_index);
        else if (layout == NUP_LAYOUT_BASE)
            snprintf(prefix, sizeof(prefix), "base");
        else if (layout == NUP_LAYOUT_UPDATE)
            snprintf(prefix, sizeof(prefix), "updates/%u", input->version);
        else
            snprintf(prefix, sizeof(prefix), "dlc/%016llX/0",
                     (unsigned long long)input->title_id);
        result = tree_add_parents(archive, prefix);
        if (R_SUCCEEDED(result))
            result = tree_walk_directory(
                archive, archive->plan.packages[i].root_dir, prefix);
        if (R_SUCCEEDED(result) && (layout == NUP_LAYOUT_GAME ||
                                    layout == NUP_LAYOUT_GAME_PROGRAM ||
                                    layout == NUP_LAYOUT_FOLDER ||
                                    layout == NUP_LAYOUT_BASE)) {
            result = tree_add_control_files(
                archive, &archive->plan.packages[i], prefix);
            if (R_SUCCEEDED(result))
                result = tree_add_codeinfo(
                    archive, &archive->plan.packages[i], prefix);
        }
    }
    if (R_SUCCEEDED(result) && tree_has_editions(archive))
        result = tree_add_memory(archive, "README.txt",
                                 (const uint8_t *)NUP_EDITION_README,
                                 (uint32_t)strlen(NUP_EDITION_README));
    if (R_FAILED(result)) return result;

    qsort(archive->tree, archive->tree_count, sizeof(*archive->tree),
          tree_compare);
    for (size_t i = 1; i < archive->tree_count; ++i) {
        if (strcmp(archive->tree[i - 1].path, archive->tree[i].path)) continue;
        if (!archive->tree[i - 1].directory || !archive->tree[i].directory)
            return MAKERESULT(Module_Libnx, LibnxError_AlreadyInitialized);
    }
    size_t kept = 0;
    for (size_t i = 0; i < archive->tree_count; ++i) {
        if (kept && !strcmp(archive->tree[kept - 1].path,
                            archive->tree[i].path)) {
            free(archive->tree[i].path);
            continue;
        }
        if (kept != i) archive->tree[kept] = archive->tree[i];
        ++kept;
    }
    archive->tree_count = kept;

    for (size_t i = 1; i < archive->tree_count; ++i) {
        char parent[FS_MAX_PATH];
        if (snprintf(parent, sizeof(parent), "%s", tree_path(&archive->tree[i]))
                >= (int)sizeof(parent))
            return MAKERESULT(Module_Libnx, LibnxError_BadInput);
        char *slash = strrchr(parent, '/');
        if (slash) *slash = 0;
        else parent[0] = 0;
        size_t parent_index = tree_find_index(archive, parent);
        if (parent_index == SIZE_MAX ||
            !archive->tree[parent_index].directory)
            return MAKERESULT(Module_Libnx, LibnxError_NotFound);
        archive->tree[i].parent = (uint32_t)parent_index;
        TreeEntry *owner = &archive->tree[parent_index];
        if (!grow_array((void **)&owner->children, &owner->child_capacity,
                        owner->child_count + 1, sizeof(*owner->children)))
            return MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
        owner->children[owner->child_count++] = (uint32_t)i;
    }
    return 0;
}

/* Output writer supporting single-file (.nup) and FAT32 split (.nup.00, .01,
   ...) output using a single open FILE handle at a time. */
#define NUP_OUT_PATH_MAX 720
#define NUP_OUT_BUF_SIZE (1024 * 1024)
#define NUP_OUT_BUF_FALLBACK (256 * 1024)

typedef struct {
    char base_path[NUP_OUT_PATH_MAX - 8];
    bool split;
    uint64_t part_size;
    FILE *fp;
    void *buf;
    size_t buf_size;
    int part_index;
    int created_parts;
    uint64_t part_pos;
    bool wrote_any_data;
    NupWriteInfo *info;
} NupOut;

static uint64_t nup_split_part_count(uint64_t total_size, uint64_t part_size) {
    if (!total_size || !part_size) return 1;
    return ((total_size - 1) / part_size) + 1;
}

static bool format_split_path(const char *base_path, int part_index,
                              char *out, size_t out_size) {
    if (part_index < 0 || part_index >= NUP_SPLIT_MAX_PARTS) return false;
    int n = snprintf(out, out_size, "%s.%02d", base_path, part_index);
    return n > 0 && (size_t)n < out_size;
}

static void remove_stale_split_parts(const char *base_path) {
    for (int i = 0; i < NUP_SPLIT_MAX_PARTS; ++i) {
        char path[NUP_OUT_PATH_MAX];
        if (!format_split_path(base_path, i, path, sizeof(path))) break;
        unlink(path);
    }
}

static void nup_out_attach_buffer(NupOut *out, FILE *fp) {
    if (!out->buf) {
        out->buf = malloc(NUP_OUT_BUF_SIZE);
        out->buf_size = out->buf ? NUP_OUT_BUF_SIZE : 0;
        if (!out->buf) {
            out->buf = malloc(NUP_OUT_BUF_FALLBACK);
            out->buf_size = out->buf ? NUP_OUT_BUF_FALLBACK : 0;
        }
    }
    if (out->buf && out->buf_size &&
        setvbuf(fp, out->buf, _IOFBF, out->buf_size) != 0) {
        free(out->buf);
        out->buf = NULL;
        out->buf_size = 0;
    }
}

static Result nup_out_close_active(NupOut *out) {
    if (!out->fp) return 0;
    FILE *fp = out->fp;
    out->fp = NULL;
    return fclose(fp) == 0 ? 0 : io_error();
}

static Result nup_out_open_part(NupOut *out, int part_index) {
    if (out->fp && out->part_index == part_index) return 0;
    if (!out->split && part_index != 0) return io_error();
    if (part_index < 0 || part_index >= NUP_SPLIT_MAX_PARTS)
        return out->split ? NUP_FAT32_LIMIT : io_error();
    if (part_index > out->created_parts) return io_error();

    Result close_res = nup_out_close_active(out);
    if (R_FAILED(close_res)) return close_res;

    char path[NUP_OUT_PATH_MAX];
    if (out->split) {
        if (!format_split_path(out->base_path, part_index,
                               path, sizeof(path)))
            return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    } else {
        int n = snprintf(path, sizeof(path), "%s", out->base_path);
        if (n <= 0 || (size_t)n >= sizeof(path))
            return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    }

    const bool existing = part_index < out->created_parts;
    FILE *fp = fopen(path, existing ? "rb+" : "wb+");
    if (!fp) return io_error();

    nup_out_attach_buffer(out, fp);
    out->fp = fp;
    out->part_index = part_index;
    out->part_pos = 0;
    if (!existing) out->created_parts = part_index + 1;
    if (out->info) {
        out->info->active_part = (uint32_t)part_index;
        out->info->part_count = (uint32_t)out->created_parts;
    }
    return 0;
}

static Result nup_out_open(NupOut *out, const char *output_path,
                           uint64_t total_size, NupWriteInfo *info) {
    memset(out, 0, sizeof(*out));
    out->info = info;
    int n = snprintf(out->base_path, sizeof(out->base_path), "%s", output_path);
    if (n <= 0 || (size_t)n >= sizeof(out->base_path))
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);

    /* Remove split parts left behind by an earlier dump of this path so
       free-space checks see the reclaimed space and re-dumps never mix
       single-file and split outputs. */
    remove_stale_split_parts(out->base_path);

    /* Try single-file output first so <= 4 GiB and exFAT stay single-file. */
    out->split = false;
    out->part_size = UINT64_MAX;
    if (info) {
        info->split = false;
        info->part_count = 0;
        info->active_part = 0;
        info->total_parts = 1;
        info->cleaned_up = false;
    }
    Result result = nup_out_open_part(out, 0);
    if (R_FAILED(result)) return result;

    if (total_size > (uint64_t)INT64_MAX) return io_error();
    errno = 0;
    if (ftruncate(fileno(out->fp), (off_t)total_size) == 0)
        return 0;

    const int resize_errno = errno;
    const bool use_split = is_fat32_resize_limit(total_size, resize_errno);

    /* Remove the 0-byte single-file attempt before failing or splitting. */
    nup_out_close_active(out);
    unlink(out->base_path);
    out->created_parts = 0;
    if (info) info->part_count = 0;

    if (!use_split) return io_error();

    uint64_t expected_parts =
        nup_split_part_count(total_size, NUP_SPLIT_PART_SIZE);
    if (expected_parts > NUP_SPLIT_MAX_PARTS)
        return NUP_FAT32_LIMIT;

    out->split = true;
    out->part_size = NUP_SPLIT_PART_SIZE;
    if (info) {
        info->split = true;
        info->total_parts = (uint32_t)expected_parts;
    }
    return nup_out_open_part(out, 0);
}

static Result nup_out_write(NupOut *out, const void *data, size_t size) {
    const uint8_t *src = data;
    size_t remaining = size;
    while (remaining > 0) {
        if (out->split && out->part_pos >= out->part_size) {
            Result res = nup_out_open_part(out, out->part_index + 1);
            if (R_FAILED(res)) return res;
        } else if (!out->fp) {
            Result res = nup_out_open_part(out, out->part_index);
            if (R_FAILED(res)) return res;
        }

        size_t chunk = remaining;
        if (out->split) {
            uint64_t avail = out->part_size - out->part_pos;
            if ((uint64_t)chunk > avail) chunk = (size_t)avail;
        }
        if (fwrite(src, 1, chunk, out->fp) != chunk) return io_error();
        out->part_pos += chunk;
        src += chunk;
        remaining -= chunk;
    }
    return 0;
}

static Result nup_out_seek(NupOut *out, uint64_t offset) {
    if (!out->split) {
        if (offset > (uint64_t)INT64_MAX) return io_error();
        Result res = nup_out_open_part(out, 0);
        if (R_FAILED(res)) return res;
        if (out->part_pos != offset) {
            if (fseeko(out->fp, (off_t)offset, SEEK_SET) != 0)
                return io_error();
            out->part_pos = offset;
        }
        return 0;
    }

    uint64_t part_u64 = offset / out->part_size;
    uint64_t pos = offset % out->part_size;
    if (part_u64 >= (uint64_t)NUP_SPLIT_MAX_PARTS || pos > (uint64_t)INT64_MAX)
        return io_error();
    int target_part = (int)part_u64;

    if (target_part > out->created_parts ||
        (target_part == out->created_parts && pos != 0))
        return io_error();

    if (target_part == out->created_parts) {
        /* Exact boundary into a not-yet-created next part: close the full
           previous part and defer creating the new part until bytes are
           actually written. */
        Result res = nup_out_close_active(out);
        if (R_FAILED(res)) return res;
        out->part_index = target_part;
        out->part_pos = 0;
        return 0;
    }

    Result res = nup_out_open_part(out, target_part);
    if (R_FAILED(res)) return res;
    if (out->part_pos != pos) {
        if (fseeko(out->fp, (off_t)pos, SEEK_SET) != 0)
            return io_error();
        out->part_pos = pos;
    }
    return 0;
}

static Result nup_out_close(NupOut *out, Result current_result) {
    Result res = current_result;
    if (out->fp) {
        if (R_FAILED(res) && !out->split && out->wrote_any_data) {
            off_t partial_size = ftello(out->fp);
            fflush(out->fp);
            if (partial_size >= 0) ftruncate(fileno(out->fp), partial_size);
        }
        if (fclose(out->fp) != 0 && R_SUCCEEDED(res))
            res = io_error();
        out->fp = NULL;
    }
    free(out->buf);
    out->buf = NULL;
    out->buf_size = 0;

    if (R_FAILED(res)) {
        if (out->split) {
            for (int i = 0; i < out->created_parts; ++i) {
                char path[NUP_OUT_PATH_MAX];
                if (format_split_path(out->base_path, i, path, sizeof(path)))
                    unlink(path);
            }
            out->created_parts = 0;
            if (out->info) {
                out->info->part_count = 0;
                out->info->cleaned_up = true;
            }
        } else if (!out->wrote_any_data) {
            if (out->created_parts > 0) {
                unlink(out->base_path);
                out->created_parts = 0;
            }
            if (out->info) {
                out->info->part_count = 0;
                out->info->cleaned_up = true;
            }
        }
    }
    return res;
}

static Result write_zeros(NupOut *output, uint64_t count) {
    static const uint8_t zeros[256] = {0};
    while (count) {
        size_t chunk = count > sizeof(zeros) ? sizeof(zeros) : (size_t)count;
        Result res = nup_out_write(output, zeros, chunk);
        if (R_FAILED(res)) return res;
        count -= chunk;
    }
    return 0;
}

static Result read_and_hash_file(PlanFile *file, const NupMount *view,
                                 NupOut *output, void *buffer,
                                 size_t buffer_size,
                                 NupCancelCallback cancelled, void *user,
                                 uint64_t *byte_count) {
    FILE *input = NULL;
    if (!file->external) {
        input = fopen(file->path, "rb");
        if (!input) return io_error();
        setvbuf(input, NULL, _IONBF, 0);
    } else if (!view->read_exefs) {
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    }
    Sha256Context hash;
    sha256ContextCreate(&hash);
    uint64_t remaining = file->size;
    Result result = 0;
    while (remaining) {
        size_t wanted = remaining > buffer_size ? buffer_size : (size_t)remaining;
        size_t got = 0;
        Result read_result = 0;
        if (file->external) {
            read_result = view->read_exefs(
                view->read_exefs_user,
                file->source_offset + file->size - remaining,
                buffer, wanted, &got);
        } else {
            read_result = sourceReadExact(
                input, file->path, file->size - remaining, buffer, wanted);
            if (R_SUCCEEDED(read_result)) got = wanted;
        }
        Result write_result = 0;
        if (R_SUCCEEDED(read_result) && got == wanted && output)
            write_result = nup_out_write(output, buffer, got);
        if (R_FAILED(read_result) || got != wanted || R_FAILED(write_result)) {
            result = R_FAILED(read_result) ? read_result
                : R_FAILED(write_result) ? write_result : io_error();
            break;
        }
        sha256ContextUpdate(&hash, buffer, got);
        remaining -= got;
        if (byte_count) *byte_count += got;
        if (cancelled && cancelled(user)) {
            result = NUP_CANCELED;
            break;
        }
    }
    if (input) fclose(input);
    if (R_SUCCEEDED(result)) sha256ContextGetHash(&hash, file->hash);
    return result;
}

static Result process_files(Plan *plan, NupOut *output,
                            NupMountCallback mount,
                            NupUnmountCallback unmount, void *mount_user,
                            void *buffer, size_t buffer_size,
                            NupCancelCallback cancelled, void *cancel_user,
                            uint64_t *byte_count, uint64_t *file_count) {
    Result result = 0;
    uint64_t position = plan->blob_offset;
    for (size_t package_index = 0;
         R_SUCCEEDED(result) && package_index < plan->package_count;
         ++package_index) {
        NupMount view = {0};
        result = mount(&plan->inputs[package_index], &view, mount_user);
        if (R_FAILED(result)) break;
        PlanPackage *package = &plan->packages[package_index];
        uint32_t end = package->first_file + package->file_count;
        for (uint32_t i = package->first_file; R_SUCCEEDED(result) && i < end;
             ++i) {
            PlanFile *file = &plan->files[i];
            if (output && file->size) {
                result = write_zeros(output, file->extent_offset - position);
                position = file->extent_offset;
            }
            if (R_SUCCEEDED(result))
                result = read_and_hash_file(file, &view, output,
                                            buffer, buffer_size,
                                            cancelled, cancel_user, byte_count);
            if (R_SUCCEEDED(result)) {
                position += file->size;
                if (file_count) ++*file_count;
            }
        }
        unmount(mount_user);
    }
    return result;
}

static uint64_t plan_content_size(const Plan *plan) {
    uint64_t total = 0;
    for (size_t i = 0; i < plan->file_count; ++i) total += plan->files[i].size;
    return total;
}

static Result build_prefix(Plan *plan, uint8_t **out_prefix) {
    if (plan->blob_offset > SIZE_MAX)
        return MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
    uint8_t *prefix = calloc(1, (size_t)plan->blob_offset);
    if (!prefix) return MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
    uint8_t *toc = prefix + NUP_HEADER_SIZE;
    NupTocHeader *toc_header = (NupTocHeader *)toc;
    memcpy(toc_header->magic, "TOC\1", 4);
    toc_header->package_count = (uint32_t)plan->package_count;
    toc_header->dir_count = plan->dir_count;
    toc_header->file_count = plan->file_count;

    uint64_t child_count = 0;
    uint64_t string_size = 0;
    for (size_t i = 0; i < plan->dir_count; ++i) {
        child_count += plan->dirs[i].child_count;
        string_size += strlen(plan->dirs[i].name);
    }
    for (size_t i = 0; i < plan->file_count; ++i)
        string_size += strlen(plan->files[i].name);

    size_t packages_at = sizeof(*toc_header);
    size_t dirs_at = packages_at + plan->package_count * sizeof(NupPackageRecord);
    size_t files_at = dirs_at + plan->dir_count * sizeof(NupDirRecord);
    size_t children_at = files_at + plan->file_count * sizeof(NupFileRecord);
    size_t strings_at = children_at + (size_t)child_count * sizeof(uint32_t);
    toc_header->string_pool_offset = strings_at;
    toc_header->string_pool_size = string_size;

    NupPackageRecord *packages = (NupPackageRecord *)(toc + packages_at);
    for (size_t i = 0; i < plan->package_count; ++i) {
        PlanPackage *source = &plan->packages[i];
        packages[i] = (NupPackageRecord){
            .title_id = source->title_id,
            .root_dir = source->root_dir,
            .exefs_dir = source->exefs_dir,
            .romfs_dir = source->romfs_dir,
            .version = source->version,
            .kind = source->kind,
            .flags = source->flags,
            .meta_offset = source->meta_offset,
            .meta_size = (uint32_t)source->meta_size,
        };
    }

    NupDirRecord *dirs = (NupDirRecord *)(toc + dirs_at);
    NupFileRecord *files = (NupFileRecord *)(toc + files_at);
    uint32_t *children = (uint32_t *)(toc + children_at);
    uint8_t *strings = toc + strings_at;
    uint32_t child_at = 0;
    uint32_t string_at = 0;
    for (size_t i = 0; i < plan->dir_count; ++i) {
        PlanDir *source = &plan->dirs[i];
        size_t length = strlen(source->name);
        source->first_child = child_at;
        source->name_offset = string_at;
        memcpy(strings + string_at, source->name, length);
        string_at += (uint32_t)length;
        dirs[i] = (NupDirRecord){
            .name_offset = source->name_offset,
            .name_length = (uint32_t)length,
            .first_child = source->first_child,
            .child_count = (uint32_t)source->child_count,
        };
        for (size_t j = 0; j < source->child_count; ++j) {
            PlanChild *child = &source->children[j];
            children[child_at++] = child->directory
                ? child->index : (uint32_t)plan->dir_count + child->index;
        }
    }
    for (size_t i = 0; i < plan->file_count; ++i) {
        PlanFile *source = &plan->files[i];
        size_t length = strlen(source->name);
        source->name_offset = string_at;
        memcpy(strings + string_at, source->name, length);
        string_at += (uint32_t)length;
        files[i] = (NupFileRecord){
            .name_offset = source->name_offset,
            .name_length = (uint32_t)length,
            .size = source->size,
            /* SPEC §3.6: zero-length files have no extent. The plan keeps
               their position so find_file can binary-search by offset. */
            .extent_offset = source->size ? source->extent_offset : 0,
            .extent_size = source->extent_size,
            .codec = 0,
        };
        memcpy(files[i].hash, source->hash, sizeof(source->hash));
    }

    NupHeader *header = (NupHeader *)prefix;
    memcpy(header->magic, "NUP\1", 4);
    header->header_size = NUP_HEADER_SIZE;
    header->header_version = 1;
    header->toc_offset = NUP_HEADER_SIZE;
    header->toc_size = plan->toc_size;
    header->blob_offset = plan->blob_offset;
    header->file_size = plan->file_size;
    header->package_count = (uint32_t)plan->package_count;
    sha256CalculateHash(header->toc_hash, toc, (size_t)plan->toc_size);
    Sha256Context uuid_hash;
    sha256ContextCreate(&uuid_hash);
    for (size_t i = 0; i < plan->package_count; ++i) {
        sha256ContextUpdate(&uuid_hash, &plan->packages[i].title_id, 8);
        sha256ContextUpdate(&uuid_hash, &plan->packages[i].version, 4);
        sha256ContextUpdate(&uuid_hash, &plan->packages[i].kind, 1);
    }
    uint8_t uuid[32];
    sha256ContextGetHash(&uuid_hash, uuid);
    memcpy(header->uuid, uuid, sizeof(header->uuid));
    *out_prefix = prefix;
    return 0;
}

Result nupCreateDirect(const char *output_path, const NupInput *inputs,
                       size_t input_count, NupMountCallback mount,
                       NupUnmountCallback unmount, void *mount_user,
                       void *copy_buffer, size_t buffer_size,
                       NupCancelCallback cancelled, void *cancel_user,
                       uint64_t *total_bytes, uint64_t *written_bytes,
                       uint64_t *packed_files, NupWriteInfo *write_info) {
    if (!output_path || !inputs || !input_count || !mount || !unmount ||
        !copy_buffer || !buffer_size)
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    if (total_bytes) *total_bytes = 0;
    if (written_bytes) *written_bytes = 0;
    if (packed_files) *packed_files = 0;
    if (write_info) memset(write_info, 0, sizeof(*write_info));

    Plan plan = {0};
    Result result = scan_sources(&plan, inputs, input_count, mount, unmount,
                                 mount_user, cancelled, cancel_user);
    if (R_SUCCEEDED(result) && total_bytes)
        *total_bytes = plan_content_size(&plan);

    NupOut output = {0};
    output.info = write_info;
    if (R_SUCCEEDED(result))
        result = nup_out_open(&output, output_path, plan.file_size, write_info);
    if (R_SUCCEEDED(result)) {
        result = write_zeros(&output, plan.blob_offset);
        if (R_SUCCEEDED(result)) output.wrote_any_data = true;
    }
    if (R_SUCCEEDED(result))
        result = process_files(&plan, &output, mount, unmount, mount_user,
                               copy_buffer, buffer_size, cancelled, cancel_user,
                               written_bytes, packed_files);
    for (size_t i = 0; R_SUCCEEDED(result) && i < plan.package_count; ++i) {
        const PlanPackage *package = &plan.packages[i];
        if (!package->meta_size) continue;
        result = nup_out_seek(&output, package->meta_offset);
        if (R_SUCCEEDED(result))
            result = nup_out_write(&output, package->meta, package->meta_size);
    }
    uint8_t *prefix = NULL;
    if (R_SUCCEEDED(result)) result = build_prefix(&plan, &prefix);
    if (R_SUCCEEDED(result)) {
        result = nup_out_seek(&output, 0);
        if (R_SUCCEEDED(result))
            result = nup_out_write(&output, prefix, (size_t)plan.blob_offset);
    }
    free(prefix);
    result = nup_out_close(&output, result);
    free_plan(&plan);
    return result;
}

Result nupPrepareVirtual(NupArchive **out_archive, const NupInput *inputs,
                         size_t input_count, NupMountCallback mount,
                         NupUnmountCallback unmount, void *mount_user,
                         void *read_buffer, size_t buffer_size,
                         NupCancelCallback cancelled, void *cancel_user,
                         uint64_t *total_bytes, uint64_t *hashed_bytes,
                         uint64_t *packed_files) {
    if (!out_archive || !inputs || !input_count || !mount || !unmount ||
        !read_buffer || !buffer_size)
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    *out_archive = NULL;
    if (total_bytes) *total_bytes = 0;
    if (hashed_bytes) *hashed_bytes = 0;
    if (packed_files) *packed_files = 0;
    NupArchive *archive = calloc(1, sizeof(*archive));
    if (!archive) return MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
    archive->mount = mount;
    archive->unmount = unmount;
    archive->mount_user = mount_user;
    archive->active_package = -1;
    archive->active_file_index = UINT32_MAX;

    Result result = scan_sources(&archive->plan, inputs, input_count,
                                 mount, unmount, mount_user,
                                 cancelled, cancel_user);
    if (R_SUCCEEDED(result) && total_bytes)
        *total_bytes = plan_content_size(&archive->plan);
    if (R_SUCCEEDED(result))
        result = process_files(&archive->plan, NULL, mount, unmount, mount_user,
                               read_buffer, buffer_size, cancelled, cancel_user,
                               hashed_bytes, packed_files);
    if (R_SUCCEEDED(result)) result = build_prefix(&archive->plan, &archive->prefix);
    if (R_SUCCEEDED(result)) archive->prefix_size = archive->plan.blob_offset;
    if (R_FAILED(result)) {
        nupArchiveClose(archive);
        return result;
    }
    *out_archive = archive;
    return 0;
}

Result nupPrepareTree(NupArchive **out_archive, const NupInput *inputs,
                      size_t input_count, NupMountCallback mount,
                      NupUnmountCallback unmount, void *mount_user,
                      NupCancelCallback cancelled, void *cancel_user,
                      uint64_t *file_count) {
    if (!out_archive || !inputs || !input_count || !mount || !unmount)
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    *out_archive = NULL;
    if (file_count) *file_count = 0;

    NupArchive *archive = calloc(1, sizeof(*archive));
    if (!archive) return MAKERESULT(Module_Libnx, LibnxError_OutOfMemory);
    archive->mount = mount;
    archive->unmount = unmount;
    archive->mount_user = mount_user;
    archive->active_package = -1;
    archive->active_file_index = UINT32_MAX;

    Result result = scan_sources(&archive->plan, inputs, input_count,
                                 mount, unmount, mount_user,
                                 cancelled, cancel_user);
    if (R_SUCCEEDED(result)) result = build_tree(archive);
    if (R_FAILED(result)) {
        nupArchiveClose(archive);
        return result;
    }
    if (file_count) *file_count = archive->plan.file_count;
    *out_archive = archive;
    return 0;
}

uint64_t nupArchiveSize(const NupArchive *archive) {
    return archive ? archive->plan.file_size : 0;
}

static size_t find_file(const Plan *plan, uint64_t offset) {
    size_t low = 0;
    size_t high = plan->file_count;
    while (low < high) {
        size_t middle = low + (high - low) / 2;
        const PlanFile *file = &plan->files[middle];
        if (file->extent_offset <= offset) low = middle + 1;
        else high = middle;
    }
    size_t upper = low;
    while (low) {
        const PlanFile *file = &plan->files[--low];
        if (file->extent_size &&
            offset < file->extent_offset + file->extent_size)
            return low;
        if (file->extent_offset < offset && file->extent_size) break;
    }
    while (upper < plan->file_count && !plan->files[upper].extent_size)
        ++upper;
    return upper;
}

static Result activate_archive_package(NupArchive *archive,
                                       uint32_t package_index) {
    if (archive->active_package == (int)package_index) return 0;
    if (archive->active_file) {
        fclose(archive->active_file);
        archive->active_file = NULL;
        archive->active_file_index = UINT32_MAX;
        archive->active_file_position = 0;
    }
    if (archive->active_package >= 0) archive->unmount(archive->mount_user);
    archive->active_package = -1;
    memset(&archive->active_mount, 0, sizeof(archive->active_mount));
    Result result = archive->mount(&archive->plan.inputs[package_index],
                                   &archive->active_mount,
                                   archive->mount_user);
    if (R_SUCCEEDED(result)) archive->active_package = (int)package_index;
    return result;
}

static Result read_plan_file(NupArchive *archive, uint32_t index,
                             uint64_t offset, void *buffer, size_t size,
                             size_t *bytes_read) {
    if (index >= archive->plan.file_count)
        return MAKERESULT(Module_Libnx, LibnxError_NotFound);
    PlanFile *file = &archive->plan.files[index];
    *bytes_read = 0;
    if (offset >= file->size || !size) return 0;
    if ((uint64_t)size > file->size - offset)
        size = (size_t)(file->size - offset);

    Result result = activate_archive_package(archive, file->package_index);
    if (R_FAILED(result)) return result;
    if (file->external) {
        if (archive->active_file) {
            fclose(archive->active_file);
            archive->active_file = NULL;
            archive->active_file_index = UINT32_MAX;
            archive->active_file_position = 0;
        }
        if (!archive->active_mount.read_exefs)
            return MAKERESULT(Module_Libnx, LibnxError_BadInput);
        result = archive->active_mount.read_exefs(
            archive->active_mount.read_exefs_user,
            file->source_offset + offset, buffer, size, bytes_read);
        if (R_SUCCEEDED(result) && *bytes_read != size) result = io_error();
        return result;
    }

    if (!archive->active_file || archive->active_file_index != index) {
        if (archive->active_file) fclose(archive->active_file);
        archive->active_file = fopen(file->path, "rb");
        if (!archive->active_file) return io_error();
        setvbuf(archive->active_file, NULL, _IONBF, 0);
        archive->active_file_index = index;
        archive->active_file_position = 0;
    }
    result = sourceReadExact(archive->active_file, file->path, offset,
                             buffer, size);
    if (R_FAILED(result)) return result;
    archive->active_file_position = offset + size;
    *bytes_read = size;
    return 0;
}

Result nupArchiveRead(NupArchive *archive, uint64_t offset, void *buffer,
                      size_t size, size_t *bytes_read) {
    if (!archive || !buffer || !bytes_read)
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    *bytes_read = 0;
    if (offset >= archive->plan.file_size || !size) return 0;
    if ((uint64_t)size > archive->plan.file_size - offset)
        size = (size_t)(archive->plan.file_size - offset);
    uint8_t *output = buffer;

    while (size) {
        if (offset < archive->prefix_size) {
            size_t amount = archive->prefix_size - offset > size
                ? size : (size_t)(archive->prefix_size - offset);
            memcpy(output, archive->prefix + offset, amount);
            output += amount;
            offset += amount;
            size -= amount;
            *bytes_read += amount;
            continue;
        }

        if (offset >= archive->plan.blob_end) {
            size_t amount = read_meta_region(&archive->plan, offset, output,
                                             size);
            output += amount;
            offset += amount;
            size -= amount;
            *bytes_read += amount;
            continue;
        }

        size_t index = find_file(&archive->plan, offset);
        if (index >= archive->plan.file_count) {
            /* Alignment padding before the meta region. */
            size_t amount = archive->plan.blob_end - offset > size
                ? size : (size_t)(archive->plan.blob_end - offset);
            memset(output, 0, amount);
            output += amount;
            offset += amount;
            size -= amount;
            *bytes_read += amount;
            continue;
        }
        PlanFile *file = &archive->plan.files[index];
        if (offset < file->extent_offset) {
            size_t amount = file->extent_offset - offset > size
                ? size : (size_t)(file->extent_offset - offset);
            memset(output, 0, amount);
            output += amount;
            offset += amount;
            size -= amount;
            *bytes_read += amount;
            continue;
        }

        uint64_t within = offset - file->extent_offset;
        size_t amount = file->size - within > size
            ? size : (size_t)(file->size - within);
        size_t got = 0;
        Result result = read_plan_file(archive, (uint32_t)index, within,
                                       output, amount, &got);
        if (R_FAILED(result) || got != amount)
            return R_FAILED(result) ? result : io_error();
        output += amount;
        offset += amount;
        size -= amount;
        *bytes_read += amount;
    }
    return 0;
}

static bool normalize_tree_path(const char *path, char *normalized,
                                size_t normalized_size) {
    if (!path || !normalized || !normalized_size) return false;
    const char *colon = strchr(path, ':');
    if (colon) path = colon + 1;
    while (*path == '/') ++path;
    size_t length = strlen(path);
    while (length && path[length - 1] == '/') --length;
    if (length >= normalized_size) return false;
    memcpy(normalized, path, length);
    normalized[length] = 0;
    return strstr(normalized, "//") == NULL;
}

static void fill_tree_entry(const TreeEntry *source, NupTreeEntry *entry) {
    const char *name = strrchr(source->path, '/');
    name = name ? name + 1 : source->path;
    snprintf(entry->name, sizeof(entry->name), "%s", name);
    entry->size = source->size;
    entry->directory = source->directory;
}

bool nupTreeStat(NupArchive *archive, const char *path, NupTreeEntry *entry) {
    if (!archive || !entry) return false;
    char normalized[FS_MAX_PATH];
    if (!normalize_tree_path(path, normalized, sizeof(normalized))) return false;
    size_t index = tree_find_index(archive, normalized);
    if (index == SIZE_MAX) return false;
    fill_tree_entry(&archive->tree[index], entry);
    return true;
}

bool nupTreeList(NupArchive *archive, const char *path, size_t index,
                 NupTreeEntry *entry) {
    if (!archive || !entry) return false;
    char normalized[FS_MAX_PATH];
    if (!normalize_tree_path(path, normalized, sizeof(normalized))) return false;
    size_t directory_index = tree_find_index(archive, normalized);
    if (directory_index == SIZE_MAX ||
        !archive->tree[directory_index].directory ||
        index >= archive->tree[directory_index].child_count)
        return false;
    uint32_t child = archive->tree[directory_index].children[index];
    fill_tree_entry(&archive->tree[child], entry);
    return true;
}

Result nupTreeRead(NupArchive *archive, const char *path, uint64_t offset,
                   void *buffer, size_t size, size_t *bytes_read) {
    if (!archive || !buffer || !bytes_read)
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    char normalized[FS_MAX_PATH];
    if (!normalize_tree_path(path, normalized, sizeof(normalized)))
        return MAKERESULT(Module_Libnx, LibnxError_BadInput);
    size_t index = tree_find_index(archive, normalized);
    if (index == SIZE_MAX || archive->tree[index].directory)
        return MAKERESULT(Module_Libnx, LibnxError_NotFound);
    const TreeEntry *entry = &archive->tree[index];
    if (entry->data) {
        *bytes_read = 0;
        if (offset >= entry->size || !size) return 0;
        if ((uint64_t)size > entry->size - offset)
            size = (size_t)(entry->size - offset);
        memcpy(buffer, entry->data + offset, size);
        *bytes_read = size;
        return 0;
    }
    return read_plan_file(archive, entry->file_index,
                          offset, buffer, size, bytes_read);
}

bool nupTreeMemoryFile(const NupArchive *archive, size_t index,
                       const char **path, const uint8_t **data,
                       uint32_t *size) {
    if (!archive) return false;
    for (size_t i = 0; i < archive->tree_count; ++i) {
        const TreeEntry *entry = &archive->tree[i];
        if (entry->directory || !entry->data) continue;
        if (index--) continue;
        *path = entry->path;
        *data = entry->data;
        *size = (uint32_t)entry->size;
        return true;
    }
    return false;
}

uint64_t nupTreeTotalSize(const NupArchive *archive) {
    return archive ? archive->tree_total_size : 0;
}

void nupArchiveDeactivate(NupArchive *archive) {
    if (!archive) return;
    if (archive->active_file) {
        fclose(archive->active_file);
        archive->active_file = NULL;
    }
    if (archive->active_package >= 0) {
        archive->unmount(archive->mount_user);
        archive->active_package = -1;
    }
    archive->active_file_index = UINT32_MAX;
    archive->active_file_position = 0;
    memset(&archive->active_mount, 0, sizeof(archive->active_mount));
}

void nupArchiveClose(NupArchive *archive) {
    if (!archive) return;
    nupArchiveDeactivate(archive);
    free(archive->prefix);
    for (size_t i = 0; i < archive->tree_count; ++i) {
        free(archive->tree[i].path);
        free(archive->tree[i].children);
    }
    free(archive->tree);
    free_plan(&archive->plan);
    free(archive);
}
