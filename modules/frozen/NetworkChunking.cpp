#include "NetworkChunking.h"
#include "CommunicationLineSystem.h"
#include "CommunicationLine.h"
#include "core/error/error_macros.h"
#include "core/profiling/profiling.h"

//-------------------------------CHUNK SENDER------------------------------------

void ChunkSender::initialize(CommunicationLineSystem* cls) {
    _send_buffer.instantiate();
    _communication_line_system = cls;
}

// Slices go out through CommunicationLineSystem::put_chunk_slice_on_peer, which
// touches the peer, so this must run under CLS's _peer_mutex; the only caller is
// CLS::send_to_peer, which already holds it.
void ChunkSender::send_as_chunk(const int to, const PackedByteArray &packet) {
    GodotProfileFunction();
    ERR_FAIL_COND_MSG(_send_buffer.is_null(), "_send_buffer is null");
    ERR_FAIL_NULL_MSG(_communication_line_system, "_communication_line_system is null");
    ERR_FAIL_COND_MSG(packet.is_empty(), "Cannot chunk empty packet");
    ERR_FAIL_COND_MSG(packet.size() > MAX_CHUNK_SIZE, "Packet exceeds MAX_CHUNK_SIZE");

    const int num_slices = (packet.size() + SLICE_SIZE - 1) / SLICE_SIZE;
    ERR_FAIL_COND_MSG(num_slices > MAX_SLICES_PER_CHUNK, "Packet exceeds MAX_SLICES_PER_CHUNK");

    _chunkId++;
    const uint8_t *src = packet.ptr();

    PendingPeerSlices *existing_queue = _queued_slices_by_peer.getptr(to);
    const bool has_backlog = existing_queue != nullptr && existing_queue->head < existing_queue->slices.size();
    const bool pace = has_backlog || num_slices > CHUNK_PACING_THRESHOLD_SLICES;
    int immediate_limit = pace ? (has_backlog ? 0 : CHUNK_SLICES_PER_TICK) : num_slices;

    for (int i = 0; i < num_slices; i++) {
        _send_buffer->clear();

        const int offset = i * SLICE_SIZE;
        const int bytes_to_copy = MIN(SLICE_SIZE, packet.size() - offset);

        _send_buffer->put_u8(static_cast<uint8_t>(CommunicationLinePacketTypes::SendDataChunk));
        _send_buffer->put_16(_chunkId);
        _send_buffer->put_32(num_slices);
        _send_buffer->put_32(i);
        _send_buffer->put_32(bytes_to_copy);
        _send_buffer->put_data(src + offset, bytes_to_copy);

        PackedByteArray slice = _send_buffer->get_data_array();
        if (i < immediate_limit) {
            _communication_line_system->put_chunk_slice_on_peer(to, slice);
        } else {
            PendingPeerSlices &queue = _queued_slices_by_peer[to];
            queue.slices.push_back(std::move(slice));
        }
    }
}

void ChunkSender::process() {
    if (_queued_slices_by_peer.is_empty() || _communication_line_system == nullptr) {
        return;
    }
    GodotProfileFunction();

    LocalVector<int> completed_peers;
    for (KeyValue<int, PendingPeerSlices> &E : _queued_slices_by_peer) {
        const int peer_id = E.key;
        PendingPeerSlices &queue = E.value;
        int sent_this_tick = 0;
        while (queue.head < queue.slices.size() && sent_this_tick < CHUNK_SLICES_PER_TICK) {
            if (!_communication_line_system->put_paced_chunk_slice_on_peer(peer_id, queue.slices[queue.head])) {
                completed_peers.push_back(peer_id);
                break;
            }
            queue.head++;
            sent_this_tick++;
        }
        if (queue.head >= queue.slices.size()) {
            completed_peers.push_back(peer_id);
        }
    }

    for (int peer_id : completed_peers) {
        _queued_slices_by_peer.erase(peer_id);
    }
}

void ChunkSender::forget_peer(int peer_id) {
    _queued_slices_by_peer.erase(peer_id);
}

