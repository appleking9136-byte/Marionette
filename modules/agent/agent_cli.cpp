/**************************************************************************/
/*  agent_cli.cpp                                                         */
/**************************************************************************/
/* Godot Agent fork. MIT licensed, same as Godot Engine.                  */
/*                                                                        */
/* One-shot command line entry for agents that only run shell commands:   */
/*                                                                        */
/*   godot --agent-call <tool> ['{json args}' | @args.json | -]           */
/*   godot --agent-call list            all tools, one line each          */
/*   godot --agent-call help <tool>     one tool's argument schema        */
/*                                                                        */
/* It attaches to the editor already open on this project (GUI or a      */
/* background daemon), found through .godot/agent_server.json. When none  */
/* is running it starts a headless daemon that stays up for a while, so   */
/* state such as game sessions and undo history survives between calls.   */
/* Prints the tool's JSON result on stdout. Exit code 0 = ok, 1 = the     */
/* tool reported an error, 2 = could not reach the engine.                */
/**************************************************************************/

#include "agent_cli.h"
#include "agent_json.h"

#include "core/io/dir_access.h"
#include "core/io/file_access.h"
#include "core/io/ip_address.h"
#include "core/io/json.h"
#include "core/io/stream_peer_tcp.h"
#include "core/os/os.h"

#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#ifdef _WIN32
#include <io.h>
#include <process.h>
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#else
#include <errno.h>
#include <signal.h>
#include <unistd.h>
#endif

#include "agent_tool_specs.inc"

static void _out(const String &p_s) {
	CharString cs = (p_s + "\n").utf8();
	fwrite(cs.get_data(), 1, cs.length(), stdout);
	fflush(stdout);
}

static void _errln(const String &p_s) {
	CharString cs = (p_s + "\n").utf8();
	fwrite(cs.get_data(), 1, cs.length(), stderr);
	fflush(stderr);
}

[[noreturn]] static void _finish(int p_code) {
	fflush(stdout);
	fflush(stderr);
	_exit(p_code);
}

bool agent_cli_requested() {
	for (const String &a : OS::get_singleton()->get_cmdline_args()) {
		if (a == "--agent-call" || a.begins_with("--agent-call=")) {
			return true;
		}
	}
	return false;
}

static String _find_project_dir() {
	String dir = OS::get_singleton()->get_cwd();
	for (int i = 0; i < 32; i++) {
		if (FileAccess::exists(dir.path_join("project.godot"))) {
			return dir;
		}
		String up = dir.get_base_dir();
		if (up == dir || up.is_empty()) {
			break;
		}
		dir = up;
	}
	return String();
}

static String _read_stdin() {
	String s;
	char buf[65536];
	while (true) {
		size_t n = fread(buf, 1, sizeof(buf), stdin);
		if (n == 0) {
			break;
		}
		s += String::utf8(buf, n);
	}
	return s;
}

// OS::is_process_running only works for our own children on Unix (it uses
// waitpid); the engine we attach to was started by someone else.
bool agent_pid_alive(int64_t p_pid) {
	if (p_pid <= 0) {
		return false;
	}
#ifdef _WIN32
	HANDLE h = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, (DWORD)p_pid);
	if (!h) {
		return false;
	}
	DWORD code = 0;
	BOOL ok = GetExitCodeProcess(h, &code);
	CloseHandle(h);
	return ok && code == STILL_ACTIVE;
#else
	if (kill((pid_t)p_pid, 0) == 0) {
		return true;
	}
	return errno == EPERM;
#endif
}

static bool _pid_alive(int64_t p_pid) {
	return agent_pid_alive(p_pid);
}

static Dictionary _read_server_file(const String &p_project) {
	String p = p_project.path_join(".godot/agent_server.json");
	if (!FileAccess::exists(p)) {
		return Dictionary();
	}
	Variant v = JSON::parse_string(FileAccess::get_file_as_string(p));
	if (v.get_type() != Variant::DICTIONARY) {
		return Dictionary();
	}
	Dictionary d = v;
	if (!_pid_alive((int64_t)d.get("pid", 0))) {
		return Dictionary();
	}
	return d;
}

