#include "knl_graph_excl.h"

#include "knl_graph_layout.h"
#include "knl_graph_compat.h"
#include "knl_graph_inline.h"
#include "knl_graph_slot.h"

#include <string.h>

static uint16 graph_excl_header_end(void)
{
    return (uint16)(GRAPH_PAGE_HEAD_SIZE + sizeof(graph_page_identity_t) + sizeof(graph_adj_dir_page_header_t));
}

static uint16 graph_data_header_end(void)
{
    return (uint16)(GRAPH_PAGE_HEAD_SIZE + sizeof(graph_page_identity_t) + sizeof(graph_adj_data_page_header_t));
}

static uint16 graph_excl_itl_limit(uint32 page_size, uint8 capacity)
{
    return (uint16)(page_size - GRAPH_PAGE_TAIL_SIZE - (uint32)capacity * GRAPH_PCR_ITL_SIZE);
}

static graph_adj_dir_page_header_t *graph_excl_header(uint8 *page, uint32 page_size)
{
    if (page == NULL || page_size < graph_excl_header_end() + 64u) {
        return NULL;
    }
    return (graph_adj_dir_page_header_t *)(page + GRAPH_PAGE_HEAD_SIZE + sizeof(graph_page_identity_t));
}

static const graph_adj_dir_page_header_t *graph_excl_header_c(const uint8 *page, uint32 page_size)
{
    return graph_excl_header((uint8 *)page, page_size);
}

static graph_adj_object_slot_t *graph_excl_slot(uint8 *page, uint32 page_size, uint16 index)
{
    uint16 limit = graph_excl_itl_limit(page_size, GRAPH_EXCL_ITL_CAPACITY);
    uint32 at = (uint32)limit - (uint32)(index + 1u) * sizeof(graph_adj_object_slot_t);

    if (at + sizeof(graph_adj_object_slot_t) > page_size) {
        return NULL;
    }
    return (graph_adj_object_slot_t *)(page + at);
}

static graph_adj_data_page_header_t *graph_data_header(uint8 *page, uint32 page_size)
{
    if (page == NULL || page_size < graph_data_header_end() + 64u) {
        return NULL;
    }
    return (graph_adj_data_page_header_t *)(page + GRAPH_PAGE_HEAD_SIZE + sizeof(graph_page_identity_t));
}

static graph_adj_slot_t *graph_data_slot(uint8 *page, uint32 page_size, uint16 index)
{
    uint16 limit = graph_excl_itl_limit(page_size, GRAPH_DATA_ITL_CAPACITY);
    uint32 at = (uint32)limit - (uint32)(index + 1u) * sizeof(graph_adj_slot_t);

    if (at + sizeof(graph_adj_slot_t) > page_size) {
        return NULL;
    }
    return (graph_adj_slot_t *)(page + at);
}

static uint16 graph_shared_itl_limit_local(uint32 page_size)
{
    return (uint16)(page_size - GRAPH_PAGE_TAIL_SIZE - (uint32)GRAPH_SHARED_ITL_CAPACITY * GRAPH_PCR_ITL_SIZE);
}

static int graph_shared_find_owner(const uint8 *page, uint32 page_size, graph_vid_t owner, uint16 *offset,
    uint16 *length)
{
    const graph_adj_dir_page_header_t *header = NULL;
    uint16 i;
    uint16 limit;

    if (page == NULL || offset == NULL || length == NULL) {
        return 0;
    }
    header = (const graph_adj_dir_page_header_t *)(page + GRAPH_PAGE_HEAD_SIZE + sizeof(graph_page_identity_t));
    limit = graph_shared_itl_limit_local(page_size);
    for (i = 0; i < header->object_count; i++) {
        uint32 at = (uint32)limit - (uint32)(i + 1u) * sizeof(graph_adj_object_slot_t);
        const graph_adj_object_slot_t *slot = (const graph_adj_object_slot_t *)(page + at);
        const graph_shared_owner_header_t *owner_hdr = NULL;

        if ((slot->flags & GRAPH_OBJ_ST_DELETED) != 0 || (slot->flags >> 4) != GRAPH_OBJ_KIND_OWNER_LISTS) {
            continue;
        }
        if ((uint32)slot->object_offset + sizeof(*owner_hdr) > page_size) {
            continue;
        }
        owner_hdr = (const graph_shared_owner_header_t *)(page + slot->object_offset);
        if (owner_hdr->owner_vid == owner) {
            *offset = slot->object_offset;
            *length = slot->object_length;
            return 1;
        }
    }
    return 0;
}

int graph_excl_kind_ok(uint8 kind, int shared_page)
{
    if (shared_page) {
        return kind == GRAPH_OBJ_KIND_OWNER_LISTS;
    }
    return kind == GRAPH_OBJ_KIND_DIR_ENTRY || kind == GRAPH_OBJ_KIND_TYPE_LIST ||
        kind == GRAPH_OBJ_KIND_SHARD_ARRAY || kind == GRAPH_OBJ_KIND_MIGRATION;
}

int graph_excl_locator_ok(uint8 kind, uint16 shard_count, uint16 object_slot)
{
    if (kind == GRAPH_OBJ_KIND_TYPE_LIST) {
        return shard_count == 1 && object_slot != GRAPH_LOCATOR_DATA_PAGE;
    }
    if (kind == GRAPH_OBJ_KIND_SHARD_ARRAY) {
        return shard_count > 1;
    }
    if (object_slot == GRAPH_LOCATOR_DATA_PAGE) {
        return shard_count == 1 && (kind == GRAPH_OBJ_KIND_DIR_ENTRY || kind == 0);
    }
    return 0;
}

int graph_excl_should_promote(const uint8 *page, uint32 page_size, graph_vid_t owner, uint32 edge_type)
{
    uint16 offset = 0;
    uint16 length = 0;
    uint32 count = 0;
    uint32 extra;

    if (graph_packed_count(page, page_size, owner, edge_type, &count) != OG_SUCCESS) {
        return 0;
    }
    if (count >= GRAPH_PACKED_MAX_ENTRIES) {
        return 1;
    }
    if (!graph_shared_find_owner(page, page_size, owner, &offset, &length)) {
        return 0;
    }
    extra = GRAPH_ENTRY_SIZE_32;
    if (count == 0) {
        extra += (uint32)sizeof(graph_packed_adj_list_header_t);
    }
    return (uint32)length + extra > GRAPH_PACKED_MAX_BYTES;
}

status_t graph_excl_format(uint8 *page, uint32 page_size, graph_vid_t owner, uint8 direction, uint32 directory_version,
    const graph_page_identity_t *identity)
{
    graph_adj_dir_page_header_t *header = NULL;
    graph_page_identity_t *stored = NULL;

    if (identity == NULL || owner == 0 || directory_version == 0 ||
        (direction != GRAPH_ADJ_DIR_OUT && direction != GRAPH_ADJ_DIR_IN) ||
        graph_compat_require_write(GRAPH_PAGE_TYPE_ADJ_DIR, identity) != OG_SUCCESS ||
        graph_excl_header(page, page_size) == NULL) {
        return OG_ERROR;
    }
    memset(page, 0, page_size);
    stored = (graph_page_identity_t *)(page + GRAPH_PAGE_HEAD_SIZE);
    *stored = *identity;
    header = graph_excl_header(page, page_size);
    header->adj_dir_format_version = GRAPH_FORMAT_VERSION_V1;
    header->header_bytes = (uint8)sizeof(*header);
    header->direction = direction;
    header->flags = GRAPH_ADJ_F_EXTERNAL;
    header->owner_vid = owner;
    header->directory_version = directory_version;
    header->free_begin = graph_excl_header_end();
    header->free_end = graph_excl_itl_limit(page_size, GRAPH_EXCL_ITL_CAPACITY);
    header->itl_capacity = GRAPH_EXCL_ITL_CAPACITY;
    header->next_page.logical_page_no = 0xFFFFFFFFU;
    header->next_page.object_slot = GRAPH_LOCATOR_DATA_PAGE;
    return OG_SUCCESS;
}

status_t graph_data_format(uint8 *page, uint32 page_size, graph_vid_t owner, uint8 direction, uint32 edge_type,
    uint16 schema_layout_id, uint32 directory_version, const graph_page_identity_t *identity)
{
    return graph_data_format_ex(page, page_size, owner, direction, edge_type, schema_layout_id, directory_version,
        GRAPH_ENTRY_SIZE_16, GRAPH_ENTRY_FORMAT_16, 0, 0, identity);
}

