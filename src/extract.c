#include "extract.h"
#include "hash.h"
#include <tree_sitter/api.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

extern const TSLanguage *tree_sitter_c(void);
extern const TSLanguage *tree_sitter_cpp(void);
extern const TSLanguage *tree_sitter_python(void);
extern const TSLanguage *tree_sitter_typescript(void);
extern const TSLanguage *tree_sitter_tsx(void);
extern const TSLanguage *tree_sitter_rust(void);
extern const TSLanguage *tree_sitter_go(void);

static bool ends_with(const char *s, const char *suffix) {
    size_t sl = strlen(s);
    size_t sufl = strlen(suffix);
    if (sl < sufl) return false;
    return strcmp(s + (sl - sufl), suffix) == 0;
}

static bool contains_ci(const char *hay, const char *needle) {
    size_t nl = strlen(needle);
    if (nl == 0) return true;
    for (size_t i = 0; hay[i]; i++) {
        size_t j = 0;
        while (j < nl && hay[i + j] &&
               tolower((unsigned char)hay[i + j]) == tolower((unsigned char)needle[j])) {
            j++;
        }
        if (j == nl) return true;
    }
    return false;
}

uint8_t th_detect_language(const char *rel_path) {
    if (!rel_path) return TH_LANG_UNKNOWN;
    if (ends_with(rel_path, ".c") || ends_with(rel_path, ".h") ||
        ends_with(rel_path, ".cc") || ends_with(rel_path, ".cpp") ||
        ends_with(rel_path, ".hpp") || ends_with(rel_path, ".hh")) {
        return TH_LANG_C;
    }
    if (ends_with(rel_path, ".py")) return TH_LANG_PYTHON;
    if (ends_with(rel_path, ".js") || ends_with(rel_path, ".jsx") ||
        ends_with(rel_path, ".ts") || ends_with(rel_path, ".tsx") ||
        ends_with(rel_path, ".mjs") || ends_with(rel_path, ".cjs")) {
        return TH_LANG_JS_TS;
    }
    if (ends_with(rel_path, ".rs")) return TH_LANG_RUST;
    if (ends_with(rel_path, ".go")) return TH_LANG_GO;
    if (ends_with(rel_path, ".zig")) return TH_LANG_ZIG;
    if (ends_with(rel_path, ".md") || ends_with(rel_path, ".txt")) return TH_LANG_MARKDOWN;
    if (ends_with(rel_path, ".json") || ends_with(rel_path, ".toml") ||
        ends_with(rel_path, ".yaml") || ends_with(rel_path, ".yml") ||
        ends_with(rel_path, ".ini") || ends_with(rel_path, "Makefile") ||
        ends_with(rel_path, "CMakeLists.txt")) {
        return TH_LANG_CONFIG;
    }
    return TH_LANG_UNKNOWN;
}

uint8_t th_detect_file_flags(const char *rel_path) {
    uint8_t flags = 0;
    if (!rel_path) return 0;

    if (contains_ci(rel_path, "test") || contains_ci(rel_path, "spec.") ||
        contains_ci(rel_path, "_spec.") || contains_ci(rel_path, "__tests__")) {
        flags |= TH_FLAG_TEST;
    }
    if (contains_ci(rel_path, "vendor/") || contains_ci(rel_path, "third_party/") ||
        contains_ci(rel_path, "node_modules/") || contains_ci(rel_path, "extern/")) {
        flags |= TH_FLAG_VENDORED;
    }
    if (contains_ci(rel_path, ".pb.") || contains_ci(rel_path, ".gen.") ||
        contains_ci(rel_path, "generated") || ends_with(rel_path, ".min.js") ||
        ends_with(rel_path, ".lock") || ends_with(rel_path, "package-lock.json")) {
        flags |= TH_FLAG_GENERATED;
    }
    if (th_detect_language(rel_path) == TH_LANG_CONFIG) {
        flags |= TH_FLAG_CONFIG;
    }
    return flags;
}

bool th_is_binary_buffer(const uint8_t *buf, size_t len) {
    size_t check = len < 8192 ? len : 8192;
    for (size_t i = 0; i < check; i++) {
        if (buf[i] == 0) return true;
    }
    return false;
}

/* ---------- Trigram Extraction (Hash Dedup + 24-bit Radix Sort) ---------- */

static void radix_pass_u32(const uint32_t *src, uint32_t *dst, size_t n, int shift) {
    uint32_t counts[256] = {0};
    for (size_t i = 0; i < n; i++) {
        counts[(src[i] >> shift) & 0xFFu]++;
    }
    uint32_t off = 0;
    for (int b = 0; b < 256; b++) {
        uint32_t c = counts[b];
        counts[b] = off;
        off += c;
    }
    for (size_t i = 0; i < n; i++) {
        uint32_t v = src[i];
        dst[counts[(v >> shift) & 0xFFu]++] = v;
    }
}

static void extract_trigrams(const uint8_t *buf, size_t len, Arena *arena,
                             uint32_t **out_tris, uint32_t *out_count) {
    if (len < 3) {
        *out_tris = NULL;
        *out_count = 0;
        return;
    }
    size_t n = len - 2;
    size_t cap = 256;
    size_t target = (n < 8192) ? (n * 2) : 16384;
    while (cap < target) cap <<= 1;

    uint32_t *ht = (uint32_t *)calloc(cap, sizeof(uint32_t));
    uint32_t *uniq_buf = (uint32_t *)malloc((cap / 2) * sizeof(uint32_t));
    if (!ht || !uniq_buf) {
        free(ht);
        free(uniq_buf);
        *out_tris = NULL;
        *out_count = 0;
        return;
    }

    size_t uniq = 0;
    size_t mask = cap - 1;
    for (size_t i = 0; i < n; i++) {
        uint32_t tri = th_trigram_pack(buf[i], buf[i + 1], buf[i + 2]);
        uint32_t key = tri + 1u;
        size_t pos = ((size_t)tri * 2654435761u) & mask;
        for (;;) {
            uint32_t cur = ht[pos];
            if (cur == key) break;
            if (cur == 0) {
                ht[pos] = key;
                uniq_buf[uniq++] = tri;
                if (uniq * 2 >= cap) {
                    size_t ncap = cap * 2;
                    uint32_t *nht = (uint32_t *)calloc(ncap, sizeof(uint32_t));
                    uint32_t *nub = (uint32_t *)realloc(uniq_buf, (ncap / 2) * sizeof(uint32_t));
                    if (!nht || !nub) {
                        free(nht);
                        free(ht);
                        free(nub ? nub : uniq_buf);
                        *out_tris = NULL;
                        *out_count = 0;
                        return;
                    }
                    size_t nmask = ncap - 1;
                    for (size_t j = 0; j < uniq; j++) {
                        uint32_t t = nub[j];
                        size_t np = ((size_t)t * 2654435761u) & nmask;
                        while (nht[np] != 0) np = (np + 1) & nmask;
                        nht[np] = t + 1u;
                    }
                    free(ht);
                    ht = nht;
                    uniq_buf = nub;
                    cap = ncap;
                    mask = nmask;
                }
                break;
            }
            pos = (pos + 1) & mask;
        }
    }
    free(ht);

    if (uniq == 0) {
        free(uniq_buf);
        *out_tris = NULL;
        *out_count = 0;
        return;
    }

    uint32_t *res = (uint32_t *)arena_alloc(arena, uniq * sizeof(uint32_t));
    if (!res) {
        free(uniq_buf);
        *out_tris = NULL;
        *out_count = 0;
        return;
    }

    if (uniq <= 64) {
        memcpy(res, uniq_buf, uniq * sizeof(uint32_t));
        for (size_t i = 1; i < uniq; i++) {
            uint32_t v = res[i];
            size_t j = i;
            while (j > 0 && res[j - 1] > v) {
                res[j] = res[j - 1];
                j--;
            }
            res[j] = v;
        }
    } else {
        uint32_t *scratch = (uint32_t *)malloc(uniq * sizeof(uint32_t));
        if (!scratch) {
            free(uniq_buf);
            *out_tris = NULL;
            *out_count = 0;
            return;
        }
        radix_pass_u32(uniq_buf, scratch, uniq, 0);
        radix_pass_u32(scratch, uniq_buf, uniq, 8);
        radix_pass_u32(uniq_buf, res, uniq, 16);
        free(scratch);
    }

    free(uniq_buf);
    *out_tris = res;
    *out_count = (uint32_t)uniq;
}

