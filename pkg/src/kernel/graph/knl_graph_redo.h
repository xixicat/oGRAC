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

#ifdef __cplusplus
extern "C" {
#endif

typedef struct st_rd_graph_format_page {
    page_id_t page_id;
    uint32 logical_page_no;
    uint32 base_logical_extent_no;
    uint32 chunk_epoch;
    uint8 level;
    uint8 format_version;
    uint16 page_generation;
} rd_graph_format_page_t;

typedef struct st_rd_graph_extent_publish {
    page_id_t page_id;
    uint32 physical_page;
    uint16 physical_file;
    uint16 page_generation;
    uint32 ref_epoch;
    uint32 logical_extent_no;
    uint16 page_count;
    uint16 flags;
} rd_graph_extent_publish_t;

void rd_graph_format_page(knl_session_t *session, log_entry_t *log);
void print_graph_format_page(log_entry_t *log);
void rd_graph_extent_publish(knl_session_t *session, log_entry_t *log);
void print_graph_extent_publish(log_entry_t *log);

#ifdef __cplusplus
}
#endif

#endif
