#include "arena.h"
#include "extract.h"
#include "format.h"
#include "hash.h"
#include "index.h"
#include "json.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <poll.h>
#include <stdalign.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

/* ---------- Dynamic Buffer Helpers ---------- */

typedef struct {
    uint8_t *data;
    size_t   len;
    size_t   cap;
} ByteBuf;

static void bb_reserve(ByteBuf *b, size_t add) {
    if (b->len + add <= b->cap) return;
    size_t ncap = b->cap ? b->cap * 2 : 4096;
    while (ncap < b->len + add) ncap *= 2;
    uint8_t *nd = (uint8_t *)realloc(b->data, ncap);
    if (!nd) abort();
    b->data = nd;
    b->cap = ncap;
}

static void bb_append(ByteBuf *b, const void *src, size_t n) {
    if (n == 0) return;
    bb_reserve(b, n);
    memcpy(b->data + b->len, src, n);
    b->len += n;
}

static void bb_pad_to(ByteBuf *b, size_t align) {
    size_t rem = b->len % align;
    if (rem == 0) return;
    size_t pad = align - rem;
    bb_reserve(b, pad);
    memset(b->data + b->len, 0, pad);
    b->len += pad;
}

static void bb_write_varint(ByteBuf *b, uint32_t v) {
    while (v >= 0x80u) {
        uint8_t byte = (uint8_t)((v & 0x7Fu) | 0x80u);
        bb_append(b, &byte, 1);
        v >>= 7;
    }
    uint8_t last = (uint8_t)v;
    bb_append(b, &last, 1);
}

static uint32_t strtab_add(ByteBuf *st, const char *s, size_t len) {
    uint32_t off = (uint32_t)st->len;
    bb_append(st, s, len);
    uint8_t nul = 0;
    bb_append(st, &nul, 1);
    return off;
}

/* ---------- Tree Walking & Ignore Rules ---------- */

static bool is_ignored_name(const char *name) {
    if (strcmp(name, ".") == 0 || strcmp(name, "..") == 0) return true;
    if (strcmp(name, ".git") == 0 || strcmp(name, ".hg") == 0 ||
        strcmp(name, ".svn") == 0 || strcmp(name, "node_modules") == 0 ||
        strcmp(name, "__pycache__") == 0 || strcmp(name, ".venv") == 0 ||
        strcmp(name, "target") == 0 || strcmp(name, ".treeholic") == 0) {
        return true;
    }
    return false;
}

/* ---------- .gitignore Parser & Matcher ---------- */

typedef struct {
    char  *base_dir;
    size_t base_len;
    char  *pattern;
    bool   negated;
    bool   dir_only;
    bool   anchored;
} GitIgnoreRule;

typedef struct {
    GitIgnoreRule *rules;
    uint32_t       count;
    uint32_t       cap;
} GitIgnoreList;

static void gitignore_free_from(GitIgnoreList *gl, uint32_t start) {
    for (uint32_t i = start; i < gl->count; i++) {
        free(gl->rules[i].base_dir);
        free(gl->rules[i].pattern);
    }
    gl->count = start;
}

static void gitignore_free(GitIgnoreList *gl) {
    gitignore_free_from(gl, 0);
    free(gl->rules);
    gl->rules = NULL;
    gl->cap = 0;
}

static bool gitignore_char_class(const char **pat_p, char ch) {
    const char *p = *pat_p; /* points past '[' */
    bool neg = false;
    if (*p == '!' || *p == '^') {
        neg = true;
        p++;
    }
    bool matched = false;
    bool first = true;
    while (*p && (first || *p != ']')) {
        first = false;
        if (p[0] != ']' && p[1] == '-' && p[2] != ']' && p[2] != '\0') {
            if ((unsigned char)ch >= (unsigned char)p[0] &&
                (unsigned char)ch <= (unsigned char)p[2]) {
                matched = true;
            }
            p += 3;
        } else {
            if (*p == ch) matched = true;
            p++;
        }
    }
    if (*p != ']') return false;
    *pat_p = p + 1;
    return neg ? !matched : matched;
}

static bool gitignore_glob_match(const char *pat, const char *str) {
    if (*pat == '\0') return *str == '\0';

    if (pat[0] == '*' && pat[1] == '*') {
        while (pat[2] == '*') pat++;
        if (pat[2] == '/') {
            if (gitignore_glob_match(pat + 3, str)) return true;
            const char *slash = strchr(str, '/');
            while (slash) {
                if (gitignore_glob_match(pat + 3, slash + 1)) return true;
                slash = strchr(slash + 1, '/');
            }
            return false;
        }
        if (pat[2] == '\0') return true;
        const char *s = str;
        do {
            if (gitignore_glob_match(pat + 2, s)) return true;
        } while (*s++);
        return false;
    }

    if (pat[0] == '*') {
        const char *s = str;
        while (1) {
            if (gitignore_glob_match(pat + 1, s)) return true;
            if (*s == '\0' || *s == '/') break;
            s++;
        }
        return false;
    }

    if (pat[0] == '?') {
        if (*str == '\0' || *str == '/') return false;
        return gitignore_glob_match(pat + 1, str + 1);
    }

    if (pat[0] == '[') {
        if (*str == '\0' || *str == '/') return false;
        const char *next = pat + 1;
        if (!strchr(next, ']')) {
            return *str == '[' && gitignore_glob_match(pat + 1, str + 1);
        }
        if (!gitignore_char_class(&next, *str)) return false;
        return gitignore_glob_match(next, str + 1);
    }

    if (pat[0] == '\\' && pat[1] != '\0') {
        return *str == pat[1] && gitignore_glob_match(pat + 2, str + 1);
    }

    return *str == pat[0] && gitignore_glob_match(pat + 1, str + 1);
}

static void gitignore_add_line(GitIgnoreList *gl, const char *base_dir,
                               const char *line, size_t len) {
    while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) len--;
    while (len > 0 && line[len - 1] == ' ') {
        size_t bs = 0;
        for (size_t k = len - 1; k > 0 && line[k - 1] == '\\'; k--) bs++;
        if (bs % 2 == 1) break;
        len--;
    }
    if (len == 0) return;
    if (line[0] == '#') return;

    bool negated = false;
    if (line[0] == '!') {
        negated = true;
        line++;
        len--;
        if (len == 0) return;
    }

    bool dir_only = false;
    if (len > 0 && line[len - 1] == '/') {
        size_t bs = 0;
        for (size_t k = len - 1; k > 0 && line[k - 1] == '\\'; k--) bs++;
        if (bs % 2 == 0) {
            dir_only = true;
            while (len > 0 && line[len - 1] == '/') len--;
        }
    }
    if (len == 0) return;

    bool anchored = false;
    if (memchr(line, '/', len) != NULL) {
        anchored = true;
        while (len > 0 && line[0] == '/') {
            line++;
            len--;
        }
    }
    if (len == 0) return;

    if (gl->count == gl->cap) {
        uint32_t nc = gl->cap ? gl->cap * 2 : 32;
        GitIgnoreRule *arr = (GitIgnoreRule *)realloc(gl->rules, nc * sizeof(GitIgnoreRule));
        if (!arr) abort();
        gl->rules = arr;
        gl->cap = nc;
    }

    GitIgnoreRule *r = &gl->rules[gl->count++];
    r->base_dir = strdup(base_dir ? base_dir : "");
    r->base_len = strlen(r->base_dir);
    r->pattern = (char *)malloc(len + 1);
    memcpy(r->pattern, line, len);
    r->pattern[len] = '\0';
    r->negated = negated;
    r->dir_only = dir_only;
    r->anchored = anchored;
}

static void parse_gitignore_file(GitIgnoreList *gl, const char *dir_full, const char *base_rel) {
    char path[4096];
    int n = snprintf(path, sizeof(path), "%s/.gitignore", dir_full);
    if (n < 0 || (size_t)n >= sizeof(path)) return;

    FILE *f = fopen(path, "r");
    if (!f) return;

    char *line = NULL;
    size_t cap = 0;
    ssize_t nr;
    while ((nr = getline(&line, &cap, f)) >= 0) {
        gitignore_add_line(gl, base_rel, line, (size_t)nr);
    }
    free(line);
    fclose(f);
}

static bool gitignore_is_ignored_single(const GitIgnoreList *gl, const char *rel_path, bool is_dir) {
    bool ignored = false;
    for (uint32_t i = 0; i < gl->count; i++) {
        const GitIgnoreRule *r = &gl->rules[i];
        const char *sub = rel_path;
        if (r->base_len > 0) {
            if (strncmp(rel_path, r->base_dir, r->base_len) != 0 ||
                rel_path[r->base_len] != '/') {
                continue;
            }
            sub = rel_path + r->base_len + 1;
        }
        if (sub[0] == '\0') continue;
        if (r->dir_only && !is_dir) continue;

        const char *target = sub;
        if (!r->anchored) {
            const char *sl = strrchr(sub, '/');
            if (sl) target = sl + 1;
        }
        if (gitignore_glob_match(r->pattern, target)) {
            ignored = !r->negated;
        }
    }
    return ignored;
}

static bool gitignore_is_ignored_path(const GitIgnoreList *gl, const char *rel_path, bool is_dir) {
    if (!rel_path || rel_path[0] == '\0') return false;
    char prefix[3072];
    size_t rlen = strlen(rel_path);
    if (rlen >= sizeof(prefix)) return true;

    const char *seg_start = rel_path;
    for (size_t i = 0; i <= rlen; i++) {
        if (rel_path[i] == '/' || rel_path[i] == '\0') {
            size_t slen = (size_t)((rel_path + i) - seg_start);
            if (slen > 0 && slen < 256) {
                char seg[256];
                memcpy(seg, seg_start, slen);
                seg[slen] = '\0';
                if (is_ignored_name(seg)) return true;
            }
            if (rel_path[i] == '/') {
                memcpy(prefix, rel_path, i);
                prefix[i] = '\0';
                if (gitignore_is_ignored_single(gl, prefix, true)) return true;
                seg_start = rel_path + i + 1;
            }
        }
    }
    return gitignore_is_ignored_single(gl, rel_path, is_dir);
}

typedef struct BuildNode {
    bool      is_dir;
    char     *name;       /* basename */
    char     *rel_path;   /* relative path from root */
    uint32_t  parent_idx; /* index in build node array, or UINT32_MAX */
    uint16_t  depth;
    uint8_t   flags;
    uint8_t   lang_id;
    /* Tree traversal */
    struct BuildNode **children;
    uint32_t  child_count;
    uint32_t  child_cap;
    uint32_t  t_in;
    uint32_t  t_out;
    /* File data */
    uint32_t  file_id;
    uint32_t  byte_size;
    uint32_t  line_count;
    uint32_t  token_len;
    uint64_t  mtime_ns;
    uint64_t  content_hash;
    ThExtractedFile extracted;
} BuildNode;

typedef struct {
    BuildNode      *parent_dir;
    char           *name;
    char           *rel_path;
    uint16_t        depth;
    uint8_t         lang_id;
    uint8_t         flags;
    uint32_t        byte_size;
    uint64_t        mtime_ns;
    uint64_t        content_hash;
    ThExtractedFile extracted;
    bool            ok;
} RawFileWork;

typedef struct {
    Arena         arena;
    BuildNode   **all_nodes;
    uint32_t      node_count;
    uint32_t      node_cap;
    BuildNode   **files;
    uint32_t      file_count;
    uint32_t      file_cap;
    RawFileWork  *works;
    uint32_t      work_count;
    uint32_t      work_cap;
    GitIgnoreList gl;
} BuildCtx;

