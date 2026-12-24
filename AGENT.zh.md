# Marionette：智能体参考手册

Marionette 是 Godot Engine 4.8-stable 的非官方分支，专为让 AI 智能体驱动而改造。文件格式没有任何改变，所以每个项目仍然能用官方 Godot 4.8 打开。（English: [AGENT.md](AGENT.md)）

## 引擎改动

| 位置 | 改动 |
|---|---|
| `version.py`、图标、启动画面 | 使用自己的名字和标志（见 `misc/marionette/`） |
| `main/main.cpp` | 新增 `--agent`（通过 stdio 提供 MCP 服务，自动以编辑器模式运行，引擎输出改走 stderr）、`--agent-call`、`--agent-daemon` 和 `--offscreen` |
| `platform/linuxbsd/display_server_offscreen.*` | 新的显示驱动：通过 EGL surfaceless + pbuffer 做真实的 OpenGL 3.3 渲染，不需要 X11、Wayland、xvfb 或独立显卡（Mesa llvmpipe 即可） |
| `modules/agent/` | 内置 MCP 服务器、命令行客户端、结构化日志、确定性游戏运行器、21 个工具（外加项目自定义工具） |

## 两类智能体

**自带运行环境的智能体**（云端沙箱、命令行智能体）。由智能体自己启动引擎：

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

**只能执行 shell 命令的智能体**（不支持 MCP）。在项目目录下运行：

```
godot --agent-call list                                   # 列出所有工具，每个一行
godot --agent-call help scene_edit                        # 查看某个工具的参数
godot --agent-call scene_tree '{"scene":"res://main.tscn"}'
godot --agent-call game_step - < step.json                # 从 stdin 读参数（也可以用 @file.json）
```

输出是工具返回的 JSON。退出码 0 表示成功，1 表示工具报错，2 表示连不上引擎。如果已经有编辑器打开了这个项目（不论有没有界面），调用会发给它，用户能实时看到改动。否则第一次调用会在后台启动一个编辑器（`--agent-daemon`），它会一直运行，15 分钟没有调用才退出。这样游戏会话和撤销历史可以跨调用保留，后续调用几毫秒就能返回。截图以文件路径的形式返回。Windows 上请用 `godot.windows.editor.x86_64.console.exe --agent-call ...`。

**操作用户电脑的智能体**（桌面智能体、computer-use）。可以用同样的方式启动（Windows 上用 `godot.windows.editor.x86_64.console.exe`），也可以连接到用户已经打开的编辑器：

```
godot.windows.editor.x86_64.exe --editor --path C:\game --agent-port=7777 --agent-token=SECRET
```

```json
{ "mcpServers": { "marionette": { "type": "http", "url": "http://127.0.0.1:7777/mcp",
  "headers": { "Authorization": "Bearer SECRET" } } } }
```

HTTP 服务只监听 127.0.0.1。token 也可以通过环境变量 `GODOT_AGENT_TOKEN` 提供。通过 MCP 做的修改会实时显示在打开的编辑器里（场景会重新加载，脚本会刷新）。

没有指定 `--agent-port` 的编辑器也会监听：使用本机随机端口和随机 token，并把两者写进 `.godot/agent_server.json`（退出时删除），`--agent-call` 就是靠它找到编辑器的。设置 `GODOT_AGENT_OFF=1` 或加上 `--agent-off` 可以关闭这个功能。

## 和人一起工作

* **版本号。** `file_read`、`scene_tree` 和 `node_inspect` 会返回 `revision`。把它作为 `if_revision` 传给 `file_write`、`scene_edit`、`scene_create` 或 `undo`。如果这期间文件或编辑器里打开的场景被改过（有人编辑过，不论是否保存，或者另一个智能体改过），调用会返回 `conflict: true` 和当前版本号，并且不写入任何东西。
* **实时读取。** 场景在编辑器里打开时，`scene_tree` 和 `node_inspect` 直接从编辑器读取，包括还没保存的改动（`source: "editor (has unsaved changes)"`）。
* **回执。** `scene_edit` 返回 `changes`：每个新增的节点（包括转换后的属性），每个属性改动前后的值 `old` 和 `new`（值本来就相同时标 `unchanged: true`），重命名和移动后的新路径，信号连接（目标方法还不存在时会给出警告），分组。`file_write` 返回逐行差异（`at_line`、`removed`、`added`）或 `created: true`。
* **精简结果。** 默认会省略空字段、提示和过长的日志，并以紧凑 JSON 发送。想要完整结果，可以在调用里加 `"brief": false`，或者用 `--agent-verbose` 启动。
* **AI 面板。** 编辑器底部面板有一个“AI”标签页，列出智能体做过的每一次改动（时间、工具、文件、改了什么；失败的标红）。“撤销上一次 AI 改动”会撤销最新的一次。对于编辑器里打开的场景，它只撤销智能体做的步骤（步骤名以 `AI: ...` 开头）；如果你自己的改动更新，它会提示你，不会动你的改动。编辑器语言为中文时，面板显示中文。智能体可以通过 `logs {"source": "activity"}` 看到同一份列表。改动、运行以及 `editor_eval` 执行的代码还会追加到 `.godot/agent/activity.jsonl`，方便回顾或重放一次会话。
* **设计意图。** 把节点存在的理由写进它的 `editor_description`（这是 Godot 自带的字段，会在场景面板里显示为悬停提示）。`scene_tree` 总是以 `note` 显示它，`project_query {"note": "..."}` 可以按它查找节点。

## 项目自定义工具

