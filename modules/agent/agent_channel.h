/**************************************************************************/
/*  agent_channel.h                                                       */
/**************************************************************************/
/* Godot Agent fork. MIT licensed, same as Godot Engine.                  */
/* Newline-delimited JSON over a loopback TCP socket. Used between the    */
/* editor (MCP side) and a game started with `game_start`.                */
/**************************************************************************/

#pragma once

#include "core/io/json.h"
#include "core/io/stream_peer_tcp.h"
#include "core/variant/dictionary.h"

class AgentLineChannel {
	Ref<StreamPeerTCP> peer;
	PackedByteArray buffer;

public:
	void set_peer(const Ref<StreamPeerTCP> &p_peer) {
		peer = p_peer;
		buffer.clear();
		if (peer.is_valid()) {
			peer->set_no_delay(true);
		}
	}
	Ref<StreamPeerTCP> get_peer() const { return peer; }

	bool is_open() {
		if (peer.is_null()) {
			return false;
		}
		peer->poll();
		StreamPeerSocket::Status s = peer->get_status();
		return s == StreamPeerSocket::STATUS_CONNECTED || s == StreamPeerSocket::STATUS_CONNECTING;
	}

	bool is_connected() {
		if (peer.is_null()) {
			return false;
		}
		peer->poll();
		return peer->get_status() == StreamPeerSocket::STATUS_CONNECTED;
	}

	void close() {
		if (peer.is_valid()) {
			peer->disconnect_from_host();
		}
		peer.unref();
		buffer.clear();
	}

	// Reads whatever has arrived. Returns true and fills r_msg when a whole
	// line holding a JSON object is available.
	bool read_message(Dictionary &r_msg) {
		if (!is_connected()) {
			return false;
		}
		int avail = peer->get_available_bytes();
		if (avail > 0) {
			int old = buffer.size();
			buffer.resize(old + avail);
			int got = 0;
			peer->get_partial_data(buffer.ptrw() + old, avail, got);
			buffer.resize(old + got);
		}
		for (int i = 0; i < buffer.size(); i++) {
			if (buffer[i] == '\n') {
				String line = String::utf8((const char *)buffer.ptr(), i);
				buffer = buffer.slice(i + 1);
				Variant v = JSON::parse_string(line);
				if (v.get_type() == Variant::DICTIONARY) {
					r_msg = v;
					return true;
				}
				i = -1; // skip junk line, keep scanning
			}
		}
		return false;
	}

	bool send(const Dictionary &p_msg) {
		if (!is_connected()) {
			return false;
		}
		CharString cs = (JSON::stringify(p_msg, "", false) + "\n").utf8();
		return peer->put_data((const uint8_t *)cs.get_data(), cs.length()) == OK;
	}
};
