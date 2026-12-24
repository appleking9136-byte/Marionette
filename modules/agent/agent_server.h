/**************************************************************************/
/*  agent_server.h                                                        */
/**************************************************************************/
/* Godot Agent fork. MIT licensed, same as Godot Engine.                  */
/*                                                                        */
/* Built-in MCP (Model Context Protocol) server that lives inside the     */
/* editor. Two transports, usable at the same time:                       */
/*   stdio  --agent                 JSON-RPC 2.0, one message per line.   */
/*          For agents that launch the engine themselves (cloud sandbox,  */
/*          Claude Code / Codex style CLIs).                              */
/*   HTTP   --agent-port=<port>     POST /mcp, streamable-HTTP style.     */
/*          For agents that drive the user's own computer and want to     */
/*          attach to an editor that is already open.                     */
/**************************************************************************/

#pragma once

#include "core/io/stream_peer_tcp.h"
#include "core/io/tcp_server.h"
#include "core/os/mutex.h"
#include "core/os/thread.h"
#include "core/templates/list.h"
#include "editor/plugins/editor_plugin.h"

class AgentTools;

// A tool call that needs more than one frame (running the game, waiting
// for imports). poll() is called every editor frame until it returns true.
class AgentJob : public RefCounted {
	GDCLASS(AgentJob, RefCounted);

public:
	virtual bool poll(Dictionary &r_result) = 0;
	virtual void cancel() {}
};

class AgentServer : public EditorPlugin {
	GDCLASS(AgentServer, EditorPlugin);

	struct HttpClient {
		Ref<StreamPeerTCP> peer;
		PackedByteArray buffer;
		uint64_t opened_msec = 0;
		bool busy = false; // waiting on a job
	};

	struct Pending {
		Variant id;
		int http_client = -1; // -1 = stdio
		Ref<AgentJob> job;
		bool brief = true;
	};

	static AgentServer *singleton;

	AgentTools *tools = nullptr;
	class AgentActivityDock *activity_dock = nullptr;

	// stdio
	bool stdio_enabled = false;
	int stdio_out_fd = -1;
	Thread stdin_thread;
	Mutex queue_mutex;
	List<String> stdin_queue;
	SafeFlag stdin_eof;
	SafeFlag exit_thread;

	// http
	Ref<TCPServer> http_server;
	int http_port = 0;
	String http_token;
	Vector<HttpClient> http_clients;

	List<Pending> pending;
	bool initialized = false;
	bool daemon = false;
	bool default_brief = true;
	bool wrote_server_file = false;
	bool announce_pending = false;
	int announce_frames = 0;
	int idle_exit_sec = 900;
	uint64_t last_request_msec = 0;

	String _server_file_path() const;
	void _write_server_file();
	void _remove_server_file();

	static void _stdin_thread_func(void *p_ud);

	void _handle_message(const String &p_text, int p_http_client);
	Variant _dispatch(const Dictionary &p_msg, int p_http_client, bool &r_deferred);
	void _reply(int p_http_client, const Variant &p_response);
	void _send_stdio(const Variant &p_message);
	void _http_poll();
	void _http_respond(int p_idx, int p_code, const String &p_status, const String &p_body, const String &p_content_type = "application/json");
	Dictionary _wrap_tool_result(const Dictionary &p_result, bool p_brief);

protected:
	void _notification(int p_what);

public:
	static AgentServer *get_singleton() { return singleton; }
	static bool is_requested();

	String get_plugin_name() const override { return "GodotAgent"; }

	AgentServer();
	~AgentServer();
};