// Minimal HTTP/1.1 POST to the editor's loopback MCP endpoint.
static bool _post(int p_port, const String &p_token, const String &p_body, uint64_t p_timeout_msec, String &r_body, String &r_err) {
	Ref<StreamPeerTCP> peer;
	peer.instantiate();
	if (peer->connect_to_host(IPAddress("127.0.0.1"), p_port) != OK) {
		r_err = "cannot connect";
		return false;
	}
	uint64_t t0 = OS::get_singleton()->get_ticks_msec();
	while (true) {
		peer->poll();
		StreamPeerSocket::Status st = peer->get_status();
		if (st == StreamPeerSocket::STATUS_CONNECTED) {
			break;
		}
		if (st != StreamPeerSocket::STATUS_CONNECTING || OS::get_singleton()->get_ticks_msec() - t0 > 5000) {
			r_err = "cannot connect";
			return false;
		}
		OS::get_singleton()->delay_usec(2000);
	}
	CharString body = p_body.utf8();
	String head = vformat("POST /mcp HTTP/1.1\r\nHost: 127.0.0.1\r\nContent-Type: application/json\r\nAccept: application/json\r\nAuthorization: Bearer %s\r\nContent-Length: %d\r\nConnection: close\r\n\r\n", p_token, body.length());
	CharString h = head.utf8();
	peer->set_no_delay(true);
	if (peer->put_data((const uint8_t *)h.get_data(), h.length()) != OK || peer->put_data((const uint8_t *)body.get_data(), body.length()) != OK) {
		r_err = "send failed";
		return false;
	}
	PackedByteArray resp;
	while (true) {
		peer->poll();
		if (peer->get_status() != StreamPeerSocket::STATUS_CONNECTED) {
			break; // the server closed the connection after a complete response
		}
		int avail = peer->get_available_bytes();
		if (avail > 0) {
			int old = resp.size();
			resp.resize(old + avail);
			int got = 0;
			peer->get_partial_data(resp.ptrw() + old, avail, got);
			resp.resize(old + got);
			continue;
		}
		if (OS::get_singleton()->get_ticks_msec() - t0 > p_timeout_msec) {
			r_err = "timed out waiting for the engine";
			return false;
		}
		OS::get_singleton()->delay_usec(3000);
	}
	String text = String::utf8((const char *)resp.ptr(), resp.size());
	int split = text.find("\r\n\r\n");
	if (split < 0) {
		r_err = "bad HTTP response";
		return false;
	}
	String status = text.substr(0, text.find("\r\n"));
	r_body = text.substr(split + 4);
	if (!status.contains(" 200 ")) {
		r_err = status + " " + r_body;
		return false;
	}
	return true;
}

static int _spawn_daemon(const String &p_project) {
	List<String> args;
	args.push_back("--headless");
	args.push_back("--agent-daemon");
	args.push_back("--path");
	args.push_back(p_project);
#ifdef _WIN32
	// The console wrapper (.console.exe) waits for every process in its job,
	// so a daemon started the usual way would keep --agent-call from
	// returning for as long as the daemon lives. Start it outside the job,
	// with no inherited handles and no console.
	String cmd = "\"" + OS::get_singleton()->get_executable_path().replace("/", "\\") + "\"";
	for (const String &a : args) {
		String v = a;
		while (v.ends_with("\\") || v.ends_with("/")) {
			v = v.substr(0, v.length() - 1); // a trailing backslash would escape the closing quote
		}
		cmd += " \"" + v.replace("\"", "\\\"") + "\"";
	}
	STARTUPINFOW si;
	ZeroMemory(&si, sizeof(si));
	si.cb = sizeof(si);
	PROCESS_INFORMATION pi;
	ZeroMemory(&pi, sizeof(pi));
	const DWORD base = CREATE_NO_WINDOW | CREATE_NEW_PROCESS_GROUP | NORMAL_PRIORITY_CLASS;
	Char16String wcmd = cmd.utf16();
	BOOL ok = CreateProcessW(nullptr, (LPWSTR)wcmd.ptrw(), nullptr, nullptr, FALSE, base | CREATE_BREAKAWAY_FROM_JOB, nullptr, nullptr, &si, &pi);
	if (!ok) {
		wcmd = cmd.utf16(); // CreateProcessW may modify the buffer
		ok = CreateProcessW(nullptr, (LPWSTR)wcmd.ptrw(), nullptr, nullptr, FALSE, base, nullptr, nullptr, &si, &pi);
	}
	if (!ok) {
		return 0;
	}
	CloseHandle(pi.hThread);
	CloseHandle(pi.hProcess);
	return (int)pi.dwProcessId;
#else
	ProcessID pid = 0;
	if (OS::get_singleton()->create_process(OS::get_singleton()->get_executable_path(), args, &pid) != OK) {
		return 0;
	}
	return (int)pid;
#endif
}

static Array _specs() {
	return JSON::parse_string(String::utf8(AGENT_TOOL_SPECS));
}

