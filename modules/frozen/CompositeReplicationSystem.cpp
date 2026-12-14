#include "CompositeReplicationSystem.h"

#include "CommunicationLineSystem.h"
#include "CompositeNode.h"
#include "SynchronizedArray.h"

#include "core/config/engine.h"
#include "core/io/compression.h"
#include "core/io/marshalls.h"
#include "core/object/callable_mp.h"
#include "core/object/class_db.h"
#include "core/os/os.h"
#include "core/profiling/profiling.h"

CompositeReplicationSystem *CompositeReplicationSystem::_singleton = nullptr;

namespace {
struct EntityBytesPair {
	uint32_t net_id = 0;
	uint64_t bytes = 0;
};

struct EntityBytesDescending {
	bool operator()(const EntityBytesPair &a, const EntityBytesPair &b) const {
		return a.bytes > b.bytes;
	}
};

struct NodeNetIDAscending {
	bool operator()(const CompositeNode *a, const CompositeNode *b) const {
		return a->get_composite_id() < b->get_composite_id();
	}
};

static _FORCE_INLINE_ uint64_t make_spatial_key(uint32_t p_net_id, bool p_high_freq) {
	return (static_cast<uint64_t>(p_net_id) << 1) | (p_high_freq ? 1ULL : 0ULL);
}
} // namespace

CompositeReplicationSystem::CompositeReplicationSystem() {
	_scratch_buf.instantiate();
	_stats_window_start_ms = OS::get_singleton()->get_ticks_msec();
}

CompositeReplicationSystem::~CompositeReplicationSystem() {
	if (_singleton == this) {
		_singleton = nullptr;
	}
}

void CompositeReplicationSystem::_bind_methods() {
	ClassDB::bind_static_method("CompositeReplicationSystem", D_METHOD("get_stats"),
			&CompositeReplicationSystem::get_stats);
	ClassDB::bind_static_method("CompositeReplicationSystem", D_METHOD("set_peer_viewer", "peer_id", "viewer_node"),
			&CompositeReplicationSystem::set_peer_viewer);
	ClassDB::bind_static_method("CompositeReplicationSystem", D_METHOD("set_peer_staging", "peer_id", "staging"),
			&CompositeReplicationSystem::set_peer_staging);
	ClassDB::bind_static_method("CompositeReplicationSystem", D_METHOD("is_peer_staging", "peer_id"),
			&CompositeReplicationSystem::is_peer_staging);
	ClassDB::bind_static_method("CompositeReplicationSystem", D_METHOD("build_baseline_snapshot"),
			&CompositeReplicationSystem::build_baseline_snapshot);
	ClassDB::bind_static_method("CompositeReplicationSystem", D_METHOD("send_late_join_snapshot", "peer_id", "spawn_table", "baseline_snapshot"),
			&CompositeReplicationSystem::send_late_join_snapshot);
	ClassDB::bind_static_method("CompositeReplicationSystem", D_METHOD("begin_client_late_join"),
			&CompositeReplicationSystem::begin_client_late_join);
	ClassDB::bind_static_method("CompositeReplicationSystem", D_METHOD("cancel_client_late_join"),
			&CompositeReplicationSystem::cancel_client_late_join);
	ClassDB::bind_static_method("CompositeReplicationSystem", D_METHOD("has_pending_late_join_bundle"),
			&CompositeReplicationSystem::has_pending_late_join_bundle);
	ClassDB::bind_static_method("CompositeReplicationSystem", D_METHOD("take_pending_late_join_bundle"),
			&CompositeReplicationSystem::take_pending_late_join_bundle);
	ClassDB::bind_static_method("CompositeReplicationSystem", D_METHOD("apply_baseline_snapshot", "snapshot_bytes"),
			&CompositeReplicationSystem::apply_baseline_snapshot);
	ClassDB::bind_static_method("CompositeReplicationSystem", D_METHOD("flush_deferred_post_snapshot_packets"),
			&CompositeReplicationSystem::flush_deferred_post_snapshot_packets);
}

void CompositeReplicationSystem::initialize(CommunicationLineSystem *p_cls) {
	_cls = p_cls;
}

Dictionary CompositeReplicationSystem::get_stats() {
	if (_singleton == nullptr) {
		return Dictionary();
	}
	return _singleton->get_stats_instance();
}

void CompositeReplicationSystem::set_peer_viewer(int p_peer_id, CompositeNode *p_viewer) {
	if (_singleton == nullptr || p_peer_id <= 0) {
		return;
	}
	if (p_viewer == nullptr) {
		_singleton->_peer_viewers.erase(p_peer_id);
	} else {
		_singleton->_peer_viewers.insert(p_peer_id, p_viewer);
	}
}

Dictionary CompositeReplicationSystem::get_stats_instance() const {
	Dictionary stats;
	stats["reliable_bytes_per_sec"] = _last_reliable_bytes;
	stats["unreliable_bytes_per_sec"] = _last_unreliable_bytes;
	stats["bulk_bytes_per_sec"] = _last_bulk_bytes;
	stats["total_bytes_per_sec"] = _last_reliable_bytes + _last_unreliable_bytes + _last_bulk_bytes;
	stats["reliable_packets_per_sec"] = _last_reliable_packets;
	stats["unreliable_packets_per_sec"] = _last_unreliable_packets;
	stats["packets_sent_per_sec"] = _last_reliable_packets + _last_unreliable_packets;
	stats["entity_updates_batched_per_sec"] = _last_entity_updates;
	stats["registered_nodes"] = static_cast<int>(_nodes_by_id.size());
	stats["periodic_nodes"] = static_cast<int>(_authoritative_periodic_nodes.size());
	stats["top_entities"] = _last_top_entities;
	return stats;
}

void CompositeReplicationSystem::_schedule_deferred_flush() {
	if (_flush_scheduled) {
		return;
	}
	_flush_scheduled = true;
	callable_mp(this, &CompositeReplicationSystem::_deferred_flush).call_deferred();
}

void CompositeReplicationSystem::_deferred_flush() {
	_flush_scheduled = false;
	if (_cls == nullptr || !_cls->has_multiplayer_peer() || _peer_states.is_empty()) {
		return;
	}
	_flush_ready_requests();
	_flush_all_announces();
	_flush_reliable_batches();
	_flush_unreliable_rpc_batches();
}

void CompositeReplicationSystem::process(double p_delta) {
	GodotProfileFunction();
	const uint64_t now_ms = OS::get_singleton()->get_ticks_msec();
	_update_stats_window(now_ms);
	_process_pending_calls(now_ms);

	if (_cls == nullptr || !_cls->has_multiplayer_peer() || _peer_states.is_empty()) {
		return;
	}

	_flush_ready_requests();
	_flush_all_announces();
	_flush_reliable_batches();

	const float dt = static_cast<float>(p_delta);
	_high_freq_accum += dt;
	if (_high_freq_accum >= HIGH_FREQUENCY_INTERVAL) {
		while (_high_freq_accum >= HIGH_FREQUENCY_INTERVAL) {
			_high_freq_accum -= HIGH_FREQUENCY_INTERVAL;
		}
		_high_freq_tick++;
		_tick_periodic_tier(true);
	}

	_low_freq_accum += dt;
	if (_low_freq_accum >= LOW_FREQUENCY_INTERVAL) {
		while (_low_freq_accum >= LOW_FREQUENCY_INTERVAL) {
			_low_freq_accum -= LOW_FREQUENCY_INTERVAL;
		}
		_low_freq_tick++;
		_tick_periodic_tier(false);
	}

	_flush_unreliable_rpc_batches();
}

void CompositeReplicationSystem::on_peer_connected(int p_peer_id) {
	if (!_peer_states.has(p_peer_id)) {
		_peer_states.insert(p_peer_id, PeerReplicationState());
	}
	if (_cls != nullptr && !_cls->is_server() && p_peer_id == _cls->get_server_id() && !_client_awaiting_baseline_snapshot) {
		// Re-announce any CompositeNodes that already entered the tree before connecting.
		for (const KeyValue<StringName, CompositeNode *> &E : _nodes_by_path) {
			CompositeNode *node = E.value;
			if (node != nullptr && !node->IsPeerReady(p_peer_id)) {
				_pending_ready_to_send.push_back({ node->_composite_ID, node->_registered_path_key });
			}
		}
		if (!_pending_ready_to_send.is_empty()) {
			_schedule_deferred_flush();
		}
	}
}

void CompositeReplicationSystem::on_peer_disconnected(int p_peer_id) {
	_peer_states.erase(p_peer_id);
	_staging_peers.erase(p_peer_id);
	_pending_announces_to_send.erase(p_peer_id);
	_peer_viewers.erase(p_peer_id);

	LocalVector<StringName> empty_paths;
	for (KeyValue<StringName, LocalVector<int>> &E : _pending_client_ready_by_path) {
		LocalVector<int> &peers = E.value;
		for (uint32_t i = peers.size(); i > 0; i--) {
			if (peers[i - 1] == p_peer_id) {
				peers.remove_at(i - 1);
			}
		}
		if (peers.is_empty()) {
			empty_paths.push_back(E.key);
		}
	}
	for (const StringName &path : empty_paths) {
		_pending_client_ready_by_path.erase(path);
	}

	// Snapshot nodes before notifying since PeerDisconnected handlers may free nodes.
	LocalVector<CompositeNode *> nodes_snapshot;
	nodes_snapshot.reserve(_nodes_by_path.size());
	for (const KeyValue<StringName, CompositeNode *> &E : _nodes_by_path) {
		nodes_snapshot.push_back(E.value);
	}
	for (CompositeNode *node : nodes_snapshot) {
		if (node != nullptr) {
			node->_remove_peer_ready(p_peer_id);
		}
	}

	LocalVector<Ref<FutureValue>> failed_futures;
	for (uint32_t i = _pending_calls.size(); i > 0; i--) {
		if (_pending_calls[i - 1].target_peer_id == p_peer_id) {
			failed_futures.push_back(_pending_calls[i - 1].future);
			_pending_calls.remove_at(i - 1);
		}
	}
	for (const Ref<FutureValue> &f : failed_futures) {
		if (f.is_valid()) {
			f->set_value(Variant());
		}
	}
}

void CompositeReplicationSystem::on_session_reset() {
	_peer_states.clear();
	_staging_peers.clear();
	_pending_announces_to_send.clear();
	_pending_announces_by_path.clear();
	_pending_packets_by_net_id.clear();
	_pending_client_ready_by_path.clear();
	_pending_ready_to_send.clear();
	_dirty_reliable_nodes.clear();
	_peer_viewers.clear();
	_client_awaiting_baseline_snapshot = false;
	_has_pending_late_join_bundle = false;
	_pending_late_join_spawn_table.clear();
	_pending_late_join_snapshot.clear();
	_deferred_post_snapshot_packets.clear();

	for (const KeyValue<StringName, CompositeNode *> &E : _nodes_by_path) {
		if (E.value != nullptr) {
			E.value->_ready_peers.clear();
		}
	}

	LocalVector<Ref<FutureValue>> cancelled;
	for (const PendingAnswerCall &c : _pending_calls) {
		cancelled.push_back(c.future);
	}
	_pending_calls.clear();
	for (const Ref<FutureValue> &f : cancelled) {
		if (f.is_valid()) {
			f->set_value(Variant());
		}
	}
}

void CompositeReplicationSystem::register_node(CompositeNode *p_node) {
	if (p_node == nullptr) {
		return;
	}
	p_node->_is_registered_in_replicator = true;
	const StringName &path_key = p_node->_registered_path_key;
	if (path_key != StringName()) {
		_nodes_by_path.insert(path_key, p_node);
	}
	if (p_node->_composite_ID != CompositeNode::INVALID_ID) {
		_nodes_by_id.insert(p_node->_composite_ID, p_node);
	}
	if (p_node->_is_authority && (!p_node->_sync_data_low_freq.is_empty() || !p_node->_sync_data_high_freq.is_empty())) {
		_authoritative_periodic_nodes.insert(p_node);
	}

	if (_cls == nullptr || !_cls->has_multiplayer_peer()) {
		return;
	}

	if (_cls->is_server()) {
		if (LocalVector<int> *waiting_peers = _pending_client_ready_by_path.getptr(path_key)) {
			LocalVector<int> peers_copy = std::move(*waiting_peers);
			_pending_client_ready_by_path.erase(path_key);
			for (int peer_id : peers_copy) {
				if (!_staging_peers.has(peer_id)) {
					_on_client_node_ready(p_node, peer_id);
				}
			}
		}
	} else if (!_client_awaiting_baseline_snapshot) {
		if (PendingAnnounce *pending = _pending_announces_by_path.getptr(path_key)) {
			const uint32_t net_id = pending->net_id;
			const int32_t auth_id = pending->authority_id;
			_pending_announces_by_path.erase(path_key);
			_bind_client_node(p_node, net_id, auth_id);
		} else if (p_node->_composite_ID != CompositeNode::INVALID_ID) {
			_drain_buffered_packets(p_node);
		}
		_pending_ready_to_send.push_back({ p_node->_composite_ID, path_key });
		_schedule_deferred_flush();
	}
}

void CompositeReplicationSystem::unregister_node(CompositeNode *p_node) {
	if (p_node == nullptr) {
		return;
	}
	if (p_node->_composite_ID != CompositeNode::INVALID_ID) {
		if (HashMap<uint32_t, CompositeNode *>::Iterator it = _nodes_by_id.find(p_node->_composite_ID); it && it->value == p_node) {
			_nodes_by_id.erase(p_node->_composite_ID);
		}
		_pending_packets_by_net_id.erase(p_node->_composite_ID);
	}
	if (p_node->_registered_path_key != StringName()) {
		if (HashMap<StringName, CompositeNode *>::Iterator it = _nodes_by_path.find(p_node->_registered_path_key); it && it->value == p_node) {
			_nodes_by_path.erase(p_node->_registered_path_key);
		}
	}
	_dirty_reliable_nodes.erase(p_node);
	_authoritative_periodic_nodes.erase(p_node);

	LocalVector<int> viewer_peers_to_erase;
	for (const KeyValue<int, CompositeNode *> &E : _peer_viewers) {
		if (E.value == p_node) {
			viewer_peers_to_erase.push_back(E.key);
		}
	}
	for (int pid : viewer_peers_to_erase) {
		_peer_viewers.erase(pid);
	}
}

