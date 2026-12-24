/**************************************************************************/
/*  agent_runner.h                                                        */
/**************************************************************************/
/* Godot Agent fork. MIT licensed, same as Godot Engine.                  */
/* Child-process side of the `run_game` tool. Started with                */
/*   --agent-run=<spec.json> --fixed-fps <fps>                            */
/* it plays the scene for N frames, injects scripted input, evaluates     */
/* expressions, captures screenshots and writes a JSON result file.       */
/**************************************************************************/

#pragma once

#include "core/string/ustring.h"
#include "core/variant/dictionary.h"

class AgentRunner {
public:
	static String spec_path_from_cmdline();
	static void early_init(const String &p_spec_path); // seeds RNG before any _ready()
	static void idle_callback();
	static void cleanup();
};