static BuildNode *alloc_build_node(BuildCtx *ctx, bool is_dir, const char *name,
                                   const char *rel_path, uint16_t depth) {
    BuildNode *n = (BuildNode *)arena_calloc(&ctx->arena, 1, sizeof(BuildNode));
    n->is_dir = is_dir;
    n->name = arena_strndup(&ctx->arena, name, strlen(name));
    n->rel_path = arena_strndup(&ctx->arena, rel_path, strlen(rel_path));
    n->depth = depth;
    n->parent_idx = UINT32_MAX;
    n->file_id = UINT32_MAX;
    return n;
}

static void add_child(BuildNode *parent, BuildNode *child) {
    if (parent->child_count == parent->child_cap) {
        uint32_t nc = parent->child_cap ? parent->child_cap * 2 : 8;
        BuildNode **arr = (BuildNode **)realloc(parent->children, nc * sizeof(BuildNode *));
        if (!arr) abort();
        parent->children = arr;
        parent->child_cap = nc;
    }
    parent->children[parent->child_count++] = child;
}

static int cmp_child_name(const void *a, const void *b) {
    const BuildNode *na = *(const BuildNode *const *)a;
    const BuildNode *nb = *(const BuildNode *const *)b;
    if (na->is_dir != nb->is_dir) return nb->is_dir - na->is_dir; /* dirs first */
    return strcmp(na->name, nb->name);
}

static uint8_t *read_file_bytes(const char *path, size_t *out_len, struct stat *out_st) {
    int fd = open(path, O_RDONLY);
    if (fd < 0) return NULL;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        return NULL;
    }
    /* Skip huge files > 2 MiB */
    if (st.st_size > (off_t)(2 * 1024 * 1024)) {
        close(fd);
        return NULL;
    }
    size_t len = (size_t)st.st_size;
    uint8_t *buf = (uint8_t *)malloc(len + 1);
    if (!buf) { close(fd); return NULL; }
    size_t off = 0;
    while (off < len) {
        ssize_t r = read(fd, buf + off, len - off);
        if (r <= 0) break;
        off += (size_t)r;
    }
    close(fd);
    buf[off] = '\0';
    *out_len = off;
    if (out_st) *out_st = st;
    return buf;
}

static uint32_t next_pow2_u32(uint32_t v) {
    uint32_t p = 16;
    while (p < v) p <<= 1;
    return p;
}

static bool is_binary_ext(const char *name) {
    const char *dot = strrchr(name, '.');
    if (!dot || dot == name) return false;
    static const char *const exts[] = {
        ".whl", ".zip", ".tar", ".gz", ".tgz", ".xz", ".bz2", ".zst", ".7z",
        ".png", ".jpg", ".jpeg", ".gif", ".webp", ".ico", ".bmp", ".svg",
        ".pdf", ".so", ".a", ".o", ".lo", ".la", ".pyc", ".pyo", ".pyd",
        ".exe", ".dll", ".dylib", ".wasm", ".ttf", ".otf", ".woff", ".woff2",
        ".db", ".sqlite", ".sqlite3", ".bin", ".dat", ".idx", ".pack"
    };
    for (size_t i = 0; i < sizeof(exts) / sizeof(exts[0]); i++) {
        if (strcasecmp(dot, exts[i]) == 0) return true;
    }
    return false;
}

static void walk_dir(BuildCtx *ctx, const char *root_dir, BuildNode *dir_node) {
    char full_dir[4096];
    if (dir_node->rel_path[0] == '\0') {
        snprintf(full_dir, sizeof(full_dir), "%s", root_dir);
    } else {
        snprintf(full_dir, sizeof(full_dir), "%s/%s", root_dir, dir_node->rel_path);
    }

    DIR *d = opendir(full_dir);
    if (!d) return;

    uint32_t saved_rules = ctx->gl.count;
    parse_gitignore_file(&ctx->gl, full_dir, dir_node->rel_path);

    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (is_ignored_name(ent->d_name)) continue;

        char rel[3072];
        if (dir_node->rel_path[0] == '\0') {
            snprintf(rel, sizeof(rel), "%s", ent->d_name);
        } else {
            int rn = snprintf(rel, sizeof(rel), "%s/%s", dir_node->rel_path, ent->d_name);
            if (rn < 0 || (size_t)rn >= sizeof(rel)) continue;
        }

        char full[8192];
        int n = snprintf(full, sizeof(full), "%s/%s", root_dir, rel);
        if (n < 0 || (size_t)n >= sizeof(full)) continue;

        struct stat st;
        if (lstat(full, &st) != 0) continue;
        if (S_ISLNK(st.st_mode)) continue;

        bool is_dir = S_ISDIR(st.st_mode);
        if (gitignore_is_ignored_single(&ctx->gl, rel, is_dir)) continue;

        if (is_dir) {
            BuildNode *sub = alloc_build_node(ctx, true, ent->d_name, rel, dir_node->depth + 1);
            sub->flags = th_detect_file_flags(rel);
            add_child(dir_node, sub);
            walk_dir(ctx, root_dir, sub);
        } else if (S_ISREG(st.st_mode)) {
            if (is_binary_ext(ent->d_name)) continue;
            if (st.st_size < 0 || st.st_size > (off_t)(2 * 1024 * 1024)) continue;
            if (ctx->work_count == ctx->work_cap) {
                uint32_t nc = ctx->work_cap ? ctx->work_cap * 2 : 256;
                ctx->works = (RawFileWork *)realloc(ctx->works, nc * sizeof(RawFileWork));
                ctx->work_cap = nc;
            }
            RawFileWork *w = &ctx->works[ctx->work_count++];
            memset(w, 0, sizeof(*w));
            w->parent_dir = dir_node;
            w->name = arena_strndup(&ctx->arena, ent->d_name, strlen(ent->d_name));
            w->rel_path = arena_strndup(&ctx->arena, rel, strlen(rel));
            w->depth = dir_node->depth + 1;
            w->lang_id = th_detect_language(rel);
            w->flags = th_detect_file_flags(rel);
            w->mtime_ns = (uint64_t)st.st_mtim.tv_sec * 1000000000ULL + (uint64_t)st.st_mtim.tv_nsec;
        }
    }
    closedir(d);
    gitignore_free_from(&ctx->gl, saved_rules);
}

static void sort_tree_children(BuildNode *node) {
    if (node->child_count > 1) {
        qsort(node->children, node->child_count, sizeof(BuildNode *), cmp_child_name);
    }
    for (uint32_t i = 0; i < node->child_count; i++) {
        if (node->children[i]->is_dir) sort_tree_children(node->children[i]);
    }
}

typedef struct {
    const char    *root_dir;
    RawFileWork   *works;
    uint32_t       work_count;
    _Atomic uint32_t *next_idx;
    Arena         *arena;
} ExtractWorkerArg;

static void *extract_worker_main(void *arg) {
    ExtractWorkerArg *wa = (ExtractWorkerArg *)arg;
    ThExtractCtx *ectx = th_extract_ctx_new();
    char full[8192];
    for (;;) {
        uint32_t i = atomic_fetch_add(wa->next_idx, 1);
        if (i >= wa->work_count) break;
        RawFileWork *w = &wa->works[i];
        int n = snprintf(full, sizeof(full), "%s/%s", wa->root_dir, w->rel_path);
        if (n < 0 || (size_t)n >= sizeof(full)) continue;
        size_t len = 0;
        uint8_t *buf = read_file_bytes(full, &len, NULL);
        if (!buf) continue;
        if (th_is_binary_buffer(buf, len)) {
            free(buf);
            continue;
        }
        w->byte_size = (uint32_t)len;
        w->content_hash = th_hash64(buf, len);
        th_extract_file_with_ctx(ectx, w->rel_path, w->lang_id, w->flags,
                                 buf, len, wa->arena, &w->extracted);
        free(buf);
        w->ok = true;
    }
    th_extract_ctx_free(ectx);
    return NULL;
}

static void assign_euler_tour(BuildCtx *ctx, BuildNode *node, uint32_t parent_idx) {
    uint32_t idx = ctx->node_count;
    if (ctx->node_count == ctx->node_cap) {
        uint32_t nc = ctx->node_cap ? ctx->node_cap * 2 : 256;
        ctx->all_nodes = (BuildNode **)realloc(ctx->all_nodes, nc * sizeof(BuildNode *));
        ctx->node_cap = nc;
    }
    ctx->all_nodes[ctx->node_count++] = node;
    node->t_in = idx;
    node->parent_idx = parent_idx;

    if (!node->is_dir) {
        if (ctx->file_count == ctx->file_cap) {
            uint32_t fc = ctx->file_cap ? ctx->file_cap * 2 : 256;
            ctx->files = (BuildNode **)realloc(ctx->files, fc * sizeof(BuildNode *));
            ctx->file_cap = fc;
        }
        node->file_id = ctx->file_count;
        ctx->files[ctx->file_count++] = node;
    }

    for (uint32_t i = 0; i < node->child_count; i++) {
        assign_euler_tour(ctx, node->children[i], idx);
    }
    node->t_out = ctx->node_count - 1;
}

/* ---------- Import Resolution -> CSR Graph ---------- */

typedef struct {
    uint32_t src;
    uint32_t dst;
    uint16_t weight;
} RawEdge;

static bool normalize_import_path(const char *imp, char *norm, size_t norm_sz) {
    size_t il = strlen(imp);
    if (il == 0 || il >= norm_sz) return false;

    size_t k = 0;
    const char *p = imp;
    if (strncmp(p, "./", 2) == 0) p += 2;
    while (*p && k + 1 < norm_sz) {
        if (*p == '.' && p[1] != '/' && p[1] != '.') {
            if (strcmp(p, ".h") == 0 || strcmp(p, ".hpp") == 0 || strcmp(p, ".c") == 0 ||
                strcmp(p, ".ts") == 0 || strcmp(p, ".tsx") == 0 || strcmp(p, ".py") == 0 ||
                strcmp(p, ".go") == 0 || strcmp(p, ".rs") == 0 || strcmp(p, ".zig") == 0) {
                while (*p && k + 1 < norm_sz) norm[k++] = *p++;
                break;
            }
            /* Strip TS ESM .js/.jsx/.mjs/.cjs extension so bar.js resolves to bar.ts */
            if (strcmp(p, ".js") == 0 || strcmp(p, ".jsx") == 0 ||
                strcmp(p, ".mjs") == 0 || strcmp(p, ".cjs") == 0) {
                break;
            }
            norm[k++] = '/';
        } else if (p[0] == ':' && p[1] == ':') {
            norm[k++] = '/';
            p++;
        } else {
            norm[k++] = *p;
        }
        p++;
    }
    norm[k] = '\0';
    return k > 0;
}

