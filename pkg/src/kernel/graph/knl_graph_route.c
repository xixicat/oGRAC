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
 * knl_graph_route.c
 *
 *
 * IDENTIFICATION
 * src/kernel/graph/knl_graph_route.c
 *
 * -------------------------------------------------------------------------
 */
#include "knl_graph_route.h"
#include "knl_graph_excl.h"
#include "knl_graph_dc.h"
#include "knl_graph_ddl.h"
#include "knl_graph_edge.h"
#include "knl_graph_adj.h"
#include "knl_graph_redo.h"
#include "knl_graph_slot.h"
#include "knl_graph_edgeimg.h"
#include "knl_graph_extent.h"
#include "knl_database.h"
#include "knl_extern_table_defs.h"
#include "knl_dc.h"
#include "knl_context.h"
#include "knl_buffer.h"
#include "knl_buffer_access.h"
#include "knl_page.h"
#include "knl_tran.h"
#include "knl_undo.h"
#include "cm_row.h"
#include "cm_error.h"
#include "dml_defs.h"
#include "dtc_dls.h"
#include "dtc_dcs.h"
#include "dtc_drc.h"
#include "dtc_dc.h"

#include <string.h>

#define GRAPH_EXTENT_CACHE_CAP 256u
#define GRAPH_MAP_LATCH_CAP 64u
#define GRAPH_FRONTIER_SHIP_CAP 128u

typedef status_t (*graph_row_fn)(knl_cursor_t *cursor, void *ctx, bool32 *done);

typedef struct st_graph_place_find_ctx {
    uint32 graph_id;
    uint16 vpart;
    bool32 found;
    graph_placement_ref_t *ref;
} graph_place_find_ctx_t;

typedef struct st_graph_map_latch_slot {
    drlatch_t latch;
    uint32 graph_id;
    uint16 vpart;
    uint8 kind;
    uint32 extent_no;
    uint8 used;
} graph_map_latch_slot_t;

typedef struct st_msg_graph_extent_inval {
    mes_message_head_t head;
    uint32 graph_id;
    uint16 vpart;
    uint8 kind;
    uint8 reserved;
} msg_graph_extent_inval_t;

typedef struct st_msg_graph_frontier {
    mes_message_head_t head;
    uint64 query_scn;
    uint32 edge_type;
    uint16 schema_layout_id;
    uint8 direction;
    uint8 reserved;
    uint32 vid_count;
    char graph_name[GRAPH_NAME_LEN];
} msg_graph_frontier_t;

typedef struct st_msg_graph_frontier_ack {
    mes_message_head_t head;
    uint32 count;
    uint32 status;
} msg_graph_frontier_ack_t;

static graph_extent_cache_entry_t g_extent_cache[GRAPH_EXTENT_CACHE_CAP];
static graph_map_latch_slot_t g_map_latches[GRAPH_MAP_LATCH_CAP];
static spinlock_t g_graph_route_lock = 0;

static uint32 graph_col_u32(knl_cursor_t *cursor, uint32 id)
{
    if (CURSOR_COLUMN_SIZE(cursor, id) != sizeof(uint32)) {
        return 0;
    }
    return *(uint32 *)CURSOR_COLUMN_DATA(cursor, id);
}

static status_t graph_place_row(knl_cursor_t *cursor, void *ctx, bool32 *done)
{
    graph_place_find_ctx_t *find = (graph_place_find_ctx_t *)ctx;
    uint32 start = graph_col_u32(cursor, SYS_GRAPH_PLACEMENT_COL_VP_START);
    uint32 end = graph_col_u32(cursor, SYS_GRAPH_PLACEMENT_COL_VP_END);

    if (graph_col_u32(cursor, SYS_GRAPH_PLACEMENT_COL_GRAPH_ID) != find->graph_id) {
        return OG_SUCCESS;
    }
    if (find->vpart < start || find->vpart > end) {
        return OG_SUCCESS;
    }
    find->found = OG_TRUE;
    find->ref->vp_start = start;
    find->ref->vp_end = end;
    find->ref->preferred_instance = graph_col_u32(cursor, SYS_GRAPH_PLACEMENT_COL_PREFERRED_INSTANCE);
    find->ref->route_epoch = graph_col_u32(cursor, SYS_GRAPH_PLACEMENT_COL_ROUTE_EPOCH);
    find->ref->state = graph_col_u32(cursor, SYS_GRAPH_PLACEMENT_COL_STATE);
    *done = OG_TRUE;
    return OG_SUCCESS;
}

