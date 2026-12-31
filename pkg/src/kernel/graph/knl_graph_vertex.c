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
 * knl_graph_vertex.c
 *
 *
 * IDENTIFICATION
 * src/kernel/graph/knl_graph_vertex.c
 *
 * -------------------------------------------------------------------------
 */
#include "knl_graph_vertex.h"
#include "knl_graph_edge.h"
#include "knl_graph_inline.h"
#include "knl_graph_reclaim.h"

#include "knl_graph_segment_internal.h"
#include "knl_graph_route.h"
#include "knl_graph_redo.h"
#include "knl_graph_slot.h"
#include "knl_graph_dc.h"
#include "knl_database.h"
#include "knl_extern_table_defs.h"
#include "knl_dc.h"
#include "knl_session.h"
#include "knl_context.h"
#include "knl_interface.h"
#include "knl_table.h"
#include "knl_heap.h"
#include "knl_index.h"
#include "knl_undo.h"
#include "knl_tran.h"
#include "knl_lock.h"
#include "cm_row.h"
#include "cm_list.h"
#include "cm_error.h"
#include "cm_text.h"
#include "cm_spinlock.h"
#include "ddl_defs.h"
#include "dml_defs.h"
#include "xact_defs.h"
#include "dtc_dls.h"
#include "knl_buffer.h"
#include "knl_log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

typedef char graph_itl_width_ok[(sizeof(pcr_itl_t) == GRAPH_PCR_ITL_SIZE) ? 1 : -1];

#pragma pack(4)
typedef struct st_graph_vertex_seg_body {
    graph_page_identity_t identity;
    graph_segment_head_t head;
} graph_vertex_seg_body_t;
#pragma pack()

typedef struct st_graph_vertex_prefix {
    graph_page_identity_t identity;
    graph_vertex_page_header_t header;
} graph_vertex_prefix_t;

typedef struct st_graph_bind_slot {
    uint32 sid;
    char name[64];
    char value[1024];
    uint8 used;
} graph_bind_slot_t;

#define GRAPH_BIND_SLOTS 32
#define GRAPH_FIXED_PROP_COLS 3u

static graph_bind_slot_t g_graph_binds[GRAPH_BIND_SLOTS];
static spinlock_t g_vertex_alloc_lock = 0;
static uint32 g_index_ready_graph = 0;
static uint8 g_index_ready = 0;

#define GRAPH_SEG_CACHE 64
typedef struct st_graph_seg_cache {
    char name[GRAPH_NAME_LEN];
    uint32 partition;
    uint8 kind;
    uint8 used;
    graph_disk_seg_t seg;
} graph_seg_cache_t;
static graph_seg_cache_t g_seg_cache[GRAPH_SEG_CACHE];

static int graph_name_eq(const char *left, const char *right)
{
    if (left == NULL || right == NULL) {
        return 0;
    }
    while (*left != '\0' && *right != '\0') {
        unsigned char a = (unsigned char)*left;
        unsigned char b = (unsigned char)*right;
        if (a >= 'A' && a <= 'Z') {
            a = (unsigned char)(a + 32);
        }
        if (b >= 'A' && b <= 'Z') {
            b = (unsigned char)(b + 32);
        }
        if (a != b) {
            return 0;
        }
        left++;
        right++;
    }
    return *left == *right;
}

static void graph_copy_name(char *dst, uint32 cap, const char *src)
{
    uint32 i;

    if (dst == NULL || cap == 0) {
        return;
    }
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }
    for (i = 0; i + 1 < cap && src[i] != '\0'; i++) {
        dst[i] = src[i];
    }
    dst[i] = '\0';
}

static uint32 graph_hash_text(const char *text)
{
    uint32 hash = 2166136261u;

    if (text == NULL) {
        return 0;
    }
    while (*text != '\0') {
        hash ^= (uint8)*text;
        hash *= 16777619u;
        text++;
    }
    return hash;
}

static status_t graph_bind_put(uint32 sid, const char *name, const char *value)
{
    uint32 i;
    int free_slot = -1;

    if (name == NULL || name[0] == '\0' || value == NULL) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "graph bind");
        return OG_ERROR;
    }
    for (i = 0; i < GRAPH_BIND_SLOTS; i++) {
        if (g_graph_binds[i].used && g_graph_binds[i].sid == sid && graph_name_eq(g_graph_binds[i].name, name)) {
            graph_copy_name(g_graph_binds[i].value, sizeof(g_graph_binds[i].value), value);
            return OG_SUCCESS;
        }
        if (!g_graph_binds[i].used && free_slot < 0) {
            free_slot = (int)i;
        }
    }
    if (free_slot < 0) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "graph bind table full");
        return OG_ERROR;
    }
    g_graph_binds[free_slot].used = 1;
    g_graph_binds[free_slot].sid = sid;
    graph_copy_name(g_graph_binds[free_slot].name, sizeof(g_graph_binds[free_slot].name), name);
    graph_copy_name(g_graph_binds[free_slot].value, sizeof(g_graph_binds[free_slot].value), value);
    return OG_SUCCESS;
}

void graph_bind_clear(uint32 sid)
{
    uint32 i;

    for (i = 0; i < GRAPH_BIND_SLOTS; i++) {
        if (g_graph_binds[i].used && g_graph_binds[i].sid == sid) {
            g_graph_binds[i].used = 0;
        }
    }
}

status_t graph_bind_get(uint32 sid, const char *name, char *value, uint32 cap)
{
    uint32 i;

    for (i = 0; i < GRAPH_BIND_SLOTS; i++) {
        if (g_graph_binds[i].used && g_graph_binds[i].sid == sid && graph_name_eq(g_graph_binds[i].name, name)) {
            graph_copy_name(value, cap, g_graph_binds[i].value);
            return OG_SUCCESS;
        }
    }
    OG_THROW_ERROR(ERR_INVALID_PARAMETER, "graph bind");
    return OG_ERROR;
}

static status_t graph_resolve_values(knl_session_t *session, graph_ddl_def_t *def)
{
    uint32 i;

    for (i = 0; i < def->prop_count; i++) {
        if (def->props[i].value[0] != '$') {
            continue;
        }
        if (graph_bind_get(session->id, def->props[i].value + 1, def->props[i].value, GRAPH_PROP_VALUE_LEN) !=
            OG_SUCCESS) {
            return OG_ERROR;
        }
    }
    return OG_SUCCESS;
}

static const char *graph_prop_value(const graph_ddl_def_t *def, const char *name)
{
    uint32 i;

    for (i = 0; i < def->prop_count; i++) {
        if (graph_name_eq(def->props[i].name, name)) {
            return def->props[i].value;
        }
    }
    return NULL;
}

static status_t graph_pick_external(graph_ddl_def_t *def)
{
    const char *value = graph_prop_value(def, "id");

    if (value == NULL && def->prop_count > 0) {
        value = def->props[0].value;
    }
    if (value == NULL || value[0] == '\0') {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "external id");
        return OG_ERROR;
    }
    graph_copy_name(def->external_id, GRAPH_NAME_LEN, value);
    return OG_SUCCESS;
}

static status_t graph_load_meta(knl_session_t *session, graph_ddl_def_t *def, graph_ref_t *graph,
    graph_vertex_type_ref_t *type_ref, graph_label_ref_t *label)
{
    bool32 found = OG_FALSE;

    OG_RETURN_IFERR(graph_dc_open(session));
    if (graph_dc_find_graph(session, def->graph_name, OG_FALSE, &found, graph) != OG_SUCCESS) {
        graph_dc_close(session);
        return OG_ERROR;
    }
    if (!found) {
        graph_dc_close(session);
        OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "graph", def->graph_name);
        return OG_ERROR;
    }
    found = OG_FALSE;
    if (graph_dc_find_vertex_type(session, graph->graph_id, def->object_name, OG_FALSE, &found, type_ref) !=
        OG_SUCCESS) {
        graph_dc_close(session);
        return OG_ERROR;
    }
    if (!found) {
        graph_dc_close(session);
        OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "vertex type", def->object_name);
        return OG_ERROR;
    }
    found = OG_FALSE;
    if (graph_dc_find_label(session, graph->graph_id, def->object_name, OG_FALSE, &found, label) != OG_SUCCESS) {
        graph_dc_close(session);
        return OG_ERROR;
    }
    graph_dc_close(session);
    if (!found || label->common_ordinal >= GRAPH_COMMON_LABEL_LIMIT ||
        label->common_ordinal == GRAPH_COMMON_ORDINAL_NONE) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "vertex type label");
        return OG_ERROR;
    }
    if (type_ref->schema_layout_id > 0xFFFF || type_ref->property_table_id == 0 || graph->virtual_partitions == 0) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "vertex type");
        return OG_ERROR;
    }
    return OG_SUCCESS;
}

static uint16 graph_slot_size_of(const graph_ref_t *graph)
{
    if (graph->slot_size == 0) {
        return (uint16)sizeof(graph_vertex_slot_0_t);
    }
    return (uint16)graph->slot_size;
}

static status_t graph_make_table_name(char *buf, uint32 cap, const char *prefix, uint32 graph_id)
{
    int ret = snprintf_s(buf, cap, cap - 1, "%s_%u", prefix, graph_id);

    if (ret < 0) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "graph index table");
        return OG_ERROR;
    }
    return OG_SUCCESS;
}

static void graph_fill_column(knl_column_def_t *col, char *name, og_type_t datatype, uint16 size, uint32 col_id)
{
    errno_t err = memset_s(col, sizeof(knl_column_def_t), 0, sizeof(knl_column_def_t));
    knl_securec_check(err);
    col->name.str = name;
    col->name.len = (uint32)strlen(name);
    col->datatype = datatype;
    col->size = size;
    col->nullable = OG_FALSE;
    col->is_default_null = OG_TRUE;
    col->col_id = col_id;
}

static status_t graph_add_column(galist_t *columns, char *name, og_type_t datatype, uint16 size, uint32 col_id)
{
    knl_column_def_t *col = NULL;

    OG_RETURN_IFERR(cm_galist_new(columns, sizeof(knl_column_def_t), (void **)&col));
    graph_fill_column(col, name, datatype, size, col_id);
    return OG_SUCCESS;
}

static status_t graph_add_index_col(galist_t *columns, char *name)
{
    knl_index_col_def_t *col = NULL;

    OG_RETURN_IFERR(cm_galist_new(columns, sizeof(knl_index_col_def_t), (void **)&col));
    col->name.str = name;
    col->name.len = (uint32)strlen(name);
    col->mode = SORT_MODE_ASC;
    col->is_func = OG_FALSE;
    return OG_SUCCESS;
}

static status_t graph_create_indexed_table(knl_session_t *session, graph_ddl_def_t *def, const char *table_name,
    const char *index_name, uint32 kind, uint32 *uid, uint32 *oid)
{
    knl_table_def_t table_def;
    dc_user_t *user = NULL;
    drlatch_t *ddl_latch = &session->kernel->db.ddl_latch;
    table_t table;
    bool32 referenced = OG_FALSE;
    text_t schema;
    text_t name;
    char table_buf[GRAPH_NAME_LEN];
    errno_t err;
    status_t status;

    err = memset_s(&table_def, sizeof(table_def), 0, sizeof(table_def));
    knl_securec_check(err);
    err = memset_s(&table, sizeof(table), 0, sizeof(table));
    knl_securec_check(err);
    graph_copy_name(table_buf, sizeof(table_buf), table_name);
    cm_str2text(def->schema, &schema);
    cm_str2text(table_buf, &name);
    (void)index_name;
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
    /*
     * The unique index is created after this heap commits. Loading the new table to build an
     * index in the same transaction cannot see the SYS_TABLES row and reports that the table
     * does not exist.
     */
    if (kind == GRAPH_INDEX_KIND_IDMAP) {
        status = graph_add_column(&table_def.columns, "NAMESPACE_ID", OG_TYPE_INTEGER, 4, 0);
        if (status == OG_SUCCESS) {
            status = graph_add_column(&table_def.columns, "EXTERNAL_ID", OG_TYPE_VARCHAR, 128, 1);
        }
        if (status == OG_SUCCESS) {
            status = graph_add_column(&table_def.columns, "VID", OG_TYPE_BIGINT, 8, 2);
        }
    } else {
        status = graph_add_column(&table_def.columns, "LABEL_ID", OG_TYPE_INTEGER, 4, 0);
        if (status == OG_SUCCESS) {
            status = graph_add_column(&table_def.columns, "VPART", OG_TYPE_INTEGER, 4, 1);
        }
        if (status == OG_SUCCESS) {
            status = graph_add_column(&table_def.columns, "VID", OG_TYPE_BIGINT, 8, 2);
        }
    }
    if (status != OG_SUCCESS) {
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    if (knl_ddl_enabled(session, OG_FALSE) != OG_SUCCESS || dc_open_user(session, &table_def.schema, &user) != OG_SUCCESS) {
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
    *uid = table.desc.uid;
    *oid = table.desc.id;
    knl_commit(session);
    /* db_create_table leaves the dictionary entry unpublished. A name lookup waits until it is ready. */
    dc_ready(session, table.desc.uid, table.desc.id);
    return OG_SUCCESS;
}

static status_t graph_create_unique_index(knl_session_t *session, graph_ddl_def_t *def, const char *table_name,
    const char *index_name, uint32 kind)
{
    knl_index_def_t index_def;
    text_t schema;
    text_t table;
    text_t name;
    char table_buf[GRAPH_NAME_LEN];
    char index_buf[GRAPH_NAME_LEN];
    errno_t err;

    err = memset_s(&index_def, sizeof(index_def), 0, sizeof(index_def));
    knl_securec_check(err);
    graph_copy_name(table_buf, sizeof(table_buf), table_name);
    graph_copy_name(index_buf, sizeof(index_buf), index_name);
    cm_str2text(def->schema, &schema);
    cm_str2text(table_buf, &table);
    cm_str2text(index_buf, &name);
    index_def.user = schema;
    index_def.table = table;
    index_def.name = name;
    index_def.type = INDEX_TYPE_BTREE;
    index_def.unique = OG_TRUE;
    index_def.cr_mode = CR_PAGE;
    index_def.initrans = OG_INI_TRANS;
    index_def.pctfree = OG_PCT_FREE;
    CM_SAVE_STACK(session->stack);
    cm_galist_init(&index_def.columns, session->stack, cm_stack_alloc);
    if (kind == GRAPH_INDEX_KIND_IDMAP) {
        if (graph_add_index_col(&index_def.columns, "NAMESPACE_ID") != OG_SUCCESS ||
            graph_add_index_col(&index_def.columns, "EXTERNAL_ID") != OG_SUCCESS) {
            CM_RESTORE_STACK(session->stack);
            return OG_ERROR;
        }
    } else if (graph_add_index_col(&index_def.columns, "LABEL_ID") != OG_SUCCESS ||
        graph_add_index_col(&index_def.columns, "VPART") != OG_SUCCESS ||
        graph_add_index_col(&index_def.columns, "VID") != OG_SUCCESS) {
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    if (knl_create_index(session, NULL, &index_def) != OG_SUCCESS) {
        CM_RESTORE_STACK(session->stack);
        knl_rollback(session, NULL);
        return OG_ERROR;
    }
    CM_RESTORE_STACK(session->stack);
    return OG_SUCCESS;
}

static status_t graph_open_named(knl_session_t *session, graph_ddl_def_t *def, const char *table_name,
    knl_dictionary_t *dc, bool32 *found)
{
    text_t owner;
    text_t name;
    char buf[GRAPH_NAME_LEN];

    *found = OG_FALSE;
    graph_copy_name(buf, sizeof(buf), table_name);
    cm_str2text(def->schema, &owner);
    cm_str2text(buf, &name);
    if (knl_open_dc(session, &owner, &name, dc) != OG_SUCCESS) {
        cm_reset_error();
        return OG_SUCCESS;
    }
    *found = OG_TRUE;
    return OG_SUCCESS;
}

static status_t graph_index_registered(knl_session_t *session, uint32 graph_id, uint32 kind, bool32 *found)
{
    knl_cursor_t *cursor = NULL;

    *found = OG_FALSE;
    CM_SAVE_STACK(session->stack);
    cursor = knl_push_cursor(session);
    knl_open_sys_cursor(session, cursor, CURSOR_ACTION_SELECT, SYS_GRAPH_INDEX_ID, OG_INVALID_ID32);
    for (;;) {
        if (knl_fetch(session, cursor) != OG_SUCCESS) {
            CM_RESTORE_STACK(session->stack);
            return OG_ERROR;
        }
        if (cursor->eof) {
            break;
        }
        if (CURSOR_COLUMN_SIZE(cursor, SYS_GRAPH_INDEX_COL_GRAPH_ID) == sizeof(uint32) &&
            *(uint32 *)CURSOR_COLUMN_DATA(cursor, SYS_GRAPH_INDEX_COL_GRAPH_ID) == graph_id &&
            CURSOR_COLUMN_SIZE(cursor, SYS_GRAPH_INDEX_COL_INDEX_KIND) == sizeof(uint32) &&
            *(uint32 *)CURSOR_COLUMN_DATA(cursor, SYS_GRAPH_INDEX_COL_INDEX_KIND) == kind) {
            *found = OG_TRUE;
            break;
        }
    }
    CM_RESTORE_STACK(session->stack);
    return OG_SUCCESS;
}

static status_t graph_insert_index_catalog(knl_session_t *session, uint32 graph_id, uint32 kind, index_t *index)
{
    knl_cursor_t *cursor = NULL;
    row_assist_t ra;
    status_t status;
    bool32 found = OG_FALSE;

    OG_RETURN_IFERR(graph_index_registered(session, graph_id, kind, &found));
    if (found) {
        return OG_SUCCESS;
    }
    CM_SAVE_STACK(session->stack);
    cursor = knl_push_cursor(session);
    knl_open_sys_cursor(session, cursor, CURSOR_ACTION_INSERT, SYS_GRAPH_INDEX_ID, OG_INVALID_ID32);
    row_init(&ra, (char *)cursor->row, HEAP_MAX_ROW_SIZE(session), SYS_GRAPH_INDEX_COL_COUNT);
    status = row_put_uint32(&ra, graph_id);
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, kind);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, index->desc.space_id);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, index->desc.entry.file);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, index->desc.entry.page);
    }
    if (status != OG_SUCCESS || knl_internal_insert(session, cursor) != OG_SUCCESS) {
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    CM_RESTORE_STACK(session->stack);
    return OG_SUCCESS;
}