static bool path_matches_norm_import(const char *rel_path, const char *norm, size_t nl,
                                     const char *src_dir) {
    if (nl == 0) return false;

    /* Strip leading src_dir relative check */
    if (src_dir && src_dir[0]) {
        char joined[512];
        snprintf(joined, sizeof(joined), "%s/%s", src_dir, norm);
        size_t jl = strlen(joined);
        if (strncmp(rel_path, joined, jl) == 0 &&
            (rel_path[jl] == '\0' || rel_path[jl] == '.')) {
            return true;
        }
    }

    size_t rl = strlen(rel_path);
    /* Exact match or stem match or suffix `/<norm>` match */
    if (rl >= nl) {
        if (strcmp(rel_path + (rl - nl), norm) == 0 &&
            (rl == nl || rel_path[rl - nl - 1] == '/')) {
            return true;
        }
        /* Match without extension: e.g. norm="auth/token", rel="pkg/auth/token.py" */
        const char *dot = strrchr(rel_path, '.');
        if (dot) {
            size_t stem_len = (size_t)(dot - rel_path);
            if (stem_len >= nl && memcmp(rel_path + (stem_len - nl), norm, nl) == 0 &&
                (stem_len == nl || rel_path[stem_len - nl - 1] == '/')) {
                return true;
            }
        }
        /* Match package/directory imports: <norm>/<file>.go, <norm>/mod.rs, <norm>/index.ts, <norm>/__init__.py */
        const char *pkg_pos = NULL;
        if (strncmp(rel_path, norm, nl) == 0 && rel_path[nl] == '/') {
            pkg_pos = rel_path + nl + 1;
        } else {
            for (size_t i = 0; i + nl + 1 < rl; i++) {
                if (rel_path[i] == '/' && memcmp(rel_path + i + 1, norm, nl) == 0 &&
                    rel_path[i + 1 + nl] == '/') {
                    pkg_pos = rel_path + i + 1 + nl + 1;
                    break;
                }
            }
        }
        if (pkg_pos && strchr(pkg_pos, '/') == NULL) {
            size_t pl = strlen(pkg_pos);
            if ((pl > 3 && strcmp(pkg_pos + pl - 3, ".go") == 0) ||
                strcmp(pkg_pos, "mod.rs") == 0 ||
                strcmp(pkg_pos, "__init__.py") == 0 ||
                strcmp(pkg_pos, "index.ts") == 0 ||
                strcmp(pkg_pos, "index.tsx") == 0 ||
                strcmp(pkg_pos, "index.js") == 0) {
                return true;
            }
        }
    }
    return false;
}

static void imp_bucket_push(uint32_t *head, uint32_t mask,
                            ThImpItem **items, uint32_t *count, uint32_t *cap,
                            const char *key, size_t key_len, uint32_t fid) {
    if (key_len == 0) return;
    if (*count == *cap) {
        *cap = *cap ? (*cap * 2) : 256;
        *items = (ThImpItem *)realloc(*items, (*cap) * sizeof(ThImpItem));
    }
    uint64_t h = th_hash64(key, key_len);
    uint32_t slot = (uint32_t)h & mask;
    uint32_t idx = (*count)++;
    (*items)[idx] = (ThImpItem){
        .hash = h,
        .key = key,
        .key_len = (uint32_t)key_len,
        .file_id = fid,
        .next = head[slot]
    };
    head[slot] = idx;
}

static void imp_bucket_index_file(uint32_t *head, uint32_t mask,
                                  ThImpItem **items, uint32_t *count, uint32_t *cap,
                                  const char *rp, uint32_t fid) {
    const char *sl = strrchr(rp, '/');
    const char *base = sl ? (sl + 1) : rp;
    size_t blen = strlen(base);
    imp_bucket_push(head, mask, items, count, cap, base, blen, fid);
    for (size_t i = 0; i < blen; i++) {
        if (base[i] == '.' && i > 0) {
            imp_bucket_push(head, mask, items, count, cap, base, i, fid);
        }
    }
    if (sl && sl > rp) {
        if ((blen > 3 && strcmp(base + blen - 3, ".go") == 0) ||
            strcmp(base, "mod.rs") == 0 || strcmp(base, "__init__.py") == 0 ||
            strcmp(base, "index.ts") == 0 || strcmp(base, "index.tsx") == 0 ||
            strcmp(base, "index.js") == 0) {
            const char *ps = sl - 1;
            while (ps > rp && *(ps - 1) != '/') ps--;
            imp_bucket_push(head, mask, items, count, cap, ps, (size_t)(sl - ps), fid);
        }
    }
}

/* ---------- Workspace Manifest Alias Parsing (go.mod, Cargo.toml, tsconfig) ---------- */

typedef struct {
    char   prefix[160];
    size_t plen;
    char   target[160];
} AliasRule;

typedef struct {
    AliasRule *rules;
    uint32_t   count;
    uint32_t   cap;
} ManifestAliases;

static void alias_add(ManifestAliases *ma, const char *prefix, const char *target) {
    size_t pl = strlen(prefix);
    size_t tl = strlen(target);
    if (pl == 0 || pl >= 160 || tl >= 160) return;
    if (ma->count == ma->cap) {
        uint32_t nc = ma->cap ? ma->cap * 2 : 16;
        ma->rules = (AliasRule *)realloc(ma->rules, nc * sizeof(AliasRule));
        ma->cap = nc;
    }
    AliasRule *r = &ma->rules[ma->count++];
    snprintf(r->prefix, sizeof(r->prefix), "%s", prefix);
    r->plen = pl;
    snprintf(r->target, sizeof(r->target), "%s", target);
}

static void strip_json_comments(char *s) {
    bool in_str = false;
    char *dst = s;
    for (char *p = s; *p; ) {
        if (in_str) {
            if (*p == '\\' && p[1]) {
                *dst++ = *p++;
                *dst++ = *p++;
                continue;
            }
            if (*p == '"') in_str = false;
            *dst++ = *p++;
        } else if (*p == '"') {
            in_str = true;
            *dst++ = *p++;
        } else if (p[0] == '/' && p[1] == '/') {
            p += 2;
            while (*p && *p != '\n') p++;
        } else if (p[0] == '/' && p[1] == '*') {
            p += 2;
            while (*p && !(p[0] == '*' && p[1] == '/')) p++;
            if (*p) p += 2;
        } else {
            *dst++ = *p++;
        }
    }
    *dst = '\0';
}

static void dir_of_rel(const char *rel, char *out, size_t out_sz) {
    const char *sl = strrchr(rel, '/');
    if (!sl) {
        out[0] = '\0';
        return;
    }
    size_t dl = (size_t)(sl - rel);
    if (dl >= out_sz) dl = out_sz - 1;
    memcpy(out, rel, dl);
    out[dl] = '\0';
}

static void parse_manifest_file(ManifestAliases *ma, const char *root_dir, const char *rel_path) {
    const char *sl = strrchr(rel_path, '/');
    const char *base = sl ? (sl + 1) : rel_path;
    bool is_gomod = (strcmp(base, "go.mod") == 0);
    bool is_cargo = (strcmp(base, "Cargo.toml") == 0);
    bool is_ts = (strcmp(base, "tsconfig.json") == 0 || strcmp(base, "tsconfig.base.json") == 0);
    if (!is_gomod && !is_cargo && !is_ts) return;

    char full[8192];
    int n = snprintf(full, sizeof(full), "%s/%s", root_dir, rel_path);
    if (n < 0 || (size_t)n >= sizeof(full)) return;
    size_t len = 0;
    uint8_t *buf = read_file_bytes(full, &len, NULL);
    if (!buf) return;

    char mdir[256] = {0};
    dir_of_rel(rel_path, mdir, sizeof(mdir));

    if (is_gomod) {
        char *line = (char *)buf;
        while (line && *line) {
            char *nl = strchr(line, '\n');
            if (nl) *nl = '\0';
            while (*line == ' ' || *line == '\t') line++;
            if (strncmp(line, "module ", 7) == 0) {
                char *mod = line + 7;
                while (*mod == ' ' || *mod == '\t') mod++;
                char *end = mod;
                while (*end && *end != ' ' && *end != '\t' && *end != '\r') end++;
                *end = '\0';
                if (mod[0]) {
                    char pref[160], tgt[160];
                    snprintf(pref, sizeof(pref), "%s/", mod);
                    if (mdir[0]) snprintf(tgt, sizeof(tgt), "%s/", mdir);
                    else tgt[0] = '\0';
                    alias_add(ma, pref, tgt);
                }
                break;
            }
            line = nl ? (nl + 1) : NULL;
        }
    } else if (is_cargo) {
        bool in_pkg = false;
        char *line = (char *)buf;
        while (line && *line) {
            char *nl = strchr(line, '\n');
            if (nl) *nl = '\0';
            while (*line == ' ' || *line == '\t') line++;
            if (line[0] == '[') {
                in_pkg = (strncmp(line, "[package]", 9) == 0);
            } else if (in_pkg && strncmp(line, "name", 4) == 0) {
                char *eq = strchr(line, '=');
                char *q1 = eq ? strchr(eq, '"') : NULL;
                char *q2 = q1 ? strchr(q1 + 1, '"') : NULL;
                if (q1 && q2 && q2 > q1 + 1) {
                    char cname[128] = {0};
                    size_t cl = (size_t)(q2 - (q1 + 1));
                    if (cl >= sizeof(cname)) cl = sizeof(cname) - 1;
                    for (size_t i = 0; i < cl; i++) {
                        cname[i] = (q1[1 + i] == '-') ? '_' : q1[1 + i];
                    }
                    char pref[160], tgt[160];
                    snprintf(pref, sizeof(pref), "%s/", cname);
                    if (mdir[0]) snprintf(tgt, sizeof(tgt), "%s/src/", mdir);
                    else snprintf(tgt, sizeof(tgt), "src/");
                    alias_add(ma, pref, tgt);
                    break;
                }
            }
            line = nl ? (nl + 1) : NULL;
        }
    } else if (is_ts) {
        strip_json_comments((char *)buf);
        Arena ja;
        arena_init(&ja, 16 * 1024);
        JVal *root = th_json_parse((const char *)buf, &ja);
        const JVal *co = th_json_get(root, "compilerOptions");
        const char *base_url = th_json_str(co, "baseUrl", "");
        const JVal *paths = th_json_get(co, "paths");
        if (paths && paths->type == J_OBJ) {
            for (size_t i = 0; i < paths->u.obj.count; i++) {
                const char *k = paths->u.obj.pairs[i].key;
                const JVal *arr = paths->u.obj.pairs[i].val;
                if (!k || !arr || arr->type != J_ARR || arr->u.arr.count == 0) continue;
                const JVal *v0 = arr->u.arr.items[0];
                if (!v0 || v0->type != J_STR) continue;

                char pat[160], tgt_raw[160];
                snprintf(pat, sizeof(pat), "%s", k);
                snprintf(tgt_raw, sizeof(tgt_raw), "%s", v0->u.sval);
                char *st1 = strchr(pat, '*');
                if (st1) *st1 = '\0';
                char *st2 = strchr(tgt_raw, '*');
                if (st2) *st2 = '\0';

                const char *tr = tgt_raw;
                if (strncmp(tr, "./", 2) == 0) tr += 2;
                const char *bu = base_url;
                if (strcmp(bu, ".") == 0) bu = "";
                else if (strncmp(bu, "./", 2) == 0) bu += 2;

                char tgt[512];
                if (mdir[0] && bu[0]) snprintf(tgt, sizeof(tgt), "%s/%s/%s", mdir, bu, tr);
                else if (mdir[0]) snprintf(tgt, sizeof(tgt), "%s/%s", mdir, tr);
                else if (bu[0]) snprintf(tgt, sizeof(tgt), "%s/%s", bu, tr);
                else snprintf(tgt, sizeof(tgt), "%s", tr);

                alias_add(ma, pat, tgt);
            }
        }
        arena_free(&ja);
    }

    free(buf);
}

static bool apply_alias_rewrite(const ManifestAliases *ma, const char *norm,
                                char *out, size_t out_sz) {
    for (uint32_t i = 0; i < ma->count; i++) {
        const AliasRule *r = &ma->rules[i];
        if (strncmp(norm, r->prefix, r->plen) == 0) {
            int n = snprintf(out, out_sz, "%s%s", r->target, norm + r->plen);
            return (n > 0 && (size_t)n < out_sz);
        }
    }
    return false;
}

static int cmp_edge_fwd(const void *a, const void *b) {
    const RawEdge *ea = (const RawEdge *)a;
    const RawEdge *eb = (const RawEdge *)b;
    if (ea->src != eb->src) return (ea->src > eb->src) - (ea->src < eb->src);
    if (ea->dst != eb->dst) return (ea->dst > eb->dst) - (ea->dst < eb->dst);
    return (eb->weight > ea->weight) - (eb->weight < ea->weight);
}