void CompositeReplicationSystem::update_node_id(CompositeNode *p_node, uint32_t p_old_id, uint32_t p_new_id) {
	if (p_node == nullptr) {
		return;
	}
	if (p_old_id != CompositeNode::INVALID_ID) {
		if (HashMap<uint32_t, CompositeNode *>::Iterator it = _nodes_by_id.find(p_old_id); it && it->value == p_node) {
			_nodes_by_id.erase(p_old_id);
		}
	}
	if (p_new_id != CompositeNode::INVALID_ID) {
		_nodes_by_id.insert(p_new_id, p_node);
		_drain_buffered_packets(p_node);
	}
}

CompositeNode *CompositeReplicationSystem::get_node_by_id(uint32_t p_net_id) const {
	if (HashMap<uint32_t, CompositeNode *>::ConstIterator it = _nodes_by_id.find(p_net_id)) {
		return it->value;
	}
	return nullptr;
}

void CompositeReplicationSystem::notify_node_authority(CompositeNode *p_node, int p_authority_id) {
	if (_cls == nullptr || !_cls->has_multiplayer_peer() || !_cls->is_server() || p_node == nullptr) {
		return;
	}
	if (p_node->_composite_ID == CompositeNode::INVALID_ID || p_node->_ready_peers.is_empty()) {
		return;
	}

	_scratch_buf->clear();
	_scratch_buf->put_u8(PKT_NODE_AUTHORITY);
	_scratch_buf->put_u32(p_node->_composite_ID);
	_scratch_buf->put_32(p_authority_id);
	const PackedByteArray pkt = _scratch_buf->get_data_array();

	for (int peer_id : p_node->_ready_peers) {
		if (!_peer_states.has(peer_id) || _staging_peers.has(peer_id)) {
			continue;
		}
		_flush_announces_for_peer(peer_id);
		_send_raw(peer_id, pkt, MultiplayerPeer::TRANSFER_MODE_RELIABLE, CommunicationLineSystem::CHANNEL_RELIABLE_CONTROL);
		_record_entity_bytes(p_node->_composite_ID, pkt.size());
	}
}

void CompositeReplicationSystem::mark_node_reliable_dirty(CompositeNode *p_node) {
	if (p_node == nullptr || _cls == nullptr || !_cls->has_multiplayer_peer()) {
		return;
	}
	_dirty_reliable_nodes.insert(p_node);
	_schedule_deferred_flush();
}

void CompositeReplicationSystem::register_periodic_node(CompositeNode *p_node) {
	if (p_node != nullptr) {
		_authoritative_periodic_nodes.insert(p_node);
	}
}

void CompositeReplicationSystem::unregister_periodic_node(CompositeNode *p_node) {
	if (p_node != nullptr) {
		_authoritative_periodic_nodes.erase(p_node);
	}
}

void CompositeReplicationSystem::notify_viewer_controller_changed(CompositeNode *p_node, int p_old_peer_id, int p_new_peer_id) {
	if (p_old_peer_id > 0) {
		if (HashMap<int, CompositeNode *>::Iterator it = _peer_viewers.find(p_old_peer_id); it && it->value == p_node) {
			_peer_viewers.erase(p_old_peer_id);
		}
	}
	if (p_new_peer_id > 0 && p_node != nullptr) {
		_peer_viewers.insert(p_new_peer_id, p_node);
	}
}

void CompositeReplicationSystem::_send_raw(int p_peer_id, const PackedByteArray &p_packet, MultiplayerPeer::TransferMode p_mode, int p_channel) {
	if (_cls == nullptr || !_peer_states.has(p_peer_id)) {
		return;
	}
	_cls->send_packet_to_peer_on_channel(p_packet, p_peer_id, p_mode, p_channel);
	_record_sent_packet(p_channel, p_packet.size());
}

void CompositeReplicationSystem::_record_sent_packet(int p_channel, int p_bytes) {
	if (p_channel == CommunicationLineSystem::CHANNEL_UNRELIABLE_STATE) {
		_cur_unreliable_bytes += static_cast<uint64_t>(p_bytes);
		_cur_unreliable_packets++;
	} else if (p_channel == CommunicationLineSystem::CHANNEL_RELIABLE_BULK) {
		_cur_bulk_bytes += static_cast<uint64_t>(p_bytes);
		_cur_reliable_packets++;
	} else {
		_cur_reliable_bytes += static_cast<uint64_t>(p_bytes);
		_cur_reliable_packets++;
	}
}

void CompositeReplicationSystem::_record_entity_bytes(uint32_t p_net_id, int p_bytes) {
	if (p_net_id == CompositeNode::INVALID_ID || p_bytes <= 0) {
		return;
	}
	if (uint64_t *acc = _cur_bytes_by_entity.getptr(p_net_id)) {
		*acc += static_cast<uint64_t>(p_bytes);
	} else {
		_cur_bytes_by_entity.insert(p_net_id, static_cast<uint64_t>(p_bytes));
	}
}

void CompositeReplicationSystem::_update_stats_window(uint64_t p_now_ms) {
	if (p_now_ms - _stats_window_start_ms < 1000) {
		return;
	}
	_stats_window_start_ms = p_now_ms;
	_last_reliable_bytes = _cur_reliable_bytes;
	_last_unreliable_bytes = _cur_unreliable_bytes;
	_last_bulk_bytes = _cur_bulk_bytes;
	_last_reliable_packets = _cur_reliable_packets;
	_last_unreliable_packets = _cur_unreliable_packets;
	_last_entity_updates = _cur_entity_updates;

	LocalVector<EntityBytesPair> ranked;
	ranked.reserve(_cur_bytes_by_entity.size());
	for (const KeyValue<uint32_t, uint64_t> &E : _cur_bytes_by_entity) {
		ranked.push_back({ E.key, E.value });
	}
	ranked.sort_custom<EntityBytesDescending>();

	Array top;
	const uint32_t limit = MIN(static_cast<uint32_t>(10), ranked.size());
	for (uint32_t i = 0; i < limit; i++) {
		Dictionary entry;
		entry["net_id"] = ranked[i].net_id;
		CompositeNode *node = get_node_by_id(ranked[i].net_id);
		entry["name"] = node ? String(node->get_name()) : String("<freed>");
		entry["bytes"] = ranked[i].bytes;
		top.append(entry);
	}
	_last_top_entities = top;

	_cur_reliable_bytes = 0;
	_cur_unreliable_bytes = 0;
	_cur_bulk_bytes = 0;
	_cur_reliable_packets = 0;
	_cur_unreliable_packets = 0;
	_cur_entity_updates = 0;
	_cur_bytes_by_entity.clear();
}

void CompositeReplicationSystem::_flush_ready_requests() {
	if (_pending_ready_to_send.is_empty() || _cls == nullptr || _cls->is_server()) {
		return;
	}
	const int server_id = _cls->get_server_id();
	if (!_peer_states.has(server_id)) {
		return;
	}

	LocalVector<NodeReadyRequest> reqs = std::move(_pending_ready_to_send);
	_pending_ready_to_send.clear();

	uint32_t i = 0;
	while (i < reqs.size()) {
		Ref<StreamPeerBuffer> pkt;
		pkt.instantiate();
		pkt->put_u8(PKT_NODE_READY_BATCH);
		pkt->put_u16(0); // count placeholder
		uint16_t count = 0;
		while (i < reqs.size()) {
			const String path_str = String(reqs[i].path_key);
			const int est_size = 4 + 4 + path_str.utf8().length() + 4;
			if (count > 0 && pkt->get_size() + est_size > MAX_BATCH_PAYLOAD_BYTES) {
				break;
			}
			pkt->put_u32(reqs[i].known_net_id);
			pkt->put_string(path_str);
			count++;
			i++;
		}
		PackedByteArray bytes = pkt->get_data_array();
		encode_uint16(count, bytes.ptrw() + 1);
		_send_raw(server_id, bytes, MultiplayerPeer::TRANSFER_MODE_RELIABLE, CommunicationLineSystem::CHANNEL_RELIABLE_CONTROL);
	}
}

void CompositeReplicationSystem::_flush_announces_for_peer(int p_peer_id) {
	LocalVector<PendingAnnounceSend> *list = _pending_announces_to_send.getptr(p_peer_id);
	if (list == nullptr || list->is_empty()) {
		return;
	}
	LocalVector<PendingAnnounceSend> items = std::move(*list);
	_pending_announces_to_send.erase(p_peer_id);

	if (!_peer_states.has(p_peer_id)) {
		return;
	}

	uint32_t i = 0;
	while (i < items.size()) {
		Ref<StreamPeerBuffer> pkt;
		pkt.instantiate();
		pkt->put_u8(PKT_NODE_ANNOUNCE_BATCH);
		pkt->put_u16(0); // count placeholder
		uint16_t count = 0;
		while (i < items.size()) {
			const String path_str = String(items[i].path_key);
			const int est_size = 8 + 4 + path_str.utf8().length() + 4;
			if (count > 0 && pkt->get_size() + est_size > MAX_BATCH_PAYLOAD_BYTES) {
				break;
			}
			pkt->put_u32(items[i].net_id);
			pkt->put_32(items[i].authority_id);
			pkt->put_string(path_str);
			count++;
			i++;
		}
		PackedByteArray bytes = pkt->get_data_array();
		encode_uint16(count, bytes.ptrw() + 1);
		_send_raw(p_peer_id, bytes, MultiplayerPeer::TRANSFER_MODE_RELIABLE, CommunicationLineSystem::CHANNEL_RELIABLE_CONTROL);
	}
}

void CompositeReplicationSystem::_flush_all_announces() {
	if (_pending_announces_to_send.is_empty()) {
		return;
	}
	LocalVector<int> peers;
	peers.reserve(_pending_announces_to_send.size());
	for (const KeyValue<int, LocalVector<PendingAnnounceSend>> &E : _pending_announces_to_send) {
		peers.push_back(E.key);
	}
	for (int peer_id : peers) {
		_flush_announces_for_peer(peer_id);
	}
}

void CompositeReplicationSystem::_flush_reliable_batches() {
	if (_dirty_reliable_nodes.is_empty() || _peer_states.is_empty()) {
		return;
	}
	GodotProfileFunction();

	LocalVector<CompositeNode *> dirty_nodes;
	dirty_nodes.reserve(_dirty_reliable_nodes.size());
	for (CompositeNode *node : _dirty_reliable_nodes) {
		dirty_nodes.push_back(node);
	}
	_dirty_reliable_nodes.clear();

	const uint32_t total_peers = _peer_states.size();

	// Shared broadcast batch (built once for nodes targeting all connected peers).
	PackedByteArray broadcast_buf;
	uint16_t broadcast_node_count = 0;
	auto flush_broadcast = [&]() {
		if (broadcast_node_count == 0) {
			return;
		}
		encode_uint16(broadcast_node_count, broadcast_buf.ptrw() + 1);
		for (const KeyValue<int, PeerReplicationState> &E : _peer_states) {
			if (_staging_peers.has(E.key)) {
				continue;
			}
			_flush_announces_for_peer(E.key);
			_send_raw(E.key, broadcast_buf, MultiplayerPeer::TRANSFER_MODE_RELIABLE, CommunicationLineSystem::CHANNEL_RELIABLE_CONTROL);
		}
		broadcast_buf.clear();
		broadcast_node_count = 0;
	};

	struct PeerReliableBatch {
		PackedByteArray buf;
		uint16_t node_count = 0;
	};
	HashMap<int, PeerReliableBatch> per_peer_batches;
	auto flush_peer_batch = [&](int p_peer_id, PeerReliableBatch &r_batch) {
		if (r_batch.node_count == 0) {
			return;
		}
		encode_uint16(r_batch.node_count, r_batch.buf.ptrw() + 1);
		_flush_announces_for_peer(p_peer_id);
		_send_raw(p_peer_id, r_batch.buf, MultiplayerPeer::TRANSFER_MODE_RELIABLE, CommunicationLineSystem::CHANNEL_RELIABLE_CONTROL);
		r_batch.buf.clear();
		r_batch.node_count = 0;
	};

	PackedByteArray node_record;
	const float now_gametime = CompositeNode::GameTime();

	for (CompositeNode *node : dirty_nodes) {
		if (node == nullptr || !node->IsAuthority() || node->_composite_ID == CompositeNode::INVALID_ID) {
			continue;
		}

		// Gather dirty OnChange entries and detect whether skip_peer_id varies.
		LocalVector<int> dirty_ids;
		int common_skip_peer = -2;
		for (int i = 0; i < node->_sync_data_on_change_sorting.size(); i++) {
			const StringName &key = node->_sync_data_on_change_sorting[i];
			CompositeNode::DataSynchronizationSettings *cfg = node->_sync_data_on_change.getptr(key);
			if (cfg == nullptr || !cfg->Dirty) {
				continue;
			}
			const CompositeNode::DataValue *dv = node->_data.getptr(key);
			const Variant cur_val = dv ? dv->Value : Variant();
			if (CompositeNode::_values_equal_for_sync(cur_val, cfg->LastSentValue, cfg->SyncType)) {
				cfg->Dirty = false;
				cfg->SkipPeerID = -1;
				continue;
			}
			dirty_ids.push_back(i);
			if (common_skip_peer == -2) {
				common_skip_peer = cfg->SkipPeerID;
			} else if (common_skip_peer != cfg->SkipPeerID) {
				common_skip_peer = -1;
			}
		}

		if (dirty_ids.is_empty()) {
			continue;
		}

		// Commit LastSentValue and clear dirty bits even if no peer is ready yet
		// (peers that become ready later receive the full snapshot).
		node->_reliable_version++;
		if (node->_ready_peers.is_empty()) {
			for (int idx : dirty_ids) {
				const StringName &key = node->_sync_data_on_change_sorting[idx];
				CompositeNode::DataSynchronizationSettings *cfg = node->_sync_data_on_change.getptr(key);
				const CompositeNode::DataValue *dv = node->_data.getptr(key);
				cfg->LastSentValue = dv ? dv->Value : Variant();
				cfg->Dirty = false;
				cfg->SkipPeerID = -1;
			}
			continue;
		}

		node_record.clear();
		node_record.resize(11); // [u16 record_len, u32 net_id, u32 version, u8 dirty_count]
		encode_uint32(node->_composite_ID, node_record.ptrw() + 2);
		encode_uint32(node->_reliable_version, node_record.ptrw() + 6);
		node_record.set(10, static_cast<uint8_t>(MIN(dirty_ids.size(), static_cast<uint32_t>(255))));
		int offset = 11;

		for (int idx : dirty_ids) {
			const StringName &key = node->_sync_data_on_change_sorting[idx];
			CompositeNode::DataSynchronizationSettings *cfg = node->_sync_data_on_change.getptr(key);
			const CompositeNode::DataValue *dv = node->_data.getptr(key);
			const Variant cur_val = dv ? dv->Value : Variant();

			node_record.append(static_cast<uint8_t>(cfg->DataID));
			offset += 1;
			if (node->_linear_movement_with_velocity.has(key)) {
				node_record.resize(node_record.size() + 4);
				encode_float(now_gametime, node_record.ptrw() + offset);
				offset += 4;
			}
			offset += CompositeNode::_encodeDataToPackage(cur_val, node_record, offset, cfg->SyncType);

			cfg->LastSentValue = cur_val;
			cfg->Dirty = false;
			cfg->SkipPeerID = -1;
		}
		encode_uint16(static_cast<uint16_t>(node_record.size() - 2), node_record.ptrw());

		const bool all_peers_ready = (common_skip_peer == -1) && _staging_peers.is_empty() && (node->_ready_peers.size() == total_peers);
		if (all_peers_ready) {
			if (broadcast_node_count > 0 && broadcast_buf.size() + node_record.size() > MAX_BATCH_PAYLOAD_BYTES) {
				flush_broadcast();
			}
			if (broadcast_node_count == 0) {
				broadcast_buf.resize(3);
				broadcast_buf.set(0, PKT_RELIABLE_BATCH);
				encode_uint16(0, broadcast_buf.ptrw() + 1);
			}
			const int prev_size = broadcast_buf.size();
			broadcast_buf.resize(prev_size + node_record.size());
			memcpy(broadcast_buf.ptrw() + prev_size, node_record.ptr(), node_record.size());
			broadcast_node_count++;
			_cur_entity_updates += total_peers;
			_record_entity_bytes(node->_composite_ID, node_record.size() * static_cast<int>(total_peers));
		} else {
			for (int peer_id : node->_ready_peers) {
				if (peer_id == common_skip_peer || !_peer_states.has(peer_id) || _staging_peers.has(peer_id)) {
					continue;
				}
				PeerReliableBatch &batch = per_peer_batches[peer_id];
				if (batch.node_count > 0 && batch.buf.size() + node_record.size() > MAX_BATCH_PAYLOAD_BYTES) {
					flush_peer_batch(peer_id, batch);
				}
				if (batch.node_count == 0) {
					batch.buf.resize(3);
					batch.buf.set(0, PKT_RELIABLE_BATCH);
					encode_uint16(0, batch.buf.ptrw() + 1);
				}
				const int prev_size = batch.buf.size();
				batch.buf.resize(prev_size + node_record.size());
				memcpy(batch.buf.ptrw() + prev_size, node_record.ptr(), node_record.size());
				batch.node_count++;
				_cur_entity_updates++;
				_record_entity_bytes(node->_composite_ID, node_record.size());
			}
		}
	}

	flush_broadcast();
	for (KeyValue<int, PeerReliableBatch> &E : per_peer_batches) {
		flush_peer_batch(E.key, E.value);
	}
}

