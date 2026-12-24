/**************************************************************************/
/*  agent_server.cpp                                                      */
/**************************************************************************/
/* Godot Agent fork. MIT licensed, same as Godot Engine.                  */
/**************************************************************************/

#include "agent_server.h"

#include "agent_activity.h"
#include "editor/docks/editor_dock.h"
#include "editor/docks/editor_dock_manager.h"

#include "core/config/project_settings.h"
#include "core/crypto/crypto.h"
#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "editor/file_system/editor_file_system.h"

#include "agent_cli.h"
#include "agent_json.h"
#include "agent_logger.h"
#include "agent_tools.h"

#include "core/io/json.h"
#include "core/math/math_funcs.h"
#include "core/os/os.h"
#include "core/version.h"
#include "scene/main/scene_tree.h"
#include "servers/display/display_server.h"

#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

AgentServer *AgentServer::singleton = nullptr;

static const char *MCP_PROTOCOL_DEFAULT = "2025-06-18";

// The server runs in every editor of this fork (that is the point of the
// fork). A GUI editor listens on a random loopback port with a random token
// and announces both in .godot/agent_server.json, so `--agent-call` from a
// shell attaches to it. GODOT_AGENT_OFF=1 or --agent-off turns it off.
bool AgentServer::is_requested() {
	if (OS::get_singleton()->get_environment("GODOT_AGENT_OFF") == "1") {
		return false;
	}
	for (const String &a : OS::get_singleton()->get_cmdline_args()) {
		if (a == "--agent-off" || a == "--project-manager" || a == "-p") {
			return false;
		}
	}
	return true;
}

void AgentServer::_stdin_thread_func(void *p_ud) {
	AgentServer *self = static_cast<AgentServer *>(p_ud);
	char buf[65536];
	LocalVector<uint8_t> acc;
	while (!self->exit_thread.is_set()) {
#ifdef _WIN32
		int n = _read(0, buf, sizeof(buf));
#else
		ssize_t n = read(0, buf, sizeof(buf));
#endif
		if (n <= 0) {
			self->stdin_eof.set();
			return;
		}
		// Split on '\n' at the byte level so multibyte UTF-8 is never cut.
		for (int i = 0; i < n; i++) {
			if (buf[i] == '\n') {
				String line = String::utf8((const char *)acc.ptr(), acc.size()).strip_edges();
				acc.clear();
				if (!line.is_empty()) {
					MutexLock lock(self->queue_mutex);
					self->stdin_queue.push_back(line);
				}
			} else {
				acc.push_back((uint8_t)buf[i]);
			}
		}
	}
}

void AgentServer::_send_stdio(const Variant &p_message) {
	if (stdio_out_fd < 0) {
		return;
	}
	String s = agent_json_text(p_message) + "\n";
	agent_write_fd(stdio_out_fd, s.utf8());
}

void AgentServer::_reply(int p_http_client, const Variant &p_response) {
	if (p_http_client < 0) {
		_send_stdio(p_response);
	} else {
		_http_respond(p_http_client, 200, "OK", agent_json_text(p_response));
	}
}

// JSON parsing turns every number into a float; give integral values back
// as integers so ids match and output reads naturally.
static Variant _intify(const Variant &p_v) {
	switch (p_v.get_type()) {
		case Variant::FLOAT: {
			double d = p_v;
			if (Math::is_finite(d) && d == Math::floor(d) && Math::abs(d) < 9.0e15) {
				return (int64_t)d;
			}
			return p_v;
		}
		case Variant::ARRAY: {
			Array a = p_v;
			Array o;
			for (int i = 0; i < a.size(); i++) {
				o.push_back(_intify(a[i]));
			}
			return o;
		}
		case Variant::DICTIONARY: {
			Dictionary d = p_v;
			Dictionary o;
			for (const KeyValue<Variant, Variant> &kv : d) {
				o[kv.key] = _intify(kv.value);
			}
			return o;
		}
		default:
			return p_v;
	}
}

static Dictionary _rpc_error(const Variant &p_id, int p_code, const String &p_msg) {
	Dictionary err;
	err["code"] = p_code;
	err["message"] = p_msg;
	Dictionary r;
	r["jsonrpc"] = "2.0";
	r["id"] = _intify(p_id);
	r["error"] = err;
	return r;
}

