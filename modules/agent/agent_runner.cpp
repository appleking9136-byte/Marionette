/**************************************************************************/
/*  agent_runner.cpp                                                      */
/**************************************************************************/
/* Godot Agent fork. MIT licensed, same as Godot Engine.                  */
/**************************************************************************/

#include "agent_runner.h"

#include "agent_channel.h"
#include "agent_json.h"
#include "agent_logger.h"

#include "core/input/input.h"
#include "core/input/input_event.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/image.h"
#include "core/io/json.h"
#include "core/math/expression.h"
#include "core/math/math_funcs.h"
#include "core/os/keyboard.h"
#include "core/os/os.h"
#include "core/config/engine.h"
#include "servers/display/display_server.h"
#include "servers/rendering/rendering_server.h"
#include "scene/main/scene_tree.h"
#include "scene/main/viewport.h"
#include "scene/main/window.h"
#include "scene/resources/texture.h"

#ifdef TOOLS_ENABLED
#include "core/io/resource_loader.h"
#include "scene/2d/camera_2d.h"
#include "scene/2d/node_2d.h"
#include "scene/2d/sprite_2d.h"
#include "scene/3d/camera_3d.h"
#include "scene/3d/light_3d.h"
#include "scene/3d/visual_instance_3d.h"
#include "scene/3d/world_environment.h"
#include "scene/gui/control.h"
#include "scene/resources/environment.h"
#include "scene/resources/packed_scene.h"
#endif

namespace {
String g_spec_path;
Dictionary g_spec;
bool g_loaded = false;
bool g_done = false;
int g_frame = 0;
int g_frames = 60;
Array g_evals_out;
Array g_shots_out;
Array g_pending_releases; // {frame, event}
String g_out_dir;

// Session mode (game_start): the game waits for commands between steps.
bool g_session = false;
AgentLineChannel g_chan;
int g_target = 0;
Dictionary g_until;
int g_until_max = 0;
Variant g_step_id;
Dictionary g_step_req;
bool g_step_pending = false;
Array g_scheduled; // {frame, input}
uint64_t g_log_seq = 0;
uint64_t g_idle_timeout_msec = 1800000;
int g_fps = 60;

// Preview mode (scene_preview): load a scene without running it and draw it
// from several cameras.
bool g_preview = false;
Dictionary g_preview_info;
Vector<Ref<Image>> g_preview_imgs;
} // namespace

String AgentRunner::spec_path_from_cmdline() {
	for (const String &a : OS::get_singleton()->get_cmdline_args()) {
		if (a.begins_with("--agent-run=")) {
			return a.substr(String("--agent-run=").length());
		}
	}
	return String();
}

void AgentRunner::early_init(const String &p_spec_path) {
	g_spec_path = p_spec_path;
	Ref<FileAccess> f = FileAccess::open(p_spec_path, FileAccess::READ);
	if (f.is_null()) {
		ERR_PRINT("agent-run: cannot read spec " + p_spec_path);
		return;
	}
	Variant v = JSON::parse_string(f->get_as_text());
	if (v.get_type() != Variant::DICTIONARY) {
		ERR_PRINT("agent-run: spec is not a JSON object");
		return;
	}
	g_spec = v;
	g_loaded = true;
	g_frames = MAX(1, (int)g_spec.get("frames", 60));
	g_out_dir = g_spec.get("out_dir", p_spec_path.get_base_dir());
	Math::seed((uint64_t)(int64_t)g_spec.get("seed", 1));
	g_session = g_spec.has("session");
	g_fps = MAX(1, (int)g_spec.get("fps", 60));
	g_preview = g_spec.has("preview");
}

