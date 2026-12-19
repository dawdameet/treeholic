#include "arena.h"
#include "index.h"
#include "json.h"

#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>

static void ensure_parent_dir(const char *path) {
    char buf[4096];
    snprintf(buf, sizeof(buf), "%s", path);
    char *slash = strrchr(buf, '/');
    if (slash && slash != buf) {
        *slash = '\0';
        mkdir(buf, 0755);
    }
}

static void print_locate_json(FILE *out, const ThLocateResp *r) {
    fputs("{\"hits\":[", out);
    for (uint32_t i = 0; i < r->count; i++) {
        const ThLocateHit *h = &r->hits[i];
        if (i > 0) fputc(',', out);
        fputs("{\"path\":", out);
        th_json_print_str(out, h->path);
        fputs(",\"symbol\":", out);
        th_json_print_str(out, h->symbol);
        fputs(",\"kind\":", out);
        th_json_print_str(out, th_sym_kind_name(h->kind));
        fprintf(out, ",\"span\":[%u,%u],\"score\":%.4f,\"reasons\":[",
                h->start_line, h->end_line, h->score);
        for (uint32_t j = 0; j < h->reason_count; j++) {
            if (j > 0) fputc(',', out);
            th_json_print_str(out, h->reasons[j]);
        }
        fputs("]}", out);
    }
    fputs("]}", out);
}

static void print_grep_json(FILE *out, const ThGrepResp *r) {
    fputs("{\"hits\":[", out);
    for (uint32_t i = 0; i < r->count; i++) {
        const ThGrepHit *h = &r->hits[i];
        if (i > 0) fputc(',', out);
        fputs("{\"path\":", out);
        th_json_print_str(out, h->path);
        fprintf(out, ",\"line\":%u,\"col\":%u,\"snippet\":", h->line, h->col);
        th_json_print_str(out, h->snippet);
        fputs(",\"enclosing_symbol\":", out);
        th_json_print_str(out, h->enclosing_symbol);
        fputc('}', out);
    }
    fprintf(out, "],\"files_scanned\":%u,\"truncated\":%s}",
            r->files_scanned, r->truncated ? "true" : "false");
}

static void print_pack_json(FILE *out, const ThPackResp *r) {
    fprintf(out, "{\"used_tokens\":%u,\"omitted_candidates\":%u,\"blocks\":[",
            r->used_tokens, r->omitted_candidates);
    for (uint32_t i = 0; i < r->block_count; i++) {
        const ThPackBlock *b = &r->blocks[i];
        if (i > 0) fputc(',', out);
        fprintf(out, "{\"ring\":%u,\"path\":", b->ring);
        th_json_print_str(out, b->path);
        fprintf(out, ",\"start_line\":%u,\"end_line\":%u,\"mode\":",
                b->start_line, b->end_line);
        th_json_print_str(out, b->mode);
        fprintf(out, ",\"tokens\":%u,\"content\":", b->tokens);
        th_json_print_str(out, b->content);
        fputc('}', out);
    }
    fputs("]}", out);
}

static void print_status_json(FILE *out, const ThIndex *idx) {
    ThIndexStatus st;
    th_index_get_status(idx, &st);
    fprintf(out,
            "{\"generation\":%llu,\"nodes\":%u,\"files\":%u,\"symbols\":%u,"
            "\"edges\":%u,\"trigrams\":%u,\"bm25_terms\":%u,\"overlay_entries\":%u,\"dirty_count\":%u}",
            (unsigned long long)st.generation,
            st.nodes,
            st.files,
            st.symbols,
            st.edges,
            st.trigrams,
            st.bm25_terms,
            st.overlay_entries,
            st.dirty_count);
}

static void print_extract_json(FILE *out, const ThExtractResp *r) {
    if (!r->found) {
        fputs("{\"found\":false}", out);
        return;
    }
    fputs("{\"found\":true,\"path\":", out);
    th_json_print_str(out, r->path);
    fputs(",\"symbol\":", out);
    th_json_print_str(out, r->symbol);
    fputs(",\"kind\":", out);
    th_json_print_str(out, th_sym_kind_name(r->kind));
    fprintf(out, ",\"start_line\":%u,\"end_line\":%u,\"tokens\":%u,\"content\":",
            r->start_line, r->end_line, r->tokens);
    th_json_print_str(out, r->content);
    fputc('}', out);
}

