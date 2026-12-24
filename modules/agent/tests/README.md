# Agent tests / 智能体测试

Run from the repository root after building / 构建后在仓库根目录运行：

```
python3 modules/agent/tests/smoke.py   bin/<editor binary> modules/agent/tests/proj
python3 modules/agent/tests/mcp_test2.py bin/<editor binary> modules/agent/tests/proj /tmp/t2
python3 modules/agent/tests/mcp_test5.py bin/<editor binary> modules/agent/tests/proj /tmp/t5 <official Godot 4.8 binary>
```

`smoke.py` runs on Linux and Windows. The `mcp_test*` scripts need Linux (offscreen rendering).
`smoke.py` 可在 Linux 和 Windows 上运行；`mcp_test*` 需要 Linux（离屏渲染）。
