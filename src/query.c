#include "arena.h"
#include "extract.h"
#include "format.h"
#include "hash.h"
#include "index.h"

#include <ctype.h>
#include <fcntl.h>
#include <math.h>
#include <regex.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

const char *th_sym_kind_name(uint8_t kind) {
    switch (kind) {
        case TH_SYM_FUNCTION:  return "function";
        case TH_SYM_METHOD:    return "method";
        case TH_SYM_STRUCT:    return "struct";
        case TH_SYM_CLASS:     return "class";
        case TH_SYM_INTERFACE: return "interface";
        case TH_SYM_TRAIT:     return "trait";
        case TH_SYM_ENUM:      return "enum";
        case TH_SYM_TYPE:      return "type";
        case TH_SYM_CONST:     return "const";
        case TH_SYM_MODULE:    return "module";
        default:               return "symbol";
    }
}

const char *th_lang_name(uint8_t lang) {
    switch (lang) {
        case TH_LANG_C:        return "c/c++";
        case TH_LANG_PYTHON:   return "python";
        case TH_LANG_JS_TS:    return "js/ts";
        case TH_LANG_RUST:     return "rust";
        case TH_LANG_GO:       return "go";
        case TH_LANG_ZIG:      return "zig";
        case TH_LANG_MARKDOWN: return "markdown";
        case TH_LANG_CONFIG:   return "config";
        default:               return "unknown";
    }
}

/* ---------- Overlay & Path Resolution Helpers ---------- */

static inline bool is_tombstoned(const ThIndex *idx, uint32_t base_fid) {
    if (base_fid >= idx->overlay.tombstone_cap) return false;
    return (idx->overlay.tombstones[base_fid >> 3] & (1u << (base_fid & 7u))) != 0;
}

static uint32_t total_file_slots(const ThIndex *idx) {
    return idx->hdr->file_count + idx->overlay.entry_count;
}

static const char *slot_path(const ThIndex *idx, uint32_t slot, uint8_t *out_flags,
                             uint32_t *out_node_id, uint32_t *out_token_len) {
    if (slot < idx->hdr->file_count) {
        if (is_tombstoned(idx, slot)) return NULL;
        const ThFileMeta *fm = &idx->files[slot];
        if (out_flags) *out_flags = fm->flags;
        if (out_node_id) *out_node_id = fm->node_id;
        if (out_token_len) *out_token_len = fm->token_len;
        return idx->strtab + fm->path_off;
    }
    uint32_t oi = slot - idx->hdr->file_count;
    if (oi >= idx->overlay.entry_count) return NULL;
    const ThOverlayFile *oe = &idx->overlay.entries[oi];
    if (out_flags) *out_flags = oe->flags;
    if (out_node_id) *out_node_id = UINT32_MAX;
    if (out_token_len) *out_token_len = oe->token_len;
    return oe->rel_path;
}

static uint32_t find_slot_by_path(const ThIndex *idx, const char *path) {
    if (!path) return UINT32_MAX;
    for (uint32_t i = 0; i < idx->overlay.entry_count; i++) {
        if (strcmp(idx->overlay.entries[i].rel_path, path) == 0) {
            return idx->hdr->file_count + i;
        }
    }
    uint32_t f = th_index_find_base_file(idx, path);
    if (f != UINT32_MAX && !is_tombstoned(idx, f)) return f;
    return UINT32_MAX;
}

static uint32_t find_subtree_node(const ThIndex *idx, const char *subtree) {
    if (!subtree || subtree[0] == '\0' || strcmp(subtree, ".") == 0) return 0;
    size_t sl = strlen(subtree);
    while (sl > 0 && subtree[sl - 1] == '/') sl--;
    return th_index_find_node(idx, subtree, sl);
}

static bool path_has_dir_prefix(const char *path, const char *prefix) {
    if (!prefix || prefix[0] == '\0' || strcmp(prefix, ".") == 0) return true;
    size_t pl = strlen(prefix);
    while (pl > 0 && prefix[pl - 1] == '/') pl--;
    if (strncmp(path, prefix, pl) != 0) return false;
    return path[pl] == '\0' || path[pl] == '/';
}

static uint32_t tree_distance_nodes(const ThIndex *idx, uint32_t na, uint32_t nb) {
    if (na == UINT32_MAX || nb == UINT32_MAX ||
        na >= idx->hdr->node_count || nb >= idx->hdr->node_count) {
        return 100u;
    }
    uint32_t a = na, b = nb;
    uint16_t da = idx->nodes[a].depth;
    uint16_t db = idx->nodes[b].depth;
    uint32_t dist = 0;
    while (da > db && a != UINT32_MAX) {
        a = idx->nodes[a].parent_id;
        da--;
        dist++;
    }
    while (db > da && b != UINT32_MAX) {
        b = idx->nodes[b].parent_id;
        db--;
        dist++;
    }
    while (a != b && a != UINT32_MAX && b != UINT32_MAX) {
        a = idx->nodes[a].parent_id;
        b = idx->nodes[b].parent_id;
        dist += 2;
    }
    return dist;
}

/* ---------- Personalized PageRank (Sparse Active-Set PPR) ---------- */

static inline void ppr_ensure_node(const ThIndex *idx, uint32_t v,
                                   double *hub_damp, double *inv_total_w) {
    if (hub_damp[v] != 0.0) return;
    uint32_t in_deg = idx->rev_row_ptr[v + 1] - idx->rev_row_ptr[v];
    hub_damp[v] = 1.0 / log(2.0 + (double)in_deg);

    double tw = 0.0;
    for (uint32_t e = idx->fwd_row_ptr[v]; e < idx->fwd_row_ptr[v + 1]; e++) tw += idx->fwd_weights[e];
    for (uint32_t e = idx->rev_row_ptr[v]; e < idx->rev_row_ptr[v + 1]; e++) tw += 0.7 * idx->rev_weights[e];
    inv_total_w[v] = (tw > 0.0) ? (1.0 / tw) : 0.0;
}

static double *compute_ppr(const ThIndex *idx, uint32_t anchor_slot, Arena *arena,
                           uint32_t **out_nodes, uint32_t *out_cnt) {
    uint32_t fc = idx->hdr->file_count;
    if (out_nodes) *out_nodes = NULL;
    if (out_cnt) *out_cnt = 0;
    if (fc == 0 || anchor_slot >= fc) return NULL;

    double *rank = (double *)arena_calloc(arena, fc, sizeof(double));
    double *next = (double *)arena_calloc(arena, fc, sizeof(double));
    double *hub_damp = (double *)arena_calloc(arena, fc, sizeof(double));
    double *inv_total_w = (double *)arena_calloc(arena, fc, sizeof(double));
    uint32_t *active = (uint32_t *)arena_alloc(arena, fc * sizeof(uint32_t));
    uint32_t *next_active = (uint32_t *)arena_alloc(arena, fc * sizeof(uint32_t));
    uint8_t *in_next = (uint8_t *)arena_calloc(arena, fc, 1);

    rank[anchor_slot] = 1.0;
    active[0] = anchor_slot;
    uint32_t active_cnt = 1;

    const double alpha = 0.15;
    for (int iter = 0; iter < 12; iter++) {
        uint32_t next_cnt = 0;
        next[anchor_slot] += alpha;
        in_next[anchor_slot] = 1;
        next_active[next_cnt++] = anchor_slot;

        for (uint32_t ai = 0; ai < active_cnt; ai++) {
            uint32_t u = active[ai];
            double r = rank[u];
            rank[u] = 0.0;
            if (r < 1e-7) continue;

            ppr_ensure_node(idx, u, hub_damp, inv_total_w);
            double inv_tw = inv_total_w[u];
            if (inv_tw <= 0.0) {
                next[anchor_slot] += (1.0 - alpha) * r;
                continue;
            }

            double scale = (1.0 - alpha) * r * inv_tw;
            uint32_t f_start = idx->fwd_row_ptr[u];
            uint32_t f_end   = idx->fwd_row_ptr[u + 1];
            for (uint32_t e = f_start; e < f_end; e++) {
                uint32_t v = idx->fwd_targets[e];
                ppr_ensure_node(idx, v, hub_damp, inv_total_w);
                next[v] += scale * (double)idx->fwd_weights[e] * hub_damp[v];
                if (!in_next[v]) {
                    in_next[v] = 1;
                    next_active[next_cnt++] = v;
                }
            }
            uint32_t r_start = idx->rev_row_ptr[u];
            uint32_t r_end   = idx->rev_row_ptr[u + 1];
            for (uint32_t e = r_start; e < r_end; e++) {
                uint32_t v = idx->rev_targets[e];
                ppr_ensure_node(idx, v, hub_damp, inv_total_w);
                next[v] += scale * (0.7 * (double)idx->rev_weights[e]) * hub_damp[v];
                if (!in_next[v]) {
                    in_next[v] = 1;
                    next_active[next_cnt++] = v;
                }
            }
        }

        for (uint32_t ni = 0; ni < next_cnt; ni++) {
            uint32_t v = next_active[ni];
            rank[v] = next[v];
            next[v] = 0.0;
            in_next[v] = 0;
        }
        uint32_t *tmp_ptr = active;
        active = next_active;
        next_active = tmp_ptr;
        active_cnt = next_cnt;
    }

    if (out_nodes) *out_nodes = active;
    if (out_cnt) *out_cnt = active_cnt;
    return rank;
}

static bool ascii_icontains(const char *hay, const char *needle) {
    if (!hay || !needle) return false;
    size_t nl = strlen(needle);
    if (nl == 0) return true;
    for (size_t i = 0; hay[i]; i++) {
        size_t j = 0;
        while (j < nl && hay[i + j]) {
            unsigned char ca = (unsigned char)hay[i + j];
            unsigned char cb = (unsigned char)needle[j];
            if (ca >= 'A' && ca <= 'Z') ca += 'a' - 'A';
            if (cb >= 'A' && cb <= 'Z') cb += 'a' - 'A';
            if (ca != cb) break;
            j++;
        }
        if (j == nl) return true;
    }
    return false;
}

/* ---------- Source Reading & Span Helpers ---------- */