static void print_tree_json(FILE *out, const ThTreeResp *r) {
    fprintf(out, "{\"total_files\":%u,\"total_lines\":%u,\"total_tokens\":%llu,\"entries\":[",
            r->total_files, r->total_lines, (unsigned long long)r->total_tokens);
    for (uint32_t i = 0; i < r->count; i++) {
        const ThTreeEntry *e = &r->entries[i];
        if (i > 0) fputc(',', out);
        fputs("{\"path\":", out);
        th_json_print_str(out, e->path);
        fprintf(out, ",\"kind\":\"%s\",\"depth\":%u,\"files\":%u,\"lines\":%u,\"tokens\":%u}",
                e->is_dir ? "dir" : "file", e->depth, e->files, e->lines, e->tokens);
    }
    fputs("]}", out);
}

/* ---------- Multi-Root Cache & MCP JSON-RPC over stdio ---------- */

typedef struct {
    char      *canon_root;
    ThIndex    idx;
    ThWatcher *watcher;
} RootEntry;

typedef struct {
    char       default_root[4096];
    char       custom_index_path[4096];
    bool       has_custom_index;
    RootEntry *entries;
    uint32_t   count;
    uint32_t   cap;
} MultiRootCache;

static int resolve_dir_canon(const char *path, char *out, size_t out_sz) {
    char *rp = realpath(path, NULL);
    if (!rp) return -1;
    struct stat st;
    if (stat(rp, &st) != 0 || !S_ISDIR(st.st_mode)) {
        free(rp);
        return -1;
    }
    int n = snprintf(out, out_sz, "%s", rp);
    free(rp);
    return (n < 0 || (size_t)n >= out_sz) ? -1 : 0;
}

static ThIndex *cache_get_or_open(MultiRootCache *cache, const char *req_root,
                                  char *err_buf, size_t err_sz) {
    const char *raw = (req_root && req_root[0]) ? req_root : cache->default_root;
    char canon[4096];
    if (resolve_dir_canon(raw, canon, sizeof(canon)) != 0) {
        snprintf(err_buf, err_sz, "Invalid or inaccessible root directory: %.256s", raw);
        return NULL;
    }

    for (uint32_t i = 0; i < cache->count; i++) {
        if (strcmp(cache->entries[i].canon_root, canon) == 0) {
            return &cache->entries[i].idx;
        }
    }

    char ipath[4608];
    if (cache->has_custom_index && strcmp(canon, cache->default_root) == 0) {
        snprintf(ipath, sizeof(ipath), "%s", cache->custom_index_path);
    } else {
        snprintf(ipath, sizeof(ipath), "%s/.treeholic/base.idx", canon);
    }

    RootEntry entry;
    memset(&entry, 0, sizeof(entry));
    entry.canon_root = strdup(canon);

    if (th_index_open(&entry.idx, canon, ipath) != 0) {
        ensure_parent_dir(ipath);
        if (th_index_build(canon, ipath, 1) != 0 ||
            th_index_open(&entry.idx, canon, ipath) != 0) {
            snprintf(err_buf, err_sz, "Failed to build or open index for root: %.256s", canon);
            free(entry.canon_root);
            return NULL;
        }
    }

    if (th_watcher_start(&entry.idx, 50, 64, &entry.watcher) != 0) {
        fprintf(stderr, "treeholic: warning: failed to start inotify watcher for %s\n", canon);
        entry.watcher = NULL;
    }

    if (cache->count == cache->cap) {
        uint32_t nc = cache->cap ? cache->cap * 2 : 4;
        cache->entries = (RootEntry *)realloc(cache->entries, nc * sizeof(RootEntry));
        cache->cap = nc;
    }
    cache->entries[cache->count] = entry;
    return &cache->entries[cache->count++].idx;
}

