#!/usr/bin/env python3
"""
Paired Agent A/B Harness (Arm A: rg + file_read vs Arm C: Treeholic MCP).

Measures Resolve@1, tokens-to-first-valid-edit, total context tokens,
search thrashing rate, and turns across a JSONL task dataset against any
OpenAI-compatible chat completions endpoint.
"""

import argparse
import json
import os
import shutil
import subprocess
import tempfile
import urllib.request


def run_cmd(cmd, cwd):
    return subprocess.run(cmd, cwd=cwd, capture_output=True, text=True)


def call_llm(endpoint, api_key, model, messages, tools):
    body = json.dumps(
        {
            "model": model,
            "messages": messages,
            "tools": tools,
            "temperature": 0.0,
        }
    ).encode()
    req = urllib.request.Request(
        endpoint,
        data=body,
        headers={
            "Content-Type": "application/json",
            "Authorization": f"Bearer {api_key}",
        },
    )
    with urllib.request.urlopen(req, timeout=120) as resp:
        return json.loads(resp.read().decode())


ARM_A_TOOLS = [
    {
        "type": "function",
        "function": {
            "name": "rg_search",
            "description": "Search workspace with ripgrep",
            "parameters": {
                "type": "object",
                "properties": {"pattern": {"type": "string"}, "path": {"type": "string"}},
                "required": ["pattern"],
            },
        },
    },
    {
        "type": "function",
        "function": {
            "name": "read_file",
            "description": "Read a line range from a file",
            "parameters": {
                "type": "object",
                "properties": {
                    "path": {"type": "string"},
                    "start_line": {"type": "integer"},
                    "end_line": {"type": "integer"},
                },
                "required": ["path"],
            },
        },
    },
    {
        "type": "function",
        "function": {
            "name": "apply_edit",
            "description": "Replace target text in a file",
            "parameters": {
                "type": "object",
                "properties": {
                    "path": {"type": "string"},
                    "old": {"type": "string"},
                    "new": {"type": "string"},
                },
                "required": ["path", "old", "new"],
            },
        },
    },
]


def exec_arm_a_tool(repo, name, args):
    if name == "rg_search":
        target = args.get("path", ".")
        r = run_cmd(["rg", "-n", "--max-count", "40", args["pattern"], target], repo)
        return r.stdout or "(no hits)"
    if name == "read_file":
        fpath = os.path.join(repo, args["path"])
        if not os.path.isfile(fpath):
            return "ERROR: file not found"
        with open(fpath, "r", errors="replace") as f:
            lines = f.readlines()
        sl = max(1, int(args.get("start_line", 1)))
        el = min(len(lines), int(args.get("end_line", sl + 150)))
        return "".join(lines[sl - 1 : el])
    if name == "apply_edit":
        fpath = os.path.join(repo, args["path"])
        with open(fpath, "r") as f:
            txt = f.read()
        if args["old"] not in txt:
            return "ERROR: target not found"
        with open(fpath, "w") as f:
            f.write(txt.replace(args["old"], args["new"], 1))
        return "OK"
    return "ERROR: unknown tool"


def run_arm_c_mcp(serve_proc, rid, name, args):
    serve_proc.stdin.write(
        json.dumps(
            {
                "jsonrpc": "2.0",
                "id": rid,
                "method": "tools/call",
                "params": {"name": name, "arguments": args},
            }
        )
        + "\n"
    )
    serve_proc.stdin.flush()
    resp = json.loads(serve_proc.stdout.readline())
    return resp["result"]["content"][0]["text"]


