#include "arena.h"
#include "extract.h"
#include "format.h"
#include "index.h"
#include "json.h"

#include <assert.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static void write_fixture(const char *dir, const char *rel, const char *content) {
    char path[4096];
    snprintf(path, sizeof(path), "%s/%s", dir, rel);
    /* Create parent dirs */
    char tmp[4096];
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (char *p = tmp + 1; *p; p++) {
        if (*p == '/') {
            *p = '\0';
            mkdir(tmp, 0755);
            *p = '/';
        }
    }
    FILE *f = fopen(path, "w");
    assert(f != NULL);
    fputs(content, f);
    fclose(f);
}

static void rm_rf(const char *path) {
    char cmd[4096];
    snprintf(cmd, sizeof(cmd), "rm -rf '%s'", path);
    int rc = system(cmd);
    (void)rc;
}

static void test_fixture_end_to_end(void) {
    char root[] = "/tmp/treeholic_test_XXXXXX";
    assert(mkdtemp(root) != NULL);

    write_fixture(root, "pkg/auth/token.py",
        "# Verify signed JWT bearer tokens\n"
        "def verify_jwt_token(raw_token: str) -> dict:\n"
        "    if not raw_token:\n"
        "        raise ValueError('ERR_EMPTY_TOKEN')\n"
        "    return {'sub': 'user1'}\n"
        "\n"
        "def sign_jwt_token(user_id: str) -> str:\n"
        "    return 'tok_' + user_id\n");

    write_fixture(root, "pkg/auth/session.py",
        "from pkg.auth.token import verify_jwt_token\n"
        "\n"
        "def check_session(header: str) -> bool:\n"
        "    return verify_jwt_token(header) is not None\n");

    write_fixture(root, "pkg/api/handler.py",
        "from pkg.auth.token import verify_jwt_token\n"
        "from pkg.db.store import load_user\n"
        "\n"
        "def handle_login_request(req):\n"
        "    claims = verify_jwt_token(req['auth'])\n"
        "    return load_user(claims['sub'])\n");

    write_fixture(root, "pkg/db/store.py",
        "def load_user(user_id: str):\n"
        "    return {'id': user_id}\n");

    write_fixture(root, "vendor/legacy/auth.py",
        "def verify_jwt_token(raw_token):\n"
        "    # Legacy vendored copy\n"
        "    return {'err': 'ERR_EMPTY_TOKEN'}\n");

    write_fixture(root, "tests/test_auth.py",
        "from pkg.auth.token import verify_jwt_token\n"
        "\n"
        "def test_verify_valid():\n"
        "    assert verify_jwt_token('abc')['sub'] == 'user1'\n");

    write_fixture(root, "pyproject.toml",
        "[project]\nname = \"demo\"\nversion = \"0.1.0\"\n");

    char idx_path[4096];
    snprintf(idx_path, sizeof(idx_path), "%s/.treeholic/base.idx", root);
    char idx_dir[4096];
    snprintf(idx_dir, sizeof(idx_dir), "%s/.treeholic", root);
    mkdir(idx_dir, 0755);

    assert(th_index_build(root, idx_path, 1) == 0);

    ThIndex idx;
    assert(th_index_open(&idx, root, idx_path) == 0);
    assert(idx.hdr->file_count == 7);
    assert(idx.hdr->edge_count >= 3);
    assert(idx.hdr->symbol_count >= 7);

    /* Verify Euler tour invariants */
    assert(idx.nodes[0].t_in == 0);
    assert(idx.nodes[0].t_out == idx.hdr->node_count - 1);
    for (uint32_t i = 0; i < idx.hdr->node_count; i++) {
        assert(idx.nodes[i].t_in == i);
        assert(idx.nodes[i].t_out >= idx.nodes[i].t_in);
    }

    Arena arena;
    arena_init(&arena, 64 * 1024);

    /* 1. Locate with anchor in handler.py -> token.py should rank above vendored copy */
    ThLocateReq lreq = {
        .query = "verify jwt token",
        .anchor = { .path = "pkg/api/handler.py", .line = 5 },
        .k = 5
    };
    ThLocateResp lresp;
    assert(th_query_locate(&idx, &lreq, &arena, &lresp) == 0);
    assert(lresp.count >= 2);
    assert(strcmp(lresp.hits[0].path, "pkg/auth/token.py") == 0);
    assert(lresp.hits[0].symbol != NULL);
    assert(strcmp(lresp.hits[0].symbol, "verify_jwt_token") == 0);

    /* Subtree scoping check */
    arena_reset(&arena);
    ThLocateReq sub_req = {
        .query = "verify_jwt_token",
        .subtree = "pkg/api",
        .k = 5
    };
    assert(th_query_locate(&idx, &sub_req, &arena, &lresp) == 0);
    assert(lresp.count == 1);
    assert(strcmp(lresp.hits[0].path, "pkg/api/handler.py") == 0);

    /* 2. Grep cone: trigram candidate filtering + graph 2-hop isolation */
    arena_reset(&arena);
    ThGrepReq greq = {
        .pattern = "ERR_EMPTY_TOKEN",
        .anchor = { .path = "pkg/api/handler.py", .line = 4 },
        .scope = TH_SCOPE_GRAPH_2HOP,
        .max_hits = 20
    };
    ThGrepResp gresp;
    assert(th_query_grep_cone(&idx, &greq, &arena, &gresp) == 0);
    /* Should find pkg/auth/token.py (1 hop from handler.py) and exclude vendor/legacy/auth.py */
    assert(gresp.count == 1);
    assert(strcmp(gresp.hits[0].path, "pkg/auth/token.py") == 0);
    assert(gresp.hits[0].enclosing_symbol != NULL);
    assert(strcmp(gresp.hits[0].enclosing_symbol, "verify_jwt_token") == 0);

    /* Global grep finds both */
    arena_reset(&arena);
    greq.scope = TH_SCOPE_GLOBAL;
    assert(th_query_grep_cone(&idx, &greq, &arena, &gresp) == 0);
    assert(gresp.count == 2);
    assert(gresp.files_scanned == 2); /* trigram index narrowed to exact 2 files */

    /* Regex grep */
    arena_reset(&arena);
    ThGrepReq rx_req = {
        .pattern = "def (verify|sign)_jwt",
        .regex = true,
        .subtree = "pkg/auth",
        .scope = TH_SCOPE_SUBTREE,
        .max_hits = 10
    };
    assert(th_query_grep_cone(&idx, &rx_req, &arena, &gresp) == 0);
    assert(gresp.count == 2);

    /* 3. Ring-based context.pack with budget */
    arena_reset(&arena);
    ThTargetSpan target = { .path = "pkg/auth/token.py", .start_line = 2, .end_line = 6 };
    ThPackReq preq = {
        .targets = &target,
        .target_count = 1,
        .budget_tokens = 2000,
        .include_tests = true
    };
    ThPackResp presp;
    assert(th_query_pack(&idx, &preq, &arena, &presp) == 0);
    assert(presp.block_count >= 2);
    assert(presp.used_tokens <= 2000);
    assert(presp.blocks[0].ring == 0);
    assert(strcmp(presp.blocks[0].path, "pkg/auth/token.py") == 0);

    bool saw_ring1 = false;
    for (uint32_t i = 0; i < presp.block_count; i++) {
        if (presp.blocks[i].ring == 1) saw_ring1 = true;
    }
    assert(saw_ring1);

    /* Tight budget keeps Ring 0 and drops outer rings */
    arena_reset(&arena);
    preq.budget_tokens = 45;
    assert(th_query_pack(&idx, &preq, &arena, &presp) == 0);
    assert(presp.block_count == 1);
    assert(presp.blocks[0].ring == 0);
    assert(presp.omitted_candidates > 0);

    /* 4. LSM Overlay live update + tombstone + compaction */
    write_fixture(root, "pkg/auth/token.py",
        "def verify_jwt_token(raw_token: str) -> dict:\n"
        "    return {'sub': 'user1'}\n"
        "\n"
        "def rotate_signing_key() -> str:\n"
        "    return 'KEY_ROTATED_V2'\n");
    assert(th_index_update_file(&idx, "pkg/auth/token.py") == 0);
    assert(idx.overlay.entry_count == 1);

    /* Old literal ERR_EMPTY_TOKEN in token.py is gone due to tombstone */
    arena_reset(&arena);
    greq.scope = TH_SCOPE_GLOBAL;
    assert(th_query_grep_cone(&idx, &greq, &arena, &gresp) == 0);
    assert(gresp.count == 1);
    assert(strcmp(gresp.hits[0].path, "vendor/legacy/auth.py") == 0);

    /* New literal KEY_ROTATED_V2 is immediately searchable in overlay */
    arena_reset(&arena);
    ThGrepReq ov_req = { .pattern = "KEY_ROTATED_V2", .scope = TH_SCOPE_GLOBAL, .max_hits = 10 };
    assert(th_query_grep_cone(&idx, &ov_req, &arena, &gresp) == 0);
    assert(gresp.count == 1);
    assert(strcmp(gresp.hits[0].path, "pkg/auth/token.py") == 0);

    /* New symbol rotate_signing_key is immediately locatable via BM25 */
    arena_reset(&arena);
    ThLocateReq ov_loc = { .query = "rotate signing key", .k = 3 };
    assert(th_query_locate(&idx, &ov_loc, &arena, &lresp) == 0);
    assert(lresp.count >= 1);
    assert(strcmp(lresp.hits[0].path, "pkg/auth/token.py") == 0);
    assert(strcmp(lresp.hits[0].symbol, "rotate_signing_key") == 0);

    /* Atomic compaction increments generation and clears overlay */
    assert(th_index_compact(&idx) == 0);
    assert(idx.hdr->generation == 2);
    assert(idx.overlay.entry_count == 0);

    arena_reset(&arena);
    assert(th_query_grep_cone(&idx, &ov_req, &arena, &gresp) == 0);
    assert(gresp.count == 1);

    arena_free(&arena);
    th_index_close(&idx);
    rm_rf(root);
    printf("PASS: test_fixture_end_to_end\n");
}

