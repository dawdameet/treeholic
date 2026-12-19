# Treeholic: Local-First `mmap` Code Index & Context-Packing Engine

**Version:** 1.0 (Revised Architecture)  
**Status:** Draft Specification  

---

## 1. Overview & Design Principles

Treeholic is a local-first, `mmap`-backed code indexing and context-packing engine written in C11 or Zig (with Tree-sitter C bindings). It provides AI coding agents with fast, hierarchy- and dependency-aware, token-budgeted context over large codebases via CLI and MCP (JSON-RPC over stdio).

### Core Architectural Decisions
1. **Explicit structure over geometric distortion:** Because the engine owns the filesystem tree and AST outlines directly, exact tree distance via Lowest Common Ancestor (LCA) and sparse dependency traversal (imports/includes/references via Personalized PageRank) replace high-dimensional hyperbolic embeddings. This eliminates curvature tuning, floating-point drift, and high-dimensional branch-and-bound collapse.
2. **Outline-only AST parsing:** Uses Tree-sitter solely for fast, error-tolerant extraction of top-level definitions, signatures, docstrings, imports, and identifier tokens—avoiding full LSP-level type resolution.
3. **Immutable `mmap` base + mutable overlay (LSM-style):** Base index files are strictly read-only once written. Live edits go into an in-memory dirty-file overlay and are periodically compacted atomically via `rename()`, preventing torn reads, fragmentation, and `SIGBUS`.
4. **Zero-ML critical path:** Exact trigram matching, SIMD verification, split-identifier BM25, tree LCA, and graph PPR run with sub-millisecond updates and zero neural re-embedding latency on file save. Optional semantic or low-dimensional hyperbolic layers are strictly isolated as async/experimental extensions.

---

## 2. System Architecture

```text
  [File Watcher (inotify / FSEvents)]
                 │
                 ▼
  ┌──────────────────────────────┐     atomic swap     ┌──────────────────────────────┐
  │   In-Memory Dirty Overlay    │ ──────────────────► │    Immutable mmap Base       │
  │  - Tombstone bitset          │    (compaction)     │  - Header & Checksum         │
  │  - Dirty file outlines/edges │                     │  - Explicit Tree [t_in,t_out]│
  │  - Dirty trigrams & BM25     │                     │  - Sparse Graph (CSR)        │
  └──────────────┬───────────────┘                     │  - Tree-sitter Outlines      │
                 │                                     │  - Identifier BM25           │
                 └──────────────────┬──────────────────│  - Trigram Postings          │
                                    ▼                  └──────────────────────────────┘
                        ┌───────────────────────┐
                        │  Unified Query Engine │
                        │  - O(1) subtree scope │
                        │  - LCA + PPR scoring  │
                        │  - SIMD verification  │
                        └───────────┬───────────┘
                                    ▼
                        ┌───────────────────────┐
                        │ Token-Budgeted Packer │
                        │  Ring 0: Exact hits   │
                        │  Ring 1: 1-hop sigs   │
                        │  Ring 2: Tests/peers  │
                        └───────────────────────┘
```

---

## 3. Data Model & Index Layers

### Layer 1: Explicit Filesystem & Scope Tree
Every directory and indexed file is a node in an explicit rooted tree assigned DFS Euler-tour entry/exit timestamps `[t_in, t_out]` and `depth`:
* **Subtree membership in $O(1)$:** Node $v$ is inside subtree $u$ iff $t_{\text{in}}(u) \le t_{\text{in}}(v) \le t_{\text{out}}(u)$.
* **Exact tree distance:** $\text{dist}_{\text{tree}}(u, v) = \text{depth}(u) + \text{depth}(v) - 2 \cdot \text{depth}(\text{LCA}(u, v))$, computed via Euler-tour RMQ ($O(1)$) or binary lifting ($O(\log N)$).

### Layer 2: Tree-sitter Outlines & Sparse Dependency Graph
A lightweight Tree-sitter pass per supported language extracts:
* **Symbol Outlines:** `(kind, name, signature_span, body_span, docstring_span, parent_symbol_id)`.
  * Supported kinds: `function`, `method`, `struct`, `class`, `interface`, `trait`, `enum`, `type_alias`, `const`, `module`.
