#include "CompositeNode.h"

#include "CommunicationLineSystem.h"
#include "CompositeReplicationSystem.h"

#include "core/io/compression.h"
#include "core/io/marshalls.h"
#include "core/object/callable_mp.h"
#include "core/object/class_db.h"
#include "core/profiling/profiling.h"
#include "core/string/print_string.h"
#include "core/variant/variant.h"

const char *DataSynchronizationModeStr[] = {
	"OnChange",
	"LowFrequency",
	"HighFrequency"
};
const char *DataSynchronizationTypeStr[] = {
	"None",
	"U8",
	"U16",
	"U32",
	"U64",
	"S8",
	"S16",
	"S32",
	"S64",
	"HalfFloat",
	"Float",
	"Double",
	"Vector2Type",
	"Vector3Type",
	"QuaternionType"
};

float CompositeNode::GameTimeServerOffset = 0;
Vector<CompositeNode *> CompositeNode::_all_composite_nodes;
uint32_t CompositeNode::_next_composite_node_id = 1;

namespace {
struct SyncEntry {
	StringName Name;
	CompositeNode::DataSynchronizationType Type = CompositeNode::None;
};

struct SyncEntryNameComparator {
	bool operator()(const SyncEntry &a, const SyncEntry &b) const {
		return static_cast<String>(a.Name) < static_cast<String>(b.Name);
	}
};

struct CompositeIDComparator {
	bool operator()(const CompositeNode *a, const CompositeNode *b) const {
		return a->get_composite_id() < b->get_composite_id();
	}
};

bool is_float_sync_type(const CompositeNode::DataSynchronizationType type) {
	switch (type) {
		case CompositeNode::HalfFloat:
		case CompositeNode::Float:
		case CompositeNode::Double:
		case CompositeNode::Vector2Type:
		case CompositeNode::Vector3Type:
		case CompositeNode::QuaternionType:
			return true;
		default:
			return false;
	}
}

String canonical_sync_value(const Variant &value, const CompositeNode::DataSynchronizationType type, const int decimals) {
	switch (type) {
		case CompositeNode::U8:
		case CompositeNode::U16:
		case CompositeNode::U32:
		case CompositeNode::U64:
		case CompositeNode::S8:
		case CompositeNode::S16:
		case CompositeNode::S32:
		case CompositeNode::S64:
			return String::num_int64(static_cast<int64_t>(value));
		case CompositeNode::HalfFloat:
		case CompositeNode::Float:
		case CompositeNode::Double:
			return String::num(static_cast<double>(value) + 0.0, decimals);
		case CompositeNode::Vector2Type: {
			const Vector2 v = value;
			return vformat("(%s,%s)", String::num(v.x + 0.0, decimals), String::num(v.y + 0.0, decimals));
		}
		case CompositeNode::Vector3Type: {
			const Vector3 v = value;
			return vformat("(%s,%s,%s)", String::num(v.x + 0.0, decimals), String::num(v.y + 0.0, decimals), String::num(v.z + 0.0, decimals));
		}
		case CompositeNode::QuaternionType: {
			Quaternion q = static_cast<Quaternion>(value).normalized();
			if (q.w < 0.0f) {
				q = -q;
			}
			return vformat("(%s,%s,%s,%s)", String::num(q.x + 0.0, decimals), String::num(q.y + 0.0, decimals), String::num(q.z + 0.0, decimals), String::num(q.w + 0.0, decimals));
		}
		default:
			return String(value);
	}
}

String fnv1a_hex(const String &text) {
	const CharString utf8 = text.utf8();
	uint64_t hash = 0xcbf29ce484222325ULL;
	for (int i = 0; i < utf8.length(); i++) {
		hash ^= static_cast<uint8_t>(utf8[i]);
		hash *= 0x100000001b3ULL;
	}
	return String::num_uint64(hash, 16).lpad(16, "0");
}
} //namespace

String CompositeNode::get_data_value_debug_string(StringName name) const {
	String t;
	const DataValue *di = _data.getptr(name);
	if (!di) {
		return t;
	}

	t = vformat("%s = %s\nVariant type: %s\n", name, di->Value, Variant::get_type_name(di->Value.get_type()));

	const CompositeNode::DataSynchronizationSettings *sync = _sync_data_on_change.getptr(name);
	if (sync) {
		t += vformat("Multiplayer SyncOnChange (%s)\n", DataSynchronizationTypeStr[sync->SyncType]);
	}

	for (const auto &lf : _sync_data_low_freq) {
		if (lf.DataName == name) {
			t += vformat("Multiplayer SyncLowFreq (%s)\n", DataSynchronizationTypeStr[lf.SyncType]);
		}
	}

	for (const auto &hf : _sync_data_high_freq) {
		if (hf.DataName == name) {
			t += vformat("Multiplayer SyncHighFreq (%s)\n", DataSynchronizationTypeStr[hf.SyncType]);
		}
	}

	const DataSumSettings *sum = _sums.getptr(name);
	if (sum) {
		t += "Sum Definition:\n  ";
		bool first = true;
		for (const StringName &sum_component_valuename : sum->SumComponentsDataNames) {
			if (!first) {
				t += " + ";
			}
			first = false;
			t += sum_component_valuename;
		}
		t += "\n";
	}

	if (!di->DataUpdatedCallbacks.is_empty()) {
		t += "DataUpdatedCallbacks:\n";
		for (const Callable &cb : di->DataUpdatedCallbacks) {
			t += vformat("  %s.%s\n", ((String)cb.get_object()->get_class_name()).ascii().ptr(), ((String)cb.get_method()).ascii().ptr());
		}
	}

	return t;
}

String CompositeNode::get_callback_debug_string(StringName name) const {
	String t;
	const Vector<Callable> *callbacks = _callbacks.getptr(name);
	if (!callbacks) {
		return t;
	}
	t = "Registered Callbacks:\n";
	for (const auto &cb : *callbacks) {
		t += vformat("  %s.%s\n", ((String)cb.get_object()->get_class_name()).ascii().ptr(), ((String)cb.get_method()).ascii().ptr());
	}
	return t;
}

String CompositeNode::get_function_debug_string(StringName name) const {
	String t;
	const Callable *cb = _functions.getptr(name);
	if (!cb) {
		return t;
	}
	t = "Function Callback:\n";
	t += vformat("  %s.%s\n", ((String)cb->get_object()->get_class_name()).ascii().ptr(), ((String)cb->get_method()).ascii().ptr());
	return t;
}

Dictionary CompositeNode::get_data_synchronization_info() const {
	Dictionary info;
	for (const auto &entry : _sync_data_on_change) {
		Dictionary value_info;
		value_info["mode"] = OnChange;
		value_info["type"] = entry.value.SyncType;
		value_info["data_id"] = entry.value.DataID;
		value_info["paused"] = entry.value.Paused;
		info[entry.key] = value_info;
	}
	const Vector<DataSynchronizationSettings> *periodic[2] = { &_sync_data_low_freq, &_sync_data_high_freq };
	const DataSynchronizationMode periodic_modes[2] = { LowFrequency, HighFrequency };
	for (int i = 0; i < 2; i++) {
		for (const DataSynchronizationSettings &settings : *periodic[i]) {
			Dictionary value_info;
			value_info["mode"] = periodic_modes[i];
			value_info["type"] = settings.SyncType;
			value_info["data_id"] = settings.DataID;
			value_info["paused"] = settings.Paused;
			info[settings.DataName] = value_info;
		}
	}
	return info;
}

Dictionary CompositeNode::get_synchronized_data_dump(const int sync_mode_mask, const int float_decimals) const {
	Vector<SyncEntry> entries;
	if (sync_mode_mask & (1 << OnChange)) {
		for (const auto &entry : _sync_data_on_change) {
			entries.push_back({ entry.key, entry.value.SyncType });
		}
	}
	if (sync_mode_mask & (1 << LowFrequency)) {
		for (const DataSynchronizationSettings &settings : _sync_data_low_freq) {
			entries.push_back({ settings.DataName, settings.SyncType });
		}
	}
	if (sync_mode_mask & (1 << HighFrequency)) {
		for (const DataSynchronizationSettings &settings : _sync_data_high_freq) {
			entries.push_back({ settings.DataName, settings.SyncType });
		}
	}
	entries.sort_custom<SyncEntryNameComparator>();

	Dictionary dump;
	for (const SyncEntry &entry : entries) {
		if (_linear_movement_with_velocity.has(entry.Name)) {
			continue;
		}
		if (float_decimals < 0 && is_float_sync_type(entry.Type)) {
			continue;
		}
		const DataValue *value = _data.getptr(entry.Name);
		dump[entry.Name] = value ? canonical_sync_value(value->Value, entry.Type, float_decimals) : String("<missing>");
	}
	return dump;
}

PackedStringArray CompositeNode::get_synchronized_data_value_names(const int sync_mode_mask) const {
	PackedStringArray names;
	for (const Variant &name : get_synchronized_data_dump(sync_mode_mask, 0).keys()) {
		names.push_back(name);
	}
	return names;
}

String CompositeNode::get_state_digest(const int sync_mode_mask, const int float_decimals) const {
	const Dictionary dump = get_synchronized_data_dump(sync_mode_mask, float_decimals);
	String serialized;
	for (const Variant &name : dump.keys()) {
		serialized += String(name) + "=" + String(dump[name]) + ";";
	}
	return fnv1a_hex(serialized);
}