/* ---------- Split-Identifier BM25 Tokenizer (Hash-Deduped) ---------- */

typedef struct {
    uint64_t hash;
    char    *term;
    uint32_t tf;
} TokSlot;

typedef struct {
    TokSlot *slots;
    uint32_t cap;
    uint32_t uniq;
    uint32_t total_tokens;
} TokMap;

static void tokmap_init(TokMap *m, size_t hint_len) {
    uint32_t cap = 64;
    uint32_t want = (hint_len > 2048) ? 2048 : 256;
    while (cap < want) cap <<= 1;
    m->slots = (TokSlot *)calloc(cap, sizeof(TokSlot));
    m->cap = cap;
    m->uniq = 0;
    m->total_tokens = 0;
}

static void tokmap_grow(TokMap *m) {
    uint32_t ncap = m->cap * 2;
    TokSlot *ns = (TokSlot *)calloc(ncap, sizeof(TokSlot));
    if (!ns) return;
    uint32_t mask = ncap - 1;
    for (uint32_t i = 0; i < m->cap; i++) {
        if (!m->slots[i].term) continue;
        uint32_t pos = (uint32_t)m->slots[i].hash & mask;
        while (ns[pos].term) pos = (pos + 1) & mask;
        ns[pos] = m->slots[i];
    }
    free(m->slots);
    m->slots = ns;
    m->cap = ncap;
}

static void tokmap_push(TokMap *m, Arena *arena, const char *s, size_t len) {
    if (len < 2 || len > 64) return;
    char lbuf[65];
    bool has_alpha = false;
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) has_alpha = true;
        lbuf[i] = (char)tolower(c);
    }
    if (!has_alpha) return;
    lbuf[len] = '\0';

    m->total_tokens++;
    uint64_t h = th_hash64(lbuf, len);
    uint32_t mask = m->cap - 1;
    uint32_t pos = (uint32_t)h & mask;
    for (;;) {
        TokSlot *sl = &m->slots[pos];
        if (!sl->term) {
            char *copy = (char *)arena_alloc(arena, len + 1);
            if (!copy) return;
            memcpy(copy, lbuf, len + 1);
            sl->hash = h;
            sl->term = copy;
            sl->tf = 1;
            m->uniq++;
            if (m->uniq * 2 >= m->cap) tokmap_grow(m);
            return;
        }
        if (sl->hash == h && strcmp(sl->term, lbuf) == 0) {
            if (sl->tf < 65535u) sl->tf++;
            return;
        }
        pos = (pos + 1) & mask;
    }
}

static void emit_split_identifier(TokMap *m, Arena *arena, const char *tok, size_t len) {
    if (len < 2) return;
    size_t start = 0;
    int sub_count = 0;
    for (size_t i = 0; i <= len; i++) {
        bool sep = (i == len) || (tok[i] == '_');
        bool camel = (!sep && i > start &&
                      islower((unsigned char)tok[i - 1]) &&
                      isupper((unsigned char)tok[i]));
        bool acronym_end = (!sep && i > start + 1 && i + 1 < len &&
                            isupper((unsigned char)tok[i - 1]) &&
                            isupper((unsigned char)tok[i]) &&
                            islower((unsigned char)tok[i + 1]));
        if (sep || camel || acronym_end) {
            size_t sub_len = i - start;
            if (sub_len >= 2) {
                tokmap_push(m, arena, tok + start, sub_len);
                sub_count++;
            }
            start = sep ? (i + 1) : i;
        }
    }
    if (sub_count > 1 && len <= 48) {
        tokmap_push(m, arena, tok, len);
    }
}

static void tokenize_buffer(const char *rel_path, const uint8_t *buf, size_t len,
                            Arena *arena, char ***out_terms, uint16_t **out_tfs,
                            uint32_t *out_count, uint32_t *out_token_len) {
    TokMap tm;
    tokmap_init(&tm, len);

    /* Include path segments as high-signal lexical tokens */
    if (rel_path) {
        size_t plen = strlen(rel_path);
        size_t i = 0;
        while (i < plen) {
            while (i < plen && !isalnum((unsigned char)rel_path[i])) i++;
            size_t s = i;
            while (i < plen && (isalnum((unsigned char)rel_path[i]) || rel_path[i] == '_')) i++;
            if (i > s) emit_split_identifier(&tm, arena, rel_path + s, i - s);
        }
    }

    size_t i = 0;
    while (i < len) {
        while (i < len && !(isalnum((unsigned char)buf[i]) || buf[i] == '_')) i++;
        size_t s = i;
        while (i < len && (isalnum((unsigned char)buf[i]) || buf[i] == '_')) i++;
        if (i > s) {
            emit_split_identifier(&tm, arena, (const char *)(buf + s), i - s);
        }
    }

    *out_token_len = tm.total_tokens;
    if (tm.uniq == 0) {
        *out_terms = NULL;
        *out_tfs = NULL;
        *out_count = 0;
        free(tm.slots);
        return;
    }

    char **terms = (char **)arena_alloc(arena, tm.uniq * sizeof(char *));
    uint16_t *tfs = (uint16_t *)arena_alloc(arena, tm.uniq * sizeof(uint16_t));
    uint32_t w = 0;
    for (uint32_t k = 0; k < tm.cap; k++) {
        if (!tm.slots[k].term) continue;
        terms[w] = tm.slots[k].term;
        tfs[w] = (uint16_t)tm.slots[k].tf;
        w++;
    }

    free(tm.slots);
    *out_terms = terms;
    *out_tfs = tfs;
    *out_count = w;
}

uint32_t th_tokenize_query(const char *query, Arena *arena, char ***out_terms) {
    if (!query) {
        *out_terms = NULL;
        return 0;
    }
    char **terms = NULL;
    uint16_t *tfs = NULL;
    uint32_t count = 0, tok_len = 0;
    tokenize_buffer(NULL, (const uint8_t *)query, strlen(query),
                    arena, &terms, &tfs, &count, &tok_len);
    *out_terms = terms;
    return count;
}

