#!/usr/bin/env python3
"""Tests for v0.2: interactive game sessions, undo (file + live editor)."""
import base64, json, os, shutil, subprocess, sys, time, threading

GODOT = os.path.abspath(sys.argv[1])
SRC = os.path.abspath(sys.argv[2])
OUT = sys.argv[3] if len(sys.argv) > 3 else "/tmp/agent_test2"
shutil.rmtree(OUT, ignore_errors=True)
os.makedirs(OUT)
PROJ = os.path.join(OUT, "proj")
shutil.copytree(SRC, PROJ, ignore=shutil.ignore_patterns(".godot"))

p = subprocess.Popen([GODOT, "--headless", "--agent", "--path", PROJ],
                     stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=open(os.path.join(OUT, "stderr.log"), "w"))
lines = []
threading.Thread(target=lambda: [lines.append(l) for l in p.stdout], daemon=True).start()
_id = 0
fails = []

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
    t = time.time()
    r = rpc("tools/call", {"name": name, "arguments": args or {}})
    res = r.get("result", {})
    sc = res.get("structuredContent", r)
    imgs = [c for c in res.get("content", []) if c.get("type") == "image"]
    if show:
        print(f"--- {name} ({time.time()-t:.2f}s) isError={res.get('isError')} images={len(imgs)}\n{json.dumps(sc, ensure_ascii=False)[:1200]}")
    return sc, imgs

def check(cond, what):
    print(("PASS " if cond else "FAIL ") + what)
    if not cond:
        fails.append(what)

def read(path):
    return open(os.path.join(PROJ, path)).read()

rpc("initialize", {"protocolVersion": "2025-06-18", "capabilities": {}, "clientInfo": {"name": "t", "version": "0"}}, timeout=600)
tl = rpc("tools/list")["result"]["tools"]
check(len(tl) == 21, f"21 tools ({len(tl)})")
tool("fs_scan", show=False)

# ---- file undo
orig = read("player.gd")
tool("file_write", {"path": "res://player.gd", "content": orig.replace("4.0", "5.0")})
tool("file_write", {"path": "res://player.gd", "content": orig.replace("4.0", "6.0")})
tool("undo", {"path": "res://player.gd"})
check("5.0" in read("player.gd"), "file undo 1 step")
tool("undo", {"path": "res://player.gd"})
check(read("player.gd") == orig, "file undo 2 steps -> original")
tool("undo", {"path": "res://player.gd", "redo": True})
check("5.0" in read("player.gd"), "file redo")
tool("file_write", {"path": "res://player.gd", "content": orig})
tool("file_write", {"path": "res://tmp_new.gd", "content": "extends Node\n"})
tool("undo", {"path": "res://tmp_new.gd"})
check(not os.path.exists(os.path.join(PROJ, "tmp_new.gd")), "undo of a new file deletes it")

# ---- scene undo, file mode
before = read("main.tscn")
tool("scene_edit", {"scene": "res://main.tscn", "ops": [{"op": "add", "parent": ".", "type": "Node3D", "name": "FileModeNode"}]})
check("FileModeNode" in read("main.tscn"), "scene_edit file mode adds")
tool("undo", {"path": "res://main.tscn"})
check(read("main.tscn") == before, "scene undo file mode restores bytes")

# ---- live editor mode
sc, _ = tool("editor_eval", {"code": "EditorInterface.open_scene_from_path('res://main.tscn')\nreturn EditorInterface.get_open_scenes()"})
sc, _ = tool("scene_edit", {"scene": "res://main.tscn", "label": "AI adds a crate", "ops": [
    {"op": "add", "parent": ".", "type": "Node3D", "name": "Crate", "props": {"position": [1, 2, 3]}},
    {"op": "add", "parent": "Crate", "type": "MeshInstance3D", "name": "Mesh", "props": {"mesh": "BoxMesh()"}},
    {"op": "set", "node": "Player", "props": {"speed": 9.0}},
    {"op": "rename", "node": "Enemy2", "name": "Enemy2b"},
    {"op": "remove", "node": "Enemy/Body2"},
    {"op": "groups", "node": "Crate", "add": ["props"]},
]})
check(sc.get("live") is True and "Crate" in read("main.tscn"), "live scene_edit applied + saved")
q = "var r = EditorInterface.get_edited_scene_root()\nreturn [r.has_node('Crate'), r.get_node('Player').speed, r.has_node('Enemy2b'), r.has_node('Enemy/Body2'), r.get_node('Crate/Mesh').owner == r if r.has_node('Crate/Mesh') else null]"
sc, _ = tool("editor_eval", {"code": q})
check(sc.get("value") == [True, 9.0, True, False, True], "live tree state after edit")
sc, _ = tool("undo", {"path": "res://main.tscn"})
sc2, _ = tool("editor_eval", {"code": q})
check(sc2.get("value") == [False, 4.0, False, True, None], "live undo reverts all 6 ops as one step")
check("Crate" not in read("main.tscn") and "Body2" in read("main.tscn"), "live undo saved to disk")
tool("undo", {"path": "res://main.tscn", "redo": True})
sc3, _ = tool("editor_eval", {"code": q})
check(sc3.get("value") == [True, 9.0, True, False, True], "live redo")
sc, _ = tool("scene_edit", {"scene": "res://main.tscn", "ops": [{"op": "add", "parent": ".", "type": "Node3D", "name": "X"}, {"op": "set", "node": "Nope", "props": {"a": 1}}]})
sc4, _ = tool("editor_eval", {"code": "return EditorInterface.get_edited_scene_root().has_node('X')"})
check("error" in sc and sc4.get("value") is False, "failing live batch changes nothing")
tool("undo", {"path": "res://main.tscn"})  # back to original for the game tests
tool("editor_eval", {"code": "EditorInterface.close_scene()\nreturn true"}, show=False)

