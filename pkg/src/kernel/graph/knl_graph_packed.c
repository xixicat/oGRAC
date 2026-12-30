#include "knl_graph_packed.h"
#include "knl_graph_layout.h"
#include "knl_graph_compat.h"

#include <string.h>

int graph_entry_size_ok(uint16 entry_size)
{
    return entry_size == GRAPH_ENTRY_SIZE_16 || entry_size == GRAPH_ENTRY_SIZE_24 ||
        entry_size == GRAPH_ENTRY_SIZE_32;
}

uint16 graph_entry_size_of_payload(uint8 payload_bytes)
{
    if (payload_bytes == 0) {
        return GRAPH_ENTRY_SIZE_16;
    }
    if (payload_bytes == 8) {
        return GRAPH_ENTRY_SIZE_24;
    }
    if (payload_bytes == 16) {
        return GRAPH_ENTRY_SIZE_32;
    }
    return 0;
}

uint8 graph_entry_format_of_size(uint16 entry_size)
{
    if (entry_size == GRAPH_ENTRY_SIZE_16) {
        return GRAPH_ENTRY_FORMAT_16;
    }
    if (entry_size == GRAPH_ENTRY_SIZE_24) {
        return GRAPH_ENTRY_FORMAT_24;
    }
    if (entry_size == GRAPH_ENTRY_SIZE_32) {
        return GRAPH_ENTRY_FORMAT_32;
    }
    return 0xff;
}

static void graph_fill_entry(uint8 *dst, uint16 entry_size, graph_vid_t neighbor, graph_eid_t eid, const uint8 *payload,
    uint16 payload_len)
{
    graph_adj_entry_base_t item;

    memset(dst, 0, entry_size);
    item.neighbor_vid = neighbor;
    item.eid = eid;
    memcpy(dst, &item, sizeof(item));
    if (payload != NULL && payload_len > 0 && entry_size > GRAPH_ENTRY_SIZE_16) {
        uint16 n = payload_len;
        if (n > (uint16)(entry_size - GRAPH_ENTRY_SIZE_16)) {
            n = (uint16)(entry_size - GRAPH_ENTRY_SIZE_16);
        }
        memcpy(dst + GRAPH_ENTRY_SIZE_16, payload, n);
    }
}

static uint16 graph_shared_header_end(void)
{
    return (uint16)(GRAPH_PAGE_HEAD_SIZE + sizeof(graph_page_identity_t) + sizeof(graph_adj_dir_page_header_t));
}

static uint16 graph_shared_itl_limit(uint32 page_size)
{
    return (uint16)(page_size - GRAPH_PAGE_TAIL_SIZE - (uint32)GRAPH_SHARED_ITL_CAPACITY * GRAPH_PCR_ITL_SIZE);
}

static graph_adj_dir_page_header_t *graph_shared_header(uint8 *page, uint32 page_size)
{
    if (page == NULL || page_size < graph_shared_header_end() + 64u) {
        return NULL;
    }
    return (graph_adj_dir_page_header_t *)(page + GRAPH_PAGE_HEAD_SIZE + sizeof(graph_page_identity_t));
}

static graph_adj_object_slot_t *graph_shared_slot(uint8 *page, uint32 page_size, uint16 index)
{
    uint16 limit = graph_shared_itl_limit(page_size);
    uint32 at = (uint32)limit - (uint32)(index + 1u) * sizeof(graph_adj_object_slot_t);

    if (at + sizeof(graph_adj_object_slot_t) > page_size) {
        return NULL;
    }
    return (graph_adj_object_slot_t *)(page + at);
}

