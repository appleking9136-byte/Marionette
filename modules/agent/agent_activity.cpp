/**************************************************************************/
/*  agent_activity.cpp                                                    */
/**************************************************************************/
/* Godot Agent fork. MIT licensed, same as Godot Engine.                  */
/**************************************************************************/

#include "agent_activity.h"

#include "agent_tools.h"

#include "core/config/project_settings.h"
#include "core/object/callable_mp.h"
#include "core/object/class_db.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/json.h"
#include "core/os/os.h"
#include "core/os/time.h"
#include "editor/editor_data.h"
#include "editor/editor_node.h"
#include "editor/settings/editor_settings.h"
#include "editor/editor_string_names.h"
#include "scene/scene_string_names.h"
#include "editor/editor_undo_redo_manager.h"
#include "scene/gui/button.h"
#include "scene/gui/check_box.h"
#include "scene/gui/item_list.h"
#include "scene/gui/label.h"

namespace {
// The dock speaks Chinese when the editor language is Chinese, else English.
bool _zh() {
	if (!EditorSettings::get_singleton()) {
		return false;
	}
	return String(EDITOR_GET("interface/editor/editor_language")).begins_with("zh");
}
String L(const char *p_en, const char *p_zh) {
	return _zh() ? String::utf8(p_zh) : String(p_en);
}
Array g_entries;
uint64_t g_version = 0;
int64_t g_next_id = 1;
const int MAX_ENTRIES = 500;
} // namespace

bool AgentActivity::is_mutating(const String &p_tool) {
	return p_tool == "file_write" || p_tool == "scene_create" || p_tool == "scene_edit" || p_tool == "undo" || p_tool == "editor_eval" || (p_tool.begins_with("project_") && p_tool != "project_info" && p_tool != "project_query");
}

static String _target_of(const Dictionary &p_args) {
	static const char *keys[] = { "scene", "path", "node", "class", "name", nullptr };
	for (int i = 0; keys[i]; i++) {
		if (p_args.has(keys[i]) && p_args[keys[i]].get_type() == Variant::STRING) {
			return p_args[keys[i]];
		}
	}
	return String();
}

static String _summary_of(const String &p_tool, const Dictionary &p_out) {
	if (p_out.has("error")) {
		return String("error: ") + String(p_out["error"]).left(100);
	}
	if (p_out.has("_job")) {
		return "started";
	}
	if (p_out.has("changes") && p_out["changes"].get_type() == Variant::ARRAY) {
		return vformat("%d change(s)", Array(p_out["changes"]).size());
	}
	if (p_out.has("diff") && p_out["diff"].get_type() == Variant::ARRAY) {
		return vformat("%d hunk(s)", Array(p_out["diff"]).size());
	}
	if ((bool)p_out.get("created", false)) {
		return "created";
	}
	if (p_out.has("count")) {
		return vformat("%d match(es)", (int)p_out["count"]);
	}
	return String();
}

void AgentActivity::record(const String &p_tool, const Dictionary &p_args, const Dictionary &p_out) {
	Dictionary e;
	e["id"] = g_next_id++;
	e["time"] = Time::get_singleton()->get_time_string_from_system();
	e["tool"] = p_tool;
	String target = _target_of(p_args);
	if (!target.is_empty()) {
		e["target"] = target;
	}
	e["ok"] = !p_out.has("error");
	String s = _summary_of(p_tool, p_out);
	if (!s.is_empty()) {
		e["summary"] = s;
	}
	bool mut = is_mutating(p_tool);
	e["mutating"] = mut;
	if (mut && !p_out.has("error") && (p_tool == "file_write" || p_tool == "scene_edit" || p_tool == "scene_create")) {
		String path = p_tool == "scene_edit" ? String(p_args.get("scene", "")) : String(p_args.get("path", ""));
		if (!path.is_empty() && !(bool)p_args.get("dry_run", false)) {
			e["undo_path"] = path;
			e["live"] = (bool)p_out.get("live", false);
		}
	}
	g_entries.push_back(e);
	if (g_entries.size() > MAX_ENTRIES) {
		g_entries.remove_at(0);
	}
	g_version++;

	if (mut || p_tool == "run_game" || p_tool == "game_start") {
		String dir = ProjectSettings::get_singleton()->globalize_path("res://.godot/agent");
		DirAccess::make_dir_recursive_absolute(dir);
		String path = dir.path_join("activity.jsonl");
		Ref<FileAccess> f = FileAccess::open(path, FileAccess::exists(path) ? FileAccess::READ_WRITE : FileAccess::WRITE);
		if (f.is_valid()) {
			f->seek_end();
			Dictionary line = e.duplicate();
			line["date"] = Time::get_singleton()->get_date_string_from_system();
			if (p_tool == "editor_eval" || p_tool.begins_with("project_")) {
				line["args"] = p_args; // the code itself, so a run can be replayed
			}
			f->store_line(JSON::stringify(line));
		}
	}
}

Array AgentActivity::get_entries(int p_limit, bool p_include_reads) {
	Array out;
	for (int i = g_entries.size() - 1; i >= 0 && out.size() < p_limit; i--) {
		Dictionary e = g_entries[i];
		if (p_include_reads || (bool)e["mutating"]) {
			out.push_back(e);
		}
	}
	return out;
}

uint64_t AgentActivity::get_version() {
	return g_version;
}

void AgentActivity::mark_undone(int64_t p_id) {
	for (int i = 0; i < g_entries.size(); i++) {
		Dictionary e = g_entries[i];
		if ((int64_t)e["id"] == p_id) {
			e["undone"] = true;
			g_version++;
			return;
		}
	}
}