static Vector3 _get_relevancy_world_position(CompositeNode *p_node) {
	if (Node3D *pos_node = p_node->get_relevancy_position_node(); pos_node != nullptr && pos_node->is_inside_tree()) {
		return pos_node->get_global_position();
	}
	return p_node->get_global_position();
}

CompositeReplicationSystem::RelevancyTier CompositeReplicationSystem::_evaluate_relevancy(CompositeNode *p_node, int p_peer_id, bool &r_just_entered, bool p_update_paused_state) {
	r_just_entered = false;
	if (p_node->_relevancy_mode == CompositeNode::RELEVANCY_ALWAYS) {
		return TIER_FULL;
	}
	CompositeNode *viewer = nullptr;
	if (HashMap<int, CompositeNode *>::Iterator it = _peer_viewers.find(p_peer_id)) {
		viewer = it->value;
	}
	if (viewer == nullptr || !viewer->is_inside_tree() || !p_node->is_inside_tree()) {
		return TIER_FULL;
	}

	PeerReplicationState *pstate = p_update_paused_state ? _peer_states.getptr(p_peer_id) : nullptr;
	const bool was_paused = (pstate != nullptr) && pstate->spatial_paused_nodes.has(p_node->_composite_ID);

	CompositeNode *target = p_node;
	for (int hop = 0; hop < 4; hop++) {
		const Variant owner_var = target->GetData(SNAME("OwnerID"));
		if (owner_var.get_type() == Variant::NIL) {
			break;
		}
		const uint32_t owner_id = static_cast<uint32_t>(static_cast<int64_t>(owner_var));
		if (owner_id == CompositeNode::INVALID_ID) {
			break;
		}
		if (owner_id == viewer->_composite_ID) {
			if (was_paused && pstate != nullptr) {
				pstate->spatial_paused_nodes.erase(p_node->_composite_ID);
				r_just_entered = true;
			}
			return TIER_FULL;
		}
		CompositeNode *owner_node = get_node_by_id(owner_id);
		if (owner_node == nullptr || !owner_node->is_inside_tree() || owner_node == target) {
			break;
		}
		target = owner_node;
	}

	const Variant viewer_area = viewer->GetData(SNAME("InsidePhysicsAreaID"));
	const Variant node_area = target->GetData(SNAME("InsidePhysicsAreaID"));
	if (viewer_area.get_type() != Variant::NIL && node_area.get_type() != Variant::NIL) {
		const int va = static_cast<int>(viewer_area);
		const int na = static_cast<int>(node_area);
		if (va != 0 && va == na) {
			if (was_paused && pstate != nullptr) {
				pstate->spatial_paused_nodes.erase(p_node->_composite_ID);
				r_just_entered = true;
			}
			return TIER_FULL;
		}
	}

	const float dist_sq = _get_relevancy_world_position(viewer).distance_squared_to(_get_relevancy_world_position(target));
	const float full_sq = p_node->_relevancy_full_rate_radius * p_node->_relevancy_full_rate_radius;
	const float low_sq = p_node->_relevancy_low_rate_radius * p_node->_relevancy_low_rate_radius;

	if (dist_sq < full_sq) {
		if (was_paused && pstate != nullptr) {
			pstate->spatial_paused_nodes.erase(p_node->_composite_ID);
			r_just_entered = true;
		}
		return TIER_FULL;
	}
	if (dist_sq < low_sq) {
		if (was_paused && pstate != nullptr) {
			pstate->spatial_paused_nodes.erase(p_node->_composite_ID);
			r_just_entered = true;
		}
		return TIER_LOW;
	}
	if (pstate != nullptr) {
		pstate->spatial_paused_nodes.insert(p_node->_composite_ID);
	}
	return TIER_PAUSED;
}

void CompositeReplicationSystem::_tick_periodic_tier(bool p_high_freq) {
	if (_authoritative_periodic_nodes.is_empty() || _peer_states.is_empty()) {
		return;
	}
	GodotProfileFunction();

	const uint8_t freq_tier = p_high_freq ? 1 : 0;
	const uint32_t tier_tick = p_high_freq ? _high_freq_tick : _low_freq_tick;
	const float now_gametime = CompositeNode::GameTime();

	struct PeerUnreliableBatch {
		PackedByteArray buf;
		uint16_t node_count = 0;
	};
	HashMap<int, PeerUnreliableBatch> peer_batches;

	auto flush_peer_unreliable = [&](int p_peer_id, PeerUnreliableBatch &r_batch) {
		if (r_batch.node_count == 0) {
			return;
		}
		PeerReplicationState *pstate = _peer_states.getptr(p_peer_id);
		if (pstate == nullptr) {
			r_batch.buf.clear();
			r_batch.node_count = 0;
			return;
		}
		pstate->unreliable_seq++;
		encode_uint16(pstate->unreliable_seq, r_batch.buf.ptrw() + 1);
		encode_float(now_gametime, r_batch.buf.ptrw() + 3);
		encode_uint16(r_batch.node_count, r_batch.buf.ptrw() + 7);
		_send_raw(p_peer_id, r_batch.buf, MultiplayerPeer::TRANSFER_MODE_UNRELIABLE, CommunicationLineSystem::CHANNEL_UNRELIABLE_STATE);
		r_batch.buf.clear();
		r_batch.node_count = 0;
	};

	auto append_record_to_peer = [&](int p_peer_id, uint32_t p_net_id, const PackedByteArray &p_rec) {
		PeerUnreliableBatch &batch = peer_batches[p_peer_id];
		if (batch.node_count > 0 && batch.buf.size() + p_rec.size() > MAX_BATCH_PAYLOAD_BYTES) {
			flush_peer_unreliable(p_peer_id, batch);
		}
		if (batch.node_count == 0) {
			batch.buf.resize(9); // [u8 type, u16 seq, f32 gametime, u16 node_count]
			batch.buf.set(0, PKT_UNRELIABLE_BATCH);
		}
		const int prev = batch.buf.size();
		batch.buf.resize(prev + p_rec.size());
		memcpy(batch.buf.ptrw() + prev, p_rec.ptr(), p_rec.size());
		batch.node_count++;
		_cur_entity_updates++;
		_record_entity_bytes(p_net_id, p_rec.size());
	};

	PackedByteArray record;

	for (CompositeNode *node : _authoritative_periodic_nodes) {
		if (node == nullptr || !node->IsAuthority() || node->_composite_ID == CompositeNode::INVALID_ID || node->_ready_peers.is_empty()) {
			continue;
		}

		Vector<CompositeNode::DataSynchronizationSettings> &props = p_high_freq ? node->_sync_data_high_freq : node->_sync_data_low_freq;
		if (props.is_empty()) {
			continue;
		}

		const int prop_count = props.size();
		const int mask_bytes = (prop_count + 7) / 8;

		if (node->_relevancy_mode == CompositeNode::RELEVANCY_ALWAYS) {
			// Build once for all ready peers.
			bool any_dirty = false;
			for (int i = 0; i < prop_count; i++) {
				if (!props[i].Paused && props[i].Dirty) {
					any_dirty = true;
					break;
				}
			}
			if (!any_dirty) {
				continue;
			}

			record.clear();
			record.resize(7 + mask_bytes); // [u16 record_len, u32 net_id, u8 freq_tier, mask...]
			encode_uint32(node->_composite_ID, record.ptrw() + 2);
			record.set(6, freq_tier);
			memset(record.ptrw() + 7, 0, mask_bytes);
			int offset = 7 + mask_bytes;
			int encoded_count = 0;

			for (int i = 0; i < prop_count; i++) {
				CompositeNode::DataSynchronizationSettings &setting = props.write[i];
				if (setting.Paused || !setting.Dirty) {
					continue;
				}
				const CompositeNode::DataValue *dv = node->_data.getptr(setting.DataName);
				const Variant cur_val = dv ? dv->Value : Variant();
				if (CompositeNode::_values_equal_for_sync(cur_val, setting.LastSentValue, setting.SyncType)) {
					setting.Dirty = false;
					continue;
				}
				const int byte_idx = 7 + (i / 8);
				record.set(byte_idx, record[byte_idx] | static_cast<uint8_t>(1 << (i % 8)));
				offset += CompositeNode::_encodeDataToPackage(cur_val, record, offset, setting.SyncType);
				setting.LastSentValue = cur_val;
				setting.Dirty = false;
				encoded_count++;
			}

			if (encoded_count == 0) {
				continue;
			}
			encode_uint16(static_cast<uint16_t>(record.size() - 2), record.ptrw());

			for (int peer_id : node->_ready_peers) {
				if (_peer_states.has(peer_id) && !_staging_peers.has(peer_id)) {
					append_record_to_peer(peer_id, node->_composite_ID, record);
				}
			}
		} else {
			// RELEVANCY_SPATIAL: evaluate per ready peer.
			const uint64_t spatial_key = make_spatial_key(node->_composite_ID, p_high_freq);
			for (int peer_id : node->_ready_peers) {
				if (_staging_peers.has(peer_id)) {
					continue;
				}
				PeerReplicationState *pstate = _peer_states.getptr(peer_id);
				if (pstate == nullptr) {
					continue;
				}
				bool just_entered = false;
				const RelevancyTier tier = _evaluate_relevancy(node, peer_id, just_entered);
				if (tier == TIER_PAUSED) {
					continue;
				}
				if (tier == TIER_LOW && !just_entered && ((tier_tick + (node->_composite_ID & 3U)) % 4U) != 0) {
					continue;
				}

				uint32_t last_sent_tick = 0;
				if (uint32_t *lt = pstate->spatial_last_sent_tick.getptr(spatial_key)) {
					last_sent_tick = *lt;
				}

				uint32_t max_tick_seen = last_sent_tick;
				record.clear();
				record.resize(7 + mask_bytes); // [u16 record_len, u32 net_id, u8 freq_tier, mask...]
				encode_uint32(node->_composite_ID, record.ptrw() + 2);
				record.set(6, freq_tier);
				memset(record.ptrw() + 7, 0, mask_bytes);
				int offset = 7 + mask_bytes;
				int encoded_count = 0;

				for (int i = 0; i < prop_count; i++) {
					const CompositeNode::DataSynchronizationSettings &setting = props[i];
					if (setting.Paused) {
						continue;
					}
					if (!just_entered && setting.ChangeTick <= last_sent_tick) {
						continue;
					}
					const CompositeNode::DataValue *dv = node->_data.getptr(setting.DataName);
					if (dv == nullptr || dv->Value.get_type() == Variant::NIL) {
						continue;
					}
					const int byte_idx = 7 + (i / 8);
					record.set(byte_idx, record[byte_idx] | static_cast<uint8_t>(1 << (i % 8)));
					offset += CompositeNode::_encodeDataToPackage(dv->Value, record, offset, setting.SyncType);
					max_tick_seen = MAX(max_tick_seen, setting.ChangeTick);
					encoded_count++;
				}

				if (encoded_count > 0) {
					encode_uint16(static_cast<uint16_t>(record.size() - 2), record.ptrw());
					pstate->spatial_last_sent_tick.insert(spatial_key, max_tick_seen);
					append_record_to_peer(peer_id, node->_composite_ID, record);
				}
			}

			// Keep LastSentValue current so subsequent SetData epsilon checks work accurately.
			for (int i = 0; i < prop_count; i++) {
				CompositeNode::DataSynchronizationSettings &setting = props.write[i];
				if (setting.Dirty) {
					const CompositeNode::DataValue *dv = node->_data.getptr(setting.DataName);
					setting.LastSentValue = dv ? dv->Value : Variant();
					setting.Dirty = false;
				}
			}
		}
	}

	for (KeyValue<int, PeerUnreliableBatch> &E : peer_batches) {
		flush_peer_unreliable(E.key, E.value);
	}
}

