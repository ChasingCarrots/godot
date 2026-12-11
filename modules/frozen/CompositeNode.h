#ifndef COMPOSITENODE_H
#define COMPOSITENODE_H

#include "CommunicationLine.h"
#include "FutureValue.h"
#include "SafeObjectPointer.h"
#include "SynchronizedArray.h"
#include "core/templates/hash_set.h"
#include "core/templates/local_vector.h"

#include <scene/3d/node_3d.h>

class CompositeReplicationSystem;

class CompositeNode : public Node3D {
	GDCLASS(CompositeNode, Node3D)
	friend class CompositeReplicationSystem;
	friend class SynchronizedArray;

protected:
	static void _bind_methods();
	void _notification(int p_notification);

public:
	enum DataSynchronizationMode {
		OnChange,
		LowFrequency,
		HighFrequency
	};
	enum DataSynchronizationType {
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
		QuaternionType
	};
	enum RelevancyMode {
		RELEVANCY_ALWAYS,
		RELEVANCY_SPATIAL
	};

	static constexpr int SYNC_MODE_MASK_CONVERGENT = (1 << OnChange) | (1 << LowFrequency);
	static constexpr int SYNC_MODE_MASK_ALL = (1 << OnChange) | (1 << LowFrequency) | (1 << HighFrequency);

protected:
	NodePath ParentCompositeNode;
	Vector<StringName> ForwardDataToParentCompositeNode;
	Vector<StringName> ForwardCallbacksToParentCompositeNode;

	SafeObjectPointer<CompositeNode> _parentCompositeNode;
	bool has_parent_composite_node() {
		if (_parentCompositeNode.is_valid()) { return true; }
		if (!ParentCompositeNode.is_empty()) {
			_parentCompositeNode.set(cast_to<CompositeNode>(get_node(ParentCompositeNode)));
			return _parentCompositeNode.is_valid();
		}
		return false;
	}

	PackedByteArray _send_buffer;
	Vector<StringName> _temp_stringnames;
	int _initialized_authority_id = -1;
	bool _authority_initialized = false;
	bool _is_authority = false;

	bool _is_registered_in_replicator = false;
	StringName _registered_path_key;
	HashSet<int> _ready_peers;

	RelevancyMode _relevancy_mode = RELEVANCY_ALWAYS;
	float _relevancy_full_rate_radius = 60.0f;
	float _relevancy_low_rate_radius = 200.0f;
	SafeObjectPointer<Node3D> _relevancy_position_node;

	uint32_t _reliable_version = 0;
	LocalVector<uint32_t> _on_change_recv_version;
	uint16_t _last_recv_low_seq = 0;
	bool _has_recv_low_seq = false;
	uint16_t _last_recv_high_seq = 0;
	bool _has_recv_high_seq = false;
	uint32_t _periodic_change_counter = 0;

	struct DataValue {
		Variant Value;
		Vector<Callable> DataUpdatedCallbacks;
		Vector<StringName> PartOfSums;
	};
	struct DataSynchronizationSettings {
		int DataID = -1;
		StringName DataName;
		DataSynchronizationType SyncType = None;
		bool Paused = false;
		bool Dirty = false;
		int SkipPeerID = -1;
		uint32_t ChangeTick = 0;
		Variant LastSentValue;
	};
	struct DataSumSettings {
		StringName SumDataName;
		Vector<StringName> SumComponentsDataNames;
		PackedFloat32Array SumComponentsValues;
	};
	struct NetRPCDefinition {
		StringName Name;
		Callable FunctionCallable;
		Vector<CommunicationLine::ParamType> Parameters;
		CommunicationLine::ParamType ExpectedAnswer = CommunicationLine::None;
		MultiplayerPeer::TransferMode Mode = MultiplayerPeer::TRANSFER_MODE_RELIABLE;
	};
	struct SyncArrayEntry {
		StringName Name;
		Ref<SynchronizedArray> ArrayRef;
	};
	struct SnapshotHook {
		StringName Name;
		Callable SerializeCallable;
		Callable DeserializeCallable;
	};

	struct DataSynchronizationSettingsComparator {
		bool operator()(const DataSynchronizationSettings &a, const DataSynchronizationSettings &b) const {
			return static_cast<String>(a.DataName) < static_cast<String>(b.DataName);
		}
	};
	struct NetRPCDefinitionComparator {
		bool operator()(const NetRPCDefinition &a, const NetRPCDefinition &b) const {
			return static_cast<String>(a.Name) < static_cast<String>(b.Name);
		}
	};
	struct SyncArrayEntryComparator {
		bool operator()(const SyncArrayEntry &a, const SyncArrayEntry &b) const {
			return static_cast<String>(a.Name) < static_cast<String>(b.Name);
		}
	};
	struct SnapshotHookComparator {
		bool operator()(const SnapshotHook &a, const SnapshotHook &b) const {
			return static_cast<String>(a.Name) < static_cast<String>(b.Name);
		}
	};
	struct StringNameComparatorMultiplayerCompatible {
		bool operator()(const StringName &a, const StringName &b) const {
			return static_cast<String>(a) < static_cast<String>(b);
		}
	};