static status_t graph_ensure_one_index(knl_session_t *session, graph_ddl_def_t *def, uint32 graph_id, uint32 kind,
    const char *prefix)
{
    char table_name[GRAPH_NAME_LEN];
    char index_name[GRAPH_NAME_LEN];
    knl_dictionary_t dc;
    bool32 found = OG_FALSE;
    uint32 uid = 0;
    uint32 oid = 0;
    index_t *index = NULL;

    OG_RETURN_IFERR(graph_make_table_name(table_name, sizeof(table_name), prefix, graph_id));
    OG_RETURN_IFERR(graph_make_table_name(index_name, sizeof(index_name), prefix, graph_id));
    if (strlen(index_name) + 3 < sizeof(index_name)) {
        errno_t err = strcat_s(index_name, sizeof(index_name), "_UK");
        if (err != EOK) {
            OG_THROW_ERROR(ERR_SYSTEM_CALL, err);
            return OG_ERROR;
        }
    }
    OG_RETURN_IFERR(graph_open_named(session, def, table_name, &dc, &found));
    if (!found) {
        if (graph_create_indexed_table(session, def, table_name, index_name, kind, &uid, &oid) != OG_SUCCESS) {
            return OG_ERROR;
        }
        if (graph_open_named(session, def, table_name, &dc, &found) != OG_SUCCESS || !found) {
            OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "graph table", table_name);
            return OG_ERROR;
        }
    }
    if (DC_ENTITY(&dc) == NULL || DC_TABLE(&dc)->index_set.count == 0) {
        knl_close_dc(&dc);
        if (graph_create_unique_index(session, def, table_name, index_name, kind) != OG_SUCCESS) {
            return OG_ERROR;
        }
        if (graph_open_named(session, def, table_name, &dc, &found) != OG_SUCCESS || !found ||
            DC_ENTITY(&dc) == NULL || DC_TABLE(&dc)->index_set.count == 0) {
            if (found) {
                knl_close_dc(&dc);
            }
            OG_THROW_ERROR(ERR_INVALID_PARAMETER, "graph index");
            return OG_ERROR;
        }
    }
    index = DC_INDEX(&dc, 0);
    if (graph_insert_index_catalog(session, graph_id, kind, index) != OG_SUCCESS) {
        knl_close_dc(&dc);
        return OG_ERROR;
    }
    knl_close_dc(&dc);
    return OG_SUCCESS;
}

static status_t graph_ensure_indexes(knl_session_t *session, graph_ddl_def_t *def, uint32 graph_id)
{
    if (g_index_ready && g_index_ready_graph == graph_id) {
        return OG_SUCCESS;
    }
    OG_RETURN_IFERR(graph_ensure_one_index(session, def, graph_id, GRAPH_INDEX_KIND_IDMAP, "G_IDMAP"));
    OG_RETURN_IFERR(graph_ensure_one_index(session, def, graph_id, GRAPH_INDEX_KIND_LABEL, "G_LABEL"));
    g_index_ready = 1;
    g_index_ready_graph = graph_id;
    return OG_SUCCESS;
}

static status_t graph_open_cached(knl_session_t *session, graph_ddl_def_t *def, graph_disk_seg_t *seg, bool32 create)
{
    uint32 i;
    int free_slot = -1;

    for (i = 0; i < GRAPH_SEG_CACHE; i++) {
        if (!g_seg_cache[i].used) {
            if (free_slot < 0) {
                free_slot = (int)i;
            }
            continue;
        }
        if (g_seg_cache[i].partition == def->map_partition && g_seg_cache[i].kind == def->map_kind &&
            graph_name_eq(g_seg_cache[i].name, def->graph_name)) {
            *seg = g_seg_cache[i].seg;
            seg->session = session;
            seg->logical_extent = def->map_extent_no;
            return OG_SUCCESS;
        }
    }
    if (graph_open_segment(session, def, seg, create) != OG_SUCCESS) {
        return OG_ERROR;
    }
    if (free_slot >= 0) {
        g_seg_cache[free_slot].used = 1;
        g_seg_cache[free_slot].partition = def->map_partition;
        g_seg_cache[free_slot].kind = def->map_kind;
        graph_copy_name(g_seg_cache[free_slot].name, GRAPH_NAME_LEN, def->graph_name);
        g_seg_cache[free_slot].seg = *seg;
    }
    return OG_SUCCESS;
}

static status_t graph_open_table(knl_session_t *session, graph_ddl_def_t *def, const char *table_name,
    knl_dictionary_t *dc)
{
    bool32 found = OG_FALSE;

    OG_RETURN_IFERR(graph_open_named(session, def, table_name, dc, &found));
    if (!found) {
        OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "graph table", table_name);
        return OG_ERROR;
    }
    return OG_SUCCESS;
}

static int64 graph_cursor_i64(knl_cursor_t *cursor, uint32 id)
{
    uint32 size = CURSOR_COLUMN_SIZE(cursor, id);

    if (size == sizeof(int64)) {
        return *(int64 *)CURSOR_COLUMN_DATA(cursor, id);
    }
    if (size == sizeof(int32)) {
        return *(int32 *)CURSOR_COLUMN_DATA(cursor, id);
    }
    return 0;
}

