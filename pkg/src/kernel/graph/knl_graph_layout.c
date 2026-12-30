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
 * knl_graph_layout.c
 *
 *
 * IDENTIFICATION
 * src/kernel/graph/knl_graph_layout.c
 *
 * -------------------------------------------------------------------------
 */
#include "knl_graph_layout.h"

typedef struct st_graph_format_entry {
    uint8 page_type;
    uint8 format_version;
    uint8 header_bytes;
} graph_format_entry_t;

static const graph_format_entry_t g_graph_formats[] = {
    { GRAPH_PAGE_TYPE_SEG_HEAD, GRAPH_FORMAT_VERSION_V1, 60 },
    { GRAPH_PAGE_TYPE_EXTENT_MAP, GRAPH_FORMAT_VERSION_V1, 24 },
    { GRAPH_PAGE_TYPE_VERTEX, GRAPH_FORMAT_VERSION_V1, 24 },
    { GRAPH_PAGE_TYPE_EDGE, GRAPH_FORMAT_VERSION_V1, 32 },
    { GRAPH_PAGE_TYPE_ADJ_DIR, GRAPH_FORMAT_VERSION_V1, 36 },
    { GRAPH_PAGE_TYPE_ADJ_DATA, GRAPH_FORMAT_VERSION_V1, 56 },
    { GRAPH_PAGE_TYPE_FREE_DIR, GRAPH_FORMAT_VERSION_V1, 32 },
};

static bool32 graph_page_size_ok(uint32 page_size)
{
    return page_size == GRAPH_PAGE_SIZE_8K || page_size == GRAPH_PAGE_SIZE_16K || page_size == GRAPH_PAGE_SIZE_32K;
}

static bool32 graph_slot_fits(uint32 page_size, uint32 header_bytes, uint32 itl_capacity, uint32 slot_size, uint32 slots)
{
    uint64 prefix;
    uint64 bitmap_bytes;
    uint64 aligned;
    uint64 used;

    bitmap_bytes = ((uint64)slots + 7u) / 8u;
    prefix = (uint64)GRAPH_PAGE_HEAD_SIZE + GRAPH_IDENTITY_BYTES_V1 + header_bytes +
        (uint64)itl_capacity * GRAPH_PCR_ITL_SIZE + bitmap_bytes;
    aligned = (prefix + 7u) & ~7ull;
    used = aligned + (uint64)slots * slot_size + GRAPH_PAGE_TAIL_SIZE;
    return used <= page_size;
}

static uint32 graph_max_slots(uint32 page_size, uint32 header_bytes, uint32 itl_capacity, uint32 slot_size)
{
    uint32 low = 0;
    uint32 high;
    uint32 best = 0;

    if (slot_size == 0 || page_size / slot_size == 0) {
        return 0;
    }
    high = page_size / slot_size;
    while (low <= high) {
        uint32 mid = low + (high - low) / 2u;
        if (graph_slot_fits(page_size, header_bytes, itl_capacity, slot_size, mid)) {
            best = mid;
            if (mid == high) {
                break;
            }
            low = mid + 1u;
        } else if (mid == 0) {
            break;
        } else {
            high = mid - 1u;
        }
    }
    return best;
}

static status_t graph_fill_layout(uint32 page_size, uint16 header_bytes, uint16 slot_size, uint8 itl_capacity,
    uint32 slot_cap, graph_fixed_page_layout_t *layout)
{
    uint32 slots;
    uint32 itl_offset;
    uint32 bitmap_offset;
    uint32 bitmap_bytes;
    uint32 slot_area;

    if (layout == NULL || !graph_page_size_ok(page_size) || itl_capacity == 0) {
        return OG_ERROR;
    }
    slots = graph_max_slots(page_size, header_bytes, itl_capacity, slot_size);
    if (slots == 0) {
        return OG_ERROR;
    }
    if (slot_cap != 0 && slots > slot_cap) {
        slots = slot_cap;
    }
    itl_offset = GRAPH_PAGE_HEAD_SIZE + GRAPH_IDENTITY_BYTES_V1 + header_bytes;
    bitmap_offset = itl_offset + (uint32)itl_capacity * GRAPH_PCR_ITL_SIZE;
    bitmap_bytes = (slots + 7u) / 8u;
    slot_area = (uint32)(((uint64)bitmap_offset + bitmap_bytes + 7u) & ~7ull);
    if (itl_offset > UINT16_MAX || bitmap_offset > UINT16_MAX || bitmap_bytes > UINT16_MAX ||
        slot_area > UINT16_MAX || slots > UINT16_MAX) {
        return OG_ERROR;
    }
    layout->slots_per_page = (uint16)slots;
    layout->itl_offset = (uint16)itl_offset;
    layout->bitmap_offset = (uint16)bitmap_offset;
    layout->bitmap_bytes = (uint16)bitmap_bytes;
    layout->slot_area_offset = (uint16)slot_area;
    layout->itl_capacity = itl_capacity;
    layout->slot_size = slot_size;
    return OG_SUCCESS;
}