static uint8_t *read_workspace_file(const ThIndex *idx, const char *rel_path,
                                    Arena *arena, size_t *out_len) {
    char full[4096];
    snprintf(full, sizeof(full), "%s/%s", idx->root_dir, rel_path);
    int fd = open(full, O_RDONLY);
    if (fd < 0) return NULL;
    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < 0 || st.st_size > 2 * 1024 * 1024) {
        close(fd);
        return NULL;
    }
    size_t len = (size_t)st.st_size;
    uint8_t *buf = (uint8_t *)arena_alloc(arena, len + 1);
    size_t off = 0;
    while (off < len) {
        ssize_t r = read(fd, buf + off, len - off);
        if (r <= 0) break;
        off += (size_t)r;
    }
    close(fd);
    buf[off] = '\0';
    *out_len = off;
    return buf;
}

static void byte_to_line_col(const uint8_t *buf, size_t len, size_t pos,
                             uint32_t *out_line, uint32_t *out_col) {
    if (pos > len) pos = len;
    uint32_t line = 1, col = 1;
    for (size_t i = 0; i < pos; i++) {
        if (buf[i] == '\n') { line++; col = 1; }
        else col++;
    }
    *out_line = line;
    *out_col = col;
}

static void line_range_to_bytes(const uint8_t *buf, size_t len,
                                uint32_t start_line, uint32_t end_line,
                                size_t *out_start, size_t *out_end) {
    if (start_line < 1) start_line = 1;
    if (end_line < start_line) end_line = start_line;
    uint32_t cur = 1;
    size_t bs = 0, be = len;
    bool found_s = (start_line == 1);
    for (size_t i = 0; i < len; i++) {
        if (cur == start_line && !found_s) { bs = i; found_s = true; }
        if (buf[i] == '\n') {
            if (cur == end_line) { be = i + 1; break; }
            cur++;
            if (cur == start_line && !found_s) { bs = i + 1; found_s = true; }
        }
    }
    if (!found_s) bs = len;
    *out_start = bs;
    *out_end = be;
}

static const char *find_enclosing_sym_slot(const ThIndex *idx, uint32_t slot,
                                           uint32_t byte_off, Arena *arena) {
    if (slot < idx->hdr->file_count) {
        uint32_t nid = idx->files[slot].node_id;
        uint32_t fs = idx->nodes[nid].first_sym;
        uint32_t sc = idx->nodes[nid].sym_count;
        const ThSymbolOutline *best = NULL;
        for (uint32_t i = 0; i < sc; i++) {
            const ThSymbolOutline *s = &idx->symbols[fs + i];
            if (byte_off >= s->body_start && byte_off <= s->body_end) {
                if (!best || (s->body_end - s->body_start) <= (best->body_end - best->body_start)) {
                    best = s;
                }
            }
        }
        return best ? (idx->strtab + best->name_off) : NULL;
    }
    uint32_t oi = slot - idx->hdr->file_count;
    if (oi < idx->overlay.entry_count) {
        const ThOverlayFile *oe = &idx->overlay.entries[oi];
        const ThParsedSymbol *best = NULL;
        for (uint32_t i = 0; i < oe->sym_count; i++) {
            const ThParsedSymbol *s = &oe->symbols[i];
            if (byte_off >= s->body_start && byte_off <= s->body_end) {
                if (!best || (s->body_end - s->body_start) <= (best->body_end - best->body_start)) {
                    best = s;
                }
            }
        }
        return best ? arena_strndup(arena, best->name, strlen(best->name)) : NULL;
    }
    return NULL;
}

/* ---------- Binary Search & Varint Decoding ---------- */

static int32_t find_bm25_term(const ThIndex *idx, const char *term) {
    int32_t lo = 0, hi = (int32_t)idx->hdr->bm25_term_count - 1;
    while (lo <= hi) {
        int32_t mid = lo + (hi - lo) / 2;
        const char *mterm = idx->strtab + idx->bm25_terms[mid].term_off;
        int c = strcmp(term, mterm);
        if (c == 0) return mid;
        if (c < 0) hi = mid - 1;
        else lo = mid + 1;
    }
    return -1;
}

static int32_t find_trigram_entry(const ThIndex *idx, uint32_t tri) {
    int32_t lo = 0, hi = (int32_t)idx->hdr->trigram_count - 1;
    while (lo <= hi) {
        int32_t mid = lo + (hi - lo) / 2;
        uint32_t mt = idx->trigrams[mid].trigram;
        if (tri == mt) return mid;
        if (tri < mt) hi = mid - 1;
        else lo = mid + 1;
    }
    return -1;
}

static uint32_t read_varint(const uint8_t **p, const uint8_t *end) {
    uint32_t res = 0, shift = 0;
    while (*p < end) {
        uint8_t b = *(*p)++;
        res |= (uint32_t)(b & 0x7Fu) << shift;
        if ((b & 0x80u) == 0) break;
        shift += 7;
    }
    return res;
}

static bool overlay_has_trigram(const ThOverlayFile *oe, uint32_t tri) {
    int32_t lo = 0, hi = (int32_t)oe->trigram_count - 1;
    while (lo <= hi) {
        int32_t mid = lo + (hi - lo) / 2;
        uint32_t mt = oe->trigrams[mid];
        if (tri == mt) return true;
        if (tri < mt) hi = mid - 1;
        else lo = mid + 1;
    }
    return false;
}

/* ---------- context.locate & ranking helpers ---------- */

static bool ascii_ieq(const char *a, const char *b) {
    if (!a || !b) return false;
    while (*a && *b) {
        unsigned char ca = (unsigned char)*a++;
        unsigned char cb = (unsigned char)*b++;
        if (ca >= 'A' && ca <= 'Z') ca += 'a' - 'A';
        if (cb >= 'A' && cb <= 'Z') cb += 'a' - 'A';
        if (ca != cb) return false;
    }
    return *a == '\0' && *b == '\0';
}

static bool glob_match_ci(const char *pat, const char *str) {
    if (!pat || !pat[0]) return true;
    /* If pattern has no glob wildcards, perform substring match */
    if (!strchr(pat, '*') && !strchr(pat, '?')) return ascii_icontains(str, pat);
    const char *p = pat, *s = str, *star = NULL, *ss = NULL;
    while (*s) {
        unsigned char cp = (unsigned char)*p, cs = (unsigned char)*s;
        if (cp >= 'A' && cp <= 'Z') cp += 'a' - 'A';
        if (cs >= 'A' && cs <= 'Z') cs += 'a' - 'A';
        if (*p == '?' || cp == cs) {
            p++; s++;
        } else if (*p == '*') {
            star = p++;
            ss = s;
        } else if (star) {
            p = star + 1;
            s = ++ss;
        } else {
            return false;
        }
    }
    while (*p == '*') p++;
    return *p == '\0';
}

static uint8_t slot_lang_id(const ThIndex *idx, uint32_t slot) {
    if (slot < idx->hdr->file_count) return idx->files[slot].lang_id;
    uint32_t oi = slot - idx->hdr->file_count;
    return (oi < idx->overlay.entry_count) ? idx->overlay.entries[oi].lang_id : TH_LANG_UNKNOWN;
}

static bool path_has_ext_ci(const char *path, const char *ext) {
    if (!ext || !ext[0]) return true;
    const char *dot = strrchr(path, '.');
    if (!dot || !dot[1]) return false;
    if (ext[0] == '.') ext++;
    return ascii_ieq(dot + 1, ext);
}

static bool lang_matches_hint(uint8_t lang_id, const char *hint) {
    if (!hint || !hint[0]) return true;
    if (ascii_ieq(hint, "c") || ascii_ieq(hint, "cpp") || ascii_ieq(hint, "c++")) return lang_id == TH_LANG_C;
    if (ascii_ieq(hint, "py") || ascii_ieq(hint, "python")) return lang_id == TH_LANG_PYTHON;
    if (ascii_ieq(hint, "ts") || ascii_ieq(hint, "js") || ascii_ieq(hint, "tsx") || ascii_ieq(hint, "jsx"))
        return lang_id == TH_LANG_JS_TS;
    if (ascii_ieq(hint, "rs") || ascii_ieq(hint, "rust")) return lang_id == TH_LANG_RUST;
    if (ascii_ieq(hint, "go") || ascii_ieq(hint, "golang")) return lang_id == TH_LANG_GO;
    if (ascii_ieq(hint, "zig")) return lang_id == TH_LANG_ZIG;
    return true;
}

static bool is_noncode_doc(uint8_t lang_id, const char *path) {
    if (lang_id == TH_LANG_MARKDOWN || lang_id == TH_LANG_UNKNOWN) return true;
    if (path_has_dir_prefix(path, "Doc") || path_has_dir_prefix(path, "docs") ||
        path_has_dir_prefix(path, "doc") || path_has_dir_prefix(path, "Misc")) {
        return true;
    }
    const char *base = strrchr(path, '/');
    base = base ? base + 1 : path;
    return ascii_icontains(base, "README");
}

