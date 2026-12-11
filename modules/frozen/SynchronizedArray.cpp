#include "SynchronizedArray.h"

#include "CompositeNode.h"
#include "CompositeReplicationSystem.h"

#include "core/io/compression.h"
#include "core/object/callable_mp.h"
#include "core/object/class_db.h"
#include "core/profiling/profiling.h"

void SynchronizedArray::_bind_methods() {
	BIND_ENUM_CONSTANT(Added);
	BIND_ENUM_CONSTANT(Removed);
	BIND_ENUM_CONSTANT(Changed);

	ClassDB::bind_method(D_METHOD("sync_all", "to_peer_id"), &SynchronizedArray::sync_all);
	ClassDB::bind_method(D_METHOD("size"), &SynchronizedArray::size);
	ClassDB::bind_method(D_METHOD("is_empty"), &SynchronizedArray::is_empty);
	ClassDB::bind_method(D_METHOD("get_element", "index"), &SynchronizedArray::get_element);
	ClassDB::bind_method(D_METHOD("append", "value"), &SynchronizedArray::append);
	ClassDB::bind_method(D_METHOD("insert", "at_index", "value"), &SynchronizedArray::insert);
	ClassDB::bind_method(D_METHOD("erase", "value"), &SynchronizedArray::erase);
	ClassDB::bind_method(D_METHOD("remove_at", "at_index"), &SynchronizedArray::remove_at);
	ClassDB::bind_method(D_METHOD("clear"), &SynchronizedArray::clear);
	ClassDB::bind_method(D_METHOD("change_at", "at_index", "new_value"), &SynchronizedArray::change_at);
	ClassDB::bind_method(D_METHOD("_iter_init", "v"), &SynchronizedArray::_iter_init);
	ClassDB::bind_method(D_METHOD("_iter_next", "v"), &SynchronizedArray::_iter_next);
	ClassDB::bind_method(D_METHOD("_iter_get", "v"), &SynchronizedArray::_iter_get);

	ClassDB::bind_static_method("SynchronizedArray", D_METHOD("create", "communication_line", "prefix"),
			&SynchronizedArray::create);

	ADD_SIGNAL(MethodInfo("ElementChanged",
			PropertyInfo(Variant::INT, "change_type", PROPERTY_HINT_ENUM, "Added,Removed,Changed"),
			PropertyInfo(Variant::NIL, "value", PROPERTY_HINT_NONE, "", PROPERTY_USAGE_NIL_IS_VARIANT),
			PropertyInfo(Variant::INT, "index")));
}

SynchronizedArray::SynchronizedArray() {
}

Ref<SynchronizedArray> SynchronizedArray::create(Ref<CommunicationLine> communication_line, String prefix) {
	GodotProfileFunction();
	Ref<SynchronizedArray> instance;
	instance.instantiate();

	instance->SYNC_ALL_FUNCTION = prefix + "_sync";
	instance->APPEND_FUNCTION = prefix + "_append";
	instance->INSERT_FUNCTION = prefix + "_insert";
	instance->REMOVE_AT_FUNCTION = prefix + "_remove_at";
	instance->CLEAR_FUNCTION = prefix + "_clear";
	instance->CHANGE_AT_FUNCTION = prefix + "_change_at";

	instance->_communication_line = communication_line;

	Array params;
	params.append(CommunicationLine::U16);
	params.append(CommunicationLine::Bytes);
	params.append(CommunicationLine::U16);
	instance->_communication_line->add_function_definition(instance->SYNC_ALL_FUNCTION,
			callable_mp(instance.ptr(), &SynchronizedArray::remote_sync_all),
			params, CommunicationLine::None,
			MultiplayerPeer::TRANSFER_MODE_RELIABLE);

	params.clear();
	params.append(CommunicationLine::VariantType);
	instance->_communication_line->add_function_definition(instance->APPEND_FUNCTION,
			callable_mp(instance.ptr(), &SynchronizedArray::remote_append),
			params, CommunicationLine::None,
			MultiplayerPeer::TRANSFER_MODE_RELIABLE);

	params.clear();
	params.append(CommunicationLine::U16);
	params.append(CommunicationLine::VariantType);
	instance->_communication_line->add_function_definition(instance->INSERT_FUNCTION,
			callable_mp(instance.ptr(), &SynchronizedArray::remote_insert),
			params, CommunicationLine::None,
			MultiplayerPeer::TRANSFER_MODE_RELIABLE);

	params.clear();
	params.append(CommunicationLine::U16);
	instance->_communication_line->add_function_definition(instance->REMOVE_AT_FUNCTION,
			callable_mp(instance.ptr(), &SynchronizedArray::remote_remove_at),
			params, CommunicationLine::None,
			MultiplayerPeer::TRANSFER_MODE_RELIABLE);

	params.clear();
	instance->_communication_line->add_function_definition(instance->CLEAR_FUNCTION,
			callable_mp(instance.ptr(), &SynchronizedArray::remote_clear),
			params, CommunicationLine::None,
			MultiplayerPeer::TRANSFER_MODE_RELIABLE);

	params.clear();
	params.append(CommunicationLine::U16);
	params.append(CommunicationLine::VariantType);
	instance->_communication_line->add_function_definition(instance->CHANGE_AT_FUNCTION,
			callable_mp(instance.ptr(), &SynchronizedArray::remote_change_at),
			params, CommunicationLine::None,
			MultiplayerPeer::TRANSFER_MODE_RELIABLE);

	return instance;
}

