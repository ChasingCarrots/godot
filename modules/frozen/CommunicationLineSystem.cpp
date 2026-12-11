#include "CommunicationLineSystem.h"

#include "CommunicationLine.h"
#include "CompositeReplicationSystem.h"

#include "core/object/callable_mp.h"
#include "core/object/class_db.h"
#include "core/profiling/profiling.h"

constexpr uint64_t PING_INTERVAL_MS = 1000; // how often we ping each connected peer
constexpr uint64_t PEER_TIMEOUT_DEFAULT_MS = 60000; // no packet for this long -> peer is considered gone
constexpr uint64_t CLOSE_GRACE_MS = 300; // time we keep polling after close_connection() so the disconnect packet flushes

CommunicationLineSystem* CommunicationLineSystem::_global_coms = nullptr;

void CommunicationLineSystem::set_global_communication_line_system(CommunicationLineSystem *system) {
	_global_coms = system;
	CompositeReplicationSystem::set_singleton(system ? system->_replicator : nullptr);
}

CommunicationLineSystem::CommunicationLineSystem() {
	_receive_buffer.instantiate();
	_send_buffer.instantiate();
	_thread_receive_buffer.instantiate();
	_thread_send_buffer.instantiate();
	_chunk_sender.instantiate();
	_chunk_receiver.instantiate();
	_chunk_receiver->initialize(this);
	_chunk_sender->initialize(this);
	_replicator = memnew(CompositeReplicationSystem);
	_replicator->initialize(this);
	_peer_timeout_ms = PEER_TIMEOUT_DEFAULT_MS;
}

CommunicationLineSystem::~CommunicationLineSystem() {
	_stop_poll_thread();
	if (_global_coms == this) {
		_global_coms = nullptr;
		CompositeReplicationSystem::set_singleton(nullptr);
	}
	if (_replicator != nullptr) {
		memdelete(_replicator);
		_replicator = nullptr;
	}
}

void CommunicationLineSystem::_bind_methods() {
	ClassDB::bind_static_method("CommunicationLineSystem", D_METHOD("set_global_communication_line_system", "system"),
		&CommunicationLineSystem::set_global_communication_line_system);
	ClassDB::bind_static_method("CommunicationLineSystem", D_METHOD("get_global_communication_line_system"),
		&CommunicationLineSystem::get_global_communication_line_system);

	ClassDB::bind_method(D_METHOD("grab_communication_line", "string_id"), &CommunicationLineSystem::grab_communication_line);
	ClassDB::bind_method(D_METHOD("remove_communication_line", "communication_line"), &CommunicationLineSystem::remove_communication_line);
	ClassDB::bind_method(D_METHOD("remove_all_communication_lines"), &CommunicationLineSystem::remove_all_communication_lines);
	ClassDB::bind_method(D_METHOD("get_number_of_communication_lines"), &CommunicationLineSystem::get_number_of_communication_lines);
	ClassDB::bind_method(D_METHOD("get_communication_line", "index"), &CommunicationLineSystem::get_communication_line);
	ClassDB::bind_method(D_METHOD("set_multiplayer_peer", "peer"), &CommunicationLineSystem::set_multiplayer_peer);
	ClassDB::bind_method(D_METHOD("get_multiplayer_peer"), &CommunicationLineSystem::get_multiplayer_peer);
	ClassDB::bind_method(D_METHOD("get_remote_sender_id"), &CommunicationLineSystem::get_remote_sender_id);
	ClassDB::bind_method(D_METHOD("get_connected_peer_ids"), &CommunicationLineSystem::get_connected_peer_ids);
	ClassDB::bind_method(D_METHOD("get_peer_ping", "peer_id"), &CommunicationLineSystem::get_peer_ping);
	ClassDB::bind_method(D_METHOD("get_peer_jitter", "peer_id"), &CommunicationLineSystem::get_peer_jitter);
	ClassDB::bind_method(D_METHOD("get_peer_packet_loss", "peer_id"), &CommunicationLineSystem::get_peer_packet_loss);
	ClassDB::bind_method(D_METHOD("get_peer_clock_offset", "peer_id"), &CommunicationLineSystem::get_peer_clock_offset);
	ClassDB::bind_method(D_METHOD("close_connection"), &CommunicationLineSystem::close_connection);
	ClassDB::bind_method(D_METHOD("disconnect_peer", "peer_id"), &CommunicationLineSystem::disconnect_peer);
	ClassDB::bind_method(D_METHOD("lock_multiplayer_peer"), &CommunicationLineSystem::lock_multiplayer_peer);
	ClassDB::bind_method(D_METHOD("unlock_multiplayer_peer"), &CommunicationLineSystem::unlock_multiplayer_peer);
	ClassDB::bind_method(D_METHOD("get_local_multiplayer_id"), &CommunicationLineSystem::get_local_multiplayer_id);
	ClassDB::bind_method(D_METHOD("set_server_id", "id"), &CommunicationLineSystem::set_server_id);
	ClassDB::bind_method(D_METHOD("get_server_id"), &CommunicationLineSystem::get_server_id);
	ClassDB::bind_method(D_METHOD("is_server"), &CommunicationLineSystem::is_server);
	ClassDB::bind_method(D_METHOD("clear_multiplayer_peer"), &CommunicationLineSystem::clear_multiplayer_peer);
	ClassDB::bind_method(D_METHOD("initialize_server"), &CommunicationLineSystem::initialize_server);
	ClassDB::bind_method(D_METHOD("get_peer_info", "peer_id"), &CommunicationLineSystem::get_peer_info);
	ClassDB::bind_method(D_METHOD("get_peers_info"), &CommunicationLineSystem::get_peers_info);
	ClassDB::bind_method(D_METHOD("set_peer_timeout_ms", "timeout_ms"), &CommunicationLineSystem::set_peer_timeout_ms);
	ClassDB::bind_method(D_METHOD("get_peer_timeout_ms"), &CommunicationLineSystem::get_peer_timeout_ms);
	ClassDB::bind_method(D_METHOD("set_network_conditions", "latency_ms", "jitter_ms", "packet_loss"), &CommunicationLineSystem::set_network_conditions);
	ClassDB::bind_method(D_METHOD("set_network_blackout", "enabled"), &CommunicationLineSystem::set_network_blackout);
	ClassDB::bind_method(D_METHOD("set_peer_network_blackout", "peer_id", "enabled"), &CommunicationLineSystem::set_peer_network_blackout);
	ClassDB::bind_method(D_METHOD("clear_network_conditions"), &CommunicationLineSystem::clear_network_conditions);
	ClassDB::bind_method(D_METHOD("get_network_conditions"), &CommunicationLineSystem::get_network_conditions);

	ADD_SIGNAL(MethodInfo("peer_connected", PropertyInfo(Variant::INT, "id")));
	ADD_SIGNAL(MethodInfo("peer_disconnected", PropertyInfo(Variant::INT, "id")));
	ADD_SIGNAL(MethodInfo("peer_timed_out", PropertyInfo(Variant::INT, "id")));
	ADD_SIGNAL(MethodInfo("connected_to_server"));
	ADD_SIGNAL(MethodInfo("connection_failed"));
	ADD_SIGNAL(MethodInfo("server_disconnected"));
	ADD_SIGNAL(MethodInfo("connection_closed"));
}