项目可以给智能体提供自己的工具。每个 `res://agent_tools/<name>.gd` 都会变成一个名为 `project_<name>` 的工具：

```gdscript
@tool
extends RefCounted

const DESCRIPTION = "Count nodes of a type in a scene."
const PARAMS = {"scene": {"type": "string"}, "type": {"type": "string"}}   # JSON Schema 属性
const REQUIRED = ["scene"]

func run(args: Dictionary):
	var root = load(args.scene).instantiate()
	var n = root.find_children("*", args.get("type", "Node"), true, false).size()
	root.free()
	return {"count": n}
```

它在编辑器里运行，所以可以使用 `EditorInterface`。每次调用和每次 `tools/list` 都会重新读取文件，改完不用重启就生效。`project_info` 会列出项目工具，并说明哪些被跳过以及原因（无法编译、缺少 `@tool`、没有 `run`，或者名字和内置工具冲突）。

## 与官方 Godot 4.8 的兼容性

Marionette 只写标准的 Godot 文件。它自己的状态保存在 `.godot/` 里（`agent_server.json`、`agent/`），官方 Godot 会忽略这些内容，它们也不会被提交进版本库。已经测试过：经 Marionette 编辑的项目（场景、设计备注、项目工具）可以在官方 Godot 4.8 中导入和运行，没有任何报错；官方编辑器能打开它；之后 Marionette 也能接着读回来。Marionette 使用自己的编辑器文档缓存（`editor_doc_cache-4.8-agent.res`），所以在它和官方 Godot 之间切换时，双方都不用重建文档。

## 工具

| 工具 | 用途 |
|---|---|
| `guide` | 取值格式和约定 |
| `project_info` | 引擎版本、主场景、渲染器、自动加载、输入动作、已打开的场景、运行模式 |
| `fs_list` / `file_read` / `file_write` / `fs_scan` | 文件操作；写入 `.gd` 会返回编译错误；`fs_scan` 会等导入完成 |
| `scene_tree` | `.tscn` 保存时的原样内容（类型、实例、脚本、分组、存储的属性、信号连接） |
| `node_inspect` | 单个节点的实时属性值 |
| `scene_create` / `scene_edit` | 原子化批量编辑：新增、设置、删除、重命名、移动、挂脚本、连接信号、分组。编辑器里打开的场景会被实时修改，算作一个撤销步骤 |
| `undo` | 撤销/重做本服务器做的改动：打开的场景使用编辑器历史（等同于 Ctrl+Z），其他文件使用备份 |
| `scene_preview` | 不运行场景就把它画出来（去掉脚本，没有灯光时补一盏），可以从多个机位渲染：前、后、左、右、上、下、等轴测，或者自定义位置和目标。返回一张拼图；`focus` 可以框选单个节点；`draw` 可选无光照、线框或过度绘制。2D 场景返回一张自动适配的视图 |
| `project_query` | 在整个项目里查找：按类型（父类和 `class_name` 也算）、名字通配符、分组、脚本、实例化的场景、存储的属性值查节点；查信号连接；查哪些文件用到了某个资源或脚本；在脚本和场景里查文本或正则。打开的场景读取实时内容 |
| `script_check` | GDScript 语法与类型检查，给出行号和列号 |
| `api` | 真实的引擎 API（签名、默认值、文档），找不到时会给出“你是不是想找” |
| `run_game` | 确定性运行：随机种子、固定帧率、在指定帧输入、在指定帧求值表达式、截图、节点快照，所有错误以 JSON 返回 |
| `game_start` / `game_step` / `game_stop` | 交互式运行：每一步之后游戏暂停；带输入前进 N 帧，满足条件时提前停止（`until`），读取表达式，截取当前帧的画面和快照 |
| `logs` | 结构化的编辑器日志；`source:"activity"` 返回 AI 改动记录 |
| `editor_eval` | 在编辑器里执行 GDScript |

取值格式：数字直接用 JSON 数字；向量和颜色用数组、`"#rrggbb"` 或 Godot 字面量（如 `"Vector2i(4, 4)"`）；资源用 `"res://..."`；新建内嵌资源用 `"SphereMesh()"` 或 `{"type":"SphereMesh","radius":2}`。

## 交互式会话

```
game_start {"scene":"res://main.tscn"}                 -> 会话 g1，停在第 1 帧，附截图
game_step  {"frames":30,"inputs":[{"type":"action","action":"jump","frames":5}],
            "evals":["get_node('Player').position"],"screenshot":true}
game_step  {"until":"get_node('Player').is_on_floor()","inputs":[{"type":"key","key":"D","frames":1000}]}
game_step  {"frames":0,"evals":["get_node('Player').set('position', Vector3(0,0,0))"]}
game_stop  {}
```

时间只在 `game_step` 里流动。游戏以固定帧率运行，所以两次调用之间等多久都不会有影响。输入 `at:1`（默认）表示从这一步的第一帧开始生效，`frames:n` 表示持续 n 帧。帧指的是绘制帧：60 fps 下 60 帧就是一秒。

## run_game 模式

* `auto`：Linux 上没有显示器时用离屏模式，其他情况用窗口
* `offscreen`：不依赖任何窗口系统的真实渲染（Linux），始终使用 Compatibility 渲染器
* `window`：普通窗口（桌面环境）
* `headless`：只跑逻辑，最快，没有截图

## 构建

```
scons platform=linuxbsd target=editor linker=mold
scons platform=windows arch=x86_64 use_mingw=yes target=editor accesskit=no
```

与 Godot 一样使用 MIT 许可证。Marionette 与 Godot 基金会无关联，也未获其背书。
