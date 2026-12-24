/**************************************************************************/
/*  agent_logger.h                                                        */
/**************************************************************************/
/* Godot Agent fork. MIT licensed, same as Godot Engine.                  */
/* Captures every print and every error as structured records so an AI    */
/* agent can read them as JSON instead of grepping text logs.             */
/**************************************************************************/

#pragma once

#include "core/io/logger.h"
#include "core/os/mutex.h"
#include "core/templates/local_vector.h"
#include "core/variant/array.h"
#include "core/variant/dictionary.h"

class AgentLogger : public Logger {
	struct Entry {
		uint64_t seq = 0;
		uint64_t msec = 0;
		String kind; // print, stderr, error, warning, script_error, shader_error
		String message;
		String file;
		int line = 0;
		String function;
		Array backtrace;
	};

	static AgentLogger *singleton;

	mutable Mutex mutex;
	LocalVector<Entry> entries;
	uint64_t next_seq = 1;
	uint32_t max_entries = 4000;
	String partial_print;

	void _push(Entry &p_entry);

public:
	static String _strip_ansi(const String &p_s);
	static AgentLogger *get_singleton() { return singleton; }

	void logv(const char *p_format, va_list p_list, bool p_err) override _PRINTF_FORMAT_ATTRIBUTE_2_0;
	void log_error(const char *p_function, const char *p_file, int p_line, const char *p_code, const char *p_rationale, bool p_editor_notify = false, ErrorType p_type = ERR_ERROR, const Vector<Ref<ScriptBacktrace>> &p_script_backtraces = {}) override;

	// Returns records with seq > p_since. p_kinds empty = all kinds.
	Array get_entries(uint64_t p_since, const PackedStringArray &p_kinds, int p_limit) const;
	uint64_t get_last_seq() const;
	int count_errors_since(uint64_t p_since) const;

	AgentLogger();
	~AgentLogger();
};

// Moves the process's real stdout to a private descriptor (for the MCP
// protocol stream) and points fd 1 at stderr, so engine prints can never
// corrupt the JSON-RPC stream. Returns the private descriptor or -1.
int agent_take_stdout(); // idempotent; returns the saved descriptor
void agent_write_fd(int p_fd, const CharString &p_data);