static void cache_destroy(MultiRootCache *cache) {
    for (uint32_t i = 0; i < cache->count; i++) {
        th_watcher_stop(cache->entries[i].watcher);
        th_index_close(&cache->entries[i].idx);
        free(cache->entries[i].canon_root);
    }
    free(cache->entries);
    memset(cache, 0, sizeof(*cache));
}

static void emit_rpc_id(FILE *out, const JVal *id) {
    if (!id || id->type == J_NULL) fputs("null", out);
    else if (id->type == J_NUM) fprintf(out, "%.0f", id->u.nval);
    else if (id->type == J_STR) th_json_print_str(out, id->u.sval);
    else fputs("null", out);
}

static bool tool_is(const char *tname, const char *snake, const char *dotted) {
    return strcmp(tname, snake) == 0 || strcmp(tname, dotted) == 0;
}

static int run_mcp_serve(const char *default_root, const char *custom_index_path) {
    MultiRootCache cache;
    memset(&cache, 0, sizeof(cache));
    if (resolve_dir_canon(default_root, cache.default_root, sizeof(cache.default_root)) != 0) {
        snprintf(cache.default_root, sizeof(cache.default_root), "%s", default_root);
    }
    if (custom_index_path && custom_index_path[0]) {
        snprintf(cache.custom_index_path, sizeof(cache.custom_index_path), "%s", custom_index_path);
        cache.has_custom_index = true;
    }

    char init_err[512] = {0};
    if (!cache_get_or_open(&cache, cache.default_root, init_err, sizeof(init_err))) {
        fprintf(stderr, "%s\n", init_err[0] ? init_err : "Failed to initialize default root");
        cache_destroy(&cache);
        return 1;
    }

    char *line = NULL;
    size_t line_cap = 0;
    ssize_t nread = 0;
    Arena req_arena;
    arena_init(&req_arena, 128 * 1024);

    while ((nread = getline(&line, &line_cap, stdin)) >= 0) {
        arena_reset(&req_arena);
        size_t len = (size_t)nread;
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) line[--len] = '\0';
        if (len == 0) continue;

        JVal *msg = th_json_parse(line, &req_arena);
        if (!msg) continue;

        const char *method = th_json_str(msg, "method", NULL);
        const JVal *id = th_json_get(msg, "id");
        const JVal *params = th_json_get(msg, "params");
        if (!method) continue;

        if (strncmp(method, "notifications/", 12) == 0) {
            continue;
        }
        if (strcmp(method, "ping") == 0) {
            fputs("{\"jsonrpc\":\"2.0\",\"id\":", stdout);
            emit_rpc_id(stdout, id);
            fputs(",\"result\":{}}\n", stdout);
            fflush(stdout);
            continue;
        }
        if (strcmp(method, "initialize") == 0) {
            fputs("{\"jsonrpc\":\"2.0\",\"id\":", stdout);
            emit_rpc_id(stdout, id);
            fputs(",\"result\":{\"protocolVersion\":\"2024-11-05\","
                  "\"capabilities\":{\"tools\":{}},"
                  "\"serverInfo\":{\"name\":\"treeholic\",\"version\":\"0.1.0\"}}}\n",
                  stdout);
            fflush(stdout);
            continue;
        }
        if (strcmp(method, "tools/list") == 0) {
            fputs("{\"jsonrpc\":\"2.0\",\"id\":", stdout);
            emit_rpc_id(stdout, id);
            fputs(",\"result\":{\"tools\":["
                  "{\"name\":\"context_locate\",\"description\":\"Hierarchy and dependency-aware code locator\",\"inputSchema\":{\"type\":\"object\",\"properties\":{\"root\":{\"type\":\"string\"},\"query\":{\"type\":\"string\"},\"anchor\":{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"},\"line\":{\"type\":\"integer\"}}},\"subtree\":{\"type\":\"string\"},\"k\":{\"type\":\"integer\"}}}},"
                  "{\"name\":\"context_grep_cone\",\"description\":\"Tree/graph-scoped exact or regex grep\",\"inputSchema\":{\"type\":\"object\",\"properties\":{\"root\":{\"type\":\"string\"},\"pattern\":{\"type\":\"string\"},\"regex\":{\"type\":\"boolean\"},\"anchor\":{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"},\"line\":{\"type\":\"integer\"}}},\"scope\":{\"type\":\"string\",\"enum\":[\"subtree\",\"graph_2hop\",\"global\"]},\"subtree\":{\"type\":\"string\"},\"max_hits\":{\"type\":\"integer\"}},\"required\":[\"pattern\"]}},"
                  "{\"name\":\"context_pack\",\"description\":\"Token-budgeted ring context packer\",\"inputSchema\":{\"type\":\"object\",\"properties\":{\"root\":{\"type\":\"string\"},\"targets\":{\"type\":\"array\",\"items\":{\"type\":\"object\",\"properties\":{\"path\":{\"type\":\"string\"},\"start_line\":{\"type\":\"integer\"},\"end_line\":{\"type\":\"integer\"}}}},\"query\":{\"type\":\"string\"},\"budget_tokens\":{\"type\":\"integer\"},\"include_tests\":{\"type\":\"boolean\"}}}},"
                  "{\"name\":\"context_extract\",\"description\":\"Extract the exact enclosing AST symbol or span at a file path and line\",\"inputSchema\":{\"type\":\"object\",\"properties\":{\"root\":{\"type\":\"string\"},\"path\":{\"type\":\"string\"},\"line\":{\"type\":\"integer\"},\"symbol\":{\"type\":\"string\"}},\"required\":[\"path\"]}},"
                  "{\"name\":\"context_tree\",\"description\":\"Directory token-count rollup and instant glob path finder from mmap index\",\"inputSchema\":{\"type\":\"object\",\"properties\":{\"root\":{\"type\":\"string\"},\"subtree\":{\"type\":\"string\"},\"pattern\":{\"type\":\"string\"},\"max_depth\":{\"type\":\"integer\"},\"limit\":{\"type\":\"integer\"}}}},"
                  "{\"name\":\"context_reindex\",\"description\":\"Update a single file in the live overlay or compact the full index\",\"inputSchema\":{\"type\":\"object\",\"properties\":{\"root\":{\"type\":\"string\"},\"path\":{\"type\":\"string\"}}}},"
                  "{\"name\":\"context_status\",\"description\":\"Index health and stats\",\"inputSchema\":{\"type\":\"object\",\"properties\":{\"root\":{\"type\":\"string\"}}}}"
                  "]}}\n",
                  stdout);
            fflush(stdout);
            continue;
        }
        if (strcmp(method, "tools/call") == 0 && params) {
            const char *tname = th_json_str(params, "name", "");
            const JVal *args = th_json_get(params, "arguments");
            const char *req_root = th_json_str(args, "root", NULL);

            char err_buf[512] = {0};
            ThIndex *idx = cache_get_or_open(&cache, req_root, err_buf, sizeof(err_buf));
            if (!idx) {
                fputs("{\"jsonrpc\":\"2.0\",\"id\":", stdout);
                emit_rpc_id(stdout, id);
                fputs(",\"result\":{\"isError\":true,\"content\":[{\"type\":\"text\",\"text\":", stdout);
                th_json_print_str(stdout, err_buf);
                fputs("}]}}\n", stdout);
                fflush(stdout);
                continue;
            }

            /* Capture tool JSON payload into a temp memstream */
            char *payload = NULL;
            size_t plen = 0;
            FILE *mem = open_memstream(&payload, &plen);

            if (tool_is(tname, "context_locate", "context.locate")) {
                const JVal *anc = th_json_get(args, "anchor");
                ThLocateReq req = {
                    .query = th_json_str(args, "query", ""),
                    .anchor = {
                        .path = th_json_str(anc, "path", NULL),
                        .line = (uint32_t)th_json_num(anc, "line", 0)
                    },
                    .subtree = th_json_str(args, "subtree", NULL),
                    .k = (uint32_t)th_json_num(args, "k", 10)
                };
                ThLocateResp resp;
                th_query_locate(idx, &req, &req_arena, &resp);
                print_locate_json(mem, &resp);
            } else if (tool_is(tname, "context_grep_cone", "context.grep_cone")) {
                const JVal *anc = th_json_get(args, "anchor");
                const char *sc = th_json_str(args, "scope", "global");
                ThGrepScope scope = TH_SCOPE_GLOBAL;
                if (strcmp(sc, "subtree") == 0) scope = TH_SCOPE_SUBTREE;
                else if (strcmp(sc, "graph_2hop") == 0) scope = TH_SCOPE_GRAPH_2HOP;

                ThGrepReq req = {
                    .pattern = th_json_str(args, "pattern", ""),
                    .regex = th_json_bool(args, "regex", false),
                    .anchor = {
                        .path = th_json_str(anc, "path", NULL),
                        .line = (uint32_t)th_json_num(anc, "line", 0)
                    },
                    .scope = scope,
                    .subtree = th_json_str(args, "subtree", NULL),
                    .max_hits = (uint32_t)th_json_num(args, "max_hits", 40)
                };
                ThGrepResp resp;
                th_query_grep_cone(idx, &req, &req_arena, &resp);
                print_grep_json(mem, &resp);
            } else if (tool_is(tname, "context_pack", "context.pack")) {
                const JVal *tarr = th_json_get(args, "targets");
                uint32_t tc = (tarr && tarr->type == J_ARR) ? (uint32_t)tarr->u.arr.count : 0;
                ThTargetSpan *tspans = tc ? (ThTargetSpan *)arena_calloc(&req_arena, tc, sizeof(ThTargetSpan)) : NULL;
                for (uint32_t i = 0; i < tc; i++) {
                    const JVal *ti = tarr->u.arr.items[i];
                    tspans[i].path = th_json_str(ti, "path", "");
                    tspans[i].start_line = (uint32_t)th_json_num(ti, "start_line", 1);
                    tspans[i].end_line = (uint32_t)th_json_num(ti, "end_line", 50);
                }
                ThPackReq req = {
                    .targets = tspans,
                    .target_count = tc,
                    .query = th_json_str(args, "query", NULL),
                    .budget_tokens = (uint32_t)th_json_num(args, "budget_tokens", 8000),
                    .include_tests = th_json_bool(args, "include_tests", true)
                };
                ThPackResp resp;
                th_query_pack(idx, &req, &req_arena, &resp);
                print_pack_json(mem, &resp);
            } else if (tool_is(tname, "context_extract", "context.extract")) {
                ThExtractReq req = {
                    .path = th_json_str(args, "path", ""),
                    .line = (uint32_t)th_json_num(args, "line", 0),
                    .symbol = th_json_str(args, "symbol", NULL)
                };
                ThExtractResp resp;
                th_query_extract(idx, &req, &req_arena, &resp);
                print_extract_json(mem, &resp);
            } else if (tool_is(tname, "context_tree", "context.tree")) {
                ThTreeReq req = {
                    .subtree = th_json_str(args, "subtree", NULL),
                    .pattern = th_json_str(args, "pattern", NULL),
                    .max_depth = (uint32_t)th_json_num(args, "max_depth", 2),
                    .limit = (uint32_t)th_json_num(args, "limit", 150)
                };
                ThTreeResp resp;
                th_query_tree(idx, &req, &req_arena, &resp);
                print_tree_json(mem, &resp);
            } else if (tool_is(tname, "context_reindex", "context.reindex")) {
                const char *fpath = th_json_str(args, "path", NULL);
                if (fpath && fpath[0]) th_index_update_file(idx, fpath);
                else th_index_compact(idx);
                print_status_json(mem, idx);
            } else {
                print_status_json(mem, idx);
            }
            fclose(mem);

            fputs("{\"jsonrpc\":\"2.0\",\"id\":", stdout);
            emit_rpc_id(stdout, id);
            fputs(",\"result\":{\"content\":[{\"type\":\"text\",\"text\":", stdout);
            th_json_print_str(stdout, payload ? payload : "{}");
            fputs("}]}}\n", stdout);
            free(payload);
            fflush(stdout);
            continue;
        }

        if (id) {
            fputs("{\"jsonrpc\":\"2.0\",\"id\":", stdout);
            emit_rpc_id(stdout, id);
            fputs(",\"error\":{\"code\":-32601,\"message\":\"Method not found\"}}\n", stdout);
            fflush(stdout);
        }
    }

    free(line);
    arena_free(&req_arena);
    cache_destroy(&cache);
    return 0;
}