static Dictionary _rpc_result(const Variant &p_id, const Variant &p_result) {
	Dictionary r;
	r["jsonrpc"] = "2.0";
	r["id"] = _intify(p_id);
	r["result"] = p_result;
	return r;
}

Dictionary AgentServer::_wrap_tool_result(const Dictionary &p_result, bool p_brief) {
	Dictionary structured = _intify(p_brief ? agent_brief(p_result) : p_result);
	Array images;
	if (structured.has("_images")) {
		images = structured["_images"];
		structured.erase("_images");
	}
	Array content;
	Dictionary text;
	text["type"] = "text";
	text["text"] = agent_json_text(structured); // compact: every space is a token
	content.push_back(text);
	for (int i = 0; i < images.size(); i++) {
		Dictionary im = images[i];
		Dictionary c;
		c["type"] = "image";
		c["data"] = im["data"];
		c["mimeType"] = im.get("mime", "image/png");
		content.push_back(c);
	}
	Dictionary r;
	r["content"] = content;
	r["structuredContent"] = structured;
	r["isError"] = structured.has("error");
	return r;
}

Variant AgentServer::_dispatch(const Dictionary &p_msg, int p_http_client, bool &r_deferred) {
	r_deferred = false;
	const Variant id = p_msg.get("id", Variant());
	const String method = p_msg.get("method", "");
	const Dictionary params = p_msg.get("params", Dictionary());

	if (method == "initialize") {
		initialized = true;
		Dictionary caps;
		Dictionary tcap;
		tcap["listChanged"] = false;
		caps["tools"] = tcap;
		Dictionary info;
		info["name"] = "godot-agent";
		info["version"] = String("0.1.0+godot-") + GODOT_VERSION_FULL_CONFIG;
		Dictionary res;
		res["protocolVersion"] = params.get("protocolVersion", MCP_PROTOCOL_DEFAULT);
		res["capabilities"] = caps;
		res["serverInfo"] = info;
		res["instructions"] = tools->get_guide();
		return _rpc_result(id, res);
	} else if (method == "ping") {
		return _rpc_result(id, Dictionary());
	} else if (method == "tools/list") {
		Dictionary res;
		res["tools"] = tools->get_tool_list();
		return _rpc_result(id, res);
	} else if (method == "tools/call") {
		const String name = params.get("name", "");
		Dictionary args = params.get("arguments", Dictionary());
		bool brief = args.get("brief", default_brief);
		args.erase("brief");
		last_request_msec = OS::get_singleton()->get_ticks_msec();
		Dictionary out = tools->call(name, args);
		if (out.has("_job")) {
			Pending p;
			p.id = id;
			p.http_client = p_http_client;
			p.job = out["_job"];
			p.brief = brief;
			pending.push_back(p);
			r_deferred = true;
			return Variant();
		}
		return _rpc_result(id, _wrap_tool_result(out, brief));
	} else if (method == "resources/list") {
		Dictionary res;
		res["resources"] = Array();
		return _rpc_result(id, res);
	} else if (method == "prompts/list") {
		Dictionary res;
		res["prompts"] = Array();
		return _rpc_result(id, res);
	}
	return _rpc_error(id, -32601, "Method not found: " + method);
}

