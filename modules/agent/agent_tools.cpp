/**************************************************************************/
/*  agent_tools.cpp                                                       */
/**************************************************************************/
/* Godot Agent fork. MIT licensed, same as Godot Engine.                  */
/**************************************************************************/

#include "agent_tools.h"

#include "agent_activity.h"
#include "agent_channel.h"
#include "agent_json.h"
#include "agent_logger.h"
#include "agent_server.h"

#include "core/config/project_settings.h"
#include "core/crypto/crypto_core.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/json.h"
#include "core/io/tcp_server.h"
#include "core/crypto/crypto.h"
#include "core/io/resource_loader.h"
#include "core/io/resource_uid.h"
#include "core/io/resource_saver.h"
#include "core/object/class_db.h"
#include "core/object/script_language.h"
#include "core/os/os.h"
#include "core/variant/variant_utility.h"
#include "core/version.h"
#include "editor/doc/doc_tools.h"
#include "editor/doc/editor_help.h"
#include "editor/editor_interface.h"
#include "editor/editor_node.h"
#include "editor/editor_data.h"
#include "editor/editor_undo_redo_manager.h"
#include "editor/file_system/editor_file_system.h"
#include "modules/gdscript/gdscript.h"
#include "modules/gdscript/gdscript_analyzer.h"
#include "modules/gdscript/gdscript_parser.h"
#include "modules/gdscript/gdscript_warning.h"
#include "core/string/regex.h"
#include "scene/main/node.h"
#include "scene/resources/packed_scene.h"
#include "servers/display/display_server.h"

#include "agent_tool_specs.inc"

static Dictionary _err(const String &p_msg) {
	Dictionary d;
	d["error"] = p_msg;
	return d;
}

static bool _is_project_path(const String &p_path) {
	return p_path.begins_with("res://") && !p_path.contains("/../") && !p_path.ends_with("/..");
}

static String _type_name(const PropertyInfo &p_pi) {
	if (p_pi.type == Variant::OBJECT) {
		return p_pi.class_name.is_empty() ? String("Object") : String(p_pi.class_name);
	}
	if (p_pi.type == Variant::NIL) {
		return (p_pi.usage & PROPERTY_USAGE_NIL_IS_VARIANT) ? "Variant" : "void";
	}
	if (p_pi.type == Variant::INT && (p_pi.usage & (PROPERTY_USAGE_CLASS_IS_ENUM | PROPERTY_USAGE_CLASS_IS_BITFIELD)) && !p_pi.class_name.is_empty()) {
		return String(p_pi.class_name);
	}
	if (p_pi.type == Variant::ARRAY && p_pi.hint == PROPERTY_HINT_ARRAY_TYPE && !p_pi.hint_string.is_empty()) {
		return "Array[" + p_pi.hint_string + "]";
	}
	return Variant::get_type_name(p_pi.type);
}


/* ---- revisions: optimistic concurrency between the agent and a person -- */

static bool _is_open_in_editor(const String &p_path) {
	return EditorNode::get_singleton() && EditorNode::get_editor_data().get_edited_scene_from_path(p_path) >= 0;
}

// A short token that changes whenever the thing changes. For a scene open in
// the editor it follows the editor's undo history (so unsaved edits by a
// person count); for anything else it is a hash of the file on disk.
String AgentTools::revision_of(const String &p_path) {
	if (_is_open_in_editor(p_path)) {
		EditorData &ed = EditorNode::get_editor_data();
		int idx = ed.get_edited_scene_from_path(p_path);
		UndoRedo *u = EditorUndoRedoManager::get_singleton()->get_history_undo_redo(ed.get_scene_history_id(idx));
		uint64_t v = u ? u->get_version() : 0;
		return vformat("e%d.%d", ed.get_scene_history_id(idx), (int64_t)v);
	}
	if (!FileAccess::exists(p_path)) {
		return "none";
	}
	return FileAccess::get_md5(p_path).substr(0, 12);
}

// Returns an error dictionary when the caller's if_revision is stale.
static Dictionary _check_revision(AgentTools *p_tools, const Dictionary &a, const String &p_path) {
	if (!a.has("if_revision")) {
		return Dictionary();
	}
	String want = a["if_revision"];
	String now = p_tools->revision_of(p_path);
	if (want == now) {
		return Dictionary();
	}
	Dictionary r = _err("conflict: " + p_path + " changed since you read it (someone edited it, or another call did). Nothing was written. Read it again, then retry with the new revision.");
	r["conflict"] = true;
	r["revision"] = now;
	return r;
}

// A scene as the agent should see it: the editor's live copy when open there
// (with any unsaved changes a person made), otherwise the file.
static Ref<PackedScene> _scene_for_read(const String &p_path, bool &r_live, bool &r_unsaved) {
	r_live = false;
	r_unsaved = false;
	if (_is_open_in_editor(p_path)) {
		EditorData &ed = EditorNode::get_editor_data();
		int idx = ed.get_edited_scene_from_path(p_path);
		Node *root = ed.get_edited_scene_root(idx);
		if (root) {
			Ref<PackedScene> ps;
			ps.instantiate();
			if (ps->pack(root) == OK) {
				r_live = true;
				r_unsaved = EditorUndoRedoManager::get_singleton()->is_history_unsaved(ed.get_scene_history_id(idx));
				return ps;
			}
		}
	}
	return ResourceLoader::load(p_path, "PackedScene", ResourceLoader::CACHE_MODE_IGNORE);
}

// Line-level summary of a text change: where it starts and how many lines
// went out and came in. Cheap (common prefix/suffix), good enough to verify.
static Dictionary _text_diff(const String &p_old, const String &p_new) {
	PackedStringArray a = p_old.split("\n");
	PackedStringArray b = p_new.split("\n");
	int pre = 0;
	while (pre < a.size() && pre < b.size() && a[pre] == b[pre]) {
		pre++;
	}
	int suf = 0;
	while (suf < a.size() - pre && suf < b.size() - pre && a[a.size() - 1 - suf] == b[b.size() - 1 - suf]) {
		suf++;
	}
	Dictionary d;
	int removed = a.size() - pre - suf;
	int added = b.size() - pre - suf;
	if (removed == 0 && added == 0) {
		d["unchanged"] = true;
		return d;
	}
	d["at_line"] = pre + 1;
	d["removed"] = removed;
	d["added"] = added;
	return d;
}

/* ---------------------------------------------------------------------- */

String AgentTools::get_guide() const {
	return String(
			"Godot Agent: this editor is built to be driven by AI. Everything is JSON.\n"
			"- Paths: project files are res://...; node paths are relative to the scene root, '.' is the root.\n"
			"- Values you send: JSON numbers/bools/strings; vectors and colors as arrays ([1,2,3], [r,g,b,a]); colors also as \"#rrggbb\"; "
			"any Godot literal as a string (\"Transform3D(...)\", \"Vector2i(4, 4)\"); resources as \"res://path\".\n"
			"- Values you get: native JSON where possible, otherwise Godot literals such as \"Vector3(1, 2, 3)\". Resources come back as their res:// path.\n"
			"- Files stay in the standard Godot formats, so a person can open the project in stock Godot 4.\n"
			"- Typical loop: api (check names) -> file_write / scene_edit -> script_check -> run_game with evals and screenshots -> read errors -> fix.\n"
			"- To play or debug interactively: game_start (paused at frame 1) -> game_step with inputs, until, evals, screenshot -> repeat -> game_stop. Time only moves inside game_step.\n"
			"- evals use Godot's Expression language with the scene root as self: get_node('Player').position, get_tree().get_nodes_in_group('enemies').size(). Engine singletons (Input, Engine) are not reachable there; put a helper method on a node instead.\n"
			"- Frames are drawn frames at the fixed fps (60 frames = 1 second at fps 60). A screenshot shows exactly the frame the evals were read on.\n"
			"- Revisions: reads return a revision; pass it back as if_revision when writing. If a person (or another agent) changed the file or the open scene in between, you get conflict:true and nothing is written. Re-read, merge, retry.\n"
			"- Writes return what changed (scene_edit: each property's old and new value; file_write: a line diff), so you rarely need to read back.\n"
			"- Results are brief by default (no empty fields, short logs). Add \"brief\": false to any call for everything.\n"
			"- From a shell: godot --agent-call <tool> '{json}' prints the same result; it attaches to the open editor or starts a background one.\n"
			"- Every change you make can be reverted with the undo tool. A scene open in the editor is edited live as one undo step, so a person working there keeps their work.\n"
			"- run_game is deterministic: same seed, inputs and frames give the same result. Use evals to assert state instead of judging pixels.\n"
			"- After adding binary assets (models, textures, audio) call fs_scan so they get imported before use.\n"
			"- editor_eval runs arbitrary GDScript in the editor when no tool fits.\n");
}

Dictionary AgentTools::_guide(const Dictionary &a) {
	Dictionary d;
	d["guide"] = get_guide();
	return d;
}

/* ---------------------------------------------------------------------- */

Dictionary AgentTools::_project_info(const Dictionary &a) {
	ProjectSettings *ps = ProjectSettings::get_singleton();
	Dictionary d;
	d["engine"] = String(GODOT_VERSION_FULL_CONFIG);
	d["agent_version"] = "0.5.0";
	{
		Array perr;
		Array specs = project_tool_specs(&perr);
		if (!specs.is_empty()) {
			Array names;
			for (int i = 0; i < specs.size(); i++) {
				names.push_back(Dictionary(specs[i])["name"]);
			}
			d["project_tools"] = names;
		}
		if (!perr.is_empty()) {
			d["project_tool_errors"] = perr;
		}
	}
	d["project_name"] = ps->get_setting("application/config/name", "");
	d["project_dir"] = ps->globalize_path("res://");
	d["main_scene"] = ps->get_setting("application/run/main_scene", "");
	d["rendering_method"] = ps->get_setting("rendering/renderer/rendering_method", "");
	d["os"] = OS::get_singleton()->get_name();

	Dictionary autoloads;
	Array actions;
	List<PropertyInfo> props;
	ps->get_property_list(&props);
	for (const PropertyInfo &pi : props) {
		String n = pi.name;
		if (n.begins_with("autoload/")) {
			autoloads[n.get_slicec('/', 1)] = String(ps->get_setting(n)).trim_prefix("*");
		} else if (n.begins_with("input/") && !n.begins_with("input/ui_")) {
			actions.push_back(n.get_slicec('/', 1));
		}
	}
	d["autoloads"] = autoloads;
	d["input_actions"] = actions;

	Array modes;
	modes.push_back("headless");
	bool has_offscreen = false;
	for (int i = 0; i < DisplayServer::get_create_function_count(); i++) {
		if (String(DisplayServer::get_create_function_name(i)) == "offscreen") {
			has_offscreen = true;
		}
	}
	if (has_offscreen) {
		modes.push_back("offscreen");
	}
	bool desktop = OS::get_singleton()->get_name() != "Linux" || OS::get_singleton()->has_environment("DISPLAY") || OS::get_singleton()->has_environment("WAYLAND_DISPLAY");
	if (desktop) {
		modes.push_back("window");
	}
	d["run_modes"] = modes;
	d["editor_display"] = DisplayServer::get_singleton() ? DisplayServer::get_singleton()->get_name() : String("none");
	if (EditorInterface::get_singleton()) {
		Array open;
		for (const String &s : EditorInterface::get_singleton()->get_open_scenes()) {
			if (!s.is_empty()) {
				open.push_back(s);
			}
		}
		d["open_scenes"] = open;
		Node *edited = EditorInterface::get_singleton()->get_edited_scene_root();
		d["edited_scene"] = edited ? edited->get_scene_file_path() : String();
	}
	if (AgentLogger::get_singleton()) {
		d["log_seq"] = (int64_t)AgentLogger::get_singleton()->get_last_seq();
	}
	return d;
}

/* ---------------------------------------------------------------------- */

static void _fs_walk(EditorFileSystemDirectory *p_dir, bool p_recursive, const PackedStringArray &p_types, int p_max, Array &r_files, Array &r_dirs) {
	for (int i = 0; i < p_dir->get_file_count() && r_files.size() < p_max; i++) {
		String type = p_dir->get_file_type(i);
		if (!p_types.is_empty() && !p_types.has(type)) {
			continue;
		}
		Dictionary f;
		f["path"] = p_dir->get_file_path(i);
		f["type"] = type;
		r_files.push_back(f);
	}
	for (int i = 0; i < p_dir->get_subdir_count(); i++) {
		EditorFileSystemDirectory *sd = p_dir->get_subdir(i);
		r_dirs.push_back(sd->get_path());
		if (p_recursive && r_files.size() < p_max) {
			_fs_walk(sd, true, p_types, p_max, r_files, r_dirs);
		}
	}
}

Dictionary AgentTools::_fs_list(const Dictionary &a) {
	String dir = a.get("dir", "res://");
	EditorFileSystem *efs = EditorFileSystem::get_singleton();
	if (!efs) {
		return _err("editor file system not available");
	}
	EditorFileSystemDirectory *d = (dir == "res://" || dir == "res:///") ? efs->get_filesystem() : efs->get_filesystem_path(dir);
	if (!d) {
		return _err("no such directory in the index: " + dir + " (call fs_scan if you just created it)");
	}
	PackedStringArray types;
	Array ta = a.get("types", Array());
	for (int i = 0; i < ta.size(); i++) {
		types.push_back(ta[i]);
	}
	int max = a.get("max", 1000);
	Array files, dirs;
	_fs_walk(d, a.get("recursive", true), types, max, files, dirs);
	Dictionary r;
	r["files"] = files;
	r["dirs"] = dirs;
	r["truncated"] = files.size() >= max;
	r["scanning"] = efs->is_scanning();
	return r;
}

/* ---------------------------------------------------------------------- */