static Ref<InputEvent> _make_event(const Dictionary &p_in, bool p_pressed, String &r_err) {
	String type = p_in.get("type", "action");
	if (type == "action") {
		Ref<InputEventAction> ev;
		ev.instantiate();
		ev->set_action(StringName(String(p_in.get("action", ""))));
		ev->set_pressed(p_pressed);
		ev->set_strength(p_pressed ? (float)(double)p_in.get("strength", 1.0) : 0.0f);
		return ev;
	} else if (type == "key") {
		Key k = find_keycode(String(p_in.get("key", "")));
		if (k == Key::NONE) {
			r_err = "unknown key " + String(p_in.get("key", ""));
			return Ref<InputEvent>();
		}
		Ref<InputEventKey> ev;
		ev.instantiate();
		ev->set_keycode(k);
		ev->set_physical_keycode(k);
		ev->set_pressed(p_pressed);
		return ev;
	} else if (type == "mouse_button") {
		Ref<InputEventMouseButton> ev;
		ev.instantiate();
		ev->set_button_index((MouseButton)(int)p_in.get("button", 1));
		Array pos = p_in.get("position", Array());
		if (pos.size() == 2) {
			ev->set_position(Vector2(pos[0], pos[1]));
			ev->set_global_position(Vector2(pos[0], pos[1]));
		}
		ev->set_pressed(p_pressed);
		if (p_pressed) {
			ev->set_button_mask(mouse_button_to_mask((MouseButton)(int)p_in.get("button", 1)));
		}
		return ev;
	} else if (type == "mouse_motion") {
		Ref<InputEventMouseMotion> ev;
		ev.instantiate();
		Array pos = p_in.get("position", Array());
		if (pos.size() == 2) {
			ev->set_position(Vector2(pos[0], pos[1]));
			ev->set_global_position(Vector2(pos[0], pos[1]));
		}
		Array rel = p_in.get("relative", Array());
		if (rel.size() == 2) {
			ev->set_relative(Vector2(rel[0], rel[1]));
		}
		return ev;
	}
	r_err = "unknown input type " + type;
	return Ref<InputEvent>();
}

static Node *_eval_base(SceneTree *p_tree, const Dictionary &p_e) {
	Node *base = p_tree->get_current_scene();
	if (!base) {
		base = p_tree->get_root();
	}
	String np = p_e.get("node", "");
	if (!np.is_empty()) {
		Node *n = base->get_node_or_null(NodePath(np));
		if (!n) {
			n = p_tree->get_root()->get_node_or_null(NodePath(np));
		}
		return n;
	}
	return base;
}

static Dictionary _do_eval(SceneTree *p_tree, const Dictionary &p_e, bool &r_truthy) {
	Dictionary out;
	r_truthy = false;
	out["frame"] = g_frame;
	out["expr"] = p_e.get("expr", "");
	if (p_e.has("node")) {
		out["node"] = p_e["node"];
	}
	Node *base = _eval_base(p_tree, p_e);
	if (!base) {
		out["error"] = "node not found: " + String(p_e.get("node", ""));
		return out;
	}
	Ref<Expression> ex;
	ex.instantiate();
	Error perr = ex->parse(p_e.get("expr", ""));
	if (perr != OK) {
		out["error"] = ex->get_error_text();
		return out;
	}
	Variant r = ex->execute(Array(), base, false);
	if (ex->has_execute_failed()) {
		out["error"] = ex->get_error_text();
	} else {
		out["value"] = agent_to_json(r);
		r_truthy = r.booleanize();
	}
	return out;
}

static Dictionary _snapshot(Node *p_node, int p_depth, int p_max_depth) {
	Dictionary d;
	d["name"] = p_node->get_name();
	d["type"] = p_node->get_class();
	Variant pos = p_node->get("global_position");
	if (pos.get_type() != Variant::NIL) {
		d["global_position"] = agent_to_json(pos);
	}
	Variant vis = p_node->get("visible");
	if (vis.get_type() == Variant::BOOL && !(bool)vis) {
		d["visible"] = false;
	}
	if (p_depth < p_max_depth && p_node->get_child_count() > 0) {
		Array ch;
		for (int i = 0; i < p_node->get_child_count(); i++) {
			ch.push_back(_snapshot(p_node->get_child(i), p_depth + 1, p_max_depth));
		}
		d["children"] = ch;
	}
	return d;
}

static Dictionary _tree_snapshot(SceneTree *p_tree, int p_depth) {
	Node *root = p_tree->get_current_scene() ? p_tree->get_current_scene() : p_tree->get_root();
	return _snapshot(root, 0, p_depth);
}

// Draws the current state first, so the picture matches what evals see on
// this same frame (idle callbacks run before the frame is drawn).
static Dictionary _screenshot(SceneTree *p_tree, const String &p_suffix = String()) {
	Dictionary s;
	s["frame"] = g_frame;
	RenderingServer *rs = RenderingServer::get_singleton();
	if (rs && DisplayServer::get_singleton() && DisplayServer::get_singleton()->get_name() != "headless") {
		rs->draw(false, 0.0);
	}
	Ref<ViewportTexture> tex = p_tree->get_root()->get_texture();
	Ref<Image> img = tex.is_valid() ? tex->get_image() : Ref<Image>();
	if (img.is_valid() && !img->is_empty()) {
		String p = g_out_dir.path_join(vformat("frame_%05d%s.png", g_frame, p_suffix));
		img->save_png(p);
		s["path"] = p;
		s["width"] = img->get_width();
		s["height"] = img->get_height();
	} else {
		s["error"] = "no image (headless run, or the renderer produced nothing)";
	}
	return s;
}