void CommunicationLineSystem::_notification(int p_notification) {
	switch(p_notification) {
		case NOTIFICATION_ENTER_TREE:

		break;
		case NOTIFICATION_PROCESS:
			if (!Engine::get_singleton()->is_editor_hint()) {
				_process(get_process_delta_time());
			}
		break;
		case NOTIFICATION_READY:
			_ready();
		break;
		case NOTIFICATION_EXIT_TREE:
			_stop_poll_thread();
			if (_multiplayer_peer.is_valid()) {
				_multiplayer_peer->disconnect("peer_connected", callable_mp(this, &CommunicationLineSystem::_on_peer_connected_trampoline));
				_multiplayer_peer->disconnect("peer_disconnected", callable_mp(this, &CommunicationLineSystem::_on_peer_disconnected_trampoline));
			}
		break;
	}
}

void CommunicationLineSystem::_ready() {
	set_process(true);
	set_process_mode(PROCESS_MODE_ALWAYS);
}

void CommunicationLineSystem::_process(double p_time) {
	GodotProfileFunction();
	if (_multiplayer_peer.is_valid()) {
		// update_status() tears down (and clears the queues) if the poll thread saw
		// a disconnect, so the drain below only runs on a healthy peer.
		update_status();
		_drain_network_events();
	}

	if (_chunk_sender.is_valid()) {
		_chunk_sender->process();
	}

	if (_chunk_receiver.is_valid()) {
		_chunk_receiver->process();
	}

	if (_replicator != nullptr) {
		_replicator->process(p_time);
	}

	// Resolve any calls whose answer never arrived, so a lost answer can't leak its call id.
	{
		GodotProfileZone("process_pending_calls");
		uint64_t process_now = OS::get_singleton()->get_ticks_msec();
		for (const Ref<CommunicationLine> &communication_line : _communication_lines) {
			if (communication_line.is_valid()) {
				communication_line->process_pending_calls(process_now);
			}
		}
	}

	// Draining events may have torn down the peer, so re-check before doing connection tracking.
	if (_multiplayer_peer.is_valid() && last_connection_status == MultiplayerPeer::CONNECTION_CONNECTED) {
		if (_closing) {
			// We are gracefully leaving: the poll thread keeps the peer serviced so
			// the disconnect packet flushes, then we tear down once the grace period
			// elapsed - or earlier if every peer already acknowledged by dropping us.
			bool peers_empty;
			{
				MutexLock lock(_connected_peers_mutex);
				peers_empty = _connected_peers.is_empty();
			}
			uint64_t now = OS::get_singleton()->get_ticks_msec();
			if (peers_empty || now - _close_requested_time > CLOSE_GRACE_MS) {
				{
					// Only lock around close(): clear_multiplayer_peer() joins the
					// poll thread, which would deadlock if we still held the mutex.
					MutexLock lock(_peer_mutex);
					_multiplayer_peer->close();
					_cached_status.store(_multiplayer_peer->get_connection_status());
				}
				clear_multiplayer_peer();
				_closing = false;
				emit_signal(SNAME("connection_closed"));
			}
		} else {
			// Pings are sent from the poll thread; timeout detection stays here
			// because it emits script-visible signals.
			check_peer_timeouts();
		}
	}
	else if (_closing) {
		// make sure that the connection_closed signal is emmitted
		// when someone is waiting for it.
		uint64_t now = OS::get_singleton()->get_ticks_msec();
		if ( now - _close_requested_time > CLOSE_GRACE_MS) {
			_closing = false;
			emit_signal(SNAME("connection_closed"));
		}
	}
}

void CommunicationLineSystem::set_multiplayer_peer(const Ref<MultiplayerPeer> &p_peer) {
	if (p_peer == _multiplayer_peer) {
		return; // Nothing to do
	}

	ERR_FAIL_COND_MSG(p_peer.is_valid() && p_peer->get_connection_status() == MultiplayerPeer::CONNECTION_DISCONNECTED,
			"Supplied MultiplayerPeer must be connecting or connected.");

	if (_multiplayer_peer.is_valid()) {
		// clear_multiplayer_peer() stops the poll thread and disconnects the old
		// peer's signals for us.
		clear_multiplayer_peer();
	}

	// No poll thread is running here, so the peer can be accessed directly.
	_multiplayer_peer = p_peer;

	int peer_id = 0;
	if(p_peer.is_valid()) {
		peer_id = p_peer->get_unique_id();
	}
	_cached_unique_id = peer_id;
	_cached_status.store(p_peer.is_valid() ? p_peer->get_connection_status() : MultiplayerPeer::CONNECTION_DISCONNECTED);

	//Our communication lines need the new peer id
	for (auto cl : _communication_lines){
		cl->_my_peer_info.set_multiplayer_id(peer_id);
	}

	if (_multiplayer_peer.is_valid()) {
		_multiplayer_peer->connect("peer_connected", callable_mp(this, &CommunicationLineSystem::_on_peer_connected_trampoline));
		_multiplayer_peer->connect("peer_disconnected", callable_mp(this, &CommunicationLineSystem::_on_peer_disconnected_trampoline));
	}
	update_status();

	if (_multiplayer_peer.is_valid()) {
		_start_poll_thread();
	}
}

void CommunicationLineSystem::on_new_peer_connected(int multiplayer_id) {
	PeerConnection peer_connection;
	peer_connection.last_packet_time = OS::get_singleton()->get_ticks_msec();
	{
		MutexLock lock(_connected_peers_mutex);
		_connected_peers.insert(multiplayer_id, peer_connection);
	}

	if (!_communication_lines.is_empty() && is_server()) {
		// we send the new peer all the current communication lines, so they are up to speed!
		_send_buffer->clear();
		_send_buffer->put_u8(static_cast<uint8_t>(CommunicationLinePacketTypes::CreateMultipleLines));
		DEV_ASSERT(_communication_lines.size() <= UINT16_MAX);
		_send_buffer->put_u16(static_cast<uint16_t>(_communication_lines.size()));
		for (const auto &line : _communication_lines) {
			_send_buffer->put_string(line->_string_id);
			_send_buffer->put_u16(line->_int_id);
		}
		send_packet_to_peer(_send_buffer->get_data_array(), multiplayer_id, MultiplayerPeer::TRANSFER_MODE_RELIABLE);
	}

	// now we update all our lines with the new peer, which will
	// also update the new peer of our state of the line.
	for (auto &line : _communication_lines) {
		line->new_peer_connected(multiplayer_id);
	}

	if (_replicator != nullptr) {
		_replicator->on_peer_connected(multiplayer_id);
	}

	emit_signal(SNAME("peer_connected"), multiplayer_id);
}

