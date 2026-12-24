#!/usr/bin/env python3
# Regenerate the tool list after changing it: python3 modules/agent/gen_specs.py modules/agent/agent_tool_specs.inc
"""Generates modules/agent/agent_tool_specs.inc. Descriptions are kept short on
purpose: the whole list is sent to the model every session."""
import json, sys
S = lambda **k: {"type": "string", **k}
I = lambda **k: {"type": "integer", **k}
B = lambda **k: {"type": "boolean", **k}
N = lambda **k: {"type": "number", **k}
A = lambda items, **k: {"type": "array", "items": items, **k}
REV = S(description="Write only if the file is still at this revision (from a read). Mismatch -> conflict, nothing written.")
MODE = S(enum=["auto", "offscreen", "window", "headless"], default="auto")
IMAGES = S(enum=["inline", "path"], default="inline")
INPUTS = A({"type": "object"}, description="{type:action|key|mouse_button|mouse_motion, action|key|button, position:[x,y], relative, pressed=true, frames:hold-then-release}")
EVAL = {"anyOf": [{"type": "string"}, {"type": "object"}]}

def tool(name, desc, props=None, required=None):
    sch = {"type": "object", "properties": props or {}}
    if required:
        sch["required"] = required
    return {"name": name, "description": desc, "inputSchema": sch}

