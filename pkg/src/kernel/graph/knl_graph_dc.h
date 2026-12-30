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
 * knl_graph_dc.h
 *
 *
 * IDENTIFICATION
 * src/kernel/graph/knl_graph_dc.h
 *
 * -------------------------------------------------------------------------
 */
#ifndef __KNL_GRAPH_DC_H__
#define __KNL_GRAPH_DC_H__

#include "cm_defs.h"
#include "knl_defs.h"
#include "knl_graph_inline.h"

#ifdef __cplusplus
extern "C" {
#endif

#define GRAPH_STATUS_ONLINE 1u
#define GRAPH_STATUS_MIGRATING 2u
#define GRAPH_STATUS_DROPPED 3u
#define GRAPH_OBJ_ACTIVE 1u
#define GRAPH_OBJ_HIDDEN 2u
#define GRAPH_OBJ_DROPPED 3u
#define GRAPH_LABEL_ROLE_TYPE 1u
#define GRAPH_LABEL_ROLE_LABEL 2u
#define GRAPH_OWNER_VERTEX 1u
#define GRAPH_OWNER_EDGE 2u
#define GRAPH_CONSISTENCY_STATEMENT 1u
#define GRAPH_CONSISTENCY_TRANSACTION 2u
#define GRAPH_CONSISTENCY_EVENTUAL 3u
#define GRAPH_EID_LAYOUT_V1 1u
#define GRAPH_EDGE_SLOT_AUTO 40u
#define GRAPH_EDGE_TYPE_CAP 16u

typedef struct st_graph_ref {
    uint32 graph_id;
    uint32 slot_size;
    uint32 status;
    uint32 virtual_partitions;
    uint32 placement_partitions;
} graph_ref_t;

typedef struct st_graph_vertex_type_ref {
    uint32 vertex_type_id;
    uint32 namespace_id;
    uint32 label_id;
    uint32 schema_layout_id;
    uint32 property_table_id;
    uint32 status;
} graph_vertex_type_ref_t;

typedef struct st_graph_edge_type_ref {
    uint32 edge_type_id;
    uint32 src_vertex_type_id;
    uint32 dst_vertex_type_id;
    uint32 schema_layout_id;
    uint32 property_table_id;
    uint32 status;
    uint32 promote_at_degree;
    uint32 shard_policy;
    uint32 min_shards;
    uint32 max_shards;
    uint32 target_edges_per_shard;
    char name[128];
} graph_edge_type_ref_t;

typedef struct st_graph_label_ref {
    uint32 label_id;
    uint32 vertex_type_id;
    uint32 role;
    uint32 common_ordinal;
    uint32 status;
} graph_label_ref_t;

status_t graph_dc_open(knl_handle_t session);
void graph_dc_close(knl_handle_t session);
status_t graph_dc_reload_table(knl_handle_t session, uint32 table_id);
status_t graph_dc_find_graph(knl_handle_t session, const char *name, bool32 include_dropped, bool32 *found,
    graph_ref_t *ref);
status_t graph_dc_find_vertex_type(knl_handle_t session, uint32 graph_id, const char *name, bool32 include_dropped,
    bool32 *found, graph_vertex_type_ref_t *ref);
status_t graph_dc_find_vertex_type_id(knl_handle_t session, uint32 graph_id, uint32 vertex_type_id,
    bool32 *found, graph_vertex_type_ref_t *ref);
status_t graph_dc_vertex_type_name(knl_handle_t session, uint32 graph_id, uint32 vertex_type_id, char *name,
    uint32 cap);
status_t graph_dc_find_edge_types(knl_handle_t session, uint32 graph_id, const char *name, bool32 include_dropped,
    graph_edge_type_ref_t *refs, uint32 capacity, uint32 *count);
status_t graph_dc_find_label(knl_handle_t session, uint32 graph_id, const char *name, bool32 include_dropped,
    bool32 *found, graph_label_ref_t *ref);
status_t graph_dc_type_of_label_set(knl_handle_t session, uint32 graph_id, uint32 label_set_id, bool32 *found,
    uint32 *vertex_type_id);
typedef struct st_graph_layout_ref {
    uint32 slot_size;
    uint32 status;
    uint32 edge_inline_bytes;
    uint32 out_inline_bytes;
    uint32 in_inline_bytes;
    uint32 out_sort_ordinal;
    uint32 in_sort_ordinal;
    uint32 out_sort_desc;
    uint32 in_sort_desc;
    uint32 hash_algo_version;
} graph_layout_ref_t;

status_t graph_dc_get_layout(knl_handle_t session, uint32 graph_id, uint32 layout_id, bool32 *found,
    uint32 *slot_size, uint32 *status);
status_t graph_dc_get_layout_ref(knl_handle_t session, uint32 graph_id, uint32 layout_id, bool32 *found,
    graph_layout_ref_t *ref);
status_t graph_dc_load_inline_proj(knl_handle_t session, uint32 graph_id, uint32 layout_id, uint8 direction,
    graph_inline_proj_t *out, uint32 cap, uint32 *count);
status_t graph_dc_next_id(knl_handle_t session, uint32 table_id, uint32 id_column, bool32 filter_graph,
    uint32 graph_id, uint32 *next_id);
status_t graph_dc_count_common(knl_handle_t session, uint32 graph_id, uint32 *used_count);
status_t graph_dc_set_status(knl_handle_t session, uint32 table_id, uint32 graph_id, int32 id_column,
    uint32 object_id, uint32 status_column, uint32 status);
status_t graph_dc_graph_has_child(knl_handle_t session, uint32 table_id, uint32 graph_id, bool32 ignore_dropped,
    uint32 status_column, bool32 *found);
status_t graph_dc_count_live_labels(knl_handle_t session, uint32 graph_id, uint32 vertex_type_id, uint32 *count);
status_t graph_dc_count_properties(knl_handle_t session, uint32 graph_id, uint32 owner_kind, uint32 owner_type_id,
    uint32 *count);
status_t graph_dc_edge_uses_vertex(knl_handle_t session, uint32 graph_id, uint32 vertex_type_id, bool32 *found);
status_t graph_reject_property_table_dml(knl_handle_t session, knl_dictionary_t *dc);

#ifdef __cplusplus
}
#endif

#endif