Dictionary AgentTools::_file_read(const Dictionary &a) {
	String path = a.get("path", "");
	if (!path.begins_with("res://") && !path.begins_with("user://")) {
		return _err("path must start with res:// or user://");
	}
	Error err;
	String text = FileAccess::get_file_as_string(path, &err);
	if (err != OK) {
		return _err("cannot read " + path);
	}
	PackedStringArray lines = text.split("\n");
	int from = MAX(1, (int)a.get("from_line", 1));
	int max = a.get("max_lines", 0);
	Dictionary r;
	r["path"] = path;
	r["revision"] = revision_of(path);
	r["total_lines"] = lines.size();
	if (from == 1 && max <= 0) {
		r["content"] = text;
	} else {
		int to = max > 0 ? MIN(lines.size(), from - 1 + max) : lines.size();
		PackedStringArray part;
		for (int i = from - 1; i < to; i++) {
			part.push_back(lines[i]);
		}
		r["from_line"] = from;
		r["content"] = String("\n").join(part);
	}
	return r;
}

Dictionary AgentTools::_file_write(const Dictionary &a) {
	String path = a.get("path", "");
	if (!_is_project_path(path)) {
		return _err("path must be inside res://");
	}
	if (path.begins_with("res://.godot/")) {
		return _err("res://.godot/ is the engine's cache; do not write there");
	}
	String content = a.get("content", "");
	{
		Dictionary c = _check_revision(this, a, path);
		if (!c.is_empty()) {
			return c;
		}
	}
	bool existed = FileAccess::exists(path);
	String old_text = existed ? FileAccess::get_file_as_string(path) : String();
	String dir = path.get_base_dir();
	if (!DirAccess::exists(dir)) {
		Error derr = DirAccess::make_dir_recursive_absolute(ProjectSettings::get_singleton()->globalize_path(dir));
		if (derr != OK) {
			return _err("cannot create folder " + dir);
		}
	}
	push_backup(path);
	Ref<FileAccess> f = FileAccess::open(path, FileAccess::WRITE);
	if (f.is_null()) {
		return _err("cannot write " + path);
	}
	f->store_string(content);
	f->close();

	Dictionary r;
	r["path"] = path;
	r["undo"] = "undo tool with this path restores the previous version";
	r["bytes"] = content.utf8().length();
	if (existed) {
		r["diff"] = _text_diff(old_text, content);
	} else {
		r["created"] = true;
	}

	String ext = path.get_extension().to_lower();
	if (ext == "gd") {
		Dictionary chk = check_gdscript(content, path);
		r["errors"] = chk["errors"];
		r["warnings"] = chk["warnings"];
		Ref<Script> cached = ResourceCache::get_ref(path);
		if (cached.is_valid()) {
			cached->set_source_code(content);
			cached->reload(true);
		}
	} else if (ext == "tscn" || ext == "tres" || ext == "gdshader") {
		Error lerr;
		Ref<Resource> res = ResourceLoader::load(path, "", ResourceLoader::CACHE_MODE_IGNORE, &lerr);
		if (res.is_null()) {
			Array errs;
			errs.push_back(vformat("The file was written but does not load (error %d). Check its syntax.", lerr));
			r["errors"] = errs;
		}
	}
	if (EditorFileSystem::get_singleton()) {
		EditorFileSystem::get_singleton()->update_file(path);
	}
	if (ext == "tscn" && EditorNode::get_singleton() && EditorInterface::get_singleton()->get_open_scenes().has(path)) {
		EditorNode::get_singleton()->reload_scene(path);
	}
	r["revision"] = revision_of(path);
	return r;
}

/* ---------------------------------------------------------------------- */

class AgentScanJob : public AgentJob {
	GDSOFTCLASS(AgentScanJob, AgentJob);

public:
	uint64_t start_seq = 0;
	uint64_t start_msec = 0;
	uint64_t timeout_msec = 600000;
	int frames = 0;

	bool poll(Dictionary &r_result) override {
		frames++;
		EditorFileSystem *efs = EditorFileSystem::get_singleton();
		bool busy = efs && (efs->is_scanning() || efs->is_importing());
		bool timed_out = OS::get_singleton()->get_ticks_msec() - start_msec > timeout_msec;
		if ((busy || frames < 3) && !timed_out) {
			return false;
		}
		PackedStringArray kinds;
		kinds.push_back("error");
		kinds.push_back("warning");
		r_result["done"] = !busy;
		if (timed_out && busy) {
			r_result["error"] = "timed out while importing";
		}
		r_result["seconds"] = (OS::get_singleton()->get_ticks_msec() - start_msec) / 1000.0;
		r_result["problems"] = AgentLogger::get_singleton() ? AgentLogger::get_singleton()->get_entries(start_seq, kinds, 100) : Array();
		return true;
	}
};

Dictionary AgentTools::_fs_scan(const Dictionary &a) {
	EditorFileSystem *efs = EditorFileSystem::get_singleton();
	if (!efs) {
		return _err("editor file system not available");
	}
	Ref<AgentScanJob> job;
	job.instantiate();
	job->start_seq = AgentLogger::get_singleton() ? AgentLogger::get_singleton()->get_last_seq() : 0;
	job->start_msec = OS::get_singleton()->get_ticks_msec();
	job->timeout_msec = (uint64_t)((double)a.get("timeout_s", 600.0) * 1000.0);
	if (!efs->is_scanning()) {
		efs->scan_changes();
	}
	Dictionary d;
	d["_job"] = job;
	return d;
}

/* ---------------------------------------------------------------------- */

Dictionary AgentTools::_scene_tree(const Dictionary &a) {
	String path = a.get("scene", "");
	bool live = false, unsaved = false;
	Ref<PackedScene> ps = _scene_for_read(path, live, unsaved);
	if (ps.is_null()) {
		return _err("cannot load scene " + path);
	}
	Ref<SceneState> st = ps->get_state();
	int max_depth = a.get("max_depth", -1);
	bool want_props = a.get("properties", true);
	Array nodes;
	for (int i = 0; i < st->get_node_count(); i++) {
		NodePath np = st->get_node_path(i);
		String sp = String(np);
		int depth = sp == "." ? 0 : sp.get_slice_count("/");
		if (max_depth >= 0 && depth > max_depth) {
			continue;
		}
		Dictionary n;
		n["path"] = sp;
		String type = st->get_node_type(i);
		if (!type.is_empty()) {
			n["type"] = type;
		}
		Ref<PackedScene> inst = st->get_node_instance(i);
		if (inst.is_valid()) {
			n["instance"] = inst->get_path();
		}
		Vector<StringName> groups = st->get_node_groups(i);
		if (!groups.is_empty()) {
			Array g;
			for (const StringName &s : groups) {
				g.push_back(String(s));
			}
			n["groups"] = g;
		}
		Dictionary props;
		for (int p = 0; p < st->get_node_property_count(i); p++) {
			String pn = st->get_node_property_name(i, p);
			Variant pv = st->get_node_property_value(i, p);
			if (pn == "script") {
				n["script"] = agent_to_json(pv);
				continue;
			}
			if (pn == "editor_description") {
				n["note"] = pv; // design intent, always shown
				continue;
			}
			if (want_props) {
				props[pn] = agent_to_json(pv);
			}
		}
		if (want_props && !props.is_empty()) {
			n["props"] = props;
		}
		nodes.push_back(n);
	}
	Array conns;
	for (int i = 0; i < st->get_connection_count(); i++) {
		Dictionary c;
		c["from"] = String(st->get_connection_source(i));
		c["signal"] = String(st->get_connection_signal(i));
		c["to"] = String(st->get_connection_target(i));
		c["method"] = String(st->get_connection_method(i));
		conns.push_back(c);
	}
	Dictionary r;
	r["scene"] = path;
	r["nodes"] = nodes;
	r["connections"] = conns;
	Ref<SceneState> base = st->get_base_scene_state();
	if (base.is_valid()) {
		r["inherits"] = base->get_path();
	}
	r["revision"] = revision_of(path);
	if (live) {
		r["source"] = unsaved ? "editor (has unsaved changes)" : "editor";
	}
	return r;
}

/* ---------------------------------------------------------------------- */

Dictionary AgentTools::_node_inspect(const Dictionary &a) {
	String path = a.get("scene", "");
	bool live = false, unsaved = false;
	Ref<PackedScene> ps = _scene_for_read(path, live, unsaved);
	if (ps.is_null()) {
		return _err("cannot load scene " + path);
	}
	Node *root = ps->instantiate(PackedScene::GEN_EDIT_STATE_INSTANCE);
	if (!root) {
		return _err("cannot instantiate scene " + path);
	}
	String np = a.get("node", ".");
	Node *n = (np == "." || np.is_empty()) ? root : root->get_node_or_null(NodePath(np));
	if (!n) {
		memdelete(root);
		return _err("no node at " + np);
	}
	Dictionary r;
	r["node"] = np;
	r["type"] = n->get_class();
	Array chain;
	for (StringName c = n->get_class_name(); c != StringName(); c = ClassDB::get_parent_class(c)) {
		chain.push_back(String(c));
	}
	r["inherits"] = chain;
	Ref<Script> scr = n->get_script();
	if (scr.is_valid()) {
		r["script"] = scr->get_path();
	}
	Array children;
	for (int i = 0; i < n->get_child_count(); i++) {
		children.push_back(String(n->get_child(i)->get_name()));
	}
	r["children"] = children;

	Dictionary props;
	Array want = a.get("properties", Array());
	if (!want.is_empty()) {
		for (int i = 0; i < want.size(); i++) {
			bool valid = false;
			Variant v = n->get(StringName(String(want[i])), &valid);
			props[want[i]] = valid ? agent_to_json(v) : Variant("<no such property>");
		}
	} else {
		bool all = a.get("all", false);
		List<PropertyInfo> plist;
		n->get_property_list(&plist);
		for (const PropertyInfo &pi : plist) {
			if (!(pi.usage & PROPERTY_USAGE_EDITOR) || pi.type == Variant::NIL) {
				continue;
			}
			Variant v = n->get(pi.name);
			if (!all) {
				bool has_default = false;
				Variant def = ClassDB::class_get_default_property_value(n->get_class_name(), pi.name, &has_default);
				if (has_default && def == v) {
					continue;
				}
				if (!has_default && !(pi.usage & PROPERTY_USAGE_SCRIPT_VARIABLE)) {
					continue;
				}
			}
			if (all) {
				Dictionary e;
				e["type"] = _type_name(pi);
				e["value"] = agent_to_json(v);
				props[pi.name] = e;
			} else {
				props[pi.name] = agent_to_json(v);
			}
		}
	}
	r["props"] = props;
	memdelete(root);
	r["revision"] = revision_of(path);
	return r;
}

/* ---------------------------------------------------------------------- */

static Node *_resolve(Node *p_root, const String &p_path) {
	if (p_path.is_empty() || p_path == "." || p_path == String(p_root->get_name())) {
		return p_root;
	}
	return p_root->get_node_or_null(NodePath(p_path));
}

static void _set_owner_recursive(Node *p_node, Node *p_owner) {
	if (p_node != p_owner) {
		p_node->set_owner(p_owner);
	}
	// Do not descend into instanced sub-scenes: their insides belong to them.
	if (p_node != p_owner && !p_node->get_scene_file_path().is_empty()) {
		return;
	}
	for (int i = 0; i < p_node->get_child_count(); i++) {
		_set_owner_recursive(p_node->get_child(i), p_owner);
	}
}

static int _count_nodes(Node *p_node) {
	int c = 1;
	for (int i = 0; i < p_node->get_child_count(); i++) {
		c += _count_nodes(p_node->get_child(i));
	}
	return c;
}

static Dictionary _change_set(Node *p_root, Node *p_node, const StringName &p_prop, const Variant &p_old, const Variant &p_new) {
	Dictionary c;
	c["op"] = "set";
	c["node"] = String(p_root->get_path_to(p_node));
	c["prop"] = p_prop;
	c["old"] = agent_to_json(p_old);
	c["new"] = agent_to_json(p_new);
	if (p_old == p_new) {
		c["unchanged"] = true;
	}
	return c;
}

static String _did_you_mean_signal(Object *p_obj, const StringName &p_sig) {
	List<MethodInfo> sigs;
	p_obj->get_signal_list(&sigs);
	String best;
	float best_s = 0.0f;
	for (const MethodInfo &m : sigs) {
		float sc = String(p_sig).similarity(m.name);
		if (sc > best_s) {
			best_s = sc;
			best = m.name;
		}
	}
	return best_s > 0.4f ? String(" (did you mean " + best + "?)") : String();
}