status_t graph_dc_find_placement(knl_handle_t handle, uint32 graph_id, uint16 virtual_partition_id, bool32 *found,
    graph_placement_ref_t *ref)
{
    knl_session_t *session = (knl_session_t *)handle;
    knl_cursor_t *cursor = NULL;
    graph_place_find_ctx_t ctx;

    if (found == NULL || ref == NULL) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "graph placement");
        return OG_ERROR;
    }
    *found = OG_FALSE;
    (void)memset(ref, 0, sizeof(*ref));
    ctx.graph_id = graph_id;
    ctx.vpart = virtual_partition_id;
    ctx.found = OG_FALSE;
    ctx.ref = ref;
    if (graph_dc_reload_table(session, SYS_GRAPH_PLACEMENT_ID) != OG_SUCCESS) {
        return OG_ERROR;
    }
    CM_SAVE_STACK(session->stack);
    cursor = knl_push_cursor(session);
    knl_open_sys_cursor(session, cursor, CURSOR_ACTION_SELECT, SYS_GRAPH_PLACEMENT_ID, OG_INVALID_ID32);
    for (;;) {
        bool32 done = OG_FALSE;
        if (knl_fetch(session, cursor) != OG_SUCCESS) {
            CM_RESTORE_STACK(session->stack);
            return OG_ERROR;
        }
        if (cursor->eof) {
            break;
        }
        if (graph_place_row(cursor, &ctx, &done) != OG_SUCCESS) {
            CM_RESTORE_STACK(session->stack);
            return OG_ERROR;
        }
        if (done) {
            break;
        }
    }
    CM_RESTORE_STACK(session->stack);
    *found = ctx.found;
    return OG_SUCCESS;
}

status_t graph_require_writer(knl_handle_t handle, uint32 graph_id)
{
    knl_session_t *session = (knl_session_t *)handle;
    graph_placement_ref_t place;
    bool32 found = OG_FALSE;
    uint32 writer = 0;

    if (graph_dc_find_placement(session, graph_id, 0, &found, &place) != OG_SUCCESS) {
        return OG_ERROR;
    }
    if (!found) {
        writer = 0;
    } else if (graph_writer_of(place.preferred_instance, &writer) != 0) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "graph writer");
        return OG_ERROR;
    }
    if (!graph_write_allowed(writer, session->kernel->id)) {
        OG_THROW_ERROR(ERR_OPERATIONS_NOT_SUPPORT, "graph write on non-writer instance");
        return OG_ERROR;
    }
    return OG_SUCCESS;
}

status_t graph_require_writer_name(knl_handle_t handle, const char *graph_name)
{
    knl_session_t *session = (knl_session_t *)handle;
    graph_ref_t graph;
    bool32 found = OG_FALSE;

    if (graph_name == NULL || graph_name[0] == '\0') {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "graph name");
        return OG_ERROR;
    }
    if (graph_dc_find_graph(session, graph_name, OG_FALSE, &found, &graph) != OG_SUCCESS || !found) {
        OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "graph", graph_name);
        return OG_ERROR;
    }
    return graph_require_writer(session, graph.graph_id);
}

status_t graph_require_readable(knl_handle_t handle, uint32 graph_id, uint16 vpart)
{
    graph_placement_ref_t place;
    bool32 found = OG_FALSE;

    if (graph_dc_find_placement(handle, graph_id, vpart, &found, &place) != OG_SUCCESS) {
        return OG_ERROR;
    }
    if (found && place.state == GRAPH_STATUS_MIGRATING) {
        OG_THROW_ERROR(ERR_OPERATIONS_NOT_SUPPORT, "graph placement migrating");
        return OG_ERROR;
    }
    return OG_SUCCESS;
}