static int cmp_edge_rev(const void *a, const void *b) {
    const RawEdge *ea = (const RawEdge *)a;
    const RawEdge *eb = (const RawEdge *)b;
    if (ea->dst != eb->dst) return (ea->dst > eb->dst) - (ea->dst < eb->dst);
    if (ea->src != eb->src) return (ea->src > eb->src) - (ea->src < eb->src);
    return 0;
}

/* ---------- Inverted Index Aggregators ---------- */

typedef struct {
    uint32_t trigram;
    uint32_t file_id;
} TriPair;

static void radix_pass_tripair(const TriPair *src, TriPair *dst, size_t n, int shift) {
    size_t counts[256] = {0};
    for (size_t i = 0; i < n; i++) {
        counts[(src[i].trigram >> shift) & 0xFFu]++;
    }
    size_t off = 0;
    for (int b = 0; b < 256; b++) {
        size_t c = counts[b];
        counts[b] = off;
        off += c;
    }
    for (size_t i = 0; i < n; i++) {
        TriPair p = src[i];
        dst[counts[(p.trigram >> shift) & 0xFFu]++] = p;
    }
}

/* Stable 3-pass 8-bit LSD radix sort preserves ascending file_id order */
static void sort_tripairs(TriPair *tpairs, size_t n) {
    if (n <= 1) return;
    TriPair *tmp = (TriPair *)malloc(n * sizeof(TriPair));
    if (!tmp) return;
    radix_pass_tripair(tpairs, tmp, n, 0);
    radix_pass_tripair(tmp, tpairs, n, 8);
    radix_pass_tripair(tpairs, tmp, n, 16);
    memcpy(tpairs, tmp, n * sizeof(TriPair));
    free(tmp);
}

typedef struct {
    const char *term;
    uint32_t    file_id;
    uint16_t    tf;
} TermPair;

static int cmp_termpair(const void *a, const void *b) {
    const TermPair *pa = (const TermPair *)a;
    const TermPair *pb = (const TermPair *)b;
    int c = strcmp(pa->term, pb->term);
    if (c != 0) return c;
    return (pa->file_id > pb->file_id) - (pa->file_id < pb->file_id);
}

static void free_build_tree(BuildNode *n) {
    for (uint32_t i = 0; i < n->child_count; i++) {
        free_build_tree(n->children[i]);
    }
    free(n->children);
}

/* ---------- Build & Write base.idx ---------- */

static void build_ctx_cleanup(BuildCtx *ctx, BuildNode *root,
                              Arena *worker_arenas, int n_threads) {
    free_build_tree(root);
    free(ctx->all_nodes);
    free(ctx->files);
    free(ctx->works);
    gitignore_free(&ctx->gl);
    for (int t = 0; t < n_threads; t++) {
        arena_free(&worker_arenas[t]);
    }
    arena_free(&ctx->arena);
}