static bool32 graph_vertex_slot_size(uint16 slot_size)
{
    return slot_size == 48 || slot_size == 56 || slot_size == 64;
}

static bool32 graph_edge_slot_size_ok(uint16 slot_size)
{
    return slot_size == 40 || slot_size == 48 || slot_size == 56 || slot_size == 64;
}

status_t graph_layout_vertex_page(uint32 page_size, uint16 slot_size, uint8 itl_capacity,
    graph_fixed_page_layout_t *layout)
{
    if (!graph_vertex_slot_size(slot_size)) {
        return OG_ERROR;
    }
    return graph_fill_layout(page_size, (uint16)sizeof(graph_vertex_page_header_t), slot_size, itl_capacity, 0, layout);
}

status_t graph_layout_edge_page(uint32 page_size, uint16 slot_size, uint8 itl_capacity,
    graph_fixed_page_layout_t *layout)
{
    if (!graph_edge_slot_size_ok(slot_size)) {
        return OG_ERROR;
    }
    return graph_fill_layout(page_size, (uint16)sizeof(graph_edge_page_header_t), slot_size, itl_capacity,
        GRAPH_EDGE_SLOTS_PER_PAGE_MAX, layout);
}

status_t graph_bitmap_mark_tail(uint8 *bitmap, uint16 bitmap_bytes, uint16 slots_per_page)
{
    uint32 need;
    uint32 used_bits;

    if (bitmap == NULL || slots_per_page == 0) {
        return OG_ERROR;
    }
    need = ((uint32)slots_per_page + 7u) / 8u;
    if ((uint32)bitmap_bytes != need) {
        return OG_ERROR;
    }
    used_bits = (uint32)slots_per_page & 7u;
    if (used_bits != 0) {
        bitmap[bitmap_bytes - 1] = (uint8)(bitmap[bitmap_bytes - 1] | (uint8)(0xffu << used_bits));
    }
    return OG_SUCCESS;
}

status_t graph_page_identity_init(graph_page_identity_t *identity, const graph_identity_fields_t *fields)
{
    if (identity == NULL || fields == NULL) {
        return OG_ERROR;
    }
    if (fields->segment_kind < GRAPH_SEG_VERTEX || fields->segment_kind > GRAPH_SEG_ADJ_DATA ||
        fields->page_generation == 0) {
        return OG_ERROR;
    }
    identity->identity_version = GRAPH_IDENTITY_VERSION_V1;
    identity->identity_bytes = GRAPH_IDENTITY_BYTES_V1;
    identity->segment_kind = fields->segment_kind;
    identity->reserved_zero = 0;
    identity->graph_id = fields->graph_id;
    identity->segment_id = fields->segment_id;
    identity->logical_page_no = fields->logical_page_no;
    identity->mapping_epoch = fields->mapping_epoch;
    identity->virtual_partition_id = fields->virtual_partition_id;
    identity->page_generation = fields->page_generation;
    return OG_SUCCESS;
}

status_t graph_page_identity_verify(const graph_page_identity_t *identity, const graph_page_identity_t *expect)
{
    if (identity == NULL) {
        return OG_ERROR;
    }
    if (identity->identity_version != GRAPH_IDENTITY_VERSION_V1 ||
        identity->identity_bytes != GRAPH_IDENTITY_BYTES_V1 || identity->reserved_zero != 0 ||
        identity->page_generation == 0) {
        return OG_ERROR;
    }
    if (expect == NULL) {
        return OG_SUCCESS;
    }
    if (identity->segment_kind != expect->segment_kind || identity->graph_id != expect->graph_id ||
        identity->segment_id != expect->segment_id || identity->logical_page_no != expect->logical_page_no ||
        identity->mapping_epoch != expect->mapping_epoch ||
        identity->virtual_partition_id != expect->virtual_partition_id ||
        identity->page_generation != expect->page_generation) {
        return OG_ERROR;
    }
    return OG_SUCCESS;
}

status_t graph_page_header_bytes(uint8 page_type, uint8 format_version, uint8 *header_bytes)
{
    uint32 i;

    if (header_bytes == NULL || format_version == 0 || format_version == GRAPH_FORMAT_VERSION_RESERVED) {
        return OG_ERROR;
    }
    for (i = 0; i < sizeof(g_graph_formats) / sizeof(g_graph_formats[0]); i++) {
        if (g_graph_formats[i].page_type == page_type && g_graph_formats[i].format_version == format_version) {
            *header_bytes = g_graph_formats[i].header_bytes;
            return OG_SUCCESS;
        }
    }
    return OG_ERROR;
}

status_t graph_page_format_check(uint8 page_type, uint8 format_version, uint8 header_bytes)
{
    uint8 registered = 0;

    if (graph_page_header_bytes(page_type, format_version, &registered) != OG_SUCCESS) {
        return OG_ERROR;
    }
    if (header_bytes != registered || (header_bytes % 4u) != 0) {
        return OG_ERROR;
    }
    return OG_SUCCESS;
}