static status_t graph_lookup_row(knl_session_t *session, knl_dictionary_t *dc, uint32 key0, const char *key1,
    int64 *vid, bool32 *found, uint64 query_scn)
{
    knl_cursor_t *cursor = NULL;
    index_t *index = NULL;
    uint32 key_len;

    *found = OG_FALSE;
    if (DC_TABLE(dc)->index_set.count == 0) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "graph index");
        return OG_ERROR;
    }
    index = DC_INDEX(dc, 0);
    if (query_scn == 0) {
        knl_set_session_scn(session, OG_INVALID_ID64);
    } else {
        knl_set_session_scn(session, query_scn);
    }
    CM_SAVE_STACK(session->stack);
    cursor = knl_push_cursor(session);
    cursor->action = CURSOR_ACTION_SELECT;
    cursor->scan_mode = SCAN_MODE_INDEX;
    cursor->index = index;
    cursor->index_slot = (uint8)index->desc.slot;
    knl_init_index_scan(cursor, OG_TRUE);
    if (knl_open_cursor(session, cursor, dc) != OG_SUCCESS) {
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    cursor->query_scn = session->query_scn;
    cursor->ssn = (session->rm == NULL) ? 1 : session->rm->ssn + 1;
    knl_init_index_scan(cursor, OG_TRUE);
    knl_set_scan_key(&index->desc, &cursor->scan_range.l_key, OG_TYPE_INTEGER, &key0, sizeof(uint32), 0);
    key_len = (uint32)strlen(key1);
    knl_set_scan_key(&index->desc, &cursor->scan_range.l_key, OG_TYPE_VARCHAR, key1, (uint16)key_len, 1);
    if (knl_fetch(session, cursor) != OG_SUCCESS) {
        knl_close_cursor(session, cursor);
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    if (!cursor->eof) {
        *vid = graph_cursor_i64(cursor, 2);
        *found = OG_TRUE;
    }
    knl_close_cursor(session, cursor);
    CM_RESTORE_STACK(session->stack);
    return OG_SUCCESS;
}

static status_t graph_put_typed(row_assist_t *ra, knl_column_t *column, const char *value)
{
    if (value == NULL) {
        return row_put_null(ra);
    }
    if (column->datatype == OG_TYPE_BIGINT) {
        return row_put_int64(ra, (int64)strtoll(value, NULL, 10));
    }
    if (column->datatype == OG_TYPE_INTEGER || column->datatype == OG_TYPE_UINT32) {
        return row_put_int32(ra, (int32)strtol(value, NULL, 10));
    }
    if (column->datatype == OG_TYPE_REAL || column->datatype == OG_TYPE_FLOAT) {
        return row_put_real(ra, strtod(value, NULL));
    }
    return row_put_str(ra, value);
}

static status_t graph_insert_property(knl_session_t *session, knl_dictionary_t *dc, graph_ddl_def_t *def, int64 vid,
    int32 generation, int32 layout, rowid_t *rowid)
{
    knl_cursor_t *cursor = NULL;
    row_assist_t ra;
    dc_entity_t *entity = DC_ENTITY(dc);
    uint32 i;
    status_t status = OG_SUCCESS;

    CM_SAVE_STACK(session->stack);
    cursor = knl_push_cursor(session);
    cursor->action = CURSOR_ACTION_INSERT;
    cursor->scan_mode = SCAN_MODE_TABLE_FULL;
    if (knl_open_cursor(session, cursor, dc) != OG_SUCCESS) {
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    row_init(&ra, (char *)cursor->row, HEAP_MAX_ROW_SIZE(session), entity->column_count);
    for (i = 0; status == OG_SUCCESS && i < entity->column_count; i++) {
        knl_column_t *column = DC_GET_COLUMN_PTR(entity, i);
        if (i == 0) {
            status = row_put_int64(&ra, vid);
        } else if (i == 1) {
            status = row_put_int32(&ra, generation);
        } else if (i == 2) {
            status = row_put_int32(&ra, layout);
        } else if (column != NULL && column->name != NULL) {
            status = graph_put_typed(&ra, column, graph_prop_value(def, column->name));
        } else {
            status = row_put_null(&ra);
        }
    }
    if (status != OG_SUCCESS || knl_internal_insert(session, cursor) != OG_SUCCESS) {
        knl_close_cursor(session, cursor);
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    *rowid = cursor->rowid;
    knl_close_cursor(session, cursor);
    CM_RESTORE_STACK(session->stack);
    return OG_SUCCESS;
}

static status_t graph_verify_property(knl_session_t *session, knl_dictionary_t *dc, rowid_t rowid, int64 vid,
    int32 generation)
{
    knl_cursor_t *cursor = NULL;
    bool32 found = OG_FALSE;
    int64 owner = 0;
    int32 stored_generation = 0;

    CM_SAVE_STACK(session->stack);
    cursor = knl_push_cursor(session);
    cursor->action = CURSOR_ACTION_SELECT;
    cursor->scan_mode = SCAN_MODE_ROWID;
    cursor->rowid = rowid;
    if (knl_open_cursor(session, cursor, dc) != OG_SUCCESS) {
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    /* Open copies the statement ssn. The row we just inserted carries that same ssn, and a current
     * read only keeps our own active row when the cursor ssn is newer. */
    cursor->isolevel = ISOLATION_CURR_COMMITTED;
    cursor->query_scn = DB_CURR_SCN(session);
    cursor->ssn = (session->rm == NULL) ? 1 : session->rm->ssn + 1;
    if (knl_fetch_by_rowid(session, cursor, &found) != OG_SUCCESS) {
        knl_close_cursor(session, cursor);
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    if (found) {
        owner = graph_cursor_i64(cursor, 0);
        stored_generation = (int32)graph_cursor_i64(cursor, 1);
    }
    knl_close_cursor(session, cursor);
    CM_RESTORE_STACK(session->stack);
    if (!found || owner != vid || stored_generation != generation) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "owner_id");
        return OG_ERROR;
    }
    return OG_SUCCESS;
}

static status_t graph_insert_idmap(knl_session_t *session, knl_dictionary_t *dc, uint32 namespace_id,
    const char *external_id, int64 vid)
{
    knl_cursor_t *cursor = NULL;
    row_assist_t ra;

    CM_SAVE_STACK(session->stack);
    cursor = knl_push_cursor(session);
    cursor->action = CURSOR_ACTION_INSERT;
    cursor->scan_mode = SCAN_MODE_TABLE_FULL;
    if (knl_open_cursor(session, cursor, dc) != OG_SUCCESS) {
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    row_init(&ra, (char *)cursor->row, HEAP_MAX_ROW_SIZE(session), 3);
    if (row_put_uint32(&ra, namespace_id) != OG_SUCCESS || row_put_str(&ra, external_id) != OG_SUCCESS ||
        row_put_int64(&ra, vid) != OG_SUCCESS || knl_internal_insert(session, cursor) != OG_SUCCESS) {
        knl_close_cursor(session, cursor);
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    knl_close_cursor(session, cursor);
    CM_RESTORE_STACK(session->stack);
    return OG_SUCCESS;
}

static status_t graph_insert_label_row(knl_session_t *session, knl_dictionary_t *dc, uint32 label_id, uint32 partition,
    int64 vid)
{
    knl_cursor_t *cursor = NULL;
    row_assist_t ra;

    CM_SAVE_STACK(session->stack);
    cursor = knl_push_cursor(session);
    cursor->action = CURSOR_ACTION_INSERT;
    cursor->scan_mode = SCAN_MODE_TABLE_FULL;
    if (knl_open_cursor(session, cursor, dc) != OG_SUCCESS) {
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    row_init(&ra, (char *)cursor->row, HEAP_MAX_ROW_SIZE(session), 3);
    if (row_put_uint32(&ra, label_id) != OG_SUCCESS || row_put_uint32(&ra, partition) != OG_SUCCESS ||
        row_put_int64(&ra, vid) != OG_SUCCESS || knl_internal_insert(session, cursor) != OG_SUCCESS) {
        knl_close_cursor(session, cursor);
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    knl_close_cursor(session, cursor);
    CM_RESTORE_STACK(session->stack);
    return OG_SUCCESS;
}

static status_t graph_read_prefix(knl_session_t *session, page_id_t page_id, graph_vertex_prefix_t *prefix,
    bool32 *formatted)
{
    *formatted = OG_FALSE;
    if (graph_read_bytes(session, page_id, PAGE_TYPE_GRAPH_VERTEX, prefix, sizeof(*prefix)) != OG_SUCCESS) {
        cm_reset_error();
        return OG_SUCCESS;
    }
    *formatted = (bool32)(prefix->header.vertex_format_version == GRAPH_FORMAT_VERSION_V1);
    return OG_SUCCESS;
}

static status_t graph_format_vertex_page(graph_disk_seg_t *seg, page_id_t page_id, uint32 logical, uint16 slot_size)
{
    uint32 page_size = DEFAULT_PAGE_SIZE(seg->session);
    uint8 *image = NULL;
    graph_page_identity_t identity;
    graph_vertex_page_header_t *header = NULL;
    uint32 body_size;
    errno_t ret;
    status_t status;

    if (PAGE_HEAD_SIZE != GRAPH_PAGE_HEAD_SIZE) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "graph page head");
        return OG_ERROR;
    }
    CM_SAVE_STACK(seg->session->stack);
    image = (uint8 *)cm_push(seg->session->stack, page_size);
    if (image == NULL) {
        CM_RESTORE_STACK(seg->session->stack);
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "graph page image");
        return OG_ERROR;
    }
    ret = memset_sp(&identity, sizeof(identity), 0, sizeof(identity));
    knl_securec_check(ret);
    identity.identity_version = 1;
    identity.identity_bytes = (uint8)sizeof(identity);
    identity.segment_kind = seg->kind;
    identity.graph_id = seg->graph_id;
    identity.segment_id = seg->segment_id;
    identity.logical_page_no = logical;
    identity.mapping_epoch = 1;
    identity.virtual_partition_id = seg->virtual_partition_id;
    identity.page_generation = 1;
    status = graph_slot_format(image, page_size, slot_size, GRAPH_VERTEX_ITL_CAPACITY, &identity);
    if (status != OG_SUCCESS) {
        cm_pop(seg->session->stack);
        CM_RESTORE_STACK(seg->session->stack);
        return OG_ERROR;
    }
    header = graph_slot_header(image, page_size);
    body_size = (uint32)header->slot_area_offset - PAGE_HEAD_SIZE;
    log_atomic_op_begin(seg->session);
    status = graph_format_logged(seg->session, seg->space, page_id, PAGE_TYPE_GRAPH_VERTEX, image + PAGE_HEAD_SIZE,
        body_size);
    log_atomic_op_end(seg->session);
    cm_pop(seg->session->stack);
    CM_RESTORE_STACK(seg->session->stack);
    return status;
}

static status_t graph_ensure_logical(graph_disk_seg_t *seg, uint32 logical, uint16 slot_size)
{
    page_id_t physical;
    uint8 level = 0;
    graph_vertex_prefix_t prefix;
    bool32 formatted = OG_FALSE;
    status_t status;

    seg->logical_extent = logical / graph_extent_page_count(seg);
    status = graph_resolve_page(seg, logical, &physical, &level);
    if (status != OG_SUCCESS) {
        cm_reset_error();
        if (graph_bind_extent(seg) != OG_SUCCESS || graph_resolve_page(seg, logical, &physical, &level) != OG_SUCCESS) {
            return OG_ERROR;
        }
    }
    if (graph_read_prefix(seg->session, physical, &prefix, &formatted) != OG_SUCCESS) {
        return OG_ERROR;
    }
    if (!formatted) {
        return graph_format_vertex_page(seg, physical, logical, slot_size);
    }
    return OG_SUCCESS;
}

static status_t graph_page_full(graph_disk_seg_t *seg, uint32 logical, int *full, uint16 *slots)
{
    page_id_t physical;
    uint8 level = 0;
    graph_vertex_prefix_t prefix;
    bool32 formatted = OG_FALSE;

    *full = 0;
    *slots = 0;
    if (graph_resolve_page(seg, logical, &physical, &level) != OG_SUCCESS) {
        return OG_ERROR;
    }
    if (graph_read_prefix(seg->session, physical, &prefix, &formatted) != OG_SUCCESS || !formatted) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "vertex page");
        return OG_ERROR;
    }
    *slots = prefix.header.slots_per_page;
    *full = (prefix.header.used_slots >= prefix.header.slots_per_page || prefix.header.free_hint == UINT16_MAX);
    return OG_SUCCESS;
}

static status_t graph_write_itl(knl_session_t *session, uint8 *page, uint32 page_size, page_id_t physical, uint8 itl_id)
{
    graph_vertex_page_header_t *header = graph_slot_header(page, page_size);
    pcr_itl_t *itl = NULL;
    pcr_itl_t before_itl;
    undo_rowid_t undo_rid;
    undo_data_t undo;
    undo_graph_update_t head;
    uint8 undo_buf[sizeof(undo_graph_update_t) + sizeof(pcr_itl_t)];
    uint8 before_count;
    uint32 at;

    if (header == NULL || itl_id >= header->itl_capacity) {
        return OG_ERROR;
    }
    at = (uint32)header->itl_offset + (uint32)itl_id * sizeof(pcr_itl_t);
    if (at + sizeof(pcr_itl_t) > page_size) {
        return OG_ERROR;
    }
    itl = (pcr_itl_t *)(page + at);
    before_itl = *itl;
    before_count = header->itl_count;
    undo_rid = UNDO_GET_PAGE_INFO(session, OG_TRUE)->undo_rid;
    head.offset = (uint16)at;
    head.size = (uint16)sizeof(before_itl);
    (void)memcpy(undo_buf, &head, sizeof(head));
    (void)memcpy(undo_buf + sizeof(head), &before_itl, sizeof(before_itl));
    (void)memset(&undo, 0, sizeof(undo));
    undo.type = UNDO_GRAPH_UPDATE_BYTES;
    undo.size = (uint32)sizeof(head) + sizeof(before_itl);
    undo.data = (char *)undo_buf;
    undo.ssn = session->rm->ssn;
    SET_ROWID_PAGE(&undo.rowid, physical);
    undo_write(session, &undo, OG_TRUE, OG_FALSE);
    if (before_count <= itl_id) {
        uint8 count_buf[sizeof(undo_graph_update_t) + 1];
        head.offset = (uint16)((uint8 *)&header->itl_count - page);
        head.size = 1;
        (void)memcpy(count_buf, &head, sizeof(head));
        count_buf[sizeof(head)] = before_count;
        undo.size = (uint32)sizeof(head) + 1;
        undo.data = (char *)count_buf;
        undo_write(session, &undo, OG_TRUE, OG_FALSE);
    }
    *itl = g_init_pcr_itl;
    tx_init_pcr_itl(session, itl, &undo_rid, session->rm->xid, session->rm->ssn);
    if (header->itl_count <= itl_id) {
        header->itl_count = (uint8)(itl_id + 1);
    }
    return OG_SUCCESS;
}

static void graph_log_page_bytes(knl_session_t *session, page_id_t page_id, uint16 offset, const void *data,
    uint16 size)
{
    rd_graph_update_bytes_t redo;
    char buf[sizeof(rd_graph_update_bytes_t) + sizeof(pcr_itl_t)];
    errno_t ret;

    if (size == 0 || size > sizeof(pcr_itl_t)) {
        return;
    }
    ret = memset_sp(&redo, sizeof(redo), 0, sizeof(redo));
    knl_securec_check(ret);
    redo.page_id = page_id;
    redo.offset = offset;
    redo.size = size;
    ret = memcpy_sp(buf, sizeof(buf), &redo, sizeof(redo));
    knl_securec_check(ret);
    ret = memcpy_sp(buf + sizeof(redo), size, data, size);
    knl_securec_check(ret);
    log_put(session, RD_GRAPH_UPDATE_BYTES, buf, (uint32)sizeof(redo) + size, LOG_ENTRY_FLAG_NONE);
}

static int graph_itl_ended(knl_session_t *session, pcr_itl_t *itl, txn_info_t *info)
{
    if (itl == NULL || !itl->is_active) {
        return itl != NULL && !itl->is_active;
    }
    tx_get_pcr_itl_info(session, OG_FALSE, itl, info);
    return info->status == (uint8)XACT_END;
}

static void graph_clean_vertex_itl(knl_session_t *session, uint8 *page, page_id_t physical,
    graph_vertex_page_header_t *header, uint8 itl_id, const txn_info_t *info)
{
    pcr_itl_t *itl = (pcr_itl_t *)(page + header->itl_offset + (uint32)itl_id * sizeof(pcr_itl_t));
    uint16 offset = (uint16)(header->itl_offset + (uint32)itl_id * sizeof(pcr_itl_t));

    if (!itl->is_active) {
        return;
    }
    itl->scn = info->scn;
    itl->is_owscn = (uint16)info->is_owscn;
    itl->is_active = 0;
    graph_log_page_bytes(session, physical, offset, itl, (uint16)sizeof(pcr_itl_t));
}

static void graph_detach_vertex_itl(knl_session_t *session, uint8 *page, uint32 page_size, page_id_t physical,
    graph_vertex_page_header_t *header, uint8 itl_id)
{
    uint16 slot_id;

    for (slot_id = 0; slot_id < header->slots_per_page; slot_id++) {
        graph_vertex_slot_0_t *slot = (graph_vertex_slot_0_t *)graph_slot_bytes(page, page_size, slot_id);
        uint16 offset;

        if (slot == NULL || (slot->meta.flags & GRAPH_VERTEX_FLAG_ALLOCATED) == 0 || slot->meta.itl_id != itl_id) {
            continue;
        }
        slot->meta.itl_id = GRAPH_ITL_DETACHED;
        offset = (uint16)((uint8 *)&slot->meta.itl_id - page);
        graph_log_page_bytes(session, physical, offset, &slot->meta.itl_id, 1);
    }
}

static status_t graph_choose_itl(knl_session_t *session, uint8 *page, uint32 page_size, page_id_t physical,
    uint8 *itl_id)
{
    graph_vertex_page_header_t *header = graph_slot_header(page, page_size);
    uint8 i;
    uint8 reuse = 0xFF;
    txn_info_t info;

    if (header == NULL || session->rm == NULL) {
        return OG_ERROR;
    }
    for (i = 0; i < header->itl_count; i++) {
        pcr_itl_t *itl = (pcr_itl_t *)(page + header->itl_offset + (uint32)i * sizeof(pcr_itl_t));
        if (itl->is_active && itl->xid.value == session->rm->xid.value) {
            *itl_id = i;
            return OG_SUCCESS;
        }
    }
    for (i = 0; i < header->itl_count; i++) {
        pcr_itl_t *itl = (pcr_itl_t *)(page + header->itl_offset + (uint32)i * sizeof(pcr_itl_t));
        if (graph_itl_ended(session, itl, &info)) {
            graph_clean_vertex_itl(session, page, physical, header, i, &info);
            if (reuse == 0xFF) {
                reuse = i;
            }
        }
    }
    if (header->itl_count < header->itl_capacity) {
        *itl_id = header->itl_count;
        return OG_SUCCESS;
    }
    if (reuse == 0xFF) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "vertex itl");
        return OG_ERROR;
    }
    graph_detach_vertex_itl(session, page, page_size, physical, header, reuse);
    *itl_id = reuse;
    return OG_SUCCESS;
}

status_t graph_vertex_prepare_itl(knl_handle_t handle, page_id_t physical, uint8 *itl_id)
{
    knl_session_t *session = (knl_session_t *)handle;
    uint32 page_size = DEFAULT_PAGE_SIZE(session);

    if (itl_id == NULL) {
        return OG_ERROR;
    }
    if (session->rm->txn == NULL && tx_begin(session) != OG_SUCCESS) {
        return OG_ERROR;
    }
    if (undo_multi_prepare(session, 2, 64 + (uint32)sizeof(pcr_itl_t), OG_TRUE, OG_FALSE) != OG_SUCCESS) {
        return OG_ERROR;
    }
    log_atomic_op_begin(session);
    buf_enter_page(session, physical, LATCH_MODE_X, ENTER_PAGE_NORMAL);
    if (CURR_PAGE(session) == NULL || ((page_head_t *)CURR_PAGE(session))->type != PAGE_TYPE_GRAPH_VERTEX ||
        graph_choose_itl(session, (uint8 *)CURR_PAGE(session), page_size, physical, itl_id) != OG_SUCCESS ||
        graph_write_itl(session, (uint8 *)CURR_PAGE(session), page_size, physical, *itl_id) != OG_SUCCESS) {
        buf_leave_page(session, OG_FALSE);
        log_atomic_op_end(session);
        return OG_ERROR;
    }
    {
        graph_vertex_page_header_t *header = graph_slot_header((uint8 *)CURR_PAGE(session), page_size);
        uint16 offset = (uint16)(header->itl_offset + (uint32)(*itl_id) * sizeof(pcr_itl_t));
        graph_log_page_bytes(session, physical, offset,
            (uint8 *)CURR_PAGE(session) + offset, (uint16)sizeof(pcr_itl_t));
        graph_log_page_bytes(session, physical, (uint16)((uint8 *)&header->itl_count - (uint8 *)CURR_PAGE(session)),
            &header->itl_count, 1);
    }
    buf_leave_page(session, OG_TRUE);
    log_atomic_op_end(session);
    return log_flush(session, NULL, NULL, NULL, NULL);
}

static status_t graph_alloc_logged(graph_disk_seg_t *seg, uint32 logical, uint32 label_set_id, uint16 schema_layout_id,
    uint16 *slot_id, page_id_t *physical)
{
    knl_session_t *session = seg->session;
    uint8 level = 0;
    uint8 itl_id = 0;
    uint32 page_size = DEFAULT_PAGE_SIZE(session);
    undo_data_t undo;
    undo_graph_alloc_t undo_head;
    rd_graph_alloc_slot_t redo;
    graph_vertex_page_header_t *header = NULL;
    uint8 *slot = NULL;
    uint8 *before = NULL;
    char *redo_buf = NULL;
    uint32 redo_bytes;
    errno_t ret;
    status_t status;

    if (graph_resolve_page(seg, logical, physical, &level) != OG_SUCCESS) {
        return OG_ERROR;
    }
    if (session->rm->txn == NULL && tx_begin(session) != OG_SUCCESS) {
        return OG_ERROR;
    }
    /* undo_prepare allocates an undo page in its own atomic op when the current page is full. */
    if (undo_multi_prepare(session, 3, (uint32)sizeof(undo_head) + 128 + (uint32)sizeof(pcr_itl_t), OG_TRUE,
            OG_FALSE) != OG_SUCCESS) {
        return OG_ERROR;
    }
    log_atomic_op_begin(session);
    buf_enter_page(session, *physical, LATCH_MODE_X, ENTER_PAGE_NORMAL);
    if (CURR_PAGE(session) == NULL || ((page_head_t *)CURR_PAGE(session))->type != PAGE_TYPE_GRAPH_VERTEX) {
        buf_leave_page(session, OG_FALSE);
        log_atomic_op_end(session);
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "vertex page");
        return OG_ERROR;
    }
    if (graph_choose_itl(session, (uint8 *)CURR_PAGE(session), page_size, *physical, &itl_id) != OG_SUCCESS ||
        graph_slot_alloc((uint8 *)CURR_PAGE(session), page_size, slot_id, itl_id, label_set_id, schema_layout_id) !=
            OG_SUCCESS) {
        buf_leave_page(session, OG_FALSE);
        log_atomic_op_end(session);
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "vertex slot");
        return OG_ERROR;
    }
    header = graph_slot_header((uint8 *)CURR_PAGE(session), page_size);
    slot = graph_slot_bytes((uint8 *)CURR_PAGE(session), page_size, *slot_id);
    before = (uint8 *)cm_push(session->stack, header->slot_size + (uint32)sizeof(undo_head));
    if (before == NULL || slot == NULL) {
        buf_leave_page(session, OG_TRUE);
        log_atomic_op_end(session);
        return OG_ERROR;
    }
    ret = memset_sp(before, header->slot_size + (uint32)sizeof(undo_head), 0,
        header->slot_size + (uint32)sizeof(undo_head));
    knl_securec_check(ret);
    undo_head.slot_id = *slot_id;
    undo_head.slot_size = header->slot_size;
    undo_head.before_size = header->slot_size;
    undo_head.reserved = 0;
    ret = memcpy_sp(before, sizeof(undo_head), &undo_head, sizeof(undo_head));
    knl_securec_check(ret);
    ret = memset_sp(&undo, sizeof(undo), 0, sizeof(undo));
    knl_securec_check(ret);
    undo.type = UNDO_GRAPH_ALLOC_SLOT;
    undo.size = (uint32)sizeof(undo_head) + header->slot_size;
    undo.data = (char *)before;
    undo.ssn = session->rm->ssn;
    SET_ROWID_PAGE(&undo.rowid, *physical);
    undo.rowid.slot = *slot_id;
    status = graph_write_itl(session, (uint8 *)CURR_PAGE(session), page_size, *physical, itl_id);
    if (status == OG_SUCCESS) {
        undo_write(session, &undo, OG_TRUE, OG_FALSE);
    }
    if (status != OG_SUCCESS) {
        cm_pop(session->stack);
        buf_leave_page(session, OG_TRUE);
        log_atomic_op_end(session);
        return OG_ERROR;
    }
    ret = memset_sp(&redo, sizeof(redo), 0, sizeof(redo));
    knl_securec_check(ret);
    redo.page_id = *physical;
    redo.slot_id = *slot_id;
    redo.free_hint = header->free_hint;
    redo.used_slots = header->used_slots;
    redo.slot_size = header->slot_size;
    redo.itl_id = itl_id;
    redo.itl_count = header->itl_count;
    redo.itl_bytes = (uint16)sizeof(pcr_itl_t);
    redo_bytes = (uint32)sizeof(redo) + sizeof(pcr_itl_t) + header->slot_size;
    redo_buf = (char *)cm_push(session->stack, redo_bytes);
    if (redo_buf == NULL) {
        cm_pop(session->stack);
        buf_leave_page(session, OG_TRUE);
        log_atomic_op_end(session);
        return OG_ERROR;
    }
    ret = memcpy_sp(redo_buf, redo_bytes, &redo, sizeof(redo));
    knl_securec_check(ret);
    ret = memcpy_sp(redo_buf + sizeof(redo), sizeof(pcr_itl_t),
        (uint8 *)CURR_PAGE(session) + header->itl_offset + (uint32)itl_id * sizeof(pcr_itl_t), sizeof(pcr_itl_t));
    knl_securec_check(ret);
    ret = memcpy_sp(redo_buf + sizeof(redo) + sizeof(pcr_itl_t), header->slot_size, slot, header->slot_size);
    knl_securec_check(ret);
    log_put(session, RD_GRAPH_ALLOC_SLOT, redo_buf, redo_bytes, LOG_ENTRY_FLAG_NONE);
    if (header->free_hint == UINT16_MAX) {
        OG_LOG_RUN_INF("GRAPH_VERTEX_PAGE full=1 hint=65535 logical=%u used=%u slots=%u", logical,
            (uint32)header->used_slots, (uint32)header->slots_per_page);
    }
    cm_pop(session->stack);
    cm_pop(session->stack);
    buf_leave_page(session, OG_TRUE);
    log_atomic_op_end(session);
    if (log_flush(session, NULL, NULL, NULL, NULL) != OG_SUCCESS) {
        return OG_ERROR;
    }
    graph_maybe_crash(session, "slot");
    return OG_SUCCESS;
}