/* ---------- CLI ---------- */

static void usage(void) {
    fprintf(stderr,
            "Usage:\n"
            "  treeholic index  [--root DIR] [--out FILE]\n"
            "  treeholic locate [--root DIR] [--index FILE] [--anchor PATH] [--subtree DIR] [-k N] [--json] QUERY\n"
            "  treeholic grep   [--root DIR] [--index FILE] [--anchor PATH] [--scope subtree|graph_2hop|global] [--subtree DIR] [--regex] [--max N] [--json] PATTERN\n"
            "  treeholic pack    [--root DIR] [--index FILE] [--target PATH:START:END ...] [--query Q] [--budget TOKENS] [--no-tests] [--json]\n"
            "  treeholic extract [--root DIR] [--index FILE] [--line N] [--symbol SYM] [--json] PATH\n"
            "  treeholic tree    [--root DIR] [--index FILE] [--subtree DIR] [--depth N] [--max N] [--json] [GLOB]\n"
            "  treeholic status  [--root DIR] [--index FILE] [--json]\n"
            "  treeholic serve   [--root DIR] [--index FILE]\n");
}

int main(int argc, char **argv) {
    if (argc < 2) {
        usage();
        return 1;
    }

    const char *cmd = argv[1];
    const char *root_dir = ".";
    char index_path[4096] = ".treeholic/base.idx";
    bool custom_index = false;
    bool json_out = false;

    const char *anchor_path = NULL;
    uint32_t anchor_line = 0;
    const char *subtree = NULL;
    const char *symbol_arg = NULL;
    uint32_t k = 10;
    uint32_t max_hits = 40;
    uint32_t budget = 8000;
    uint32_t line_arg = 0;
    uint32_t depth_arg = 2;
    bool is_regex = false;
    bool include_tests = true;
    ThGrepScope scope = TH_SCOPE_GLOBAL;
    const char *query_arg = NULL;

    ThTargetSpan targets[32];
    uint32_t target_count = 0;

    for (int i = 2; i < argc; i++) {
        if (strcmp(argv[i], "--root") == 0 && i + 1 < argc) {
            root_dir = argv[++i];
        } else if ((strcmp(argv[i], "--out") == 0 || strcmp(argv[i], "--index") == 0) && i + 1 < argc) {
            snprintf(index_path, sizeof(index_path), "%s", argv[++i]);
            custom_index = true;
        } else if (strcmp(argv[i], "--anchor") == 0 && i + 1 < argc) {
            anchor_path = argv[++i];
        } else if (strcmp(argv[i], "--subtree") == 0 && i + 1 < argc) {
            subtree = argv[++i];
        } else if (strcmp(argv[i], "--line") == 0 && i + 1 < argc) {
            line_arg = (uint32_t)atoi(argv[++i]);
        } else if (strcmp(argv[i], "--depth") == 0 && i + 1 < argc) {
            depth_arg = (uint32_t)atoi(argv[++i]);
        } else if (strcmp(argv[i], "--symbol") == 0 && i + 1 < argc) {
            symbol_arg = argv[++i];
        } else if (strcmp(argv[i], "-k") == 0 && i + 1 < argc) {
            k = (uint32_t)atoi(argv[++i]);
        } else if (strcmp(argv[i], "--max") == 0 && i + 1 < argc) {
            max_hits = (uint32_t)atoi(argv[++i]);
        } else if (strcmp(argv[i], "--budget") == 0 && i + 1 < argc) {
            budget = (uint32_t)atoi(argv[++i]);
        } else if (strcmp(argv[i], "--query") == 0 && i + 1 < argc) {
            query_arg = argv[++i];
        } else if (strcmp(argv[i], "--scope") == 0 && i + 1 < argc) {
            const char *sc = argv[++i];
            if (strcmp(sc, "subtree") == 0) scope = TH_SCOPE_SUBTREE;
            else if (strcmp(sc, "graph_2hop") == 0) scope = TH_SCOPE_GRAPH_2HOP;
            else scope = TH_SCOPE_GLOBAL;
        } else if (strcmp(argv[i], "--target") == 0 && i + 1 < argc && target_count < 32) {
            char *spec = argv[++i];
            char *c1 = strchr(spec, ':');
            uint32_t sl = 1, el = 50;
            if (c1) {
                *c1 = '\0';
                sl = (uint32_t)atoi(c1 + 1);
                char *c2 = strchr(c1 + 1, ':');
                el = c2 ? (uint32_t)atoi(c2 + 1) : sl + 40;
            }
            targets[target_count++] = (ThTargetSpan){spec, sl, el};
        } else if (strcmp(argv[i], "--regex") == 0) {
            is_regex = true;
        } else if (strcmp(argv[i], "--no-tests") == 0) {
            include_tests = false;
        } else if (strcmp(argv[i], "--json") == 0) {
            json_out = true;
        } else if (argv[i][0] != '-') {
            query_arg = argv[i];
        }
    }

    if (!custom_index) {
        snprintf(index_path, sizeof(index_path), "%s/.treeholic/base.idx", root_dir);
    }

    if (strcmp(cmd, "index") == 0) {
        ensure_parent_dir(index_path);
        if (th_index_build(root_dir, index_path, 1) != 0) {
            fprintf(stderr, "Failed to build index at %s: %s\n", index_path, strerror(errno));
            return 1;
        }
        ThIndex idx;
        if (th_index_open(&idx, root_dir, index_path) == 0) {
            printf("Indexed %u files (%u nodes, %u symbols, %u edges, %u trigrams) -> %s\n",
                   idx.hdr->file_count, idx.hdr->node_count, idx.hdr->symbol_count,
                   idx.hdr->edge_count, idx.hdr->trigram_count, index_path);
            th_index_close(&idx);
        }
        return 0;
    }

    if (strcmp(cmd, "serve") == 0) {
        return run_mcp_serve(root_dir, custom_index ? index_path : NULL);
    }

    ThIndex idx;
    if (th_index_open(&idx, root_dir, index_path) != 0) {
        fprintf(stderr, "Failed to open index %s (run `treeholic index` first)\n", index_path);
        return 1;
    }

    Arena arena;
    arena_init(&arena, 128 * 1024);

    if (strcmp(cmd, "status") == 0) {
        if (json_out) {
            print_status_json(stdout, &idx);
            fputc('\n', stdout);
        } else {
            printf("gen=%llu files=%u nodes=%u symbols=%u edges=%u trigrams=%u bm25_terms=%u\n",
                   (unsigned long long)idx.hdr->generation, idx.hdr->file_count,
                   idx.hdr->node_count, idx.hdr->symbol_count, idx.hdr->edge_count,
                   idx.hdr->trigram_count, idx.hdr->bm25_term_count);
        }
    } else if (strcmp(cmd, "locate") == 0) {
        ThLocateReq req = {
            .query = query_arg ? query_arg : "",
            .anchor = { .path = anchor_path, .line = anchor_line },
            .subtree = subtree,
            .k = k
        };
        ThLocateResp resp;
        th_query_locate(&idx, &req, &arena, &resp);
        if (json_out) {
            print_locate_json(stdout, &resp);
            fputc('\n', stdout);
        } else {
            for (uint32_t i = 0; i < resp.count; i++) {
                const ThLocateHit *h = &resp.hits[i];
                printf("%2u. [%.3f] %s:%u-%u", i + 1, h->score, h->path, h->start_line, h->end_line);
                if (h->symbol) printf(" (%s %s)", th_sym_kind_name(h->kind), h->symbol);
                if (h->reason_count > 0) {
                    printf(" [");
                    for (uint32_t r = 0; r < h->reason_count; r++) {
                        printf("%s%s", r ? "," : "", h->reasons[r]);
                    }
                    printf("]");
                }
                putchar('\n');
            }
        }
    } else if (strcmp(cmd, "grep") == 0) {
        ThGrepReq req = {
            .pattern = query_arg ? query_arg : "",
            .regex = is_regex,
            .anchor = { .path = anchor_path, .line = anchor_line },
            .scope = scope,
            .subtree = subtree,
            .max_hits = max_hits
        };
        ThGrepResp resp;
        th_query_grep_cone(&idx, &req, &arena, &resp);
        if (json_out) {
            print_grep_json(stdout, &resp);
            fputc('\n', stdout);
        } else {
            for (uint32_t i = 0; i < resp.count; i++) {
                const ThGrepHit *h = &resp.hits[i];
                printf("%s:%u:%u", h->path, h->line, h->col);
                if (h->enclosing_symbol) printf(" [%s]", h->enclosing_symbol);
                printf(": %s\n", h->snippet ? h->snippet : "");
            }
            fprintf(stderr, "(%u hits across %u scanned files%s)\n",
                    resp.count, resp.files_scanned, resp.truncated ? ", truncated" : "");
        }
    } else if (strcmp(cmd, "pack") == 0) {
        ThPackReq req = {
            .targets = targets,
            .target_count = target_count,
            .query = query_arg,
            .budget_tokens = budget,
            .include_tests = include_tests
        };
        ThPackResp resp;
        th_query_pack(&idx, &req, &arena, &resp);
        if (json_out) {
            print_pack_json(stdout, &resp);
            fputc('\n', stdout);
        } else {
            printf("=== Packed %u/%u tokens (%u omitted) ===\n",
                   resp.used_tokens, budget, resp.omitted_candidates);
            for (uint32_t i = 0; i < resp.block_count; i++) {
                const ThPackBlock *b = &resp.blocks[i];
                printf("--- [Ring %u | %s | %s:%u-%u | ~%u tok] ---\n%s\n",
                       b->ring, b->mode, b->path, b->start_line, b->end_line,
                       b->tokens, b->content);
            }
        }
    } else if (strcmp(cmd, "extract") == 0) {
        ThExtractReq req = {
            .path = query_arg ? query_arg : "",
            .line = line_arg,
            .symbol = symbol_arg
        };
        ThExtractResp resp;
        th_query_extract(&idx, &req, &arena, &resp);
        if (json_out) {
            print_extract_json(stdout, &resp);
            fputc('\n', stdout);
        } else if (!resp.found) {
            fprintf(stderr, "Not found: %s\n", req.path);
        } else {
            printf("--- %s:%u-%u", resp.path, resp.start_line, resp.end_line);
            if (resp.symbol) printf(" (%s %s)", th_sym_kind_name(resp.kind), resp.symbol);
            printf(" ~%u tok ---\n%s\n", resp.tokens, resp.content);
        }
    } else if (strcmp(cmd, "tree") == 0) {
        ThTreeReq req = {
            .subtree = subtree,
            .pattern = query_arg,
            .max_depth = depth_arg,
            .limit = (max_hits == 40) ? 150 : max_hits
        };
        ThTreeResp resp;
        th_query_tree(&idx, &req, &arena, &resp);
        if (json_out) {
            print_tree_json(stdout, &resp);
            fputc('\n', stdout);
        } else {
            printf("Total: %u files, %u lines, %llu tokens\n",
                   resp.total_files, resp.total_lines, (unsigned long long)resp.total_tokens);
            for (uint32_t i = 0; i < resp.count; i++) {
                const ThTreeEntry *e = &resp.entries[i];
                printf("%*s%s%s (%u files, %u lines, %u tok)\n",
                       (int)e->depth * 2, "", e->path, e->is_dir ? "/" : "",
                       e->files, e->lines, e->tokens);
            }
        }
    } else {
        usage();
    }

    arena_free(&arena);
    th_index_close(&idx);
    return 0;
}
