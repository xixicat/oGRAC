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