void CommunicationLineSystem::on_peer_disconnected(int multiplayer_id) {
	{
		MutexLock lock(_connected_peers_mutex);
		_connected_peers.erase(multiplayer_id);
	}
	_net_sim.forget_peer(multiplayer_id);
	if (_chunk_sender.is_valid()) {
		_chunk_sender->forget_peer(multiplayer_id);
	}
	if (_chunk_receiver.is_valid()) {
		_chunk_receiver->forget_peer(multiplayer_id);
	}

	for (auto &line : _communication_lines) {
		line->peer_disconnected(multiplayer_id);
	}

	if (_replicator != nullptr) {
		_replicator->on_peer_disconnected(multiplayer_id);
	}

	if (multiplayer_id == _server_id){
		emit_signal(SNAME("server_disconnected"));
	} else {
		emit_signal(SNAME("peer_disconnected"), multiplayer_id);
	}
}

void CommunicationLineSystem::_set_line_int_id(const Ref<CommunicationLine> &p_line, uint16_t p_new_id) {
	if (p_line->_int_id != 0) {
		if (HashMap<uint16_t, Ref<CommunicationLine>>::Iterator it = _lines_by_id.find(p_line->_int_id); it && it->value == p_line) {
			_lines_by_id.erase(p_line->_int_id);
		}
	}
	p_line->_int_id = p_new_id;
	if (p_new_id != 0) {
		_lines_by_id.insert(p_new_id, p_line);
	}
}

void CommunicationLineSystem::on_packet_received(int from_multiplayer_id, const PackedByteArray &packet) {
	GodotProfileFunction();
	if (packet.is_empty()) {
		return;
	}
	_receive_buffer->clear();
	_receive_buffer->set_data_array(packet);
	const uint8_t packet_type_byte = _receive_buffer->get_u8();
	if (packet_type_byte >= static_cast<uint8_t>(CompositeReplicationSystem::PACKET_TYPE_MIN)) {
		if (_replicator != nullptr) {
			_replicator->on_packet_received(from_multiplayer_id, packet_type_byte, _receive_buffer);
		}
		return;
	}
	CommunicationLinePacketTypes packet_type = static_cast<CommunicationLinePacketTypes>(packet_type_byte);
	switch (packet_type) {
		case CommunicationLinePacketTypes::CreateSingleLine: {
			StringName string_id = _receive_buffer->get_string();
			uint16_t int_id = _receive_buffer->get_u16();
			if (is_server()) {
				if (_lines_by_name.has(string_id)) {
					return;
				}
				grab_communication_line(string_id);
			}
			else {
				if (HashMap<StringName, Ref<CommunicationLine>>::Iterator it = _lines_by_name.find(string_id)) {
					Ref<CommunicationLine> &line = it->value;
					_set_line_int_id(line, int_id);
					if (line->_my_peer_info.get_communication_state() == CommunicationLine::NotConnected) {
						line->update_own_communication_state(CommunicationLine::ConnectedClosed);
					} else {
						line->update_own_communication_state(CommunicationLine::ConnectedOpen);
					}
					return;
				}
				Vector<int> peer_ids = get_connected_peer_ids();
				Ref<CommunicationLine> new_communication_line;
				new_communication_line.instantiate();
				new_communication_line->_communication_line_system = this;
				new_communication_line->_my_peer_info.set_multiplayer_id(get_local_multiplayer_id());
				new_communication_line->_string_id = string_id;
				new_communication_line->create_unconnected_peers(peer_ids);
				_communication_lines.append(new_communication_line);
				_lines_by_name.insert(string_id, new_communication_line);
				_set_line_int_id(new_communication_line, int_id);
				new_communication_line->update_own_communication_state(CommunicationLine::ConnectedClosed);
			}
		}
		break;
		case CommunicationLinePacketTypes::CreateMultipleLines: {
			uint16_t number_of_lines = _receive_buffer->get_u16();
			Vector<int> peer_ids = get_connected_peer_ids();
			for (uint16_t i = 0; i < number_of_lines; i++) {
				StringName string_id = _receive_buffer->get_string();
				uint16_t int_id = _receive_buffer->get_u16();
				if (HashMap<StringName, Ref<CommunicationLine>>::Iterator it = _lines_by_name.find(string_id)) {
					Ref<CommunicationLine> &line = it->value;
					_set_line_int_id(line, int_id);
					if (line->_my_peer_info.get_communication_state() == CommunicationLine::NotConnected) {
						line->update_own_communication_state(CommunicationLine::ConnectedClosed);
					} else {
						line->update_own_communication_state(CommunicationLine::ConnectedOpen);
					}
				} else {
					Ref<CommunicationLine> new_communication_line;
					new_communication_line.instantiate();
					new_communication_line->_communication_line_system = this;
					new_communication_line->_my_peer_info.set_multiplayer_id(get_local_multiplayer_id());
					new_communication_line->_string_id = string_id;
					new_communication_line->create_unconnected_peers(peer_ids);
					_communication_lines.append(new_communication_line);
					_lines_by_name.insert(string_id, new_communication_line);
					_set_line_int_id(new_communication_line, int_id);
					new_communication_line->update_own_communication_state(CommunicationLine::ConnectedClosed);
				}
			}
		}
		break;
		case CommunicationLinePacketTypes::SendDataChunk: {
			_chunk_receiver->receive_chunk_data(from_multiplayer_id, _receive_buffer);
			break;
		}
		default: {
			uint16_t line_id = _receive_buffer->get_u16();
			if (HashMap<uint16_t, Ref<CommunicationLine>>::Iterator it = _lines_by_id.find(line_id)) {
				it->value->on_packet_received(packet_type, from_multiplayer_id, _receive_buffer);
			}
		}
		break;
	}
}

void CommunicationLineSystem::send_packet_to_peer(const PackedByteArray &bytes, const int to_peer_id, const MultiplayerPeer::TransferMode mode) const {
	send_to_peer(to_peer_id, bytes, mode);
}

void CommunicationLineSystem::send_packet_to_server(const PackedByteArray &bytes, const MultiplayerPeer::TransferMode mode) const {
	if (is_server()) {
		print_error("send_packet_to_server: we ARE the server! Handle this case directly...");
		return;
	}
	send_to_peer(_server_id, bytes, mode);
}