status_t graph_shared_format(uint8 *page, uint32 page_size, uint8 direction, const graph_page_identity_t *identity)
{
    graph_adj_dir_page_header_t *header = NULL;
    graph_page_identity_t *stored = NULL;

    if (identity == NULL || (direction != GRAPH_ADJ_DIR_OUT && direction != GRAPH_ADJ_DIR_IN) ||
        graph_compat_require_write(GRAPH_PAGE_TYPE_ADJ_DIR, identity) != OG_SUCCESS ||
        graph_shared_header(page, page_size) == NULL) {
        return OG_ERROR;
    }
    memset(page, 0, page_size);
    stored = (graph_page_identity_t *)(page + GRAPH_PAGE_HEAD_SIZE);
    *stored = *identity;
    header = graph_shared_header(page, page_size);
    header->adj_dir_format_version = GRAPH_FORMAT_VERSION_V1;
    header->header_bytes = (uint8)sizeof(*header);
    header->direction = direction;
    header->flags = (uint8)(GRAPH_ADJ_F_PACKED | GRAPH_ADJ_F_SHARED);
    header->owner_vid = 0;
    header->directory_version = 0;
    header->free_begin = graph_shared_header_end();
    header->free_end = graph_shared_itl_limit(page_size);
    header->itl_capacity = GRAPH_SHARED_ITL_CAPACITY;
    header->next_page.logical_page_no = 0xFFFFFFFFU;
    header->next_page.object_slot = 0xFFFFU;
    return OG_SUCCESS;
}

static int graph_shared_owner_slot(uint8 *page, uint32 page_size, graph_vid_t owner, uint16 *slot_index)
{
    graph_adj_dir_page_header_t *header = graph_shared_header(page, page_size);
    uint16 i;

    if (header == NULL) {
        return 0;
    }
    for (i = 0; i < header->object_count; i++) {
        graph_adj_object_slot_t *slot = graph_shared_slot(page, page_size, i);
        graph_shared_owner_header_t *owner_hdr = NULL;

        if (slot == NULL || (slot->flags & GRAPH_OBJ_ST_DELETED) != 0) {
            continue;
        }
        if ((slot->flags >> 4) != GRAPH_OBJ_KIND_OWNER_LISTS) {
            continue;
        }
        if ((uint32)slot->object_offset + sizeof(*owner_hdr) > page_size) {
            continue;
        }
        owner_hdr = (graph_shared_owner_header_t *)(page + slot->object_offset);
        if (owner_hdr->owner_vid == owner) {
            *slot_index = i;
            return 1;
        }
    }
    return 0;
}

