#include "program_select.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

bool is_switch2_program_id(uint64_t id) {
    return (id & 0xffff000000000000ULL) == 0x0400000000000000ULL;
}

static bool is_switch1_program_id(uint64_t id) {
    return (id & 0xffff000000000000ULL) == 0x0100000000000000ULL;
}

static bool slot_is_switch2(const GameProgramList *list, int slot) {
    const uint8_t index = list->indices[slot];
    const uint64_t runtime_id = list->runtime_ids[slot];
    return is_switch2_program_id(runtime_id) ||
           (runtime_id == 0 &&
            list->platform != PROGRAM_PLATFORM_UNKNOWN &&
            list->platform > 0 && index == list->platform);
}

static bool slot_is_switch1(const GameProgramList *list, int slot) {
    if (slot_is_switch2(list, slot)) return false;
    return is_switch1_program_id(list->runtime_ids[slot]) ||
           (list->runtime_ids[slot] == 0 && list->indices[slot] == 0);
}

bool is_switch2_edition_programs(const GameProgramList *list) {
    if (!list || list->count < 2) return false;
    bool has_s1 = false;
    bool has_s2 = false;
    for (int i = 0; i < list->count; ++i) {
        if (slot_is_switch1(list, i)) has_s1 = true;
        if (slot_is_switch2(list, i)) has_s2 = true;
    }
    return has_s1 && has_s2;
}

int preferred_nup_program_slot(const GameProgramList *list,
                               uint64_t application_id) {
    if (!list || list->count <= 0) return -1;
    if (list->count == 1) return 0;

    if (is_switch2_edition_programs(list)) {
        /* Switch 2 Edition: prefer the native Switch 2 program (0x0400...
           runtime ID), matching the metadata platform when available or
           picking the first non-zero Switch 2 program index. */
        int switch2_slot = -1;
        for (int i = 0; i < list->count; ++i) {
            if (!is_switch2_program_id(list->runtime_ids[i])) continue;
            if (list->platform != PROGRAM_PLATFORM_UNKNOWN &&
                list->indices[i] == list->platform)
                return i;
            if (switch2_slot < 0 ||
                (list->indices[switch2_slot] == 0 && list->indices[i] > 0))
                switch2_slot = i;
        }
        if (switch2_slot >= 0) return switch2_slot;

        if (list->platform != PROGRAM_PLATFORM_UNKNOWN) {
            for (int i = 0; i < list->count; ++i) {
                if (list->indices[i] == list->platform) return i;
            }
        }
        for (int i = 0; i < list->count; ++i) {
            if (slot_is_switch2(list, i)) return i;
        }
    }

    /* Homogeneous Switch 1 or Switch 2 multi-program title: prefer Program 0
       / the program matching application_id rather than jumping to Program 1
       just because CNMT platform is 1. */
    if (application_id != 0) {
        for (int i = 0; i < list->count; ++i) {
            if (list->runtime_ids[i] == application_id) return i;
        }
    }
    for (int i = 0; i < list->count; ++i) {
        if (list->indices[i] == 0) return i;
    }

    /* Fallback to the first program in the list. */
    return 0;
}

int resolve_nup_program_slot(const GameProgramList *list,
                             uint64_t application_id,
                             uint8_t preferred_program_index) {
    if (!list || list->count <= 0) return -1;
    if (preferred_program_index != PROGRAM_INDEX_AUTO &&
        preferred_program_index != PROGRAM_INDEX_ALL) {
        for (int i = 0; i < list->count; ++i) {
            if (list->indices[i] == preferred_program_index) return i;
        }
    }
    return preferred_nup_program_slot(list, application_id);
}