static void test_json_parser(void) {
    Arena a;
    arena_init(&a, 8192);
    const char *raw = "{\"jsonrpc\":\"2.0\",\"id\":42,\"method\":\"tools/call\","
                      "\"params\":{\"name\":\"context.locate\",\"arguments\":{\"k\":5,\"regex\":true}}}";
    JVal *v = th_json_parse(raw, &a);
    assert(v != NULL && v->type == J_OBJ);
    assert(strcmp(th_json_str(v, "method", ""), "tools/call") == 0);
    assert((int)th_json_num(v, "id", 0) == 42);
    const JVal *params = th_json_get(v, "params");
    const JVal *args = th_json_get(params, "arguments");
    assert((int)th_json_num(args, "k", 0) == 5);
    assert(th_json_bool(args, "regex", false) == true);
    arena_free(&a);
    printf("PASS: test_json_parser\n");
}

static void test_gitignore_exclusions(void) {
    char root[] = "/tmp/treeholic_gi_XXXXXX";
    assert(mkdtemp(root) != NULL);

    write_fixture(root, ".gitignore",
        "# Comments and blank lines\n"
        "\n"
        "*.log\n"
        "!important.log\n"
        "build/\n"
        "/root_only.txt\n"
        "**/cache/**\n");

    write_fixture(root, "sub/.gitignore", "*.gen.c\n");

    write_fixture(root, "src/app.c", "int app_main(void) { return 42; }\n");
    write_fixture(root, "debug.log", "GITIGNORE_EXCLUDED_LOG\n");
    write_fixture(root, "important.log", "GITIGNORE_NEGATED_LOG\n");
    write_fixture(root, "build/out.c", "int GITIGNORE_EXCLUDED_BUILD = 1;\n");
    write_fixture(root, "root_only.txt", "GITIGNORE_EXCLUDED_ROOT_ONLY\n");
    write_fixture(root, "nested/root_only.txt", "GITIGNORE_KEPT_NESTED\n");
    write_fixture(root, "a/cache/item.c", "int GITIGNORE_EXCLUDED_CACHE = 1;\n");
    write_fixture(root, "sub/auto.gen.c", "int GITIGNORE_EXCLUDED_SUB_GEN = 1;\n");
    write_fixture(root, "other/keep.gen.c", "int GITIGNORE_KEPT_OTHER_GEN = 1;\n");

    char idx_dir[4096], idx_path[4096];
    snprintf(idx_dir, sizeof(idx_dir), "%s/.treeholic", root);
    snprintf(idx_path, sizeof(idx_path), "%s/.treeholic/base.idx", root);
    mkdir(idx_dir, 0755);

    assert(th_index_build(root, idx_path, 1) == 0);
    ThIndex idx;
    assert(th_index_open(&idx, root, idx_path) == 0);

    Arena arena;
    arena_init(&arena, 64 * 1024);
    ThGrepResp gresp;

    /* Excluded files must not be indexed */
    const char *excluded[] = {
        "GITIGNORE_EXCLUDED_LOG",
        "GITIGNORE_EXCLUDED_BUILD",
        "GITIGNORE_EXCLUDED_ROOT_ONLY",
        "GITIGNORE_EXCLUDED_CACHE",
        "GITIGNORE_EXCLUDED_SUB_GEN"
    };
    for (size_t i = 0; i < sizeof(excluded) / sizeof(excluded[0]); i++) {
        arena_reset(&arena);
        ThGrepReq req = { .pattern = excluded[i], .scope = TH_SCOPE_GLOBAL, .max_hits = 10 };
        assert(th_query_grep_cone(&idx, &req, &arena, &gresp) == 0);
        assert(gresp.count == 0);
    }

    /* Negated and non-matching files must be indexed */
    const char *included[] = {
        "GITIGNORE_NEGATED_LOG",
        "GITIGNORE_KEPT_NESTED",
        "GITIGNORE_KEPT_OTHER_GEN"
    };
    for (size_t i = 0; i < sizeof(included) / sizeof(included[0]); i++) {
        arena_reset(&arena);
        ThGrepReq req = { .pattern = included[i], .scope = TH_SCOPE_GLOBAL, .max_hits = 10 };
        assert(th_query_grep_cone(&idx, &req, &arena, &gresp) == 0);
        assert(gresp.count == 1);
    }

    /* Fast path lookup checks */
    assert(th_index_find_base_file(&idx, "other/keep.gen.c") != UINT32_MAX);
    assert(th_index_find_base_file(&idx, "sub/auto.gen.c") == UINT32_MAX);
    assert(th_index_find_node(&idx, "other", 5) != UINT32_MAX);
    assert(th_index_find_node(&idx, "build", 5) == UINT32_MAX);

    arena_free(&arena);
    th_index_close(&idx);
    rm_rf(root);
    printf("PASS: test_gitignore_exclusions\n");
}

