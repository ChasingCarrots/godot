#include "CommunicationLine.h"

#include "CommunicationLineSystem.h"

#include "core/object/callable_mp.h"
#include "core/object/class_db.h"
#include "core/profiling/profiling.h"
#include "core/variant/typed_array.h"

void CommunicationCallWithAnswer::_bind_methods() {
	ClassDB::bind_method(D_METHOD("get_number_of_answers"), &CommunicationCallWithAnswer::get_number_of_answers);
	ClassDB::bind_method(D_METHOD("get_peer_id", "index"), &CommunicationCallWithAnswer::get_peer_id);
	ClassDB::bind_method(D_METHOD("get_answer", "index"), &CommunicationCallWithAnswer::get_answer);
	ClassDB::bind_method(D_METHOD("get_time_to_answer", "index"), &CommunicationCallWithAnswer::get_time_to_answer);


	ADD_SIGNAL(MethodInfo("AnswerReceived"));
}

void CommunicationLine::_bind_methods() {
	BIND_ENUM_CONSTANT(NotConnected);
	BIND_ENUM_CONSTANT(WaitingForConnection);
	BIND_ENUM_CONSTANT(ConnectedClosed);
	BIND_ENUM_CONSTANT(ConnectedOpen);

	BIND_ENUM_CONSTANT(None);
	BIND_ENUM_CONSTANT(U8);
	BIND_ENUM_CONSTANT(U16);
	BIND_ENUM_CONSTANT(U32);
	BIND_ENUM_CONSTANT(U64);
	BIND_ENUM_CONSTANT(S8);
	BIND_ENUM_CONSTANT(S16);
	BIND_ENUM_CONSTANT(S32);
	BIND_ENUM_CONSTANT(S64);
	BIND_ENUM_CONSTANT(HalfFloat);
	BIND_ENUM_CONSTANT(Float);
	BIND_ENUM_CONSTANT(Double);
	BIND_ENUM_CONSTANT(Vector2Type);
	BIND_ENUM_CONSTANT(Vector3Type);
	BIND_ENUM_CONSTANT(QuaternionType);
	BIND_ENUM_CONSTANT(Bytes);
	BIND_ENUM_CONSTANT(StringType);
	BIND_ENUM_CONSTANT(VariantType);

	ClassDB::bind_method(D_METHOD("finish_initialization_and_open_line"), &CommunicationLine::finish_initialization_and_open_line);
	ClassDB::bind_method(D_METHOD("get_peer_state", "multiplayer_peer_id"), &CommunicationLine::get_peer_state);
	ClassDB::bind_method(D_METHOD("get_local_peer_state"), &CommunicationLine::get_local_peer_state);
	ClassDB::bind_method(D_METHOD("get_string_id"), &CommunicationLine::get_string_id);
	ClassDB::bind_method(D_METHOD("get_int_id"), &CommunicationLine::get_int_id);
	ClassDB::bind_method(D_METHOD("get_local_peer_bits"), &CommunicationLine::get_local_peer_bits);
	ClassDB::bind_method(D_METHOD("check_local_peer_bits", "bits_set", "bits_not_set"), &CommunicationLine::check_local_peer_bits, DEFVAL(0));
	ClassDB::bind_method(D_METHOD("set_local_peer_bits", "set_bits"), &CommunicationLine::set_local_peer_bits);
	ClassDB::bind_method(D_METHOD("unset_local_peer_bits", "unset_bits"), &CommunicationLine::unset_local_peer_bits);
	ClassDB::bind_method(D_METHOD("get_peer_bits", "multiplayer_peer_id"), &CommunicationLine::get_peer_bits);
	ClassDB::bind_method(D_METHOD("add_function_definition", "function_name", "callable", "parameter_types", "answer_parameter_type", "transfer_mode"), &CommunicationLine::add_function_definition);
	ClassDB::bind_method(D_METHOD("call_function_on_peers", "function_name", "parameters", "only_on_peers_with_bits_set", "only_on_peers_with_bits_unset"), &CommunicationLine::call_function_on_peers, DEFVAL(0), DEFVAL(0));
	ClassDB::bind_method(D_METHOD("call_function_on_peer", "function_name", "parameters", "peer_id"), &CommunicationLine::call_function_on_peer);
	ClassDB::bind_method(D_METHOD("call_function_on_peers_expect_answer", "function_name", "parameters", "only_on_peers_with_bits_set", "only_on_peers_with_bits_unset"), &CommunicationLine::call_function_on_peers_expect_answer, DEFVAL(0), DEFVAL(0));
	ClassDB::bind_method(D_METHOD("call_function_on_peer_expect_answer", "function_name", "parameters", "peer_id"), &CommunicationLine::call_function_on_peer_expect_answer);
	ClassDB::bind_method(D_METHOD("get_num_bytes_received_last_second"), &CommunicationLine::get_num_bytes_received_last_second);
	ClassDB::bind_method(D_METHOD("get_num_bytes_sent_last_second"), &CommunicationLine::get_num_bytes_sent_last_second);
	ClassDB::bind_method(D_METHOD("get_local_multiplayer_id"), &CommunicationLine::get_local_multiplayer_id);
	ClassDB::bind_method(D_METHOD("is_server"), &CommunicationLine::is_server);
	ClassDB::bind_method(D_METHOD("get_server_id"), &CommunicationLine::get_server_id);
	ClassDB::bind_method(D_METHOD("get_multiplayer_peer"), &CommunicationLine::get_multiplayer_peer);
	ClassDB::bind_method(D_METHOD("get_connected_peers_list"), &CommunicationLine::get_connected_peers_list);

	ADD_SIGNAL(MethodInfo("PeerCommunicationStateChanged", PropertyInfo(Variant::INT, "peer_multiplayer_id"), PropertyInfo(Variant::INT, "new_state")));
	ADD_SIGNAL(MethodInfo("CommunicationStateChanged", PropertyInfo(Variant::INT, "new_state")));
	ADD_SIGNAL(MethodInfo("PeerBitsChanged", PropertyInfo(Variant::INT, "peer_multiplayer_id"), PropertyInfo(Variant::INT, "new_bits"), PropertyInfo(Variant::INT, "old_bits")));
}

