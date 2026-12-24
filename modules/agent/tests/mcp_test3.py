#!/usr/bin/env python3
"""v0.3 tests: revisions/conflicts, change receipts, brief mode, --agent-call CLI."""
import json, os, shutil, subprocess, sys, time, threading, signal

GODOT = os.path.abspath(sys.argv[1])
SRC = os.path.abspath(sys.argv[2])
OUT = sys.argv[3] if len(sys.argv) > 3 else "/tmp/agent_test3"
shutil.rmtree(OUT, ignore_errors=True)
os.makedirs(OUT)
PROJ = os.path.join(OUT, "proj")
shutil.copytree(SRC, PROJ, ignore=shutil.ignore_patterns(".godot"))
fails = []

def check(cond, what):
    print(("PASS " if cond else "FAIL ") + what, flush=True)
    if not cond:
        fails.append(what)

def read(path):
    return open(os.path.join(PROJ, path)).read()

# ---------------- MCP over stdio ----------------
p = subprocess.Popen([GODOT, "--headless", "--agent", "--path", PROJ], stdin=subprocess.PIPE, stdout=subprocess.PIPE,
                     stderr=open(os.path.join(OUT, "stderr.log"), "w"))
lines = []
threading.Thread(target=lambda: [lines.append(l) for l in p.stdout], daemon=True).start()
_id = 0
def rpc(method, params=None, timeout=300):
    global _id
    _id += 1
    msg = {"jsonrpc": "2.0", "id": _id, "method": method}
    if params is not None:
        msg["params"] = params
    p.stdin.write((json.dumps(msg) + "\n").encode()); p.stdin.flush()
    t0 = time.time()
    while time.time() - t0 < timeout:
        for i, l in enumerate(lines):
            r = json.loads(l)
            if r.get("id") == _id:
                lines.pop(i); return r
        time.sleep(0.02)
    raise TimeoutError(method)

def tool(name, args=None, show=True):
    r = rpc("tools/call", {"name": name, "arguments": args or {}})
    res = r.get("result", {})
    sc = res.get("structuredContent", r)
    txt = res.get("content", [{}])[0].get("text", "")
    if show:
        print(f"--- {name}: {json.dumps(sc, ensure_ascii=False)[:700]}", flush=True)
    return sc, txt

rpc("initialize", {"protocolVersion": "2025-06-18", "capabilities": {}, "clientInfo": {"name": "t", "version": "0"}}, timeout=600)
tl = rpc("tools/list")["result"]["tools"]
size = len(json.dumps(tl, separators=(",", ":")))
check(len(tl) == 21 and size < 11500, f"tools/list 21 tools, {size} bytes")
tool("fs_scan", show=False)

# ---- revisions on files
r, _ = tool("file_read", {"path": "res://player.gd"})
rev = r.get("revision")
check(rev and len(rev) == 12, "file_read returns revision")
orig = r["content"]
new = orig.replace("4.0", "5.0")
r, _ = tool("file_write", {"path": "res://player.gd", "content": new, "if_revision": rev})
check("error" not in r and r.get("revision") != rev and r.get("diff", {}).get("removed") == 1 and r["diff"].get("added") == 1, "file_write with fresh revision: ok + 1-line diff + new revision")
r2, _ = tool("file_write", {"path": "res://player.gd", "content": orig, "if_revision": rev})
check(r2.get("conflict") is True and "5.0" in read("player.gd"), "stale revision -> conflict, nothing written")
# a person edits the file on disk behind the agent's back
cur = r["revision"]
open(os.path.join(PROJ, "player.gd"), "a").write("\n# human edit\n")
r3, _ = tool("file_write", {"path": "res://player.gd", "content": orig, "if_revision": cur})
check(r3.get("conflict") is True and "# human edit" in read("player.gd"), "outside edit detected as conflict")
r4, _ = tool("file_write", {"path": "res://new_file.gd", "content": "extends Node\n"})
check(r4.get("created") is True, "new file reported as created")