static status_t graph_patch_rowid(knl_session_t *session, page_id_t physical, uint16 slot_id, rowid_t property_rowid)
{
    uint32 page_size = DEFAULT_PAGE_SIZE(session);
    graph_vertex_page_header_t *header = NULL;
    graph_vertex_slot_0_t *slot = NULL;
    undo_data_t undo;
    undo_graph_update_t undo_head;
    rd_graph_update_bytes_t redo;
    uint8 before[sizeof(undo_graph_update_t) + 24];
    uint8 after[24];
    char redo_buf[sizeof(rd_graph_update_bytes_t) + 24];
    uint16 offset;
    errno_t ret;

    if (session->rm->txn == NULL && tx_begin(session) != OG_SUCCESS) {
        return OG_ERROR;
    }
    if (undo_prepare(session, (uint32)sizeof(before), OG_TRUE, OG_FALSE) != OG_SUCCESS) {
        return OG_ERROR;
    }
    log_atomic_op_begin(session);
    buf_enter_page(session, physical, LATCH_MODE_X, ENTER_PAGE_NORMAL);
    header = graph_slot_header((uint8 *)CURR_PAGE(session), page_size);
    slot = (graph_vertex_slot_0_t *)graph_slot_bytes((uint8 *)CURR_PAGE(session), page_size, slot_id);
    if (header == NULL || slot == NULL) {
        buf_leave_page(session, OG_FALSE);
        log_atomic_op_end(session);
        return OG_ERROR;
    }
    offset = (uint16)((uint8 *)slot - (uint8 *)CURR_PAGE(session));
    ret = memcpy_sp(after, sizeof(after), slot, 24);
    knl_securec_check(ret);
    undo_head.offset = offset;
    undo_head.size = 24;
    ret = memcpy_sp(before, sizeof(before), &undo_head, sizeof(undo_head));
    knl_securec_check(ret);
    ret = memcpy_sp(before + sizeof(undo_head), 24, slot, 24);
    knl_securec_check(ret);
    slot->property_rowid = property_rowid;
    slot->meta.flags = (uint16)(slot->meta.flags | GRAPH_VERTEX_FLAG_HAS_PROPERTY_ROW);
    ret = memcpy_sp(after, sizeof(after), slot, 24);
    knl_securec_check(ret);
    ret = memset_sp(&undo, sizeof(undo), 0, sizeof(undo));
    knl_securec_check(ret);
    undo.type = UNDO_GRAPH_UPDATE_BYTES;
    undo.size = (uint32)sizeof(undo_head) + 24;
    undo.data = (char *)before;
    undo.ssn = session->rm->ssn;
    SET_ROWID_PAGE(&undo.rowid, physical);
    undo.rowid.slot = slot_id;
    undo_write(session, &undo, OG_TRUE, OG_FALSE);
    ret = memset_sp(&redo, sizeof(redo), 0, sizeof(redo));
    knl_securec_check(ret);
    redo.page_id = physical;
    redo.offset = offset;
    redo.size = 24;
    ret = memcpy_sp(redo_buf, sizeof(redo_buf), &redo, sizeof(redo));
    knl_securec_check(ret);
    ret = memcpy_sp(redo_buf + sizeof(redo), 24, after, 24);
    knl_securec_check(ret);
    log_put(session, RD_GRAPH_UPDATE_BYTES, redo_buf, (uint32)sizeof(redo) + 24, LOG_ENTRY_FLAG_NONE);
    buf_leave_page(session, OG_TRUE);
    log_atomic_op_end(session);
    return log_flush(session, NULL, NULL, NULL, NULL);
}

static status_t graph_alloc_vertex_slot(graph_disk_seg_t *seg, uint16 slot_size, uint32 label_set_id,
    uint16 schema_layout_id, uint32 *logical, uint16 *slot_id, page_id_t *physical, graph_vid_t *vid)
{
    graph_vertex_seg_body_t body;
    uint32 hwm;
    uint32 sequence = 0;
    int full = 0;
    uint16 slots = 0;
    uint16 partition = seg->virtual_partition_id;

    if (graph_read_bytes(seg->session, seg->entry, PAGE_TYPE_GRAPH_SEG_HEAD, &body, sizeof(body)) != OG_SUCCESS) {
        return OG_ERROR;
    }
    hwm = body.head.next_logical_page_no;
    if (hwm == 0) {
        if (graph_ensure_logical(seg, 0, slot_size) != OG_SUCCESS ||
            graph_segment_set_hwm(seg, 1, slot_size, 0, GRAPH_VERTEX_ITL_CAPACITY) != OG_SUCCESS) {
            return OG_ERROR;
        }
        if (log_flush(seg->session, NULL, NULL, NULL, NULL) != OG_SUCCESS) {
            return OG_ERROR;
        }
        *logical = 0;
    } else {
        if (graph_ensure_logical(seg, hwm - 1, slot_size) != OG_SUCCESS ||
            graph_page_full(seg, hwm - 1, &full, &slots) != OG_SUCCESS) {
            return OG_ERROR;
        }
        if (full) {
            if (graph_ensure_logical(seg, hwm, slot_size) != OG_SUCCESS ||
                graph_segment_set_hwm(seg, hwm + 1, slot_size, slots, GRAPH_VERTEX_ITL_CAPACITY) != OG_SUCCESS ||
                log_flush(seg->session, NULL, NULL, NULL, NULL) != OG_SUCCESS) {
                return OG_ERROR;
            }
            *logical = hwm;
        } else {
            *logical = hwm - 1;
        }
    }
    if (graph_page_full(seg, *logical, &full, &slots) != OG_SUCCESS) {
        return OG_ERROR;
    }
    if (graph_vertex_sequence_make(*logical, slots == 0 ? 1 : slots, 0, &sequence) != OG_SUCCESS) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "vertex sequence");
        return OG_ERROR;
    }
    if (graph_alloc_logged(seg, *logical, label_set_id, schema_layout_id, slot_id, physical) != OG_SUCCESS) {
        return OG_ERROR;
    }
    if (graph_vertex_sequence_make(*logical, slots == 0 ? 1 : slots, *slot_id, &sequence) != OG_SUCCESS ||
        graph_make_vid(partition, sequence, 1, vid) != OG_SUCCESS) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "vertex id");
        return OG_ERROR;
    }
    return OG_SUCCESS;
}

static int graph_itl_visible(knl_session_t *session, pcr_itl_t *itl, uint64 query_scn)
{
    txn_info_t info;

    tx_get_pcr_itl_info(session, OG_FALSE, itl, &info);
    if (info.status == XACT_BEGIN || info.status == XACT_PHASE1) {
        return session->rm != NULL && info.xid.value == session->rm->xid.value;
    }
    if (info.status != XACT_END) {
        return 0;
    }
    if (info.scn > query_scn) {
        return 0;
    }
    return 1;
}

static status_t graph_read_user_prop(knl_session_t *session, const char *schema, uint32 property_table_id,
    rowid_t rowid, const char *prop_name, char *out, uint32 cap)
{
    knl_dictionary_t dc;
    knl_cursor_t *cursor = NULL;
    dc_entity_t *entity = NULL;
    dc_user_t *user = NULL;
    text_t owner;
    bool32 found = OG_FALSE;
    uint32 uid;
    uint32 i;
    char schema_buf[GRAPH_SCHEMA_LEN];

    out[0] = '\0';
    if (prop_name == NULL || prop_name[0] == '\0' || property_table_id == 0 || IS_INVALID_ROWID(rowid)) {
        return OG_SUCCESS;
    }
    graph_copy_name(schema_buf, sizeof(schema_buf), schema);
    cm_str2text(schema_buf, &owner);
    uid = session->uid;
    if (schema_buf[0] != '\0' && dc_open_user(session, &owner, &user) == OG_SUCCESS && user != NULL) {
        uid = user->desc.id;
    }
    if (knl_open_dc_by_id(session, uid, property_table_id, &dc, OG_FALSE) != OG_SUCCESS) {
        cm_reset_error();
        return OG_SUCCESS;
    }
    entity = DC_ENTITY(&dc);
    CM_SAVE_STACK(session->stack);
    cursor = knl_push_cursor(session);
    cursor->action = CURSOR_ACTION_SELECT;
    cursor->scan_mode = SCAN_MODE_ROWID;
    cursor->rowid = rowid;
    if (knl_open_cursor(session, cursor, &dc) != OG_SUCCESS) {
        knl_close_cursor(session, cursor);
        CM_RESTORE_STACK(session->stack);
        knl_close_dc(&dc);
        return OG_ERROR;
    }
    cursor->isolevel = ISOLATION_READ_COMMITTED;
    cursor->query_scn = session->query_scn;
    cursor->ssn = (session->rm == NULL) ? 1 : session->rm->ssn + 1;
    if (knl_fetch_by_rowid(session, cursor, &found) != OG_SUCCESS) {
        knl_close_cursor(session, cursor);
        CM_RESTORE_STACK(session->stack);
        knl_close_dc(&dc);
        return OG_ERROR;
    }
    if (found) {
        for (i = GRAPH_FIXED_PROP_COLS; i < entity->column_count; i++) {
            knl_column_t *column = DC_GET_COLUMN_PTR(entity, i);
            uint32 size;
            if (column == NULL || column->name == NULL || !graph_name_eq(column->name, prop_name)) {
                continue;
            }
            size = CURSOR_COLUMN_SIZE(cursor, i);
            if (size != OG_NULL_VALUE_LEN && size > 0) {
                graph_copy_name(out, cap, "");
                if (size >= cap) {
                    size = cap - 1;
                }
                if (memcpy_sp(out, cap, CURSOR_COLUMN_DATA(cursor, i), size) != EOK) {
                    out[0] = '\0';
                } else {
                    out[size] = '\0';
                }
            }
            break;
        }
    }
    knl_close_cursor(session, cursor);
    CM_RESTORE_STACK(session->stack);
    knl_close_dc(&dc);
    return OG_SUCCESS;
}

status_t graph_get_vertex(knl_handle_t handle, const char *graph_name, graph_vid_t vid, uint64 query_scn,
    const char *return_prop, graph_vertex_view_t *view)
{
    knl_session_t *session = (knl_session_t *)handle;
    graph_vid_fields_t fields;
    graph_ddl_def_t def;
    graph_disk_seg_t seg;
    page_id_t physical;
    uint8 level = 0;
    uint32 page_size;
    graph_vertex_slot_0_t *slot = NULL;
    graph_vertex_page_header_t *header = NULL;
    pcr_itl_t *itl = NULL;
    errno_t ret;

    if (view == NULL) {
        return OG_ERROR;
    }
    ret = memset_sp(view, sizeof(*view), 0, sizeof(*view));
    knl_securec_check(ret);
    if (graph_decode_vid(vid, &fields) != OG_SUCCESS) {
        return OG_SUCCESS;
    }
    {
        graph_ref_t graph;
        bool32 found = OG_FALSE;
        if (graph_dc_find_graph(session, graph_name, OG_FALSE, &found, &graph) == OG_SUCCESS && found &&
            graph_require_readable(session, graph.graph_id, fields.virtual_partition_id) != OG_SUCCESS) {
            return OG_ERROR;
        }
    }
    ret = memset_sp(&def, sizeof(def), 0, sizeof(def));
    knl_securec_check(ret);
    graph_copy_name(def.graph_name, GRAPH_NAME_LEN, graph_name);
    def.map_partition = fields.virtual_partition_id;
    def.map_kind = GRAPH_SEG_VERTEX;
    if (graph_open_segment(session, &def, &seg, OG_FALSE) != OG_SUCCESS) {
        cm_reset_error();
        return OG_SUCCESS;
    }
    view->partition = fields.virtual_partition_id;
    {
        graph_vertex_prefix_t prefix;
        bool32 formatted = OG_FALSE;
        uint16 slots;
        graph_vertex_seg_body_t seg_body;
        uint32 hwm_page = 0;

        if (graph_read_bytes(session, seg.entry, PAGE_TYPE_GRAPH_SEG_HEAD, &seg_body, sizeof(seg_body)) == OG_SUCCESS &&
            seg_body.head.next_logical_page_no > 0) {
            hwm_page = seg_body.head.next_logical_page_no - 1;
        }
        if (graph_resolve_page(&seg, hwm_page, &physical, &level) != OG_SUCCESS) {
            cm_reset_error();
            return OG_SUCCESS;
        }
        if (graph_read_prefix(session, physical, &prefix, &formatted) != OG_SUCCESS || !formatted ||
            prefix.header.slots_per_page == 0) {
            return OG_SUCCESS;
        }
        slots = prefix.header.slots_per_page;
        if (graph_vertex_sequence_split(fields.local_sequence, slots, &view->logical_page, &view->slot_id) !=
            OG_SUCCESS) {
            return OG_SUCCESS;
        }
        if (view->logical_page != hwm_page &&
            graph_resolve_page(&seg, view->logical_page, &physical, &level) != OG_SUCCESS) {
            cm_reset_error();
            return OG_SUCCESS;
        }
    }
    page_size = DEFAULT_PAGE_SIZE(session);
    if (query_scn == 0) {
        knl_set_session_scn(session, OG_INVALID_ID64);
        query_scn = session->query_scn;
    } else {
        knl_set_session_scn(session, query_scn);
    }
    {
        uint8 *image;
        CM_SAVE_STACK(session->stack);
        image = (uint8 *)cm_push(session->stack, page_size);
        if (image == NULL || graph_read_cr_image(session, physical, query_scn, image, PAGE_TYPE_GRAPH_VERTEX) !=
            OG_SUCCESS) {
            CM_RESTORE_STACK(session->stack);
            return OG_SUCCESS;
        }
        header = graph_slot_header(image, page_size);
        slot = (graph_vertex_slot_0_t *)graph_slot_bytes(image, page_size, view->slot_id);
        if (header == NULL || slot == NULL) {
            CM_RESTORE_STACK(session->stack);
            return OG_SUCCESS;
        }
        view->free_hint = header->free_hint;
        view->used_slots = header->used_slots;
        view->slots_per_page = header->slots_per_page;
        view->label_set_id = slot->meta.label_set_id;
        view->generation = slot->meta.generation;
        if ((slot->meta.flags & GRAPH_VERTEX_FLAG_ALLOCATED) == 0 || slot->meta.label_set_id == 0 ||
            slot->meta.generation != fields.generation ||
            (slot->meta.itl_id >= header->itl_capacity && slot->meta.itl_id != GRAPH_ITL_DETACHED)) {
            CM_RESTORE_STACK(session->stack);
            return OG_SUCCESS;
        }
        if ((slot->meta.flags & GRAPH_VERTEX_FLAG_DELETED) != 0) {
            CM_RESTORE_STACK(session->stack);
            return OG_SUCCESS;
        }
        if (slot->meta.itl_id == GRAPH_ITL_DETACHED) {
            view->visible = 1;
        } else {
            itl = (pcr_itl_t *)(image + header->itl_offset + (uint32)slot->meta.itl_id * sizeof(pcr_itl_t));
            view->visible = graph_itl_visible(session, itl, query_scn);
        }
        if ((slot->meta.flags & GRAPH_VERTEX_FLAG_HAS_PROPERTY_ROW) != 0) {
            view->has_prop = 1;
            view->prop_file = (uint16)slot->property_rowid.file;
            view->prop_page = (uint32)slot->property_rowid.page;
            view->prop_slot = (uint16)slot->property_rowid.slot;
        }
        CM_RESTORE_STACK(session->stack);
    }
    (void)return_prop;
    (void)def;
    return OG_SUCCESS;
}

