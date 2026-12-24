#!/usr/bin/env python3
"""v0.4 tests: scene_preview (multi-view, no scripts) and project_query."""
import json, os, shutil, struct, subprocess, sys, time, threading

GODOT, SRC = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
OUT = sys.argv[3] if len(sys.argv) > 3 else "/tmp/agent_test4"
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
    if show:
        print(f"--- {name}: {json.dumps(sc, ensure_ascii=False)[:600]}", flush=True)
    return sc, res.get("content", [])

def png_size(path):
    with open(path, "rb") as f:
        head = f.read(24)
    return struct.unpack(">II", head[16:24])

rpc("initialize", {"protocolVersion": "2025-06-18", "capabilities": {}, "clientInfo": {"name": "t", "version": "0"}}, timeout=600)
tl = rpc("tools/list")["result"]["tools"]
names = [t["name"] for t in tl]
check(len(tl) == 21 and "scene_preview" in names and "project_query" in names, "21 tools incl. scene_preview, project_query")

# a script that must NOT run in a preview
tool("file_write", {"path": "res://noisy.gd", "content": "extends Node3D\n\nfunc _ready():\n\tprint(\"SCRIPT_RAN\")\n\tposition = Vector3(100, 100, 100)\n"}, show=False)
tool("fs_scan", show=False)

# ---------------- scene_preview ----------------
r, content = tool("scene_preview", {"scene": "res://main.tscn"})
imgs = [c for c in content if c.get("type") == "image"]
check("error" not in r and len(r.get("views", [])) == 4 and len(imgs) == 1, "default preview: 4 views in one inline image")
check(r.get("scripts_removed", 0) >= 2 and r.get("bounds") and r.get("meshes") == 3, f"scripts removed, bounds and mesh count {r.get('meshes')}")
r, _ = tool("scene_preview", {"scene": "res://main.tscn", "images": "path"})
path = r.get("image", {}).get("path", "")
check(path and os.path.exists(path) and png_size(path) == (1282, 722), f"contact sheet is 2x2 of 640x360 {png_size(path) if path and os.path.exists(path) else ''}")
check(os.path.getsize(path) > 8000, f"sheet has content ({os.path.getsize(path) if path else 0} bytes)")
shutil.copy(path, os.path.join(OUT, "preview_main.png"))
r, _ = tool("scene_preview", {"scene": "res://main.tscn", "views": ["top"], "draw": "wireframe", "size": [400, 300], "images": "path"})
check(r.get("image") and png_size(r["image"]["path"]) == (400, 300) and r["views"][0]["name"] == "top", "single wireframe view at custom size")
shutil.copy(r["image"]["path"], os.path.join(OUT, "preview_wire.png"))
r, _ = tool("scene_preview", {"scene": "res://main.tscn", "views": [{"name": "close", "position": [0, 3, 6], "look_at": [0, 0, 0]}], "images": "path"})
check(r.get("views", [{}])[0].get("camera") == [0, 3, 6], "custom camera position honoured")
r, _ = tool("scene_preview", {"scene": "res://main.tscn", "focus": "Enemy", "views": ["front"], "images": "path"})
check("error" not in r and r["bounds"]["center"][0] == -2, f"focus frames one node {r.get('bounds')}")
r, _ = tool("scene_preview", {"scene": "res://main.tscn", "views": ["sideways"]})
check("unknown view" in r.get("error", ""), "bad view name reported")
r, _ = tool("scene_preview", {"scene": "res://nope.tscn"})
check("not found" in r.get("error", ""), "missing scene reported")

# scripts do not run by default, do run when asked
tool("scene_create", {"path": "res://noisy.tscn", "root_type": "Node3D", "script": "res://noisy.gd"}, show=False)
tool("scene_edit", {"scene": "res://noisy.tscn", "ops": [{"op": "add", "parent": ".", "type": "MeshInstance3D", "name": "M", "props": {"mesh": "BoxMesh()"}}]}, show=False)
r, _ = tool("scene_preview", {"scene": "res://noisy.tscn", "views": ["front"], "images": "path", "brief": False})
check("SCRIPT_RAN" not in json.dumps(r) and r["bounds"]["center"] == [0, 0, 0], "scripts stripped: _ready did not run")
r, _ = tool("scene_preview", {"scene": "res://noisy.tscn", "views": ["front"], "images": "path", "scripts": True, "brief": False})
check("SCRIPT_RAN" in json.dumps(r), "scripts:true runs them")
check("light" in r, "default light added for a scene without lights")

# 2D
tool("scene_create", {"path": "res://ui.tscn", "root_type": "Node2D"}, show=False)
tool("scene_edit", {"scene": "res://ui.tscn", "ops": [
    {"op": "add", "parent": ".", "type": "ColorRect", "name": "A", "props": {"position": [100, 50], "size": [300, 200], "color": "#ff4040"}},
    {"op": "add", "parent": ".", "type": "ColorRect", "name": "B", "props": {"position": [500, 300], "size": [100, 100], "color": "#40ff40"}}]}, show=False)
