# Marionette: agent reference

Marionette is an unofficial fork of Godot Engine 4.8-stable built to be driven by AI agents. File
formats are unchanged, so every project still opens in official Godot 4.8. (中文版：[AGENT.zh.md](AGENT.zh.md))

## What changed in the engine

| Area | Change |
|---|---|
| `version.py`, icons, splash | Own name and logo (see `misc/marionette/`) |
| `main/main.cpp` | `--agent` (MCP server on stdio, implies the editor, engine output moved to stderr), `--agent-call`, `--agent-daemon` and `--offscreen` |
| `platform/linuxbsd/display_server_offscreen.*` | New display driver: real OpenGL 3.3 rendering through EGL surfaceless + pbuffer. No X11, Wayland, xvfb or GPU needed (Mesa llvmpipe works). |
| `modules/agent/` | Built-in MCP server, command line client, structured logger, deterministic game runner, 21 tools (plus project tools) |

## Two kinds of agent

**Agent with its own computer** (cloud sandbox, CLI agents). The agent launches the engine itself:

```json
{
  "mcpServers": {
    "marionette": {
      "command": "/path/to/godot.linuxbsd.editor.x86_64",
      "args": ["--headless", "--agent", "--path", "/path/to/project"]
    }
  }
}
```

**Agent that can only run shell commands** (no MCP). Run from the project folder:

```
godot --agent-call list                                   # every tool, one line each
godot --agent-call help scene_edit                        # one tool's arguments
godot --agent-call scene_tree '{"scene":"res://main.tscn"}'
godot --agent-call game_step - < step.json                # arguments from stdin (or @file.json)
```

It prints the tool's JSON result. Exit code 0 = ok, 1 = the tool reported an error, 2 = the engine could
not be reached. If an editor is already open on the project (GUI or not), the call goes to it, so the
person sees the change live. Otherwise the first call starts a background editor (`--agent-daemon`) that
stays up and quits after 15 minutes of no calls, so game sessions and undo history carry over between
calls and later calls answer in milliseconds. Screenshots come back as file paths. On Windows use
`godot.windows.editor.x86_64.console.exe --agent-call ...`.

**Agent that drives the user's computer** (desktop agents, computer-use). Either launch it the same way
(on Windows use `godot.windows.editor.x86_64.console.exe`), or attach to an editor the user already has open:

```
godot.windows.editor.x86_64.exe --editor --path C:\game --agent-port=7777 --agent-token=SECRET
```

```json
{ "mcpServers": { "marionette": { "type": "http", "url": "http://127.0.0.1:7777/mcp",
  "headers": { "Authorization": "Bearer SECRET" } } } }
```

The HTTP server only listens on 127.0.0.1. The token can also come from `GODOT_AGENT_TOKEN`.
Edits made through MCP show up live in the open editor (scenes are reloaded, scripts refreshed).

Every editor started without `--agent-port` also listens, on a random loopback port with a random token,
and writes both to `.godot/agent_server.json` (removed on exit); that is how `--agent-call` finds it.
`GODOT_AGENT_OFF=1` or `--agent-off` turns this off.

## Working next to a person

* **Revisions.** `file_read`, `scene_tree` and `node_inspect` return a `revision`. Pass it back as
  `if_revision` to `file_write`, `scene_edit`, `scene_create` or `undo`. If the file, or the scene open in
  the editor, changed in between (a person edited it, saved or not, or another agent did), the call returns
  `conflict: true` with the current revision and writes nothing.
* **Live reads.** `scene_tree` and `node_inspect` read a scene from the editor when it is open there,
  including unsaved changes (`source: "editor (has unsaved changes)"`).
* **Receipts.** `scene_edit` returns `changes`: each node added (with its converted properties), each
  property with `old` and `new` (`unchanged: true` when the value was already that), renames and moves
  with the new path, connections (warns when the target method does not exist yet), groups.
  `file_write` returns a line diff (`at_line`, `removed`, `added`) or `created: true`.
* **Brief results.** Results leave out empty fields, hints and long logs by default and are sent as
  compact JSON. Add `"brief": false` to a call, or start with `--agent-verbose`, for everything.
* **The AI dock.** The editor has an "AI" tab in the bottom panel listing every change the agent made
  (time, tool, file, what changed; failures in red). "Undo last AI change" reverts the newest one. In a
  scene open in the editor it only undoes a step the agent made (steps are named `AI: ...`); if your own
  edit is newer it says so and leaves it alone. The agent sees the same list with
  `logs {"source": "activity"}`. Changes, runs and the code of `editor_eval` calls are also appended to
  `.godot/agent/activity.jsonl`, so a session can be reviewed or replayed.
* **Design notes.** Put why a node exists in its `editor_description` (Godot's own field, shown as a
  tooltip in the Scene dock). `scene_tree` always shows it as `note`, and `project_query {"note": "..."}`
  finds nodes by it.

