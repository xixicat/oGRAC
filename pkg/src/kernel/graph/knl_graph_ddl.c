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
 * knl_graph_ddl.c
 *
 *
 * IDENTIFICATION
 * src/kernel/graph/knl_graph_ddl.c
 *
 * -------------------------------------------------------------------------
 */
#include "knl_graph_ddl.h"
#include "knl_graph_dc.h"
#include "knl_graph_inline.h"
#include "knl_database.h"
#include "knl_extern_table_defs.h"
#include "knl_dc.h"
#include "knl_session.h"
#include "knl_context.h"
#include "knl_interface.h"
#include "knl_table.h"
#include "knl_heap.h"
#include "knl_lock.h"
#include "cm_row.h"
#include "cm_list.h"
#include "cm_error.h"
#include "dml_defs.h"
#include "ddl_defs.h"
#include "xact_defs.h"
#include "dtc_dls.h"
#include "knl_graph_route.h"
#include "knl_graph_cluster.h"
#include "knl_log.h"
#include <string.h>

static void graph_lock_catalog(knl_session_t *session)
{
    dls_spin_lock(session, &session->kernel->dc_ctx.paral_lock, NULL);
}

static void graph_unlock_catalog(knl_session_t *session)
{
    dls_spin_unlock(session, &session->kernel->dc_ctx.paral_lock);
}

static status_t graph_reject_clauses(graph_ddl_def_t *def)
{
    if ((def->clause_flags & GRAPH_DDL_SUPER_NODE_POLICY) != 0 && def->shard_policy_set == 0) {
        OG_THROW_ERROR(ERR_CAPABILITY_NOT_SUPPORT, "SUPER NODE POLICY");
        return OG_ERROR;
    }
    if (graph_ddl_reject_unsupported(def->clause_flags) == OG_SUCCESS) {
        return OG_SUCCESS;
    }
    OG_THROW_ERROR(ERR_CAPABILITY_NOT_SUPPORT, "SUPER NODE POLICY");
    return OG_ERROR;
}

static status_t graph_insert_finish(knl_session_t *session, knl_cursor_t *cursor, status_t put_status)
{
    if (put_status != OG_SUCCESS || knl_internal_insert(session, cursor) != OG_SUCCESS) {
        return OG_ERROR;
    }
    return OG_SUCCESS;
}

static status_t graph_insert_graph_row(knl_session_t *session, graph_ddl_def_t *def, uint32 graph_id, uint32 slot_size,
    uint32 space_id)
{
    knl_cursor_t *cursor = NULL;
    row_assist_t ra;
    status_t status;
    int64 now_scn = (int64)DB_CURR_SCN(session);

    CM_SAVE_STACK(session->stack);
    cursor = knl_push_cursor(session);
    knl_open_sys_cursor(session, cursor, CURSOR_ACTION_INSERT, SYS_GRAPH_ID, OG_INVALID_ID32);
    row_init(&ra, (char *)cursor->row, HEAP_MAX_ROW_SIZE(session), SYS_GRAPH_COL_COUNT);
    status = row_put_uint32(&ra, graph_id);
    if (status == OG_SUCCESS) {
        status = row_put_str(&ra, def->graph_name);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, def->consistency);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, def->virtual_partitions);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, def->placement_partitions);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, def->inline_size);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, slot_size);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, def->eid_layout);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, 0);
    }
    if (status == OG_SUCCESS) {
        status = row_put_int64(&ra, 0);
    }
    if (status == OG_SUCCESS) {
        status = row_put_int64(&ra, 1);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, space_id);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, GRAPH_STATUS_ONLINE);
    }
    if (status == OG_SUCCESS) {
        status = row_put_int64(&ra, now_scn);
    }
    status = graph_insert_finish(session, cursor, status);
    CM_RESTORE_STACK(session->stack);
    return status;
}

static status_t graph_insert_placement_row(knl_session_t *session, uint32 graph_id, uint32 virtual_count)
{
    knl_cursor_t *cursor = NULL;
    row_assist_t ra;
    status_t status;

    CM_SAVE_STACK(session->stack);
    cursor = knl_push_cursor(session);
    knl_open_sys_cursor(session, cursor, CURSOR_ACTION_INSERT, SYS_GRAPH_PLACEMENT_ID, OG_INVALID_ID32);
    row_init(&ra, (char *)cursor->row, HEAP_MAX_ROW_SIZE(session), SYS_GRAPH_PLACEMENT_COL_COUNT);
    status = row_put_uint32(&ra, graph_id);
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, 0);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, virtual_count - 1);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, 0);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, 0);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, 1);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, GRAPH_STATUS_ONLINE);
    }
    status = graph_insert_finish(session, cursor, status);
    CM_RESTORE_STACK(session->stack);
    return status;
}

static status_t graph_insert_namespace_row(knl_session_t *session, uint32 graph_id, uint32 namespace_id,
    const char *name, uint32 vertex_type_id)
{
    knl_cursor_t *cursor = NULL;
    row_assist_t ra;
    status_t status;

    CM_SAVE_STACK(session->stack);
    cursor = knl_push_cursor(session);
    knl_open_sys_cursor(session, cursor, CURSOR_ACTION_INSERT, SYS_GRAPH_ID_NAMESPACE_ID, OG_INVALID_ID32);
    row_init(&ra, (char *)cursor->row, HEAP_MAX_ROW_SIZE(session), SYS_GRAPH_ID_NAMESPACE_COL_COUNT);
    status = row_put_uint32(&ra, graph_id);
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, namespace_id);
    }
    if (status == OG_SUCCESS) {
        status = row_put_str(&ra, name);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, vertex_type_id);
    }
    status = graph_insert_finish(session, cursor, status);
    CM_RESTORE_STACK(session->stack);
    return status;
}

static status_t graph_insert_vertex_type_row(knl_session_t *session, const char *name, uint32 graph_id,
    uint32 vertex_type_id, uint32 namespace_id, uint32 label_id, uint32 layout_id, uint32 property_oid)
{
    knl_cursor_t *cursor = NULL;
    row_assist_t ra;
    status_t status;

    CM_SAVE_STACK(session->stack);
    cursor = knl_push_cursor(session);
    knl_open_sys_cursor(session, cursor, CURSOR_ACTION_INSERT, SYS_GRAPH_VERTEX_TYPE_ID, OG_INVALID_ID32);
    row_init(&ra, (char *)cursor->row, HEAP_MAX_ROW_SIZE(session), SYS_GRAPH_VERTEX_TYPE_COL_COUNT);
    status = row_put_uint32(&ra, graph_id);
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, vertex_type_id);
    }
    if (status == OG_SUCCESS) {
        status = row_put_str(&ra, name);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, namespace_id);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, label_id);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, layout_id);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, property_oid);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, GRAPH_OBJ_ACTIVE);
    }
    status = graph_insert_finish(session, cursor, status);
    CM_RESTORE_STACK(session->stack);
    return status;
}

static status_t graph_insert_edge_type_row(knl_session_t *session, const char *name, uint32 graph_id,
    uint32 edge_type_id, uint32 src_id, uint32 dst_id, uint32 layout_id, uint32 property_oid)
{
    knl_cursor_t *cursor = NULL;
    row_assist_t ra;
    status_t status;
    uint32 i;

    CM_SAVE_STACK(session->stack);
    cursor = knl_push_cursor(session);
    knl_open_sys_cursor(session, cursor, CURSOR_ACTION_INSERT, SYS_GRAPH_EDGE_TYPE_ID, OG_INVALID_ID32);
    row_init(&ra, (char *)cursor->row, HEAP_MAX_ROW_SIZE(session), SYS_GRAPH_EDGE_TYPE_COL_COUNT);
    status = row_put_uint32(&ra, graph_id);
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, edge_type_id);
    }
    if (status == OG_SUCCESS) {
        status = row_put_str(&ra, name);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, src_id);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, dst_id);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, 0);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, layout_id);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, property_oid);
    }
    for (i = 0; status == OG_SUCCESS && i < 4; i++) {
        status = row_put_uint32(&ra, 0);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, 0);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, 0);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, 1);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, 1);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, 0);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, GRAPH_OBJ_ACTIVE);
    }
    status = graph_insert_finish(session, cursor, status);
    CM_RESTORE_STACK(session->stack);
    return status;
}