* **Import / Include Edges:** Resolved best-effort to workspace `file_id`s (e.g., relative paths, module path prefix matching, `go.mod`/`Cargo.toml`/`tsconfig.json`/`pyproject.toml` root mapping) with fallback to symbol-name reference matching.
* **Graph Representation:** Compressed Sparse Row (CSR) with both forward (`imports`) and reverse (`imported_by`) edge lists, weighted by edge type (explicit import > symbol reference).
* **Graph Proximity:** Given an anchor file/symbol, a bounded Personalized PageRank (PPR) power iteration (10–15 iterations on the local active subgraph, or $\alpha = 0.15$ sparse push) surfaces 1–2 hop callers, callees, and shared types regardless of directory distance.

### Layer 3: Trigram Index, Identifier BM25 & SIMD Grep
* **Trigram Inverted Index:** Maps 3-byte sequences (ASCII/UTF-8 raw bytes from source files) to compressed sorted lists of `file_id`s (Roaring Bitmaps or 4-byte block-encoded delta varints).
* **SIMD Verification:** Candidate files are `mmap`-read directly from disk and scanned using SIMD substring search (`memchr` / AVX2 / NEON) or a bounded NFA regex engine to yield exact `(file_id, line, col, byte_start, byte_end)` matches.
* **Split-Identifier BM25:** Identifiers and outline names are tokenized on `snake_case`, `camelCase`, `PascalCase`, and path separators, stemmed/lowercased, and indexed with per-file/per-symbol term frequencies for natural-language or conceptual symbol queries (`context.locate`) without neural embeddings.

---

## 4. Binary `mmap` File Format (`base.idx`)

All multi-byte integers are little-endian. All section offsets are 64-byte aligned for cache-line and SIMD alignment.

### 4.1 File Header (128 bytes)
| Offset | Size | Field | Description |
| --- | --- | --- | --- |
| `0x00` | 8 | `magic` | `"THOLIDX\0"` |
| `0x08` | 4 | `version` | Format version (`1`) |
| `0x0C` | 4 | `flags` | Feature flags (compression, case-folding, etc.) |
| `0x10` | 8 | `generation` | Monotonic snapshot generation ID |
| `0x18` | 8 | `created_ns` | UNIX timestamp (ns) |
| `0x20` | 4 | `node_count` | Total tree nodes (dirs + files) |
| `0x24` | 4 | `file_count` | Total indexed files |
| `0x28` | 4 | `symbol_count` | Total Tree-sitter symbol outlines |
| `0x2C` | 4 | `edge_count` | Total CSR graph edges |
| `0x30` | 32 | `section_dir` | `(offset: u64, size: u64)` descriptors for sections below |
| `0x78` | 4 | `header_crc32` | CRC32C of bytes `[0x00..0x78)` |
| `0x7C` | 4 | `body_crc32` | CRC32C of index payload |

### 4.2 Contiguous Sections
1. **String Table (`STRTAB`):** Null-terminated UTF-8 paths, symbol names, and signatures packed contiguously; referenced by `(offset: u32, len: u32)`.
2. **Tree Nodes (`TREENODES`):** Fixed 40-byte structs ordered by `t_in` (so a contiguous slice `nodes[t_in .. t_out]` is the entire subtree):
   ```c
   typedef struct {
       uint32_t parent_id;      // UINT32_MAX for root
       uint32_t t_in;           // DFS entry index
       uint32_t t_out;          // DFS exit index
       uint16_t depth;          // Tree depth
       uint8_t  kind;           // 0=dir, 1=file
       uint8_t  flags;          // bit0=test, bit1=vendored, bit2=generated, bit3=config
       uint32_t name_off;       // Relative path/name in STRTAB
       uint32_t file_id;        // Index into FILES table (UINT32_MAX if dir)
       uint32_t first_sym;      // Start index in SYMBOLS (files only)
       uint32_t sym_count;      // Number of top-level/nested symbols in file
       uint64_t content_hash;   // xxHash64 of file bytes on disk
   } TreeNode;
   ```