status_t graph_data_format_ex(uint8 *page, uint32 page_size, graph_vid_t owner, uint8 direction, uint32 edge_type,
    uint16 schema_layout_id, uint32 directory_version, uint16 entry_size, uint8 entry_format, uint8 sort_key,
    uint8 sort_desc, const graph_page_identity_t *identity)
{
    graph_adj_data_page_header_t *header = NULL;
    graph_page_identity_t *stored = NULL;

    if (identity == NULL || owner == 0 || edge_type == 0 || directory_version == 0 ||
        (direction != GRAPH_ADJ_DIR_OUT && direction != GRAPH_ADJ_DIR_IN) ||
        graph_compat_require_write(GRAPH_PAGE_TYPE_ADJ_DATA, identity) != OG_SUCCESS ||
        graph_data_header(page, page_size) == NULL || !graph_entry_size_ok(entry_size)) {
        return OG_ERROR;
    }
    memset(page, 0, page_size);
    stored = (graph_page_identity_t *)(page + GRAPH_PAGE_HEAD_SIZE);
    *stored = *identity;
    header = graph_data_header(page, page_size);
    header->adj_data_format_version = GRAPH_FORMAT_VERSION_V1;
    header->header_bytes = (uint8)sizeof(*header);
    header->schema_layout_id = schema_layout_id;
    header->owner_vid = owner;
    header->edge_type_id = edge_type;
    header->direction = direction;
    header->entry_format = entry_format;
    header->shard_id = 0;
    header->shard_count = 1;
    header->entry_size = entry_size;
    header->directory_version = directory_version;
    header->free_begin = graph_data_header_end();
    header->free_end = graph_excl_itl_limit(page_size, GRAPH_DATA_ITL_CAPACITY);
    header->itl_capacity = GRAPH_DATA_ITL_CAPACITY;
    header->next_page.logical_page_no = 0xFFFFFFFFU;
    header->next_page.object_slot = GRAPH_LOCATOR_DATA_PAGE;
    (void)sort_key;
    (void)sort_desc;
    return OG_SUCCESS;
}

static uint16 *graph_data_order(uint8 *page, uint32 page_size, const graph_adj_data_page_header_t *header)
{
    uint16 itl = graph_excl_itl_limit(page_size, GRAPH_DATA_ITL_CAPACITY);
    uint16 side = (uint16)(itl - header->slot_count * sizeof(graph_adj_slot_t));

    if (header->ordered_count == 0) {
        return NULL;
    }
    if (side < header->ordered_count * 2u) {
        return NULL;
    }
    return (uint16 *)(page + side - header->ordered_count * 2u);
}

static status_t graph_excl_place(uint8 *page, uint32 page_size, uint8 kind, const uint8 *bytes, uint16 length,
    uint16 *slot_index)
{
    graph_adj_dir_page_header_t *header = graph_excl_header(page, page_size);
    graph_adj_object_slot_t *slot = NULL;
    uint16 need;

    if (header == NULL || bytes == NULL || length == 0 || slot_index == NULL ||
        (header->flags & GRAPH_ADJ_F_EXTERNAL) == 0 || (header->flags & GRAPH_ADJ_F_SHARED) != 0) {
        return OG_ERROR;
    }
    need = (uint16)(length + sizeof(graph_adj_object_slot_t));
    if ((uint32)header->free_begin + need > header->free_end) {
        return OG_EAGAIN;
    }
    slot = graph_excl_slot(page, page_size, header->object_count);
    if (slot == NULL) {
        return OG_ERROR;
    }
    memcpy(page + header->free_begin, bytes, length);
    slot->object_offset = header->free_begin;
    slot->object_length = length;
    slot->generation = 1;
    slot->itl_id = 0;
    slot->flags = (uint8)(GRAPH_OBJ_ST_ALLOCATED | (kind << 4));
    *slot_index = header->object_count;
    header->object_count++;
    header->live_object_count++;
    header->free_begin = (uint16)(header->free_begin + length);
    header->free_end = (uint16)(header->free_end - sizeof(graph_adj_object_slot_t));
    return OG_SUCCESS;
}

status_t graph_excl_put_dir(uint8 *page, uint32 page_size, const graph_adj_dir_entry_t *entry, uint16 *slot_index)
{
    if (entry == NULL) {
        return OG_ERROR;
    }
    return graph_excl_place(page, page_size, GRAPH_OBJ_KIND_DIR_ENTRY, (const uint8 *)entry, (uint16)sizeof(*entry),
        slot_index);
}

status_t graph_excl_put_list(uint8 *page, uint32 page_size, uint32 edge_type, uint16 schema_layout_id,
    const graph_adj_entry_base_t *entries, uint32 count, uint16 *slot_index)
{
    return graph_excl_put_list_ex(page, page_size, edge_type, schema_layout_id, (const uint8 *)entries, count,
        GRAPH_ENTRY_SIZE_16, 0, 0, slot_index);
}

status_t graph_excl_put_list_ex(uint8 *page, uint32 page_size, uint32 edge_type, uint16 schema_layout_id,
    const uint8 *entries, uint32 count, uint16 entry_size, uint8 sort_key, uint8 sort_desc, uint16 *slot_index)
{
    uint8 image[GRAPH_PACKED_MAX_BYTES];
    graph_packed_adj_list_header_t list;
    uint16 length;

    if (count > GRAPH_PACKED_MAX_ENTRIES || (count > 0 && entries == NULL) || !graph_entry_size_ok(entry_size)) {
        return OG_ERROR;
    }
    length = (uint16)(sizeof(list) + count * entry_size);
    if (length > sizeof(image)) {
        return OG_ERROR;
    }
    memset(&list, 0, sizeof(list));
    list.edge_type_id = edge_type;
    list.schema_layout_id = schema_layout_id;
    list.entry_size = entry_size;
    list.entry_count = count;
    list.sort_key_id = sort_key;
    list.sort_desc = sort_desc;
    memcpy(image, &list, sizeof(list));
    if (count > 0) {
        memcpy(image + sizeof(list), entries, count * entry_size);
    }
    return graph_excl_place(page, page_size, GRAPH_OBJ_KIND_TYPE_LIST, image, length, slot_index);
}

status_t graph_excl_read_dir(const uint8 *page, uint32 page_size, graph_vid_t owner, uint8 direction,
    uint32 directory_version, uint16 slot_index, graph_adj_dir_entry_t *entry)
{
    const graph_adj_dir_page_header_t *header = graph_excl_header_c(page, page_size);
    const graph_adj_object_slot_t *slot = NULL;
    uint8 kind;

    if (header == NULL || entry == NULL || header->owner_vid != owner || header->direction != direction ||
        header->directory_version != directory_version || (header->flags & GRAPH_ADJ_F_EXTERNAL) == 0 ||
        (header->flags & GRAPH_ADJ_F_SHARED) != 0 || slot_index >= header->object_count) {
        return OG_ERROR;
    }
    slot = graph_excl_slot((uint8 *)page, page_size, slot_index);
    if (slot == NULL || (slot->flags & GRAPH_OBJ_ST_DELETED) != 0) {
        return OG_ERROR;
    }
    kind = (uint8)(slot->flags >> 4);
    if (kind == GRAPH_OBJ_KIND_SHARD_ARRAY || kind == GRAPH_OBJ_KIND_MIGRATION) {
        return OG_ERROR;
    }
    if (!graph_excl_kind_ok(kind, 0) || kind != GRAPH_OBJ_KIND_DIR_ENTRY ||
        slot->object_length != sizeof(*entry) ||
        (uint32)slot->object_offset + slot->object_length > page_size) {
        return OG_ERROR;
    }
    memcpy(entry, page + slot->object_offset, sizeof(*entry));
    if (entry->direction != direction) {
        return OG_ERROR;
    }
    return OG_SUCCESS;
}

