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
 * knl_graph_dc.c
 *
 *
 * IDENTIFICATION
 * src/kernel/graph/knl_graph_dc.c
 *
 * -------------------------------------------------------------------------
 */
#include "knl_graph_dc.h"
#include "knl_graph_inline.h"
#include "knl_graph_catalog.h"
#include "knl_database.h"
#include "knl_extern_table_defs.h"
#include "knl_dc.h"
#include "knl_session.h"
#include "knl_context.h"
#include "knl_interface.h"
#include "cm_row.h"
#include "cm_error.h"
#include "dml_defs.h"

#include <stdio.h>
#include <string.h>

typedef status_t (*graph_row_fn)(knl_cursor_t *cursor, void *ctx, bool32 *done);

status_t graph_dc_reload_table(knl_handle_t handle, uint32 table_id)
{
    knl_session_t *session = (knl_session_t *)handle;
    knl_dictionary_t dc;

    if (knl_open_dc_by_id(session, 0, table_id, &dc, OG_FALSE) != OG_SUCCESS) {
        return OG_ERROR;
    }
    knl_close_dc(&dc);
    return OG_SUCCESS;
}

static bool32 graph_catalog_ready(knl_session_t *session, uint32 table_id)
{
    dc_user_t *user = session->kernel->dc_ctx.users[0];
    dc_entry_t *entry = NULL;

    if (user == NULL) {
        return OG_FALSE;
    }
    entry = dc_get_entry(user, table_id);
    if (entry == NULL || !entry->ready) {
        return OG_FALSE;
    }
    if (entry->entity == NULL && graph_dc_reload_table(session, table_id) != OG_SUCCESS) {
        return OG_FALSE;
    }
    entry = dc_get_entry(user, table_id);
    return (bool32)(entry != NULL && entry->entity != NULL && entry->ready);
}

static uint32 graph_col_uint32(knl_cursor_t *cursor, uint32 id)
{
    if (CURSOR_COLUMN_SIZE(cursor, id) != sizeof(uint32)) {
        return 0;
    }
    return *(uint32 *)CURSOR_COLUMN_DATA(cursor, id);
}

static bool32 graph_col_name_eq(knl_cursor_t *cursor, uint32 id, const char *name)
{
    text_t text;

    if (name == NULL || CURSOR_COLUMN_SIZE(cursor, id) == OG_NULL_VALUE_LEN) {
        return OG_FALSE;
    }
    text.str = CURSOR_COLUMN_DATA(cursor, id);
    text.len = CURSOR_COLUMN_SIZE(cursor, id);
    return cm_text_str_equal_ins(&text, name);
}

static status_t graph_for_each_row(knl_session_t *session, uint32 table_id, bool32 required, graph_row_fn fn, void *ctx)
{
    knl_cursor_t *cursor = NULL;

    if (!graph_catalog_ready(session, table_id)) {
        if (required) {
            OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "table", "SYS_GRAPH");
            return OG_ERROR;
        }
        return OG_SUCCESS;
    }

    CM_SAVE_STACK(session->stack);
    cursor = knl_push_cursor(session);
    knl_open_sys_cursor(session, cursor, CURSOR_ACTION_SELECT, table_id, OG_INVALID_ID32);
    for (;;) {
        bool32 done = OG_FALSE;

        if (knl_fetch(session, cursor) != OG_SUCCESS) {
            CM_RESTORE_STACK(session->stack);
            return OG_ERROR;
        }
        if (cursor->eof) {
            break;
        }
        if (fn(cursor, ctx, &done) != OG_SUCCESS) {
            CM_RESTORE_STACK(session->stack);
            return OG_ERROR;
        }
        if (done) {
            break;
        }
    }
    CM_RESTORE_STACK(session->stack);
    return OG_SUCCESS;
}

status_t graph_dc_open(knl_handle_t handle)
{
    knl_session_t *session = (knl_session_t *)handle;
    uint32 table_id;

    for (table_id = SYS_GRAPH_ID; table_id <= SYS_GRAPH_INDEX_ID; table_id++) {
        if (graph_dc_reload_table(session, table_id) != OG_SUCCESS) {
            OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "table", "SYS_GRAPH");
            return OG_ERROR;
        }
    }
    if (!graph_catalog_ready(session, SYS_GRAPH_ID)) {
        OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "table", "SYS_GRAPH");
        return OG_ERROR;
    }
    return OG_SUCCESS;
}

void graph_dc_close(knl_handle_t handle)
{
    (void)handle;
}

typedef struct st_graph_find_graph_ctx {
    const char *name;
    bool32 include_dropped;
    bool32 found;
    graph_ref_t *ref;
} graph_find_graph_ctx_t;

static status_t graph_find_graph_row(knl_cursor_t *cursor, void *ctx, bool32 *done)
{
    graph_find_graph_ctx_t *find = (graph_find_graph_ctx_t *)ctx;
    uint32 status = graph_col_uint32(cursor, SYS_GRAPH_COL_STATUS);

    if (!graph_col_name_eq(cursor, SYS_GRAPH_COL_NAME, find->name)) {
        return OG_SUCCESS;
    }
    if (!find->include_dropped && status == GRAPH_STATUS_DROPPED) {
        return OG_SUCCESS;
    }
    find->found = OG_TRUE;
    find->ref->graph_id = graph_col_uint32(cursor, SYS_GRAPH_COL_GRAPH_ID);
    find->ref->slot_size = graph_col_uint32(cursor, SYS_GRAPH_COL_VERTEX_SLOT_SIZE);
    find->ref->status = status;
    find->ref->virtual_partitions = graph_col_uint32(cursor, SYS_GRAPH_COL_VIRTUAL_PARTITION_COUNT);
    find->ref->placement_partitions = graph_col_uint32(cursor, SYS_GRAPH_COL_PLACEMENT_PARTITION_COUNT);
    *done = OG_TRUE;
    return OG_SUCCESS;
}

