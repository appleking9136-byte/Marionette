<p align="center"><img src="misc/marionette/icon.svg" width="120" alt="Marionette"></p>

<h1 align="center">Marionette</h1>

<p align="center"><b>An unofficial AI-agent fork of Godot Engine 4.8</b><br>
非官方的 Godot Engine 4.8 分支，为 AI 智能体而改造</p>

<p align="center"><a href="#english">English</a> · <a href="#中文">中文</a></p>

> **Preview release (v0.5).** Linux builds are tested; the Windows build is tested only by CI, not yet by people. Expect rough edges.
>
> **预览版（v0.5）。** Linux 版经过测试；Windows 版目前只在 CI 上跑过测试，还没有真人用过。难免有粗糙之处。

---

## English

Marionette is Godot Engine 4.8 with an MCP server built into the editor, so an AI agent (Claude Code, Cursor, Codex, any MCP client) can read and change your project safely while you keep working in the same editor.

It is a fork, not a plugin, because the useful parts need the engine: live edits through the editor's own undo history, a deterministic frame-by-frame game runner, and scene previews that do not run your game.

### What it does

- **Atomic scene edits with receipts.** `scene_edit` applies a batch of operations all-or-nothing and returns every change with old and new values. In a scene open in the editor, the batch is one undo step.
- **Co-editing without stepping on you.** Reads return a revision; writes take `if_revision` and refuse (`conflict`) if you or another agent changed the file or the open scene in between, saved or not.
- **The AI dock.** A bottom-panel tab lists everything the agent changed. "Undo last AI change" reverts it, and it never undoes your own edit by mistake. A log is kept in `.godot/agent/activity.jsonl`.
- **Run and look.** `run_game` and step-by-step `game_start` / `game_step` sessions (deterministic: fixed frame rate and seed), with screenshots, input, and state snapshots. `scene_preview` renders a scene from several angles without running its scripts.
- **Know the project.** `project_query` searches every scene for nodes, signal connections, references, or text. `api` answers questions about the engine's classes from the built-in docs.
- **Design notes.** Why a node exists goes in Godot's own `editor_description`; the agent always sees it.
- **Project tools.** Drop a `@tool` script in `res://agent_tools/` and it becomes a tool the agent can call.
- **Compatible.** Projects stay plain Godot 4.8 projects. Tested: official Godot 4.8 imports, runs, and opens projects edited by Marionette, and Marionette reads them back.

21 built-in tools. Full reference: [AGENT.md](AGENT.md) (English) · [AGENT.zh.md](AGENT.zh.md) (中文).

### Quick start

1. Download the build for your platform from [Releases](../../releases) and unpack it.
2. Add it to your MCP client. For Claude Code:
   ```
   claude mcp add marionette -- /path/to/godot.linuxbsd.editor.x86_64 --headless --agent --path /path/to/your/project
   ```
   On Windows, use `godot.windows.editor.x86_64.console.exe`.
3. To work next to the agent, just open the project in the Marionette editor. Every editor listens on a random local port with a random token (written to `.godot/agent_server.json`), and `--agent-call` finds it. To give an MCP client a fixed address, start the editor with `--agent-port=7777 --agent-token=SECRET` and point the client at `http://127.0.0.1:7777/mcp`.
4. From a shell or script (no MCP needed), in the project folder: `godot --agent-call scene_tree '{"scene":"res://main.tscn"}'`.

### Security

- The HTTP server listens on `127.0.0.1` only and requires a random token by default.
- `editor_eval` and project tools run any GDScript inside the editor. Only connect agents you trust, as you would with a terminal.

### Building

Same as Godot: `scons platform=linuxbsd target=editor` (or `windows`). The agent code is in `modules/agent/`. CI builds every platform from source; see `.github/workflows/`.

### Status and limits

- Not yet benchmarked against other Godot MCP servers; no claims of being better, only of what it does.
- The built-in docs are English. Linux builds are made on Ubuntu 24.04 and need glibc 2.39 or newer.
- The Windows build is tested only by CI so far. Reports are welcome.

### License and trademark

MIT, like Godot. Godot's own license and copyright notices are kept (`LICENSE.txt`, `COPYRIGHT.txt`, `AUTHORS.md`).

Marionette is not affiliated with or endorsed by the Godot Foundation. Godot and the Godot logo are trademarks of the Godot Foundation; "Godot Engine" is used here only to say what Marionette is based on.

---

## 中文

