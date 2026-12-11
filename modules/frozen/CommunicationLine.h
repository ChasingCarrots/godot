#ifndef COMMUNICATIONLINE_H
#define COMMUNICATIONLINE_H

#include <core/os/os.h>
#include <scene/main/multiplayer_peer.h>
#include <functional>

class CommunicationLineSystem;
class CommunicationLinePeer;

enum class CommunicationLinePacketTypes {
    CreateSingleLine = 66,
    CreateMultipleLines = 77,
    UpdateLinePeerState = 88,
    UpdateLinePeerBits = 99,
	UpdateLinePeerStateAndBits = 111,
	CallRemoteFunction = 122,
	CallRemoteFunctionExpectAnswer = 123,
	AnswerToFunctionCall = 133,
	SendDataChunk = 144
};

class CommunicationLinePeer {
private:
    int _multiplayer_id = 0;
    uint8_t _peer_bits = 0;
    // can't use the actual enum here, because it has to be part
    // of the CommunicationLine class (so that it is correctly exposed to godot)
    int _communication_state = 0;

public:
    bool check_peer_bits(uint8_t set_bitmask, uint8_t unset_bitmask) const {
        return (_peer_bits & set_bitmask) == set_bitmask &&
            (_peer_bits & unset_bitmask) == 0;
    }
    bool set_peer_bits(uint8_t set_bitmask) {
    	uint8_t old_peer_bits = _peer_bits;
        _peer_bits |= set_bitmask;
    	return old_peer_bits != _peer_bits;
    }
    bool unset_peer_bits(uint8_t unset_bitmask) {
    	uint8_t old_peer_bits = _peer_bits;
        _peer_bits &= ~unset_bitmask;
    	return old_peer_bits != _peer_bits;
    }
	bool reset_peer_bits(uint8_t bits) {
    	if (_peer_bits == bits) { return false; }
	    _peer_bits = bits;
    	return true;
    }

    [[nodiscard]] int get_peer_bits() const { return _peer_bits; }
    [[nodiscard]] int get_multiplayer_id() const { return _multiplayer_id; }
    void set_multiplayer_id(int multiplayer_id) { _multiplayer_id = multiplayer_id; }
    [[nodiscard]] int get_communication_state() const { return _communication_state; }
    bool set_communication_state(int state) {
    	if (_communication_state == state) { return false; }
	    _communication_state = state;
    	return true;
    }

	void reset() {
		_multiplayer_id = -1;
		_peer_bits = 0;
		_communication_state = 0;
	};
};

class CommunicationCallWithAnswer : public RefCounted {
	GDCLASS(CommunicationCallWithAnswer, RefCounted)

protected:
	// Required entry point that the API calls to bind our class to Godot.
	static void _bind_methods();

public:
	struct CallPeerAnswer {
		int MultiplayerID = -1;
		Variant Answer;
		int TimeToAnswer;
	};

	int FunctionIndex = 0;
	uint8_t FunctionCallNumber = 0;
	int TicksAtSendTime = 0;
	Vector<CallPeerAnswer> PeerAnswers;

	// this callback is only for C++, so that we can connect lambdas
	std::function<void(CommunicationCallWithAnswer*)> AnswerReceivedCallback;

	int get_number_of_answers() const { return PeerAnswers.size(); }
	int get_peer_id(int index) const {
		ERR_FAIL_COND_V_MSG(PeerAnswers.size() <= index, -1, "Index out of bounds. Call get_number_of_answers() to get the number of answers.");
		return PeerAnswers[index].MultiplayerID;
	}
	Variant get_answer(int index) const {
		ERR_FAIL_COND_V_MSG(PeerAnswers.size() <= index, Variant(), "Index out of bounds. Call get_number_of_answers() to get the number of answers.");
		return PeerAnswers[index].Answer;
	}
	int get_time_to_answer(int index) const {
		ERR_FAIL_COND_V_MSG(PeerAnswers.size() <= index, -1, "Index out of bounds. Call get_number_of_answers() to get the number of answers.");
		return PeerAnswers[index].TimeToAnswer;
	}
};


class CommunicationLine : public RefCounted {
	GDCLASS(CommunicationLine, RefCounted)

public:
	enum CommunicationState {
		NotConnected,
		WaitingForConnection,
		ConnectedClosed,
		ConnectedOpen
	};

	enum ParamType {
		None,

		U8,
		U16,
		U32,
		U64,
		S8,
		S16,
		S32,
		S64,

		HalfFloat,
		Float,
		Double,

		Vector2Type,
		Vector3Type,
		QuaternionType,