static status_t graph_insert_label_row(knl_session_t *session, const char *name, uint32 graph_id, uint32 label_id,
    uint32 vertex_type_id, uint32 role, uint32 ordinal)
{
    knl_cursor_t *cursor = NULL;
    row_assist_t ra;
    status_t status;

    CM_SAVE_STACK(session->stack);
    cursor = knl_push_cursor(session);
    knl_open_sys_cursor(session, cursor, CURSOR_ACTION_INSERT, SYS_GRAPH_LABEL_ID, OG_INVALID_ID32);
    row_init(&ra, (char *)cursor->row, HEAP_MAX_ROW_SIZE(session), SYS_GRAPH_LABEL_COL_COUNT);
    status = row_put_uint32(&ra, graph_id);
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, label_id);
    }
    if (status == OG_SUCCESS) {
        status = row_put_str(&ra, name);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, vertex_type_id);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, role);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, ordinal);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, GRAPH_OBJ_ACTIVE);
    }
    status = graph_insert_finish(session, cursor, status);
    CM_RESTORE_STACK(session->stack);
    return status;
}

static status_t graph_insert_property_row(knl_session_t *session, graph_prop_def_t *prop, uint32 graph_id,
    uint32 property_id, uint32 owner_kind, uint32 owner_type_id, uint32 ordinal)
{
    knl_cursor_t *cursor = NULL;
    row_assist_t ra;
    status_t status;

    CM_SAVE_STACK(session->stack);
    cursor = knl_push_cursor(session);
    knl_open_sys_cursor(session, cursor, CURSOR_ACTION_INSERT, SYS_GRAPH_PROPERTY_ID, OG_INVALID_ID32);
    row_init(&ra, (char *)cursor->row, HEAP_MAX_ROW_SIZE(session), SYS_GRAPH_PROPERTY_COL_COUNT);
    status = row_put_uint32(&ra, graph_id);
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, property_id);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, owner_kind);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, owner_type_id);
    }
    if (status == OG_SUCCESS) {
        status = row_put_str(&ra, prop->name);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, prop->datatype);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, prop->nullable);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, ordinal);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, prop->size);
    }
    status = graph_insert_finish(session, cursor, status);
    CM_RESTORE_STACK(session->stack);
    return status;
}

static status_t graph_insert_layout_full(knl_session_t *session, uint32 graph_id, uint32 layout_id, uint32 owner_kind,
    uint32 owner_type_id, uint32 edge_inline, uint32 out_inline, uint32 in_inline, uint32 slot_size,
    uint32 out_sort, uint32 in_sort, uint32 out_desc, uint32 in_desc);

static status_t graph_insert_layout_row(knl_session_t *session, uint32 graph_id, uint32 layout_id, uint32 owner_kind,
    uint32 owner_type_id, uint32 slot_size)
{
    return graph_insert_layout_full(session, graph_id, layout_id, owner_kind, owner_type_id, 0, 0, 0, slot_size, 0, 0,
        0, 0);
}

static status_t graph_insert_layout_full(knl_session_t *session, uint32 graph_id, uint32 layout_id, uint32 owner_kind,
    uint32 owner_type_id, uint32 edge_inline, uint32 out_inline, uint32 in_inline, uint32 slot_size,
    uint32 out_sort, uint32 in_sort, uint32 out_desc, uint32 in_desc)
{
    knl_cursor_t *cursor = NULL;
    row_assist_t ra;
    status_t status;

    CM_SAVE_STACK(session->stack);
    cursor = knl_push_cursor(session);
    knl_open_sys_cursor(session, cursor, CURSOR_ACTION_INSERT, SYS_GRAPH_SCHEMA_LAYOUT_ID, OG_INVALID_ID32);
    row_init(&ra, (char *)cursor->row, HEAP_MAX_ROW_SIZE(session), SYS_GRAPH_SCHEMA_LAYOUT_COL_COUNT);
    status = row_put_uint32(&ra, graph_id);
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, layout_id);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, owner_kind);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, owner_type_id);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, edge_inline);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, out_inline);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, in_inline);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, slot_size);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, 1);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, out_sort);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, in_sort);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, out_desc);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, in_desc);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, GRAPH_OBJ_ACTIVE);
    }
    status = graph_insert_finish(session, cursor, status);
    CM_RESTORE_STACK(session->stack);
    return status;
}

static uint32 graph_prop_id_of(graph_ddl_def_t *def, const uint32 *property_ids, const char *name)
{
    uint32 i;

    for (i = 0; i < def->prop_count; i++) {
        if (cm_str_equal_ins(def->props[i].name, name)) {
            return property_ids[i];
        }
    }
    return 0;
}

static status_t graph_insert_inline_rows(knl_session_t *session, graph_ddl_def_t *def, uint32 graph_id,
    uint32 layout_id, const uint32 *property_ids)
{
    uint32 i;
    uint8 ordinal[5] = { 0 };

    for (i = 0; i < def->inline_count; i++) {
        knl_cursor_t *cursor = NULL;
        row_assist_t ra;
        status_t status;
        graph_inline_decl_t *item = &def->inlines[i];
        uint32 property_id = item->is_hash ? 0 : graph_prop_id_of(def, property_ids, item->property_name);

        if (item->direction == 0 || item->direction > 4) {
            return OG_ERROR;
        }
        if (ordinal[item->direction] >= 8) {
            OG_THROW_ERROR(ERR_INVALID_PARAMETER, "inline projection count");
            return OG_ERROR;
        }
        CM_SAVE_STACK(session->stack);
        cursor = knl_push_cursor(session);
        knl_open_sys_cursor(session, cursor, CURSOR_ACTION_INSERT, SYS_GRAPH_INLINE_PROJ_ID, OG_INVALID_ID32);
        row_init(&ra, (char *)cursor->row, HEAP_MAX_ROW_SIZE(session), SYS_GRAPH_INLINE_PROJ_COL_COUNT);
        status = row_put_uint32(&ra, graph_id);
        if (status == OG_SUCCESS) {
            status = row_put_uint32(&ra, layout_id);
        }
        if (status == OG_SUCCESS) {
            status = row_put_uint32(&ra, item->direction);
        }
        if (status == OG_SUCCESS) {
            status = row_put_uint32(&ra, ordinal[item->direction]);
        }
        if (status == OG_SUCCESS) {
            status = row_put_uint32(&ra, property_id);
        }
        if (status == OG_SUCCESS) {
            status = row_put_str(&ra, item->expression_text);
        }
        if (status == OG_SUCCESS) {
            status = row_put_uint32(&ra, item->target_type);
        }
        if (status == OG_SUCCESS) {
            status = row_put_uint32(&ra, item->encoded_width);
        }
        if (status == OG_SUCCESS) {
            status = row_put_uint32(&ra, item->base_kind);
        }
        if (status == OG_SUCCESS) {
            status = row_put_int64(&ra, item->base_int);
        }
        if (status == OG_SUCCESS) {
            status = row_put_str(&ra, item->base_time_text);
        }
        if (status == OG_SUCCESS) {
            status = row_put_uint32(&ra, item->unit);
        }
        if (status == OG_SUCCESS) {
            status = row_put_uint32(&ra, item->overflow);
        }
        status = graph_insert_finish(session, cursor, status);
        CM_RESTORE_STACK(session->stack);
        if (status != OG_SUCCESS) {
            return OG_ERROR;
        }
        ordinal[item->direction]++;
    }
    return OG_SUCCESS;
}