static void parse_locate_hints(const char *query, Arena *arena,
                               const char **out_clean_query,
                               char ***out_raw_terms, uint32_t *out_raw_cnt,
                               const char **out_ext, const char **out_dir,
                               const char **out_lang, bool *out_wants_doc) {
    *out_clean_query = query ? query : "";
    *out_raw_terms = NULL;
    *out_raw_cnt = 0;
    *out_ext = NULL;
    *out_dir = NULL;
    *out_lang = NULL;
    *out_wants_doc = false;
    if (!query || !query[0]) return;

    size_t qlen = strlen(query);
    char *buf = (char *)arena_alloc(arena, qlen + 1);
    size_t bpos = 0;
    uint32_t cap = 16, rcnt = 0;
    char **rterms = (char **)arena_alloc(arena, cap * sizeof(char *));

    const char *p = query;
    while (*p) {
        while (*p && isspace((unsigned char)*p)) p++;
        if (!*p) break;
        const char *s = p;
        while (*p && !isspace((unsigned char)*p)) p++;
        size_t tlen = (size_t)(p - s);

        if (tlen > 4 && strncmp(s, "ext:", 4) == 0) {
            *out_ext = arena_strndup(arena, s + 4, tlen - 4);
            continue;
        }
        if (tlen > 4 && strncmp(s, "dir:", 4) == 0) {
            *out_dir = arena_strndup(arena, s + 4, tlen - 4);
            continue;
        }
        if (tlen > 5 && strncmp(s, "lang:", 5) == 0) {
            *out_lang = arena_strndup(arena, s + 5, tlen - 5);
            continue;
        }

        if (bpos > 0) buf[bpos++] = ' ';
        memcpy(buf + bpos, s, tlen);
        bpos += tlen;

        /* Trim surrounding punctuation (keep '_' for C/Python identifiers) */
        size_t rs = 0, re = tlen;
        while (rs < re && !isalnum((unsigned char)s[rs]) && s[rs] != '_') rs++;
        while (re > rs && !isalnum((unsigned char)s[re - 1]) && s[re - 1] != '_') re--;
        if (re > rs) {
            char *rt = arena_strndup(arena, s + rs, re - rs);
            if (ascii_ieq(rt, "doc") || ascii_ieq(rt, "docs") || ascii_ieq(rt, "readme") ||
                ascii_ieq(rt, "rst") || ascii_ieq(rt, "md") || ascii_ieq(rt, "markdown")) {
                *out_wants_doc = true;
            }
            if (rcnt == cap) {
                uint32_t nc = cap * 2;
                char **nr = (char **)arena_alloc(arena, nc * sizeof(char *));
                memcpy(nr, rterms, rcnt * sizeof(char *));
                rterms = nr;
                cap = nc;
            }
            rterms[rcnt++] = rt;
        }
    }
    buf[bpos] = '\0';
    *out_clean_query = buf;
    *out_raw_terms = rterms;
    *out_raw_cnt = rcnt;
}

static bool is_ident_like_token(const char *t) {
    if (!t || !t[0]) return false;
    bool has_lower = false, has_camel = false, has_digit = false;
    size_t upper_cnt = 0, len = 0;
    for (const char *p = t; *p; p++) {
        unsigned char c = (unsigned char)*p;
        len++;
        if (c == '_') return true;
        if (c >= '0' && c <= '9') has_digit = true;
        else if (c >= 'a' && c <= 'z') has_lower = true;
        else if (c >= 'A' && c <= 'Z') {
            upper_cnt++;
            if (has_lower) has_camel = true;
        }
    }
    return has_camel || (has_digit && len >= 3) || (upper_cnt >= 2 && has_lower);
}

static int score_symbol_match(const char *sname,
                              char **raw_terms, uint32_t raw_cnt,
                              char **qterms, uint32_t qcount,
                              int *out_exact_level) {
    int best = 0;
    int exact = 0;
    for (uint32_t ri = 0; ri < raw_cnt; ri++) {
        const char *rt = raw_terms[ri];
        if (strcmp(sname, rt) == 0) {
            if (1000 > best) best = 1000;
            if (2 > exact) exact = 2;
        } else if (ascii_ieq(sname, rt)) {
            if (900 > best) best = 900;
            if (1 > exact) exact = 1;
        } else if (strlen(rt) >= 3 && ascii_icontains(sname, rt)) {
            if (200 > best) best = 200;
        }
    }
    int sub_m = 0;
    for (uint32_t qi = 0; qi < qcount; qi++) {
        if (ascii_icontains(sname, qterms[qi])) sub_m++;
    }
    int sub_sc = sub_m * 10;
    if (best > 0) sub_sc += best;
    if (out_exact_level) *out_exact_level = exact;
    return sub_sc;
}

typedef struct {
    uint32_t slot;
    double   score;
    double   bm25_s;
    double   ppr_s;
    double   tree_s;
    uint32_t tree_dist;
    bool     direct_callee;
    bool     direct_caller;
    bool     exact_sym;
} RankedSlot;

static int cmp_ranked_slot(const void *a, const void *b) {
    const RankedSlot *ra = (const RankedSlot *)a;
    const RankedSlot *rb = (const RankedSlot *)b;
    if (rb->score > ra->score) return 1;
    if (rb->score < ra->score) return -1;
    return 0;
}

static bool is_direct_edge(const ThIndex *idx, uint32_t src, uint32_t dst, bool forward) {
    uint32_t fc = idx->hdr->file_count;
    if (forward) {
        if (src < fc && dst < fc) {
            for (uint32_t e = idx->fwd_row_ptr[src]; e < idx->fwd_row_ptr[src + 1]; e++) {
                if (idx->fwd_targets[e] == dst) return true;
            }
        } else if (src >= fc) {
            uint32_t oi = src - fc;
            if (oi < idx->overlay.entry_count) {
                const ThOverlayFile *oe = &idx->overlay.entries[oi];
                for (uint32_t e = 0; e < oe->out_edge_count; e++) {
                    if (oe->out_edges[e] == dst) return true;
                }
            }
        }
        return false;
    }
    if (src < fc && dst < fc) {
        for (uint32_t e = idx->rev_row_ptr[src]; e < idx->rev_row_ptr[src + 1]; e++) {
            if (idx->rev_targets[e] == dst) return true;
        }
    }
    if (dst >= fc) {
        uint32_t oi = dst - fc;
        if (oi < idx->overlay.entry_count) {
            const ThOverlayFile *oe = &idx->overlay.entries[oi];
            for (uint32_t e = 0; e < oe->out_edge_count; e++) {
                if (oe->out_edges[e] == src) return true;
            }
        }
    }
    return false;
}