void CommunicationLineSystem::send_packet_to_peer_on_channel(const PackedByteArray &bytes, const int to_peer_id, const MultiplayerPeer::TransferMode mode, const int channel) const {
	send_to_peer_on_channel(to_peer_id, bytes, mode, channel);
}

int CommunicationLineSystem::get_max_packet_size() const {
	MutexLock lock(_peer_mutex);
	if (_multiplayer_peer.is_null()) {
		return 1164;
	}
	return _multiplayer_peer->get_max_packet_size();
}

Ref<CommunicationLine> CommunicationLineSystem::grab_communication_line(const StringName &string_id) {
	GodotProfileFunction();
	if (HashMap<StringName, Ref<CommunicationLine>>::Iterator it = _lines_by_name.find(string_id)) {
		return it->value;
	}
	// we don't have this line, so we'll just create it.
	Ref<CommunicationLine> new_communication_line;
	new_communication_line.instantiate();
	new_communication_line->_communication_line_system = this;
	new_communication_line->_string_id = string_id;
	_communication_lines.append(new_communication_line);
	_lines_by_name.insert(string_id, new_communication_line);

	//If we have no MultiplayerPeer we are currently offline and can directly return the communication line
	if (_multiplayer_peer == nullptr) {
		return new_communication_line;
	}

	new_communication_line->_my_peer_info.set_multiplayer_id(get_local_multiplayer_id());

	if (is_server()) {
		Vector<int> peer_ids = get_connected_peer_ids();
		new_communication_line->create_unconnected_peers(peer_ids);
		_set_line_int_id(new_communication_line, static_cast<uint16_t>(_next_line_id++));
		// and send the creation info to everybody else
		_send_buffer->clear();
		_send_buffer->put_u8(static_cast<uint8_t>(CommunicationLinePacketTypes::CreateSingleLine));
		_send_buffer->put_string(string_id);
		_send_buffer->put_u16(new_communication_line->_int_id);
		for (int to_id : peer_ids) {
			if (to_id == get_server_id()) {
				continue;
			}
			send_packet_to_peer(_send_buffer->get_data_array(), to_id, MultiplayerPeer::TRANSFER_MODE_RELIABLE);
		}
	} else {
		// we are just a client, so we request the creation (and the int id) from the server:
		_send_buffer->clear();
		_send_buffer->put_u8(static_cast<uint8_t>(CommunicationLinePacketTypes::CreateSingleLine));
		_send_buffer->put_string(string_id);
		// the int id is 0 until the server created one for us
		_send_buffer->put_u16(0);
		send_packet_to_server(_send_buffer->get_data_array(), MultiplayerPeer::TRANSFER_MODE_RELIABLE);
	}

	return new_communication_line;
}

void CommunicationLineSystem::set_server_id(const int id) {
	GodotProfileFunction();
	_server_id = id;

	print_line("[", get_local_multiplayer_id(), "] Server ID set to: ", id);
	if (id != get_local_multiplayer_id()) {
		GodotProfileZone("connected_to_server_signal");
		emit_signal(SNAME("connected_to_server"));
	}
}

void CommunicationLineSystem::initialize_server() {
	GodotProfileFunction();
	set_server_id(get_local_multiplayer_id());

	_next_line_id = 1;
	_lines_by_id.clear();

	for (auto cl : _communication_lines) {
		cl->update_own_communication_state(CommunicationLine::CommunicationState::ConnectedOpen);
		cl->_int_id = 0;
		_set_line_int_id(cl, static_cast<uint16_t>(_next_line_id++));
	}
}

void CommunicationLineSystem::remove_all_communication_lines() {
	_communication_lines.clear();
	_lines_by_id.clear();
	_lines_by_name.clear();
}

void CommunicationLineSystem::remove_communication_line(const Ref<CommunicationLine> removed_cl) {
	if (removed_cl.is_null()) {
		return;
	}
	if (removed_cl->_int_id != 0) {
		if (HashMap<uint16_t, Ref<CommunicationLine>>::Iterator it = _lines_by_id.find(removed_cl->_int_id); it && it->value == removed_cl) {
			_lines_by_id.erase(removed_cl->_int_id);
		}
	}
	if (HashMap<StringName, Ref<CommunicationLine>>::Iterator it = _lines_by_name.find(removed_cl->_string_id); it && it->value == removed_cl) {
		_lines_by_name.erase(removed_cl->_string_id);
	}
	_communication_lines.erase(removed_cl);
}

void CommunicationLineSystem::_poll_thread_func(void *p_self) {
	Thread::set_name("CommunicationLineSystem");
	CommunicationLineSystem *self = static_cast<CommunicationLineSystem *>(p_self);
	while (!self->_poll_thread_exit.load(std::memory_order_relaxed)) {
		self->_poll_iteration();
		// ~1ms granularity is far below network jitter; no need to spin.
		OS::get_singleton()->delay_usec(1000);
	}
}

void CommunicationLineSystem::_poll_iteration() {
	GodotProfileFunction();
	MutexLock lock(_peer_mutex);
	if (_multiplayer_peer.is_null()) {
		return;
	}

	MultiplayerPeer::ConnectionStatus status = _multiplayer_peer->get_connection_status();
	_cached_status.store(status);
	if (status == MultiplayerPeer::CONNECTION_DISCONNECTED) {
		return;
	}

	// ENet emits peer_connected/peer_disconnected from inside poll(), i.e. on
	// this thread; the trampolines turn them into queued events.
	_multiplayer_peer->poll();

	status = _multiplayer_peer->get_connection_status();
	_cached_status.store(status);
	if (status != MultiplayerPeer::CONNECTION_CONNECTED) {
		// We might be still connecting, or polling might have resulted in a disconnection.
		return;
	}

	while (_multiplayer_peer->get_available_packet_count() > 0) {
		int sender = _multiplayer_peer->get_packet_peer();
		int channel = _multiplayer_peer->get_packet_channel();

		const uint8_t *packet;
		int len;
		Error err = _multiplayer_peer->get_packet(&packet, len);
		if (err != OK) {
			ERR_PRINT(vformat("Error getting packet! %d", err));
			break;
		}

		// A blacked-out peer must look completely silent, so this has to happen
		// before the packet counts as a sign of life.
		if (_net_sim.is_active() && !_net_sim.admit_incoming(sender)) {
			continue;
		}

		_dispatch_received_packet(sender, channel, packet, len);
	}

	if (_net_sim.is_active()) {
		_flush_net_sim();
	}

	// Ping cadence runs here so RTT/jitter/loss stats stay live - and remote peers
	// don't sample phantom loss - while the main thread stalls.
	if (!_closing.load()) {
		uint64_t now = OS::get_singleton()->get_ticks_msec();
		if (now - _last_ping_send_time_ms >= PING_INTERVAL_MS) {
			_last_ping_send_time_ms = now;
			send_pings();
		}
	}
}