int th_index_build(const char *root_dir, const char *out_index_path, uint64_t generation) {
    BuildCtx ctx = {0};
    arena_init(&ctx.arena, 256 * 1024);

    BuildNode *root = alloc_build_node(&ctx, true, "", "", 0);
    walk_dir(&ctx, root_dir, root);

    int n_threads = 1;
    if (ctx.work_count >= 32) {
        long cpus = sysconf(_SC_NPROCESSORS_ONLN);
        if (cpus > 1) n_threads = (cpus > 8) ? 8 : (int)cpus;
    }

    Arena worker_arenas[8] = {0};
    for (int t = 0; t < n_threads; t++) {
        arena_init(&worker_arenas[t], 256 * 1024);
    }

    _Atomic uint32_t next_idx = 0;
    ExtractWorkerArg wargs[8];
    pthread_t threads[8];
    for (int t = 0; t < n_threads; t++) {
        wargs[t] = (ExtractWorkerArg){
            .root_dir = root_dir,
            .works = ctx.works,
            .work_count = ctx.work_count,
            .next_idx = &next_idx,
            .arena = &worker_arenas[t]
        };
    }

    if (n_threads == 1) {
        extract_worker_main(&wargs[0]);
    } else {
        for (int t = 0; t < n_threads; t++) {
            pthread_create(&threads[t], NULL, extract_worker_main, &wargs[t]);
        }
        for (int t = 0; t < n_threads; t++) {
            pthread_join(threads[t], NULL);
        }
    }

    for (uint32_t i = 0; i < ctx.work_count; i++) {
        RawFileWork *w = &ctx.works[i];
        if (!w->ok) continue;
        BuildNode *fn = alloc_build_node(&ctx, false, w->name, w->rel_path, w->depth);
        fn->lang_id = w->lang_id;
        fn->flags = w->flags;
        fn->byte_size = w->byte_size;
        fn->mtime_ns = w->mtime_ns;
        fn->content_hash = w->content_hash;
        fn->extracted = w->extracted;
        fn->line_count = w->extracted.line_count;
        fn->token_len = w->extracted.token_len;
        add_child(w->parent_dir, fn);
    }

    sort_tree_children(root);
    assign_euler_tour(&ctx, root, UINT32_MAX);

    ByteBuf strtab = {0};
    uint32_t root_str_off = strtab_add(&strtab, root_dir, strlen(root_dir));

    /* 1. Build TREENODES, FILES, SYMBOLS */
    ByteBuf nodes_buf = {0};
    ByteBuf files_buf = {0};
    ByteBuf syms_buf = {0};

    uint32_t total_syms = 0;
    for (uint32_t i = 0; i < ctx.node_count; i++) {
        BuildNode *n = ctx.all_nodes[i];
        uint32_t path_off = strtab_add(&strtab, n->rel_path, strlen(n->rel_path));
        ThTreeNode tn = {0};
        tn.parent_id = n->parent_idx;
        tn.t_in = n->t_in;
        tn.t_out = n->t_out;
        tn.depth = n->depth;
        tn.kind = n->is_dir ? TH_NODE_DIR : TH_NODE_FILE;
        tn.flags = n->flags;
        tn.name_off = path_off;
        tn.file_id = n->file_id;
        tn.content_hash = n->content_hash;

        if (!n->is_dir) {
            tn.first_sym = total_syms;
            tn.sym_count = n->extracted.sym_count;
            for (uint32_t s = 0; s < n->extracted.sym_count; s++) {
                ThParsedSymbol *ps = &n->extracted.symbols[s];
                ThSymbolOutline so = {0};
                so.file_id = n->file_id;
                so.name_off = strtab_add(&strtab, ps->name, strlen(ps->name));
                so.sig_start = ps->sig_start;
                so.sig_end = ps->sig_end;
                so.body_start = ps->body_start;
                so.body_end = ps->body_end;
                so.doc_start = ps->doc_start;
                so.doc_len = ps->doc_len;
                so.kind = ps->kind;
                so.parent_sym_idx = ps->parent_sym_idx;
                bb_append(&syms_buf, &so, sizeof(so));
                total_syms++;
            }

            ThFileMeta fm = {0};
            fm.node_id = i;
            fm.byte_size = n->byte_size;
            fm.line_count = n->line_count;
            fm.token_len = n->token_len;
            fm.mtime_ns = n->mtime_ns;
            fm.path_off = path_off;
            fm.lang_id = n->lang_id;
            fm.flags = n->flags;
            bb_append(&files_buf, &fm, sizeof(fm));
        }
        bb_append(&nodes_buf, &tn, sizeof(tn));
    }

    /* 2. Parse workspace manifests & resolve imports -> CSR graph */
    ManifestAliases aliases = {0};
    for (uint32_t f = 0; f < ctx.file_count; f++) {
        parse_manifest_file(&aliases, root_dir, ctx.files[f]->rel_path);
    }

    uint32_t imp_hcap = next_pow2_u32(ctx.file_count * 4 + 16);
    uint32_t imp_mask = imp_hcap - 1;
    uint32_t *imp_head = (uint32_t *)malloc(imp_hcap * sizeof(uint32_t));
    memset(imp_head, 0xFF, imp_hcap * sizeof(uint32_t));
    ThImpItem *imp_items = NULL;
    uint32_t imp_item_count = 0, imp_item_cap = 0;

    for (uint32_t f = 0; f < ctx.file_count; f++) {
        imp_bucket_index_file(imp_head, imp_mask, &imp_items, &imp_item_count, &imp_item_cap,
                              ctx.files[f]->rel_path, f);
    }

    RawEdge *edges = NULL;
    uint32_t edge_count = 0, edge_cap = 0;
    for (uint32_t f = 0; f < ctx.file_count; f++) {
        BuildNode *src = ctx.files[f];
        if (src->extracted.import_count == 0) continue;

        char src_dir[512] = {0};
        dir_of_rel(src->rel_path, src_dir, sizeof(src_dir));

        for (uint32_t im = 0; im < src->extracted.import_count; im++) {
            const char *target = src->extracted.imports[im].target;
            uint16_t w = src->extracted.imports[im].weight;
            char rewritten[320];
            const char *eff_target = target;
            if (apply_alias_rewrite(&aliases, target, rewritten, sizeof(rewritten))) {
                eff_target = rewritten;
            }
            char norm[320];
            if (!normalize_import_path(eff_target, norm, sizeof(norm))) continue;
            if (eff_target == target &&
                apply_alias_rewrite(&aliases, norm, rewritten, sizeof(rewritten))) {
                memcpy(norm, rewritten, sizeof(norm));
            }
            size_t nl = strlen(norm);
            const char *nsl = strrchr(norm, '/');
            const char *last_seg = nsl ? (nsl + 1) : norm;
            size_t lslen = strlen(last_seg);
            if (lslen == 0) continue;

            uint64_t lh = th_hash64(last_seg, lslen);
            for (uint32_t cur = imp_head[(uint32_t)lh & imp_mask];
                 cur != UINT32_MAX; cur = imp_items[cur].next) {
                uint32_t dst = imp_items[cur].file_id;
                if (dst == f) continue;
                if (imp_items[cur].hash == lh && imp_items[cur].key_len == lslen &&
                    memcmp(imp_items[cur].key, last_seg, lslen) == 0 &&
                    path_matches_norm_import(ctx.files[dst]->rel_path, norm, nl, src_dir)) {
                    if (edge_count == edge_cap) {
                        edge_cap = edge_cap ? edge_cap * 2 : 128;
                        edges = (RawEdge *)realloc(edges, edge_cap * sizeof(RawEdge));
                    }
                    edges[edge_count++] = (RawEdge){f, dst, w};
                }
            }
        }
    }
    free(aliases.rules);
    free(imp_head);
    free(imp_items);

    /* Deduplicate edges */
    if (edge_count > 1) {
        qsort(edges, edge_count, sizeof(RawEdge), cmp_edge_fwd);
        uint32_t u = 0;
        for (uint32_t i = 0; i < edge_count; i++) {
            if (u == 0 || edges[i].src != edges[u - 1].src || edges[i].dst != edges[u - 1].dst) {
                edges[u++] = edges[i];
            }
        }
        edge_count = u;
    }

    ByteBuf graph_buf = {0};
    uint32_t *fwd_row = (uint32_t *)calloc(ctx.file_count + 1, sizeof(uint32_t));
    uint32_t *fwd_tgt = (uint32_t *)malloc((edge_count ? edge_count : 1) * sizeof(uint32_t));
    uint16_t *fwd_w   = (uint16_t *)malloc((edge_count ? edge_count : 1) * sizeof(uint16_t));
    for (uint32_t i = 0; i < edge_count; i++) fwd_row[edges[i].src + 1]++;
    for (uint32_t f = 0; f < ctx.file_count; f++) fwd_row[f + 1] += fwd_row[f];
    for (uint32_t i = 0; i < edge_count; i++) {
        fwd_tgt[i] = edges[i].dst;
        fwd_w[i] = edges[i].weight;
    }

    if (edge_count > 1) qsort(edges, edge_count, sizeof(RawEdge), cmp_edge_rev);
    uint32_t *rev_row = (uint32_t *)calloc(ctx.file_count + 1, sizeof(uint32_t));
    uint32_t *rev_tgt = (uint32_t *)malloc((edge_count ? edge_count : 1) * sizeof(uint32_t));
    uint16_t *rev_w   = (uint16_t *)malloc((edge_count ? edge_count : 1) * sizeof(uint16_t));
    for (uint32_t i = 0; i < edge_count; i++) rev_row[edges[i].dst + 1]++;
    for (uint32_t f = 0; f < ctx.file_count; f++) rev_row[f + 1] += rev_row[f];
    for (uint32_t i = 0; i < edge_count; i++) {
        rev_tgt[i] = edges[i].src;
        rev_w[i] = edges[i].weight;
    }

    bb_append(&graph_buf, fwd_row, (ctx.file_count + 1) * sizeof(uint32_t));
    bb_append(&graph_buf, fwd_tgt, edge_count * sizeof(uint32_t));
    bb_append(&graph_buf, fwd_w, edge_count * sizeof(uint16_t));
    bb_pad_to(&graph_buf, 4);
    bb_append(&graph_buf, rev_row, (ctx.file_count + 1) * sizeof(uint32_t));
    bb_append(&graph_buf, rev_tgt, edge_count * sizeof(uint32_t));
    bb_append(&graph_buf, rev_w, edge_count * sizeof(uint16_t));
    bb_pad_to(&graph_buf, 4);

    free(fwd_row); free(fwd_tgt); free(fwd_w);
    free(rev_row); free(rev_tgt); free(rev_w);
    free(edges);

    /* 3. Build Trigram Inverted Index (delta-varint postings) */
    size_t total_tris = 0;
    for (uint32_t f = 0; f < ctx.file_count; f++) total_tris += ctx.files[f]->extracted.trigram_count;
    TriPair *tpairs = (TriPair *)malloc((total_tris ? total_tris : 1) * sizeof(TriPair));
    size_t tp_idx = 0;
    for (uint32_t f = 0; f < ctx.file_count; f++) {
        ThExtractedFile *ex = &ctx.files[f]->extracted;
        for (uint32_t t = 0; t < ex->trigram_count; t++) {
            tpairs[tp_idx++] = (TriPair){ex->trigrams[t], f};
        }
    }
    sort_tripairs(tpairs, tp_idx);

    ByteBuf tri_entries = {0};
    ByteBuf tri_postings = {0};
    uint32_t trigram_count = 0;
    for (size_t i = 0; i < tp_idx;) {
        uint32_t tri = tpairs[i].trigram;
        uint32_t start_off = (uint32_t)tri_postings.len;
        uint32_t prev_fid = 0;
        uint32_t df = 0;
        while (i < tp_idx && tpairs[i].trigram == tri) {
            uint32_t fid = tpairs[i].file_id;
            uint32_t delta = (df == 0) ? fid : (fid - prev_fid);
            bb_write_varint(&tri_postings, delta);
            prev_fid = fid;
            df++;
            i++;
        }
        ThTrigramEntry te = {
            .trigram = tri,
            .posting_off = start_off,
            .posting_len = (uint32_t)tri_postings.len - start_off,
            .doc_freq = df
        };
        bb_append(&tri_entries, &te, sizeof(te));
        trigram_count++;
    }
    free(tpairs);

    ByteBuf tri_buf = {0};
    bb_append(&tri_buf, tri_entries.data, tri_entries.len);
    bb_append(&tri_buf, tri_postings.data, tri_postings.len);
    free(tri_entries.data);
    free(tri_postings.data);

    /* 4. Build BM25 Inverted Index */
    size_t total_terms = 0;
    for (uint32_t f = 0; f < ctx.file_count; f++) total_terms += ctx.files[f]->extracted.term_count;
    TermPair *mpairs = (TermPair *)malloc((total_terms ? total_terms : 1) * sizeof(TermPair));
    size_t mp_idx = 0;
    for (uint32_t f = 0; f < ctx.file_count; f++) {
        ThExtractedFile *ex = &ctx.files[f]->extracted;
        for (uint32_t t = 0; t < ex->term_count; t++) {
            mpairs[mp_idx++] = (TermPair){ex->terms[t], f, ex->term_tfs[t]};
        }
    }
    if (mp_idx > 1) qsort(mpairs, mp_idx, sizeof(TermPair), cmp_termpair);

    ByteBuf bm_entries = {0};
    ByteBuf bm_postings = {0};
    uint32_t bm25_term_count = 0;
    for (size_t i = 0; i < mp_idx;) {
        const char *term = mpairs[i].term;
        uint32_t tlen = (uint32_t)strlen(term);
        uint32_t toff = strtab_add(&strtab, term, tlen);
        uint32_t post_off = (uint32_t)(bm_postings.len / sizeof(ThBm25Posting));
        uint32_t df = 0;
        while (i < mp_idx && strcmp(mpairs[i].term, term) == 0) {
            ThBm25Posting p = {
                .file_id = mpairs[i].file_id,
                .tf = mpairs[i].tf,
                .reserved = 0
            };
            bb_append(&bm_postings, &p, sizeof(p));
            df++;
            i++;
        }
        ThBm25TermEntry bte = {
            .term_off = toff,
            .term_len = tlen,
            .posting_off = post_off,
            .doc_freq = df
        };
        bb_append(&bm_entries, &bte, sizeof(bte));
        bm25_term_count++;
    }
    free(mpairs);

    ByteBuf bm_buf = {0};
    bb_append(&bm_buf, bm_entries.data, bm_entries.len);
    bb_append(&bm_buf, bm_postings.data, bm_postings.len);
    free(bm_entries.data);
    free(bm_postings.data);

    /* 5. Assemble final 64-byte aligned image & write atomically */
    ByteBuf out = {0};
    ThHeader hdr = {0};
    bb_append(&out, &hdr, sizeof(hdr)); /* placeholder header */

    ByteBuf *secs[TH_SEC_COUNT] = {
        &strtab, &nodes_buf, &files_buf, &syms_buf, &graph_buf, &tri_buf, &bm_buf
    };

    for (int s = 0; s < TH_SEC_COUNT; s++) {
        bb_pad_to(&out, 64);
        hdr.sections[s].offset = out.len;
        hdr.sections[s].size = secs[s]->len;
        bb_append(&out, secs[s]->data, secs[s]->len);
        free(secs[s]->data);
    }
    bb_pad_to(&out, 64);

    struct timespec ts;
    clock_gettime(CLOCK_REALTIME, &ts);
    memcpy(hdr.magic, TH_MAGIC, 8);
    hdr.version = TH_FORMAT_VERSION;
    hdr.generation = generation ? generation : 1;
    hdr.created_ns = (uint64_t)ts.tv_sec * 1000000000ULL + (uint64_t)ts.tv_nsec;
    hdr.node_count = ctx.node_count;
    hdr.file_count = ctx.file_count;
    hdr.symbol_count = total_syms;
    hdr.edge_count = edge_count;
    hdr.trigram_count = trigram_count;
    hdr.bm25_term_count = bm25_term_count;
    hdr.root_str_off = root_str_off;
    hdr.body_crc32 = th_crc32c(out.data + sizeof(ThHeader), out.len - sizeof(ThHeader));
    hdr.header_crc32 = th_crc32c(&hdr, offsetof(ThHeader, header_crc32));
    memcpy(out.data, &hdr, sizeof(hdr));

    static _Atomic uint64_t tmp_seq = 0;
    uint64_t seq = atomic_fetch_add(&tmp_seq, 1);
    char tmp_path[4096];
    snprintf(tmp_path, sizeof(tmp_path), "%s.tmp.%d.%llu",
             out_index_path, (int)getpid(), (unsigned long long)seq);
    int fd = open(tmp_path, O_WRONLY | O_CREAT | O_TRUNC, 0644);
    if (fd < 0) {
        free(out.data);
        build_ctx_cleanup(&ctx, root, worker_arenas, n_threads);
        return -1;
    }

    size_t written = 0;
    while (written < out.len) {
        ssize_t w = write(fd, out.data + written, out.len - written);
        if (w <= 0) {
            close(fd);
            unlink(tmp_path);
            free(out.data);
            build_ctx_cleanup(&ctx, root, worker_arenas, n_threads);
            return -1;
        }
        written += (size_t)w;
    }
    fsync(fd);
    close(fd);

    int rc = rename(tmp_path, out_index_path);
    free(out.data);
    build_ctx_cleanup(&ctx, root, worker_arenas, n_threads);
    return rc;
}

/* ---------- Fast Path Hash Maps & mmap Open / Close ---------- */

static void path_map_insert(ThPathMap *pm, const char *s, size_t len, uint32_t val) {
    uint32_t h = (uint32_t)th_hash64(s, len);
    uint32_t mask = pm->cap - 1;
    uint32_t pos = h & mask;
    while (pm->slots[pos].val_plus_1 != 0) {
        pos = (pos + 1) & mask;
    }
    pm->slots[pos].hash32 = h;
    pm->slots[pos].val_plus_1 = val + 1;
}

static void build_path_maps(ThIndex *idx) {
    uint32_t fc = idx->hdr->file_count;
    idx->file_map.cap = next_pow2_u32(fc * 2 + 8);
    idx->file_map.slots = (ThPathSlot *)calloc(idx->file_map.cap, sizeof(ThPathSlot));

    uint32_t imp_hcap = next_pow2_u32(fc * 4 + 16);
    idx->imp_mask = imp_hcap - 1;
    idx->imp_head = (uint32_t *)malloc(imp_hcap * sizeof(uint32_t));
    memset(idx->imp_head, 0xFF, imp_hcap * sizeof(uint32_t));
    uint32_t imp_cnt = 0, imp_cap = 0;

    uint64_t tok_sum = 0;
    for (uint32_t f = 0; f < fc; f++) {
        const char *p = idx->strtab + idx->files[f].path_off;
        path_map_insert(&idx->file_map, p, strlen(p), f);
        imp_bucket_index_file(idx->imp_head, idx->imp_mask, &idx->imp_items, &imp_cnt, &imp_cap, p, f);
        tok_sum += idx->files[f].token_len;
    }
    idx->base_token_len_sum = tok_sum;

    uint32_t nc = idx->hdr->node_count;
    idx->node_map.cap = next_pow2_u32(nc * 2 + 8);
    idx->node_map.slots = (ThPathSlot *)calloc(idx->node_map.cap, sizeof(ThPathSlot));
    for (uint32_t n = 0; n < nc; n++) {
        const char *p = idx->strtab + idx->nodes[n].name_off;
        path_map_insert(&idx->node_map, p, strlen(p), n);
    }
}

uint32_t th_index_find_base_file(const ThIndex *idx, const char *rel_path) {
    if (!rel_path) return UINT32_MAX;
    if (!idx->file_map.slots || idx->file_map.cap == 0) {
        for (uint32_t f = 0; f < idx->hdr->file_count; f++) {
            if (strcmp(idx->strtab + idx->files[f].path_off, rel_path) == 0) return f;
        }
        return UINT32_MAX;
    }
    size_t len = strlen(rel_path);
    uint32_t h = (uint32_t)th_hash64(rel_path, len);
    uint32_t mask = idx->file_map.cap - 1;
    uint32_t pos = h & mask;
    while (idx->file_map.slots[pos].val_plus_1 != 0) {
        if (idx->file_map.slots[pos].hash32 == h) {
            uint32_t f = idx->file_map.slots[pos].val_plus_1 - 1;
            const char *p = idx->strtab + idx->files[f].path_off;
            if (strcmp(p, rel_path) == 0) return f;
        }
        pos = (pos + 1) & mask;
    }
    return UINT32_MAX;
}

