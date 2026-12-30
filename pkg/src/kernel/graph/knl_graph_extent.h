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
 * knl_graph_extent.h
 *
 *
 * IDENTIFICATION
 * src/kernel/graph/knl_graph_extent.h
 *
 * -------------------------------------------------------------------------
 */
#ifndef __KNL_GRAPH_EXTENT_H__
#define __KNL_GRAPH_EXTENT_H__

#include "knl_graph_persistent.h"

#ifdef __cplusplus
extern "C" {
#endif

#define GRAPH_SEG_VERTEX 1u
#define GRAPH_SEG_EDGE 2u
#define GRAPH_SEG_ADJ_DIRECTORY 3u
#define GRAPH_SEG_ADJ_DATA 4u

#define GRAPH_EXTENT_FANOUT 256u
#define GRAPH_EXTENT_PRESENT 0x0001u
#define GRAPH_EXTENT_RETIRED 0x0002u
#define GRAPH_LOGICAL_EXTENT_PAGES 128u
#define GRAPH_EDGE_MAX_LOGICAL_PAGE 0x00FFFFFFu
#define GRAPH_EXTENT_LEVEL_MAX 6u
#define GRAPH_EXTENT_NODE_CAP 48u
#define GRAPH_EXTENT_REDO_CAP 64u

#define GRAPH_WAL_FORMAT 1u
#define GRAPH_WAL_PUBLISH 2u
#define GRAPH_WAL_COMMIT 3u

#define GRAPH_WRITE_FORMAT 1u
#define GRAPH_WRITE_PUBLISH 2u
#define GRAPH_WRITE_COMMIT 3u

typedef struct st_graph_extent_node {
    graph_extent_map_header_t header;
    graph_extent_map_entry_t entries[GRAPH_EXTENT_FANOUT];
    graph_mapping_page_ref_t children[GRAPH_EXTENT_FANOUT];
    uint16 self_id;
    uint16 page_generation;
    uint8 formatted;
} graph_extent_node_t;

typedef struct st_graph_wal_rec {
    uint8 kind;
    uint16 node_id;
    graph_extent_node_t node;
    graph_mapping_page_ref_t root;
} graph_wal_rec_t;

typedef struct st_graph_extent_image {
    uint8 segment_kind;
    graph_segment_head_t head;
    graph_mapping_page_ref_t published_root;
    graph_extent_node_t nodes[GRAPH_EXTENT_NODE_CAP];
    uint16 node_count;
    graph_wal_rec_t redo[GRAPH_EXTENT_REDO_CAP];
    uint16 redo_count;
} graph_extent_image_t;

typedef struct st_graph_segment_catalog {
    uint32 graph_id;
    uint32 virtual_partition_id;
    uint8 segment_kind;
    uint32 segment_id;
    uint32 tablespace_id;
    uint16 entry_file;
    uint32 entry_page;
    uint8 used;
} graph_segment_catalog_t;

typedef struct st_graph_mapping_guard {
    uint32 owner;
    uint8 busy;
    uint16 share_count;
} graph_mapping_guard_t;

status_t graph_extent_level_coverage(uint8 level, uint64 *coverage);
status_t graph_extent_root_level(uint32 logical_extent_no, uint8 *level);
status_t graph_logical_page_split(uint32 logical_page, uint16 extent_pages, uint32 *extent_no, uint32 *page_offset);
status_t graph_extent_entry_accept(const graph_extent_map_entry_t *entry, uint32 page_offset,
    uint16 logical_extent_pages, uint32 file_page_count, page_id_t *physical);

status_t graph_extent_image_init(graph_extent_image_t *image, uint32 graph_id, uint32 segment_id, uint8 segment_kind);
status_t graph_extent_write(graph_extent_image_t *image, uint32 logical_extent_no,
    const graph_extent_map_entry_t *entry, uint8 phase);
status_t graph_extent_recover(graph_extent_image_t *image);
status_t graph_page_resolve(const graph_extent_image_t *image, uint32 logical_page, uint32 file_page_count,
    graph_page_resolution_t *out);

status_t graph_segment_open(graph_segment_catalog_t *row, graph_segment_head_t *head, graph_page_identity_t *identity,
    uint32 graph_id, uint32 virtual_partition_id, uint8 segment_kind, uint32 tablespace_id, page_id_t entry);
status_t graph_segment_alloc_logical_page(graph_segment_head_t *head, uint8 segment_kind, uint32 *logical_page);

status_t graph_mapping_guard_enter(graph_mapping_guard_t *guard, uint32 owner);
status_t graph_mapping_guard_leave(graph_mapping_guard_t *guard, uint32 owner);
status_t graph_mapping_guard_enter_s(graph_mapping_guard_t *guard, uint32 owner);
status_t graph_mapping_guard_leave_s(graph_mapping_guard_t *guard, uint32 owner);

#ifdef __cplusplus
}
#endif

#endif