void CommunicationLineSystem::_dispatch_received_packet(const int from, const int channel, const uint8_t *packet, const int len) {
	// Any packet from a known peer is a sign of life for timeout detection.
	// Done here so peers don't look stale when the main thread stalls.
	{
		MutexLock peers_lock(_connected_peers_mutex);
		if (HashMap<int, PeerConnection>::Iterator it = _connected_peers.find(from)) {
			it->value.last_packet_time = OS::get_singleton()->get_ticks_msec();
		}
	}

	// Ping and control packets are latency-sensitive and independent of game
	// state, so they are handled right here on the poll thread.
	if (channel == CHANNEL_PING) {
		handle_ping_packet(from, packet, len);
		return;
	}
	if (channel == CHANNEL_CONTROL && _handle_control_packet_threaded(from, packet, len)) {
		return;
	}

	NetworkEvent event;
	event.type = NetworkEvent::Type::Packet;
	event.peer_id = from;
	event.channel = channel;
	event.data.resize(len);
	memcpy(event.data.ptrw(), packet, len);
	_push_network_event(std::move(event));
}

// The net sim holds outgoing packets back; this releases the ones whose simulated
// latency has elapsed. Poll thread only, with _peer_mutex already held.
void CommunicationLineSystem::_flush_net_sim() {
	_net_sim_release_scratch.clear();
	_net_sim.take_due_outgoing(OS::get_singleton()->get_ticks_msec(), _net_sim_release_scratch);
	for (const NetworkConditionSimulator::Packet &packet : _net_sim_release_scratch) {
		{
			// A peer that left while its packets were held back must not be resurrected.
			MutexLock peers_lock(_connected_peers_mutex);
			if (!_connected_peers.has(packet.peer_id)) {
				continue;
			}
		}
		_multiplayer_peer->set_transfer_channel(packet.channel);
		_multiplayer_peer->set_transfer_mode(packet.mode);
		_multiplayer_peer->set_target_peer(packet.peer_id);
		_multiplayer_peer->put_packet(packet.data.ptr(), packet.data.size());
	}
	_net_sim_release_scratch.clear();
}

void CommunicationLineSystem::_start_poll_thread() {
	if (_poll_thread.is_started()) {
		return;
	}
	_last_ping_send_time_ms = OS::get_singleton()->get_ticks_msec(); // first ping after one full interval
	_poll_thread_exit.store(false);
	Thread::Settings settings;
	settings.priority = Thread::Priority::PRIORITY_HIGH;
	_poll_thread.start(_poll_thread_func, this, settings);
}

void CommunicationLineSystem::_stop_poll_thread() {
	if (!_poll_thread.is_started()) {
		return;
	}
	// Callers must not hold _peer_mutex here: the thread needs it to finish.
	_poll_thread_exit.store(true);
	_poll_thread.wait_to_finish();
}

void CommunicationLineSystem::_push_network_event(NetworkEvent &&p_event) {
	MutexLock lock(_event_queue_mutex);
	_event_queue.push_back(std::move(p_event));
}

void CommunicationLineSystem::_on_peer_connected_trampoline(int multiplayer_id) {
	// Runs on whichever thread the peer emits from; only touch the event queue.
	NetworkEvent event;
	event.type = NetworkEvent::Type::PeerConnected;
	event.peer_id = multiplayer_id;
	_push_network_event(std::move(event));
}

void CommunicationLineSystem::_on_peer_disconnected_trampoline(int multiplayer_id) {
	NetworkEvent event;
	event.type = NetworkEvent::Type::PeerDisconnected;
	event.peer_id = multiplayer_id;
	_push_network_event(std::move(event));
}

void CommunicationLineSystem::_drain_network_events() {
	GodotProfileFunction();
	if (_multiplayer_peer.is_null()) {
		return;
	}

	uint64_t time = OS::get_singleton()->get_ticks_msec();
	while (true) {
		if (_pending_index >= _pending_events.size()) {
			_pending_events.clear();
			_pending_index = 0;
			MutexLock lock(_event_queue_mutex);
			if (_event_queue.is_empty()) {
				break;
			}
			_pending_events = std::move(_event_queue); // move-assign resets _event_queue
		}

		// Move the event out: handlers can tear down the peer, which clears
		// _pending_events underneath us.
		NetworkEvent event = std::move(_pending_events[_pending_index]);
		_pending_index++;

		switch (event.type) {
			case NetworkEvent::Type::PeerConnected:
				on_new_peer_connected(event.peer_id);
				break;
			case NetworkEvent::Type::PeerDisconnected:
				on_peer_disconnected(event.peer_id);
				break;
			case NetworkEvent::Type::Packet: {
				if (last_connection_status != MultiplayerPeer::CONNECTION_CONNECTED) {
					break; // Packets are only processed while connected, as before.
				}
				_remote_sender_id = event.peer_id;

				// Ping packets never reach this queue (handled on the poll thread);
				// control packets land here only when the thread deferred them.
				if (event.channel == CHANNEL_CONTROL) {
					handle_control_packet(event.peer_id, event.data.ptr(), event.data.size());
				} else {
					on_packet_received(event.peer_id, event.data);
				}

				_remote_sender_id = 0;
			} break;
		}

		update_status();
		if (_multiplayer_peer.is_null()) {
			// Processing the event tore the peer down; the queues are already cleared.
			return;
		}

		uint64_t now = OS::get_singleton()->get_ticks_msec();
		if (now - time > 100) {
			print_line("CommunicationLineSystem is taking long to process incoming packets! Continuing next frame.");
			break;
		}
	}
}