/* ---------- Outline & Import Extraction ---------- */

typedef struct {
    ThParsedSymbol *syms;
    uint32_t        sym_count;
    uint32_t        sym_cap;
    ThParsedImport *imps;
    uint32_t        imp_count;
    uint32_t        imp_cap;
} ExtractAccum;

static void add_symbol(ExtractAccum *acc, uint8_t kind, const char *name, size_t nlen,
                       uint32_t sig_s, uint32_t sig_e, uint32_t body_s, uint32_t body_e,
                       uint32_t doc_s, uint16_t doc_l, uint8_t parent_idx) {
    if (nlen == 0) return;
    if (acc->sym_count == acc->sym_cap) {
        uint32_t nc = acc->sym_cap ? acc->sym_cap * 2 : 32;
        ThParsedSymbol *ns = (ThParsedSymbol *)realloc(acc->syms, nc * sizeof(ThParsedSymbol));
        if (!ns) return;
        acc->syms = ns;
        acc->sym_cap = nc;
    }
    ThParsedSymbol *s = &acc->syms[acc->sym_count++];
    memset(s, 0, sizeof(*s));
    size_t cpy = nlen < sizeof(s->name) - 1 ? nlen : sizeof(s->name) - 1;
    memcpy(s->name, name, cpy);
    s->name[cpy] = '\0';
    s->sig_start = sig_s;
    s->sig_end = sig_e;
    s->body_start = body_s;
    s->body_end = body_e;
    s->doc_start = doc_s;
    s->doc_len = doc_l;
    s->kind = kind;
    s->parent_sym_idx = parent_idx;
}

static void add_import(ExtractAccum *acc, const char *target, size_t tlen, uint16_t weight) {
    while (tlen > 0 && isspace((unsigned char)target[0])) { target++; tlen--; }
    while (tlen > 0 && isspace((unsigned char)target[tlen - 1])) tlen--;
    if (tlen == 0) return;
    if (acc->imp_count == acc->imp_cap) {
        uint32_t nc = acc->imp_cap ? acc->imp_cap * 2 : 16;
        ThParsedImport *ni = (ThParsedImport *)realloc(acc->imps, nc * sizeof(ThParsedImport));
        if (!ni) return;
        acc->imps = ni;
        acc->imp_cap = nc;
    }
    ThParsedImport *imp = &acc->imps[acc->imp_count++];
    size_t cpy = tlen < sizeof(imp->target) - 1 ? tlen : sizeof(imp->target) - 1;
    memcpy(imp->target, target, cpy);
    imp->target[cpy] = '\0';
    imp->weight = weight;
}

static bool is_ident_char(char c) {
    return isalnum((unsigned char)c) || c == '_';
}

static size_t skip_ws(const char *s, size_t pos, size_t end) {
    while (pos < end && (s[pos] == ' ' || s[pos] == '\t')) pos++;
    return pos;
}

static bool match_kw(const char *s, size_t pos, size_t end, const char *kw) {
    size_t kl = strlen(kw);
    if (pos + kl > end) return false;
    if (memcmp(s + pos, kw, kl) != 0) return false;
    if (pos + kl < end && is_ident_char(s[pos + kl])) return false;
    return true;
}

static uint32_t find_matching_brace(const char *s, size_t open_pos, size_t len) {
    int depth = 0;
    bool in_sq = false, in_dq = false, in_lc = false, in_bc = false;
    for (size_t i = open_pos; i < len; i++) {
        char c = s[i];
        char n = (i + 1 < len) ? s[i + 1] : 0;
        if (in_lc) {
            if (c == '\n') in_lc = false;
            continue;
        }
        if (in_bc) {
            if (c == '*' && n == '/') { in_bc = false; i++; }
            continue;
        }
        if (in_sq) {
            if (c == '\\') { i++; continue; }
            if (c == '\'') in_sq = false;
            continue;
        }
        if (in_dq) {
            if (c == '\\') { i++; continue; }
            if (c == '"') in_dq = false;
            continue;
        }
        if (c == '/' && n == '/') { in_lc = true; i++; continue; }
        if (c == '/' && n == '*') { in_bc = true; i++; continue; }
        if (c == '\'') { in_sq = true; continue; }
        if (c == '"') { in_dq = true; continue; }
        if (c == '{') depth++;
        else if (c == '}') {
            depth--;
            if (depth == 0) return (uint32_t)(i + 1);
        }
    }
    return (uint32_t)len;
}

/* ---------- Tree-sitter AST Extraction ---------- */

static const TSLanguage *select_ts_language(const char *rel_path, uint8_t lang_id) {
    switch (lang_id) {
        case TH_LANG_C:
            if (rel_path && (ends_with(rel_path, ".cpp") || ends_with(rel_path, ".cc") ||
                             ends_with(rel_path, ".cxx") || ends_with(rel_path, ".hpp") ||
                             ends_with(rel_path, ".hh") || ends_with(rel_path, ".hxx"))) {
                return tree_sitter_cpp();
            }
            return tree_sitter_c();
        case TH_LANG_PYTHON:
            return tree_sitter_python();
        case TH_LANG_JS_TS:
            if (rel_path && (ends_with(rel_path, ".tsx") || ends_with(rel_path, ".jsx"))) {
                return tree_sitter_tsx();
            }
            return tree_sitter_typescript();
        case TH_LANG_RUST:
            return tree_sitter_rust();
        case TH_LANG_GO:
            return tree_sitter_go();
        default:
            return NULL;
    }
}

static bool ts_node_is_comment(const char *type) {
    return strcmp(type, "comment") == 0 ||
           strcmp(type, "line_comment") == 0 ||
           strcmp(type, "block_comment") == 0;
}

static void add_trimmed_import(ExtractAccum *acc, const char *s, uint32_t start, uint32_t end, uint16_t w) {
    while (start < end && (s[start] == '"' || s[start] == '\'' || s[start] == '<' ||
                           isspace((unsigned char)s[start]))) {
        start++;
    }
    while (end > start && (s[end - 1] == '"' || s[end - 1] == '\'' || s[end - 1] == '>' ||
                           s[end - 1] == ';' || isspace((unsigned char)s[end - 1]))) {
        end--;
    }
    if (end > start) add_import(acc, s + start, end - start, w);
}

static TSNode ts_unwrap_c_declarator_name(TSNode decl) {
    for (int depth = 0; depth < 16 && !ts_node_is_null(decl); depth++) {
        const char *t = ts_node_type(decl);
        if (strcmp(t, "identifier") == 0 || strcmp(t, "field_identifier") == 0 ||
            strcmp(t, "type_identifier") == 0 || strcmp(t, "destructor_name") == 0 ||
            strcmp(t, "operator_name") == 0 || strcmp(t, "qualified_identifier") == 0) {
            return decl;
        }
        TSNode inner = ts_node_child_by_field_name(decl, "declarator", 10);
        if (!ts_node_is_null(inner)) {
            decl = inner;
            continue;
        }
        uint32_t nc = ts_node_named_child_count(decl);
        TSNode found = {0};
        for (uint32_t i = 0; i < nc; i++) {
            TSNode ch = ts_node_named_child(decl, i);
            const char *ct = ts_node_type(ch);
            if (strcmp(ct, "identifier") == 0 || strcmp(ct, "field_identifier") == 0 ||
                strcmp(ct, "qualified_identifier") == 0 || strcmp(ct, "function_declarator") == 0) {
                found = ch;
                break;
            }
        }
        decl = found;
    }
    return (TSNode){0};
}