static status_t graph_packed_compose(const uint8 *old_obj, uint16 old_len, uint32 edge_type, uint16 schema_layout_id,
    graph_vid_t neighbor, graph_eid_t eid, int drop_eid, uint16 want_size, const uint8 *payload, uint16 payload_len,
    uint8 sort_key, uint8 sort_desc, uint8 *image, uint16 *image_len)
{
    graph_shared_owner_header_t owner;
    uint16 cursor = 0;
    uint16 out = (uint16)sizeof(owner);
    int matched = 0;

    if (old_obj == NULL || old_len < sizeof(owner)) {
        return OG_ERROR;
    }
    memcpy(&owner, old_obj, sizeof(owner));
    if (drop_eid) {
        if (owner.total_edge_count == 0) {
            return OG_ERROR;
        }
        owner.total_edge_count--;
    } else {
        owner.total_edge_count++;
    }
    memcpy(image, &owner, sizeof(owner));
    cursor = (uint16)sizeof(owner);
    while (cursor + sizeof(graph_packed_adj_list_header_t) <= old_len) {
        graph_packed_adj_list_header_t list;
        uint32 bytes;
        uint32 n;
        uint32 kept = 0;

        memcpy(&list, old_obj + cursor, sizeof(list));
        if (!graph_entry_size_ok(list.entry_size)) {
            return OG_ERROR;
        }
        bytes = (uint32)sizeof(list) + (uint32)list.entry_count * list.entry_size;
        if ((uint32)cursor + bytes > old_len) {
            return OG_ERROR;
        }
        if (list.edge_type_id == edge_type) {
            uint32 original_count = list.entry_count;
            uint16 entry_size = list.entry_size;

            matched = 1;
            if (want_size != 0 && want_size != entry_size) {
                return OG_ERROR;
            }
            if (!drop_eid && original_count >= GRAPH_PACKED_MAX_ENTRIES) {
                return OG_ERROR;
            }
            if (!drop_eid) {
                list.entry_count = original_count + 1u;
            }
            if ((uint32)out + sizeof(list) > GRAPH_PACKED_MAX_BYTES) {
                return OG_ERROR;
            }
            if (drop_eid) {
                const uint8 *entries = old_obj + cursor + sizeof(list);
                uint8 kept_entries[GRAPH_PACKED_MAX_ENTRIES * GRAPH_ENTRY_SIZE_32];
                int saw = 0;

                for (n = 0; n < original_count; n++) {
                    graph_adj_entry_base_t item;

                    memcpy(&item, entries + n * entry_size, sizeof(item));
                    if (item.eid == eid) {
                        saw = 1;
                        continue;
                    }
                    if (kept >= GRAPH_PACKED_MAX_ENTRIES) {
                        return OG_ERROR;
                    }
                    memcpy(kept_entries + kept * entry_size, entries + n * entry_size, entry_size);
                    kept++;
                }
                if (!saw) {
                    return OG_ERROR;
                }
                list.entry_count = kept;
                if (kept > 0) {
                    memcpy(image + out, &list, sizeof(list));
                    out = (uint16)(out + sizeof(list));
                    memcpy(image + out, kept_entries, kept * entry_size);
                    out = (uint16)(out + kept * entry_size);
                } else if (owner.list_count > 0) {
                    owner.list_count--;
                }
            } else {
                uint8 item[GRAPH_ENTRY_SIZE_32];

                memcpy(image + out, &list, sizeof(list));
                out = (uint16)(out + sizeof(list));
                memcpy(image + out, old_obj + cursor + sizeof(graph_packed_adj_list_header_t),
                    (list.entry_count - 1u) * entry_size);
                out = (uint16)(out + (list.entry_count - 1u) * entry_size);
                graph_fill_entry(item, entry_size, neighbor, eid, payload, payload_len);
                memcpy(image + out, item, entry_size);
                out = (uint16)(out + entry_size);
            }
        } else {
            if ((uint32)out + bytes > GRAPH_PACKED_MAX_BYTES) {
                return OG_ERROR;
            }
            memcpy(image + out, old_obj + cursor, bytes);
            out = (uint16)(out + bytes);
        }
        cursor = (uint16)(cursor + bytes);
    }
    if (!matched && !drop_eid) {
        graph_packed_adj_list_header_t list;
        uint8 item[GRAPH_ENTRY_SIZE_32];
        uint16 entry_size = want_size == 0 ? GRAPH_ENTRY_SIZE_16 : want_size;

        if (!graph_entry_size_ok(entry_size) ||
            (uint32)out + sizeof(list) + entry_size > GRAPH_PACKED_MAX_BYTES) {
            return OG_ERROR;
        }
        memset(&list, 0, sizeof(list));
        list.edge_type_id = edge_type;
        list.schema_layout_id = schema_layout_id;
        list.entry_size = entry_size;
        list.entry_count = 1;
        list.sort_key_id = sort_key;
        list.sort_desc = sort_desc;
        graph_fill_entry(item, entry_size, neighbor, eid, payload, payload_len);
        memcpy(image + out, &list, sizeof(list));
        out = (uint16)(out + sizeof(list));
        memcpy(image + out, item, entry_size);
        out = (uint16)(out + entry_size);
        owner.list_count++;
    }
    if (out > GRAPH_PACKED_MAX_BYTES || cursor != old_len) {
        return OG_ERROR;
    }
    memcpy(image, &owner, sizeof(owner));
    *image_len = out;
    return OG_SUCCESS;
}