		Bytes,
		StringType,
		VariantType
	};

	static uint64_t pack_quaternion_6(const Quaternion &p_q);
	static void encode_quaternion_6(const Quaternion &p_q, uint8_t *r_dst);
	static Quaternion decode_quaternion_6(const uint8_t *p_src);
	static void write_param_to_buffer(StreamPeerBuffer *p_buf, ParamType p_type, const Variant &p_val);
	static Variant read_param_from_buffer(StreamPeerBuffer *p_buf, ParamType p_type);

protected:
	// Required entry point that the API calls to bind our class to Godot.
	static void _bind_methods();

private:
	friend CommunicationLineSystem;
	CommunicationLineSystem *_communication_line_system = nullptr;
	StringName _string_id;
	uint16_t _int_id = 0;

	CommunicationLinePeer _my_peer_info;
	Vector<CommunicationLinePeer> _other_peers;
	StreamPeerBuffer _send_buffer;

	struct CommunicationFunction {
		StringName Name;
		Callable FunctionCallable;
		Vector<ParamType> Parameters;
		MultiplayerPeer::TransferMode Mode;
		ParamType ExpectedAnswer = ParamType::None;
	};
	Vector<CommunicationFunction> _communication_functions;
	struct DeferredIncomingPacket {
		CommunicationLinePacketTypes packet_type;
		int from_multiplayer_id;
		int position = 0;
		PackedByteArray data;
	};
	Vector<DeferredIncomingPacket> _deferred_incoming_packets;
	uint8_t _next_call_id = 0;
	Vector<Ref<CommunicationCallWithAnswer>> _communication_calls_waiting_for_answer;
	// Calls still waiting after this long are considered lost and resolved with a null
	// answer, so a missing answer can never leak its (8-bit) call id permanently.
	static constexpr uint64_t PENDING_CALL_TIMEOUT_MS = 5000;

	struct DataAmountWithTime {
		uint16_t Amount;
		uint16_t Time;
	};
	Vector<DataAmountWithTime> _received_data_amounts;
	uint64_t _last_received_fetched_time = 0;
	Vector<DataAmountWithTime> _sent_data_amounts;
	uint64_t _last_sent_fetched_time = 0;
	void push_received_amount(uint16_t amount) {
		uint64_t now = OS::get_singleton()->get_ticks_msec();
		if (now < _last_received_fetched_time + 2000) {
			// only fill the arrays if somebody is actually listening
			// (and pruning the arrays!)
			_received_data_amounts.append({ amount, static_cast<uint16_t>(now) });
		}
	}
	void push_sent_amount(uint16_t amount) {
		uint64_t now = OS::get_singleton()->get_ticks_msec();
		if (now < _last_sent_fetched_time + 2000) {
			// only fill the arrays if somebody is actually listening
			// (and pruning the arrays!)
			_sent_data_amounts.append({ amount, static_cast<uint16_t>(now) });
		}
	}
	uint32_t get_received_amount_and_prune(uint64_t from_time) {
		uint32_t total_amount_in_time = 0;
		constexpr int time_wrap_around = 1 << 16; // Time is stored as a uint16_t, so it wraps around at 65536 (not 65535).
		int from_time_casted = static_cast<uint16_t>(from_time);
		for (int i = _received_data_amounts.size() - 1; i >= 0; i--) {
			int check_time = _received_data_amounts[i].Time;
			if (abs(from_time_casted - check_time) > time_wrap_around / 2) {
				// one did wrap around, the other one didn't, so either subtract or
				// add the wrap around number
				if (check_time > from_time_casted) {
					check_time -= time_wrap_around;
				} else {
					check_time += time_wrap_around;
				}
			}
			if (check_time >= from_time_casted) {
				total_amount_in_time += _received_data_amounts[i].Amount;
			} else {
				// we don't really care about the order, so we remove at the back
				_received_data_amounts.set(i, _received_data_amounts[_received_data_amounts.size() - 1]);
				_received_data_amounts.remove_at(_received_data_amounts.size() - 1);
			}
		}
		_last_received_fetched_time = OS::get_singleton()->get_ticks_msec();
		return total_amount_in_time;
	}
	uint32_t get_sent_amount_and_prune(uint64_t from_time) {
		uint32_t total_amount_in_time = 0;
		constexpr int time_wrap_around = 1 << 16; // Time is stored as a uint16_t, so it wraps around at 65536 (not 65535).
		int from_time_casted = static_cast<uint16_t>(from_time);
		for (int i = _sent_data_amounts.size() - 1; i >= 0; i--) {
			int check_time = _sent_data_amounts[i].Time;
			if (abs(from_time_casted - check_time) > time_wrap_around / 2) {
				// one did wrap around, the other one didn't, so either subtract or
				// add the wrap around number
				if (check_time > from_time_casted) {
					check_time -= time_wrap_around;
				} else {
					check_time += time_wrap_around;
				}
			}
			if (check_time >= from_time_casted) {
				total_amount_in_time += _sent_data_amounts[i].Amount;
			} else {
				// we don't really care about the order, so we remove at the back
				_sent_data_amounts.set(i, _sent_data_amounts[_sent_data_amounts.size() - 1]);
				_sent_data_amounts.remove_at(_sent_data_amounts.size() - 1);
			}
		}
		_last_sent_fetched_time = OS::get_singleton()->get_ticks_msec();
		return total_amount_in_time;
	}

