A local-first, `mmap`-backed **hyperbolic tree and grep indexing engine** designed to give AI coding agents fast, hierarchy-aware, token-budgeted context over large codebases.

---

## 1. The Core Problem

Codebases are inherently hierarchical trees—repositories branch into directories, files, classes, and AST symbol scopes. Current AI coding agents navigate them with two flawed primitives:

* **Flat Vector RAG (Euclidean space):** Chunks code into independent vectors and retrieves by cosine similarity. Euclidean space cannot embed exponentially branching trees without heavy distortion, so it destroys structural locality—pulling unrelated files with similar wording while missing sibling modules, callers, or parent interfaces.
* **Blind Grep (`ripgrep` / regex):** Exact and fast, but has zero notion of architectural salience. Searching for a common error code or struct name dumps hundreds of hits across vendored code, mocks, and unrelated subsystems, forcing the agent to waste turns and context tokens reading full files.

The result is **context starvation and search thrashing**: agents either blow their token budget on noise or miss the surrounding module contracts needed to make a clean multi-file edit.

---

## 2. The Solution: Three-Layer Hybrid Architecture

Instead of treating semantic search and exact grep as separate tools, the engine fuses them over a single unified tree representation stored in a flat, `mmap`-backed binary index (built in C or Zig).

### Layer 1: Hyperbolic Tree Index (Lorentz Model)

Hyperbolic space expands exponentially with radius, matching the branching factor of a filesystem and AST.

* **Geometry:** Uses the **Lorentz (hyperboloid) model** rather than the Poincaré ball. Geodesic distance reduces to a Minkowski inner product plus $\text{arcosh}$, which is numerically stable near the boundary and cheap to vectorize in C/Zig.
* **Layout:** The repository root sits near the origin; directories occupy intermediate radii; files and AST symbol nodes (functions, structs, traits) sit progressively closer to the boundary.
* **Hybrid Coordinates:** Structural topology is embedded in $O(N)$ time (e.g., Sarkar-style tree layout or lightweight Riemannian updates on parent–child edges) and fused with semantic vectors projected into the tangent space at the origin via the exponential map ($\exp_0$), governed by a tunable or learnable curvature $c$.
* **Branch-and-Bound Subtree Pruning:** Every directory node stores a bounding geodesic radius $r_{\max}$ covering its entire subtree. During a query, if the hyperbolic distance from the query to a directory node minus $r_{\max}$ already exceeds the current top-$k$ threshold, the entire subtree is pruned without descending into its children.

### Layer 2: Tree-Aware Trigram & SIMD Grep

Semantic geometry finds conceptual neighborhoods; exact grep guarantees zero missed symbols, literals, or regexes.

* **Trigram Inverted Index:** Maps 3-byte sequences to compressed posting lists of file IDs (Roaring Bitmaps or delta-encoded varints) inside the `mmap` file, narrowing tens of thousands of files down to a few dozen candidates in sub-millisecond time.
* **SIMD Verification:** Scans only the candidate files' `mmap`'d bytes using vectorized substring matching (AVX2 / NEON / `memchr`) or an NFA regex engine to extract exact line and column spans.
* **$O(1)$ Subtree Scoping:** Every node in the directory tree stores DFS entry and exit timestamps $[t_{\text{in}}, t_{\text{out}}]$. Restricting a grep to any directory or module is a single integer range check / bitmask intersection—no directory walk required.

### Layer 3: Score Fusion & Agent Context Packing

Rather than dumping raw top-$k$ chunks into an LLM prompt, the engine assembles a **token-budgeted, anchor-relative context window**.

