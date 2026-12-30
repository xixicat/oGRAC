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
 * knl_graph_id.h
 *
 *
 * IDENTIFICATION
 * src/kernel/graph/knl_graph_id.h
 *
 * -------------------------------------------------------------------------
 */
#ifndef __KNL_GRAPH_ID_H__
#define __KNL_GRAPH_ID_H__

#include "cm_defs.h"

#ifdef __cplusplus
extern "C" {
#endif

#define GRAPH_EID_LAYOUT_VP16_PAGE24_SLOT8_GEN16 1u
#define GRAPH_VIRTUAL_PARTITION_COUNT_MAX 65536u
#define GRAPH_EID_LOGICAL_PAGE_MAX 0x00FFFFFFu

typedef uint64 graph_vid_t;
typedef uint64 graph_eid_t;

typedef struct st_graph_id_layout {
    uint32 virtual_partition_count;
    uint8 eid_layout;
} graph_id_layout_t;

typedef struct st_graph_vid_fields {
    uint16 virtual_partition_id;
    uint32 local_sequence;
    uint16 generation;
} graph_vid_fields_t;

typedef struct st_graph_eid_fields {
    uint16 virtual_partition_id;
    uint32 logical_page_no;
    uint8 slot_id;
    uint16 generation;
} graph_eid_fields_t;

status_t graph_id_layout_check(const graph_id_layout_t *id_layout);
status_t graph_make_vid(uint16 virtual_partition_id, uint32 local_sequence, uint16 generation, graph_vid_t *vid);
status_t graph_decode_vid(graph_vid_t vid, graph_vid_fields_t *fields);
status_t graph_make_eid(const graph_id_layout_t *id_layout, uint16 virtual_partition_id, uint32 logical_page_no,
    uint8 slot_id, uint16 generation, graph_eid_t *eid);
status_t graph_decode_eid(const graph_id_layout_t *id_layout, graph_eid_t eid, graph_eid_fields_t *fields);
status_t graph_vertex_sequence_make(uint32 logical_page_no, uint16 slots_per_page, uint16 slot_id,
    uint32 *local_sequence);
status_t graph_vertex_sequence_split(uint32 local_sequence, uint16 slots_per_page, uint32 *logical_page_no,
    uint16 *slot_id);

#ifdef __cplusplus
}
#endif

#endif