Ref<SynchronizedArray> SynchronizedArray::create_for_composite_node(CompositeNode *p_owner, uint8_t p_array_id) {
	Ref<SynchronizedArray> instance;
	instance.instantiate();
	instance->_composite_node.set(p_owner);
	instance->_array_id = p_array_id;
	return instance;
}

void SynchronizedArray::emit_element_changed(ElementChangeType change_type, Variant value, int index) {
	emit_signal("ElementChanged", (int)change_type, value, index);
}

void SynchronizedArray::serialize_snapshot_contents(Ref<StreamPeerBuffer> &p_buf) const {
	const uint16_t count = static_cast<uint16_t>(MIN(_array.size(), 65535));
	p_buf->put_u16(count);
	for (uint16_t i = 0; i < count; i++) {
		p_buf->put_var(_array[i]);
	}
}

void SynchronizedArray::populate_silent_from_snapshot(Ref<StreamPeerBuffer> &p_buf) {
	if (p_buf->get_available_bytes() < 2) {
		return;
	}
	const uint16_t count = p_buf->get_u16();
	_array.clear();
	for (uint16_t i = 0; i < count; i++) {
		if (p_buf->get_available_bytes() <= 0) {
			break;
		}
		_array.append(p_buf->get_var());
	}
}

void SynchronizedArray::emit_all_added_after_snapshot() {
	for (int i = 0; i < _array.size(); i++) {
		emit_element_changed(Added, _array[i], i);
	}
}

void SynchronizedArray::remote_sync_all(int sender_id, int number_of_elements, PackedByteArray elements_buffer, int uncompressed_size) {
	GodotProfileFunction();
	if (uncompressed_size > 0) {
		PackedByteArray dataPackage;
		Compression::Mode mode = Compression::MODE_FASTLZ;

		int64_t buffer_size = uncompressed_size;
		dataPackage.resize(buffer_size);
		int result = Compression::decompress(dataPackage.ptrw(), buffer_size, elements_buffer.ptr(), elements_buffer.size(), mode);
		result = result >= 0 ? result : 0;
		dataPackage.resize(result);
		elements_buffer = dataPackage;
	}
	Ref<StreamPeerBuffer> buf;
	buf.instantiate();
	buf->set_data_array(elements_buffer);

	_array.clear();
	for (int i = 0; i < number_of_elements; i++) {
		Variant value = buf->get_var();
		_array.append(value);
		emit_element_changed(Added, value, _array.size() - 1);
	}
}

void SynchronizedArray::remote_append(int sender_id, Variant value) {
	GodotProfileFunction();
	_array.append(value);
	emit_element_changed(Added, value, _array.size() - 1);
}