static void _fire_input(const Dictionary &p_in, int p_frame) {
	bool pressed = p_in.get("pressed", true);
	String err;
	Ref<InputEvent> ev = _make_event(p_in, pressed, err);
	if (ev.is_null()) {
		ERR_PRINT("agent-run input: " + err);
		return;
	}
	Input::get_singleton()->parse_input_event(ev);
	int hold = p_in.get("frames", 0);
	if (pressed && hold > 0 && String(p_in.get("type", "action")) != "mouse_motion") {
		Ref<InputEvent> rel = _make_event(p_in, false, err);
		Dictionary r;
		r["frame"] = p_frame + hold;
		r["event"] = rel;
		g_pending_releases.push_back(r);
	}
}

static void _apply_releases(int p_frame) {
	for (int i = g_pending_releases.size() - 1; i >= 0; i--) {
		Dictionary r = g_pending_releases[i];
		if ((int)r["frame"] <= p_frame) {
			Ref<InputEvent> ev = r["event"];
			Input::get_singleton()->parse_input_event(ev);
			g_pending_releases.remove_at(i);
		}
	}
}

static Array _new_log() {
	Array out;
	AgentLogger *lg = AgentLogger::get_singleton();
	if (!lg) {
		return out;
	}
	out = lg->get_entries(g_log_seq, PackedStringArray(), 300);
	g_log_seq = lg->get_last_seq();
	return out;
}

void AgentRunner::cleanup() {
	// Drop every Ref before the engine tears down ObjectDB.
	g_pending_releases.clear();
	g_scheduled.clear();
	g_evals_out.clear();
	g_shots_out.clear();
	g_spec.clear();
	g_preview_info.clear();
	g_preview_imgs.clear();
	g_step_req.clear();
	g_until.clear();
	g_chan.close();
}

static void _finish(SceneTree *p_tree) {
	g_done = true;
	Dictionary result;
	result["frames_run"] = g_frame;
	result["evals"] = g_evals_out;
	result["screenshots"] = g_shots_out;
	if (g_preview) {
		result["preview"] = g_preview_info;
	}
	if ((bool)g_spec.get("snapshot", false)) {
		result["snapshot"] = _tree_snapshot(p_tree, (int)g_spec.get("snapshot_depth", 4));
	}
	if (AgentLogger::get_singleton()) {
		result["log"] = AgentLogger::get_singleton()->get_entries(0, PackedStringArray(), 400);
	}
	String out = g_spec.get("result_path", g_out_dir.path_join("result.json"));
	Ref<FileAccess> f = FileAccess::open(out, FileAccess::WRITE);
	if (f.is_valid()) {
		f->store_string(JSON::stringify(result, " ", false));
		f->close();
	}
	g_pending_releases.clear();
	p_tree->quit(0);
}

/* ---- session mode ---------------------------------------------------- */

// Answers a request that does not advance time (evals, screenshot,
// snapshot), or the end of a step.
static Dictionary _observe(SceneTree *p_tree, const Dictionary &p_req) {
	Dictionary out;
	out["frame"] = g_frame;
	out["time_s"] = (double)g_frame / g_fps;
	Array evals = p_req.get("evals", Array());
	if (!evals.is_empty()) {
		Array res;
		for (int i = 0; i < evals.size(); i++) {
			Dictionary e;
			if (evals[i].get_type() == Variant::STRING) {
				e["expr"] = evals[i];
			} else {
				e = evals[i];
			}
			bool t;
			res.push_back(_do_eval(p_tree, e, t));
		}
		out["evals"] = res;
	}
	if ((bool)p_req.get("snapshot", false)) {
		out["snapshot"] = _tree_snapshot(p_tree, (int)p_req.get("snapshot_depth", 4));
	}
	if ((bool)p_req.get("screenshot", false)) {
		out["screenshot"] = _screenshot(p_tree);
	}
	out["log"] = _new_log();
	return out;
}