String AgentTools::_apply_op(Node *p_root, const Dictionary &p_op) {
	String op = p_op.get("op", "");
	if (op == "add") {
		Node *parent = _resolve(p_root, p_op.get("parent", "."));
		if (!parent) {
			return "parent not found: " + String(p_op.get("parent", "."));
		}
		Node *n = nullptr;
		String scene = p_op.get("scene", "");
		if (!scene.is_empty()) {
			Ref<PackedScene> ps = ResourceLoader::load(scene, "PackedScene");
			if (ps.is_null()) {
				return "cannot load scene " + scene;
			}
			n = ps->instantiate(PackedScene::GEN_EDIT_STATE_INSTANCE);
			if (!n) {
				return "cannot instantiate " + scene;
			}
		} else {
			String type = p_op.get("type", "Node");
			if (ClassDB::class_exists(type)) {
				if (!ClassDB::can_instantiate(type) || !ClassDB::is_parent_class(type, "Node")) {
					return type + " is not an instantiable Node type";
				}
				n = Object::cast_to<Node>(ClassDB::instantiate(type));
			} else if (ScriptServer::is_global_class(type)) {
				String sp = ScriptServer::get_global_class_path(type);
				Ref<Script> s = ResourceLoader::load(sp);
				StringName base = ScriptServer::get_global_class_native_base(type);
				n = Object::cast_to<Node>(ClassDB::instantiate(base));
				if (n && s.is_valid()) {
					n->set_script(s);
				}
			}
			if (!n) {
				return "unknown node type " + type + " (use the api tool to check the name)";
			}
		}
		String name = p_op.get("name", "");
		if (!name.is_empty()) {
			n->set_name(name);
		}
		parent->add_child(n, true);
		int index = p_op.get("index", -1);
		if (index >= 0) {
			parent->move_child(n, index);
		}
		_set_owner_recursive(n, p_root);
		Dictionary props = p_op.get("props", Dictionary());
		Dictionary got;
		for (const KeyValue<Variant, Variant> &kv : props) {
			String e = agent_set_property(n, StringName(String(kv.key)), kv.value);
			if (!e.is_empty()) {
				return e;
			}
			got[kv.key] = agent_to_json(n->get(StringName(String(kv.key))));
		}
		if (rec) {
			Dictionary c;
			c["op"] = "add";
			c["node"] = String(p_root->get_path_to(n));
			c["type"] = n->get_class();
			if (!scene.is_empty()) {
				c["scene"] = scene;
			}
			if (!got.is_empty()) {
				c["props"] = got;
			}
			rec->push_back(c);
		}
		return String();
	} else if (op == "set") {
		Node *n = _resolve(p_root, p_op.get("node", "."));
		if (!n) {
			return "node not found: " + String(p_op.get("node", ""));
		}
		Dictionary props = p_op.get("props", Dictionary());
		for (const KeyValue<Variant, Variant> &kv : props) {
			StringName prop = String(kv.key);
			Variant old = n->get(prop);
			String e = agent_set_property(n, prop, kv.value);
			if (!e.is_empty()) {
				return e;
			}
			if (rec) {
				rec->push_back(_change_set(p_root, n, prop, old, n->get(prop)));
			}
		}
		return String();
	} else if (op == "remove") {
		Node *n = _resolve(p_root, p_op.get("node", ""));
		if (!n || n == p_root) {
			return "cannot remove " + String(p_op.get("node", "")) + (n == p_root ? " (it is the root)" : " (not found)");
		}
		if (rec) {
			Dictionary c;
			c["op"] = "remove";
			c["node"] = String(p_root->get_path_to(n));
			c["subtree_nodes"] = _count_nodes(n);
			rec->push_back(c);
		}
		n->get_parent()->remove_child(n);
		memdelete(n);
		return String();
	} else if (op == "rename") {
		Node *n = _resolve(p_root, p_op.get("node", ""));
		if (!n) {
			return "node not found: " + String(p_op.get("node", ""));
		}
		String from = String(p_root->get_path_to(n));
		n->set_name(String(p_op.get("name", "")));
		if (rec) {
			Dictionary c;
			c["op"] = "rename";
			c["node"] = from;
			c["now"] = String(p_root->get_path_to(n));
			rec->push_back(c);
		}
		return String();
	} else if (op == "move") {
		Node *n = _resolve(p_root, p_op.get("node", ""));
		Node *np = _resolve(p_root, p_op.get("parent", "."));
		if (!n || !np || n == p_root) {
			return "move: node or parent not found";
		}
		if (n->is_ancestor_of(np) || n == np) {
			return "move: cannot move a node under itself";
		}
		String from = String(p_root->get_path_to(n));
		if (n->get_parent() != np) {
			n->reparent(np, false);
		}
		int index = p_op.get("index", -1);
		if (index >= 0) {
			np->move_child(n, index);
		}
		_set_owner_recursive(n, p_root);
		if (rec) {
			Dictionary c;
			c["op"] = "move";
			c["node"] = from;
			c["now"] = String(p_root->get_path_to(n));
			c["index"] = n->get_index();
			rec->push_back(c);
		}
		return String();
	} else if (op == "script") {
		Node *n = _resolve(p_root, p_op.get("node", "."));
		if (!n) {
			return "node not found: " + String(p_op.get("node", ""));
		}
		Variant sp = p_op.get("path", Variant());
		Ref<Script> olds = n->get_script();
		String old_path = olds.is_valid() ? olds->get_path() : String();
		if (sp.get_type() == Variant::NIL || String(sp).is_empty()) {
			n->set_script(Variant());
		} else {
			Ref<Script> s = ResourceLoader::load(String(sp));
			if (s.is_null()) {
				return "cannot load script " + String(sp);
			}
			n->set_script(s);
		}
		if (rec) {
			Dictionary c;
			c["op"] = "script";
			c["node"] = String(p_root->get_path_to(n));
			c["old"] = old_path.is_empty() ? Variant() : Variant(old_path);
			c["new"] = (sp.get_type() == Variant::NIL || String(sp).is_empty()) ? Variant() : sp;
			rec->push_back(c);
		}
		return String();
	} else if (op == "connect" || op == "disconnect") {
		Node *from = _resolve(p_root, p_op.get("from", "."));
		Node *to = _resolve(p_root, p_op.get("to", "."));
		if (!from || !to) {
			return op + ": from/to node not found";
		}
		StringName sig = String(p_op.get("signal", ""));
		Callable c(to, StringName(String(p_op.get("method", ""))));
		bool changed = false;
		if (op == "connect") {
			if (!from->has_signal(sig)) {
				return from->get_class() + " has no signal " + String(sig) + _did_you_mean_signal(from, sig);
			}
			if (!from->is_connected(sig, c)) {
				Error e = from->connect(sig, c, Object::CONNECT_PERSIST);
				if (e != OK) {
					return "connect failed";
				}
				changed = true;
			}
		} else if (from->is_connected(sig, c)) {
			from->disconnect(sig, c);
			changed = true;
		}
		if (rec) {
			Dictionary d;
			d["op"] = op;
			d["from"] = String(p_root->get_path_to(from));
			d["signal"] = sig;
			d["to"] = String(p_root->get_path_to(to));
			d["method"] = p_op.get("method", "");
			if (!changed) {
				d["unchanged"] = true;
			}
			if (op == "connect" && !to->has_method(StringName(String(p_op.get("method", ""))))) {
				d["warning"] = "target has no method " + String(p_op.get("method", "")) + " yet (fine if you add it to its script next)";
			}
			rec->push_back(d);
		}
		return String();
	} else if (op == "groups") {
		Node *n = _resolve(p_root, p_op.get("node", "."));
		if (!n) {
			return "node not found";
		}
		Array add = p_op.get("add", Array());
		Array rem = p_op.get("remove", Array());
		Array added, removed;
		for (int i = 0; i < add.size(); i++) {
			StringName g = String(add[i]);
			if (!n->is_in_group(g)) {
				n->add_to_group(g, true);
				added.push_back(g);
			}
		}
		for (int i = 0; i < rem.size(); i++) {
			StringName g = String(rem[i]);
			if (n->is_in_group(g)) {
				n->remove_from_group(g);
				removed.push_back(g);
			}
		}
		if (rec) {
			Dictionary c;
			c["op"] = "groups";
			c["node"] = String(p_root->get_path_to(n));
			c["added"] = added;
			c["removed"] = removed;
			rec->push_back(c);
		}
		return String();
	}
	return "unknown op '" + op + "'";
}

Dictionary AgentTools::_save_scene(Node *p_root, const String &p_path) {
	push_backup(p_path);
	Ref<PackedScene> packed;
	packed.instantiate();
	Error err = packed->pack(p_root);
	if (err != OK) {
		return _err("pack failed");
	}
	err = ResourceSaver::save(packed, p_path);
	if (err != OK) {
		return _err("save failed for " + p_path);
	}
	if (EditorFileSystem::get_singleton()) {
		EditorFileSystem::get_singleton()->update_file(p_path);
	}
	if (EditorNode::get_singleton() && EditorInterface::get_singleton()->get_open_scenes().has(p_path)) {
		EditorNode::get_singleton()->reload_scene(p_path);
	}
	Dictionary r;
	r["saved"] = p_path;
	return r;
}

Dictionary AgentTools::_scene_create(const Dictionary &a) {
	String path = a.get("path", "");
	if (!_is_project_path(path) || !(path.ends_with(".tscn") || path.ends_with(".scn"))) {
		return _err("path must be res://....tscn");
	}
	if (FileAccess::exists(path) && !(bool)a.get("overwrite", false)) {
		return _err(path + " exists; pass overwrite:true to replace it");
	}
	{
		Dictionary c = _check_revision(this, a, path);
		if (!c.is_empty()) {
			return c;
		}
	}
	String type = a.get("root_type", "Node3D");
	if (!ClassDB::class_exists(type) || !ClassDB::is_parent_class(type, "Node") || !ClassDB::can_instantiate(type)) {
		return _err("root_type must be an instantiable Node class, got " + type);
	}
	Node *root = Object::cast_to<Node>(ClassDB::instantiate(type));
	String name = a.get("root_name", path.get_file().get_basename().to_pascal_case());
	root->set_name(name);
	String script = a.get("script", "");
	if (!script.is_empty()) {
		Ref<Script> s = ResourceLoader::load(script);
		if (s.is_null()) {
			memdelete(root);
			return _err("cannot load script " + script);
		}
		root->set_script(s);
	}
	String dir = path.get_base_dir();
	if (!DirAccess::exists(dir)) {
		DirAccess::make_dir_recursive_absolute(ProjectSettings::get_singleton()->globalize_path(dir));
	}
	Dictionary r = _save_scene(root, path);
	memdelete(root);
	r["revision"] = revision_of(path);
	return r;
}

Dictionary AgentTools::_scene_edit(const Dictionary &a) {
	String path = a.get("scene", "");
	if (!_is_project_path(path)) {
		return _err("scene must be a res:// path");
	}
	{
		Dictionary c = _check_revision(this, a, path);
		if (!c.is_empty()) {
			return c;
		}
	}
	if (EditorNode::get_singleton() && EditorNode::get_editor_data().get_edited_scene_from_path(path) >= 0) {
		Dictionary lr = _scene_edit_live(a, path);
		if (!lr.has("error")) {
			lr["revision"] = revision_of(path);
		}
		return lr;
	}
	Ref<PackedScene> ps = ResourceLoader::load(path, "PackedScene", ResourceLoader::CACHE_MODE_IGNORE);
	if (ps.is_null()) {
		return _err("cannot load scene " + path + " (use scene_create first)");
	}
	Node *root = ps->instantiate(PackedScene::GEN_EDIT_STATE_MAIN);
	if (!root) {
		return _err("cannot instantiate " + path);
	}
	Array ops = a.get("ops", Array());
	Array changes;
	rec = &changes;
	for (int i = 0; i < ops.size(); i++) {
		if (ops[i].get_type() != Variant::DICTIONARY) {
			rec = nullptr;
			memdelete(root);
			return _err(vformat("op %d is not an object; nothing was saved", i));
		}
		String e = _apply_op(root, ops[i]);
		if (!e.is_empty()) {
			rec = nullptr;
			memdelete(root);
			Dictionary r = _err(vformat("op %d failed: %s. Nothing was saved.", i, e));
			r["failed_op"] = i;
			return r;
		}
	}
	rec = nullptr;
	Dictionary r = _save_scene(root, path);
	r["ops_applied"] = ops.size();
	r["changes"] = changes;
	memdelete(root);
	r["revision"] = revision_of(path);
	return r;
}


/* ---- live editing of a scene open in the editor, through undo/redo ---- */

static void _collect_owned(Node *p_node, Node *p_owner, Vector<Node *> &r_out) {
	if (p_node->get_owner() == p_owner) {
		r_out.push_back(p_node);
	}
	for (int i = 0; i < p_node->get_child_count(); i++) {
		_collect_owned(p_node->get_child(i), p_owner, r_out);
	}
}