void CommunicationLine::create_unconnected_peers(const Vector<int> &peers) {
	GodotProfileFunction();
	for (int peer_id : peers) {
		if (peer_id == _my_peer_info.get_multiplayer_id()) {
			continue;
		}
		bool already_there = false;
		for (auto &peer : _other_peers) {
			if (peer.get_multiplayer_id() == peer_id) {
				// we already have that peer
				already_there = true;
				break;
			}
		}
		if (!already_there) {
			CommunicationLinePeer new_peer;
			new_peer.set_multiplayer_id(peer_id);
			_other_peers.push_back(new_peer);
		}
	}
}

void CommunicationLine::new_peer_connected(int peer_id) {
	GodotProfileFunction();
	for (auto &peer : _other_peers) {
		if (peer.get_multiplayer_id() == peer_id) {
			// we already have that peer
			return;
		}
	}
	CommunicationLinePeer new_peer;
	new_peer.set_multiplayer_id(peer_id);
	_other_peers.push_back(new_peer);
	// also update the peer of our state and bits
	_send_buffer.clear();
	_send_buffer.put_u8(static_cast<uint8_t>(CommunicationLinePacketTypes::UpdateLinePeerStateAndBits));
	_send_buffer.put_u16(_int_id);
	_send_buffer.put_u8(static_cast<uint8_t>(_my_peer_info.get_communication_state()));
	_send_buffer.put_u8(_my_peer_info.get_peer_bits());
	_communication_line_system->send_packet_to_peer(_send_buffer.get_data_array(), peer_id, MultiplayerPeer::TRANSFER_MODE_RELIABLE);
	push_sent_amount(_send_buffer.get_size());
}

void CommunicationLine::peer_disconnected(int peer_id) {
	GodotProfileFunction();

	bool peer_was_known = false;
	for (int i = 0; i < _other_peers.size(); ++i) {
		if (_other_peers[i].get_multiplayer_id() == peer_id) {
			_other_peers.remove_at(i);
			peer_was_known = true;
			break;
		}
	}

	// Drop any answer expectations for the disconnected peer. If a call was only
	// waiting on this peer, it is now complete and must not hang forever.
	Vector<Ref<CommunicationCallWithAnswer>> completed_calls;
	for (int call_i = _communication_calls_waiting_for_answer.size() - 1; call_i >= 0; --call_i) {
		const Ref<CommunicationCallWithAnswer> &call = _communication_calls_waiting_for_answer[call_i];
		bool was_waiting_for_peer = false;
		for (int answer_i = call->PeerAnswers.size() - 1; answer_i >= 0; --answer_i) {
			if (call->PeerAnswers[answer_i].MultiplayerID == peer_id) {
				call->PeerAnswers.remove_at(answer_i);
				was_waiting_for_peer = true;
			}
		}
		if (!was_waiting_for_peer) {
			continue;
		}
		bool all_peers_answered = true;
		for (const auto &peer_answer : call->PeerAnswers) {
			if (peer_answer.TimeToAnswer == -1) {
				all_peers_answered = false;
				break;
			}
		}
		if (all_peers_answered) {
			completed_calls.push_back(call);
			_communication_calls_waiting_for_answer.remove_at(call_i);
		}
	}

	// All list mutations are done; now it is safe to emit signals / run callbacks.
	if (peer_was_known) {
		emit_signal("PeerCommunicationStateChanged", peer_id, NotConnected);
	}
	for (const Ref<CommunicationCallWithAnswer> &call : completed_calls) {
		call->emit_signal("AnswerReceived");
		if (call->AnswerReceivedCallback) {
			call->AnswerReceivedCallback(call.ptr());
		}
	}
}

void CommunicationLine::update_own_communication_state(CommunicationState state) {
	GodotProfileFunction();
	if (_my_peer_info.get_communication_state() == state) {
		return;
	}
	_my_peer_info.set_communication_state(state);
	if (!_other_peers.is_empty()) {
		_send_buffer.clear();
		_send_buffer.put_u8(static_cast<uint8_t>(CommunicationLinePacketTypes::UpdateLinePeerStateAndBits));
		_send_buffer.put_u16(_int_id);
		_send_buffer.put_u8(static_cast<uint8_t>(state));
		_send_buffer.put_u8(_my_peer_info.get_peer_bits());
		for (auto &peer : _other_peers) {
			_communication_line_system->send_packet_to_peer(_send_buffer.get_data_array(), peer.get_multiplayer_id(), MultiplayerPeer::TRANSFER_MODE_RELIABLE);
			push_sent_amount(_send_buffer.get_size());
		}
	}
	emit_signal("CommunicationStateChanged", state);
}

