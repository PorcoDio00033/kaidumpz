#ifndef KAIDUMP_PROGRAM_SELECT_H
#define KAIDUMP_PROGRAM_SELECT_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define MAX_GAME_PROGRAMS 8
#define PROGRAM_INDEX_AUTO 0xff
#define PROGRAM_INDEX_ALL  0xfe
#define PROGRAM_PLATFORM_UNKNOWN 0xff

typedef struct {
    uint8_t indices[MAX_GAME_PROGRAMS];
    uint64_t runtime_ids[MAX_GAME_PROGRAMS];
    int count;
    uint8_t platform;
} GameProgramList;

typedef struct {
    uint64_t title_id;
    uint32_t version;
    uint32_t source_id;
    uint8_t kind;
    uint8_t layout;
    uint8_t program_index;
    bool has_fallback_romfs;
    uint8_t fallback_romfs_program_index;
} ProgramPlanInput;

bool is_switch2_program_id(uint64_t id);

/* True when the title carries both a Switch 1 (01...) and Switch 2 (04...)
   program (a Switch 2 Edition). */
bool is_switch2_edition_programs(const GameProgramList *list);

/* For a Switch 2 Edition title dumping a Switch 2 program, returns true and
   writes the companion Switch 1 program index (preferring 0) whose shared
   RomFS files should be merged under non-overlapping paths. Returns false for
   Switch 1 programs, Switch 1 multi-program collections, and standalone Switch 2
   titles. */
bool switch2_edition_fallback_program(const GameProgramList *list,
                                      uint8_t chosen_program_index,
                                      uint8_t *out_fallback_index);

/* Standalone detection for a Switch 2 Edition program (program 1) whose
   RomFS is self-contained: the companion Switch 1 RomFS must not be merged
   into its .nup. Two independent routes are always run and must agree:
   Route 2 reports the content type (full Program NCA vs a delta over the
   base program), Route 1 reports whether the program's own RomFS mounts
   standalone. Only full + mount-ok skips the fallback merge; disagreement
   or an inconclusive route keeps the pre-existing merge behaviour. */
typedef enum {
    STANDALONE_TYPE_FULL = 0,
    STANDALONE_TYPE_PATCH,
    STANDALONE_TYPE_UNKNOWN,
} StandaloneContentType;

typedef enum {
    STANDALONE_MOUNT_OK = 0,
    STANDALONE_MOUNT_FAIL,
    STANDALONE_MOUNT_UNKNOWN,
} StandaloneMountResult;

typedef enum {
    STANDALONE_DECISION_MERGE = 0,
    STANDALONE_DECISION_SKIP_FALLBACK,
} StandaloneDecision;

StandaloneDecision standalone_fallback_decision(StandaloneContentType type,
                                                StandaloneMountResult mount);
const char *standalone_content_type_name(StandaloneContentType type);
const char *standalone_mount_result_name(StandaloneMountResult mount);

/* Returns the slot [0..list->count-1] of the preferred program to pack in a
   single-base NUP (Switch 2 native program when present, otherwise platform
   match or program 0), or -1 if the list is empty. */
int preferred_nup_program_slot(const GameProgramList *list,
                               uint64_t application_id);

/* Resolves preferred_program_index against list, falling back to
   preferred_nup_program_slot() when unset or no longer present. */
int resolve_nup_program_slot(const GameProgramList *list,
                             uint64_t application_id,
                             uint8_t preferred_program_index);

/* Formats a human-readable label for the Output screen Program row, e.g.
   "Program 1 (Switch 2)" or "Program 0 (Switch 1)". */
void format_nup_program_label(const GameProgramList *list, int slot,
                              char *out, size_t out_size);

/* Formats a filename suffix when exporting separate NUPs for each program,
   e.g. " [Switch1]", " [Switch2]", or " [Program2]". */
void format_nup_program_suffix(const GameProgramList *list, int slot,
                               char *out, size_t out_size);

