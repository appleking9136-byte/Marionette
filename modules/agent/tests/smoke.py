#!/usr/bin/env python3
"""Cross-platform smoke test (Linux, Windows): MCP over stdio, the main tools,
undo, a headless game run, the AI activity log, and the --agent-call CLI.
usage: smoke.py <editor binary> <test project dir> [out dir]"""
import json, os, shutil, subprocess, sys, tempfile, threading, time

GODOT, SRC = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
OUT = sys.argv[3] if len(sys.argv) > 3 else os.path.join(tempfile.gettempdir(), "marionette_smoke")
shutil.rmtree(OUT, ignore_errors=True)
os.makedirs(OUT)
PROJ = os.path.join(OUT, "proj")
shutil.copytree(SRC, PROJ, ignore=shutil.ignore_patterns(".godot"))
fails = []


def check(cond, what):
    print(("PASS " if cond else "FAIL ") + what, flush=True)
    if not cond:
        fails.append(what)


p = subprocess.Popen([GODOT, "--headless", "--agent", "--path", PROJ], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                     stderr=open(os.path.join(OUT, "stderr.log"), "w"))
lines = []
threading.Thread(target=lambda: [lines.append(l) for l in p.stdout], daemon=True).start()
_id = 0


def rpc(method, params=None, timeout=600):
    global _id
    _id += 1
    msg = {"jsonrpc": "2.0", "id": _id, "method": method}
    if params is not None:
        msg["params"] = params
    p.stdin.write((json.dumps(msg) + "\n").encode())
    p.stdin.flush()
    t0 = time.time()
    while time.time() - t0 < timeout:
        for i, l in enumerate(lines):
            try:
                r = json.loads(l)
            except ValueError:
                fails.append("non-JSON line on stdout: " + l[:120].decode(errors="replace"))
                lines.pop(i)
                break
            if r.get("id") == _id:
                lines.pop(i)
                return r
        if p.poll() is not None:
            raise RuntimeError("editor exited, code %s" % p.returncode)
        time.sleep(0.02)
    raise TimeoutError(method)


def tool(name, args=None):
    r = rpc("tools/call", {"name": name, "arguments": args or {}})
    sc = r.get("result", {}).get("structuredContent", r)
    print(f"--- {name}: {json.dumps(sc, ensure_ascii=False)[:300]}", flush=True)
    return sc


r = rpc("initialize", {"protocolVersion": "2025-06-18", "capabilities": {}, "clientInfo": {"name": "smoke", "version": "0"}})
check(r.get("result", {}).get("serverInfo", {}).get("name") == "godot-agent", "initialize")
tl = rpc("tools/list")["result"]["tools"]
check(len(tl) == 21, f"21 tools ({len(tl)})")
info = tool("project_info")
check(info.get("engine", "").startswith("4.8"), "project_info")

t = tool("scene_tree", {"scene": "res://main.tscn"})
rev = t.get("revision")
check(any(n["path"].endswith("Player") for n in t.get("nodes", [])), "scene_tree")
e = tool("scene_edit", {"scene": "res://main.tscn", "if_revision": rev, "ops": [
    {"op": "add", "parent": ".", "type": "Node3D", "name": "Smoke", "props": {"position": [1, 2, 3]}},
    {"op": "set", "node": "Smoke", "props": {"editor_description": "added by the smoke test"}}]})
check(not e.get("error") and len(e.get("changes", [])) >= 2, "scene_edit with receipts")
stale = tool("scene_edit", {"scene": "res://main.tscn", "if_revision": rev, "ops": [{"op": "remove", "node": "Smoke"}]})
check(stale.get("conflict") is True, "stale revision is refused")
t = tool("scene_tree", {"scene": "res://main.tscn", "properties": False})
smoke = [n for n in t.get("nodes", []) if n["path"].endswith("Smoke")]
check(smoke and smoke[0].get("note") == "added by the smoke test", "design note shown")
q = tool("project_query", {"type": "Node3D", "name": "Smok*"})
check(q.get("count") == 1, "project_query")
u = tool("undo", {"path": "res://main.tscn"})
check(not u.get("error"), "undo")
t = tool("scene_tree", {"scene": "res://main.tscn", "properties": False})
check(not any(n["path"].endswith("Smoke") for n in t.get("nodes", [])), "undo removed the node")

w = tool("file_write", {"path": "res://bad.gd", "content": "extends Node\nfunc _ready():\n\tvar x: int = \"no\"\n"})
check(bool(w.get("errors")), "file_write reports GDScript errors")
c = tool("script_check", {"path": "res://player.gd"})
check(c.get("ok") is True, "script_check")
a = tool("api", {"class": "CharacterBody3D", "member": "move_and_slide"})
check("move_and_slide" in json.dumps(a), "api")

g = tool("run_game", {"scene": "res://main.tscn", "mode": "headless", "frames": 30})
check(not g.get("error") and g.get("frames", 30) >= 30, "run_game headless")
s = tool("game_start", {"scene": "res://main.tscn", "mode": "headless"})
sid = s.get("session")
st = tool("game_step", {"session": sid, "frames": 10, "evals": ["get_tree().get_frame()"]})
check(not st.get("error"), "game_step")
tool("game_stop", {"session": sid})

act = tool("logs", {"source": "activity"}).get("activity", [])
check(any(x["tool"] == "scene_edit" for x in act), "activity log")

p.stdin.close()
try:
    p.wait(timeout=120)
except subprocess.TimeoutExpired:
    p.kill()

# command line client (starts a background editor, then talks to it)
cli = GODOT
if os.name == "nt" and not GODOT.endswith(".console.exe"):
    cli = GODOT[:-4] + ".console.exe"
r = subprocess.run([cli, "--agent-call", "project_info", "{}"], cwd=PROJ, capture_output=True, text=True, timeout=600)
ok = r.returncode == 0
try:
    ok = ok and json.loads(r.stdout).get("engine", "").startswith("4.8")
except ValueError:
    ok = False
check(ok, f"--agent-call (exit {r.returncode}) {r.stderr[-300:]}")
r = subprocess.run([cli, "--agent-call", "scene_tree", json.dumps({"scene": "res://main.tscn", "properties": False})],
                   cwd=PROJ, capture_output=True, text=True, timeout=300)
check(r.returncode == 0 and "Player" in r.stdout, "--agent-call reuses the background editor")
subprocess.run([cli, "--agent-call", "editor_eval", json.dumps({"code": "EditorInterface.get_base_control().get_tree().quit()\nreturn 1"})],
               cwd=PROJ, capture_output=True, timeout=120)

print("\nFAILED: %s" % fails if fails else "\nALL PASSED")
sys.exit(1 if fails else 0)