static void test_inotify_watcher_and_compact(void) {
    char root[] = "/tmp/treeholic_watch_XXXXXX";
    assert(mkdtemp(root) != NULL);

    write_fixture(root, ".gitignore", "*.ignored\n");
    write_fixture(root, "src/core.c", "int core_fn(void) { return 1; }\n");

    char idx_dir[4096], idx_path[4096];
    snprintf(idx_dir, sizeof(idx_dir), "%s/.treeholic", root);
    snprintf(idx_path, sizeof(idx_path), "%s/.treeholic/base.idx", root);
    mkdir(idx_dir, 0755);

    assert(th_index_build(root, idx_path, 1) == 0);
    ThIndex idx;
    assert(th_index_open(&idx, root, idx_path) == 0);

    ThWatcher *watcher = NULL;
    assert(th_watcher_start(&idx, 30, 3, &watcher) == 0);

    /* Create a new source file + an ignored file */
    write_fixture(root, "src/added.c", "int WATCHER_ADDED_TOKEN(void) { return 7; }\n");
    write_fixture(root, "skip.ignored", "WATCHER_IGNORED_TOKEN\n");

    Arena arena;
    arena_init(&arena, 64 * 1024);
    bool found_added = false;
    for (int attempt = 0; attempt < 40; attempt++) {
        usleep(25000);
        arena_reset(&arena);
        ThGrepReq req = { .pattern = "WATCHER_ADDED_TOKEN", .scope = TH_SCOPE_GLOBAL, .max_hits = 5 };
        ThGrepResp resp;
        assert(th_query_grep_cone(&idx, &req, &arena, &resp) == 0);
        if (resp.count == 1) {
            found_added = true;
            break;
        }
    }
    assert(found_added);

    arena_reset(&arena);
    ThGrepReq ign_req = { .pattern = "WATCHER_IGNORED_TOKEN", .scope = TH_SCOPE_GLOBAL, .max_hits = 5 };
    ThGrepResp ign_resp;
    assert(th_query_grep_cone(&idx, &ign_req, &arena, &ign_resp) == 0);
    assert(ign_resp.count == 0);

    /* Trigger enough edits to hit compact_threshold=3 */
    write_fixture(root, "src/b.c", "int WATCHER_B_TOKEN(void) { return 2; }\n");
    usleep(80000);
    write_fixture(root, "src/c.c", "int WATCHER_C_TOKEN(void) { return 3; }\n");

    bool compacted = false;
    for (int attempt = 0; attempt < 40; attempt++) {
        usleep(25000);
        ThIndexStatus st;
        th_index_get_status(&idx, &st);
        if (st.generation >= 2 && st.dirty_count == 0) {
            compacted = true;
            break;
        }
    }
    assert(compacted);

    th_watcher_stop(watcher);
    arena_free(&arena);
    th_index_close(&idx);
    rm_rf(root);
    printf("PASS: test_inotify_watcher_and_compact\n");
}

