#include "knl_graph_edgeimg.h"
#include "knl_graph_compat.h"

#include <string.h>

static int graph_edge_ready(uint8 *page, uint32 page_size, graph_edge_page_header_t **header)
{
    graph_edge_page_header_t *got = NULL;

    if (page == NULL || page_size < GRAPH_PAGE_HEAD_SIZE + sizeof(graph_page_identity_t) +
        sizeof(graph_edge_page_header_t)) {
        return 0;
    }
    got = (graph_edge_page_header_t *)(page + GRAPH_PAGE_HEAD_SIZE + sizeof(graph_page_identity_t));
    if (got->edge_format_version != GRAPH_FORMAT_VERSION_V1 || got->slots_per_page == 0 ||
        (got->slot_size != 40 && got->slot_size != 48 && got->slot_size != 56 && got->slot_size != 64)) {
        return 0;
    }
    *header = got;
    return 1;
}

graph_edge_page_header_t *graph_edge_header(uint8 *page, uint32 page_size)
{
    graph_edge_page_header_t *header = NULL;

    if (!graph_edge_ready(page, page_size, &header)) {
        return NULL;
    }
    return header;
}

uint8 *graph_edge_slot_bytes(uint8 *page, uint32 page_size, uint16 slot_id)
{
    graph_edge_page_header_t *header = NULL;
    uint32 offset;

    if (!graph_edge_ready(page, page_size, &header) || slot_id >= header->slots_per_page) {
        return NULL;
    }
    offset = (uint32)header->slot_area_offset + (uint32)slot_id * header->slot_size;
    if (offset + header->slot_size > page_size) {
        return NULL;
    }
    return page + offset;
}

static void graph_edge_set_bit(uint8 *page, graph_edge_page_header_t *header, uint16 slot_id, int value)
{
    uint8 *bitmap = page + header->bitmap_offset;
    uint8 mask = (uint8)(1u << (slot_id & 7));

    if (value) {
        bitmap[slot_id >> 3] = (uint8)(bitmap[slot_id >> 3] | mask);
    } else {
        bitmap[slot_id >> 3] = (uint8)(bitmap[slot_id >> 3] & (uint8)~mask);
    }
}

static int graph_edge_bit(const uint8 *page, graph_edge_page_header_t *header, uint16 slot_id)
{
    const uint8 *bitmap = page + header->bitmap_offset;

    return (bitmap[slot_id >> 3] & (uint8)(1u << (slot_id & 7))) != 0;
}

status_t graph_edge_format(uint8 *page, uint32 page_size, uint32 edge_type_id, uint16 schema_layout_id,
    uint16 slot_size, const graph_page_identity_t *identity)
{
    graph_fixed_page_layout_t layout;
    graph_edge_page_header_t *header = NULL;
    graph_page_identity_t *stored = NULL;

    if (slot_size == 0) {
        slot_size = 40;
    }
    if (page == NULL || identity == NULL ||
        graph_compat_require_write(GRAPH_PAGE_TYPE_EDGE, identity) != OG_SUCCESS ||
        graph_layout_edge_page(page_size, slot_size, GRAPH_EDGE_ITL_CAPACITY, &layout) != OG_SUCCESS) {
        return OG_ERROR;
    }
    memset(page, 0, page_size);
    stored = (graph_page_identity_t *)(page + GRAPH_PAGE_HEAD_SIZE);
    *stored = *identity;
    header = (graph_edge_page_header_t *)(page + GRAPH_PAGE_HEAD_SIZE + sizeof(graph_page_identity_t));
    header->edge_format_version = GRAPH_FORMAT_VERSION_V1;
    header->header_bytes = (uint8)sizeof(*header);
    header->schema_layout_id = schema_layout_id;
    header->edge_type_id = edge_type_id;
    header->slot_size = layout.slot_size;
    header->slots_per_page = layout.slots_per_page;
    header->bitmap_offset = layout.bitmap_offset;
    header->bitmap_bytes = layout.bitmap_bytes;
    header->itl_offset = layout.itl_offset;
    header->slot_area_offset = layout.slot_area_offset;
    header->itl_capacity = layout.itl_capacity;
    return graph_bitmap_mark_tail(page + layout.bitmap_offset, layout.bitmap_bytes, layout.slots_per_page);
}