bool switch2_edition_fallback_program(const GameProgramList *list,
                                      uint8_t chosen_program_index,
                                      uint8_t *out_fallback_index) {
    if (out_fallback_index) *out_fallback_index = 0;
    if (!is_switch2_edition_programs(list)) return false;

    int chosen_slot = -1;
    for (int i = 0; i < list->count; ++i) {
        if (list->indices[i] == chosen_program_index) {
            chosen_slot = i;
            break;
        }
    }
    if (chosen_slot < 0 || !slot_is_switch2(list, chosen_slot)) return false;

    int fallback_slot = -1;
    for (int i = 0; i < list->count; ++i) {
        if (i == chosen_slot) continue;
        if (!slot_is_switch1(list, i)) continue;
        if (list->indices[i] == 0) {
            fallback_slot = i;
            break;
        }
        if (fallback_slot < 0) fallback_slot = i;
    }
    if (fallback_slot < 0) return false;
    if (out_fallback_index) *out_fallback_index = list->indices[fallback_slot];
    return true;
}

StandaloneDecision standalone_fallback_decision(StandaloneContentType type,
                                                StandaloneMountResult mount) {
    /* Skip only when both routes conclusively agree the program is
       standalone. Disagreement or an inconclusive route merges, so a
       false standalone verdict can never break a patch-based title. */
    if (type == STANDALONE_TYPE_FULL && mount == STANDALONE_MOUNT_OK)
        return STANDALONE_DECISION_SKIP_FALLBACK;
    return STANDALONE_DECISION_MERGE;
}

const char *standalone_content_type_name(StandaloneContentType type) {
    switch (type) {
        case STANDALONE_TYPE_FULL: return "full";
        case STANDALONE_TYPE_PATCH: return "patch";
        case STANDALONE_TYPE_UNKNOWN: return "unknown";
    }
    return "unknown";
}

const char *standalone_mount_result_name(StandaloneMountResult mount) {
    switch (mount) {
        case STANDALONE_MOUNT_OK: return "ok";
        case STANDALONE_MOUNT_FAIL: return "fail";
        case STANDALONE_MOUNT_UNKNOWN: return "unknown";
    }
    return "unknown";
}

void format_nup_program_label(const GameProgramList *list, int slot,
                              char *out, size_t out_size) {
    if (!out || !out_size) return;
    if (!list || slot < 0 || slot >= list->count) {
        snprintf(out, out_size, "Program 0");
        return;
    }
    const uint8_t index = list->indices[slot];
    const uint64_t runtime_id = list->runtime_ids[slot];
    if (slot_is_switch2(list, slot)) {
        snprintf(out, out_size, "Program %u (Switch 2)", index);
    } else if (index == 0 || is_switch1_program_id(runtime_id)) {
        snprintf(out, out_size, "Program %u (Switch 1)", index);
    } else {
        snprintf(out, out_size, "Program %u", index);
    }
}

void format_nup_program_suffix(const GameProgramList *list, int slot,
                               char *out, size_t out_size) {
    if (!out || !out_size) return;
    if (!list || slot < 0 || slot >= list->count) {
        out[0] = 0;
        return;
    }
    const uint8_t index = list->indices[slot];
    const uint64_t runtime_id = list->runtime_ids[slot];
    if (is_switch2_edition_programs(list)) {
        if (slot_is_switch2(list, slot)) {
            int s2_count = 0;
            for (int i = 0; i < list->count; ++i)
                if (slot_is_switch2(list, i)) ++s2_count;
            if (s2_count == 1)
                snprintf(out, out_size, " [Switch2]");
            else
                snprintf(out, out_size, " [Switch2-P%u]", index);
        } else if (index == 0) {
            snprintf(out, out_size, " [Switch1]");
        } else if (is_switch1_program_id(runtime_id)) {
            snprintf(out, out_size, " [Switch1-P%u]", index);
        } else {
            snprintf(out, out_size, " [Program%u]", index);
        }
        return;
    }
    snprintf(out, out_size, " [Program%u]", index);
}