void CompositeReplicationSystem::_flush_unreliable_rpc_batch_for_peer(int p_peer_id, PeerReplicationState &r_state) {
	if (r_state.unreliable_rpc_count == 0 || r_state.unreliable_rpc_batch.is_empty()) {
		return;
	}
	PackedByteArray pkt;
	pkt.resize(3 + r_state.unreliable_rpc_batch.size());
	pkt.set(0, PKT_UNRELIABLE_RPC_BATCH);
	encode_uint16(r_state.unreliable_rpc_count, pkt.ptrw() + 1);
	memcpy(pkt.ptrw() + 3, r_state.unreliable_rpc_batch.ptr(), r_state.unreliable_rpc_batch.size());

	r_state.unreliable_rpc_batch.clear();
	r_state.unreliable_rpc_count = 0;

	_send_raw(p_peer_id, pkt, MultiplayerPeer::TRANSFER_MODE_UNRELIABLE, CommunicationLineSystem::CHANNEL_UNRELIABLE_STATE);
}

void CompositeReplicationSystem::_flush_unreliable_rpc_batches() {
	for (KeyValue<int, PeerReplicationState> &E : _peer_states) {
		if (E.value.unreliable_rpc_count > 0) {
			_flush_unreliable_rpc_batch_for_peer(E.key, E.value);
		}
	}
}

void CompositeReplicationSystem::set_peer_staging(int p_peer_id, bool p_staging) {
	if (_singleton == nullptr || p_peer_id <= 0) {
		return;
	}
	if (p_staging) {
		_singleton->_staging_peers.insert(p_peer_id);
	} else {
		_singleton->_staging_peers.erase(p_peer_id);
	}
}

bool CompositeReplicationSystem::is_peer_staging(int p_peer_id) {
	if (_singleton == nullptr || p_peer_id <= 0) {
		return false;
	}
	return _singleton->_staging_peers.has(p_peer_id);
}

PackedByteArray CompositeReplicationSystem::build_baseline_snapshot() {
	if (_singleton == nullptr) {
		return PackedByteArray();
	}
	// Commit any pending OnChange deltas for active peers so _reliable_version is up to date.
	_singleton->_flush_reliable_batches();

	LocalVector<CompositeNode *> nodes;
	nodes.reserve(_singleton->_nodes_by_id.size());
	for (const KeyValue<uint32_t, CompositeNode *> &E : _singleton->_nodes_by_id) {
		if (E.value != nullptr && E.value->_composite_ID != CompositeNode::INVALID_ID) {
			nodes.push_back(E.value);
		}
	}
	nodes.sort_custom<NodeNetIDAscending>();
	return _singleton->_build_nodes_snapshot_payload(nodes);
}

void CompositeReplicationSystem::send_late_join_snapshot(int p_peer_id, const PackedByteArray &p_spawn_table, const PackedByteArray &p_baseline_snapshot) {
	if (_singleton == nullptr || _singleton->_cls == nullptr || p_peer_id <= 0) {
		return;
	}
	if (!_singleton->_peer_states.has(p_peer_id)) {
		_singleton->_staging_peers.erase(p_peer_id);
		return;
	}

	const uint32_t spawn_uncompressed_size = static_cast<uint32_t>(p_spawn_table.size());
	PackedByteArray spawn_compressed;
	if (spawn_uncompressed_size > 0) {
		const Compression::Mode mode = Compression::MODE_FASTLZ;
		spawn_compressed.resize(Compression::get_max_compressed_buffer_size(spawn_uncompressed_size, mode));
		int res = Compression::compress(spawn_compressed.ptrw(), p_spawn_table.ptr(), spawn_uncompressed_size, mode);
		res = res >= 0 ? res : 0;
		spawn_compressed.resize(res);
	}

	Ref<StreamPeerBuffer> pkt;
	pkt.instantiate();
	pkt->put_u8(PKT_WORLD_SNAPSHOT);
	pkt->put_u8(1); // is_full_baseline
	pkt->put_u32(spawn_uncompressed_size);
	pkt->put_u32(static_cast<uint32_t>(spawn_compressed.size()));
	if (!spawn_compressed.is_empty()) {
		pkt->put_data(spawn_compressed.ptr(), spawn_compressed.size());
	}
	pkt->put_u32(static_cast<uint32_t>(p_baseline_snapshot.size()));
	if (!p_baseline_snapshot.is_empty()) {
		pkt->put_data(p_baseline_snapshot.ptr(), p_baseline_snapshot.size());
	}

	const PackedByteArray bytes = pkt->get_data_array();
	_singleton->_send_raw(p_peer_id, bytes, MultiplayerPeer::TRANSFER_MODE_RELIABLE, CommunicationLineSystem::CHANNEL_RELIABLE_BULK);

	_singleton->_staging_peers.erase(p_peer_id);

	// Mark peer ready on every live CompositeNode now covered by the baseline snapshot.
	LocalVector<ObjectID> newly_ready_auth;
	newly_ready_auth.reserve(_singleton->_nodes_by_id.size());
	for (const KeyValue<uint32_t, CompositeNode *> &E : _singleton->_nodes_by_id) {
		CompositeNode *node = E.value;
		if (node == nullptr) {
			continue;
		}
		const bool already_ready = node->_ready_peers.has(p_peer_id);
		node->_mark_peer_ready(p_peer_id);
		if (!already_ready && node->IsAuthority()) {
			newly_ready_auth.push_back(node->get_instance_id());
		}
	}
	for (const ObjectID &oid : newly_ready_auth) {
		if (CompositeNode *node = Object::cast_to<CompositeNode>(ObjectDB::get_instance(oid))) {
			node->emit_signal(SNAME("PeerReady"), p_peer_id);
		}
	}
}

void CompositeReplicationSystem::begin_client_late_join() {
	if (_singleton == nullptr) {
		return;
	}
	_singleton->_client_awaiting_baseline_snapshot = true;
	_singleton->_has_pending_late_join_bundle = false;
	_singleton->_pending_late_join_spawn_table.clear();
	_singleton->_pending_late_join_snapshot.clear();
	_singleton->_deferred_post_snapshot_packets.clear();
	_singleton->_pending_ready_to_send.clear();
	_singleton->_pending_announces_by_path.clear();
	_singleton->_pending_packets_by_net_id.clear();
}

void CompositeReplicationSystem::cancel_client_late_join() {
	if (_singleton == nullptr) {
		return;
	}
	_singleton->_client_awaiting_baseline_snapshot = false;
	_singleton->_has_pending_late_join_bundle = false;
	_singleton->_pending_late_join_spawn_table.clear();
	_singleton->_pending_late_join_snapshot.clear();
	_singleton->_deferred_post_snapshot_packets.clear();
}

bool CompositeReplicationSystem::has_pending_late_join_bundle() {
	return _singleton != nullptr && _singleton->_has_pending_late_join_bundle;
}

Dictionary CompositeReplicationSystem::take_pending_late_join_bundle() {
	Dictionary out;
	if (_singleton == nullptr || !_singleton->_has_pending_late_join_bundle) {
		return out;
	}
	out["spawn_table"] = _singleton->_pending_late_join_spawn_table;
	out["snapshot"] = _singleton->_pending_late_join_snapshot;
	_singleton->_pending_late_join_spawn_table.clear();
	_singleton->_pending_late_join_snapshot.clear();
	_singleton->_has_pending_late_join_bundle = false;
	return out;
}

void CompositeReplicationSystem::apply_baseline_snapshot(const PackedByteArray &p_snapshot_bytes) {
	if (_singleton == nullptr) {
		return;
	}
	_singleton->_apply_nodes_snapshot_payload(p_snapshot_bytes);
	_singleton->_client_awaiting_baseline_snapshot = false;
}

void CompositeReplicationSystem::flush_deferred_post_snapshot_packets() {
	if (_singleton == nullptr || _singleton->_deferred_post_snapshot_packets.is_empty()) {
		return;
	}
	LocalVector<BufferedPacket> packets = std::move(_singleton->_deferred_post_snapshot_packets);
	_singleton->_deferred_post_snapshot_packets.clear();
	for (const BufferedPacket &bp : packets) {
		Ref<StreamPeerBuffer> buf;
		buf.instantiate();
		buf->set_data_array(bp.data);
		_singleton->on_packet_received(bp.from_peer_id, bp.packet_type, buf);
	}
}

PackedByteArray CompositeReplicationSystem::_build_nodes_snapshot_payload(const LocalVector<CompositeNode *> &p_nodes) {
	GodotProfileFunction();
	Ref<StreamPeerBuffer> raw;
	raw.instantiate();
	raw->put_float(CompositeNode::GameTime());
	raw->put_u32(static_cast<uint32_t>(Engine::get_singleton()->get_physics_frames()));
	raw->put_u32(p_nodes.size());

	Ref<StreamPeerBuffer> rec_buf;
	rec_buf.instantiate();
	for (CompositeNode *node : p_nodes) {
		rec_buf->clear();
		node->_serialize_snapshot_to_buffer(rec_buf);
		const PackedByteArray rec_bytes = rec_buf->get_data_array();
		raw->put_u32(static_cast<uint32_t>(rec_bytes.size()));
		if (!rec_bytes.is_empty()) {
			raw->put_data(rec_bytes.ptr(), rec_bytes.size());
		}
	}

	const PackedByteArray uncompressed = raw->get_data_array();
	const uint32_t uncompressed_size = static_cast<uint32_t>(uncompressed.size());
	PackedByteArray compressed;
	if (uncompressed_size > 0) {
		const Compression::Mode mode = Compression::MODE_FASTLZ;
		compressed.resize(Compression::get_max_compressed_buffer_size(uncompressed_size, mode));
		int res = Compression::compress(compressed.ptrw(), uncompressed.ptr(), uncompressed_size, mode);
		res = res >= 0 ? res : 0;
		compressed.resize(res);
	}

	Ref<StreamPeerBuffer> out;
	out.instantiate();
	out->put_u32(uncompressed_size);
	out->put_u32(static_cast<uint32_t>(compressed.size()));
	if (!compressed.is_empty()) {
		out->put_data(compressed.ptr(), compressed.size());
	}
	return out->get_data_array();
}

void CompositeReplicationSystem::_send_batch_snapshot(const LocalVector<CompositeNode *> &p_nodes, int p_peer_id) {
	if (_cls == nullptr || p_nodes.is_empty() || !_peer_states.has(p_peer_id) || _staging_peers.has(p_peer_id)) {
		return;
	}
	_flush_announces_for_peer(p_peer_id);
	const PackedByteArray payload = _build_nodes_snapshot_payload(p_nodes);
	Ref<StreamPeerBuffer> pkt;
	pkt.instantiate();
	pkt->put_u8(PKT_WORLD_SNAPSHOT);
	pkt->put_u8(0); // non-baseline batch snapshot
	pkt->put_u32(static_cast<uint32_t>(payload.size()));
	if (!payload.is_empty()) {
		pkt->put_data(payload.ptr(), payload.size());
	}
	const PackedByteArray bytes = pkt->get_data_array();
	_send_raw(p_peer_id, bytes, MultiplayerPeer::TRANSFER_MODE_RELIABLE, CommunicationLineSystem::CHANNEL_RELIABLE_BULK);
	if (p_nodes.size() == 1 && p_nodes[0] != nullptr) {
		_record_entity_bytes(p_nodes[0]->_composite_ID, bytes.size());
	}
}

void CompositeReplicationSystem::send_single_node_snapshot(CompositeNode *p_node, int p_peer_id) {
	if (p_node == nullptr) {
		return;
	}
	LocalVector<CompositeNode *> list;
	list.push_back(p_node);
	_send_batch_snapshot(list, p_peer_id);
}