String CompositeNode::GetAllStateDigests(const int sync_mode_mask, const int float_decimals) {
	Vector<CompositeNode *> nodes = _all_composite_nodes;
	nodes.sort_custom<CompositeIDComparator>();

	String lines;
	for (const CompositeNode *node : nodes) {
		lines += vformat("%d\t%d\t%s\t%s\n", node->_composite_ID, node->_initialized_authority_id, node->get_name(),
				node->get_state_digest(sync_mode_mask, float_decimals));
	}
	return lines;
}

void CompositeNode::_bind_methods() {
	BIND_ENUM_CONSTANT(OnChange);
	BIND_ENUM_CONSTANT(LowFrequency);
	BIND_ENUM_CONSTANT(HighFrequency);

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

	BIND_ENUM_CONSTANT(RELEVANCY_ALWAYS);
	BIND_ENUM_CONSTANT(RELEVANCY_SPATIAL);

	BIND_CONSTANT(INVALID_ID);

	ClassDB::bind_method(D_METHOD("set_ParentCompositeNode", "parentCompositeNode"),
			&CompositeNode::set_parent_composite_node);
	ClassDB::bind_method(D_METHOD("get_ParentCompositeNode"),
			&CompositeNode::get_parent_composite_node);
	ADD_PROPERTY(PropertyInfo(Variant::NODE_PATH, "ParentCompositeNode", PROPERTY_HINT_NODE_PATH_VALID_TYPES, "CompositeNode"),
			"set_ParentCompositeNode", "get_ParentCompositeNode");

	ClassDB::bind_method(D_METHOD("set_ForwardDataToParentCompositeNode", "forwardData"),
			&CompositeNode::set_forward_data_to_parent_composite_node);
	ClassDB::bind_method(D_METHOD("get_ForwardDataToParentCompositeNode"),
			&CompositeNode::get_forward_data_to_parent_composite_node);
	ADD_PROPERTY(PropertyInfo(Variant::ARRAY, "ForwardDataToParentCompositeNode", PROPERTY_HINT_TYPE_STRING, String::num(Variant::STRING_NAME) + ":"),
			"set_ForwardDataToParentCompositeNode", "get_ForwardDataToParentCompositeNode");

	ClassDB::bind_method(D_METHOD("set_ForwardCallbacksToParentCompositeNode", "forwardCallbacks"),
			&CompositeNode::set_forward_callbacks_to_parent_composite_node);
	ClassDB::bind_method(D_METHOD("get_ForwardCallbacksToParentCompositeNode"),
			&CompositeNode::get_forward_callbacks_to_parent_composite_node);
	ADD_PROPERTY(PropertyInfo(Variant::ARRAY, "ForwardCallbacksToParentCompositeNode", PROPERTY_HINT_TYPE_STRING, String::num(Variant::STRING_NAME) + ":"),
			"set_ForwardCallbacksToParentCompositeNode", "get_ForwardCallbacksToParentCompositeNode");

	ClassDB::bind_method(D_METHOD("get_composite_id"), &CompositeNode::get_composite_id);
	ADD_PROPERTY(PropertyInfo(Variant::INT, "CompositeID", PROPERTY_HINT_NONE), "", "get_composite_id");
	ClassDB::bind_method(D_METHOD("set_composite_id", "id"), &CompositeNode::set_composite_id);

	ClassDB::bind_method(D_METHOD("set_relevancy_mode", "mode"), &CompositeNode::set_relevancy_mode);
	ClassDB::bind_method(D_METHOD("get_relevancy_mode"), &CompositeNode::get_relevancy_mode);
	ADD_PROPERTY(PropertyInfo(Variant::INT, "relevancy_mode", PROPERTY_HINT_ENUM, "Always,Spatial"),
			"set_relevancy_mode", "get_relevancy_mode");

	ClassDB::bind_method(D_METHOD("set_relevancy_full_rate_radius", "radius"), &CompositeNode::set_relevancy_full_rate_radius);
	ClassDB::bind_method(D_METHOD("get_relevancy_full_rate_radius"), &CompositeNode::get_relevancy_full_rate_radius);
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "relevancy_full_rate_radius"),
			"set_relevancy_full_rate_radius", "get_relevancy_full_rate_radius");

	ClassDB::bind_method(D_METHOD("set_relevancy_low_rate_radius", "radius"), &CompositeNode::set_relevancy_low_rate_radius);
	ClassDB::bind_method(D_METHOD("get_relevancy_low_rate_radius"), &CompositeNode::get_relevancy_low_rate_radius);
	ADD_PROPERTY(PropertyInfo(Variant::FLOAT, "relevancy_low_rate_radius"),
			"set_relevancy_low_rate_radius", "get_relevancy_low_rate_radius");

	ClassDB::bind_method(D_METHOD("set_relevancy_position_node", "node"), &CompositeNode::set_relevancy_position_node);
	ClassDB::bind_method(D_METHOD("get_relevancy_position_node"), &CompositeNode::get_relevancy_position_node);

	ClassDB::bind_static_method("CompositeNode", D_METHOD("SetGameTimeServerOffset", "offset"),
			&CompositeNode::SetGameTimeServerOffset);
	ClassDB::bind_static_method("CompositeNode", D_METHOD("GetCompositeNodeInParents", "node"),
			&CompositeNode::GetCompositeNodeInParents);
	ClassDB::bind_static_method("CompositeNode", D_METHOD("GetNumberOfExistingCompositeNodes"),
			&CompositeNode::GetNumberOfExistingCompositeNodes);
	ClassDB::bind_static_method("CompositeNode", D_METHOD("GetExistingCompositeNode", "index"),
			&CompositeNode::GetExistingCompositeNode);
	ClassDB::bind_static_method("CompositeNode", D_METHOD("GetCompositeNodeByID", "id"),
			&CompositeNode::GetCompositeNodeByID);

	ClassDB::bind_method(D_METHOD("InitializeAsAuthority"), &CompositeNode::InitializeAsAuthority);
	ClassDB::bind_method(D_METHOD("IsServer"), &CompositeNode::IsServer);
	ClassDB::bind_method(D_METHOD("GetServerID"), &CompositeNode::GetServerID);
	ClassDB::bind_method(D_METHOD("IsAuthority"), &CompositeNode::IsAuthority);
	ClassDB::bind_method(D_METHOD("GetAuthorityID"), &CompositeNode::GetAuthorityID);
	ClassDB::bind_method(D_METHOD("GetLocalMultiplayerID"), &CompositeNode::GetLocalMultiplayerID);
	ClassDB::bind_method(D_METHOD("IsPeerReady", "peer_id"), &CompositeNode::IsPeerReady);
	ClassDB::bind_method(D_METHOD("GetReadyPeers"), &CompositeNode::GetReadyPeers);

	ClassDB::bind_method(D_METHOD("RegisterNetRPC", "rpc_name", "callable", "parameter_types", "expected_answer", "transfer_mode"),
			&CompositeNode::RegisterNetRPC, DEFVAL(CommunicationLine::None), DEFVAL(MultiplayerPeer::TRANSFER_MODE_RELIABLE));
	ClassDB::bind_method(D_METHOD("CallNetRPCOnServer", "rpc_name", "parameters"), &CompositeNode::CallNetRPCOnServer);
	ClassDB::bind_method(D_METHOD("CallNetRPCOnPeer", "rpc_name", "parameters", "peer_id"), &CompositeNode::CallNetRPCOnPeer);
	ClassDB::bind_method(D_METHOD("CallNetRPCOnAllClients", "rpc_name", "parameters", "exclude_peer_id"),
			&CompositeNode::CallNetRPCOnAllClients, DEFVAL(-1));
	ClassDB::bind_method(D_METHOD("CallNetRPCOnServerExpectAnswer", "rpc_name", "parameters"),
			&CompositeNode::CallNetRPCOnServerExpectAnswer);
	ClassDB::bind_method(D_METHOD("CallNetRPCOnPeerExpectAnswer", "rpc_name", "parameters", "peer_id"),
			&CompositeNode::CallNetRPCOnPeerExpectAnswer);

	ClassDB::bind_method(D_METHOD("SynchronizeAllToSingleClient", "client_multiplayer_id"),
			&CompositeNode::SynchronizeAllToSingleClient);
	ClassDB::bind_method(D_METHOD("SetupDataMultiplayerSynchronization", "dataName", "syncMode", "dataType"),
			&CompositeNode::SetupDataMultiplayerSynchronization);
	ClassDB::bind_method(D_METHOD("SetupDataMultiplayerSynchronizationWithLinearMovement", "dataName", "velocityDataName", "syncMode", "dataType"),
			&CompositeNode::SetupDataMultiplayerSynchronizationWithLinearMovement);
	ClassDB::bind_method(D_METHOD("HasFunction", "functionName"), &CompositeNode::HasFunction);
	ClassDB::bind_method(D_METHOD("RegisterFunction", "functionName", "callable"), &CompositeNode::RegisterFunction);
	ClassDB::bind_method(D_METHOD("UnregisterFunction", "functionName", "callable"), &CompositeNode::UnregisterFunction);
	ClassDB::bind_method(D_METHOD("RegisterFunctionObserver", "functionName", "callable"), &CompositeNode::RegisterFunctionObserver);
	ClassDB::bind_method(D_METHOD("UnregisterFunctionObserver", "functionName", "callable"), &CompositeNode::UnregisterFunctionObserver);
	ClassDB::bind_method(D_METHOD("CallFunction", "functionName", "parameters"), &CompositeNode::CallFunction);
	ClassDB::bind_method(D_METHOD("CallFunctionOnAuthority", "functionName", "parameters", "expect_answer"),
			&CompositeNode::CallFunctionOnAuthority, DEFVAL(false));
	ClassDB::bind_method(D_METHOD("HasCallback", "callbackName"), &CompositeNode::HasCallback);
	ClassDB::bind_method(D_METHOD("RegisterCallback", "callbackName", "callable"), &CompositeNode::RegisterCallback);
	ClassDB::bind_method(D_METHOD("UnregisterCallback", "callbackName", "callable"), &CompositeNode::UnregisterCallback);
	ClassDB::bind_method(D_METHOD("CallCallbacks", "callbackName", "parameters"), &CompositeNode::CallCallbacks);
	ClassDB::bind_method(D_METHOD("HasData", "dataName"), &CompositeNode::HasData);
	ClassDB::bind_method(D_METHOD("SetData", "dataName", "value", "skipCallbacks", "skipMultiplayerPeer", "increment"),
			&CompositeNode::SetData, DEFVAL(false), DEFVAL(-1), DEFVAL(false));
	ClassDB::bind_method(D_METHOD("SetDataOnAuthority", "dataName", "value"), &CompositeNode::SetDataOnAuthority);
	ClassDB::bind_method(D_METHOD("PauseData", "dataName"), &CompositeNode::PauseData);
	ClassDB::bind_method(D_METHOD("UnpauseData", "dataName"), &CompositeNode::UnpauseData);
	ClassDB::bind_method(D_METHOD("RegisterDataUpdatedCallback", "dataName", "callable", "callIfDataExists"),
			&CompositeNode::RegisterDataUpdatedCallback, DEFVAL(false));
	ClassDB::bind_method(D_METHOD("UnregisterDataUpdatedCallback", "dataName", "callable"),
			&CompositeNode::UnregisterDataUpdatedCallback);
	ClassDB::bind_method(D_METHOD("GetData", "dataName"), &CompositeNode::GetData);
	ClassDB::bind_method(D_METHOD("AddDataToSumDefinition", "sumDataName", "componentDataName", "initialValue"),
			&CompositeNode::AddDataToSumDefinition);
	ClassDB::bind_method(D_METHOD("CreateSynchronizedArray", "variableName"), &CompositeNode::CreateSynchronizedArray);
	ClassDB::bind_method(D_METHOD("RegisterSnapshotHook", "hook_name", "serialize_callable", "deserialize_callable"), &CompositeNode::RegisterSnapshotHook);
	ClassDB::bind_method(D_METHOD("UnregisterSnapshotHook", "hook_name"), &CompositeNode::UnregisterSnapshotHook);

	ClassDB::bind_method(D_METHOD("get_data_value_debug_string", "dataName"), &CompositeNode::get_data_value_debug_string);
	ClassDB::bind_method(D_METHOD("get_callback_debug_string", "callbackName"), &CompositeNode::get_callback_debug_string);
	ClassDB::bind_method(D_METHOD("get_function_debug_string", "functionName"), &CompositeNode::get_function_debug_string);
	ClassDB::bind_method(D_METHOD("get_data_value_names"), &CompositeNode::get_data_value_names);
	ClassDB::bind_method(D_METHOD("get_function_names"), &CompositeNode::get_function_names);
	ClassDB::bind_method(D_METHOD("get_callback_names"), &CompositeNode::get_callback_names);
	ClassDB::bind_method(D_METHOD("get_data_synchronization_info"), &CompositeNode::get_data_synchronization_info);
	ClassDB::bind_method(D_METHOD("get_synchronized_data_value_names", "sync_mode_mask"),
			&CompositeNode::get_synchronized_data_value_names, DEFVAL(SYNC_MODE_MASK_CONVERGENT));
	ClassDB::bind_method(D_METHOD("get_synchronized_data_dump", "sync_mode_mask", "float_decimals"),
			&CompositeNode::get_synchronized_data_dump, DEFVAL(SYNC_MODE_MASK_CONVERGENT), DEFVAL(3));
	ClassDB::bind_method(D_METHOD("get_state_digest", "sync_mode_mask", "float_decimals"),
			&CompositeNode::get_state_digest, DEFVAL(SYNC_MODE_MASK_CONVERGENT), DEFVAL(3));
	ClassDB::bind_static_method("CompositeNode", D_METHOD("GetAllStateDigests", "sync_mode_mask", "float_decimals"),
			&CompositeNode::GetAllStateDigests, DEFVAL(SYNC_MODE_MASK_CONVERGENT), DEFVAL(3));
	BIND_CONSTANT(SYNC_MODE_MASK_CONVERGENT);
	BIND_CONSTANT(SYNC_MODE_MASK_ALL);

	ADD_SIGNAL(MethodInfo("PeerReady", PropertyInfo(Variant::INT, "peer_id")));
	ADD_SIGNAL(MethodInfo("PeerDisconnected", PropertyInfo(Variant::INT, "peer_id")));
}

