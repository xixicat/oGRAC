#include "knl_graph_freedir.h"
#include "knl_graph_compat.h"
#include "knl_graph_layout.h"

#include <string.h>

int graph_edge_free_bucket(uint16 slots_per_page, uint16 used_slots)
{
    uint32 allocatable;

    if (slots_per_page == 0 || used_slots > slots_per_page) {
        return -1;
    }
    allocatable = (uint32)slots_per_page - used_slots;
    if (allocatable == 0) {
        return -1;
    }
    if (allocatable * 4u <= slots_per_page) {
        return 3;
    }
    if (allocatable * 2u <= slots_per_page) {
        return 2;
    }
    if (allocatable * 4u <= (uint32)slots_per_page * 3u) {
        return 1;
    }
    return 0;
}

int graph_shared_free_bucket(uint32 free_bytes, uint8 direction)
{
    int band;
    int base;

    if (direction != GRAPH_ADJ_DIR_OUT && direction != GRAPH_ADJ_DIR_IN) {
        return -1;
    }
    if (free_bytes < GRAPH_SHARED_MIN_FREE) {
        return -1;
    }
    if (free_bytes < 256u) {
        band = 3;
    } else if (free_bytes < 1024u) {
        band = 2;
    } else if (free_bytes < 2056u) {
        band = 1;
    } else {
        band = 0;
    }
    base = direction == GRAPH_ADJ_DIR_IN ? 4 : 0;
    return base + band;
}

int graph_free_claim_checked_out(uint16 flags, uint16 active_itl)
{
    uint16 in_free = (uint16)(flags & GRAPH_EDGE_F_IN_FREE);
    uint16 checked = (uint16)(flags & GRAPH_EDGE_F_CHECKED_OUT);

    if (in_free != 0 && checked != 0) {
        return 0;
    }
    if (checked != 0 && active_itl == 0) {
        return 1;
    }
    return 0;
}

static graph_free_dir_header_t *graph_free_header(uint8 *page, uint32 page_size)
{
    if (page == NULL || page_size < GRAPH_PAGE_HEAD_SIZE + sizeof(graph_page_identity_t) +
        sizeof(graph_free_dir_header_t)) {
        return NULL;
    }
    return (graph_free_dir_header_t *)(page + GRAPH_PAGE_HEAD_SIZE + sizeof(graph_page_identity_t));
}

static uint16 graph_free_payload(uint32 page_size)
{
    return (uint16)(GRAPH_PAGE_HEAD_SIZE + sizeof(graph_page_identity_t) + sizeof(graph_free_dir_header_t));
}

status_t graph_free_index_format(uint8 *page, uint32 page_size, uint32 graph_id, uint32 segment_id)
{
    graph_free_dir_header_t *header = NULL;
    uint32 room;

    header = graph_free_header(page, page_size);
    if (header == NULL || page_size <= GRAPH_PAGE_TAIL_SIZE + graph_free_payload(page_size) ||
        graph_compat_format_writable(GRAPH_PAGE_TYPE_FREE_DIR, GRAPH_FORMAT_VERSION_V1) != OG_TRUE) {
        return OG_ERROR;
    }
    memset(page, 0, page_size);
    header = graph_free_header(page, page_size);
    header->free_dir_format_version = GRAPH_FORMAT_VERSION_V1;
    header->header_bytes = (uint8)sizeof(*header);
    header->page_role = GRAPH_FREE_ROLE_INDEX;
    header->graph_id = graph_id;
    header->segment_id = segment_id;
    header->next_logical_page_no = 0xFFFFFFFFU;
    room = page_size - GRAPH_PAGE_TAIL_SIZE - graph_free_payload(page_size);
    header->entry_capacity = (uint16)(room / sizeof(graph_free_dir_index_entry_t));
    header->entry_count = 0;
    return OG_SUCCESS;
}

status_t graph_free_stack_format(uint8 *page, uint32 page_size, uint32 graph_id, uint32 segment_id,
    uint16 schema_layout_id, uint16 slot_size, uint8 bucket_id)
{
    graph_free_dir_header_t *header = NULL;
    uint32 room;

    header = graph_free_header(page, page_size);
    if (header == NULL ||
        graph_compat_format_writable(GRAPH_PAGE_TYPE_FREE_DIR, GRAPH_FORMAT_VERSION_V1) != OG_TRUE) {
        return OG_ERROR;
    }
    memset(page, 0, page_size);
    header = graph_free_header(page, page_size);
    header->free_dir_format_version = GRAPH_FORMAT_VERSION_V1;
    header->header_bytes = (uint8)sizeof(*header);
    header->page_role = GRAPH_FREE_ROLE_STACK;
    header->graph_id = graph_id;
    header->segment_id = segment_id;
    header->schema_layout_id = schema_layout_id;
    header->slot_size = slot_size;
    header->bucket_id = bucket_id;
    header->next_logical_page_no = 0xFFFFFFFFU;
    room = page_size - GRAPH_PAGE_TAIL_SIZE - graph_free_payload(page_size);
    header->entry_capacity = (uint16)(room / sizeof(uint32));
    header->entry_count = 0;
    return OG_SUCCESS;
}