static status_t graph_packed_place(uint8 *page, uint32 page_size, uint16 slot_index, int is_new, const uint8 *image,
    uint16 image_len)
{
    graph_adj_dir_page_header_t *header = graph_shared_header(page, page_size);
    graph_adj_object_slot_t *slot = NULL;
    uint16 old_off = 0;
    uint16 old_len = 0;
    int tail;

    if (header == NULL || image_len == 0 || image_len > GRAPH_PACKED_MAX_BYTES) {
        return OG_ERROR;
    }
    if (is_new) {
        if ((uint32)header->free_end - header->free_begin < (uint32)image_len + sizeof(graph_adj_object_slot_t)) {
            return OG_EAGAIN;
        }
        if (header->object_count == UINT16_MAX) {
            return OG_ERROR;
        }
        slot = graph_shared_slot(page, page_size, header->object_count);
        if (slot == NULL) {
            return OG_ERROR;
        }
        memset(slot, 0, sizeof(*slot));
        slot->object_offset = header->free_begin;
        slot->object_length = image_len;
        slot->generation = 1;
        slot->flags = (uint8)((GRAPH_OBJ_KIND_OWNER_LISTS << 4) | GRAPH_OBJ_ST_ALLOCATED);
        memcpy(page + header->free_begin, image, image_len);
        header->free_begin = (uint16)(header->free_begin + image_len);
        header->object_count++;
        header->live_object_count++;
        header->free_end = (uint16)(graph_shared_itl_limit(page_size) -
            (uint32)header->object_count * sizeof(graph_adj_object_slot_t));
        return OG_SUCCESS;
    }
    slot = graph_shared_slot(page, page_size, slot_index);
    if (slot == NULL) {
        return OG_ERROR;
    }
    old_off = slot->object_offset;
    old_len = slot->object_length;
    tail = (uint32)old_off + old_len == header->free_begin;
    if (image_len <= old_len) {
        memcpy(page + old_off, image, image_len);
        slot->object_length = image_len;
        if (tail) {
            header->free_begin = (uint16)(old_off + image_len);
        }
        return OG_SUCCESS;
    }
    if (tail && (uint32)header->free_end - header->free_begin >= (uint32)image_len - old_len) {
        memcpy(page + old_off, image, image_len);
        slot->object_length = image_len;
        header->free_begin = (uint16)(old_off + image_len);
        return OG_SUCCESS;
    }
    if ((uint32)header->free_end - header->free_begin < image_len) {
        return OG_EAGAIN;
    }
    memcpy(page + header->free_begin, image, image_len);
    slot->object_offset = header->free_begin;
    slot->object_length = image_len;
    header->free_begin = (uint16)(header->free_begin + image_len);
    return OG_SUCCESS;
}

static status_t graph_packed_new_image(graph_vid_t owner, uint32 edge_type, uint16 schema_layout_id,
    graph_vid_t neighbor, graph_eid_t eid, uint16 entry_size, const uint8 *payload, uint16 payload_len, uint8 sort_key,
    uint8 sort_desc, uint8 *image, uint16 *image_len)
{
    graph_shared_owner_header_t owner_hdr;
    graph_packed_adj_list_header_t list;
    uint8 item[GRAPH_ENTRY_SIZE_32];

    if (!graph_entry_size_ok(entry_size)) {
        return OG_ERROR;
    }
    memset(&owner_hdr, 0, sizeof(owner_hdr));
    memset(&list, 0, sizeof(list));
    owner_hdr.owner_vid = owner;
    owner_hdr.list_count = 1;
    owner_hdr.total_edge_count = 1;
    list.edge_type_id = edge_type;
    list.schema_layout_id = schema_layout_id;
    list.entry_size = entry_size;
    list.entry_count = 1;
    list.sort_key_id = sort_key;
    list.sort_desc = sort_desc;
    graph_fill_entry(item, entry_size, neighbor, eid, payload, payload_len);
    memcpy(image, &owner_hdr, sizeof(owner_hdr));
    memcpy(image + sizeof(owner_hdr), &list, sizeof(list));
    memcpy(image + sizeof(owner_hdr) + sizeof(list), item, entry_size);
    *image_len = (uint16)(sizeof(owner_hdr) + sizeof(list) + entry_size);
    return OG_SUCCESS;
}

status_t graph_packed_put(uint8 *page, uint32 page_size, graph_vid_t owner, uint32 edge_type, uint16 schema_layout_id,
    graph_vid_t neighbor, graph_eid_t eid, uint16 *object_slot)
{
    return graph_packed_put_ex(page, page_size, owner, edge_type, schema_layout_id, neighbor, eid, GRAPH_ENTRY_SIZE_16,
        NULL, 0, 0, 0, object_slot);
}