void CompositeReplicationSystem::_apply_nodes_snapshot_payload(const PackedByteArray &p_payload) {
	GodotProfileFunction();
	if (p_payload.size() < 8) {
		return;
	}
	Ref<StreamPeerBuffer> outer;
	outer.instantiate();
	outer->set_data_array(p_payload);
	const uint32_t uncompressed_size = outer->get_u32();
	const uint32_t compressed_size = outer->get_u32();
	if (uncompressed_size == 0 || compressed_size == 0 || static_cast<uint32_t>(outer->get_available_bytes()) < compressed_size) {
		return;
	}
	PackedByteArray compressed;
	compressed.resize(compressed_size);
	outer->get_data(compressed.ptrw(), compressed_size);

	PackedByteArray uncompressed;
	uncompressed.resize(uncompressed_size);
	const int res = Compression::decompress(uncompressed.ptrw(), uncompressed_size, compressed.ptr(), compressed_size, Compression::MODE_FASTLZ);
	if (res < 12) {
		print_error("CompositeReplicationSystem::_apply_nodes_snapshot_payload: FastLZ decompression failed.");
		return;
	}
	uncompressed.resize(res);

	Ref<StreamPeerBuffer> buf;
	buf.instantiate();
	buf->set_data_array(uncompressed);

	const float server_gametime = buf->get_float();
	const uint32_t _server_physics_frame = buf->get_u32();
	(void)_server_physics_frame;
	const uint32_t node_count = buf->get_u32();
	const float delta_since_sent = CompositeNode::GameTime() - server_gametime;

	struct HookBlob {
		StringName name;
		PackedByteArray data;
	};
	struct SnapshotApplyNode {
		ObjectID node_obj_id;
		int32_t authority_id = -1;
		bool should_fire_init_authority = false;
		bool should_emit_peer_ready = false;
		Vector<StringName> updated_data_names;
		Vector<StringName> linear_movement_names;
		Vector<Ref<SynchronizedArray>> populated_arrays;
		Vector<HookBlob> hook_blobs;
	};

	LocalVector<SnapshotApplyNode> applied_nodes;
	applied_nodes.reserve(node_count);

	// Pass 1: Silent bind & populate across every node before any callback fires.
	for (uint32_t n = 0; n < node_count; n++) {
		if (buf->get_available_bytes() < 4) {
			break;
		}
		const uint32_t rec_len = buf->get_u32();
		if (static_cast<uint32_t>(buf->get_available_bytes()) < rec_len) {
			break;
		}
		const int rec_end = buf->get_position() + static_cast<int>(rec_len);

		const uint32_t net_id = buf->get_u32();
		const int32_t authority_id = buf->get_32();
		const uint32_t version = buf->get_u32();
		const String path_str = buf->get_string();
		const StringName path_key(path_str);

		CompositeNode *node = get_node_by_id(net_id);
		if (node == nullptr && path_key != StringName()) {
			if (HashMap<StringName, CompositeNode *>::Iterator it = _nodes_by_path.find(path_key)) {
				node = it->value;
			}
		}
		if (node == nullptr) {
			buf->seek(rec_end);
			continue;
		}

		// Bind NetID silently.
		if (net_id != CompositeNode::INVALID_ID && node->_composite_ID != net_id) {
			const uint32_t old_id = node->_composite_ID;
			node->_composite_ID = net_id;
			if (old_id != CompositeNode::INVALID_ID) {
				if (HashMap<uint32_t, CompositeNode *>::Iterator it = _nodes_by_id.find(old_id); it && it->value == node) {
					_nodes_by_id.erase(old_id);
				}
			}
			_nodes_by_id.insert(net_id, node);
		}

		SnapshotApplyNode entry;
		entry.node_obj_id = node->get_instance_id();
		entry.authority_id = authority_id;

		if (authority_id != -1) {
			const bool was_ready = node->_ready_peers.has(authority_id);
			node->_mark_peer_ready(authority_id);
			entry.should_emit_peer_ready = !was_ready;
			if (!node->_authority_initialized || node->_initialized_authority_id != authority_id) {
				node->_authority_initialized = true;
				node->_initialized_authority_id = authority_id;
				node->_is_authority = (authority_id == node->GetLocalMultiplayerID());
				node->_has_recv_low_seq = false;
				node->_has_recv_high_seq = false;
				if (node->_is_authority && (!node->_sync_data_low_freq.is_empty() || !node->_sync_data_high_freq.is_empty())) {
					register_periodic_node(node);
				}
				entry.should_fire_init_authority = true;
			}
		}

		// Decode data sections silently.
		if (buf->get_position() + 4 <= rec_end) {
			const uint32_t data_bytes_len = buf->get_u32();
			PackedByteArray data_bytes;
			if (data_bytes_len > 0 && buf->get_position() + static_cast<int>(data_bytes_len) <= rec_end) {
				data_bytes.resize(data_bytes_len);
				buf->get_data(data_bytes.ptrw(), data_bytes_len);

				int offset = 0;
				auto decode_section = [&](int local_count, bool check_version, const auto &getter_name, const auto &getter_type) -> bool {
					if (offset + 2 > data_bytes.size()) {
						return false;
					}
					const int remote_count = static_cast<int>(decode_uint16(data_bytes.ptr() + offset));
					offset += 2;
					const int mask_bytes = (remote_count + 7) / 8;
					if (offset + mask_bytes > data_bytes.size() || remote_count != local_count) {
						return false;
					}
					const int mask_start = offset;
					offset += mask_bytes;
					for (int i = 0; i < local_count; i++) {
						const uint8_t mask_byte = data_bytes[mask_start + (i / 8)];
						if ((mask_byte & (1 << (i % 8))) == 0) {
							continue;
						}
						const StringName name = getter_name(i);
						const CompositeNode::DataSynchronizationType dtype = getter_type(i);
						const int val_size = CompositeNode::_get_encoded_size(dtype);
						if (offset + val_size > data_bytes.size()) {
							return false;
						}
						if (check_version) {
							if (static_cast<uint32_t>(i) < node->_on_change_recv_version.size() && node->_on_change_recv_version[i] > version) {
								offset += val_size;
								continue;
							}
							if (static_cast<uint32_t>(i) >= node->_on_change_recv_version.size()) {
								node->_on_change_recv_version.resize_initialized(i + 1);
							}
							node->_on_change_recv_version[i] = version;
						}
						offset += node->_setDataFromPackage(name, data_bytes, offset, dtype, true);
						entry.updated_data_names.push_back(name);
						if (node->_linear_movement_with_velocity.has(name)) {
							entry.linear_movement_names.push_back(name);
						}
					}
					return true;
				};

				if (decode_section(
							node->_sync_data_on_change_sorting.size(), true,
							[&](int i) { return node->_sync_data_on_change_sorting[i]; },
							[&](int i) { return node->_sync_data_on_change.getptr(node->_sync_data_on_change_sorting[i])->SyncType; })) {
					if (decode_section(
								node->_sync_data_high_freq.size(), false,
								[&](int i) { return node->_sync_data_high_freq[i].DataName; },
								[&](int i) { return node->_sync_data_high_freq[i].SyncType; })) {
						decode_section(
								node->_sync_data_low_freq.size(), false,
								[&](int i) { return node->_sync_data_low_freq[i].DataName; },
								[&](int i) { return node->_sync_data_low_freq[i].SyncType; });
					}
				}
			}
		}

		// Decode SynchronizedArrays silently.
		if (buf->get_position() + 1 <= rec_end) {
			const uint8_t array_count = buf->get_u8();
			for (uint8_t a = 0; a < array_count && buf->get_position() < rec_end; a++) {
				const StringName arr_name(buf->get_string());
				Ref<SynchronizedArray> target_arr;
				for (int i = 0; i < node->_sync_arrays.size(); i++) {
					if (node->_sync_arrays[i].Name == arr_name) {
						target_arr = node->_sync_arrays[i].ArrayRef;
						break;
					}
				}
				if (target_arr.is_valid()) {
					target_arr->populate_silent_from_snapshot(buf);
					entry.populated_arrays.push_back(target_arr);
				} else if (buf->get_position() + 2 <= rec_end) {
					const uint16_t skip_count = buf->get_u16();
					for (uint16_t s = 0; s < skip_count && buf->get_position() < rec_end; s++) {
						buf->get_var();
					}
				}
			}
		}

		// Read SnapshotHook blobs for Pass 2d.
		if (buf->get_position() + 1 <= rec_end) {
			const uint8_t hook_count = buf->get_u8();
			for (uint8_t h = 0; h < hook_count && buf->get_position() < rec_end; h++) {
				const StringName hook_name(buf->get_string());
				if (buf->get_position() + 4 > rec_end) {
					break;
				}
				const uint32_t blob_len = buf->get_u32();
				PackedByteArray blob;
				if (blob_len > 0 && buf->get_position() + static_cast<int>(blob_len) <= rec_end) {
					blob.resize(blob_len);
					buf->get_data(blob.ptrw(), blob_len);
					entry.hook_blobs.push_back({ hook_name, blob });
				}
			}
		}

		buf->seek(rec_end);
		applied_nodes.push_back(std::move(entry));
	}

	// Pass 2a: Fire init_authority & PeerReady across all nodes.
	for (const SnapshotApplyNode &entry : applied_nodes) {
		CompositeNode *node = Object::cast_to<CompositeNode>(ObjectDB::get_instance(entry.node_obj_id));
		if (node == nullptr) {
			continue;
		}
		if (entry.should_fire_init_authority) {
			Array params;
			params.append(entry.authority_id);
			node->CallCallbacks(SNAME("init_authority"), params);
		}
		node = Object::cast_to<CompositeNode>(ObjectDB::get_instance(entry.node_obj_id));
		if (node != nullptr && entry.should_emit_peer_ready) {
			node->emit_signal(SNAME("PeerReady"), entry.authority_id);
		}
	}

	// Pass 2b: Extrapolate linear movement and fire DataUpdatedCallbacks.
	for (const SnapshotApplyNode &entry : applied_nodes) {
		CompositeNode *node = Object::cast_to<CompositeNode>(ObjectDB::get_instance(entry.node_obj_id));
		if (node == nullptr) {
			continue;
		}
		if (delta_since_sent > 0.0f) {
			for (const StringName &lin_name : entry.linear_movement_names) {
				node->_extrapolate_linear_movement_silent(lin_name, delta_since_sent);
			}
		}
		for (const StringName &data_name : entry.updated_data_names) {
			node = Object::cast_to<CompositeNode>(ObjectDB::get_instance(entry.node_obj_id));
			if (node == nullptr) {
				break;
			}
			node->_fire_data_updated_callbacks(data_name);
		}
	}

	// Pass 2c: Emit SynchronizedArray Added events.
	for (const SnapshotApplyNode &entry : applied_nodes) {
		if (ObjectDB::get_instance(entry.node_obj_id) == nullptr) {
			continue;
		}
		for (const Ref<SynchronizedArray> &arr : entry.populated_arrays) {
			if (arr.is_valid()) {
				arr->emit_all_added_after_snapshot();
			}
		}
	}

	// Pass 2d: Invoke custom SnapshotHook deserializers.
	for (const SnapshotApplyNode &entry : applied_nodes) {
		CompositeNode *node = Object::cast_to<CompositeNode>(ObjectDB::get_instance(entry.node_obj_id));
		if (node == nullptr) {
			continue;
		}
		for (const HookBlob &hb : entry.hook_blobs) {
			node = Object::cast_to<CompositeNode>(ObjectDB::get_instance(entry.node_obj_id));
			if (node == nullptr) {
				break;
			}
			for (int i = 0; i < node->_snapshot_hooks.size(); i++) {
				if (node->_snapshot_hooks[i].Name == hb.name && node->_snapshot_hooks[i].DeserializeCallable.is_valid()) {
					node->_snapshot_hooks[i].DeserializeCallable.call(hb.data);
					break;
				}
			}
		}
	}

	// Pass 2e: PostSnapshotSync callbacks.
	for (const SnapshotApplyNode &entry : applied_nodes) {
		if (CompositeNode *node = Object::cast_to<CompositeNode>(ObjectDB::get_instance(entry.node_obj_id))) {
			node->CallCallbacks(SNAME("PostSnapshotSync"), Array());
		}
	}

	// Pass 2f: Drain any packets buffered per NetID before nodes bound.
	for (const SnapshotApplyNode &entry : applied_nodes) {
		if (CompositeNode *node = Object::cast_to<CompositeNode>(ObjectDB::get_instance(entry.node_obj_id))) {
			_drain_buffered_packets(node);
		}
	}
}

void CompositeReplicationSystem::send_net_rpc(CompositeNode *p_node, uint8_t p_rpc_id, const Array &p_params,
		MultiplayerPeer::TransferMode p_mode, int p_target_peer_id, int p_exclude_peer_id) {
	GodotProfileFunction();
	if (_cls == nullptr || !_cls->has_multiplayer_peer() || p_node == nullptr || p_node->_composite_ID == CompositeNode::INVALID_ID) {
		return;
	}
	if (p_rpc_id >= p_node->_net_rpcs.size()) {
		return;
	}
	const CompositeNode::NetRPCDefinition &def = p_node->_net_rpcs[p_rpc_id];
	ERR_FAIL_COND_MSG(p_params.size() != def.Parameters.size(),
			vformat("CompositeNode::CallNetRPC '%s': expected %d params, got %d.", def.Name, def.Parameters.size(), p_params.size()));

	// Collect target peers.
	LocalVector<int> targets;
	if (p_target_peer_id > 0) {
		if (_peer_states.has(p_target_peer_id) && !_staging_peers.has(p_target_peer_id)) {
			targets.push_back(p_target_peer_id);
		}
	} else {
		for (int pid : p_node->_ready_peers) {
			if (pid == p_exclude_peer_id || !_peer_states.has(pid) || _staging_peers.has(pid)) {
				continue;
			}
			if (p_mode == MultiplayerPeer::TRANSFER_MODE_UNRELIABLE && p_node->_relevancy_mode == CompositeNode::RELEVANCY_SPATIAL) {
				bool dummy_entered = false;
				const RelevancyTier tier = _evaluate_relevancy(p_node, pid, dummy_entered, false);
				if (tier == TIER_PAUSED) {
					continue;
				}
			}
			targets.push_back(pid);
		}
	}
	if (targets.is_empty()) {
		return;
	}

	if (p_mode == MultiplayerPeer::TRANSFER_MODE_UNRELIABLE) {
		// Encode payload once, then append into each target peer's unreliable RPC batch.
		Ref<StreamPeerBuffer> payload_buf;
		payload_buf.instantiate();
		for (int i = 0; i < def.Parameters.size(); i++) {
			if (def.Parameters[i] == CommunicationLine::None) {
				continue;
			}
			CommunicationLine::write_param_to_buffer(payload_buf.ptr(), def.Parameters[i], p_params[i]);
		}
		const PackedByteArray payload = payload_buf->get_data_array();
		const int entry_size = 7 + payload.size(); // u32 net_id + u8 rpc_id + u16 payload_len + payload

		// If a single unreliable RPC exceeds batch headroom, send it directly as its own packet.
		if (3 + entry_size > MAX_BATCH_PAYLOAD_BYTES) {
			PackedByteArray single_pkt;
			single_pkt.resize(3 + entry_size);
			single_pkt.set(0, PKT_UNRELIABLE_RPC_BATCH);
			encode_uint16(1, single_pkt.ptrw() + 1);
			encode_uint32(p_node->_composite_ID, single_pkt.ptrw() + 3);
			single_pkt.set(7, p_rpc_id);
			encode_uint16(static_cast<uint16_t>(payload.size()), single_pkt.ptrw() + 8);
			if (!payload.is_empty()) {
				memcpy(single_pkt.ptrw() + 10, payload.ptr(), payload.size());
			}
			for (int pid : targets) {
				_send_raw(pid, single_pkt, MultiplayerPeer::TRANSFER_MODE_UNRELIABLE, CommunicationLineSystem::CHANNEL_UNRELIABLE_STATE);
				_cur_entity_updates++;
				_record_entity_bytes(p_node->_composite_ID, single_pkt.size());
			}
			return;
		}

		for (int pid : targets) {
			PeerReplicationState *pstate = _peer_states.getptr(pid);
			if (pstate == nullptr) {
				continue;
			}
			if (pstate->unreliable_rpc_count > 0 && 3 + static_cast<int>(pstate->unreliable_rpc_batch.size()) + entry_size > MAX_BATCH_PAYLOAD_BYTES) {
				_flush_unreliable_rpc_batch_for_peer(pid, *pstate);
			}
			const uint32_t old_size = pstate->unreliable_rpc_batch.size();
			pstate->unreliable_rpc_batch.resize(old_size + entry_size);
			uint8_t *dst = pstate->unreliable_rpc_batch.ptr() + old_size;
			encode_uint32(p_node->_composite_ID, dst);
			dst[4] = p_rpc_id;
			encode_uint16(static_cast<uint16_t>(payload.size()), dst + 5);
			if (!payload.is_empty()) {
				memcpy(dst + 7, payload.ptr(), payload.size());
			}
			pstate->unreliable_rpc_count++;
			_cur_entity_updates++;
			_record_entity_bytes(p_node->_composite_ID, entry_size);
		}
		_schedule_deferred_flush();
		return;
	}

	// Reliable NetRPC: flush pending reliable OnChange deltas first to preserve causal ordering.
	if (!_dirty_reliable_nodes.is_empty()) {
		_flush_reliable_batches();
	}

	Ref<StreamPeerBuffer> pkt;
	pkt.instantiate();
	pkt->put_u8(PKT_RPC);
	pkt->put_u32(p_node->_composite_ID);
	pkt->put_u8(p_rpc_id);
	for (int i = 0; i < def.Parameters.size(); i++) {
		if (def.Parameters[i] == CommunicationLine::None) {
			continue;
		}
		CommunicationLine::write_param_to_buffer(pkt.ptr(), def.Parameters[i], p_params[i]);
	}
	const PackedByteArray bytes = pkt->get_data_array();
	for (int pid : targets) {
		_flush_announces_for_peer(pid);
		_send_raw(pid, bytes, MultiplayerPeer::TRANSFER_MODE_RELIABLE, CommunicationLineSystem::CHANNEL_RELIABLE_CONTROL);
		_record_entity_bytes(p_node->_composite_ID, bytes.size());
	}
}