T = [
 tool("guide", "Conventions (value formats, node paths, revisions, brief mode). Read once."),
 tool("project_info", "Engine version, main scene, renderer, autoloads, input actions, open scenes, available run modes."),
 tool("fs_list", "List project files with their Godot type.", {"dir": S(default="res://"), "recursive": B(default=True), "types": A(S(), description="e.g. [\"PackedScene\",\"GDScript\"]"), "max": I(default=1000)}),
 tool("file_read", "Read a text file (res:// or user://). Returns its revision.", {"path": S(), "from_line": I(description="1-based"), "max_lines": I()}, ["path"]),
 tool("file_write", "Write a text file under res://. .gd is compiled (errors returned), .tscn/.tres test-loaded, open editors refreshed. Returns a line diff and the new revision.", {"path": S(), "content": S(), "if_revision": REV}, ["path", "content"]),
 tool("fs_scan", "Rescan and wait for imports to finish; returns import errors. Call after adding binary assets.", {"timeout_s": N(default=600)}),
 tool("scene_tree", "A scene's nodes (type, instance, script, groups, stored properties) and connections. Reads the editor's live copy if the scene is open there.", {"scene": S(), "max_depth": I(default=-1), "properties": B(default=True)}, ["scene"]),
 tool("node_inspect", "Live property values of one node (named ones, all, or by default those differing from defaults). Scripts do not run.", {"scene": S(), "node": S(default="."), "properties": A(S()), "all": B(default=False)}, ["scene"]),
 tool("scene_create", "New scene file with a root node.", {"path": S(), "root_type": S(default="Node3D"), "root_name": S(), "script": S(), "overwrite": B(default=False), "if_revision": REV}, ["path"]),
 tool("scene_edit", "Atomic batch edit of a scene (all or nothing); returns every change with old/new values. If the scene is open in the editor it is edited live as one undo step. ops: {op:add,parent,type|scene,name,props,index} {op:set,node,props} {op:remove,node} {op:rename,node,name} {op:move,node,parent,index} {op:script,node,path|null} {op:connect|disconnect,from,signal,to,method} {op:groups,node,add,remove}. Paths relative to the root ('.'). Record why a node exists in props.editor_description (a design note people see as a tooltip; scene_tree shows it as note).",
      {"scene": S(), "ops": A({"type": "object"}), "if_revision": REV, "save": B(default=True, description="open scenes only: save after applying"), "label": S(description="undo step name")}, ["scene", "ops"]),
 tool("script_check", "Parse and type-check GDScript (path or source) without running it.", {"path": S(), "source": S()}),
 tool("api", "Real engine API: parents, properties, methods, signals, constants, docs. Also project class_name scripts. Suggests names on typos.", {"class": S(), "member": S(), "inherited": B(default=False), "filter": S(description="substring")}, ["class"]),
 tool("run_game", "Play deterministically in a separate process (fixed fps, seeded): inputs, evals and screenshots at exact frames, all errors as JSON. For look-act-look play use game_start.",
      {"scene": S(description="default main scene"), "frames": I(default=120), "fps": I(default=60), "seed": I(default=1), "size": A(I(), description="[w,h]"), "mode": MODE,
       "inputs": A({"type": "object"}, description="as game_step inputs, plus frame:N"), "evals": A({"type": "object"}, description="{frame,expr,node}"), "screenshots": A(I(), description="frames; default [last]"),
       "snapshot": B(default=False), "images": IMAGES, "timeout_s": N(default=120)}),
 tool("scene_preview", "Draw a scene from several cameras WITHOUT running it (scripts removed, default light added if it has none) and return one contact sheet image. 3D: views front/back/left/right/top/bottom/iso/iso_back or {position,look_at}; camera auto-frames the bounds (or the focus node). 2D: one fitted view.",
      {"scene": S(), "views": A(EVAL, description="default [iso,front,right,top]; max 9"), "focus": S(description="node path to frame"), "draw": S(enum=["normal", "unshaded", "wireframe", "overdraw"], default="normal"),
       "light": S(enum=["auto", "scene", "studio"], default="auto"), "scripts": B(default=False, description="keep scripts (they run _ready)"), "size": A(I(), description="per view [w,h], default [640,360]"), "fov": N(default=50), "mode": MODE, "images": IMAGES}, ["scene"]),
 tool("project_query", "Search the whole project. find:nodes (filters type incl. parent classes and class_name, name glob, group, script, instance, property[+value]); find:connections (signal, method, from, to); find:uses (path -> files that depend on it); find:text (pattern, regex, extensions). Open scenes are read live.",
      {"find": S(enum=["nodes", "connections", "uses", "text"], default="nodes"), "type": S(), "name": S(description="glob, e.g. Enemy*"), "group": S(), "script": S(), "instance": S(), "property": S(), "value": {"description": "substring of the stored value"}, "note": S(description="substring of a node's design note"),
       "signal": S(), "method": S(), "from": S(), "to": S(), "path": S(), "pattern": S(), "regex": B(default=False), "extensions": A(S()), "scenes": S(description="glob limiting files, e.g. res://levels/*"), "max": I(default=100)}),
 tool("logs", "Structured editor log since a sequence number; source:activity lists what the agent changed (the person sees it in the AI dock).", {"since": I(default=0), "kinds": A(S()), "limit": I(default=200), "source": S(enum=["engine", "activity"], default="engine"), "reads": B(default=False)}),
 tool("editor_eval", "Escape hatch: run a GDScript function body in the editor; return sends a value back.", {"code": S()}, ["code"]),
 tool("game_start", "Start a paused step-by-step game session at frame 1 (deterministic). Returns a session id and a screenshot.",
      {"scene": S(), "mode": MODE, "size": A(I()), "fps": I(default=60), "seed": I(default=1), "screenshot": B(default=True), "snapshot": B(default=False), "idle_timeout_s": N(default=1800), "images": IMAGES}),
 tool("game_step", "Advance a session N frames (0 = just look) with input; stop early when 'until' is true. Returns evals, new errors/prints, optional screenshot/snapshot of that frame. Paused between calls.",
      {"session": S(description="default latest"), "frames": I(default=1), "inputs": INPUTS, "until": {"anyOf": [{"type": "string"}, {"type": "object"}], "description": "expr or {expr,node,max_frames=600}"},
       "evals": A(EVAL, description="Expression strings or {expr,node}; self = scene root. Use get_node('A/B'); calls allowed."), "screenshot": B(default=False), "snapshot": B(default=False), "snapshot_depth": I(default=4), "timeout_s": N(default=120), "images": IMAGES}),
 tool("game_stop", "End a game session.", {"session": S()}),
 tool("undo", "Undo/redo this server's changes to a file: editor history (Ctrl+Z) for open scenes, saved versions otherwise (30 per file).", {"path": S(), "steps": I(default=1), "redo": B(default=False), "save": B(default=True), "if_revision": REV}, ["path"]),
]
body = ",\n".join(json.dumps(t, ensure_ascii=False, separators=(",", ":")) for t in T)
out = "// Godot Agent fork: MCP tool definitions (JSON). Generated by tools/gen_specs.py.\nstatic const char *AGENT_TOOL_SPECS = R\"JSON([\n" + body + "\n])JSON\";\n"
open(sys.argv[1], "w").write(out)
print(len(body), "bytes,", len(T), "tools")