// Executes one op on the live scene right away and records how to redo and
// undo it. Undo ops are added in reverse order because the action is
// created with backward undo (the whole batch unwinds last-op-first).
String AgentTools::_apply_op_live(Node *p_root, const Dictionary &p_op, EditorUndoRedoManager *ur) {
	String op = p_op.get("op", "");
	if (op == "add") {
		Node *parent = _resolve(p_root, p_op.get("parent", "."));
		if (!parent) {
			return "parent not found";
		}
		// Build the node exactly like the file path does, on a scratch root.
		Node *scratch = memnew(Node);
		Dictionary op2 = p_op.duplicate();
		op2["parent"] = ".";
		op2.erase("index");
		Dictionary props = op2.get("props", Dictionary());
		op2.erase("props");
		String e = _apply_op(scratch, op2);
		if (!e.is_empty() || scratch->get_child_count() == 0) {
			memdelete(scratch);
			return e.is_empty() ? String("add failed") : e;
		}
		Node *n = scratch->get_child(0);
		scratch->remove_child(n);
		memdelete(scratch);
		parent->add_child(n, true);
		int index = p_op.get("index", -1);
		if (index >= 0) {
			parent->move_child(n, index);
		}
		_set_owner_recursive(n, p_root);
		for (const KeyValue<Variant, Variant> &kv : props) {
			String pe = agent_set_property(n, StringName(String(kv.key)), kv.value);
			if (!pe.is_empty()) {
				parent->remove_child(n);
				memdelete(n);
				return pe;
			}
		}
		if (live_rec) {
			Dictionary c;
			c["op"] = "add";
			c["node"] = String(p_root->get_path_to(n));
			c["type"] = n->get_class();
			if (p_op.has("scene")) {
				c["scene"] = p_op["scene"];
			}
			Dictionary got;
			for (const KeyValue<Variant, Variant> &kv : props) {
				got[kv.key] = agent_to_json(n->get(StringName(String(kv.key))));
			}
			if (!got.is_empty()) {
				c["props"] = got;
			}
			live_rec->push_back(c);
		}
		Vector<Node *> owned;
		_collect_owned(n, p_root, owned);
		ur->add_do_method(parent, "add_child", n, true);
		if (index >= 0) {
			ur->add_do_method(parent, "move_child", n, index);
		}
		for (Node *o : owned) {
			ur->add_do_method(o, "set_owner", p_root);
		}
		ur->add_do_reference(n);
		ur->add_undo_method(parent, "remove_child", n);
		return String();
	} else if (op == "set") {
		Node *n = _resolve(p_root, p_op.get("node", "."));
		if (!n) {
			return "node not found: " + String(p_op.get("node", ""));
		}
		Dictionary props = p_op.get("props", Dictionary());
		for (const KeyValue<Variant, Variant> &kv : props) {
			StringName prop = String(kv.key);
			Variant old = n->get(prop);
			String e = agent_set_property(n, prop, kv.value);
			if (!e.is_empty()) {
				return e;
			}
			ur->add_do_property(n, prop, n->get(prop));
			ur->add_undo_property(n, prop, old);
			if (live_rec) {
				live_rec->push_back(_change_set(p_root, n, prop, old, n->get(prop)));
			}
		}
		return String();
	} else if (op == "remove") {
		Node *n = _resolve(p_root, p_op.get("node", ""));
		if (!n || n == p_root) {
			return "cannot remove " + String(p_op.get("node", "")) + (n == p_root ? " (it is the root)" : " (not found)");
		}
		Node *parent = n->get_parent();
		int idx = n->get_index();
		if (live_rec) {
			Dictionary c;
			c["op"] = "remove";
			c["node"] = String(p_root->get_path_to(n));
			c["subtree_nodes"] = _count_nodes(n);
			live_rec->push_back(c);
		}
		Vector<Node *> owned;
		_collect_owned(n, p_root, owned);
		parent->remove_child(n);
		ur->add_do_method(parent, "remove_child", n);
		for (int i = owned.size() - 1; i >= 0; i--) {
			ur->add_undo_method(owned[i], "set_owner", p_root);
		}
		ur->add_undo_method(parent, "move_child", n, idx);
		ur->add_undo_method(parent, "add_child", n, false);
		ur->add_undo_reference(n);
		return String();
	} else if (op == "rename") {
		Node *n = _resolve(p_root, p_op.get("node", ""));
		if (!n) {
			return "node not found: " + String(p_op.get("node", ""));
		}
		StringName old = n->get_name();
		String from = String(p_root->get_path_to(n));
		n->set_name(String(p_op.get("name", "")));
		if (live_rec) {
			Dictionary c;
			c["op"] = "rename";
			c["node"] = from;
			c["now"] = String(p_root->get_path_to(n));
			live_rec->push_back(c);
		}
		ur->add_do_method(n, "set_name", n->get_name());
		ur->add_undo_method(n, "set_name", old);
		return String();
	} else if (op == "move") {
		Node *n = _resolve(p_root, p_op.get("node", ""));
		Node *np = _resolve(p_root, p_op.get("parent", "."));
		if (!n || !np || n == p_root) {
			return "move: node or parent not found";
		}
		if (n->is_ancestor_of(np) || n == np) {
			return "move: cannot move a node under itself";
		}
		Node *op_parent = n->get_parent();
		int old_idx = n->get_index();
		String from = String(p_root->get_path_to(n));
		if (op_parent != np) {
			n->reparent(np, false);
		}
		int index = p_op.get("index", -1);
		if (index >= 0) {
			np->move_child(n, index);
		}
		_set_owner_recursive(n, p_root);
		if (live_rec) {
			Dictionary c;
			c["op"] = "move";
			c["node"] = from;
			c["now"] = String(p_root->get_path_to(n));
			c["index"] = n->get_index();
			live_rec->push_back(c);
		}
		ur->add_do_method(n, "reparent", np, false);
		ur->add_do_method(np, "move_child", n, n->get_index());
		ur->add_undo_method(op_parent, "move_child", n, old_idx);
		ur->add_undo_method(n, "reparent", op_parent, false);
		return String();
	} else if (op == "script") {
		Node *n = _resolve(p_root, p_op.get("node", "."));
		if (!n) {
			return "node not found: " + String(p_op.get("node", ""));
		}
		Variant old = n->get_script();
		rec = live_rec;
		String e = _apply_op(p_root, p_op);
		rec = nullptr;
		if (!e.is_empty()) {
			return e;
		}
		ur->add_do_method(n, "set_script", n->get_script());
		ur->add_undo_method(n, "set_script", old);
		return String();
	} else if (op == "connect" || op == "disconnect") {
		Node *from = _resolve(p_root, p_op.get("from", "."));
		Node *to = _resolve(p_root, p_op.get("to", "."));
		if (!from || !to) {
			return op + ": from/to node not found";
		}
		StringName sig = String(p_op.get("signal", ""));
		Callable c(to, StringName(String(p_op.get("method", ""))));
		bool was = from->has_signal(sig) && from->is_connected(sig, c);
		rec = live_rec;
		String e = _apply_op(p_root, p_op);
		rec = nullptr;
		if (!e.is_empty()) {
			return e;
		}
		bool now = from->is_connected(sig, c);
		if (was != now) {
			if (now) {
				ur->add_do_method(from, "connect", sig, c, (int)Object::CONNECT_PERSIST);
				ur->add_undo_method(from, "disconnect", sig, c);
			} else {
				ur->add_do_method(from, "disconnect", sig, c);
				ur->add_undo_method(from, "connect", sig, c, (int)Object::CONNECT_PERSIST);
			}
		}
		return String();
	} else if (op == "groups") {
		Node *n = _resolve(p_root, p_op.get("node", "."));
		if (!n) {
			return "node not found";
		}
		Array add = p_op.get("add", Array());
		Array rem = p_op.get("remove", Array());
		Array added, removed;
		for (int i = 0; i < add.size(); i++) {
			StringName g = String(add[i]);
			if (!n->is_in_group(g)) {
				added.push_back(g);
				n->add_to_group(g, true);
				ur->add_do_method(n, "add_to_group", g, true);
				ur->add_undo_method(n, "remove_from_group", g);
			}
		}
		for (int i = 0; i < rem.size(); i++) {
			StringName g = String(rem[i]);
			if (n->is_in_group(g)) {
				removed.push_back(g);
				n->remove_from_group(g);
				ur->add_do_method(n, "remove_from_group", g);
				ur->add_undo_method(n, "add_to_group", g, true);
			}
		}
		if (live_rec) {
			Dictionary c;
			c["op"] = "groups";
			c["node"] = String(p_root->get_path_to(n));
			c["added"] = added;
			c["removed"] = removed;
			live_rec->push_back(c);
		}
		return String();
	}
	return "unknown op '" + op + "'";
}

Dictionary AgentTools::_scene_edit_live(const Dictionary &a, const String &p_path) {
	EditorData &ed = EditorNode::get_editor_data();
	int idx = ed.get_edited_scene_from_path(p_path);
	Node *root = ed.get_edited_scene_root(idx);
	if (!root) {
		return _err("the scene is open but has no root");
	}
	Array ops = a.get("ops", Array());

	// Dry run on a copy first, so a failing batch never half-applies.
	{
		Ref<PackedScene> ps;
		ps.instantiate();
		if (ps->pack(root) != OK) {
			return _err("cannot pack the open scene for a dry run");
		}
		Node *copy = ps->instantiate(PackedScene::GEN_EDIT_STATE_MAIN);
		if (!copy) {
			return _err("cannot copy the open scene for a dry run");
		}
		for (int i = 0; i < ops.size(); i++) {
			if (ops[i].get_type() != Variant::DICTIONARY) {
				memdelete(copy);
				return _err(vformat("op %d is not an object; nothing was changed", i));
			}
			String e = _apply_op(copy, ops[i]);
			if (!e.is_empty()) {
				memdelete(copy);
				Dictionary r = _err(vformat("op %d failed: %s. Nothing was changed.", i, e));
				r["failed_op"] = i;
				return r;
			}
		}
		memdelete(copy);
	}

	EditorUndoRedoManager *ur = EditorUndoRedoManager::get_singleton();
	String label = a.get("label", "");
	if (label.is_empty()) {
		label = vformat("AI: %d scene edit(s)", ops.size());
	} else if (!label.begins_with("AI:")) {
		label = "AI: " + label; // the AI dock only undoes steps marked as the AI's
	}
	ur->create_action_for_history(label, ed.get_scene_history_id(idx), UndoRedo::MERGE_DISABLE, true);
	int applied = 0;
	String fail;
	Array changes;
	live_rec = &changes;
	for (int i = 0; i < ops.size(); i++) {
		fail = _apply_op_live(root, ops[i], ur);
		if (!fail.is_empty()) {
			break;
		}
		applied++;
	}
	live_rec = nullptr;
	ur->commit_action(false); // already executed
	if (!fail.is_empty()) {
		ur->undo_history(ed.get_scene_history_id(idx)); // put back what did apply
		Dictionary r = _err(vformat("op %d failed on the live scene: %s. The batch was undone.", applied, fail));
		r["failed_op"] = applied;
		return r;
	}
	Dictionary r;
	r["ops_applied"] = applied;
	r["changes"] = changes;
	r["live"] = true;
	r["undo"] = "one step: undo tool with this scene, or Ctrl+Z in the editor";
	bool save = a.get("save", true);
	if (save) {
		EditorNode::get_singleton()->save_scene_if_open(p_path);
		r["saved"] = p_path;
		r["note"] = "the scene is open in the editor; any unsaved changes a person made there were saved too";
	} else {
		r["saved"] = false;
		r["note"] = "changed in the editor only; the file on disk (and run_game) still has the old version until saved";
	}
	return r;
}

/* ---- undo -------------------------------------------------------------- */

void AgentTools::push_backup(const String &p_path) {
	Backup b;
	b.existed = FileAccess::exists(p_path);
	if (b.existed) {
		b.data = FileAccess::get_file_as_bytes(p_path);
	}
	Vector<Backup> &st = undo_stack[p_path];
	st.push_back(b);
	if (st.size() > 30) {
		st.remove_at(0);
	}
	redo_stack.erase(p_path);
}

static void _restore_file(const String &p_path, const Vector<uint8_t> &p_data, bool p_exists) {
	if (!p_exists) {
		DirAccess::remove_absolute(ProjectSettings::get_singleton()->globalize_path(p_path));
	} else {
		Ref<FileAccess> f = FileAccess::open(p_path, FileAccess::WRITE);
		if (f.is_valid()) {
			f->store_buffer(p_data.ptr(), p_data.size());
			f->close();
		}
	}
	if (EditorFileSystem::get_singleton()) {
		EditorFileSystem::get_singleton()->update_file(p_path);
	}
	Ref<Resource> cached = ResourceCache::get_ref(p_path);
	Ref<Script> sc = cached;
	if (sc.is_valid() && p_exists) {
		sc->set_source_code(String::utf8((const char *)p_data.ptr(), p_data.size()));
		sc->reload(true);
	}
}

Dictionary AgentTools::_undo(const Dictionary &a) {
	String path = a.get("path", "");
	bool redo = a.get("redo", false);
	int steps = MAX(1, (int)a.get("steps", 1));
	if (!_is_project_path(path)) {
		return _err("path must be a res:// file you changed");
	}
	{
		Dictionary c = _check_revision(this, a, path);
		if (!c.is_empty()) {
			return c;
		}
	}
	Dictionary r;
	r["path"] = path;
	int done = 0;

	if (EditorNode::get_singleton() && EditorNode::get_editor_data().get_edited_scene_from_path(path) >= 0) {
		EditorData &ed = EditorNode::get_editor_data();
		int hid = ed.get_scene_history_id(ed.get_edited_scene_from_path(path));
		EditorUndoRedoManager *ur = EditorUndoRedoManager::get_singleton();
		Array names;
		for (int i = 0; i < steps; i++) {
			UndoRedo *u = ur->get_history_undo_redo(hid);
			if (!u) {
				break;
			}
			String name = redo ? String() : u->get_current_action_name();
			if (!(redo ? ur->redo_history(hid) : ur->undo_history(hid))) {
				break;
			}
			if (redo) {
				name = u->get_current_action_name();
			}
			names.push_back(name);
			done++;
		}
		r["live"] = true;
		r["actions"] = names;
		if ((bool)a.get("save", true) && done > 0) {
			EditorNode::get_singleton()->save_scene_if_open(path);
			r["saved"] = path;
		}
	} else {
		HashMap<String, Vector<Backup>> &from = redo ? redo_stack : undo_stack;
		HashMap<String, Vector<Backup>> &to = redo ? undo_stack : redo_stack;
		for (int i = 0; i < steps; i++) {
			if (!from.has(path) || from[path].is_empty()) {
				break;
			}
			Backup b = from[path][from[path].size() - 1];
			from[path].remove_at(from[path].size() - 1);
			Backup cur;
			cur.existed = FileAccess::exists(path);
			if (cur.existed) {
				cur.data = FileAccess::get_file_as_bytes(path);
			}
			to[path].push_back(cur);
			_restore_file(path, b.data, b.existed);
			done++;
		}
		r["live"] = false;
		if (done > 0 && EditorNode::get_singleton() && EditorInterface::get_singleton()->get_open_scenes().has(path)) {
			EditorNode::get_singleton()->reload_scene(path);
		}
		r["exists_now"] = FileAccess::exists(path);
	}
	r["steps_done"] = done;
	r["revision"] = revision_of(path);
	if (done == 0) {
		r["error"] = String(redo ? "nothing to redo" : "nothing to undo") + " for " + path + " (only changes made through this server in this editor session can be undone)";
	}
	return r;
}

/* ---------------------------------------------------------------------- */

Dictionary AgentTools::check_gdscript(const String &p_source, const String &p_path) {
	GDScriptParser parser;
	Error err = parser.parse(p_source, p_path.is_empty() ? String("res://__agent_check.gd") : p_path, false);
	if (err == OK) {
		GDScriptAnalyzer analyzer(&parser);
		analyzer.analyze();
	}
	Array errors;
	for (const GDScriptParser::ParserError &e : parser.get_errors()) {
		Dictionary d;
		d["line"] = e.start_line;
		d["column"] = e.start_column;
		d["message"] = e.message;
		errors.push_back(d);
	}
	Array warnings;
#ifdef DEBUG_ENABLED
	for (const GDScriptWarning &w : parser.get_warnings()) {
		Dictionary d;
		d["line"] = w.start_line;
		d["code"] = w.get_name();
		d["message"] = w.get_message();
		warnings.push_back(d);
	}
#endif
	Dictionary r;
	r["ok"] = errors.is_empty();
	r["errors"] = errors;
	r["warnings"] = warnings;
	return r;
}