## Project tools

A project can give the agent its own tools. Each `res://agent_tools/<name>.gd` becomes `project_<name>`:

```gdscript
@tool
extends RefCounted

const DESCRIPTION = "Count nodes of a type in a scene."
const PARAMS = {"scene": {"type": "string"}, "type": {"type": "string"}}   # JSON Schema properties
const REQUIRED = ["scene"]

func run(args: Dictionary):
	var root = load(args.scene).instantiate()
	var n = root.find_children("*", args.get("type", "Node"), true, false).size()
	root.free()
	return {"count": n}
```

It runs inside the editor, so it can use `EditorInterface`. Files are re-read on every call and every
`tools/list`, so edits apply without a restart. `project_info` lists the project tools and explains any
that are skipped (does not compile, missing `@tool`, no `run`, or a name that clashes with a built-in).

## Compatibility with official Godot 4.8

Marionette writes only standard Godot files. Its own state lives in `.godot/` (`agent_server.json`,
`agent/`), which official Godot ignores and which is not committed. Tested: a project edited by Marionette
(scenes, notes, project tools) imports and runs in official Godot 4.8 with no errors, the official editor
opens it, and Marionette reads it back afterwards. Marionette keeps its own editor doc cache
(`editor_doc_cache-4.8-agent.res`), so switching between Marionette and official Godot does not make either
rebuild its docs.

## Tools

| Tool | Purpose |
|---|---|
| `guide` | Value formats and conventions |
| `project_info` | Engine, main scene, renderer, autoloads, input actions, open scenes, run modes |
| `fs_list` / `file_read` / `file_write` / `fs_scan` | Files; writing a `.gd` returns its compile errors; `fs_scan` waits for imports |
| `scene_tree` | A `.tscn` exactly as saved (types, instances, scripts, groups, stored props, connections) |
| `node_inspect` | Live property values of one node |
| `scene_create` / `scene_edit` | Atomic batch edits: add, set, remove, rename, move, script, connect, groups. A scene open in the editor is edited live as one undo step |
| `undo` | Undo/redo this server's changes: editor history for open scenes (same as Ctrl+Z), file backups otherwise |
| `scene_preview` | Draws a scene without running it (scripts removed, a light added if it has none) from several cameras: front, back, left, right, top, bottom, iso, or your own position and target. One contact sheet comes back; `focus` frames one node; `draw` can be unshaded, wireframe or overdraw. 2D scenes get one fitted view |
| `project_query` | Searches the whole project: nodes by type (parent classes and `class_name` count), name glob, group, script, instanced scene, stored property value; signal connections; which files use a resource or script; text or regex in scripts and scenes. Open scenes are read live |
| `script_check` | GDScript parse + type check with line/column |
| `api` | Real engine API (signatures, defaults, docs) with "did you mean" |
| `run_game` | Deterministic play: seed, fixed fps, input at exact frames, expressions at exact frames, screenshots, node snapshot, all errors as JSON |
| `game_start` / `game_step` / `game_stop` | Interactive play: the game pauses after every step; step N frames with input, stop early on a condition (`until`), read expressions, screenshot and snapshot of that exact frame |
| `logs` | Structured editor log; `source:"activity"` lists the AI's changes |
| `editor_eval` | Run GDScript inside the editor |

Values: send JSON numbers, arrays for vectors and colors, `"#rrggbb"`, Godot literals such as
`"Vector2i(4, 4)"`, `"res://..."` for resources, `"SphereMesh()"` or `{"type":"SphereMesh","radius":2}`
for new embedded resources.

## Interactive sessions

```
game_start {"scene":"res://main.tscn"}                 -> session g1, paused at frame 1, screenshot
game_step  {"frames":30,"inputs":[{"type":"action","action":"jump","frames":5}],
            "evals":["get_node('Player').position"],"screenshot":true}
game_step  {"until":"get_node('Player').is_on_floor()","inputs":[{"type":"key","key":"D","frames":1000}]}
game_step  {"frames":0,"evals":["get_node('Player').set('position', Vector3(0,0,0))"]}
game_stop  {}
```

Time only moves inside `game_step`. The game runs at a fixed fps, so waiting between calls changes nothing.
Input `at:1` (default) is active from the first frame of the step; `frames:n` holds it for n frames.
Frames are drawn frames: 60 frames at 60 fps is one second.

## run_game modes

* `auto`: offscreen on Linux with no display, a window everywhere else
* `offscreen`: real rendering without any window system (Linux), always the Compatibility renderer
* `window`: normal window (desktop)
* `headless`: logic only, fastest, no screenshots

## Building

```
scons platform=linuxbsd target=editor linker=mold
scons platform=windows arch=x86_64 use_mingw=yes target=editor accesskit=no
```

MIT licensed, same as Godot. Marionette is not affiliated with or endorsed by the Godot Foundation.