void SynchronizedArray::remote_insert(int sender_id, int at_index, Variant value) {
	GodotProfileFunction();
	if (at_index < 0 || at_index > _array.size()) {
		print_error("SynchronizedArray received an insert request with an index out of bounds. Appending the value instead...");
		at_index = _array.size();
	}
	_array.insert(at_index, value);
	emit_element_changed(Added, value, at_index);
}

void SynchronizedArray::remote_remove_at(int sender_id, int at_index) {
	GodotProfileFunction();
	if (at_index < 0 || at_index >= _array.size()) {
		print_error("SynchronizedArray received a remove_at request with an index out of bounds.");
		return;
	}
	Variant value = _array[at_index];
	_array.remove_at(at_index);
	emit_element_changed(Removed, value, at_index);
}

void SynchronizedArray::remote_clear(int sender_id) {
	GodotProfileFunction();
	for (int i = 0; i < _array.size(); i++) {
		emit_element_changed(Removed, _array[i], i);
	}
	_array.clear();
}

void SynchronizedArray::remote_change_at(int sender_id, int at_index, Variant value) {
	GodotProfileFunction();
	if (at_index < 0 || at_index >= _array.size()) {
		print_error("SynchronizedArray received a change_at request with an index out of bounds.");
		return;
	}
	_array[at_index] = value;
	emit_element_changed(Changed, value, at_index);
}

void SynchronizedArray::sync_all(int to_peer_id) {
	GodotProfileFunction();
	if (_array.is_empty()) {
		return;
	}
	Ref<StreamPeerBuffer> stream;
	stream.instantiate();
	for (int i = 0; i < _array.size(); i++) {
		stream->put_var(_array[i]);
	}

	PackedByteArray packet_byte_array = stream->get_data_array();
	int uncompressed_size = packet_byte_array.size();
	if (uncompressed_size > 50) {
		PackedByteArray compressed;
		Compression::Mode mode = Compression::MODE_FASTLZ;
		compressed.resize(Compression::get_max_compressed_buffer_size(uncompressed_size, mode));
		int result = Compression::compress(compressed.ptrw(), packet_byte_array.ptr(), uncompressed_size, mode);
		result = result >= 0 ? result : 0;
		compressed.resize(result);
		packet_byte_array = compressed;
	} else {
		uncompressed_size = 0;
	}

	if (_composite_node.is_valid()) {
		CompositeReplicationSystem *rep = CompositeReplicationSystem::get_singleton();
		if (rep != nullptr) {
			Ref<StreamPeerBuffer> payload;
			payload.instantiate();
			payload->put_u16(static_cast<uint16_t>(_array.size()));
			payload->put_u32(static_cast<uint32_t>(uncompressed_size));
			payload->put_u32(static_cast<uint32_t>(packet_byte_array.size()));
			if (!packet_byte_array.is_empty()) {
				payload->put_data(packet_byte_array.ptr(), packet_byte_array.size());
			}
			rep->send_sync_array_op(_composite_node.get_nocheck(), _array_id, CompositeReplicationSystem::SYNC_ARRAY_SYNC_ALL, to_peer_id, payload->get_data_array());
		}
		return;
	}

	if (_communication_line.is_valid()) {
		Array params;
		params.append(_array.size());
		params.append(packet_byte_array);
		params.append(uncompressed_size);
		_communication_line->call_function_on_peer(SYNC_ALL_FUNCTION, params, to_peer_id);
	}
}

int SynchronizedArray::size() const {
	return _array.size();
}

bool SynchronizedArray::is_empty() const {
	return _array.is_empty();
}

Variant SynchronizedArray::get_element(int index) const {
	if (index >= 0 && index < _array.size()) {
		return _array[index];
	}
	return Variant();
}

void SynchronizedArray::append(Variant value) {
	GodotProfileFunction();
	_array.append(value);
	if (_composite_node.is_valid()) {
		if (CompositeReplicationSystem *rep = CompositeReplicationSystem::get_singleton()) {
			Ref<StreamPeerBuffer> payload;
			payload.instantiate();
			payload->put_var(value);
			rep->send_sync_array_op(_composite_node.get_nocheck(), _array_id, CompositeReplicationSystem::SYNC_ARRAY_APPEND, -1, payload->get_data_array());
		}
		return;
	}
	if (_communication_line.is_valid()) {
		Array params;
		params.append(value);
		_communication_line->call_function_on_peers(APPEND_FUNCTION, params);
	}
}