void CommunicationLineSystem::clear_multiplayer_peer() {
	// Stop the poll thread first; afterwards the peer is ours alone.
	// (Callers must not hold _peer_mutex, the thread needs it to finish.)
	_stop_poll_thread();

	last_connection_status = MultiplayerPeer::CONNECTION_DISCONNECTED;
	_cached_status.store(MultiplayerPeer::CONNECTION_DISCONNECTED);
	_cached_unique_id = 0;

	if (_multiplayer_peer.is_valid()) {
		const Callable on_connected = callable_mp(this, &CommunicationLineSystem::_on_peer_connected_trampoline);
		if (_multiplayer_peer->is_connected("peer_connected", on_connected)) {
			_multiplayer_peer->disconnect("peer_connected", on_connected);
		}
		const Callable on_disconnected = callable_mp(this, &CommunicationLineSystem::_on_peer_disconnected_trampoline);
		if (_multiplayer_peer->is_connected("peer_disconnected", on_disconnected)) {
			_multiplayer_peer->disconnect("peer_disconnected", on_disconnected);
		}
	}
	_multiplayer_peer = nullptr;

	// Drop events from the old peer so they cannot leak into the next session.
	{
		MutexLock lock(_event_queue_mutex);
		_event_queue.clear();
	}
	_pending_events.clear();
	_pending_index = 0;

	//We will still have communication lines and need to reset them
	_lines_by_id.clear();
	for (auto cl : _communication_lines) {
		cl->_int_id = 0;
		cl->reset_communication_line();
		cl->update_own_communication_state(CommunicationLine::CommunicationState::WaitingForConnection);
	}

	if (_chunk_sender.is_valid()) {
		_chunk_sender->clear();
	}
	if (_chunk_receiver.is_valid()) {
		_chunk_receiver->clear();
	}
	if (_replicator != nullptr) {
		_replicator->on_session_reset();
	}

	{
		MutexLock lock(_connected_peers_mutex);
		_connected_peers.clear();
	}
	_net_sim.clear_queue();
	_last_ping_send_time_ms = 0;
	_closing = false;
}

void CommunicationLineSystem::update_status() {
	GodotProfileFunction();
	// The peer's live status is published by the poll thread; reading the cache
	// keeps this main-thread hot path lock-free.
	MultiplayerPeer::ConnectionStatus status = _multiplayer_peer.is_valid() ? static_cast<MultiplayerPeer::ConnectionStatus>(_cached_status.load()) : MultiplayerPeer::CONNECTION_DISCONNECTED;
	if (last_connection_status != status) {
		if (status == MultiplayerPeer::CONNECTION_DISCONNECTED) {
			if (last_connection_status == MultiplayerPeer::CONNECTION_CONNECTING) {
				emit_signal(SNAME("connection_failed"));
			} else {
				emit_signal(SNAME("server_disconnected"));
			}
			clear_multiplayer_peer();
		} else if (status == MultiplayerPeer::CONNECTION_CONNECTED) {
			// Refresh the cached id in case the peer only settled on it while connecting.
			MutexLock lock(_peer_mutex);
			if (_multiplayer_peer.is_valid()) {
				_cached_unique_id = _multiplayer_peer->get_unique_id();
			}
		}
		last_connection_status = status;
	}
}

void CommunicationLineSystem::process_packet(const int from, const uint8_t *packet, const int packet_len) {
	Vector<uint8_t> out;
	out.resize(packet_len);
	{
		uint8_t *w = out.ptrw();
		memcpy(&w[0], &packet[0], packet_len);
	}

	on_packet_received(from, out);
}

void CommunicationLineSystem::send_to_peer(const int to, const PackedByteArray &packet, const MultiplayerPeer::TransferMode mode) const {
	const int channel = (mode == MultiplayerPeer::TRANSFER_MODE_RELIABLE) ? CHANNEL_RELIABLE_CONTROL : CHANNEL_UNRELIABLE_STATE;
	send_to_peer_on_channel(to, packet, mode, channel);
}

void CommunicationLineSystem::send_to_peer_on_channel(const int to, const PackedByteArray &packet, const MultiplayerPeer::TransferMode mode, const int channel) const {
	GodotProfileFunction();
	ERR_FAIL_COND_MSG(packet.is_empty(), "Trying to send an empty packet.");

	MutexLock lock(_peer_mutex);
	ERR_FAIL_COND_MSG(_multiplayer_peer.is_null(), "Trying to send a raw packet while no multiplayer peer is active.");
	ERR_FAIL_COND_MSG(_multiplayer_peer->get_connection_status() != MultiplayerPeer::CONNECTION_CONNECTED, "Trying to send a raw packet via a multiplayer peer which is not connected.");

	if (to > 0) {
		{
			MutexLock peers_lock(_connected_peers_mutex);
			ERR_FAIL_COND(!_connected_peers.has(to));
		}
		if (packet.size() > _multiplayer_peer->get_max_packet_size()) {
			if (mode == MultiplayerPeer::TRANSFER_MODE_RELIABLE) {
				_chunk_sender->send_as_chunk(to, packet);
			} else {
				print_error(vformat("Sending chunks over %d bytes unreliable is not supported!", _multiplayer_peer->get_max_packet_size()));
			}
			return;
		}

		put_packet_on_peer(to, packet, mode, channel);
	} else {
		Vector<int> targets;
		{
			MutexLock peers_lock(_connected_peers_mutex);
			for (const KeyValue<int, PeerConnection> &E : _connected_peers) {
				targets.push_back(E.key);
			}
		}
		for (const int pid : targets) {
			if (packet.size() > _multiplayer_peer->get_max_packet_size()) {
				if (mode == MultiplayerPeer::TRANSFER_MODE_RELIABLE) {
					_chunk_sender->send_as_chunk(pid, packet);
				} else {
					print_error(vformat("Sending chunks over %d bytes unreliable is not supported!", _multiplayer_peer->get_max_packet_size()));
				}
				continue;
			}

			put_packet_on_peer(pid, packet, mode, channel);
		}
	}
}

Vector<int> CommunicationLineSystem::get_connected_peer_ids() const {
	if(_multiplayer_peer.is_null()) {
		return Vector<int>();
	}

	Vector<int> ret;
	MutexLock lock(_connected_peers_mutex);
	for (const KeyValue<int, PeerConnection> &E : _connected_peers) {
		ret.push_back(E.key);
	}

	return ret;
}

void CommunicationLineSystem::send_internal_packet(const int to, const PackedByteArray &packet, const MultiplayerPeer::TransferMode mode, const int channel) const {
	ERR_FAIL_COND_MSG(packet.is_empty(), "Trying to send an empty internal packet.");

	MutexLock lock(_peer_mutex);
	ERR_FAIL_COND_MSG(_multiplayer_peer.is_null(), "Trying to send an internal packet while no multiplayer peer is active.");
	ERR_FAIL_COND_MSG(_multiplayer_peer->get_connection_status() != MultiplayerPeer::CONNECTION_CONNECTED, "Trying to send an internal packet via a multiplayer peer which is not connected.");
	// Ping/control packets are tiny by design, so chunking (as in send_to_peer) is never needed here.
	ERR_FAIL_COND_MSG(packet.size() > _multiplayer_peer->get_max_packet_size(), "Internal packet exceeds the maximum packet size.");

	put_packet_on_peer(to, packet, mode, channel);
}

void CommunicationLineSystem::put_packet_on_peer(const int to, const PackedByteArray &packet, const MultiplayerPeer::TransferMode mode, const int channel) const {
	if (_net_sim.is_active() && !_net_sim.admit_outgoing(to, channel, mode, packet)) {
		return; // dropped, or held back until _flush_net_sim() releases it
	}
	_multiplayer_peer->set_transfer_channel(channel);
	_multiplayer_peer->set_transfer_mode(mode);
	_multiplayer_peer->set_target_peer(to);
	_multiplayer_peer->put_packet(packet.ptr(), packet.size());
}