static uint32_t trim_sig_end(const char *s, uint32_t start, uint32_t end) {
    while (end > start && (isspace((unsigned char)s[end - 1]) || s[end - 1] == ':')) {
        end--;
    }
    return end;
}

typedef struct {
    const char   *s;
    size_t        len;
    uint8_t       lang_id;
    ExtractAccum *acc;
} TsWalkCtx;

static void ts_walk_block(const TsWalkCtx *w, TSNode container, uint8_t parent_idx);

static void ts_emit_sym_from_nodes(const TsWalkCtx *w, uint8_t kind, TSNode name_node,
                                   uint32_t outer_start, TSNode full_node, TSNode body_node,
                                   uint32_t doc_start, uint32_t doc_end, bool has_doc,
                                   uint8_t parent_idx, uint8_t *out_idx) {
    if (ts_node_is_null(name_node)) return;
    uint32_t ns = ts_node_start_byte(name_node);
    uint32_t ne = ts_node_end_byte(name_node);
    if (ne <= ns || ne > w->len) return;

    uint32_t bs = outer_start;
    uint32_t be = ts_node_end_byte(full_node);
    uint32_t sig_e = !ts_node_is_null(body_node) ? ts_node_start_byte(body_node) : be;
    sig_e = trim_sig_end(w->s, bs, sig_e);
    if (sig_e <= bs) sig_e = be;

    /* For Python, fallback to leading string expression inside body if no # doc comment */
    if (!has_doc && w->lang_id == TH_LANG_PYTHON && !ts_node_is_null(body_node) &&
        ts_node_named_child_count(body_node) > 0) {
        TSNode first = ts_node_named_child(body_node, 0);
        if (strcmp(ts_node_type(first), "expression_statement") == 0 &&
            ts_node_named_child_count(first) > 0) {
            TSNode expr = ts_node_named_child(first, 0);
            if (strcmp(ts_node_type(expr), "string") == 0) {
                doc_start = ts_node_start_byte(expr);
                doc_end = ts_node_end_byte(expr);
                has_doc = true;
            }
        }
    }

    uint32_t ds = 0;
    uint16_t dl = 0;
    if (has_doc && doc_end > doc_start) {
        size_t d = doc_end - doc_start;
        ds = doc_start;
        dl = (d > 65535u) ? 65535u : (uint16_t)d;
    }

    uint8_t idx = (w->acc->sym_count < 250) ? (uint8_t)w->acc->sym_count : 0xFF;
    add_symbol(w->acc, kind, w->s + ns, ne - ns, bs, sig_e, bs, be, ds, dl, parent_idx);
    if (out_idx) *out_idx = idx;
}

static TSNode ts_find_c_func_decl_in_node(TSNode n, int depth) {
    if (ts_node_is_null(n) || depth > 4) return (TSNode){0};
    if (strcmp(ts_node_type(n), "function_declarator") == 0) return n;
    uint32_t nc = ts_node_named_child_count(n);
    for (uint32_t i = 0; i < nc; i++) {
        TSNode f = ts_find_c_func_decl_in_node(ts_node_named_child(n, i), depth + 1);
        if (!ts_node_is_null(f)) return f;
    }
    return (TSNode){0};
}

static bool ts_try_emit_c_recovered_fn(const TsWalkCtx *w, TSNode header_node, TSNode body_node,
                                       uint32_t outer_start, uint32_t doc_start,
                                       uint32_t doc_end, bool has_doc, uint8_t parent_idx) {
    if (w->lang_id != TH_LANG_C || ts_node_is_null(body_node) ||
        strcmp(ts_node_type(body_node), "compound_statement") != 0) {
        return false;
    }
    TSNode fdecl = ts_find_c_func_decl_in_node(header_node, 0);
    TSNode name = ts_unwrap_c_declarator_name(fdecl);
    if (ts_node_is_null(name)) return false;
    uint8_t kind = (parent_idx != 0xFF) ? TH_SYM_METHOD : TH_SYM_FUNCTION;
    ts_emit_sym_from_nodes(w, kind, name, outer_start, body_node, body_node,
                           doc_start, doc_end, has_doc, parent_idx, NULL);
    return true;
}