uint64_t CommunicationLine::pack_quaternion_6(const Quaternion &p_q) {
	Quaternion q = p_q;
	const float len_sq = q.length_squared();
	if (len_sq < 1e-12f) {
		q = Quaternion(0.0f, 0.0f, 0.0f, 1.0f);
	} else {
		q /= Math::sqrt(len_sq);
	}

	float c[4] = { q.x, q.y, q.z, q.w };
	uint8_t largest_idx = 0;
	float largest_abs = Math::abs(c[0]);
	for (uint8_t i = 1; i < 4; i++) {
		const float a = Math::abs(c[i]);
		if (a > largest_abs) {
			largest_abs = a;
			largest_idx = i;
		}
	}
	if (c[largest_idx] < 0.0f) {
		for (int i = 0; i < 4; i++) {
			c[i] = -c[i];
		}
	}

	constexpr float INV_SQRT2 = 0.7071067811865475f;
	constexpr float SCALE = 16383.0f / INV_SQRT2;
	uint32_t u[3] = { 0, 0, 0 };
	int out_i = 0;
	for (uint8_t i = 0; i < 4; i++) {
		if (i == largest_idx) {
			continue;
		}
		const int32_t s = CLAMP(static_cast<int32_t>(Math::round(c[i] * SCALE)), -16383, 16383);
		u[out_i++] = static_cast<uint32_t>(s + 16383) & 0x7FFFU;
	}

	return (static_cast<uint64_t>(largest_idx & 0x3U) << 45) |
			(static_cast<uint64_t>(u[0]) << 30) |
			(static_cast<uint64_t>(u[1]) << 15) |
			static_cast<uint64_t>(u[2]);
}

void CommunicationLine::encode_quaternion_6(const Quaternion &p_q, uint8_t *r_dst) {
	const uint64_t packed = pack_quaternion_6(p_q);
	for (int i = 0; i < 6; i++) {
		r_dst[i] = static_cast<uint8_t>((packed >> (8 * i)) & 0xFFU);
	}
}

