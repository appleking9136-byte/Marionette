#!/usr/bin/env python3
"""v0.5 tests: design notes, activity log + AI dock undo, project tools,
and compatibility of the edited project with official Godot 4.8."""
import json, os, shutil, subprocess, sys, time, threading

GODOT, SRC = os.path.abspath(sys.argv[1]), os.path.abspath(sys.argv[2])
OUT = sys.argv[3] if len(sys.argv) > 3 else "/tmp/agent_test5"
OFFICIAL = os.path.abspath(sys.argv[4]) if len(sys.argv) > 4 else ""
shutil.rmtree(OUT, ignore_errors=True)
os.makedirs(OUT)
PROJ = os.path.join(OUT, "proj")
shutil.copytree(SRC, PROJ, ignore=shutil.ignore_patterns(".godot"))
fails = []

def check(cond, what):
    print(("PASS " if cond else "FAIL ") + what, flush=True)
    if not cond:
        fails.append(what)

# a project tool, present before the editor starts
os.makedirs(os.path.join(PROJ, "agent_tools"))
open(os.path.join(PROJ, "agent_tools", "count_nodes.gd"), "w").write('''@tool
extends RefCounted

const DESCRIPTION = "Count nodes of a type in a scene."
const PARAMS = {"scene": {"type": "string"}, "type": {"type": "string", "default": "Node"}}
const REQUIRED = ["scene"]

func run(args: Dictionary):
	var root = load(args.scene).instantiate()
	var n = 0
	for c in root.find_children("*", args.get("type", "Node"), true, false):
		n += 1
	root.free()
	print("counted ", n)
	return {"count": n}
''')
open(os.path.join(PROJ, "agent_tools", "broken.gd"), "w").write("@tool\nextends RefCounted\nfunc run(args):\n\treturn undefined_thing\n")
open(os.path.join(PROJ, "agent_tools", "not_tool.gd"), "w").write("extends RefCounted\nfunc run(args):\n\treturn 1\n")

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
    sc = r.get("result", {}).get("structuredContent", r)
    if show:
        print(f"--- {name}: {json.dumps(sc, ensure_ascii=False)[:500]}", flush=True)
    return sc

def ev(code):
    return tool("editor_eval", {"code": code}, show=False).get("value")

rpc("initialize", {"protocolVersion": "2025-06-18", "capabilities": {}, "clientInfo": {"name": "t", "version": "0"}}, timeout=600)
tl = rpc("tools/list")["result"]["tools"]
names = [t["name"] for t in tl]
check(len(tl) == 22 and "project_count_nodes" in names, f"project tool listed ({len(tl)} tools)")
pt = [t for t in tl if t["name"] == "project_count_nodes"][0]
check(pt["inputSchema"]["required"] == ["scene"] and "Count nodes" in pt["description"], "project tool schema from constants")
check("project_broken" not in names and "project_not_tool" not in names, "broken and non-@tool scripts are not listed")
info = tool("project_info")
errs = " ".join(info.get("project_tool_errors", []))
check(info.get("project_tools") == ["project_count_nodes"] and "broken.gd" in errs and "@tool" in errs, "project_info reports tool errors")
r = tool("project_count_nodes", {"scene": "res://main.tscn", "type": "MeshInstance3D"})
check(r.get("value") == {"count": 3} and r.get("prints") == ["counted 3"], "project tool runs in the editor")
r = tool("project_broken", {})
check("does not compile" in r.get("error", ""), "calling a broken project tool explains why")
# edit a tool while the editor runs; the new version is used and listed
open(os.path.join(PROJ, "agent_tools", "count_nodes.gd"), "a").write("\nfunc _unused():\n\tpass\n")
open(os.path.join(PROJ, "agent_tools", "hello.gd"), "w").write('@tool\nextends RefCounted\nconst DESCRIPTION = "Say hi."\nconst PARAMS = {}\nfunc run(args):\n\treturn "hi"\n')
tl = rpc("tools/list")["result"]["tools"]
check("project_hello" in [t["name"] for t in tl], "new project tool picked up without restart")
check(tool("project_hello").get("value") == "hi", "new project tool runs")

# ---- design notes ----
tool("scene_edit", {"scene": "res://main.tscn", "ops": [{"op": "set", "node": "Enemy", "props": {"editor_description": "Patrols between A and B; hp tuned for 3 hits"}}]}, show=False)
t = tool("scene_tree", {"scene": "res://main.tscn", "properties": False})
enemy = [n for n in t.get("nodes", []) if n["path"] in ("Enemy", "./Enemy")]
check(enemy and enemy[0].get("note", "").startswith("Patrols"), "scene_tree shows the note even without properties")
r = tool("project_query", {"note": "patrol"})
check(r.get("count") == 1 and r["matches"][0]["node"] == "Enemy" and "note" in r["matches"][0], "query by note")

