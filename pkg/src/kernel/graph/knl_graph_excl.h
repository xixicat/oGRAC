#ifndef __KNL_GRAPH_EXCL_H__
#define __KNL_GRAPH_EXCL_H__

#include "knl_graph_adj.h"

#ifdef __cplusplus
extern "C" {
#endif

#define GRAPH_OBJ_KIND_DIR_ENTRY 1u
#define GRAPH_OBJ_KIND_TYPE_LIST 3u
#define GRAPH_OBJ_KIND_SHARD_ARRAY 4u
#define GRAPH_OBJ_KIND_MIGRATION 5u
#define GRAPH_EXCL_ITL_CAPACITY 4u
#define GRAPH_DATA_ITL_CAPACITY 16u
#define GRAPH_EXCL_CHAIN_CAP 64u
#define GRAPH_LOCATOR_DATA_PAGE 0xFFFFu
#define GRAPH_ADJ_DEGREE_CAP 100000u

int graph_excl_kind_ok(uint8 kind, int shared_page);
int graph_excl_locator_ok(uint8 kind, uint16 shard_count, uint16 object_slot);
int graph_excl_should_promote(const uint8 *page, uint32 page_size, graph_vid_t owner, uint32 edge_type);
status_t graph_excl_format(uint8 *page, uint32 page_size, graph_vid_t owner, uint8 direction, uint32 directory_version,
    const graph_page_identity_t *identity);
status_t graph_data_format(uint8 *page, uint32 page_size, graph_vid_t owner, uint8 direction, uint32 edge_type,
    uint16 schema_layout_id, uint32 directory_version, const graph_page_identity_t *identity);
status_t graph_excl_put_dir(uint8 *page, uint32 page_size, const graph_adj_dir_entry_t *entry, uint16 *slot_index);
status_t graph_excl_put_list(uint8 *page, uint32 page_size, uint32 edge_type, uint16 schema_layout_id,
    const graph_adj_entry_base_t *entries, uint32 count, uint16 *slot_index);
status_t graph_excl_read_dir(const uint8 *page, uint32 page_size, graph_vid_t owner, uint8 direction,
    uint32 directory_version, uint16 slot_index, graph_adj_dir_entry_t *entry);
status_t graph_excl_find_type(const uint8 *page, uint32 page_size, graph_vid_t owner, uint8 direction,
    uint32 directory_version, uint32 edge_type, uint16 *slot_index, graph_adj_dir_entry_t *entry);
status_t graph_excl_list_read(const uint8 *page, uint32 page_size, uint16 slot_index, uint32 index,
    graph_vid_t *neighbor, graph_eid_t *eid, uint32 *count);
status_t graph_data_append(uint8 *page, uint32 page_size, graph_vid_t neighbor, graph_eid_t eid);
status_t graph_data_split(uint8 *page, uint32 page_size, uint8 *fresh, uint32 fresh_size,
    const graph_page_identity_t *identity);
status_t graph_data_scan(const uint8 *page, uint32 page_size, graph_vid_t owner, uint8 direction, uint32 edge_type,
    uint32 directory_version, graph_adj_hit_t *hits, uint32 cap, uint32 *count);
status_t graph_promote_image(const uint8 *packed, uint32 packed_size, graph_vid_t owner, uint8 direction,
    uint32 edge_type, uint16 schema_layout_id, graph_vid_t neighbor, graph_eid_t eid, uint8 *dir_page,
    uint32 dir_size, const graph_page_identity_t *dir_identity, uint8 *data_page, uint32 data_size,
    const graph_page_identity_t *data_identity, graph_adj_descriptor_t *root);

#ifdef __cplusplus
}
#endif

#endif