typedef struct {
    ThIndex    *idx;
    const char *root;
    volatile int stop;
} ConcurrentTestCtx;

static void *concurrent_reader_fn(void *arg) {
    ConcurrentTestCtx *c = (ConcurrentTestCtx *)arg;
    Arena arena;
    arena_init(&arena, 64 * 1024);
    while (!c->stop) {
        arena_reset(&arena);
        ThLocateReq lreq = { .query = "worker token", .k = 5 };
        ThLocateResp lresp;
        assert(th_query_locate(c->idx, &lreq, &arena, &lresp) == 0);

        arena_reset(&arena);
        ThGrepReq greq = { .pattern = "CONC_TOKEN", .scope = TH_SCOPE_GLOBAL, .max_hits = 10 };
        ThGrepResp gresp;
        assert(th_query_grep_cone(c->idx, &greq, &arena, &gresp) == 0);

        arena_reset(&arena);
        ThTargetSpan sp = { .path = "src/base.c", .start_line = 1, .end_line = 5 };
        ThPackReq preq = { .targets = &sp, .target_count = 1, .budget_tokens = 1000 };
        ThPackResp presp;
        assert(th_query_pack(c->idx, &preq, &arena, &presp) == 0);

        ThIndexStatus st;
        th_index_get_status(c->idx, &st);
        assert(st.generation >= 1);
    }
    arena_free(&arena);
    return NULL;
}

static void test_concurrent_overlay_reads_writes(void) {
    char root[] = "/tmp/treeholic_conc_XXXXXX";
    assert(mkdtemp(root) != NULL);

    write_fixture(root, "src/base.c", "int base_worker_token(void) { return 1; }\n");
    write_fixture(root, "src/mod.c", "int mod_fn(void) { /* CONC_TOKEN */ return 2; }\n");

    char idx_dir[4096], idx_path[4096];
    snprintf(idx_dir, sizeof(idx_dir), "%s/.treeholic", root);
    snprintf(idx_path, sizeof(idx_path), "%s/.treeholic/base.idx", root);
    mkdir(idx_dir, 0755);

    assert(th_index_build(root, idx_path, 1) == 0);
    ThIndex idx;
    assert(th_index_open(&idx, root, idx_path) == 0);

    ConcurrentTestCtx ctx = { .idx = &idx, .root = root, .stop = 0 };
    pthread_t readers[3];
    for (int i = 0; i < 3; i++) {
        assert(pthread_create(&readers[i], NULL, concurrent_reader_fn, &ctx) == 0);
    }

    for (int iter = 0; iter < 30; iter++) {
        char body[128];
        snprintf(body, sizeof(body), "int mod_fn_%d(void) { /* CONC_TOKEN */ return %d; }\n", iter, iter);
        write_fixture(root, "src/mod.c", body);
        assert(th_index_update_file(&idx, "src/mod.c") == 0);
        if (iter == 10 || iter == 20) {
            assert(th_index_compact(&idx) == 0);
        }
        usleep(2000);
    }

    ctx.stop = 1;
    for (int i = 0; i < 3; i++) pthread_join(readers[i], NULL);

    th_index_close(&idx);
    rm_rf(root);
    printf("PASS: test_concurrent_overlay_reads_writes\n");
}