uint32_t th_index_find_node(const ThIndex *idx, const char *rel_path, size_t len) {
    if (!rel_path) return UINT32_MAX;
    if (!idx->node_map.slots || idx->node_map.cap == 0) {
        for (uint32_t i = 0; i < idx->hdr->node_count; i++) {
            const char *np = idx->strtab + idx->nodes[i].name_off;
            if (strlen(np) == len && memcmp(np, rel_path, len) == 0) return i;
        }
        return UINT32_MAX;
    }
    uint32_t h = (uint32_t)th_hash64(rel_path, len);
    uint32_t mask = idx->node_map.cap - 1;
    uint32_t pos = h & mask;
    while (idx->node_map.slots[pos].val_plus_1 != 0) {
        if (idx->node_map.slots[pos].hash32 == h) {
            uint32_t n = idx->node_map.slots[pos].val_plus_1 - 1;
            const char *np = idx->strtab + idx->nodes[n].name_off;
            if (strlen(np) == len && memcmp(np, rel_path, len) == 0) return n;
        }
        pos = (pos + 1) & mask;
    }
    return UINT32_MAX;
}

static int th_index_open_unlocked(ThIndex *idx, const char *root_dir, const char *index_path) {
    memset(idx, 0, sizeof(*idx));
    idx->fd = -1;

    int fd = open(index_path, O_RDONLY);
    if (fd < 0) return -1;

    struct stat st;
    if (fstat(fd, &st) != 0 || st.st_size < (off_t)sizeof(ThHeader)) {
        close(fd);
        return -1;
    }

    void *map = mmap(NULL, (size_t)st.st_size, PROT_READ, MAP_PRIVATE, fd, 0);
    if (map == MAP_FAILED) {
        close(fd);
        return -1;
    }

    const ThHeader *hdr = (const ThHeader *)map;
    if (memcmp(hdr->magic, TH_MAGIC, 8) != 0 || hdr->version != TH_FORMAT_VERSION) {
        munmap(map, (size_t)st.st_size);
        close(fd);
        return -1;
    }

    uint32_t hcrc = th_crc32c(hdr, offsetof(ThHeader, header_crc32));
    uint32_t bcrc = th_crc32c((const uint8_t *)map + sizeof(ThHeader),
                              (size_t)st.st_size - sizeof(ThHeader));
    if (hcrc != hdr->header_crc32 || bcrc != hdr->body_crc32) {
        munmap(map, (size_t)st.st_size);
        close(fd);
        return -1;
    }

    idx->fd = fd;
    idx->map_base = map;
    idx->map_size = (size_t)st.st_size;
    idx->hdr = hdr;

    const uint8_t *base = (const uint8_t *)map;
    idx->strtab = (const char *)(base + hdr->sections[TH_SEC_STRTAB].offset);
    idx->strtab_size = hdr->sections[TH_SEC_STRTAB].size;
    idx->nodes = (const ThTreeNode *)(base + hdr->sections[TH_SEC_TREENODES].offset);
    idx->files = (const ThFileMeta *)(base + hdr->sections[TH_SEC_FILES].offset);
    idx->symbols = (const ThSymbolOutline *)(base + hdr->sections[TH_SEC_SYMBOLS].offset);

    const uint8_t *gptr = base + hdr->sections[TH_SEC_GRAPH_CSR].offset;
    uint32_t fc = hdr->file_count;
    uint32_t ec = hdr->edge_count;
    idx->fwd_row_ptr = (const uint32_t *)gptr;
    gptr += (fc + 1) * sizeof(uint32_t);
    idx->fwd_targets = (const uint32_t *)gptr;
    gptr += ec * sizeof(uint32_t);
    idx->fwd_weights = (const uint16_t *)gptr;
    size_t fwd_w_bytes = ((ec * sizeof(uint16_t)) + 3u) & ~3u;
    gptr += fwd_w_bytes;
    idx->rev_row_ptr = (const uint32_t *)gptr;
    gptr += (fc + 1) * sizeof(uint32_t);
    idx->rev_targets = (const uint32_t *)gptr;
    gptr += ec * sizeof(uint32_t);
    idx->rev_weights = (const uint16_t *)gptr;

    const uint8_t *tptr = base + hdr->sections[TH_SEC_TRIGRAMS].offset;
    idx->trigrams = (const ThTrigramEntry *)tptr;
    size_t tri_tbl_bytes = hdr->trigram_count * sizeof(ThTrigramEntry);
    idx->trigram_postings = tptr + tri_tbl_bytes;
    idx->trigram_postings_size = hdr->sections[TH_SEC_TRIGRAMS].size - tri_tbl_bytes;

    const uint8_t *bptr = base + hdr->sections[TH_SEC_BM25].offset;
    idx->bm25_terms = (const ThBm25TermEntry *)bptr;
    size_t bm_tbl_bytes = hdr->bm25_term_count * sizeof(ThBm25TermEntry);
    idx->bm25_postings = (const ThBm25Posting *)(bptr + bm_tbl_bytes);
    idx->bm25_postings_size = hdr->sections[TH_SEC_BM25].size - bm_tbl_bytes;

    idx->root_dir = strdup(root_dir);
    idx->index_path = strdup(index_path);
    idx->overlay.tombstone_cap = fc;
    idx->overlay.tombstones = (uint8_t *)calloc((fc + 7) / 8 + 1, 1);
    build_path_maps(idx);

    return 0;
}

int th_index_open(ThIndex *idx, const char *root_dir, const char *index_path) {
    if (th_index_open_unlocked(idx, root_dir, index_path) != 0) return -1;
    idx->lock = (ThIndexLock *)calloc(1, sizeof(ThIndexLock));
    pthread_rwlockattr_t attr;
    pthread_rwlockattr_init(&attr);
#if defined(__GLIBC__)
    pthread_rwlockattr_setkind_np(&attr, PTHREAD_RWLOCK_PREFER_WRITER_NONRECURSIVE_NP);
#endif
    pthread_rwlock_init(&idx->lock->rwlock, &attr);
    pthread_rwlockattr_destroy(&attr);
    pthread_mutex_init(&idx->lock->compact_lock, NULL);
    return 0;
}

static void free_overlay_entry(ThOverlayFile *e) {
    free(e->rel_path);
    free(e->symbols);
    free(e->trigrams);
    for (uint32_t i = 0; i < e->term_count; i++) free(e->terms[i]);
    free(e->terms);
    free(e->term_tfs);
    free(e->out_edges);
    free(e->out_weights);
}

static void free_index_contents(ThIndex *idx) {
    if (idx->map_base && idx->map_base != MAP_FAILED) {
        munmap(idx->map_base, idx->map_size);
    }
    if (idx->fd >= 0) close(idx->fd);
    free(idx->file_map.slots);
    free(idx->node_map.slots);
    free(idx->imp_head);
    free(idx->imp_items);
    free(idx->root_dir);
    free(idx->index_path);
    free(idx->overlay.tombstones);
    for (uint32_t i = 0; i < idx->overlay.entry_count; i++) {
        free_overlay_entry(&idx->overlay.entries[i]);
    }
    free(idx->overlay.entries);
}

void th_index_close(ThIndex *idx) {
    if (!idx) return;
    free_index_contents(idx);
    if (idx->lock) {
        pthread_rwlock_destroy(&idx->lock->rwlock);
        pthread_mutex_destroy(&idx->lock->compact_lock);
        free(idx->lock);
    }
    memset(idx, 0, sizeof(*idx));
    idx->fd = -1;
}

void th_index_get_status(const ThIndex *idx, ThIndexStatus *out) {
    memset(out, 0, sizeof(*out));
    if (!idx || !idx->hdr) return;
    if (idx->lock) pthread_rwlock_rdlock(&idx->lock->rwlock);
    out->generation = idx->hdr->generation;
    out->nodes = idx->hdr->node_count;
    out->files = idx->hdr->file_count;
    out->symbols = idx->hdr->symbol_count;
    out->edges = idx->hdr->edge_count;
    out->trigrams = idx->hdr->trigram_count;
    out->bm25_terms = idx->hdr->bm25_term_count;
    out->overlay_entries = idx->overlay.entry_count;
    out->dirty_count = idx->overlay.dirty_count;
    if (idx->lock) pthread_rwlock_unlock(&idx->lock->rwlock);
}

/* ---------- LSM Overlay Incremental Updates ---------- */

static void mark_tombstone(ThOverlay *ov, uint32_t base_fid) {
    if (base_fid < ov->tombstone_cap) {
        ov->tombstones[base_fid >> 3] |= (uint8_t)(1u << (base_fid & 7u));
    }
}

static int th_index_remove_file_unlocked(ThIndex *idx, const char *rel_path) {
    uint32_t base_fid = th_index_find_base_file(idx, rel_path);
    if (base_fid != UINT32_MAX) {
        mark_tombstone(&idx->overlay, base_fid);
    }
    for (uint32_t i = 0; i < idx->overlay.entry_count; i++) {
        if (strcmp(idx->overlay.entries[i].rel_path, rel_path) == 0) {
            free_overlay_entry(&idx->overlay.entries[i]);
            idx->overlay.entries[i] = idx->overlay.entries[idx->overlay.entry_count - 1];
            idx->overlay.entry_count--;
            break;
        }
    }
    idx->overlay.dirty_count++;
    idx->overlay.seq++;
    return 0;
}

int th_index_remove_file(ThIndex *idx, const char *rel_path) {
    if (idx->lock) pthread_rwlock_wrlock(&idx->lock->rwlock);
    int rc = th_index_remove_file_unlocked(idx, rel_path);
    if (idx->lock) pthread_rwlock_unlock(&idx->lock->rwlock);
    return rc;
}

static int th_index_remove_prefix(ThIndex *idx, const char *dir_prefix) {
    size_t plen = strlen(dir_prefix);
    if (plen == 0) return 0;
    if (idx->lock) pthread_rwlock_wrlock(&idx->lock->rwlock);

    uint32_t removed = 0;
    for (uint32_t f = 0; f < idx->hdr->file_count; f++) {
        const char *p = idx->strtab + idx->files[f].path_off;
        if (strncmp(p, dir_prefix, plen) == 0 && p[plen] == '/') {
            mark_tombstone(&idx->overlay, f);
            removed++;
        }
    }
    for (uint32_t i = 0; i < idx->overlay.entry_count;) {
        const char *p = idx->overlay.entries[i].rel_path;
        if (strncmp(p, dir_prefix, plen) == 0 && p[plen] == '/') {
            free_overlay_entry(&idx->overlay.entries[i]);
            idx->overlay.entries[i] = idx->overlay.entries[idx->overlay.entry_count - 1];
            idx->overlay.entry_count--;
            removed++;
        } else {
            i++;
        }
    }
    if (removed > 0) {
        idx->overlay.dirty_count += removed;
        idx->overlay.seq++;
    }
    if (idx->lock) pthread_rwlock_unlock(&idx->lock->rwlock);
    return 0;
}

