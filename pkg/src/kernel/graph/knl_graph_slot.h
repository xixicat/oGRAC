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
 * knl_graph_slot.h
 *
 *
 * IDENTIFICATION
 * src/kernel/graph/knl_graph_slot.h
 *
 * -------------------------------------------------------------------------
 */
#ifndef __KNL_GRAPH_SLOT_H__
#define __KNL_GRAPH_SLOT_H__

#include "knl_graph_layout.h"

#ifdef __cplusplus
extern "C" {
#endif

#define GRAPH_VERTEX_ITL_CAPACITY 8u
#define GRAPH_ITL_DETACHED 0xFFu

status_t graph_slot_format(uint8 *page, uint32 page_size, uint16 slot_size, uint8 itl_capacity,
    const graph_page_identity_t *identity);
status_t graph_slot_alloc(uint8 *page, uint32 page_size, uint16 *slot_id, uint8 itl_id, uint32 label_set_id,
    uint16 schema_layout_id);
status_t graph_slot_undo_alloc(uint8 *page, uint32 page_size, uint16 slot_id, const uint8 *before_image,
    uint16 before_size);
int graph_slot_bit(const uint8 *page, uint32 page_size, uint16 slot_id);
status_t graph_slot_phase1_target(uint32 hwm, int last_page_full, uint32 *logical_page, uint32 *new_hwm);
status_t graph_slot_apply_alloc(uint8 *page, uint32 page_size, uint16 slot_id, uint16 free_hint, uint16 used_slots,
    uint8 itl_id, uint8 itl_count, const uint8 *itl_bytes, uint16 itl_bytes_len, const uint8 *slot_image,
    uint16 slot_image_size);
status_t graph_slot_apply_undo(uint8 *page, uint32 page_size, uint16 slot_id, uint16 free_hint, uint16 used_slots,
    const uint8 *slot_image, uint16 slot_image_size);
graph_vertex_page_header_t *graph_slot_header(uint8 *page, uint32 page_size);
uint8 *graph_slot_bytes(uint8 *page, uint32 page_size, uint16 slot_id);

#ifdef __cplusplus
}
#endif

#endif