static void test_multi_root_serve(void) {
    if (access("./treeholic", X_OK) != 0) {
        printf("SKIP: test_multi_root_serve (./treeholic not present)\n");
        return;
    }

    char rootA[] = "/tmp/treeholic_mrA_XXXXXX";
    char rootB[] = "/tmp/treeholic_mrB_XXXXXX";
    assert(mkdtemp(rootA) != NULL);
    assert(mkdtemp(rootB) != NULL);

    write_fixture(rootA, "alpha.c", "int alpha_unique_fn(void) { return 11; }\n");
    write_fixture(rootB, "beta.py", "def beta_unique_fn():\n    return 'BETA_MARKER_XYZ'\n");

    int to_child[2], from_child[2];
    assert(pipe(to_child) == 0);
    assert(pipe(from_child) == 0);

    pid_t pid = fork();
    assert(pid >= 0);
    if (pid == 0) {
        dup2(to_child[0], STDIN_FILENO);
        dup2(from_child[1], STDOUT_FILENO);
        close(to_child[0]); close(to_child[1]);
        close(from_child[0]); close(from_child[1]);
        execl("./treeholic", "treeholic", "serve", "--root", rootA, (char *)NULL);
        _exit(127);
    }

    close(to_child[0]);
    close(from_child[1]);

    FILE *out = fdopen(to_child[1], "w");
    FILE *in = fdopen(from_child[0], "r");
    assert(out != NULL && in != NULL);

    fprintf(out,
        "{\"jsonrpc\":\"2.0\",\"id\":1,\"method\":\"initialize\",\"params\":{\"protocolVersion\":\"2024-11-05\"}}\n"
        "{\"jsonrpc\":\"2.0\",\"id\":2,\"method\":\"tools/call\",\"params\":{\"name\":\"context_locate\",\"arguments\":{\"query\":\"alpha_unique_fn\"}}}\n"
        "{\"jsonrpc\":\"2.0\",\"id\":3,\"method\":\"tools/call\",\"params\":{\"name\":\"context_locate\",\"arguments\":{\"root\":\"%s\",\"query\":\"beta_unique_fn\"}}}\n"
        "{\"jsonrpc\":\"2.0\",\"id\":4,\"method\":\"tools/call\",\"params\":{\"name\":\"context_grep_cone\",\"arguments\":{\"root\":\"%s\",\"pattern\":\"BETA_MARKER_XYZ\",\"scope\":\"global\"}}}\n"
        "{\"jsonrpc\":\"2.0\",\"id\":5,\"method\":\"tools/call\",\"params\":{\"name\":\"context_status\",\"arguments\":{\"root\":\"%s\"}}}\n"
        "{\"jsonrpc\":\"2.0\",\"id\":6,\"method\":\"tools/call\",\"params\":{\"name\":\"context_status\",\"arguments\":{\"root\":\"/tmp/nonexistent_treeholic_root_99999\"}}}\n",
        rootB, rootB, rootB);
    fclose(out);

    char *line = NULL;
    size_t cap = 0;
    int responses = 0;
    bool saw_alpha = false, saw_beta_loc = false, saw_beta_grep = false, saw_status_b = false, saw_err = false;
    while (getline(&line, &cap, in) >= 0) {
        responses++;
        if (strstr(line, "\"id\":2") && strstr(line, "alpha.c")) saw_alpha = true;
        if (strstr(line, "\"id\":3") && strstr(line, "beta.py")) saw_beta_loc = true;
        if (strstr(line, "\"id\":4") && strstr(line, "beta.py")) saw_beta_grep = true;
        if (strstr(line, "\"id\":5") && strstr(line, "\\\"files\\\":1")) saw_status_b = true;
        if (strstr(line, "\"id\":6") && strstr(line, "\"isError\":true")) saw_err = true;
    }
    free(line);
    fclose(in);

    int status = 0;
    waitpid(pid, &status, 0);
    assert(WIFEXITED(status) && WEXITSTATUS(status) == 0);
    assert(responses == 6);
    assert(saw_alpha && saw_beta_loc && saw_beta_grep && saw_status_b && saw_err);

    /* Verify base.idx was auto-built inside rootB/.treeholic/base.idx */
    char idxB[4096];
    snprintf(idxB, sizeof(idxB), "%s/.treeholic/base.idx", rootB);
    assert(access(idxB, R_OK) == 0);

    rm_rf(rootA);
    rm_rf(rootB);
    printf("PASS: test_multi_root_serve\n");
}