status_t graph_excl_find_type(const uint8 *page, uint32 page_size, graph_vid_t owner, uint8 direction,
    uint32 directory_version, uint32 edge_type, uint16 *slot_index, graph_adj_dir_entry_t *entry)
{
    const graph_adj_dir_page_header_t *header = graph_excl_header_c(page, page_size);
    uint16 i;

    if (header == NULL || slot_index == NULL || entry == NULL) {
        return OG_ERROR;
    }
    for (i = 0; i < header->object_count; i++) {
        graph_adj_dir_entry_t got;

        if (graph_excl_read_dir(page, page_size, owner, direction, directory_version, i, &got) != OG_SUCCESS) {
            const graph_adj_object_slot_t *slot = graph_excl_slot((uint8 *)page, page_size, i);
            uint8 kind = slot == NULL ? 0 : (uint8)(slot->flags >> 4);

            if (slot != NULL && (slot->flags & GRAPH_OBJ_ST_DELETED) == 0 &&
                (kind == GRAPH_OBJ_KIND_SHARD_ARRAY || kind == GRAPH_OBJ_KIND_MIGRATION)) {
                return OG_ERROR;
            }
            continue;
        }
        if (got.edge_type_id == edge_type) {
            *slot_index = i;
            *entry = got;
            return OG_SUCCESS;
        }
    }
    return OG_EAGAIN;
}

status_t graph_excl_list_read(const uint8 *page, uint32 page_size, uint16 slot_index, uint32 index,
    graph_vid_t *neighbor, graph_eid_t *eid, uint32 *count)
{
    const graph_adj_dir_page_header_t *header = graph_excl_header_c(page, page_size);
    const graph_adj_object_slot_t *slot = NULL;
    const graph_packed_adj_list_header_t *list = NULL;
    graph_adj_entry_base_t item;

    if (header == NULL || count == NULL || slot_index >= header->object_count) {
        return OG_ERROR;
    }
    slot = graph_excl_slot((uint8 *)page, page_size, slot_index);
    if (slot == NULL || (slot->flags & GRAPH_OBJ_ST_DELETED) != 0 ||
        (slot->flags >> 4) != GRAPH_OBJ_KIND_TYPE_LIST ||
        slot->object_length < sizeof(*list) ||
        (uint32)slot->object_offset + slot->object_length > page_size) {
        return OG_ERROR;
    }
    list = (const graph_packed_adj_list_header_t *)(page + slot->object_offset);
    if (!graph_entry_size_ok(list->entry_size) ||
        (uint32)sizeof(*list) + (uint32)list->entry_count * list->entry_size != slot->object_length) {
        return OG_ERROR;
    }
    *count = list->entry_count;
    if (neighbor == NULL || eid == NULL) {
        return OG_SUCCESS;
    }
    if (index >= list->entry_count) {
        return OG_ERROR;
    }
    memcpy(&item, page + slot->object_offset + sizeof(*list) + index * list->entry_size, sizeof(item));
    *neighbor = item.neighbor_vid;
    *eid = item.eid;
    return OG_SUCCESS;
}

status_t graph_excl_list_read_ex(const uint8 *page, uint32 page_size, uint16 slot_index, uint32 index,
    graph_vid_t *neighbor, graph_eid_t *eid, uint32 *count, uint8 *entry, uint16 entry_cap, uint16 *entry_size)
{
    const graph_adj_dir_page_header_t *header = graph_excl_header_c(page, page_size);
    const graph_adj_object_slot_t *slot = NULL;
    const graph_packed_adj_list_header_t *list = NULL;
    graph_adj_entry_base_t item;

    if (header == NULL || count == NULL || slot_index >= header->object_count) {
        return OG_ERROR;
    }
    slot = graph_excl_slot((uint8 *)page, page_size, slot_index);
    if (slot == NULL || (slot->flags & GRAPH_OBJ_ST_DELETED) != 0 ||
        (slot->flags >> 4) != GRAPH_OBJ_KIND_TYPE_LIST ||
        slot->object_length < sizeof(*list) ||
        (uint32)slot->object_offset + slot->object_length > page_size) {
        return OG_ERROR;
    }
    list = (const graph_packed_adj_list_header_t *)(page + slot->object_offset);
    if (!graph_entry_size_ok(list->entry_size) ||
        (uint32)sizeof(*list) + (uint32)list->entry_count * list->entry_size != slot->object_length) {
        return OG_ERROR;
    }
    *count = list->entry_count;
    if (entry_size != NULL) {
        *entry_size = list->entry_size;
    }
    if (neighbor == NULL || eid == NULL) {
        return OG_SUCCESS;
    }
    if (index >= list->entry_count) {
        return OG_ERROR;
    }
    memcpy(&item, page + slot->object_offset + sizeof(*list) + index * list->entry_size, sizeof(item));
    *neighbor = item.neighbor_vid;
    *eid = item.eid;
    if (entry != NULL && entry_cap >= list->entry_size) {
        memcpy(entry, page + slot->object_offset + sizeof(*list) + index * list->entry_size, list->entry_size);
    }
    return OG_SUCCESS;
}

status_t graph_data_append(uint8 *page, uint32 page_size, graph_vid_t neighbor, graph_eid_t eid)
{
    return graph_data_append_ex(page, page_size, neighbor, eid, NULL, 0, 0, 0, 0, GRAPH_INLINE_STATE_VALID);
}

static int64 graph_data_decode_key(const uint8 *raw, uint8 width)
{
    int64 key = 0;
    int8 b1 = 0;
    int16 b2 = 0;
    int32 b4 = 0;

    if (raw == NULL || width == 0) {
        return 0;
    }
    if (width == 1) {
        memcpy(&b1, raw, 1);
        return b1;
    }
    if (width == 2) {
        memcpy(&b2, raw, 2);
        return b2;
    }
    if (width == 4) {
        memcpy(&b4, raw, 4);
        return b4;
    }
    memcpy(&key, raw, width > 8 ? 8 : width);
    return key;
}

static int64 graph_data_slot_key(uint8 *page, uint32 page_size, uint16 slot_id, uint8 sort_width)
{
    graph_adj_slot_t *slot = graph_data_slot(page, page_size, slot_id);
    uint8 width = sort_width;

    if (slot == NULL || slot->entry_length <= GRAPH_ENTRY_SIZE_16 + 2) {
        return 0;
    }
    if (width == 0) {
        width = (slot->entry_length >= GRAPH_ENTRY_SIZE_32) ? 4 : 4;
    }
    if ((uint16)(GRAPH_ENTRY_SIZE_16 + 2 + width) > slot->entry_length) {
        width = (uint8)(slot->entry_length - GRAPH_ENTRY_SIZE_16 - 2);
    }
    return graph_data_decode_key(page + slot->entry_offset + GRAPH_ENTRY_SIZE_16 + 2, width);
}

status_t graph_data_append_ex(uint8 *page, uint32 page_size, graph_vid_t neighbor, graph_eid_t eid, const uint8 *payload,
    uint16 payload_len, uint8 ordered, uint8 sort_desc, int64 sort_key, uint16 sort_state)
{
    return graph_data_append_exw(page, page_size, neighbor, eid, payload, payload_len, ordered, sort_desc, sort_key,
        sort_state, 0);
}