* **Anchor-Relative Retrieval:** Queries can be anchored to the agent's active cursor (current file, symbol, or diff hunk). Geodesic distance is measured relative to that anchor, naturally prioritizing same-package peers, direct callers, and parent modules before drifting across the repo.
* **Ring-Based Packing:** Given a strict token budget (e.g., 4k or 8k tokens), the packer fills context in concentric structural rings and drops outer rings first when tightening the budget:
* **Ring 0:** Exact grep hits and target implementation lines.
* **Ring 1:** Signatures, type definitions, imports, and docstrings from parent and sibling nodes.
* **Ring 2:** Neighboring tests, interfaces, and configs inside the pruned Lorentz cone.


* **Guardrails:** Applies negative structural priors to deprioritize vendored dependencies, generated artifacts, and test fixtures; caps shallow-node hub/root bias so top-level READMEs don't crowd out deep implementation files; and preserves an explicit `global_grep` escape hatch for cross-cutting constants or feature flags.

---

## 3. Systems & Storage Design

* **Single-File `mmap` Layout:** The entire index lives in one flat binary file divided into contiguous arenas: header, tree nodes (with $[t_{\text{in}}, t_{\text{out}}]$, parent/child pointers, and $r_{\max}$), Lorentz coordinate vectors, trigram posting lists, and a string table.
* **Arena-Based Scratch Memory:** Per-query candidate sets, bitmask intersections, and subtree rebuilds use a bump/arena allocator that resets in $O(1)$ after each query—avoiding `malloc` fragmentation and keeping p99 latency predictable.
* **Incremental & Diff-Aware Updates:** A lightweight background daemon (`inotify` on Linux, `FSEvents` on macOS) watches for file edits. When an agent applies a patch or renames a symbol, only the touched files, their AST outlines, and their trigram/hyperbolic entries are updated.

---

## 4. Minimal Agent Tool Surface (CLI / MCP JSON)

The engine exposes three focused primitives to any coding agent:

| Primitive | Input | Output | Purpose |
| --- | --- | --- | --- |
| `context.locate` | `query`, `anchor?`, `k` | Ranked `(path, span, geodesic_dist, reason)` | Cheap structural navigation without dumping file bodies. |
| `context.grep_cone` | `pattern`, `anchor`, `radius_or_subtree`, `max_hits` | Exact line/col matches inside the cone | Eliminates noisy global greps during targeted edits. |
| `context.pack` | `targets`, `budget_tokens`, `include_tests` | Deduplicated, ring-ordered context payload | Maximizes information density inside a fixed token cap. |

---

## 5. Measuring the Effect (Evaluation Plan)

To prove the architecture improves real agent performance—not just synthetic retrieval scores—evaluation runs in two stages on real multi-file commits (touching at least 3 files across at least 2 directories in a large repo like CPython or a multi-package service).

### Offline Retrieval & Packing Benchmarks

* **Oracle File/Symbol Recall@K & MRR:** How often and how high the ground-truth edited files/symbols appear compared to `rg` alone or flat cosine RAG.
* **Hierarchical NDCG:** Whether retrieved results land in the right module/directory depth.
* **Information Density:** Ratio of lines actually referenced or edited in the final patch to total tokens packed under 4k, 8k, and 16k budgets.
* **Pruning Efficiency:** Percentage of tree nodes skipped by branch-and-bound Lorentz bounds vs. recall loss.

### Controlled End-to-End Agent A/B Harness

Hold the LLM, prompt, temperature, and turn limits constant across three arms:

1. **Arm A (Baseline):** Plain `ripgrep` + file read.
2. **Arm B (Baseline):** Flat vector/chunk RAG + `ripgrep`.
3. **Arm C (Treatment):** Hyperbolic tree + trigram grep + ring-based `context.pack`.

Primary metrics: **Resolve@1** (test pass rate), **Tokens to First Valid Edit**, **Total Context Tokens**, **Search Thrashing Rate** (empty/broad greps and wasted full-file reads), and **Edit Churn**. Results are evaluated on paired task instances using McNemar's test for pass rates, Wilcoxon signed-rank for skewed token/latency distributions, and plotted as a **Resolve@1 vs. Packed Tokens** Pareto frontier.