void CompositeNode::_notification(int p_notification) {
	switch (p_notification) {
		case NOTIFICATION_ENTER_TREE:
			if (!Engine::get_singleton()->is_editor_hint()) {
				_enter_tree();
			}
			break;
		case NOTIFICATION_READY:
			if (!Engine::get_singleton()->is_editor_hint()) {
				_ready();
			}
			break;
		case NOTIFICATION_EXIT_TREE:
			if (!Engine::get_singleton()->is_editor_hint()) {
				_exit_tree();
			}
			break;
	}
}

void CompositeNode::update_sum_component(DataSumSettings &sum_settings, StringName component_name, float new_value) {
	GodotProfileFunction();
	float sum = 0;
	for (int i = 0; i < sum_settings.SumComponentsDataNames.size(); i++) {
		if (sum_settings.SumComponentsDataNames[i] != component_name) {
			sum += sum_settings.SumComponentsValues[i];
		} else {
			sum_settings.SumComponentsValues.set(i, new_value);
			sum += new_value;
		}
	}
	SetData(sum_settings.SumDataName, sum);
}

void CompositeNode::_enter_tree() {
	GodotProfileFunction();
	_all_composite_nodes.append(this);
}

void CompositeNode::_exit_tree() {
	GodotProfileFunction();
	if (is_queued_for_deletion()) {
		CallCallbacks("BeingDestroyed", {});
	}

	if (_parentCompositeNode.is_valid()) {
		_parentCompositeNode->UnregisterCallback("init_authority", callable_mp(this, &CompositeNode::init_authority));
		_parentCompositeNode->UnregisterCallback("SynchronizeAllToSingleClient", callable_mp(this, &CompositeNode::SynchronizeAllToSingleClient));
	}

	for (SyncArrayEntry &entry : _sync_arrays) {
		if (entry.ArrayRef.is_valid()) {
			entry.ArrayRef->_composite_node.set(nullptr);
		}
	}

	if (CompositeReplicationSystem *rep = CompositeReplicationSystem::get_singleton()) {
		rep->unregister_node(this);
	}

	_ready_peers.clear();
	_is_registered_in_replicator = false;
	_all_composite_nodes.erase(this);
}

void CompositeNode::_ready() {
	GodotProfileFunction();
	if (!ParentCompositeNode.is_empty()) {
		_parentCompositeNode.set(cast_to<CompositeNode>(get_node(ParentCompositeNode)));
	}

	set_process(false);

	CommunicationLineSystem *cls = CommunicationLineSystem::get_global_communication_line_system();
	const bool is_server_or_offline = (cls == nullptr) || !cls->has_multiplayer_peer() || cls->is_server();
	if (is_server_or_offline && _composite_ID == INVALID_ID) {
		_composite_ID = _next_composite_node_id++;
	}

	_registered_path_key = StringName(get_path().get_concatenated_names());
	if (CompositeReplicationSystem *rep = CompositeReplicationSystem::get_singleton()) {
		rep->register_node(this);
	}

	if (_parentCompositeNode.is_valid()) {
		_parentCompositeNode->RegisterCallback("init_authority", callable_mp(this, &CompositeNode::init_authority));
		_parentCompositeNode->RegisterCallback("SynchronizeAllToSingleClient", callable_mp(this, &CompositeNode::SynchronizeAllToSingleClient));
	}
}

void CompositeNode::set_composite_id(uint32_t id) {
	if (_composite_ID == id) {
		return;
	}
	const uint32_t old_id = _composite_ID;
	_composite_ID = id;
	if (_is_registered_in_replicator) {
		if (CompositeReplicationSystem *rep = CompositeReplicationSystem::get_singleton()) {
			rep->update_node_id(this, old_id, id);
		}
	}
}

CompositeNode *CompositeNode::GetCompositeNodeByID(uint32_t id) {
	if (id == INVALID_ID) {
		return nullptr;
	}
	if (CompositeReplicationSystem *rep = CompositeReplicationSystem::get_singleton()) {
		if (CompositeNode *found = rep->get_node_by_id(id)) {
			return found;
		}
	}
	for (CompositeNode *node : _all_composite_nodes) {
		if (node->get_composite_id() == id) {
			return node;
		}
	}
	return nullptr;
}

void CompositeNode::_mark_peer_ready(int p_peer_id) {
	_ready_peers.insert(p_peer_id);
}

void CompositeNode::_remove_peer_ready(int p_peer_id) {
	if (_ready_peers.erase(p_peer_id)) {
		emit_signal(SNAME("PeerDisconnected"), p_peer_id);
	}
}

PackedInt32Array CompositeNode::GetReadyPeers() const {
	PackedInt32Array peers;
	peers.resize(_ready_peers.size());
	int idx = 0;
	for (int pid : _ready_peers) {
		peers.set(idx++, pid);
	}
	return peers;
}