status_t graph_dc_find_graph(knl_handle_t handle, const char *name, bool32 include_dropped, bool32 *found,
    graph_ref_t *ref)
{
    graph_find_graph_ctx_t ctx;

    ctx.name = name;
    ctx.include_dropped = include_dropped;
    ctx.found = OG_FALSE;
    ctx.ref = ref;
    *found = OG_FALSE;
    OG_RETURN_IFERR(graph_for_each_row((knl_session_t *)handle, SYS_GRAPH_ID, OG_TRUE, graph_find_graph_row, &ctx));
    *found = ctx.found;
    return OG_SUCCESS;
}

typedef struct st_graph_find_vertex_ctx {
    uint32 graph_id;
    const char *name;
    bool32 include_dropped;
    bool32 found;
    graph_vertex_type_ref_t *ref;
} graph_find_vertex_ctx_t;

static status_t graph_find_vertex_row(knl_cursor_t *cursor, void *ctx, bool32 *done)
{
    graph_find_vertex_ctx_t *find = (graph_find_vertex_ctx_t *)ctx;
    uint32 status = graph_col_uint32(cursor, SYS_GRAPH_VERTEX_TYPE_COL_STATUS);

    if (graph_col_uint32(cursor, SYS_GRAPH_VERTEX_TYPE_COL_GRAPH_ID) != find->graph_id ||
        !graph_col_name_eq(cursor, SYS_GRAPH_VERTEX_TYPE_COL_NAME, find->name)) {
        return OG_SUCCESS;
    }
    if (!find->include_dropped && status == GRAPH_OBJ_DROPPED) {
        return OG_SUCCESS;
    }
    find->found = OG_TRUE;
    find->ref->vertex_type_id = graph_col_uint32(cursor, SYS_GRAPH_VERTEX_TYPE_COL_VERTEX_TYPE_ID);
    find->ref->namespace_id = graph_col_uint32(cursor, SYS_GRAPH_VERTEX_TYPE_COL_NAMESPACE_ID);
    find->ref->label_id = graph_col_uint32(cursor, SYS_GRAPH_VERTEX_TYPE_COL_LABEL_ID);
    find->ref->schema_layout_id = graph_col_uint32(cursor, SYS_GRAPH_VERTEX_TYPE_COL_CURRENT_SCHEMA_LAYOUT_ID);
    find->ref->property_table_id = graph_col_uint32(cursor, SYS_GRAPH_VERTEX_TYPE_COL_PROPERTY_TABLE_ID);
    find->ref->status = status;
    *done = OG_TRUE;
    return OG_SUCCESS;
}

status_t graph_dc_find_vertex_type(knl_handle_t handle, uint32 graph_id, const char *name, bool32 include_dropped,
    bool32 *found, graph_vertex_type_ref_t *ref)
{
    graph_find_vertex_ctx_t ctx;

    ctx.graph_id = graph_id;
    ctx.name = name;
    ctx.include_dropped = include_dropped;
    ctx.found = OG_FALSE;
    ctx.ref = ref;
    *found = OG_FALSE;
    OG_RETURN_IFERR(graph_for_each_row((knl_session_t *)handle, SYS_GRAPH_VERTEX_TYPE_ID, OG_TRUE,
        graph_find_vertex_row, &ctx));
    *found = ctx.found;
    return OG_SUCCESS;
}

typedef struct st_graph_find_vertex_id_ctx {
    uint32 graph_id;
    uint32 vertex_type_id;
    bool32 found;
    graph_vertex_type_ref_t *ref;
} graph_find_vertex_id_ctx_t;

static status_t graph_find_vertex_id_row(knl_cursor_t *cursor, void *ctx, bool32 *done)
{
    graph_find_vertex_id_ctx_t *find = (graph_find_vertex_id_ctx_t *)ctx;
    uint32 status = graph_col_uint32(cursor, SYS_GRAPH_VERTEX_TYPE_COL_STATUS);

    if (graph_col_uint32(cursor, SYS_GRAPH_VERTEX_TYPE_COL_GRAPH_ID) != find->graph_id ||
        graph_col_uint32(cursor, SYS_GRAPH_VERTEX_TYPE_COL_VERTEX_TYPE_ID) != find->vertex_type_id) {
        return OG_SUCCESS;
    }
    if (status == GRAPH_OBJ_DROPPED) {
        return OG_SUCCESS;
    }
    find->found = OG_TRUE;
    find->ref->vertex_type_id = find->vertex_type_id;
    find->ref->namespace_id = graph_col_uint32(cursor, SYS_GRAPH_VERTEX_TYPE_COL_NAMESPACE_ID);
    find->ref->label_id = graph_col_uint32(cursor, SYS_GRAPH_VERTEX_TYPE_COL_LABEL_ID);
    find->ref->schema_layout_id = graph_col_uint32(cursor, SYS_GRAPH_VERTEX_TYPE_COL_CURRENT_SCHEMA_LAYOUT_ID);
    find->ref->property_table_id = graph_col_uint32(cursor, SYS_GRAPH_VERTEX_TYPE_COL_PROPERTY_TABLE_ID);
    find->ref->status = status;
    *done = OG_TRUE;
    return OG_SUCCESS;
}

