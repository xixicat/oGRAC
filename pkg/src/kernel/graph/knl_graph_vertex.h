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
 * knl_graph_vertex.h
 *
 *
 * IDENTIFICATION
 * src/kernel/graph/knl_graph_vertex.h
 *
 * -------------------------------------------------------------------------
 */
#ifndef __KNL_GRAPH_VERTEX_H__
#define __KNL_GRAPH_VERTEX_H__

#include "knl_graph_ddl.h"
#include "knl_graph_id.h"

#ifdef __cplusplus
extern "C" {
#endif

#define GRAPH_VERTEX_OP_CREATE 1u
#define GRAPH_VERTEX_OP_MATCH 2u
#define GRAPH_VERTEX_OP_BIND 3u
#define GRAPH_VERTEX_OP_LOAD 4u
#define GRAPH_VERTEX_OP_CHECK 5u
#define GRAPH_VERTEX_OP_CREATE_EDGE 6u
#define GRAPH_VERTEX_OP_MATCH_EDGE 7u
#define GRAPH_VERTEX_OP_QUERY 8u
#define GRAPH_VERTEX_OP_SET_EDGE 9u
#define GRAPH_VERTEX_OP_DELETE 10u
#define GRAPH_VERTEX_OP_DETACH 11u
#define GRAPH_VERTEX_OP_SET_LABEL 12u
#define GRAPH_VERTEX_OP_REMOVE_LABEL 13u
#define GRAPH_VERTEX_OP_SET_PROP 14u
#define GRAPH_INDEX_KIND_IDMAP 1u
#define GRAPH_INDEX_KIND_LABEL 2u

typedef struct st_graph_vertex_view {
    int visible;
    uint16 slot_id;
    uint16 free_hint;
    uint16 used_slots;
    uint16 slots_per_page;
    uint32 logical_page;
    uint32 label_set_id;
    uint16 generation;
    uint16 partition;
    uint16 prop_file;
    uint32 prop_page;
    uint16 prop_slot;
    uint8 has_prop;
    char prop[GRAPH_NAME_LEN];
} graph_vertex_view_t;

status_t graph_create_vertex(knl_handle_t session, graph_ddl_def_t *def, graph_vid_t *vid);
status_t graph_idmap_lookup(knl_handle_t session, const char *graph_name, uint32 namespace_id, const char *external_id,
    const char *schema, graph_vid_t *vid, bool32 *found, uint64 query_scn);
status_t graph_get_vertex(knl_handle_t session, const char *graph_name, graph_vid_t vid, uint64 query_scn,
    const char *return_prop, graph_vertex_view_t *view);
status_t graph_vertex_prepare_itl(knl_handle_t session, page_id_t physical, uint8 *itl_id);
status_t graph_vertex_locate(knl_handle_t session, graph_ddl_def_t *def, graph_vid_t *vid, graph_vertex_view_t *view);
status_t knl_graph_vertex_exec(knl_handle_t session, graph_ddl_def_t *def);
status_t graph_bind_get(uint32 sid, const char *name, char *value, uint32 cap);
void graph_bind_clear(uint32 sid);
status_t graph_query_vertex_prop(knl_handle_t session, const char *schema, uint32 property_table_id, rowid_t rowid,
    const char *prop_name, uint64 query_scn, char *out, uint32 cap, bool32 *is_null);
status_t graph_query_label_scan(knl_handle_t session, const char *schema, uint32 graph_id, uint32 label_id,
    uint64 query_scn, graph_vid_t *vids, uint32 cap, uint32 *count);
status_t graph_delete_vertex(knl_handle_t session, graph_ddl_def_t *def, int detach);
status_t graph_update_vertex_label(knl_handle_t session, graph_ddl_def_t *def, int remove);
status_t graph_update_vertex_prop(knl_handle_t session, graph_ddl_def_t *def);
int graph_label_set_has(knl_handle_t session, uint32 graph_id, uint32 label_set_id, uint32 label_id);

#ifdef __cplusplus
}
#endif

#endif