status_t graph_idmap_lookup(knl_handle_t handle, const char *graph_name, uint32 namespace_id, const char *external_id,
    const char *schema, graph_vid_t *vid, bool32 *found, uint64 query_scn)
{
    knl_session_t *session = (knl_session_t *)handle;
    graph_ddl_def_t def;
    char table_name[GRAPH_NAME_LEN];
    knl_dictionary_t dc;
    graph_ref_t graph;
    bool32 graph_found = OG_FALSE;
    int64 stored = 0;
    errno_t ret;

    *found = OG_FALSE;
    ret = memset_sp(&def, sizeof(def), 0, sizeof(def));
    knl_securec_check(ret);
    graph_copy_name(def.graph_name, GRAPH_NAME_LEN, graph_name);
    if (schema != NULL && schema[0] != '\0') {
        graph_copy_name(def.schema, GRAPH_SCHEMA_LEN, schema);
    } else {
        dc_user_t *owner = NULL;
        if (dc_open_user_by_id(session, session->uid, &owner) == OG_SUCCESS && owner != NULL) {
            graph_copy_name(def.schema, GRAPH_SCHEMA_LEN, owner->desc.name);
        }
    }
    OG_RETURN_IFERR(graph_dc_open(session));
    if (graph_dc_find_graph(session, graph_name, OG_FALSE, &graph_found, &graph) != OG_SUCCESS) {
        graph_dc_close(session);
        return OG_ERROR;
    }
    graph_dc_close(session);
    if (!graph_found) {
        return OG_SUCCESS;
    }
    OG_RETURN_IFERR(graph_make_table_name(table_name, sizeof(table_name), "G_IDMAP", graph.graph_id));
    if (graph_open_table(session, &def, table_name, &dc) != OG_SUCCESS) {
        cm_reset_error();
        return OG_SUCCESS;
    }
    if (graph_lookup_row(session, &dc, namespace_id, external_id, &stored, found, query_scn) != OG_SUCCESS) {
        knl_close_dc(&dc);
        return OG_ERROR;
    }
    knl_close_dc(&dc);
    if (*found) {
        *vid = (graph_vid_t)stored;
    }
    return OG_SUCCESS;
}

static status_t graph_resolve_create_labels(knl_session_t *session, graph_ddl_def_t *def)
{
    char names[GRAPH_MAX_LABELS + 1][GRAPH_NAME_LEN];
    uint32 count = 1;
    uint32 i;
    uint32 type_at = GRAPH_MAX_LABELS + 1;
    uint32 type_count = 0;
    graph_ref_t graph;
    bool32 found = OG_FALSE;

    if (def->extra_label_count == 0) {
        return OG_SUCCESS;
    }
    graph_copy_name(names[0], GRAPH_NAME_LEN, def->object_name);
    for (i = 0; i < def->extra_label_count; i++) {
        graph_copy_name(names[count], GRAPH_NAME_LEN, def->extra_labels[i]);
        count++;
    }
    OG_RETURN_IFERR(graph_dc_open(session));
    if (graph_dc_find_graph(session, def->graph_name, OG_FALSE, &found, &graph) != OG_SUCCESS || !found) {
        graph_dc_close(session);
        OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "graph", def->graph_name);
        return OG_ERROR;
    }
    for (i = 0; i < count; i++) {
        graph_vertex_type_ref_t type_ref;
        bool32 type_found = OG_FALSE;
        if (graph_dc_find_vertex_type(session, graph.graph_id, names[i], OG_FALSE, &type_found, &type_ref) !=
            OG_SUCCESS) {
            graph_dc_close(session);
            return OG_ERROR;
        }
        if (type_found) {
            type_at = i;
            type_count++;
        }
    }
    graph_dc_close(session);
    if (type_count != 1) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "vertex type label");
        return OG_ERROR;
    }
    graph_copy_name(def->object_name, GRAPH_NAME_LEN, names[type_at]);
    def->extra_label_count = 0;
    for (i = 0; i < count; i++) {
        if (i == type_at) {
            continue;
        }
        graph_copy_name(def->extra_labels[def->extra_label_count], GRAPH_NAME_LEN, names[i]);
        def->extra_label_count++;
    }
    return OG_SUCCESS;
}

static status_t graph_attach_label_bits(knl_session_t *session, graph_ddl_def_t *def, uint32 graph_id,
    uint32 vertex_type_id, uint32 *label_set_id)
{
    uint32 i;

    if (def->extra_label_count == 0) {
        return OG_SUCCESS;
    }
    OG_RETURN_IFERR(graph_dc_open(session));
    for (i = 0; i < def->extra_label_count; i++) {
        graph_label_ref_t extra;
        bool32 found = OG_FALSE;
        if (graph_dc_find_label(session, graph_id, def->extra_labels[i], OG_FALSE, &found, &extra) != OG_SUCCESS) {
            graph_dc_close(session);
            return OG_ERROR;
        }
        if (!found || extra.vertex_type_id != vertex_type_id || extra.role != GRAPH_LABEL_ROLE_LABEL ||
            extra.common_ordinal >= GRAPH_COMMON_LABEL_LIMIT || extra.common_ordinal == GRAPH_COMMON_ORDINAL_NONE) {
            graph_dc_close(session);
            OG_THROW_ERROR(ERR_INVALID_PARAMETER, "common label");
            return OG_ERROR;
        }
        *label_set_id |= 1u << extra.common_ordinal;
    }
    graph_dc_close(session);
    return OG_SUCCESS;
}

static status_t graph_insert_extra_labels(knl_session_t *session, graph_ddl_def_t *def, knl_dictionary_t *label_dc,
    uint32 graph_id, uint32 vertex_type_id, uint32 partition, int64 vid, uint32 type_label_id)
{
    uint32 i;

    (void)type_label_id;
    if (def->extra_label_count == 0) {
        return OG_SUCCESS;
    }
    OG_RETURN_IFERR(graph_dc_open(session));
    for (i = 0; i < def->extra_label_count; i++) {
        graph_label_ref_t extra;
        bool32 found = OG_FALSE;
        if (graph_dc_find_label(session, graph_id, def->extra_labels[i], OG_FALSE, &found, &extra) != OG_SUCCESS ||
            !found || extra.vertex_type_id != vertex_type_id) {
            graph_dc_close(session);
            OG_THROW_ERROR(ERR_INVALID_PARAMETER, "common label");
            return OG_ERROR;
        }
        if (graph_insert_label_row(session, label_dc, extra.label_id, partition, vid) != OG_SUCCESS) {
            graph_dc_close(session);
            return OG_ERROR;
        }
    }
    graph_dc_close(session);
    return OG_SUCCESS;
}

status_t graph_create_vertex(knl_handle_t handle, graph_ddl_def_t *def, graph_vid_t *vid)
{
    knl_session_t *session = (knl_session_t *)handle;
    graph_ref_t graph;
    graph_vertex_type_ref_t type_ref;
    graph_label_ref_t label;
    graph_disk_seg_t seg;
    knl_savepoint_t savepoint;
    knl_dictionary_t prop_dc;
    knl_dictionary_t idmap_dc;
    knl_dictionary_t label_dc;
    char idmap_name[GRAPH_NAME_LEN];
    char label_name[GRAPH_NAME_LEN];
    char prop_name[GRAPH_NAME_LEN];
    page_id_t physical;
    rowid_t property_rowid;
    uint32 logical = 0;
    uint16 slot_id = 0;
    uint32 partition;
    uint32 label_set_id;
    bool32 opened_prop = OG_FALSE;
    bool32 opened_idmap = OG_FALSE;
    bool32 opened_label = OG_FALSE;
    status_t status;

    if (def == NULL || vid == NULL) {
        return OG_ERROR;
    }
    OG_RETURN_IFERR(graph_resolve_values(session, def));
    OG_RETURN_IFERR(graph_pick_external(def));
    OG_RETURN_IFERR(graph_resolve_create_labels(session, def));
    OG_RETURN_IFERR(graph_load_meta(session, def, &graph, &type_ref, &label));
    OG_RETURN_IFERR(graph_require_writer(session, graph.graph_id));
    partition = graph_hash_text(def->external_id) % graph.virtual_partitions;
    def->map_partition = partition;
    def->map_kind = GRAPH_SEG_VERTEX;
    label_set_id = 1u << label.common_ordinal;
    OG_RETURN_IFERR(graph_attach_label_bits(session, def, graph.graph_id, type_ref.vertex_type_id, &label_set_id));
    OG_RETURN_IFERR(graph_ensure_indexes(session, def, graph.graph_id));
    if (session->rm->txn == NULL && tx_begin(session) != OG_SUCCESS) {
        return OG_ERROR;
    }
    knl_savepoint(session, &savepoint);
    status = graph_open_cached(session, def, &seg, OG_TRUE);
    if (status == OG_SUCCESS) {
        cm_spin_lock(&g_vertex_alloc_lock, NULL);
        status = graph_alloc_vertex_slot(&seg, graph_slot_size_of(&graph), label_set_id,
            (uint16)type_ref.schema_layout_id, &logical, &slot_id, &physical, vid);
        cm_spin_unlock(&g_vertex_alloc_lock);
    }
    if (status == OG_SUCCESS && graph_slot_size_of(&graph) > 48 && def->inline_count > 0) {
        graph_inline_proj_t proj[8];
        uint32 nproj = 0;
        uint8 values[16];
        uint16 written = 0;
        uint8 states[8];
        uint8 packed[8 * GRAPH_INLINE_VALUE_MAX];
        uint16 bitmap = 0;
        uint32 pi;
        memset(proj, 0, sizeof(proj));
        memset(values, 0, sizeof(values));
        memset(states, 0, sizeof(states));
        memset(packed, 0, sizeof(packed));
        if (graph_dc_load_inline_proj(session, graph.graph_id, type_ref.schema_layout_id, GRAPH_INLINE_DIR_VERTEX, proj,
            8, &nproj) == OG_SUCCESS && nproj > 0) {
            for (pi = 0; pi < nproj; pi++) {
                const char *text = NULL;
                uint32 pj;
                uint16 state = GRAPH_INLINE_STATE_NULL;
                for (pj = 0; pj < def->prop_count; pj++) {
                    if (strcasecmp(def->props[pj].name, proj[pi].property_name) == 0) {
                        text = def->props[pj].value;
                        break;
                    }
                }
                if (text != NULL) {
                    if (graph_inline_encode_int(proj[pi].target_type, (int64)strtoll(text, NULL, 10), proj[pi].base_int,
                        proj[pi].overflow, packed + pi * GRAPH_INLINE_VALUE_MAX, proj[pi].encoded_width, &state) !=
                        OG_SUCCESS) {
                        status = OG_ERROR;
                        break;
                    }
                    states[pi] = (uint8)state;
                    bitmap = graph_inline_state_set(bitmap, (uint8)pi, states[pi]);
                }
            }
            if (status == OG_SUCCESS) {
                (void)graph_inline_pack_values(proj, (uint8)nproj, states, packed, values, sizeof(values), &written);
                buf_enter_page(session, physical, LATCH_MODE_X, ENTER_PAGE_NORMAL);
                {
                    uint8 *slot = graph_slot_bytes((uint8 *)CURR_PAGE(session), DEFAULT_PAGE_SIZE(session), slot_id);
                    graph_vertex_slot_0_t *base = (graph_vertex_slot_0_t *)slot;
                    if (slot != NULL && written > 0) {
                        memcpy(slot + 48, values, written);
                        if (base != NULL) {
                            base->meta.inline_property_state_bitmap = bitmap;
                        }
                    }
                }
                buf_leave_page(session, OG_TRUE);
            }
        }
    }
    if (status == OG_SUCCESS) {
        status = graph_make_table_name(prop_name, sizeof(prop_name), "GVT", graph.graph_id);
    }
    if (status == OG_SUCCESS) {
        int ret = snprintf_s(prop_name, sizeof(prop_name), sizeof(prop_name) - 1, "GVT_%u_%u", graph.graph_id,
            type_ref.vertex_type_id);
        if (ret < 0) {
            status = OG_ERROR;
        }
    }
    if (status == OG_SUCCESS) {
        status = graph_open_table(session, def, prop_name, &prop_dc);
        opened_prop = (status == OG_SUCCESS);
    }
    if (status == OG_SUCCESS) {
        status = graph_insert_property(session, &prop_dc, def, (int64)(*vid), 1, (int32)type_ref.schema_layout_id,
            &property_rowid);
    }
    if (status == OG_SUCCESS) {
        status = graph_verify_property(session, &prop_dc, property_rowid, (int64)(*vid), 1);
    }
    if (status == OG_SUCCESS) {
        status = graph_patch_rowid(session, physical, slot_id, property_rowid);
    }
    if (status == OG_SUCCESS) {
        status = graph_make_table_name(idmap_name, sizeof(idmap_name), "G_IDMAP", graph.graph_id);
    }
    if (status == OG_SUCCESS) {
        status = graph_open_table(session, def, idmap_name, &idmap_dc);
        opened_idmap = (status == OG_SUCCESS);
    }
    if (status == OG_SUCCESS) {
        status = graph_insert_idmap(session, &idmap_dc, type_ref.namespace_id, def->external_id, (int64)(*vid));
    }
    if (status == OG_SUCCESS) {
        status = graph_make_table_name(label_name, sizeof(label_name), "G_LABEL", graph.graph_id);
    }
    if (status == OG_SUCCESS) {
        status = graph_open_table(session, def, label_name, &label_dc);
        opened_label = (status == OG_SUCCESS);
    }
    if (status == OG_SUCCESS) {
        status = graph_insert_label_row(session, &label_dc, label.label_id, partition, (int64)(*vid));
    }
    if (status == OG_SUCCESS) {
        status = graph_insert_extra_labels(session, def, &label_dc, graph.graph_id, type_ref.vertex_type_id, partition,
            (int64)(*vid), label.label_id);
    }
    if (opened_prop) {
        knl_close_dc(&prop_dc);
    }
    if (opened_idmap) {
        knl_close_dc(&idmap_dc);
    }
    if (opened_label) {
        knl_close_dc(&label_dc);
    }
    if (status != OG_SUCCESS) {
        knl_rollback(session, &savepoint);
        return OG_ERROR;
    }
    return OG_SUCCESS;
}