status_t graph_dc_find_vertex_type_id(knl_handle_t handle, uint32 graph_id, uint32 vertex_type_id, bool32 *found,
    graph_vertex_type_ref_t *ref)
{
    graph_find_vertex_id_ctx_t ctx;

    ctx.graph_id = graph_id;
    ctx.vertex_type_id = vertex_type_id;
    ctx.found = OG_FALSE;
    ctx.ref = ref;
    *found = OG_FALSE;
    OG_RETURN_IFERR(graph_for_each_row((knl_session_t *)handle, SYS_GRAPH_VERTEX_TYPE_ID, OG_TRUE,
        graph_find_vertex_id_row, &ctx));
    *found = ctx.found;
    return OG_SUCCESS;
}

typedef struct st_graph_type_name_ctx {
    uint32 graph_id;
    uint32 vertex_type_id;
    bool32 found;
    char *name;
    uint32 cap;
} graph_type_name_ctx_t;

static status_t graph_type_name_row(knl_cursor_t *cursor, void *ctx, bool32 *done)
{
    graph_type_name_ctx_t *find = (graph_type_name_ctx_t *)ctx;
    uint32 status = graph_col_uint32(cursor, SYS_GRAPH_VERTEX_TYPE_COL_STATUS);
    text_t text;
    errno_t err;

    if (graph_col_uint32(cursor, SYS_GRAPH_VERTEX_TYPE_COL_GRAPH_ID) != find->graph_id ||
        graph_col_uint32(cursor, SYS_GRAPH_VERTEX_TYPE_COL_VERTEX_TYPE_ID) != find->vertex_type_id) {
        return OG_SUCCESS;
    }
    if (status == GRAPH_OBJ_DROPPED) {
        return OG_SUCCESS;
    }
    text.str = CURSOR_COLUMN_DATA(cursor, SYS_GRAPH_VERTEX_TYPE_COL_NAME);
    text.len = CURSOR_COLUMN_SIZE(cursor, SYS_GRAPH_VERTEX_TYPE_COL_NAME);
    err = memset_s(find->name, find->cap, 0, find->cap);
    knl_securec_check(err);
    if (text.len > 0 && text.len < find->cap) {
        err = memcpy_s(find->name, find->cap, text.str, text.len);
        knl_securec_check(err);
    }
    find->found = OG_TRUE;
    *done = OG_TRUE;
    return OG_SUCCESS;
}

status_t graph_dc_vertex_type_name(knl_handle_t handle, uint32 graph_id, uint32 vertex_type_id, char *name,
    uint32 cap)
{
    graph_type_name_ctx_t ctx;

    if (name == NULL || cap == 0) {
        return OG_ERROR;
    }
    name[0] = '\0';
    ctx.graph_id = graph_id;
    ctx.vertex_type_id = vertex_type_id;
    ctx.found = OG_FALSE;
    ctx.name = name;
    ctx.cap = cap;
    OG_RETURN_IFERR(graph_for_each_row((knl_session_t *)handle, SYS_GRAPH_VERTEX_TYPE_ID, OG_TRUE,
        graph_type_name_row, &ctx));
    return ctx.found ? OG_SUCCESS : OG_ERROR;
}

typedef struct st_graph_find_edge_ctx {
    uint32 graph_id;
    const char *name;
    bool32 include_dropped;
    graph_edge_type_ref_t *refs;
    uint32 capacity;
    uint32 count;
} graph_find_edge_ctx_t;

static status_t graph_find_edge_row(knl_cursor_t *cursor, void *ctx, bool32 *done)
{
    graph_find_edge_ctx_t *find = (graph_find_edge_ctx_t *)ctx;
    graph_edge_type_ref_t *ref = NULL;
    uint32 status = graph_col_uint32(cursor, SYS_GRAPH_EDGE_TYPE_COL_STATUS);
    text_t text;
    errno_t err;

    (void)done;
    if (graph_col_uint32(cursor, SYS_GRAPH_EDGE_TYPE_COL_GRAPH_ID) != find->graph_id) {
        return OG_SUCCESS;
    }
    if (find->name != NULL && !graph_col_name_eq(cursor, SYS_GRAPH_EDGE_TYPE_COL_NAME, find->name)) {
        return OG_SUCCESS;
    }
    if (!find->include_dropped && status == GRAPH_OBJ_DROPPED) {
        return OG_SUCCESS;
    }
    if (find->count >= find->capacity) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "edge type result capacity");
        return OG_ERROR;
    }
    ref = &find->refs[find->count];
    ref->edge_type_id = graph_col_uint32(cursor, SYS_GRAPH_EDGE_TYPE_COL_EDGE_TYPE_ID);
    ref->src_vertex_type_id = graph_col_uint32(cursor, SYS_GRAPH_EDGE_TYPE_COL_SRC_VERTEX_TYPE_ID);
    ref->dst_vertex_type_id = graph_col_uint32(cursor, SYS_GRAPH_EDGE_TYPE_COL_DST_VERTEX_TYPE_ID);
    ref->schema_layout_id = graph_col_uint32(cursor, SYS_GRAPH_EDGE_TYPE_COL_CURRENT_SCHEMA_LAYOUT_ID);
    ref->property_table_id = graph_col_uint32(cursor, SYS_GRAPH_EDGE_TYPE_COL_PROPERTY_TABLE_ID);
    ref->status = status;
    ref->promote_at_degree = graph_col_uint32(cursor, SYS_GRAPH_EDGE_TYPE_COL_PROMOTE_AT_DEGREE);
    ref->shard_policy = graph_col_uint32(cursor, SYS_GRAPH_EDGE_TYPE_COL_SHARD_POLICY);
    ref->min_shards = graph_col_uint32(cursor, SYS_GRAPH_EDGE_TYPE_COL_MIN_SHARDS);
    ref->max_shards = graph_col_uint32(cursor, SYS_GRAPH_EDGE_TYPE_COL_MAX_SHARDS);
    ref->target_edges_per_shard = graph_col_uint32(cursor, SYS_GRAPH_EDGE_TYPE_COL_TARGET_EDGES_PER_SHARD);
    text.str = CURSOR_COLUMN_DATA(cursor, SYS_GRAPH_EDGE_TYPE_COL_NAME);
    text.len = CURSOR_COLUMN_SIZE(cursor, SYS_GRAPH_EDGE_TYPE_COL_NAME);
    err = memset_s(ref->name, sizeof(ref->name), 0, sizeof(ref->name));
    knl_securec_check(err);
    if (text.len > 0 && text.len < sizeof(ref->name)) {
        err = memcpy_s(ref->name, sizeof(ref->name), text.str, text.len);
        knl_securec_check(err);
    }
    find->count++;
    return OG_SUCCESS;
}