void CompositeNode::_mark_all_existing_data_dirty() {
	bool any_on_change_dirty = false;
	for (const StringName &key : _sync_data_on_change_sorting) {
		DataValue *dv = _data.getptr(key);
		if (dv == nullptr || dv->Value.get_type() == Variant::NIL) {
			continue;
		}
		DataSynchronizationSettings *cfg = _sync_data_on_change.getptr(key);
		if (cfg != nullptr && !_values_equal_for_sync(dv->Value, cfg->LastSentValue, cfg->SyncType)) {
			cfg->Dirty = true;
			cfg->SkipPeerID = -1;
			any_on_change_dirty = true;
		}
	}
	if (any_on_change_dirty) {
		if (CompositeReplicationSystem *rep = CompositeReplicationSystem::get_singleton()) {
			rep->mark_node_reliable_dirty(this);
		}
	}
	for (DataSynchronizationSettings &setting : _sync_data_low_freq) {
		DataValue *dv = _data.getptr(setting.DataName);
		if (dv != nullptr && dv->Value.get_type() != Variant::NIL && !_values_equal_for_sync(dv->Value, setting.LastSentValue, setting.SyncType)) {
			setting.Dirty = true;
			setting.ChangeTick = ++_periodic_change_counter;
		}
	}
	for (DataSynchronizationSettings &setting : _sync_data_high_freq) {
		DataValue *dv = _data.getptr(setting.DataName);
		if (dv != nullptr && dv->Value.get_type() != Variant::NIL && !_values_equal_for_sync(dv->Value, setting.LastSentValue, setting.SyncType)) {
			setting.Dirty = true;
			setting.ChangeTick = ++_periodic_change_counter;
		}
	}
}

void CompositeNode::init_authority(int authority_player_id) {
	if (_authority_initialized && _initialized_authority_id == authority_player_id) {
		return;
	}
	_authority_initialized = true;
	_initialized_authority_id = authority_player_id;
	_is_authority = (authority_player_id == GetLocalMultiplayerID());
	_has_recv_low_seq = false;
	_has_recv_high_seq = false;

	if (_is_authority) {
		if (CompositeReplicationSystem *rep = CompositeReplicationSystem::get_singleton()) {
			if (!_sync_data_low_freq.is_empty() || !_sync_data_high_freq.is_empty()) {
				rep->register_periodic_node(this);
			}
			rep->notify_node_authority(this, authority_player_id);
		}
		_mark_all_existing_data_dirty();
	}

	Array params;
	params.append(authority_player_id);
	CallCallbacks("init_authority", params);
}

void CompositeNode::InitializeAsAuthority() {
	const int my_id = GetLocalMultiplayerID();
	init_authority(my_id);
}

bool CompositeNode::IsServer() {
	CommunicationLineSystem *cls = CommunicationLineSystem::get_global_communication_line_system();
	if (cls == nullptr) {
		return true;
	}
	if (!cls->has_multiplayer_peer()) {
		return true;
	}
	return cls->is_server();
}

int CompositeNode::GetServerID() {
	CommunicationLineSystem *cls = CommunicationLineSystem::get_global_communication_line_system();
	if (cls == nullptr) {
		return 1;
	}
	return cls->get_server_id();
}

bool CompositeNode::IsAuthority() {
	CommunicationLineSystem *cls = CommunicationLineSystem::get_global_communication_line_system();
	if (cls == nullptr) {
		return true;
	}
	return _is_authority;
}

int CompositeNode::GetAuthorityID() {
	return _initialized_authority_id;
}

int CompositeNode::GetLocalMultiplayerID() {
	CommunicationLineSystem *cls = CommunicationLineSystem::get_global_communication_line_system();
	if (cls == nullptr) {
		return 1;
	}
	return cls->get_local_multiplayer_id();
}

int CompositeNode::_get_encoded_size(DataSynchronizationType data_type) {
	switch (data_type) {
		case U8:
		case S8:
			return 1;
		case U16:
		case S16:
		case HalfFloat:
			return 2;
		case U32:
		case S32:
		case Float:
			return 4;
		case QuaternionType:
			return 6;
		case U64:
		case S64:
		case Double:
		case Vector2Type:
			return 8;
		case Vector3Type:
			return 12;
		default:
			return 0;
	}
}

bool CompositeNode::_values_equal_for_sync(const Variant &a, const Variant &b, DataSynchronizationType data_type) {
	if (a.get_type() == Variant::NIL && b.get_type() == Variant::NIL) {
		return true;
	}
	if (a.get_type() == Variant::NIL || b.get_type() == Variant::NIL) {
		return false;
	}
	constexpr double FLOAT_EPS = 1e-4;
	constexpr float VEC_EPS_SQ = 1e-4f * 1e-4f;
	switch (data_type) {
		case U8:
		case U16:
		case U32:
		case U64:
			return static_cast<uint64_t>(a) == static_cast<uint64_t>(b);
		case S8:
		case S16:
		case S32:
		case S64:
			return static_cast<int64_t>(a) == static_cast<int64_t>(b);
		case HalfFloat:
			return Math::make_half_float(static_cast<float>(a)) == Math::make_half_float(static_cast<float>(b));
		case Float:
		case Double: {
			const double da = static_cast<double>(a);
			const double db = static_cast<double>(b);
			if (Math::is_nan(da) && Math::is_nan(db)) {
				return true;
			}
			return Math::abs(da - db) <= FLOAT_EPS;
		}
		case Vector2Type: {
			const Vector2 va = a;
			const Vector2 vb = b;
			return (va - vb).length_squared() <= VEC_EPS_SQ;
		}
		case Vector3Type: {
			const Vector3 va = a;
			const Vector3 vb = b;
			return (va - vb).length_squared() <= VEC_EPS_SQ;
		}
		case QuaternionType:
			return CommunicationLine::pack_quaternion_6(static_cast<Quaternion>(a)) ==
					CommunicationLine::pack_quaternion_6(static_cast<Quaternion>(b));
		default:
			return a == b;
	}
}

int CompositeNode::_setDataFromPackage(StringName data_name, const PackedByteArray &dataPackage, int offset, DataSynchronizationType data_type, bool skipCallbacks) {
	switch (data_type) {
		case U8:
			SetData(data_name, dataPackage[offset], skipCallbacks);
			return 1;
		case U16:
			SetData(data_name, decode_uint16(dataPackage.ptr() + offset), skipCallbacks);
			return 2;
		case U32:
			SetData(data_name, decode_uint32(dataPackage.ptr() + offset), skipCallbacks);
			return 4;
		case U64:
			SetData(data_name, decode_uint64(dataPackage.ptr() + offset), skipCallbacks);
			return 8;
		case S8:
			SetData(data_name, static_cast<int8_t>(dataPackage[offset]), skipCallbacks);
			return 1;
		case S16:
			SetData(data_name, static_cast<int16_t>(decode_uint16(dataPackage.ptr() + offset)), skipCallbacks);
			return 2;
		case S32:
			SetData(data_name, static_cast<int32_t>(decode_uint32(dataPackage.ptr() + offset)), skipCallbacks);
			return 4;
		case S64:
			SetData(data_name, static_cast<int64_t>(decode_uint64(dataPackage.ptr() + offset)), skipCallbacks);
			return 8;
		case HalfFloat:
			SetData(data_name, decode_half(dataPackage.ptr() + offset), skipCallbacks);
			return 2;
		case Float:
			SetData(data_name, decode_float(dataPackage.ptr() + offset), skipCallbacks);
			return 4;
		case Double:
			SetData(data_name, decode_double(dataPackage.ptr() + offset), skipCallbacks);
			return 8;
		case Vector2Type:
			SetData(data_name, Vector2(decode_float(dataPackage.ptr() + offset), decode_float(dataPackage.ptr() + offset + 4)), skipCallbacks);
			return 8;
		case Vector3Type:
			SetData(data_name, Vector3(decode_float(dataPackage.ptr() + offset), decode_float(dataPackage.ptr() + offset + 4), decode_float(dataPackage.ptr() + offset + 8)), skipCallbacks);
			return 12;
		case QuaternionType:
			SetData(data_name, CommunicationLine::decode_quaternion_6(dataPackage.ptr() + offset), skipCallbacks);
			return 6;
		default:
			print_error("_setDataFromPackage received invalid data_type: " + String::num_int64(data_type));
			return 1;
	}
}