Marionette 是内置了 MCP 服务器的 Godot Engine 4.8。AI 智能体（Claude Code、Cursor、Codex 或任何 MCP 客户端）可以安全地读取和修改你的项目，你同时还能在同一个编辑器里继续工作。

它做成引擎分支而不是插件，是因为最有用的部分离不开引擎本身：通过编辑器自己的撤销历史做实时修改、确定性的逐帧运行，以及不运行游戏就能预览场景。

### 能做什么

- **原子化的场景编辑，并返回回执。** `scene_edit` 把一批操作要么全部应用、要么全部不做，并逐项返回改动前后的值。如果场景正在编辑器里打开，这一批改动就是一个撤销步骤。
- **人机同时编辑，互不覆盖。** 读取时会返回一个版本号；写入时带上 `if_revision`，如果你或其他智能体在这期间改过文件或打开的场景（不论是否已保存），写入会被拒绝并返回 `conflict`。
- **AI 面板。** 底部面板多了一个标签页，列出智能体做过的所有改动。“撤销上一次 AI 改动”可以把它撤掉，而且绝不会误撤你自己的改动。完整记录保存在 `.godot/agent/activity.jsonl`。
- **运行并观察。** `run_game` 直接运行；`game_start` / `game_step` 是逐帧会话，固定帧率和随机种子，结果可复现，支持截图、输入和状态快照。`scene_preview` 不运行脚本，就能从多个角度渲染场景。
- **了解整个项目。** `project_query` 在所有场景里查找节点、信号连接、引用关系或文本。`api` 根据内置文档回答引擎类的用法。
- **设计意图。** 节点为什么存在，写在 Godot 自带的 `editor_description` 里，智能体每次都能看到。
- **项目自定义工具。** 往 `res://agent_tools/` 里放一个 `@tool` 脚本，它就成了智能体可以调用的工具。
- **兼容官方版。** 项目始终是普通的 Godot 4.8 项目。已经测试过：官方 Godot 4.8 能导入、运行并打开 Marionette 改过的项目，Marionette 也能接着读回来。

内置 21 个工具。完整说明见 [AGENT.zh.md](AGENT.zh.md)（中文）· [AGENT.md](AGENT.md)（English）。

### 快速开始

1. 在 [Releases](../../releases) 下载对应平台的版本并解压。
2. 把它加到你的 MCP 客户端。以 Claude Code 为例：
   ```
   claude mcp add marionette -- /path/to/godot.linuxbsd.editor.x86_64 --headless --agent --path /path/to/your/project
   ```
   Windows 上请用 `godot.windows.editor.x86_64.console.exe`。
3. 想和智能体一起工作，直接用 Marionette 编辑器打开项目就行。每个编辑器都会在本机随机端口上监听，并生成随机 token，写在 `.godot/agent_server.json` 里，`--agent-call` 会自动找到它。如果要给 MCP 客户端一个固定地址，启动编辑器时加上 `--agent-port=7777 --agent-token=SECRET`，客户端连接 `http://127.0.0.1:7777/mcp`。
4. 在命令行或脚本里（不需要 MCP），在项目目录下运行：`godot --agent-call scene_tree '{"scene":"res://main.tscn"}'`。

### 安全

- HTTP 服务只监听 `127.0.0.1`，默认需要随机生成的 token。
- `editor_eval` 和项目自定义工具可以在编辑器里执行任意 GDScript。请只连接你信任的智能体，就像对待一个终端一样。

### 构建

与 Godot 相同：`scons platform=linuxbsd target=editor`（或 `windows`）。智能体相关代码在 `modules/agent/`。CI 会从源码构建所有平台，见 `.github/workflows/`。

### 现状与限制

- 还没有和其他 Godot MCP 方案做过对照测试，所以只说明它能做什么，不宣称比谁更好。
- 内置文档是英文。Linux 版在 Ubuntu 24.04 上构建，需要 glibc 2.39 或更高版本。
- Windows 版目前只在 CI 上测试过，欢迎反馈问题。

### 许可证与商标

与 Godot 一样使用 MIT 许可证，并保留了 Godot 原有的许可证和版权声明（`LICENSE.txt`、`COPYRIGHT.txt`、`AUTHORS.md`）。

Marionette 与 Godot 基金会无关联，也未获其背书。Godot 及其标志是 Godot 基金会的商标；这里提到“Godot Engine”，只是为了说明 Marionette 基于什么开发。