Dictionary AgentTools::_script_check(const Dictionary &a) {
	String path = a.get("path", "");
	String source = a.get("source", "");
	if (source.is_empty()) {
		if (path.is_empty()) {
			return _err("give path or source");
		}
		Error err;
		source = FileAccess::get_file_as_string(path, &err);
		if (err != OK) {
			return _err("cannot read " + path);
		}
	}
	Dictionary r = check_gdscript(source, path);
	if (!path.is_empty()) {
		r["path"] = path;
	}
	return r;
}

/* ---------------------------------------------------------------------- */

static String _method_sig(const MethodInfo &p_mi) {
	PackedStringArray args;
	int i = 0;
	int first_default = p_mi.arguments.size() - p_mi.default_arguments.size();
	for (const PropertyInfo &arg : p_mi.arguments) {
		String s = String(arg.name) + ": " + _type_name(arg);
		if (i >= first_default && i - first_default < p_mi.default_arguments.size()) {
			s += " = " + VariantUtilityFunctions::var_to_str(p_mi.default_arguments[i - first_default]);
		}
		args.push_back(s);
		i++;
	}
	if (p_mi.flags & METHOD_FLAG_VARARG) {
		args.push_back("...");
	}
	String sig = String(p_mi.name) + "(" + String(", ").join(args) + ") -> " + _type_name(p_mi.return_val);
	if (p_mi.flags & METHOD_FLAG_STATIC) {
		sig = "static " + sig;
	}
	return sig;
}

static String _short(const String &p_s, int p_max) {
	String s = p_s.strip_edges().replace("\n", " ");
	return s.length() > p_max ? s.substr(0, p_max) + "..." : s;
}

Dictionary AgentTools::_api(const Dictionary &a) {
	String cls = a.get("class", "");
	String member = a.get("member", "");
	String filter = String(a.get("filter", "")).to_lower();
	bool inherited = a.get("inherited", false);

	Dictionary r;
	r["class"] = cls;
	DocTools *docs = EditorHelp::get_doc_data();
	const DocData::ClassDoc *cd = docs ? docs->class_list.getptr(cls) : nullptr;

	if (!ClassDB::class_exists(cls)) {
		if (ScriptServer::is_global_class(cls)) {
			String sp = ScriptServer::get_global_class_path(cls);
			Ref<Script> s = ResourceLoader::load(sp);
			r["script"] = sp;
			r["native_base"] = String(ScriptServer::get_global_class_native_base(cls));
			if (s.is_valid()) {
				Array props, methods, signals;
				List<PropertyInfo> pl;
				s->get_script_property_list(&pl);
				for (const PropertyInfo &pi : pl) {
					if (pi.usage & (PROPERTY_USAGE_CATEGORY | PROPERTY_USAGE_GROUP | PROPERTY_USAGE_SUBGROUP)) {
						continue;
					}
					props.push_back(String(pi.name) + ": " + _type_name(pi));
				}
				List<MethodInfo> ml;
				s->get_script_method_list(&ml);
				for (const MethodInfo &mi : ml) {
					methods.push_back(_method_sig(mi));
				}
				List<MethodInfo> sl;
				s->get_script_signal_list(&sl);
				for (const MethodInfo &mi : sl) {
					signals.push_back(_method_sig(mi));
				}
				r["properties"] = props;
				r["methods"] = methods;
				r["signals"] = signals;
			}
			return r;
		}
		// Suggest close names so the agent can correct itself.
		LocalVector<StringName> all;
		ClassDB::get_class_list(all);
		Array close;
		String lc = cls.to_lower();
		for (const StringName &c : all) {
			String s = String(c).to_lower();
			if (s.contains(lc) || lc.contains(s) || s.similarity(lc) > 0.6) {
				close.push_back(String(c));
			}
			if (close.size() >= 10) {
				break;
			}
		}
		Dictionary e = _err("no class named " + cls);
		e["did_you_mean"] = close;
		return e;
	}

	Array chain;
	for (StringName c = ClassDB::get_parent_class(cls); c != StringName(); c = ClassDB::get_parent_class(c)) {
		chain.push_back(String(c));
	}
	r["inherits"] = chain;
	r["instantiable"] = ClassDB::can_instantiate(cls);
	if (cd) {
		r["brief"] = cd->brief_description.strip_edges();
	}

	auto doc_of = [&](const String &p_kind, const String &p_name) -> String {
		if (!cd) {
			return String();
		}
		if (p_kind == "method") {
			for (const DocData::MethodDoc &m : cd->methods) {
				if (m.name == p_name) {
					return m.description;
				}
			}
		} else if (p_kind == "signal") {
			for (const DocData::MethodDoc &m : cd->signals) {
				if (m.name == p_name) {
					return m.description;
				}
			}
		} else if (p_kind == "property") {
			for (const DocData::PropertyDoc &p : cd->properties) {
				if (p.name == p_name) {
					return p.description;
				}
			}
		}
		return String();
	};
	auto keep = [&](const String &p_name) -> bool {
		if (!member.is_empty()) {
			return p_name == member;
		}
		return filter.is_empty() || p_name.to_lower().contains(filter);
	};
	const int doc_len = member.is_empty() ? 120 : 4000;

	Array props;
	List<PropertyInfo> pl;
	ClassDB::get_property_list(cls, &pl, !inherited);
	for (const PropertyInfo &pi : pl) {
		if (pi.usage & (PROPERTY_USAGE_CATEGORY | PROPERTY_USAGE_GROUP | PROPERTY_USAGE_SUBGROUP | PROPERTY_USAGE_INTERNAL)) {
			continue;
		}
		if (!keep(pi.name)) {
			continue;
		}
		Dictionary p;
		p["name"] = pi.name;
		p["type"] = _type_name(pi);
		bool valid = false;
		Variant def = ClassDB::class_get_default_property_value(cls, pi.name, &valid);
		if (valid) {
			p["default"] = agent_to_json(def);
		}
		String doc = _short(doc_of("property", pi.name), doc_len);
		if (!doc.is_empty()) {
			p["doc"] = doc;
		}
		props.push_back(p);
	}
	Array methods;
	List<MethodInfo> ml;
	ClassDB::get_method_list(cls, &ml, !inherited);
	for (const MethodInfo &mi : ml) {
		if (String(mi.name).begins_with("_") && !(mi.flags & METHOD_FLAG_VIRTUAL)) {
			continue;
		}
		if (!keep(mi.name)) {
			continue;
		}
		Dictionary m;
		m["sig"] = _method_sig(mi);
		if (mi.flags & METHOD_FLAG_VIRTUAL) {
			m["virtual"] = true;
		}
		String doc = _short(doc_of("method", mi.name), doc_len);
		if (!doc.is_empty()) {
			m["doc"] = doc;
		}
		methods.push_back(m);
	}
	Array signals;
	List<MethodInfo> sl;
	ClassDB::get_signal_list(cls, &sl, !inherited);
	for (const MethodInfo &mi : sl) {
		if (!keep(mi.name)) {
			continue;
		}
		Dictionary s;
		s["sig"] = _method_sig(mi);
		String doc = _short(doc_of("signal", mi.name), doc_len);
		if (!doc.is_empty()) {
			s["doc"] = doc;
		}
		signals.push_back(s);
	}
	Dictionary consts;
	List<String> cl;
	ClassDB::get_integer_constant_list(cls, &cl, !inherited);
	for (const String &c : cl) {
		if (keep(c)) {
			consts[c] = ClassDB::get_integer_constant(cls, c);
		}
	}
	r["properties"] = props;
	r["methods"] = methods;
	r["signals"] = signals;
	if (!consts.is_empty()) {
		r["constants"] = consts;
	}
	if (!docs) {
		r["note"] = "doc text not loaded yet; signatures are exact";
	}
	return r;
}

/* ---------------------------------------------------------------------- */

class AgentRunJob : public AgentJob {
	GDSOFTCLASS(AgentRunJob, AgentJob);

public:
	ProcessID pid = 0;
	uint64_t start_msec = 0;
	uint64_t timeout_msec = 120000;
	String result_path;
	String out_dir;
	String mode;
	String note;
	bool inline_images = true;
	bool preview = false;
	bool cancelled = false;

	void cancel() override {
		if (pid && OS::get_singleton()->is_process_running(pid)) {
			OS::get_singleton()->kill(pid);
		}
		cancelled = true;
	}

	bool poll(Dictionary &r_result) override {
		bool running = OS::get_singleton()->is_process_running(pid);
		bool timed_out = OS::get_singleton()->get_ticks_msec() - start_msec > timeout_msec;
		if (running && !timed_out) {
			return false;
		}
		if (running) {
			OS::get_singleton()->kill(pid);
		}
		r_result["mode"] = mode;
		r_result["seconds"] = (OS::get_singleton()->get_ticks_msec() - start_msec) / 1000.0;
		if (!note.is_empty()) {
			r_result["note"] = note;
		}
		r_result["exit_code"] = running ? -1 : OS::get_singleton()->get_process_exit_code(pid);

		Error err;
		String text = FileAccess::get_file_as_string(result_path, &err);
		if (err != OK) {
			r_result["error"] = timed_out ? String("timed out before finishing; raise timeout_s or lower frames") : String("the game exited before finishing (crash, quit() call, or a script error at startup). See stderr of the editor or run with fewer frames.");
			return true;
		}
		Dictionary res = JSON::parse_string(text);
		if (preview) {
			Dictionary pv = res.get("preview", Dictionary());
			if (pv.has("error")) {
				r_result["error"] = pv["error"];
				pv.erase("error");
			}
			for (const KeyValue<Variant, Variant> &kv : pv) {
				r_result[kv.key] = kv.value;
			}
		} else {
			r_result["frames_run"] = (int)res.get("frames_run", 0);
			r_result["evals"] = res.get("evals", Array());
		}
		if (res.has("snapshot")) {
			r_result["snapshot"] = res["snapshot"];
		}
		Array log = res.get("log", Array());
		Array errors, prints, warnings;
		for (int i = 0; i < log.size(); i++) {
			Dictionary e = log[i];
			String k = e.get("kind", "");
			e.erase("seq");
			if (k == "print" || k == "stderr") {
				String m = e["message"];
				if (!m.is_empty() && !m.begins_with("Godot Engine v")) {
					prints.push_back(m);
				}
			} else if (k == "warning") {
				warnings.push_back(e);
			} else {
				errors.push_back(e);
			}
		}
		if (prints.size() > 80) {
			prints = prints.slice(prints.size() - 80);
		}
		r_result["errors"] = errors;
		r_result["warnings"] = warnings;
		r_result["prints"] = prints;
		r_result["ok"] = errors.is_empty();

		Array shots = res.get("screenshots", Array());
		if (preview) {
			r_result.erase("exit_code");
			if (!shots.is_empty()) {
				r_result["image"] = shots[0];
			}
		} else {
			r_result["screenshots"] = shots;
		}
		if (inline_images) {
			Array imgs;
			for (int i = 0; i < shots.size() && imgs.size() < 6; i++) {
				Dictionary s = shots[i];
				if (!s.has("path")) {
					continue;
				}
				Vector<uint8_t> bytes = FileAccess::get_file_as_bytes(s["path"]);
				if (bytes.is_empty()) {
					continue;
				}
				Dictionary im;
				im["data"] = CryptoCore::b64_encode_str(bytes.ptr(), bytes.size());
				im["mime"] = "image/png";
				imgs.push_back(im);
			}
			r_result["_images"] = imgs;
		}
		return true;
	}
};

// Shared by run_game and game_start: picks the scene and display mode and
// builds the child process command line. Returns an error or "".
String AgentTools::_game_args(const Dictionary &a, const String &p_spec_path, List<String> &r_args, String &r_mode, String &r_note, String &r_scene) {
	EditorFileSystem *efs = EditorFileSystem::get_singleton();
	if (efs && (efs->is_scanning() || efs->is_importing())) {
		return "assets are still importing; call fs_scan first";
	}
	String scene = a.get("scene", "");
	if (scene.is_empty()) {
		scene = GLOBAL_GET("application/run/main_scene");
		if (scene.is_empty()) {
			return "no scene given and the project has no main scene";
		}
	}
	if (!ResourceLoader::exists(scene)) {
		return "scene not found: " + scene;
	}
	r_scene = scene;
	int fps = CLAMP((int)a.get("fps", 60), 1, 1000);
	Array size = a.get("size", Array());
	int w = size.size() == 2 ? (int)size[0] : 1280;
	int h = size.size() == 2 ? (int)size[1] : 720;

	String mode = a.get("mode", "auto");
	bool linux_no_display = OS::get_singleton()->get_name() == "Linux" && !OS::get_singleton()->has_environment("DISPLAY") && !OS::get_singleton()->has_environment("WAYLAND_DISPLAY");
	if (mode == "auto") {
		mode = linux_no_display ? "offscreen" : "window";
	}
	r_args.push_back("--path");
	r_args.push_back(ProjectSettings::get_singleton()->globalize_path("res://"));
	r_args.push_back("--agent-run=" + p_spec_path);
	r_args.push_back("--fixed-fps");
	r_args.push_back(itos(fps));
	r_args.push_back("--resolution");
	r_args.push_back(vformat("%dx%d", w, h));
	r_args.push_back("--disable-vsync");
	if (mode == "headless") {
		r_args.push_back("--headless");
	} else if (mode == "offscreen") {
		r_args.push_back("--offscreen");
		String method = GLOBAL_GET("rendering/renderer/rendering_method");
		if (method != "gl_compatibility") {
			r_note = "rendered with the Compatibility (OpenGL 3.3) renderer; the project uses " + method + ", so lighting may differ slightly";
		}
	} else if (mode == "window") {
		r_args.push_back("--windowed");
	} else {
		return "mode must be auto, offscreen, window or headless";
	}
	r_args.push_back(scene);
	r_mode = mode;
	return String();
}

static String _new_run_dir() {
	static int counter = 0;
	String run_id = vformat("%d_%d", (int64_t)OS::get_singleton()->get_unix_time(), ++counter + OS::get_singleton()->get_ticks_msec() % 100000);
	String out_dir = OS::get_singleton()->get_cache_path().path_join("godot_agent_runs").path_join(run_id);
	DirAccess::make_dir_recursive_absolute(out_dir);
	return out_dir;
}