Quaternion CommunicationLine::decode_quaternion_6(const uint8_t *p_src) {
	uint64_t packed = 0;
	for (int i = 0; i < 6; i++) {
		packed |= static_cast<uint64_t>(p_src[i]) << (8 * i);
	}
	const uint8_t largest_idx = static_cast<uint8_t>((packed >> 45) & 0x3U);
	const uint32_t u[3] = {
		static_cast<uint32_t>((packed >> 30) & 0x7FFFU),
		static_cast<uint32_t>((packed >> 15) & 0x7FFFU),
		static_cast<uint32_t>(packed & 0x7FFFU),
	};

	constexpr float INV_SQRT2 = 0.7071067811865475f;
	constexpr float INV_SCALE = INV_SQRT2 / 16383.0f;
	float c[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
	float sum_sq = 0.0f;
	int in_i = 0;
	for (uint8_t i = 0; i < 4; i++) {
		if (i == largest_idx) {
			continue;
		}
		const float v = static_cast<float>(static_cast<int32_t>(u[in_i++]) - 16383) * INV_SCALE;
		c[i] = v;
		sum_sq += v * v;
	}
	c[largest_idx] = Math::sqrt(MAX(0.0f, 1.0f - sum_sq));
	return Quaternion(c[0], c[1], c[2], c[3]).normalized();
}

Variant CommunicationLine::read_param_from_buffer(StreamPeerBuffer *packet, CommunicationLine::ParamType parameter_type) {
	GodotProfileFunction();
	switch (parameter_type) {
		case CommunicationLine::None: break;
		case CommunicationLine::U8: return packet->get_u8();
		case CommunicationLine::U16: return packet->get_u16();
		case CommunicationLine::U32: return packet->get_u32();
		case CommunicationLine::U64: return packet->get_u64();
		case CommunicationLine::S8: return packet->get_8();
		case CommunicationLine::S16: return packet->get_16();
		case CommunicationLine::S32: return packet->get_32();
		case CommunicationLine::S64: return packet->get_64();
		case CommunicationLine::HalfFloat: return packet->get_half();
		case CommunicationLine::Float: return packet->get_float();
		case CommunicationLine::Double: return packet->get_double();
		case CommunicationLine::Vector2Type: {
			Vector2 v2;
			v2.x = packet->get_float();
			v2.y = packet->get_float();
			return v2;
		}
		case CommunicationLine::Vector3Type: {
			Vector3 v3;
			v3.x = packet->get_float();
			v3.y = packet->get_float();
			v3.z = packet->get_float();
			return v3;
		}
		case CommunicationLine::QuaternionType: {
			uint8_t buf[6] = {};
			packet->get_data(buf, 6);
			return decode_quaternion_6(buf);
		}
		case CommunicationLine::Bytes: {
			PackedByteArray ba;
			const uint32_t length = packet->get_u32();
			const uint32_t available = static_cast<uint32_t>(MAX(0, packet->get_available_bytes()));
			if (length > available) {
				print_error(vformat("CommunicationLine: Bytes length (%d) exceeds available bytes (%d).", length, available));
				return ba;
			}
			if (length > 0) {
				ba.resize(length);
				packet->get_data(ba.ptrw(), length);
			}
			return ba;
		}
		case CommunicationLine::StringType: return packet->get_string();
		case CommunicationLine::VariantType: return packet->get_var();
	}
	return {};
}

void CommunicationLine::write_param_to_buffer(StreamPeerBuffer *p_buf, CommunicationLine::ParamType value_type, const Variant &value) {
	switch (value_type) {
		case U8:
			p_buf->put_u8(value);
			break;
		case U16:
			p_buf->put_u16(value);
			break;
		case U32:
			p_buf->put_u32(value);
			break;
		case U64:
			p_buf->put_u64(value);
			break;
		case S8:
			p_buf->put_8(value);
			break;
		case S16:
			p_buf->put_16(value);
			break;
		case S32:
			p_buf->put_32(value);
			break;
		case S64:
			p_buf->put_64(value);
			break;
		case HalfFloat:
			p_buf->put_half(value);
			break;
		case Float:
			p_buf->put_float(value);
			break;
		case Double:
			p_buf->put_double(value);
			break;
		case Vector2Type: {
			Vector2 v2 = value;
			p_buf->put_float(v2.x);
			p_buf->put_float(v2.y);
		} break;
		case Vector3Type: {
			Vector3 v3 = value;
			p_buf->put_float(v3.x);
			p_buf->put_float(v3.y);
			p_buf->put_float(v3.z);
		} break;
		case QuaternionType: {
			uint8_t buf[6];
			encode_quaternion_6(static_cast<Quaternion>(value), buf);
			p_buf->put_data(buf, 6);
		} break;
		case Bytes: {
			PackedByteArray ba = value;
			constexpr int64_t max_byte_count = UINT32_MAX;
			if (ba.size() > max_byte_count) {
				print_error(vformat("CommunicationLine: Bytes array parameter is too large (%d bytes); maximum is %d.", ba.size(), max_byte_count));
				return;
			}
			p_buf->put_u32(static_cast<uint32_t>(ba.size()));
			if (!ba.is_empty()) {
				p_buf->put_data(ba.ptr(), ba.size());
			}
		} break;
		case StringType:
			p_buf->put_string(value);
			break;
		case VariantType:
			p_buf->put_var(value);
			break;
		default:
			break;
	}
}
void CommunicationLine::on_packet_received(CommunicationLinePacketTypes packet_type, int from_multiplayer_id, Ref<StreamPeerBuffer> &packet) {
	GodotProfileFunction();
	push_received_amount(packet->get_size());
	switch (packet_type) {
		case CommunicationLinePacketTypes::UpdateLinePeerState: {
			CommunicationState state = static_cast<CommunicationState>(packet->get_u8());
			bool peer_found = false;
			bool state_changed = false;
			for (auto &peer : _other_peers) {
				if (peer.get_multiplayer_id() == from_multiplayer_id) {
					peer_found = true;
					state_changed = peer.set_communication_state(state);
					break;
				}
			}
			if (!peer_found) {
				// we don't even have this peer in our list, yet!
				CommunicationLinePeer new_peer;
				new_peer.set_multiplayer_id(from_multiplayer_id);
				new_peer.set_communication_state(state);
				_other_peers.push_back(new_peer);
			}
			// if we just learned about the peer, or its connection to us is newly
			// established, let them know our own state.
			if (!peer_found || (state_changed && state == ConnectedOpen)) {
				_send_buffer.clear();
				_send_buffer.put_u8(static_cast<uint8_t>(CommunicationLinePacketTypes::UpdateLinePeerStateAndBits));
				_send_buffer.put_u16(_int_id);
				_send_buffer.put_u8(static_cast<uint8_t>(_my_peer_info.get_communication_state()));
				_send_buffer.put_u8(_my_peer_info.get_peer_bits());
				_communication_line_system->send_packet_to_peer(_send_buffer.get_data_array(), from_multiplayer_id, MultiplayerPeer::TRANSFER_MODE_RELIABLE);
				push_sent_amount(_send_buffer.get_size());
			}
			// only emit signals once all peer-list / buffer work is done, so a
			// signal handler can't invalidate our iteration or stomp _send_buffer.
			if (peer_found && state_changed) {
				emit_signal("PeerCommunicationStateChanged", from_multiplayer_id, state);
			}
		}
		break;
		case CommunicationLinePacketTypes::UpdateLinePeerBits: {
			uint8_t bits = packet->get_u8();
			bool bits_changed = false;
			uint8_t bits_before = 0;
			for (auto &peer : _other_peers) {
				if (peer.get_multiplayer_id() == from_multiplayer_id) {
					bits_before = peer.get_peer_bits();
					bits_changed = peer.reset_peer_bits(bits);
					break;
				}
			}
			if (bits_changed) {
				emit_signal("PeerBitsChanged", from_multiplayer_id, bits, bits_before);
			}
		}
		break;
		case CommunicationLinePacketTypes::UpdateLinePeerStateAndBits: {
			CommunicationState state = static_cast<CommunicationState>(packet->get_u8());
			uint8_t bits = packet->get_u8();
			bool peer_found = false;
			bool state_changed = false;
			bool bits_changed = false;
			uint8_t bits_before = 0;
			for (auto &peer : _other_peers) {
				if (peer.get_multiplayer_id() == from_multiplayer_id) {
					peer_found = true;
					bits_before = peer.get_peer_bits();
					bits_changed = peer.reset_peer_bits(bits);
					state_changed = peer.set_communication_state(state);
					break;
				}
			}
			if (!peer_found) {
				// we don't even have this peer in our list, yet!
				CommunicationLinePeer new_peer;
				new_peer.set_multiplayer_id(from_multiplayer_id);
				new_peer.set_communication_state(state);
				new_peer.reset_peer_bits(bits);
				_other_peers.push_back(new_peer);
			}
			// if we just learned about the peer, or its connection to us is newly
			// established, let them know our own state.
			if (!peer_found || (state_changed && state == ConnectedOpen)) {
				_send_buffer.clear();
				_send_buffer.put_u8(static_cast<uint8_t>(CommunicationLinePacketTypes::UpdateLinePeerStateAndBits));
				_send_buffer.put_u16(_int_id);
				_send_buffer.put_u8(static_cast<uint8_t>(_my_peer_info.get_communication_state()));
				_send_buffer.put_u8(_my_peer_info.get_peer_bits());
				_communication_line_system->send_packet_to_peer(_send_buffer.get_data_array(), from_multiplayer_id, MultiplayerPeer::TRANSFER_MODE_RELIABLE);
				push_sent_amount(_send_buffer.get_size());
			}
			// only emit signals once all peer-list / buffer work is done, so a
			// signal handler can't invalidate our iteration or stomp _send_buffer.
			if (peer_found && state_changed) {
				emit_signal("PeerCommunicationStateChanged", from_multiplayer_id, state);
			}
			if (peer_found && bits_changed) {
				emit_signal("PeerBitsChanged", from_multiplayer_id, bits, bits_before);
			}
		}
		break;
		case CommunicationLinePacketTypes::CallRemoteFunction:
		case CommunicationLinePacketTypes::CallRemoteFunctionExpectAnswer: {
			if (_communication_functions.is_empty()) {
				DeferredIncomingPacket deferred;
				deferred.packet_type = packet_type;
				deferred.from_multiplayer_id = from_multiplayer_id;
				deferred.position = packet->get_position();
				deferred.data = packet->get_data_array();
				_deferred_incoming_packets.append(deferred);
				return;
			}
			int function_index = packet->get_u8();
			if (function_index < 0 || function_index >= _communication_functions.size()){
				print_error(vformat("[CommunicationLine::on_packet_received | %d] invalid function index (%d) packet was skipped", get_local_multiplayer_id(), function_index));
				return;
			}
			const CommunicationFunction& function = _communication_functions[function_index];
			Vector<Variant> parameters;
			// we always start with the sender id. that is also to ensure that the gdscript functions
			// do not get called locally (at least without willingly putting in a fake id)
			parameters.append(from_multiplayer_id);
			for (int param_i=0; param_i < function.Parameters.size(); param_i++) {
				CommunicationLine::ParamType parameter_type = function.Parameters[param_i];
				if (parameter_type == None) {
					continue;
				}
				parameters.push_back(read_param_from_buffer(packet.ptr(), parameter_type));
			}
			LocalVector<const Variant *> args;
			args.resize(parameters.size());
			for (int param_i = 0; param_i < parameters.size(); param_i++) {
				args[param_i] = &parameters.ptr()[param_i];
			}
			Variant return_value;
			Callable::CallError call_error;
			function.FunctionCallable.callp(args.ptr(), parameters.size(), return_value, call_error);
			if (call_error.error != Callable::CallError::CALL_OK) {
				print_error(vformat("CommunicationLine::CallRemoteFunction %s call_error: %s", function.Name, Variant::get_callable_error_text(function.FunctionCallable, args.ptr(), parameters.size(), call_error)));
			}
			// Always send the answer when one is expected - even if the call errored
			// (return_value is then null). Otherwise the caller's pending call id would
			// never be freed and would eventually collide once the 8-bit id wraps.
			if (packet_type == CommunicationLinePacketTypes::CallRemoteFunctionExpectAnswer) {
				uint8_t call_id = packet->get_u8();
				Object *function_state = return_value.get_type() == Variant::OBJECT ? return_value.get_validated_object() : nullptr;
				if (function_state != nullptr && function_state->is_class("GDScriptFunctionState")) {
					// The GDScript function suspended on an await, so what we got back is its
					// function state, not the answer. Send the real answer once it completes -
					// otherwise the caller would receive an unserializable object (which decodes
					// to null) instead of the actual return value.
					function_state->connect("completed",
							callable_mp(this, &CommunicationLine::send_answer_to_function_call_deferred)
									.bind(from_multiplayer_id, static_cast<int>(call_id), function_index),
							Object::CONNECT_ONE_SHOT);
				} else {
					send_answer_to_function_call(from_multiplayer_id, call_id, function_index, return_value);
				}
			}
		}
		break;
		case CommunicationLinePacketTypes::AnswerToFunctionCall: {
			uint8_t call_id = packet->get_u8();
			int call_index = -1;
			for (int i = 0; i < _communication_calls_waiting_for_answer.size(); ++i) {
				if (_communication_calls_waiting_for_answer[i]->FunctionCallNumber == call_id) {
					call_index = i;
					break;
				}
			}
			if (call_index == -1) {
				print_error("CommunicationLine::AnswerToFunctionCall: Answer with the sent ID not found!");
				break;
			}
			Ref<CommunicationCallWithAnswer> call = _communication_calls_waiting_for_answer[call_index];
			const CommunicationFunction& function = _communication_functions[call->FunctionIndex];
			Variant return_value = read_param_from_buffer(packet.ptr(), function.ExpectedAnswer);
			bool all_peers_answered = true;
			for (auto& peer_answer : call->PeerAnswers) {
				if (peer_answer.MultiplayerID == from_multiplayer_id) {
					peer_answer.Answer = return_value;
					peer_answer.TimeToAnswer = OS::get_singleton()->get_ticks_msec() - call->TicksAtSendTime;
				}
				else if (peer_answer.TimeToAnswer == -1) {
					all_peers_answered = false;
				}
			}
			if (all_peers_answered) {
				// remove from the pending list before emitting, so a signal handler
				// can't observe or mutate a call that is already complete.
				_communication_calls_waiting_for_answer.remove_at(call_index);
				call->emit_signal("AnswerReceived");
				if (call->AnswerReceivedCallback) {
					call->AnswerReceivedCallback(call.ptr());
				}
			}
		}
		break;
		default: // this is just so that there is no compiler warning...
		break;
	}
}

void CommunicationLine::send_answer_to_function_call(int to_peer_id, uint8_t call_id, int function_index, const Variant &answer) {
	GodotProfileFunction();
	if (function_index < 0 || function_index >= _communication_functions.size()) {
		return;
	}
	const CommunicationFunction &function = _communication_functions[function_index];
	_send_buffer.clear();
	_send_buffer.put_u8(static_cast<uint8_t>(CommunicationLinePacketTypes::AnswerToFunctionCall));
	_send_buffer.put_u16(_int_id);
	_send_buffer.put_u8(call_id);
	fill_send_buffer_with_value(function.ExpectedAnswer, answer);
	_communication_line_system->send_packet_to_peer(_send_buffer.get_data_array(), to_peer_id, MultiplayerPeer::TRANSFER_MODE_RELIABLE);
	push_sent_amount(_send_buffer.get_size());
}

void CommunicationLine::send_answer_to_function_call_deferred(const Variant &answer, int to_peer_id, int call_id, int function_index) {
	// Note that the caller may already have given up on us: pending calls are resolved with a
	// null answer after PENDING_CALL_TIMEOUT_MS, and this answer then arrives for a call id that
	// is no longer known (or, worse, has been reused). Answerable functions should not await
	// anything slow.
	send_answer_to_function_call(to_peer_id, static_cast<uint8_t>(call_id), function_index, answer);
}

void CommunicationLine::finish_initialization_and_open_line() {
	GodotProfileFunction();
	switch (_my_peer_info.get_communication_state()) {
		case NotConnected:
			if (_communication_line_system->is_server()) {
				// we as the server can directly open the connection
				update_own_communication_state(ConnectedOpen);
			} else {
				update_own_communication_state(WaitingForConnection);
			}
			break;
		case ConnectedClosed:
			update_own_communication_state(ConnectedOpen);
			break;
	}

	if (!_deferred_incoming_packets.is_empty()) {
		Vector<DeferredIncomingPacket> packets_to_drain = _deferred_incoming_packets;
		_deferred_incoming_packets.clear();
		for (int i = 0; i < packets_to_drain.size(); i++) {
			const auto &deferred = packets_to_drain[i];
			Ref<StreamPeerBuffer> buf;
			buf.instantiate();
			buf->set_data_array(deferred.data);
			buf->seek(deferred.position);
			on_packet_received(deferred.packet_type, deferred.from_multiplayer_id, buf);
		}
	}
}

void CommunicationLine::add_function_definition(const StringName &function_name, Callable callable, Array parameter_types, CommunicationLine::ParamType expected_answer, MultiplayerPeer::TransferMode mode) {
	GodotProfileFunction();
	for (const auto& func : _communication_functions) {
		if (func.Name == function_name) {
			print_error(vformat("CommunicationLine::add_function_definition: function %s already exists!", function_name));
			return;
		}
	}
	CommunicationFunction new_function;
	new_function.Name = function_name;
	new_function.FunctionCallable = callable;
	for (const auto &parameter : parameter_types) {
		if (parameter.is_num()) {
			new_function.Parameters.append(static_cast<ParamType>((int)parameter));
		}
	}
	new_function.ExpectedAnswer = expected_answer;
	new_function.Mode = mode;
	_communication_functions.push_back(new_function);
}

void CommunicationLine::fill_send_buffer_with_value(CommunicationLine::ParamType value_type, const Variant &value) {
	write_param_to_buffer(&_send_buffer, value_type, value);
}

int CommunicationLine::fill_send_buffer_with_function_parameters(const StringName &function_name, const Array &parameters) {
	for (int function_i = 0; function_i < _communication_functions.size(); function_i++) {
		const CommunicationFunction &function = _communication_functions[function_i];
		if (function.Name != function_name) {
			continue;
		}
		if (parameters.size() != function.Parameters.size()) {
			print_error(vformat("Error calling function %s: function definition has %d parameters, but is called with %d parameters.", function_name, function.Parameters.size(), parameters.size()));
			return -1;
		}
		_send_buffer.put_u8(function_i);
		for (int param_i = 0; param_i < function.Parameters.size(); param_i++) {
			ParamType parameter_type = function.Parameters[param_i];
			if (parameter_type == None) {
				continue;
			}
			Variant parameter = parameters[param_i];
			// TODO: should we check for the right Variant type here?
			fill_send_buffer_with_value(parameter_type, parameter);
		}
		return function_i;
	}
	return -1;
}

int CommunicationLine::get_server_id() const {
	return _communication_line_system->get_server_id();
}

void CommunicationLine::call_function_on_peers(const StringName &function_name, Array parameters, uint8_t only_on_peers_with_bits_set, uint8_t only_on_peers_with_bits_unset) {
	GodotProfileFunction();
	bool has_qualifying_peer = false;
	for (const auto &peer : _other_peers) {
		if (peer.get_communication_state() == ConnectedOpen && peer.check_peer_bits(only_on_peers_with_bits_set, only_on_peers_with_bits_unset)) {
			has_qualifying_peer = true;
			break;
		}
	}
	if (!has_qualifying_peer) {
		// nobody is there to send the function call to!
		return;
	}

	_send_buffer.clear();
	_send_buffer.put_u8(static_cast<uint8_t>(CommunicationLinePacketTypes::CallRemoteFunction));
	_send_buffer.put_u16(_int_id);
	if (int function_index = fill_send_buffer_with_function_parameters(function_name, parameters); function_index != -1) {
		const auto& function = _communication_functions[function_index];
		Vector<uint8_t> bytes = _send_buffer.get_data_array();
		for (auto &peer : _other_peers) {
			if (peer.get_communication_state() != ConnectedOpen || !peer.check_peer_bits(only_on_peers_with_bits_set, only_on_peers_with_bits_unset)) {
				continue;
			}
			_communication_line_system->send_packet_to_peer(bytes, peer.get_multiplayer_id(), function.Mode);
			push_sent_amount(bytes.size());
		}
	} else {
		print_error(vformat("CommunicationLine::call_function_on_peers: failed to send function %s", function_name));
	}
}

void CommunicationLine::call_function_on_peer(const StringName &function_name, Array parameters, int peer_id) {
	GodotProfileFunction();
	// with the direct peer sending function, we don't check for the correct state,
	// so that this function can be used while initializing and in a whole queue of
	// messages.
	bool peer_found = false;
	for (const auto &peer : _other_peers) {
		if (peer.get_multiplayer_id() == peer_id) {
			peer_found = true;
			break;
		}
	}
	if (!peer_found) {
		return;
	}

	_send_buffer.clear();
	_send_buffer.put_u8(static_cast<uint8_t>(CommunicationLinePacketTypes::CallRemoteFunction));
	_send_buffer.put_u16(_int_id);
	if (int function_index = fill_send_buffer_with_function_parameters(function_name, parameters); function_index != -1) {
		const auto& function = _communication_functions[function_index];
		Vector<uint8_t> bytes = _send_buffer.get_data_array();
		_communication_line_system->send_packet_to_peer(bytes, peer_id, function.Mode);
		push_sent_amount(bytes.size());
	} else {
		print_error(vformat("CommunicationLine::call_function_on_peer: failed to send function %s", function_name));
	}
}

Ref<CommunicationCallWithAnswer> CommunicationLine::call_function_on_peer_expect_answer(const StringName &function_name, Array parameters, int peer_id) {
	GodotProfileFunction();
	bool peer_found = false;
	for (const auto &peer : _other_peers) {
		// only a peer we have an open connection to can be expected to answer.
		if (peer.get_multiplayer_id() == peer_id && peer.get_communication_state() == ConnectedOpen) {
			peer_found = true;
			break;
		}
	}
	if (!peer_found) {
		return {};
	}

	_send_buffer.clear();
	_send_buffer.put_u8(static_cast<uint8_t>(CommunicationLinePacketTypes::CallRemoteFunctionExpectAnswer));
	_send_buffer.put_u16(_int_id);
	if (int function_index = fill_send_buffer_with_function_parameters(function_name, parameters); function_index != -1) {
		const auto& function = _communication_functions[function_index];
		uint8_t call_id = _next_call_id++;
		for (const auto &pending_call : _communication_calls_waiting_for_answer) {
			if (pending_call->FunctionCallNumber == call_id) {
				print_error(vformat("CommunicationLine::call_function_on_peer_expect_answer: call id %d is still in use by a pending call; aborting call to %s.", call_id, function_name));
				return {};
			}
		}
		_send_buffer.put_u8(call_id);
		Ref<CommunicationCallWithAnswer> call_with_answer;
		call_with_answer.instantiate();
		call_with_answer->FunctionIndex = function_index;
		call_with_answer->FunctionCallNumber = call_id;
		call_with_answer->TicksAtSendTime = OS::get_singleton()->get_ticks_msec();
		Vector<uint8_t> bytes = _send_buffer.get_data_array();
		_communication_line_system->send_packet_to_peer(bytes, peer_id, function.Mode);
		push_sent_amount(bytes.size());
		// add an answer object for every peer we sent the call to, so that we can
		// trigger the signal when every peer has sent their answer.
		call_with_answer->PeerAnswers.push_back({peer_id, {}, -1});
		_communication_calls_waiting_for_answer.append(call_with_answer);
		return call_with_answer;
	}
	else {
		print_error(vformat("CommunicationLine::call_function_on_peers: failed to send function %s", function_name));
	}
	return {};
}

Ref<CommunicationCallWithAnswer> CommunicationLine::call_function_on_peers_expect_answer(const StringName &function_name, Array parameters, uint8_t only_on_peers_with_bits_set, uint8_t only_on_peers_with_bits_unset) {
	GodotProfileFunction();
	bool has_qualifying_peer = false;
	for (const auto &peer : _other_peers) {
		if (peer.get_communication_state() == ConnectedOpen && peer.check_peer_bits(only_on_peers_with_bits_set, only_on_peers_with_bits_unset)) {
			has_qualifying_peer = true;
			break;
		}
	}
	if (!has_qualifying_peer) {
		// nobody is there to send the function call to!
		return {};
	}

	_send_buffer.clear();
	_send_buffer.put_u8(static_cast<uint8_t>(CommunicationLinePacketTypes::CallRemoteFunctionExpectAnswer));
	_send_buffer.put_u16(_int_id);
	if (int function_index = fill_send_buffer_with_function_parameters(function_name, parameters); function_index != -1) {
		const auto& function = _communication_functions[function_index];
		uint8_t call_id = _next_call_id++;
		for (const auto &pending_call : _communication_calls_waiting_for_answer) {
			if (pending_call->FunctionCallNumber == call_id) {
				print_error(vformat("CommunicationLine::call_function_on_peers_expect_answer: call id %d is still in use by a pending call; aborting call to %s.", call_id, function_name));
				return {};
			}
		}
		_send_buffer.put_u8(call_id);
		Ref<CommunicationCallWithAnswer> call_with_answer;
		call_with_answer.instantiate();
		call_with_answer->FunctionIndex = function_index;
		call_with_answer->FunctionCallNumber = call_id;
		call_with_answer->TicksAtSendTime = OS::get_singleton()->get_ticks_msec();
		Vector<uint8_t> bytes = _send_buffer.get_data_array();
		for (auto &peer : _other_peers) {
			if (peer.get_communication_state() != ConnectedOpen || !peer.check_peer_bits(only_on_peers_with_bits_set, only_on_peers_with_bits_unset)) {
				continue;
			}
			_communication_line_system->send_packet_to_peer(bytes, peer.get_multiplayer_id(), function.Mode);
			push_sent_amount(bytes.size());
			// add an answer object for every peer we sent the call to, so that we can
			// trigger the signal when every peer has sent their answer.
			call_with_answer->PeerAnswers.push_back({peer.get_multiplayer_id(), {}, -1});
		}
		_communication_calls_waiting_for_answer.append(call_with_answer);
		return call_with_answer;
	}
	else {
		print_error(vformat("CommunicationLine::call_function_on_peers: failed to send function %s", function_name));
	}
	return {};
}

void CommunicationLine::process_pending_calls(uint64_t now) {
	if (_communication_calls_waiting_for_answer.is_empty()) {
		return;
	}
	GodotProfileFunction();
	// Collect the timed-out calls first, then resolve them, so that a signal handler
	// (or callback) can't observe or mutate the pending list while we're iterating it.
	Vector<Ref<CommunicationCallWithAnswer>> timed_out_calls;
	for (int call_i = _communication_calls_waiting_for_answer.size() - 1; call_i >= 0; --call_i) {
		const Ref<CommunicationCallWithAnswer> &call = _communication_calls_waiting_for_answer[call_i];
		if (now - call->TicksAtSendTime <= PENDING_CALL_TIMEOUT_MS) {
			continue;
		}
		// Treat every peer that never answered as having answered with a null value.
		for (auto &peer_answer : call->PeerAnswers) {
			if (peer_answer.TimeToAnswer == -1) {
				peer_answer.Answer = Variant();
				peer_answer.TimeToAnswer = now - call->TicksAtSendTime;
			}
		}
		const CommunicationFunction &function = _communication_functions[call->FunctionIndex];
		print_error(vformat("CommunicationLine::process_pending_calls: call id %d to %s timed out after %d ms; resolving with null answer.", call->FunctionCallNumber, function.Name, (int)(now - call->TicksAtSendTime)));
		timed_out_calls.push_back(call);
		_communication_calls_waiting_for_answer.remove_at(call_i);
	}
	for (const Ref<CommunicationCallWithAnswer> &call : timed_out_calls) {
		call->emit_signal("AnswerReceived");
		if (call->AnswerReceivedCallback) {
			call->AnswerReceivedCallback(call.ptr());
		}
	}
}

CommunicationLine::CommunicationState CommunicationLine::get_peer_state(int peer_id) const {
	for (auto &peer : _other_peers) {
		if (peer.get_multiplayer_id() == peer_id) {
			return static_cast<CommunicationState>(peer.get_communication_state());
		}
	}
	return NotConnected;
}

inline uint8_t CommunicationLine::get_peer_bits(int peer_id) const {
	for (auto &peer : _other_peers) {
		if (peer.get_multiplayer_id() == peer_id) {
			return peer.get_peer_bits();
		}
	}
	return 0;
}

inline void CommunicationLine::set_local_peer_bits(uint8_t bit) {
	if (_my_peer_info.set_peer_bits(bit)) {
		_send_buffer.clear();
		_send_buffer.put_u8(static_cast<uint8_t>(CommunicationLinePacketTypes::UpdateLinePeerBits));
		_send_buffer.put_u16(_int_id);
		_send_buffer.put_u8(static_cast<uint8_t>(_my_peer_info.get_peer_bits()));
		for (auto &peer : _other_peers) {
			_communication_line_system->send_packet_to_peer(_send_buffer.get_data_array(), peer.get_multiplayer_id(), MultiplayerPeer::TRANSFER_MODE_RELIABLE);
			push_sent_amount(_send_buffer.get_size());
		}
	}
}

inline void CommunicationLine::unset_local_peer_bits(uint8_t bit) {
	if (_my_peer_info.unset_peer_bits(bit)) {
		_send_buffer.clear();
		_send_buffer.put_u8(static_cast<uint8_t>(CommunicationLinePacketTypes::UpdateLinePeerBits));
		_send_buffer.put_u16(_int_id);
		_send_buffer.put_u8(static_cast<uint8_t>(_my_peer_info.get_peer_bits()));
		for (auto &peer : _other_peers) {
			_communication_line_system->send_packet_to_peer(_send_buffer.get_data_array(), peer.get_multiplayer_id(), MultiplayerPeer::TRANSFER_MODE_RELIABLE);
			push_sent_amount(_send_buffer.get_size());
		}
	}
}

int CommunicationLine::get_local_multiplayer_id() const {
	return _communication_line_system->get_local_multiplayer_id();
}

bool CommunicationLine::is_server() const {
	if (_communication_line_system == nullptr) {
		return true;
	}

	return _communication_line_system->is_server();
}

Ref<MultiplayerPeer> CommunicationLine::get_multiplayer_peer() const {
	return _communication_line_system->get_multiplayer_peer();
}

TypedArray<Dictionary> CommunicationLine::get_connected_peers_list() {
	TypedArray<Dictionary> peers_list;

    for (int i = 0; i < _other_peers.size(); i++) {
        const CommunicationLinePeer &peer = _other_peers[i];
        Dictionary peer_dict;

        peer_dict["multiplayer_id"] = peer.get_multiplayer_id();
        peer_dict["peer_bits"] = peer.get_peer_bits();
        peer_dict["communication_state"] = peer.get_communication_state();

        peers_list.push_back(peer_dict);
    }

    return peers_list;
}

void CommunicationLine::reset_communication_line(){
	_my_peer_info.reset();
	_other_peers.clear();
	_send_buffer.clear();

	_next_call_id = 0;
	_deferred_incoming_packets.clear();
	_communication_calls_waiting_for_answer.clear();

	_received_data_amounts.clear();
	_last_received_fetched_time = 0;
	_sent_data_amounts.clear();
	_last_sent_fetched_time = 0;
}