static int th_query_locate_unlocked(const ThIndex *idx, const ThLocateReq *req, Arena *arena, ThLocateResp *resp) {
    memset(resp, 0, sizeof(*resp));
    uint32_t n_slots = total_file_slots(idx);
    if (n_slots == 0) return 0;

    uint32_t k = req->k ? req->k : 10;
    uint32_t anchor_slot = find_slot_by_path(idx, req->anchor.path);
    uint32_t anchor_node = UINT32_MAX;
    uint8_t anchor_flags = 0;
    uint8_t anchor_lang = TH_LANG_UNKNOWN;
    bool anchor_is_doc = false;
    if (anchor_slot != UINT32_MAX) {
        const char *ap = slot_path(idx, anchor_slot, &anchor_flags, &anchor_node, NULL);
        anchor_lang = slot_lang_id(idx, anchor_slot);
        if (ap) anchor_is_doc = is_noncode_doc(anchor_lang, ap);
    }

    const char *clean_query = NULL;
    char **raw_terms = NULL;
    uint32_t raw_cnt = 0;
    const char *hint_ext = NULL;
    const char *hint_dir = NULL;
    const char *hint_lang = NULL;
    bool wants_doc = anchor_is_doc;
    parse_locate_hints(req->query, arena, &clean_query, &raw_terms, &raw_cnt,
                       &hint_ext, &hint_dir, &hint_lang, &wants_doc);

    const char *eff_subtree = (req->subtree && req->subtree[0]) ? req->subtree : hint_dir;
    uint32_t sub_node = UINT32_MAX;
    uint32_t sub_tin = 0, sub_tout = UINT32_MAX;
    if (eff_subtree && eff_subtree[0]) {
        sub_node = find_subtree_node(idx, eff_subtree);
        if (sub_node != UINT32_MAX) {
            sub_tin = idx->nodes[sub_node].t_in;
            sub_tout = idx->nodes[sub_node].t_out;
        }
    }

    /* 1. Compute average doc length in O(1) + overlay size */
    uint64_t total_tl = idx->base_token_len_sum;
    uint32_t live_files = idx->hdr->file_count;
    for (uint32_t oi = 0; oi < idx->overlay.entry_count; oi++) {
        total_tl += idx->overlay.entries[oi].token_len;
        live_files++;
    }
    double avg_dl = live_files ? ((double)total_tl / (double)live_files) : 100.0;
    if (avg_dl < 1.0) avg_dl = 1.0;

    double *bm25_scores = (double *)arena_calloc(arena, n_slots, sizeof(double));
    uint32_t *cand_slots = (uint32_t *)arena_alloc(arena, n_slots * sizeof(uint32_t));
    uint8_t *cand_seen = (uint8_t *)arena_calloc(arena, n_slots, 1);
    uint32_t cand_slot_cnt = 0;

    char **qterms = NULL;
    uint32_t qcount = th_tokenize_query(clean_query, arena, &qterms);
    const double k1 = 1.2, b_param = 0.75;

    for (uint32_t qi = 0; qi < qcount; qi++) {
        const char *qt = qterms[qi];
        int32_t tidx = find_bm25_term(idx, qt);
        if (tidx >= 0) {
            const ThBm25TermEntry *te = &idx->bm25_terms[tidx];
            double idf = log(1.0 + ((double)live_files - (double)te->doc_freq + 0.5) /
                                   ((double)te->doc_freq + 0.5));
            const ThBm25Posting *posts = idx->bm25_postings + te->posting_off;
            for (uint32_t p = 0; p < te->doc_freq; p++) {
                uint32_t fid = posts[p].file_id;
                if (is_tombstoned(idx, fid)) continue;
                double dl = (double)idx->files[fid].token_len;
                double tf = (double)posts[p].tf;
                double num = tf * (k1 + 1.0);
                double den = tf + k1 * (1.0 - b_param + b_param * (dl / avg_dl));
                bm25_scores[fid] += idf * (num / den);
                if (!cand_seen[fid]) {
                    cand_seen[fid] = 1;
                    cand_slots[cand_slot_cnt++] = fid;
                }
            }
        }
        /* Also check overlay entries */
        for (uint32_t oi = 0; oi < idx->overlay.entry_count; oi++) {
            const ThOverlayFile *oe = &idx->overlay.entries[oi];
            for (uint32_t ti = 0; ti < oe->term_count; ti++) {
                if (strcmp(oe->terms[ti], qt) == 0) {
                    uint32_t oslot = idx->hdr->file_count + oi;
                    double idf = log(1.0 + (double)live_files / 2.0);
                    double dl = (double)oe->token_len;
                    double tf = (double)oe->term_tfs[ti];
                    double num = tf * (k1 + 1.0);
                    double den = tf + k1 * (1.0 - b_param + b_param * (dl / avg_dl));
                    bm25_scores[oslot] += idf * (num / den);
                    if (!cand_seen[oslot]) {
                        cand_seen[oslot] = 1;
                        cand_slots[cand_slot_cnt++] = oslot;
                    }
                    break;
                }
            }
        }
    }

    /* 2. Anchor sparse PPR + direct/sibling structural candidates */
    uint32_t *ppr_nodes = NULL;
    uint32_t ppr_cnt = 0;
    double *ppr = (anchor_slot != UINT32_MAX)
                      ? compute_ppr(idx, anchor_slot, arena, &ppr_nodes, &ppr_cnt)
                      : NULL;
    if (ppr && anchor_slot < idx->hdr->file_count) ppr[anchor_slot] = 0.0;
    for (uint32_t pi = 0; pi < ppr_cnt; pi++) {
        uint32_t f = ppr_nodes[pi];
        if (f != anchor_slot && !is_tombstoned(idx, f) && !cand_seen[f]) {
            cand_seen[f] = 1;
            cand_slots[cand_slot_cnt++] = f;
        }
    }
    if (anchor_slot != UINT32_MAX && anchor_slot >= idx->hdr->file_count) {
        uint32_t oi = anchor_slot - idx->hdr->file_count;
        if (oi < idx->overlay.entry_count) {
            const ThOverlayFile *oe = &idx->overlay.entries[oi];
            for (uint32_t e = 0; e < oe->out_edge_count; e++) {
                uint32_t v = oe->out_edges[e];
                if (v < n_slots && !cand_seen[v]) {
                    cand_seen[v] = 1;
                    cand_slots[cand_slot_cnt++] = v;
                }
            }
        }
    }
    if (anchor_node != UINT32_MAX) {
        uint32_t parent_dir = idx->nodes[anchor_node].parent_id;
        if (parent_dir != UINT32_MAX) {
            uint32_t tin = idx->nodes[parent_dir].t_in;
            uint32_t tout = idx->nodes[parent_dir].t_out;
            uint32_t sib_cap = 32, sib_n = 0;
            for (uint32_t n = tin + 1; n <= tout && sib_n < sib_cap; n++) {
                if (idx->nodes[n].kind == TH_NODE_FILE && idx->nodes[n].parent_id == parent_dir) {
                    uint32_t f = idx->nodes[n].file_id;
                    if (f != anchor_slot && !is_tombstoned(idx, f) && !cand_seen[f]) {
                        cand_seen[f] = 1;
                        cand_slots[cand_slot_cnt++] = f;
                        sib_n++;
                    }
                }
            }
        }
    }

    /* Also allow pure filter/hint queries when no BM25 terms exist */
    if (qcount == 0 && (eff_subtree || hint_ext || hint_lang)) {
        for (uint32_t s = 0; s < n_slots; s++) {
            if (!cand_seen[s] && slot_path(idx, s, NULL, NULL, NULL)) {
                cand_seen[s] = 1;
                cand_slots[cand_slot_cnt++] = s;
            }
        }
    }

    /* Determine which raw tokens look like code identifiers (vs natural-language prose) */
    bool has_ident_query = (raw_cnt > 0 && raw_cnt <= 2);
    uint32_t ident_cnt = 0;
    char **ident_terms = raw_cnt ? (char **)arena_alloc(arena, raw_cnt * sizeof(char *)) : NULL;
    for (uint32_t ri = 0; ri < raw_cnt; ri++) {
        if (raw_cnt <= 2 || is_ident_like_token(raw_terms[ri])) {
            ident_terms[ident_cnt++] = raw_terms[ri];
        }
    }

    /* 3. Score & filter candidate slots */
    RankedSlot *cands = (RankedSlot *)arena_calloc(arena, cand_slot_cnt ? cand_slot_cnt : 1, sizeof(RankedSlot));
    uint32_t cand_count = 0;

    for (uint32_t ci = 0; ci < cand_slot_cnt; ci++) {
        uint32_t s = cand_slots[ci];
        uint8_t flags = 0;
        uint32_t nid = UINT32_MAX;
        const char *p = slot_path(idx, s, &flags, &nid, NULL);
        if (!p) continue;

        uint8_t lang_id = slot_lang_id(idx, s);
        if (hint_ext && !path_has_ext_ci(p, hint_ext)) continue;
        if (hint_lang && !lang_matches_hint(lang_id, hint_lang)) continue;

        /* Subtree filter */
        if (eff_subtree && eff_subtree[0]) {
            if (sub_node != UINT32_MAX && nid != UINT32_MAX) {
                uint32_t tin = idx->nodes[nid].t_in;
                if (tin < sub_tin || tin > sub_tout) continue;
            } else if (!path_has_dir_prefix(p, eff_subtree)) {
                continue;
            }
        }

        double bm = bm25_scores[s];
        double pr = (ppr && s < idx->hdr->file_count) ? ppr[s] : 0.0;
        uint32_t td = (anchor_node != UINT32_MAX && nid != UINT32_MAX)
                          ? tree_distance_nodes(idx, anchor_node, nid)
                          : 100u;
        double tr = (anchor_node != UINT32_MAX && s != anchor_slot)
                        ? (1.0 / (1.0 + (double)td))
                        : 0.0;

        bool d_callee = false, d_caller = false;
        if (anchor_slot != UINT32_MAX && s != anchor_slot) {
            d_callee = is_direct_edge(idx, anchor_slot, s, true);
            d_caller = is_direct_edge(idx, anchor_slot, s, false);
        }

        /* Fast symbol match: cheap subword count + exact match check for identifier tokens */
        int best_def_matches = 0;
        int best_exact = 0;
        if (qcount > 0 && (bm > 0.0 || pr >= 0.01 || td <= 4 || d_callee || d_caller)) {
            if (s < idx->hdr->file_count && nid != UINT32_MAX) {
                uint32_t fs = idx->nodes[nid].first_sym;
                uint32_t sc = idx->nodes[nid].sym_count;
                for (uint32_t si = 0; si < sc; si++) {
                    const char *sname = idx->strtab + idx->symbols[fs + si].name_off;
                    for (uint32_t ri = 0; ri < ident_cnt && best_exact < 2; ri++) {
                        if (strcmp(sname, ident_terms[ri]) == 0) best_exact = 2;
                        else if (best_exact < 1 && ascii_ieq(sname, ident_terms[ri])) best_exact = 1;
                    }
                    int m = 0;
                    for (uint32_t qi = 0; qi < qcount; qi++) {
                        if (ascii_icontains(sname, qterms[qi])) m++;
                    }
                    if (m > best_def_matches) best_def_matches = m;
                    if (best_def_matches == (int)qcount && (ident_cnt == 0 || best_exact == 2)) break;
                }
            } else if (s >= idx->hdr->file_count) {
                const ThOverlayFile *oe = &idx->overlay.entries[s - idx->hdr->file_count];
                for (uint32_t si = 0; si < oe->sym_count; si++) {
                    const char *sname = oe->symbols[si].name;
                    for (uint32_t ri = 0; ri < ident_cnt && best_exact < 2; ri++) {
                        if (strcmp(sname, ident_terms[ri]) == 0) best_exact = 2;
                        else if (best_exact < 1 && ascii_ieq(sname, ident_terms[ri])) best_exact = 1;
                    }
                    int m = 0;
                    for (uint32_t qi = 0; qi < qcount; qi++) {
                        if (ascii_icontains(sname, qterms[qi])) m++;
                    }
                    if (m > best_def_matches) best_def_matches = m;
                }
            }
        }

        double sym_boost = (qcount > 0 && best_def_matches > 0)
                               ? (2.0 * ((double)best_def_matches / (double)qcount))
                               : 0.0;
        if (best_exact == 2) sym_boost += 4.5;
        else if (best_exact == 1) sym_boost += 3.5;

        double edge_boost = (d_callee ? 0.8 : 0.0) + (d_caller ? 0.6 : 0.0);

        /* Require lexical, structural, or explicit filter signal */
        if (qcount > 0 && bm <= 0.0 && pr < 0.02 && sym_boost <= 0.0 && edge_boost <= 0.0) continue;
        if (qcount == 0 && anchor_slot == UINT32_MAX && !eff_subtree && !hint_ext && !hint_lang) continue;

        double total = bm * 1.0 + sym_boost + edge_boost + pr * 6.0 + tr * 1.5;
        if (qcount == 0 && anchor_slot == UINT32_MAX) total += 1.0;

        /* Negative structural priors */
        if (flags & (TH_FLAG_VENDORED | TH_FLAG_GENERATED)) total *= 0.15;
        if ((flags & TH_FLAG_TEST) && !(anchor_flags & TH_FLAG_TEST)) total *= 0.60;
        if (!wants_doc && has_ident_query && is_noncode_doc(lang_id, p)) total *= 0.55;

        if (total <= 0.0) continue;

        RankedSlot *rs = &cands[cand_count++];
        rs->slot = s;
        rs->score = total;
        rs->bm25_s = bm;
        rs->ppr_s = pr;
        rs->tree_s = tr;
        rs->tree_dist = td;
        rs->direct_callee = d_callee;
        rs->direct_caller = d_caller;
        rs->exact_sym = (best_exact > 0);
    }

    if (cand_count > 1) qsort(cands, cand_count, sizeof(RankedSlot), cmp_ranked_slot);
    if (cand_count > k) cand_count = k;

    resp->hits = (ThLocateHit *)arena_calloc(arena, cand_count ? cand_count : 1, sizeof(ThLocateHit));
    resp->count = cand_count;

    for (uint32_t i = 0; i < cand_count; i++) {
        RankedSlot *rs = &cands[i];
        const char *path = slot_path(idx, rs->slot, NULL, NULL, NULL);
        ThLocateHit *hit = &resp->hits[i];
        hit->path = path;
        hit->score = rs->score;
        hit->kind = TH_SYM_MODULE;
        hit->start_line = 1;
        hit->end_line = 1;

        /* Pick best matching symbol in file using exact > substring > subword rank */
        size_t flen = 0;
        uint8_t *fbuf = read_workspace_file(idx, path, arena, &flen);
        if (rs->slot < idx->hdr->file_count) {
            uint32_t nid = idx->files[rs->slot].node_id;
            uint32_t fs = idx->nodes[nid].first_sym;
            uint32_t sc = idx->nodes[nid].sym_count;
            hit->end_line = idx->files[rs->slot].line_count ? idx->files[rs->slot].line_count : 1;

            const ThSymbolOutline *best_sym = NULL;
            int best_score = 0;
            for (uint32_t si = 0; si < sc; si++) {
                const ThSymbolOutline *so = &idx->symbols[fs + si];
                const char *sname = idx->strtab + so->name_off;
                int s_sc = score_symbol_match(sname, raw_terms, raw_cnt, qterms, qcount, NULL);
                if (s_sc > best_score) {
                    best_score = s_sc;
                    best_sym = so;
                }
            }
            if (best_sym) {
                hit->symbol = idx->strtab + best_sym->name_off;
                hit->kind = best_sym->kind;
                if (fbuf) {
                    uint32_t col_tmp = 0;
                    byte_to_line_col(fbuf, flen, best_sym->body_start, &hit->start_line, &col_tmp);
                    byte_to_line_col(fbuf, flen, best_sym->body_end, &hit->end_line, &col_tmp);
                }
            }
        } else {
            uint32_t oi = rs->slot - idx->hdr->file_count;
            const ThOverlayFile *oe = &idx->overlay.entries[oi];
            hit->end_line = oe->line_count ? oe->line_count : 1;
            const ThParsedSymbol *best_ps = NULL;
            int best_score = 0;
            for (uint32_t si = 0; si < oe->sym_count; si++) {
                const ThParsedSymbol *ps = &oe->symbols[si];
                int s_sc = score_symbol_match(ps->name, raw_terms, raw_cnt, qterms, qcount, NULL);
                if (s_sc > best_score) {
                    best_score = s_sc;
                    best_ps = ps;
                }
            }
            if (best_ps) {
                hit->symbol = arena_strndup(arena, best_ps->name, strlen(best_ps->name));
                hit->kind = best_ps->kind;
                if (fbuf) {
                    uint32_t ctmp = 0;
                    byte_to_line_col(fbuf, flen, best_ps->body_start, &hit->start_line, &ctmp);
                    byte_to_line_col(fbuf, flen, best_ps->body_end, &hit->end_line, &ctmp);
                }
            }
        }

        if (rs->exact_sym && hit->reason_count < 4) hit->reasons[hit->reason_count++] = "exact-sym";
        if (rs->bm25_s > 0.0 && hit->reason_count < 4) hit->reasons[hit->reason_count++] = "bm25";
        if (rs->direct_callee && hit->reason_count < 4) hit->reasons[hit->reason_count++] = "1-hop-callee";
        if (rs->direct_caller && hit->reason_count < 4) hit->reasons[hit->reason_count++] = "1-hop-caller";
        else if (rs->ppr_s >= 0.02 && hit->reason_count < 4) hit->reasons[hit->reason_count++] = "graph-ppr";
        if (rs->tree_dist <= 2 && hit->reason_count < 4) hit->reasons[hit->reason_count++] = "same-dir";
        else if (rs->tree_dist <= 4 && hit->reason_count < 4) hit->reasons[hit->reason_count++] = "tree-near";
    }

    return 0;
}