status_t graph_data_append_exw(uint8 *page, uint32 page_size, graph_vid_t neighbor, graph_eid_t eid, const uint8 *payload,
    uint16 payload_len, uint8 ordered, uint8 sort_desc, int64 sort_key, uint16 sort_state, uint8 sort_width)
{
    graph_adj_data_page_header_t *header = graph_data_header(page, page_size);
    graph_adj_slot_t *slot = NULL;
    uint8 item[GRAPH_ENTRY_SIZE_32];
    uint16 need;
    uint16 extra = 0;
    uint8 sorted;
    uint16 saved_order[512];
    uint16 saved_n = 0;

    if (header == NULL || !graph_entry_size_ok(header->entry_size) || header->shard_count == 0) {
        return OG_ERROR;
    }
    sorted = (uint8)(ordered || header->ordered_count != 0);
    if (sorted && header->ordered_count != 0) {
        uint16 *prev = graph_data_order(page, page_size, header);
        if (prev == NULL || header->ordered_count > 512) {
            return OG_ERROR;
        }
        saved_n = header->ordered_count;
        memcpy(saved_order, prev, (uint32)saved_n * sizeof(uint16));
    }
    extra = sorted ? 2 : 0;
    memset(item, 0, sizeof(item));
    {
        graph_adj_entry_base_t base;
        base.neighbor_vid = neighbor;
        base.eid = eid;
        memcpy(item, &base, sizeof(base));
    }
    if (payload != NULL && payload_len > 0 && header->entry_size > GRAPH_ENTRY_SIZE_16) {
        uint16 n = payload_len;
        if (n > (uint16)(header->entry_size - GRAPH_ENTRY_SIZE_16)) {
            n = (uint16)(header->entry_size - GRAPH_ENTRY_SIZE_16);
        }
        memcpy(item + GRAPH_ENTRY_SIZE_16, payload, n);
    }
    {
        uint16 reuse = header->slot_count;
        uint16 i;
        for (i = 0; i < header->slot_count; i++) {
            graph_adj_slot_t *held = graph_data_slot(page, page_size, i);
            if (held != NULL && (held->flags & GRAPH_OBJ_ST_ALLOCATED) == 0 && held->generation != 0xFFFFu) {
                reuse = i;
                break;
            }
        }
        need = (uint16)(header->entry_size + extra + (reuse == header->slot_count ? sizeof(graph_adj_slot_t) : 0));
        if ((uint32)header->free_begin + need > header->free_end) {
            return OG_EAGAIN;
        }
        slot = graph_data_slot(page, page_size, reuse);
        if (slot == NULL) {
            return OG_ERROR;
        }
        if (reuse < header->slot_count) {
            uint16 next_gen = (uint16)(slot->generation + 1u);
            if (slot->generation == 0xFFFFu || next_gen == 0) {
                return OG_ERROR;
            }
            memcpy(page + header->free_begin, item, header->entry_size);
            slot->entry_offset = header->free_begin;
            slot->entry_length = header->entry_size;
            slot->generation = next_gen;
            slot->itl_id = 0;
            slot->flags = GRAPH_OBJ_ST_ALLOCATED;
            header->free_begin = (uint16)(header->free_begin + header->entry_size);
            header->live_count++;
            if (sorted) {
                uint16 *order;
                uint16 pos = header->ordered_count;
                uint8 desc = sort_desc;
                header->ordered_count++;
                header->free_end = (uint16)(graph_excl_itl_limit(page_size, GRAPH_DATA_ITL_CAPACITY) -
                    header->slot_count * sizeof(graph_adj_slot_t) - header->ordered_count * 2u);
                order = graph_data_order(page, page_size, header);
                if (order == NULL) {
                    return OG_ERROR;
                }
                if (saved_n > 0) {
                    memmove(order, saved_order, (uint32)saved_n * sizeof(uint16));
                }
                for (i = 0; i + 1 < header->ordered_count; i++) {
                    int64 held_key = graph_data_slot_key(page, page_size, order[i], sort_width);
                    int take = 0;
                    if (sort_state == GRAPH_INLINE_STATE_NULL) {
                        take = desc ? (i == 0) : 0;
                    } else if (desc) {
                        take = sort_key > held_key;
                    } else {
                        take = sort_key < held_key;
                    }
                    if (take) {
                        pos = i;
                        break;
                    }
                }
                for (i = header->ordered_count - 1; i > pos; i--) {
                    order[i] = order[i - 1];
                }
                order[pos] = reuse;
            }
            return OG_SUCCESS;
        }
    }
    memcpy(page + header->free_begin, item, header->entry_size);
    slot->entry_offset = header->free_begin;
    slot->entry_length = header->entry_size;
    slot->generation = 1;
    slot->itl_id = 0;
    slot->flags = GRAPH_OBJ_ST_ALLOCATED;
    header->free_begin = (uint16)(header->free_begin + header->entry_size);
    header->slot_count++;
    header->live_count++;
    if (sorted) {
        uint16 *order;
        uint16 i;
        uint16 pos = header->ordered_count;
        uint8 desc = sort_desc;

        header->ordered_count++;
        header->free_end = (uint16)(graph_excl_itl_limit(page_size, GRAPH_DATA_ITL_CAPACITY) -
            header->slot_count * sizeof(graph_adj_slot_t) - header->ordered_count * 2u);
        order = graph_data_order(page, page_size, header);
        if (order == NULL) {
            return OG_ERROR;
        }
        if (saved_n > 0) {
            memmove(order, saved_order, (uint32)saved_n * sizeof(uint16));
        }
        for (i = 0; i + 1 < header->ordered_count; i++) {
            int64 held = graph_data_slot_key(page, page_size, order[i], sort_width);
            int take = 0;
            if (sort_state == GRAPH_INLINE_STATE_NULL) {
                take = desc ? (i == 0) : 0;
            } else if (desc) {
                take = sort_key > held;
            } else {
                take = sort_key < held;
            }
            if (take) {
                pos = i;
                break;
            }
        }
        for (i = header->ordered_count - 1; i > pos; i--) {
            order[i] = order[i - 1];
        }
        order[pos] = (uint16)(header->slot_count - 1u);
    } else {
        header->free_end = (uint16)(header->free_end - sizeof(graph_adj_slot_t));
    }
    return OG_SUCCESS;
}

static status_t graph_data_compact(uint8 *page, uint32 page_size, uint8 sort_desc, uint8 sort_width)
{
    graph_adj_data_page_header_t *header = graph_data_header(page, page_size);
    uint8 saved[512][GRAPH_ENTRY_SIZE_32];
    uint16 ids[512];
    uint16 n = 0;
    uint16 i;
    uint16 live = 0;

    if (header == NULL || header->slot_count > 512 || !graph_entry_size_ok(header->entry_size)) {
        return OG_ERROR;
    }
    for (i = 0; i < header->slot_count; i++) {
        graph_adj_slot_t *slot = graph_data_slot(page, page_size, i);
        if (slot == NULL || (slot->flags & GRAPH_OBJ_ST_DELETED) != 0 ||
            (slot->flags & GRAPH_OBJ_ST_ALLOCATED) == 0) {
            continue;
        }
        if (slot->entry_length == 0 || slot->entry_length > GRAPH_ENTRY_SIZE_32 ||
            (uint32)slot->entry_offset + slot->entry_length > page_size || n >= 512) {
            return OG_ERROR;
        }
        memcpy(saved[n], page + slot->entry_offset, slot->entry_length);
        ids[n] = i;
        n++;
    }
    header->free_begin = graph_data_header_end();
    for (i = 0; i < n; i++) {
        graph_adj_slot_t *slot = graph_data_slot(page, page_size, ids[i]);
        if (slot == NULL) {
            return OG_ERROR;
        }
        memcpy(page + header->free_begin, saved[i], slot->entry_length);
        slot->entry_offset = header->free_begin;
        header->free_begin = (uint16)(header->free_begin + slot->entry_length);
        live++;
    }
    header->live_count = live;
    if (header->ordered_count != 0) {
        header->free_end = (uint16)(graph_excl_itl_limit(page_size, GRAPH_DATA_ITL_CAPACITY) -
            header->slot_count * sizeof(graph_adj_slot_t) - header->ordered_count * 2u);
    } else {
        header->free_end = (uint16)(graph_excl_itl_limit(page_size, GRAPH_DATA_ITL_CAPACITY) -
            header->slot_count * sizeof(graph_adj_slot_t));
    }
    if (header->free_begin > header->free_end) {
        return OG_ERROR;
    }
    (void)sort_desc;
    (void)sort_width;
    return OG_SUCCESS;
}

status_t graph_data_split(uint8 *page, uint32 page_size, uint8 *fresh, uint32 fresh_size,
    const graph_page_identity_t *identity)
{
    return graph_data_split_ex(page, page_size, fresh, fresh_size, identity, 1, 0);
}