static bool _write_json(const String &p_path, const Variant &p_v) {
	Ref<FileAccess> f = FileAccess::open(p_path, FileAccess::WRITE);
	if (f.is_null()) {
		return false;
	}
	f->store_string(JSON::stringify(p_v));
	return true;
}

Dictionary AgentTools::_run_game(const Dictionary &a) {
	String out_dir = _new_run_dir();
	String spec_path = out_dir.path_join("spec.json");
	List<String> args;
	String mode, note, scene;
	String e = _game_args(a, spec_path, args, mode, note, scene);
	if (!e.is_empty()) {
		return _err(e);
	}
	int frames = MAX(1, (int)a.get("frames", 120));
	Dictionary spec;
	spec["frames"] = frames;
	spec["fps"] = CLAMP((int)a.get("fps", 60), 1, 1000);
	spec["seed"] = a.get("seed", 1);
	spec["inputs"] = a.get("inputs", Array());
	spec["evals"] = a.get("evals", Array());
	Array shots = a.get("screenshots", Array());
	if (!a.has("screenshots") && mode != "headless") {
		shots.push_back(frames);
	}
	spec["screenshots"] = mode == "headless" ? Array() : shots;
	spec["snapshot"] = a.get("snapshot", false);
	spec["out_dir"] = out_dir;
	String result_path = out_dir.path_join("result.json");
	spec["result_path"] = result_path;
	if (!_write_json(spec_path, spec)) {
		return _err("cannot write run spec to " + spec_path);
	}

	Ref<AgentRunJob> job;
	job.instantiate();
	Error err = OS::get_singleton()->create_process(OS::get_singleton()->get_executable_path(), args, &job->pid);
	if (err != OK) {
		return _err("could not start the game process");
	}
	job->start_msec = OS::get_singleton()->get_ticks_msec();
	job->timeout_msec = (uint64_t)((double)a.get("timeout_s", 120.0) * 1000.0);
	job->result_path = result_path;
	job->out_dir = out_dir;
	job->mode = mode;
	job->note = note;
	job->inline_images = String(a.get("images", "inline")) == "inline";
	Dictionary d;
	d["_job"] = job;
	return d;
}


// Draws a scene from several cameras without running its game logic: the
// scene is loaded in a separate process with its scripts removed, a light is
// added when it has none, and the views come back as one contact sheet.
Dictionary AgentTools::_scene_preview(const Dictionary &a) {
	String scene = a.get("scene", "");
	if (!ResourceLoader::exists(scene)) {
		return _err("scene not found: " + scene);
	}
	if (String(a.get("mode", "auto")) == "headless") {
		return _err("a preview needs rendering; use mode auto, offscreen or window");
	}
	String holder = "res://.godot/agent/preview_root.tscn";
	DirAccess::make_dir_recursive_absolute(ProjectSettings::get_singleton()->globalize_path(holder.get_base_dir()));
	{
		Ref<FileAccess> f = FileAccess::open(holder, FileAccess::WRITE);
		if (f.is_null()) {
			return _err("cannot write " + holder);
		}
		f->store_string("[gd_scene format=3]\n\n[node name=\"PreviewRoot\" type=\"Node\"]\n");
	}
	String out_dir = _new_run_dir();
	String spec_path = out_dir.path_join("spec.json");
	Dictionary ga = a.duplicate();
	ga["scene"] = holder;
	if (!ga.has("size")) {
		Array sz;
		sz.push_back(640);
		sz.push_back(360);
		ga["size"] = sz;
	}
	List<String> args;
	String mode, note, dummy;
	String e = _game_args(ga, spec_path, args, mode, note, dummy);
	if (!e.is_empty()) {
		return _err(e);
	}
	Array views = a.get("views", Array());
	if (views.size() > 9) {
		return _err("at most 9 views");
	}
	Dictionary pv;
	pv["scene"] = scene;
	pv["views"] = views;
	pv["focus"] = a.get("focus", ".");
	pv["draw"] = a.get("draw", "normal");
	pv["light"] = a.get("light", "auto");
	pv["scripts"] = a.get("scripts", false);
	pv["fov"] = a.get("fov", 50.0);
	Dictionary spec;
	spec["frames"] = 3 + 2 * MAX(4, views.size()) + 4;
	spec["fps"] = 60;
	spec["seed"] = 1;
	spec["preview"] = pv;
	spec["out_dir"] = out_dir;
	String result_path = out_dir.path_join("result.json");
	spec["result_path"] = result_path;
	if (!_write_json(spec_path, spec)) {
		return _err("cannot write run spec to " + spec_path);
	}
	Ref<AgentRunJob> job;
	job.instantiate();
	Error err = OS::get_singleton()->create_process(OS::get_singleton()->get_executable_path(), args, &job->pid);
	if (err != OK) {
		return _err("could not start the preview process");
	}
	job->start_msec = OS::get_singleton()->get_ticks_msec();
	job->timeout_msec = (uint64_t)((double)a.get("timeout_s", 60.0) * 1000.0);
	job->result_path = result_path;
	job->out_dir = out_dir;
	job->mode = mode;
	job->note = note;
	job->preview = true;
	job->inline_images = String(a.get("images", "inline")) == "inline";
	Dictionary d;
	d["_job"] = job;
	return d;
}


/* ---- project-wide queries --------------------------------------------- */

static void _collect_files(EditorFileSystemDirectory *p_dir, Vector<String> &r_paths, Vector<String> &r_types) {
	for (int i = 0; i < p_dir->get_file_count(); i++) {
		r_paths.push_back(p_dir->get_file_path(i));
		r_types.push_back(p_dir->get_file_type(i));
	}
	for (int i = 0; i < p_dir->get_subdir_count(); i++) {
		_collect_files(p_dir->get_subdir(i), r_paths, r_types);
	}
}

static bool _glob(const String &p_pattern, const String &p_text) {
	if (p_pattern.is_empty()) {
		return true;
	}
	if (p_pattern.contains_char('*') || p_pattern.contains_char('?')) {
		return p_text.matchn(p_pattern);
	}
	return p_text.to_lower() == p_pattern.to_lower();
}

static String _clean_node_path(const NodePath &p_np) {
	String s = String(p_np);
	if (s.begins_with("./")) {
		s = s.substr(2);
	}
	return s.is_empty() ? String(".") : s;
}

// True when the node is of type p_type: an engine class or a parent class,
// or a script class_name anywhere in its script's inheritance chain.
static bool _type_matches(const String &p_node_type, const Ref<Script> &p_script, const String &p_type) {
	if (p_type.is_empty()) {
		return true;
	}
	if (!p_node_type.is_empty() && (p_node_type == p_type || ClassDB::is_parent_class(p_node_type, p_type))) {
		return true;
	}
	Ref<Script> sc = p_script;
	while (sc.is_valid()) {
		if (String(sc->get_global_name()) == p_type) {
			return true;
		}
		sc = sc->get_base_script();
	}
	return false;
}

Dictionary AgentTools::_project_query(const Dictionary &a) {
	EditorFileSystem *efs = EditorFileSystem::get_singleton();
	if (!efs || !efs->get_filesystem()) {
		return _err("editor file system not available");
	}
	String find = a.get("find", "nodes");
	int max = CLAMP((int)a.get("max", 100), 1, 5000);
	String scope = a.get("scenes", a.get("in", ""));
	Vector<String> paths, types;
	_collect_files(efs->get_filesystem(), paths, types);

	Array matches;
	int total = 0;
	int scanned = 0;
	Dictionary r;

	if (find == "uses") {
		String target = a.get("path", "");
		if (target.is_empty()) {
			return _err("find:uses needs path, e.g. res://player.gd");
		}
		for (int i = 0; i < paths.size(); i++) {
			if (paths[i] == target) {
				continue;
			}
			List<String> deps;
			ResourceLoader::get_dependencies(paths[i], &deps);
			scanned++;
			for (const String &d : deps) {
				// "uid://...::Type::res://path" or a bare path
				if (d == target || d.ends_with("::" + target) || d.get_slice("::", 0) == target) {
					total++;
					if (matches.size() < max) {
						Dictionary m;
						m["file"] = paths[i];
						m["type"] = types[i];
						matches.push_back(m);
					}
					break;
				}
			}
		}
		r["files_scanned"] = scanned;
	} else if (find == "text") {
		String pattern = a.get("pattern", "");
		if (pattern.is_empty()) {
			return _err("find:text needs pattern");
		}
		bool regex = a.get("regex", false);
		Ref<RegEx> re;
		if (regex) {
			re.instantiate();
			if (re->compile(pattern) != OK) {
				return _err("bad regex: " + pattern);
			}
		}
		bool case_sensitive = a.get("case_sensitive", false);
		static const char *text_exts[] = { "gd", "tscn", "tres", "gdshader", "gdshaderinc", "cfg", "json", "godot", "txt", "md", "csv", nullptr };
		Array exts_arg = a.get("extensions", Array());
		Vector<String> exts;
		if (exts_arg.is_empty()) {
			for (int i = 0; text_exts[i]; i++) {
				exts.push_back(text_exts[i]);
			}
		} else {
			for (int i = 0; i < exts_arg.size(); i++) {
				exts.push_back(String(exts_arg[i]).trim_prefix("."));
			}
		}
		for (int i = 0; i < paths.size(); i++) {
			if (!exts.has(paths[i].get_extension()) || (!scope.is_empty() && !paths[i].matchn(scope))) {
				continue;
			}
			String text = FileAccess::get_file_as_string(paths[i]);
			scanned++;
			PackedStringArray lines = text.split("\n");
			for (int ln = 0; ln < lines.size(); ln++) {
				bool hit = regex ? re->search(lines[ln]).is_valid() : (case_sensitive ? lines[ln].contains(pattern) : lines[ln].containsn(pattern));
				if (!hit) {
					continue;
				}
				total++;
				if (matches.size() < max) {
					Dictionary m;
					m["file"] = paths[i];
					m["line"] = ln + 1;
					m["text"] = lines[ln].strip_edges().left(200);
					matches.push_back(m);
				}
			}
		}
		r["files_scanned"] = scanned;
	} else if (find == "nodes" || find == "connections") {
		String q_type = a.get("type", "");
		String q_name = a.get("name", "");
		String q_group = a.get("group", "");
		String q_script = a.get("script", "");
		String q_instance = a.get("instance", "");
		String q_prop = a.get("property", "");
		String q_note = a.get("note", "");
		bool has_value = a.has("value");
		String q_value = has_value ? (a["value"].get_type() == Variant::STRING ? String(a["value"]) : JSON::stringify(a["value"])) : String();
		String q_signal = a.get("signal", "");
		String q_method = a.get("method", "");
		String q_from = a.get("from", "");
		String q_to = a.get("to", "");
		if (find == "nodes" && q_type.is_empty() && q_name.is_empty() && q_group.is_empty() && q_script.is_empty() && q_instance.is_empty() && q_prop.is_empty() && q_note.is_empty()) {
			return _err("give at least one filter: type, name, group, script, instance, property or note");
		}
		for (int fi = 0; fi < paths.size(); fi++) {
			if (types[fi] != "PackedScene" || (!scope.is_empty() && !paths[fi].matchn(scope))) {
				continue;
			}
			bool live = false, unsaved = false;
			Ref<PackedScene> ps = _scene_for_read(paths[fi], live, unsaved);
			if (ps.is_null()) {
				continue;
			}
			scanned++;
			Ref<SceneState> st = ps->get_state();
			if (find == "connections") {
				for (int c = 0; c < st->get_connection_count(); c++) {
					String sig = st->get_connection_signal(c);
					String meth = st->get_connection_method(c);
					String from = _clean_node_path(st->get_connection_source(c));
					String to = _clean_node_path(st->get_connection_target(c));
					if (!_glob(q_signal, sig) || !_glob(q_method, meth) || !_glob(q_from, from) || !_glob(q_to, to)) {
						continue;
					}
					total++;
					if (matches.size() < max) {
						Dictionary m;
						m["scene"] = paths[fi];
						m["from"] = from;
						m["signal"] = sig;
						m["to"] = to;
						m["method"] = meth;
						matches.push_back(m);
					}
				}
				continue;
			}
			for (int n = 0; n < st->get_node_count(); n++) {
				String name = st->get_node_name(n);
				if (!_glob(q_name, name)) {
					continue;
				}
				String type = st->get_node_type(n);
				Ref<PackedScene> inst = st->get_node_instance(n);
				String inst_path = inst.is_valid() ? inst->get_path() : String();
				if (type.is_empty() && inst.is_valid() && inst->get_state().is_valid() && inst->get_state()->get_node_count() > 0) {
					type = inst->get_state()->get_node_type(0);
				}
				if (!q_instance.is_empty() && !_glob(q_instance, inst_path)) {
					continue;
				}
				Ref<Script> script;
				Variant prop_val;
				bool prop_found = false;
				String note;
				for (int k = 0; k < st->get_node_property_count(n); k++) {
					StringName pn = st->get_node_property_name(n, k);
					if (pn == CoreStringName(script)) {
						script = st->get_node_property_value(n, k);
					}
					if (String(pn) == "editor_description") {
						note = st->get_node_property_value(n, k);
					}
					if (!q_prop.is_empty() && String(pn) == q_prop) {
						prop_val = st->get_node_property_value(n, k);
						prop_found = true;
					}
				}
				if (!q_note.is_empty() && !note.containsn(q_note)) {
					continue;
				}
				String script_path = script.is_valid() ? script->get_path() : String();
				if (!q_script.is_empty()) {
					String gname = script.is_valid() ? String(script->get_global_name()) : String();
					if (!_glob(q_script, script_path) && !(gname.length() && _glob(q_script, gname))) {
						continue;
					}
				}
				if (!_type_matches(type, script, q_type)) {
					continue;
				}
				if (!q_group.is_empty()) {
					Vector<StringName> groups = st->get_node_groups(n);
					bool g = false;
					for (const StringName &gn : groups) {
						if (_glob(q_group, gn)) {
							g = true;
							break;
						}
					}
					if (!g) {
						continue;
					}
				}
				String val_text;
				if (!q_prop.is_empty()) {
					if (!prop_found) {
						continue; // not stored in the file = still the default
					}
					Variant j = agent_to_json(prop_val);
					val_text = j.get_type() == Variant::STRING ? String(j) : JSON::stringify(j);
					if (has_value && !val_text.containsn(q_value)) {
						continue;
					}
				}
				total++;
				if (matches.size() < max) {
					Dictionary m;
					m["scene"] = paths[fi];
					m["node"] = _clean_node_path(st->get_node_path(n));
					m["type"] = type;
					if (!script_path.is_empty()) {
						m["script"] = script_path;
					}
					if (!inst_path.is_empty()) {
						m["instance"] = inst_path;
					}
					if (!q_prop.is_empty()) {
						m["value"] = agent_to_json(prop_val);
					}
					if (!note.is_empty()) {
						m["note"] = note;
					}
					matches.push_back(m);
				}
			}
		}
		r["scenes_scanned"] = scanned;
	} else {
		return _err("find must be nodes, connections, uses or text");
	}
	r["matches"] = matches;
	r["count"] = total;
	if (total > matches.size()) {
		r["truncated"] = true;
	}
	return r;
}