status_t graph_packed_put_ex(uint8 *page, uint32 page_size, graph_vid_t owner, uint32 edge_type, uint16 schema_layout_id,
    graph_vid_t neighbor, graph_eid_t eid, uint16 entry_size, const uint8 *payload, uint16 payload_len, uint8 sort_key,
    uint8 sort_desc, uint16 *object_slot)
{
    graph_adj_dir_page_header_t *header = graph_shared_header(page, page_size);
    uint8 image[GRAPH_PACKED_MAX_BYTES];
    uint16 image_len = 0;
    uint16 slot_index = 0;
    uint8 saved[GRAPH_PAGE_SIZE_8K];
    status_t status;

    if (header == NULL || object_slot == NULL || header->owner_vid != 0 || header->directory_version != 0 ||
        (header->flags & GRAPH_ADJ_F_SHARED) == 0) {
        return OG_ERROR;
    }
    if (page_size > sizeof(saved)) {
        return OG_ERROR;
    }
    memcpy(saved, page, page_size);
    if (!graph_shared_owner_slot(page, page_size, owner, &slot_index)) {
        uint16 reuse = 0xFFFF;
        uint16 i;
        (void)graph_packed_new_image(owner, edge_type, schema_layout_id, neighbor, eid, entry_size, payload,
            payload_len, sort_key, sort_desc, image, &image_len);
        for (i = 0; i < header->object_count; i++) {
            graph_adj_object_slot_t *dead = graph_shared_slot(page, page_size, i);
            if (dead != NULL && (dead->flags & GRAPH_OBJ_ST_DELETED) != 0 &&
                (dead->flags & 0x04u) == 0 && dead->generation != 0xFFFF) {
                reuse = i;
                break;
            }
        }
        if (reuse != 0xFFFF) {
            graph_adj_object_slot_t *dead = graph_shared_slot(page, page_size, reuse);
            uint16 generation = dead->generation;
            if ((uint32)header->free_end - header->free_begin < image_len) {
                memcpy(page, saved, page_size);
                return OG_EAGAIN;
            }
            dead->object_offset = header->free_begin;
            dead->object_length = image_len;
            dead->generation = (uint16)(generation + 1u);
            dead->flags = (uint8)((GRAPH_OBJ_KIND_OWNER_LISTS << 4) | GRAPH_OBJ_ST_ALLOCATED);
            memcpy(page + header->free_begin, image, image_len);
            header->free_begin = (uint16)(header->free_begin + image_len);
            header->live_object_count++;
            *object_slot = reuse;
            return OG_SUCCESS;
        }
        status = graph_packed_place(page, page_size, 0, 1, image, image_len);
        if (status != OG_SUCCESS) {
            memcpy(page, saved, page_size);
            return status;
        }
        *object_slot = (uint16)(graph_shared_header(page, page_size)->object_count - 1u);
        return OG_SUCCESS;
    }
    {
        graph_adj_object_slot_t *slot = graph_shared_slot(page, page_size, slot_index);

        if (slot == NULL ||
            graph_packed_compose(page + slot->object_offset, slot->object_length, edge_type, schema_layout_id,
                neighbor, eid, 0, entry_size, payload, payload_len, sort_key, sort_desc, image, &image_len) !=
            OG_SUCCESS) {
            return OG_ERROR;
        }
        status = graph_packed_place(page, page_size, slot_index, 0, image, image_len);
        if (status != OG_SUCCESS) {
            memcpy(page, saved, page_size);
            return status;
        }
        *object_slot = slot_index;
        return OG_SUCCESS;
    }
}

status_t graph_packed_export(const uint8 *page, uint32 page_size, graph_vid_t owner, uint8 *image, uint16 *image_len)
{
    uint16 slot_index = 0;
    graph_adj_object_slot_t *slot = NULL;

    if (image == NULL || image_len == NULL ||
        !graph_shared_owner_slot((uint8 *)page, page_size, owner, &slot_index)) {
        return OG_ERROR;
    }
    slot = graph_shared_slot((uint8 *)page, page_size, slot_index);
    if (slot == NULL || slot->object_length == 0 || slot->object_length > GRAPH_PACKED_MAX_BYTES ||
        (uint32)slot->object_offset + slot->object_length > page_size) {
        return OG_ERROR;
    }
    memcpy(image, page + slot->object_offset, slot->object_length);
    *image_len = slot->object_length;
    return OG_SUCCESS;
}