# ---- change receipts (file mode)
r, _ = tool("scene_tree", {"scene": "res://main.tscn", "properties": False})
srev = r.get("revision")
check(bool(srev), "scene_tree has revision")
r, _ = tool("scene_edit", {"scene": "res://main.tscn", "if_revision": srev, "ops": [
    {"op": "add", "parent": ".", "type": "Node3D", "name": "Box", "props": {"position": [1, 2, 3]}},
    {"op": "set", "node": "Player", "props": {"speed": 7.5}},
    {"op": "set", "node": "Player", "props": {"speed": 7.5}},
    {"op": "rename", "node": "Enemy2", "name": "Enemy3"},
    {"op": "groups", "node": "Box", "add": ["crates"]},
    {"op": "connect", "from": "Player", "signal": "visibility_changed", "to": ".", "method": "_on_vis"},
]})
ch = r.get("changes", [])
ops = [c["op"] for c in ch]
check(ops == ["add", "set", "set", "rename", "groups", "connect"], f"changes recorded in order {ops}")
setc = [c for c in ch if c["op"] == "set"]
check(len(setc) == 2 and setc[0]["old"] != 7.5 and setc[0]["new"] == 7.5 and setc[1].get("unchanged") is True, "set shows old->new, repeat flagged unchanged")
check(ch[0].get("props", {}).get("position") in ("Vector3(1, 2, 3)",) and ch[3]["now"] == "Enemy3", "add shows converted props; rename shows new path")
check("warning" in ch[5], "connect to a missing method is warned about")
r2, _ = tool("scene_edit", {"scene": "res://main.tscn", "if_revision": srev, "ops": [{"op": "remove", "node": "Box"}]})
check(r2.get("conflict") is True and "Box" in read("main.tscn"), "scene_edit stale revision -> conflict")
r3, _ = tool("scene_edit", {"scene": "res://main.tscn", "ops": [{"op": "connect", "from": "Player", "signal": "visiblity_changed", "to": ".", "method": "x"}]})
check("did you mean visibility_changed" in r3.get("error", ""), "signal typo gets a suggestion")

# ---- live mode: a person edits in the editor
tool("editor_eval", {"code": "EditorInterface.open_scene_from_path('res://main.tscn')\nreturn true"}, show=False)
r, _ = tool("scene_tree", {"scene": "res://main.tscn", "properties": False})
lrev = r.get("revision", "")
check(lrev.startswith("e") and r.get("source") == "editor", f"open scene read live, revision {lrev}")
human = ("var ur = EditorInterface.get_editor_undo_redo()\nvar root = EditorInterface.get_edited_scene_root()\n"
         "var p = root.get_node('Player')\nur.create_action('human moves player')\nur.add_do_property(p, 'position', Vector3(5,0,0))\n"
         "ur.add_undo_property(p, 'position', p.position)\nur.commit_action()\nreturn true")
tool("editor_eval", {"code": human}, show=False)
r, _ = tool("scene_tree", {"scene": "res://main.tscn"})
check(r.get("revision") != lrev and r.get("source") == "editor (has unsaved changes)", "human edit bumps revision, unsaved shown")
player = [n for n in r.get("nodes", []) if n.get("path") in ("Player", "./Player")]
check(player and "5, 0, 0" in json.dumps(player), "scene_tree shows the person's unsaved change")
r2, _ = tool("scene_edit", {"scene": "res://main.tscn", "if_revision": lrev, "ops": [{"op": "set", "node": "Player", "props": {"speed": 1.0}}]})
check(r2.get("conflict") is True, "agent edit with pre-human revision -> conflict (person's work safe)")
r3, _ = tool("scene_edit", {"scene": "res://main.tscn", "if_revision": r["revision"], "save": False, "ops": [{"op": "set", "node": "Player", "props": {"speed": 1.0}}]})
check(r3.get("live") is True and r3["changes"][0]["new"] == 1, "live edit with current revision works, receipt has change")
r4, _ = tool("node_inspect", {"scene": "res://main.tscn", "node": "Player", "properties": ["speed", "position"]})
check("1" in json.dumps(r4) and "5, 0, 0" in json.dumps(r4), "node_inspect reads live values")
tool("editor_eval", {"code": "EditorInterface.save_scene()\nEditorInterface.close_scene()\nreturn true"}, show=False)