	void create_unconnected_peers(const Vector<int> &peers);
	void new_peer_connected(int peer_id);
	void peer_disconnected(int peer_id);
	void update_own_communication_state(CommunicationState state);
	void on_packet_received(CommunicationLinePacketTypes packet_type, int from_multiplayer_id, Ref<StreamPeerBuffer> &packet);

	void fill_send_buffer_with_value(ParamType value_type, const Variant &value);
	int fill_send_buffer_with_function_parameters(const StringName &function_name, const Array &parameters);
	void send_answer_to_function_call(int to_peer_id, uint8_t call_id, int function_index, const Variant &answer);
	// Slot for GDScriptFunctionState::completed, which supplies the answer as the first argument
	// and gets the routing information bound. See on_packet_received.
	void send_answer_to_function_call_deferred(const Variant &answer, int to_peer_id, int call_id, int function_index);
	int get_server_id() const;
	TypedArray<Dictionary> get_connected_peers_list();

public:
	void finish_initialization_and_open_line();
	// Resolve and drop any calls that have been waiting for an answer longer than
	// PENDING_CALL_TIMEOUT_MS. Driven once per frame by CommunicationLineSystem.
	void process_pending_calls(uint64_t now);

	void add_function_definition(const StringName &function_name, Callable callable, Array parameter_types, ParamType expected_answer, MultiplayerPeer::TransferMode mode);
	void call_function_on_peers(const StringName &function_name, Array parameters, uint8_t only_on_peers_with_bits_set = 0, uint8_t only_on_peers_with_bits_unset = 0);
	void call_function_on_peer(const StringName &function_name, Array parameters, int peer_id);

	Ref<CommunicationCallWithAnswer> call_function_on_peers_expect_answer(
			const StringName &function_name, Array parameters,
			uint8_t only_on_peers_with_bits_set = 0, uint8_t only_on_peers_with_bits_unset = 0);
	Ref<CommunicationCallWithAnswer> call_function_on_peer_expect_answer(
			const StringName &function_name, Array parameters, int peer_id);

	StringName get_string_id() const {
		return _string_id;
	}
	uint16_t get_int_id() const {
		return _int_id;
	}
	CommunicationState get_local_peer_state() const {
		return static_cast<CommunicationState>(_my_peer_info.get_communication_state());
	}
	CommunicationState get_peer_state(int peer_id) const;

	bool check_local_peer_bits(uint8_t set_bitmask, uint8_t unset_bitmask) const {
		return (_my_peer_info.get_peer_bits() & set_bitmask) == set_bitmask &&
				(_my_peer_info.get_peer_bits() & unset_bitmask) == 0;
	}
	uint8_t get_local_peer_bits() const { return _my_peer_info.get_peer_bits(); }
	uint8_t get_peer_bits(int peer_id) const;

	void set_local_peer_bits(uint8_t bit);
	void unset_local_peer_bits(uint8_t bit);

	int get_num_bytes_received_last_second() {
		return get_received_amount_and_prune(OS::get_singleton()->get_ticks_msec() - 4000) / 4;
	}

	int get_num_bytes_sent_last_second() {
		return get_sent_amount_and_prune(OS::get_singleton()->get_ticks_msec() - 4000) / 4;
	}

	CommunicationLineSystem* get_communication_line_system() const {
		return _communication_line_system;
	}

	Ref<MultiplayerPeer> get_multiplayer_peer() const;
	int get_local_multiplayer_id() const;
	bool is_server() const;
	void reset_communication_line();
};

VARIANT_ENUM_CAST(CommunicationLine::CommunicationState);
VARIANT_ENUM_CAST(CommunicationLine::ParamType);

#endif //COMMUNICATIONLINE_H