void graph_dc_invalidate_catalog(knl_handle_t handle)
{
    knl_session_t *session = (knl_session_t *)handle;
    dc_user_t *user = session->kernel->dc_ctx.users[0];
    uint32 table_id;

    if (user == NULL) {
        return;
    }
    for (table_id = SYS_GRAPH_ID; table_id <= SYS_GRAPH_INDEX_ID; table_id++) {
        dc_entry_t *entry = dc_get_entry(user, table_id);
        uint32 uid;
        uint32 oid;
        if (entry == NULL || entry->entity == NULL) {
            continue;
        }
        uid = entry->uid;
        oid = entry->id;
        dc_invalidate(session, entry->entity);
        if (DB_IS_CLUSTER((knl_session_t *)handle)) {
            dtc_broadcast_invalidate_dc(session, uid, oid);
        }
    }
}

static graph_map_latch_slot_t *graph_map_latch_get(uint32 graph_id, uint16 vpart, uint8 kind, uint32 extent_no)
{
    uint32 i;
    graph_map_latch_slot_t *free_slot = NULL;

    cm_spin_lock(&g_graph_route_lock, NULL);
    for (i = 0; i < GRAPH_MAP_LATCH_CAP; i++) {
        if (g_map_latches[i].used && g_map_latches[i].graph_id == graph_id && g_map_latches[i].vpart == vpart &&
            g_map_latches[i].kind == kind && g_map_latches[i].extent_no == extent_no) {
            cm_spin_unlock(&g_graph_route_lock);
            return &g_map_latches[i];
        }
        if (!g_map_latches[i].used && free_slot == NULL) {
            free_slot = &g_map_latches[i];
        }
    }
    if (free_slot == NULL) {
        free_slot = &g_map_latches[extent_no % GRAPH_MAP_LATCH_CAP];
    }
    free_slot->used = 1;
    free_slot->graph_id = graph_id;
    free_slot->vpart = vpart;
    free_slot->kind = kind;
    free_slot->extent_no = extent_no;
    dls_init_latch2(&free_slot->latch, DR_TYPE_GRAPH_MAP, extent_no, (uint16)graph_id, kind, vpart, 0, 0);
    cm_spin_unlock(&g_graph_route_lock);
    return free_slot;
}

status_t graph_map_guard_enter_s(knl_session_t *session, uint32 graph_id, uint16 vpart, uint8 kind, uint32 extent_no)
{
    graph_map_latch_slot_t *slot = graph_map_latch_get(graph_id, vpart, kind, extent_no);
    dls_latch_s(session, &slot->latch, session->id, OG_FALSE, NULL);
    return OG_SUCCESS;
}

status_t graph_map_guard_enter_x(knl_session_t *session, uint32 graph_id, uint16 vpart, uint8 kind, uint32 extent_no)
{
    graph_map_latch_slot_t *slot = graph_map_latch_get(graph_id, vpart, kind, extent_no);
    dls_latch_x(session, &slot->latch, session->id, NULL);
    return OG_SUCCESS;
}

void graph_map_guard_leave_s(knl_session_t *session, uint32 graph_id, uint16 vpart, uint8 kind, uint32 extent_no)
{
    graph_map_latch_slot_t *slot = graph_map_latch_get(graph_id, vpart, kind, extent_no);
    dls_unlatch(session, &slot->latch, NULL);
}

void graph_map_guard_leave_x(knl_session_t *session, uint32 graph_id, uint16 vpart, uint8 kind, uint32 extent_no)
{
    graph_map_latch_slot_t *slot = graph_map_latch_get(graph_id, vpart, kind, extent_no);
    dls_unlatch(session, &slot->latch, NULL);
}