# ---- activity + dock ----
a = tool("logs", {"source": "activity"})
acts = a.get("activity", [])
check(acts and acts[0]["tool"] == "scene_edit" and acts[0].get("undo_path") == "res://main.tscn", "activity lists the newest change first")
check(all(x["mutating"] for x in acts), "reads hidden by default")
a2 = tool("logs", {"source": "activity", "reads": True})
check(any(x["tool"] == "scene_tree" for x in a2.get("activity", [])), "reads shown on request")
dock = "EditorInterface.get_base_control().find_child('AgentActivity', true, false)"
check(ev(f"return {dock} != null") is True, "AI dock exists in the editor")
check((ev(f"return {dock}.get_entry_count()") or 0) >= 2, "dock lists the AI's changes")

tool("file_write", {"path": "res://notes.txt", "content": "v1\n"}, show=False)
tool("file_write", {"path": "res://notes.txt", "content": "v2\n"}, show=False)
r = ev(f"return {dock}.undo_last()")
check(r == "ok" and open(os.path.join(PROJ, "notes.txt")).read() == "v1\n", f"dock undo reverts the last AI file write ({r!r})")
acts = tool("logs", {"source": "activity", "limit": 5}).get("activity", [])
check(any(x.get("undone") for x in acts if x["tool"] == "file_write"), "undone entry is marked")

# live scene: an AI edit, then a person's edit -> dock refuses; after the person's step is gone it works
ev("EditorInterface.open_scene_from_path('res://main.tscn')\nreturn true")
tool("scene_edit", {"scene": "res://main.tscn", "ops": [{"op": "add", "parent": ".", "type": "Node3D", "name": "AIAdded"}], "label": "add marker"}, show=False)
ev("var ur = EditorInterface.get_editor_undo_redo()\nvar root = EditorInterface.get_edited_scene_root()\nur.create_action('Human tweak')\nur.add_do_property(root.get_node('Enemy2'), 'position', Vector3(5,0,0))\nur.add_undo_property(root.get_node('Enemy2'), 'position', root.get_node('Enemy2').position)\nur.commit_action()\nreturn true")
r = ev(f"return {dock}.undo_last()")
check("not the AI's" in (r or ""), f"dock will not undo the person's step ({r!r})")
check(ev("return EditorInterface.get_edited_scene_root().get_node('Enemy2').position.x") == 5, "person's edit untouched")
ev("var ur = EditorInterface.get_editor_undo_redo()\nvar h = ur.get_object_history_id(EditorInterface.get_edited_scene_root())\nur.get_history_undo_redo(h).undo()\nreturn true")  # the person undoes their own step
r = ev(f"return {dock}.undo_last()")
check(r == "ok" and ev("return EditorInterface.get_edited_scene_root().has_node('AIAdded')") is False, f"then it undoes the AI's step ({r!r})")

# activity file for replay
path = os.path.join(PROJ, ".godot", "agent", "activity.jsonl")
rows = [json.loads(l) for l in open(path)] if os.path.exists(path) else []
check(len(rows) >= 6 and any(r["tool"] == "editor_eval" and "code" in r.get("args", {}) for r in rows), f"activity.jsonl keeps changes and eval code ({len(rows)} rows)")
check(not any(r["tool"] == "scene_tree" for r in rows), "reads not written to the file")

tool("file_write", {"path": "res://level.tscn", "content": open(os.path.join(PROJ, "main.tscn")).read()}, show=False)
p.stdin.close(); p.wait(timeout=60)

# ---- compatibility with official Godot 4.8 ----
if OFFICIAL:
    def off(*args, timeout=600):
        return subprocess.run([OFFICIAL, "--headless", "--path", PROJ, *args], capture_output=True, text=True, timeout=timeout)
    r = off("--import")
    bad = [l for l in (r.stdout + r.stderr).splitlines() if "ERROR" in l]
    check(r.returncode == 0 and not bad, f"official 4.8 imports the edited project cleanly, right after the fork ran {bad[:3]}")
    for scene in ["res://main.tscn", "res://level.tscn"]:
        r = off(scene, "--quit-after", "30")
        bad = [l for l in (r.stdout + r.stderr).splitlines() if "ERROR" in l]
        check(r.returncode == 0 and not bad, f"official 4.8 runs {scene} {bad[:3]}")
    r = off("--script", "res://agent_tools/count_nodes.gd", "--check-only")
    check(r.returncode == 0, "project tools are plain GDScript to official Godot")
    with open(os.path.join(PROJ, "main.tscn")) as f:
        txt = f.read()
    check("editor_description" in txt and "agent" not in txt.lower(), "scene files hold only standard fields")
    # the official editor rewrites the scene; our fork reads it back
    r = off("--editor", "--quit-after", "60", timeout=600)
    check(r.returncode == 0, "official editor opens and closes the project")
    r = subprocess.run([GODOT, "--agent-call", "scene_tree", json.dumps({"scene": "res://main.tscn", "properties": False})],
                       cwd=PROJ, capture_output=True, text=True, timeout=300, env={**os.environ, "GODOT_AGENT_IDLE_EXIT": "5"})
    check(r.returncode == 0 and "Patrols" in r.stdout, "fork reads the project back after official editor")
    subprocess.run([GODOT, "--agent-call", "editor_eval", json.dumps({"code": "EditorInterface.get_base_control().get_tree().quit()\nreturn 1"})], cwd=PROJ, capture_output=True, timeout=60)

print("\nFAILED:" if fails else "\nALL PASSED", fails)