int th_query_locate(const ThIndex *idx, const ThLocateReq *req, Arena *arena, ThLocateResp *resp) {
    if (idx->lock) pthread_rwlock_rdlock(&idx->lock->rwlock);
    int rc = th_query_locate_unlocked(idx, req, arena, resp);
    if (idx->lock) pthread_rwlock_unlock(&idx->lock->rwlock);
    return rc;
}

/* ---------- context.grep_cone ---------- */

static void collect_2hop_mask(const ThIndex *idx, uint32_t anchor_slot, uint8_t *allowed) {
    uint32_t fc = idx->hdr->file_count;
    uint32_t n_slots = total_file_slots(idx);
    if (anchor_slot >= n_slots || n_slots == 0) return;
    allowed[anchor_slot] = 1;

    uint32_t *q = (uint32_t *)malloc(n_slots * sizeof(uint32_t));
    uint8_t *dist = (uint8_t *)malloc(n_slots);
    memset(dist, 0xFF, n_slots);
    uint32_t head = 0, tail = 0;
    q[tail++] = anchor_slot;
    dist[anchor_slot] = 0;

    while (head < tail) {
        uint32_t u = q[head++];
        if (dist[u] >= 2) continue;
        if (u < fc) {
            for (uint32_t e = idx->fwd_row_ptr[u]; e < idx->fwd_row_ptr[u + 1]; e++) {
                uint32_t v = idx->fwd_targets[e];
                if (dist[v] == 0xFF) {
                    dist[v] = dist[u] + 1;
                    allowed[v] = 1;
                    q[tail++] = v;
                }
            }
            for (uint32_t e = idx->rev_row_ptr[u]; e < idx->rev_row_ptr[u + 1]; e++) {
                uint32_t v = idx->rev_targets[e];
                if (dist[v] == 0xFF) {
                    dist[v] = dist[u] + 1;
                    allowed[v] = 1;
                    q[tail++] = v;
                }
            }
        } else {
            uint32_t oi = u - fc;
            if (oi < idx->overlay.entry_count) {
                const ThOverlayFile *oe = &idx->overlay.entries[oi];
                for (uint32_t e = 0; e < oe->out_edge_count; e++) {
                    uint32_t v = oe->out_edges[e];
                    if (v < n_slots && dist[v] == 0xFF) {
                        dist[v] = dist[u] + 1;
                        allowed[v] = 1;
                        q[tail++] = v;
                    }
                }
            }
        }
    }
    free(q);
    free(dist);
}

static int th_query_grep_cone_unlocked(const ThIndex *idx, const ThGrepReq *req, Arena *arena, ThGrepResp *resp) {
    memset(resp, 0, sizeof(*resp));
    if (!req->pattern || req->pattern[0] == '\0') return 0;

    uint32_t n_slots = total_file_slots(idx);
    if (n_slots == 0) return 0;

    uint32_t max_hits = req->max_hits ? req->max_hits : 40;
    size_t pat_len = strlen(req->pattern);

    regex_t re;
    if (req->regex) {
        if (regcomp(&re, req->pattern, REG_EXTENDED | REG_NEWLINE) != 0) return -1;
    }

    /* 1. Candidate filtering via trigram intersection for literal patterns >= 3 bytes */
    uint8_t *cand = (uint8_t *)arena_alloc(arena, n_slots);
    memset(cand, 1, n_slots);

    for (uint32_t f = 0; f < idx->hdr->file_count; f++) {
        if (is_tombstoned(idx, f)) cand[f] = 0;
    }

    if (!req->regex && pat_len >= 3) {
        uint8_t *seen = (uint8_t *)arena_calloc(arena, idx->hdr->file_count ? idx->hdr->file_count : 1, 1);
        for (size_t i = 0; i + 2 < pat_len; i++) {
            uint32_t tri = th_trigram_pack((uint8_t)req->pattern[i],
                                           (uint8_t)req->pattern[i + 1],
                                           (uint8_t)req->pattern[i + 2]);
            int32_t tidx = find_trigram_entry(idx, tri);
            if (tidx < 0) {
                memset(cand, 0, idx->hdr->file_count);
            } else {
                memset(seen, 0, idx->hdr->file_count);
                const ThTrigramEntry *te = &idx->trigrams[tidx];
                const uint8_t *p = idx->trigram_postings + te->posting_off;
                const uint8_t *end = p + te->posting_len;
                uint32_t fid = 0;
                for (uint32_t d = 0; d < te->doc_freq && p < end; d++) {
                    uint32_t delta = read_varint(&p, end);
                    fid = (d == 0) ? delta : (fid + delta);
                    if (fid < idx->hdr->file_count) seen[fid] = 1;
                }
                for (uint32_t f = 0; f < idx->hdr->file_count; f++) {
                    if (!seen[f]) cand[f] = 0;
                }
            }
            /* Overlay trigram filter */
            for (uint32_t oi = 0; oi < idx->overlay.entry_count; oi++) {
                if (cand[idx->hdr->file_count + oi] &&
                    !overlay_has_trigram(&idx->overlay.entries[oi], tri)) {
                    cand[idx->hdr->file_count + oi] = 0;
                }
            }
        }
    }

    /* 2. Apply cone scope filter */
    uint32_t anchor_slot = find_slot_by_path(idx, req->anchor.path);
    const char *eff_subtree = req->subtree;
    char anchor_dir[512] = {0};

    if (req->scope == TH_SCOPE_SUBTREE && (!eff_subtree || !eff_subtree[0]) && req->anchor.path) {
        const char *sl = strrchr(req->anchor.path, '/');
        if (sl) {
            size_t dl = (size_t)(sl - req->anchor.path);
            if (dl >= sizeof(anchor_dir)) dl = sizeof(anchor_dir) - 1;
            memcpy(anchor_dir, req->anchor.path, dl);
            eff_subtree = anchor_dir;
        }
    }

    if (req->scope == TH_SCOPE_GRAPH_2HOP && anchor_slot != UINT32_MAX) {
        uint8_t *graph_ok = (uint8_t *)arena_calloc(arena, n_slots, 1);
        collect_2hop_mask(idx, anchor_slot, graph_ok);
        /* Also include overlay entries (assumed recently edited near work) */
        for (uint32_t oi = 0; oi < idx->overlay.entry_count; oi++) {
            graph_ok[idx->hdr->file_count + oi] = 1;
        }
        for (uint32_t s = 0; s < n_slots; s++) cand[s] &= graph_ok[s];
    }

    if (eff_subtree && eff_subtree[0]) {
        uint32_t sub_node = find_subtree_node(idx, eff_subtree);
        uint32_t tin = 0, tout = UINT32_MAX;
        if (sub_node != UINT32_MAX) {
            tin = idx->nodes[sub_node].t_in;
            tout = idx->nodes[sub_node].t_out;
        }
        for (uint32_t s = 0; s < n_slots; s++) {
            if (!cand[s]) continue;
            uint32_t nid = UINT32_MAX;
            const char *p = slot_path(idx, s, NULL, &nid, NULL);
            if (!p) { cand[s] = 0; continue; }
            if (sub_node != UINT32_MAX && nid != UINT32_MAX) {
                uint32_t ftin = idx->nodes[nid].t_in;
                if (ftin < tin || ftin > tout) cand[s] = 0;
            } else if (!path_has_dir_prefix(p, eff_subtree)) {
                cand[s] = 0;
            }
        }
    }

    /* 3. Verify candidates against disk bytes */
    ThGrepHit *hits = (ThGrepHit *)arena_alloc(arena, max_hits * sizeof(ThGrepHit));
    uint32_t hit_count = 0;
    uint32_t scanned = 0;
    bool truncated = false;

    for (uint32_t s = 0; s < n_slots && !truncated; s++) {
        if (!cand[s]) continue;
        const char *path = slot_path(idx, s, NULL, NULL, NULL);
        if (!path) continue;

        size_t flen = 0;
        uint8_t *fbuf = read_workspace_file(idx, path, arena, &flen);
        if (!fbuf) continue;
        scanned++;

        size_t pos = 0;
        while (pos < flen) {
            size_t m_start = 0, m_end = 0;
            if (!req->regex) {
                const uint8_t *found = (const uint8_t *)memmem(
                    fbuf + pos, flen - pos, req->pattern, pat_len);
                if (!found) break;
                m_start = (size_t)(found - fbuf);
                m_end = m_start + pat_len;
            } else {
                regmatch_t pm;
                if (regexec(&re, (const char *)(fbuf + pos), 1, &pm, pos > 0 ? REG_NOTBOL : 0) != 0) {
                    break;
                }
                m_start = pos + (size_t)pm.rm_so;
                m_end = pos + (size_t)pm.rm_eo;
                if (m_end == m_start) m_end = m_start + 1;
            }

            if (hit_count >= max_hits) {
                truncated = true;
                break;
            }

            uint32_t line = 0, col = 0;
            byte_to_line_col(fbuf, flen, m_start, &line, &col);

            size_t ls = m_start;
            while (ls > 0 && fbuf[ls - 1] != '\n') ls--;
            size_t le = m_start;
            while (le < flen && fbuf[le] != '\n') le++;
            if (le - ls > 240) le = ls + 240;

            ThGrepHit *h = &hits[hit_count++];
            h->path = path;
            h->line = line;
            h->col = col;
            h->snippet = arena_strndup(arena, (const char *)(fbuf + ls), le - ls);
            h->enclosing_symbol = find_enclosing_sym_slot(idx, s, (uint32_t)m_start, arena);

            pos = m_end;
        }
    }

    if (req->regex) regfree(&re);
    resp->hits = hits;
    resp->count = hit_count;
    resp->files_scanned = scanned;
    resp->truncated = truncated;
    return 0;
}