static bool _session_connect() {
	Dictionary sess = g_spec.get("session", Dictionary());
	Ref<StreamPeerTCP> peer;
	peer.instantiate();
	if (peer->connect_to_host(IPAddress("127.0.0.1"), (int)sess.get("port", 0)) != OK) {
		return false;
	}
	uint64_t t0 = OS::get_singleton()->get_ticks_msec();
	while (OS::get_singleton()->get_ticks_msec() - t0 < 15000) {
		peer->poll();
		if (peer->get_status() == StreamPeerSocket::STATUS_CONNECTED) {
			g_chan.set_peer(peer);
			Dictionary hello;
			hello["event"] = "ready";
			hello["token"] = sess.get("token", "");
			hello["pid"] = OS::get_singleton()->get_process_id();
			g_chan.send(hello);
			return true;
		}
		if (peer->get_status() == StreamPeerSocket::STATUS_ERROR) {
			return false;
		}
		OS::get_singleton()->delay_usec(5000);
	}
	return false;
}

// Blocks the main loop until a command advances time or ends the session.
// Time does not pass while we wait: the game runs with --fixed-fps, so the
// next frame gets the same delta however long the agent thinks.
static void _session_block(SceneTree *p_tree) {
	uint64_t last = OS::get_singleton()->get_ticks_msec();
	while (true) {
		if (!g_chan.is_connected()) {
			g_done = true;
			p_tree->quit(0);
			return;
		}
		Dictionary msg;
		while (g_chan.read_message(msg)) {
			last = OS::get_singleton()->get_ticks_msec();
			String cmd = msg.get("cmd", "");
			Dictionary resp;
			resp["id"] = msg.get("id", Variant());
			if (cmd == "quit") {
				resp["ok"] = true;
				resp["frame"] = g_frame;
				resp["log"] = _new_log();
				g_chan.send(resp);
				g_done = true;
				g_pending_releases.clear();
				g_scheduled.clear();
				p_tree->quit(0);
				return;
			}
			if (cmd == "step") {
				int n = MAX(0, (int)msg.get("frames", 1));
				Dictionary until = msg.get("until", Dictionary());
				if (n == 0 && until.is_empty()) {
					Dictionary o = _observe(p_tree, msg);
					o["id"] = resp["id"];
					o["stopped_by"] = "frames";
					g_chan.send(o);
					continue;
				}
				Array inputs = msg.get("inputs", Array());
				for (int i = 0; i < inputs.size(); i++) {
					if (inputs[i].get_type() != Variant::DICTIONARY) {
						continue;
					}
					Dictionary in = inputs[i];
					// at:1 = active from the first frame of this step, so the
					// event goes in now, before that frame runs.
					int at = MAX(1, (int)in.get("at", 1));
					if (at == 1) {
						_fire_input(in, g_frame);
						continue;
					}
					Dictionary s;
					s["frame"] = g_frame + at - 1;
					s["input"] = in;
					g_scheduled.push_back(s);
				}
				g_until = until;
				g_until_max = 0;
				if (!until.is_empty()) {
					n = n > 1 ? n : (int)until.get("max_frames", 600);
				}
				g_target = g_frame + MAX(1, n);
				g_step_id = resp["id"];
				g_step_req = msg;
				g_step_pending = true;
				return; // let the main loop run
			}
			if (cmd == "observe") {
				Dictionary o = _observe(p_tree, msg);
				o["id"] = resp["id"];
				g_chan.send(o);
				continue;
			}
			if (cmd == "input") { // fire now, takes effect on the next frame
				Array inputs = msg.get("inputs", Array());
				for (int i = 0; i < inputs.size(); i++) {
					if (inputs[i].get_type() == Variant::DICTIONARY) {
						_fire_input(inputs[i], g_frame);
					}
				}
				resp["ok"] = true;
				resp["frame"] = g_frame;
				g_chan.send(resp);
				continue;
			}
			resp["error"] = "unknown command " + cmd;
			g_chan.send(resp);
		}
		if (OS::get_singleton()->get_ticks_msec() - last > g_idle_timeout_msec) {
			ERR_PRINT("agent session: no command for too long, quitting");
			g_done = true;
			p_tree->quit(0);
			return;
		}
		if (DisplayServer::get_singleton()) {
			DisplayServer::get_singleton()->process_events();
			Input::get_singleton()->flush_buffered_events();
		}
		OS::get_singleton()->delay_usec(2000);
	}
}

