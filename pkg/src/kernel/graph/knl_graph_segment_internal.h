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
 * knl_graph_segment_internal.h
 *
 *
 * IDENTIFICATION
 * src/kernel/graph/knl_graph_segment_internal.h
 *
 * -------------------------------------------------------------------------
 */
#ifndef __KNL_GRAPH_SEGMENT_INTERNAL_H__
#define __KNL_GRAPH_SEGMENT_INTERNAL_H__

#include "knl_graph_ddl.h"
#include "knl_graph_extent.h"
#include "knl_session.h"
#include "knl_space_base.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct st_graph_disk_seg {
    knl_session_t *session;
    space_t *space;
    uint32 graph_id;
    uint32 segment_id;
    uint16 virtual_partition_id;
    uint8 kind;
    uint32 logical_extent;
    page_id_t data_first;
    uint16 data_count;
    page_id_t entry;
    uint8 root_level;
    uint16 logical_extent_pages;
} graph_disk_seg_t;

uint16 graph_extent_page_count(const graph_disk_seg_t *seg);
void graph_maybe_crash(knl_session_t *session, const char *point);
status_t graph_format_logged(knl_session_t *session, space_t *space, page_id_t page_id, page_type_t type,
    const void *body, uint32 body_size);
status_t graph_read_bytes(knl_session_t *session, page_id_t page_id, page_type_t expect, void *body, uint32 body_size);
status_t graph_open_segment(knl_session_t *session, graph_ddl_def_t *def, graph_disk_seg_t *seg, bool32 create);
status_t graph_resolve_page(graph_disk_seg_t *seg, uint32 logical_page, page_id_t *physical, uint8 *level);
status_t graph_bind_extent(graph_disk_seg_t *seg);
status_t graph_segment_set_hwm(graph_disk_seg_t *seg, uint32 hwm, uint16 slot_size, uint16 slots_per_page,
    uint16 itl_capacity);

#ifdef __cplusplus
}
#endif

#endif