status_t graph_free_stack_push(uint8 *page, uint32 page_size, uint32 logical_page)
{
    graph_free_dir_header_t *header = graph_free_header(page, page_size);
    uint32 *items = NULL;
    uint16 i;

    if (header == NULL || header->page_role != GRAPH_FREE_ROLE_STACK) {
        return OG_ERROR;
    }
    items = (uint32 *)(page + graph_free_payload(page_size));
    for (i = 0; i < header->entry_count; i++) {
        if (items[i] == logical_page) {
            return OG_ERROR;
        }
    }
    if (header->entry_count >= header->entry_capacity) {
        return OG_ERROR;
    }
    items[header->entry_count] = logical_page;
    header->entry_count++;
    return OG_SUCCESS;
}

status_t graph_free_stack_pop(uint8 *page, uint32 page_size, uint32 *logical_page)
{
    graph_free_dir_header_t *header = graph_free_header(page, page_size);
    uint32 *items = NULL;

    if (header == NULL || logical_page == NULL || header->entry_count == 0) {
        return OG_ERROR;
    }
    items = (uint32 *)(page + graph_free_payload(page_size));
    header->entry_count--;
    *logical_page = items[header->entry_count];
    return OG_SUCCESS;
}

int graph_free_stack_contains(const uint8 *page, uint32 page_size, uint32 logical_page)
{
    const graph_free_dir_header_t *header = NULL;
    const uint32 *items = NULL;
    uint16 i;

    if (page == NULL) {
        return 0;
    }
    header = (const graph_free_dir_header_t *)(page + GRAPH_PAGE_HEAD_SIZE + sizeof(graph_page_identity_t));
    if (page_size < graph_free_payload(page_size) || header->page_role != GRAPH_FREE_ROLE_STACK) {
        return 0;
    }
    items = (const uint32 *)(page + graph_free_payload(page_size));
    for (i = 0; i < header->entry_count; i++) {
        if (items[i] == logical_page) {
            return 1;
        }
    }
    return 0;
}

int graph_free_stacks_hold(uint8 **pages, uint32 page_count, uint32 page_size, uint32 logical_page)
{
    uint32 i;

    if (pages == NULL) {
        return 0;
    }
    for (i = 0; i < page_count; i++) {
        if (pages[i] != NULL && graph_free_stack_contains(pages[i], page_size, logical_page)) {
            return 1;
        }
    }
    return 0;
}

status_t graph_free_stacks_push(uint8 **pages, uint32 page_count, uint32 page_size, int bucket, uint32 logical_page)
{
    if (pages == NULL || bucket < 0 || (uint32)bucket >= page_count) {
        return OG_ERROR;
    }
    if (graph_free_stacks_hold(pages, page_count, page_size, logical_page)) {
        return OG_ERROR;
    }
    return graph_free_stack_push(pages[bucket], page_size, logical_page);
}

status_t graph_free_index_set(uint8 *page, uint32 page_size, uint16 schema_layout_id, uint16 slot_size,
    uint8 bucket_id, uint32 head_logical_page, uint32 page_count)
{
    graph_free_dir_header_t *header = graph_free_header(page, page_size);
    graph_free_dir_index_entry_t *entries = NULL;
    uint16 i;

    if (header == NULL || header->page_role != GRAPH_FREE_ROLE_INDEX) {
        return OG_ERROR;
    }
    entries = (graph_free_dir_index_entry_t *)(page + graph_free_payload(page_size));
    for (i = 0; i < header->entry_count; i++) {
        if (entries[i].schema_layout_id == schema_layout_id && entries[i].slot_size == slot_size &&
            entries[i].bucket_id == bucket_id) {
            entries[i].head_logical_page_no = head_logical_page;
            entries[i].page_count = page_count;
            return OG_SUCCESS;
        }
    }
    if (header->entry_count >= header->entry_capacity) {
        return OG_ERROR;
    }
    memset(&entries[header->entry_count], 0, sizeof(entries[0]));
    entries[header->entry_count].schema_layout_id = schema_layout_id;
    entries[header->entry_count].slot_size = slot_size;
    entries[header->entry_count].bucket_id = bucket_id;
    entries[header->entry_count].head_logical_page_no = head_logical_page;
    entries[header->entry_count].page_count = page_count;
    header->entry_count++;
    return OG_SUCCESS;
}

status_t graph_free_index_find(const uint8 *page, uint32 page_size, uint16 schema_layout_id, uint16 slot_size,
    uint8 bucket_id, graph_free_dir_index_entry_t *entry)
{
    const graph_free_dir_header_t *header = NULL;
    const graph_free_dir_index_entry_t *entries = NULL;
    uint16 i;

    if (page == NULL || entry == NULL || page_size < graph_free_payload(page_size)) {
        return OG_ERROR;
    }
    header = (const graph_free_dir_header_t *)(page + GRAPH_PAGE_HEAD_SIZE + sizeof(graph_page_identity_t));
    entries = (const graph_free_dir_index_entry_t *)(page + graph_free_payload(page_size));
    for (i = 0; i < header->entry_count; i++) {
        if (entries[i].schema_layout_id == schema_layout_id && entries[i].slot_size == slot_size &&
            entries[i].bucket_id == bucket_id) {
            *entry = entries[i];
            return OG_SUCCESS;
        }
    }
    return OG_ERROR;
}