size_t plan_program_inputs(ProgramPlanInput *out, size_t capacity,
                           uint32_t source_id, uint64_t default_title_id,
                           uint32_t version, uint8_t base_kind,
                           uint8_t base_layout, uint8_t extra_layout,
                           bool nup_format, const GameProgramList *programs,
                           uint8_t selected_program_index,
                           uint8_t *chosen_program_out) {
    if (chosen_program_out) *chosen_program_out = PROGRAM_INDEX_AUTO;
    if (!out || !capacity) return 0;

    if (!programs || programs->count <= 1) {
        const uint64_t runtime_id =
            programs && programs->count == 1 && programs->runtime_ids[0]
                ? programs->runtime_ids[0] : default_title_id;
        out[0] = (ProgramPlanInput){
            .title_id = nup_format ? runtime_id : default_title_id,
            .version = version,
            .source_id = source_id,
            .kind = base_kind,
            .layout = base_layout,
            .program_index = programs && programs->count == 1
                ? programs->indices[0] : PROGRAM_INDEX_AUTO,
        };
        if (chosen_program_out) *chosen_program_out = out[0].program_index;
        return 1;
    }

    if (nup_format) {
        /* NUP SPEC §3.1.2 allows one base package per container. Pack the
           chosen program (Switch 2 native program1 by default) with its own
           runtime program ID (e.g. 0400... for Switch 2). */
        int slot = resolve_nup_program_slot(programs, default_title_id,
                                            selected_program_index);
        if (slot < 0) slot = 0;
        const uint8_t chosen = programs->indices[slot];
        const uint64_t runtime_id = programs->runtime_ids[slot];
        uint8_t fallback_index = 0;
        const bool has_fallback = switch2_edition_fallback_program(
            programs, chosen, &fallback_index);
        out[0] = (ProgramPlanInput){
            .title_id = runtime_id ? runtime_id : default_title_id,
            .version = version,
            .source_id = source_id,
            .kind = base_kind,
            .layout = base_layout,
            .program_index = chosen,
            .has_fallback_romfs = has_fallback,
            .fallback_romfs_program_index = fallback_index,
        };
        if (chosen_program_out) *chosen_program_out = chosen;
        return 1;
    }

    size_t written = 0;
    for (int i = 0; i < programs->count && written < capacity; ++i) {
        const uint8_t index = programs->indices[i];
        out[written++] = (ProgramPlanInput){
            .title_id = default_title_id,
            .version = version,
            .source_id = source_id,
            .kind = base_kind,
            .layout = index ? extra_layout : base_layout,
            .program_index = index,
        };
    }
    return written;
}

