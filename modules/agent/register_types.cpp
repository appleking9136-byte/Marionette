/**************************************************************************/
/*  register_types.cpp                                                    */
/**************************************************************************/
/* Godot Agent fork. MIT licensed, same as Godot Engine.                  */
/**************************************************************************/

#include "register_types.h"

#ifdef TOOLS_ENABLED
#include "agent_cli.h"
#endif
#include "agent_logger.h"
#include "agent_runner.h"

#include "core/io/dir_access.h"
#include "core/object/class_db.h"
#include "core/os/os.h"
#include "scene/main/scene_tree.h"

#ifdef TOOLS_ENABLED
#include "agent_activity.h"
#include "agent_server.h"
#include "editor/plugins/editor_plugin.h"
#endif

static bool _has_arg(const String &p_prefix) {
	for (const String &a : OS::get_singleton()->get_cmdline_args()) {
		if (a == p_prefix || a.begins_with(p_prefix + "=")) {
			return true;
		}
	}
	return false;
}

void initialize_agent_module(ModuleInitializationLevel p_level) {
	if (p_level == MODULE_INITIALIZATION_LEVEL_CORE) {
#ifdef TOOLS_ENABLED
		if (agent_cli_requested()) {
			agent_cli_run(); // does not return
		}
		if (_has_arg("--agent-daemon")) {
			String dir = OS::get_singleton()->get_cwd().path_join(".godot");
			DirAccess::make_dir_recursive_absolute(dir);
			agent_daemon_detach_stdio(dir.path_join("agent_daemon.log"));
		}
#endif
		if (_has_arg("--agent") || _has_arg("--agent-port") || _has_arg("--agent-run") || _has_arg("--agent-daemon")) {
			OS::get_singleton()->add_logger(memnew(AgentLogger));
		}
		if (_has_arg("--agent")) {
			agent_take_stdout(); // keep the MCP stream clean from the first line
		}
	} else if (p_level == MODULE_INITIALIZATION_LEVEL_SCENE) {
		String spec = AgentRunner::spec_path_from_cmdline();
		if (!spec.is_empty()) {
			AgentRunner::early_init(spec);
			SceneTree::add_idle_callback(&AgentRunner::idle_callback);
		}
	}
#ifdef TOOLS_ENABLED
	else if (p_level == MODULE_INITIALIZATION_LEVEL_EDITOR) {
		GDREGISTER_ABSTRACT_CLASS(AgentJob);
		GDREGISTER_CLASS(AgentServer);
		GDREGISTER_CLASS(AgentActivityDock);
		if (AgentServer::is_requested()) {
			EditorPlugins::add_by_type<AgentServer>();
		}
	}
#endif
}

void uninitialize_agent_module(ModuleInitializationLevel p_level) {
	if (p_level == MODULE_INITIALIZATION_LEVEL_SCENE) {
		AgentRunner::cleanup();
	}
}