status_t graph_packed_adopt(uint8 *page, uint32 page_size, const uint8 *image, uint16 image_len, uint16 *object_slot)
{
    graph_adj_dir_page_header_t *header = graph_shared_header(page, page_size);
    graph_shared_owner_header_t owner_hdr;
    uint16 slot_index = 0;
    status_t status;

    if (header == NULL || image == NULL || object_slot == NULL || image_len < sizeof(owner_hdr) ||
        image_len > GRAPH_PACKED_MAX_BYTES || header->owner_vid != 0 || header->directory_version != 0 ||
        (header->flags & GRAPH_ADJ_F_SHARED) == 0) {
        return OG_ERROR;
    }
    memcpy(&owner_hdr, image, sizeof(owner_hdr));
    if (graph_shared_owner_slot(page, page_size, owner_hdr.owner_vid, &slot_index)) {
        return OG_ERROR;
    }
    status = graph_packed_place(page, page_size, 0, 1, image, image_len);
    if (status != OG_SUCCESS) {
        return status;
    }
    *object_slot = (uint16)(graph_shared_header(page, page_size)->object_count - 1u);
    return OG_SUCCESS;
}

status_t graph_packed_drop_owner(uint8 *page, uint32 page_size, graph_vid_t owner)
{
    graph_adj_dir_page_header_t *header = graph_shared_header(page, page_size);
    uint16 slot_index = 0;
    graph_adj_object_slot_t *slot = NULL;

    if (header == NULL || !graph_shared_owner_slot(page, page_size, owner, &slot_index)) {
        return OG_ERROR;
    }
    slot = graph_shared_slot(page, page_size, slot_index);
    if (slot == NULL) {
        return OG_ERROR;
    }
    slot->flags = (uint8)(slot->flags | GRAPH_OBJ_ST_DELETED);
    if (header->live_object_count > 0) {
        header->live_object_count--;
    }
    return OG_SUCCESS;
}

status_t graph_packed_object(const uint8 *page, uint32 page_size, uint16 object_slot, uint16 *offset, uint16 *length,
    uint16 *generation)
{
    graph_adj_object_slot_t *slot = NULL;

    if (page == NULL) {
        return OG_ERROR;
    }
    slot = graph_shared_slot((uint8 *)page, page_size, object_slot);
    if (slot == NULL || offset == NULL || length == NULL || generation == NULL) {
        return OG_ERROR;
    }
    *offset = slot->object_offset;
    *length = slot->object_length;
    *generation = slot->generation;
    return OG_SUCCESS;
}

static const graph_packed_adj_list_header_t *graph_packed_find_list(const uint8 *obj, uint16 len, uint32 edge_type,
    const uint8 **entries)
{
    uint16 cursor = (uint16)sizeof(graph_shared_owner_header_t);

    while (cursor + sizeof(graph_packed_adj_list_header_t) <= len) {
        const graph_packed_adj_list_header_t *list =
            (const graph_packed_adj_list_header_t *)(obj + cursor);
        uint32 bytes = (uint32)sizeof(*list) + (uint32)list->entry_count * list->entry_size;

        if ((uint32)cursor + bytes > len) {
            return NULL;
        }
        if (list->edge_type_id == edge_type) {
            *entries = obj + cursor + sizeof(*list);
            return list;
        }
        cursor = (uint16)(cursor + bytes);
    }
    return NULL;
}

int graph_packed_has_owner(const uint8 *page, uint32 page_size, graph_vid_t owner)
{
    uint16 slot_index = 0;
    return graph_shared_owner_slot((uint8 *)page, page_size, owner, &slot_index);
}

