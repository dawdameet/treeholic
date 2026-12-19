# Next Session Prompt: Verify Treeholic MCP & Continue Buildout

You are working in `/home/dawdameet/treeholic` on the local-first `mmap` code index and context-packing engine defined in `spec.md`.

## Phase 1: Self-Test the Mounted Treeholic MCP Tools

At session startup, Antigravity should have discovered the workspace plugin in `.agents/plugins/treeholic/` and mounted the `treeholic` MCP server (`context_status`, `context_locate`, `context_grep_cone`, `context_pack`, `context_reindex`).

1. **Check mounted MCP tools and test them directly on this repo:**
   - Call `context_status` to confirm the `base.idx` generation, file count, symbol count, and CSR edge count.
   - Call `context_locate` with `query: "compute_ppr"`, `anchor: {"path": "src/main.c", "line": 1}`, `k: 5` and verify `src/query.c` ranks #1 with symbol span and reasons.
   - Call `context_grep_cone` with `pattern: "th_trigram_pack"`, `anchor: {"path": "src/query.c"}`, `scope: "graph_2hop"` and verify it finds exact line/column hits across the graph cone without scanning unrelated files.
   - Call `context_pack` with `targets: [{"path": "src/query.c", "start_line": 190, "end_line": 230}]`, `budget_tokens: 2000` and verify Ring 0 (`body`) + Ring 1 (`signature` of 1-hop neighbors/siblings) stay within budget.
   - If MCP tools are **not** mounted, diagnose `.agents/plugins/treeholic/mcp_config.json` and test `./treeholic serve --root .` via stdio JSON-RPC, then report what prevented discovery.

2. **Verify baseline build & C test suite:**
   - Run `make all && make test` and confirm all unit and end-to-end fixture tests pass cleanly under `-Wall -Wextra -Werror`.

## Phase 2: Next Engineering Tasks

Use the `treeholic` tools (MCP or `./treeholic` CLI) while navigating and editing the codebase to implement the next items from `spec.md`:

1. **Multi-Root Support in `treeholic serve` (`src/main.c`, `src/index.h`):**
   - Allow `context_locate`, `context_grep_cone`, `context_pack`, `context_reindex`, and `context_status` to accept an optional `"root"` string parameter (defaulting to the `--root` CLI flag), caching open `ThIndex` instances per root path and auto-building `<root>/.treeholic/base.idx` on first access.

2. **`.gitignore` Filtering & Background `inotify` Live Watcher (`src/builder.c`):**
   - Parse `.gitignore` rules during directory traversal and watch events.
   - Add a background `inotify` watcher thread (under `pthread_rwlock` / generation refcounting) for `treeholic serve` that debounces file edits (~50 ms), updates the in-memory overlay via `th_index_update_file` / `th_index_remove_file`, and triggers `th_index_compact` when `dirty_count >= 64`.

3. **Fast Path Lookup (`src/query.c`):**
   - Replace linear scans in `find_slot_by_path` and `find_subtree_node` with sorted path lookup (`bsearch`) or a hash index so queries scale cleanly to large repositories.

4. **End-to-End Verification & Benchmark:**
   - Add unit/integration tests in `tests/test_main.c` covering multi-root `serve`, `.gitignore` exclusions, and concurrent overlay reads/updates.
   - Run `make all && make test`, re-test the MCP tools (or `./treeholic serve`) after the final build, and benchmark indexing + query latency on a multi-hundred-file repository if available locally.
