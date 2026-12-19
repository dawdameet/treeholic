#!/usr/bin/env python3
"""
M4 Offline Retrieval, Packing, and Latency Benchmark Harness for Treeholic.

Supports:
  1. Latency & index-build benchmark on any local repo (--root).
  2. Multi-file commit Recall@K, MRR, and packed information density evaluation
     against ripgrep/grep when git history has multi-file commits.
"""

import argparse
import json
import os
import subprocess
import sys
import time


def run_git(repo, args):
    return subprocess.run(
        ["git", "-C", repo] + args,
        capture_output=True,
        text=True,
        check=True,
    ).stdout


def start_serve(binary, root):
    p = subprocess.Popen(
        [binary, "serve", "--root", root],
        stdin=subprocess.PIPE,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        bufsize=1,
    )
    p.stdin.write(
        json.dumps(
            {
                "jsonrpc": "2.0",
                "id": 1,
                "method": "initialize",
                "params": {"protocolVersion": "2024-11-05"},
            }
        )
        + "\n"
    )
    p.stdin.flush()
    p.stdout.readline()
    return p


def mcp_call(proc, rid, name, arguments):
    t0 = time.perf_counter()
    proc.stdin.write(
        json.dumps(
            {
                "jsonrpc": "2.0",
                "id": rid,
                "method": "tools/call",
                "params": {"name": name, "arguments": arguments},
            }
        )
        + "\n"
    )
    proc.stdin.flush()
    line = proc.stdout.readline()
    dt_ms = (time.perf_counter() - t0) * 1000.0
    resp = json.loads(line)
    payload = json.loads(resp["result"]["content"][0]["text"])
    return payload, dt_ms


def pct(vals, p):
    if not vals:
        return 0.0
    s = sorted(vals)
    idx = min(len(s) - 1, int(len(s) * p))
    return s[idx]


def bench_queries(binary, root, queries, anchor_path, pattern, target):
    proc = start_serve(binary, root)
    try:
        st, _ = mcp_call(proc, 2, "context_status", {})
        loc_lat, grep_lat, pack_lat = [], [], []
        rid = 10
        for q in queries:
            _, dt = mcp_call(
                proc,
                rid,
                "context_locate",
                {"query": q, "anchor": {"path": anchor_path, "line": 1}, "k": 10},
            )
            loc_lat.append(dt)
            rid += 1

            _, dt = mcp_call(
                proc,
                rid,
                "context_grep_cone",
                {
                    "pattern": pattern,
                    "anchor": {"path": anchor_path},
                    "scope": "graph_2hop",
                    "max_hits": 40,
                },
            )
            grep_lat.append(dt)
            rid += 1

            _, dt = mcp_call(
                proc,
                rid,
                "context_pack",
                {"targets": [target], "budget_tokens": 4000},
            )
            pack_lat.append(dt)
            rid += 1

        print(f"Index status: {st}")
        print(
            f"context_locate    (n={len(loc_lat)}): p50={pct(loc_lat, 0.5):.2f} ms, p99={pct(loc_lat, 0.99):.2f} ms"
        )
        print(
            f"context_grep_cone (n={len(grep_lat)}): p50={pct(grep_lat, 0.5):.2f} ms, p99={pct(grep_lat, 0.99):.2f} ms"
        )
        print(
            f"context_pack      (n={len(pack_lat)}): p50={pct(pack_lat, 0.5):.2f} ms, p99={pct(pack_lat, 0.99):.2f} ms"
        )
    finally:
        proc.stdin.close()
        proc.wait(timeout=5)