void AgentServer::_handle_message(const String &p_text, int p_http_client) {
	JSON json;
	if (json.parse(p_text) != OK) {
		_reply(p_http_client, _rpc_error(Variant(), -32700, "Parse error: " + json.get_error_message()));
		return;
	}
	Variant data = json.get_data();
	Array batch;
	bool is_batch = data.get_type() == Variant::ARRAY;
	if (is_batch) {
		batch = data;
	} else {
		batch.push_back(data);
	}
	Array responses;
	bool any_deferred = false;
	for (int i = 0; i < batch.size(); i++) {
		if (batch[i].get_type() != Variant::DICTIONARY) {
			responses.push_back(_rpc_error(Variant(), -32600, "Invalid request"));
			continue;
		}
		Dictionary msg = batch[i];
		if (!msg.has("method")) {
			continue; // A response from the client; we never send requests.
		}
		bool is_notification = !msg.has("id");
		bool deferred = false;
		Variant r = _dispatch(msg, p_http_client, deferred);
		if (deferred) {
			any_deferred = true;
			continue;
		}
		if (!is_notification) {
			responses.push_back(r);
		}
	}
	if (p_http_client >= 0) {
		if (any_deferred) {
			http_clients.write[p_http_client].busy = true;
			return; // Answered when the job finishes. (Batches with jobs answer the job only.)
		}
		if (responses.is_empty()) {
			_http_respond(p_http_client, 202, "Accepted", "");
		} else {
			_http_respond(p_http_client, 200, "OK", agent_json_text(is_batch ? Variant(responses) : responses[0]));
		}
		return;
	}
	for (int i = 0; i < responses.size(); i++) {
		_send_stdio(responses[i]);
	}
}

void AgentServer::_http_respond(int p_idx, int p_code, const String &p_status, const String &p_body, const String &p_content_type) {
	ERR_FAIL_INDEX(p_idx, http_clients.size());
	HttpClient &c = http_clients.write[p_idx];
	if (c.peer.is_null()) {
		return;
	}
	CharString body = p_body.utf8();
	String head = vformat("HTTP/1.1 %d %s\r\nContent-Type: %s\r\nContent-Length: %d\r\nConnection: close\r\nAccess-Control-Allow-Origin: http://127.0.0.1\r\n\r\n", p_code, p_status, p_content_type, body.length());
	CharString h = head.utf8();
	c.peer->set_no_delay(true);
	c.peer->put_data((const uint8_t *)h.get_data(), h.length());
	if (body.length()) {
		c.peer->put_data((const uint8_t *)body.get_data(), body.length());
	}
	c.peer->disconnect_from_host();
	c.peer.unref();
	c.busy = false;
}

void AgentServer::_http_poll() {
	if (http_server.is_null()) {
		return;
	}
	while (http_server->is_connection_available()) {
		HttpClient c;
		c.peer = http_server->take_connection();
		c.opened_msec = OS::get_singleton()->get_ticks_msec();
		http_clients.push_back(c);
	}
	for (int i = 0; i < http_clients.size(); i++) {
		HttpClient &c = http_clients.write[i];
		if (c.peer.is_null() || c.busy) {
			continue;
		}
		c.peer->poll();
		if (c.peer->get_status() != StreamPeerTCP::STATUS_CONNECTED) {
			c.peer.unref();
			continue;
		}
		int avail = c.peer->get_available_bytes();
		if (avail > 0) {
			int old = c.buffer.size();
			c.buffer.resize(old + avail);
			int got = 0;
			c.peer->get_partial_data(c.buffer.ptrw() + old, avail, got);
			c.buffer.resize(old + got);
		}
		// Look for the end of the headers.
		const uint8_t *b = c.buffer.ptr();
		int hdr_end = -1;
		for (int k = 3; k < c.buffer.size(); k++) {
			if (b[k - 3] == '\r' && b[k - 2] == '\n' && b[k - 1] == '\r' && b[k] == '\n') {
				hdr_end = k + 1;
				break;
			}
		}
		if (hdr_end < 0) {
			if (OS::get_singleton()->get_ticks_msec() - c.opened_msec > 30000) {
				c.peer->disconnect_from_host();
				c.peer.unref();
			}
			continue;
		}
		String head = String::utf8((const char *)b, hdr_end);
		PackedStringArray lines = head.split("\r\n");
		PackedStringArray req = lines[0].split(" ");
		String method = req.size() > 0 ? req[0] : "";
		String path = req.size() > 1 ? req[1] : "";
		int content_length = 0;
		String auth;
		for (int k = 1; k < lines.size(); k++) {
			String l = lines[k];
			int colon = l.find(":");
			if (colon < 0) {
				continue;
			}
			String key = l.substr(0, colon).strip_edges().to_lower();
			String val = l.substr(colon + 1).strip_edges();
			if (key == "content-length") {
				content_length = val.to_int();
			} else if (key == "authorization") {
				auth = val;
			}
		}
		if (c.buffer.size() - hdr_end < content_length) {
			continue; // Body still arriving.
		}
		String body = String::utf8((const char *)b + hdr_end, content_length);
		c.buffer.clear();

		if (!http_token.is_empty() && auth != "Bearer " + http_token) {
			_http_respond(i, 401, "Unauthorized", "{\"error\":\"missing or wrong bearer token\"}");
			continue;
		}
		if (method == "GET" && (path == "/" || path == "/health")) {
			Dictionary h;
			h["server"] = "godot-agent";
			h["mcp"] = "/mcp";
			h["project"] = OS::get_singleton()->get_resource_dir();
			_http_respond(i, 200, "OK", JSON::stringify(h));
		} else if (path.begins_with("/mcp") && method == "POST") {
			_handle_message(body, i);
		} else if (path.begins_with("/mcp") && method == "DELETE") {
			_http_respond(i, 200, "OK", "");
		} else if (path.begins_with("/mcp")) {
			_http_respond(i, 405, "Method Not Allowed", "");
		} else {
			_http_respond(i, 404, "Not Found", "");
		}
	}
	// Drop closed, idle slots from the end so indices of busy ones stay valid.
	while (!http_clients.is_empty() && http_clients[http_clients.size() - 1].peer.is_null() && !http_clients[http_clients.size() - 1].busy) {
		http_clients.resize(http_clients.size() - 1);
	}
}