status_t graph_edge_alloc(uint8 *page, uint32 page_size, uint16 *slot_id, uint8 itl_id, graph_vid_t src_vid,
    graph_vid_t dst_vid)
{
    graph_edge_page_header_t *header = NULL;
    uint16 slots;
    uint16 scanned;
    uint16 n;
    uint16 start;
    graph_edge_slot_0_t *body = NULL;

    if (slot_id == NULL || !graph_edge_ready(page, page_size, &header)) {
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
        if (graph_edge_bit(page, header, n) == 0) {
            body = (graph_edge_slot_0_t *)graph_edge_slot_bytes(page, page_size, n);
            if (body != NULL && body->meta.generation != 0xFFFFu) {
                break;
            }
        }
        n = (uint16)((n + 1u) % slots);
    }
    if (scanned == slots) {
        return OG_ERROR;
    }
    body = (graph_edge_slot_0_t *)graph_edge_slot_bytes(page, page_size, n);
    if (body == NULL) {
        return OG_ERROR;
    }
    {
        uint16 generation = body->meta.generation;
        memset(body, 0, header->slot_size);
        body->meta.generation = generation == 0 ? 1 : (uint16)(generation + 1u);
    }
    body->meta.flags = GRAPH_EDGE_M_ALLOCATED | GRAPH_EDGE_M_OUT_COPY | GRAPH_EDGE_M_IN_COPY;
    body->meta.edge_type_id = header->edge_type_id;
    body->meta.schema_layout_id = header->schema_layout_id;
    body->meta.itl_id = itl_id;
    body->src_vid = src_vid;
    body->dst_vid = dst_vid;
    body->property_rowid.file = 0xFFFF;
    graph_edge_set_bit(page, header, n, 1);
    header->used_slots++;
    if (header->used_slots == header->slots_per_page) {
        header->free_hint = UINT16_MAX;
    } else {
        header->free_hint = (uint16)((n + 1u) % slots);
    }
    *slot_id = n;
    return OG_SUCCESS;
}

status_t graph_edge_apply_alloc(uint8 *page, uint32 page_size, uint16 slot_id, uint16 free_hint, uint16 used_slots,
    uint8 itl_id, uint8 itl_count, const uint8 *itl_bytes, uint16 itl_bytes_len, const uint8 *slot_image,
    uint16 slot_image_size)
{
    graph_edge_page_header_t *header = NULL;
    uint8 *slot = NULL;
    uint32 itl_at;

    if (!graph_edge_ready(page, page_size, &header) || slot_id >= header->slots_per_page || slot_image == NULL) {
        return OG_ERROR;
    }
    slot = graph_edge_slot_bytes(page, page_size, slot_id);
    if (slot == NULL) {
        return OG_ERROR;
    }
    if (slot_image_size > header->slot_size) {
        slot_image_size = header->slot_size;
    }
    memset(slot, 0, header->slot_size);
    memcpy(slot, slot_image, slot_image_size);
    graph_edge_set_bit(page, header, slot_id, 1);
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

status_t graph_edge_apply_undo(uint8 *page, uint32 page_size, uint16 slot_id, uint16 free_hint, uint16 used_slots,
    const uint8 *slot_image, uint16 slot_image_size)
{
    graph_edge_page_header_t *header = NULL;
    uint8 *slot = NULL;

    if (!graph_edge_ready(page, page_size, &header) || slot_id >= header->slots_per_page) {
        return OG_ERROR;
    }
    if (graph_edge_bit(page, header, slot_id) == 0) {
        return OG_SUCCESS;
    }
    slot = graph_edge_slot_bytes(page, page_size, slot_id);
    if (slot == NULL) {
        return OG_ERROR;
    }
    graph_edge_set_bit(page, header, slot_id, 0);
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

status_t graph_edge_reclaim_slot(uint8 *page, uint32 page_size, uint16 slot_id, int retire)
{
    graph_edge_page_header_t *header = NULL;
    graph_edge_slot_0_t *body = NULL;

    if (!graph_edge_ready(page, page_size, &header) || slot_id >= header->slots_per_page) {
        return OG_ERROR;
    }
    body = (graph_edge_slot_0_t *)graph_edge_slot_bytes(page, page_size, slot_id);
    if (body == NULL || graph_edge_bit(page, header, slot_id) == 0) {
        return OG_ERROR;
    }
    if (retire) {
        body->meta.flags = (uint16)(body->meta.flags | GRAPH_EDGE_FLAG_RETIRED);
        return OG_SUCCESS;
    }
    graph_edge_set_bit(page, header, slot_id, 0);
    if (header->used_slots > 0) {
        header->used_slots--;
    }
    if (header->free_hint == UINT16_MAX || slot_id < header->free_hint) {
        header->free_hint = slot_id;
    }
    return OG_SUCCESS;
}