static void ts_handle_node(const TsWalkCtx *w, TSNode node, uint32_t outer_start,
                           uint32_t doc_start, uint32_t doc_end, bool has_doc,
                           uint8_t parent_idx) {
    const char *t = ts_node_type(node);

    /* Unwrap wrappers while preserving outer_start and doc comments */
    if (strcmp(t, "decorated_definition") == 0) {
        TSNode defn = ts_node_child_by_field_name(node, "definition", 10);
        if (!ts_node_is_null(defn)) {
            ts_handle_node(w, defn, outer_start, doc_start, doc_end, has_doc, parent_idx);
        }
        return;
    }
    if (strcmp(t, "export_statement") == 0) {
        TSNode src = ts_node_child_by_field_name(node, "source", 6);
        if (!ts_node_is_null(src)) {
            add_trimmed_import(w->acc, w->s, ts_node_start_byte(src), ts_node_end_byte(src), 100);
        }
        TSNode decl = ts_node_child_by_field_name(node, "declaration", 11);
        if (!ts_node_is_null(decl)) {
            ts_handle_node(w, decl, outer_start, doc_start, doc_end, has_doc, parent_idx);
        }
        return;
    }
    if (strcmp(t, "template_declaration") == 0) {
        uint32_t nc = ts_node_named_child_count(node);
        for (uint32_t i = 0; i < nc; i++) {
            TSNode ch = ts_node_named_child(node, i);
            if (strcmp(ts_node_type(ch), "template_parameter_list") != 0) {
                ts_handle_node(w, ch, outer_start, doc_start, doc_end, has_doc, parent_idx);
            }
        }
        return;
    }
    if (strcmp(t, "preproc_ifdef") == 0 || strcmp(t, "preproc_if") == 0 ||
        strcmp(t, "preproc_else") == 0 || strcmp(t, "preproc_elif") == 0 ||
        strcmp(t, "linkage_specification") == 0 || strcmp(t, "namespace_definition") == 0 ||
        strcmp(t, "declaration_list") == 0) {
        TSNode body = ts_node_child_by_field_name(node, "body", 4);
        ts_walk_block(w, ts_node_is_null(body) ? node : body, parent_idx);
        return;
    }

    /* Imports */
    if (strcmp(t, "preproc_include") == 0) {
        TSNode path = ts_node_child_by_field_name(node, "path", 4);
        if (!ts_node_is_null(path)) {
            add_trimmed_import(w->acc, w->s, ts_node_start_byte(path), ts_node_end_byte(path), 100);
        }
        return;
    }
    if (strcmp(t, "import_statement") == 0) {
        if (w->lang_id == TH_LANG_JS_TS) {
            TSNode src = ts_node_child_by_field_name(node, "source", 6);
            if (!ts_node_is_null(src)) {
                add_trimmed_import(w->acc, w->s, ts_node_start_byte(src), ts_node_end_byte(src), 100);
            }
        } else if (w->lang_id == TH_LANG_PYTHON) {
            uint32_t nc = ts_node_named_child_count(node);
            for (uint32_t i = 0; i < nc; i++) {
                TSNode ch = ts_node_named_child(node, i);
                const char *ct = ts_node_type(ch);
                if (strcmp(ct, "dotted_name") == 0) {
                    add_trimmed_import(w->acc, w->s, ts_node_start_byte(ch), ts_node_end_byte(ch), 100);
                } else if (strcmp(ct, "aliased_import") == 0) {
                    TSNode nm = ts_node_child_by_field_name(ch, "name", 4);
                    if (!ts_node_is_null(nm)) {
                        add_trimmed_import(w->acc, w->s, ts_node_start_byte(nm), ts_node_end_byte(nm), 100);
                    }
                }
            }
        }
        return;
    }
    if (strcmp(t, "import_from_statement") == 0) {
        TSNode mod = ts_node_child_by_field_name(node, "module_name", 11);
        if (!ts_node_is_null(mod)) {
            add_trimmed_import(w->acc, w->s, ts_node_start_byte(mod), ts_node_end_byte(mod), 100);
        }
        return;
    }
    if (strcmp(t, "use_declaration") == 0) {
        TSNode arg = ts_node_child_by_field_name(node, "argument", 8);
        if (!ts_node_is_null(arg)) {
            uint32_t as = ts_node_start_byte(arg);
            uint32_t ae = ts_node_end_byte(arg);
            add_trimmed_import(w->acc, w->s, as, ae, 90);
            /* Also emit module path without trailing ::Item or ::{...} and without crate::/self::/super:: */
            uint32_t ms = as;
            if (ae - ms > 7 && strncmp(w->s + ms, "crate::", 7) == 0) ms += 7;
            else if (ae - ms > 6 && strncmp(w->s + ms, "self::", 6) == 0) ms += 6;
            else if (ae - ms > 7 && strncmp(w->s + ms, "super::", 7) == 0) ms += 7;
            uint32_t me = ae;
            for (uint32_t k = ae; k > ms + 1; k--) {
                if (w->s[k - 2] == ':' && w->s[k - 1] == ':') {
                    me = k - 2;
                    break;
                }
            }
            if (me > ms) add_trimmed_import(w->acc, w->s, ms, me, 90);
        }
        return;
    }
    if (strcmp(t, "import_declaration") == 0 && w->lang_id == TH_LANG_GO) {
        uint32_t nc = ts_node_named_child_count(node);
        for (uint32_t i = 0; i < nc; i++) {
            TSNode ch = ts_node_named_child(node, i);
            const char *ct = ts_node_type(ch);
            if (strcmp(ct, "import_spec") == 0) {
                TSNode p = ts_node_child_by_field_name(ch, "path", 4);
                if (!ts_node_is_null(p)) {
                    add_trimmed_import(w->acc, w->s, ts_node_start_byte(p), ts_node_end_byte(p), 100);
                }
            } else if (strcmp(ct, "import_spec_list") == 0) {
                uint32_t sc = ts_node_named_child_count(ch);
                for (uint32_t j = 0; j < sc; j++) {
                    TSNode sp = ts_node_named_child(ch, j);
                    if (strcmp(ts_node_type(sp), "import_spec") == 0) {
                        TSNode p = ts_node_child_by_field_name(sp, "path", 4);
                        if (!ts_node_is_null(p)) {
                            add_trimmed_import(w->acc, w->s, ts_node_start_byte(p), ts_node_end_byte(p), 100);
                        }
                    }
                }
            }
        }
        return;
    }

    /* Functions & Methods */
    if (strcmp(t, "function_definition") == 0 || strcmp(t, "function_declaration") == 0 ||
        strcmp(t, "generator_function_declaration") == 0 || strcmp(t, "function_item") == 0 ||
        strcmp(t, "method_definition") == 0 || strcmp(t, "method_declaration") == 0) {
        uint8_t kind = (parent_idx != 0xFF || strcmp(t, "method_definition") == 0 ||
                        strcmp(t, "method_declaration") == 0)
                           ? TH_SYM_METHOD
                           : TH_SYM_FUNCTION;
        TSNode body = ts_node_child_by_field_name(node, "body", 4);
        TSNode name = ts_node_child_by_field_name(node, "name", 4);
        if (ts_node_is_null(name)) {
            TSNode decl = ts_node_child_by_field_name(node, "declarator", 10);
            name = ts_unwrap_c_declarator_name(decl);
        }
        ts_emit_sym_from_nodes(w, kind, name, outer_start, node, body,
                               doc_start, doc_end, has_doc, parent_idx, NULL);
        return;
    }

    /* TS/JS const foo = (...) => { ... } */
    if (strcmp(t, "lexical_declaration") == 0 && w->lang_id == TH_LANG_JS_TS) {
        uint32_t nc = ts_node_named_child_count(node);
        for (uint32_t i = 0; i < nc; i++) {
            TSNode ch = ts_node_named_child(node, i);
            if (strcmp(ts_node_type(ch), "variable_declarator") != 0) continue;
            TSNode val = ts_node_child_by_field_name(ch, "value", 5);
            if (ts_node_is_null(val)) continue;
            const char *vt = ts_node_type(val);
            if (strcmp(vt, "arrow_function") == 0 || strcmp(vt, "function_expression") == 0 ||
                strcmp(vt, "function") == 0) {
                TSNode name = ts_node_child_by_field_name(ch, "name", 4);
                TSNode body = ts_node_child_by_field_name(val, "body", 4);
                ts_emit_sym_from_nodes(w, TH_SYM_FUNCTION, name, outer_start, node, body,
                                       doc_start, doc_end, has_doc, parent_idx, NULL);
            }
        }
        return;
    }

    /* Classes, Structs, Interfaces, Traits, Enums, Modules */
    if (strcmp(t, "class_definition") == 0 || strcmp(t, "class_declaration") == 0 ||
        strcmp(t, "abstract_class_declaration") == 0 || strcmp(t, "class_specifier") == 0 ||
        strcmp(t, "struct_specifier") == 0 || strcmp(t, "struct_item") == 0 ||
        strcmp(t, "interface_declaration") == 0 || strcmp(t, "trait_item") == 0 ||
        strcmp(t, "enum_specifier") == 0 || strcmp(t, "enum_item") == 0 ||
        strcmp(t, "enum_declaration") == 0 || strcmp(t, "mod_item") == 0) {
        TSNode body = ts_node_child_by_field_name(node, "body", 4);
        /* In C/C++, skip forward/variable declarations like `struct stat s;` */
        if ((strcmp(t, "struct_specifier") == 0 || strcmp(t, "class_specifier") == 0 ||
             strcmp(t, "enum_specifier") == 0) && ts_node_is_null(body)) {
            return;
        }
        uint8_t kind = TH_SYM_CLASS;
        if (strcmp(t, "struct_specifier") == 0 || strcmp(t, "struct_item") == 0) kind = TH_SYM_STRUCT;
        else if (strcmp(t, "interface_declaration") == 0) kind = TH_SYM_INTERFACE;
        else if (strcmp(t, "trait_item") == 0) kind = TH_SYM_TRAIT;
        else if (strncmp(t, "enum_", 5) == 0) kind = TH_SYM_ENUM;
        else if (strcmp(t, "mod_item") == 0) kind = TH_SYM_MODULE;

        TSNode name = ts_node_child_by_field_name(node, "name", 4);
        if (strcmp(t, "mod_item") == 0 && ts_node_is_null(body) && !ts_node_is_null(name)) {
            add_trimmed_import(w->acc, w->s, ts_node_start_byte(name), ts_node_end_byte(name), 100);
        }
        uint8_t new_idx = parent_idx;
        ts_emit_sym_from_nodes(w, kind, name, outer_start, node, body,
                               doc_start, doc_end, has_doc, parent_idx, &new_idx);
        if (!ts_node_is_null(body)) {
            ts_walk_block(w, body, new_idx);
        }
        return;
    }

    /* Rust impl_item */
    if (strcmp(t, "impl_item") == 0) {
        TSNode body = ts_node_child_by_field_name(node, "body", 4);
        TSNode ty = ts_node_child_by_field_name(node, "type", 4);
        uint8_t new_idx = parent_idx;
        ts_emit_sym_from_nodes(w, TH_SYM_STRUCT, ty, outer_start, node, body,
                               doc_start, doc_end, has_doc, parent_idx, &new_idx);
        if (!ts_node_is_null(body)) {
            ts_walk_block(w, body, new_idx);
        }
        return;
    }

    /* C/C++ typedefs & top-level declarations wrapping struct/enum */
    if (strcmp(t, "type_definition") == 0) {
        TSNode ty = ts_node_child_by_field_name(node, "type", 4);
        TSNode body = ts_node_is_null(ty) ? (TSNode){0} : ts_node_child_by_field_name(ty, "body", 4);
        if (!ts_node_is_null(ty) && !ts_node_is_null(body)) {
            const char *tyt = ts_node_type(ty);
            uint8_t kind = (strcmp(tyt, "enum_specifier") == 0) ? TH_SYM_ENUM : TH_SYM_STRUCT;
            TSNode name = ts_node_child_by_field_name(node, "declarator", 10);
            if (ts_node_is_null(name)) name = ts_node_child_by_field_name(ty, "name", 4);
            name = ts_unwrap_c_declarator_name(name);
            uint8_t new_idx = parent_idx;
            ts_emit_sym_from_nodes(w, kind, name, outer_start, node, body,
                                   doc_start, doc_end, has_doc, parent_idx, &new_idx);
            ts_walk_block(w, body, new_idx);
        } else {
            TSNode decl = ts_node_child_by_field_name(node, "declarator", 10);
            TSNode name = ts_unwrap_c_declarator_name(decl);
            ts_emit_sym_from_nodes(w, TH_SYM_TYPE, name, outer_start, node, (TSNode){0},
                                   doc_start, doc_end, has_doc, parent_idx, NULL);
        }
        return;
    }

    /* Type aliases & constants */
    if (strcmp(t, "type_alias_declaration") == 0 || strcmp(t, "type_item") == 0) {
        TSNode name = ts_node_child_by_field_name(node, "name", 4);
        ts_emit_sym_from_nodes(w, TH_SYM_TYPE, name, outer_start, node, (TSNode){0},
                               doc_start, doc_end, has_doc, parent_idx, NULL);
        return;
    }
    if (strcmp(t, "const_item") == 0 && parent_idx == 0xFF) {
        TSNode name = ts_node_child_by_field_name(node, "name", 4);
        ts_emit_sym_from_nodes(w, TH_SYM_CONST, name, outer_start, node, (TSNode){0},
                               doc_start, doc_end, has_doc, parent_idx, NULL);
        return;
    }

    /* Go type_declaration -> type_spec */
    if (strcmp(t, "type_declaration") == 0 && w->lang_id == TH_LANG_GO) {
        uint32_t nc = ts_node_named_child_count(node);
        for (uint32_t i = 0; i < nc; i++) {
            TSNode ch = ts_node_named_child(node, i);
            if (strcmp(ts_node_type(ch), "type_spec") != 0) continue;
            TSNode name = ts_node_child_by_field_name(ch, "name", 4);
            TSNode ty = ts_node_child_by_field_name(ch, "type", 4);
            uint8_t kind = TH_SYM_TYPE;
            if (!ts_node_is_null(ty)) {
                const char *tyt = ts_node_type(ty);
                if (strcmp(tyt, "struct_type") == 0) kind = TH_SYM_STRUCT;
                else if (strcmp(tyt, "interface_type") == 0) kind = TH_SYM_INTERFACE;
            }
            ts_emit_sym_from_nodes(w, kind, name, outer_start, ch, ty,
                                   doc_start, doc_end, has_doc, parent_idx, NULL);
        }
        return;
    }

    /* C/C++ top-level declaration wrapping struct/class/enum definition */
    if (strcmp(t, "declaration") == 0 && w->lang_id == TH_LANG_C && parent_idx == 0xFF) {
        TSNode ty = ts_node_child_by_field_name(node, "type", 4);
        if (!ts_node_is_null(ty)) {
            const char *tyt = ts_node_type(ty);
            if (strcmp(tyt, "struct_specifier") == 0 || strcmp(tyt, "class_specifier") == 0 ||
                strcmp(tyt, "enum_specifier") == 0) {
                ts_handle_node(w, ty, outer_start, doc_start, doc_end, has_doc, parent_idx);
            }
        }
        return;
    }

    /* Recover from local syntax errors by walking children (ts_walk_block recovers split C headers) */
    if (strcmp(t, "ERROR") == 0) {
        ts_walk_block(w, node, parent_idx);
    }
}

