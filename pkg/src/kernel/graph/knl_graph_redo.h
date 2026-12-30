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
#include "knl_undo.h"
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

typedef struct st_rd_graph_alloc_slot {
    page_id_t page_id;
    uint16 slot_id;
    uint16 free_hint;
    uint16 used_slots;
    uint16 slot_size;
    uint8 itl_id;
    uint8 itl_count;
    uint16 itl_bytes;
    uint16 reserved;
} rd_graph_alloc_slot_t;

typedef struct st_rd_graph_undo_alloc {
    page_id_t page_id;
    uint16 slot_id;
    uint16 free_hint;
    uint16 used_slots;
    uint16 slot_size;
    uint16 reserved;
} rd_graph_undo_alloc_t;

typedef struct st_rd_graph_update_bytes {
    page_id_t page_id;
    uint16 offset;
    uint16 size;
} rd_graph_update_bytes_t;

typedef struct st_rd_graph_free_dir {
    page_id_t page_id;
    uint32 logical_page;
    uint16 entry_count;
    uint16 flags;
    uint8 kind;
    uint8 reserved[3];
} rd_graph_free_dir_t;

typedef struct st_undo_graph_alloc {
    uint16 slot_id;
    uint16 slot_size;
    uint16 before_size;
    uint16 reserved;
} undo_graph_alloc_t;

typedef struct st_undo_graph_update {
    uint16 offset;
    uint16 size;
} undo_graph_update_t;

void rd_graph_format_page(knl_session_t *session, log_entry_t *log);
void print_graph_format_page(log_entry_t *log);
void rd_graph_extent_publish(knl_session_t *session, log_entry_t *log);
void print_graph_extent_publish(log_entry_t *log);
void rd_graph_alloc_slot(knl_session_t *session, log_entry_t *log);
void print_graph_alloc_slot(log_entry_t *log);
void rd_graph_undo_alloc(knl_session_t *session, log_entry_t *log);
void print_graph_undo_alloc(log_entry_t *log);
void rd_graph_update_bytes(knl_session_t *session, log_entry_t *log);
void print_graph_update_bytes(log_entry_t *log);
void rd_graph_free_dir(knl_session_t *session, log_entry_t *log);
void print_graph_free_dir(log_entry_t *log);
void graph_undo_alloc_slot(knl_session_t *session, undo_row_t *row, undo_page_t *page, int32 slot);
void graph_undo_update_bytes(knl_session_t *session, undo_row_t *row, undo_page_t *page, int32 slot);
void graph_apply_page_bytes(knl_session_t *session, char *page, uint16 offset, const char *src, uint16 size);

#ifdef __cplusplus
}
#endif

#endif
