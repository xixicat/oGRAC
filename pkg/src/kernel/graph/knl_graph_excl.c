#include "knl_graph_excl.h"

#include "knl_graph_layout.h"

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
    return kind == GRAPH_OBJ_KIND_DIR_ENTRY || kind == GRAPH_OBJ_KIND_TYPE_LIST;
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
    extra = GRAPH_ENTRY_SIZE_16;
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
    graph_adj_data_page_header_t *header = NULL;
    graph_page_identity_t *stored = NULL;

    if (identity == NULL || owner == 0 || edge_type == 0 || directory_version == 0 ||
        (direction != GRAPH_ADJ_DIR_OUT && direction != GRAPH_ADJ_DIR_IN) ||
        graph_data_header(page, page_size) == NULL) {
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
    header->entry_format = GRAPH_ENTRY_FORMAT_16;
    header->shard_id = 0;
    header->shard_count = 1;
    header->entry_size = GRAPH_ENTRY_SIZE_16;
    header->directory_version = directory_version;
    header->free_begin = graph_data_header_end();
    header->free_end = graph_excl_itl_limit(page_size, GRAPH_DATA_ITL_CAPACITY);
    header->itl_capacity = GRAPH_DATA_ITL_CAPACITY;
    header->next_page.logical_page_no = 0xFFFFFFFFU;
    header->next_page.object_slot = GRAPH_LOCATOR_DATA_PAGE;
    return OG_SUCCESS;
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
    uint8 image[GRAPH_PACKED_MAX_BYTES];
    graph_packed_adj_list_header_t list;
    uint16 length;

    if (count > GRAPH_PACKED_MAX_ENTRIES || (count > 0 && entries == NULL)) {
        return OG_ERROR;
    }
    length = (uint16)(sizeof(list) + count * GRAPH_ENTRY_SIZE_16);
    if (length > sizeof(image)) {
        return OG_ERROR;
    }
    memset(&list, 0, sizeof(list));
    list.edge_type_id = edge_type;
    list.schema_layout_id = schema_layout_id;
    list.entry_size = GRAPH_ENTRY_SIZE_16;
    list.entry_count = count;
    memcpy(image, &list, sizeof(list));
    if (count > 0) {
        memcpy(image + sizeof(list), entries, count * GRAPH_ENTRY_SIZE_16);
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
    if (list->entry_size != GRAPH_ENTRY_SIZE_16 ||
        (uint32)sizeof(*list) + (uint32)list->entry_count * GRAPH_ENTRY_SIZE_16 != slot->object_length) {
        return OG_ERROR;
    }
    *count = list->entry_count;
    if (neighbor == NULL || eid == NULL) {
        return OG_SUCCESS;
    }
    if (index >= list->entry_count) {
        return OG_ERROR;
    }
    memcpy(&item, page + slot->object_offset + sizeof(*list) + index * GRAPH_ENTRY_SIZE_16, sizeof(item));
    *neighbor = item.neighbor_vid;
    *eid = item.eid;
    return OG_SUCCESS;
}

status_t graph_data_append(uint8 *page, uint32 page_size, graph_vid_t neighbor, graph_eid_t eid)
{
    graph_adj_data_page_header_t *header = graph_data_header(page, page_size);
    graph_adj_slot_t *slot = NULL;
    graph_adj_entry_base_t item;
    uint16 need = (uint16)(GRAPH_ENTRY_SIZE_16 + sizeof(graph_adj_slot_t));

    if (header == NULL || header->entry_size != GRAPH_ENTRY_SIZE_16 || header->ordered_count != 0 ||
        header->shard_count != 1) {
        return OG_ERROR;
    }
    if ((uint32)header->free_begin + need > header->free_end) {
        return OG_EAGAIN;
    }
    slot = graph_data_slot(page, page_size, header->slot_count);
    if (slot == NULL) {
        return OG_ERROR;
    }
    item.neighbor_vid = neighbor;
    item.eid = eid;
    memcpy(page + header->free_begin, &item, sizeof(item));
    slot->entry_offset = header->free_begin;
    slot->entry_length = GRAPH_ENTRY_SIZE_16;
    slot->generation = 1;
    slot->itl_id = 0;
    slot->flags = GRAPH_OBJ_ST_ALLOCATED;
    header->free_begin = (uint16)(header->free_begin + GRAPH_ENTRY_SIZE_16);
    header->free_end = (uint16)(header->free_end - sizeof(graph_adj_slot_t));
    header->slot_count++;
    header->live_count++;
    return OG_SUCCESS;
}

status_t graph_data_split(uint8 *page, uint32 page_size, uint8 *fresh, uint32 fresh_size,
    const graph_page_identity_t *identity)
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
    if (graph_data_format(fresh, fresh_size, header->owner_vid, header->direction, header->edge_type_id,
        header->schema_layout_id, header->directory_version, identity) != OG_SUCCESS) {
        return OG_ERROR;
    }
    next = graph_data_header(fresh, fresh_size);
    next->next_page = header->next_page;
    move = (uint16)(live_n / 2u);
    start = (uint16)(live_n - move);
    for (i = start; i < live_n; i++) {
        graph_adj_slot_t *slot = graph_data_slot(page, page_size, live[i]);
        graph_adj_entry_base_t item;

        memcpy(&item, page + slot->entry_offset, sizeof(item));
        if (graph_data_append(fresh, fresh_size, item.neighbor_vid, item.eid) != OG_SUCCESS) {
            return OG_ERROR;
        }
        slot->flags = (uint8)(slot->flags | GRAPH_OBJ_ST_DELETED);
        header->live_count--;
    }
    return OG_SUCCESS;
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
        header->directory_version != directory_version || header->entry_format != GRAPH_ENTRY_FORMAT_16 ||
        header->entry_size != GRAPH_ENTRY_SIZE_16 || header->shard_count != 1 || header->ordered_count != 0) {
        return OG_ERROR;
    }
    for (i = 0; i < header->slot_count; i++) {
        const graph_adj_slot_t *slot = graph_data_slot((uint8 *)page, page_size, i);
        graph_adj_entry_base_t item;

        if (slot == NULL || (slot->flags & GRAPH_OBJ_ST_DELETED) != 0 ||
            (slot->flags & GRAPH_OBJ_ST_ALLOCATED) == 0) {
            continue;
        }
        if ((slot->flags >> 4) != 0 || slot->entry_length != GRAPH_ENTRY_SIZE_16 ||
            (uint32)slot->entry_offset + slot->entry_length > page_size) {
            return OG_ERROR;
        }
        if (hits != NULL) {
            if (n >= cap) {
                return OG_ERROR;
            }
            memcpy(&item, page + slot->entry_offset, sizeof(item));
            hits[n].neighbor_vid = item.neighbor_vid;
            hits[n].eid = item.eid;
        }
        n++;
    }
    *count = n;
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