int th_query_grep_cone(const ThIndex *idx, const ThGrepReq *req, Arena *arena, ThGrepResp *resp) {
    if (idx->lock) pthread_rwlock_rdlock(&idx->lock->rwlock);
    int rc = th_query_grep_cone_unlocked(idx, req, arena, resp);
    if (idx->lock) pthread_rwlock_unlock(&idx->lock->rwlock);
    return rc;
}

/* ---------- context.pack ---------- */

typedef struct {
    uint8_t     ring;
    uint32_t    slot;
    const char *path;
    uint32_t    start_line;
    uint32_t    end_line;
    const char *mode;
    const char *content;
    uint32_t    tokens;
} PackCandidate;

static uint32_t estimate_tokens(size_t bytes) {
    uint32_t t = (uint32_t)((bytes * 10 + 37) / 38);
    return t ? t : 1;
}

static bool overlaps_existing(const PackCandidate *list, uint32_t count,
                              const char *path, uint32_t sline, uint32_t eline) {
    for (uint32_t i = 0; i < count; i++) {
        if (strcmp(list[i].path, path) == 0 &&
            !(eline < list[i].start_line || sline > list[i].end_line)) {
            return true;
        }
    }
    return false;
}

static void add_file_slice(const ThIndex *idx, uint32_t slot, uint8_t ring,
                           uint32_t sline, uint32_t eline, const char *mode,
                           PackCandidate *cands, uint32_t *cand_count, uint32_t max_cands,
                           Arena *arena) {
    if (*cand_count >= max_cands) return;
    const char *path = slot_path(idx, slot, NULL, NULL, NULL);
    if (!path) return;
    if (overlaps_existing(cands, *cand_count, path, sline, eline)) return;

    size_t flen = 0;
    uint8_t *fbuf = read_workspace_file(idx, path, arena, &flen);
    if (!fbuf || flen == 0) return;

    size_t bs = 0, be = 0;
    line_range_to_bytes(fbuf, flen, sline, eline, &bs, &be);
    if (be <= bs) return;

    PackCandidate *pc = &cands[(*cand_count)++];
    pc->ring = ring;
    pc->slot = slot;
    pc->path = path;
    pc->start_line = sline;
    pc->end_line = eline;
    pc->mode = mode;
    pc->content = arena_strndup(arena, (const char *)(fbuf + bs), be - bs);
    pc->tokens = estimate_tokens(be - bs);
}

static void append_sig_span(const uint8_t *fbuf, size_t flen,
                            uint32_t doc_start, uint16_t doc_len,
                            uint32_t sig_start, uint32_t sig_end,
                            char *acc, size_t *used,
                            uint32_t *min_line, uint32_t *max_line) {
    uint32_t ls = doc_len ? doc_start : sig_start;
    uint32_t le = sig_end;
    if (le <= ls || le > flen) return;
    uint32_t sl = 0, el = 0, ct = 0;
    byte_to_line_col(fbuf, flen, ls, &sl, &ct);
    byte_to_line_col(fbuf, flen, le, &el, &ct);
    if (sl < *min_line) *min_line = sl;
    if (el > *max_line) *max_line = el;
    size_t chunk = le - ls;
    if (*used + chunk + 2 >= 8190) return;
    memcpy(acc + *used, fbuf + ls, chunk);
    *used += chunk;
    acc[(*used)++] = '\n';
}

static void add_file_signatures(const ThIndex *idx, uint32_t slot, uint8_t ring,
                                PackCandidate *cands, uint32_t *cand_count, uint32_t max_cands,
                                Arena *arena) {
    if (*cand_count >= max_cands) return;
    const char *path = slot_path(idx, slot, NULL, NULL, NULL);
    if (!path) return;

    size_t flen = 0;
    uint8_t *fbuf = read_workspace_file(idx, path, arena, &flen);
    if (!fbuf || flen == 0) return;

    /* Assemble outline signatures + docstrings into one compact block */
    char *acc = (char *)arena_alloc(arena, 8192);
    size_t used = 0;
    uint32_t min_line = UINT32_MAX, max_line = 1;

    if (slot < idx->hdr->file_count) {
        uint32_t nid = idx->files[slot].node_id;
        uint32_t fs = idx->nodes[nid].first_sym;
        uint32_t sc = idx->nodes[nid].sym_count;
        for (uint32_t i = 0; i < sc && used < 7500; i++) {
            const ThSymbolOutline *so = &idx->symbols[fs + i];
            append_sig_span(fbuf, flen, so->doc_start, so->doc_len,
                            so->sig_start, so->sig_end, acc, &used, &min_line, &max_line);
        }
    } else {
        uint32_t oi = slot - idx->hdr->file_count;
        if (oi < idx->overlay.entry_count) {
            const ThOverlayFile *oe = &idx->overlay.entries[oi];
            for (uint32_t i = 0; i < oe->sym_count && used < 7500; i++) {
                const ThParsedSymbol *ps = &oe->symbols[i];
                append_sig_span(fbuf, flen, ps->doc_start, ps->doc_len,
                                ps->sig_start, ps->sig_end, acc, &used, &min_line, &max_line);
            }
        }
    }

    if (used == 0) {
        /* Fallback to top 20 lines (header/imports) */
        add_file_slice(idx, slot, ring, 1, 20, "signature", cands, cand_count, max_cands, arena);
        return;
    }
    acc[used] = '\0';
    if (overlaps_existing(cands, *cand_count, path, min_line, max_line)) return;

    PackCandidate *pc = &cands[(*cand_count)++];
    pc->ring = ring;
    pc->slot = slot;
    pc->path = path;
    pc->start_line = min_line;
    pc->end_line = max_line;
    pc->mode = "signature";
    pc->content = acc;
    pc->tokens = estimate_tokens(used);
}

typedef struct {
    uint32_t slot;
    uint32_t start_line;
    uint32_t end_line;
} Ring0Span;

static int cmp_ring0_span(const void *a, const void *b) {
    const Ring0Span *sa = (const Ring0Span *)a;
    const Ring0Span *sb = (const Ring0Span *)b;
    if (sa->slot != sb->slot) return (sa->slot > sb->slot) - (sa->slot < sb->slot);
    return (sa->start_line > sb->start_line) - (sa->start_line < sb->start_line);
}

static void trim_block_to_budget(PackCandidate *pc, uint32_t budget, Arena *arena) {
    if (pc->tokens <= budget || budget == 0) return;
    size_t max_bytes = ((size_t)budget * 38) / 10;
    if (max_bytes < 64) max_bytes = 64;
    size_t clen = strlen(pc->content);
    if (clen <= max_bytes) return;
    size_t cut = max_bytes;
    while (cut > 0 && pc->content[cut - 1] != '\n') cut--;
    if (cut == 0) cut = max_bytes;
    uint32_t lines = 0;
    for (size_t i = 0; i < cut; i++) {
        if (pc->content[i] == '\n') lines++;
    }
    pc->content = arena_strndup(arena, pc->content, cut);
    pc->end_line = pc->start_line + (lines > 0 ? lines - 1 : 0);
    pc->tokens = estimate_tokens(cut);
}

static int cmp_pack_ring(const void *a, const void *b) {
    const PackCandidate *pa = (const PackCandidate *)a;
    const PackCandidate *pb = (const PackCandidate *)b;
    if (pa->ring != pb->ring) return (pa->ring > pb->ring) - (pa->ring < pb->ring);
    return 0;
}