3. **File Metadata (`FILES`):** Maps `file_id` $\to$ `(node_id, byte_size, line_count, mtime_ns, token_len, lang_id)`.
4. **Symbol Outlines (`SYMBOLS`):** Fixed 32-byte structs sorted by `(file_id, byte_start)`:
   ```c
   typedef struct {
       uint32_t file_id;
       uint32_t name_off;       // Offset in STRTAB
       uint32_t sig_start;      // Byte offset of signature in source file
       uint32_t sig_end;        // Byte offset end of signature
       uint32_t body_start;     // Byte offset of full definition
       uint32_t body_end;       // Byte offset end of full definition
       uint32_t doc_start;      // Byte offset of leading docstring (0 if none)
       uint16_t doc_len;        // Length of docstring
       uint8_t  kind;           // Symbol kind enum
       uint8_t  parent_sym_idx; // File-local parent symbol index (0xFF if top-level)
   } SymbolOutline;
   ```
5. **Sparse Dependency Graph (`GRAPH_CSR`):**
   * `fwd_row_ptr[file_count + 1]`, `fwd_targets[edge_count]`, `fwd_weights[edge_count]`
   * `rev_row_ptr[file_count + 1]`, `rev_targets[edge_count]`, `rev_weights[edge_count]`
6. **Trigram Index (`TRIGRAMS`):**
   * Hash table or sorted 24-bit trigram table mapping `trigram_u24` $\to$ `(posting_offset, doc_freq)`.
   * Compressed `file_id` posting lists (delta-varint or Roaring chunks).
7. **Identifier BM25 (`BM25`):**
   * Sorted dictionary of split identifier tokens $\to$ `(idf_q16, posting_offset, doc_freq)`.
   * Postings storing `(file_id, tf_u16)`.

---

## 5. Concurrency, Overlay & Incremental Updates

### 5.1 LSM-Style Base + Overlay
* **Base Snapshot:** A single read-only `mmap` mapping (`SnapshotHandle`) with an atomic reference count. Readers acquire a handle at query start and release it on completion.
* **In-Memory Overlay:** Protected by a lightweight read-write lock (`pthread_rwlock` / Zig `RwLock`):
  * `tombstones`: Bitset indexed by base `file_id`, marking files deleted or modified since `base.generation`.
  * `overlay_files`: Map `path -> OverlayEntry` holding updated `TreeNode` flags, `SymbolOutline[]`, outgoing import edges, split-identifier frequencies, and raw trigram set.
  * `new_nodes`: Appended virtual `file_id`s (`>= base.file_count`) for newly created files.
* **Query Execution Merge:**
  1. Intersect trigram / BM25 postings in the `mmap` base, filtering out `tombstones`.
  2. Scan `overlay_files` (typically 0–50 entries) using the exact same predicate and append matching overlay `file_id`s.
  3. All per-query candidate sets, bitmasks, and PPR score vectors allocate from a thread-local bump arena that resets in $O(1)$ after the response is serialized.

### 5.2 File Watching & Compaction
* **Daemon Watcher:** `inotify` (Linux) / `FSEvents` (macOS) watches workspace directories, respecting `.gitignore` and ignore globs (`.git/`, `node_modules/`, `target/`, `build/`, binaries > 1 MiB).
* **Debouncing:** Edits are coalesced over a 50 ms window, re-parsed with Tree-sitter, and committed to the overlay in < 2 ms per touched file.
* **Atomic Compaction:** When `overlay_files.len >= 64` or `tombstone_ratio > 0.10`:
  1. A background worker builds `base.idx.tmp.<gen>` from current filesystem + overlay state.
  2. Calls `fsync()` on the temp file, then `rename("base.idx.tmp.<gen>", "base.idx")`.
  3. Swaps the active `SnapshotHandle`, resets the overlay under write lock, and allows in-flight readers on the old `mmap` to drain and `munmap()` safely.

---

## 6. Scoring, Priors & Ring-Based Context Packing