static status_t graph_prepare_inline_layout(graph_ddl_def_t *def, uint32 vertex_slot, int edge_owner,
    uint32 *edge_inline, uint32 *out_inline, uint32 *in_inline, uint32 *slot_size)
{
    uint32 i;
    uint16 edge_w = 0;
    uint16 out_w = 0;
    uint16 in_w = 0;
    uint16 vertex_w = 0;
    uint8 edge_n = 0;
    uint8 out_n = 0;
    uint8 in_n = 0;
    uint8 vertex_n = 0;

    *edge_inline = 0;
    *out_inline = 0;
    *in_inline = 0;
    for (i = 0; i < def->inline_count; i++) {
        graph_inline_decl_t *item = &def->inlines[i];
        if (item->encoded_width == 0) {
            item->encoded_width = graph_inline_width(item->target_type);
        }
        if ((item->target_type == GRAPH_INLINE_TIME32 || item->target_type == GRAPH_INLINE_TIME64) &&
            (item->unit == 0 || item->base_time_text[0] == '\0' ||
            graph_inline_base_forbidden(item->base_time_text))) {
            OG_THROW_ERROR(ERR_INVALID_PARAMETER, "INLINE TIME BASE");
            return OG_ERROR;
        }
        if (item->direction == GRAPH_INLINE_DIR_EDGE) {
            edge_w = (uint16)(edge_w + item->encoded_width);
            edge_n++;
        } else if (item->direction == GRAPH_INLINE_DIR_OUT) {
            out_w = (uint16)(out_w + item->encoded_width);
            out_n++;
        } else if (item->direction == GRAPH_INLINE_DIR_IN) {
            in_w = (uint16)(in_w + item->encoded_width);
            in_n++;
        } else if (item->direction == GRAPH_INLINE_DIR_VERTEX) {
            vertex_w = (uint16)(vertex_w + item->encoded_width);
            vertex_n++;
        }
    }
    if (edge_n > 8 || out_n > 8 || in_n > 8 || vertex_n > 8) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "inline projection count");
        return OG_ERROR;
    }
    if (!edge_owner) {
        uint32 budget = vertex_slot > 48 ? vertex_slot - 48 : 0;
        if (vertex_n > 0 && budget == 0) {
            OG_THROW_ERROR(ERR_INVALID_PARAMETER, "VERTEX_INLINE_SIZE");
            return OG_ERROR;
        }
        if (vertex_w > budget) {
            OG_THROW_ERROR(ERR_INVALID_PARAMETER, "vertex inline width");
            return OG_ERROR;
        }
        *edge_inline = vertex_w;
        *slot_size = vertex_slot;
        return OG_SUCCESS;
    }
    *edge_inline = edge_w;
    *out_inline = graph_inline_payload_bytes(out_w);
    *in_inline = graph_inline_payload_bytes(in_w);
    if (out_n > 0 && *out_inline == 0) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "OUT inline width");
        return OG_ERROR;
    }
    if (in_n > 0 && *in_inline == 0) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "IN inline width");
        return OG_ERROR;
    }
    if (def->slot_profile == 1) {
        *slot_size = 40;
    } else if (def->slot_profile == 2) {
        *slot_size = 48;
    } else if (def->slot_profile == 3) {
        *slot_size = 56;
    } else if (def->slot_profile == 4) {
        *slot_size = 64;
    } else {
        *slot_size = graph_inline_edge_slot_size(edge_w);
    }
    if (*slot_size == 0 || edge_w > (*slot_size - 40)) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "EDGE_SLOT_PROFILE");
        return OG_ERROR;
    }
    return OG_SUCCESS;
}

static status_t graph_insert_part_key_row(knl_session_t *session, uint32 graph_id, uint32 vertex_type_id,
    uint32 ordinal, uint32 property_id)
{
    knl_cursor_t *cursor = NULL;
    row_assist_t ra;
    status_t status;

    CM_SAVE_STACK(session->stack);
    cursor = knl_push_cursor(session);
    knl_open_sys_cursor(session, cursor, CURSOR_ACTION_INSERT, SYS_GRAPH_PARTITION_KEY_ID, OG_INVALID_ID32);
    row_init(&ra, (char *)cursor->row, HEAP_MAX_ROW_SIZE(session), SYS_GRAPH_PARTITION_KEY_COL_COUNT);
    status = row_put_uint32(&ra, graph_id);
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, vertex_type_id);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, ordinal);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, property_id);
    }
    status = graph_insert_finish(session, cursor, status);
    CM_RESTORE_STACK(session->stack);
    return status;
}

static void graph_fill_column(knl_column_def_t *col, char *name, og_type_t datatype, uint16 size, bool32 nullable,
    uint32 col_id)
{
    errno_t err = memset_s(col, sizeof(knl_column_def_t), 0, sizeof(knl_column_def_t));
    knl_securec_check(err);
    col->name.str = name;
    col->name.len = (uint32)strlen(name);
    col->datatype = datatype;
    col->size = size;
    col->nullable = nullable;
    col->is_default_null = OG_TRUE;
    col->col_id = col_id;
}

static status_t graph_add_fixed_column(galist_t *columns, char *name, og_type_t datatype, uint16 size, uint32 col_id)
{
    knl_column_def_t *col = NULL;

    OG_RETURN_IFERR(cm_galist_new(columns, sizeof(knl_column_def_t), (void **)&col));
    graph_fill_column(col, name, datatype, size, OG_FALSE, col_id);
    return OG_SUCCESS;
}

