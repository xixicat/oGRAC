#ifndef __KNL_GRAPH_SHARD_H__
#define __KNL_GRAPH_SHARD_H__

#include "cm_defs.h"

#ifdef __cplusplus
extern "C" {
#endif

#define GRAPH_SHARD_POLICY_HASH 0u
#define GRAPH_SHARD_POLICY_RANGE_VID 1u
#define GRAPH_SHARD_POLICY_RANGE_TIME 2u
#define GRAPH_SHARD_POLICY_SUBTYPE 3u
#define GRAPH_SHARD_POLICY_TYPE_HASH 4u

uint32 graph_shard_hash(uint64 neighbor_vid);
int graph_shard_bounds(uint16 shard_count, uint16 shard_id, uint32 *lower, uint32 *upper);
int graph_shard_of(uint64 neighbor_vid, uint16 shard_count, uint16 *shard_id);
uint16 graph_shard_count_for(uint64 degree, uint16 min_shards, uint16 max_shards, uint32 target_edges);

#ifdef __cplusplus
}
#endif

#endif
