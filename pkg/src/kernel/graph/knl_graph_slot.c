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
 * knl_graph_slot.c
 *
 *
 * IDENTIFICATION
 * src/kernel/graph/knl_graph_slot.c
 *
 * -------------------------------------------------------------------------
 */
#include "knl_graph_slot.h"
#include "knl_graph_compat.h"

#include <string.h>

static int graph_slot_ready(uint8 *page, uint32 page_size, graph_vertex_page_header_t **header)
{
    graph_vertex_page_header_t *got = NULL;

    if (page == NULL || page_size < GRAPH_PAGE_HEAD_SIZE + sizeof(graph_page_identity_t) +
        sizeof(graph_vertex_page_header_t)) {
        return 0;
    }
    got = (graph_vertex_page_header_t *)(page + GRAPH_PAGE_HEAD_SIZE + sizeof(graph_page_identity_t));
    if (got->vertex_format_version != GRAPH_FORMAT_VERSION_V1 || got->slots_per_page == 0 ||
        got->slot_size == 0 || got->bitmap_offset >= page_size || got->slot_area_offset >= page_size) {
        return 0;
    }
    *header = got;
    return 1;
}

graph_vertex_page_header_t *graph_slot_header(uint8 *page, uint32 page_size)
{
    graph_vertex_page_header_t *header = NULL;

    if (!graph_slot_ready(page, page_size, &header)) {
        return NULL;
    }
    return header;
}

static uint8 *graph_slot_bitmap(uint8 *page, const graph_vertex_page_header_t *header)
{
    return page + header->bitmap_offset;
}

uint8 *graph_slot_bytes(uint8 *page, uint32 page_size, uint16 slot_id)
{
    graph_vertex_page_header_t *header = NULL;
    uint32 offset;

    if (!graph_slot_ready(page, page_size, &header) || slot_id >= header->slots_per_page) {
        return NULL;
    }
    offset = (uint32)header->slot_area_offset + (uint32)slot_id * header->slot_size;
    if (offset + header->slot_size > page_size) {
        return NULL;
    }
    return page + offset;
}

int graph_slot_bit(const uint8 *page, uint32 page_size, uint16 slot_id)
{
    graph_vertex_page_header_t *header = NULL;
    uint8 *bitmap = NULL;

    if (!graph_slot_ready((uint8 *)page, page_size, &header) || slot_id >= header->slots_per_page) {
        return -1;
    }
    bitmap = graph_slot_bitmap((uint8 *)page, header);
    return (bitmap[slot_id >> 3] & (uint8)(1u << (slot_id & 7))) != 0;
}

static void graph_slot_set_bit(uint8 *page, graph_vertex_page_header_t *header, uint16 slot_id, int value)
{
    uint8 *bitmap = graph_slot_bitmap(page, header);
    uint8 mask = (uint8)(1u << (slot_id & 7));

    if (value) {
        bitmap[slot_id >> 3] = (uint8)(bitmap[slot_id >> 3] | mask);
    } else {
        bitmap[slot_id >> 3] = (uint8)(bitmap[slot_id >> 3] & (uint8)~mask);
    }
}

status_t graph_slot_format(uint8 *page, uint32 page_size, uint16 slot_size, uint8 itl_capacity,
    const graph_page_identity_t *identity)
{
    graph_fixed_page_layout_t layout;
    graph_vertex_page_header_t *header = NULL;
    graph_page_identity_t *stored = NULL;

    if (page == NULL || identity == NULL ||
        graph_compat_require_write(GRAPH_PAGE_TYPE_VERTEX, identity) != OG_SUCCESS ||
        graph_layout_vertex_page(page_size, slot_size, itl_capacity, &layout) != OG_SUCCESS) {
        return OG_ERROR;
    }
    memset(page, 0, page_size);
    stored = (graph_page_identity_t *)(page + GRAPH_PAGE_HEAD_SIZE);
    *stored = *identity;
    header = (graph_vertex_page_header_t *)(page + GRAPH_PAGE_HEAD_SIZE + sizeof(graph_page_identity_t));
    header->vertex_format_version = GRAPH_FORMAT_VERSION_V1;
    header->header_bytes = (uint8)sizeof(*header);
    header->slot_size = layout.slot_size;
    header->slots_per_page = layout.slots_per_page;
    header->used_slots = 0;
    header->free_hint = 0;
    header->bitmap_offset = layout.bitmap_offset;
    header->bitmap_bytes = layout.bitmap_bytes;
    header->itl_offset = layout.itl_offset;
    header->slot_area_offset = layout.slot_area_offset;
    header->itl_count = 0;
    header->itl_capacity = layout.itl_capacity;
    if (graph_bitmap_mark_tail(page + layout.bitmap_offset, layout.bitmap_bytes, layout.slots_per_page) !=
        OG_SUCCESS) {
        return OG_ERROR;
    }
    return OG_SUCCESS;
}