[[noreturn]] void agent_cli_run() {
	const List<String> &cl = OS::get_singleton()->get_cmdline_args();
	String tool;
	String raw_args;
	bool after = false;
	bool have_tool = false;
	for (const String &a : cl) {
		if (a.begins_with("--agent-call=")) {
			tool = a.substr(13);
			have_tool = true;
			after = true;
			continue;
		}
		if (a == "--agent-call") {
			after = true;
			continue;
		}
		if (!after) {
			continue;
		}
		if (!have_tool) {
			tool = a;
			have_tool = true;
		} else if (raw_args.is_empty()) {
			raw_args = a;
		}
	}

	if (tool.is_empty() || tool == "list" || tool == "--help") {
		Array specs = _specs();
		_out("usage: godot --agent-call <tool> '{json args}'   (args may also be @file.json or - for stdin)");
		_out("       godot --agent-call help <tool>");
		for (int i = 0; i < specs.size(); i++) {
			Dictionary t = specs[i];
			String d = t["description"];
			int dot = d.find(". ");
			_out(String(t["name"]) + "  " + (dot > 0 ? d.substr(0, dot + 1) : d));
		}
		_finish(0);
	}
	if (tool == "help") {
		Array specs = _specs();
		for (int i = 0; i < specs.size(); i++) {
			Dictionary t = specs[i];
			if (String(t["name"]) == raw_args) {
				Dictionary o;
				o["description"] = t["description"];
				o["arguments"] = Dictionary(t["inputSchema"]).get("properties", Dictionary());
				o["required"] = Dictionary(t["inputSchema"]).get("required", Array());
				_out(agent_json_text(o, " "));
				_finish(0);
			}
		}
		_errln("unknown tool " + raw_args + "; run: godot --agent-call list");
		_finish(1);
	}

	Dictionary args;
	if (!raw_args.is_empty()) {
		String text = raw_args;
		if (raw_args == "-") {
			text = _read_stdin();
		} else if (raw_args.begins_with("@")) {
			Error err;
			text = FileAccess::get_file_as_string(raw_args.substr(1), &err);
			if (err != OK) {
				_errln("cannot read " + raw_args.substr(1));
				_finish(2);
			}
		}
		JSON json;
		if (json.parse(text) != OK || json.get_data().get_type() != Variant::DICTIONARY) {
			_errln("arguments must be one JSON object, e.g. '{\"scene\":\"res://main.tscn\"}' (" + json.get_error_message() + ")");
			_finish(2);
		}
		args = json.get_data();
	}
	if (!args.has("images")) {
		args["images"] = "path"; // a shell cannot show inline images; print file paths
	}

	String project = _find_project_dir();
	if (project.is_empty()) {
		_errln("no project.godot here or above; run inside the project or pass --path <project>");
		_finish(2);
	}

	Dictionary srv = _read_server_file(project);
	if (srv.is_empty()) {
		int pid = _spawn_daemon(project);
		if (!pid) {
			_errln("could not start the engine in the background");
			_finish(2);
		}
		_errln("starting the engine in the background (first start imports the project; later calls are fast)...");
		uint64_t t0 = OS::get_singleton()->get_ticks_msec();
		while (OS::get_singleton()->get_ticks_msec() - t0 < 300000) {
			srv = _read_server_file(project);
			if (!srv.is_empty()) {
				break;
			}
			if (!_pid_alive(pid)) {
				_errln("the background engine exited during startup; see " + project.path_join(".godot/agent_daemon.log"));
				_finish(2);
			}
			OS::get_singleton()->delay_usec(100000);
		}
		if (srv.is_empty()) {
			_errln("the background engine did not come up in 5 minutes");
			_finish(2);
		}
	}

	Dictionary params;
	params["name"] = tool;
	params["arguments"] = args;
	Dictionary msg;
	msg["jsonrpc"] = "2.0";
	msg["id"] = 1;
	msg["method"] = "tools/call";
	msg["params"] = params;
	double timeout_s = MAX(60.0, (double)args.get("timeout_s", 600.0) + 30.0);
	String body, err;
	if (!_post((int)srv.get("port", 0), srv.get("token", ""), JSON::stringify(msg), (uint64_t)(timeout_s * 1000.0), body, err)) {
		_errln("engine call failed: " + err);
		_finish(2);
	}
	Variant v = JSON::parse_string(body);
	if (v.get_type() != Variant::DICTIONARY) {
		_errln("bad reply: " + body.left(500));
		_finish(2);
	}
	Dictionary resp = v;
	if (resp.has("error")) {
		_out(agent_json_text(resp["error"]));
		_finish(1);
	}
	Dictionary result = resp.get("result", Dictionary());
	// The text part is already the compact JSON the server wrote (integers
	// stay integers); reprinting the parsed copy would turn 31 into 31.0.
	Array content = result.get("content", Array());
	if (!content.is_empty() && Dictionary(content[0]).has("text")) {
		_out(Dictionary(content[0])["text"]);
	} else {
		_out(agent_json_text(result.get("structuredContent", Dictionary())));
	}
	_finish((bool)result.get("isError", false) ? 1 : 0);
}

// A background daemon must not hold the caller's stdout/stderr pipes open,
// or the shell that ran --agent-call would wait for it forever.
void agent_daemon_detach_stdio(const String &p_log_path) {
#ifdef _WIN32
	int fd = _open(p_log_path.utf8().get_data(), _O_WRONLY | _O_CREAT | _O_TRUNC, 0644);
	if (fd >= 0) {
		_dup2(fd, 1);
		_dup2(fd, 2);
		_close(fd);
	}
	int nul = _open("NUL", _O_RDONLY);
	if (nul >= 0) {
		_dup2(nul, 0);
		_close(nul);
	}
#else
	int fd = open(p_log_path.utf8().get_data(), O_WRONLY | O_CREAT | O_TRUNC, 0644);
	if (fd >= 0) {
		dup2(fd, STDOUT_FILENO);
		dup2(fd, STDERR_FILENO);
		close(fd);
	}
	int nul = open("/dev/null", O_RDONLY);
	if (nul >= 0) {
		dup2(nul, STDIN_FILENO);
		close(nul);
	}
	setsid(); // leave the caller's process group so its Ctrl+C does not kill us
#endif
}