void SynchronizedArray::insert(int at_index, Variant value) {
	GodotProfileFunction();
	if (at_index < 0) {
		at_index = 0;
	}
	if (at_index >= _array.size()) {
		append(value);
		return;
	}
	_array.insert(at_index, value);
	if (_composite_node.is_valid()) {
		if (CompositeReplicationSystem *rep = CompositeReplicationSystem::get_singleton()) {
			Ref<StreamPeerBuffer> payload;
			payload.instantiate();
			payload->put_u16(static_cast<uint16_t>(at_index));
			payload->put_var(value);
			rep->send_sync_array_op(_composite_node.get_nocheck(), _array_id, CompositeReplicationSystem::SYNC_ARRAY_INSERT, -1, payload->get_data_array());
		}
		return;
	}
	if (_communication_line.is_valid()) {
		Array params;
		params.append(at_index);
		params.append(value);
		_communication_line->call_function_on_peers(INSERT_FUNCTION, params);
	}
}

void SynchronizedArray::erase(Variant value) {
	GodotProfileFunction();
	int index = _array.find(value);
	if (index != -1) {
		remove_at(index);
	}
}

void SynchronizedArray::remove_at(int at_index) {
	GodotProfileFunction();
	if (at_index < 0 || at_index >= _array.size()) {
		print_error("SynchronizedArray.remove_at called with an index out of bounds.");
		return;
	}
	_array.remove_at(at_index);
	if (_composite_node.is_valid()) {
		if (CompositeReplicationSystem *rep = CompositeReplicationSystem::get_singleton()) {
			Ref<StreamPeerBuffer> payload;
			payload.instantiate();
			payload->put_u16(static_cast<uint16_t>(at_index));
			rep->send_sync_array_op(_composite_node.get_nocheck(), _array_id, CompositeReplicationSystem::SYNC_ARRAY_REMOVE_AT, -1, payload->get_data_array());
		}
		return;
	}
	if (_communication_line.is_valid()) {
		Array params;
		params.append(at_index);
		_communication_line->call_function_on_peers(REMOVE_AT_FUNCTION, params);
	}
}

void SynchronizedArray::clear() {
	GodotProfileFunction();
	_array.clear();
	if (_composite_node.is_valid()) {
		if (CompositeReplicationSystem *rep = CompositeReplicationSystem::get_singleton()) {
			rep->send_sync_array_op(_composite_node.get_nocheck(), _array_id, CompositeReplicationSystem::SYNC_ARRAY_CLEAR, -1, PackedByteArray());
		}
		return;
	}
	if (_communication_line.is_valid()) {
		_communication_line->call_function_on_peers(CLEAR_FUNCTION, Array());
	}
}

void SynchronizedArray::change_at(int at_index, Variant new_value) {
	GodotProfileFunction();
	if (at_index < 0 || at_index >= _array.size()) {
		print_error("SynchronizedArray.change_at called with an index out of bounds.");
		return;
	}
	_array[at_index] = new_value;
	if (_composite_node.is_valid()) {
		if (CompositeReplicationSystem *rep = CompositeReplicationSystem::get_singleton()) {
			Ref<StreamPeerBuffer> payload;
			payload.instantiate();
			payload->put_u16(static_cast<uint16_t>(at_index));
			payload->put_var(new_value);
			rep->send_sync_array_op(_composite_node.get_nocheck(), _array_id, CompositeReplicationSystem::SYNC_ARRAY_CHANGE_AT, -1, payload->get_data_array());
		}
		return;
	}
	if (_communication_line.is_valid()) {
		Array params;
		params.append(at_index);
		params.append(new_value);
		_communication_line->call_function_on_peers(CHANGE_AT_FUNCTION, params);
	}
}

bool SynchronizedArray::_iter_init(Variant arg) {
	iter_current_index = 0;
	return !_array.is_empty();
}

bool SynchronizedArray::_iter_next(Variant arg) {
	iter_current_index++;
	return iter_current_index < _array.size();
}

Variant SynchronizedArray::_iter_get(Variant arg) {
	return _array[iter_current_index];
}
