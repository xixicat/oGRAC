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
 * knl_graph_redo.c
 *
 *
 * IDENTIFICATION
 * src/kernel/graph/knl_graph_redo.c
 *
 * -------------------------------------------------------------------------
 */
#include "knl_graph_redo.h"

#include "knl_common.h"
#include "knl_session.h"
#include "knl_context.h"
#include "knl_space_base.h"
#include "knl_graph_slot.h"
#include "knl_graph_edgeimg.h"
#include "knl_graph_freedir.h"
#include "knl_buffer.h"
#include "knl_undo.h"
#include "cm_stack.h"

#include <stdio.h>

void rd_graph_format_page(knl_session_t *session, log_entry_t *log)
{
    rd_graph_format_page_t *redo = NULL;
    page_head_t *page = NULL;
    uint32 payload;
    char *body = NULL;
    errno_t ret;

    if (session == NULL || session->curr_page == NULL || log == NULL || log->size < LOG_ENTRY_SIZE) {
        return;
    }
    payload = (uint32)log->size - LOG_ENTRY_SIZE;
    if (payload < sizeof(rd_graph_format_page_t)) {
        return;
    }
    redo = (rd_graph_format_page_t *)log->data;
    if (redo->body_size > payload - sizeof(rd_graph_format_page_t) ||
        redo->body_size > PAGE_VALID_SIZE(session)) {
        return;
    }
    page = (page_head_t *)session->curr_page;
    page_init(session, page, redo->page_id, (page_type_t)redo->page_type);
    page->ext_size = spc_ext_id_by_size(redo->extent_size);
    body = log->data + sizeof(rd_graph_format_page_t);
    ret = memcpy_sp((char *)page + PAGE_HEAD_SIZE, PAGE_VALID_SIZE(session), body, redo->body_size);
    knl_securec_check(ret);
}

void print_graph_format_page(log_entry_t *log)
{
    rd_graph_format_page_t *redo = (rd_graph_format_page_t *)log->data;

    (void)printf("graph format page %u-%u, type %u, body %u\n", (uint32)redo->page_id.file, redo->page_id.page,
        (uint32)redo->page_type, redo->body_size);
}

void rd_graph_extent_publish(knl_session_t *session, log_entry_t *log)
{
    rd_graph_extent_publish_t *redo = NULL;
    page_head_t *page = NULL;
    graph_segment_head_t *head = NULL;
    uint32 payload;
    errno_t ret;

    if (session == NULL || session->curr_page == NULL || log == NULL || log->size < LOG_ENTRY_SIZE) {
        return;
    }
    payload = (uint32)log->size - LOG_ENTRY_SIZE;
    if (payload < sizeof(rd_graph_extent_publish_t)) {
        return;
    }
    redo = (rd_graph_extent_publish_t *)log->data;
    page = (page_head_t *)session->curr_page;
    if ((uint32)PAGE_HEAD_SIZE + sizeof(graph_page_identity_t) + sizeof(graph_segment_head_t) > PAGE_VALID_SIZE(session)) {
        return;
    }
    head = (graph_segment_head_t *)((char *)page + PAGE_HEAD_SIZE + sizeof(graph_page_identity_t));
    ret = memcpy_sp(&head->extent_map_root, sizeof(head->extent_map_root), &redo->root, sizeof(redo->root));
    knl_securec_check(ret);
    head->next_logical_page_no = redo->next_logical_page_no;
    head->allocated_page_count = redo->allocated_page_count;
}

void print_graph_extent_publish(log_entry_t *log)
{
    rd_graph_extent_publish_t *redo = (rd_graph_extent_publish_t *)log->data;
    page_id_t root;

    root = AS_PAGID(redo->root.physical_page_id);
    (void)printf("graph extent publish page %u-%u, root %u-%u, epoch %u, generation %u, next %u, allocated %u\n",
        (uint32)redo->page_id.file, redo->page_id.page, (uint32)root.file, root.page, redo->root.ref_epoch,
        (uint32)redo->root.page_generation, redo->next_logical_page_no, redo->allocated_page_count);
}