static void test_c_outlines_coalesce_and_overlay_edges(void) {
    char root[] = "/tmp/treeholic_ext_XXXXXX";
    assert(mkdtemp(root) != NULL);

    write_fixture(root, "core/eval.c",
        "#include \"core/frame.h\"\n"
        "\n"
        "static int\n"
        "multiline_eval_dispatch(int op, int arg)\n"
        "{\n"
        "    struct local_state s;\n"
        "    (void)s;\n"
        "    int x = op + arg;\n"
        "    int y = x * 2;\n"
        "    int z = y + 3;\n"
        "    int w = z + 4;\n"
        "    int a = w + 5;\n"
        "    int b = a + 6;\n"
        "    int c = b + 7;\n"
        "    int d = c + 8;\n"
        "    int e = d + 9;\n"
        "    int f = e + 10;\n"
        "    return f;\n"
        "}\n");

    write_fixture(root, "core/frame.h",
        "#ifndef FRAME_H\n"
        "#define FRAME_H\n"
        "struct FrameInfo { int depth; };\n"
        "int frame_push(int x) { return x + 1; }\n"
        "#endif\n");

    char idx_dir[4096], idx_path[4096];
    snprintf(idx_dir, sizeof(idx_dir), "%s/.treeholic", root);
    snprintf(idx_path, sizeof(idx_path), "%s/.treeholic/base.idx", root);
    mkdir(idx_dir, 0755);

    assert(th_index_build(root, idx_path, 1) == 0);
    ThIndex idx;
    assert(th_index_open(&idx, root, idx_path) == 0);

    Arena arena;
    arena_init(&arena, 64 * 1024);

    /* 1. Multi-line C function extracted; local `struct local_state s;` ignored */
    ThLocateReq lreq = { .query = "multiline_eval_dispatch", .k = 3 };
    ThLocateResp lresp;
    assert(th_query_locate(&idx, &lreq, &arena, &lresp) == 0);
    assert(lresp.count >= 1);
    assert(strcmp(lresp.hits[0].path, "core/eval.c") == 0);
    assert(lresp.hits[0].symbol != NULL);
    assert(strcmp(lresp.hits[0].symbol, "multiline_eval_dispatch") == 0);

    arena_reset(&arena);
    ThLocateReq sreq = { .query = "local_state", .k = 3 };
    assert(th_query_locate(&idx, &sreq, &arena, &lresp) == 0);
    if (lresp.count > 0 && lresp.hits[0].symbol) {
        assert(strcmp(lresp.hits[0].symbol, "local_state") != 0);
    }

    /* 2. Ring 0 span coalescing (adjacent spans <= 5 lines apart merge into 1 block) */
    arena_reset(&arena);
    ThTargetSpan spans[2] = {
        { .path = "core/eval.c", .start_line = 5, .end_line = 7 },
        { .path = "core/eval.c", .start_line = 12, .end_line = 15 }
    };
    ThPackReq preq = { .targets = spans, .target_count = 2, .budget_tokens = 2000 };
    ThPackResp presp;
    assert(th_query_pack(&idx, &preq, &arena, &presp) == 0);
    uint32_t r0_blocks = 0;
    for (uint32_t i = 0; i < presp.block_count; i++) {
        if (presp.blocks[i].ring == 0) {
            r0_blocks++;
            assert(presp.blocks[i].start_line == 1);
            assert(presp.blocks[i].end_line == 23);
        }
    }
    assert(r0_blocks == 1);

    /* 3. Ring 0 overflow budget trimming */
    arena_reset(&arena);
    ThTargetSpan big_span = { .path = "core/eval.c", .start_line = 1, .end_line = 25 };
    ThPackReq tight = { .targets = &big_span, .target_count = 1, .budget_tokens = 25 };
    assert(th_query_pack(&idx, &tight, &arena, &presp) == 0);
    assert(presp.block_count == 1);
    assert(presp.used_tokens <= 30);

    /* 4. Overlay outgoing edges & overlay signatures before compaction */
    write_fixture(root, "core/caller_ov.c",
        "#include \"core/frame.h\"\n"
        "int overlay_entry_fn(int v) {\n"
        "    return frame_push(v);\n"
        "}\n");
    assert(th_index_update_file(&idx, "core/caller_ov.c") == 0);

    arena_reset(&arena);
    ThGrepReq greq = {
        .pattern = "FrameInfo",
        .anchor = { .path = "core/caller_ov.c" },
        .scope = TH_SCOPE_GRAPH_2HOP,
        .max_hits = 10
    };
    ThGrepResp gresp;
    assert(th_query_grep_cone(&idx, &greq, &arena, &gresp) == 0);
    assert(gresp.count == 1);
    assert(strcmp(gresp.hits[0].path, "core/frame.h") == 0);

    arena_reset(&arena);
    ThTargetSpan ov_target = { .path = "core/caller_ov.c", .start_line = 1, .end_line = 4 };
    ThPackReq ov_pack = { .targets = &ov_target, .target_count = 1, .budget_tokens = 2000 };
    assert(th_query_pack(&idx, &ov_pack, &arena, &presp) == 0);
    bool saw_frame_r1 = false;
    for (uint32_t i = 0; i < presp.block_count; i++) {
        if (presp.blocks[i].ring == 1 && strcmp(presp.blocks[i].path, "core/frame.h") == 0) {
            saw_frame_r1 = true;
        }
    }
    assert(saw_frame_r1);

    arena_free(&arena);
    th_index_close(&idx);
    rm_rf(root);
    printf("PASS: test_c_outlines_coalesce_and_overlay_edges\n");
}

static void test_treesitter_multilang(void) {
    char root[] = "/tmp/treeholic_ts_XXXXXX";
    assert(mkdtemp(root) != NULL);

    write_fixture(root, "web/types.ts",
        "export interface AuthConfig {\n"
        "  secret: string;\n"
        "}\n"
        "export type TokenId = string;\n");

    write_fixture(root, "web/client.tsx",
        "import { AuthConfig } from './types';\n"
        "export class AuthClient {\n"
        "  verify(cfg: AuthConfig): boolean { return cfg.secret.length > 0; }\n"
        "}\n"
        "export const renderBadge = (name: string) => <span>{name}</span>;\n");

    write_fixture(root, "rs/token.rs",
        "pub struct TokenStore { count: usize }\n");

    write_fixture(root, "rs/service.rs",
        "use crate::rs::token::TokenStore;\n"
        "pub trait Verifier { fn verify(&self) -> bool; }\n"
        "impl TokenStore {\n"
        "    pub fn validate_rust_token(&self) -> bool { true }\n"
        "}\n");

    write_fixture(root, "go/store.go",
        "package main\n"
        "type Store struct { id int }\n");

    write_fixture(root, "go/server.go",
        "package main\n"
        "import \"go/store\"\n"
        "type Handler interface { Handle() }\n"
        "func (s *Store) ServeGoHttp() {}\n");

    write_fixture(root, "cpp/engine.hpp",
        "namespace core {\n"
        "template <typename T>\n"
        "class CppEngine {\n"
        "public:\n"
        "    T run_cpp_step(T x) { return x + 1; }\n"
        "};\n"
        "}\n");

    write_fixture(root, "py/svc.py",
        "def cache(fn): return fn\n"
        "class PyService:\n"
        "    \"\"\"Service docstring.\"\"\"\n"
        "    @cache\n"
        "    def handle_py_event(self, x):\n"
        "        return x\n");

    char idx_dir[4096], idx_path[4096];
    snprintf(idx_dir, sizeof(idx_dir), "%s/.treeholic", root);
    snprintf(idx_path, sizeof(idx_path), "%s/.treeholic/base.idx", root);
    mkdir(idx_dir, 0755);

    assert(th_index_build(root, idx_path, 1) == 0);
    ThIndex idx;
    assert(th_index_open(&idx, root, idx_path) == 0);

    Arena arena;
    arena_init(&arena, 64 * 1024);

    struct { const char *q; const char *path; const char *sym; uint8_t kind; } checks[] = {
        { "AuthConfig", "web/types.ts", "AuthConfig", TH_SYM_INTERFACE },
        { "renderBadge", "web/client.tsx", "renderBadge", TH_SYM_FUNCTION },
        { "validate_rust_token", "rs/service.rs", "validate_rust_token", TH_SYM_METHOD },
        { "ServeGoHttp", "go/server.go", "ServeGoHttp", TH_SYM_METHOD },
        { "run_cpp_step", "cpp/engine.hpp", "run_cpp_step", TH_SYM_METHOD },
        { "handle_py_event", "py/svc.py", "handle_py_event", TH_SYM_METHOD }
    };
    for (size_t i = 0; i < sizeof(checks) / sizeof(checks[0]); i++) {
        arena_reset(&arena);
        ThLocateReq req = { .query = checks[i].q, .k = 3 };
        ThLocateResp resp;
        assert(th_query_locate(&idx, &req, &arena, &resp) == 0);
        assert(resp.count >= 1);
        assert(strcmp(resp.hits[0].path, checks[i].path) == 0);
        assert(resp.hits[0].symbol != NULL);
        assert(strcmp(resp.hits[0].symbol, checks[i].sym) == 0);
        assert(resp.hits[0].kind == checks[i].kind);
    }

    /* Verify AST import resolution across TS, Rust, and Go */
    arena_reset(&arena);
    ThGrepReq ts_cone = {
        .pattern = "TokenId",
        .anchor = { .path = "web/client.tsx" },
        .scope = TH_SCOPE_GRAPH_2HOP,
        .max_hits = 5
    };
    ThGrepResp gresp;
    assert(th_query_grep_cone(&idx, &ts_cone, &arena, &gresp) == 0);
    assert(gresp.count == 1);

    arena_reset(&arena);
    ThGrepReq rs_cone = {
        .pattern = "TokenStore",
        .anchor = { .path = "rs/service.rs" },
        .scope = TH_SCOPE_GRAPH_2HOP,
        .max_hits = 5
    };
    assert(th_query_grep_cone(&idx, &rs_cone, &arena, &gresp) == 0);
    assert(gresp.count >= 2);

    arena_free(&arena);
    th_index_close(&idx);
    rm_rf(root);
    printf("PASS: test_treesitter_multilang\n");
}