static uint16_t rd16_le(const uint8_t *p) {
    return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static uint64_t rd64_le(const uint8_t *p) {
    uint64_t v = 0;
    for (int i = 0; i < 8; ++i) v |= (uint64_t)p[i] << (8 * i);
    return v;
}

static void append_unique_u64(uint64_t *out, size_t capacity, size_t *count,
                              uint64_t value) {
    if (!value || *count >= capacity) return;
    for (size_t i = 0; i < *count; ++i)
        if (out[i] == value) return;
    out[(*count)++] = value;
}

size_t nacp_collect_required_aoc_ids(const uint8_t *nacp, size_t nacp_size,
                                     uint64_t *out_ids, size_t capacity) {
    if (!nacp || nacp_size < 0x34d1 || !out_ids || !capacity) return 0;
    const uint64_t aoc_base = rd64_le(nacp + 0x3070);
    if (!aoc_base) return 0;

    size_t count = 0;
    /* RequiredAddOnContentsSetBinaryDescriptor: 32 x u16 at +0x33c0,
       low 11 bits (& 0x7ff) hold the AddOnContent index (1..0x7ff). */
    for (size_t i = 0; i < 32; ++i) {
        const uint16_t entry = rd16_le(nacp + 0x33c0 + i * 2);
        const uint16_t idx = entry & 0x7ffu;
        if (!idx) continue;
        append_unique_u64(out_ids, capacity, &count, aoc_base + idx);
    }

    /* ApplicationControlDataCondition: type[8] at +0x3448, data[8] (16 B each,
       aoc_index u16 at +0x8) at +0x3450, count at +0x34d0. Type 1 is AOC /
       Switch 2 Edition Upgrade Pack ownership. */
    uint8_t acd_count = nacp[0x34d0];
    if (acd_count > 8) acd_count = 8;
    for (uint8_t i = 0; i < acd_count; ++i) {
        if (nacp[0x3448 + i] != 1) continue;
        const uint16_t idx =
            rd16_le(nacp + 0x3450 + (size_t)i * 0x10 + 0x8) & 0x7ffu;
        if (!idx) continue;
        append_unique_u64(out_ids, capacity, &count, aoc_base + idx);
    }

    return count;
}

bool is_exefs_subsdk_name(const char *name) {
    return name && strlen(name) == 7 && memcmp(name, "subsdk", 6) == 0 &&
           name[6] >= '0' && name[6] <= '9';
}

bool is_skippable_plugin_filename(const char *name) {
    if (!name || !name[0]) return true;
    if (!strcmp(name, ".") || !strcmp(name, "..")) return true;
    if (!strncmp(name, "._", 2) || !strcmp(name, ".DS_Store")) return true;
    return false;
}

static uint32_t ps_rd32(const uint8_t *p) {
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
           ((uint32_t)p[3] << 24);
}

static bool ps_mem_contains(const uint8_t *hay, size_t hay_len,
                            const char *needle, size_t needle_len) {
    if (!hay || !needle || !needle_len || needle_len > hay_len) return false;
    for (size_t i = 0; i <= hay_len - needle_len; ++i) {
        if (hay[i] == (uint8_t)needle[0] &&
            memcmp(hay + i, needle, needle_len) == 0)
            return true;
    }
    return false;
}

static bool ps_lz4_decompress_block(const uint8_t *src, size_t src_len,
                                    uint8_t *dst, size_t dst_len) {
    size_t sp = 0, dp = 0;
    while (sp < src_len) {
        uint8_t token = src[sp++];
        size_t lit_len = (size_t)(token >> 4);
        if (lit_len == 15u) {
            uint8_t b;
            do {
                if (sp >= src_len) return false;
                b = src[sp++];
                if (lit_len > dst_len - dp) return false;
                lit_len += b;
            } while (b == 255u);
        }
        if (lit_len > src_len - sp || lit_len > dst_len - dp) return false;
        if (lit_len) {
            memcpy(dst + dp, src + sp, lit_len);
            sp += lit_len;
            dp += lit_len;
        }
        if (sp >= src_len) break;
        if (src_len - sp < 2u) return false;
        size_t match_off = (size_t)src[sp] | ((size_t)src[sp + 1] << 8);
        sp += 2u;
        if (match_off == 0 || match_off > dp) return false;
        size_t match_len = (size_t)(token & 0x0Fu) + 4u;
        if ((token & 0x0Fu) == 15u) {
            uint8_t b;
            do {
                if (sp >= src_len) return false;
                b = src[sp++];
                if (match_len > dst_len - dp) return false;
                match_len += b;
            } while (b == 255u);
        }
        if (match_len > dst_len - dp) return false;
        for (size_t k = 0; k < match_len; ++k)
            dst[dp + k] = dst[dp - match_off + k];
        dp += match_len;
    }
    return dp == dst_len;
}

/* Measured kaiHEN built-in ldr:ro (cmd 0xFDFB) process-registration stub
   injected from memory into ExeFS subsdk slots (1,148 B). */
bool is_kaihen_builtin_subsdk_digest(uint64_t size,
                                     const uint8_t sha256[SUBSDK_HASH_SIZE]) {
    static const uint8_t KAIHEN_LDR_RO_SHA256[SUBSDK_HASH_SIZE] = {
        0x61, 0xa9, 0xfc, 0xba, 0x45, 0xa7, 0x0b, 0x16,
        0x03, 0xcc, 0x68, 0x56, 0x25, 0xb3, 0xfc, 0x0d,
        0xf0, 0x25, 0x12, 0xb5, 0x2a, 0x61, 0x5d, 0x11,
        0xbc, 0xa2, 0xed, 0x07, 0xcd, 0x09, 0x1d, 0x84,
    };
    return sha256 && size == 1148u &&
           memcmp(sha256, KAIHEN_LDR_RO_SHA256, SUBSDK_HASH_SIZE) == 0;
}

/* Structural detector for future/recompiled builds of kaiHEN's built-in
   ldr:ro stub: small NSO0 (<= 16 KiB) referencing "ldr:ro" +
   "_ZN2nn2sm16GetServiceHandle" and issuing private IPC command 0xFDFB. */
bool is_kaihen_builtin_subsdk_nso(const uint8_t *data, size_t size) {
    if (!data || size < 0x100u || size > KAIHEN_BUILTIN_SUBSDK_MAX_SIZE)
        return false;
    if (memcmp(data, "NSO0", 4) != 0) return false;

    uint32_t flags = ps_rd32(data + 0x0C);
    uint32_t t_foff = ps_rd32(data + 0x10);
    uint32_t t_sz = ps_rd32(data + 0x18);
    uint32_t r_foff = ps_rd32(data + 0x20);
    uint32_t r_sz = ps_rd32(data + 0x28);
    uint32_t t_csz = ps_rd32(data + 0x60);
    uint32_t r_csz = ps_rd32(data + 0x64);

    if (!t_sz || !r_sz || t_sz > KAIHEN_BUILTIN_SUBSDK_MAX_SIZE ||
        r_sz > KAIHEN_BUILTIN_SUBSDK_MAX_SIZE)
        return false;

    uint8_t *scratch = malloc((size_t)t_sz + (size_t)r_sz);
    if (!scratch) return false;
    uint8_t *text = scratch;
    uint8_t *ro = scratch + t_sz;

    bool ok = true;
    if (flags & 1u) {
        if (t_foff > size || t_csz > size - t_foff ||
            !ps_lz4_decompress_block(data + t_foff, t_csz, text, t_sz))
            ok = false;
    } else {
        if (t_foff > size || t_sz > size - t_foff)
            ok = false;
        else
            memcpy(text, data + t_foff, t_sz);
    }
    if (ok) {
        if (flags & 2u) {
            if (r_foff > size || r_csz > size - r_foff ||
                !ps_lz4_decompress_block(data + r_foff, r_csz, ro, r_sz))
                ok = false;
        } else {
            if (r_foff > size || r_sz > size - r_foff)
                ok = false;
            else
                memcpy(ro, data + r_foff, r_sz);
        }
    }

    bool match = false;
    if (ok && ps_mem_contains(ro, r_sz, "ldr:ro", 6) &&
        ps_mem_contains(ro, r_sz, "_ZN2nn2sm16GetServiceHandle", 27)) {
        for (size_t off = 0; off + 4u <= (size_t)t_sz; off += 4u) {
            uint32_t insn = ps_rd32(text + off);
            if ((insn & 0x7FFFFFE0u) == 0x529FBF60u || insn == 0x0000FDFBu) {
                match = true;
                break;
            }
        }
    }
    free(scratch);
    return match;
}

bool kaihen_subsdk_set_contains(const KaihenSubsdkSet *set, uint64_t size,
                                const uint8_t sha256[SUBSDK_HASH_SIZE]) {
    if (!set || !size || !sha256) return false;
    for (size_t i = 0; i < set->count; ++i) {
        if (set->entries[i].size == size &&
            memcmp(set->entries[i].sha256, sha256, SUBSDK_HASH_SIZE) == 0)
            return true;
    }
    return false;
}

void kaihen_subsdk_set_add(KaihenSubsdkSet *set, uint64_t size,
                           const uint8_t sha256[SUBSDK_HASH_SIZE]) {
    if (!set || !size || !sha256 || set->count >= MAX_KAIHEN_SUBSDKS) return;
    if (kaihen_subsdk_set_contains(set, size, sha256)) return;
    set->entries[set->count].size = size;
    memcpy(set->entries[set->count].sha256, sha256, SUBSDK_HASH_SIZE);
    ++set->count;
}

void filter_exefs_subsdks(const ExefsSubsdkEntry *entries, size_t count,
                          const KaihenSubsdkSet *plugins,
                          ExefsSubsdkDecision *decisions) {
    if (!entries || !decisions || !count) return;
    for (size_t i = 0; i < count; ++i) {
        decisions[i].action = EXEFS_SUBSDK_KEEP;
        decisions[i].output_name[0] = 0;
    }

    SubsdkDigest kept[10] = {0};
    size_t kept_count = 0;
    size_t kept_digest_count = 0;
    for (char digit = '0'; digit <= '9'; ++digit) {
        for (size_t i = 0; i < count; ++i) {
            if (!is_exefs_subsdk_name(entries[i].name) ||
                entries[i].name[6] != digit)
                continue;
            if (entries[i].is_kaihen_builtin ||
                (entries[i].has_digest &&
                 is_kaihen_builtin_subsdk_digest(entries[i].size,
                                                 entries[i].sha256))) {
                decisions[i].action = EXEFS_SUBSDK_SKIP_KAIHEN_BUILTIN;
                continue;
            }
            if (entries[i].has_digest) {
                if (kaihen_subsdk_set_contains(plugins, entries[i].size,
                                               entries[i].sha256)) {
                    decisions[i].action = EXEFS_SUBSDK_SKIP_KAIHEN;
                    continue;
                }
                bool duplicate = false;
                for (size_t k = 0; k < kept_digest_count && k < 10; ++k) {
                    if (kept[k].size == entries[i].size &&
                        memcmp(kept[k].sha256, entries[i].sha256,
                               SUBSDK_HASH_SIZE) == 0) {
                        duplicate = true;
                        break;
                    }
                }
                if (duplicate) {
                    decisions[i].action = EXEFS_SUBSDK_SKIP_DUPLICATE;
                    continue;
                }
                if (kept_digest_count < 10) {
                    kept[kept_digest_count].size = entries[i].size;
                    memcpy(kept[kept_digest_count].sha256, entries[i].sha256,
                           SUBSDK_HASH_SIZE);
                    ++kept_digest_count;
                }
            }
            if (kept_count >= 10) {
                decisions[i].action = EXEFS_SUBSDK_SKIP_DUPLICATE;
                continue;
            }
            decisions[i].action = EXEFS_SUBSDK_KEEP;
            snprintf(decisions[i].output_name,
                     sizeof(decisions[i].output_name), "subsdk%zu",
                     kept_count);
            ++kept_count;
        }
    }
}

bool npdm_parse_program_id(const uint8_t *data, size_t size,
                           uint64_t *out_program_id,
                           char *out_name, size_t out_name_size) {
    if (out_program_id) *out_program_id = 0;
    if (out_name && out_name_size) out_name[0] = 0;
    if (!data || size < 0x80u || memcmp(data, "META", 4) != 0) return false;

    const uint32_t aci0_off = ps_rd32(data + 0x70);
    const uint32_t aci0_size = ps_rd32(data + 0x74);
    if (aci0_size < 0x20u || aci0_off > size || aci0_size > size - aci0_off)
        return false;
    if (memcmp(data + aci0_off, "ACI0", 4) != 0) return false;

    if (out_program_id) *out_program_id = rd64_le(data + aci0_off + 0x10);
    if (out_name && out_name_size) {
        size_t at = 0;
        for (size_t i = 0; i < 16 && at + 1 < out_name_size; ++i) {
            uint8_t c = data[0x20 + i];
            if (!c) break;
            out_name[at++] = (c >= 0x20 && c < 0x7f) ? (char)c : '?';
        }
        out_name[at] = 0;
    }
    return true;
}