/* ---- interactive game sessions ---------------------------------------- */

// The game runs as a child process that stops after every step and waits
// for the next command over a loopback socket. Time only moves when the
// agent steps it.
class AgentGameSession : public RefCounted {
	GDSOFTCLASS(AgentGameSession, RefCounted);

public:
	String id;
	ProcessID pid = 0;
	Ref<TCPServer> server;
	AgentLineChannel chan;
	String token;
	String out_dir;
	String mode;
	String note;
	String scene;
	int next_id = 1;
	bool ready = false;
	bool busy = false;
	bool dead = false;

	bool alive() {
		return !dead && pid && OS::get_singleton()->is_process_running(pid);
	}
	void kill() {
		chan.close();
		if (server.is_valid()) {
			server->stop();
		}
		if (pid && OS::get_singleton()->is_process_running(pid)) {
			OS::get_singleton()->kill(pid);
		}
		dead = true;
	}
	~AgentGameSession() {
		kill();
	}
};

static void _split_log(const Array &p_log, Dictionary &r) {
	Array errors, prints, warnings;
	for (int i = 0; i < p_log.size(); i++) {
		Dictionary e = p_log[i];
		String k = e.get("kind", "");
		e.erase("seq");
		if (k == "print" || k == "stderr") {
			String m = e["message"];
			if (!m.is_empty() && !m.begins_with("Godot Engine v") && !m.begins_with("OpenGL API")) {
				prints.push_back(m);
			}
		} else if (k == "warning") {
			warnings.push_back(e);
		} else {
			errors.push_back(e);
		}
	}
	if (prints.size() > 80) {
		prints = prints.slice(prints.size() - 80);
	}
	r["errors"] = errors;
	if (!warnings.is_empty()) {
		r["warnings"] = warnings;
	}
	if (!prints.is_empty()) {
		r["prints"] = prints;
	}
}

static void _inline_image(Dictionary &r, const Dictionary &p_shot) {
	if (!p_shot.has("path")) {
		return;
	}
	Vector<uint8_t> bytes = FileAccess::get_file_as_bytes(p_shot["path"]);
	if (bytes.is_empty()) {
		return;
	}
	Array imgs;
	Dictionary im;
	im["data"] = CryptoCore::b64_encode_str(bytes.ptr(), bytes.size());
	im["mime"] = "image/png";
	imgs.push_back(im);
	r["_images"] = imgs;
}

class AgentSessionJob : public AgentJob {
	GDSOFTCLASS(AgentSessionJob, AgentJob);

public:
	Ref<AgentGameSession> session;
	Dictionary request; // sent once the game is ready
	int request_id = 0;
	bool sent = false;
	bool is_start = false;
	bool is_stop = false;
	bool inline_images = true;
	uint64_t start_msec = 0;
	uint64_t timeout_msec = 60000;
	HashMap<String, Ref<AgentGameSession>> *registry = nullptr;

	void cancel() override {
		if (session.is_valid()) {
			session->busy = false;
		}
	}

	bool _fail(Dictionary &r, const String &p_msg, bool p_kill) {
		r["error"] = p_msg;
		r["session"] = session->id;
		if (p_kill) {
			session->kill();
			if (registry) {
				registry->erase(session->id);
			}
			r["session_closed"] = true;
		}
		session->busy = false;
		return true;
	}

	bool poll(Dictionary &r) override {
		bool timed_out = OS::get_singleton()->get_ticks_msec() - start_msec > timeout_msec;
		if (!session->ready) {
			if (session->server->is_connection_available()) {
				session->chan.set_peer(session->server->take_connection());
			}
			Dictionary hello;
			if (session->chan.read_message(hello)) {
				if (String(hello.get("event", "")) != "ready" || String(hello.get("token", "")) != session->token) {
					return _fail(r, "an unexpected program connected to the session port", true);
				}
				session->ready = true;
				session->server->stop(); // one game per session
			} else if (!session->alive()) {
				return _fail(r, "the game exited during startup (crash, a script error in _ready, or quit()). Try run_game with the same scene to see its log.", true);
			} else if (timed_out) {
				return _fail(r, "the game did not start in time", true);
			} else {
				return false;
			}
		}
		if (!sent) {
			request_id = session->next_id++;
			request["id"] = request_id;
			if (!session->chan.send(request)) {
				return _fail(r, "lost the connection to the game", true);
			}
			sent = true;
			return false;
		}
		Dictionary msg;
		while (session->chan.read_message(msg)) {
			if ((int)msg.get("id", -1) != request_id) {
				continue;
			}
			session->busy = false;
			r["session"] = session->id;
			if (msg.has("error")) {
				r["error"] = msg["error"];
			}
			r["frame"] = msg.get("frame", 0);
			if (msg.has("time_s")) {
				r["time_s"] = msg["time_s"];
			}
			if (msg.has("stopped_by")) {
				r["stopped_by"] = msg["stopped_by"];
			}
			if (msg.has("evals")) {
				r["evals"] = msg["evals"];
			}
			if (msg.has("snapshot")) {
				r["snapshot"] = msg["snapshot"];
			}
			_split_log(msg.get("log", Array()), r);
			if (msg.has("screenshot")) {
				Dictionary shot = msg["screenshot"];
				r["screenshot"] = shot;
				if (inline_images) {
					_inline_image(r, shot);
				}
			}
			if (is_start) {
				r["mode"] = session->mode;
				r["scene"] = session->scene;
				if (!session->note.is_empty()) {
					r["note"] = session->note;
				}
				r["hint"] = "paused at frame 1. game_step advances it; nothing moves between calls.";
			}
			if (is_stop) {
				r["stopped"] = true;
				session->kill();
				if (registry) {
					registry->erase(session->id);
				}
			}
			return true;
		}
		if (!session->alive() || !session->chan.is_connected()) {
			if (is_stop) {
				r["stopped"] = true;
				r["session"] = session->id;
				session->kill();
				if (registry) {
					registry->erase(session->id);
				}
				return true;
			}
			return _fail(r, "the game process ended during this step (crash or a quit() call). Session closed; logs: use run_game to reproduce.", true);
		}
		if (timed_out) {
			if (is_stop) {
				r["stopped"] = true;
				r["session"] = session->id;
				session->kill();
				if (registry) {
					registry->erase(session->id);
				}
				return true;
			}
			return _fail(r, "timed out waiting for the game (it may be stuck in an infinite loop). Session closed.", true);
		}
		return false;
	}
};

Ref<AgentGameSession> AgentTools::_find_session(const Dictionary &a, String &r_err) {
	String id = a.get("session", last_session);
	if (id.is_empty() || !sessions.has(id)) {
		r_err = id.is_empty() ? String("no game session; call game_start first") : String("no session " + id + " (it may have ended; call game_start)");
		return Ref<AgentGameSession>();
	}
	Ref<AgentGameSession> s = sessions[id];
	if (!s->alive()) {
		sessions.erase(id);
		r_err = "session " + id + " has ended (the game exited)";
		return Ref<AgentGameSession>();
	}
	if (s->busy) {
		r_err = "session " + id + " is still answering a previous call";
		return Ref<AgentGameSession>();
	}
	return s;
}

Dictionary AgentTools::_game_start(const Dictionary &a) {
	for (KeyValue<String, Ref<AgentGameSession>> &kv : sessions) {
		if (!kv.value->alive()) {
			kv.value->dead = true;
		}
	}
	if (sessions.size() >= 4) {
		return _err("too many game sessions open; game_stop one first");
	}
	Ref<AgentGameSession> s;
	s.instantiate();
	s->server.instantiate();
	if (s->server->listen(0, IPAddress("127.0.0.1")) != OK) {
		return _err("cannot open a loopback port for the game session");
	}
	s->out_dir = _new_run_dir();
	String spec_path = s->out_dir.path_join("spec.json");
	List<String> args;
	String e = _game_args(a, spec_path, args, s->mode, s->note, s->scene);
	if (!e.is_empty()) {
		return _err(e);
	}
	Ref<Crypto> crypto = Crypto::create();
	if (crypto.is_valid()) {
		PackedByteArray rnd = crypto->generate_random_bytes(16);
		s->token = String::hex_encode_buffer(rnd.ptr(), rnd.size());
	} else {
		s->token = itos(OS::get_singleton()->get_ticks_usec());
	}
	Dictionary sess;
	sess["port"] = s->server->get_local_port();
	sess["token"] = s->token;
	sess["idle_timeout_s"] = a.get("idle_timeout_s", 1800);
	Dictionary spec;
	spec["session"] = sess;
	spec["seed"] = a.get("seed", 1);
	spec["fps"] = CLAMP((int)a.get("fps", 60), 1, 1000);
	spec["out_dir"] = s->out_dir;
	if (!_write_json(spec_path, spec)) {
		return _err("cannot write the session spec");
	}
	if (OS::get_singleton()->create_process(OS::get_singleton()->get_executable_path(), args, &s->pid) != OK) {
		return _err("could not start the game process");
	}
	static int counter = 0;
	s->id = vformat("g%d", ++counter);
	sessions[s->id] = s;
	last_session = s->id;
	s->busy = true;

	Ref<AgentSessionJob> job;
	job.instantiate();
	job->session = s;
	job->registry = &sessions;
	job->is_start = true;
	Dictionary req;
	req["cmd"] = "step";
	req["frames"] = 0;
	req["screenshot"] = a.get("screenshot", s->mode != "headless");
	req["snapshot"] = a.get("snapshot", false);
	job->request = req;
	job->inline_images = String(a.get("images", "inline")) == "inline";
	job->start_msec = OS::get_singleton()->get_ticks_msec();
	job->timeout_msec = (uint64_t)((double)a.get("timeout_s", 60.0) * 1000.0);
	Dictionary d;
	d["_job"] = job;
	return d;
}

Dictionary AgentTools::_game_step(const Dictionary &a) {
	String e;
	Ref<AgentGameSession> s = _find_session(a, e);
	if (s.is_null()) {
		return _err(e);
	}
	Dictionary req;
	req["cmd"] = "step";
	req["frames"] = MAX(0, (int)a.get("frames", 1));
	if (a.has("inputs")) {
		req["inputs"] = a["inputs"];
	}
	if (a.has("until")) {
		Variant u = a["until"];
		if (u.get_type() == Variant::STRING) {
			Dictionary ud;
			ud["expr"] = u;
			u = ud;
		}
		req["until"] = u;
	}
	if (a.has("evals")) {
		req["evals"] = a["evals"];
	}
	req["screenshot"] = a.get("screenshot", false);
	req["snapshot"] = a.get("snapshot", false);
	if (a.has("snapshot_depth")) {
		req["snapshot_depth"] = a["snapshot_depth"];
	}
	s->busy = true;
	Ref<AgentSessionJob> job;
	job.instantiate();
	job->session = s;
	job->registry = &sessions;
	job->request = req;
	job->inline_images = String(a.get("images", "inline")) == "inline";
	job->start_msec = OS::get_singleton()->get_ticks_msec();
	job->timeout_msec = (uint64_t)((double)a.get("timeout_s", 120.0) * 1000.0);
	Dictionary d;
	d["_job"] = job;
	return d;
}

Dictionary AgentTools::_game_stop(const Dictionary &a) {
	String id = a.get("session", last_session);
	if (id.is_empty() || !sessions.has(id)) {
		Dictionary r;
		r["stopped"] = false;
		r["note"] = "no such session (already ended)";
		return r;
	}
	Ref<AgentGameSession> s = sessions[id];
	if (!s->alive() || !s->ready) {
		s->kill();
		sessions.erase(id);
		Dictionary r;
		r["stopped"] = true;
		r["session"] = id;
		return r;
	}
	if (s->busy) {
		s->kill();
		sessions.erase(id);
		Dictionary r;
		r["stopped"] = true;
		r["session"] = id;
		r["note"] = "killed while a step was running";
		return r;
	}
	s->busy = true;
	Ref<AgentSessionJob> job;
	job.instantiate();
	job->session = s;
	job->registry = &sessions;
	job->is_stop = true;
	Dictionary req;
	req["cmd"] = "quit";
	job->request = req;
	job->start_msec = OS::get_singleton()->get_ticks_msec();
	job->timeout_msec = 5000;
	Dictionary d;
	d["_job"] = job;
	return d;
}

/* ---------------------------------------------------------------------- */

Dictionary AgentTools::_logs(const Dictionary &a) {
	AgentLogger *lg = AgentLogger::get_singleton();
	if (!lg) {
		return _err("logger not installed");
	}
	PackedStringArray kinds;
	Array k = a.get("kinds", Array());
	for (int i = 0; i < k.size(); i++) {
		kinds.push_back(k[i]);
	}
	Dictionary r;
	if (String(a.get("source", "engine")) == "activity") {
		r["activity"] = AgentActivity::get_entries(a.get("limit", 50), a.get("reads", false));
		return r;
	}
	r["entries"] = lg->get_entries((uint64_t)(int64_t)a.get("since", 0), kinds, a.get("limit", 200));
	r["last_seq"] = (int64_t)lg->get_last_seq();
	return r;
}