static void _session_frame(SceneTree *p_tree) {
	const int f = g_frame;
	if (f == 1) {
		Dictionary sess = g_spec.get("session", Dictionary());
		g_idle_timeout_msec = (uint64_t)((double)sess.get("idle_timeout_s", 1800.0) * 1000.0);
		if (!_session_connect()) {
			ERR_PRINT("agent session: cannot reach the editor, quitting");
			g_done = true;
			p_tree->quit(1);
			return;
		}
		_session_block(p_tree);
		return;
	}
	for (int i = g_scheduled.size() - 1; i >= 0; i--) {
		Dictionary s = g_scheduled[i];
		if ((int)s["frame"] == f) {
			_fire_input(s["input"], f);
			g_scheduled.remove_at(i);
		}
	}
	if (!g_step_pending) {
		_session_block(p_tree);
		return;
	}
	String stopped_by;
	if (!g_until.is_empty()) {
		bool truthy = false;
		Dictionary r = _do_eval(p_tree, g_until, truthy);
		if (r.has("error")) {
			stopped_by = "until_error: " + String(r["error"]);
		} else if (truthy) {
			stopped_by = "until";
		}
	}
	if (stopped_by.is_empty() && f >= g_target) {
		stopped_by = g_until.is_empty() ? "frames" : "max_frames";
	}
	if (stopped_by.is_empty()) {
		return;
	}
	Dictionary o = _observe(p_tree, g_step_req);
	o["id"] = g_step_id;
	o["stopped_by"] = stopped_by;
	g_step_pending = false;
	g_until.clear();
	g_chan.send(o);
	_session_block(p_tree);
}


/* ---- preview mode ---------------------------------------------------- */

#ifdef TOOLS_ENABLED
namespace {
Node *g_pv_root = nullptr;
bool g_pv_3d = true;
Camera3D *g_pv_cam3d = nullptr;
Camera2D *g_pv_cam2d = nullptr;
AABB g_pv_aabb;
Rect2 g_pv_rect;
Array g_pv_views;
Array g_pv_views_out;
int g_pv_stage = 0;
} // namespace

static int _strip_scripts(Node *p_node) {
	int n = 0;
	if (p_node->get_script_instance()) {
		p_node->set_script(Variant());
		n++;
	}
	for (int i = 0; i < p_node->get_child_count(); i++) {
		n += _strip_scripts(p_node->get_child(i));
	}
	return n;
}

static void _gather3d(Node *p_node, AABB &r_aabb, bool &r_have, int &r_lights, int &r_envs, int &r_meshes) {
	if (VisualInstance3D *vi = Object::cast_to<VisualInstance3D>(p_node)) {
		if (Object::cast_to<Light3D>(p_node)) {
			r_lights++;
		} else if (vi->is_visible_in_tree()) {
			AABB a = vi->get_global_transform().xform(vi->get_aabb());
			if (a.size != Vector3()) {
				r_aabb = r_have ? r_aabb.merge(a) : a;
				r_have = true;
				r_meshes++;
			}
		}
	}
	if (Object::cast_to<WorldEnvironment>(p_node)) {
		r_envs++;
	}
	for (int i = 0; i < p_node->get_child_count(); i++) {
		_gather3d(p_node->get_child(i), r_aabb, r_have, r_lights, r_envs, r_meshes);
	}
}

// Things that draw (sprites, controls) define the bounds; bare Node2D
// positions only count when nothing draws.
static void _gather2d(Node *p_node, Rect2 &r_rect, bool &r_have, bool p_points) {
	Rect2 r;
	bool got = false;
	if (Sprite2D *sp = Object::cast_to<Sprite2D>(p_node)) {
		r = sp->get_global_transform().xform(sp->get_rect());
		got = true;
	} else if (Control *c = Object::cast_to<Control>(p_node)) {
		r = c->get_global_rect();
		got = true;
	} else if (Node2D *n2 = Object::cast_to<Node2D>(p_node); n2 && p_points) {
		r = Rect2(n2->get_global_position(), Size2());
		got = true;
	}
	if (got) {
		r_rect = r_have ? r_rect.merge(r) : r;
		r_have = true;
	}
	for (int i = 0; i < p_node->get_child_count(); i++) {
		_gather2d(p_node->get_child(i), r_rect, r_have, p_points);
	}
}

static bool _view_dir(const String &p_name, Vector3 &r_dir) {
	if (p_name == "front") {
		r_dir = Vector3(0, 0, 1);
	} else if (p_name == "back") {
		r_dir = Vector3(0, 0, -1);
	} else if (p_name == "right") {
		r_dir = Vector3(1, 0, 0);
	} else if (p_name == "left") {
		r_dir = Vector3(-1, 0, 0);
	} else if (p_name == "top") {
		r_dir = Vector3(0, 1, 0);
	} else if (p_name == "bottom") {
		r_dir = Vector3(0, -1, 0);
	} else if (p_name == "iso") {
		r_dir = Vector3(1, 0.8, 1).normalized();
	} else if (p_name == "iso_back") {
		r_dir = Vector3(-1, 0.8, -1).normalized();
	} else {
		return false;
	}
	return true;
}