int CompositeNode::_encodeDataToPackage(Variant value, PackedByteArray &dataPackage, int offset, DataSynchronizationType data_type) {
	if (value.get_type() == Variant::NIL) {
		if (data_type == DataSynchronizationType::Vector2Type) {
			value = Vector2(0, 0);
		} else if (data_type == DataSynchronizationType::Vector3Type) {
			value = Vector3(0, 0, 0);
		} else if (data_type == DataSynchronizationType::QuaternionType) {
			value = Quaternion();
		} else {
			value = 0;
		}
	}

	switch (data_type) {
		case DataSynchronizationType::U8:
		case DataSynchronizationType::S8:
			dataPackage.append(static_cast<uint8_t>(static_cast<int64_t>(value)));
			return 1;
		case DataSynchronizationType::U16:
		case DataSynchronizationType::S16:
			dataPackage.resize(dataPackage.size() + 2);
			encode_uint16(value, dataPackage.ptrw() + offset);
			return 2;
		case DataSynchronizationType::U32:
		case DataSynchronizationType::S32:
			dataPackage.resize(dataPackage.size() + 4);
			encode_uint32(value, dataPackage.ptrw() + offset);
			return 4;
		case DataSynchronizationType::U64:
		case DataSynchronizationType::S64:
			dataPackage.resize(dataPackage.size() + 8);
			encode_uint64(value, dataPackage.ptrw() + offset);
			return 8;
		case DataSynchronizationType::HalfFloat:
			dataPackage.resize(dataPackage.size() + 2);
			encode_half(value, dataPackage.ptrw() + offset);
			return 2;
		case DataSynchronizationType::Float:
			dataPackage.resize(dataPackage.size() + 4);
			encode_float(value, dataPackage.ptrw() + offset);
			return 4;
		case DataSynchronizationType::Double:
			dataPackage.resize(dataPackage.size() + 8);
			encode_double(value, dataPackage.ptrw() + offset);
			return 8;
		case DataSynchronizationType::Vector2Type: {
			dataPackage.resize(dataPackage.size() + 8);
			Vector2 v2 = value;
			encode_float(v2.x, dataPackage.ptrw() + offset);
			encode_float(v2.y, dataPackage.ptrw() + offset + 4);
			return 8;
		}
		case DataSynchronizationType::Vector3Type: {
			dataPackage.resize(dataPackage.size() + 12);
			Vector3 v3 = value;
			encode_float(v3.x, dataPackage.ptrw() + offset);
			encode_float(v3.y, dataPackage.ptrw() + offset + 4);
			encode_float(v3.z, dataPackage.ptrw() + offset + 8);
			return 12;
		}
		case DataSynchronizationType::QuaternionType: {
			dataPackage.resize(dataPackage.size() + 6);
			CommunicationLine::encode_quaternion_6(static_cast<Quaternion>(value), dataPackage.ptrw() + offset);
			return 6;
		}
		default:
			print_error("_encodeDataToPackage received invalid data_type: " + String::num_int64(data_type));
			return 1;
	}
}

void CompositeNode::_updateDataWithLinearMovement(StringName dataName, StringName movementDataName, float delta) {
	DataValue *data_value = _data.getptr(dataName);
	DataValue *movement_data_value = _data.getptr(movementDataName);

	if (data_value && movement_data_value) {
		switch (movement_data_value->Value.get_type()) {
			case Variant::FLOAT:
				data_value->Value = (float)data_value->Value + delta * (float)movement_data_value->Value;
				break;
			case Variant::VECTOR3:
				data_value->Value = (Vector3)data_value->Value + delta * (Vector3)movement_data_value->Value;
				break;
			case Variant::VECTOR2:
				data_value->Value = (Vector2)data_value->Value + delta * (Vector2)movement_data_value->Value;
				break;
			default:
				print_error("CompositeNode::_updateDataWithLinearMovement can only handle float, Vector2 or Vector3 at the moment.");
				return;
		}

		for (const auto &cb : data_value->DataUpdatedCallbacks) {
			cb.call(data_value->Value);
		}
	}
}

void CompositeNode::_extrapolate_linear_movement_silent(const StringName &p_data_name, float p_delta) {
	const StringName *velocity_name = _linear_movement_with_velocity.getptr(p_data_name);
	if (velocity_name == nullptr) {
		return;
	}
	DataValue *data_value = _data.getptr(p_data_name);
	DataValue *movement_data_value = _data.getptr(*velocity_name);
	if (data_value == nullptr || movement_data_value == nullptr) {
		return;
	}
	switch (movement_data_value->Value.get_type()) {
		case Variant::FLOAT:
			data_value->Value = (float)data_value->Value + p_delta * (float)movement_data_value->Value;
			break;
		case Variant::VECTOR3:
			data_value->Value = (Vector3)data_value->Value + p_delta * (Vector3)movement_data_value->Value;
			break;
		case Variant::VECTOR2:
			data_value->Value = (Vector2)data_value->Value + p_delta * (Vector2)movement_data_value->Value;
			break;
		default:
			break;
	}
}

void CompositeNode::_fire_data_updated_callbacks(const StringName &p_data_name) {
	DataValue *data_value = _data.getptr(p_data_name);
	if (data_value == nullptr) {
		return;
	}
	Vector<Callable> callbacks_snapshot = data_value->DataUpdatedCallbacks;
	const Variant callback_val = data_value->Value;
	for (int i = 0; i < callbacks_snapshot.size(); i++) {
		callbacks_snapshot[i].call(callback_val);
	}
	data_value = _data.getptr(p_data_name);
	if (data_value != nullptr) {
		Vector<StringName> sums_snapshot = data_value->PartOfSums;
		const Variant sum_val = data_value->Value;
		for (const StringName &sum_data_name : sums_snapshot) {
			DataSumSettings *sum_settings = _sums.getptr(sum_data_name);
			if (sum_settings == nullptr) {
				continue;
			}
			update_sum_component(*sum_settings, p_data_name, sum_val);
		}
	}
}

void CompositeNode::_authoritySetDataRPC(int from_peer_id, int dataID, Variant value) {
	if (dataID < 0 || dataID >= _sync_data_on_change_sorting.size()) {
		return;
	}
	StringName dataName = _sync_data_on_change_sorting[dataID];
	SetData(dataName, value, false, from_peer_id);
}

CompositeNode *CompositeNode::GetCompositeNodeInParents(Node *node) {
	while (node != nullptr) {
		CompositeNode *currentNodeComposite = dynamic_cast<CompositeNode *>(node);
		if (currentNodeComposite != nullptr) {
			return currentNodeComposite;
		}
		node = node->get_parent();
	}
	return nullptr;
}

int CompositeNode::_find_net_rpc_index(const StringName &p_name) const {
	for (int i = 0; i < _net_rpcs.size(); i++) {
		if (_net_rpcs[i].Name == p_name) {
			return i;
		}
	}
	return -1;
}

void CompositeNode::RegisterNetRPC(const StringName &rpc_name, Callable callable, Array parameter_types,
		CommunicationLine::ParamType expected_answer, MultiplayerPeer::TransferMode mode) {
	GodotProfileFunction();
	for (const NetRPCDefinition &existing : _net_rpcs) {
		if (existing.Name == rpc_name) {
			print_error(vformat("CompositeNode::RegisterNetRPC: RPC '%s' already exists on '%s'!", rpc_name, get_name()));
			return;
		}
	}
	ERR_FAIL_COND_MSG(_net_rpcs.size() >= 255, "CompositeNode::RegisterNetRPC: max 255 RPCs per CompositeNode.");

	NetRPCDefinition def;
	def.Name = rpc_name;
	def.FunctionCallable = callable;
	for (int i = 0; i < parameter_types.size(); i++) {
		if (parameter_types[i].is_num()) {
			def.Parameters.append(static_cast<CommunicationLine::ParamType>((int)parameter_types[i]));
		}
	}
	def.ExpectedAnswer = expected_answer;
	def.Mode = mode;
	_net_rpcs.push_back(def);
	_net_rpcs.sort_custom<NetRPCDefinitionComparator>();
}

void CompositeNode::CallNetRPCOnServer(const StringName &rpc_name, Array parameters) {
	CallNetRPCOnPeer(rpc_name, parameters, GetServerID());
}

void CompositeNode::CallNetRPCOnPeer(const StringName &rpc_name, Array parameters, int peer_id) {
	GodotProfileFunction();
	if (peer_id == GetLocalMultiplayerID() || peer_id <= 0) {
		return;
	}
	const int rpc_idx = _find_net_rpc_index(rpc_name);
	ERR_FAIL_COND_MSG(rpc_idx < 0, vformat("CompositeNode::CallNetRPCOnPeer: unknown RPC '%s' on '%s'.", rpc_name, get_name()));
	CompositeReplicationSystem *rep = CompositeReplicationSystem::get_singleton();
	if (rep == nullptr) {
		return;
	}
	rep->send_net_rpc(this, static_cast<uint8_t>(rpc_idx), parameters, _net_rpcs[rpc_idx].Mode, peer_id, -1);
}

void CompositeNode::CallNetRPCOnAllClients(const StringName &rpc_name, Array parameters, int exclude_peer_id) {
	GodotProfileFunction();
	const int rpc_idx = _find_net_rpc_index(rpc_name);
	ERR_FAIL_COND_MSG(rpc_idx < 0, vformat("CompositeNode::CallNetRPCOnAllClients: unknown RPC '%s' on '%s'.", rpc_name, get_name()));
	CompositeReplicationSystem *rep = CompositeReplicationSystem::get_singleton();
	if (rep == nullptr) {
		return;
	}
	rep->send_net_rpc(this, static_cast<uint8_t>(rpc_idx), parameters, _net_rpcs[rpc_idx].Mode, -1, exclude_peer_id);
}

Ref<FutureValue> CompositeNode::CallNetRPCOnServerExpectAnswer(const StringName &rpc_name, Array parameters) {
	return CallNetRPCOnPeerExpectAnswer(rpc_name, parameters, GetServerID());
}

Ref<FutureValue> CompositeNode::CallNetRPCOnPeerExpectAnswer(const StringName &rpc_name, Array parameters, int peer_id) {
	GodotProfileFunction();
	const int rpc_idx = _find_net_rpc_index(rpc_name);
	ERR_FAIL_COND_V_MSG(rpc_idx < 0, {}, vformat("CompositeNode::CallNetRPCOnPeerExpectAnswer: unknown RPC '%s' on '%s'.", rpc_name, get_name()));
	CompositeReplicationSystem *rep = CompositeReplicationSystem::get_singleton();
	if (rep == nullptr) {
		Ref<FutureValue> f;
		f.instantiate();
		f->set_value(Variant());
		return f;
	}
	return rep->send_net_rpc_expect_answer(this, static_cast<uint8_t>(rpc_idx), parameters, _net_rpcs[rpc_idx].ExpectedAnswer, peer_id);
}

