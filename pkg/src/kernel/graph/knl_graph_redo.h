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
 * knl_graph_redo.h
 *
 *
 * IDENTIFICATION
 * src/kernel/graph/knl_graph_redo.h
 *
 * -------------------------------------------------------------------------
 */
#ifndef __KNL_GRAPH_REDO_H__
#define __KNL_GRAPH_REDO_H__

#include "knl_log.h"
#include "knl_graph_persistent.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct st_rd_graph_format_page {
    page_id_t page_id;
    uint32 extent_size;
    uint8 page_type;
    uint8 reserved[3];
    uint32 body_size;
} rd_graph_format_page_t;

typedef struct st_rd_graph_extent_publish {
    page_id_t page_id;
    graph_mapping_page_ref_t root;
    uint32 next_logical_page_no;
    uint32 allocated_page_count;
} rd_graph_extent_publish_t;

void rd_graph_format_page(knl_session_t *session, log_entry_t *log);
void print_graph_format_page(log_entry_t *log);
void rd_graph_extent_publish(knl_session_t *session, log_entry_t *log);
void print_graph_extent_publish(log_entry_t *log);

#ifdef __cplusplus
}
#endif

#endif