static Vector3 _vec3(const Variant &p_v, const Vector3 &p_def) {
	if (p_v.get_type() == Variant::ARRAY && Array(p_v).size() == 3) {
		Array a = p_v;
		return Vector3(a[0], a[1], a[2]);
	}
	return p_def;
}

static Array _vec3_json(const Vector3 &p_v) {
	Array a;
	a.push_back(Math::snapped(p_v.x, 0.01));
	a.push_back(Math::snapped(p_v.y, 0.01));
	a.push_back(Math::snapped(p_v.z, 0.01));
	return a;
}

static String _preview_setup(SceneTree *p_tree) {
	Dictionary pv = g_spec.get("preview", Dictionary());
	String path = pv.get("scene", "");
	Ref<PackedScene> ps = ResourceLoader::load(path, "PackedScene");
	if (ps.is_null()) {
		return "cannot load scene " + path;
	}
	Node *inst = ps->instantiate();
	if (!inst) {
		return "cannot instantiate scene " + path;
	}
	int stripped = 0;
	if (!(bool)pv.get("scripts", false)) {
		stripped = _strip_scripts(inst);
	}
	Node *parent = p_tree->get_current_scene() ? p_tree->get_current_scene() : p_tree->get_root();
	parent->add_child(inst);
	g_pv_root = inst;
	Node *focus = inst;
	String fpath = pv.get("focus", "");
	if (!fpath.is_empty() && fpath != ".") {
		focus = inst->get_node_or_null(NodePath(fpath));
		if (!focus) {
			return "focus node not found: " + fpath;
		}
	}
	g_preview_info["scripts_removed"] = stripped;

	String draw = pv.get("draw", "normal");
	Viewport *vp = p_tree->get_root();
	if (draw == "unshaded") {
		vp->set_debug_draw(Viewport::DEBUG_DRAW_UNSHADED);
	} else if (draw == "wireframe") {
		vp->set_debug_draw(Viewport::DEBUG_DRAW_WIREFRAME);
	} else if (draw == "overdraw") {
		vp->set_debug_draw(Viewport::DEBUG_DRAW_OVERDRAW);
	} else if (draw != "normal") {
		return "draw must be normal, unshaded, wireframe or overdraw";
	}

	AABB aabb;
	bool have = false;
	int lights = 0, envs = 0, meshes = 0;
	_gather3d(focus, aabb, have, lights, envs, meshes);
	g_pv_3d = have || Object::cast_to<Node3D>(inst) != nullptr;
	if (g_pv_3d) {
		if (!have) {
			Node3D *n3 = Object::cast_to<Node3D>(focus);
			aabb = AABB((n3 ? n3->get_global_position() : Vector3()) - Vector3(1, 1, 1), Vector3(2, 2, 2));
		}
		g_pv_aabb = aabb;
		Dictionary b;
		b["center"] = _vec3_json(aabb.get_center());
		b["size"] = _vec3_json(aabb.size);
		g_preview_info["bounds"] = b;
		g_preview_info["meshes"] = meshes;
		String light = pv.get("light", "auto");
		// Count lights in the whole scene, not only the focus.
		int all_lights = 0, all_envs = 0, dummy = 0;
		AABB da;
		bool dh = false;
		_gather3d(inst, da, dh, all_lights, all_envs, dummy);
		if (light == "studio" || (light == "auto" && all_lights == 0)) {
			DirectionalLight3D *sun = memnew(DirectionalLight3D);
			sun->set_rotation_degrees(Vector3(-50, -35, 0));
			sun->set_param(Light3D::PARAM_ENERGY, 1.0);
			p_tree->get_root()->add_child(sun);
			g_preview_info["light"] = "added a default light (the scene has none)";
		}
		if (light == "studio" || (light == "auto" && all_envs == 0)) {
			Ref<Environment> env;
			env.instantiate();
			env->set_background(Environment::BG_COLOR);
			env->set_bg_color(Color(0.32, 0.34, 0.38));
			env->set_ambient_source(Environment::AMBIENT_SOURCE_COLOR);
			env->set_ambient_light_color(Color(0.75, 0.75, 0.8));
			env->set_ambient_light_energy(0.6);
			WorldEnvironment *we = memnew(WorldEnvironment);
			we->set_environment(env);
			p_tree->get_root()->add_child(we);
		}
		g_pv_cam3d = memnew(Camera3D);
		g_pv_cam3d->set_fov(pv.get("fov", 50.0));
		p_tree->get_root()->add_child(g_pv_cam3d);
		g_pv_cam3d->make_current();
		g_pv_views = pv.get("views", Array());
		if (g_pv_views.is_empty()) {
			g_pv_views.push_back("iso");
			g_pv_views.push_back("front");
			g_pv_views.push_back("right");
			g_pv_views.push_back("top");
		}
	} else {
		Rect2 r;
		bool h2 = false;
		_gather2d(focus, r, h2, false);
		if (!h2) {
			_gather2d(focus, r, h2, true);
		}
		if (!h2 || r.size.x < 1 || r.size.y < 1) {
			r = Rect2(r.position - Vector2(320, 180), Vector2(640, 360));
		}
		g_pv_rect = r;
		Dictionary b;
		Array pos, size;
		pos.push_back(Math::snapped(r.position.x, 0.1));
		pos.push_back(Math::snapped(r.position.y, 0.1));
		size.push_back(Math::snapped(r.size.x, 0.1));
		size.push_back(Math::snapped(r.size.y, 0.1));
		b["position"] = pos;
		b["size"] = size;
		g_preview_info["bounds"] = b;
		g_pv_cam2d = memnew(Camera2D);
		p_tree->get_root()->add_child(g_pv_cam2d);
		g_pv_cam2d->set_position(r.get_center());
		Size2 vs = vp->get_visible_rect().size;
		real_t z = MIN(vs.x / r.size.x, vs.y / r.size.y) * 0.9;
		g_pv_cam2d->set_zoom(Vector2(z, z));
		g_pv_cam2d->make_current();
		g_pv_views.clear();
		g_pv_views.push_back("2d");
	}
	return String();
}