status_t graph_vertex_locate(knl_handle_t handle, graph_ddl_def_t *def, graph_vid_t *vid, graph_vertex_view_t *view)
{
    knl_session_t *session = (knl_session_t *)handle;
    graph_ref_t graph;
    graph_vertex_type_ref_t type_ref;
    graph_label_ref_t label;
    bool32 found = OG_FALSE;
    uint64 query_scn = 0;

    OG_RETURN_IFERR(graph_resolve_values(session, def));
    OG_RETURN_IFERR(graph_pick_external(def));
    OG_RETURN_IFERR(graph_load_meta(session, def, &graph, &type_ref, &label));
    OG_RETURN_IFERR(graph_idmap_lookup(session, def->graph_name, type_ref.namespace_id, def->external_id, def->schema,
        vid, &found, def->as_of_set ? def->as_of_scn : 0));
    if (!found) {
        errno_t ret = memset_sp(view, sizeof(*view), 0, sizeof(*view));
        knl_securec_check(ret);
        return OG_SUCCESS;
    }
    if (def->as_of_set) {
        query_scn = def->as_of_scn;
    }
    OG_RETURN_IFERR(graph_get_vertex(session, def->graph_name, *vid, query_scn, def->return_prop, view));
    if (view->visible && view->has_prop && def->return_prop[0] != '\0') {
        rowid_t rowid;
        errno_t err = memset_sp(&rowid, sizeof(rowid), 0, sizeof(rowid));
        knl_securec_check(err);
        rowid.file = view->prop_file;
        rowid.page = view->prop_page;
        rowid.slot = view->prop_slot;
        return graph_read_user_prop(session, def->schema, type_ref.property_table_id, rowid, def->return_prop,
            view->prop, GRAPH_NAME_LEN);
    }
    return OG_SUCCESS;
}

static void graph_log_view(const char *external_id, graph_vid_t vid, const graph_vertex_view_t *view, uint32 hwm)
{
    OG_LOG_RUN_INF(
        "GRAPH_VERTEX_RESULT external=%s vid=%llu prop=%s visible=%d hint=%u used=%u slots=%u hwm=%u partition=%u",
        external_id == NULL ? "" : external_id, (unsigned long long)vid, view->prop, view->visible,
        (uint32)view->free_hint, (uint32)view->used_slots, (uint32)view->slots_per_page, hwm, (uint32)view->partition);
}

static status_t graph_current_hwm(knl_session_t *session, graph_ddl_def_t *def, uint16 partition, uint32 *hwm)
{
    graph_disk_seg_t seg;
    graph_vertex_seg_body_t body;
    uint32 saved_partition = def->map_partition;
    uint8 saved_kind = def->map_kind;

    *hwm = 0;
    def->map_partition = partition;
    def->map_kind = GRAPH_SEG_VERTEX;
    if (graph_open_segment(session, def, &seg, OG_FALSE) != OG_SUCCESS) {
        def->map_partition = saved_partition;
        def->map_kind = saved_kind;
        cm_reset_error();
        return OG_SUCCESS;
    }
    if (graph_read_bytes(session, seg.entry, PAGE_TYPE_GRAPH_SEG_HEAD, &body, sizeof(body)) == OG_SUCCESS) {
        *hwm = body.head.next_logical_page_no;
    }
    def->map_partition = saved_partition;
    def->map_kind = saved_kind;
    return OG_SUCCESS;
}

static status_t graph_exec_create(knl_session_t *session, graph_ddl_def_t *def)
{
    graph_vid_t vid = 0;
    graph_vertex_view_t view;
    uint32 hwm = 0;

    OG_RETURN_IFERR(graph_create_vertex(session, def, &vid));
    if (def->return_prop[0] == '\0') {
        const char *name = "name";
        if (graph_prop_value(def, "name") == NULL && def->prop_count > 0) {
            name = def->props[0].name;
        }
        graph_copy_name(def->return_prop, GRAPH_NAME_LEN, name);
    }
    OG_RETURN_IFERR(graph_get_vertex(session, def->graph_name, vid, 0, def->return_prop, &view));
    if (view.visible && view.has_prop) {
        graph_ref_t graph;
        graph_vertex_type_ref_t type_ref;
        graph_label_ref_t label;
        rowid_t rowid;
        errno_t err = memset_sp(&rowid, sizeof(rowid), 0, sizeof(rowid));
        knl_securec_check(err);
        rowid.file = view.prop_file;
        rowid.page = view.prop_page;
        rowid.slot = view.prop_slot;
        if (graph_load_meta(session, def, &graph, &type_ref, &label) == OG_SUCCESS) {
            OG_RETURN_IFERR(graph_read_user_prop(session, def->schema, type_ref.property_table_id, rowid,
                def->return_prop, view.prop, GRAPH_NAME_LEN));
        }
    }
    OG_RETURN_IFERR(graph_current_hwm(session, def, view.partition, &hwm));
    graph_log_view(def->external_id, vid, &view, hwm);
    return OG_SUCCESS;
}

static status_t graph_exec_match(knl_session_t *session, graph_ddl_def_t *def)
{
    graph_vid_t vid = 0;
    graph_vertex_view_t view;
    uint32 hwm = 0;

    OG_RETURN_IFERR(graph_vertex_locate(session, def, &vid, &view));
    OG_RETURN_IFERR(graph_current_hwm(session, def, view.partition, &hwm));
    graph_log_view(def->external_id, vid, &view, hwm);
    return OG_SUCCESS;
}

static status_t graph_exec_load(knl_session_t *session, graph_ddl_def_t *def, int check_only)
{
    uint32 i;
    uint32 misses = 0;
    char prefix[GRAPH_NAME_LEN];
    graph_prop_def_t saved;

    if (def->vertex_count == 0 || def->external_id[0] == '\0') {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "graph load");
        return OG_ERROR;
    }
    graph_copy_name(prefix, sizeof(prefix), def->external_id);
    if (check_only) {
        graph_ref_t graph;
        graph_vertex_type_ref_t type_ref;
        graph_label_ref_t label;
        uint32 namespace_id;
        OG_RETURN_IFERR(graph_load_meta(session, def, &graph, &type_ref, &label));
        namespace_id = type_ref.namespace_id;
        saved = def->props[0];
        def->prop_count = 2;
        for (i = 0; i < def->vertex_count; i++) {
            graph_vid_t vid = 0;
            bool32 found = OG_FALSE;
            graph_vertex_view_t view;
            int ret = snprintf_s(def->external_id, GRAPH_NAME_LEN, GRAPH_NAME_LEN - 1, "%s%u", prefix, i);
            if (ret < 0) {
                return OG_ERROR;
            }
            if (graph_idmap_lookup(session, def->graph_name, namespace_id, def->external_id, def->schema, &vid,
                    &found, 0) !=
                    OG_SUCCESS ||
                !found || graph_get_vertex(session, def->graph_name, vid, 0, NULL, &view) != OG_SUCCESS ||
                !view.visible) {
                misses++;
                cm_reset_error();
            }
            if ((i + 1) % 10000u == 0) {
                OG_LOG_RUN_INF("GRAPH_VERTEX_PROGRESS op=check done=%u", i + 1);
            }
        }
        def->props[0] = saved;
        OG_LOG_RUN_INF("GRAPH_VERTEX_CHECK total=%u misses=%u", def->vertex_count, misses);
        if (misses != 0) {
            OG_THROW_ERROR(ERR_INVALID_PARAMETER, "graph check");
            return OG_ERROR;
        }
        return OG_SUCCESS;
    }
    saved = def->props[0];
    def->prop_count = 2;
    graph_copy_name(def->props[0].name, GRAPH_NAME_LEN, "id");
    graph_copy_name(def->props[1].name, GRAPH_NAME_LEN, "name");
    for (i = 0; i < def->vertex_count; i++) {
        int ret = snprintf_s(def->props[0].value, GRAPH_NAME_LEN, GRAPH_NAME_LEN - 1, "%s%u", prefix, i);
        if (ret < 0) {
            return OG_ERROR;
        }
        graph_copy_name(def->props[1].value, GRAPH_NAME_LEN, def->props[0].value);
        graph_copy_name(def->external_id, GRAPH_NAME_LEN, def->props[0].value);
        {
            graph_vid_t created = 0;
            if (graph_create_vertex(session, def, &created) != OG_SUCCESS) {
                def->props[0] = saved;
                return OG_ERROR;
            }
        }
        if ((i + 1) % 10000u == 0) {
            OG_LOG_RUN_INF("GRAPH_VERTEX_PROGRESS op=load done=%u", i + 1);
        }
    }
    def->props[0] = saved;
    return OG_SUCCESS;
}

status_t knl_graph_vertex_exec(knl_handle_t handle, graph_ddl_def_t *def)
{
    knl_session_t *session = (knl_session_t *)handle;

    if (def == NULL) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "graph vertex");
        return OG_ERROR;
    }
    if (def->vertex_op == GRAPH_VERTEX_OP_BIND) {
        OG_RETURN_IFERR(graph_bind_put(session->id, def->bind_name, def->bind_value));
        return OG_SUCCESS;
    }
    if (def->graph_name[0] == '\0') {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "graph name");
        return OG_ERROR;
    }
    if (def->vertex_op == GRAPH_VERTEX_OP_CREATE) {
        return graph_exec_create(session, def);
    }
    if (def->vertex_op == GRAPH_VERTEX_OP_MATCH) {
        return graph_exec_match(session, def);
    }
    if (def->vertex_op == GRAPH_VERTEX_OP_LOAD) {
        return graph_exec_load(session, def, 0);
    }
    if (def->vertex_op == GRAPH_VERTEX_OP_CHECK) {
        return graph_exec_load(session, def, 1);
    }
    if (def->vertex_op == GRAPH_VERTEX_OP_CREATE_EDGE || def->vertex_op == GRAPH_VERTEX_OP_MATCH_EDGE) {
        return knl_graph_edge_exec(session, def);
    }
    OG_THROW_ERROR(ERR_INVALID_PARAMETER, "graph vertex op");
    return OG_ERROR;
}

static void graph_format_column(knl_column_t *column, knl_cursor_t *cursor, uint32 col, char *out, uint32 cap,
    bool32 *is_null)
{
    uint32 size = CURSOR_COLUMN_SIZE(cursor, col);
    const char *data = (const char *)CURSOR_COLUMN_DATA(cursor, col);
    int n;

    *is_null = OG_TRUE;
    out[0] = '\0';
    if (size == OG_NULL_VALUE_LEN) {
        return;
    }
    *is_null = OG_FALSE;
    if (column->datatype == OG_TYPE_BIGINT && size == sizeof(int64)) {
        n = snprintf_s(out, cap, cap - 1, "%lld", (long long)(*(int64 *)data));
    } else if ((column->datatype == OG_TYPE_INTEGER || column->datatype == OG_TYPE_UINT32) && size == sizeof(int32)) {
        n = snprintf_s(out, cap, cap - 1, "%d", *(int32 *)data);
    } else if (column->datatype == OG_TYPE_REAL && size == sizeof(double)) {
        n = snprintf_s(out, cap, cap - 1, "%.17g", *(double *)data);
    } else if (column->datatype == OG_TYPE_FLOAT && size == sizeof(float)) {
        n = snprintf_s(out, cap, cap - 1, "%.9g", (double)(*(float *)data));
    } else {
        if (size >= cap) {
            size = cap - 1;
        }
        if (memcpy_sp(out, cap, data, size) != EOK) {
            out[0] = '\0';
            *is_null = OG_TRUE;
            return;
        }
        out[size] = '\0';
        return;
    }
    if (n < 0) {
        out[0] = '\0';
        *is_null = OG_TRUE;
    }
}

status_t graph_query_vertex_prop(knl_handle_t handle, const char *schema, uint32 property_table_id, rowid_t rowid,
    const char *prop_name, uint64 query_scn, char *out, uint32 cap, bool32 *is_null)
{
    knl_session_t *session = (knl_session_t *)handle;
    knl_dictionary_t dc;
    knl_cursor_t *cursor = NULL;
    dc_entity_t *entity = NULL;
    bool32 found = OG_FALSE;
    uint32 i;

    *is_null = OG_TRUE;
    out[0] = '\0';
    if (property_table_id == 0 || IS_INVALID_ROWID(rowid) || prop_name == NULL) {
        return OG_SUCCESS;
    }
    {
        uint32 uid = session->uid;
        dc_user_t *user = NULL;
        text_t owner;
        char schema_buf[GRAPH_SCHEMA_LEN];

        if (schema != NULL && schema[0] != '\0') {
            graph_copy_name(schema_buf, sizeof(schema_buf), schema);
            cm_str2text(schema_buf, &owner);
            if (dc_open_user(session, &owner, &user) == OG_SUCCESS && user != NULL) {
                uid = user->desc.id;
            }
        }
        if (knl_open_dc_by_id(session, uid, property_table_id, &dc, OG_FALSE) != OG_SUCCESS) {
            cm_reset_error();
            return OG_SUCCESS;
        }
    }
    entity = DC_ENTITY(&dc);
    CM_SAVE_STACK(session->stack);
    cursor = knl_push_cursor(session);
    cursor->action = CURSOR_ACTION_SELECT;
    cursor->scan_mode = SCAN_MODE_ROWID;
    cursor->rowid = rowid;
    if (knl_open_cursor(session, cursor, &dc) != OG_SUCCESS) {
        knl_close_cursor(session, cursor);
        CM_RESTORE_STACK(session->stack);
        knl_close_dc(&dc);
        return OG_ERROR;
    }
    cursor->isolevel = ISOLATION_READ_COMMITTED;
    cursor->query_scn = query_scn == 0 ? session->query_scn : query_scn;
    cursor->ssn = (session->rm == NULL) ? 1 : session->rm->ssn + 1;
    if (knl_fetch_by_rowid(session, cursor, &found) != OG_SUCCESS) {
        knl_close_cursor(session, cursor);
        CM_RESTORE_STACK(session->stack);
        knl_close_dc(&dc);
        return OG_ERROR;
    }
    if (found) {
        for (i = GRAPH_FIXED_PROP_COLS; i < entity->column_count; i++) {
            knl_column_t *column = DC_GET_COLUMN_PTR(entity, i);
            if (column == NULL || column->name == NULL || !graph_name_eq(column->name, prop_name)) {
                continue;
            }
            graph_format_column(column, cursor, i, out, cap, is_null);
            break;
        }
    }
    knl_close_cursor(session, cursor);
    CM_RESTORE_STACK(session->stack);
    knl_close_dc(&dc);
    return OG_SUCCESS;
}

status_t graph_query_label_scan(knl_handle_t handle, const char *schema, uint32 graph_id, uint32 label_id,
    uint64 query_scn, graph_vid_t *vids, uint32 cap, uint32 *count)
{
    knl_session_t *session = (knl_session_t *)handle;
    graph_ddl_def_t def;
    knl_dictionary_t dc;
    knl_cursor_t *cursor = NULL;
    char table_name[GRAPH_NAME_LEN];
    errno_t err;

    *count = 0;
    err = memset_sp(&def, sizeof(def), 0, sizeof(def));
    knl_securec_check(err);
    if (schema != NULL) {
        graph_copy_name(def.schema, GRAPH_SCHEMA_LEN, schema);
    }
    OG_RETURN_IFERR(graph_make_table_name(table_name, sizeof(table_name), "G_LABEL", graph_id));
    OG_RETURN_IFERR(graph_open_table(session, &def, table_name, &dc));
    if (query_scn == 0) {
        knl_set_session_scn(session, OG_INVALID_ID64);
        query_scn = session->query_scn;
    } else {
        knl_set_session_scn(session, query_scn);
    }
    CM_SAVE_STACK(session->stack);
    cursor = knl_push_cursor(session);
    cursor->action = CURSOR_ACTION_SELECT;
    cursor->scan_mode = SCAN_MODE_TABLE_FULL;
    if (knl_open_cursor(session, cursor, &dc) != OG_SUCCESS) {
        knl_close_cursor(session, cursor);
        CM_RESTORE_STACK(session->stack);
        knl_close_dc(&dc);
        return OG_ERROR;
    }
    cursor->query_scn = query_scn;
    cursor->ssn = (session->rm == NULL) ? 1 : session->rm->ssn + 1;
    for (;;) {
        if (knl_fetch(session, cursor) != OG_SUCCESS) {
            knl_close_cursor(session, cursor);
            CM_RESTORE_STACK(session->stack);
            knl_close_dc(&dc);
            return OG_ERROR;
        }
        if (cursor->eof) {
            break;
        }
        if (CURSOR_COLUMN_SIZE(cursor, 0) == sizeof(uint32) &&
            *(uint32 *)CURSOR_COLUMN_DATA(cursor, 0) == label_id) {
            if (*count >= cap) {
                knl_close_cursor(session, cursor);
                CM_RESTORE_STACK(session->stack);
                knl_close_dc(&dc);
                OG_THROW_ERROR(ERR_INVALID_PARAMETER, "label scan capacity");
                return OG_ERROR;
            }
            vids[*count] = (graph_vid_t)graph_cursor_i64(cursor, 2);
            (*count)++;
        }
    }
    knl_close_cursor(session, cursor);
    CM_RESTORE_STACK(session->stack);
    knl_close_dc(&dc);
    return OG_SUCCESS;
}