# ---- brief vs verbose
sc, txt = tool("run_game", {"frames": 10, "mode": "headless"}, show=False)
sc2, txt2 = tool("run_game", {"frames": 10, "mode": "headless", "brief": False}, show=False)
check("seconds" not in sc and "seconds" in sc2 and len(txt) < len(txt2), f"brief result smaller ({len(txt)} vs {len(txt2)} chars)")
check("\n" not in txt and ": " not in txt, "result text is compact JSON")
p.stdin.close(); p.wait(timeout=30)

# ---------------- CLI ----------------
def cli(*args, timeout=400, stdin=None):
    t = time.time()
    r = subprocess.run([GODOT, "--agent-call", *args], cwd=PROJ, capture_output=True, text=True, timeout=timeout, input=stdin)
    print(f"--- cli {args[:1]} ({time.time()-t:.1f}s) rc={r.returncode} out={r.stdout.strip()[:300]} err={r.stderr.strip()[-200:]}", flush=True)
    return r

def server_file():
    p_ = os.path.join(PROJ, ".godot/agent_server.json")
    return json.load(open(p_)) if os.path.exists(p_) else None

r = cli("list")
check(r.returncode == 0 and "scene_edit" in r.stdout and len(r.stdout.splitlines()) >= 20, "cli list")
r = cli("help", "game_step")
check(r.returncode == 0 and "until" in r.stdout, "cli help <tool>")
check(server_file() is None, "no server file before first call")
r = cli("project_info")
sf = server_file()
check(r.returncode == 0 and json.loads(r.stdout).get("project_name") is not None or "AgentTest" in r.stdout, "cli spawns daemon and answers")
check(sf and sf.get("mode") == "daemon", f"daemon announced {sf}")
t = time.time(); r = cli("file_read", '{"path":"res://player.gd","max_lines":2}'); dt = time.time() - t
check(r.returncode == 0 and "revision" in r.stdout and dt < 5, f"second call reuses daemon ({dt:.1f}s)")
r = cli("game_start", '{"mode":"headless"}')
check(r.returncode == 0 and '"session"' in r.stdout, "cli game_start")
r = cli("game_step", "-", stdin='{"frames":30,"inputs":[{"type":"action","action":"move_right","frames":30}],"evals":["get_node(\'Player\').position.x"]}')
check(r.returncode == 0 and '"frame":31' in r.stdout, "session state persists across cli calls (stdin args)")
r = cli("game_stop")
r = cli("scene_tree", '{"scene":"res://nope.tscn"}')
check(r.returncode == 1 and "error" in r.stdout, "tool error -> exit code 1")
r = cli("scene_tree", "{bad json")
check(r.returncode == 2, "bad args -> exit code 2")
r = subprocess.run([GODOT, "--agent-call", "project_info"], cwd="/tmp", capture_output=True, text=True, timeout=60)
check(r.returncode == 2 and "project.godot" in r.stderr, "outside a project -> clear error")
try:
    os.kill(sf["pid"], signal.SIGTERM)
except Exception:
    pass
time.sleep(3)

# attach to an editor that a person (here: a headless editor) already has open
ed = subprocess.Popen([GODOT, "--headless", "--editor", "--path", PROJ], stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
for _ in range(600):
    sf = server_file()
    if sf and sf.get("pid") == ed.pid:
        break
    time.sleep(0.2)
check(sf and sf.get("pid") == ed.pid and sf.get("mode") != "daemon", "a normally opened editor announces itself")
r = cli("editor_eval", '{"code":"return OS.get_process_id()"}')
check(r.returncode == 0 and str(ed.pid) in r.stdout, "cli attaches to the open editor instead of starting a daemon")
ed.terminate(); ed.wait(timeout=30)
time.sleep(1)
r = cli("project_info")
sf = server_file()
check(r.returncode == 0 and sf and sf.get("mode") == "daemon" and sf.get("pid") != ed.pid, "after the editor closes, a stale announcement is ignored and a daemon takes over")
try:
    os.kill(sf["pid"], signal.SIGTERM)
except Exception:
    pass

print("\nFAILED:" if fails else "\nALL PASSED", fails)
