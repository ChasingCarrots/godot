#ifndef COMPOSITEREPLICATIONSYSTEM_H
#define COMPOSITEREPLICATIONSYSTEM_H

#include "CommunicationLine.h"
#include "FutureValue.h"
#include "core/io/stream_peer.h"
#include "core/object/object.h"
#include "core/templates/hash_map.h"
#include "core/templates/hash_set.h"
#include "core/templates/local_vector.h"
#include "core/variant/dictionary.h"

class CommunicationLineSystem;
class CompositeNode;

class CompositeReplicationSystem : public Object {
	GDCLASS(CompositeReplicationSystem, Object)

public:
	static constexpr uint8_t PACKET_TYPE_MIN = 160;
	enum PacketType : uint8_t {
		PKT_RELIABLE_BATCH = 160,
		PKT_UNRELIABLE_BATCH = 161,
		PKT_UNRELIABLE_RPC_BATCH = 162,
		PKT_RPC = 163,
		PKT_RPC_EXPECT_ANSWER = 164,
		PKT_RPC_ANSWER = 165,
		PKT_NODE_ANNOUNCE_BATCH = 167,
		PKT_NODE_AUTHORITY = 168,
		PKT_NODE_READY_BATCH = 169,
		PKT_CALL_AUTHORITY_FUNC = 170,
		PKT_CALL_AUTHORITY_ANSWER = 171,
		PKT_AUTHORITY_SET_DATA = 172,
		PKT_SYNC_ARRAY_OP = 173,
		PKT_WORLD_SNAPSHOT = 174,
	};

	enum SyncArrayOp : uint8_t {
		SYNC_ARRAY_SYNC_ALL = 0,
		SYNC_ARRAY_APPEND = 1,
		SYNC_ARRAY_INSERT = 2,
		SYNC_ARRAY_REMOVE_AT = 3,
		SYNC_ARRAY_CLEAR = 4,
		SYNC_ARRAY_CHANGE_AT = 5,
	};

	static constexpr int MAX_BATCH_PAYLOAD_BYTES = 1100;
	static constexpr float LOW_FREQUENCY_INTERVAL = 1.0f / 5.0f;
	static constexpr float HIGH_FREQUENCY_INTERVAL = 1.0f / 20.0f;
	static constexpr uint64_t PENDING_CALL_TIMEOUT_MS = 5000;

protected:
	static void _bind_methods();

private:
	static CompositeReplicationSystem *_singleton;
	CommunicationLineSystem *_cls = nullptr;

	HashMap<uint32_t, CompositeNode *> _nodes_by_id;
	HashMap<StringName, CompositeNode *> _nodes_by_path;
	HashSet<CompositeNode *> _dirty_reliable_nodes;
	HashSet<CompositeNode *> _authoritative_periodic_nodes;

	struct PendingAnnounce {
		uint32_t net_id = 0;
		int32_t authority_id = -1;
	};
	HashMap<StringName, PendingAnnounce> _pending_announces_by_path;

	struct BufferedPacket {
		uint8_t packet_type = 0;
		int from_peer_id = 0;
		PackedByteArray data;
	};
	HashMap<uint32_t, LocalVector<BufferedPacket>> _pending_packets_by_net_id;
	HashMap<StringName, LocalVector<int>> _pending_client_ready_by_path;

	struct NodeReadyRequest {
		uint32_t known_net_id = 0;
		StringName path_key;
	};
	LocalVector<NodeReadyRequest> _pending_ready_to_send;

	struct PendingAnnounceSend {
		uint32_t net_id = 0;
		int32_t authority_id = -1;
		StringName path_key;
	};
	HashMap<int, LocalVector<PendingAnnounceSend>> _pending_announces_to_send;

	struct PeerReplicationState {
		uint16_t unreliable_seq = 0;
		LocalVector<uint8_t> unreliable_rpc_batch;
		uint16_t unreliable_rpc_count = 0;
		HashMap<uint64_t, uint32_t> spatial_last_sent_tick;
		HashSet<uint32_t> spatial_paused_nodes;
	};
	HashMap<int, PeerReplicationState> _peer_states;
	HashSet<int> _staging_peers;

	HashMap<int, CompositeNode *> _peer_viewers;

