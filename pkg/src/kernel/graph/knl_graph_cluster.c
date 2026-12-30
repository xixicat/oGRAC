/* -------------------------------------------------------------------------
 *  This file is part of the oGRAC project.
 * Copyright (c) 2024 Huawei Technologies Co.,Ltd.
 *
 * oGRAC is licensed under Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *
 *          http://license.coscl.org.cn/MulanPSL2
 *
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
 * EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
 * MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 * -------------------------------------------------------------------------
 *
 * knl_graph_cluster.c
 *
 *
 * IDENTIFICATION
 * src/kernel/graph/knl_graph_cluster.c
 *
 * -------------------------------------------------------------------------
 */
#include "knl_graph_cluster.h"

int graph_place_id(uint16 virtual_partition_id, uint32 virtual_count, uint32 placement_count, uint16 *placement_id)
{
    uint32 vps_per_placement;

    if (placement_id == NULL || virtual_count == 0 || placement_count == 0 ||
        (virtual_count & (virtual_count - 1u)) != 0 || (placement_count & (placement_count - 1u)) != 0 ||
        virtual_count % placement_count != 0 || virtual_partition_id >= virtual_count) {
        return -1;
    }
    vps_per_placement = virtual_count / placement_count;
    *placement_id = (uint16)(virtual_partition_id / vps_per_placement);
    return 0;
}

int graph_route_local(uint32 preferred_instance, uint32 self_instance)
{
    return preferred_instance == self_instance ? 1 : 0;
}

int graph_prefetch_choice(uint32 remote_pages, uint32 frontier_count, uint8 *choice)
{
    if (choice == NULL) {
        return -1;
    }
    if (frontier_count > GRAPH_PREFETCH_FRONTIER_MAX || remote_pages > GRAPH_PREFETCH_PAGE_MAX) {
        *choice = GRAPH_PREFETCH_SHIP;
        return 0;
    }
    *choice = GRAPH_PREFETCH_PULL;
    return 0;
}

int graph_extent_cache_hit(const graph_extent_cache_entry_t *entry, uint32 graph_id, uint16 vpart, uint8 kind,
    uint32 logical_extent_no, uint32 mapping_version, uint16 allocation_generation)
{
    if (entry == NULL || !entry->valid) {
        return 0;
    }
    return entry->graph_id == graph_id && entry->virtual_partition_id == vpart && entry->segment_kind == kind &&
        entry->logical_extent_no == logical_extent_no && entry->mapping_version == mapping_version &&
        entry->allocation_generation == allocation_generation;
}

int graph_write_allowed(uint32 writer_instance, uint32 self_instance)
{
    return writer_instance == self_instance ? 1 : 0;
}

int graph_writer_of(uint32 preferred_instance, uint32 *writer_instance)
{
    if (writer_instance == NULL) {
        return -1;
    }
    *writer_instance = preferred_instance;
    return 0;
}
