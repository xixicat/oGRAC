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
 * knl_graph_layout.h
 *
 *
 * IDENTIFICATION
 * src/kernel/graph/knl_graph_layout.h
 *
 * -------------------------------------------------------------------------
 */
#ifndef __KNL_GRAPH_LAYOUT_H__
#define __KNL_GRAPH_LAYOUT_H__

#include "knl_graph_persistent.h"

#ifdef __cplusplus
extern "C" {
#endif

#define GRAPH_PAGE_TYPE_SEG_HEAD 22u
#define GRAPH_PAGE_TYPE_EXTENT_MAP 23u
#define GRAPH_PAGE_TYPE_VERTEX 24u
#define GRAPH_PAGE_TYPE_EDGE 25u
#define GRAPH_PAGE_TYPE_ADJ_DIR 26u
#define GRAPH_PAGE_TYPE_ADJ_DATA 27u
#define GRAPH_PAGE_TYPE_FREE_DIR 28u

#define GRAPH_PAGE_SIZE_8K 8192u
#define GRAPH_PAGE_SIZE_16K 16384u
#define GRAPH_PAGE_SIZE_32K 32768u

typedef struct st_graph_fixed_page_layout {
    uint16 slots_per_page;
    uint16 itl_offset;
    uint16 bitmap_offset;
    uint16 bitmap_bytes;
    uint16 slot_area_offset;
    uint8 itl_capacity;
    uint16 slot_size;
} graph_fixed_page_layout_t;

typedef struct st_graph_identity_fields {
    uint8 segment_kind;
    uint32 graph_id;
    uint32 segment_id;
    uint32 logical_page_no;
    uint32 mapping_epoch;
    uint16 virtual_partition_id;
    uint16 page_generation;
} graph_identity_fields_t;

status_t graph_layout_vertex_page(uint32 page_size, uint16 slot_size, uint8 itl_capacity,
    graph_fixed_page_layout_t *layout);
status_t graph_layout_edge_page(uint32 page_size, uint16 slot_size, uint8 itl_capacity,
    graph_fixed_page_layout_t *layout);
status_t graph_bitmap_mark_tail(uint8 *bitmap, uint16 bitmap_bytes, uint16 slots_per_page);
status_t graph_page_identity_init(graph_page_identity_t *identity, const graph_identity_fields_t *fields);
status_t graph_page_identity_verify(const graph_page_identity_t *identity, const graph_page_identity_t *expect);
status_t graph_page_header_bytes(uint8 page_type, uint8 format_version, uint8 *header_bytes);
status_t graph_page_format_check(uint8 page_type, uint8 format_version, uint8 header_bytes);

#ifdef __cplusplus
}
#endif

#endif