Ref<FutureValue> CompositeReplicationSystem::send_net_rpc_expect_answer(CompositeNode *p_node, uint8_t p_rpc_id, const Array &p_params,
		CommunicationLine::ParamType p_answer_type, int p_target_peer_id) {
	GodotProfileFunction();
	Ref<FutureValue> future = memnew(FutureValue);
	if (_cls == nullptr || !_cls->has_multiplayer_peer() || p_node == nullptr || p_node->_composite_ID == CompositeNode::INVALID_ID || !_peer_states.has(p_target_peer_id)) {
		future->set_value(Variant());
		return future;
	}
	if (p_rpc_id >= p_node->_net_rpcs.size()) {
		future->set_value(Variant());
		return future;
	}
	const CompositeNode::NetRPCDefinition &def = p_node->_net_rpcs[p_rpc_id];
	if (p_params.size() != def.Parameters.size()) {
		print_error(vformat("CompositeNode::CallNetRPCExpectAnswer '%s': expected %d params, got %d.", def.Name, def.Parameters.size(), p_params.size()));
		future->set_value(Variant());
		return future;
	}

	if (!_dirty_reliable_nodes.is_empty()) {
		_flush_reliable_batches();
	}
	_flush_announces_for_peer(p_target_peer_id);

	const uint16_t call_id = _next_call_id++;
	Ref<StreamPeerBuffer> pkt;
	pkt.instantiate();
	pkt->put_u8(PKT_RPC_EXPECT_ANSWER);
	pkt->put_u32(p_node->_composite_ID);
	pkt->put_u8(p_rpc_id);
	pkt->put_u16(call_id);
	for (int i = 0; i < def.Parameters.size(); i++) {
		if (def.Parameters[i] == CommunicationLine::None) {
			continue;
		}
		CommunicationLine::write_param_to_buffer(pkt.ptr(), def.Parameters[i], p_params[i]);
	}

	PendingAnswerCall pending;
	pending.call_id = call_id;
	pending.target_peer_id = p_target_peer_id;
	pending.sent_time_ms = OS::get_singleton()->get_ticks_msec();
	pending.is_net_rpc = true;
	pending.expected_answer = p_answer_type;
	pending.future = future;
	_pending_calls.push_back(pending);

	const PackedByteArray bytes = pkt->get_data_array();
	_send_raw(p_target_peer_id, bytes, MultiplayerPeer::TRANSFER_MODE_RELIABLE, CommunicationLineSystem::CHANNEL_RELIABLE_CONTROL);
	_record_entity_bytes(p_node->_composite_ID, bytes.size());
	return future;
}

Ref<FutureValue> CompositeReplicationSystem::send_call_authority_func(CompositeNode *p_node, const StringName &p_func_name, const Array &p_params, bool p_expect_answer) {
	GodotProfileFunction();
	Ref<FutureValue> future;
	if (p_expect_answer) {
		future = memnew(FutureValue);
	}
	if (_cls == nullptr || !_cls->has_multiplayer_peer() || p_node == nullptr || p_node->_composite_ID == CompositeNode::INVALID_ID) {
		if (future.is_valid()) {
			future->set_value(Variant());
		}
		return future;
	}

	int target_peer_id = p_node->GetAuthorityID();
	if (target_peer_id <= 0) {
		target_peer_id = _cls->get_server_id();
	}
	if (!_peer_states.has(target_peer_id)) {
		if (future.is_valid()) {
			future->set_value(Variant());
		}
		return future;
	}

	Ref<StreamPeerBuffer> pkt;
	pkt.instantiate();
	pkt->put_u8(PKT_CALL_AUTHORITY_FUNC);
	pkt->put_u32(p_node->_composite_ID);
	pkt->put_u8(p_expect_answer ? 1 : 0);
	if (p_expect_answer) {
		const uint16_t call_id = _next_call_id++;
		pkt->put_u16(call_id);
		PendingAnswerCall pending;
		pending.call_id = call_id;
		pending.target_peer_id = target_peer_id;
		pending.sent_time_ms = OS::get_singleton()->get_ticks_msec();
		pending.is_net_rpc = false;
		pending.expected_answer = CommunicationLine::VariantType;
		pending.future = future;
		_pending_calls.push_back(pending);
	}
	pkt->put_string(String(p_func_name));
	pkt->put_var(p_params);

	const PackedByteArray bytes = pkt->get_data_array();
	_send_raw(target_peer_id, bytes, MultiplayerPeer::TRANSFER_MODE_RELIABLE, CommunicationLineSystem::CHANNEL_RELIABLE_CONTROL);
	_record_entity_bytes(p_node->_composite_ID, bytes.size());
	return future;
}

void CompositeReplicationSystem::send_authority_set_data(CompositeNode *p_node, uint8_t p_data_id, const Variant &p_value) {
	GodotProfileFunction();
	if (_cls == nullptr || !_cls->has_multiplayer_peer() || p_node == nullptr || p_node->_composite_ID == CompositeNode::INVALID_ID) {
		return;
	}
	int target_peer_id = p_node->GetAuthorityID();
	if (target_peer_id <= 0) {
		target_peer_id = _cls->get_server_id();
	}
	if (!_peer_states.has(target_peer_id)) {
		return;
	}

	Ref<StreamPeerBuffer> pkt;
	pkt.instantiate();
	pkt->put_u8(PKT_AUTHORITY_SET_DATA);
	pkt->put_u32(p_node->_composite_ID);
	pkt->put_u8(p_data_id);
	pkt->put_var(p_value);

	const PackedByteArray bytes = pkt->get_data_array();
	_send_raw(target_peer_id, bytes, MultiplayerPeer::TRANSFER_MODE_RELIABLE, CommunicationLineSystem::CHANNEL_RELIABLE_CONTROL);
	_record_entity_bytes(p_node->_composite_ID, bytes.size());
}

void CompositeReplicationSystem::send_sync_array_op(CompositeNode *p_node, uint8_t p_array_id, SyncArrayOp p_op, int p_target_peer_id, const PackedByteArray &p_payload) {
	GodotProfileFunction();
	if (_cls == nullptr || !_cls->has_multiplayer_peer() || p_node == nullptr || p_node->_composite_ID == CompositeNode::INVALID_ID) {
		return;
	}

	LocalVector<int> targets;
	if (p_target_peer_id > 0) {
		if (_peer_states.has(p_target_peer_id) && !_staging_peers.has(p_target_peer_id)) {
			targets.push_back(p_target_peer_id);
		}
	} else {
		for (int pid : p_node->_ready_peers) {
			if (_peer_states.has(pid) && !_staging_peers.has(pid)) {
				targets.push_back(pid);
			}
		}
	}
	if (targets.is_empty()) {
		return;
	}

	if (!_dirty_reliable_nodes.is_empty()) {
		_flush_reliable_batches();
	}

	PackedByteArray pkt;
	pkt.resize(7 + p_payload.size());
	pkt.set(0, PKT_SYNC_ARRAY_OP);
	encode_uint32(p_node->_composite_ID, pkt.ptrw() + 1);
	pkt.set(5, p_array_id);
	pkt.set(6, static_cast<uint8_t>(p_op));
	if (!p_payload.is_empty()) {
		memcpy(pkt.ptrw() + 7, p_payload.ptr(), p_payload.size());
	}

	for (int pid : targets) {
		_flush_announces_for_peer(pid);
		_send_raw(pid, pkt, MultiplayerPeer::TRANSFER_MODE_RELIABLE, CommunicationLineSystem::CHANNEL_RELIABLE_CONTROL);
		_record_entity_bytes(p_node->_composite_ID, pkt.size());
	}
}

void CompositeReplicationSystem::_process_pending_calls(uint64_t p_now_ms) {
	if (_pending_calls.is_empty()) {
		return;
	}
	LocalVector<Ref<FutureValue>> timed_out;
	for (uint32_t i = _pending_calls.size(); i > 0; i--) {
		if (p_now_ms - _pending_calls[i - 1].sent_time_ms > PENDING_CALL_TIMEOUT_MS) {
			print_error(vformat("CompositeReplicationSystem: pending call_id %d to peer %d timed out after %d ms.",
					_pending_calls[i - 1].call_id, _pending_calls[i - 1].target_peer_id,
					static_cast<int>(p_now_ms - _pending_calls[i - 1].sent_time_ms)));
			timed_out.push_back(_pending_calls[i - 1].future);
			_pending_calls.remove_at(i - 1);
		}
	}
	for (const Ref<FutureValue> &f : timed_out) {
		if (f.is_valid()) {
			f->set_value(Variant());
		}
	}
}

void CompositeReplicationSystem::_on_client_node_ready(CompositeNode *p_node, int p_peer_id) {
	if (p_node == nullptr || !_peer_states.has(p_peer_id) || _staging_peers.has(p_peer_id)) {
		return;
	}
	const bool already_ready = p_node->_ready_peers.has(p_peer_id);
	p_node->_mark_peer_ready(p_peer_id);

	send_single_node_snapshot(p_node, p_peer_id);
	if (p_node->IsAuthority() && !already_ready) {
		p_node->emit_signal(SNAME("PeerReady"), p_peer_id);
	}
}

void CompositeReplicationSystem::_bind_client_node(CompositeNode *p_node, uint32_t p_net_id, int32_t p_authority_id) {
	if (p_node == nullptr) {
		return;
	}
	if (p_net_id != CompositeNode::INVALID_ID && p_node->_composite_ID != p_net_id) {
		const uint32_t old_id = p_node->_composite_ID;
		p_node->_composite_ID = p_net_id;
		if (old_id != CompositeNode::INVALID_ID) {
			if (HashMap<uint32_t, CompositeNode *>::Iterator it = _nodes_by_id.find(old_id); it && it->value == p_node) {
				_nodes_by_id.erase(old_id);
			}
		}
		_nodes_by_id.insert(p_net_id, p_node);
	}
	if (p_authority_id != -1) {
		const bool was_ready = p_node->_ready_peers.has(p_authority_id);
		p_node->_mark_peer_ready(p_authority_id);
		p_node->init_authority(p_authority_id);
		if (!was_ready) {
			p_node->emit_signal(SNAME("PeerReady"), p_authority_id);
		}
	}
	_drain_buffered_packets(p_node);
}

void CompositeReplicationSystem::_buffer_packet_for_net_id(uint32_t p_net_id, uint8_t p_pkt_type, int p_from_peer_id, Ref<StreamPeerBuffer> &p_buf) {
	LocalVector<BufferedPacket> &queue = _pending_packets_by_net_id[p_net_id];
	if (queue.size() >= 64) {
		return;
	}
	BufferedPacket bp;
	bp.packet_type = p_pkt_type;
	bp.from_peer_id = p_from_peer_id;
	const int remaining = p_buf->get_available_bytes();
	if (remaining > 0) {
		bp.data.resize(remaining);
		p_buf->get_data(bp.data.ptrw(), remaining);
	}
	queue.push_back(std::move(bp));
}

void CompositeReplicationSystem::_drain_buffered_packets(CompositeNode *p_node) {
	if (p_node == nullptr || p_node->_composite_ID == CompositeNode::INVALID_ID) {
		return;
	}
	LocalVector<BufferedPacket> *queue = _pending_packets_by_net_id.getptr(p_node->_composite_ID);
	if (queue == nullptr || queue->is_empty()) {
		return;
	}
	LocalVector<BufferedPacket> items = std::move(*queue);
	_pending_packets_by_net_id.erase(p_node->_composite_ID);

	for (const BufferedPacket &bp : items) {
		Ref<StreamPeerBuffer> buf;
		buf.instantiate();
		PackedByteArray full;
		full.resize(4 + bp.data.size());
		encode_uint32(p_node->_composite_ID, full.ptrw());
		if (!bp.data.is_empty()) {
			memcpy(full.ptrw() + 4, bp.data.ptr(), bp.data.size());
		}
		buf->set_data_array(full);
		on_packet_received(bp.from_peer_id, bp.packet_type, buf);
	}
}