status_t graph_promote_image(const uint8 *packed, uint32 packed_size, graph_vid_t owner, uint8 direction,
    uint32 edge_type, uint16 schema_layout_id, graph_vid_t neighbor, graph_eid_t eid, uint8 *dir_page,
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
        if (list.entry_size != GRAPH_ENTRY_SIZE_16 || type_n >= 16) {
            return OG_ERROR;
        }
        types[type_n++] = list.edge_type_id;
        if (list.edge_type_id == edge_type) {
            saw = 1;
        }
        cursor = (uint16)(cursor + sizeof(list) + list.entry_count * GRAPH_ENTRY_SIZE_16);
    }
    if (!saw) {
        if (type_n >= 16) {
            return OG_ERROR;
        }
        types[type_n++] = edge_type;
    }
    for (i = 0; i < type_n; i++) {
        graph_adj_dir_entry_t dir;
        graph_adj_entry_base_t entries[GRAPH_PACKED_MAX_ENTRIES + 1];
        uint32 count = 0;
        uint16 dir_slot = 0;
        uint16 list_slot = 0;
        int to_data;

        if (graph_promote_collect(packed, packed_size, owner, edge_type, types[i], entries,
            GRAPH_PACKED_MAX_ENTRIES, &count) != OG_SUCCESS) {
            return OG_ERROR;
        }
        if (types[i] == edge_type) {
            if (count >= GRAPH_PACKED_MAX_ENTRIES + 1) {
                return OG_ERROR;
            }
            entries[count].neighbor_vid = neighbor;
            entries[count].eid = eid;
            count++;
        }
        to_data = count > GRAPH_PACKED_MAX_ENTRIES;
        memset(&dir, 0, sizeof(dir));
        dir.edge_type_id = types[i];
        dir.direction = direction;
        dir.entry_format = GRAPH_ENTRY_FORMAT_16;
        dir.shard_count = 1;
        dir.edge_count = count;
        dir.schema_layout_id = schema_layout_id;
        if (graph_excl_put_dir(dir_page, dir_size, &dir, &dir_slot) != OG_SUCCESS) {
            return OG_ERROR;
        }
        if (to_data) {
            uint32 n;
            if (data_page == NULL ||
                graph_data_format(data_page, data_size, owner, direction, types[i], schema_layout_id, 1,
                    data_identity) != OG_SUCCESS) {
                return OG_ERROR;
            }
            for (n = 0; n < count; n++) {
                if (graph_data_append(data_page, data_size, entries[n].neighbor_vid, entries[n].eid) != OG_SUCCESS) {
                    return OG_ERROR;
                }
            }
            dir.root_locator.logical_page_no = data_identity->logical_page_no;
            dir.root_locator.object_slot = GRAPH_LOCATOR_DATA_PAGE;
            dir.root_locator.generation = 1;
        } else {
            if (graph_excl_put_list(dir_page, dir_size, types[i], schema_layout_id, entries, count, &list_slot) !=
                OG_SUCCESS) {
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