status_t graph_dc_find_edge_types(knl_handle_t handle, uint32 graph_id, const char *name, bool32 include_dropped,
    graph_edge_type_ref_t *refs, uint32 capacity, uint32 *count)
{
    graph_find_edge_ctx_t ctx;

    ctx.graph_id = graph_id;
    ctx.name = name;
    ctx.include_dropped = include_dropped;
    ctx.refs = refs;
    ctx.capacity = capacity;
    ctx.count = 0;
    *count = 0;
    OG_RETURN_IFERR(graph_for_each_row((knl_session_t *)handle, SYS_GRAPH_EDGE_TYPE_ID, OG_TRUE,
        graph_find_edge_row, &ctx));
    *count = ctx.count;
    return OG_SUCCESS;
}

typedef struct st_graph_find_label_ctx {
    uint32 graph_id;
    const char *name;
    bool32 include_dropped;
    bool32 found;
    graph_label_ref_t *ref;
} graph_find_label_ctx_t;

static status_t graph_find_label_row(knl_cursor_t *cursor, void *ctx, bool32 *done)
{
    graph_find_label_ctx_t *find = (graph_find_label_ctx_t *)ctx;
    uint32 status = graph_col_uint32(cursor, SYS_GRAPH_LABEL_COL_STATUS);

    if (graph_col_uint32(cursor, SYS_GRAPH_LABEL_COL_GRAPH_ID) != find->graph_id ||
        !graph_col_name_eq(cursor, SYS_GRAPH_LABEL_COL_NAME, find->name)) {
        return OG_SUCCESS;
    }
    if (!find->include_dropped && status == GRAPH_OBJ_DROPPED) {
        return OG_SUCCESS;
    }
    find->found = OG_TRUE;
    find->ref->label_id = graph_col_uint32(cursor, SYS_GRAPH_LABEL_COL_LABEL_ID);
    find->ref->vertex_type_id = graph_col_uint32(cursor, SYS_GRAPH_LABEL_COL_VERTEX_TYPE_ID);
    find->ref->role = graph_col_uint32(cursor, SYS_GRAPH_LABEL_COL_LABEL_ROLE);
    find->ref->common_ordinal = graph_col_uint32(cursor, SYS_GRAPH_LABEL_COL_COMMON_ORDINAL);
    find->ref->status = status;
    *done = OG_TRUE;
    return OG_SUCCESS;
}

typedef struct st_graph_type_label_ctx {
    uint32 graph_id;
    uint32 label_set_id;
    uint32 vertex_type_id;
    bool32 found;
} graph_type_label_ctx_t;

static status_t graph_type_label_row(knl_cursor_t *cursor, void *ctx, bool32 *done)
{
    graph_type_label_ctx_t *find = (graph_type_label_ctx_t *)ctx;
    uint32 status = graph_col_uint32(cursor, SYS_GRAPH_LABEL_COL_STATUS);
    uint32 ordinal;
    uint32 role;

    if (graph_col_uint32(cursor, SYS_GRAPH_LABEL_COL_GRAPH_ID) != find->graph_id || status == GRAPH_OBJ_DROPPED) {
        return OG_SUCCESS;
    }
    role = graph_col_uint32(cursor, SYS_GRAPH_LABEL_COL_LABEL_ROLE);
    ordinal = graph_col_uint32(cursor, SYS_GRAPH_LABEL_COL_COMMON_ORDINAL);
    if (role != GRAPH_LABEL_ROLE_TYPE || ordinal >= 31u) {
        return OG_SUCCESS;
    }
    if ((find->label_set_id & (1u << ordinal)) == 0) {
        return OG_SUCCESS;
    }
    find->vertex_type_id = graph_col_uint32(cursor, SYS_GRAPH_LABEL_COL_VERTEX_TYPE_ID);
    find->found = OG_TRUE;
    *done = OG_TRUE;
    return OG_SUCCESS;
}

status_t graph_dc_type_of_label_set(knl_handle_t handle, uint32 graph_id, uint32 label_set_id, bool32 *found,
    uint32 *vertex_type_id)
{
    graph_type_label_ctx_t ctx;

    ctx.graph_id = graph_id;
    ctx.label_set_id = label_set_id;
    ctx.vertex_type_id = 0;
    ctx.found = OG_FALSE;
    *found = OG_FALSE;
    *vertex_type_id = 0;
    OG_RETURN_IFERR(graph_for_each_row((knl_session_t *)handle, SYS_GRAPH_LABEL_ID, OG_TRUE, graph_type_label_row, &ctx));
    *found = ctx.found;
    *vertex_type_id = ctx.vertex_type_id;
    return OG_SUCCESS;
}