void CompositeNode::SynchronizeAllToSingleClient(int client_multiplayer_id) {
	GodotProfileFunction();
	if (CompositeReplicationSystem *rep = CompositeReplicationSystem::get_singleton()) {
		rep->send_single_node_snapshot(this, client_multiplayer_id);
	}

	Array callback_params;
	callback_params.append(client_multiplayer_id);
	CallCallbacks("SynchronizeAllToSingleClient", callback_params);
}

void CompositeNode::_serialize_snapshot_to_buffer(Ref<StreamPeerBuffer> &p_buf) const {
	GodotProfileFunction();
	p_buf->put_u32(_composite_ID);
	p_buf->put_32(_initialized_authority_id);
	p_buf->put_u32(_reliable_version);
	p_buf->put_string(String(_registered_path_key));

	PackedByteArray data_bytes;
	int offset = 0;
	auto encode_section = [&](int count, const auto &getter_name, const auto &getter_type) {
		const int mask_bytes = (count + 7) / 8;
		data_bytes.resize(offset + 2 + mask_bytes);
		encode_uint16(static_cast<uint16_t>(count), data_bytes.ptrw() + offset);
		offset += 2;
		const int mask_start = offset;
		if (mask_bytes > 0) {
			memset(data_bytes.ptrw() + mask_start, 0, mask_bytes);
		}
		offset += mask_bytes;
		for (int i = 0; i < count; i++) {
			const StringName name = getter_name(i);
			const DataValue *dv = _data.getptr(name);
			if (dv != nullptr && dv->Value.get_type() != Variant::NIL) {
				const int byte_idx = mask_start + (i / 8);
				data_bytes.set(byte_idx, data_bytes[byte_idx] | static_cast<uint8_t>(1 << (i % 8)));
				offset += _encodeDataToPackage(dv->Value, data_bytes, offset, getter_type(i));
			}
		}
	};

	encode_section(
			_sync_data_on_change_sorting.size(),
			[&](int i) { return _sync_data_on_change_sorting[i]; },
			[&](int i) { return _sync_data_on_change.getptr(_sync_data_on_change_sorting[i])->SyncType; });
	encode_section(
			_sync_data_high_freq.size(),
			[&](int i) { return _sync_data_high_freq[i].DataName; },
			[&](int i) { return _sync_data_high_freq[i].SyncType; });
	encode_section(
			_sync_data_low_freq.size(),
			[&](int i) { return _sync_data_low_freq[i].DataName; },
			[&](int i) { return _sync_data_low_freq[i].SyncType; });

	p_buf->put_u32(static_cast<uint32_t>(data_bytes.size()));
	if (!data_bytes.is_empty()) {
		p_buf->put_data(data_bytes.ptr(), data_bytes.size());
	}

	p_buf->put_u8(static_cast<uint8_t>(MIN(_sync_arrays.size(), 255)));
	for (int i = 0; i < MIN(_sync_arrays.size(), 255); i++) {
		p_buf->put_string(String(_sync_arrays[i].Name));
		if (_sync_arrays[i].ArrayRef.is_valid()) {
			_sync_arrays[i].ArrayRef->serialize_snapshot_contents(p_buf);
		} else {
			p_buf->put_u16(0);
		}
	}

	LocalVector<Pair<StringName, PackedByteArray>> hook_blobs;
	for (int i = 0; i < _snapshot_hooks.size(); i++) {
		const SnapshotHook &hook = _snapshot_hooks[i];
		if (!hook.SerializeCallable.is_valid()) {
			continue;
		}
		const Variant res = hook.SerializeCallable.call();
		if (res.get_type() == Variant::PACKED_BYTE_ARRAY) {
			const PackedByteArray blob = res;
			if (!blob.is_empty()) {
				hook_blobs.push_back({ hook.Name, blob });
			}
		}
	}
	const uint8_t hook_count = static_cast<uint8_t>(MIN(hook_blobs.size(), static_cast<uint32_t>(255)));
	p_buf->put_u8(hook_count);
	for (uint8_t i = 0; i < hook_count; i++) {
		p_buf->put_string(String(hook_blobs[i].first));
		p_buf->put_u32(static_cast<uint32_t>(hook_blobs[i].second.size()));
		p_buf->put_data(hook_blobs[i].second.ptr(), hook_blobs[i].second.size());
	}
}

void CompositeNode::SetupDataMultiplayerSynchronization(StringName dataName, DataSynchronizationMode syncMode, DataSynchronizationType dataType) {
	GodotProfileFunction();
	if (has_parent_composite_node() && ForwardDataToParentCompositeNode.has(dataName)) {
		_parentCompositeNode->SetupDataMultiplayerSynchronization(dataName, syncMode, dataType);
		return;
	}
	if (_authority_initialized) {
		print_error(vformat("CompositeNode Data Multiplayer Synchronization should not be set up after init_authority! (DataName:  %s)", dataName));
	}

	DataSynchronizationSettings *dataSynchSetting = nullptr;
	if (_sync_data_on_change.has(dataName)) {
		ERR_FAIL_COND_MSG(syncMode != OnChange, vformat("CompositeNode.SetupDataMultiplayerSynchronization called for an already existing DataName: %s but the syncMode doesn't match", dataName));
		dataSynchSetting = &_sync_data_on_change[dataName];
	}

	for (auto &synchSetting : _sync_data_high_freq) {
		if (synchSetting.DataName == dataName) {
			ERR_FAIL_COND_MSG(syncMode != HighFrequency, vformat("CompositeNode.SetupDataMultiplayerSynchronization called for an already existing DataName: %s but the syncMode doesn't match", dataName));
			dataSynchSetting = &synchSetting;
			break;
		}
	}

	for (auto &synchSetting : _sync_data_low_freq) {
		if (synchSetting.DataName == dataName) {
			ERR_FAIL_COND_MSG(syncMode != LowFrequency, vformat("CompositeNode.SetupDataMultiplayerSynchronization called for an already existing DataName: %s but the syncMode doesn't match", dataName));
			dataSynchSetting = &synchSetting;
			break;
		}
	}

	if (dataSynchSetting) {
		ERR_FAIL_COND_MSG(dataSynchSetting->SyncType != dataType, vformat("CompositeNode.SetupDataMultiplayerSynchronization called for an already existing DataName: %s but the dataType doesn't match", dataName));
		return;
	}

	DataSynchronizationSettings newSyncSettings;
	newSyncSettings.DataName = dataName;
	newSyncSettings.SyncType = dataType;

	switch (syncMode) {
		case DataSynchronizationMode::OnChange:
			_sync_data_on_change.insert(dataName, newSyncSettings);
			_sync_data_on_change_sorting.append(dataName);
			_sync_data_on_change_sorting.sort_custom<StringNameComparatorMultiplayerCompatible>();
			for (int i = 0; i < _sync_data_on_change_sorting.size(); i++) {
				_sync_data_on_change.getptr(_sync_data_on_change_sorting[i])->DataID = i;
			}
			_on_change_recv_version.resize_initialized(_sync_data_on_change_sorting.size());
			break;

		case DataSynchronizationMode::LowFrequency:
			newSyncSettings.DataID = -1;
			_sync_data_low_freq.append(newSyncSettings);
			_sync_data_low_freq.sort_custom<DataSynchronizationSettingsComparator>();
			if (_is_authority) {
				if (CompositeReplicationSystem *rep = CompositeReplicationSystem::get_singleton()) {
					rep->register_periodic_node(this);
				}
			}
			break;

		case DataSynchronizationMode::HighFrequency:
			newSyncSettings.DataID = -1;
			_sync_data_high_freq.append(newSyncSettings);
			_sync_data_high_freq.sort_custom<DataSynchronizationSettingsComparator>();
			if (_is_authority) {
				if (CompositeReplicationSystem *rep = CompositeReplicationSystem::get_singleton()) {
					rep->register_periodic_node(this);
				}
			}
			break;
	}
}

void CompositeNode::SetupDataMultiplayerSynchronizationWithLinearMovement(StringName dataName, StringName velocityDataName, DataSynchronizationMode syncMode, DataSynchronizationType dataType) {
	if (has_parent_composite_node() && ForwardDataToParentCompositeNode.has(dataName)) {
		_parentCompositeNode->SetupDataMultiplayerSynchronizationWithLinearMovement(dataName, velocityDataName, syncMode, dataType);
		return;
	}

	SetupDataMultiplayerSynchronization(dataName, syncMode, dataType);
	SetupDataMultiplayerSynchronization(velocityDataName, syncMode, dataType);
	_linear_movement_with_velocity.insert(dataName, velocityDataName);
}

bool CompositeNode::RegisterFunction(StringName functionName, Callable callable) {
	if (_functions.has(functionName)) {
		return false;
	}
	_functions[functionName] = callable;
	return true;
}

void CompositeNode::UnregisterFunction(StringName functionName, const Callable &callable) {
	Callable *function_callable = _functions.getptr(functionName);
	if (function_callable != nullptr && *function_callable == callable) {
		_functions.erase(functionName);
	}
}