static void test_manifest_alias_resolution(void) {
    char root[] = "/tmp/treeholic_alias_XXXXXX";
    assert(mkdtemp(root) != NULL);

    /* 1. tsconfig.json path aliases */
    write_fixture(root, "tsconfig.json",
        "{\n"
        "  // Path aliases\n"
        "  \"compilerOptions\": {\n"
        "    \"baseUrl\": \".\",\n"
        "    \"paths\": {\n"
        "      \"@core/*\": [\"packages/core/src/*\"]\n"
        "    }\n"
        "  }\n"
        "}\n");
    write_fixture(root, "packages/core/src/auth.ts",
        "export function verifyAliasToken(): boolean { return true; }\n"
        "export const ALIAS_TS_MARKER = 'OK';\n");
    write_fixture(root, "apps/web/main.ts",
        "import { verifyAliasToken } from '@core/auth.js';\n"
        "export function runApp() { return verifyAliasToken(); }\n");

    /* 2. go.mod module prefix */
    write_fixture(root, "go.mod", "module github.com/acme/svc\n\ngo 1.22\n");
    write_fixture(root, "internal/db/conn.go",
        "package db\nfunc OpenGoAlias() {}\n// ALIAS_GO_MARKER\n");
    write_fixture(root, "cmd/api/main.go",
        "package main\nimport \"github.com/acme/svc/internal/db\"\nfunc main() { db.OpenGoAlias() }\n");

    /* 3. Cargo.toml crate name with hyphen */
    write_fixture(root, "crates/fast-hash/Cargo.toml",
        "[package]\nname = \"fast-hash\"\nversion = \"0.1.0\"\n");
    write_fixture(root, "crates/fast-hash/src/digest.rs",
        "pub fn compute_digest() -> u64 { 0 /* ALIAS_RS_MARKER */ }\n");
    write_fixture(root, "crates/cli/src/main.rs",
        "use fast_hash::digest::compute_digest;\nfn main() { let _ = compute_digest(); }\n");

    char idx_dir[4096], idx_path[4096];
    snprintf(idx_dir, sizeof(idx_dir), "%s/.treeholic", root);
    snprintf(idx_path, sizeof(idx_path), "%s/.treeholic/base.idx", root);
    mkdir(idx_dir, 0755);

    assert(th_index_build(root, idx_path, 1) == 0);
    ThIndex idx;
    assert(th_index_open(&idx, root, idx_path) == 0);

    Arena arena;
    arena_init(&arena, 64 * 1024);
    ThGrepResp gresp;

    /* TS @core/ alias -> packages/core/src/auth.ts */
    ThGrepReq ts_req = {
        .pattern = "ALIAS_TS_MARKER",
        .anchor = { .path = "apps/web/main.ts" },
        .scope = TH_SCOPE_GRAPH_2HOP,
        .max_hits = 5
    };
    assert(th_query_grep_cone(&idx, &ts_req, &arena, &gresp) == 0);
    assert(gresp.count == 1);

    /* go.mod prefix -> internal/db/conn.go */
    arena_reset(&arena);
    ThGrepReq go_req = {
        .pattern = "ALIAS_GO_MARKER",
        .anchor = { .path = "cmd/api/main.go" },
        .scope = TH_SCOPE_GRAPH_2HOP,
        .max_hits = 5
    };
    assert(th_query_grep_cone(&idx, &go_req, &arena, &gresp) == 0);
    assert(gresp.count == 1);

    /* Cargo.toml crate name -> crates/fast-hash/src/digest.rs */
    arena_reset(&arena);
    ThGrepReq rs_req = {
        .pattern = "ALIAS_RS_MARKER",
        .anchor = { .path = "crates/cli/src/main.rs" },
        .scope = TH_SCOPE_GRAPH_2HOP,
        .max_hits = 5
    };
    assert(th_query_grep_cone(&idx, &rs_req, &arena, &gresp) == 0);
    assert(gresp.count == 1);

    arena_free(&arena);
    th_index_close(&idx);
    rm_rf(root);
    printf("PASS: test_manifest_alias_resolution\n");
}