### 6.1 Anchor-Relative Fusion Score (`context.locate`)
When an `anchor` `(file, line?)` is provided, candidate file/symbol $v$ is scored by combining normalized signals:
$$S(v \mid q, a) = w_{\text{lex}} \cdot \text{BM25}(q, v) + w_{\text{ppr}} \cdot \text{PPR}(a \to v) + w_{\text{tree}} \cdot \frac{1}{1 + \text{dist}_{\text{tree}}(a, v)}$$
When `anchor` is omitted, $w_{\text{ppr}}$ and $w_{\text{tree}}$ default to $0$ and structural priors break ties.

### 6.2 Guardrails & Structural Priors
* **Negative priors:** Files flagged `vendored` or `generated` receive a heavy multiplicative penalty (e.g., $\times 0.15$) unless explicitly matched inside a targeted `grep_cone` subtree.
* **Hub damping:** High in-degree utility/config files (e.g., `utils.h`, `index.ts`, top-level `README.md`) are damped by $1 / \log(2 + \text{in\_degree})$ during PPR propagation so hubs do not crowd out specific callers/callees.
* **Test handling:** Files flagged `test` are excluded from Rings 0–1 unless `include_tests=true` or the anchor itself is inside a test file; otherwise placed in Ring 2.

### 6.3 Token-Budgeted Ring Packing (`context.pack`)
Given `targets` (explicit file/symbol locations or query results) and `budget_tokens`:
1. **Token accounting:** Deterministic estimator (`ceil(bytes / 3.8)` or calibrated BPE line cache) tracks remaining budget per slice.
2. **Interval coalescing:** Overlapping or adjacent byte spans ($\le 5$ lines apart) within the same file are merged before counting tokens to avoid duplicate lines.
3. **Concentric ring allocation:**
   * **Ring 0 (Target Implementation & Exact Hits):** Full target symbol bodies or grep hit lines $\pm 8$ lines of context. Never truncated below the target span unless a single target exceeds the entire budget (in which case it is outlined + sliced).
   * **Ring 1 (Local Contracts — Signatures & Imports):** Tree-sitter `signature_span` + `doc_span` + import header for:
     1. Enclosing parent class/module of Ring 0 targets.
     2. Direct 1-hop graph neighbors (imported modules & top callers from CSR).
     3. Immediate tree siblings sharing the same directory/module.
   * **Ring 2 (Broader Neighborhood):** Top-ranked 2-hop PPR peers, related test files (if `include_tests=true`), and package manifests/configs (`Cargo.toml`, `package.json`, `pyproject.toml`) in ancestor directories.
4. **Eviction order:** If total tokens exceed `budget_tokens`, trim Ring 2 tail $\to$ Ring 1 tail $\to$ narrow Ring 0 surrounding padding, preserving Ring 0 core matches.

---

## 7. Agent Tool Surface (CLI & MCP JSON-RPC)

The binary exposes both a CLI (`treeholic locate|grep|pack|serve|index`) and an MCP stdio server implementing four tools:

### 7.1 `context.locate`
Cheap structural & lexical navigation without returning file bodies.
* **Input:**
  ```json
  {
    "query": "string",
    "anchor": { "path": "string", "line": 120 },
    "subtree": "string | null",
    "k": 15
  }
  ```
* **Output:** Ranked list of `{ "path", "symbol", "kind", "span": [start_line, end_line], "score", "reasons": ["bm25", "1-hop-callee", "same-dir"] }`.

### 7.2 `context.grep_cone`
Tree-scoped or graph-scoped exact/regex search (with `subtree: null` acting as the `global_grep` escape hatch).
* **Input:**
  ```json
  {
    "pattern": "string",
    "regex": false,
    "anchor": { "path": "string", "line": 120 },
    "scope": "subtree | graph_2hop | global",
    "subtree": "string | null",
    "max_hits": 40
  }
  ```
* **Output:** `{ "hits": [{ "path", "line", "col", "snippet", "enclosing_symbol" }], "truncated": false, "files_scanned": 12 }`.