static String _preview_place_camera(int p_index) {
	Variant v = g_pv_views[p_index];
	Dictionary out;
	if (!g_pv_3d) {
		out["name"] = "2d";
		g_pv_views_out.push_back(out);
		return String();
	}
	Vector3 center = g_pv_aabb.get_center();
	real_t radius = MAX((real_t)0.25, g_pv_aabb.size.length() * 0.5f);
	real_t fov = Math::deg_to_rad(g_pv_cam3d->get_fov());
	real_t dist = radius / Math::sin(fov * 0.5f) * 1.05f;
	Vector3 pos, target = center;
	String name;
	if (v.get_type() == Variant::DICTIONARY) {
		Dictionary d = v;
		name = d.get("name", vformat("view%d", p_index + 1));
		target = _vec3(d.get("look_at", Variant()), center);
		if (d.has("position")) {
			pos = _vec3(d["position"], center + Vector3(0, 0, dist));
		} else {
			Vector3 dir;
			if (!_view_dir(d.get("dir", "iso"), dir)) {
				return "unknown view dir " + String(d.get("dir", ""));
			}
			pos = target + dir * dist * (real_t)(double)d.get("distance_scale", 1.0);
		}
	} else {
		name = v;
		Vector3 dir;
		if (!_view_dir(name, dir)) {
			return "unknown view " + name + " (front, back, left, right, top, bottom, iso, iso_back, or {position, look_at})";
		}
		pos = center + dir * dist;
	}
	Vector3 fwd = (target - pos).normalized();
	Vector3 up = Math::abs(fwd.dot(Vector3(0, 1, 0))) > 0.99f ? Vector3(0, 0, -1) : Vector3(0, 1, 0);
	g_pv_cam3d->set_near(MAX((real_t)0.01, (pos - target).length() * 0.01f));
	g_pv_cam3d->set_far(MAX((real_t)100.0, ((pos - target).length() + radius) * 4.0f));
	g_pv_cam3d->look_at_from_position(pos, target, up);
	out["name"] = name;
	out["camera"] = _vec3_json(pos);
	out["look_at"] = _vec3_json(target);
	g_pv_views_out.push_back(out);
	return String();
}

static void _preview_fail(SceneTree *p_tree, const String &p_err) {
	g_preview_info["error"] = p_err;
	g_done = true;
}