static int th_index_update_file_unlocked(ThIndex *idx, const char *rel_path) {
    char full[4096];
    snprintf(full, sizeof(full), "%s/%s", idx->root_dir, rel_path);

    struct stat st;
    size_t len = 0;
    uint8_t *buf = read_file_bytes(full, &len, &st);
    if (!buf) return th_index_remove_file_unlocked(idx, rel_path);
    if (th_is_binary_buffer(buf, len)) {
        free(buf);
        return th_index_remove_file_unlocked(idx, rel_path);
    }

    uint32_t base_fid = th_index_find_base_file(idx, rel_path);
    if (base_fid != UINT32_MAX) mark_tombstone(&idx->overlay, base_fid);

    Arena tmp;
    arena_init(&tmp, 64 * 1024);
    ThExtractedFile ex;
    uint8_t lang = th_detect_language(rel_path);
    th_extract_file(rel_path, lang, buf, len, &tmp, &ex);

    ThOverlayFile entry = {0};
    entry.file_id = (base_fid != UINT32_MAX)
                        ? base_fid
                        : (idx->hdr->file_count + idx->overlay.entry_count);
    entry.rel_path = strdup(rel_path);
    entry.lang_id = lang;
    entry.flags = th_detect_file_flags(rel_path);
    entry.byte_size = (uint32_t)len;
    entry.line_count = ex.line_count;
    entry.token_len = ex.token_len;
    entry.mtime_ns = (uint64_t)st.st_mtim.tv_sec * 1000000000ULL + (uint64_t)st.st_mtim.tv_nsec;
    entry.content_hash = th_hash64(buf, len);

    if (ex.sym_count > 0) {
        entry.symbols = (ThParsedSymbol *)malloc(ex.sym_count * sizeof(ThParsedSymbol));
        memcpy(entry.symbols, ex.symbols, ex.sym_count * sizeof(ThParsedSymbol));
        entry.sym_count = ex.sym_count;
    }
    if (ex.trigram_count > 0) {
        entry.trigrams = (uint32_t *)malloc(ex.trigram_count * sizeof(uint32_t));
        memcpy(entry.trigrams, ex.trigrams, ex.trigram_count * sizeof(uint32_t));
        entry.trigram_count = ex.trigram_count;
    }
    if (ex.term_count > 0) {
        entry.terms = (char **)malloc(ex.term_count * sizeof(char *));
        entry.term_tfs = (uint16_t *)malloc(ex.term_count * sizeof(uint16_t));
        memcpy(entry.term_tfs, ex.term_tfs, ex.term_count * sizeof(uint16_t));
        for (uint32_t i = 0; i < ex.term_count; i++) entry.terms[i] = strdup(ex.terms[i]);
        entry.term_count = ex.term_count;
    }

    /* Resolve outgoing import edges in O(1) via cached imp_head/imp_items + overlay */
    if (ex.import_count > 0) {
        char src_dir[512] = {0};
        dir_of_rel(rel_path, src_dir, sizeof(src_dir));
        uint32_t cap_e = 16;
        uint32_t *oe = (uint32_t *)malloc(cap_e * sizeof(uint32_t));
        uint16_t *ow = (uint16_t *)malloc(cap_e * sizeof(uint16_t));
        uint32_t oc = 0;

        for (uint32_t im = 0; im < ex.import_count; im++) {
            char norm[256];
            if (!normalize_import_path(ex.imports[im].target, norm, sizeof(norm))) continue;
            size_t nl = strlen(norm);
            const char *nsl = strrchr(norm, '/');
            const char *last_seg = nsl ? (nsl + 1) : norm;
            size_t lslen = strlen(last_seg);
            uint16_t w = ex.imports[im].weight;

            if (idx->imp_head && idx->imp_items && lslen > 0) {
                uint64_t lh = th_hash64(last_seg, lslen);
                for (uint32_t cur = idx->imp_head[(uint32_t)lh & idx->imp_mask];
                     cur != UINT32_MAX; cur = idx->imp_items[cur].next) {
                    uint32_t f = idx->imp_items[cur].file_id;
                    if (f == base_fid) continue;
                    if (f < idx->overlay.tombstone_cap &&
                        (idx->overlay.tombstones[f >> 3] & (1u << (f & 7u)))) {
                        continue;
                    }
                    if (idx->imp_items[cur].hash == lh && idx->imp_items[cur].key_len == lslen &&
                        memcmp(idx->imp_items[cur].key, last_seg, lslen) == 0 &&
                        path_matches_norm_import(idx->strtab + idx->files[f].path_off, norm, nl, src_dir)) {
                        bool dup = false;
                        for (uint32_t k = 0; k < oc; k++) {
                            if (oe[k] == f) { dup = true; break; }
                        }
                        if (!dup) {
                            if (oc == cap_e) {
                                cap_e *= 2;
                                oe = (uint32_t *)realloc(oe, cap_e * sizeof(uint32_t));
                                ow = (uint16_t *)realloc(ow, cap_e * sizeof(uint16_t));
                            }
                            oe[oc] = f;
                            ow[oc] = w;
                            oc++;
                        }
                    }
                }
            }
            for (uint32_t i = 0; i < idx->overlay.entry_count; i++) {
                const char *dp = idx->overlay.entries[i].rel_path;
                if (strcmp(dp, rel_path) == 0) continue;
                uint32_t dslot = idx->hdr->file_count + i;
                if (path_matches_norm_import(dp, norm, nl, src_dir)) {
                    bool dup = false;
                    for (uint32_t k = 0; k < oc; k++) {
                        if (oe[k] == dslot) { dup = true; break; }
                    }
                    if (!dup) {
                        if (oc == cap_e) {
                            cap_e *= 2;
                            oe = (uint32_t *)realloc(oe, cap_e * sizeof(uint32_t));
                            ow = (uint16_t *)realloc(ow, cap_e * sizeof(uint16_t));
                        }
                        oe[oc] = dslot;
                        ow[oc] = w;
                        oc++;
                    }
                }
            }
        }
        if (oc > 0) {
            entry.out_edges = oe;
            entry.out_weights = ow;
            entry.out_edge_count = oc;
        } else {
            free(oe);
            free(ow);
        }
    }

    bool replaced = false;
    for (uint32_t i = 0; i < idx->overlay.entry_count; i++) {
        if (strcmp(idx->overlay.entries[i].rel_path, rel_path) == 0) {
            entry.file_id = idx->overlay.entries[i].file_id;
            free_overlay_entry(&idx->overlay.entries[i]);
            idx->overlay.entries[i] = entry;
            replaced = true;
            break;
        }
    }
    if (!replaced) {
        if (idx->overlay.entry_count == idx->overlay.entry_cap) {
            uint32_t nc = idx->overlay.entry_cap ? idx->overlay.entry_cap * 2 : 16;
            idx->overlay.entries = (ThOverlayFile *)realloc(
                idx->overlay.entries, nc * sizeof(ThOverlayFile));
            idx->overlay.entry_cap = nc;
        }
        idx->overlay.entries[idx->overlay.entry_count++] = entry;
    }
    idx->overlay.dirty_count++;
    idx->overlay.seq++;

    free(buf);
    arena_free(&tmp);
    return 0;
}

int th_index_update_file(ThIndex *idx, const char *rel_path) {
    if (idx->lock) pthread_rwlock_wrlock(&idx->lock->rwlock);
    int rc = th_index_update_file_unlocked(idx, rel_path);
    if (idx->lock) pthread_rwlock_unlock(&idx->lock->rwlock);
    return rc;
}

int th_index_compact(ThIndex *idx) {
    if (idx->lock) pthread_mutex_lock(&idx->lock->compact_lock);

    if (idx->lock) pthread_rwlock_rdlock(&idx->lock->rwlock);
    uint64_t next_gen = idx->hdr->generation + 1;
    uint64_t seq_before = idx->overlay.seq;
    char *root = strdup(idx->root_dir);
    char *ipath = strdup(idx->index_path);
    if (idx->lock) pthread_rwlock_unlock(&idx->lock->rwlock);

    if (th_index_build(root, ipath, next_gen) != 0) {
        free(root);
        free(ipath);
        if (idx->lock) pthread_mutex_unlock(&idx->lock->compact_lock);
        return -1;
    }

    ThIndex new_idx;
    if (th_index_open_unlocked(&new_idx, root, ipath) != 0) {
        free(root);
        free(ipath);
        if (idx->lock) pthread_mutex_unlock(&idx->lock->compact_lock);
        return -1;
    }
    free(root);
    free(ipath);

    if (idx->lock) pthread_rwlock_wrlock(&idx->lock->rwlock);
    /* Preserve overlay entries if concurrent mutations occurred during build */
    char **recheck = NULL;
    uint32_t recheck_count = 0;
    if (idx->overlay.seq != seq_before && idx->overlay.entry_count > 0) {
        recheck_count = idx->overlay.entry_count;
        recheck = (char **)malloc(recheck_count * sizeof(char *));
        for (uint32_t i = 0; i < recheck_count; i++) {
            recheck[i] = strdup(idx->overlay.entries[i].rel_path);
        }
    }

    ThIndexLock *saved_lock = idx->lock;
    free_index_contents(idx);
    *idx = new_idx;
    idx->lock = saved_lock;

    for (uint32_t i = 0; i < recheck_count; i++) {
        th_index_update_file_unlocked(idx, recheck[i]);
        free(recheck[i]);
    }
    free(recheck);

    if (idx->lock) pthread_rwlock_unlock(&idx->lock->rwlock);
    if (idx->lock) pthread_mutex_unlock(&idx->lock->compact_lock);
    return 0;
}

/* ---------- Background inotify Live Watcher ---------- */

typedef struct {
    int   wd;
    char *rel_dir;
} WatchDir;

typedef struct {
    char    *rel_path;
    bool     is_delete;
    uint64_t deadline_ms;
} PendingEvent;

struct ThWatcher {
    ThIndex      *idx;
    int           inotify_fd;
    int           stop_pipe[2];
    pthread_t     thread;
    bool          running;
    pthread_t     compact_thread;
    bool          has_compact_thread;
    _Atomic bool  compact_running;
    uint32_t      debounce_ms;
    uint32_t      compact_threshold;
    GitIgnoreList gl;
    WatchDir     *watches;
    uint32_t      watch_count;
    uint32_t      watch_cap;
    PendingEvent *pending;
    uint32_t      pending_count;
    uint32_t      pending_cap;
};

static void *compact_worker_main(void *arg) {
    ThWatcher *w = (ThWatcher *)arg;
    th_index_compact(w->idx);
    atomic_store(&w->compact_running, false);
    return NULL;
}

static void watcher_trigger_bg_compact(ThWatcher *w) {
    if (atomic_exchange(&w->compact_running, true)) return;
    if (w->has_compact_thread) {
        pthread_join(w->compact_thread, NULL);
        w->has_compact_thread = false;
    }
    if (pthread_create(&w->compact_thread, NULL, compact_worker_main, w) == 0) {
        w->has_compact_thread = true;
    } else {
        atomic_store(&w->compact_running, false);
        th_index_compact(w->idx);
    }
}

static uint64_t monotonic_ms(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000ULL + (uint64_t)ts.tv_nsec / 1000000ULL;
}

static const char *watcher_find_dir(const ThWatcher *w, int wd) {
    for (uint32_t i = 0; i < w->watch_count; i++) {
        if (w->watches[i].wd == wd) return w->watches[i].rel_dir;
    }
    return NULL;
}

static void watcher_add_watch(ThWatcher *w, int wd, const char *rel_dir) {
    for (uint32_t i = 0; i < w->watch_count; i++) {
        if (w->watches[i].wd == wd) {
            free(w->watches[i].rel_dir);
            w->watches[i].rel_dir = strdup(rel_dir);
            return;
        }
    }
    if (w->watch_count == w->watch_cap) {
        uint32_t nc = w->watch_cap ? w->watch_cap * 2 : 32;
        w->watches = (WatchDir *)realloc(w->watches, nc * sizeof(WatchDir));
        w->watch_cap = nc;
    }
    w->watches[w->watch_count++] = (WatchDir){ wd, strdup(rel_dir) };
}