### 7.3 `context.pack`
Assembles a deduplicated, ring-ordered context payload within a strict token budget.
* **Input:**
  ```json
  {
    "targets": [{ "path": "string", "start_line": 10, "end_line": 45 }],
    "query": "string | null",
    "budget_tokens": 8000,
    "include_tests": true
  }
  ```
* **Output:** `{ "used_tokens": 7640, "blocks": [{ "ring": 0, "path", "start_line", "end_line", "mode": "body|signature", "content" }], "omitted_candidates": 14 }`.

### 7.4 `context.status`
Reports index health, current `generation`, dirty overlay count, supported languages, and last compaction timestamp.

---

## 8. Decoupled Experimental Extensions (Non-Blocking)

The following remain strictly behind build/runtime flags so they never block core correctness or query latency:
* **Extension A — Async Semantic Layer:** A low-priority background worker consumes debounced dirty symbols/files, computes embeddings via a tiny local model into a sidecar `semantic.idx`, and contributes an optional $w_{\text{sem}}$ term to `context.locate`.
* **Extension B — Low-D Hyperbolic Graph Ablation:** An offline trainer builds an 8–16d Lorentz embedding over the combined tree + dependency graph (`GRAPH_CSR` + `TREENODES`) solely for A/B benchmarking against explicit LCA + PPR.

---

## 9. Evaluation & Benchmarking Plan

Evaluation runs on real multi-file commits (touching $\ge 3$ files across $\ge 2$ directories) across large multi-language repositories (e.g., CPython, Linux subsystem, TypeScript monorepo, Rust workspace).

### 9.1 Offline Retrieval & Systems Benchmarks
* **Oracle Recall@K & MRR:** Ground-truth edited files/symbols against `rg` and flat vector RAG.
* **Information Density:** $\text{Tokens in ground-truth edited/referenced spans} / \text{Total packed tokens}$ at 4k, 8k, and 16k budgets.
* **Latency & Memory SLA (Target for 100k-file / 10M-LOC repo):**
  * Cold full index build: $< 15\text{ s}$
  * Incremental single-file overlay update: $< 5\text{ ms}$
  * `context.grep_cone` p99: $< 10\text{ ms}$
  * `context.locate` / `context.pack` p99: $< 20\text{ ms}$

### 9.2 Controlled End-to-End Agent A/B Harness
Hold LLM, system prompt, temperature, and turn cap constant across paired task instances:
* **Arm A (Baseline):** `ripgrep` + file read.
* **Arm B (Baseline):** Flat chunk vector RAG + `ripgrep`.
* **Arm C (Treatment):** Treeholic (Explicit Tree LCA + CSR Graph PPR + Trigram/BM25 + Ring Packer).
* **Arm D (Ablation):** Arm C + Extension A/B (to prove whether ML/hyperbolic layers add statistically significant lift over pure structural indexing).

**Metrics & Statistical Tests:**
* **Resolve@1** (unit/integration test pass rate) — tested with **McNemar's test**.
* **Tokens to First Valid Edit**, **Total Context Tokens**, **Search Thrashing Rate** (empty greps + unedited full-file reads), and **Edit Churn** — tested with **Wilcoxon signed-rank test**.
* Primary deliverable chart: **Resolve@1 vs. Packed Tokens Pareto frontier**.

---

## 10. Implementation Milestones

1. **M1 — Storage & Exact Search Core:** `base.idx` writer/reader (`mmap`), `[t_in, t_out]` tree builder, trigram inverted index, SIMD verification, and `context.grep_cone`.
2. **M2 — Outlines, Graph & Ranking:** Tree-sitter integration (C, Python, TypeScript, Rust, Go), `SymbolOutline` extraction, `GRAPH_CSR` import resolver, LCA distance, PPR, and split-identifier BM25.
3. **M3 — Live Overlay, Packer & MCP:** `inotify`/`FSEvents` watcher, tombstone + overlay merge, atomic compaction, ring-based `context.pack`, and stdio MCP server.
4. **M4 — Evaluation Harness:** Commit-mining dataset builder, offline metrics suite, and paired Arm A/B/C/D agent harness.
