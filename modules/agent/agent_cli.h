/**************************************************************************/
/*  agent_cli.h                                                           */
/**************************************************************************/
/* Godot Agent fork. MIT licensed, same as Godot Engine.                  */
/**************************************************************************/

#pragma once

#include "core/string/ustring.h"

bool agent_cli_requested();
bool agent_pid_alive(int64_t p_pid);
[[noreturn]] void agent_cli_run();
void agent_daemon_detach_stdio(const String &p_log_path);
