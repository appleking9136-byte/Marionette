/**************************************************************************/
/*  agent_logger.cpp                                                      */
/**************************************************************************/
/* Godot Agent fork. MIT licensed, same as Godot Engine.                  */
/**************************************************************************/

#include "agent_logger.h"

#include "core/object/script_backtrace.h"
#include "core/os/os.h"

#include <cstdio>

#ifdef _WIN32
#include <fcntl.h>
#include <io.h>
#else
#include <unistd.h>
#endif

AgentLogger *AgentLogger::singleton = nullptr;

void AgentLogger::_push(Entry &p_entry) {
	MutexLock lock(mutex);
	p_entry.seq = next_seq++;
	p_entry.msec = OS::get_singleton() ? OS::get_singleton()->get_ticks_msec() : 0;
	entries.push_back(p_entry);
	if (entries.size() > max_entries) {
		// Drop the oldest quarter in one go to keep this cheap.
		uint32_t drop = max_entries / 4;
		LocalVector<Entry> kept;
		kept.reserve(entries.size() - drop);
		for (uint32_t i = drop; i < entries.size(); i++) {
			kept.push_back(entries[i]);
		}
		entries = kept;
	}
}

void AgentLogger::logv(const char *p_format, va_list p_list, bool p_err) {
	char buf[4096];
	va_list list_copy;
	va_copy(list_copy, p_list);
	int len = vsnprintf(buf, sizeof(buf), p_format, list_copy);
	va_end(list_copy);
	if (len < 0) {
		return;
	}
	String text = String::utf8(buf, MIN(len, (int)sizeof(buf) - 1));

	// Prints arrive in pieces; split into lines.
	String combined;
	{
		MutexLock lock(mutex);
		combined = partial_print + text;
		partial_print = String();
	}
	PackedStringArray lines = combined.split("\n");
	for (int i = 0; i < lines.size(); i++) {
		bool last = (i == lines.size() - 1);
		if (last) {
			if (!lines[i].is_empty()) {
				MutexLock lock(mutex);
				partial_print = lines[i];
			}
			break;
		}
		Entry e;
		e.kind = p_err ? "stderr" : "print";
		e.message = _strip_ansi(lines[i]);
		_push(e);
	}
}

// Terminal colour codes are noise to an agent (and cost tokens).
String AgentLogger::_strip_ansi(const String &p_s) {
	if (p_s.find_char(0x1b) < 0 && p_s.find_char('\r') < 0) {
		return p_s;
	}
	String out;
	int n = p_s.length();
	for (int i = 0; i < n; i++) {
		char32_t c = p_s[i];
		if (c == 0x1b && i + 1 < n && p_s[i + 1] == '[') {
			i += 2;
			while (i < n && !((p_s[i] >= 'A' && p_s[i] <= 'Z') || (p_s[i] >= 'a' && p_s[i] <= 'z'))) {
				i++;
			}
			continue;
		}
		if (c == '\r') {
			continue;
		}
		out += c;
	}
	return out;
}

void AgentLogger::log_error(const char *p_function, const char *p_file, int p_line, const char *p_code, const char *p_rationale, bool p_editor_notify, ErrorType p_type, const Vector<Ref<ScriptBacktrace>> &p_script_backtraces) {
	Entry e;
	switch (p_type) {
		case ERR_WARNING:
			e.kind = "warning";
			break;
		case ERR_SCRIPT:
			e.kind = "script_error";
			break;
		case ERR_SHADER:
			e.kind = "shader_error";
			break;
		default:
			e.kind = "error";
			break;
	}
	String code = p_code ? String::utf8(p_code) : String();
	String rationale = p_rationale ? String::utf8(p_rationale) : String();
	e.message = rationale.is_empty() ? code : rationale;
	if (!rationale.is_empty() && !code.is_empty() && code != rationale) {
		e.message += " (" + code + ")";
	}
	e.file = p_file ? String::utf8(p_file) : String();
	e.line = p_line;
	e.function = p_function ? String::utf8(p_function) : String();
	for (const Ref<ScriptBacktrace> &bt : p_script_backtraces) {
		if (bt.is_null()) {
			continue;
		}
		for (int i = 0; i < bt->get_frame_count(); i++) {
			Dictionary f;
			f["file"] = bt->get_frame_file(i);
			f["line"] = bt->get_frame_line(i);
			f["function"] = bt->get_frame_function(i);
			e.backtrace.push_back(f);
		}
	}
	// Script errors report the C++ location; prefer the script frame.
	if (e.backtrace.size() > 0 && (e.kind == "script_error" || e.file.begins_with("res://") == false)) {
		Dictionary top = e.backtrace[0];
		if (String(top["file"]).begins_with("res://")) {
			e.file = top["file"];
			e.line = top["line"];
			e.function = top["function"];
		}
	}
	_push(e);
}

Array AgentLogger::get_entries(uint64_t p_since, const PackedStringArray &p_kinds, int p_limit) const {
	MutexLock lock(mutex);
	Array out;
	for (uint32_t i = 0; i < entries.size(); i++) {
		const Entry &e = entries[i];
		if (e.seq <= p_since) {
			continue;
		}
		if (!p_kinds.is_empty() && !p_kinds.has(e.kind)) {
			continue;
		}
		Dictionary d;
		d["seq"] = (int64_t)e.seq;
		d["kind"] = e.kind;
		d["message"] = e.message;
		if (!e.file.is_empty()) {
			d["file"] = e.file;
			d["line"] = e.line;
		}
		if (!e.function.is_empty()) {
			d["function"] = e.function;
		}
		if (!e.backtrace.is_empty()) {
			d["backtrace"] = e.backtrace;
		}
		out.push_back(d);
	}
	if (p_limit > 0 && out.size() > p_limit) {
		out = out.slice(out.size() - p_limit);
	}
	return out;
}

uint64_t AgentLogger::get_last_seq() const {
	MutexLock lock(mutex);
	return next_seq - 1;
}

int AgentLogger::count_errors_since(uint64_t p_since) const {
	MutexLock lock(mutex);
	int n = 0;
	for (uint32_t i = 0; i < entries.size(); i++) {
		const Entry &e = entries[i];
		if (e.seq > p_since && (e.kind == "error" || e.kind == "script_error" || e.kind == "shader_error")) {
			n++;
		}
	}
	return n;
}

AgentLogger::AgentLogger() {
	singleton = this;
}

AgentLogger::~AgentLogger() {
	if (singleton == this) {
		singleton = nullptr;
	}
}

static int g_saved_stdout = -1;

int agent_take_stdout() {
	if (g_saved_stdout >= 0) {
		return g_saved_stdout;
	}
	fflush(stdout);
#ifdef _WIN32
	int fd = _dup(_fileno(stdout));
	if (fd < 0) {
		return -1;
	}
	_setmode(fd, _O_BINARY);
	_dup2(_fileno(stderr), _fileno(stdout));
#else
	int fd = dup(STDOUT_FILENO);
	if (fd < 0) {
		return -1;
	}
	dup2(STDERR_FILENO, STDOUT_FILENO);
#endif
	g_saved_stdout = fd;
	return fd;
}

void agent_write_fd(int p_fd, const CharString &p_data) {
	const char *ptr = p_data.get_data();
	size_t left = p_data.length();
	while (left > 0) {
#ifdef _WIN32
		int w = _write(p_fd, ptr, (unsigned int)left);
#else
		ssize_t w = write(p_fd, ptr, left);
#endif
		if (w <= 0) {
			return;
		}
		ptr += w;
		left -= w;
	}
}