static status_t graph_create_property_table(knl_session_t *session, graph_ddl_def_t *def, const char *table_name,
    uint32 *property_oid)
{
    knl_table_def_t table_def;
    dc_user_t *user = NULL;
    drlatch_t *ddl_latch = &session->kernel->db.ddl_latch;
    table_t table;
    bool32 referenced = OG_FALSE;
    text_t schema;
    text_t name;
    uint32 i;
    errno_t err;
    status_t status;

    err = memset_s(&table_def, sizeof(table_def), 0, sizeof(table_def));
    knl_securec_check(err);
    err = memset_s(&table, sizeof(table), 0, sizeof(table));
    knl_securec_check(err);
    cm_str2text(def->schema, &schema);
    cm_str2text((char *)table_name, &name);
    table_def.schema = schema;
    table_def.name = name;
    table_def.type = TABLE_TYPE_HEAP;
    table_def.initrans = OG_INI_TRANS;
    table_def.pctfree = OG_PCT_FREE;
    table_def.sysid = OG_INVALID_ID32;
    table_def.cr_mode = CR_PAGE;
    CM_SAVE_STACK(session->stack);
    cm_galist_init(&table_def.columns, session->stack, cm_stack_alloc);
    cm_galist_init(&table_def.constraints, session->stack, cm_stack_alloc);
    cm_galist_init(&table_def.indexs, session->stack, cm_stack_alloc);
    cm_galist_init(&table_def.lob_stores, session->stack, cm_stack_alloc);
    status = graph_add_fixed_column(&table_def.columns, "OWNER_ID", OG_TYPE_BIGINT, 8, 0);
    if (status == OG_SUCCESS) {
        status = graph_add_fixed_column(&table_def.columns, "OWNER_GENERATION", OG_TYPE_INTEGER, 4, 1);
    }
    if (status == OG_SUCCESS) {
        status = graph_add_fixed_column(&table_def.columns, "SCHEMA_LAYOUT_ID", OG_TYPE_INTEGER, 4, 2);
    }
    for (i = 0; status == OG_SUCCESS && i < def->prop_count; i++) {
        knl_column_def_t *col = NULL;
        status = cm_galist_new(&table_def.columns, sizeof(knl_column_def_t), (void **)&col);
        if (status == OG_SUCCESS) {
            graph_fill_column(col, def->props[i].name, (og_type_t)def->props[i].datatype, def->props[i].size,
                def->props[i].nullable ? OG_TRUE : OG_FALSE, i + 3);
        }
    }
    if (status != OG_SUCCESS) {
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }

    if (knl_ddl_enabled(session, OG_FALSE) != OG_SUCCESS) {
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    if (dc_open_user(session, &table_def.schema, &user) != OG_SUCCESS) {
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    dls_latch_sx(session, &user->user_latch, session->id, NULL);
    if (knl_ddl_latch_s(ddl_latch, session, NULL) != OG_SUCCESS) {
        dls_unlatch(session, &user->user_latch, NULL);
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    log_add_lrep_ddl_begin(session);
    status = db_create_table(session, &table_def, &table, &referenced);
    unlock_tables_directly(session);
    dls_unlatch(session, ddl_latch, NULL);
    dls_unlatch(session, &user->user_latch, NULL);
    if (status != OG_SUCCESS) {
        CM_RESTORE_STACK(session->stack);
        log_add_lrep_ddl_end(session);
        knl_rollback(session, NULL);
        return OG_ERROR;
    }
    status = knl_create_table_log_put(session, NULL, &table_def, &table);
    log_add_lrep_ddl_end(session);
    CM_RESTORE_STACK(session->stack);
    if (status != OG_SUCCESS) {
        knl_rollback(session, NULL);
        dc_free_broken_entry(session, table.desc.uid, table.desc.id);
        return OG_ERROR;
    }
    *property_oid = table.desc.id;
    knl_commit(session);
    /* db_create_table leaves the dictionary entry unpublished. A later name lookup waits forever. */
    dc_ready(session, table.desc.uid, table.desc.id);
    return OG_SUCCESS;
}

static status_t graph_property_has_row(knl_session_t *session, graph_ddl_def_t *def, const char *table_name,
    bool32 *has_row)
{
    knl_dictionary_t dc;
    knl_cursor_t *cursor = NULL;
    text_t owner;
    text_t name;

    *has_row = OG_FALSE;
    cm_str2text(def->schema, &owner);
    cm_str2text((char *)table_name, &name);
    if (knl_open_dc(session, &owner, &name, &dc) != OG_SUCCESS) {
        cm_reset_error();
        return OG_SUCCESS;
    }
    CM_SAVE_STACK(session->stack);
    cursor = knl_push_cursor(session);
    cursor->action = CURSOR_ACTION_SELECT;
    cursor->scan_mode = SCAN_MODE_TABLE_FULL;
    if (knl_open_cursor(session, cursor, &dc) != OG_SUCCESS) {
        CM_RESTORE_STACK(session->stack);
        knl_close_dc(&dc);
        return OG_ERROR;
    }
    if (knl_fetch(session, cursor) != OG_SUCCESS) {
        knl_close_cursor(session, cursor);
        CM_RESTORE_STACK(session->stack);
        knl_close_dc(&dc);
        return OG_ERROR;
    }
    *has_row = (bool32)(!cursor->eof);
    knl_close_cursor(session, cursor);
    CM_RESTORE_STACK(session->stack);
    knl_close_dc(&dc);
    return OG_SUCCESS;
}

static status_t graph_drop_property_table(knl_session_t *session, graph_ddl_def_t *def, const char *table_name)
{
    knl_drop_def_t drop;
    errno_t err = memset_s(&drop, sizeof(drop), 0, sizeof(drop));
    knl_securec_check(err);
    cm_str2text(def->schema, &drop.owner);
    cm_str2text((char *)table_name, &drop.name);
    drop.purge = OG_TRUE;
    if (knl_drop_table(session, NULL, &drop) != OG_SUCCESS) {
        cm_reset_error();
    }
    return OG_SUCCESS;
}

static status_t graph_make_table_name(char *buf, uint32 buf_size, const char *prefix, uint32 graph_id, uint32 type_id)
{
    int ret = snprintf_s(buf, buf_size, buf_size - 1, "%s_%u_%u", prefix, graph_id, type_id);
    if (ret < 0) {
        OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "graph property table name");
        return OG_ERROR;
    }
    return OG_SUCCESS;
}

static status_t graph_require_graph(knl_session_t *session, const char *name, graph_ref_t *ref)
{
    bool32 found = OG_FALSE;

    OG_RETURN_IFERR(graph_dc_find_graph(session, name, OG_FALSE, &found, ref));
    if (!found) {
        OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "graph", name);
        return OG_ERROR;
    }
    return OG_SUCCESS;
}

static status_t graph_alloc_ordinal(knl_session_t *session, uint32 graph_id, bool32 wants_common, uint8 *ordinal)
{
    uint32 used = 0;

    OG_RETURN_IFERR(graph_dc_count_common(session, graph_id, &used));
    if (used > GRAPH_COMMON_ORDINAL_NONE) {
        used = GRAPH_COMMON_ORDINAL_NONE;
    }
    if (graph_alloc_common_ordinal((uint8)used, wants_common, ordinal) != OG_SUCCESS) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "common label ordinal");
        return OG_ERROR;
    }
    return OG_SUCCESS;
}

static status_t graph_insert_properties(knl_session_t *session, graph_ddl_def_t *def, uint32 graph_id,
    uint32 owner_kind, uint32 owner_type_id, uint32 first_ordinal, uint32 *property_ids)
{
    uint32 i;
    uint32 next_id = 0;

    OG_RETURN_IFERR(graph_dc_next_id(session, SYS_GRAPH_PROPERTY_ID, SYS_GRAPH_PROPERTY_COL_PROPERTY_ID, OG_TRUE,
        graph_id, &next_id));
    for (i = 0; i < def->prop_count; i++) {
        property_ids[i] = next_id + i;
        OG_RETURN_IFERR(graph_insert_property_row(session, &def->props[i], graph_id, property_ids[i], owner_kind,
            owner_type_id, first_ordinal + i));
    }
    return OG_SUCCESS;
}

static status_t graph_insert_part_keys(knl_session_t *session, graph_ddl_def_t *def, uint32 graph_id,
    uint32 vertex_type_id, uint32 *property_ids)
{
    uint32 i;
    uint32 k;

    for (i = 0; i < def->part_key_count; i++) {
        bool32 matched = OG_FALSE;
        for (k = 0; k < def->prop_count; k++) {
            if (cm_str_equal_ins(def->part_keys[i], def->props[k].name)) {
                OG_RETURN_IFERR(graph_insert_part_key_row(session, graph_id, vertex_type_id, i, property_ids[k]));
                matched = OG_TRUE;
                break;
            }
        }
        if (!matched) {
            OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "property", def->part_keys[i]);
            return OG_ERROR;
        }
    }
    return OG_SUCCESS;
}