status_t graph_data_split_ex(uint8 *page, uint32 page_size, uint8 *fresh, uint32 fresh_size,
    const graph_page_identity_t *identity, uint8 sort_desc, uint8 sort_width)
{
    graph_adj_data_page_header_t *header = graph_data_header(page, page_size);
    graph_adj_data_page_header_t *next = NULL;
    uint16 live[512];
    uint16 live_n = 0;
    uint16 i;
    uint16 move;
    uint16 start;

    if (header == NULL || identity == NULL || header->live_count < 2 || header->slot_count > 512) {
        return OG_ERROR;
    }
    for (i = 0; i < header->slot_count; i++) {
        graph_adj_slot_t *slot = graph_data_slot(page, page_size, i);
        if (slot != NULL && (slot->flags & GRAPH_OBJ_ST_DELETED) == 0 && (slot->flags & GRAPH_OBJ_ST_ALLOCATED) != 0) {
            live[live_n++] = i;
        }
    }
    if (live_n != header->live_count || live_n < 2) {
        return OG_ERROR;
    }
    if (graph_data_format_ex(fresh, fresh_size, header->owner_vid, header->direction, header->edge_type_id,
        header->schema_layout_id, header->directory_version, header->entry_size, header->entry_format, 0, 0,
        identity) != OG_SUCCESS) {
        return OG_ERROR;
    }
    next = graph_data_header(fresh, fresh_size);
    next->next_page = header->next_page;
    next->shard_id = header->shard_id;
    next->shard_count = header->shard_count;
    if (header->ordered_count != 0) {
        uint16 *order = graph_data_order(page, page_size, header);
        live_n = 0;
        if (order == NULL) {
            return OG_ERROR;
        }
        for (i = 0; i < header->ordered_count; i++) {
            graph_adj_slot_t *slot = graph_data_slot(page, page_size, order[i]);
            if (slot != NULL && (slot->flags & GRAPH_OBJ_ST_DELETED) == 0 &&
                (slot->flags & GRAPH_OBJ_ST_ALLOCATED) != 0) {
                live[live_n++] = order[i];
            }
        }
    }
    move = (uint16)(live_n / 2u);
    start = (uint16)(live_n - move);
    for (i = start; i < live_n; i++) {
        graph_adj_slot_t *slot = graph_data_slot(page, page_size, live[i]);
        graph_adj_entry_base_t item;
        const uint8 *payload = NULL;
        uint16 payload_len = 0;
        int64 key;

        memcpy(&item, page + slot->entry_offset, sizeof(item));
        if (slot->entry_length > GRAPH_ENTRY_SIZE_16) {
            payload = page + slot->entry_offset + GRAPH_ENTRY_SIZE_16;
            payload_len = (uint16)(slot->entry_length - GRAPH_ENTRY_SIZE_16);
        }
        key = graph_data_slot_key(page, page_size, live[i], sort_width);
        if (graph_data_append_exw(fresh, fresh_size, item.neighbor_vid, item.eid, payload, payload_len,
            header->ordered_count != 0, sort_desc, key, GRAPH_INLINE_STATE_VALID, sort_width) != OG_SUCCESS) {
            return OG_ERROR;
        }
        if ((slot->flags & 0x08u) != 0) {
            uint16 moved_n = 0;
            uint16 s;
            graph_adj_data_page_header_t *fresh_header = graph_data_header(fresh, fresh_size);
            for (s = 0; fresh_header != NULL && s < fresh_header->slot_count; s++) {
                graph_adj_slot_t *fresh_slot = graph_data_slot(fresh, fresh_size, s);
                graph_adj_entry_base_t fresh_item;
                if (fresh_slot == NULL || (fresh_slot->flags & GRAPH_OBJ_ST_ALLOCATED) == 0 ||
                    (fresh_slot->flags & GRAPH_OBJ_ST_DELETED) != 0) {
                    continue;
                }
                memcpy(&fresh_item, fresh + fresh_slot->entry_offset, sizeof(fresh_item));
                if (fresh_item.eid == item.eid) {
                    fresh_slot->flags = (uint8)(fresh_slot->flags | 0x08u);
                    moved_n = 1;
                    break;
                }
            }
            if (moved_n == 0) {
                return OG_ERROR;
            }
        }
        slot->flags = (uint8)(slot->flags | GRAPH_OBJ_ST_DELETED);
        header->live_count--;
    }
    if (header->ordered_count != 0) {
        uint16 kept = 0;
        uint16 *order = graph_data_order(page, page_size, header);
        uint16 n;
        if (order == NULL) {
            return OG_ERROR;
        }
        for (n = 0; n < header->ordered_count; n++) {
            graph_adj_slot_t *slot = graph_data_slot(page, page_size, order[n]);
            if (slot != NULL && (slot->flags & GRAPH_OBJ_ST_DELETED) == 0) {
                order[kept++] = order[n];
            }
        }
        header->ordered_count = kept;
        header->free_end = (uint16)(graph_excl_itl_limit(page_size, GRAPH_DATA_ITL_CAPACITY) -
            header->slot_count * sizeof(graph_adj_slot_t) - header->ordered_count * 2u);
        if (kept > 0) {
            uint16 *moved = graph_data_order(page, page_size, header);
            if (moved == NULL) {
                return OG_ERROR;
            }
            memmove(moved, order, (uint32)kept * sizeof(uint16));
        }
    }
    return graph_data_compact(page, page_size, sort_desc, sort_width);
}

static void graph_hit_from_entry(graph_adj_hit_t *hit, const uint8 *entry, uint16 entry_size)
{
    graph_adj_entry_base_t item;

    memcpy(&item, entry, sizeof(item));
    hit->neighbor_vid = item.neighbor_vid;
    hit->eid = item.eid;
    hit->entry_size = entry_size;
    hit->inline_state = 0;
    memset(hit->inline_bytes, 0, sizeof(hit->inline_bytes));
    if (entry_size > GRAPH_ENTRY_SIZE_16) {
        uint16 n = (uint16)(entry_size - GRAPH_ENTRY_SIZE_16);
        if (n > sizeof(hit->inline_bytes)) {
            n = (uint16)sizeof(hit->inline_bytes);
        }
        memcpy(hit->inline_bytes, entry + GRAPH_ENTRY_SIZE_16, n);
        if (n >= 2) {
            memcpy(&hit->inline_state, hit->inline_bytes, sizeof(hit->inline_state));
        }
    }
}

status_t graph_data_scan(const uint8 *page, uint32 page_size, graph_vid_t owner, uint8 direction, uint32 edge_type,
    uint32 directory_version, graph_adj_hit_t *hits, uint32 cap, uint32 *count)
{
    const graph_adj_data_page_header_t *header = NULL;
    uint16 i;
    uint32 n = 0;

    if (page == NULL || count == NULL ||
        page_size < GRAPH_PAGE_HEAD_SIZE + sizeof(graph_page_identity_t) + sizeof(graph_adj_data_page_header_t)) {
        return OG_ERROR;
    }
    header = (const graph_adj_data_page_header_t *)(page + GRAPH_PAGE_HEAD_SIZE + sizeof(graph_page_identity_t));
    if (header->owner_vid != owner || header->direction != direction || header->edge_type_id != edge_type ||
        header->directory_version != directory_version || !graph_entry_size_ok(header->entry_size) ||
        header->shard_count == 0) {
        return OG_ERROR;
    }
    if (header->ordered_count != 0) {
        uint16 *order = graph_data_order((uint8 *)page, page_size, header);
        if (order == NULL) {
            return OG_ERROR;
        }
        for (i = 0; i < header->ordered_count; i++) {
            const graph_adj_slot_t *slot = graph_data_slot((uint8 *)page, page_size, order[i]);
            if (slot == NULL || (slot->flags & GRAPH_OBJ_ST_DELETED) != 0 ||
                (slot->flags & GRAPH_OBJ_ST_ALLOCATED) == 0) {
                continue;
            }
            if (slot->entry_length != header->entry_size ||
                (uint32)slot->entry_offset + slot->entry_length > page_size) {
                return OG_ERROR;
            }
            if (hits != NULL) {
                if (n >= cap) {
                    return OG_ERROR;
                }
                graph_hit_from_entry(&hits[n], page + slot->entry_offset, slot->entry_length);
            }
            n++;
        }
        *count = n;
        return OG_SUCCESS;
    }
    for (i = 0; i < header->slot_count; i++) {
        const graph_adj_slot_t *slot = graph_data_slot((uint8 *)page, page_size, i);

        if (slot == NULL || (slot->flags & GRAPH_OBJ_ST_DELETED) != 0 ||
            (slot->flags & GRAPH_OBJ_ST_ALLOCATED) == 0) {
            continue;
        }
        if ((slot->flags >> 4) != 0 || slot->entry_length != header->entry_size ||
            (uint32)slot->entry_offset + slot->entry_length > page_size) {
            return OG_ERROR;
        }
        if (hits != NULL) {
            if (n >= cap) {
                return OG_ERROR;
            }
            graph_hit_from_entry(&hits[n], page + slot->entry_offset, slot->entry_length);
        }
        n++;
    }
    *count = n;
    return OG_SUCCESS;
}

status_t graph_data_update_entry(uint8 *page, uint32 page_size, graph_eid_t eid, const uint8 *entry, uint16 entry_size,
    int64 sort_key, uint16 sort_state, uint16 *slot_id)
{
    return graph_data_update_entry_ex(page, page_size, eid, entry, entry_size, sort_key, sort_state, 1, 0, slot_id);
}