void AgentServer::_notification(int p_what) {
	switch (p_what) {
		case NOTIFICATION_READY: {
			tools = memnew(AgentTools);
			if (EditorDockManager::get_singleton()) {
				EditorDock *dock = memnew(EditorDock);
				dock->set_name("AI");
				dock->set_title("AI");
				dock->set_icon_name("Script");
				dock->set_default_slot(EditorDock::DOCK_SLOT_BOTTOM);
				dock->set_available_layouts(EditorDock::DOCK_LAYOUT_HORIZONTAL | EditorDock::DOCK_LAYOUT_FLOATING);
				activity_dock = memnew(AgentActivityDock);
				activity_dock->set_tools(tools);
				dock->add_child(activity_dock);
				EditorDockManager::get_singleton()->add_dock(dock);
			}
			bool port_given = false;
			for (const String &a : OS::get_singleton()->get_cmdline_args()) {
				if (a == "--agent") {
					stdio_enabled = true;
				} else if (a == "--agent-daemon") {
					daemon = true;
				} else if (a.begins_with("--agent-port=")) {
					http_port = a.get_slicec('=', 1).to_int();
					port_given = true;
				} else if (a.begins_with("--agent-token=")) {
					http_token = a.get_slicec('=', 1);
				} else if (a.begins_with("--agent-idle-exit=")) {
					idle_exit_sec = a.get_slicec('=', 1).to_int();
				} else if (a == "--agent-verbose") {
					default_brief = false;
				}
			}
			if (!port_given && OS::get_singleton()->has_environment("GODOT_AGENT_PORT")) {
				http_port = OS::get_singleton()->get_environment("GODOT_AGENT_PORT").to_int();
				port_given = true;
			}
			// stdio-only sessions (an agent that launched us) need no socket;
			// everything else listens so shells and local agents can attach.
			bool want_http = port_given || !stdio_enabled;
			if (http_token.is_empty()) {
				http_token = OS::get_singleton()->get_environment("GODOT_AGENT_TOKEN");
			}
			if (want_http && http_token.is_empty()) {
				Ref<Crypto> crypto = Crypto::create();
				if (crypto.is_valid()) {
					PackedByteArray rnd = crypto->generate_random_bytes(24);
					http_token = String::hex_encode_buffer(rnd.ptr(), rnd.size());
				}
			}
			last_request_msec = OS::get_singleton()->get_ticks_msec();
			if (stdio_enabled) {
				stdio_out_fd = agent_take_stdout();
				stdin_thread.start(_stdin_thread_func, this);
			}
			if (want_http) {
				http_server.instantiate();
				Error err = http_server->listen(http_port, IPAddress("127.0.0.1"));
				if (err != OK) {
					ERR_PRINT(vformat("Godot Agent: cannot listen on 127.0.0.1:%d.", http_port));
					http_server.unref();
				} else {
					http_port = http_server->get_local_port();
					print_verbose(vformat("Godot Agent: MCP over HTTP at http://127.0.0.1:%d/mcp", http_port));
					announce_pending = true; // once the first import is done
				}
			}
			set_process(true);
		} break;
		case NOTIFICATION_PROCESS: {
			List<String> msgs;
			{
				MutexLock lock(queue_mutex);
				msgs = stdin_queue;
				stdin_queue.clear();
			}
			for (const String &m : msgs) {
				_handle_message(m, -1);
			}
			_http_poll();
			if (announce_pending) {
				EditorFileSystem *efs = EditorFileSystem::get_singleton();
				if (!efs || (!efs->is_scanning() && !efs->is_importing() && ++announce_frames > 5)) {
					announce_pending = false;
					_write_server_file();
				}
			}

			for (List<Pending>::Element *E = pending.front(); E;) {
				List<Pending>::Element *N = E->next();
				Dictionary result;
				if (E->get().job->poll(result)) {
					Dictionary resp = _rpc_result(E->get().id, _wrap_tool_result(result, E->get().brief));
					last_request_msec = OS::get_singleton()->get_ticks_msec();
					_reply(E->get().http_client, resp);
					pending.erase(E);
				}
				E = N;
			}

			if (daemon && idle_exit_sec > 0 && pending.is_empty() && !tools->has_live_sessions() && OS::get_singleton()->get_ticks_msec() - last_request_msec > (uint64_t)idle_exit_sec * 1000) {
				SceneTree::get_singleton()->quit(0);
			}
			if (stdio_enabled && stdin_eof.is_set() && msgs.is_empty() && pending.is_empty()) {
				// The agent hung up. A headless editor has no other purpose.
				if (DisplayServer::get_singleton() && DisplayServer::get_singleton()->get_name() == "headless") {
					SceneTree::get_singleton()->quit(0);
				}
				stdio_enabled = false;
			}
		} break;
		case NOTIFICATION_EXIT_TREE: {
			_remove_server_file();
			exit_thread.set();
			for (Pending &p : pending) {
				p.job->cancel();
			}
			pending.clear();
		} break;
	}
}