static status_t graph_add_label_columns(knl_session_t *session, graph_ddl_def_t *def, const char *table_name)
{
    knl_altable_def_t aldef;
    uint32 i;
    errno_t err;

    if (def->prop_count == 0) {
        return OG_SUCCESS;
    }
    err = memset_s(&aldef, sizeof(aldef), 0, sizeof(aldef));
    knl_securec_check(err);
    aldef.action = ALTABLE_ADD_COLUMN;
    CM_SAVE_STACK(session->stack);
    cm_galist_init(&aldef.column_defs, session->stack, cm_stack_alloc);
    cm_str2text(def->schema, &aldef.user);
    cm_str2text((char *)table_name, &aldef.name);
    for (i = 0; i < def->prop_count; i++) {
        knl_alt_column_prop_t *prop = NULL;
        if (cm_galist_new(&aldef.column_defs, sizeof(knl_alt_column_prop_t), (void **)&prop) != OG_SUCCESS) {
            CM_RESTORE_STACK(session->stack);
            return OG_ERROR;
        }
        err = memset_s(prop, sizeof(knl_alt_column_prop_t), 0, sizeof(knl_alt_column_prop_t));
        knl_securec_check(err);
        graph_fill_column(&prop->new_column, def->props[i].name, (og_type_t)def->props[i].datatype,
            def->props[i].size, def->props[i].nullable ? OG_TRUE : OG_FALSE, 0);
        prop->name = prop->new_column.name;
    }
    if (knl_alter_table(session, NULL, &aldef, OG_FALSE) != OG_SUCCESS) {
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    CM_RESTORE_STACK(session->stack);
    return OG_SUCCESS;
}

static status_t graph_hide_then_drop_status(knl_session_t *session, uint32 table_id, uint32 graph_id, int32 id_column,
    uint32 object_id, uint32 status_column)
{
    graph_lock_catalog(session);
    if (graph_dc_set_status(session, table_id, graph_id, id_column, object_id, status_column, GRAPH_OBJ_HIDDEN) !=
        OG_SUCCESS) {
        graph_unlock_catalog(session);
        return OG_ERROR;
    }
    graph_unlock_catalog(session);
    knl_commit(session);
    graph_lock_catalog(session);
    if (graph_dc_set_status(session, table_id, graph_id, id_column, object_id, status_column, GRAPH_OBJ_DROPPED) !=
        OG_SUCCESS) {
        graph_unlock_catalog(session);
        return OG_ERROR;
    }
    graph_unlock_catalog(session);
    return OG_SUCCESS;
}

status_t knl_create_graph(knl_handle_t handle, graph_ddl_def_t *def)
{
    knl_session_t *session = (knl_session_t *)handle;
    graph_ref_t existing;
    bool32 found = OG_FALSE;
    uint16 slot_size = 0;
    uint32 graph_id = 0;
    uint32 space_id = 0;

    OG_RETURN_IFERR(graph_dc_open(session));
    if (!graph_write_allowed(0, session->kernel->id)) {
        graph_dc_close(session);
        OG_THROW_ERROR(ERR_OPERATIONS_NOT_SUPPORT, "graph write on non-writer instance");
        return OG_ERROR;
    }
    OG_RETURN_IFERR(graph_reject_clauses(def));
    if (def->eid_layout != GRAPH_EID_LAYOUT_V1) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "EID_LAYOUT");
        graph_dc_close(session);
        return OG_ERROR;
    }
    if (graph_check_partition_counts(def->virtual_partitions, def->placement_partitions) != OG_SUCCESS) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "partition count");
        graph_dc_close(session);
        return OG_ERROR;
    }
    if (graph_check_vertex_inline_size(def->inline_size, &slot_size) != OG_SUCCESS) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "VERTEX_INLINE_SIZE");
        graph_dc_close(session);
        return OG_ERROR;
    }
    if (dc_get_user_default_spc(session, session->uid, &space_id) != OG_SUCCESS) {
        graph_dc_close(session);
        return OG_ERROR;
    }

    graph_lock_catalog(session);
    if (graph_dc_find_graph(session, def->graph_name, OG_TRUE, &found, &existing) != OG_SUCCESS) {
        graph_unlock_catalog(session);
        graph_dc_close(session);
        return OG_ERROR;
    }
    if (found) {
        graph_unlock_catalog(session);
        graph_dc_close(session);
        OG_THROW_ERROR(ERR_OBJECT_EXISTS, "graph", def->graph_name);
        return OG_ERROR;
    }
    if (graph_dc_next_id(session, SYS_GRAPH_ID, SYS_GRAPH_COL_GRAPH_ID, OG_FALSE, 0, &graph_id) != OG_SUCCESS ||
        graph_insert_graph_row(session, def, graph_id, slot_size, space_id) != OG_SUCCESS ||
        graph_insert_placement_row(session, graph_id, def->virtual_partitions) != OG_SUCCESS) {
        graph_unlock_catalog(session);
        graph_dc_close(session);
        return OG_ERROR;
    }
    graph_unlock_catalog(session);
    graph_dc_close(session);
    return OG_SUCCESS;
}

status_t knl_create_vertex_type(knl_handle_t handle, graph_ddl_def_t *def)
{
    knl_session_t *session = (knl_session_t *)handle;
    graph_ref_t graph;
    graph_vertex_type_ref_t existing;
    bool32 found = OG_FALSE;
    uint32 type_id = 0;
    uint32 namespace_id = 0;
    uint32 label_id = 0;
    uint32 layout_id = 0;
    uint32 property_oid = 0;
    uint32 property_ids[GRAPH_MAX_PROPS];
    uint8 ordinal = 0;
    char table_name[GRAPH_NAME_LEN];
    const char *namespace_name = def->namespace_name[0] == '\0' ? def->object_name : def->namespace_name;

    OG_RETURN_IFERR(graph_dc_open(session));
    OG_RETURN_IFERR(graph_reject_clauses(def));
    OG_RETURN_IFERR(graph_require_graph(session, def->graph_name, &graph));
    OG_RETURN_IFERR(graph_require_writer(session, graph.graph_id));
    OG_RETURN_IFERR(graph_make_table_name(table_name, sizeof(table_name), "GVT", graph.graph_id, 0));

    graph_lock_catalog(session);
    if (graph_dc_find_vertex_type(session, graph.graph_id, def->object_name, OG_TRUE, &found, &existing) != OG_SUCCESS) {
        graph_unlock_catalog(session);
        graph_dc_close(session);
        return OG_ERROR;
    }
    if (!found) {
        graph_label_ref_t label_ref;
        bool32 label_found = OG_FALSE;
        if (graph_dc_find_label(session, graph.graph_id, def->object_name, OG_TRUE, &label_found, &label_ref) !=
            OG_SUCCESS) {
            graph_unlock_catalog(session);
            graph_dc_close(session);
            return OG_ERROR;
        }
        found = label_found;
    }
    if (found) {
        graph_unlock_catalog(session);
        graph_dc_close(session);
        OG_THROW_ERROR(ERR_OBJECT_EXISTS, "vertex type", def->object_name);
        return OG_ERROR;
    }
    if (graph_dc_next_id(session, SYS_GRAPH_VERTEX_TYPE_ID, SYS_GRAPH_VERTEX_TYPE_COL_VERTEX_TYPE_ID, OG_TRUE,
            graph.graph_id, &type_id) != OG_SUCCESS ||
        graph_dc_next_id(session, SYS_GRAPH_ID_NAMESPACE_ID, SYS_GRAPH_ID_NAMESPACE_COL_NAMESPACE_ID, OG_TRUE,
            graph.graph_id, &namespace_id) != OG_SUCCESS ||
        graph_dc_next_id(session, SYS_GRAPH_LABEL_ID, SYS_GRAPH_LABEL_COL_LABEL_ID, OG_TRUE, graph.graph_id,
            &label_id) != OG_SUCCESS ||
        graph_dc_next_id(session, SYS_GRAPH_SCHEMA_LAYOUT_ID, SYS_GRAPH_SCHEMA_LAYOUT_COL_SCHEMA_LAYOUT_ID, OG_TRUE,
            graph.graph_id, &layout_id) != OG_SUCCESS ||
        graph_alloc_ordinal(session, graph.graph_id, OG_TRUE, &ordinal) != OG_SUCCESS) {
        graph_unlock_catalog(session);
        graph_dc_close(session);
        return OG_ERROR;
    }
    graph_unlock_catalog(session);

    OG_RETURN_IFERR(graph_make_table_name(table_name, sizeof(table_name), "GVT", graph.graph_id, type_id));
    if (graph_create_property_table(session, def, table_name, &property_oid) != OG_SUCCESS) {
        graph_dc_close(session);
        return OG_ERROR;
    }

    {
        uint32 edge_inline = 0;
        uint32 out_inline = 0;
        uint32 in_inline = 0;
        uint32 slot_size = graph.slot_size;
        if (graph_prepare_inline_layout(def, graph.slot_size, 0, &edge_inline, &out_inline, &in_inline, &slot_size) !=
            OG_SUCCESS) {
            graph_dc_close(session);
            return OG_ERROR;
        }
        graph_lock_catalog(session);
        if (graph_dc_find_vertex_type(session, graph.graph_id, def->object_name, OG_TRUE, &found, &existing) !=
            OG_SUCCESS) {
            graph_unlock_catalog(session);
            graph_dc_close(session);
            return OG_ERROR;
        }
        if (found) {
            graph_unlock_catalog(session);
            graph_dc_close(session);
            OG_THROW_ERROR(ERR_OBJECT_EXISTS, "vertex type", def->object_name);
            return OG_ERROR;
        }
        if (graph_insert_namespace_row(session, graph.graph_id, namespace_id, namespace_name, type_id) != OG_SUCCESS ||
            graph_insert_label_row(session, def->object_name, graph.graph_id, label_id, type_id, GRAPH_LABEL_ROLE_TYPE,
                ordinal) != OG_SUCCESS ||
            graph_insert_layout_full(session, graph.graph_id, layout_id, GRAPH_OWNER_VERTEX, type_id, edge_inline, 0, 0,
                slot_size, 0, 0, 0, 0) != OG_SUCCESS ||
            graph_insert_vertex_type_row(session, def->object_name, graph.graph_id, type_id, namespace_id, label_id,
                layout_id, property_oid) != OG_SUCCESS ||
            graph_insert_properties(session, def, graph.graph_id, GRAPH_OWNER_VERTEX, type_id, 0, property_ids) !=
            OG_SUCCESS ||
            graph_insert_inline_rows(session, def, graph.graph_id, layout_id, property_ids) != OG_SUCCESS ||
            graph_insert_part_keys(session, def, graph.graph_id, type_id, property_ids) != OG_SUCCESS) {
            graph_unlock_catalog(session);
            graph_dc_close(session);
            return OG_ERROR;
        }
    }
    graph_unlock_catalog(session);
    (void)graph_dc_get_layout(session, graph.graph_id, layout_id, &found, &graph.slot_size, &graph.status);
    graph_dc_close(session);
    return OG_SUCCESS;
}