status_t graph_slot_alloc(uint8 *page, uint32 page_size, uint16 *slot_id, uint8 itl_id, uint32 label_set_id,
    uint16 schema_layout_id)
{
    graph_vertex_page_header_t *header = NULL;
    uint16 slots;
    uint16 scanned;
    uint16 n;
    uint16 start;
    uint8 *slot = NULL;
    graph_vertex_slot_0_t *body = NULL;

    if (slot_id == NULL || !graph_slot_ready(page, page_size, &header)) {
        return OG_ERROR;
    }
    if (header->used_slots >= header->slots_per_page || header->free_hint == UINT16_MAX) {
        return OG_ERROR;
    }
    slots = header->slots_per_page;
    start = header->free_hint;
    if (start >= slots) {
        return OG_ERROR;
    }
    n = start;
    for (scanned = 0; scanned < slots; scanned++) {
        if (graph_slot_bit(page, page_size, n) == 0) {
            break;
        }
        n = (uint16)((n + 1u) % slots);
    }
    if (scanned == slots) {
        return OG_ERROR;
    }
    slot = graph_slot_bytes(page, page_size, n);
    if (slot == NULL) {
        return OG_ERROR;
    }
    memset(slot, 0, header->slot_size);
    body = (graph_vertex_slot_0_t *)slot;
    body->meta.flags = GRAPH_VERTEX_FLAG_ALLOCATED;
    body->meta.generation = 1;
    body->meta.label_set_id = label_set_id;
    body->meta.schema_layout_id = schema_layout_id;
    body->meta.itl_id = itl_id;
    graph_slot_set_bit(page, header, n, 1);
    header->used_slots++;
    if (header->used_slots == header->slots_per_page) {
        header->free_hint = UINT16_MAX;
    } else {
        header->free_hint = (uint16)((n + 1u) % slots);
    }
    *slot_id = n;
    return OG_SUCCESS;
}

status_t graph_slot_undo_alloc(uint8 *page, uint32 page_size, uint16 slot_id, const uint8 *before_image,
    uint16 before_size)
{
    graph_vertex_page_header_t *header = NULL;
    uint8 *slot = NULL;

    if (!graph_slot_ready(page, page_size, &header) || slot_id >= header->slots_per_page) {
        return OG_ERROR;
    }
    if (graph_slot_bit(page, page_size, slot_id) == 0) {
        return OG_SUCCESS;
    }
    slot = graph_slot_bytes(page, page_size, slot_id);
    if (slot == NULL) {
        return OG_ERROR;
    }
    if (before_image != NULL && before_size > 0) {
        if (before_size > header->slot_size) {
            before_size = header->slot_size;
        }
        memcpy(slot, before_image, before_size);
        if (before_size < header->slot_size) {
            memset(slot + before_size, 0, header->slot_size - before_size);
        }
    }
    graph_slot_set_bit(page, header, slot_id, 0);
    if (header->used_slots > 0) {
        header->used_slots--;
    }
    if (header->free_hint == UINT16_MAX || slot_id < header->free_hint) {
        header->free_hint = slot_id;
    }
    return OG_SUCCESS;
}

status_t graph_slot_apply_alloc(uint8 *page, uint32 page_size, uint16 slot_id, uint16 free_hint, uint16 used_slots,
    uint8 itl_id, uint8 itl_count, const uint8 *itl_bytes, uint16 itl_bytes_len, const uint8 *slot_image,
    uint16 slot_image_size)
{
    graph_vertex_page_header_t *header = NULL;
    uint8 *slot = NULL;
    uint32 itl_at;

    if (!graph_slot_ready(page, page_size, &header) || slot_id >= header->slots_per_page || slot_image == NULL) {
        return OG_ERROR;
    }
    slot = graph_slot_bytes(page, page_size, slot_id);
    if (slot == NULL) {
        return OG_ERROR;
    }
    if (slot_image_size > header->slot_size) {
        slot_image_size = header->slot_size;
    }
    memset(slot, 0, header->slot_size);
    memcpy(slot, slot_image, slot_image_size);
    graph_slot_set_bit(page, header, slot_id, 1);
    header->used_slots = used_slots;
    header->free_hint = free_hint;
    if (itl_bytes != NULL && itl_bytes_len > 0 && itl_id < header->itl_capacity) {
        itl_at = (uint32)header->itl_offset + (uint32)itl_id * itl_bytes_len;
        if (itl_at + itl_bytes_len <= page_size) {
            memcpy(page + itl_at, itl_bytes, itl_bytes_len);
        }
    }
    if (itl_count > header->itl_count && itl_count <= header->itl_capacity) {
        header->itl_count = itl_count;
    }
    return OG_SUCCESS;
}

status_t graph_slot_apply_undo(uint8 *page, uint32 page_size, uint16 slot_id, uint16 free_hint, uint16 used_slots,
    const uint8 *slot_image, uint16 slot_image_size)
{
    graph_vertex_page_header_t *header = NULL;
    uint8 *slot = NULL;

    if (!graph_slot_ready(page, page_size, &header) || slot_id >= header->slots_per_page) {
        return OG_ERROR;
    }
    slot = graph_slot_bytes(page, page_size, slot_id);
    if (slot == NULL) {
        return OG_ERROR;
    }
    graph_slot_set_bit(page, header, slot_id, 0);
    if (slot_image != NULL && slot_image_size > 0) {
        if (slot_image_size > header->slot_size) {
            slot_image_size = header->slot_size;
        }
        memset(slot, 0, header->slot_size);
        memcpy(slot, slot_image, slot_image_size);
    }
    header->used_slots = used_slots;
    header->free_hint = free_hint;
    return OG_SUCCESS;
}

status_t graph_slot_phase1_target(uint32 hwm, int last_page_full, uint32 *logical_page, uint32 *new_hwm)
{
    if (logical_page == NULL || new_hwm == NULL) {
        return OG_ERROR;
    }
    if (hwm == 0) {
        *logical_page = 0;
        *new_hwm = 1;
        return OG_SUCCESS;
    }
    if (!last_page_full) {
        *logical_page = hwm - 1;
        *new_hwm = hwm;
        return OG_SUCCESS;
    }
    if (hwm == UINT32_MAX) {
        return OG_ERROR;
    }
    *logical_page = hwm;
    *new_hwm = hwm + 1;
    return OG_SUCCESS;
}