/* ---------------------------------------------------------------------- */

Dictionary AgentTools::_editor_eval(const Dictionary &a) {
	String code = a.get("code", "");
	PackedStringArray lines = code.replace("\r", "").split("\n");
	String src = "@tool\nextends RefCounted\n\nfunc __agent_run():\n";
	for (const String &l : lines) {
		src += "\t" + l + "\n";
	}
	src += "\treturn null\n";

	Dictionary chk = check_gdscript(src, "res://__agent_eval.gd");
	if (!(bool)chk["ok"]) {
		Array errs = chk["errors"];
		for (int i = 0; i < errs.size(); i++) {
			Dictionary e = errs[i];
			e["line"] = (int)e["line"] - 4; // map back to the user's code
		}
		Dictionary r = _err("compile error");
		r["errors"] = errs;
		return r;
	}

	Ref<GDScript> script;
	script.instantiate();
	script->set_source_code(src);
	script->set_path("res://__agent_eval.gd", true);
	uint64_t seq = AgentLogger::get_singleton() ? AgentLogger::get_singleton()->get_last_seq() : 0;
	Error err = script->reload();
	if (err != OK) {
		return _err("script failed to load");
	}
	Ref<RefCounted> obj;
	obj.instantiate();
	obj->set_script(script);
	Variant ret = obj->call("__agent_run");
	Dictionary r;
	r["value"] = agent_to_json(ret);
	if (AgentLogger::get_singleton()) {
		Array entries = AgentLogger::get_singleton()->get_entries(seq, PackedStringArray(), 100);
		Array prints, errors;
		for (int i = 0; i < entries.size(); i++) {
			Dictionary e = entries[i];
			if (String(e["kind"]) == "print") {
				prints.push_back(e["message"]);
			} else if (String(e["kind"]) != "stderr") {
				errors.push_back(e);
			}
		}
		r["prints"] = prints;
		if (!errors.is_empty()) {
			r["errors"] = errors;
		}
	}
	obj->set_script(Variant());
	return r;
}



/* ---- project tools: res://agent_tools/*.gd ----------------------------- */

// A project can add its own tools. Each file in res://agent_tools/ is a
// @tool script with DESCRIPTION, PARAMS (JSON Schema properties), optional
// REQUIRED, and func run(args: Dictionary). It appears as project_<file>.
static const char *PROJECT_TOOLS_DIR = "res://agent_tools";

static Ref<Script> _load_project_tool(const String &p_name, String &r_err) {
	String path = String(PROJECT_TOOLS_DIR).path_join(p_name + ".gd");
	if (!FileAccess::exists(path)) {
		r_err = "no project tool " + p_name + " (" + path + ")";
		return Ref<Script>();
	}
	Ref<Script> sc = ResourceLoader::load(path, "Script", ResourceFormatLoader::CACHE_MODE_REPLACE);
	bool compiled = sc.is_valid() && sc->is_script_valid();
	if (compiled && !sc->is_tool()) {
		r_err = "project tool " + path + " must start with @tool";
		return Ref<Script>();
	}
	if (!compiled || !sc->can_instantiate()) {
		r_err = "project tool " + path + " does not compile; run script_check on it";
		return Ref<Script>();
	}
	if (!sc->has_method("run")) {
		r_err = "project tool " + path + " has no func run(args: Dictionary)";
		return Ref<Script>();
	}
	return sc;
}

Array AgentTools::project_tool_specs(Array *r_errors) {
	Array out;
	Ref<DirAccess> da = DirAccess::open(PROJECT_TOOLS_DIR);
	if (da.is_null()) {
		return out;
	}
	PackedStringArray files = da->get_files();
	for (const String &f : files) {
		if (f.get_extension() != "gd") {
			continue;
		}
		String name = f.get_basename();
		if (!name.is_valid_ascii_identifier()) {
			continue;
		}
		if (_is_builtin("project_" + name)) {
			if (r_errors) {
				r_errors->push_back("res://agent_tools/" + f + " clashes with the built-in tool project_" + name + "; rename it");
			}
			continue;
		}
		String err;
		Ref<Script> sc = _load_project_tool(name, err);
		if (sc.is_null()) {
			if (r_errors) {
				r_errors->push_back(err);
			}
			continue;
		}
		HashMap<StringName, Variant> consts;
		sc->get_constants(&consts);
		Dictionary schema;
		schema["type"] = "object";
		schema["properties"] = consts.has("PARAMS") ? Dictionary(consts["PARAMS"]) : Dictionary();
		if (consts.has("REQUIRED")) {
			schema["required"] = consts["REQUIRED"];
		}
		Dictionary t;
		t["name"] = "project_" + name;
		t["description"] = String("[project tool] ") + (consts.has("DESCRIPTION") ? String(consts["DESCRIPTION"]) : String("(no DESCRIPTION)"));
		t["inputSchema"] = schema;
		out.push_back(t);
	}
	return out;
}

bool AgentTools::_is_builtin(const String &p_name) const {
	for (int i = 0; i < tool_list.size(); i++) {
		if (String(Dictionary(tool_list[i])["name"]) == p_name) {
			return true;
		}
	}
	return false;
}

Array AgentTools::get_tool_list() {
	Array all = tool_list.duplicate();
	all.append_array(project_tool_specs(nullptr));
	return all;
}

Dictionary AgentTools::_project_tool(const String &p_name, const Dictionary &a) {
	String err;
	Ref<Script> sc = _load_project_tool(p_name, err);
	if (sc.is_null()) {
		return _err(err);
	}
	uint64_t seq = AgentLogger::get_singleton() ? AgentLogger::get_singleton()->get_last_seq() : 0;
	Object *obj = ClassDB::instantiate(sc->get_instance_base_type());
	if (!obj) {
		return _err("cannot create the tool's base type " + String(sc->get_instance_base_type()));
	}
	obj->set_script(sc);
	Variant arg = a;
	const Variant *argp = &arg;
	Callable::CallError ce;
	Variant ret = obj->callp("run", &argp, 1, ce);
	Dictionary r;
	if (ce.error != Callable::CallError::CALL_OK) {
		r = _err("run(args) could not be called: " + Variant::get_callable_error_text(Callable(obj, "run"), &argp, 1, ce));
	} else {
		r["value"] = agent_to_json(ret);
	}
	if (AgentLogger::get_singleton()) {
		Array entries = AgentLogger::get_singleton()->get_entries(seq, PackedStringArray(), 100);
		Array prints, errors;
		for (int i = 0; i < entries.size(); i++) {
			Dictionary e = entries[i];
			if (String(e["kind"]) == "print") {
				prints.push_back(e["message"]);
			} else if (String(e["kind"]) != "stderr") {
				errors.push_back(e);
			}
		}
		if (!prints.is_empty()) {
			r["prints"] = prints;
		}
		if (!errors.is_empty()) {
			r["errors"] = errors;
		}
	}
	if (!Object::cast_to<RefCounted>(obj)) {
		if (Node *n = Object::cast_to<Node>(obj)) {
			if (!n->is_inside_tree()) {
				memdelete(n);
			}
		} else {
			memdelete(obj);
		}
	} else {
		Ref<RefCounted> keep(Object::cast_to<RefCounted>(obj)); // freed when this goes
	}
	return r;
}

/* ---- brief results: the same facts in fewer tokens --------------------- */

static Dictionary _brief_log_entry(const Dictionary &p_e) {
	Dictionary e = p_e.duplicate();
	e.erase("seq");
	e.erase("function");
	e.erase("time");
	if (e.has("backtrace")) {
		Array bt = e["backtrace"];
		if (bt.size() > 3) {
			e["backtrace"] = bt.slice(0, 3);
		}
	}
	return e;
}

static bool _is_empty_value(const Variant &p_v) {
	switch (p_v.get_type()) {
		case Variant::ARRAY:
			return Array(p_v).is_empty();
		case Variant::DICTIONARY:
			return Dictionary(p_v).is_empty();
		case Variant::STRING:
			return String(p_v).is_empty();
		default:
			return false;
	}
}

Dictionary agent_brief(const Dictionary &p_result) {
	Dictionary r = p_result.duplicate();
	r.erase("hint");
	r.erase("undo");
	r.erase("bytes");
	r.erase("seconds");
	r.erase("time_s");
	if (r.has("exit_code") && (int)r["exit_code"] == 0) {
		r.erase("exit_code");
	}
	if (r.has("errors") && r["errors"].get_type() == Variant::ARRAY) {
		Array errs = r["errors"];
		if (!r.has("ok") && !r.has("error")) {
			r["ok"] = errs.is_empty();
		}
		Array out;
		for (int i = 0; i < errs.size() && i < 20; i++) {
			out.push_back(errs[i].get_type() == Variant::DICTIONARY ? Variant(_brief_log_entry(errs[i])) : errs[i]);
		}
		if (errs.size() > 20) {
			r["errors_more"] = errs.size() - 20;
		}
		r["errors"] = out;
	}
	if (r.has("warnings") && r["warnings"].get_type() == Variant::ARRAY) {
		Array w = r["warnings"];
		Array out;
		for (int i = 0; i < w.size() && i < 3; i++) {
			out.push_back(w[i].get_type() == Variant::DICTIONARY ? Variant(_brief_log_entry(w[i])) : w[i]);
		}
		if (w.size() > 3) {
			r["warnings_more"] = w.size() - 3;
		}
		r["warnings"] = out;
	}
	if (r.has("prints") && r["prints"].get_type() == Variant::ARRAY) {
		Array pr = r["prints"];
		if (pr.size() > 20) {
			r["prints_dropped"] = pr.size() - 20;
			r["prints"] = pr.slice(pr.size() - 20);
		}
	}
	if (r.has("screenshot") && r["screenshot"].get_type() == Variant::DICTIONARY) {
		Dictionary sh = Dictionary(r["screenshot"]).duplicate();
		sh.erase("width");
		sh.erase("height");
		if (r.has("_images")) {
			sh.erase("path"); // the picture is attached
		}
		r["screenshot"] = sh;
	}
	if (r.has("changes") && r["changes"].get_type() == Variant::ARRAY) {
		// Only what actually changed; a set to the same value is worth a flag.
		Array ch = r["changes"];
		Array out;
		for (int i = 0; i < ch.size(); i++) {
			Dictionary c = ch[i];
			if (String(c.get("op", "")) == "groups" && _is_empty_value(c.get("added", Array())) && _is_empty_value(c.get("removed", Array()))) {
				continue;
			}
			Dictionary d = c.duplicate();
			if (d.has("added") && _is_empty_value(d["added"])) {
				d.erase("added");
			}
			if (d.has("removed") && _is_empty_value(d["removed"])) {
				d.erase("removed");
			}
			out.push_back(d);
		}
		r["changes"] = out;
	}
	Array keys = r.keys();
	for (int i = 0; i < keys.size(); i++) {
		const Variant &k = keys[i];
		if (String(k) == "errors" || String(k) == "changes" || String(k) == "evals" || String(k) == "files" || String(k) == "entries" || String(k) == "nodes") {
			continue; // an empty list here is an answer
		}
		if (_is_empty_value(r[k])) {
			r.erase(k);
		}
	}
	return r;
}

bool AgentTools::has_live_sessions() {
	for (KeyValue<String, Ref<AgentGameSession>> &kv : sessions) {
		if (kv.value->alive()) {
			return true;
		}
	}
	return false;
}

/* ---------------------------------------------------------------------- */

Dictionary AgentTools::call(const String &p_name, const Dictionary &p_args) {
	Dictionary out = _dispatch(p_name, p_args);
	if (p_name != "guide" && p_name != "logs") {
		AgentActivity::record(p_name, p_args, out);
	}
	return out;
}

Dictionary AgentTools::_dispatch(const String &p_name, const Dictionary &p_args) {
	if (p_name.begins_with("project_") && !_is_builtin(p_name)) {
		return _project_tool(p_name.trim_prefix("project_"), p_args);
	}
	if (p_name == "guide") {
		return _guide(p_args);
	} else if (p_name == "project_info") {
		return _project_info(p_args);
	} else if (p_name == "fs_list") {
		return _fs_list(p_args);
	} else if (p_name == "file_read") {
		return _file_read(p_args);
	} else if (p_name == "file_write") {
		return _file_write(p_args);
	} else if (p_name == "fs_scan") {
		return _fs_scan(p_args);
	} else if (p_name == "scene_tree") {
		return _scene_tree(p_args);
	} else if (p_name == "node_inspect") {
		return _node_inspect(p_args);
	} else if (p_name == "scene_create") {
		return _scene_create(p_args);
	} else if (p_name == "scene_edit") {
		return _scene_edit(p_args);
	} else if (p_name == "script_check") {
		return _script_check(p_args);
	} else if (p_name == "api") {
		return _api(p_args);
	} else if (p_name == "scene_preview") {
		return _scene_preview(p_args);
	} else if (p_name == "project_query") {
		return _project_query(p_args);
	} else if (p_name == "run_game") {
		return _run_game(p_args);
	} else if (p_name == "logs") {
		return _logs(p_args);
	} else if (p_name == "editor_eval") {
		return _editor_eval(p_args);
	} else if (p_name == "undo") {
		return _undo(p_args);
	} else if (p_name == "game_start") {
		return _game_start(p_args);
	} else if (p_name == "game_step") {
		return _game_step(p_args);
	} else if (p_name == "game_stop") {
		return _game_stop(p_args);
	}
	return _err("unknown tool " + p_name);
}

AgentTools::AgentTools() {
	tool_list = JSON::parse_string(String::utf8(AGENT_TOOL_SPECS));
}

AgentTools::~AgentTools() {
	for (KeyValue<String, Ref<AgentGameSession>> &kv : sessions) {
		kv.value->kill();
	}
	sessions.clear();
}