# ---- run_game frame semantics: 60 frames at 60 fps = 1 s, speed 4 -> x ~ 4
sc, _ = tool("run_game", {"frames": 60, "mode": "headless", "inputs": [{"frame": 1, "type": "action", "action": "move_right", "frames": 1000}],
                          "evals": [{"frame": 60, "expr": "get_node('Player').global_position.x"}]})
x60 = sc["evals"][0].get("value")
check(x60 is not None and 3.7 < x60 < 4.1, f"run_game 60 frames = 1 s (x={x60})")

# ---- interactive session
for mode in ["headless", "offscreen"]:
    sc, imgs = tool("game_start", {"mode": mode, "size": [640, 360]})
    sid = sc.get("session")
    check(sid and sc.get("frame") == 1, f"[{mode}] game_start paused at frame 1")
    if mode == "offscreen":
        check(len(imgs) == 1, "[offscreen] start screenshot")
    sc, _ = tool("game_step", {"frames": 0, "evals": ["get_node('Player').global_position.x"]})
    check(sc.get("frame") == 1, f"[{mode}] frames:0 does not advance")
    time.sleep(1.0)
    sc, _ = tool("game_step", {"frames": 0, "evals": ["Engine.get_process_frames()"]})
    check(sc.get("frame") == 1, f"[{mode}] still frame 1 after 1 s wall time (paused)")
    sc, imgs = tool("game_step", {"frames": 30, "inputs": [{"type": "action", "action": "move_right", "frames": 30}],
                                  "evals": ["get_node('Player').global_position.x"], "screenshot": mode == "offscreen"})
    x31 = sc["evals"][0]["value"]
    check(sc.get("frame") == 31 and 1.7 < x31 < 2.1, f"[{mode}] 30 frames held right -> x={x31}")
    if mode == "offscreen":
        check(len(imgs) == 1, "[offscreen] step screenshot")
        open(os.path.join(OUT, "session_f31.png"), "wb").write(base64.b64decode(imgs[0]["data"]))
    sc, _ = tool("game_step", {"frames": 10, "evals": ["get_node('Player').global_position.x"]})
    check(abs(sc["evals"][0]["value"] - x31) < 1e-3 and abs(x31 - 2.0) < 0.01, f"[{mode}] released after hold: no more movement")
    sc, _ = tool("game_step", {"inputs": [{"type": "action", "action": "move_right", "frames": 1000}],
                               "until": "get_node('Player').global_position.x > 3.0", "evals": ["get_node('Player').global_position.x"]})
    check(sc.get("stopped_by") == "until" and 3.0 < sc["evals"][0]["value"] < 3.2, f"[{mode}] until stops at x>3 (frame {sc.get('frame')})")
    sc, _ = tool("game_step", {"frames": 0, "evals": ["get_node('Player').set('position', Vector3(0, 0, 0))", "get_node('Player').position"]})
    check(sc["evals"][1]["value"] in ("Vector3(0, 0, 0)",) or "0, 0, 0" in str(sc["evals"][1]["value"]), f"[{mode}] eval can change state")
    sc, _ = tool("game_step", {"frames": 5, "evals": ["foo_bar()"], "snapshot": True, "snapshot_depth": 1})
    check("error" in sc["evals"][0] and "snapshot" in sc, f"[{mode}] eval error reported, snapshot returned")
    sc, _ = tool("game_stop", {})
    check(sc.get("stopped") is True, f"[{mode}] game_stop")
    sc, _ = tool("game_step", {"frames": 1})
    check("error" in sc, f"[{mode}] step after stop -> error")

# crashy script: game quits during a step
tool("file_write", {"path": "res://quitter.gd", "content": "extends Node\nvar n := 0\nfunc _process(_d):\n\tn += 1\n\tif n == 20:\n\t\tget_tree().quit()\n"})
tool("scene_create", {"path": "res://quit.tscn", "root_type": "Node", "script": "res://quitter.gd"})
tool("game_start", {"scene": "res://quit.tscn", "mode": "headless"})
sc, _ = tool("game_step", {"frames": 100})
check("error" in sc and sc.get("session_closed"), "game that quits mid-step is reported")

p.stdin.close()
p.wait(timeout=30)
print("\nFAILED:" if fails else "\nALL PASSED", fails)