status_t graph_data_update_entry_ex(uint8 *page, uint32 page_size, graph_eid_t eid, const uint8 *entry, uint16 entry_size,
    int64 sort_key, uint16 sort_state, uint8 sort_desc, uint8 sort_width, uint16 *slot_id)
{
    graph_adj_data_page_header_t *header = graph_data_header(page, page_size);
    uint16 i;

    if (header == NULL || entry == NULL || entry_size != header->entry_size) {
        return OG_ERROR;
    }
    for (i = 0; i < header->slot_count; i++) {
        graph_adj_slot_t *slot = graph_data_slot(page, page_size, i);
        graph_adj_entry_base_t item;

        if (slot == NULL || (slot->flags & GRAPH_OBJ_ST_ALLOCATED) == 0) {
            continue;
        }
        memcpy(&item, page + slot->entry_offset, sizeof(item));
        if (item.eid != eid) {
            continue;
        }
        memcpy(page + slot->entry_offset, entry, entry_size);
        if (slot_id != NULL) {
            *slot_id = i;
        }
        if (header->ordered_count != 0) {
            uint16 *order = graph_data_order(page, page_size, header);
            uint16 at = 0;
            uint16 pos = 0;
            uint16 n;
            if (order == NULL) {
                return OG_ERROR;
            }
            for (n = 0; n < header->ordered_count; n++) {
                if (order[n] == i) {
                    at = n;
                    break;
                }
            }
            for (n = at; n + 1 < header->ordered_count; n++) {
                order[n] = order[n + 1];
            }
            header->ordered_count--;
            pos = header->ordered_count;
            for (n = 0; n < header->ordered_count; n++) {
                int64 held = graph_data_slot_key(page, page_size, order[n], sort_width);
                int take = 0;
                if (sort_state == GRAPH_INLINE_STATE_NULL) {
                    take = sort_desc ? (n == 0) : 0;
                } else if (sort_desc) {
                    take = sort_key > held;
                } else {
                    take = sort_key < held;
                }
                if (take) {
                    pos = n;
                    break;
                }
            }
            for (n = header->ordered_count; n > pos; n--) {
                order[n] = order[n - 1];
            }
            order[pos] = i;
            header->ordered_count++;
        }
        return OG_SUCCESS;
    }
    return OG_ERROR;
}

status_t graph_data_rewrite_payload(uint8 *page, uint32 page_size, graph_eid_t eid, const uint8 *payload,
    uint16 payload_len, int64 sort_key, uint16 sort_state, uint8 sort_desc, uint8 sort_width, graph_vid_t *neighbor,
    uint32 *next_logical, int *found)
{
    graph_adj_data_page_header_t *header = graph_data_header(page, page_size);
    uint16 i;
    uint8 entry[GRAPH_ENTRY_SIZE_32];

    if (found != NULL) {
        *found = 0;
    }
    if (header == NULL) {
        return OG_ERROR;
    }
    if (next_logical != NULL) {
        *next_logical = header->next_page.logical_page_no;
    }
    for (i = 0; i < header->slot_count; i++) {
        graph_adj_slot_t *slot = graph_data_slot(page, page_size, i);
        graph_adj_entry_base_t item;
        uint16 entry_size;

        if (slot == NULL || (slot->flags & GRAPH_OBJ_ST_ALLOCATED) == 0 ||
            (slot->flags & GRAPH_OBJ_ST_DELETED) != 0) {
            continue;
        }
        if (slot->entry_length < GRAPH_ENTRY_SIZE_16 ||
            (uint32)slot->entry_offset + slot->entry_length > page_size) {
            return OG_ERROR;
        }
        memcpy(&item, page + slot->entry_offset, sizeof(item));
        if (item.eid != eid) {
            continue;
        }
        entry_size = header->entry_size;
        if (entry_size < GRAPH_ENTRY_SIZE_16 || entry_size > GRAPH_ENTRY_SIZE_32) {
            return OG_ERROR;
        }
        memset(entry, 0, sizeof(entry));
        memcpy(entry, page + slot->entry_offset, GRAPH_ENTRY_SIZE_16);
        if (payload != NULL && payload_len > 0 && entry_size > GRAPH_ENTRY_SIZE_16) {
            uint16 n = payload_len;
            if (n > (uint16)(entry_size - GRAPH_ENTRY_SIZE_16)) {
                n = (uint16)(entry_size - GRAPH_ENTRY_SIZE_16);
            }
            memcpy(entry + GRAPH_ENTRY_SIZE_16, payload, n);
        }
        if (neighbor != NULL) {
            *neighbor = item.neighbor_vid;
        }
        if (found != NULL) {
            *found = 1;
        }
        return graph_data_update_entry_ex(page, page_size, eid, entry, entry_size, sort_key, sort_state, sort_desc,
            sort_width, NULL);
    }
    return OG_SUCCESS;
}

status_t graph_data_ordered_bounds(const uint8 *page, uint32 page_size, uint8 sort_width, int64 *newest, int64 *oldest,
    uint32 *live)
{
    const graph_adj_data_page_header_t *header;
    uint16 i;
    uint32 n = 0;
    int64 hi = 0;
    int64 lo = 0;

    if (page == NULL || newest == NULL || oldest == NULL || live == NULL) {
        return OG_ERROR;
    }
    header = (const graph_adj_data_page_header_t *)(page + GRAPH_PAGE_HEAD_SIZE + sizeof(graph_page_identity_t));
    if (header->ordered_count == 0) {
        *live = 0;
        return OG_SUCCESS;
    }
    for (i = 0; i < header->ordered_count; i++) {
        uint16 *order = graph_data_order((uint8 *)page, page_size, header);
        const graph_adj_slot_t *slot;
        int64 key;
        if (order == NULL) {
            return OG_ERROR;
        }
        slot = graph_data_slot((uint8 *)page, page_size, order[i]);
        if (slot == NULL || (slot->flags & GRAPH_OBJ_ST_DELETED) != 0 ||
            (slot->flags & GRAPH_OBJ_ST_ALLOCATED) == 0) {
            continue;
        }
        key = graph_data_slot_key((uint8 *)page, page_size, order[i], sort_width);
        if (n == 0) {
            hi = key;
            lo = key;
        } else {
            if (key > hi) {
                hi = key;
            }
            if (key < lo) {
                lo = key;
            }
        }
        n++;
    }
    *newest = hi;
    *oldest = lo;
    *live = n;
    return OG_SUCCESS;
}

status_t graph_data_delete_eid(uint8 *page, uint32 page_size, graph_eid_t eid, int *found)
{
    graph_adj_data_page_header_t *header = graph_data_header(page, page_size);
    uint16 i;

    if (found != NULL) {
        *found = 0;
    }
    if (header == NULL) {
        return OG_ERROR;
    }
    for (i = 0; i < header->slot_count; i++) {
        graph_adj_slot_t *slot = graph_data_slot(page, page_size, i);
        graph_adj_entry_base_t item;
        if (slot == NULL || (slot->flags & GRAPH_OBJ_ST_ALLOCATED) == 0 ||
            (slot->flags & GRAPH_OBJ_ST_DELETED) != 0) {
            continue;
        }
        memcpy(&item, page + slot->entry_offset, sizeof(item));
        if (item.eid != eid) {
            continue;
        }
        slot->flags = (uint8)(slot->flags | GRAPH_OBJ_ST_DELETED);
        if (header->live_count > 0) {
            header->live_count--;
        }
        if (found != NULL) {
            *found = 1;
        }
        return OG_SUCCESS;
    }
    return OG_SUCCESS;
}

static status_t graph_promote_collect(const uint8 *packed, uint32 packed_size, graph_vid_t owner, uint32 edge_type,
    uint32 want_type, graph_adj_entry_base_t *entries, uint32 cap, uint32 *count)
{
    uint32 n = 0;
    uint32 i;

    if (graph_packed_count(packed, packed_size, owner, want_type, &n) != OG_SUCCESS || n > cap) {
        return OG_ERROR;
    }
    for (i = 0; i < n; i++) {
        if (graph_packed_read(packed, packed_size, owner, want_type, i, &entries[i].neighbor_vid, &entries[i].eid) !=
            OG_SUCCESS) {
            return OG_ERROR;
        }
    }
    *count = n;
    (void)edge_type;
    return OG_SUCCESS;
}

uint16 graph_data_itl_limit(uint32 page_size)
{
    return graph_excl_itl_limit(page_size, GRAPH_DATA_ITL_CAPACITY);
}