int graph_extent_cache_lookup(uint32 graph_id, uint16 vpart, uint8 kind, uint32 extent_no,
    graph_extent_cache_entry_t *out)
{
    uint32 i;

    if (out == NULL) {
        return 0;
    }
    cm_spin_lock(&g_graph_route_lock, NULL);
    for (i = 0; i < GRAPH_EXTENT_CACHE_CAP; i++) {
        if (g_extent_cache[i].valid && g_extent_cache[i].graph_id == graph_id &&
            g_extent_cache[i].virtual_partition_id == vpart && g_extent_cache[i].segment_kind == kind &&
            g_extent_cache[i].logical_extent_no == extent_no) {
            *out = g_extent_cache[i];
            cm_spin_unlock(&g_graph_route_lock);
            return 1;
        }
    }
    cm_spin_unlock(&g_graph_route_lock);
    return 0;
}

void graph_extent_cache_store(const graph_extent_cache_entry_t *entry)
{
    uint32 i;
    uint32 slot = 0;

    if (entry == NULL) {
        return;
    }
    cm_spin_lock(&g_graph_route_lock, NULL);
    for (i = 0; i < GRAPH_EXTENT_CACHE_CAP; i++) {
        if (g_extent_cache[i].valid && g_extent_cache[i].graph_id == entry->graph_id &&
            g_extent_cache[i].virtual_partition_id == entry->virtual_partition_id &&
            g_extent_cache[i].segment_kind == entry->segment_kind &&
            g_extent_cache[i].logical_extent_no == entry->logical_extent_no) {
            g_extent_cache[i] = *entry;
            cm_spin_unlock(&g_graph_route_lock);
            return;
        }
        if (!g_extent_cache[i].valid) {
            slot = i;
            break;
        }
        slot = i;
    }
    g_extent_cache[slot] = *entry;
    g_extent_cache[slot].valid = 1;
    cm_spin_unlock(&g_graph_route_lock);
}

void graph_extent_cache_invalidate(uint32 graph_id, uint16 vpart, uint8 kind, uint32 extent_no)
{
    uint32 i;

    cm_spin_lock(&g_graph_route_lock, NULL);
    for (i = 0; i < GRAPH_EXTENT_CACHE_CAP; i++) {
        if (g_extent_cache[i].valid && g_extent_cache[i].graph_id == graph_id &&
            g_extent_cache[i].virtual_partition_id == vpart && g_extent_cache[i].segment_kind == kind &&
            g_extent_cache[i].logical_extent_no == extent_no) {
            g_extent_cache[i].valid = 0;
        }
    }
    cm_spin_unlock(&g_graph_route_lock);
}

void graph_extent_cache_invalidate_segment(uint32 graph_id, uint16 vpart, uint8 kind)
{
    uint32 i;

    cm_spin_lock(&g_graph_route_lock, NULL);
    for (i = 0; i < GRAPH_EXTENT_CACHE_CAP; i++) {
        if (g_extent_cache[i].valid && g_extent_cache[i].graph_id == graph_id &&
            g_extent_cache[i].virtual_partition_id == vpart && g_extent_cache[i].segment_kind == kind) {
            g_extent_cache[i].valid = 0;
        }
    }
    cm_spin_unlock(&g_graph_route_lock);
}

void graph_extent_cache_broadcast(knl_session_t *session, uint32 graph_id, uint16 vpart, uint8 kind)
{
    msg_graph_extent_inval_t msg;

    graph_extent_cache_invalidate_segment(graph_id, vpart, kind);
    if (!DB_IS_CLUSTER(session)) {
        return;
    }
    (void)memset(&msg, 0, sizeof(msg));
    mes_init_send_head(&msg.head, MES_CMD_GRAPH_EXTENT_INVAL, sizeof(msg), OG_INVALID_ID32, session->kernel->id,
        OG_INVALID_ID8, session->id, OG_INVALID_ID16);
    msg.graph_id = graph_id;
    msg.vpart = vpart;
    msg.kind = kind;
    (void)mes_broadcast(session->id, MES_BROADCAST_ALL_INST, &msg.head, NULL);
}

void graph_process_extent_inval(void *sess, mes_message_t *msg)
{
    knl_session_t *session = (knl_session_t *)sess;
    msg_graph_extent_inval_t *req = (msg_graph_extent_inval_t *)msg->buffer;

    if (msg->head->size < sizeof(msg_graph_extent_inval_t)) {
        mes_release_message_buf(msg->buffer);
        return;
    }
    graph_extent_cache_invalidate_segment(req->graph_id, req->vpart, req->kind);
    mes_release_message_buf(msg->buffer);
    (void)session;
}