	bool _client_awaiting_baseline_snapshot = false;
	bool _has_pending_late_join_bundle = false;
	PackedByteArray _pending_late_join_spawn_table;
	PackedByteArray _pending_late_join_snapshot;
	LocalVector<BufferedPacket> _deferred_post_snapshot_packets;

	struct PendingAnswerCall {
		uint16_t call_id = 0;
		int target_peer_id = 0;
		uint64_t sent_time_ms = 0;
		bool is_net_rpc = false;
		CommunicationLine::ParamType expected_answer = CommunicationLine::VariantType;
		Ref<FutureValue> future;
	};
	uint16_t _next_call_id = 1;
	LocalVector<PendingAnswerCall> _pending_calls;

	bool _flush_scheduled = false;
	float _low_freq_accum = 0.0f;
	float _high_freq_accum = 0.0f;
	uint32_t _low_freq_tick = 0;
	uint32_t _high_freq_tick = 0;

	// Rolling 1-second bandwidth telemetry.
	uint64_t _stats_window_start_ms = 0;
	uint64_t _cur_reliable_bytes = 0;
	uint64_t _cur_unreliable_bytes = 0;
	uint64_t _cur_bulk_bytes = 0;
	uint64_t _cur_reliable_packets = 0;
	uint64_t _cur_unreliable_packets = 0;
	uint64_t _cur_entity_updates = 0;
	HashMap<uint32_t, uint64_t> _cur_bytes_by_entity;

	uint64_t _last_reliable_bytes = 0;
	uint64_t _last_unreliable_bytes = 0;
	uint64_t _last_bulk_bytes = 0;
	uint64_t _last_reliable_packets = 0;
	uint64_t _last_unreliable_packets = 0;
	uint64_t _last_entity_updates = 0;
	Array _last_top_entities;

	Ref<StreamPeerBuffer> _scratch_buf;

	void _schedule_deferred_flush();
	void _deferred_flush();
	void _flush_ready_requests();
	void _flush_announces_for_peer(int p_peer_id);
	void _flush_all_announces();
	void _flush_reliable_batches();
	void _flush_unreliable_rpc_batches();
	void _flush_unreliable_rpc_batch_for_peer(int p_peer_id, PeerReplicationState &r_state);
	void _tick_periodic_tier(bool p_high_freq);
	void _process_pending_calls(uint64_t p_now_ms);
	void _update_stats_window(uint64_t p_now_ms);

	void _record_sent_packet(int p_channel, int p_bytes);
	void _record_entity_bytes(uint32_t p_net_id, int p_bytes);
	void _send_raw(int p_peer_id, const PackedByteArray &p_packet, MultiplayerPeer::TransferMode p_mode, int p_channel);

	enum RelevancyTier : uint8_t {
		TIER_FULL = 0,
		TIER_LOW = 1,
		TIER_PAUSED = 2,
	};
	RelevancyTier _evaluate_relevancy(CompositeNode *p_node, int p_peer_id, bool &r_just_entered, bool p_update_paused_state = true);

	void _on_client_node_ready(CompositeNode *p_node, int p_peer_id);
	void _bind_client_node(CompositeNode *p_node, uint32_t p_net_id, int32_t p_authority_id);
	void _drain_buffered_packets(CompositeNode *p_node);
	void _buffer_packet_for_net_id(uint32_t p_net_id, uint8_t p_pkt_type, int p_from_peer_id, Ref<StreamPeerBuffer> &p_buf);

	void _handle_reliable_batch(int p_from_peer_id, Ref<StreamPeerBuffer> &p_buf);
	void _handle_unreliable_batch(int p_from_peer_id, Ref<StreamPeerBuffer> &p_buf);
	void _handle_unreliable_rpc_batch(int p_from_peer_id, Ref<StreamPeerBuffer> &p_buf);
	void _handle_rpc(int p_from_peer_id, bool p_expect_answer, Ref<StreamPeerBuffer> &p_buf);
	void _handle_rpc_answer(int p_from_peer_id, Ref<StreamPeerBuffer> &p_buf);
	void _handle_world_snapshot(int p_from_peer_id, Ref<StreamPeerBuffer> &p_buf);
	void _handle_node_announce_batch(int p_from_peer_id, Ref<StreamPeerBuffer> &p_buf);
	void _handle_node_authority(int p_from_peer_id, Ref<StreamPeerBuffer> &p_buf);
	void _handle_node_ready_batch(int p_from_peer_id, Ref<StreamPeerBuffer> &p_buf);
	void _handle_call_authority_func(int p_from_peer_id, Ref<StreamPeerBuffer> &p_buf);
	void _handle_call_authority_answer(int p_from_peer_id, Ref<StreamPeerBuffer> &p_buf);
	void _handle_authority_set_data(int p_from_peer_id, Ref<StreamPeerBuffer> &p_buf);
	void _handle_sync_array_op(int p_from_peer_id, Ref<StreamPeerBuffer> &p_buf);

