#include "knl_graph_adj.h"

#include "knl_graph_id.h"

#include <string.h>

status_t graph_adj_scan_packed(const uint8 *page, uint32 page_size, graph_vid_t owner, uint32 edge_type,
    graph_adj_hit_t *hits, uint32 cap, uint32 *count)
{
    const graph_adj_dir_page_header_t *header = NULL;
    uint32 n = 0;
    uint32 i;

    if (page == NULL || count == NULL || page_size < GRAPH_PAGE_HEAD_SIZE + sizeof(graph_page_identity_t) +
        sizeof(graph_adj_dir_page_header_t)) {
        return OG_ERROR;
    }
    header = (const graph_adj_dir_page_header_t *)(page + GRAPH_PAGE_HEAD_SIZE + sizeof(graph_page_identity_t));
    if ((header->flags & GRAPH_ADJ_F_SHARED) == 0 || (header->flags & GRAPH_ADJ_F_PACKED) == 0 ||
        header->owner_vid != 0 || header->directory_version != 0 ||
        header->next_page.logical_page_no != 0xFFFFFFFFU) {
        return OG_ERROR;
    }
    if (graph_packed_count(page, page_size, owner, edge_type, &n) != OG_SUCCESS) {
        return OG_ERROR;
    }
    if (n > cap) {
        return OG_ERROR;
    }
    for (i = 0; i < n; i++) {
        {
            uint8 raw[GRAPH_ENTRY_SIZE_32];
            uint16 entry_size = GRAPH_ENTRY_SIZE_16;
            if (graph_packed_read_ex(page, page_size, owner, edge_type, i, &hits[i].neighbor_vid, &hits[i].eid, raw,
                sizeof(raw), &entry_size) != OG_SUCCESS) {
                return OG_ERROR;
            }
            hits[i].entry_size = entry_size;
            hits[i].inline_state = 0;
            memset(hits[i].inline_bytes, 0, sizeof(hits[i].inline_bytes));
            if (entry_size > GRAPH_ENTRY_SIZE_16) {
                uint16 n = (uint16)(entry_size - GRAPH_ENTRY_SIZE_16);
                memcpy(hits[i].inline_bytes, raw + GRAPH_ENTRY_SIZE_16, n);
                memcpy(&hits[i].inline_state, hits[i].inline_bytes, sizeof(hits[i].inline_state));
            }
        }
    }
    *count = n;
    return OG_SUCCESS;
}

static int graph_direct_next_empty(const graph_adj_locator_t *next_page)
{
    return next_page->logical_page_no == 0 || next_page->logical_page_no == 0xFFFFFFFFU;
}

status_t graph_adj_scan_direct(const uint8 *page, uint32 page_size, graph_vid_t owner, uint8 direction,
    uint32 edge_type, graph_adj_hit_t *hits, uint32 cap, uint32 *count)
{
    const graph_adj_data_page_header_t *header = NULL;
    uint16 limit;
    uint16 i;

    if (page == NULL || count == NULL || hits == NULL) {
        return OG_ERROR;
    }
    if (page_size < GRAPH_PAGE_HEAD_SIZE + sizeof(graph_page_identity_t) + sizeof(graph_adj_data_page_header_t)) {
        return OG_ERROR;
    }
    header = (const graph_adj_data_page_header_t *)(page + GRAPH_PAGE_HEAD_SIZE + sizeof(graph_page_identity_t));
    if (header->adj_data_format_version != GRAPH_FORMAT_VERSION_V1 || header->header_bytes != sizeof(*header) ||
        header->owner_vid != owner || header->direction != direction || header->edge_type_id != edge_type ||
        header->directory_version != 0 || !graph_entry_size_ok(header->entry_size)) {
        return OG_ERROR;
    }
    if (!graph_direct_next_empty(&header->next_page)) {
        return OG_ERROR;
    }
    if (header->slot_count > cap) {
        return OG_ERROR;
    }
    limit = (uint16)(page_size - GRAPH_PAGE_TAIL_SIZE - (uint32)header->itl_capacity * GRAPH_PCR_ITL_SIZE);
    *count = 0;
    for (i = 0; i < header->slot_count; i++) {
        uint32 at = (uint32)limit - (uint32)(i + 1u) * sizeof(graph_adj_slot_t);
        const graph_adj_slot_t *slot = (const graph_adj_slot_t *)(page + at);
        graph_adj_entry_base_t item;

        if ((slot->flags & 0x0f) == 0 || (slot->flags & 0x02) != 0 || (slot->flags >> 4) != 0) {
            continue;
        }
        if ((uint32)slot->entry_offset + slot->entry_length > page_size ||
            !graph_entry_size_ok(slot->entry_length)) {
            return OG_ERROR;
        }
        memcpy(&item, page + slot->entry_offset, sizeof(item));
        hits[*count].neighbor_vid = item.neighbor_vid;
        hits[*count].eid = item.eid;
        hits[*count].entry_size = slot->entry_length;
        (*count)++;
    }
    return OG_SUCCESS;
}

int graph_edge_identity_ok(uint16 edge_part, uint16 out_part, uint16 in_part, uint16 eid_part, graph_vid_t src_vid,
    graph_vid_t dst_vid, graph_vid_t out_neighbor, graph_vid_t in_neighbor)
{
    graph_vid_fields_t src;
    graph_vid_fields_t dst;

    if (graph_decode_vid(src_vid, &src) != OG_SUCCESS || graph_decode_vid(dst_vid, &dst) != OG_SUCCESS) {
        return 0;
    }
    if (edge_part != src.virtual_partition_id || out_part != src.virtual_partition_id ||
        in_part != dst.virtual_partition_id || eid_part != src.virtual_partition_id) {
        return 0;
    }
    if (out_neighbor != dst_vid || in_neighbor != src_vid) {
        return 0;
    }
    return 1;
}

int graph_page_id_less(uint16 file_a, uint32 page_a, uint16 file_b, uint32 page_b)
{
    if (file_a != file_b) {
        return file_a < file_b;
    }
    return page_a < page_b;
}