static int graph_itl_needs_cr(knl_session_t *session, pcr_itl_t *itl, uint64 query_scn)
{
    txn_info_t info;

    if (itl == NULL) {
        return 0;
    }
    tx_get_pcr_itl_info(session, OG_FALSE, itl, &info);
    if (info.status == XACT_BEGIN || info.status == XACT_PHASE1) {
        if (session->rm != NULL && info.xid.value == session->rm->xid.value) {
            return 0;
        }
        return 1;
    }
    if (info.status == XACT_END && info.scn > query_scn) {
        return 1;
    }
    return 0;
}

static int graph_undo_for_page(undo_row_t *row, uint64 xid, page_id_t physical)
{
    page_id_t row_page;

    if (row == NULL || row->xid.value != xid) {
        return 0;
    }
    if (row->type != UNDO_GRAPH_UPDATE_BYTES && row->type != UNDO_GRAPH_ALLOC_SLOT) {
        return 0;
    }
    row_page = GET_ROWID_PAGE(row->rowid);
    return row_page.file == physical.file && row_page.page == physical.page;
}

static int graph_apply_undo_row(uint8 *image, uint32 page_size, undo_row_t *row)
{
    if (row->type == UNDO_GRAPH_UPDATE_BYTES) {
        undo_graph_update_t head;
        if (row->data_size < sizeof(head)) {
            return 0;
        }
        (void)memcpy(&head, row->data, sizeof(head));
        if (head.size == 0 || (uint32)head.offset + head.size > page_size ||
            row->data_size < sizeof(head) + head.size) {
            return 0;
        }
        (void)memcpy(image + head.offset, (uint8 *)row->data + sizeof(head), head.size);
        return 1;
    }
    if (row->type == UNDO_GRAPH_ALLOC_SLOT) {
        undo_graph_alloc_t *undo = (undo_graph_alloc_t *)row->data;
        uint8 *before;
        page_type_t type = (page_type_t)((page_head_t *)image)->type;
        if (row->data_size < sizeof(undo_graph_alloc_t)) {
            return 0;
        }
        if ((uint32)sizeof(undo_graph_alloc_t) + undo->before_size > row->data_size) {
            return 0;
        }
        before = (uint8 *)row->data + sizeof(undo_graph_alloc_t);
        if (type == PAGE_TYPE_GRAPH_VERTEX) {
            return graph_slot_undo_alloc(image, page_size, undo->slot_id, before, undo->before_size) == OG_SUCCESS;
        }
        if (type == PAGE_TYPE_GRAPH_EDGE) {
            graph_edge_page_header_t *edge = graph_edge_header(image, page_size);
            uint16 used;
            uint16 hint;
            if (edge == NULL) {
                return 0;
            }
            used = edge->used_slots > 0 ? (uint16)(edge->used_slots - 1u) : 0;
            hint = edge->free_hint == UINT16_MAX ? undo->slot_id :
                (undo->slot_id < edge->free_hint ? undo->slot_id : edge->free_hint);
            return graph_edge_apply_undo(image, page_size, undo->slot_id, hint, used, before, undo->before_size) ==
                OG_SUCCESS;
        }
    }
    return 0;
}