	void update_sum_component(DataSumSettings &sum_settings, StringName component_name, float new_value);

	AHashMap<StringName, Callable> _functions;
	AHashMap<StringName, Vector<Callable>> _function_observers;
	AHashMap<StringName, Vector<Callable>> _callbacks;
	AHashMap<StringName, DataValue> _data;

	AHashMap<StringName, DataSynchronizationSettings> _sync_data_on_change;
	Vector<StringName> _sync_data_on_change_sorting;
	Vector<DataSynchronizationSettings> _sync_data_low_freq;
	Vector<DataSynchronizationSettings> _sync_data_high_freq;
	AHashMap<StringName, DataSumSettings> _sums;
	AHashMap<StringName, StringName> _linear_movement_with_velocity;

	Vector<NetRPCDefinition> _net_rpcs;
	Vector<SyncArrayEntry> _sync_arrays;
	Vector<SnapshotHook> _snapshot_hooks;

	static Vector<CompositeNode *> _all_composite_nodes;
	static constexpr uint32_t INVALID_ID = 0;
	static uint32_t _next_composite_node_id;
	uint32_t _composite_ID = INVALID_ID;

	void _enter_tree();
	void _exit_tree();
	void _ready();

	void init_authority(int authority_player_id);
	void _mark_all_existing_data_dirty();

	void _serialize_snapshot_to_buffer(Ref<StreamPeerBuffer> &p_buf) const;
	void _fire_data_updated_callbacks(const StringName &p_data_name);
	void _extrapolate_linear_movement_silent(const StringName &p_data_name, float p_delta);
	int _setDataFromPackage(StringName dataName, const PackedByteArray &dataPackage, int offset, DataSynchronizationType data_type, bool skipCallbacks = false);
	static int _get_encoded_size(DataSynchronizationType data_type);
	static int _encodeDataToPackage(Variant value, PackedByteArray &dataPackage, int offset, DataSynchronizationType data_type);
	static bool _values_equal_for_sync(const Variant &a, const Variant &b, DataSynchronizationType data_type);

	void _updateDataWithLinearMovement(StringName dataName, StringName movementDataName, float delta);
	void _authoritySetDataRPC(int from_peer_id, int dataID, Variant value);

	int _find_net_rpc_index(const StringName &p_name) const;
	void _mark_peer_ready(int p_peer_id);
	void _remove_peer_ready(int p_peer_id);

	PackedStringArray get_data_value_names() const {
		PackedStringArray names;
		for (const auto &iter : _data) {
			names.push_back(iter.key);
		}
		return names;
	}
	PackedStringArray get_function_names() const {
		PackedStringArray names;
		for (const auto &iter : _functions) {
			names.push_back(iter.key);
		}
		return names;
	}
	PackedStringArray get_callback_names() const {
		PackedStringArray names;
		for (const auto &iter : _callbacks) {
			names.push_back(iter.key);
		}
		return names;
	}

	String get_data_value_debug_string(StringName name) const;
	String get_callback_debug_string(StringName name) const;
	String get_function_debug_string(StringName name) const;

	Dictionary get_data_synchronization_info() const;
	PackedStringArray get_synchronized_data_value_names(int sync_mode_mask) const;
	Dictionary get_synchronized_data_dump(int sync_mode_mask, int float_decimals) const;
	String get_state_digest(int sync_mode_mask, int float_decimals) const;

public:
	static float GameTimeServerOffset;
	static void SetGameTimeServerOffset(float offset) { GameTimeServerOffset = offset; }
	static float GameTime() { return (OS::get_singleton()->get_ticks_msec() + GameTimeServerOffset) / 1000.0f; }
	static CompositeNode *GetCompositeNodeInParents(Node *node);
	static int GetNumberOfExistingCompositeNodes() { return _all_composite_nodes.size(); }
	static CompositeNode *GetExistingCompositeNode(int index) { return _all_composite_nodes[index]; }
	static CompositeNode *GetCompositeNodeByID(uint32_t id);
	static String GetAllStateDigests(int sync_mode_mask, int float_decimals);

	void InitializeAsAuthority();
	bool IsServer();
	int GetServerID();
	bool IsAuthority();
	int GetAuthorityID();
	int GetLocalMultiplayerID();
	bool IsPeerReady(int peer_id) const { return _ready_peers.has(peer_id); }
	PackedInt32Array GetReadyPeers() const;

	void RegisterNetRPC(const StringName &rpc_name, Callable callable, Array parameter_types,
			CommunicationLine::ParamType expected_answer = CommunicationLine::None,
			MultiplayerPeer::TransferMode mode = MultiplayerPeer::TRANSFER_MODE_RELIABLE);
	void CallNetRPCOnServer(const StringName &rpc_name, Array parameters);
	void CallNetRPCOnPeer(const StringName &rpc_name, Array parameters, int peer_id);
	void CallNetRPCOnAllClients(const StringName &rpc_name, Array parameters, int exclude_peer_id = -1);
	Ref<FutureValue> CallNetRPCOnServerExpectAnswer(const StringName &rpc_name, Array parameters);
	Ref<FutureValue> CallNetRPCOnPeerExpectAnswer(const StringName &rpc_name, Array parameters, int peer_id);