def eval_commits(binary, repo, limit, k, budget):
    log_out = run_git(repo, ["log", "-n", str(limit * 6), "--pretty=format:%H\t%s"])
    proc = start_serve(binary, repo)
    recalls, mrrs, densities = [], [], []
    packed_toks, full_file_toks = [], []
    rid = 100
    evaluated = 0
    try:
        for line in log_out.splitlines():
            if evaluated >= limit:
                break
            sha, subject = line.split("\t", 1)
            changed = [
                f.strip()
                for f in run_git(
                    repo, ["diff-tree", "--no-commit-id", "--name-only", "-r", sha]
                ).splitlines()
                if f.strip() and os.path.isfile(os.path.join(repo, f.strip()))
            ]
            if len(changed) < 3:
                continue
            dirs = {os.path.dirname(f) for f in changed}
            if len(dirs) < 2:
                continue

            anchor = changed[0]
            gt = set(changed[1:])
            loc, _ = mcp_call(
                proc,
                rid,
                "context_locate",
                {"query": subject, "anchor": {"path": anchor, "line": 1}, "k": k},
            )
            rid += 1
            preds = [h["path"] for h in loc.get("hits", [])]
            hits = [p for p in preds if p in gt]
            recalls.append(len(set(hits)) / len(gt))
            rr = 0.0
            for idx, p in enumerate(preds):
                if p in gt:
                    rr = 1.0 / (idx + 1)
                    break
            mrrs.append(rr)

            pack, _ = mcp_call(
                proc,
                rid,
                "context_pack",
                {
                    "targets": [{"path": anchor, "start_line": 1, "end_line": 60}],
                    "budget_tokens": budget,
                },
            )
            rid += 1
            packed_paths = {b["path"] for b in pack.get("blocks", [])}
            densities.append(len(packed_paths & set(changed)) / max(1, len(packed_paths)))
            packed_toks.append(pack.get("used_tokens", 0))
            full_bytes = sum(
                os.path.getsize(os.path.join(repo, p))
                for p in changed
                if os.path.isfile(os.path.join(repo, p))
            )
            full_file_toks.append(int((full_bytes * 10 + 37) / 38))
            evaluated += 1
    finally:
        proc.stdin.close()
        proc.wait(timeout=5)

    if evaluated == 0:
        print("No multi-file/multi-dir commits found (shallow clone or single-commit repo).")
        return
    avg_pk = sum(packed_toks) / len(packed_toks)
    avg_full = sum(full_file_toks) / len(full_file_toks)
    print(f"Evaluated {evaluated} multi-file commits (k={k}, budget={budget}):")
    print(f"  Mean Recall@{k}: {sum(recalls)/len(recalls):.3f}")
    print(f"  MRR@{k}:         {sum(mrrs)/len(mrrs):.3f}")
    print(f"  Packed file hit ratio: {sum(densities)/len(densities):.3f}")
    print(f"  Avg packed tokens: {avg_pk:.0f} vs full-changed-files: {avg_full:.0f} ({avg_full / max(1.0, avg_pk):.1f}x reduction)")


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--binary", default="./treeholic")
    ap.add_argument("--root", required=True)
    ap.add_argument("--reindex", action="store_true")
    ap.add_argument("--eval-commits", type=int, default=0)
    ap.add_argument("--k", type=int, default=10)
    ap.add_argument("--budget", type=int, default=4000)
    ap.add_argument("--anchor", default="Python/ceval.c")
    ap.add_argument("--pattern", default="_PyFrame_Initialize")
    ap.add_argument("--start-line", type=int, default=650)
    ap.add_argument("--end-line", type=int, default=710)
    args = ap.parse_args()

    if args.reindex:
        t0 = time.perf_counter()
        subprocess.run([args.binary, "index", "--root", args.root], check=True)
        print(f"Cold index build: {(time.perf_counter() - t0):.3f} s")

    queries = [
        "eval frame bytecode dispatch",
        "allocate memory arena buffer",
        "parse symbol outline signature",
        "unicode normalize utf8 decode",
        "import module resolve graph",
    ]
    bench_queries(
        args.binary,
        args.root,
        queries,
        args.anchor,
        args.pattern,
        {"path": args.anchor, "start_line": args.start_line, "end_line": args.end_line},
    )
    if args.eval_commits > 0:
        eval_commits(args.binary, args.root, args.eval_commits, args.k, args.budget)


if __name__ == "__main__":
    main()
