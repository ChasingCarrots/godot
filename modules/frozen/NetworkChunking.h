#ifndef NETWORKCHUNKING_H
#define NETWORKCHUNKING_H

#include "core/io/stream_peer.h"
#include "core/object/ref_counted.h"
#include "core/templates/hash_map.h"
#include "core/templates/local_vector.h"
#include "scene/main/multiplayer_peer.h"

#include <cstdint>
#include <unordered_map>

constexpr int SLICE_SIZE = 1024;
constexpr int MAX_SLICES_PER_CHUNK = 1024;
constexpr int MAX_CHUNK_SIZE = SLICE_SIZE * MAX_SLICES_PER_CHUNK;
constexpr uint64_t CHUNK_LIFE_TIME_MS = 20000;
constexpr int CHUNK_PACING_THRESHOLD_SLICES = 16;
constexpr int CHUNK_SLICES_PER_TICK = 24;

struct ChunkData {
    LocalVector<uint8_t> received;
    LocalVector<uint8_t> data;
    int total_size = 0;
    int num_slices = 0;
    uint64_t last_slice_time = 0;
};

class CommunicationLineSystem;

class ChunkSender : public RefCounted
{
    struct PendingPeerSlices {
        LocalVector<PackedByteArray> slices;
        uint32_t head = 0;
    };

    uint16_t _chunkId = 0;
    Ref<StreamPeerBuffer> _send_buffer;
    CommunicationLineSystem* _communication_line_system = nullptr;
    HashMap<int, PendingPeerSlices> _queued_slices_by_peer;

public:
    void initialize(CommunicationLineSystem* cls);
    void send_as_chunk(const int to, const PackedByteArray &packet);
    void process();
    void forget_peer(int peer_id);
    void clear();
};

class ChunkReceiver : public RefCounted
{
    std::unordered_map<uint64_t, ChunkData> _chunks;
    CommunicationLineSystem* _communication_line_system = nullptr;

public:
    void initialize(CommunicationLineSystem* cls);
    void receive_chunk_data(const int from, Ref<StreamPeerBuffer> buffer);

    void process();
    void forget_peer(int peer_id);
    void clear();
};

#endif //NETWORKCHUNKING_H