	void SynchronizeAllToSingleClient(int client_multiplayer_id);
	void SetupDataMultiplayerSynchronization(StringName dataName, DataSynchronizationMode syncMode, DataSynchronizationType dataType);
	void SetupDataMultiplayerSynchronizationWithLinearMovement(StringName dataName, StringName velocityDataName, DataSynchronizationMode syncMode, DataSynchronizationType dataType);

	bool HasFunction(StringName functionName) const { return _functions.has(functionName); }
	bool RegisterFunction(StringName functionName, Callable callable);
	void UnregisterFunction(StringName functionName, const Callable &callable);
	void RegisterFunctionObserver(StringName functionName, const Callable &callable);
	void UnregisterFunctionObserver(StringName functionName, const Callable &callable);
	Variant call_callable_with_error_handling(StringName functionName, const Array &parameters, Callable *function_callable);
	Variant CallFunction(StringName functionName, const Array &parameters);
	Ref<FutureValue> CallFunctionOnAuthority(StringName functionName, const Array &parameters, bool expect_answer = false);

	bool HasCallback(StringName callbackName);
	void RegisterCallback(StringName callbackName, const Callable &callable);
	void UnregisterCallback(StringName callbackName, const Callable &callable);
	void CallCallbacks(StringName callbackName, const Array &parameters);

	bool HasData(StringName dataName);
	void SetData(StringName dataName, Variant value, bool skipCallbacks = false, int skipMultiplayerPeer = -1, bool increment = false);
	void SetDataOnAuthority(StringName dataName, Variant value);
	void PauseData(StringName dataName);
	void UnpauseData(StringName dataName);

	void RegisterDataUpdatedCallback(StringName dataName, Callable callable, bool callIfDataExists = false);
	void UnregisterDataUpdatedCallback(StringName dataName, Callable callable);
	Variant GetData(StringName dataName);
	void AddDataToSumDefinition(StringName sumDataName, StringName componentDataName, float initialValue);

	Ref<SynchronizedArray> CreateSynchronizedArray(StringName variableName);
	void RegisterSnapshotHook(const StringName &hook_name, Callable serialize_callable, Callable deserialize_callable);
	void UnregisterSnapshotHook(const StringName &hook_name);

	void set_relevancy_mode(RelevancyMode p_mode) { _relevancy_mode = p_mode; }
	RelevancyMode get_relevancy_mode() const { return _relevancy_mode; }
	void set_relevancy_full_rate_radius(float p_radius) { _relevancy_full_rate_radius = MAX(0.0f, p_radius); }
	float get_relevancy_full_rate_radius() const { return _relevancy_full_rate_radius; }
	void set_relevancy_low_rate_radius(float p_radius) { _relevancy_low_rate_radius = MAX(0.0f, p_radius); }
	float get_relevancy_low_rate_radius() const { return _relevancy_low_rate_radius; }
	void set_relevancy_position_node(Node3D *p_node) { _relevancy_position_node.set(p_node); }
	Node3D *get_relevancy_position_node() { return _relevancy_position_node.get(); }

	[[nodiscard]] NodePath get_parent_composite_node() const { return ParentCompositeNode; }
	void set_parent_composite_node(NodePath parent_composite_node_path) { ParentCompositeNode = parent_composite_node_path; }
	[[nodiscard]] TypedArray<StringName> get_forward_data_to_parent_composite_node() {
		TypedArray<StringName> str_array;
		for (const auto &str_name : ForwardDataToParentCompositeNode) { str_array.append(str_name); }
		return str_array;
	}
	void set_forward_data_to_parent_composite_node(TypedArray<StringName> forward_data_to_parent_composite_node) {
		ForwardDataToParentCompositeNode.clear();
		for (const auto &s : forward_data_to_parent_composite_node) { ForwardDataToParentCompositeNode.append(s); }
	}
	[[nodiscard]] TypedArray<StringName> get_forward_callbacks_to_parent_composite_node() {
		TypedArray<StringName> str_array;
		for (const auto &str_name : ForwardCallbacksToParentCompositeNode) { str_array.append(str_name); }
		return str_array;
	}
	void set_forward_callbacks_to_parent_composite_node(TypedArray<StringName> forward_callbacks_to_parent_composite_node) {
		ForwardCallbacksToParentCompositeNode.clear();
		for (const auto &s : forward_callbacks_to_parent_composite_node) {
			ForwardCallbacksToParentCompositeNode.append(s);
		}
	}
	[[nodiscard]] uint32_t get_composite_id() const { return _composite_ID; }
	void set_composite_id(uint32_t id);
};

VARIANT_ENUM_CAST(CompositeNode::DataSynchronizationMode);
VARIANT_ENUM_CAST(CompositeNode::DataSynchronizationType);
VARIANT_ENUM_CAST(CompositeNode::RelevancyMode);

#endif //COMPOSITENODE_H