void CommunicationLineSystem::put_chunk_slice_on_peer(const int to, const PackedByteArray &slice) const {
	put_packet_on_peer(to, slice, MultiplayerPeer::TRANSFER_MODE_RELIABLE, CHANNEL_RELIABLE_BULK);
}

bool CommunicationLineSystem::put_paced_chunk_slice_on_peer(const int to, const PackedByteArray &slice) const {
	MutexLock lock(_peer_mutex);
	if (_multiplayer_peer.is_null() || _multiplayer_peer->get_connection_status() != MultiplayerPeer::CONNECTION_CONNECTED) {
		return false;
	}
	{
		MutexLock peers_lock(_connected_peers_mutex);
		if (!_connected_peers.has(to)) {
			return false;
		}
	}
	put_chunk_slice_on_peer(to, slice);
	return true;
}

void CommunicationLineSystem::send_pings() {
	GodotProfileFunction();
	const uint64_t now = OS::get_singleton()->get_ticks_msec();

	_thread_send_buffer->clear();
	_thread_send_buffer->put_u8(static_cast<uint8_t>(PingPacketType::Request));
	_thread_send_buffer->put_u32(static_cast<uint32_t>(now));
	const PackedByteArray request = _thread_send_buffer->get_data_array();

	// Update stats under the peers lock, but send only after releasing it:
	// sending is a peer call and must not happen while holding the leaf lock.
	Vector<int> ping_targets;
	{
		MutexLock peers_lock(_connected_peers_mutex);
		for (KeyValue<int, PeerConnection> &E : _connected_peers) {
			PeerConnection &peer = E.value;

			// Sample the previous ping for the packet-loss EWMA: if it is still
			// outstanding, it was very likely lost (an unreliable ping/pong round-trip
			// should comfortably fit within one PING_INTERVAL_MS).
			const float lost = peer.awaiting_pong ? 1.0f : 0.0f;
			peer.packet_loss += (lost - peer.packet_loss) * 0.1f;

			peer.awaiting_pong = true;
			peer.last_ping_sent_time = now;
			ping_targets.push_back(E.key);
		}
	}

	for (const int peer_id : ping_targets) {
		send_internal_packet(peer_id, request, MultiplayerPeer::TRANSFER_MODE_UNRELIABLE, CHANNEL_PING);
	}
}

void CommunicationLineSystem::handle_ping_packet(const int from, const uint8_t *packet, const int packet_len) {
	GodotProfileFunction();
	_thread_receive_buffer->clear();
	{
		PackedByteArray packet_data;
		packet_data.resize(packet_len);
		memcpy(packet_data.ptrw(), packet, packet_len);
		_thread_receive_buffer->set_data_array(packet_data);
	}

	const PingPacketType ping_type = static_cast<PingPacketType>(_thread_receive_buffer->get_u8());
	switch (ping_type) {
		case PingPacketType::Request: {
			// Echo the requester's timestamp back unchanged and append our own clock
			// so the requester can estimate the round-trip time and our clock offset.
			// Answering here (instead of after a main-thread round trip) keeps the
			// measured RTT honest even when the main thread stalls.
			const uint32_t requester_ticks = _thread_receive_buffer->get_u32();
			_thread_send_buffer->clear();
			_thread_send_buffer->put_u8(static_cast<uint8_t>(PingPacketType::Response));
			_thread_send_buffer->put_u32(requester_ticks);
			_thread_send_buffer->put_u32(static_cast<uint32_t>(OS::get_singleton()->get_ticks_msec()));
			send_internal_packet(from, _thread_send_buffer->get_data_array(), MultiplayerPeer::TRANSFER_MODE_UNRELIABLE, CHANNEL_PING);
		} break;
		case PingPacketType::Response: {
			MutexLock peers_lock(_connected_peers_mutex); // pure stats update, no peer calls below
			HashMap<int, PeerConnection>::Iterator it = _connected_peers.find(from);
			if (!it) {
				return; // peer disconnected in the meantime
			}
			PeerConnection &peer = it->value;

			const uint32_t requester_ticks = _thread_receive_buffer->get_u32();
			const uint32_t responder_ticks = _thread_receive_buffer->get_u32();
			const uint64_t now = OS::get_singleton()->get_ticks_msec();

			// Round-trip time. The send timestamp travels inside the packet, so this
			// stays correct even if responses arrive out of order.
			const uint32_t rtt = static_cast<uint32_t>(now) - requester_ticks;

			// Jitter: EWMA of how much this RTT deviates from the last measurement.
			int64_t deviation = static_cast<int64_t>(rtt) - static_cast<int64_t>(peer.ping_ms);
			if (deviation < 0) {
				deviation = -deviation;
			}
			peer.jitter_ms += (static_cast<float>(deviation) - peer.jitter_ms) * 0.125f;

			peer.ping_ms = rtt;

			// Estimate the remote clock at "now": its reply timestamp plus the time
			// the reply spent travelling back (~ half the round-trip).
			const int64_t est_remote_now = static_cast<int64_t>(responder_ticks) + static_cast<int64_t>(rtt) / 2;
			peer.clock_offset_ms = est_remote_now - static_cast<int64_t>(now);

			peer.awaiting_pong = false;
		} break;
	}
}

bool CommunicationLineSystem::_handle_control_packet_threaded(const int from, const uint8_t *packet, const int packet_len) {
	if (packet_len < 1) {
		return true; // malformed, drop
	}
	const ControlPacketType control_type = static_cast<ControlPacketType>(packet[0]);
	switch (control_type) {
		case ControlPacketType::Disconnect: {
			// The peer told us it is leaving; drop it now instead of waiting for the
			// timeout. disconnect_peer() makes the peer emit its own "peer_disconnected"
			// on a later poll -> queued event -> on_peer_disconnected() on the main thread.
			bool known_peer;
			{
				MutexLock peers_lock(_connected_peers_mutex);
				known_peer = _connected_peers.has(from);
			}
			if (known_peer) {
				_multiplayer_peer->disconnect_peer(from);
			}
			return true;
		}
	}
	// Unknown to the thread: queue it so handle_control_packet() runs on the
	// main thread. Future control types that need main-thread state go there.
	return false;
}

void CommunicationLineSystem::handle_control_packet(const int from, const uint8_t *packet, const int packet_len) {
	GodotProfileFunction();
	if (packet_len < 1) {
		return;
	}
	// Only control messages that _handle_control_packet_threaded() deferred end
	// up here; currently every known type is handled on the poll thread.
	print_error(vformat("Received unhandled control packet type %d from peer %d.", packet[0], from));
}