static int th_query_pack_unlocked(const ThIndex *idx, const ThPackReq *req, Arena *arena, ThPackResp *resp) {
    memset(resp, 0, sizeof(*resp));
    uint32_t budget = req->budget_tokens ? req->budget_tokens : 8000;

    const uint32_t max_cands = 128;
    PackCandidate *cands = (PackCandidate *)arena_calloc(arena, max_cands, sizeof(PackCandidate));
    uint32_t cand_count = 0;

    uint32_t primary_slot = UINT32_MAX;

    /* Ring 0: Collect, sort, and coalesce overlapping/adjacent spans (<= 5 lines apart) */
    uint32_t raw_cap = req->target_count ? req->target_count : 4;
    Ring0Span *r0 = (Ring0Span *)arena_calloc(arena, raw_cap, sizeof(Ring0Span));
    uint32_t r0_count = 0;

    if (req->target_count > 0) {
        for (uint32_t i = 0; i < req->target_count; i++) {
            uint32_t slot = find_slot_by_path(idx, req->targets[i].path);
            if (slot == UINT32_MAX) continue;
            if (primary_slot == UINT32_MAX) primary_slot = slot;
            uint32_t sl = req->targets[i].start_line > 8 ? req->targets[i].start_line - 8 : 1;
            uint32_t el = req->targets[i].end_line ? req->targets[i].end_line + 8 : sl + 40;
            r0[r0_count++] = (Ring0Span){ slot, sl, el };
        }
    } else if (req->query && req->query[0]) {
        ThLocateReq lreq = { .query = req->query, .k = 3 };
        ThLocateResp lresp = {0};
        th_query_locate_unlocked(idx, &lreq, arena, &lresp);
        for (uint32_t i = 0; i < lresp.count; i++) {
            uint32_t slot = find_slot_by_path(idx, lresp.hits[i].path);
            if (slot == UINT32_MAX) continue;
            if (primary_slot == UINT32_MAX) primary_slot = slot;
            r0[r0_count++] = (Ring0Span){ slot, lresp.hits[i].start_line, lresp.hits[i].end_line };
        }
    }

    if (r0_count > 1) qsort(r0, r0_count, sizeof(Ring0Span), cmp_ring0_span);
    uint32_t merged_count = 0;
    for (uint32_t i = 0; i < r0_count; i++) {
        if (merged_count > 0 && r0[merged_count - 1].slot == r0[i].slot &&
            r0[i].start_line <= r0[merged_count - 1].end_line + 5) {
            if (r0[i].end_line > r0[merged_count - 1].end_line) {
                r0[merged_count - 1].end_line = r0[i].end_line;
            }
        } else {
            r0[merged_count++] = r0[i];
        }
    }
    for (uint32_t i = 0; i < merged_count; i++) {
        uint32_t prev_c = cand_count;
        add_file_slice(idx, r0[i].slot, 0, r0[i].start_line, r0[i].end_line,
                       "body", cands, &cand_count, max_cands, arena);
        if (cand_count > prev_c && cand_count == 1 && cands[0].tokens > budget) {
            trim_block_to_budget(&cands[0], budget, arena);
        }
    }

    /* Ring 1: 1-hop graph neighbors (callees + callers) & same-dir siblings */
    if (primary_slot != UINT32_MAX) {
        uint32_t neighbor_limit = 16;
        uint32_t added_neighbors = 0;
        if (primary_slot < idx->hdr->file_count) {
            for (uint32_t e = idx->fwd_row_ptr[primary_slot];
                 e < idx->fwd_row_ptr[primary_slot + 1] && added_neighbors < neighbor_limit; e++) {
                uint32_t v = idx->fwd_targets[e];
                if (is_tombstoned(idx, v)) continue;
                if ((idx->files[v].flags & TH_FLAG_TEST) && !req->include_tests) continue;
                uint32_t prev_c = cand_count;
                add_file_signatures(idx, v, 1, cands, &cand_count, max_cands, arena);
                if (cand_count > prev_c) added_neighbors++;
            }
            for (uint32_t e = idx->rev_row_ptr[primary_slot];
                 e < idx->rev_row_ptr[primary_slot + 1] && added_neighbors < neighbor_limit; e++) {
                uint32_t v = idx->rev_targets[e];
                if (is_tombstoned(idx, v)) continue;
                if ((idx->files[v].flags & TH_FLAG_TEST) && !req->include_tests) continue;
                uint32_t prev_c = cand_count;
                add_file_signatures(idx, v, 1, cands, &cand_count, max_cands, arena);
                if (cand_count > prev_c) added_neighbors++;
            }

            /* Same-directory siblings (skip generated/vendored, cap for flat dirs) */
            uint32_t p_nid = idx->files[primary_slot].node_id;
            uint32_t parent_dir = idx->nodes[p_nid].parent_id;
            if (parent_dir != UINT32_MAX) {
                uint32_t tin = idx->nodes[parent_dir].t_in;
                uint32_t tout = idx->nodes[parent_dir].t_out;
                uint32_t sib_added = 0;
                for (uint32_t n = tin + 1; n <= tout && sib_added < 8; n++) {
                    if (idx->nodes[n].kind == TH_NODE_FILE && idx->nodes[n].parent_id == parent_dir) {
                        uint32_t sib = idx->nodes[n].file_id;
                        if (sib == primary_slot || is_tombstoned(idx, sib)) continue;
                        uint8_t sflags = idx->files[sib].flags;
                        if (sflags & (TH_FLAG_GENERATED | TH_FLAG_VENDORED)) continue;
                        if ((sflags & TH_FLAG_TEST) && !req->include_tests) continue;
                        uint32_t prev_c = cand_count;
                        add_file_signatures(idx, sib, 1, cands, &cand_count, max_cands, arena);
                        if (cand_count > prev_c) sib_added++;
                    }
                }
            }

            /* Ring 2: PPR 2-hop peers, tests, and config manifests */
            uint32_t *ppr_nodes = NULL;
            uint32_t ppr_cnt = 0;
            double *ppr = compute_ppr(idx, primary_slot, arena, &ppr_nodes, &ppr_cnt);
            if (ppr) {
                uint32_t r2_added = 0;
                for (uint32_t pi = 0; pi < ppr_cnt && r2_added < 16; pi++) {
                    uint32_t f = ppr_nodes[pi];
                    if (f == primary_slot || is_tombstoned(idx, f)) continue;
                    uint8_t flags = idx->files[f].flags;
                    if (flags & (TH_FLAG_GENERATED | TH_FLAG_VENDORED)) continue;
                    if ((flags & TH_FLAG_TEST) && !req->include_tests) continue;
                    if (ppr[f] >= 0.015 || (req->include_tests && (flags & TH_FLAG_TEST) && ppr[f] > 0.002)) {
                        uint32_t prev_c = cand_count;
                        add_file_signatures(idx, f, 2, cands, &cand_count, max_cands, arena);
                        if (cand_count > prev_c) r2_added++;
                    }
                }
            }
        } else {
            uint32_t oi = primary_slot - idx->hdr->file_count;
            if (oi < idx->overlay.entry_count) {
                const ThOverlayFile *oe = &idx->overlay.entries[oi];
                for (uint32_t e = 0; e < oe->out_edge_count && added_neighbors < neighbor_limit; e++) {
                    uint32_t v = oe->out_edges[e];
                    uint8_t vflags = 0;
                    if (!slot_path(idx, v, &vflags, NULL, NULL)) continue;
                    if ((vflags & TH_FLAG_TEST) && !req->include_tests) continue;
                    uint32_t prev_c = cand_count;
                    add_file_signatures(idx, v, 1, cands, &cand_count, max_cands, arena);
                    if (cand_count > prev_c) added_neighbors++;
                }
            }
        }

        /* Configs in repo (capped) */
        uint32_t cfg_added = 0;
        for (uint32_t f = 0; f < idx->hdr->file_count && cfg_added < 4; f++) {
            if (is_tombstoned(idx, f)) continue;
            if (idx->files[f].flags & TH_FLAG_CONFIG) {
                uint32_t prev_c = cand_count;
                add_file_slice(idx, f, 2, 1, 40, "body", cands, &cand_count, max_cands, arena);
                if (cand_count > prev_c) cfg_added++;
            }
        }
    }

    if (cand_count > 1) qsort(cands, cand_count, sizeof(PackCandidate), cmp_pack_ring);

    /* Pack within budget_tokens */
    ThPackBlock *blocks = (ThPackBlock *)arena_calloc(arena, cand_count ? cand_count : 1, sizeof(ThPackBlock));
    uint32_t used = 0, out_count = 0, omitted = 0;

    for (uint32_t i = 0; i < cand_count; i++) {
        if (used + cands[i].tokens <= budget || (cands[i].ring == 0 && out_count == 0)) {
            blocks[out_count++] = (ThPackBlock){
                .ring = cands[i].ring,
                .path = cands[i].path,
                .start_line = cands[i].start_line,
                .end_line = cands[i].end_line,
                .mode = cands[i].mode,
                .content = cands[i].content,
                .tokens = cands[i].tokens
            };
            used += cands[i].tokens;
        } else {
            omitted++;
        }
    }

    resp->blocks = blocks;
    resp->block_count = out_count;
    resp->used_tokens = used;
    resp->omitted_candidates = omitted;
    return 0;
}

int th_query_pack(const ThIndex *idx, const ThPackReq *req, Arena *arena, ThPackResp *resp) {
    if (idx->lock) pthread_rwlock_rdlock(&idx->lock->rwlock);
    int rc = th_query_pack_unlocked(idx, req, arena, resp);
    if (idx->lock) pthread_rwlock_unlock(&idx->lock->rwlock);
    return rc;
}

/* ---------- context.extract ---------- */