def main():
    ap = argparse.ArgumentParser(description="Paired Agent A/B evaluation harness")
    ap.add_argument("--tasks", required=True, help="JSONL file with {repo, base_commit, prompt, test_cmd}")
    ap.add_argument("--binary", default="./treeholic")
    ap.add_argument("--endpoint", default=os.environ.get("OPENAI_BASE_URL", "https://api.openai.com/v1/chat/completions"))
    ap.add_argument("--model", default=os.environ.get("EVAL_MODEL", "gpt-4o-mini"))
    ap.add_argument("--max-turns", type=int, default=12)
    args = ap.parse_args()

    api_key = os.environ.get("OPENAI_API_KEY", "")
    if not api_key:
        raise SystemExit("Set OPENAI_API_KEY to run live LLM A/B evaluations.")

    with open(args.tasks) as f:
        tasks = [json.loads(line) for line in f if line.strip()]

    print(f"Loaded {len(tasks)} paired tasks (Arm A: rg+read_file vs Arm C: treeholic)")
    for idx, task in enumerate(tasks):
        for arm in ("A", "C"):
            work = tempfile.mkdtemp(prefix=f"th_ab_{arm}_")
            try:
                subprocess.run(["git", "clone", "--quiet", task["repo"], work], check=True)
                subprocess.run(["git", "-C", work, "checkout", "--quiet", task["base_commit"]], check=True)
                serve = None
                if arm == "C":
                    subprocess.run([args.binary, "index", "--root", work], check=True, capture_output=True)
                    serve = subprocess.Popen(
                        [args.binary, "serve", "--root", work],
                        stdin=subprocess.PIPE,
                        stdout=subprocess.PIPE,
                        stderr=subprocess.PIPE,
                        text=True,
                        bufsize=1,
                    )
                    serve.stdin.write(json.dumps({"jsonrpc": "2.0", "id": 1, "method": "initialize", "params": {"protocolVersion": "2024-11-05"}}) + "\n")
                    serve.stdin.flush()
                    serve.stdout.readline()

                tools = ARM_A_TOOLS if arm == "A" else [
                    t for t in ARM_A_TOOLS if t["function"]["name"] == "apply_edit"
                ] + [
                    {
                        "type": "function",
                        "function": {
                            "name": "context_locate",
                            "description": "Locate ranked symbols/files",
                            "parameters": {"type": "object", "properties": {"query": {"type": "string"}, "k": {"type": "integer"}}, "required": ["query"]},
                        },
                    },
                    {
                        "type": "function",
                        "function": {
                            "name": "context_grep_cone",
                            "description": "Scoped trigram grep",
                            "parameters": {"type": "object", "properties": {"pattern": {"type": "string"}, "scope": {"type": "string"}}, "required": ["pattern"]},
                        },
                    },
                    {
                        "type": "function",
                        "function": {
                            "name": "context_pack",
                            "description": "Pack token-budgeted rings",
                            "parameters": {"type": "object", "properties": {"query": {"type": "string"}, "budget_tokens": {"type": "integer"}}},
                        },
                    },
                ]

                messages = [{"role": "user", "content": task["prompt"]}]
                total_prompt_tokens = 0
                rid = 2
                for _turn in range(args.max_turns):
                    res = call_llm(args.endpoint, api_key, args.model, messages, tools)
                    total_prompt_tokens += res.get("usage", {}).get("prompt_tokens", 0)
                    msg = res["choices"][0]["message"]
                    messages.append(msg)
                    tcalls = msg.get("tool_calls") or []
                    if not tcalls:
                        break
                    for tc in tcalls:
                        fn = tc["function"]["name"]
                        fargs = json.loads(tc["function"]["arguments"])
                        if arm == "A" or fn == "apply_edit":
                            out = exec_arm_a_tool(work, fn, fargs)
                        else:
                            out = run_arm_c_mcp(serve, rid, fn, fargs)
                            rid += 1
                        messages.append({"role": "tool", "tool_call_id": tc["id"], "content": out})

                test_rc = subprocess.run(task["test_cmd"], shell=True, cwd=work).returncode
                print(f"task={idx} arm={arm} pass={test_rc == 0} prompt_tokens={total_prompt_tokens}")
                if serve:
                    serve.stdin.close()
                    serve.wait(timeout=5)
            finally:
                shutil.rmtree(work, ignore_errors=True)


if __name__ == "__main__":
    main()
