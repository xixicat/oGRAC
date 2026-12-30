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
 * knl_graph_ddl.h
 *
 *
 * IDENTIFICATION
 * src/kernel/graph/knl_graph_ddl.h
 *
 * -------------------------------------------------------------------------
 */
#ifndef __KNL_GRAPH_DDL_H__
#define __KNL_GRAPH_DDL_H__

#include "cm_defs.h"
#include "knl_graph_catalog.h"
#include "knl_graph_dc.h"

#ifdef __cplusplus
extern "C" {
#endif

#define GRAPH_SCHEMA_LEN 68
#define GRAPH_NAME_LEN 129
#define GRAPH_PROP_VALUE_LEN 512
#define GRAPH_MAX_PROPS 32
#define GRAPH_MAX_LABELS 8
#define GRAPH_MAX_PART_KEYS 8
#define GRAPH_MAX_INLINE_DECL 12
#define GRAPH_STORAGE_TEXT_LEN 2048
#define GRAPH_INLINE_EXPR_LEN 192

typedef struct st_graph_prop_def {
    char name[GRAPH_NAME_LEN];
    char value[GRAPH_PROP_VALUE_LEN];
    uint16 datatype;
    uint16 size;
    uint8 nullable;
} graph_prop_def_t;

typedef struct st_graph_inline_decl {
    uint8 direction;
    uint8 target_type;
    uint8 encoded_width;
    uint8 overflow;
    uint8 unit;
    uint8 base_kind;
    uint8 is_direct;
    uint8 is_hash;
    int64 base_int;
    char property_name[64];
    char expression_text[GRAPH_INLINE_EXPR_LEN];
    char base_time_text[64];
} graph_inline_decl_t;

typedef struct st_graph_ddl_def {
    char schema[GRAPH_SCHEMA_LEN];
    char graph_name[GRAPH_NAME_LEN];
    char object_name[GRAPH_NAME_LEN];
    char src_name[GRAPH_NAME_LEN];
    char dst_name[GRAPH_NAME_LEN];
    char namespace_name[GRAPH_NAME_LEN];
    uint32 virtual_partitions;
    uint32 placement_partitions;
    uint16 inline_size;
    uint8 consistency;
    uint8 eid_layout;
    uint32 clause_flags;
    bool32 common_label;
    bool32 has_from_to;
    uint32 prop_count;
    graph_prop_def_t props[GRAPH_MAX_PROPS];
    uint32 part_key_count;
    char part_keys[GRAPH_MAX_PART_KEYS][GRAPH_NAME_LEN];
    uint32 map_extent_no;
    uint32 map_partition;
    uint8 map_kind;
    char external_id[GRAPH_NAME_LEN];
    char return_prop[GRAPH_NAME_LEN];
    char bind_name[64];
    char bind_value[1024];
    uint32 vertex_op;
    uint32 vertex_count;
    uint64 as_of_scn;
    uint8 as_of_set;
    char src_key[GRAPH_NAME_LEN];
    char dst_key[GRAPH_NAME_LEN];
    uint8 edge_dir;
    uint32 extra_label_count;
    char extra_labels[GRAPH_MAX_LABELS][GRAPH_NAME_LEN];
    void *cypher_query;
    uint8 slot_profile;
    uint8 out_sort_ordinal;
    uint8 in_sort_ordinal;
    uint8 out_sort_desc;
    uint8 in_sort_desc;
    uint32 inline_count;
    graph_inline_decl_t inlines[GRAPH_MAX_INLINE_DECL];
    char storage_text[GRAPH_STORAGE_TEXT_LEN];
    char filter_prop[GRAPH_NAME_LEN];
    char filter_op[8];
    char filter_value[GRAPH_PROP_VALUE_LEN];
    uint8 filter_set;
    uint32 promote_at_degree;
    uint8 shard_policy;
    uint16 min_shards;
    uint16 max_shards;
    uint32 target_edges_per_shard;
    uint8 shard_policy_set;
} graph_ddl_def_t;

status_t knl_create_graph(knl_handle_t session, graph_ddl_def_t *def);
status_t knl_create_vertex_type(knl_handle_t session, graph_ddl_def_t *def);
status_t knl_create_label(knl_handle_t session, graph_ddl_def_t *def);
status_t knl_create_edge_type(knl_handle_t session, graph_ddl_def_t *def);
status_t knl_drop_graph(knl_handle_t session, graph_ddl_def_t *def);
status_t knl_drop_vertex_type(knl_handle_t session, graph_ddl_def_t *def);
status_t knl_drop_label(knl_handle_t session, graph_ddl_def_t *def);
status_t knl_drop_edge_type(knl_handle_t session, graph_ddl_def_t *def);
status_t knl_alter_edge_type(knl_handle_t session, graph_ddl_def_t *def);
status_t knl_use_graph(knl_handle_t session, graph_ddl_def_t *def, uint32 *graph_id);
status_t knl_graph_write_extent(knl_handle_t session, graph_ddl_def_t *def);
status_t knl_graph_read_page(knl_handle_t session, graph_ddl_def_t *def);

#ifdef __cplusplus
}
#endif

#endif