void CommunicationLineSystem::check_peer_timeouts() {
	GodotProfileFunction();
	const uint64_t now = OS::get_singleton()->get_ticks_msec();

	// Collect first: disconnect_peer() mutates _connected_peers via on_peer_disconnected().
	Vector<int> timed_out;
	{
		MutexLock lock(_connected_peers_mutex);
		for (const KeyValue<int, PeerConnection> &E : _connected_peers) {
			if (now - E.value.last_packet_time > _peer_timeout_ms) {
				timed_out.push_back(E.key);
			}
		}
	}

	for (const int peer_id : timed_out) {
		print_line(vformat("[%d] Peer %d timed out after %d ms without a packet.", get_local_multiplayer_id(), peer_id, static_cast<int>(_peer_timeout_ms)));
		emit_signal(SNAME("peer_timed_out"), peer_id);
		if (_multiplayer_peer.is_valid()) {
			disconnect_peer(peer_id);
		}
	}
}

void CommunicationLineSystem::disconnect_peer(const int peer_id) {
	MutexLock lock(_peer_mutex);
	ERR_FAIL_COND_MSG(_multiplayer_peer.is_null(), "Trying to disconnect a peer while no multiplayer peer is active.");
	_multiplayer_peer->disconnect_peer(peer_id);
}

int CommunicationLineSystem::get_peer_ping(const int peer_id) const {
	MutexLock lock(_connected_peers_mutex); // stats are written by the poll thread
	HashMap<int, PeerConnection>::ConstIterator it = _connected_peers.find(peer_id);
	ERR_FAIL_COND_V_MSG(!it, -1, vformat("Peer %d is not connected.", peer_id));
	return static_cast<int>(it->value.ping_ms);
}

float CommunicationLineSystem::get_peer_jitter(const int peer_id) const {
	MutexLock lock(_connected_peers_mutex); // stats are written by the poll thread
	HashMap<int, PeerConnection>::ConstIterator it = _connected_peers.find(peer_id);
	ERR_FAIL_COND_V_MSG(!it, -1.0f, vformat("Peer %d is not connected.", peer_id));
	return it->value.jitter_ms;
}

float CommunicationLineSystem::get_peer_packet_loss(const int peer_id) const {
	MutexLock lock(_connected_peers_mutex); // stats are written by the poll thread
	HashMap<int, PeerConnection>::ConstIterator it = _connected_peers.find(peer_id);
	ERR_FAIL_COND_V_MSG(!it, -1.0f, vformat("Peer %d is not connected.", peer_id));
	return it->value.packet_loss;
}

int CommunicationLineSystem::get_peer_clock_offset(const int peer_id) const {
	MutexLock lock(_connected_peers_mutex); // stats are written by the poll thread
	HashMap<int, PeerConnection>::ConstIterator it = _connected_peers.find(peer_id);
	ERR_FAIL_COND_V_MSG(!it, 0, vformat("Peer %d is not connected.", peer_id));
	return static_cast<int>(it->value.clock_offset_ms);
}

Dictionary CommunicationLineSystem::get_peer_info(const int peer_id) const {
	Dictionary info;
	info["peer_id"] = peer_id;
	MutexLock lock(_connected_peers_mutex); // stats are written by the poll thread
	HashMap<int, PeerConnection>::ConstIterator it = _connected_peers.find(peer_id);
	info["connected"] = static_cast<bool>(it);
	if (!it) {
		return info; // unlike get_peer_ping() and friends this is not an error: asking is how you find out
	}
	const PeerConnection &peer = it->value;
	info["ping_ms"] = static_cast<int>(peer.ping_ms);
	info["jitter_ms"] = peer.jitter_ms;
	info["packet_loss"] = peer.packet_loss;
	info["clock_offset_ms"] = static_cast<int>(peer.clock_offset_ms);
	info["awaiting_pong"] = peer.awaiting_pong;
	const uint64_t now = OS::get_singleton()->get_ticks_msec();
	info["silent_for_ms"] = static_cast<int>(now > peer.last_packet_time ? now - peer.last_packet_time : 0);
	return info;
}

TypedArray<Dictionary> CommunicationLineSystem::get_peers_info() const {
	TypedArray<Dictionary> infos;
	for (const int peer_id : get_connected_peer_ids()) {
		infos.push_back(get_peer_info(peer_id));
	}
	return infos;
}

void CommunicationLineSystem::set_network_conditions(const int latency_ms, const int jitter_ms, const float packet_loss) {
	_net_sim.configure(latency_ms, jitter_ms, packet_loss);
	print_line(vformat("[%d] Debug network conditions: latency %d ms, jitter %d ms, loss %.1f%%.",
			get_local_multiplayer_id(), latency_ms, jitter_ms, packet_loss * 100.0f));
}

void CommunicationLineSystem::set_network_blackout(const bool enabled) {
	_net_sim.set_blackout_all(enabled);
	print_line(vformat("[%d] Debug network blackout for all peers: %s.", get_local_multiplayer_id(), enabled ? "on" : "off"));
}

void CommunicationLineSystem::set_peer_network_blackout(const int peer_id, const bool enabled) {
	_net_sim.set_peer_blackout(peer_id, enabled);
	print_line(vformat("[%d] Debug network blackout for peer %d: %s.", get_local_multiplayer_id(), peer_id, enabled ? "on" : "off"));
}

void CommunicationLineSystem::clear_network_conditions() {
	_net_sim.reset();
	print_line(vformat("[%d] Debug network conditions cleared.", get_local_multiplayer_id()));
}

bool CommunicationLineSystem::close_connection() {
	GodotProfileFunction();
	if (_multiplayer_peer.is_null() || last_connection_status != MultiplayerPeer::CONNECTION_CONNECTED) {
		return false;
	}
	if (_closing) {
		return true; // already closing, return true to signal that the caller can wait for connection_closed
	}

	// Tell every peer we are leaving so they drop us immediately. Sent reliably so
	// it is not lost; the poll thread keeps servicing the peer for CLOSE_GRACE_MS
	// so it can flush.
	PackedByteArray disconnect_packet;
	disconnect_packet.push_back(static_cast<uint8_t>(ControlPacketType::Disconnect));
	// Snapshot first: sending is a peer call and must not happen while holding
	// _connected_peers_mutex.
	for (const int peer_id : get_connected_peer_ids()) {
		send_internal_packet(peer_id, disconnect_packet, MultiplayerPeer::TRANSFER_MODE_RELIABLE, CHANNEL_CONTROL);
	}

	_closing = true;
	_close_requested_time = OS::get_singleton()->get_ticks_msec();

	return true;
}