status_t graph_data_slot_generation(const uint8 *page, uint32 page_size, uint16 slot_id, uint16 *generation)
{
    const graph_adj_data_page_header_t *header = graph_data_header((uint8 *)page, page_size);
    const graph_adj_slot_t *slot;

    if (header == NULL || generation == NULL || slot_id >= header->slot_count) {
        return OG_ERROR;
    }
    slot = graph_data_slot((uint8 *)page, page_size, slot_id);
    if (slot == NULL) {
        return OG_ERROR;
    }
    *generation = slot->generation;
    return OG_SUCCESS;
}

status_t graph_data_deleted_slot(const uint8 *page, uint32 page_size, uint16 slot_id, uint16 *generation, uint8 *itl_id)
{
    const graph_adj_data_page_header_t *header = graph_data_header((uint8 *)page, page_size);
    const graph_adj_slot_t *slot;

    if (header == NULL || generation == NULL || itl_id == NULL || slot_id >= header->slot_count) {
        return OG_ERROR;
    }
    slot = graph_data_slot((uint8 *)page, page_size, slot_id);
    if (slot == NULL || (slot->flags & GRAPH_OBJ_ST_ALLOCATED) == 0 || (slot->flags & GRAPH_OBJ_ST_DELETED) == 0) {
        return OG_EAGAIN;
    }
    *generation = slot->generation;
    *itl_id = slot->itl_id;
    return OG_SUCCESS;
}

status_t graph_data_bind_itl(uint8 *page, uint32 page_size, graph_eid_t eid, uint8 itl_id)
{
    graph_adj_data_page_header_t *header = graph_data_header(page, page_size);
    uint16 i;

    if (header == NULL) {
        return OG_ERROR;
    }
    for (i = 0; i < header->slot_count; i++) {
        graph_adj_slot_t *slot = graph_data_slot(page, page_size, i);
        graph_adj_entry_base_t item;
        if (slot == NULL || (slot->flags & GRAPH_OBJ_ST_ALLOCATED) == 0 ||
            (slot->flags & GRAPH_OBJ_ST_DELETED) == 0) {
            continue;
        }
        memcpy(&item, page + slot->entry_offset, sizeof(item));
        if (item.eid != eid) {
            continue;
        }
        slot->itl_id = itl_id;
        return OG_SUCCESS;
    }
    return OG_ERROR;
}

status_t graph_data_bind_slot_itl(uint8 *page, uint32 page_size, uint16 slot_id, uint8 itl_id)
{
    graph_adj_data_page_header_t *header = graph_data_header(page, page_size);
    graph_adj_slot_t *slot;

    if (header == NULL || slot_id >= header->slot_count) {
        return OG_ERROR;
    }
    slot = graph_data_slot(page, page_size, slot_id);
    if (slot == NULL) {
        return OG_ERROR;
    }
    slot->itl_id = itl_id;
    return OG_SUCCESS;
}

status_t graph_data_reclaim_slot(uint8 *page, uint32 page_size, uint16 slot_id, int retire)
{
    graph_adj_data_page_header_t *header = graph_data_header(page, page_size);
    graph_adj_slot_t *slot;
    uint16 saved[512];
    uint16 n = 0;
    uint16 i;
    uint16 *order;

    if (header == NULL || slot_id >= header->slot_count || header->ordered_count > 512) {
        return OG_ERROR;
    }
    slot = graph_data_slot(page, page_size, slot_id);
    if (slot == NULL || (slot->flags & GRAPH_OBJ_ST_ALLOCATED) == 0 || (slot->flags & GRAPH_OBJ_ST_DELETED) == 0) {
        return OG_ERROR;
    }
    if (header->ordered_count != 0) {
        order = graph_data_order(page, page_size, header);
        if (order == NULL) {
            return OG_ERROR;
        }
        for (i = 0; i < header->ordered_count; i++) {
            if (order[i] != slot_id) {
                saved[n++] = order[i];
            }
        }
        if (n != header->ordered_count) {
            header->ordered_count = n;
            header->free_end = (uint16)(graph_excl_itl_limit(page_size, GRAPH_DATA_ITL_CAPACITY) -
                header->slot_count * sizeof(graph_adj_slot_t) - header->ordered_count * 2u);
            if (header->ordered_count != 0) {
                order = graph_data_order(page, page_size, header);
                if (order == NULL) {
                    return OG_ERROR;
                }
                memcpy(order, saved, (uint32)n * sizeof(uint16));
            }
        }
    }
    if (retire || slot->generation == 0xFFFFu) {
        slot->flags = (uint8)(GRAPH_OBJ_ST_ALLOCATED | GRAPH_OBJ_ST_DELETED);
    } else {
        slot->flags = 0;
        slot->itl_id = GRAPH_ITL_DETACHED;
    }
    return graph_data_compact(page, page_size, 0, 0);
}

status_t graph_promote_image(const uint8 *packed, uint32 packed_size, graph_vid_t owner, uint8 direction,
    uint32 edge_type, uint16 schema_layout_id, graph_vid_t neighbor, graph_eid_t eid, uint8 *dir_page,
    uint32 dir_size, const graph_page_identity_t *dir_identity, uint8 *data_page, uint32 data_size,
    const graph_page_identity_t *data_identity, graph_adj_descriptor_t *root)
{
    return graph_promote_image_ex(packed, packed_size, owner, direction, edge_type, schema_layout_id, neighbor, eid,
        NULL, 0, 0, 0, 0, 0, dir_page, dir_size, dir_identity, data_page, data_size, data_identity, root);
}