static int graph_apply_undo_itl(knl_session_t *session, uint8 *image, uint32 page_size, page_id_t physical,
    pcr_itl_t *itl)
{
    page_id_t undo_page;
    uint16 slot;
    uint64 xid;
    int applied = 0;

    if (itl == NULL || itl->undo_page.page == 0) {
        return 0;
    }
    xid = itl->xid.value;
    undo_page = PAGID_U2N(itl->undo_page);
    slot = itl->undo_slot;
    buf_enter_page(session, undo_page, LATCH_MODE_S, ENTER_PAGE_NORMAL);
    if (CURR_PAGE(session) == NULL) {
        buf_leave_page(session, OG_FALSE);
        return 0;
    }
    {
        undo_page_t *page = (undo_page_t *)CURR_PAGE(session);
        uint16 first;
        uint16 last;
        uint16 i;
        if (page->rows == 0) {
            buf_leave_page(session, OG_FALSE);
            return 0;
        }
        if (slot >= page->rows) {
            slot = (uint16)(page->rows - 1u);
        }
        if (!graph_undo_for_page(UNDO_ROW(session, page, slot), xid, physical)) {
            uint16 probe = slot;
            int found = 0;
            while (probe > 0) {
                probe--;
                if (graph_undo_for_page(UNDO_ROW(session, page, probe), xid, physical)) {
                    slot = probe;
                    found = 1;
                    break;
                }
            }
            if (!found) {
                buf_leave_page(session, OG_FALSE);
                return 0;
            }
        }
        first = slot;
        last = slot;
        while (first > 0 && graph_undo_for_page(UNDO_ROW(session, page, (uint16)(first - 1u)), xid, physical)) {
            first--;
        }
        while ((uint16)(last + 1u) < page->rows &&
            graph_undo_for_page(UNDO_ROW(session, page, (uint16)(last + 1u)), xid, physical)) {
            last++;
        }
        i = (uint16)(last + 1u);
        while (i > first) {
            undo_row_t *row;
            i--;
            row = UNDO_ROW(session, page, i);
            if (graph_apply_undo_row(image, page_size, row)) {
                applied++;
            }
        }
    }
    buf_leave_page(session, OG_FALSE);
    return applied;
}

static void graph_page_itl_span(uint8 *image, uint32 page_size, page_type_t type, uint16 *offset, uint8 *capacity)
{
    *offset = 0;
    *capacity = 0;
    if (type == PAGE_TYPE_GRAPH_VERTEX) {
        graph_vertex_page_header_t *header = graph_slot_header(image, page_size);
        if (header != NULL) {
            *offset = header->itl_offset;
            *capacity = header->itl_capacity;
        }
        return;
    }
    if (type == PAGE_TYPE_GRAPH_EDGE) {
        graph_edge_page_header_t *header = (graph_edge_page_header_t *)(image + GRAPH_PAGE_HEAD_SIZE +
            sizeof(graph_page_identity_t));
        *offset = header->itl_offset;
        *capacity = header->itl_capacity;
        return;
    }
    if (type == PAGE_TYPE_GRAPH_ADJ_DIR) {
        graph_adj_dir_page_header_t *header = (graph_adj_dir_page_header_t *)(image + GRAPH_PAGE_HEAD_SIZE +
            sizeof(graph_page_identity_t));
        uint8 cap = header->itl_capacity;

        if (cap == 0 || cap > GRAPH_SHARED_ITL_CAPACITY) {
            cap = (header->flags & GRAPH_ADJ_F_SHARED) != 0 ? GRAPH_SHARED_ITL_CAPACITY : GRAPH_EXCL_ITL_CAPACITY;
        }
        *capacity = cap;
        *offset = (uint16)(page_size - GRAPH_PAGE_TAIL_SIZE - (uint32)cap * sizeof(pcr_itl_t));
        return;
    }
    if (type == PAGE_TYPE_GRAPH_ADJ_DATA) {
        graph_adj_data_page_header_t *header = (graph_adj_data_page_header_t *)(image + GRAPH_PAGE_HEAD_SIZE +
            sizeof(graph_page_identity_t));
        uint8 cap = header->itl_capacity;

        if (cap == 0 || cap > GRAPH_DATA_ITL_CAPACITY) {
            cap = GRAPH_DATA_ITL_CAPACITY;
        }
        *capacity = cap;
        *offset = (uint16)(page_size - GRAPH_PAGE_TAIL_SIZE - (uint32)cap * sizeof(pcr_itl_t));
        return;
    }
}