status_t graph_dc_find_label(knl_handle_t handle, uint32 graph_id, const char *name, bool32 include_dropped,
    bool32 *found, graph_label_ref_t *ref)
{
    graph_find_label_ctx_t ctx;

    ctx.graph_id = graph_id;
    ctx.name = name;
    ctx.include_dropped = include_dropped;
    ctx.found = OG_FALSE;
    ctx.ref = ref;
    *found = OG_FALSE;
    OG_RETURN_IFERR(graph_for_each_row((knl_session_t *)handle, SYS_GRAPH_LABEL_ID, OG_TRUE, graph_find_label_row, &ctx));
    *found = ctx.found;
    return OG_SUCCESS;
}

typedef struct st_graph_layout_ctx {
    uint32 graph_id;
    uint32 layout_id;
    bool32 found;
    uint32 slot_size;
    uint32 status;
    graph_layout_ref_t ref;
} graph_layout_ctx_t;

static status_t graph_find_layout_row(knl_cursor_t *cursor, void *ctx, bool32 *done)
{
    graph_layout_ctx_t *find = (graph_layout_ctx_t *)ctx;

    if (graph_col_uint32(cursor, SYS_GRAPH_SCHEMA_LAYOUT_COL_GRAPH_ID) != find->graph_id ||
        graph_col_uint32(cursor, SYS_GRAPH_SCHEMA_LAYOUT_COL_SCHEMA_LAYOUT_ID) != find->layout_id) {
        return OG_SUCCESS;
    }
    find->found = OG_TRUE;
    find->slot_size = graph_col_uint32(cursor, SYS_GRAPH_SCHEMA_LAYOUT_COL_SLOT_SIZE);
    find->status = graph_col_uint32(cursor, SYS_GRAPH_SCHEMA_LAYOUT_COL_STATUS);
    find->ref.slot_size = find->slot_size;
    find->ref.status = find->status;
    find->ref.edge_inline_bytes = graph_col_uint32(cursor, SYS_GRAPH_SCHEMA_LAYOUT_COL_EDGE_INLINE_BYTES);
    find->ref.out_inline_bytes = graph_col_uint32(cursor, SYS_GRAPH_SCHEMA_LAYOUT_COL_OUT_INLINE_BYTES);
    find->ref.in_inline_bytes = graph_col_uint32(cursor, SYS_GRAPH_SCHEMA_LAYOUT_COL_IN_INLINE_BYTES);
    find->ref.hash_algo_version = graph_col_uint32(cursor, SYS_GRAPH_SCHEMA_LAYOUT_COL_HASH_ALGO_VERSION);
    find->ref.out_sort_ordinal = graph_col_uint32(cursor, SYS_GRAPH_SCHEMA_LAYOUT_COL_OUT_SORT_ORDINAL);
    find->ref.in_sort_ordinal = graph_col_uint32(cursor, SYS_GRAPH_SCHEMA_LAYOUT_COL_IN_SORT_ORDINAL);
    find->ref.out_sort_desc = graph_col_uint32(cursor, SYS_GRAPH_SCHEMA_LAYOUT_COL_OUT_SORT_DESC);
    find->ref.in_sort_desc = graph_col_uint32(cursor, SYS_GRAPH_SCHEMA_LAYOUT_COL_IN_SORT_DESC);
    *done = OG_TRUE;
    return OG_SUCCESS;
}

status_t graph_dc_get_layout(knl_handle_t handle, uint32 graph_id, uint32 layout_id, bool32 *found,
    uint32 *slot_size, uint32 *status)
{
    graph_layout_ctx_t ctx;

    ctx.graph_id = graph_id;
    ctx.layout_id = layout_id;
    ctx.found = OG_FALSE;
    ctx.slot_size = 0;
    ctx.status = 0;
    memset(&ctx.ref, 0, sizeof(ctx.ref));
    *found = OG_FALSE;
    OG_RETURN_IFERR(graph_for_each_row((knl_session_t *)handle, SYS_GRAPH_SCHEMA_LAYOUT_ID, OG_TRUE,
        graph_find_layout_row, &ctx));
    *found = ctx.found;
    if (ctx.found) {
        *slot_size = ctx.slot_size;
        *status = ctx.status;
    }
    return OG_SUCCESS;
}

status_t graph_dc_get_layout_ref(knl_handle_t handle, uint32 graph_id, uint32 layout_id, bool32 *found,
    graph_layout_ref_t *ref)
{
    graph_layout_ctx_t ctx;

    ctx.graph_id = graph_id;
    ctx.layout_id = layout_id;
    ctx.found = OG_FALSE;
    ctx.slot_size = 0;
    ctx.status = 0;
    memset(&ctx.ref, 0, sizeof(ctx.ref));
    *found = OG_FALSE;
    OG_RETURN_IFERR(graph_for_each_row((knl_session_t *)handle, SYS_GRAPH_SCHEMA_LAYOUT_ID, OG_TRUE,
        graph_find_layout_row, &ctx));
    *found = ctx.found;
    if (ctx.found && ref != NULL) {
        *ref = ctx.ref;
    }
    return OG_SUCCESS;
}

typedef struct st_graph_proj_ctx {
    uint32 graph_id;
    uint32 layout_id;
    uint8 direction;
    graph_inline_proj_t *out;
    uint32 cap;
    uint32 count;
} graph_proj_ctx_t;

static void graph_col_text(knl_cursor_t *cursor, uint32 id, char *dst, uint32 cap)
{
    uint32 n;

    dst[0] = '\0';
    if (CURSOR_COLUMN_SIZE(cursor, id) == OG_NULL_VALUE_LEN || cap == 0) {
        return;
    }
    n = CURSOR_COLUMN_SIZE(cursor, id);
    if (n >= cap) {
        n = cap - 1;
    }
    memcpy(dst, CURSOR_COLUMN_DATA(cursor, id), n);
    dst[n] = '\0';
}