status_t graph_packed_count(const uint8 *page, uint32 page_size, graph_vid_t owner, uint32 edge_type, uint32 *count)
{
    uint16 slot_index = 0;
    graph_adj_object_slot_t *slot = NULL;
    const uint8 *entries = NULL;
    const graph_packed_adj_list_header_t *list = NULL;

    if (count == NULL || !graph_shared_owner_slot((uint8 *)page, page_size, owner, &slot_index)) {
        if (count != NULL) {
            *count = 0;
        }
        return count == NULL ? OG_ERROR : OG_SUCCESS;
    }
    slot = graph_shared_slot((uint8 *)page, page_size, slot_index);
    list = graph_packed_find_list(page + slot->object_offset, slot->object_length, edge_type, &entries);
    *count = list == NULL ? 0 : list->entry_count;
    return OG_SUCCESS;
}

status_t graph_packed_read(const uint8 *page, uint32 page_size, graph_vid_t owner, uint32 edge_type, uint32 index,
    graph_vid_t *neighbor, graph_eid_t *eid)
{
    uint16 slot_index = 0;
    graph_adj_object_slot_t *slot = NULL;
    const uint8 *entries = NULL;
    const graph_packed_adj_list_header_t *list = NULL;
    graph_adj_entry_base_t item;

    if (neighbor == NULL || eid == NULL || !graph_shared_owner_slot((uint8 *)page, page_size, owner, &slot_index)) {
        return OG_ERROR;
    }
    slot = graph_shared_slot((uint8 *)page, page_size, slot_index);
    list = graph_packed_find_list(page + slot->object_offset, slot->object_length, edge_type, &entries);
    if (list == NULL || index >= list->entry_count || entries == NULL) {
        return OG_ERROR;
    }
    if (!graph_entry_size_ok(list->entry_size)) {
        return OG_ERROR;
    }
    memcpy(&item, entries + index * list->entry_size, sizeof(item));
    *neighbor = item.neighbor_vid;
    *eid = item.eid;
    return OG_SUCCESS;
}

status_t graph_packed_read_ex(const uint8 *page, uint32 page_size, graph_vid_t owner, uint32 edge_type, uint32 index,
    graph_vid_t *neighbor, graph_eid_t *eid, uint8 *entry, uint16 entry_cap, uint16 *entry_size)
{
    uint16 slot_index = 0;
    graph_adj_object_slot_t *slot = NULL;
    const uint8 *entries = NULL;
    const graph_packed_adj_list_header_t *list = NULL;
    graph_adj_entry_base_t item;

    if (neighbor == NULL || eid == NULL || !graph_shared_owner_slot((uint8 *)page, page_size, owner, &slot_index)) {
        return OG_ERROR;
    }
    slot = graph_shared_slot((uint8 *)page, page_size, slot_index);
    list = graph_packed_find_list(page + slot->object_offset, slot->object_length, edge_type, &entries);
    if (list == NULL || index >= list->entry_count || entries == NULL || !graph_entry_size_ok(list->entry_size)) {
        return OG_ERROR;
    }
    memcpy(&item, entries + index * list->entry_size, sizeof(item));
    *neighbor = item.neighbor_vid;
    *eid = item.eid;
    if (entry_size != NULL) {
        *entry_size = list->entry_size;
    }
    if (entry != NULL && entry_cap >= list->entry_size) {
        memcpy(entry, entries + index * list->entry_size, list->entry_size);
    }
    return OG_SUCCESS;
}

status_t graph_packed_overwrite(uint8 *page, uint32 page_size, graph_vid_t owner, uint32 edge_type, uint32 index,
    graph_vid_t neighbor, graph_eid_t eid)
{
    uint16 slot_index = 0;
    graph_adj_object_slot_t *slot = NULL;
    const uint8 *entries = NULL;
    const graph_packed_adj_list_header_t *list = NULL;
    graph_adj_entry_base_t item;
    uint16 before_off;

    if (!graph_shared_owner_slot(page, page_size, owner, &slot_index)) {
        return OG_ERROR;
    }
    slot = graph_shared_slot(page, page_size, slot_index);
    before_off = slot->object_offset;
    list = graph_packed_find_list(page + slot->object_offset, slot->object_length, edge_type, &entries);
    if (list == NULL || index >= list->entry_count) {
        return OG_ERROR;
    }
    item.neighbor_vid = neighbor;
    item.eid = eid;
    if (!graph_entry_size_ok(list->entry_size)) {
        return OG_ERROR;
    }
    memcpy((uint8 *)entries + index * list->entry_size, &item, sizeof(item));
    if (slot->object_offset != before_off) {
        return OG_ERROR;
    }
    return OG_SUCCESS;
}