status_t graph_make_cr_image(knl_session_t *session, page_id_t physical, uint64 query_scn, uint8 *image)
{
    uint32 page_size = DEFAULT_PAGE_SIZE(session);
    page_type_t type;
    uint16 itl_offset = 0;
    uint8 itl_capacity = 0;
    uint8 i;
    uint32 attempt;

    if (image == NULL) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "graph cr image");
        return OG_ERROR;
    }
    buf_enter_page(session, physical, LATCH_MODE_S, ENTER_PAGE_NORMAL);
    if (CURR_PAGE(session) == NULL) {
        buf_leave_page(session, OG_FALSE);
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "graph page");
        return OG_ERROR;
    }
    type = (page_type_t)((page_head_t *)CURR_PAGE(session))->type;
    (void)memcpy(image, CURR_PAGE(session), page_size);
    buf_leave_page(session, OG_FALSE);

    graph_page_itl_span(image, page_size, type, &itl_offset, &itl_capacity);
    for (attempt = 0; attempt < 32; attempt++) {
        int progressed = 0;
        for (i = 0; i < itl_capacity; i++) {
            pcr_itl_t *itl = (pcr_itl_t *)(image + itl_offset + (uint32)i * sizeof(pcr_itl_t));
            uint64 before_xid;
            uint16 before_slot;
            if (!graph_itl_needs_cr(session, itl, query_scn)) {
                continue;
            }
            before_xid = itl->xid.value;
            before_slot = itl->undo_slot;
            if (graph_apply_undo_itl(session, image, page_size, physical, itl) &&
                (itl->xid.value != before_xid || itl->undo_slot != before_slot || !itl->is_active)) {
                progressed = 1;
            }
        }
        if (!progressed) {
            break;
        }
    }
    return OG_SUCCESS;
}

status_t graph_read_cr_image(knl_session_t *session, page_id_t physical, uint64 query_scn, uint8 *image,
    page_type_t expect)
{
    uint8 owner = 0;
    drc_res_action_e action = 0;
    cr_cursor_t cursor;
    pcr_status_t pcr_status = PCR_REQUEST_OWNER;

    if (query_scn == 0) {
        query_scn = session->query_scn;
    }
    if (DB_IS_CLUSTER(session) &&
        drc_get_page_owner_id(session, physical, &owner, &action) == OG_SUCCESS &&
        owner != session->kernel->id && owner != OG_INVALID_ID8) {
        (void)memset(&cursor, 0, sizeof(cursor));
        SET_ROWID_PAGE(&cursor.rowid, physical);
        cursor.query_scn = query_scn;
        if (session->rm != NULL) {
            cursor.xid = session->rm->xid;
            cursor.ssn = session->rm->ssn;
        }
        if (dcs_pcr_request_owner(session, &cursor, (char *)image, owner, CR_TYPE_GRAPH, &pcr_status) != OG_SUCCESS) {
            return OG_ERROR;
        }
        if (((page_head_t *)image)->type != (uint8)expect) {
            OG_THROW_ERROR(ERR_INVALID_PARAMETER, "graph page type");
            return OG_ERROR;
        }
        return OG_SUCCESS;
    }
    if (graph_make_cr_image(session, physical, query_scn, image) != OG_SUCCESS) {
        return OG_ERROR;
    }
    if (((page_head_t *)image)->type != (uint8)expect) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "graph page type");
        return OG_ERROR;
    }
    return OG_SUCCESS;
}