status_t graph_promote_image_ex(const uint8 *packed, uint32 packed_size, graph_vid_t owner, uint8 direction,
    uint32 edge_type, uint16 schema_layout_id, graph_vid_t neighbor, graph_eid_t eid, const uint8 *payload,
    uint16 payload_len, uint8 ordered, uint8 sort_desc, int64 sort_key, uint8 sort_width, uint8 *dir_page,
    uint32 dir_size, const graph_page_identity_t *dir_identity, uint8 *data_page, uint32 data_size,
    const graph_page_identity_t *data_identity, graph_adj_descriptor_t *root)
{
    uint16 offset = 0;
    uint16 length = 0;
    uint16 cursor;
    uint32 types[16];
    uint32 type_n = 0;
    uint32 i;
    int saw = 0;

    if (root == NULL || !graph_shared_find_owner(packed, packed_size, owner, &offset, &length)) {
        return OG_ERROR;
    }
    if (graph_excl_format(dir_page, dir_size, owner, direction, 1, dir_identity) != OG_SUCCESS) {
        return OG_ERROR;
    }
    cursor = (uint16)(offset + sizeof(graph_shared_owner_header_t));
    while (cursor + sizeof(graph_packed_adj_list_header_t) <= (uint32)offset + length) {
        graph_packed_adj_list_header_t list;

        memcpy(&list, packed + cursor, sizeof(list));
        if (!graph_entry_size_ok(list.entry_size) || type_n >= 16) {
            return OG_ERROR;
        }
        types[type_n++] = list.edge_type_id;
        if (list.edge_type_id == edge_type) {
            saw = 1;
        }
        cursor = (uint16)(cursor + sizeof(list) + list.entry_count * list.entry_size);
    }
    if (!saw) {
        if (type_n >= 16) {
            return OG_ERROR;
        }
        types[type_n++] = edge_type;
    }
    for (i = 0; i < type_n; i++) {
        graph_adj_dir_entry_t dir;
        uint8 entries[(GRAPH_PACKED_MAX_ENTRIES + 1) * GRAPH_ENTRY_SIZE_32];
        uint32 count = 0;
        uint16 dir_slot = 0;
        uint16 list_slot = 0;
        uint16 entry_size = GRAPH_ENTRY_SIZE_16;
        int to_data;
        uint32 nread;

        if (graph_packed_count(packed, packed_size, owner, types[i], &count) != OG_SUCCESS ||
            count > GRAPH_PACKED_MAX_ENTRIES) {
            return OG_ERROR;
        }
        for (nread = 0; nread < count; nread++) {
            graph_vid_t got_n = 0;
            graph_eid_t got_e = 0;
            if (graph_packed_read_ex(packed, packed_size, owner, types[i], nread, &got_n, &got_e,
                entries + nread * GRAPH_ENTRY_SIZE_32, GRAPH_ENTRY_SIZE_32, &entry_size) != OG_SUCCESS) {
                return OG_ERROR;
            }
            if (entry_size != GRAPH_ENTRY_SIZE_32) {
                memmove(entries + nread * entry_size, entries + nread * GRAPH_ENTRY_SIZE_32, entry_size);
            }
        }
        if (types[i] == edge_type) {
            graph_adj_entry_base_t added;
            if (count >= GRAPH_PACKED_MAX_ENTRIES + 1) {
                return OG_ERROR;
            }
            memset(entries + count * entry_size, 0, entry_size);
            added.neighbor_vid = neighbor;
            added.eid = eid;
            memcpy(entries + count * entry_size, &added, sizeof(added));
            if (payload != NULL && payload_len > 0 && entry_size > GRAPH_ENTRY_SIZE_16) {
                uint16 ncopy = payload_len;
                if (ncopy > (uint16)(entry_size - GRAPH_ENTRY_SIZE_16)) {
                    ncopy = (uint16)(entry_size - GRAPH_ENTRY_SIZE_16);
                }
                memcpy(entries + count * entry_size + GRAPH_ENTRY_SIZE_16, payload, ncopy);
            }
            count++;
        }
        to_data = count > GRAPH_PACKED_MAX_ENTRIES;
        memset(&dir, 0, sizeof(dir));
        dir.edge_type_id = types[i];
        dir.direction = direction;
        dir.entry_format = graph_entry_format_of_size(entry_size);
        dir.shard_count = 1;
        dir.edge_count = count;
        dir.schema_layout_id = schema_layout_id;
        if (graph_excl_put_dir(dir_page, dir_size, &dir, &dir_slot) != OG_SUCCESS) {
            return OG_ERROR;
        }
        if (to_data) {
            uint32 n;
            if (data_page == NULL ||
                graph_data_format_ex(data_page, data_size, owner, direction, types[i], schema_layout_id, 1,
                    entry_size, dir.entry_format, 0, 0, data_identity) != OG_SUCCESS) {
                return OG_ERROR;
            }
            for (n = 0; n < count; n++) {
                graph_adj_entry_base_t item;
                const uint8 *one_payload = NULL;
                uint16 one_len = 0;
                int64 key = 0;
                uint16 st = GRAPH_INLINE_STATE_VALID;
                memcpy(&item, entries + n * entry_size, sizeof(item));
                if (entry_size > GRAPH_ENTRY_SIZE_16) {
                    one_payload = entries + n * entry_size + GRAPH_ENTRY_SIZE_16;
                    one_len = (uint16)(entry_size - GRAPH_ENTRY_SIZE_16);
                }
                if (one_payload != NULL && one_len >= 2) {
                    memcpy(&st, one_payload, sizeof(st));
                    st = (uint16)(st & 3u);
                }
                if (sort_width == 4 && one_payload != NULL && one_len >= 6) {
                    int32 small = 0;
                    memcpy(&small, one_payload + 2, sizeof(small));
                    key = small;
                } else if (sort_width == 8 && one_payload != NULL && one_len >= 10) {
                    memcpy(&key, one_payload + 2, sizeof(key));
                } else if (n + 1 == count && ordered) {
                    key = sort_key;
                }
                if (graph_data_append_exw(data_page, data_size, item.neighbor_vid, item.eid, one_payload, one_len,
                    ordered, sort_desc, key, st, sort_width) != OG_SUCCESS) {
                    return OG_ERROR;
                }
            }
            dir.root_locator.logical_page_no = data_identity->logical_page_no;
            dir.root_locator.object_slot = GRAPH_LOCATOR_DATA_PAGE;
            dir.root_locator.generation = 1;
        } else {
            if (graph_excl_put_list_ex(dir_page, dir_size, types[i], schema_layout_id, entries, count, entry_size, 0, 0,
                &list_slot) != OG_SUCCESS) {
                return OG_ERROR;
            }
            dir.root_locator.logical_page_no = dir_identity->logical_page_no;
            dir.root_locator.object_slot = list_slot;
            dir.root_locator.generation = 1;
        }
        {
            graph_adj_object_slot_t *slot = graph_excl_slot(dir_page, dir_size, dir_slot);
            memcpy(dir_page + slot->object_offset, &dir, sizeof(dir));
        }
    }
    memset(root, 0, sizeof(*root));
    root->root.logical_page_no = dir_identity->logical_page_no;
    root->root.object_slot = 0;
    root->root.generation = 1;
    return OG_SUCCESS;
}

status_t graph_excl_put_object(uint8 *page, uint32 page_size, uint8 kind, const uint8 *bytes, uint16 length,
    uint16 *slot_index)
{
    if (!graph_excl_kind_ok(kind, 0)) {
        return OG_ERROR;
    }
    return graph_excl_place(page, page_size, kind, bytes, length, slot_index);
}

status_t graph_excl_read_object(const uint8 *page, uint32 page_size, uint16 slot_index, uint8 kind, uint8 *bytes,
    uint16 length)
{
    const graph_adj_dir_page_header_t *header = graph_excl_header_c(page, page_size);
    const graph_adj_object_slot_t *slot = NULL;

    if (header == NULL || bytes == NULL || slot_index >= header->object_count) {
        return OG_ERROR;
    }
    slot = graph_excl_slot((uint8 *)page, page_size, slot_index);
    if (slot == NULL || (slot->flags & GRAPH_OBJ_ST_DELETED) != 0 || (uint8)(slot->flags >> 4) != kind ||
        slot->object_length < length || (uint32)slot->object_offset + length > page_size) {
        return OG_ERROR;
    }
    memcpy(bytes, page + slot->object_offset, length);
    return OG_SUCCESS;
}

status_t graph_excl_write_dir(uint8 *page, uint32 page_size, uint16 slot_index, const graph_adj_dir_entry_t *entry)
{
    graph_adj_dir_page_header_t *header = graph_excl_header(page, page_size);
    graph_adj_object_slot_t *slot = NULL;

    if (header == NULL || entry == NULL || slot_index >= header->object_count) {
        return OG_ERROR;
    }
    slot = graph_excl_slot(page, page_size, slot_index);
    if (slot == NULL || (slot->flags & GRAPH_OBJ_ST_DELETED) != 0 ||
        (uint8)(slot->flags >> 4) != GRAPH_OBJ_KIND_DIR_ENTRY || slot->object_length != sizeof(*entry)) {
        return OG_ERROR;
    }
    memcpy(page + slot->object_offset, entry, sizeof(*entry));
    return OG_SUCCESS;
}

status_t graph_data_set_shard(uint8 *page, uint32 page_size, uint16 shard_id, uint16 shard_count)
{
    graph_adj_data_page_header_t *header = graph_data_header(page, page_size);

    if (header == NULL || shard_count < 2 || shard_id >= shard_count) {
        return OG_ERROR;
    }
    header->shard_id = shard_id;
    header->shard_count = shard_count;
    return OG_SUCCESS;
}

status_t graph_data_mark_copied(uint8 *page, uint32 page_size, graph_eid_t eid, int *found)
{
    graph_adj_data_page_header_t *header = graph_data_header(page, page_size);
    uint16 i;

    if (header == NULL || found == NULL) {
        return OG_ERROR;
    }
    *found = 0;
    for (i = 0; i < header->slot_count; i++) {
        graph_adj_slot_t *slot = graph_data_slot(page, page_size, i);
        graph_adj_entry_base_t item;
        if (slot == NULL || (slot->flags & GRAPH_OBJ_ST_ALLOCATED) == 0 ||
            (slot->flags & GRAPH_OBJ_ST_DELETED) != 0 || slot->entry_length < sizeof(item)) {
            continue;
        }
        memcpy(&item, page + slot->entry_offset, sizeof(item));
        if (item.eid == eid) {
            slot->flags = (uint8)(slot->flags | 0x08u);
            *found = 1;
            return OG_SUCCESS;
        }
    }
    return OG_SUCCESS;
}

int graph_data_eid_copied(const uint8 *page, uint32 page_size, graph_eid_t eid)
{
    const graph_adj_data_page_header_t *header = graph_data_header((uint8 *)page, page_size);
    uint16 i;

    if (header == NULL) {
        return 0;
    }
    for (i = 0; i < header->slot_count; i++) {
        const graph_adj_slot_t *slot = graph_data_slot((uint8 *)page, page_size, i);
        graph_adj_entry_base_t item;
        if (slot == NULL || (slot->flags & GRAPH_OBJ_ST_ALLOCATED) == 0 ||
            (slot->flags & GRAPH_OBJ_ST_DELETED) != 0 || slot->entry_length < sizeof(item)) {
            continue;
        }
        memcpy(&item, page + slot->entry_offset, sizeof(item));
        if (item.eid == eid) {
            return (slot->flags & 0x08u) != 0;
        }
    }
    return 0;
}