status_t graph_packed_overwrite_payload(uint8 *page, uint32 page_size, graph_vid_t owner, uint32 edge_type,
    graph_eid_t eid, const uint8 *payload, uint16 payload_len)
{
    uint32 count = 0;
    uint32 i;

    if (graph_packed_count(page, page_size, owner, edge_type, &count) != OG_SUCCESS) {
        return OG_ERROR;
    }
    for (i = 0; i < count; i++) {
        graph_vid_t neighbor = 0;
        graph_eid_t got = 0;
        uint8 raw[GRAPH_ENTRY_SIZE_32];
        uint16 entry_size = GRAPH_ENTRY_SIZE_16;
        uint16 slot_index = 0;
        graph_adj_object_slot_t *slot = NULL;
        const uint8 *entries = NULL;
        graph_packed_adj_list_header_t *list;

        if (graph_packed_read_ex(page, page_size, owner, edge_type, i, &neighbor, &got, raw, sizeof(raw),
            &entry_size) != OG_SUCCESS) {
            return OG_ERROR;
        }
        if (got != eid) {
            continue;
        }
        if (!graph_shared_owner_slot(page, page_size, owner, &slot_index)) {
            return OG_ERROR;
        }
        slot = graph_shared_slot(page, page_size, slot_index);
        list = graph_packed_find_list(page + slot->object_offset, slot->object_length, edge_type, &entries);
        if (list == NULL || entry_size <= GRAPH_ENTRY_SIZE_16) {
            return OG_SUCCESS;
        }
        {
            uint16 n = payload_len;
            uint8 *dst = (uint8 *)entries + i * list->entry_size + GRAPH_ENTRY_SIZE_16;
            if (n > (uint16)(list->entry_size - GRAPH_ENTRY_SIZE_16)) {
                n = (uint16)(list->entry_size - GRAPH_ENTRY_SIZE_16);
            }
            memset(dst, 0, list->entry_size - GRAPH_ENTRY_SIZE_16);
            if (payload != NULL && n > 0) {
                memcpy(dst, payload, n);
            }
        }
        return OG_SUCCESS;
    }
    return OG_ERROR;
}

status_t graph_packed_remove(uint8 *page, uint32 page_size, graph_vid_t owner, uint32 edge_type, graph_eid_t eid)
{
    graph_adj_dir_page_header_t *header = graph_shared_header(page, page_size);
    uint16 slot_index = 0;
    graph_adj_object_slot_t *slot = NULL;
    uint8 image[GRAPH_PACKED_MAX_BYTES];
    uint16 image_len = 0;
    uint8 saved[GRAPH_PAGE_SIZE_8K];
    graph_shared_owner_header_t owner_hdr;

    if (header == NULL || page_size > sizeof(saved) || !graph_shared_owner_slot(page, page_size, owner, &slot_index)) {
        return OG_ERROR;
    }
    slot = graph_shared_slot(page, page_size, slot_index);
    memcpy(&owner_hdr, page + slot->object_offset, sizeof(owner_hdr));
    if (owner_hdr.total_edge_count <= 1) {
        uint16 old_off = slot->object_offset;
        uint16 old_len = slot->object_length;

        slot->flags = (uint8)(slot->flags | GRAPH_OBJ_ST_DELETED);
        if (header->live_object_count > 0) {
            header->live_object_count--;
        }
        if ((uint32)old_off + old_len == header->free_begin) {
            header->free_begin = old_off;
        }
        return OG_SUCCESS;
    }
    memcpy(saved, page, page_size);
    if (graph_packed_compose(page + slot->object_offset, slot->object_length, edge_type, 0, 0, eid, 1, 0, NULL, 0, 0,
            0, image, &image_len) != OG_SUCCESS) {
        return OG_ERROR;
    }
    if (graph_packed_place(page, page_size, slot_index, 0, image, image_len) != OG_SUCCESS) {
        memcpy(page, saved, page_size);
        return OG_ERROR;
    }
    return OG_SUCCESS;
}