/* Appends the package input(s) for a game or base choice into out[0..capacity-1].
   In NUP mode with multiple programs, emits one package (kind=base_kind) for
   the chosen program using its runtime program ID (0400... for Switch 2).
   In TAR/Extracted mode with multiple programs, emits one entry per program.
   Returns the number of inputs appended. */
size_t plan_program_inputs(ProgramPlanInput *out, size_t capacity,
                           uint32_t source_id, uint64_t default_title_id,
                           uint32_t version, uint8_t base_kind,
                           uint8_t base_layout, uint8_t extra_layout,
                           bool nup_format, const GameProgramList *programs,
                           uint8_t selected_program_index,
                           uint8_t *chosen_program_out);

/* Extracts unique AddOnContent IDs required by a title from a 0x4000-byte
   NACP blob: AddOnContentBaseId (+0x3070) combined with RequiredAddOnContentsSet
   (+0x33c0, 32 x u16, low 11 bits & 0x7ff) and ApplicationControlDataCondition
   (+0x3448..0x34d0, type == 1). Returns the number of unique IDs written. */
size_t nacp_collect_required_aoc_ids(const uint8_t *nacp, size_t nacp_size,
                                     uint64_t *out_ids, size_t capacity);

/* ExeFS injected-subsdk filter (strips kaiHEN plugins from /kaihen/subsdks*,
   kaiHEN's built-in ldr:ro 0xFDFB stub, and duplicate subsdk0..subsdk9
   entries, keeping real subsdk* contiguous). */
#define MAX_KAIHEN_SUBSDKS 64
#define SUBSDK_HASH_SIZE 32
#define KAIHEN_BUILTIN_SUBSDK_MAX_SIZE 16384u

typedef struct {
    uint64_t size;
    uint8_t sha256[SUBSDK_HASH_SIZE];
} SubsdkDigest;

typedef struct {
    SubsdkDigest entries[MAX_KAIHEN_SUBSDKS];
    size_t count;
} KaihenSubsdkSet;

typedef enum {
    EXEFS_SUBSDK_KEEP = 0,
    EXEFS_SUBSDK_SKIP_KAIHEN = 1,
    EXEFS_SUBSDK_SKIP_DUPLICATE = 2,
    EXEFS_SUBSDK_SKIP_KAIHEN_BUILTIN = 3,
} ExefsSubsdkAction;

typedef struct {
    const char *name;
    uint64_t size;
    uint8_t sha256[SUBSDK_HASH_SIZE];
    bool has_digest;
    bool is_kaihen_builtin;
} ExefsSubsdkEntry;

typedef struct {
    ExefsSubsdkAction action;
    /* Empty for non-subsdk entries (keep original name) and skipped entries;
       holds compacted "subsdk<N>" for kept subsdk0..subsdk9 entries. */
    char output_name[16];
} ExefsSubsdkDecision;

bool is_exefs_subsdk_name(const char *name);
bool is_skippable_plugin_filename(const char *name);
bool is_kaihen_builtin_subsdk_digest(uint64_t size,
                                     const uint8_t sha256[SUBSDK_HASH_SIZE]);
bool is_kaihen_builtin_subsdk_nso(const uint8_t *data, size_t size);
void kaihen_subsdk_set_add(KaihenSubsdkSet *set, uint64_t size,
                           const uint8_t sha256[SUBSDK_HASH_SIZE]);
bool kaihen_subsdk_set_contains(const KaihenSubsdkSet *set, uint64_t size,
                                const uint8_t sha256[SUBSDK_HASH_SIZE]);
void filter_exefs_subsdks(const ExefsSubsdkEntry *entries, size_t count,
                          const KaihenSubsdkSet *plugins,
                          ExefsSubsdkDecision *decisions);

/* Extracts ACI0 program_id (+0x10 inside ACI0) and optional META title name
   (+0x20, up to 16 bytes) from a Switch main.npdm buffer. Returns false if
   header/magic/bounds are invalid. */
bool npdm_parse_program_id(const uint8_t *data, size_t size,
                           uint64_t *out_program_id,
                           char *out_name, size_t out_name_size);

#endif
