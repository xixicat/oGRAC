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

#include <stdio.h>

static void replay_onto_page(knl_session_t *session, log_entry_t *log, uint16 expect)
{
    errno_t ret;
    uint16 payload;

    if (session == NULL || session->curr_page == NULL || log == NULL || log->size < LOG_ENTRY_SIZE) {
        return;
    }
    payload = (uint16)(log->size - LOG_ENTRY_SIZE);
    if (payload != expect) {
        return;
    }
    ret = memcpy_sp((char *)session->curr_page + PAGE_HEAD_SIZE, expect, log->data, expect);
    knl_securec_check(ret);
}

void rd_graph_format_page(knl_session_t *session, log_entry_t *log)
{
    replay_onto_page(session, log, (uint16)sizeof(rd_graph_format_page_t));
}

void print_graph_format_page(log_entry_t *log)
{
    rd_graph_format_page_t *redo = (rd_graph_format_page_t *)log->data;

    (void)printf("graph format page %u-%u, logical %u, base %u, level %u, generation %u\n",
        (uint32)redo->page_id.file, redo->page_id.page, redo->logical_page_no, redo->base_logical_extent_no,
        (uint32)redo->level, (uint32)redo->page_generation);
}

void rd_graph_extent_publish(knl_session_t *session, log_entry_t *log)
{
    replay_onto_page(session, log, (uint16)sizeof(rd_graph_extent_publish_t));
}

void print_graph_extent_publish(log_entry_t *log)
{
    rd_graph_extent_publish_t *redo = (rd_graph_extent_publish_t *)log->data;

    (void)printf("graph extent publish page %u-%u, physical %u-%u, extent %u, pages %u, flags %u\n",
        (uint32)redo->page_id.file, redo->page_id.page, (uint32)redo->physical_file, redo->physical_page,
        redo->logical_extent_no, (uint32)redo->page_count, (uint32)redo->flags);
}