void CompositeNode::RegisterFunctionObserver(StringName functionName, const Callable &callable) {
	if (Vector<Callable> *obs = _function_observers.getptr(functionName); obs != nullptr) {
		if (!obs->has(callable)) {
			obs->append(callable);
		}
	} else {
		Vector<Callable> obs_arr;
		obs_arr.append(callable);
		_function_observers.insert(functionName, obs_arr);
	}
}

void CompositeNode::UnregisterFunctionObserver(StringName functionName, const Callable &callable) {
	if (Vector<Callable> *obs = _function_observers.getptr(functionName); obs != nullptr) {
		obs->erase(callable);
		if (obs->is_empty()) {
			_function_observers.erase(functionName);
		}
	}
}

Variant CompositeNode::call_callable_with_error_handling(StringName functionName, const Array &parameters, Callable *function_callable) {
	int argcount = parameters.size();
	const Variant **argptrs = nullptr;
	if (argcount) {
		argptrs = (const Variant **)alloca(sizeof(Variant *) * argcount);
		for (int i = 0; i < argcount; i++) {
			argptrs[i] = &parameters[i];
		}
	}
	if (function_callable == nullptr || function_callable->is_null() ||
			(!function_callable->is_custom() &&
					ObjectDB::get_instance(function_callable->get_object_id()) == nullptr)) {
		ERR_PRINT("CompositeNode: skipping stale callback '" + String(functionName) + "' -> method '" +
				(function_callable ? String(function_callable->get_method()) : String("<null>")) +
				"' (target object freed without UnregisterCallback)");
		return Variant();
	}

	Callable::CallError ce;
	Variant ret;
	function_callable->callp(argptrs, argcount, ret, ce);
	switch (ce.error) {
		case Callable::CallError::CALL_ERROR_INVALID_METHOD:
			ERR_PRINT("Callable call returned Invalid Method with function: " + String(functionName));
			break;
		case Callable::CallError::CALL_ERROR_INVALID_ARGUMENT:
			ERR_PRINT("Invalid argument passed to function: " + String(functionName));
			break;
		case Callable::CallError::CALL_ERROR_TOO_MANY_ARGUMENTS:
			ERR_PRINT("Too many arguments passed to function: " + String(functionName));
			break;
		case Callable::CallError::CALL_ERROR_TOO_FEW_ARGUMENTS:
			ERR_PRINT("Too few arguments passed to function: " + String(functionName));
			break;
		case Callable::CallError::CALL_ERROR_INSTANCE_IS_NULL:
			ERR_PRINT("Instance is null while calling function: " + String(functionName));
			break;
		case Callable::CallError::CALL_ERROR_METHOD_NOT_CONST:
			ERR_PRINT("Method is not const while calling function: " + String(functionName));
			break;
		default:
			break;
	}
	return ret;
}

Variant CompositeNode::CallFunction(StringName functionName, const Array &parameters) {
	GodotProfileFunction();
	if (Callable *function_callable = _functions.getptr(functionName); function_callable != nullptr) {
		Variant ret = call_callable_with_error_handling(functionName, parameters, function_callable);
		if (Vector<Callable> *obs = _function_observers.getptr(functionName); obs != nullptr) {
			Vector<Callable> obs_snapshot = *obs;
			for (Callable &observer : obs_snapshot) {
				call_callable_with_error_handling(functionName, parameters, &observer);
			}
		}
		return ret;
	}
	if (has_parent_composite_node()) {
		return _parentCompositeNode->CallFunction(functionName, parameters);
	}
	return Variant();
}

Ref<FutureValue> CompositeNode::CallFunctionOnAuthority(StringName functionName, const Array &parameters, bool expect_answer) {
	GodotProfileFunction();

	if (IsAuthority()) {
		Variant result = CallFunction(functionName, parameters);
		if (!expect_answer) {
			return {};
		}
		Ref<FutureValue> f = memnew(FutureValue);
		Object *function_state = result.get_type() == Variant::OBJECT ? result.get_validated_object() : nullptr;
		if (function_state != nullptr && function_state->is_class("GDScriptFunctionState")) {
			function_state->connect("completed", callable_mp(f.ptr(), &FutureValue::set_value), Object::CONNECT_ONE_SHOT);
		} else {
			f->set_value(result);
		}
		return f;
	}

	CompositeReplicationSystem *rep = CompositeReplicationSystem::get_singleton();
	if (rep == nullptr) {
		if (!expect_answer) {
			return {};
		}
		Ref<FutureValue> f = memnew(FutureValue);
		f->set_value(Variant());
		return f;
	}
	return rep->send_call_authority_func(this, functionName, parameters, expect_answer);
}

bool CompositeNode::HasCallback(StringName callbackName) {
	if (has_parent_composite_node() && ForwardCallbacksToParentCompositeNode.has(callbackName)) {
		return _parentCompositeNode->HasCallback(callbackName);
	}
	return _callbacks.has(callbackName);
}

void CompositeNode::RegisterCallback(StringName callbackName, const Callable &callable) {
	GodotProfileFunction();
	if (has_parent_composite_node() && ForwardCallbacksToParentCompositeNode.has(callbackName)) {
		_parentCompositeNode->RegisterCallback(callbackName, callable);
		return;
	}
	if (Vector<Callable> *callback_callbacks = _callbacks.getptr(callbackName); callback_callbacks != nullptr) {
		callback_callbacks->append(callable);
	} else {
		Vector<Callable> callbacks_arr;
		callbacks_arr.append(callable);
		_callbacks.insert(callbackName, callbacks_arr);
	}
}

void CompositeNode::UnregisterCallback(StringName callbackName, const Callable &callable) {
	GodotProfileFunction();
	if (has_parent_composite_node() && ForwardCallbacksToParentCompositeNode.has(callbackName)) {
		_parentCompositeNode->UnregisterCallback(callbackName, callable);
		return;
	}
	if (Vector<Callable> *callback_callbacks = _callbacks.getptr(callbackName); callback_callbacks != nullptr) {
		callback_callbacks->erase(callable);
	}
}

void CompositeNode::CallCallbacks(StringName callbackName, const Array &parameters) {
	GodotProfileFunction();
	if (has_parent_composite_node() && ForwardCallbacksToParentCompositeNode.has(callbackName)) {
		_parentCompositeNode->CallCallbacks(callbackName, parameters);
		return;
	}
	if (Vector<Callable> *callback_callbacks = _callbacks.getptr(callbackName); callback_callbacks != nullptr) {
		Vector<Callable> callbacks_snapshot = *callback_callbacks;
		for (Callable &callback_callback : callbacks_snapshot) {
			call_callable_with_error_handling(callbackName, parameters, &callback_callback);
		}
	}
}

bool CompositeNode::HasData(StringName dataName) {
	if (has_parent_composite_node() && ForwardDataToParentCompositeNode.has(dataName)) {
		return _parentCompositeNode->HasData(dataName);
	}
	return _data.has(dataName);
}

void CompositeNode::SetData(StringName dataName, Variant value, bool skipCallbacks, int skipMultiplayerPeer, bool increment) {
	GodotProfileFunction();
	if (has_parent_composite_node() && ForwardDataToParentCompositeNode.has(dataName)) {
		_parentCompositeNode->SetData(dataName, value, skipCallbacks, skipMultiplayerPeer, increment);
		return;
	}

	const bool is_controller_key = (dataName == SNAME("ControllerPeerID"));
	int old_controller_peer_id = 0;

	DataValue *data_value = _data.getptr(dataName);
	if (data_value != nullptr) {
		if (is_controller_key && data_value->Value.get_type() != Variant::NIL) {
			old_controller_peer_id = static_cast<int>(data_value->Value);
		}
		if (!increment) {
			data_value->Value = value;
		} else {
			switch (data_value->Value.get_type()) {
				case Variant::INT:
					data_value->Value = (int)data_value->Value + (int)value;
					break;
				case Variant::FLOAT:
					data_value->Value = (float)data_value->Value + (float)value;
					break;
				case Variant::VECTOR2:
					data_value->Value = (Vector2)data_value->Value + (Vector2)value;
					break;
				case Variant::VECTOR3:
					data_value->Value = (Vector3)data_value->Value + (Vector3)value;
					break;
				default:
					break;
			}
		}

		if (!skipCallbacks) {
			Vector<Callable> callbacks_snapshot = data_value->DataUpdatedCallbacks;
			const Variant callback_val = data_value->Value;
			for (int i = 0; i < callbacks_snapshot.size(); i++) {
				callbacks_snapshot[i].call(callback_val);
			}
			// Re-fetch after callbacks in case _data rehashed.
			data_value = _data.getptr(dataName);
			if (data_value != nullptr) {
				Vector<StringName> sums_snapshot = data_value->PartOfSums;
				const Variant sum_val = data_value->Value;
				for (const StringName &sum_data_name : sums_snapshot) {
					DataSumSettings *sum_settings = _sums.getptr(sum_data_name);
					if (sum_settings == nullptr) {
						continue;
					}
					update_sum_component(*sum_settings, dataName, sum_val);
				}
			}
		}
	} else {
		DataValue new_data_value;
		new_data_value.Value = value;
		_data.insert(dataName, new_data_value);
		data_value = _data.getptr(dataName);
	}

	const Variant final_value = data_value ? data_value->Value : value;

	if (is_controller_key) {
		const int new_controller_peer_id = final_value.get_type() != Variant::NIL ? static_cast<int>(final_value) : 0;
		if (new_controller_peer_id != old_controller_peer_id) {
			if (CompositeReplicationSystem *rep = CompositeReplicationSystem::get_singleton()) {
				rep->notify_viewer_controller_changed(this, old_controller_peer_id, new_controller_peer_id);
			}
		}
	}

	if (IsAuthority()) {
		if (DataSynchronizationSettings *sync_config = _sync_data_on_change.getptr(dataName)) {
			if (!_values_equal_for_sync(final_value, sync_config->LastSentValue, sync_config->SyncType)) {
				if (!sync_config->Dirty) {
					sync_config->Dirty = true;
					sync_config->SkipPeerID = skipMultiplayerPeer;
				} else if (sync_config->SkipPeerID != skipMultiplayerPeer) {
					sync_config->SkipPeerID = -1;
				}
				if (CompositeReplicationSystem *rep = CompositeReplicationSystem::get_singleton()) {
					rep->mark_node_reliable_dirty(this);
				}
			} else if (sync_config->Dirty) {
				sync_config->Dirty = false;
				sync_config->SkipPeerID = -1;
			}
			return;
		}
		for (DataSynchronizationSettings &setting : _sync_data_low_freq) {
			if (setting.DataName == dataName) {
				if (!_values_equal_for_sync(final_value, setting.LastSentValue, setting.SyncType)) {
					setting.Dirty = true;
					setting.ChangeTick = ++_periodic_change_counter;
				}
				return;
			}
		}
		for (DataSynchronizationSettings &setting : _sync_data_high_freq) {
			if (setting.DataName == dataName) {
				if (!_values_equal_for_sync(final_value, setting.LastSentValue, setting.SyncType)) {
					setting.Dirty = true;
					setting.ChangeTick = ++_periodic_change_counter;
				}
				return;
			}
		}
	}
}