static void ts_walk_block(const TsWalkCtx *w, TSNode container, uint8_t parent_idx) {
    uint32_t nc = ts_node_named_child_count(container);
    bool has_doc = false;
    uint32_t doc_start = 0, doc_end = 0;

    for (uint32_t i = 0; i < nc; i++) {
        TSNode ch = ts_node_named_child(container, i);
        const char *ct = ts_node_type(ch);
        if (ts_node_is_comment(ct)) {
            uint32_t cs = ts_node_start_byte(ch);
            uint32_t ce = ts_node_end_byte(ch);
            if (!has_doc) {
                doc_start = cs;
                has_doc = true;
            }
            doc_end = ce;
            continue;
        }
        /* Handle C/C++ macro-annotated headers where Tree-sitter splits header + {body} */
        if (w->lang_id == TH_LANG_C && i + 1 < nc &&
            (strcmp(ct, "ERROR") == 0 || strcmp(ct, "function_declarator") == 0 ||
             strcmp(ct, "pointer_declarator") == 0 || strcmp(ct, "declaration") == 0)) {
            TSNode next_ch = ts_node_named_child(container, i + 1);
            if (ts_try_emit_c_recovered_fn(w, ch, next_ch, ts_node_start_byte(ch),
                                           doc_start, doc_end, has_doc, parent_idx)) {
                has_doc = false;
                i++;
                continue;
            }
        }
        ts_handle_node(w, ch, ts_node_start_byte(ch), doc_start, doc_end, has_doc, parent_idx);
        has_doc = false;
    }
}

struct ThExtractCtx {
    TSParser *parser;
};