	PackedByteArray _build_nodes_snapshot_payload(const LocalVector<CompositeNode *> &p_nodes);
	void _apply_nodes_snapshot_payload(const PackedByteArray &p_payload);
	void _send_batch_snapshot(const LocalVector<CompositeNode *> &p_nodes, int p_peer_id);

	void _send_rpc_answer(int p_to_peer_id, uint16_t p_call_id, CommunicationLine::ParamType p_answer_type, const Variant &p_answer);
	void _send_rpc_answer_deferred(const Variant &p_answer, int p_to_peer_id, int p_call_id, int p_answer_type);
	void _send_authority_func_answer(int p_to_peer_id, uint16_t p_call_id, const Variant &p_answer);
	void _send_authority_func_answer_deferred(const Variant &p_answer, int p_to_peer_id, int p_call_id);

public:
	CompositeReplicationSystem();
	~CompositeReplicationSystem();

	static CompositeReplicationSystem *get_singleton() { return _singleton; }
	static void set_singleton(CompositeReplicationSystem *p_sys) { _singleton = p_sys; }
	static Dictionary get_stats();
	static void set_peer_viewer(int p_peer_id, CompositeNode *p_viewer);
	static void set_peer_staging(int p_peer_id, bool p_staging);
	static bool is_peer_staging(int p_peer_id);
	static PackedByteArray build_baseline_snapshot();
	static void send_late_join_snapshot(int p_peer_id, const PackedByteArray &p_spawn_table, const PackedByteArray &p_baseline_snapshot);
	static void begin_client_late_join();
	static void cancel_client_late_join();
	static bool has_pending_late_join_bundle();
	static Dictionary take_pending_late_join_bundle();
	static void apply_baseline_snapshot(const PackedByteArray &p_snapshot_bytes);
	static void flush_deferred_post_snapshot_packets();

	void initialize(CommunicationLineSystem *p_cls);
	void process(double p_delta);
	void on_peer_connected(int p_peer_id);
	void on_peer_disconnected(int p_peer_id);
	void on_session_reset();
	void on_packet_received(int p_from_peer_id, uint8_t p_packet_type, Ref<StreamPeerBuffer> &p_buf);

	void register_node(CompositeNode *p_node);
	void unregister_node(CompositeNode *p_node);
	void update_node_id(CompositeNode *p_node, uint32_t p_old_id, uint32_t p_new_id);
	CompositeNode *get_node_by_id(uint32_t p_net_id) const;

	void notify_node_authority(CompositeNode *p_node, int p_authority_id);
	void mark_node_reliable_dirty(CompositeNode *p_node);
	void register_periodic_node(CompositeNode *p_node);
	void unregister_periodic_node(CompositeNode *p_node);
	void notify_viewer_controller_changed(CompositeNode *p_node, int p_old_peer_id, int p_new_peer_id);

	void send_single_node_snapshot(CompositeNode *p_node, int p_peer_id);
	void send_net_rpc(CompositeNode *p_node, uint8_t p_rpc_id, const Array &p_params, MultiplayerPeer::TransferMode p_mode, int p_target_peer_id, int p_exclude_peer_id);
	Ref<FutureValue> send_net_rpc_expect_answer(CompositeNode *p_node, uint8_t p_rpc_id, const Array &p_params, CommunicationLine::ParamType p_answer_type, int p_target_peer_id);
	Ref<FutureValue> send_call_authority_func(CompositeNode *p_node, const StringName &p_func_name, const Array &p_params, bool p_expect_answer);
	void send_authority_set_data(CompositeNode *p_node, uint8_t p_data_id, const Variant &p_value);
	void send_sync_array_op(CompositeNode *p_node, uint8_t p_array_id, SyncArrayOp p_op, int p_target_peer_id, const PackedByteArray &p_payload);

	Dictionary get_stats_instance() const;
};

#endif // COMPOSITEREPLICATIONSYSTEM_H
