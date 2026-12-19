# Treeholic

**Local-first, `mmap`-backed code index and token-budgeted context-packing engine in C11 with Tree-sitter AST outlines.**

Treeholic gives AI coding agents fast, hierarchy- and dependency-aware navigation over large repositories via CLI and MCP (JSON-RPC over stdio), without neural embeddings or vector databases.

---

## Why Treeholic?

Standard `ripgrep` + `read_file` loops scan the entire filesystem on every query and dump whole files into the prompt. Treeholic replaces that loop with three focused primitives backed by a single `mmap` binary index (`base.idx`) and a live `inotify` overlay:

1. **`context_locate`** — Ranks files and AST symbols by fusing split-identifier BM25, symbol-name matching, Personalized PageRank (PPR) over the import/include CSR graph, and exact filesystem tree distance from the active `anchor` file (while penalizing vendored/generated/test noise).
2. **`context_grep_cone`** — Intersects `mmap`'d delta-varint trigram postings with $O(1)$ Euler-tour subtree checks (`[t_in, t_out]`) or 2-hop dependency masks (`graph_2hop`) and verifies only candidate files on disk.
3. **`context_pack`** — Coalesces target spans (Ring 0) and fills remaining `budget_tokens` concentrically with Tree-sitter signatures/docstrings from 1-hop callers/callees and directory siblings (Ring 1), then 2-hop peers, tests, and configs (Ring 2).

---

## Architecture

```text
  [inotify Watcher + .gitignore Filter]
                 │  (50 ms debounce, pthread_rwlock)
                 ▼
  ┌──────────────────────────────┐     atomic swap     ┌──────────────────────────────┐
  │   In-Memory Dirty Overlay    │ ──────────────────► │    Immutable mmap base.idx   │
  │  - Tombstone bitset          │   (dirty >= 64)     │  - CRC32C Header & STRTAB    │
  │  - Live AST outlines & edges │                     │  - Euler Tree [t_in, t_out]  │
  │  - Live trigrams & BM25      │                     │  - CSR Import Graph (fwd/rev)│
  └──────────────┬───────────────┘                     │  - Tree-sitter AST Outlines  │
                 │                                     │  - Trigrams & Identifier BM25│
                 └──────────────────┬──────────────────└──────────────────────────────┘
                                    ▼
                        ┌───────────────────────┐
                        │  Unified Query Engine │  (CLI & Multi-Root stdio MCP)
                        └───────────────────────┘
```

- **Supported AST Languages (vendored Tree-sitter):** C, C++, Python, TypeScript, TSX/JSX, Rust, Go (plus Zig heuristic fallback).
- **LSM-Style Concurrency:** Readers share `mmap` + overlay under a writer-preferring `pthread_rwlock_t`; compaction rebuilds `base.idx.tmp` off-lock and swaps atomically via `fsync()` + `rename()`.
- **Multi-Root MCP Server:** `treeholic serve` caches open indexes and `inotify` watchers per `"root"` parameter, auto-building `<root>/.treeholic/base.idx` on first access.

---

## Build & Install

Treeholic vendors the MIT-licensed Tree-sitter C runtime and language grammars under `third_party/`, so building requires only `gcc`/`clang` and `make`:

```bash
make -j4 all
make test
sudo make install   # installs to /usr/local/bin/treeholic (override with PREFIX=...)
```

Optional flags:
- `USE_SYSTEM_TREESITTER=1` — link against system-installed `libtree-sitter` and language grammars instead of compiling `third_party/`.
- `make dist` — package a release tarball (`treeholic-<OS>-<ARCH>.tar.gz`).

---

## CLI & MCP Usage

### CLI

```bash
# Build index
treeholic index --root /path/to/repo

# Rank relevant files and symbols relative to an anchor
treeholic locate --root /path/to/repo --anchor src/main.c "compute ppr"

# Scoped exact or regex grep (subtree | graph_2hop | global)
treeholic grep --root /path/to/repo --scope graph_2hop --anchor src/query.c "th_trigram_pack"

# Pack target spans + 1-hop contracts within a strict token cap
treeholic pack --root /path/to/repo --target src/query.c:190:230 --budget 2000

# Run stdio MCP server (supports optional "root" on every tool call)
treeholic serve --root /path/to/repo
```

### MCP Configuration

Add to your MCP client config (e.g. `~/.gemini/config/mcp_config.json`, Claude Code, or Cursor):

```json
{
  "mcpServers": {
    "treeholic": {
      "command": "/usr/local/bin/treeholic",
      "args": ["serve", "--root", "/path/to/default/workspace"]
    }
  }
}
```

Exposed MCP tools:
- `context_locate(query, anchor?, subtree?, k?, root?)`
- `context_grep_cone(pattern, regex?, anchor?, scope?, subtree?, max_hits?, root?)`
- `context_pack(targets?, query?, budget_tokens?, include_tests?, root?)`
- `context_reindex(path?, root?)`
- `context_status(root?)`

---

## Benchmarks

Measured on real shallow-history (`--depth 200`) repositories using [bench/eval_commits.py](bench/eval_commits.py) against `rg -n`:

| Repository | Files / AST Symbols / Edges | Cold Index Build | `context_locate` (`p50`) | `context_grep_cone` (`p50`) vs `rg -n` | `context_pack` (`p50`) | Multi-File Commit Eval (`k=10, budget=4000`) |
| :--- | :--- | :--- | :--- | :--- | :--- | :--- |
| **`BurntSushi/ripgrep`** (Rust) | 223 files / 4,024 syms / 182 edges | 0.542 s | 2.64 ms | **0.21 ms** vs 47.4 ms (`rg`) | 8.77 ms | 24 commits: `Recall@10=0.375`, `MRR=0.434`, **17.8×** fewer tokens (`3,025` vs `53,879`) |
| **`colinhacks/zod`** (TypeScript) | 667 files / 2,775 syms / 585 edges | 1.641 s | 2.85 ms | **4.11 ms** vs 95.1 ms (`rg`) | 9.93 ms | 25 commits: `Recall@10=0.387`, `MRR=0.404`, **18.7×** fewer tokens (`3,360` vs `62,890`) |
| **`python/cpython`** (C / Python) | 5,500 files / 100,558 syms / 32,995 edges | 30.476 s | 43.92 ms | **4.27 ms** vs 453.4 ms (`rg`) | 16.30 ms | 25 commits: `Recall@10=0.470`, `MRR=0.698`, **42.1×** fewer tokens (`3,710` vs `156,310`) |

### Evaluation Harnesses

- **Offline commit retrieval & latency benchmark:**
  ```bash
  python3 bench/eval_commits.py --root /path/to/git/repo --reindex --eval-commits 25
  ```
- **Paired LLM agent A/B harness (`rg + read_file` vs `treeholic`):**
  ```bash
  OPENAI_API_KEY=... python3 bench/ab_agent_eval.py --tasks tasks.jsonl
  ```

---

## License

MIT License — see [LICENSE](LICENSE). Vendored Tree-sitter runtime and grammars under `third_party/` retain their respective MIT licenses.
