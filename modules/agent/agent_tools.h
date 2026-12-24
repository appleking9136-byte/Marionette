/**************************************************************************/
/*  agent_tools.h                                                         */
/**************************************************************************/
/* Godot Agent fork. MIT licensed, same as Godot Engine.                  */
/* The MCP tool set. Every tool takes and returns plain JSON.             */
/**************************************************************************/

#pragma once

#include "core/variant/array.h"
#include "core/variant/dictionary.h"
#include "core/templates/hash_map.h"
#include "core/object/ref_counted.h"

class Node;
class EditorUndoRedoManager;
class AgentGameSession;

// Drops what an agent rarely needs (hints, empty fields, long logs).
Dictionary agent_brief(const Dictionary &p_result);

class AgentTools {
	Array tool_list;

	Dictionary _project_info(const Dictionary &a);
	Dictionary _fs_list(const Dictionary &a);
	Dictionary _file_read(const Dictionary &a);
	Dictionary _file_write(const Dictionary &a);
	Dictionary _fs_scan(const Dictionary &a);
	Dictionary _scene_tree(const Dictionary &a);
	Dictionary _scene_create(const Dictionary &a);
	Dictionary _scene_edit(const Dictionary &a);
	Dictionary _node_inspect(const Dictionary &a);
	Dictionary _script_check(const Dictionary &a);
	Dictionary _api(const Dictionary &a);
	Dictionary _run_game(const Dictionary &a);
	Dictionary _scene_preview(const Dictionary &a);
	Dictionary _project_query(const Dictionary &a);
	Dictionary _logs(const Dictionary &a);
	Dictionary _editor_eval(const Dictionary &a);
	Dictionary _guide(const Dictionary &a);
	Dictionary _dispatch(const String &p_name, const Dictionary &p_args);
	Dictionary _project_tool(const String &p_name, const Dictionary &a);
	bool _is_builtin(const String &p_name) const;

	Dictionary _undo(const Dictionary &a);
	Dictionary _game_start(const Dictionary &a);
	Dictionary _game_step(const Dictionary &a);
	Dictionary _game_stop(const Dictionary &a);

	struct Backup {
		bool existed = false;
		Vector<uint8_t> data;
	};
	HashMap<String, Vector<Backup>> undo_stack;
	HashMap<String, Vector<Backup>> redo_stack;
	void push_backup(const String &p_path);

	HashMap<String, Ref<AgentGameSession>> sessions;
	String last_session;
	Ref<AgentGameSession> _find_session(const Dictionary &a, String &r_err);
	String _game_args(const Dictionary &a, const String &p_spec_path, List<String> &r_args, String &r_mode, String &r_note, String &r_scene);

	Array *rec = nullptr;
	Array *live_rec = nullptr; // where _apply_op records what it changed, when set
	String _apply_op(Node *p_root, const Dictionary &p_op);
	String _apply_op_live(Node *p_root, const Dictionary &p_op, EditorUndoRedoManager *p_ur);
	Dictionary _scene_edit_live(const Dictionary &a, const String &p_path);
	Dictionary _save_scene(Node *p_root, const String &p_path);

public:
	String revision_of(const String &p_path);
	bool has_live_sessions();
	static Dictionary check_gdscript(const String &p_source, const String &p_path);

	String get_guide() const;
	Array get_tool_list();
	Array project_tool_specs(Array *r_errors);
	Dictionary call(const String &p_name, const Dictionary &p_args);

	AgentTools();
	~AgentTools();
};