void CompositeReplicationSystem::on_packet_received(int p_from_peer_id, uint8_t p_packet_type, Ref<StreamPeerBuffer> &p_buf) {
	GodotProfileFunction();
	const PacketType ptype = static_cast<PacketType>(p_packet_type);
	if (_client_awaiting_baseline_snapshot) {
		if (ptype == PKT_WORLD_SNAPSHOT) {
			_handle_world_snapshot(p_from_peer_id, p_buf);
			return;
		}
		if (ptype == PKT_UNRELIABLE_BATCH || ptype == PKT_UNRELIABLE_RPC_BATCH) {
			return;
		}
		if (ptype != PKT_RPC_ANSWER && ptype != PKT_CALL_AUTHORITY_ANSWER) {
			BufferedPacket bp;
			bp.packet_type = p_packet_type;
			bp.from_peer_id = p_from_peer_id;
			const int remaining = p_buf->get_available_bytes();
			if (remaining > 0) {
				bp.data.resize(remaining);
				p_buf->get_data(bp.data.ptrw(), remaining);
			}
			_deferred_post_snapshot_packets.push_back(std::move(bp));
			return;
		}
	}

	switch (ptype) {
		case PKT_RELIABLE_BATCH:
			_handle_reliable_batch(p_from_peer_id, p_buf);
			break;
		case PKT_UNRELIABLE_BATCH:
			_handle_unreliable_batch(p_from_peer_id, p_buf);
			break;
		case PKT_UNRELIABLE_RPC_BATCH:
			_handle_unreliable_rpc_batch(p_from_peer_id, p_buf);
			break;
		case PKT_RPC:
			_handle_rpc(p_from_peer_id, false, p_buf);
			break;
		case PKT_RPC_EXPECT_ANSWER:
			_handle_rpc(p_from_peer_id, true, p_buf);
			break;
		case PKT_RPC_ANSWER:
			_handle_rpc_answer(p_from_peer_id, p_buf);
			break;
		case PKT_WORLD_SNAPSHOT:
			_handle_world_snapshot(p_from_peer_id, p_buf);
			break;
		case PKT_NODE_ANNOUNCE_BATCH:
			_handle_node_announce_batch(p_from_peer_id, p_buf);
			break;
		case PKT_NODE_AUTHORITY:
			_handle_node_authority(p_from_peer_id, p_buf);
			break;
		case PKT_NODE_READY_BATCH:
			_handle_node_ready_batch(p_from_peer_id, p_buf);
			break;
		case PKT_CALL_AUTHORITY_FUNC:
			_handle_call_authority_func(p_from_peer_id, p_buf);
			break;
		case PKT_CALL_AUTHORITY_ANSWER:
			_handle_call_authority_answer(p_from_peer_id, p_buf);
			break;
		case PKT_AUTHORITY_SET_DATA:
			_handle_authority_set_data(p_from_peer_id, p_buf);
			break;
		case PKT_SYNC_ARRAY_OP:
			_handle_sync_array_op(p_from_peer_id, p_buf);
			break;
		default:
			print_error(vformat("CompositeReplicationSystem: unknown packet type %d from peer %d.", p_packet_type, p_from_peer_id));
			break;
	}
}

void CompositeReplicationSystem::_handle_reliable_batch(int p_from_peer_id, Ref<StreamPeerBuffer> &p_buf) {
	if (p_buf->get_available_bytes() < 2) {
		return;
	}
	const uint16_t node_count = p_buf->get_u16();
	const PackedByteArray raw = p_buf->get_data_array();

	for (uint16_t n = 0; n < node_count; n++) {
		if (p_buf->get_available_bytes() < 2) {
			return;
		}
		const uint16_t record_len = p_buf->get_u16();
		if (p_buf->get_available_bytes() < record_len || record_len < 9) {
			return;
		}
		const int record_end = p_buf->get_position() + record_len;
		const uint32_t net_id = p_buf->get_u32();
		const uint32_t version = p_buf->get_u32();
		const uint8_t dirty_count = p_buf->get_u8();

		CompositeNode *node = get_node_by_id(net_id);
		if (node == nullptr) {
			p_buf->seek(record_end);
			continue;
		}

		for (uint8_t d = 0; d < dirty_count; d++) {
			if (p_buf->get_position() >= record_end) {
				break;
			}
			const uint8_t data_id = p_buf->get_u8();
			if (data_id >= node->_sync_data_on_change_sorting.size()) {
				print_error(vformat("CompositeReplicationSystem::_handle_reliable_batch: invalid data_id %d on '%s'.", data_id, node->get_name()));
				break;
			}
			const StringName &data_name = node->_sync_data_on_change_sorting[data_id];
			const CompositeNode::DataSynchronizationSettings *cfg = node->_sync_data_on_change.getptr(data_name);
			if (cfg == nullptr) {
				break;
			}

			const bool has_linear = node->_linear_movement_with_velocity.has(data_name);
			float delta = 0.0f;
			if (has_linear) {
				if (p_buf->get_position() + 4 > record_end) {
					break;
				}
				delta = CompositeNode::GameTime() - p_buf->get_float();
			}

			const int val_size = CompositeNode::_get_encoded_size(cfg->SyncType);
			if (p_buf->get_position() + val_size > record_end) {
				break;
			}
			const int pos = p_buf->get_position();
			if (static_cast<uint32_t>(data_id) >= node->_on_change_recv_version.size()) {
				node->_on_change_recv_version.resize_initialized(data_id + 1);
			}
			node->_on_change_recv_version[data_id] = MAX(node->_on_change_recv_version[data_id], version);

			const int consumed = node->_setDataFromPackage(data_name, raw, pos, cfg->SyncType, has_linear && delta > 0.0f);
			p_buf->seek(pos + consumed);

			if (has_linear && delta > 0.0f) {
				if (const StringName *vel_name = node->_linear_movement_with_velocity.getptr(data_name)) {
					node->_updateDataWithLinearMovement(data_name, *vel_name, delta);
				}
			}
		}
		p_buf->seek(record_end);
	}
}

void CompositeReplicationSystem::_handle_unreliable_batch(int p_from_peer_id, Ref<StreamPeerBuffer> &p_buf) {
	if (p_buf->get_available_bytes() < 8) {
		return;
	}
	const uint16_t seq = p_buf->get_u16();
	const float sent_gametime = p_buf->get_float();
	const uint16_t node_count = p_buf->get_u16();
	const float delta_since_sent = CompositeNode::GameTime() - sent_gametime;
	const PackedByteArray raw = p_buf->get_data_array();

	for (uint16_t n = 0; n < node_count; n++) {
		if (p_buf->get_available_bytes() < 2) {
			return;
		}
		const uint16_t record_len = p_buf->get_u16();
		if (p_buf->get_available_bytes() < record_len || record_len < 5) {
			return;
		}
		const int record_end = p_buf->get_position() + record_len;
		const uint32_t net_id = p_buf->get_u32();
		const uint8_t freq_tier = p_buf->get_u8();

		CompositeNode *node = get_node_by_id(net_id);
		if (node == nullptr) {
			p_buf->seek(record_end);
			continue;
		}

		const Vector<CompositeNode::DataSynchronizationSettings> &props =
				(freq_tier == 1) ? node->_sync_data_high_freq : node->_sync_data_low_freq;
		const int prop_count = props.size();
		const int mask_bytes = (prop_count + 7) / 8;
		if (p_buf->get_position() + mask_bytes > record_end) {
			p_buf->seek(record_end);
			continue;
		}

		const int mask_pos = p_buf->get_position();
		p_buf->seek(mask_pos + mask_bytes);

		bool &has_seq = (freq_tier == 1) ? node->_has_recv_high_seq : node->_has_recv_low_seq;
		uint16_t &last_seq = (freq_tier == 1) ? node->_last_recv_high_seq : node->_last_recv_low_seq;
		const bool stale = has_seq && static_cast<int16_t>(seq - last_seq) <= 0;
		if (stale) {
			p_buf->seek(record_end);
			continue;
		}
		has_seq = true;
		last_seq = seq;

		node->_temp_stringnames.clear();
		for (int i = 0; i < prop_count; i++) {
			const uint8_t mask_byte = raw[mask_pos + (i / 8)];
			if ((mask_byte & (1 << (i % 8))) == 0) {
				continue;
			}
			const int val_size = CompositeNode::_get_encoded_size(props[i].SyncType);
			if (p_buf->get_position() + val_size > record_end) {
				break;
			}
			const int cur_pos = p_buf->get_position();
			const bool skip_cb = (delta_since_sent > 0.0f) && node->_linear_movement_with_velocity.has(props[i].DataName);
			const int consumed = node->_setDataFromPackage(props[i].DataName, raw, cur_pos, props[i].SyncType, skip_cb);
			p_buf->seek(cur_pos + consumed);
			if (skip_cb) {
				node->_temp_stringnames.append(props[i].DataName);
			}
		}

		if (delta_since_sent > 0.0f) {
			for (const StringName &data_name : node->_temp_stringnames) {
				if (const StringName *vel_name = node->_linear_movement_with_velocity.getptr(data_name)) {
					node->_updateDataWithLinearMovement(data_name, *vel_name, delta_since_sent);
				}
			}
		}
		p_buf->seek(record_end);
	}
}

void CompositeReplicationSystem::_handle_unreliable_rpc_batch(int p_from_peer_id, Ref<StreamPeerBuffer> &p_buf) {
	if (p_buf->get_available_bytes() < 2) {
		return;
	}
	const uint16_t count = p_buf->get_u16();
	for (uint16_t i = 0; i < count; i++) {
		if (p_buf->get_available_bytes() < 7) {
			return;
		}
		const uint32_t net_id = p_buf->get_u32();
		const uint8_t rpc_id = p_buf->get_u8();
		const uint16_t payload_len = p_buf->get_u16();
		if (p_buf->get_available_bytes() < payload_len) {
			return;
		}
		const int payload_start = p_buf->get_position();
		const int next_entry_pos = payload_start + payload_len;

		CompositeNode *node = get_node_by_id(net_id);
		if (node != nullptr && rpc_id < node->_net_rpcs.size()) {
			const CompositeNode::NetRPCDefinition &def = node->_net_rpcs[rpc_id];
			Vector<Variant> params;
			params.push_back(p_from_peer_id);
			for (int p = 0; p < def.Parameters.size(); p++) {
				if (def.Parameters[p] == CommunicationLine::None) {
					continue;
				}
				params.push_back(CommunicationLine::read_param_from_buffer(p_buf.ptr(), def.Parameters[p]));
			}
			LocalVector<const Variant *> args;
			args.resize(params.size());
			for (int p = 0; p < params.size(); p++) {
				args[p] = &params.ptr()[p];
			}
			Variant ret;
			Callable::CallError ce;
			def.FunctionCallable.callp(args.ptr(), params.size(), ret, ce);
			if (ce.error != Callable::CallError::CALL_OK) {
				print_error(vformat("CompositeReplicationSystem::UnreliableRPC '%s' call_error: %s",
						def.Name, Variant::get_callable_error_text(def.FunctionCallable, args.ptr(), params.size(), ce)));
			}
		}

		p_buf->seek(next_entry_pos);
	}
}

void CompositeReplicationSystem::_handle_rpc(int p_from_peer_id, bool p_expect_answer, Ref<StreamPeerBuffer> &p_buf) {
	if (p_buf->get_available_bytes() < 5) {
		return;
	}
	const uint32_t net_id = p_buf->get_u32();
	CompositeNode *node = get_node_by_id(net_id);
	if (node == nullptr) {
		_buffer_packet_for_net_id(net_id, p_expect_answer ? PKT_RPC_EXPECT_ANSWER : PKT_RPC, p_from_peer_id, p_buf);
		return;
	}

	const uint8_t rpc_id = p_buf->get_u8();
	uint16_t call_id = 0;
	if (p_expect_answer) {
		if (p_buf->get_available_bytes() < 2) {
			return;
		}
		call_id = p_buf->get_u16();
	}

	if (rpc_id >= node->_net_rpcs.size()) {
		print_error(vformat("CompositeReplicationSystem::_handle_rpc: invalid rpc_id %d on '%s'.", rpc_id, node->get_name()));
		if (p_expect_answer) {
			_send_rpc_answer(p_from_peer_id, call_id, CommunicationLine::None, Variant());
		}
		return;
	}

	const CompositeNode::NetRPCDefinition &def = node->_net_rpcs[rpc_id];
	Vector<Variant> params;
	params.push_back(p_from_peer_id);
	for (int p = 0; p < def.Parameters.size(); p++) {
		if (def.Parameters[p] == CommunicationLine::None) {
			continue;
		}
		params.push_back(CommunicationLine::read_param_from_buffer(p_buf.ptr(), def.Parameters[p]));
	}

	LocalVector<const Variant *> args;
	args.resize(params.size());
	for (int p = 0; p < params.size(); p++) {
		args[p] = &params.ptr()[p];
	}

	Variant ret;
	Callable::CallError ce;
	def.FunctionCallable.callp(args.ptr(), params.size(), ret, ce);
	if (ce.error != Callable::CallError::CALL_OK) {
		print_error(vformat("CompositeReplicationSystem::RPC '%s' call_error: %s",
				def.Name, Variant::get_callable_error_text(def.FunctionCallable, args.ptr(), params.size(), ce)));
	}

	if (p_expect_answer) {
		Object *function_state = ret.get_type() == Variant::OBJECT ? ret.get_validated_object() : nullptr;
		if (function_state != nullptr && function_state->is_class("GDScriptFunctionState")) {
			function_state->connect("completed",
					callable_mp(this, &CompositeReplicationSystem::_send_rpc_answer_deferred)
							.bind(p_from_peer_id, static_cast<int>(call_id), static_cast<int>(def.ExpectedAnswer)),
					Object::CONNECT_ONE_SHOT);
		} else {
			_send_rpc_answer(p_from_peer_id, call_id, def.ExpectedAnswer, ret);
		}
	}
}

void CompositeReplicationSystem::_send_rpc_answer(int p_to_peer_id, uint16_t p_call_id, CommunicationLine::ParamType p_answer_type, const Variant &p_answer) {
	if (!_peer_states.has(p_to_peer_id)) {
		return;
	}
	Ref<StreamPeerBuffer> pkt;
	pkt.instantiate();
	pkt->put_u8(PKT_RPC_ANSWER);
	pkt->put_u16(p_call_id);
	CommunicationLine::write_param_to_buffer(pkt.ptr(), p_answer_type, p_answer);
	_send_raw(p_to_peer_id, pkt->get_data_array(), MultiplayerPeer::TRANSFER_MODE_RELIABLE, CommunicationLineSystem::CHANNEL_RELIABLE_CONTROL);
}