static uint32 graph_redo_payload(log_entry_t *log)
{
    if (log == NULL || log->size < LOG_ENTRY_SIZE) {
        return 0;
    }
    return (uint32)log->size - LOG_ENTRY_SIZE;
}

void rd_graph_alloc_slot(knl_session_t *session, log_entry_t *log)
{
    rd_graph_alloc_slot_t *redo = NULL;
    uint32 payload;
    uint32 need;
    char *cursor = NULL;

    if (session == NULL || session->curr_page == NULL || log == NULL) {
        return;
    }
    payload = graph_redo_payload(log);
    if (payload < sizeof(rd_graph_alloc_slot_t)) {
        return;
    }
    redo = (rd_graph_alloc_slot_t *)log->data;
    need = (uint32)sizeof(rd_graph_alloc_slot_t) + redo->itl_bytes + redo->slot_size;
    if (redo->itl_bytes > payload || redo->slot_size > payload || need > payload) {
        return;
    }
    cursor = log->data + sizeof(rd_graph_alloc_slot_t);
    if (((page_head_t *)session->curr_page)->type == PAGE_TYPE_GRAPH_EDGE) {
        (void)graph_edge_apply_alloc((uint8 *)session->curr_page, DEFAULT_PAGE_SIZE(session), redo->slot_id,
            redo->free_hint, redo->used_slots, redo->itl_id, redo->itl_count, (uint8 *)cursor, redo->itl_bytes,
            (uint8 *)cursor + redo->itl_bytes, redo->slot_size);
        return;
    }
    (void)graph_slot_apply_alloc((uint8 *)session->curr_page, DEFAULT_PAGE_SIZE(session), redo->slot_id,
        redo->free_hint, redo->used_slots, redo->itl_id, redo->itl_count, (uint8 *)cursor, redo->itl_bytes,
        (uint8 *)cursor + redo->itl_bytes, redo->slot_size);
}

void print_graph_alloc_slot(log_entry_t *log)
{
    rd_graph_alloc_slot_t *redo = (rd_graph_alloc_slot_t *)log->data;

    (void)printf("graph alloc slot page %u-%u slot %u hint %u used %u itl %u\n", (uint32)redo->page_id.file,
        redo->page_id.page, (uint32)redo->slot_id, (uint32)redo->free_hint, (uint32)redo->used_slots,
        (uint32)redo->itl_id);
}

void rd_graph_undo_alloc(knl_session_t *session, log_entry_t *log)
{
    rd_graph_undo_alloc_t *redo = NULL;
    uint32 payload;
    uint32 need;

    if (session == NULL || session->curr_page == NULL || log == NULL) {
        return;
    }
    payload = graph_redo_payload(log);
    if (payload < sizeof(rd_graph_undo_alloc_t)) {
        return;
    }
    redo = (rd_graph_undo_alloc_t *)log->data;
    need = (uint32)sizeof(rd_graph_undo_alloc_t) + redo->slot_size;
    if (redo->slot_size > payload || need > payload) {
        return;
    }
    if (((page_head_t *)session->curr_page)->type == PAGE_TYPE_GRAPH_EDGE) {
        (void)graph_edge_apply_undo((uint8 *)session->curr_page, DEFAULT_PAGE_SIZE(session), redo->slot_id,
            redo->free_hint, redo->used_slots, (uint8 *)log->data + sizeof(rd_graph_undo_alloc_t), redo->slot_size);
        return;
    }
    (void)graph_slot_apply_undo((uint8 *)session->curr_page, DEFAULT_PAGE_SIZE(session), redo->slot_id,
        redo->free_hint, redo->used_slots, (uint8 *)log->data + sizeof(rd_graph_undo_alloc_t), redo->slot_size);
}