static void _preview_compose() {
	int n = g_preview_imgs.size();
	if (n == 0) {
		g_preview_info["error"] = "no image (the renderer produced nothing)";
		return;
	}
	int cw = g_preview_imgs[0]->get_width();
	int ch = g_preview_imgs[0]->get_height();
	int cols = n == 1 ? 1 : (n <= 4 ? 2 : 3);
	int rows = (n + cols - 1) / cols;
	int gap = n == 1 ? 0 : 2;
	Ref<Image> sheet = Image::create_empty(cols * cw + (cols - 1) * gap, rows * ch + (rows - 1) * gap, false, Image::FORMAT_RGBA8);
	sheet->fill(Color(0.08, 0.08, 0.08, 1));
	for (int i = 0; i < n; i++) {
		Ref<Image> im = g_preview_imgs[i];
		if (im->get_format() != Image::FORMAT_RGBA8) {
			im->convert(Image::FORMAT_RGBA8);
		}
		int x = (i % cols) * (cw + gap);
		int y = (i / cols) * (ch + gap);
		sheet->blit_rect(im, Rect2i(0, 0, MIN(cw, im->get_width()), MIN(ch, im->get_height())), Point2i(x, y));
	}
	String p = g_out_dir.path_join("preview.png");
	sheet->save_png(p);
	Dictionary s;
	s["path"] = p;
	s["width"] = sheet->get_width();
	s["height"] = sheet->get_height();
	g_shots_out.push_back(s);
	g_preview_info["layout"] = vformat("%d x %d grid, left to right, top to bottom, in the order of views", cols, rows);
	g_preview_info["views"] = g_pv_views_out;
}

static Ref<Image> _grab(SceneTree *p_tree) {
	RenderingServer *rs = RenderingServer::get_singleton();
	if (rs && DisplayServer::get_singleton() && DisplayServer::get_singleton()->get_name() != "headless") {
		rs->draw(false, 0.0);
	}
	Ref<ViewportTexture> tex = p_tree->get_root()->get_texture();
	Ref<Image> img = tex.is_valid() ? tex->get_image() : Ref<Image>();
	return (img.is_valid() && !img->is_empty()) ? img : Ref<Image>();
}

// One call per drawn frame: set up, let it settle, then for each view place
// the camera on one frame and capture on the next.
static bool _preview_frame(SceneTree *p_tree) {
	if (g_frame == 1) {
		String e = _preview_setup(p_tree);
		if (!e.is_empty()) {
			_preview_fail(p_tree, e);
			return true;
		}
		return false;
	}
	const int warm = 3;
	if (g_frame < warm) {
		return false;
	}
	int k = g_frame - warm;
	int view = k / 2;
	if (view >= g_pv_views.size()) {
		_preview_compose();
		return true;
	}
	if (k % 2 == 0) {
		String e = _preview_place_camera(view);
		if (!e.is_empty()) {
			_preview_fail(p_tree, e);
			return true;
		}
	} else {
		Ref<Image> img = _grab(p_tree);
		if (img.is_null()) {
			_preview_fail(p_tree, "no image (headless run, or the renderer produced nothing)");
			return true;
		}
		g_preview_imgs.push_back(img);
	}
	return false;
}
#endif // TOOLS_ENABLED

void AgentRunner::idle_callback() {
	if (!g_loaded || g_done) {
		return;
	}
	// Idle callbacks fire after every physics tick too; count drawn frames only.
	if (Engine::get_singleton()->is_in_physics_frame()) {
		return;
	}
	SceneTree *tree = SceneTree::get_singleton();
	if (!tree) {
		return;
	}
	g_frame++;
	const int f = g_frame;
	_apply_releases(f);

	if (g_session) {
		_session_frame(tree);
		return;
	}
	if (g_preview) {
#ifdef TOOLS_ENABLED
		if (_preview_frame(tree) || f >= g_frames) {
			_finish(tree);
		}
#else
		g_preview_info["error"] = "preview needs the editor build";
		_finish(tree);
#endif
		return;
	}

	Array inputs = g_spec.get("inputs", Array());
	for (int i = 0; i < inputs.size(); i++) {
		Dictionary in = inputs[i];
		if ((int)in.get("frame", 1) == f) {
			_fire_input(in, f);
		}
	}

	Array evals = g_spec.get("evals", Array());
	for (int i = 0; i < evals.size(); i++) {
		Dictionary e = evals[i];
		if ((int)e.get("frame", g_frames) != f) {
			continue;
		}
		bool t;
		g_evals_out.push_back(_do_eval(tree, e, t));
	}

	Array shots = g_spec.get("screenshots", Array());
	for (int i = 0; i < shots.size(); i++) {
		if ((int)shots[i] == f) {
			g_shots_out.push_back(_screenshot(tree));
			break;
		}
	}

	if (f >= g_frames) {
		_finish(tree);
	}
}
