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
 * knl_graph_route.h
 *
 *
 * IDENTIFICATION
 * src/kernel/graph/knl_graph_route.h
 *
 * -------------------------------------------------------------------------
 */
#ifndef __KNL_GRAPH_ROUTE_H__
#define __KNL_GRAPH_ROUTE_H__

#include "knl_graph_cluster.h"
#include "knl_graph_id.h"
#include "knl_page.h"
#include "knl_session.h"
#include "mes_func.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct st_graph_placement_ref {
    uint32 preferred_instance;
    uint32 route_epoch;
    uint32 state;
    uint32 vp_start;
    uint32 vp_end;
} graph_placement_ref_t;

status_t graph_dc_find_placement(knl_handle_t session, uint32 graph_id, uint16 virtual_partition_id, bool32 *found,
    graph_placement_ref_t *ref);
status_t graph_require_writer(knl_handle_t session, uint32 graph_id);
status_t graph_require_writer_name(knl_handle_t session, const char *graph_name);
status_t graph_require_readable(knl_handle_t session, uint32 graph_id, uint16 vpart);
void graph_dc_invalidate_catalog(knl_handle_t session);

status_t graph_map_guard_enter_s(knl_session_t *session, uint32 graph_id, uint16 vpart, uint8 kind, uint32 extent_no);
status_t graph_map_guard_enter_x(knl_session_t *session, uint32 graph_id, uint16 vpart, uint8 kind, uint32 extent_no);
void graph_map_guard_leave_s(knl_session_t *session, uint32 graph_id, uint16 vpart, uint8 kind, uint32 extent_no);
void graph_map_guard_leave_x(knl_session_t *session, uint32 graph_id, uint16 vpart, uint8 kind, uint32 extent_no);

int graph_extent_cache_lookup(uint32 graph_id, uint16 vpart, uint8 kind, uint32 extent_no,
    graph_extent_cache_entry_t *out);
void graph_extent_cache_store(const graph_extent_cache_entry_t *entry);
void graph_extent_cache_invalidate(uint32 graph_id, uint16 vpart, uint8 kind, uint32 extent_no);
void graph_extent_cache_invalidate_segment(uint32 graph_id, uint16 vpart, uint8 kind);
void graph_extent_cache_broadcast(knl_session_t *session, uint32 graph_id, uint16 vpart, uint8 kind);

status_t graph_make_cr_image(knl_session_t *session, page_id_t physical, uint64 query_scn, uint8 *image);
status_t graph_read_cr_image(knl_session_t *session, page_id_t physical, uint64 query_scn, uint8 *image,
    page_type_t expect);

void graph_process_extent_inval(void *sess, mes_message_t *msg);
void graph_process_frontier(void *sess, mes_message_t *msg);
status_t graph_ship_frontier(knl_session_t *session, uint8 dst_inst, const char *graph_name, uint64 query_scn,
    uint8 direction, uint32 edge_type, uint16 schema_layout_id, const graph_vid_t *vids, uint32 vid_count,
    void *hits, uint32 cap, uint32 *count);

#ifdef __cplusplus
}
#endif

#endif