void print_graph_undo_alloc(log_entry_t *log)
{
    rd_graph_undo_alloc_t *redo = (rd_graph_undo_alloc_t *)log->data;

    (void)printf("graph undo alloc page %u-%u slot %u hint %u used %u\n", (uint32)redo->page_id.file,
        redo->page_id.page, (uint32)redo->slot_id, (uint32)redo->free_hint, (uint32)redo->used_slots);
}

void graph_apply_page_bytes(knl_session_t *session, char *page, uint16 offset, const char *src, uint16 size)
{
    uint32 page_size;
    uint32 pcn_at;
    uint32 tail_at;
    uint32 i;

    if (session == NULL || page == NULL || src == NULL || size == 0) {
        return;
    }
    page_size = DEFAULT_PAGE_SIZE(session);
    pcn_at = (uint32)OFFSET_OF(page_head_t, pcn);
    tail_at = page_size - (uint32)sizeof(page_tail_t);
    if ((uint32)offset + size > page_size) {
        return;
    }
    for (i = 0; i < size; i++) {
        uint32 at = (uint32)offset + i;
        if ((at >= pcn_at && at < pcn_at + sizeof(uint32)) || at >= tail_at) {
            continue;
        }
        page[at] = src[i];
    }
}

void rd_graph_update_bytes(knl_session_t *session, log_entry_t *log)
{
    rd_graph_update_bytes_t *redo = NULL;
    uint32 payload;

    if (session == NULL || session->curr_page == NULL || log == NULL) {
        return;
    }
    payload = graph_redo_payload(log);
    if (payload < sizeof(rd_graph_update_bytes_t)) {
        return;
    }
    redo = (rd_graph_update_bytes_t *)log->data;
    if ((uint32)sizeof(rd_graph_update_bytes_t) + redo->size > payload ||
        (uint32)redo->offset + redo->size > DEFAULT_PAGE_SIZE(session)) {
        return;
    }
    graph_apply_page_bytes(session, (char *)session->curr_page, redo->offset,
        log->data + sizeof(rd_graph_update_bytes_t), redo->size);
}

void print_graph_update_bytes(log_entry_t *log)
{
    rd_graph_update_bytes_t *redo = (rd_graph_update_bytes_t *)log->data;

    (void)printf("graph update bytes page %u-%u offset %u size %u\n", (uint32)redo->page_id.file, redo->page_id.page,
        (uint32)redo->offset, (uint32)redo->size);
}

void rd_graph_free_dir(knl_session_t *session, log_entry_t *log)
{
    rd_graph_free_dir_t *redo = NULL;
    page_head_t *page = NULL;
    uint32 payload;

    if (session == NULL || session->curr_page == NULL || log == NULL) {
        return;
    }
    payload = graph_redo_payload(log);
    if (payload < sizeof(rd_graph_free_dir_t)) {
        return;
    }
    redo = (rd_graph_free_dir_t *)log->data;
    page = (page_head_t *)session->curr_page;
    if (page->type == PAGE_TYPE_GRAPH_FREE_DIR) {
        graph_free_dir_header_t *header =
            (graph_free_dir_header_t *)((char *)page + PAGE_HEAD_SIZE + sizeof(graph_page_identity_t));
        uint32 *items = (uint32 *)((char *)header + sizeof(*header));

        if (header->page_role == GRAPH_FREE_ROLE_STACK && redo->entry_count <= header->entry_capacity) {
            if (redo->logical_page != 0xFFFFFFFFU && redo->entry_count > 0) {
                items[redo->entry_count - 1u] = redo->logical_page;
            }
            header->entry_count = redo->entry_count;
        }
        return;
    }
    if (page->type == PAGE_TYPE_GRAPH_EDGE) {
        graph_edge_page_header_t *header = graph_edge_header((uint8 *)page, DEFAULT_PAGE_SIZE(session));

        if (header != NULL) {
            header->flags = redo->flags;
        }
        return;
    }
    if (page->type == PAGE_TYPE_GRAPH_ADJ_DIR) {
        graph_adj_dir_page_header_t *header =
            (graph_adj_dir_page_header_t *)((char *)page + PAGE_HEAD_SIZE + sizeof(graph_page_identity_t));

        header->flags = (uint8)redo->flags;
    }
}

