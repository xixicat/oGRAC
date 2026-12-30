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
 * knl_graph_cluster.h
 *
 *
 * IDENTIFICATION
 * src/kernel/graph/knl_graph_cluster.h
 *
 * -------------------------------------------------------------------------
 */
#ifndef __KNL_GRAPH_CLUSTER_H__
#define __KNL_GRAPH_CLUSTER_H__

#include "cm_defs.h"

#ifdef __cplusplus
extern "C" {
#endif

#define GRAPH_PREFETCH_PULL 1u
#define GRAPH_PREFETCH_SHIP 2u
#define GRAPH_PREFETCH_PAGE_MAX 128u
#define GRAPH_PREFETCH_FRONTIER_MAX 128u

typedef struct st_graph_extent_cache_entry {
    uint32 graph_id;
    uint16 virtual_partition_id;
    uint8 segment_kind;
    uint8 valid;
    uint32 logical_extent_no;
    uint32 mapping_version;
    uint16 allocation_generation;
    uint16 page_count;
    uint16 file;
    uint32 page;
    uint32 extent_epoch;
} graph_extent_cache_entry_t;

int graph_place_id(uint16 virtual_partition_id, uint32 virtual_count, uint32 placement_count, uint16 *placement_id);
int graph_route_local(uint32 preferred_instance, uint32 self_instance);
int graph_prefetch_choice(uint32 remote_pages, uint32 frontier_count, uint8 *choice);
int graph_extent_cache_hit(const graph_extent_cache_entry_t *entry, uint32 graph_id, uint16 vpart, uint8 kind,
    uint32 logical_extent_no, uint32 mapping_version, uint16 allocation_generation);
int graph_write_allowed(uint32 writer_instance, uint32 self_instance);
int graph_writer_of(uint32 preferred_instance, uint32 *writer_instance);

#ifdef __cplusplus
}
#endif

#endif