status_t knl_create_label(knl_handle_t handle, graph_ddl_def_t *def)
{
    knl_session_t *session = (knl_session_t *)handle;
    graph_ref_t graph;
    graph_vertex_type_ref_t vertex;
    graph_label_ref_t existing;
    bool32 found = OG_FALSE;
    uint32 label_id = 0;
    uint32 ordinal_base = 0;
    uint32 property_ids[GRAPH_MAX_PROPS];
    uint8 ordinal = GRAPH_COMMON_ORDINAL_NONE;
    char table_name[GRAPH_NAME_LEN];

    OG_RETURN_IFERR(graph_dc_open(session));
    OG_RETURN_IFERR(graph_reject_clauses(def));
    OG_RETURN_IFERR(graph_require_graph(session, def->graph_name, &graph));
    OG_RETURN_IFERR(graph_require_writer(session, graph.graph_id));
    OG_RETURN_IFERR(graph_dc_find_vertex_type(session, graph.graph_id, def->src_name, OG_FALSE, &found, &vertex));
    if (!found) {
        graph_dc_close(session);
        OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "vertex type", def->src_name);
        return OG_ERROR;
    }

    graph_lock_catalog(session);
    found = OG_FALSE;
    if (graph_dc_find_label(session, graph.graph_id, def->object_name, OG_TRUE, &found, &existing) != OG_SUCCESS ||
        graph_alloc_ordinal(session, graph.graph_id, def->common_label, &ordinal) != OG_SUCCESS ||
        graph_dc_next_id(session, SYS_GRAPH_LABEL_ID, SYS_GRAPH_LABEL_COL_LABEL_ID, OG_TRUE, graph.graph_id,
            &label_id) != OG_SUCCESS ||
        graph_dc_count_properties(session, graph.graph_id, GRAPH_OWNER_VERTEX, vertex.vertex_type_id, &ordinal_base) !=
        OG_SUCCESS) {
        graph_unlock_catalog(session);
        graph_dc_close(session);
        return OG_ERROR;
    }
    if (found) {
        graph_unlock_catalog(session);
        graph_dc_close(session);
        OG_THROW_ERROR(ERR_OBJECT_EXISTS, "label", def->object_name);
        return OG_ERROR;
    }
    if (graph_insert_label_row(session, def->object_name, graph.graph_id, label_id, vertex.vertex_type_id,
            GRAPH_LABEL_ROLE_LABEL, ordinal) != OG_SUCCESS ||
        graph_insert_properties(session, def, graph.graph_id, GRAPH_OWNER_VERTEX, vertex.vertex_type_id, ordinal_base,
            property_ids) != OG_SUCCESS) {
        graph_unlock_catalog(session);
        graph_dc_close(session);
        return OG_ERROR;
    }
    graph_unlock_catalog(session);
    if (graph_make_table_name(table_name, sizeof(table_name), "GVT", graph.graph_id, vertex.vertex_type_id) !=
        OG_SUCCESS ||
        graph_add_label_columns(session, def, table_name) != OG_SUCCESS) {
        graph_dc_close(session);
        return OG_ERROR;
    }
    graph_dc_close(session);
    return OG_SUCCESS;
}

status_t knl_create_edge_type(knl_handle_t handle, graph_ddl_def_t *def)
{
    knl_session_t *session = (knl_session_t *)handle;
    graph_ref_t graph;
    graph_vertex_type_ref_t src;
    graph_vertex_type_ref_t dst;
    graph_edge_type_ref_t edges[GRAPH_EDGE_TYPE_CAP];
    uint32 edge_count = 0;
    uint32 i;
    bool32 found = OG_FALSE;
    uint32 edge_type_id = 0;
    uint32 layout_id = 0;
    uint32 property_oid = 0;
    uint32 property_ids[GRAPH_MAX_PROPS];
    uint32 layout_slot = 0;
    uint32 layout_status = 0;
    char table_name[GRAPH_NAME_LEN];

    OG_RETURN_IFERR(graph_dc_open(session));
    OG_RETURN_IFERR(graph_reject_clauses(def));
    OG_RETURN_IFERR(graph_require_graph(session, def->graph_name, &graph));
    OG_RETURN_IFERR(graph_require_writer(session, graph.graph_id));
    OG_RETURN_IFERR(graph_dc_find_vertex_type(session, graph.graph_id, def->src_name, OG_FALSE, &found, &src));
    if (!found) {
        graph_dc_close(session);
        OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "vertex type", def->src_name);
        return OG_ERROR;
    }
    found = OG_FALSE;
    OG_RETURN_IFERR(graph_dc_find_vertex_type(session, graph.graph_id, def->dst_name, OG_FALSE, &found, &dst));
    if (!found) {
        graph_dc_close(session);
        OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "vertex type", def->dst_name);
        return OG_ERROR;
    }
    OG_RETURN_IFERR(graph_dc_get_layout(session, graph.graph_id, src.schema_layout_id, &found, &layout_slot,
        &layout_status));
    if (!found) {
        graph_dc_close(session);
        OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "schema layout", def->src_name);
        return OG_ERROR;
    }

    graph_lock_catalog(session);
    if (graph_dc_find_edge_types(session, graph.graph_id, def->object_name, OG_TRUE, edges, GRAPH_EDGE_TYPE_CAP,
            &edge_count) != OG_SUCCESS) {
        graph_unlock_catalog(session);
        graph_dc_close(session);
        return OG_ERROR;
    }
    for (i = 0; i < edge_count; i++) {
        if (edges[i].src_vertex_type_id == src.vertex_type_id && edges[i].dst_vertex_type_id == dst.vertex_type_id) {
            graph_unlock_catalog(session);
            graph_dc_close(session);
            OG_THROW_ERROR(ERR_OBJECT_EXISTS, "edge type", def->object_name);
            return OG_ERROR;
        }
    }
    if (graph_dc_next_id(session, SYS_GRAPH_EDGE_TYPE_ID, SYS_GRAPH_EDGE_TYPE_COL_EDGE_TYPE_ID, OG_TRUE, graph.graph_id,
            &edge_type_id) != OG_SUCCESS ||
        graph_dc_next_id(session, SYS_GRAPH_SCHEMA_LAYOUT_ID, SYS_GRAPH_SCHEMA_LAYOUT_COL_SCHEMA_LAYOUT_ID, OG_TRUE,
            graph.graph_id, &layout_id) != OG_SUCCESS) {
        graph_unlock_catalog(session);
        graph_dc_close(session);
        return OG_ERROR;
    }
    graph_unlock_catalog(session);

    if (graph_make_table_name(table_name, sizeof(table_name), "GET", graph.graph_id, edge_type_id) != OG_SUCCESS ||
        graph_create_property_table(session, def, table_name, &property_oid) != OG_SUCCESS) {
        graph_dc_close(session);
        return OG_ERROR;
    }
    {
        uint32 edge_inline = 0;
        uint32 out_inline = 0;
        uint32 in_inline = 0;
        uint32 slot_size = GRAPH_EDGE_SLOT_AUTO;
        if (graph_prepare_inline_layout(def, graph.slot_size, 1, &edge_inline, &out_inline, &in_inline, &slot_size) !=
            OG_SUCCESS) {
            graph_dc_close(session);
            return OG_ERROR;
        }
        graph_lock_catalog(session);
        if (graph_insert_layout_full(session, graph.graph_id, layout_id, GRAPH_OWNER_EDGE, edge_type_id, edge_inline,
                out_inline, in_inline, slot_size, def->out_sort_ordinal, def->in_sort_ordinal, def->out_sort_desc,
                def->in_sort_desc) != OG_SUCCESS ||
            graph_insert_edge_type_row(session, def->object_name, graph.graph_id, edge_type_id, src.vertex_type_id,
                dst.vertex_type_id, layout_id, property_oid) != OG_SUCCESS ||
            graph_insert_properties(session, def, graph.graph_id, GRAPH_OWNER_EDGE, edge_type_id, 0, property_ids) !=
            OG_SUCCESS ||
            graph_insert_inline_rows(session, def, graph.graph_id, layout_id, property_ids) != OG_SUCCESS) {
            graph_unlock_catalog(session);
            graph_dc_close(session);
            return OG_ERROR;
        }
    }
    graph_unlock_catalog(session);
    (void)graph_dc_find_edge_types(session, graph.graph_id, def->object_name, OG_FALSE, edges, GRAPH_EDGE_TYPE_CAP,
        &edge_count);
    graph_dc_close(session);
    return OG_SUCCESS;
}