void print_graph_free_dir(log_entry_t *log)
{
    rd_graph_free_dir_t *redo = (rd_graph_free_dir_t *)log->data;

    (void)printf("graph free dir page %u-%u logical %u count %u flags %u\n", (uint32)redo->page_id.file,
        redo->page_id.page, redo->logical_page, (uint32)redo->entry_count, (uint32)redo->flags);
}

static page_id_t graph_undo_page_id(undo_row_t *row)
{
    page_id_t page_id;

    page_id.file = (uint16)row->rowid.file;
    page_id.page = (uint32)row->rowid.page;
    page_id.aligned = 0;
    return page_id;
}

void graph_undo_alloc_slot(knl_session_t *session, undo_row_t *row, undo_page_t *page, int32 slot)
{
    undo_graph_alloc_t *undo = NULL;
    rd_graph_undo_alloc_t redo;
    graph_vertex_page_header_t *header = NULL;
    page_id_t page_id;
    uint8 *image = NULL;
    errno_t ret;

    (void)page;
    (void)slot;
    if (session == NULL || row == NULL || row->data_size < sizeof(undo_graph_alloc_t)) {
        return;
    }
    undo = (undo_graph_alloc_t *)row->data;
    if ((uint32)sizeof(undo_graph_alloc_t) + undo->before_size > row->data_size) {
        return;
    }
    page_id = graph_undo_page_id(row);
    image = (uint8 *)row->data + sizeof(undo_graph_alloc_t);
    buf_enter_page(session, page_id, LATCH_MODE_X, ENTER_PAGE_NORMAL);
    if (CURR_PAGE(session) == NULL) {
        buf_leave_page(session, OG_FALSE);
        return;
    }
    if (((page_head_t *)CURR_PAGE(session))->type == PAGE_TYPE_GRAPH_EDGE) {
        graph_edge_page_header_t *edge = graph_edge_header((uint8 *)CURR_PAGE(session), DEFAULT_PAGE_SIZE(session));
        uint16 used = 0;
        uint16 hint = 0;

        if (edge == NULL) {
            buf_leave_page(session, OG_FALSE);
            return;
        }
        used = edge->used_slots > 0 ? (uint16)(edge->used_slots - 1u) : 0;
        hint = edge->free_hint == UINT16_MAX ? undo->slot_id : (undo->slot_id < edge->free_hint ? undo->slot_id :
            edge->free_hint);
        (void)graph_edge_apply_undo((uint8 *)CURR_PAGE(session), DEFAULT_PAGE_SIZE(session), undo->slot_id, hint, used,
            image, undo->before_size);
        edge = graph_edge_header((uint8 *)CURR_PAGE(session), DEFAULT_PAGE_SIZE(session));
        ret = memset_sp(&redo, sizeof(redo), 0, sizeof(redo));
        knl_securec_check(ret);
        redo.page_id = page_id;
        redo.slot_id = undo->slot_id;
        redo.slot_size = undo->before_size;
        if (edge != NULL) {
            redo.free_hint = edge->free_hint;
            redo.used_slots = edge->used_slots;
        }
        {
            uint32 bytes = (uint32)sizeof(redo) + undo->before_size;
            char *buf = (char *)cm_push(session->stack, bytes);

            if (buf == NULL) {
                buf_leave_page(session, OG_TRUE);
                return;
            }
            ret = memcpy_sp(buf, bytes, &redo, sizeof(redo));
            knl_securec_check(ret);
            if (undo->before_size > 0) {
                ret = memcpy_sp(buf + sizeof(redo), undo->before_size, image, undo->before_size);
                knl_securec_check(ret);
            }
            log_put(session, RD_GRAPH_UNDO_ALLOC, buf, bytes, LOG_ENTRY_FLAG_NONE);
            cm_pop(session->stack);
        }
        buf_leave_page(session, OG_TRUE);
        return;
    }
    if (((page_head_t *)CURR_PAGE(session))->type != PAGE_TYPE_GRAPH_VERTEX) {
        buf_leave_page(session, OG_FALSE);
        return;
    }
    (void)graph_slot_undo_alloc((uint8 *)CURR_PAGE(session), DEFAULT_PAGE_SIZE(session), undo->slot_id, image,
        undo->before_size);
    header = graph_slot_header((uint8 *)CURR_PAGE(session), DEFAULT_PAGE_SIZE(session));
    ret = memset_sp(&redo, sizeof(redo), 0, sizeof(redo));
    knl_securec_check(ret);
    redo.page_id = page_id;
    redo.slot_id = undo->slot_id;
    redo.slot_size = undo->before_size;
    if (header != NULL) {
        redo.free_hint = header->free_hint;
        redo.used_slots = header->used_slots;
    }
    {
        uint32 bytes = (uint32)sizeof(redo) + undo->before_size;
        char *buf = (char *)cm_push(session->stack, bytes);

        if (buf == NULL) {
            buf_leave_page(session, OG_TRUE);
            return;
        }
        ret = memcpy_sp(buf, bytes, &redo, sizeof(redo));
        knl_securec_check(ret);
        if (undo->before_size > 0) {
            ret = memcpy_sp(buf + sizeof(redo), undo->before_size, image, undo->before_size);
            knl_securec_check(ret);
        }
        log_put(session, RD_GRAPH_UNDO_ALLOC, buf, bytes, LOG_ENTRY_FLAG_NONE);
        cm_pop(session->stack);
    }
    buf_leave_page(session, OG_TRUE);
}