static void watcher_remove_watch_prefix(ThWatcher *w, const char *rel_dir) {
    size_t len = strlen(rel_dir);
    for (uint32_t i = 0; i < w->watch_count;) {
        const char *d = w->watches[i].rel_dir;
        if (strcmp(d, rel_dir) == 0 ||
            (len > 0 && strncmp(d, rel_dir, len) == 0 && d[len] == '/')) {
            inotify_rm_watch(w->inotify_fd, w->watches[i].wd);
            free(w->watches[i].rel_dir);
            w->watches[i] = w->watches[w->watch_count - 1];
            w->watch_count--;
        } else {
            i++;
        }
    }
}

static void watcher_enqueue(ThWatcher *w, const char *rel_path, bool is_delete, uint64_t deadline) {
    for (uint32_t i = 0; i < w->pending_count; i++) {
        if (strcmp(w->pending[i].rel_path, rel_path) == 0) {
            w->pending[i].is_delete = is_delete;
            w->pending[i].deadline_ms = deadline;
            return;
        }
    }
    if (w->pending_count == w->pending_cap) {
        uint32_t nc = w->pending_cap ? w->pending_cap * 2 : 32;
        w->pending = (PendingEvent *)realloc(w->pending, nc * sizeof(PendingEvent));
        w->pending_cap = nc;
    }
    w->pending[w->pending_count++] = (PendingEvent){
        .rel_path = strdup(rel_path),
        .is_delete = is_delete,
        .deadline_ms = deadline
    };
}

static void watcher_collect_gitignore(ThWatcher *w, const char *rel_dir) {
    char full_dir[4096];
    if (rel_dir[0] == '\0') snprintf(full_dir, sizeof(full_dir), "%s", w->idx->root_dir);
    else snprintf(full_dir, sizeof(full_dir), "%s/%s", w->idx->root_dir, rel_dir);

    parse_gitignore_file(&w->gl, full_dir, rel_dir);

    DIR *d = opendir(full_dir);
    if (!d) return;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (is_ignored_name(ent->d_name)) continue;
        char rel[3072];
        if (rel_dir[0] == '\0') snprintf(rel, sizeof(rel), "%s", ent->d_name);
        else {
            int rn = snprintf(rel, sizeof(rel), "%s/%s", rel_dir, ent->d_name);
            if (rn < 0 || (size_t)rn >= sizeof(rel)) continue;
        }
        char full[8192];
        int fn = snprintf(full, sizeof(full), "%s/%s", w->idx->root_dir, rel);
        if (fn < 0 || (size_t)fn >= sizeof(full)) continue;
        struct stat st;
        if (lstat(full, &st) != 0 || S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode)) continue;
        if (gitignore_is_ignored_path(&w->gl, rel, true)) continue;
        watcher_collect_gitignore(w, rel);
    }
    closedir(d);
}

static void watcher_reload_gitignore(ThWatcher *w) {
    gitignore_free_from(&w->gl, 0);
    watcher_collect_gitignore(w, "");
}

static void watcher_add_dir_tree(ThWatcher *w, const char *rel_dir, bool enqueue_files) {
    char full_dir[4096];
    if (rel_dir[0] == '\0') snprintf(full_dir, sizeof(full_dir), "%s", w->idx->root_dir);
    else snprintf(full_dir, sizeof(full_dir), "%s/%s", w->idx->root_dir, rel_dir);

    uint32_t mask = IN_CLOSE_WRITE | IN_MODIFY | IN_MOVED_TO | IN_MOVED_FROM |
                    IN_CREATE | IN_DELETE | IN_DELETE_SELF | IN_MOVE_SELF;
    int wd = inotify_add_watch(w->inotify_fd, full_dir, mask);
    if (wd >= 0) watcher_add_watch(w, wd, rel_dir);

    DIR *d = opendir(full_dir);
    if (!d) return;
    uint64_t dl = monotonic_ms() + w->debounce_ms;
    struct dirent *ent;
    while ((ent = readdir(d)) != NULL) {
        if (is_ignored_name(ent->d_name)) continue;
        char rel[3072];
        if (rel_dir[0] == '\0') snprintf(rel, sizeof(rel), "%s", ent->d_name);
        else {
            int rn = snprintf(rel, sizeof(rel), "%s/%s", rel_dir, ent->d_name);
            if (rn < 0 || (size_t)rn >= sizeof(rel)) continue;
        }
        char full[8192];
        int fn = snprintf(full, sizeof(full), "%s/%s", w->idx->root_dir, rel);
        if (fn < 0 || (size_t)fn >= sizeof(full)) continue;
        struct stat st;
        if (lstat(full, &st) != 0 || S_ISLNK(st.st_mode)) continue;
        bool is_dir = S_ISDIR(st.st_mode);
        if (gitignore_is_ignored_path(&w->gl, rel, is_dir)) continue;
        if (is_dir) {
            watcher_add_dir_tree(w, rel, enqueue_files);
        } else if (enqueue_files && S_ISREG(st.st_mode)) {
            watcher_enqueue(w, rel, false, dl);
        }
    }
    closedir(d);
}

static void watcher_drain_inotify(ThWatcher *w) {
    alignas(struct inotify_event) char buf[8192];
    for (;;) {
        ssize_t n = read(w->inotify_fd, buf, sizeof(buf));
        if (n <= 0) break;

        uint64_t dl = monotonic_ms() + w->debounce_ms;
        ssize_t off = 0;
        while (off < n) {
            const struct inotify_event *ev = (const struct inotify_event *)(buf + off);
            off += (ssize_t)sizeof(struct inotify_event) + ev->len;

            if (ev->mask & IN_Q_OVERFLOW) {
                th_index_compact(w->idx);
                continue;
            }
            if (ev->mask & IN_IGNORED) continue;

            const char *dir_rel = watcher_find_dir(w, ev->wd);
            if (!dir_rel) continue;

            if (ev->len == 0 || ev->name[0] == '\0') {
                if ((ev->mask & (IN_DELETE_SELF | IN_MOVE_SELF)) && dir_rel[0] != '\0') {
                    char *dcopy = strdup(dir_rel);
                    watcher_remove_watch_prefix(w, dcopy);
                    th_index_remove_prefix(w->idx, dcopy);
                    free(dcopy);
                }
                continue;
            }

            if (is_ignored_name(ev->name)) continue;

            char rel[3072];
            if (dir_rel[0] == '\0') snprintf(rel, sizeof(rel), "%s", ev->name);
            else {
                int rn = snprintf(rel, sizeof(rel), "%s/%s", dir_rel, ev->name);
                if (rn < 0 || (size_t)rn >= sizeof(rel)) continue;
            }

            if (strcmp(ev->name, ".gitignore") == 0) {
                watcher_reload_gitignore(w);
            }

            bool is_dir = (ev->mask & IN_ISDIR) != 0;
            if (gitignore_is_ignored_path(&w->gl, rel, is_dir)) continue;

            if (is_dir) {
                if (ev->mask & (IN_CREATE | IN_MOVED_TO)) {
                    watcher_add_dir_tree(w, rel, true);
                } else if (ev->mask & (IN_DELETE | IN_MOVED_FROM)) {
                    watcher_remove_watch_prefix(w, rel);
                    th_index_remove_prefix(w->idx, rel);
                }
            } else {
                if (ev->mask & (IN_DELETE | IN_MOVED_FROM)) {
                    watcher_enqueue(w, rel, true, dl);
                } else if (ev->mask & (IN_CLOSE_WRITE | IN_MODIFY | IN_MOVED_TO | IN_CREATE)) {
                    watcher_enqueue(w, rel, false, dl);
                }
            }
        }
    }
}

static void watcher_flush_ready(ThWatcher *w, uint64_t now) {
    bool touched = false;
    for (uint32_t i = 0; i < w->pending_count;) {
        if (w->pending[i].deadline_ms <= now) {
            PendingEvent ev = w->pending[i];
            w->pending[i] = w->pending[w->pending_count - 1];
            w->pending_count--;

            if (ev.is_delete) th_index_remove_file(w->idx, ev.rel_path);
            else th_index_update_file(w->idx, ev.rel_path);

            free(ev.rel_path);
            touched = true;
        } else {
            i++;
        }
    }

    if (touched && w->compact_threshold > 0) {
        ThIndexStatus st;
        th_index_get_status(w->idx, &st);
        if (st.dirty_count >= w->compact_threshold) {
            watcher_trigger_bg_compact(w);
        }
    }
}

static void *watcher_thread_main(void *arg) {
    ThWatcher *w = (ThWatcher *)arg;
    struct pollfd pfds[2] = {
        { .fd = w->inotify_fd, .events = POLLIN },
        { .fd = w->stop_pipe[0], .events = POLLIN }
    };

    for (;;) {
        int timeout = -1;
        uint64_t now = monotonic_ms();
        if (w->pending_count > 0) {
            uint64_t min_dl = w->pending[0].deadline_ms;
            for (uint32_t i = 1; i < w->pending_count; i++) {
                if (w->pending[i].deadline_ms < min_dl) min_dl = w->pending[i].deadline_ms;
            }
            timeout = (min_dl <= now) ? 0 : (int)(min_dl - now);
        }

        int rc = poll(pfds, 2, timeout);
        if (rc < 0 && errno == EINTR) continue;
        if (pfds[1].revents & POLLIN) break;

        if (pfds[0].revents & POLLIN) {
            watcher_drain_inotify(w);
        }
        watcher_flush_ready(w, monotonic_ms());
    }
    return NULL;
}

int th_watcher_start(ThIndex *idx, uint32_t debounce_ms, uint32_t compact_threshold,
                     ThWatcher **out_watcher) {
    *out_watcher = NULL;
    int ifd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (ifd < 0) return -1;

    int sp[2];
    if (pipe2(sp, O_NONBLOCK | O_CLOEXEC) != 0) {
        close(ifd);
        return -1;
    }

    ThWatcher *w = (ThWatcher *)calloc(1, sizeof(ThWatcher));
    w->idx = idx;
    w->inotify_fd = ifd;
    w->stop_pipe[0] = sp[0];
    w->stop_pipe[1] = sp[1];
    w->debounce_ms = debounce_ms ? debounce_ms : 50;
    w->compact_threshold = compact_threshold ? compact_threshold : 64;

    watcher_collect_gitignore(w, "");
    watcher_add_dir_tree(w, "", false);

    if (pthread_create(&w->thread, NULL, watcher_thread_main, w) != 0) {
        for (uint32_t i = 0; i < w->watch_count; i++) free(w->watches[i].rel_dir);
        free(w->watches);
        gitignore_free(&w->gl);
        close(sp[0]);
        close(sp[1]);
        close(ifd);
        free(w);
        return -1;
    }
    w->running = true;
    *out_watcher = w;
    return 0;
}

void th_watcher_stop(ThWatcher *w) {
    if (!w) return;
    if (w->running) {
        char b = 1;
        ssize_t wr = write(w->stop_pipe[1], &b, 1);
        (void)wr;
        pthread_join(w->thread, NULL);
        w->running = false;
    }
    if (w->has_compact_thread) {
        pthread_join(w->compact_thread, NULL);
        w->has_compact_thread = false;
    }
    for (uint32_t i = 0; i < w->watch_count; i++) {
        inotify_rm_watch(w->inotify_fd, w->watches[i].wd);
        free(w->watches[i].rel_dir);
    }
    free(w->watches);
    for (uint32_t i = 0; i < w->pending_count; i++) {
        free(w->pending[i].rel_path);
    }
    free(w->pending);
    gitignore_free(&w->gl);
    close(w->stop_pipe[0]);
    close(w->stop_pipe[1]);
    close(w->inotify_fd);
    free(w);
}