void AgentActivity::clear() {
	g_entries.clear();
	g_version++;
}

/* ---- dock --------------------------------------------------------------- */

void AgentActivityDock::_bind_methods() {
	ClassDB::bind_method(D_METHOD("undo_last"), &AgentActivityDock::undo_last);
	ClassDB::bind_method(D_METHOD("get_entry_count"), &AgentActivityDock::get_entry_count);
}

int AgentActivityDock::get_entry_count() {
	if (shown_version != AgentActivity::get_version()) {
		_refresh();
	}
	return list->get_item_count();
}

void AgentActivityDock::_refresh() {
	shown_version = AgentActivity::get_version();
	list->clear();
	Array es = AgentActivity::get_entries(300, show_reads->is_pressed());
	bool can_undo = false;
	for (int i = 0; i < es.size(); i++) {
		Dictionary e = es[i];
		String text = String(e["time"]) + "   " + String(e["tool"]);
		if (e.has("target")) {
			text += "   " + String(e["target"]);
		}
		if (e.has("summary")) {
			text += "   · " + String(e["summary"]);
		}
		bool undone = e.get("undone", false);
		if (undone) {
			text += L("   (undone)", "   （已撤销）");
		}
		int idx = list->add_item(text);
		if (!(bool)e["ok"]) {
			list->set_item_custom_fg_color(idx, get_theme_color(SNAME("error_color"), EditorStringName(Editor)));
		} else if (undone || !(bool)e["mutating"]) {
			list->set_item_custom_fg_color(idx, get_theme_color(SNAME("font_disabled_color"), EditorStringName(Editor)));
		}
		if (e.has("undo_path") && !undone) {
			can_undo = true;
		}
	}
	undo_button->set_disabled(!can_undo);
}

String AgentActivityDock::undo_last() {
	if (!tools) {
		return "agent tools not running";
	}
	Array es = AgentActivity::get_entries(MAX_ENTRIES, false);
	for (int i = 0; i < es.size(); i++) {
		Dictionary e = es[i];
		if (!e.has("undo_path") || (bool)e.get("undone", false)) {
			continue;
		}
		String path = e["undo_path"];
		// In an open scene the newest step may be the person's own edit;
		// never undo that from here.
		if (EditorNode::get_singleton()) {
			EditorData &ed = EditorNode::get_editor_data();
			int idx = ed.get_edited_scene_from_path(path);
			if (idx >= 0) {
				UndoRedo *u = EditorUndoRedoManager::get_singleton()->get_history_undo_redo(ed.get_scene_history_id(idx));
				if (!u || !u->get_current_action_name().begins_with("AI:")) {
					String msg = vformat(L("The newest step in %s is not the AI's. Use Ctrl+Z for your own edits.", "%s 里最新的一步不是 AI 做的，你自己的改动请用 Ctrl+Z 撤销。"), path.get_file());
					status->set_text(msg);
					return msg;
				}
			}
		}
		Dictionary a;
		a["path"] = path;
		Dictionary r = tools->call("undo", a);
		if (r.has("error")) {
			String msg = L("Undo failed: ", "撤销失败：") + String(r["error"]);
			status->set_text(msg);
			return msg;
		}
		AgentActivity::mark_undone(e["id"]);
		status->set_text(vformat(L("Undid %s on %s", "已撤销 %s（%s）"), String(e["tool"]), path.get_file()));
		return "ok";
	}
	status->set_text(L("Nothing to undo.", "没有可撤销的 AI 改动。"));
	return "nothing to undo";
}

void AgentActivityDock::_undo_last() {
	undo_last();
}

void AgentActivityDock::_clear() {
	AgentActivity::clear();
	status->set_text("");
}

void AgentActivityDock::_notification(int p_what) {
	switch (p_what) {
		case NOTIFICATION_READY: {
			set_process(true);
		} break;
		case NOTIFICATION_PROCESS: {
			if (shown_version != AgentActivity::get_version() && is_visible_in_tree()) {
				_refresh();
			}
		} break;
		case NOTIFICATION_VISIBILITY_CHANGED: {
			if (is_visible_in_tree()) {
				_refresh();
			}
		} break;
	}
}

AgentActivityDock::AgentActivityDock() {
	set_name("AgentActivity");
	HBoxContainer *bar = memnew(HBoxContainer);
	add_child(bar);
	undo_button = memnew(Button);
	undo_button->set_text(L("Undo last AI change", "撤销上一次 AI 改动"));
	undo_button->connect(SceneStringName(pressed), callable_mp(this, &AgentActivityDock::_undo_last));
	bar->add_child(undo_button);
	Button *clear = memnew(Button);
	clear->set_text(L("Clear", "清空"));
	clear->set_flat(true);
	clear->connect(SceneStringName(pressed), callable_mp(this, &AgentActivityDock::_clear));
	bar->add_child(clear);
	show_reads = memnew(CheckBox);
	show_reads->set_text(L("Show reads", "显示读取操作"));
	show_reads->connect(SceneStringName(toggled), callable_mp(this, &AgentActivityDock::_refresh).unbind(1));
	bar->add_child(show_reads);
	status = memnew(Label);
	status->set_h_size_flags(SIZE_EXPAND_FILL);
	status->set_text_overrun_behavior(TextServer::OVERRUN_TRIM_ELLIPSIS);
	bar->add_child(status);
	list = memnew(ItemList);
	list->set_v_size_flags(SIZE_EXPAND_FILL);
	list->set_custom_minimum_size(Size2(0, 120));
	add_child(list);
}