static status_t graph_find_proj_row(knl_cursor_t *cursor, void *ctx, bool32 *done)
{
    graph_proj_ctx_t *find = (graph_proj_ctx_t *)ctx;
    graph_inline_proj_t *item;
    uint32 ordinal;

    (void)done;
    if (graph_col_uint32(cursor, SYS_GRAPH_INLINE_PROJ_COL_GRAPH_ID) != find->graph_id ||
        graph_col_uint32(cursor, SYS_GRAPH_INLINE_PROJ_COL_SCHEMA_LAYOUT_ID) != find->layout_id ||
        graph_col_uint32(cursor, SYS_GRAPH_INLINE_PROJ_COL_DIRECTION) != find->direction) {
        return OG_SUCCESS;
    }
    ordinal = graph_col_uint32(cursor, SYS_GRAPH_INLINE_PROJ_COL_ORDINAL);
    if (ordinal >= find->cap) {
        return OG_SUCCESS;
    }
    item = &find->out[ordinal];
    memset(item, 0, sizeof(*item));
    item->ordinal = (uint8)ordinal;
    item->target_type = (uint8)graph_col_uint32(cursor, SYS_GRAPH_INLINE_PROJ_COL_TARGET_TYPE);
    item->encoded_width = (uint8)graph_col_uint32(cursor, SYS_GRAPH_INLINE_PROJ_COL_ENCODED_WIDTH);
    item->base_kind = (uint8)graph_col_uint32(cursor, SYS_GRAPH_INLINE_PROJ_COL_BASE_KIND);
    item->unit = (uint8)graph_col_uint32(cursor, SYS_GRAPH_INLINE_PROJ_COL_UNIT);
    item->overflow = (uint8)graph_col_uint32(cursor, SYS_GRAPH_INLINE_PROJ_COL_OVERFLOW);
    if (CURSOR_COLUMN_SIZE(cursor, SYS_GRAPH_INLINE_PROJ_COL_BASE_INT) == sizeof(int64)) {
        item->base_int = *(int64 *)CURSOR_COLUMN_DATA(cursor, SYS_GRAPH_INLINE_PROJ_COL_BASE_INT);
        item->base_time_us = item->base_int;
    }
    graph_col_text(cursor, SYS_GRAPH_INLINE_PROJ_COL_EXPRESSION_TEXT, item->expression_text,
        sizeof(item->expression_text));
    {
        char base_time[64];
        graph_col_text(cursor, SYS_GRAPH_INLINE_PROJ_COL_BASE_TIME_TEXT, base_time, sizeof(base_time));
        if (base_time[0] != '\0') {
            (void)graph_inline_parse_time_us(base_time, &item->base_time_us);
        }
    }
    if (item->expression_text[0] != '\0') {
        graph_inline_alias_from_expr(item->expression_text, item->property_name, sizeof(item->property_name));
    }
    item->is_direct = 1;
    if (ordinal + 1 > find->count) {
        find->count = ordinal + 1;
    }
    return OG_SUCCESS;
}

status_t graph_dc_load_inline_proj(knl_handle_t handle, uint32 graph_id, uint32 layout_id, uint8 direction,
    graph_inline_proj_t *out, uint32 cap, uint32 *count)
{
    graph_proj_ctx_t ctx;

    if (out == NULL || count == NULL || cap == 0) {
        return OG_ERROR;
    }
    memset(out, 0, sizeof(*out) * cap);
    ctx.graph_id = graph_id;
    ctx.layout_id = layout_id;
    ctx.direction = direction;
    ctx.out = out;
    ctx.cap = cap;
    ctx.count = 0;
    *count = 0;
    OG_RETURN_IFERR(graph_for_each_row((knl_session_t *)handle, SYS_GRAPH_INLINE_PROJ_ID, OG_FALSE,
        graph_find_proj_row, &ctx));
    *count = ctx.count;
    return OG_SUCCESS;
}

typedef struct st_graph_next_id_ctx {
    uint32 id_column;
    bool32 filter_graph;
    uint32 graph_id;
    uint32 max_id;
} graph_next_id_ctx_t;

static status_t graph_next_id_row(knl_cursor_t *cursor, void *ctx, bool32 *done)
{
    graph_next_id_ctx_t *find = (graph_next_id_ctx_t *)ctx;
    uint32 id;

    (void)done;
    if (find->filter_graph && graph_col_uint32(cursor, 0) != find->graph_id) {
        return OG_SUCCESS;
    }
    id = graph_col_uint32(cursor, find->id_column);
    if (id > find->max_id) {
        find->max_id = id;
    }
    return OG_SUCCESS;
}

status_t graph_dc_next_id(knl_handle_t handle, uint32 table_id, uint32 id_column, bool32 filter_graph,
    uint32 graph_id, uint32 *next_id)
{
    graph_next_id_ctx_t ctx;

    ctx.id_column = id_column;
    ctx.filter_graph = filter_graph;
    ctx.graph_id = graph_id;
    ctx.max_id = 0;
    OG_RETURN_IFERR(graph_for_each_row((knl_session_t *)handle, table_id, OG_TRUE, graph_next_id_row, &ctx));
    *next_id = ctx.max_id + 1;
    return OG_SUCCESS;
}

typedef struct st_graph_common_ctx {
    uint32 graph_id;
    uint32 used_count;
} graph_common_ctx_t;