static status_t graph_vertex_page_of(knl_session_t *session, const char *graph_name, graph_vid_t vid, page_id_t *physical,
    uint16 *slot_id)
{
    graph_vid_fields_t fields;
    graph_ddl_def_t def;
    graph_disk_seg_t seg;
    graph_vertex_prefix_t prefix;
    bool32 formatted = OG_FALSE;
    uint32 logical = 0;
    uint8 level = 0;
    graph_vertex_seg_body_t body;
    uint32 hwm = 0;
    errno_t ret;

    OG_RETURN_IFERR(graph_decode_vid(vid, &fields));
    ret = memset_sp(&def, sizeof(def), 0, sizeof(def));
    knl_securec_check(ret);
    graph_copy_name(def.graph_name, GRAPH_NAME_LEN, graph_name);
    def.map_partition = fields.virtual_partition_id;
    def.map_kind = GRAPH_SEG_VERTEX;
    OG_RETURN_IFERR(graph_open_segment(session, &def, &seg, OG_FALSE));
    if (graph_read_bytes(session, seg.entry, PAGE_TYPE_GRAPH_SEG_HEAD, &body, sizeof(body)) != OG_SUCCESS ||
        body.head.next_logical_page_no == 0) {
        return OG_ERROR;
    }
    hwm = body.head.next_logical_page_no - 1;
    if (graph_resolve_page(&seg, hwm, physical, &level) != OG_SUCCESS ||
        graph_read_prefix(session, *physical, &prefix, &formatted) != OG_SUCCESS || !formatted ||
        prefix.header.slots_per_page == 0) {
        return OG_ERROR;
    }
    OG_RETURN_IFERR(graph_vertex_sequence_split(fields.local_sequence, prefix.header.slots_per_page, &logical, slot_id));
    return graph_resolve_page(&seg, logical, physical, &level);
}

static status_t graph_mark_vertex(knl_session_t *session, const char *graph_name, graph_vid_t vid, int deleted)
{
    page_id_t physical;
    uint16 slot_id = 0;
    uint8 itl_id = 0;
    uint32 page_size = DEFAULT_PAGE_SIZE(session);
    graph_vertex_slot_0_t *slot = NULL;
    graph_vertex_page_header_t *header = NULL;

    OG_RETURN_IFERR(graph_vertex_page_of(session, graph_name, vid, &physical, &slot_id));
    if (session->rm->txn == NULL && tx_begin(session) != OG_SUCCESS) {
        return OG_ERROR;
    }
    OG_RETURN_IFERR(graph_vertex_prepare_itl(session, physical, &itl_id));
    log_atomic_op_begin(session);
    buf_enter_page(session, physical, LATCH_MODE_X, ENTER_PAGE_NORMAL);
    header = graph_slot_header((uint8 *)CURR_PAGE(session), page_size);
    slot = (graph_vertex_slot_0_t *)graph_slot_bytes((uint8 *)CURR_PAGE(session), page_size, slot_id);
    if (header == NULL || slot == NULL || (slot->meta.flags & GRAPH_VERTEX_FLAG_ALLOCATED) == 0) {
        buf_leave_page(session, OG_FALSE);
        log_atomic_op_end(session);
        return OG_ERROR;
    }
    if (deleted) {
        slot->meta.flags = (uint16)(slot->meta.flags | GRAPH_VERTEX_FLAG_DELETED);
    } else {
        slot->meta.flags = (uint16)(slot->meta.flags & ~GRAPH_VERTEX_FLAG_DELETED);
    }
    slot->meta.itl_id = itl_id;
    graph_log_page_bytes(session, physical, (uint16)((uint8 *)&slot->meta.flags - (uint8 *)CURR_PAGE(session)),
        &slot->meta.flags, (uint16)sizeof(slot->meta.flags));
    graph_log_page_bytes(session, physical, (uint16)((uint8 *)&slot->meta.itl_id - (uint8 *)CURR_PAGE(session)),
        &slot->meta.itl_id, 1);
    buf_leave_page(session, OG_TRUE);
    log_atomic_op_end(session);
    return log_flush(session, NULL, NULL, NULL, NULL);
}

static status_t graph_vertex_live_edges(knl_session_t *session, graph_ddl_def_t *def, graph_vid_t vid, uint32 *count)
{
    graph_ref_t graph;
    graph_edge_type_ref_t edges[GRAPH_EDGE_TYPE_CAP];
    uint32 edge_count = 0;
    uint32 i;
    bool32 found = OG_FALSE;
    graph_adj_hit_t hits[GRAPH_ADJ_SCAN_CAP];

    *count = 0;
    OG_RETURN_IFERR(graph_dc_open(session));
    if (graph_dc_find_graph(session, def->graph_name, OG_FALSE, &found, &graph) != OG_SUCCESS || !found ||
        graph_dc_find_edge_types(session, graph.graph_id, NULL, OG_FALSE, edges, GRAPH_EDGE_TYPE_CAP, &edge_count) !=
            OG_SUCCESS) {
        graph_dc_close(session);
        return OG_ERROR;
    }
    graph_dc_close(session);
    for (i = 0; i < edge_count; i++) {
        uint32 n = 0;
        if (graph_query_neighbors(session, def->graph_name, def->schema, vid, GRAPH_ADJ_DIR_OUT, edges[i].edge_type_id,
                (uint16)edges[i].schema_layout_id, 0, hits, GRAPH_ADJ_SCAN_CAP, &n) != OG_SUCCESS) {
            return OG_ERROR;
        }
        *count += n;
        n = 0;
        if (graph_query_neighbors(session, def->graph_name, def->schema, vid, GRAPH_ADJ_DIR_IN, edges[i].edge_type_id,
                (uint16)edges[i].schema_layout_id, 0, hits, GRAPH_ADJ_SCAN_CAP, &n) != OG_SUCCESS) {
            return OG_ERROR;
        }
        *count += n;
    }
    return OG_SUCCESS;
}

static status_t graph_vertex_detach_edges(knl_session_t *session, graph_ddl_def_t *def, graph_vid_t vid)
{
    uint32 guard;

    for (guard = 0; guard < 4096; guard++) {
        graph_ref_t graph;
        graph_edge_type_ref_t edges[GRAPH_EDGE_TYPE_CAP];
        uint32 edge_count = 0;
        uint32 i;
        bool32 found = OG_FALSE;
        int deleted = 0;

        OG_RETURN_IFERR(graph_dc_open(session));
        if (graph_dc_find_graph(session, def->graph_name, OG_FALSE, &found, &graph) != OG_SUCCESS || !found ||
            graph_dc_find_edge_types(session, graph.graph_id, NULL, OG_FALSE, edges, GRAPH_EDGE_TYPE_CAP,
                &edge_count) != OG_SUCCESS) {
            graph_dc_close(session);
            return OG_ERROR;
        }
        graph_dc_close(session);
        for (i = 0; i < edge_count; i++) {
            graph_adj_hit_t hits[GRAPH_ADJ_SCAN_CAP];
            uint32 n = 0;
            uint32 k;
            uint8 dir;
            for (dir = GRAPH_ADJ_DIR_OUT; dir <= GRAPH_ADJ_DIR_IN; dir++) {
                if (graph_query_neighbors(session, def->graph_name, def->schema, vid, dir, edges[i].edge_type_id,
                        (uint16)edges[i].schema_layout_id, 0, hits, GRAPH_ADJ_SCAN_CAP, &n) != OG_SUCCESS) {
                    return OG_ERROR;
                }
                for (k = 0; k < n; k++) {
                    graph_ddl_def_t edge_def = *def;
                    snprintf(edge_def.src_key, sizeof(edge_def.src_key), "%llu", (unsigned long long)hits[k].eid);
                    OG_RETURN_IFERR(graph_delete_edge(session, &edge_def));
                    deleted = 1;
                }
            }
        }
        if (!deleted) {
            return OG_SUCCESS;
        }
    }
    OG_THROW_ERROR(ERR_INVALID_PARAMETER, "detach delete");
    return OG_ERROR;
}

status_t graph_delete_vertex(knl_handle_t handle, graph_ddl_def_t *def, int detach)
{
    knl_session_t *session = (knl_session_t *)handle;
    graph_vid_t vid;
    graph_vertex_view_t view;
    uint32 live = 0;

    if (def == NULL || def->src_key[0] == '\0') {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "graph vertex delete");
        return OG_ERROR;
    }
    vid = (graph_vid_t)strtoull(def->src_key, NULL, 10);
    OG_RETURN_IFERR(graph_require_writer_name(session, def->graph_name));
    OG_RETURN_IFERR(graph_get_vertex(session, def->graph_name, vid, 0, NULL, &view));
    if (!view.visible) {
        OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "graph vertex", def->src_key);
        return OG_ERROR;
    }
    OG_RETURN_IFERR(graph_mark_vertex(session, def->graph_name, vid, 1));
    if (detach && graph_vertex_detach_edges(session, def, vid) != OG_SUCCESS) {
        (void)graph_mark_vertex(session, def->graph_name, vid, 0);
        return OG_ERROR;
    }
    for (;;) {
        int pending = 0;
        uint64 xid = 0;
        if (graph_adj_foreign_pending(session, def->graph_name, vid, &pending, &xid) != OG_SUCCESS) {
            (void)graph_mark_vertex(session, def->graph_name, vid, 0);
            return OG_ERROR;
        }
        if (!pending) {
            break;
        }
        session->wxid.value = xid;
        if (tx_wait(session, session->lock_wait_timeout, ENQ_TX_ITL) != OG_SUCCESS) {
            (void)graph_mark_vertex(session, def->graph_name, vid, 0);
            return OG_ERROR;
        }
    }
    if (graph_vertex_live_edges(session, def, vid, &live) != OG_SUCCESS) {
        (void)graph_mark_vertex(session, def->graph_name, vid, 0);
        return OG_ERROR;
    }
    if (live != 0) {
        (void)graph_mark_vertex(session, def->graph_name, vid, 0);
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "vertex still has edges");
        return OG_ERROR;
    }
    return OG_SUCCESS;
}

static uint32 graph_label_fingerprint(const uint32 *ids, uint32 n)
{
    uint32 fp = 2166136261u;
    uint32 i;
    for (i = 0; i < n; i++) {
        fp ^= ids[i];
        fp *= 16777619u;
    }
    return fp;
}

static void graph_sort_ids(uint32 *ids, uint32 n)
{
    uint32 i;
    uint32 j;
    for (i = 0; i < n; i++) {
        for (j = i + 1; j < n; j++) {
            if (ids[j] < ids[i]) {
                uint32 tmp = ids[i];
                ids[i] = ids[j];
                ids[j] = tmp;
            }
        }
    }
}

static status_t graph_label_set_members(knl_session_t *session, uint32 graph_id, uint32 set_id, uint32 *ids, uint32 cap,
    uint32 *count)
{
    knl_cursor_t *cursor = NULL;

    *count = 0;
    CM_SAVE_STACK(session->stack);
    cursor = knl_push_cursor(session);
    knl_open_sys_cursor(session, cursor, CURSOR_ACTION_SELECT, SYS_GRAPH_LABEL_SET_MEMBER_ID, OG_INVALID_ID32);
    for (;;) {
        if (knl_fetch(session, cursor) != OG_SUCCESS) {
            CM_RESTORE_STACK(session->stack);
            return OG_ERROR;
        }
        if (cursor->eof) {
            break;
        }
        if (CURSOR_COLUMN_SIZE(cursor, SYS_GRAPH_LABEL_SET_MEMBER_COL_GRAPH_ID) == sizeof(uint32) &&
            *(uint32 *)CURSOR_COLUMN_DATA(cursor, SYS_GRAPH_LABEL_SET_MEMBER_COL_GRAPH_ID) == graph_id &&
            *(uint32 *)CURSOR_COLUMN_DATA(cursor, SYS_GRAPH_LABEL_SET_MEMBER_COL_LABEL_SET_ID) == set_id) {
            if (*count >= cap) {
                CM_RESTORE_STACK(session->stack);
                return OG_ERROR;
            }
            ids[(*count)++] = *(uint32 *)CURSOR_COLUMN_DATA(cursor, SYS_GRAPH_LABEL_SET_MEMBER_COL_LABEL_ID);
        }
    }
    CM_RESTORE_STACK(session->stack);
    return OG_SUCCESS;
}

int graph_label_set_has(knl_handle_t handle, uint32 graph_id, uint32 label_set_id, uint32 label_id)
{
    knl_session_t *session = (knl_session_t *)handle;
    uint32 ids[32];
    uint32 n = 0;
    uint32 i;

    if ((label_set_id & 0x80000000u) == 0) {
        return 0;
    }
    if (graph_label_set_members(session, graph_id, label_set_id & 0x7FFFFFFFu, ids, 32, &n) != OG_SUCCESS) {
        return 0;
    }
    for (i = 0; i < n; i++) {
        if (ids[i] == label_id) {
            return 1;
        }
    }
    return 0;
}

