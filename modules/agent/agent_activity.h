/**************************************************************************/
/*  agent_activity.h                                                      */
/**************************************************************************/
/* Godot Agent fork. MIT licensed, same as Godot Engine.                  */
/**************************************************************************/

#pragma once

#include "core/variant/array.h"
#include "core/variant/dictionary.h"
#include "scene/gui/box_container.h"

class AgentTools;
class ItemList;
class Label;
class Button;
class CheckBox;

// What the agent did, newest last. Kept in memory for the dock and the
// logs tool, and appended to res://.godot/agent/activity.jsonl.
class AgentActivity {
public:
	static void record(const String &p_tool, const Dictionary &p_args, const Dictionary &p_out);
	static Array get_entries(int p_limit, bool p_include_reads);
	static uint64_t get_version();
	static void mark_undone(int64_t p_id);
	static void clear();
	static bool is_mutating(const String &p_tool);
};

// The "AI" dock: a list of the agent's changes with an undo button, so the
// person sitting at the editor can see and revert what it did.
class AgentActivityDock : public VBoxContainer {
	GDCLASS(AgentActivityDock, VBoxContainer);

	AgentTools *tools = nullptr;
	ItemList *list = nullptr;
	Label *status = nullptr;
	CheckBox *show_reads = nullptr;
	Button *undo_button = nullptr;
	uint64_t shown_version = (uint64_t)-1;

	void _refresh();
	void _undo_last();
	void _clear();

protected:
	void _notification(int p_what);
	static void _bind_methods();

public:
	String undo_last(); // also used by tests through editor_eval
	int get_entry_count();
	void set_tools(AgentTools *p_tools) { tools = p_tools; }
	AgentActivityDock();
};