static status_t graph_count_common_row(knl_cursor_t *cursor, void *ctx, bool32 *done)
{
    graph_common_ctx_t *find = (graph_common_ctx_t *)ctx;

    (void)done;
    if (graph_col_uint32(cursor, SYS_GRAPH_LABEL_COL_GRAPH_ID) != find->graph_id) {
        return OG_SUCCESS;
    }
    if (graph_col_uint32(cursor, SYS_GRAPH_LABEL_COL_COMMON_ORDINAL) != GRAPH_COMMON_ORDINAL_NONE) {
        find->used_count++;
    }
    return OG_SUCCESS;
}

status_t graph_dc_count_common(knl_handle_t handle, uint32 graph_id, uint32 *used_count)
{
    graph_common_ctx_t ctx;

    ctx.graph_id = graph_id;
    ctx.used_count = 0;
    OG_RETURN_IFERR(graph_for_each_row((knl_session_t *)handle, SYS_GRAPH_LABEL_ID, OG_TRUE,
        graph_count_common_row, &ctx));
    *used_count = ctx.used_count;
    return OG_SUCCESS;
}

status_t graph_dc_set_status(knl_handle_t handle, uint32 table_id, uint32 graph_id, int32 id_column,
    uint32 object_id, uint32 status_column, uint32 status)
{
    knl_session_t *session = (knl_session_t *)handle;
    knl_cursor_t *cursor = NULL;
    row_assist_t ra;

    if (!graph_catalog_ready(session, table_id)) {
        OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "table", "SYS_GRAPH");
        return OG_ERROR;
    }
    CM_SAVE_STACK(session->stack);
    cursor = knl_push_cursor(session);
    knl_open_sys_cursor(session, cursor, CURSOR_ACTION_UPDATE, table_id, OG_INVALID_ID32);
    for (;;) {
        if (knl_fetch(session, cursor) != OG_SUCCESS) {
            CM_RESTORE_STACK(session->stack);
            return OG_ERROR;
        }
        if (cursor->eof) {
            break;
        }
        if (graph_col_uint32(cursor, 0) != graph_id) {
            continue;
        }
        if (id_column >= 0 && graph_col_uint32(cursor, (uint32)id_column) != object_id) {
            continue;
        }
        row_init(&ra, cursor->update_info.data, OG_MAX_ROW_SIZE, 1);
        cursor->update_info.count = 1;
        cursor->update_info.columns[0] = (uint16)status_column;
        (void)row_put_uint32(&ra, status);
        cm_decode_row(cursor->update_info.data, cursor->update_info.offsets, cursor->update_info.lens, NULL);
        if (knl_internal_update(session, cursor) != OG_SUCCESS) {
            CM_RESTORE_STACK(session->stack);
            return OG_ERROR;
        }
    }
    CM_RESTORE_STACK(session->stack);
    return OG_SUCCESS;
}

typedef struct st_graph_child_ctx {
    uint32 graph_id;
    bool32 ignore_dropped;
    uint32 status_column;
    bool32 found;
} graph_child_ctx_t;

static status_t graph_child_row(knl_cursor_t *cursor, void *ctx, bool32 *done)
{
    graph_child_ctx_t *find = (graph_child_ctx_t *)ctx;

    if (graph_col_uint32(cursor, 0) != find->graph_id) {
        return OG_SUCCESS;
    }
    if (find->ignore_dropped && graph_col_uint32(cursor, find->status_column) == GRAPH_OBJ_DROPPED) {
        return OG_SUCCESS;
    }
    find->found = OG_TRUE;
    *done = OG_TRUE;
    return OG_SUCCESS;
}

status_t graph_dc_graph_has_child(knl_handle_t handle, uint32 table_id, uint32 graph_id, bool32 ignore_dropped,
    uint32 status_column, bool32 *found)
{
    graph_child_ctx_t ctx;

    ctx.graph_id = graph_id;
    ctx.ignore_dropped = ignore_dropped;
    ctx.status_column = status_column;
    ctx.found = OG_FALSE;
    *found = OG_FALSE;
    if (!graph_catalog_ready((knl_session_t *)handle, table_id)) {
        return OG_SUCCESS;
    }
    OG_RETURN_IFERR(graph_for_each_row((knl_session_t *)handle, table_id, OG_TRUE, graph_child_row, &ctx));
    *found = ctx.found;
    return OG_SUCCESS;
}

typedef struct st_graph_live_label_ctx {
    uint32 graph_id;
    uint32 vertex_type_id;
    uint32 count;
} graph_live_label_ctx_t;

static status_t graph_live_label_row(knl_cursor_t *cursor, void *ctx, bool32 *done)
{
    graph_live_label_ctx_t *find = (graph_live_label_ctx_t *)ctx;

    (void)done;
    if (graph_col_uint32(cursor, SYS_GRAPH_LABEL_COL_GRAPH_ID) != find->graph_id ||
        graph_col_uint32(cursor, SYS_GRAPH_LABEL_COL_VERTEX_TYPE_ID) != find->vertex_type_id) {
        return OG_SUCCESS;
    }
    if (graph_col_uint32(cursor, SYS_GRAPH_LABEL_COL_LABEL_ROLE) == GRAPH_LABEL_ROLE_TYPE) {
        return OG_SUCCESS;
    }
    if (graph_col_uint32(cursor, SYS_GRAPH_LABEL_COL_STATUS) == GRAPH_OBJ_DROPPED) {
        return OG_SUCCESS;
    }
    find->count++;
    return OG_SUCCESS;
}

typedef struct st_graph_prop_count_ctx {
    uint32 graph_id;
    uint32 owner_kind;
    uint32 owner_type_id;
    uint32 count;
} graph_prop_count_ctx_t;