void CompositeReplicationSystem::_send_rpc_answer_deferred(const Variant &p_answer, int p_to_peer_id, int p_call_id, int p_answer_type) {
	_send_rpc_answer(p_to_peer_id, static_cast<uint16_t>(p_call_id), static_cast<CommunicationLine::ParamType>(p_answer_type), p_answer);
}

void CompositeReplicationSystem::_handle_rpc_answer(int p_from_peer_id, Ref<StreamPeerBuffer> &p_buf) {
	if (p_buf->get_available_bytes() < 2) {
		return;
	}
	const uint16_t call_id = p_buf->get_u16();
	for (uint32_t i = 0; i < _pending_calls.size(); i++) {
		if (_pending_calls[i].is_net_rpc && _pending_calls[i].call_id == call_id) {
			const CommunicationLine::ParamType answer_type = _pending_calls[i].expected_answer;
			Ref<FutureValue> future = _pending_calls[i].future;
			_pending_calls.remove_at(i);
			const Variant val = CommunicationLine::read_param_from_buffer(p_buf.ptr(), answer_type);
			if (future.is_valid()) {
				future->set_value(val);
			}
			return;
		}
	}
}

void CompositeReplicationSystem::_handle_world_snapshot(int p_from_peer_id, Ref<StreamPeerBuffer> &p_buf) {
	if (p_buf->get_available_bytes() < 5) {
		return;
	}
	const int start_pos = p_buf->get_position();
	const uint8_t is_full_baseline = p_buf->get_u8();
	if (is_full_baseline != 0) {
		if (p_buf->get_available_bytes() < 8) {
			return;
		}
		const uint32_t spawn_uncompressed_size = p_buf->get_u32();
		const uint32_t spawn_compressed_size = p_buf->get_u32();
		PackedByteArray spawn_table;
		if (spawn_compressed_size > 0 && static_cast<uint32_t>(p_buf->get_available_bytes()) >= spawn_compressed_size) {
			PackedByteArray spawn_compressed;
			spawn_compressed.resize(spawn_compressed_size);
			p_buf->get_data(spawn_compressed.ptrw(), spawn_compressed_size);
			if (spawn_uncompressed_size > 0) {
				spawn_table.resize(spawn_uncompressed_size);
				const int res = Compression::decompress(spawn_table.ptrw(), spawn_uncompressed_size, spawn_compressed.ptr(), spawn_compressed_size, Compression::MODE_FASTLZ);
				spawn_table.resize(res >= 0 ? res : 0);
			}
		}
		PackedByteArray snapshot_bytes;
		if (p_buf->get_available_bytes() >= 4) {
			const uint32_t snap_len = p_buf->get_u32();
			if (snap_len > 0 && static_cast<uint32_t>(p_buf->get_available_bytes()) >= snap_len) {
				snapshot_bytes.resize(snap_len);
				p_buf->get_data(snapshot_bytes.ptrw(), snap_len);
			}
		}
		_pending_late_join_spawn_table = spawn_table;
		_pending_late_join_snapshot = snapshot_bytes;
		_has_pending_late_join_bundle = true;
		return;
	}

	if (_client_awaiting_baseline_snapshot) {
		p_buf->seek(start_pos);
		BufferedPacket bp;
		bp.packet_type = PKT_WORLD_SNAPSHOT;
		bp.from_peer_id = p_from_peer_id;
		const int remaining = p_buf->get_available_bytes();
		if (remaining > 0) {
			bp.data.resize(remaining);
			p_buf->get_data(bp.data.ptrw(), remaining);
		}
		_deferred_post_snapshot_packets.push_back(std::move(bp));
		return;
	}

	const uint32_t payload_len = p_buf->get_u32();
	if (payload_len == 0 || static_cast<uint32_t>(p_buf->get_available_bytes()) < payload_len) {
		return;
	}
	PackedByteArray payload;
	payload.resize(payload_len);
	p_buf->get_data(payload.ptrw(), payload_len);
	_apply_nodes_snapshot_payload(payload);
}

void CompositeReplicationSystem::_handle_node_announce_batch(int p_from_peer_id, Ref<StreamPeerBuffer> &p_buf) {
	if (p_buf->get_available_bytes() < 2) {
		return;
	}
	const uint16_t count = p_buf->get_u16();
	for (uint16_t i = 0; i < count; i++) {
		if (p_buf->get_available_bytes() < 8) {
			return;
		}
		const uint32_t net_id = p_buf->get_u32();
		const int32_t authority_id = p_buf->get_32();
		const StringName path_key(p_buf->get_string());

		CompositeNode *node = get_node_by_id(net_id);
		if (node == nullptr && path_key != StringName()) {
			if (HashMap<StringName, CompositeNode *>::Iterator it = _nodes_by_path.find(path_key)) {
				node = it->value;
			}
		}
		if (node != nullptr) {
			_bind_client_node(node, net_id, authority_id);
		} else if (path_key != StringName()) {
			_pending_announces_by_path.insert(path_key, { net_id, authority_id });
		}
	}
}

void CompositeReplicationSystem::_handle_node_authority(int p_from_peer_id, Ref<StreamPeerBuffer> &p_buf) {
	if (p_buf->get_available_bytes() < 8) {
		return;
	}
	const uint32_t net_id = p_buf->get_u32();
	CompositeNode *node = get_node_by_id(net_id);
	if (node == nullptr) {
		_buffer_packet_for_net_id(net_id, PKT_NODE_AUTHORITY, p_from_peer_id, p_buf);
		return;
	}
	const int32_t authority_id = p_buf->get_32();
	_bind_client_node(node, net_id, authority_id);
}

void CompositeReplicationSystem::_handle_node_ready_batch(int p_from_peer_id, Ref<StreamPeerBuffer> &p_buf) {
	if (_cls == nullptr || !_cls->is_server() || _staging_peers.has(p_from_peer_id) || p_buf->get_available_bytes() < 2) {
		return;
	}
	const uint16_t count = p_buf->get_u16();
	LocalVector<CompositeNode *> resolved_nodes;
	LocalVector<ObjectID> newly_ready_auth;
	resolved_nodes.reserve(count);

	for (uint16_t i = 0; i < count; i++) {
		if (p_buf->get_available_bytes() < 4) {
			break;
		}
		const uint32_t known_net_id = p_buf->get_u32();
		const StringName path_key(p_buf->get_string());

		CompositeNode *node = nullptr;
		if (known_net_id != CompositeNode::INVALID_ID) {
			node = get_node_by_id(known_net_id);
		}
		if (node == nullptr && path_key != StringName()) {
			if (HashMap<StringName, CompositeNode *>::Iterator it = _nodes_by_path.find(path_key)) {
				node = it->value;
			}
		}

		if (node != nullptr) {
			const bool already_ready = node->_ready_peers.has(p_from_peer_id);
			node->_mark_peer_ready(p_from_peer_id);
			resolved_nodes.push_back(node);
			if (node->IsAuthority() && !already_ready) {
				newly_ready_auth.push_back(node->get_instance_id());
			}
		} else if (path_key != StringName()) {
			LocalVector<int> &waiting = _pending_client_ready_by_path[path_key];
			bool already = false;
			for (int pid : waiting) {
				if (pid == p_from_peer_id) {
					already = true;
					break;
				}
			}
			if (!already) {
				waiting.push_back(p_from_peer_id);
			}
		}
	}

	if (!resolved_nodes.is_empty()) {
		resolved_nodes.sort_custom<NodeNetIDAscending>();
		_send_batch_snapshot(resolved_nodes, p_from_peer_id);
	}
	for (const ObjectID &oid : newly_ready_auth) {
		if (CompositeNode *node = Object::cast_to<CompositeNode>(ObjectDB::get_instance(oid))) {
			node->emit_signal(SNAME("PeerReady"), p_from_peer_id);
		}
	}
}

void CompositeReplicationSystem::_handle_call_authority_func(int p_from_peer_id, Ref<StreamPeerBuffer> &p_buf) {
	if (p_buf->get_available_bytes() < 5) {
		return;
	}
	const uint32_t net_id = p_buf->get_u32();
	CompositeNode *node = get_node_by_id(net_id);
	if (node == nullptr) {
		const bool expect_answer = p_buf->get_u8() != 0;
		if (expect_answer && p_buf->get_available_bytes() >= 2) {
			const uint16_t call_id = p_buf->get_u16();
			_send_authority_func_answer(p_from_peer_id, call_id, Variant());
		}
		return;
	}

	const bool expect_answer = p_buf->get_u8() != 0;
	uint16_t call_id = 0;
	if (expect_answer) {
		if (p_buf->get_available_bytes() < 2) {
			return;
		}
		call_id = p_buf->get_u16();
	}
	const StringName func_name(p_buf->get_string());
	const Variant params_var = p_buf->get_var();
	const Array params = params_var.get_type() == Variant::ARRAY ? static_cast<Array>(params_var) : Array();

	const Variant ret = node->CallFunction(func_name, params);
	if (expect_answer) {
		Object *function_state = ret.get_type() == Variant::OBJECT ? ret.get_validated_object() : nullptr;
		if (function_state != nullptr && function_state->is_class("GDScriptFunctionState")) {
			function_state->connect("completed",
					callable_mp(this, &CompositeReplicationSystem::_send_authority_func_answer_deferred)
							.bind(p_from_peer_id, static_cast<int>(call_id)),
					Object::CONNECT_ONE_SHOT);
		} else {
			_send_authority_func_answer(p_from_peer_id, call_id, ret);
		}
	}
}

void CompositeReplicationSystem::_send_authority_func_answer(int p_to_peer_id, uint16_t p_call_id, const Variant &p_answer) {
	if (!_peer_states.has(p_to_peer_id)) {
		return;
	}
	Ref<StreamPeerBuffer> pkt;
	pkt.instantiate();
	pkt->put_u8(PKT_CALL_AUTHORITY_ANSWER);
	pkt->put_u16(p_call_id);
	pkt->put_var(p_answer);
	_send_raw(p_to_peer_id, pkt->get_data_array(), MultiplayerPeer::TRANSFER_MODE_RELIABLE, CommunicationLineSystem::CHANNEL_RELIABLE_CONTROL);
}

void CompositeReplicationSystem::_send_authority_func_answer_deferred(const Variant &p_answer, int p_to_peer_id, int p_call_id) {
	_send_authority_func_answer(p_to_peer_id, static_cast<uint16_t>(p_call_id), p_answer);
}

void CompositeReplicationSystem::_handle_call_authority_answer(int p_from_peer_id, Ref<StreamPeerBuffer> &p_buf) {
	if (p_buf->get_available_bytes() < 2) {
		return;
	}
	const uint16_t call_id = p_buf->get_u16();
	for (uint32_t i = 0; i < _pending_calls.size(); i++) {
		if (!_pending_calls[i].is_net_rpc && _pending_calls[i].call_id == call_id) {
			Ref<FutureValue> future = _pending_calls[i].future;
			_pending_calls.remove_at(i);
			const Variant answer = p_buf->get_var();
			if (future.is_valid()) {
				future->set_value(answer);
			}
			return;
		}
	}
}

void CompositeReplicationSystem::_handle_authority_set_data(int p_from_peer_id, Ref<StreamPeerBuffer> &p_buf) {
	if (p_buf->get_available_bytes() < 5) {
		return;
	}
	const uint32_t net_id = p_buf->get_u32();
	CompositeNode *node = get_node_by_id(net_id);
	if (node == nullptr) {
		return;
	}
	const uint8_t data_id = p_buf->get_u8();
	const Variant value = p_buf->get_var();
	node->_authoritySetDataRPC(p_from_peer_id, data_id, value);
}

void CompositeReplicationSystem::_handle_sync_array_op(int p_from_peer_id, Ref<StreamPeerBuffer> &p_buf) {
	if (p_buf->get_available_bytes() < 6) {
		return;
	}
	const uint32_t net_id = p_buf->get_u32();
	CompositeNode *node = get_node_by_id(net_id);
	if (node == nullptr) {
		_buffer_packet_for_net_id(net_id, PKT_SYNC_ARRAY_OP, p_from_peer_id, p_buf);
		return;
	}
	const uint8_t array_id = p_buf->get_u8();
	const SyncArrayOp op = static_cast<SyncArrayOp>(p_buf->get_u8());
	if (array_id >= node->_sync_arrays.size()) {
		print_error(vformat("CompositeReplicationSystem::_handle_sync_array_op: invalid array_id %d on '%s'.", array_id, node->get_name()));
		return;
	}
	Ref<SynchronizedArray> arr = node->_sync_arrays[array_id].ArrayRef;
	if (arr.is_null()) {
		return;
	}

	switch (op) {
		case SYNC_ARRAY_SYNC_ALL: {
			const uint16_t count = p_buf->get_u16();
			const uint32_t uncompressed_size = p_buf->get_u32();
			const uint32_t bytes_len = p_buf->get_u32();
			PackedByteArray bytes;
			if (bytes_len > 0 && static_cast<uint32_t>(p_buf->get_available_bytes()) >= bytes_len) {
				bytes.resize(bytes_len);
				p_buf->get_data(bytes.ptrw(), bytes_len);
			}
			arr->remote_sync_all(p_from_peer_id, count, bytes, static_cast<int>(uncompressed_size));
		} break;
		case SYNC_ARRAY_APPEND: {
			const Variant val = p_buf->get_var();
			arr->remote_append(p_from_peer_id, val);
		} break;
		case SYNC_ARRAY_INSERT: {
			const uint16_t idx = p_buf->get_u16();
			const Variant val = p_buf->get_var();
			arr->remote_insert(p_from_peer_id, idx, val);
		} break;
		case SYNC_ARRAY_REMOVE_AT: {
			const uint16_t idx = p_buf->get_u16();
			arr->remote_remove_at(p_from_peer_id, idx);
		} break;
		case SYNC_ARRAY_CLEAR: {
			arr->remote_clear(p_from_peer_id);
		} break;
		case SYNC_ARRAY_CHANGE_AT: {
			const uint16_t idx = p_buf->get_u16();
			const Variant val = p_buf->get_var();
			arr->remote_change_at(p_from_peer_id, idx, val);
		} break;
	}
}
