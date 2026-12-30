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
 * knl_graph_id.c
 *
 *
 * IDENTIFICATION
 * src/kernel/graph/knl_graph_id.c
 *
 * -------------------------------------------------------------------------
 */
#include "knl_graph_id.h"

#define GRAPH_ID_GENERATION_BITS 16u
#define GRAPH_ID_VPART_SHIFT 48u
#define GRAPH_EID_PAGE_SHIFT 24u
#define GRAPH_EID_SLOT_SHIFT 16u
#define GRAPH_VID_SEQUENCE_SHIFT 16u

static bool32 graph_is_power_of_two(uint32 value)
{
    return (value != 0) && ((value & (value - 1u)) == 0);
}

static status_t graph_check_generation(uint16 generation)
{
    if (generation == 0) {
        return OG_ERROR;
    }
    return OG_SUCCESS;
}

static status_t graph_check_vpart(const graph_id_layout_t *id_layout, uint16 virtual_partition_id)
{
    if (graph_id_layout_check(id_layout) != OG_SUCCESS) {
        return OG_ERROR;
    }
    if ((uint32)virtual_partition_id >= id_layout->virtual_partition_count) {
        return OG_ERROR;
    }
    return OG_SUCCESS;
}

status_t graph_id_layout_check(const graph_id_layout_t *id_layout)
{
    if (id_layout == NULL) {
        return OG_ERROR;
    }
    if (id_layout->eid_layout != GRAPH_EID_LAYOUT_VP16_PAGE24_SLOT8_GEN16) {
        return OG_ERROR;
    }
    if (!graph_is_power_of_two(id_layout->virtual_partition_count) ||
        id_layout->virtual_partition_count > GRAPH_VIRTUAL_PARTITION_COUNT_MAX) {
        return OG_ERROR;
    }
    return OG_SUCCESS;
}

status_t graph_make_vid(uint16 virtual_partition_id, uint32 local_sequence, uint16 generation, graph_vid_t *vid)
{
    if (vid == NULL || graph_check_generation(generation) != OG_SUCCESS) {
        return OG_ERROR;
    }
    *vid = ((graph_vid_t)virtual_partition_id << GRAPH_ID_VPART_SHIFT) |
        ((graph_vid_t)local_sequence << GRAPH_VID_SEQUENCE_SHIFT) | (graph_vid_t)generation;
    return OG_SUCCESS;
}

status_t graph_decode_vid(graph_vid_t vid, graph_vid_fields_t *fields)
{
    uint16 generation;

    if (fields == NULL) {
        return OG_ERROR;
    }
    generation = (uint16)vid;
    if (graph_check_generation(generation) != OG_SUCCESS) {
        return OG_ERROR;
    }
    fields->generation = generation;
    fields->local_sequence = (uint32)(vid >> GRAPH_VID_SEQUENCE_SHIFT);
    fields->virtual_partition_id = (uint16)(vid >> GRAPH_ID_VPART_SHIFT);
    return OG_SUCCESS;
}

status_t graph_make_eid(const graph_id_layout_t *id_layout, uint16 virtual_partition_id, uint32 logical_page_no,
    uint8 slot_id, uint16 generation, graph_eid_t *eid)
{
    if (eid == NULL || graph_check_vpart(id_layout, virtual_partition_id) != OG_SUCCESS ||
        graph_check_generation(generation) != OG_SUCCESS || logical_page_no > GRAPH_EID_LOGICAL_PAGE_MAX) {
        return OG_ERROR;
    }
    *eid = ((graph_eid_t)virtual_partition_id << GRAPH_ID_VPART_SHIFT) |
        ((graph_eid_t)logical_page_no << GRAPH_EID_PAGE_SHIFT) | ((graph_eid_t)slot_id << GRAPH_EID_SLOT_SHIFT) |
        (graph_eid_t)generation;
    return OG_SUCCESS;
}

status_t graph_decode_eid(const graph_id_layout_t *id_layout, graph_eid_t eid, graph_eid_fields_t *fields)
{
    graph_eid_fields_t decoded;

    if (fields == NULL || graph_id_layout_check(id_layout) != OG_SUCCESS) {
        return OG_ERROR;
    }
    decoded.generation = (uint16)eid;
    decoded.slot_id = (uint8)(eid >> GRAPH_EID_SLOT_SHIFT);
    decoded.logical_page_no = (uint32)((eid >> GRAPH_EID_PAGE_SHIFT) & GRAPH_EID_LOGICAL_PAGE_MAX);
    decoded.virtual_partition_id = (uint16)(eid >> GRAPH_ID_VPART_SHIFT);
    if (graph_check_generation(decoded.generation) != OG_SUCCESS ||
        (uint32)decoded.virtual_partition_id >= id_layout->virtual_partition_count) {
        return OG_ERROR;
    }
    *fields = decoded;
    return OG_SUCCESS;
}

status_t graph_vertex_sequence_make(uint32 logical_page_no, uint16 slots_per_page, uint16 slot_id,
    uint32 *local_sequence)
{
    uint64 sequence;

    if (local_sequence == NULL || slots_per_page == 0 || slot_id >= slots_per_page) {
        return OG_ERROR;
    }
    sequence = (uint64)logical_page_no * (uint64)slots_per_page + (uint64)slot_id;
    if (sequence > (uint64)UINT32_MAX) {
        return OG_ERROR;
    }
    *local_sequence = (uint32)sequence;
    return OG_SUCCESS;
}

status_t graph_vertex_sequence_split(uint32 local_sequence, uint16 slots_per_page, uint32 *logical_page_no,
    uint16 *slot_id)
{
    if (logical_page_no == NULL || slot_id == NULL || slots_per_page == 0) {
        return OG_ERROR;
    }
    *logical_page_no = local_sequence / slots_per_page;
    *slot_id = (uint16)(local_sequence % slots_per_page);
    return OG_SUCCESS;
}