void CompositeNode::SetDataOnAuthority(StringName dataName, Variant value) {
	GodotProfileFunction();
	if (has_parent_composite_node() && ForwardDataToParentCompositeNode.has(dataName)) {
		_parentCompositeNode->SetDataOnAuthority(dataName, value);
		return;
	}
	SetData(dataName, value);
	if (!IsAuthority()) {
		DataSynchronizationSettings *sync_config = _sync_data_on_change.getptr(dataName);
		ERR_FAIL_COND_MSG(sync_config == nullptr, vformat("SetDataOnAuthority (%s) can only be called for data that has OnChange Synchronization Settings set up.", dataName));
		if (CompositeReplicationSystem *rep = CompositeReplicationSystem::get_singleton()) {
			rep->send_authority_set_data(this, static_cast<uint8_t>(sync_config->DataID), value);
		}
	}
}

void CompositeNode::PauseData(StringName dataName) {
	GodotProfileFunction();
	if (!IsAuthority()) {
		print_error(vformat("Data (%s) can only be paused on authority", dataName));
		return;
	}

	if (has_parent_composite_node() && ForwardDataToParentCompositeNode.has(dataName)) {
		_parentCompositeNode->PauseData(dataName);
		return;
	}

	for (auto &item_low_freq : _sync_data_low_freq) {
		if (item_low_freq.DataName == dataName) {
			item_low_freq.Paused = true;
			return;
		}
	}

	for (auto &high_freq_item : _sync_data_high_freq) {
		if (high_freq_item.DataName == dataName) {
			high_freq_item.Paused = true;
			return;
		}
	}

	print_error(vformat("Data (%s) needs to have low or high frequency synchronization setting to be paused", dataName));
}

void CompositeNode::UnpauseData(StringName dataName) {
	GodotProfileFunction();
	if (!IsAuthority()) {
		print_error(vformat("Data (%s) can only be unpaused on authority", dataName));
		return;
	}

	if (has_parent_composite_node() && ForwardDataToParentCompositeNode.has(dataName)) {
		_parentCompositeNode->UnpauseData(dataName);
		return;
	}

	for (auto &item_low_freq : _sync_data_low_freq) {
		if (item_low_freq.DataName == dataName) {
			item_low_freq.Paused = false;
			if (const DataValue *dv = _data.getptr(dataName)) {
				if (!_values_equal_for_sync(dv->Value, item_low_freq.LastSentValue, item_low_freq.SyncType)) {
					item_low_freq.Dirty = true;
					item_low_freq.ChangeTick = ++_periodic_change_counter;
				}
			}
			return;
		}
	}

	for (auto &high_freq_item : _sync_data_high_freq) {
		if (high_freq_item.DataName == dataName) {
			high_freq_item.Paused = false;
			if (const DataValue *dv = _data.getptr(dataName)) {
				if (!_values_equal_for_sync(dv->Value, high_freq_item.LastSentValue, high_freq_item.SyncType)) {
					high_freq_item.Dirty = true;
					high_freq_item.ChangeTick = ++_periodic_change_counter;
				}
			}
			return;
		}
	}

	print_error(vformat("Data (%s) needs to have low or high frequency synchronization setting to be unpaused", dataName));
}

void CompositeNode::RegisterDataUpdatedCallback(StringName dataName, Callable callable, bool callIfDataExists) {
	GodotProfileFunction();
	if (has_parent_composite_node() && ForwardDataToParentCompositeNode.has(dataName)) {
		_parentCompositeNode->RegisterDataUpdatedCallback(dataName, callable, callIfDataExists);
		return;
	}
	DataValue *data_value = _data.getptr(dataName);
	if (data_value == nullptr) {
		_data.insert(dataName, {});
		data_value = _data.getptr(dataName);
	}

	data_value->DataUpdatedCallbacks.append(callable);

	if (callIfDataExists && data_value->Value.get_type() != Variant::NIL) {
		callable.call(data_value->Value);
	}
}

void CompositeNode::UnregisterDataUpdatedCallback(StringName dataName, Callable callable) {
	GodotProfileFunction();
	if (has_parent_composite_node() && ForwardDataToParentCompositeNode.has(dataName)) {
		_parentCompositeNode->UnregisterDataUpdatedCallback(dataName, callable);
		return;
	}
	if (DataValue *data_value = _data.getptr(dataName); data_value != nullptr) {
		data_value->DataUpdatedCallbacks.erase(callable);
	}
}

Variant CompositeNode::GetData(StringName dataName) {
	GodotProfileFunction();
	if (has_parent_composite_node() && ForwardDataToParentCompositeNode.has(dataName)) {
		return _parentCompositeNode->GetData(dataName);
	}
	if (DataValue *data_value = _data.getptr(dataName); data_value != nullptr) {
		return data_value->Value;
	}
	return Variant();
}

void CompositeNode::AddDataToSumDefinition(StringName sumDataName, StringName componentDataName, float initial_value) {
	GodotProfileFunction();
	if (has_parent_composite_node() && ForwardDataToParentCompositeNode.has(componentDataName)) {
		_parentCompositeNode->AddDataToSumDefinition(sumDataName, componentDataName, initial_value);
		return;
	}

	DataSumSettings *sum_settings = _sums.getptr(sumDataName);
	if (sum_settings == nullptr) {
		DataSumSettings new_settings;
		new_settings.SumDataName = sumDataName;
		_sums.insert(sumDataName, new_settings);
		sum_settings = _sums.getptr(sumDataName);
	}

	sum_settings->SumComponentsDataNames.append(componentDataName);
	sum_settings->SumComponentsValues.append(initial_value);
	update_sum_component(*sum_settings, componentDataName, initial_value);

	DataValue *data_value = _data.getptr(componentDataName);
	if (data_value == nullptr) {
		_data.insert(componentDataName, {});
		data_value = _data.getptr(componentDataName);
	}
	data_value->PartOfSums.append(sumDataName);
}

Ref<SynchronizedArray> CompositeNode::CreateSynchronizedArray(StringName variableName) {
	for (const SyncArrayEntry &entry : _sync_arrays) {
		if (entry.Name == variableName) {
			return entry.ArrayRef;
		}
	}
	ERR_FAIL_COND_V_MSG(_sync_arrays.size() >= 255, {}, "CompositeNode::CreateSynchronizedArray: max 255 arrays per CompositeNode.");
	Ref<SynchronizedArray> arr = SynchronizedArray::create_for_composite_node(this, static_cast<uint8_t>(_sync_arrays.size()));
	_sync_arrays.push_back({ variableName, arr });
	_sync_arrays.sort_custom<SyncArrayEntryComparator>();
	for (int i = 0; i < _sync_arrays.size(); i++) {
		_sync_arrays[i].ArrayRef->_array_id = static_cast<uint8_t>(i);
	}
	return arr;
}

void CompositeNode::RegisterSnapshotHook(const StringName &hook_name, Callable serialize_callable, Callable deserialize_callable) {
	for (int i = 0; i < _snapshot_hooks.size(); i++) {
		if (_snapshot_hooks[i].Name == hook_name) {
			_snapshot_hooks.write[i].SerializeCallable = serialize_callable;
			_snapshot_hooks.write[i].DeserializeCallable = deserialize_callable;
			return;
		}
	}
	ERR_FAIL_COND_MSG(_snapshot_hooks.size() >= 255, "CompositeNode::RegisterSnapshotHook: max 255 hooks per CompositeNode.");
	_snapshot_hooks.push_back({ hook_name, serialize_callable, deserialize_callable });
	_snapshot_hooks.sort_custom<SnapshotHookComparator>();
}

void CompositeNode::UnregisterSnapshotHook(const StringName &hook_name) {
	for (int i = 0; i < _snapshot_hooks.size(); i++) {
		if (_snapshot_hooks[i].Name == hook_name) {
			_snapshot_hooks.remove_at(i);
			return;
		}
	}
}