void graph_process_frontier(void *sess, mes_message_t *msg)
{
    knl_session_t *session = (knl_session_t *)sess;
    msg_graph_frontier_t *req = (msg_graph_frontier_t *)msg->buffer;
    msg_graph_frontier_ack_t ack;
    graph_adj_hit_t hits[GRAPH_ADJ_SCAN_CAP];
    graph_vid_t *vids;
    uint32 i;
    uint32 total = 0;
    uint32 send_count;
    errno_t ret;

    if (msg->head->size < sizeof(msg_graph_frontier_t) || req->vid_count > GRAPH_FRONTIER_SHIP_CAP) {
        mes_send_error_msg(msg->head);
        mes_release_message_buf(msg->buffer);
        return;
    }
    vids = (graph_vid_t *)((char *)req + sizeof(msg_graph_frontier_t));
    (void)memset(&ack, 0, sizeof(ack));
    mes_init_ack_head(&req->head, &ack.head, MES_CMD_GRAPH_FRONTIER_ACK,
        sizeof(ack) + GRAPH_ADJ_SCAN_CAP * GRAPH_FRONTIER_SHIP_CAP * sizeof(graph_adj_hit_t), session->id);
    ack.status = OG_SUCCESS;
    {
        graph_adj_hit_t *all = (graph_adj_hit_t *)cm_push(session->stack,
            GRAPH_ADJ_SCAN_CAP * GRAPH_FRONTIER_SHIP_CAP * sizeof(graph_adj_hit_t));
        if (all == NULL) {
            ack.status = OG_ERROR;
            (void)mes_send_data(&ack.head);
            mes_release_message_buf(msg->buffer);
            return;
        }
        for (i = 0; i < req->vid_count; i++) {
            uint32 got = 0;
            if (graph_query_neighbors(session, req->graph_name, "SYS", vids[i], req->direction, req->edge_type,
                    req->schema_layout_id, req->query_scn, hits, GRAPH_ADJ_SCAN_CAP, &got) != OG_SUCCESS) {
                ack.status = OG_ERROR;
                break;
            }
            if (total + got > GRAPH_ADJ_SCAN_CAP * GRAPH_FRONTIER_SHIP_CAP) {
                break;
            }
            ret = memcpy_sp(all + total, (GRAPH_ADJ_SCAN_CAP * GRAPH_FRONTIER_SHIP_CAP - total) * sizeof(graph_adj_hit_t),
                hits, got * sizeof(graph_adj_hit_t));
            knl_securec_check(ret);
            total += got;
        }
        ack.count = total;
        send_count = total;
        ack.head.size = (uint16)(sizeof(ack) + send_count * sizeof(graph_adj_hit_t));
        (void)mes_send_data3(&ack.head, sizeof(ack), all);
        cm_pop(session->stack);
    }
    mes_release_message_buf(msg->buffer);
}

status_t graph_ship_frontier(knl_session_t *session, uint8 dst_inst, const char *graph_name, uint64 query_scn,
    uint8 direction, uint32 edge_type, uint16 schema_layout_id, const graph_vid_t *vids, uint32 vid_count,
    void *hits, uint32 cap, uint32 *count)
{
    msg_graph_frontier_t req;
    mes_message_t message;
    msg_graph_frontier_ack_t *ack;
    uint32 copy;
    errno_t ret;

    if (count == NULL || vids == NULL || graph_name == NULL || vid_count == 0 ||
        vid_count > GRAPH_FRONTIER_SHIP_CAP) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "graph frontier");
        return OG_ERROR;
    }
    *count = 0;
    (void)memset(&req, 0, sizeof(req));
    mes_init_send_head(&req.head, MES_CMD_GRAPH_FRONTIER,
        sizeof(req) + vid_count * sizeof(graph_vid_t), OG_INVALID_ID32, session->kernel->id, dst_inst, session->id,
        OG_INVALID_ID16);
    req.query_scn = query_scn;
    req.edge_type = edge_type;
    req.schema_layout_id = schema_layout_id;
    req.direction = direction;
    req.vid_count = vid_count;
    ret = strncpy_s(req.graph_name, GRAPH_NAME_LEN, graph_name, GRAPH_NAME_LEN - 1);
    knl_securec_check(ret);
    if (mes_send_data3(&req.head, sizeof(req), vids) != OG_SUCCESS) {
        return OG_ERROR;
    }
    if (mes_recv(session->id, &message, OG_TRUE, req.head.rsn, MES_WAIT_MAX_TIME) != OG_SUCCESS) {
        return OG_ERROR;
    }
    ack = (msg_graph_frontier_ack_t *)message.buffer;
    if (ack->status != OG_SUCCESS) {
        mes_release_message_buf(message.buffer);
        return OG_ERROR;
    }
    copy = ack->count < cap ? ack->count : cap;
    if (copy > 0 && hits != NULL) {
        ret = memcpy_sp(hits, cap * sizeof(graph_adj_hit_t), (char *)ack + sizeof(*ack),
            copy * sizeof(graph_adj_hit_t));
        knl_securec_check(ret);
    }
    *count = copy;
    mes_release_message_buf(message.buffer);
    return OG_SUCCESS;
}