static status_t graph_find_or_create_label_set(knl_session_t *session, uint32 graph_id, uint32 *ids, uint32 n,
    uint32 *set_id)
{
    uint32 fp;
    knl_cursor_t *cursor = NULL;
    uint32 candidate[16];
    uint32 cand_n = 0;
    uint32 i;

    graph_sort_ids(ids, n);
    fp = graph_label_fingerprint(ids, n);
    {
        CM_SAVE_STACK(session->stack);
        cursor = knl_push_cursor(session);
        knl_open_sys_cursor(session, cursor, CURSOR_ACTION_SELECT, SYS_GRAPH_LABEL_SET_ID, OG_INVALID_ID32);
        for (;;) {
            if (knl_fetch(session, cursor) != OG_SUCCESS) {
                CM_RESTORE_STACK(session->stack);
                return OG_ERROR;
            }
            if (cursor->eof) {
                break;
            }
            if (*(uint32 *)CURSOR_COLUMN_DATA(cursor, SYS_GRAPH_LABEL_SET_COL_GRAPH_ID) == graph_id &&
                *(uint32 *)CURSOR_COLUMN_DATA(cursor, SYS_GRAPH_LABEL_SET_COL_MEMBER_FINGERPRINT) == fp &&
                cand_n < 16) {
                candidate[cand_n++] = *(uint32 *)CURSOR_COLUMN_DATA(cursor, SYS_GRAPH_LABEL_SET_COL_LABEL_SET_ID);
            }
        }
        CM_RESTORE_STACK(session->stack);
    }
    for (i = 0; i < cand_n; i++) {
        uint32 got[32];
        uint32 got_n = 0;
        uint32 k;
        int same = 1;
        if (graph_label_set_members(session, graph_id, candidate[i], got, 32, &got_n) != OG_SUCCESS) {
            return OG_ERROR;
        }
        graph_sort_ids(got, got_n);
        if (got_n != n) {
            same = 0;
        }
        for (k = 0; same && k < n; k++) {
            if (got[k] != ids[k]) {
                same = 0;
            }
        }
        if (same) {
            *set_id = candidate[i];
            return OG_SUCCESS;
        }
    }
    OG_RETURN_IFERR(graph_dc_next_id(session, SYS_GRAPH_LABEL_SET_ID, SYS_GRAPH_LABEL_SET_COL_LABEL_SET_ID, OG_TRUE,
        graph_id, set_id));
    if (*set_id == 0 || *set_id > 0x7FFFFFFFu) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "label set id");
        return OG_ERROR;
    }
    {
        row_assist_t ra;
        CM_SAVE_STACK(session->stack);
        cursor = knl_push_cursor(session);
        knl_open_sys_cursor(session, cursor, CURSOR_ACTION_INSERT, SYS_GRAPH_LABEL_SET_ID, OG_INVALID_ID32);
        row_init(&ra, (char *)cursor->row, HEAP_MAX_ROW_SIZE(session), SYS_GRAPH_LABEL_SET_COL_COUNT);
        if (row_put_uint32(&ra, graph_id) != OG_SUCCESS || row_put_uint32(&ra, *set_id) != OG_SUCCESS ||
            row_put_uint32(&ra, n) != OG_SUCCESS || row_put_uint32(&ra, fp) != OG_SUCCESS ||
            knl_internal_insert(session, cursor) != OG_SUCCESS) {
            CM_RESTORE_STACK(session->stack);
            return OG_ERROR;
        }
        CM_RESTORE_STACK(session->stack);
    }
    for (i = 0; i < n; i++) {
        row_assist_t ra;
        CM_SAVE_STACK(session->stack);
        cursor = knl_push_cursor(session);
        knl_open_sys_cursor(session, cursor, CURSOR_ACTION_INSERT, SYS_GRAPH_LABEL_SET_MEMBER_ID, OG_INVALID_ID32);
        row_init(&ra, (char *)cursor->row, HEAP_MAX_ROW_SIZE(session), SYS_GRAPH_LABEL_SET_MEMBER_COL_COUNT);
        if (row_put_uint32(&ra, graph_id) != OG_SUCCESS || row_put_uint32(&ra, *set_id) != OG_SUCCESS ||
            row_put_uint32(&ra, ids[i]) != OG_SUCCESS || knl_internal_insert(session, cursor) != OG_SUCCESS) {
            CM_RESTORE_STACK(session->stack);
            return OG_ERROR;
        }
        CM_RESTORE_STACK(session->stack);
    }
    return OG_SUCCESS;
}

static status_t graph_collect_label_ids(knl_session_t *session, uint32 graph_id, uint32 label_set_id, uint32 *ids,
    uint32 cap, uint32 *count)
{
    knl_cursor_t *cursor = NULL;

    *count = 0;
    if ((label_set_id & 0x80000000u) != 0) {
        return graph_label_set_members(session, graph_id, label_set_id & 0x7FFFFFFFu, ids, cap, count);
    }
    CM_SAVE_STACK(session->stack);
    cursor = knl_push_cursor(session);
    knl_open_sys_cursor(session, cursor, CURSOR_ACTION_SELECT, SYS_GRAPH_LABEL_ID, OG_INVALID_ID32);
    for (;;) {
        uint32 ordinal;
        if (knl_fetch(session, cursor) != OG_SUCCESS) {
            CM_RESTORE_STACK(session->stack);
            return OG_ERROR;
        }
        if (cursor->eof) {
            break;
        }
        if (*(uint32 *)CURSOR_COLUMN_DATA(cursor, SYS_GRAPH_LABEL_COL_GRAPH_ID) != graph_id) {
            continue;
        }
        ordinal = *(uint32 *)CURSOR_COLUMN_DATA(cursor, SYS_GRAPH_LABEL_COL_COMMON_ORDINAL);
        if (ordinal < 31 && (label_set_id & (1u << ordinal)) != 0) {
            if (*count >= cap) {
                CM_RESTORE_STACK(session->stack);
                return OG_ERROR;
            }
            ids[(*count)++] = *(uint32 *)CURSOR_COLUMN_DATA(cursor, SYS_GRAPH_LABEL_COL_LABEL_ID);
        }
    }
    CM_RESTORE_STACK(session->stack);
    return OG_SUCCESS;
}

static status_t graph_write_label_word(knl_session_t *session, const char *graph_name, graph_vid_t vid, uint32 word)
{
    page_id_t physical;
    uint16 slot_id = 0;
    uint8 itl_id = 0;
    graph_vertex_slot_0_t *slot = NULL;

    OG_RETURN_IFERR(graph_vertex_page_of(session, graph_name, vid, &physical, &slot_id));
    OG_RETURN_IFERR(graph_vertex_prepare_itl(session, physical, &itl_id));
    log_atomic_op_begin(session);
    buf_enter_page(session, physical, LATCH_MODE_X, ENTER_PAGE_NORMAL);
    slot = (graph_vertex_slot_0_t *)graph_slot_bytes((uint8 *)CURR_PAGE(session), DEFAULT_PAGE_SIZE(session), slot_id);
    if (slot == NULL) {
        buf_leave_page(session, OG_FALSE);
        log_atomic_op_end(session);
        return OG_ERROR;
    }
    slot->meta.label_set_id = word;
    slot->meta.itl_id = itl_id;
    graph_log_page_bytes(session, physical, (uint16)((uint8 *)&slot->meta.label_set_id - (uint8 *)CURR_PAGE(session)),
        &slot->meta.label_set_id, (uint16)sizeof(slot->meta.label_set_id));
    buf_leave_page(session, OG_TRUE);
    log_atomic_op_end(session);
    return log_flush(session, NULL, NULL, NULL, NULL);
}

static status_t graph_label_index_change(knl_session_t *session, graph_ddl_def_t *def, uint32 graph_id, uint32 label_id,
    graph_vid_t vid, int remove)
{
    knl_dictionary_t dc;
    knl_cursor_t *cursor = NULL;
    char table_name[GRAPH_NAME_LEN];
    graph_vid_fields_t fields;

    OG_RETURN_IFERR(graph_decode_vid(vid, &fields));
    OG_RETURN_IFERR(graph_make_table_name(table_name, sizeof(table_name), "G_LABEL", graph_id));
    OG_RETURN_IFERR(graph_open_table(session, def, table_name, &dc));
    if (!remove) {
        status_t status = graph_insert_label_row(session, &dc, label_id, fields.virtual_partition_id, (int64)vid);
        knl_close_dc(&dc);
        return status;
    }
    CM_SAVE_STACK(session->stack);
    cursor = knl_push_cursor(session);
    cursor->action = CURSOR_ACTION_DELETE;
    cursor->scan_mode = SCAN_MODE_TABLE_FULL;
    if (knl_open_cursor(session, cursor, &dc) != OG_SUCCESS) {
        CM_RESTORE_STACK(session->stack);
        knl_close_dc(&dc);
        return OG_ERROR;
    }
    for (;;) {
        if (knl_fetch(session, cursor) != OG_SUCCESS) {
            knl_close_cursor(session, cursor);
            CM_RESTORE_STACK(session->stack);
            knl_close_dc(&dc);
            return OG_ERROR;
        }
        if (cursor->eof) {
            break;
        }
        if ((uint32)graph_cursor_i64(cursor, 0) == label_id && (graph_vid_t)graph_cursor_i64(cursor, 2) == vid) {
            if (knl_internal_delete(session, cursor) != OG_SUCCESS) {
                knl_close_cursor(session, cursor);
                CM_RESTORE_STACK(session->stack);
                knl_close_dc(&dc);
                return OG_ERROR;
            }
            break;
        }
    }
    knl_close_cursor(session, cursor);
    CM_RESTORE_STACK(session->stack);
    knl_close_dc(&dc);
    return OG_SUCCESS;
}

status_t graph_update_vertex_label(knl_handle_t handle, graph_ddl_def_t *def, int remove)
{
    knl_session_t *session = (knl_session_t *)handle;
    graph_ref_t graph;
    graph_label_ref_t label;
    graph_vertex_view_t view;
    bool32 found = OG_FALSE;
    bool32 label_found = OG_FALSE;
    graph_vid_t vid;
    uint32 ids[32];
    uint32 n = 0;
    uint32 i;
    uint32 word = 0;
    int has_uncommon = 0;
    int present = 0;

    vid = (graph_vid_t)strtoull(def->src_key, NULL, 10);
    OG_RETURN_IFERR(graph_require_writer_name(session, def->graph_name));
    OG_RETURN_IFERR(graph_dc_open(session));
    if (graph_dc_find_graph(session, def->graph_name, OG_FALSE, &found, &graph) != OG_SUCCESS || !found ||
        graph_dc_find_label(session, graph.graph_id, def->object_name, OG_FALSE, &label_found, &label) != OG_SUCCESS) {
        graph_dc_close(session);
        return OG_ERROR;
    }
    graph_dc_close(session);
    if (!label_found) {
        OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "label", def->object_name);
        return OG_ERROR;
    }
    if (remove && label.role == GRAPH_LABEL_ROLE_TYPE) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "type label");
        return OG_ERROR;
    }
    OG_RETURN_IFERR(graph_get_vertex(session, def->graph_name, vid, 0, NULL, &view));
    if (!view.visible) {
        return OG_ERROR;
    }
    OG_RETURN_IFERR(graph_collect_label_ids(session, graph.graph_id, view.label_set_id, ids, 32, &n));
    for (i = 0; i < n; i++) {
        if (ids[i] == label.label_id) {
            present = 1;
            if (remove) {
                ids[i] = ids[n - 1];
                n--;
            }
            break;
        }
    }
    if (!remove && !present) {
        if (n >= 32) {
            return OG_ERROR;
        }
        ids[n++] = label.label_id;
    }
    if (n == 0) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "label set");
        return OG_ERROR;
    }
    {
        knl_cursor_t *cursor = NULL;
        CM_SAVE_STACK(session->stack);
        cursor = knl_push_cursor(session);
        knl_open_sys_cursor(session, cursor, CURSOR_ACTION_SELECT, SYS_GRAPH_LABEL_ID, OG_INVALID_ID32);
        for (;;) {
            uint32 label_id;
            uint32 ordinal;
            uint32 k;
            int wanted = 0;
            if (knl_fetch(session, cursor) != OG_SUCCESS) {
                CM_RESTORE_STACK(session->stack);
                return OG_ERROR;
            }
            if (cursor->eof) {
                break;
            }
            if (*(uint32 *)CURSOR_COLUMN_DATA(cursor, SYS_GRAPH_LABEL_COL_GRAPH_ID) != graph.graph_id) {
                continue;
            }
            label_id = *(uint32 *)CURSOR_COLUMN_DATA(cursor, SYS_GRAPH_LABEL_COL_LABEL_ID);
            ordinal = *(uint32 *)CURSOR_COLUMN_DATA(cursor, SYS_GRAPH_LABEL_COL_COMMON_ORDINAL);
            for (k = 0; k < n; k++) {
                if (ids[k] == label_id) {
                    wanted = 1;
                    break;
                }
            }
            if (!wanted) {
                continue;
            }
            if (ordinal >= 31 || ordinal == GRAPH_COMMON_ORDINAL_NONE) {
                has_uncommon = 1;
            } else {
                word |= 1u << ordinal;
            }
        }
        CM_RESTORE_STACK(session->stack);
    }
    if (has_uncommon) {
        uint32 set_id = 0;
        OG_RETURN_IFERR(graph_find_or_create_label_set(session, graph.graph_id, ids, n, &set_id));
        word = 0x80000000u | set_id;
    }
    if (word == 0) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "label set");
        return OG_ERROR;
    }
    if (session->rm->txn == NULL && tx_begin(session) != OG_SUCCESS) {
        return OG_ERROR;
    }
    OG_RETURN_IFERR(graph_write_label_word(session, def->graph_name, vid, word));
    if ((!remove && !present) || (remove && present)) {
        OG_RETURN_IFERR(graph_label_index_change(session, def, graph.graph_id, label.label_id, vid, remove));
    }
    return OG_SUCCESS;
}

status_t graph_update_vertex_prop(knl_handle_t handle, graph_ddl_def_t *def)
{
    knl_session_t *session = (knl_session_t *)handle;
    graph_vid_t vid;
    graph_vertex_view_t view;
    graph_ref_t graph;
    bool32 found = OG_FALSE;
    uint32 type_id = 0;
    bool32 type_found = OG_FALSE;
    char table[GRAPH_NAME_LEN];
    knl_dictionary_t dc;
    knl_cursor_t *cursor = NULL;
    dc_entity_t *entity = NULL;
    rowid_t rowid;
    row_assist_t ra;
    uint16 cols[GRAPH_MAX_PROPS];
    uint16 n = 0;
    uint32 i;

    if (def == NULL || def->graph_name[0] == '\0') {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "graph vertex set");
        return OG_ERROR;
    }
    OG_RETURN_IFERR(graph_require_writer_name(session, def->graph_name));
    vid = (graph_vid_t)strtoull(def->src_key, NULL, 10);
    OG_RETURN_IFERR(graph_get_vertex(session, def->graph_name, vid, 0, NULL, &view));
    if (!view.visible || !view.has_prop || def->prop_count == 0) {
        OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "graph vertex", def->src_key);
        return OG_ERROR;
    }
    OG_RETURN_IFERR(graph_dc_open(session));
    if (graph_dc_find_graph(session, def->graph_name, OG_FALSE, &found, &graph) != OG_SUCCESS || !found ||
        graph_dc_type_of_label_set(session, graph.graph_id, view.label_set_id, &type_found, &type_id) != OG_SUCCESS ||
        !type_found) {
        graph_dc_close(session);
        return OG_ERROR;
    }
    graph_dc_close(session);
    if (snprintf_s(table, sizeof(table), sizeof(table) - 1, "GVT_%u_%u", graph.graph_id, type_id) < 0) {
        return OG_ERROR;
    }
    OG_RETURN_IFERR(graph_open_table(session, def, table, &dc));
    entity = DC_ENTITY(&dc);
    memset(&rowid, 0, sizeof(rowid));
    rowid.file = view.prop_file;
    rowid.page = view.prop_page;
    rowid.slot = view.prop_slot;
    CM_SAVE_STACK(session->stack);
    cursor = knl_push_cursor(session);
    cursor->action = CURSOR_ACTION_UPDATE;
    cursor->scan_mode = SCAN_MODE_ROWID;
    cursor->rowid = rowid;
    cursor->update_info.data = (char *)cm_push(session->stack, OG_MAX_ROW_SIZE);
    if (cursor->update_info.data == NULL || knl_open_cursor(session, cursor, &dc) != OG_SUCCESS ||
        knl_fetch_by_rowid(session, cursor, &found) != OG_SUCCESS || !found) {
        knl_close_cursor(session, cursor);
        CM_RESTORE_STACK(session->stack);
        knl_close_dc(&dc);
        return OG_ERROR;
    }
    for (i = 3; i < entity->column_count && n < GRAPH_MAX_PROPS; i++) {
        knl_column_t *column = DC_GET_COLUMN_PTR(entity, i);
        if (column != NULL && column->name != NULL && graph_prop_value(def, column->name) != NULL) {
            cols[n++] = (uint16)i;
        }
    }
    cursor->update_info.count = n;
    row_init(&ra, cursor->update_info.data, OG_MAX_ROW_SIZE, n);
    for (i = 0; i < n; i++) {
        knl_column_t *column = DC_GET_COLUMN_PTR(entity, cols[i]);
        cursor->update_info.columns[i] = cols[i];
        if (graph_put_typed(&ra, column, graph_prop_value(def, column->name)) != OG_SUCCESS) {
            knl_close_cursor(session, cursor);
            CM_RESTORE_STACK(session->stack);
            knl_close_dc(&dc);
            return OG_ERROR;
        }
    }
    cm_decode_row(cursor->update_info.data, cursor->update_info.offsets, cursor->update_info.lens, NULL);
    if (n > 0 && knl_internal_update(session, cursor) != OG_SUCCESS) {
        knl_close_cursor(session, cursor);
        CM_RESTORE_STACK(session->stack);
        knl_close_dc(&dc);
        return OG_ERROR;
    }
    knl_close_cursor(session, cursor);
    CM_RESTORE_STACK(session->stack);
    knl_close_dc(&dc);
    return OG_SUCCESS;
}