ThExtractCtx *th_extract_ctx_new(void) {
    ThExtractCtx *ctx = (ThExtractCtx *)calloc(1, sizeof(ThExtractCtx));
    if (ctx) ctx->parser = ts_parser_new();
    return ctx;
}

void th_extract_ctx_free(ThExtractCtx *ctx) {
    if (!ctx) return;
    if (ctx->parser) ts_parser_delete(ctx->parser);
    free(ctx);
}

static bool extract_with_treesitter(ThExtractCtx *ctx, const char *rel_path, uint8_t lang_id,
                                    const char *s, size_t len, ExtractAccum *acc) {
    const TSLanguage *ts_lang = select_ts_language(rel_path, lang_id);
    if (!ts_lang) return false;

    TSParser *parser = (ctx && ctx->parser) ? ctx->parser : ts_parser_new();
    if (!parser) return false;
    bool owns_parser = !(ctx && ctx->parser);

    ts_parser_reset(parser);
    if (!ts_parser_set_language(parser, ts_lang)) {
        if (owns_parser) ts_parser_delete(parser);
        return false;
    }

    TSTree *tree = ts_parser_parse_string(parser, NULL, s, (uint32_t)len);
    if (!tree) {
        if (owns_parser) ts_parser_delete(parser);
        return false;
    }

    TSNode root = ts_tree_root_node(tree);
    TsWalkCtx w = { .s = s, .len = len, .lang_id = lang_id, .acc = acc };
    ts_walk_block(&w, root, 0xFF);

    ts_tree_delete(tree);
    if (owns_parser) ts_parser_delete(parser);
    return true;
}

static void extract_quoted_or_angle(ExtractAccum *acc, const char *s, size_t pos, size_t end, uint16_t w) {
    for (size_t i = pos; i < end; i++) {
        if (s[i] == '"' || s[i] == '\'' || s[i] == '<') {
            char close = (s[i] == '<') ? '>' : s[i];
            size_t start = i + 1;
            size_t j = start;
            while (j < end && s[j] != close) j++;
            if (j < end && j > start) {
                add_import(acc, s + start, j - start, w);
            }
            return;
        }
    }
}

static void extract_brace_lang(const char *s, size_t len, uint8_t lang_id, ExtractAccum *acc) {
    size_t pos = 0;
    int brace_depth = 0;
    bool in_block_comment = false;
    size_t doc_start = 0, doc_end = 0;
    bool has_doc = false;
    uint8_t container_idx = 0xFF;
    int container_depth = -1;

    while (pos < len) {
        size_t line_start = pos;
        size_t line_end = pos;
        while (line_end < len && s[line_end] != '\n') line_end++;
        size_t next_pos = (line_end < len) ? line_end + 1 : len;

        size_t p = skip_ws(s, line_start, line_end);
        if (p == line_end) {
            has_doc = false;
            pos = next_pos;
            continue;
        }

        /* Comment tracking */
        if (in_block_comment) {
            doc_end = line_end;
            for (size_t i = p; i + 1 < line_end; i++) {
                if (s[i] == '*' && s[i + 1] == '/') {
                    in_block_comment = false;
                    break;
                }
            }
            pos = next_pos;
            continue;
        }
        if (p + 1 < line_end && s[p] == '/' && s[p + 1] == '/') {
            if (!has_doc) { doc_start = p; has_doc = true; }
            doc_end = line_end;
            pos = next_pos;
            continue;
        }
        if (p + 1 < line_end && s[p] == '/' && s[p + 1] == '*') {
            doc_start = p;
            doc_end = line_end;
            has_doc = true;
            bool closed = false;
            for (size_t i = p + 2; i + 1 < line_end; i++) {
                if (s[i] == '*' && s[i + 1] == '/') { closed = true; break; }
            }
            if (!closed) in_block_comment = true;
            pos = next_pos;
            continue;
        }

        /* Import scanning at top level */
        if (brace_depth == 0) {
            if (lang_id == TH_LANG_C && s[p] == '#') {
                size_t q = skip_ws(s, p + 1, line_end);
                if (match_kw(s, q, line_end, "include")) {
                    extract_quoted_or_angle(acc, s, q + 7, line_end, 100);
                }
            } else if (lang_id == TH_LANG_JS_TS &&
                       (match_kw(s, p, line_end, "import") || match_kw(s, p, line_end, "export"))) {
                if (memmem(s + p, line_end - p, "from", 4) || match_kw(s, p, line_end, "import")) {
                    extract_quoted_or_angle(acc, s, p, line_end, 100);
                }
            } else if (lang_id == TH_LANG_RUST && match_kw(s, p, line_end, "use")) {
                size_t q = skip_ws(s, p + 3, line_end);
                size_t e = q;
                while (e < line_end && s[e] != ';' && s[e] != '{') e++;
                if (e > q) add_import(acc, s + q, e - q, 90);
            } else if (lang_id == TH_LANG_GO && match_kw(s, p, line_end, "import")) {
                extract_quoted_or_angle(acc, s, p + 6, line_end, 100);
            } else if (lang_id == TH_LANG_ZIG && memmem(s + p, line_end - p, "@import", 7)) {
                extract_quoted_or_angle(acc, s, p, line_end, 100);
            }
        }

        /* Symbol outline detection at depth 0 or 1 */
        if (brace_depth <= 1) {
            size_t q = p;
            /* Skip visibility/qualifier prefixes */
            bool advanced = true;
            while (advanced && q < line_end) {
                advanced = false;
                const char *quals[] = {"pub", "export", "async", "static", "inline", "extern", "const"};
                for (size_t k = 0; k < sizeof(quals) / sizeof(quals[0]); k++) {
                    if (match_kw(s, q, line_end, quals[k])) {
                        size_t kl = strlen(quals[k]);
                        q = skip_ws(s, q + kl, line_end);
                        if (q < line_end && s[q] == '(') {
                            while (q < line_end && s[q] != ')') q++;
                            if (q < line_end) q = skip_ws(s, q + 1, line_end);
                        }
                        advanced = true;
                        break;
                    }
                }
            }

            uint8_t sym_kind = 0xFF;
            size_t name_s = 0, name_e = 0;
            bool is_container = false;

            if (match_kw(s, q, line_end, "struct") && brace_depth == 0) {
                sym_kind = TH_SYM_STRUCT; is_container = true;
                name_s = skip_ws(s, q + 6, line_end);
            } else if (match_kw(s, q, line_end, "class") && brace_depth == 0) {
                sym_kind = TH_SYM_CLASS; is_container = true;
                name_s = skip_ws(s, q + 5, line_end);
            } else if (match_kw(s, q, line_end, "interface") && brace_depth == 0) {
                sym_kind = TH_SYM_INTERFACE; is_container = true;
                name_s = skip_ws(s, q + 9, line_end);
            } else if (match_kw(s, q, line_end, "trait") && brace_depth == 0) {
                sym_kind = TH_SYM_TRAIT; is_container = true;
                name_s = skip_ws(s, q + 5, line_end);
            } else if (match_kw(s, q, line_end, "enum") && brace_depth == 0) {
                sym_kind = TH_SYM_ENUM; is_container = true;
                name_s = skip_ws(s, q + 4, line_end);
            } else if (match_kw(s, q, line_end, "fn") || match_kw(s, q, line_end, "func") ||
                       match_kw(s, q, line_end, "function")) {
                size_t kl = match_kw(s, q, line_end, "fn") ? 2 :
                            (match_kw(s, q, line_end, "func") ? 4 : 8);
                sym_kind = (brace_depth > 0) ? TH_SYM_METHOD : TH_SYM_FUNCTION;
                size_t after = skip_ws(s, q + kl, line_end);
                /* Go receiver: func (r *Recv) Name(...) */
                if (after < line_end && s[after] == '(') {
                    while (after < line_end && s[after] != ')') after++;
                    if (after < line_end) after = skip_ws(s, after + 1, line_end);
                    sym_kind = TH_SYM_METHOD;
                }
                name_s = after;
            } else if (lang_id == TH_LANG_C && brace_depth == 0) {
                /* Heuristic C top-level function definition: single-line or return-type-on-prev-line */
                const char *paren = (const char *)memchr(s + q, '(', line_end - q);
                const char *semi = (const char *)memchr(s + q, ';', line_end - q);
                if (paren && !semi && s[q] != '#' && s[q] != '/') {
                    size_t pidx = (size_t)(paren - s);
                    size_t b = pidx;
                    while (b > q && isspace((unsigned char)s[b - 1])) b--;
                    size_t a = b;
                    while (a > q && is_ident_char(s[a - 1])) a--;
                    bool col0_name = (a == line_start && line_start > 0);
                    if (b > a && (a > q || col0_name)) {
                        /* Ensure there is a `{` within header window before any `;` */
                        size_t look = pidx;
                        size_t look_lim = (line_end + 512 < len) ? line_end + 512 : len;
                        bool found_brace = false;
                        while (look < look_lim) {
                            if (s[look] == ';') break;
                            if (s[look] == '{') { found_brace = true; break; }
                            look++;
                        }
                        if (found_brace) {
                            sym_kind = TH_SYM_FUNCTION;
                            name_s = a;
                            name_e = b;
                        }
                    }
                }
            }

            if (sym_kind != 0xFF) {
                if (name_e == 0) {
                    name_e = name_s;
                    while (name_e < line_end && is_ident_char(s[name_e])) name_e++;
                }
                if (name_e > name_s) {
                    /* Find opening brace if present within header */
                    size_t sig_e = line_end;
                    size_t body_e = line_end;
                    size_t look = p;
                    size_t look_lim = (line_end + 512 < len) ? line_end + 512 : len;
                    bool is_forward_decl = false;
                    while (look < look_lim) {
                        if (s[look] == '{') {
                            sig_e = look;
                            body_e = find_matching_brace(s, look, len);
                            break;
                        }
                        if (s[look] == ';') {
                            if (is_container) is_forward_decl = true;
                            sig_e = look + 1;
                            body_e = look + 1;
                            break;
                        }
                        look++;
                    }
                    if (!is_forward_decl) {
                        uint16_t dl = 0;
                        uint32_t ds = 0;
                        if (has_doc && doc_end > doc_start) {
                            size_t d = doc_end - doc_start;
                            ds = (uint32_t)doc_start;
                            dl = (d > 65535u) ? 65535u : (uint16_t)d;
                        }
                        uint8_t parent = (brace_depth > 0 && container_idx != 0xFF) ? container_idx : 0xFF;
                        uint8_t new_idx = (acc->sym_count < 250) ? (uint8_t)acc->sym_count : 0xFF;
                        add_symbol(acc, sym_kind, s + name_s, name_e - name_s,
                                   (uint32_t)p, (uint32_t)sig_e,
                                   (uint32_t)p, (uint32_t)body_e,
                                   ds, dl, parent);
                        if (is_container && new_idx != 0xFF) {
                            container_idx = new_idx;
                            container_depth = brace_depth + 1;
                        }
                    }
                }
            }
        }

        /* Update brace depth across current line (ignoring strings/line comments) */
        bool in_sq = false, in_dq = false;
        for (size_t i = p; i < line_end; i++) {
            char c = s[i];
            char n = (i + 1 < line_end) ? s[i + 1] : 0;
            if (!in_sq && !in_dq && c == '/' && n == '/') break;
            if (!in_sq && !in_dq && c == '/' && n == '*') {
                in_block_comment = true;
                i++;
                continue;
            }
            if (in_block_comment) {
                if (c == '*' && n == '/') { in_block_comment = false; i++; }
                continue;
            }
            if (in_sq) { if (c == '\\') i++; else if (c == '\'') in_sq = false; continue; }
            if (in_dq) { if (c == '\\') i++; else if (c == '"') in_dq = false; continue; }
            if (c == '\'') in_sq = true;
            else if (c == '"') in_dq = true;
            else if (c == '{') brace_depth++;
            else if (c == '}') {
                if (brace_depth > 0) brace_depth--;
                if (brace_depth < container_depth) {
                    container_idx = 0xFF;
                    container_depth = -1;
                }
            }
        }

        has_doc = false;
        pos = next_pos;
    }
}