r, _ = tool("scene_preview", {"scene": "res://ui.tscn", "images": "path"})
check("error" not in r and r["views"][0]["name"] == "2d" and r["bounds"]["size"] == [500, 350], f"2D preview fits bounds {r.get('bounds')}")
if r.get("image"):
    shutil.copy(r["image"]["path"], os.path.join(OUT, "preview_2d.png"))

# ---------------- project_query ----------------
tool("scene_create", {"path": "res://level2.tscn", "root_type": "Node3D"}, show=False)
tool("scene_edit", {"scene": "res://level2.tscn", "ops": [
    {"op": "add", "parent": ".", "type": "MeshInstance3D", "name": "Rock", "props": {"mesh": "SphereMesh()"}},
    {"op": "add", "parent": ".", "scene": "res://main.tscn", "name": "World"},
    {"op": "add", "parent": ".", "type": "Node3D", "name": "EnemyBoss"},
    {"op": "script", "node": "EnemyBoss", "path": "res://enemy.gd"},
    {"op": "set", "node": "EnemyBoss", "props": {"hp": 500}},
    {"op": "groups", "node": "EnemyBoss", "add": ["enemies"]},
    {"op": "connect", "from": "Rock", "signal": "visibility_changed", "to": ".", "method": "_on_rock"}]}, show=False)

r, _ = tool("project_query", {"type": "MeshInstance3D"})
scenes = sorted({m["scene"] for m in r.get("matches", [])})
check(r.get("count") == 5 and "res://level2.tscn" in scenes and "res://main.tscn" in scenes, f"type across scenes: {r.get('count')} in {scenes}")
r, _ = tool("project_query", {"type": "GeometryInstance3D", "scenes": "res://main.tscn"})
check(r.get("count") == 3, "parent class matches subclasses; scope glob works")
r, _ = tool("project_query", {"group": "enemies"})
check(r.get("count") == 2 and {m["node"] for m in r["matches"]} == {"Enemy", "EnemyBoss"}, "group query")
r, _ = tool("project_query", {"name": "Enemy*", "script": "res://enemy.gd"})
check(r.get("count") == 2, "name glob + script")
r, _ = tool("project_query", {"property": "hp", "value": "500"})
check(r.get("count") == 1 and r["matches"][0]["value"] == 500, "property value query")
r, _ = tool("project_query", {"property": "hp"})
check(r.get("count") == 2, "property query lists stored values")
r, _ = tool("project_query", {"instance": "res://main.tscn"})
check(r.get("count") == 1 and r["matches"][0]["node"] == "World" and r["matches"][0]["type"] == "Node3D", "instance query, instanced type resolved")
r, _ = tool("project_query", {"find": "connections", "signal": "visibility_changed"})
check(r.get("count") == 1 and r["matches"][0]["method"] == "_on_rock", "connection query")
r, _ = tool("project_query", {"find": "uses", "path": "res://enemy.gd"})
files = {m["file"] for m in r.get("matches", [])}
check({"res://main.tscn", "res://level2.tscn"} <= files, f"uses: {files}")
r, _ = tool("project_query", {"find": "uses", "path": "res://main.tscn"})
check({m["file"] for m in r.get("matches", [])} == {"res://level2.tscn"}, "uses finds instancing scene")
r, _ = tool("project_query", {"find": "text", "pattern": "SCRIPT_RAN"})
check(r.get("count") == 1 and r["matches"][0]["file"] == "res://noisy.gd" and r["matches"][0]["line"] == 4, "text search with line")
r, _ = tool("project_query", {"find": "text", "pattern": r"func _\w+\(", "regex": True, "extensions": ["gd"]})
check(r.get("count", 0) >= 3, f"regex search ({r.get('count')})")
r, _ = tool("project_query", {"type": "Node", "max": 2})
check(len(r.get("matches", [])) == 2 and r.get("truncated") is True and r.get("count", 0) > 10, "max + truncated + total count")
r, _ = tool("project_query", {})
check("filter" in r.get("error", ""), "no filter -> helpful error")

# live: a person adds a node in the open editor, unsaved
tool("editor_eval", {"code": "EditorInterface.open_scene_from_path('res://level2.tscn')\nreturn true"}, show=False)
tool("editor_eval", {"code": "var root = EditorInterface.get_edited_scene_root()\nvar n = Node3D.new()\nn.name = 'Unsaved'\nroot.add_child(n)\nn.owner = root\nn.add_to_group('enemies', true)\nreturn true"}, show=False)
r, _ = tool("project_query", {"group": "enemies"})
check(r.get("count") == 3 and "Unsaved" in {m["node"] for m in r["matches"]}, "query sees unsaved editor changes")

p.stdin.close(); p.wait(timeout=60)
print("\nFAILED:" if fails else "\nALL PASSED", fails)
