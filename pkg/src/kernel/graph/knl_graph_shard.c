#include "knl_graph_shard.h"

uint32 graph_shard_hash(uint64 neighbor_vid)
{
    uint64 x = neighbor_vid;

    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    x *= 0xc4ceb9fe1a85ec53ULL;
    x ^= x >> 33;
    return (uint32)x;
}

int graph_shard_bounds(uint16 shard_count, uint16 shard_id, uint32 *lower, uint32 *upper)
{
    uint64 span;

    if (lower == NULL || upper == NULL || shard_count < 2 || shard_id >= shard_count) {
        return -1;
    }
    span = 0x100000000ULL;
    *lower = (uint32)(((uint64)shard_id * span) / shard_count);
    if (shard_id + 1u == shard_count) {
        *upper = 0xFFFFFFFFu;
    } else {
        *upper = (uint32)((((uint64)shard_id + 1u) * span) / shard_count) - 1u;
    }
    return 0;
}

int graph_shard_of(uint64 neighbor_vid, uint16 shard_count, uint16 *shard_id)
{
    uint32 hash;
    uint16 i;

    if (shard_id == NULL || shard_count < 2) {
        return -1;
    }
    hash = graph_shard_hash(neighbor_vid);
    for (i = 0; i < shard_count; i++) {
        uint32 lower = 0;
        uint32 upper = 0;
        if (graph_shard_bounds(shard_count, i, &lower, &upper) != 0) {
            return -1;
        }
        if (hash >= lower && hash <= upper) {
            *shard_id = i;
            return 0;
        }
    }
    return -1;
}

uint16 graph_shard_count_for(uint64 degree, uint16 min_shards, uint16 max_shards, uint32 target_edges)
{
    uint64 want;

    if (min_shards < 2) {
        min_shards = 2;
    }
    if (max_shards < min_shards) {
        max_shards = min_shards;
    }
    if (target_edges == 0) {
        target_edges = 1;
    }
    want = (degree + target_edges - 1u) / target_edges;
    if (want < min_shards) {
        want = min_shards;
    }
    if (want > max_shards) {
        want = max_shards;
    }
    return (uint16)want;
}