void graph_undo_update_bytes(knl_session_t *session, undo_row_t *row, undo_page_t *page, int32 slot)
{
    undo_graph_update_t *undo = NULL;
    rd_graph_update_bytes_t redo;
    page_id_t page_id;
    char *image = NULL;
    errno_t ret;

    (void)page;
    (void)slot;
    if (session == NULL || row == NULL || row->data_size < sizeof(undo_graph_update_t)) {
        return;
    }
    undo = (undo_graph_update_t *)row->data;
    if ((uint32)sizeof(undo_graph_update_t) + undo->size > row->data_size) {
        return;
    }
    page_id = graph_undo_page_id(row);
    image = row->data + sizeof(undo_graph_update_t);
    buf_enter_page(session, page_id, LATCH_MODE_X, ENTER_PAGE_NORMAL);
    if (CURR_PAGE(session) == NULL || (uint32)undo->offset + undo->size > DEFAULT_PAGE_SIZE(session)) {
        buf_leave_page(session, OG_FALSE);
        return;
    }
    graph_apply_page_bytes(session, (char *)CURR_PAGE(session), undo->offset, image, undo->size);
    ret = memset_sp(&redo, sizeof(redo), 0, sizeof(redo));
    knl_securec_check(ret);
    redo.page_id = page_id;
    redo.offset = undo->offset;
    redo.size = undo->size;
    {
        uint32 bytes = (uint32)sizeof(redo) + undo->size;
        char *buf = (char *)cm_push(session->stack, bytes);

        if (buf == NULL) {
            buf_leave_page(session, OG_TRUE);
            return;
        }
        ret = memcpy_sp(buf, bytes, &redo, sizeof(redo));
        knl_securec_check(ret);
        ret = memcpy_sp(buf + sizeof(redo), undo->size, image, undo->size);
        knl_securec_check(ret);
        log_put(session, RD_GRAPH_UPDATE_BYTES, buf, bytes, LOG_ENTRY_FLAG_NONE);
        cm_pop(session->stack);
    }
    buf_leave_page(session, OG_TRUE);
}