static void test_competitor_inspired_features(void) {
    char root[] = "/tmp/treeholic_adapt_XXXXXX";
    assert(mkdtemp(root) != NULL);

    write_fixture(root, "Doc/sched.md",
        "# Scheduler Notes\n"
        "See __schedule and __schedule and __schedule details.\n"
        "Also dict_resize notes.\n");
    write_fixture(root, "Misc/README.valgrind",
        "Notes about dict_resize dict_resize dict_resize for debugging.\n");
    write_fixture(root, "kernel/core.c",
        "static void helper_schedule_fast(int x) {\n"
        "    if (x) return;\n"
        "}\n"
        "/* Main scheduler entry point */\n"
        "static void __sched notrace __schedule(int sched_mode)\n"
        "{\n"
        "    helper_schedule_fast(sched_mode);\n"
        "}\n");
    write_fixture(root, "objects/dict.c",
        "static int dict_resize(int new_size) {\n"
        "    return new_size;\n"
        "}\n");
    write_fixture(root, "scripts/setup.py",
        "def helper_init():\n"
        "    return 1\n");

    char idx_dir[4096], idx_path[4096];
    snprintf(idx_dir, sizeof(idx_dir), "%s/.treeholic", root);
    snprintf(idx_path, sizeof(idx_path), "%s/.treeholic/base.idx", root);
    mkdir(idx_dir, 0755);

    assert(th_index_build(root, idx_path, 1) == 0);
    ThIndex idx;
    assert(th_index_open(&idx, root, idx_path) == 0);

    Arena arena;
    arena_init(&arena, 64 * 1024);

    /* 1. Kernel macro function __schedule extracted and ranked #1 over Doc/sched.md */
    ThLocateReq loc1 = { .query = "__schedule", .k = 5 };
    ThLocateResp r1;
    assert(th_query_locate(&idx, &loc1, &arena, &r1) == 0);
    assert(r1.count >= 1);
    assert(strcmp(r1.hits[0].path, "kernel/core.c") == 0);
    assert(r1.hits[0].symbol != NULL && strcmp(r1.hits[0].symbol, "__schedule") == 0);

    /* 2. Exact symbol beats Misc/README.valgrind */
    arena_reset(&arena);
    ThLocateReq loc2 = { .query = "dict_resize", .k = 5 };
    ThLocateResp r2;
    assert(th_query_locate(&idx, &loc2, &arena, &r2) == 0);
    assert(r2.count >= 1);
    assert(strcmp(r2.hits[0].path, "objects/dict.c") == 0);
    assert(r2.hits[0].symbol != NULL && strcmp(r2.hits[0].symbol, "dict_resize") == 0);

    /* 3. Inline ext:/dir: hints filter locate */
    arena_reset(&arena);
    ThLocateReq loc3 = { .query = "helper ext:py dir:scripts", .k = 5 };
    ThLocateResp r3;
    assert(th_query_locate(&idx, &loc3, &arena, &r3) == 0);
    assert(r3.count == 1);
    assert(strcmp(r3.hits[0].path, "scripts/setup.py") == 0);

    /* 4. context_extract by line & symbol */
    arena_reset(&arena);
    ThExtractReq ex1 = { .path = "kernel/core.c", .line = 7 };
    ThExtractResp exr1;
    assert(th_query_extract(&idx, &ex1, &arena, &exr1) == 0);
    assert(exr1.found);
    assert(exr1.symbol != NULL && strcmp(exr1.symbol, "__schedule") == 0);
    assert(strstr(exr1.content, "helper_schedule_fast(sched_mode)") != NULL);

    arena_reset(&arena);
    ThExtractReq ex2 = { .path = "objects/dict.c", .symbol = "dict_resize" };
    ThExtractResp exr2;
    assert(th_query_extract(&idx, &ex2, &arena, &exr2) == 0);
    assert(exr2.found && exr2.symbol && strcmp(exr2.symbol, "dict_resize") == 0);

    /* 5. context_tree token-rollup & glob path filter */
    arena_reset(&arena);
    ThTreeReq tr1 = { .max_depth = 2, .limit = 50 };
    ThTreeResp trr1;
    assert(th_query_tree(&idx, &tr1, &arena, &trr1) == 0);
    assert(trr1.total_files == 5);
    assert(trr1.count >= 5);

    arena_reset(&arena);
    ThTreeReq tr2 = { .pattern = "*.c", .limit = 20 };
    ThTreeResp trr2;
    assert(th_query_tree(&idx, &tr2, &arena, &trr2) == 0);
    assert(trr2.count == 2);

    arena_free(&arena);
    th_index_close(&idx);
    rm_rf(root);
    printf("PASS: test_competitor_inspired_features\n");
}

int main(void) {
    test_json_parser();
    test_fixture_end_to_end();
    test_gitignore_exclusions();
    test_inotify_watcher_and_compact();
    test_concurrent_overlay_reads_writes();
    test_multi_root_serve();
    test_c_outlines_coalesce_and_overlay_edges();
    test_treesitter_multilang();
    test_manifest_alias_resolution();
    test_competitor_inspired_features();
    printf("All tests passed!\n");
    return 0;
}