String AgentServer::_server_file_path() const {
	return ProjectSettings::get_singleton()->globalize_path("res://.godot/agent_server.json");
}

void AgentServer::_write_server_file() {
	Dictionary d;
	d["port"] = http_port;
	d["token"] = http_token;
	d["pid"] = OS::get_singleton()->get_process_id();
	d["mode"] = daemon ? "daemon" : (DisplayServer::get_singleton() && DisplayServer::get_singleton()->get_name() == "headless" ? "headless" : "editor");
	d["mcp"] = vformat("http://127.0.0.1:%d/mcp", http_port);
	String path = _server_file_path();
	DirAccess::make_dir_recursive_absolute(path.get_base_dir());
	// A GUI editor wins over a daemon: never replace a live GUI editor's file.
	if (daemon && FileAccess::exists(path)) {
		Dictionary old = JSON::parse_string(FileAccess::get_file_as_string(path));
		if (String(old.get("mode", "")) == "editor" && agent_pid_alive((int64_t)old.get("pid", 0))) {
			return;
		}
	}
	Ref<FileAccess> f = FileAccess::open(path, FileAccess::WRITE);
	if (f.is_valid()) {
		f->store_string(JSON::stringify(d));
		wrote_server_file = true;
	}
}

void AgentServer::_remove_server_file() {
	if (!wrote_server_file) {
		return;
	}
	String path = _server_file_path();
	Dictionary cur = JSON::parse_string(FileAccess::get_file_as_string(path));
	if ((int64_t)cur.get("pid", 0) == OS::get_singleton()->get_process_id()) {
		DirAccess::remove_absolute(path);
	}
	wrote_server_file = false;
}

AgentServer::AgentServer() {
	singleton = this;
}

AgentServer::~AgentServer() {
	if (stdin_thread.is_started()) {
		// read() may block forever; the process is exiting anyway.
		exit_thread.set();
	}
	if (tools) {
		memdelete(tools);
	}
	if (singleton == this) {
		singleton = nullptr;
	}
}