status_t knl_drop_graph(knl_handle_t handle, graph_ddl_def_t *def)
{
    knl_session_t *session = (knl_session_t *)handle;
    graph_ref_t graph;
    bool32 found = OG_FALSE;

    OG_RETURN_IFERR(graph_dc_open(session));
    OG_RETURN_IFERR(graph_require_graph(session, def->graph_name, &graph));
    OG_RETURN_IFERR(graph_require_writer(session, graph.graph_id));
    OG_RETURN_IFERR(graph_dc_graph_has_child(session, SYS_GRAPH_VERTEX_TYPE_ID, graph.graph_id, OG_TRUE,
        SYS_GRAPH_VERTEX_TYPE_COL_STATUS, &found));
    if (!found) {
        OG_RETURN_IFERR(graph_dc_graph_has_child(session, SYS_GRAPH_EDGE_TYPE_ID, graph.graph_id, OG_TRUE,
            SYS_GRAPH_EDGE_TYPE_COL_STATUS, &found));
    }
    if (!found) {
        OG_RETURN_IFERR(graph_dc_graph_has_child(session, SYS_GRAPH_LABEL_ID, graph.graph_id, OG_TRUE,
            SYS_GRAPH_LABEL_COL_STATUS, &found));
    }
    if (!found) {
        OG_RETURN_IFERR(graph_dc_graph_has_child(session, SYS_GRAPH_SEGMENT_ID, graph.graph_id, OG_FALSE, 0, &found));
    }
    if (!found) {
        OG_RETURN_IFERR(graph_dc_graph_has_child(session, SYS_GRAPH_INDEX_ID, graph.graph_id, OG_FALSE, 0, &found));
    }
    if (found) {
        graph_dc_close(session);
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "DROP GRAPH of a non-empty graph");
        return OG_ERROR;
    }
    if (graph_hide_then_drop_status(session, SYS_GRAPH_ID, graph.graph_id, -1, 0, SYS_GRAPH_COL_STATUS) != OG_SUCCESS) {
        graph_dc_close(session);
        return OG_ERROR;
    }
    graph_dc_close(session);
    return OG_SUCCESS;
}

static status_t graph_drop_type_table(knl_session_t *session, graph_ddl_def_t *def, const char *prefix, uint32 graph_id,
    uint32 type_id)
{
    char table_name[GRAPH_NAME_LEN];
    bool32 has_row = OG_FALSE;

    OG_RETURN_IFERR(graph_make_table_name(table_name, sizeof(table_name), prefix, graph_id, type_id));
    OG_RETURN_IFERR(graph_property_has_row(session, def, table_name, &has_row));
    if (has_row) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "DROP of a non-empty graph type");
        return OG_ERROR;
    }
    return graph_drop_property_table(session, def, table_name);
}

status_t knl_drop_vertex_type(knl_handle_t handle, graph_ddl_def_t *def)
{
    knl_session_t *session = (knl_session_t *)handle;
    graph_ref_t graph;
    graph_vertex_type_ref_t vertex;
    bool32 found = OG_FALSE;
    uint32 live_labels = 0;

    OG_RETURN_IFERR(graph_dc_open(session));
    OG_RETURN_IFERR(graph_require_graph(session, def->graph_name, &graph));
    OG_RETURN_IFERR(graph_require_writer(session, graph.graph_id));
    OG_RETURN_IFERR(graph_dc_find_vertex_type(session, graph.graph_id, def->object_name, OG_FALSE, &found, &vertex));
    if (!found) {
        graph_dc_close(session);
        OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "vertex type", def->object_name);
        return OG_ERROR;
    }
    OG_RETURN_IFERR(graph_dc_count_live_labels(session, graph.graph_id, vertex.vertex_type_id, &live_labels));
    if (live_labels > 0) {
        graph_dc_close(session);
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "DROP VERTEX TYPE while a label exists");
        return OG_ERROR;
    }
    OG_RETURN_IFERR(graph_dc_edge_uses_vertex(session, graph.graph_id, vertex.vertex_type_id, &found));
    if (found) {
        graph_dc_close(session);
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "DROP VERTEX TYPE while an edge type exists");
        return OG_ERROR;
    }
    if (graph_drop_type_table(session, def, "GVT", graph.graph_id, vertex.vertex_type_id) != OG_SUCCESS) {
        graph_dc_close(session);
        return OG_ERROR;
    }
    if (graph_hide_then_drop_status(session, SYS_GRAPH_VERTEX_TYPE_ID, graph.graph_id,
            (int32)SYS_GRAPH_VERTEX_TYPE_COL_VERTEX_TYPE_ID, vertex.vertex_type_id, SYS_GRAPH_VERTEX_TYPE_COL_STATUS) !=
            OG_SUCCESS ||
        graph_hide_then_drop_status(session, SYS_GRAPH_LABEL_ID, graph.graph_id, (int32)SYS_GRAPH_LABEL_COL_LABEL_ID,
            vertex.label_id, SYS_GRAPH_LABEL_COL_STATUS) != OG_SUCCESS) {
        graph_dc_close(session);
        return OG_ERROR;
    }
    graph_dc_close(session);
    return OG_SUCCESS;
}

status_t knl_drop_label(knl_handle_t handle, graph_ddl_def_t *def)
{
    knl_session_t *session = (knl_session_t *)handle;
    graph_ref_t graph;
    graph_label_ref_t label;
    bool32 found = OG_FALSE;

    OG_RETURN_IFERR(graph_dc_open(session));
    OG_RETURN_IFERR(graph_require_graph(session, def->graph_name, &graph));
    OG_RETURN_IFERR(graph_require_writer(session, graph.graph_id));
    OG_RETURN_IFERR(graph_dc_find_label(session, graph.graph_id, def->object_name, OG_FALSE, &found, &label));
    if (!found) {
        graph_dc_close(session);
        OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "label", def->object_name);
        return OG_ERROR;
    }
    if (label.role == GRAPH_LABEL_ROLE_TYPE) {
        graph_dc_close(session);
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "DROP LABEL of a vertex type label");
        return OG_ERROR;
    }
    if (graph_hide_then_drop_status(session, SYS_GRAPH_LABEL_ID, graph.graph_id, (int32)SYS_GRAPH_LABEL_COL_LABEL_ID,
            label.label_id, SYS_GRAPH_LABEL_COL_STATUS) != OG_SUCCESS) {
        graph_dc_close(session);
        return OG_ERROR;
    }
    graph_dc_close(session);
    return OG_SUCCESS;
}