static status_t graph_prop_count_row(knl_cursor_t *cursor, void *ctx, bool32 *done)
{
    graph_prop_count_ctx_t *find = (graph_prop_count_ctx_t *)ctx;

    (void)done;
    if (graph_col_uint32(cursor, SYS_GRAPH_PROPERTY_COL_GRAPH_ID) == find->graph_id &&
        graph_col_uint32(cursor, SYS_GRAPH_PROPERTY_COL_OWNER_KIND) == find->owner_kind &&
        graph_col_uint32(cursor, SYS_GRAPH_PROPERTY_COL_OWNER_TYPE_ID) == find->owner_type_id) {
        find->count++;
    }
    return OG_SUCCESS;
}

status_t graph_dc_count_properties(knl_handle_t handle, uint32 graph_id, uint32 owner_kind, uint32 owner_type_id,
    uint32 *count)
{
    graph_prop_count_ctx_t ctx;

    ctx.graph_id = graph_id;
    ctx.owner_kind = owner_kind;
    ctx.owner_type_id = owner_type_id;
    ctx.count = 0;
    OG_RETURN_IFERR(graph_for_each_row((knl_session_t *)handle, SYS_GRAPH_PROPERTY_ID, OG_TRUE,
        graph_prop_count_row, &ctx));
    *count = ctx.count;
    return OG_SUCCESS;
}

status_t graph_dc_count_live_labels(knl_handle_t handle, uint32 graph_id, uint32 vertex_type_id, uint32 *count)
{
    graph_live_label_ctx_t ctx;

    ctx.graph_id = graph_id;
    ctx.vertex_type_id = vertex_type_id;
    ctx.count = 0;
    OG_RETURN_IFERR(graph_for_each_row((knl_session_t *)handle, SYS_GRAPH_LABEL_ID, OG_TRUE,
        graph_live_label_row, &ctx));
    *count = ctx.count;
    return OG_SUCCESS;
}

typedef struct st_graph_edge_use_ctx {
    uint32 graph_id;
    uint32 vertex_type_id;
    bool32 found;
} graph_edge_use_ctx_t;

static status_t graph_edge_use_row(knl_cursor_t *cursor, void *ctx, bool32 *done)
{
    graph_edge_use_ctx_t *find = (graph_edge_use_ctx_t *)ctx;
    uint32 src;
    uint32 dst;

    if (graph_col_uint32(cursor, SYS_GRAPH_EDGE_TYPE_COL_GRAPH_ID) != find->graph_id ||
        graph_col_uint32(cursor, SYS_GRAPH_EDGE_TYPE_COL_STATUS) == GRAPH_OBJ_DROPPED) {
        return OG_SUCCESS;
    }
    src = graph_col_uint32(cursor, SYS_GRAPH_EDGE_TYPE_COL_SRC_VERTEX_TYPE_ID);
    dst = graph_col_uint32(cursor, SYS_GRAPH_EDGE_TYPE_COL_DST_VERTEX_TYPE_ID);
    if (src == find->vertex_type_id || dst == find->vertex_type_id) {
        find->found = OG_TRUE;
        *done = OG_TRUE;
    }
    return OG_SUCCESS;
}

status_t graph_dc_edge_uses_vertex(knl_handle_t handle, uint32 graph_id, uint32 vertex_type_id, bool32 *found)
{
    graph_edge_use_ctx_t ctx;

    ctx.graph_id = graph_id;
    ctx.vertex_type_id = vertex_type_id;
    ctx.found = OG_FALSE;
    *found = OG_FALSE;
    OG_RETURN_IFERR(graph_for_each_row((knl_session_t *)handle, SYS_GRAPH_EDGE_TYPE_ID, OG_TRUE,
        graph_edge_use_row, &ctx));
    *found = ctx.found;
    return OG_SUCCESS;
}

typedef struct st_graph_prop_match_ctx {
    uint32 object_id;
    uint32 column;
    bool32 found;
} graph_prop_match_ctx_t;

static status_t graph_prop_match_row(knl_cursor_t *cursor, void *ctx, bool32 *done)
{
    graph_prop_match_ctx_t *find = (graph_prop_match_ctx_t *)ctx;

    if (graph_col_uint32(cursor, find->column) == find->object_id && find->object_id != 0) {
        find->found = OG_TRUE;
        *done = OG_TRUE;
    }
    return OG_SUCCESS;
}

status_t graph_reject_property_table_dml(knl_handle_t handle, knl_dictionary_t *dc)
{
    knl_session_t *session = (knl_session_t *)handle;
    graph_prop_match_ctx_t ctx;

    if (dc == NULL || dc->handle == NULL || dc->type != DICT_TYPE_TABLE) {
        return OG_SUCCESS;
    }
    if (!graph_catalog_ready(session, SYS_GRAPH_VERTEX_TYPE_ID)) {
        return OG_SUCCESS;
    }
    ctx.object_id = dc->oid;
    ctx.found = OG_FALSE;
    if (ctx.object_id == 0) {
        return OG_SUCCESS;
    }
    ctx.column = SYS_GRAPH_VERTEX_TYPE_COL_PROPERTY_TABLE_ID;
    OG_RETURN_IFERR(graph_for_each_row(session, SYS_GRAPH_VERTEX_TYPE_ID, OG_FALSE, graph_prop_match_row, &ctx));
    if (!ctx.found) {
        ctx.column = SYS_GRAPH_EDGE_TYPE_COL_PROPERTY_TABLE_ID;
        OG_RETURN_IFERR(graph_for_each_row(session, SYS_GRAPH_EDGE_TYPE_ID, OG_FALSE, graph_prop_match_row, &ctx));
    }
    if (ctx.found) {
        OG_THROW_ERROR(ERR_CAPABILITY_NOT_SUPPORT, "DML on graph property table");
        return OG_ERROR;
    }
    return OG_SUCCESS;
}