void ChunkSender::clear() {
    _queued_slices_by_peer.clear();
}

//-------------------------------CHUNK RECEIVER------------------------------------

void ChunkReceiver::initialize(CommunicationLineSystem* cls) {
    _communication_line_system = cls;
}

void ChunkReceiver::receive_chunk_data(const int from, Ref<StreamPeerBuffer> buffer) {
    ERR_FAIL_COND_MSG(buffer.is_null(), "Buffer is null");

    const uint16_t packet_chunkId = buffer->get_u16();
    const int num_slices = buffer->get_32();
    const int current_slice_id = buffer->get_32();
    const int slice_size = buffer->get_32();

    ERR_FAIL_COND_MSG(num_slices <= 0 || num_slices > MAX_SLICES_PER_CHUNK, "Invalid num_slices");
    ERR_FAIL_COND_MSG(current_slice_id < 0 || current_slice_id >= num_slices, "Invalid slice index");
    ERR_FAIL_COND_MSG(slice_size < 0 || slice_size > SLICE_SIZE, "Invalid slice size");
    ERR_FAIL_NULL_MSG(_communication_line_system, "Communication Line System was not correctly initialized in ChunkReceiver");

    const int offset = current_slice_id * SLICE_SIZE;
    ERR_FAIL_COND_MSG(offset + slice_size > MAX_CHUNK_SIZE, "Chunk write exceeds MaxChunkSize");

    uint64_t key = ((uint64_t)from << 32) | packet_chunkId;

    auto it = _chunks.find(key);
    if (it == _chunks.end()) {
        ChunkData chunk{};
        chunk.received.resize_initialized(num_slices);
        chunk.data.resize_initialized(num_slices * SLICE_SIZE);
        chunk.num_slices = num_slices;
        chunk.total_size = 0;
        chunk.last_slice_time = OS::get_singleton()->get_ticks_msec();
        it = _chunks.emplace(key, std::move(chunk)).first;
    }

    ChunkData &chunkData = it->second;

    if (chunkData.num_slices != num_slices) {
        _chunks.erase(key);
        ERR_FAIL_MSG("Chunk num_slices mismatch");
    }

    if (chunkData.received[current_slice_id]) {
        chunkData.last_slice_time = OS::get_singleton()->get_ticks_msec();
        return;
    }

    buffer->get_data(chunkData.data.ptr() + offset, slice_size);
    chunkData.received[current_slice_id] = true;
    chunkData.last_slice_time = OS::get_singleton()->get_ticks_msec();

    if (current_slice_id == num_slices - 1) {
        chunkData.total_size = offset + slice_size;
    }

    for (int i = 0; i < num_slices; i++) {
        if (!chunkData.received[i]) {
            return;
        }
    }

    if (chunkData.total_size <= 0) {
        _chunks.erase(key);
        ERR_FAIL_MSG("Completed chunk missing total_size");
    }

    _communication_line_system->process_packet(
        from, chunkData.data.ptr(), chunkData.total_size
    );

    _chunks.erase(key);
}

void ChunkReceiver::process() {
    if (_chunks.empty()){
        return;
    }
    GodotProfileFunction();

    const uint64_t now = OS::get_singleton()->get_ticks_msec();

    for (auto it = _chunks.begin(); it != _chunks.end(); ) {
        if (now - it->second.last_slice_time > CHUNK_LIFE_TIME_MS) {
            it = _chunks.erase(it);
        } else {
            ++it;
        }
    }
}

void ChunkReceiver::forget_peer(int peer_id) {
    const uint64_t peer_prefix = static_cast<uint64_t>(static_cast<uint32_t>(peer_id)) << 32;
    for (auto it = _chunks.begin(); it != _chunks.end(); ) {
        if ((it->first & 0xFFFFFFFF00000000ULL) == peer_prefix) {
            it = _chunks.erase(it);
        } else {
            ++it;
        }
    }
}

void ChunkReceiver::clear() {
    _chunks.clear();
}