status_t knl_drop_edge_type(knl_handle_t handle, graph_ddl_def_t *def)
{
    knl_session_t *session = (knl_session_t *)handle;
    graph_ref_t graph;
    graph_vertex_type_ref_t src;
    graph_vertex_type_ref_t dst;
    graph_edge_type_ref_t edges[GRAPH_EDGE_TYPE_CAP];
    uint32 edge_count = 0;
    uint32 match = OG_INVALID_ID32;
    uint32 i;
    bool32 found = OG_FALSE;

    OG_RETURN_IFERR(graph_dc_open(session));
    OG_RETURN_IFERR(graph_require_graph(session, def->graph_name, &graph));
    OG_RETURN_IFERR(graph_require_writer(session, graph.graph_id));
    OG_RETURN_IFERR(graph_dc_find_edge_types(session, graph.graph_id, def->object_name, OG_FALSE, edges,
        GRAPH_EDGE_TYPE_CAP, &edge_count));
    if (def->has_from_to) {
        OG_RETURN_IFERR(graph_dc_find_vertex_type(session, graph.graph_id, def->src_name, OG_FALSE, &found, &src));
        if (!found) {
            graph_dc_close(session);
            OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "vertex type", def->src_name);
            return OG_ERROR;
        }
        found = OG_FALSE;
        OG_RETURN_IFERR(graph_dc_find_vertex_type(session, graph.graph_id, def->dst_name, OG_FALSE, &found, &dst));
        if (!found) {
            graph_dc_close(session);
            OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "vertex type", def->dst_name);
            return OG_ERROR;
        }
        for (i = 0; i < edge_count; i++) {
            if (edges[i].src_vertex_type_id == src.vertex_type_id &&
                edges[i].dst_vertex_type_id == dst.vertex_type_id) {
                match = i;
                break;
            }
        }
    } else if (edge_count == 1) {
        match = 0;
    } else if (edge_count > 1) {
        graph_dc_close(session);
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "DROP EDGE TYPE without endpoints");
        return OG_ERROR;
    }
    if (match == OG_INVALID_ID32) {
        graph_dc_close(session);
        OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "edge type", def->object_name);
        return OG_ERROR;
    }
    if (graph_drop_type_table(session, def, "GET", graph.graph_id, edges[match].edge_type_id) != OG_SUCCESS) {
        graph_dc_close(session);
        return OG_ERROR;
    }
    if (graph_hide_then_drop_status(session, SYS_GRAPH_EDGE_TYPE_ID, graph.graph_id,
            (int32)SYS_GRAPH_EDGE_TYPE_COL_EDGE_TYPE_ID, edges[match].edge_type_id, SYS_GRAPH_EDGE_TYPE_COL_STATUS) !=
        OG_SUCCESS) {
        graph_dc_close(session);
        return OG_ERROR;
    }
    graph_dc_close(session);
    return OG_SUCCESS;
}

status_t knl_alter_edge_type(knl_handle_t handle, graph_ddl_def_t *def)
{
    knl_session_t *session = (knl_session_t *)handle;
    graph_ref_t graph;
    graph_edge_type_ref_t edges[GRAPH_EDGE_TYPE_CAP];
    uint32 edge_count = 0;
    knl_cursor_t *cursor = NULL;
    row_assist_t ra;
    uint32 columns[5] = {
        SYS_GRAPH_EDGE_TYPE_COL_PROMOTE_AT_DEGREE,
        SYS_GRAPH_EDGE_TYPE_COL_SHARD_POLICY,
        SYS_GRAPH_EDGE_TYPE_COL_MIN_SHARDS,
        SYS_GRAPH_EDGE_TYPE_COL_MAX_SHARDS,
        SYS_GRAPH_EDGE_TYPE_COL_TARGET_EDGES_PER_SHARD
    };
    uint32 values[5];
    uint32 i;
    uint32 updated = 0;

    if (def->shard_policy_set == 0 || def->shard_policy != 0) {
        OG_THROW_ERROR(ERR_CAPABILITY_NOT_SUPPORT, "SUPER NODE POLICY");
        return OG_ERROR;
    }
    if (def->promote_at_degree == 0 || def->min_shards < 2 || def->max_shards < def->min_shards ||
        def->target_edges_per_shard == 0) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "SUPER NODE POLICY");
        return OG_ERROR;
    }
    OG_RETURN_IFERR(graph_dc_open(session));
    OG_RETURN_IFERR(graph_require_graph(session, def->graph_name, &graph));
    OG_RETURN_IFERR(graph_require_writer(session, graph.graph_id));
    OG_RETURN_IFERR(graph_dc_find_edge_types(session, graph.graph_id, def->object_name, OG_FALSE, edges,
        GRAPH_EDGE_TYPE_CAP, &edge_count));
    if (edge_count == 0) {
        graph_dc_close(session);
        OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "edge type", def->object_name);
        return OG_ERROR;
    }
    values[0] = def->promote_at_degree;
    values[1] = def->shard_policy;
    values[2] = def->min_shards;
    values[3] = def->max_shards;
    values[4] = def->target_edges_per_shard;
    graph_lock_catalog(session);
    CM_SAVE_STACK(session->stack);
    cursor = knl_push_cursor(session);
    knl_open_sys_cursor(session, cursor, CURSOR_ACTION_UPDATE, SYS_GRAPH_EDGE_TYPE_ID, OG_INVALID_ID32);
    for (;;) {
        if (knl_fetch(session, cursor) != OG_SUCCESS) {
            CM_RESTORE_STACK(session->stack);
            graph_unlock_catalog(session);
            graph_dc_close(session);
            return OG_ERROR;
        }
        if (cursor->eof) {
            break;
        }
        if (*(uint32 *)CURSOR_COLUMN_DATA(cursor, SYS_GRAPH_EDGE_TYPE_COL_GRAPH_ID) != graph.graph_id) {
            continue;
        }
        if (*(uint32 *)CURSOR_COLUMN_DATA(cursor, SYS_GRAPH_EDGE_TYPE_COL_STATUS) == GRAPH_OBJ_DROPPED) {
            continue;
        }
        {
            text_t text;
            text.str = CURSOR_COLUMN_DATA(cursor, SYS_GRAPH_EDGE_TYPE_COL_NAME);
            text.len = CURSOR_COLUMN_SIZE(cursor, SYS_GRAPH_EDGE_TYPE_COL_NAME);
            if (text.len != strlen(def->object_name) ||
                memcmp(text.str, def->object_name, text.len) != 0) {
                continue;
            }
        }
        row_init(&ra, cursor->update_info.data, OG_MAX_ROW_SIZE, 5);
        cursor->update_info.count = 5;
        for (i = 0; i < 5; i++) {
            cursor->update_info.columns[i] = (uint16)columns[i];
            (void)row_put_uint32(&ra, values[i]);
        }
        cm_decode_row(cursor->update_info.data, cursor->update_info.offsets, cursor->update_info.lens, NULL);
        if (knl_internal_update(session, cursor) != OG_SUCCESS) {
            CM_RESTORE_STACK(session->stack);
            graph_unlock_catalog(session);
            graph_dc_close(session);
            return OG_ERROR;
        }
        updated++;
    }
    CM_RESTORE_STACK(session->stack);
    graph_unlock_catalog(session);
    graph_dc_close(session);
    if (updated == 0) {
        OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "edge type", def->object_name);
        return OG_ERROR;
    }
    return OG_SUCCESS;
}

status_t knl_use_graph(knl_handle_t handle, graph_ddl_def_t *def, uint32 *graph_id)
{
    knl_session_t *session = (knl_session_t *)handle;
    graph_ref_t graph;

    OG_RETURN_IFERR(graph_dc_open(session));
    if (graph_require_graph(session, def->graph_name, &graph) != OG_SUCCESS) {
        graph_dc_close(session);
        return OG_ERROR;
    }
    *graph_id = graph.graph_id;
    graph_dc_close(session);
    return OG_SUCCESS;
}