static int th_query_extract_unlocked(const ThIndex *idx, const ThExtractReq *req,
                                     Arena *arena, ThExtractResp *resp) {
    memset(resp, 0, sizeof(*resp));
    if (!req->path || !req->path[0]) return 0;
    uint32_t slot = find_slot_by_path(idx, req->path);
    const char *path = (slot != UINT32_MAX) ? slot_path(idx, slot, NULL, NULL, NULL) : req->path;

    size_t flen = 0;
    uint8_t *fbuf = read_workspace_file(idx, path, arena, &flen);
    if (!fbuf || flen == 0) return 0;

    size_t target_byte = 0;
    if (req->line > 0) {
        size_t be_tmp = 0;
        line_range_to_bytes(fbuf, flen, req->line, req->line, &target_byte, &be_tmp);
    }

    uint32_t best_bs = 0, best_be = 0;
    const char *best_name = NULL;
    uint8_t best_kind = TH_SYM_MODULE;
    int best_rank = -1;

    if (slot != UINT32_MAX && slot < idx->hdr->file_count) {
        uint32_t nid = idx->files[slot].node_id;
        uint32_t fs = idx->nodes[nid].first_sym;
        uint32_t sc = idx->nodes[nid].sym_count;
        for (uint32_t i = 0; i < sc; i++) {
            const ThSymbolOutline *so = &idx->symbols[fs + i];
            const char *sname = idx->strtab + so->name_off;
            if (req->symbol && req->symbol[0]) {
                int r = strcmp(sname, req->symbol) == 0 ? 3 :
                        ascii_ieq(sname, req->symbol) ? 2 :
                        ascii_icontains(sname, req->symbol) ? 1 : 0;
                if (r > best_rank) {
                    best_rank = r;
                    best_name = sname;
                    best_kind = so->kind;
                    best_bs = so->body_start;
                    best_be = so->body_end;
                }
            } else if (req->line > 0 && target_byte >= so->body_start && target_byte <= so->body_end) {
                uint32_t span = so->body_end - so->body_start;
                int r = (int)(10000000u - (span < 9999999u ? span : 9999999u));
                if (r > best_rank) {
                    best_rank = r;
                    best_name = sname;
                    best_kind = so->kind;
                    best_bs = so->body_start;
                    best_be = so->body_end;
                }
            }
        }
    } else if (slot != UINT32_MAX && slot >= idx->hdr->file_count) {
        const ThOverlayFile *oe = &idx->overlay.entries[slot - idx->hdr->file_count];
        for (uint32_t i = 0; i < oe->sym_count; i++) {
            const ThParsedSymbol *ps = &oe->symbols[i];
            if (req->symbol && req->symbol[0]) {
                int r = strcmp(ps->name, req->symbol) == 0 ? 3 :
                        ascii_ieq(ps->name, req->symbol) ? 2 :
                        ascii_icontains(ps->name, req->symbol) ? 1 : 0;
                if (r > best_rank) {
                    best_rank = r;
                    best_name = arena_strndup(arena, ps->name, strlen(ps->name));
                    best_kind = ps->kind;
                    best_bs = ps->body_start;
                    best_be = ps->body_end;
                }
            } else if (req->line > 0 && target_byte >= ps->body_start && target_byte <= ps->body_end) {
                uint32_t span = ps->body_end - ps->body_start;
                int r = (int)(10000000u - (span < 9999999u ? span : 9999999u));
                if (r > best_rank) {
                    best_rank = r;
                    best_name = arena_strndup(arena, ps->name, strlen(ps->name));
                    best_kind = ps->kind;
                    best_bs = ps->body_start;
                    best_be = ps->body_end;
                }
            }
        }
    }

    size_t bs = 0, be = 0;
    uint32_t sl = 1, el = 1, col_tmp = 0;
    if (best_rank > 0 && best_be > best_bs && best_be <= flen) {
        bs = best_bs;
        be = best_be;
        byte_to_line_col(fbuf, flen, bs, &sl, &col_tmp);
        byte_to_line_col(fbuf, flen, be > 0 ? be - 1 : 0, &el, &col_tmp);
    } else {
        uint32_t center = req->line ? req->line : 1;
        sl = (center > 15) ? center - 15 : 1;
        el = center + 35;
        line_range_to_bytes(fbuf, flen, sl, el, &bs, &be);
        if (be > bs) {
            byte_to_line_col(fbuf, flen, bs, &sl, &col_tmp);
            byte_to_line_col(fbuf, flen, be - 1, &el, &col_tmp);
        }
    }

    if (be <= bs) return 0;
    resp->found = true;
    resp->path = path;
    resp->symbol = best_name;
    resp->kind = best_kind;
    resp->start_line = sl;
    resp->end_line = el;
    resp->content = arena_strndup(arena, (const char *)(fbuf + bs), be - bs);
    resp->tokens = estimate_tokens(be - bs);
    return 0;
}

int th_query_extract(const ThIndex *idx, const ThExtractReq *req, Arena *arena, ThExtractResp *resp) {
    if (idx->lock) pthread_rwlock_rdlock(&idx->lock->rwlock);
    int rc = th_query_extract_unlocked(idx, req, arena, resp);
    if (idx->lock) pthread_rwlock_unlock(&idx->lock->rwlock);
    return rc;
}

/* ---------- context.tree ---------- */

static int th_query_tree_unlocked(const ThIndex *idx, const ThTreeReq *req,
                                  Arena *arena, ThTreeResp *resp) {
    memset(resp, 0, sizeof(*resp));
    uint32_t nc = idx->hdr->node_count;
    uint32_t fc = idx->hdr->file_count;
    uint32_t limit = req->limit ? req->limit : 150;
    uint32_t sub_node = 0;
    if (req->subtree && req->subtree[0]) {
        sub_node = find_subtree_node(idx, req->subtree);
        if (sub_node == UINT32_MAX) return 0;
    }

    uint32_t sub_tin = (nc > 0) ? idx->nodes[sub_node].t_in : 0;
    uint32_t sub_tout = (nc > 0) ? idx->nodes[sub_node].t_out : 0;
    uint16_t base_depth = (nc > 0) ? idx->nodes[sub_node].depth : 0;
    uint32_t max_rel_depth = req->max_depth ? req->max_depth : 2;

    /* Path-filter / file-finder mode */
    if (req->pattern && req->pattern[0]) {
        uint32_t cap = limit;
        ThTreeEntry *entries = (ThTreeEntry *)arena_calloc(arena, cap, sizeof(ThTreeEntry));
        uint32_t cnt = 0;
        for (uint32_t n = sub_tin; n <= sub_tout && n < nc; n++) {
            const ThTreeNode *tn = &idx->nodes[n];
            if (tn->kind != TH_NODE_FILE) continue;
            if (tn->file_id >= fc || is_tombstoned(idx, tn->file_id)) continue;
            const char *p = idx->strtab + tn->name_off;
            if (!glob_match_ci(req->pattern, p)) continue;
            const ThFileMeta *fm = &idx->files[tn->file_id];
            resp->total_files++;
            resp->total_lines += fm->line_count;
            resp->total_tokens += fm->token_len;
            if (cnt < cap) {
                entries[cnt++] = (ThTreeEntry){
                    .path = p,
                    .is_dir = false,
                    .depth = tn->depth,
                    .files = 1,
                    .lines = fm->line_count,
                    .tokens = fm->token_len
                };
            }
        }
        for (uint32_t oi = 0; oi < idx->overlay.entry_count; oi++) {
            const ThOverlayFile *oe = &idx->overlay.entries[oi];
            if (req->subtree && req->subtree[0] && !path_has_dir_prefix(oe->rel_path, req->subtree)) continue;
            if (!glob_match_ci(req->pattern, oe->rel_path)) continue;
            resp->total_files++;
            resp->total_lines += oe->line_count;
            resp->total_tokens += oe->token_len;
            if (cnt < cap) {
                entries[cnt++] = (ThTreeEntry){
                    .path = oe->rel_path,
                    .is_dir = false,
                    .depth = base_depth + 1,
                    .files = 1,
                    .lines = oe->line_count,
                    .tokens = oe->token_len
                };
            }
        }
        resp->entries = entries;
        resp->count = cnt;
        return 0;
    }

    /* Token-count directory tree rollup mode */
    uint32_t *n_files = (uint32_t *)arena_calloc(arena, nc ? nc : 1, sizeof(uint32_t));
    uint32_t *n_lines = (uint32_t *)arena_calloc(arena, nc ? nc : 1, sizeof(uint32_t));
    uint64_t *n_tokens = (uint64_t *)arena_calloc(arena, nc ? nc : 1, sizeof(uint64_t));

    for (uint32_t f = 0; f < fc; f++) {
        if (is_tombstoned(idx, f)) continue;
        const ThFileMeta *fm = &idx->files[f];
        uint32_t cur = fm->node_id;
        while (cur < nc) {
            n_files[cur]++;
            n_lines[cur] += fm->line_count;
            n_tokens[cur] += fm->token_len;
            if (idx->nodes[cur].parent_id == UINT32_MAX) break;
            cur = idx->nodes[cur].parent_id;
        }
    }
    for (uint32_t oi = 0; oi < idx->overlay.entry_count; oi++) {
        const ThOverlayFile *oe = &idx->overlay.entries[oi];
        /* Walk parent directories present in base tree */
        char dirbuf[4096];
        snprintf(dirbuf, sizeof(dirbuf), "%s", oe->rel_path);
        uint32_t anc = 0;
        char *sl = strrchr(dirbuf, '/');
        while (sl) {
            *sl = '\0';
            uint32_t dn = th_index_find_node(idx, dirbuf, strlen(dirbuf));
            if (dn != UINT32_MAX) { anc = dn; break; }
            sl = strrchr(dirbuf, '/');
        }
        uint32_t cur = anc;
        while (cur < nc) {
            n_files[cur]++;
            n_lines[cur] += oe->line_count;
            n_tokens[cur] += oe->token_len;
            if (idx->nodes[cur].parent_id == UINT32_MAX) break;
            cur = idx->nodes[cur].parent_id;
        }
    }

    if (nc > 0) {
        resp->total_files = n_files[sub_node];
        resp->total_lines = n_lines[sub_node];
        resp->total_tokens = n_tokens[sub_node];
    }

    ThTreeEntry *entries = (ThTreeEntry *)arena_calloc(arena, limit, sizeof(ThTreeEntry));
    uint32_t cnt = 0;
    for (uint32_t n = sub_tin; n <= sub_tout && n < nc && cnt < limit; n++) {
        const ThTreeNode *tn = &idx->nodes[n];
        if (tn->depth > base_depth + max_rel_depth) continue;
        if (n_files[n] == 0) continue;
        const char *p = idx->strtab + tn->name_off;
        entries[cnt++] = (ThTreeEntry){
            .path = p[0] ? p : ".",
            .is_dir = (tn->kind == TH_NODE_DIR),
            .depth = tn->depth,
            .files = n_files[n],
            .lines = n_lines[n],
            .tokens = (uint32_t)n_tokens[n]
        };
    }

    resp->entries = entries;
    resp->count = cnt;
    return 0;
}

int th_query_tree(const ThIndex *idx, const ThTreeReq *req, Arena *arena, ThTreeResp *resp) {
    if (idx->lock) pthread_rwlock_rdlock(&idx->lock->rwlock);
    int rc = th_query_tree_unlocked(idx, req, arena, resp);
    if (idx->lock) pthread_rwlock_unlock(&idx->lock->rwlock);
    return rc;
}