int th_extract_file_with_ctx(
    ThExtractCtx *ctx,
    const char *rel_path,
    uint8_t lang_id,
    uint8_t flags,
    const uint8_t *buf,
    size_t len,
    Arena *arena,
    ThExtractedFile *out
) {
    memset(out, 0, sizeof(*out));

    uint32_t lines = (len > 0) ? 1 : 0;
    for (size_t i = 0; i < len; i++) {
        if (buf[i] == '\n') lines++;
    }
    out->line_count = lines;

    extract_trigrams(buf, len, arena, &out->trigrams, &out->trigram_count);
    tokenize_buffer(rel_path, buf, len, arena,
                    &out->terms, &out->term_tfs, &out->term_count, &out->token_len);

    ExtractAccum acc = {0};
    bool skip_ast = ((flags & TH_FLAG_GENERATED) != 0 && len > 128u * 1024u);
    if (!skip_ast) {
        if (!extract_with_treesitter(ctx, rel_path, lang_id, (const char *)buf, len, &acc)) {
            if (lang_id == TH_LANG_ZIG) {
                extract_brace_lang((const char *)buf, len, lang_id, &acc);
            }
        }
    }

    if (acc.sym_count > 0) {
        out->symbols = (ThParsedSymbol *)arena_alloc(arena, acc.sym_count * sizeof(ThParsedSymbol));
        if (out->symbols) memcpy(out->symbols, acc.syms, acc.sym_count * sizeof(ThParsedSymbol));
        out->sym_count = acc.sym_count;
    }
    if (acc.imp_count > 0) {
        out->imports = (ThParsedImport *)arena_alloc(arena, acc.imp_count * sizeof(ThParsedImport));
        if (out->imports) memcpy(out->imports, acc.imps, acc.imp_count * sizeof(ThParsedImport));
        out->import_count = acc.imp_count;
    }

    free(acc.syms);
    free(acc.imps);
    return 0;
}

int th_extract_file(
    const char *rel_path,
    uint8_t lang_id,
    const uint8_t *buf,
    size_t len,
    Arena *arena,
    ThExtractedFile *out
) {
    return th_extract_file_with_ctx(NULL, rel_path, lang_id, th_detect_file_flags(rel_path),
                                    buf, len, arena, out);
}
