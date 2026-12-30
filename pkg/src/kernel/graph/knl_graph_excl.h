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
status_t graph_data_format_ex(uint8 *page, uint32 page_size, graph_vid_t owner, uint8 direction, uint32 edge_type,
    uint16 schema_layout_id, uint32 directory_version, uint16 entry_size, uint8 entry_format, uint8 sort_key,
    uint8 sort_desc, const graph_page_identity_t *identity);
status_t graph_excl_put_dir(uint8 *page, uint32 page_size, const graph_adj_dir_entry_t *entry, uint16 *slot_index);
status_t graph_excl_put_object(uint8 *page, uint32 page_size, uint8 kind, const uint8 *bytes, uint16 length,
    uint16 *slot_index);
status_t graph_excl_read_object(const uint8 *page, uint32 page_size, uint16 slot_index, uint8 kind, uint8 *bytes,
    uint16 length);
status_t graph_excl_write_dir(uint8 *page, uint32 page_size, uint16 slot_index, const graph_adj_dir_entry_t *entry);
status_t graph_data_set_shard(uint8 *page, uint32 page_size, uint16 shard_id, uint16 shard_count);
status_t graph_data_mark_copied(uint8 *page, uint32 page_size, graph_eid_t eid, int *found);
int graph_data_eid_copied(const uint8 *page, uint32 page_size, graph_eid_t eid);
status_t graph_excl_put_list(uint8 *page, uint32 page_size, uint32 edge_type, uint16 schema_layout_id,
    const graph_adj_entry_base_t *entries, uint32 count, uint16 *slot_index);
status_t graph_excl_put_list_ex(uint8 *page, uint32 page_size, uint32 edge_type, uint16 schema_layout_id,
    const uint8 *entries, uint32 count, uint16 entry_size, uint8 sort_key, uint8 sort_desc, uint16 *slot_index);
status_t graph_excl_read_dir(const uint8 *page, uint32 page_size, graph_vid_t owner, uint8 direction,
    uint32 directory_version, uint16 slot_index, graph_adj_dir_entry_t *entry);
status_t graph_excl_find_type(const uint8 *page, uint32 page_size, graph_vid_t owner, uint8 direction,
    uint32 directory_version, uint32 edge_type, uint16 *slot_index, graph_adj_dir_entry_t *entry);
status_t graph_excl_list_read(const uint8 *page, uint32 page_size, uint16 slot_index, uint32 index,
    graph_vid_t *neighbor, graph_eid_t *eid, uint32 *count);
status_t graph_excl_list_read_ex(const uint8 *page, uint32 page_size, uint16 slot_index, uint32 index,
    graph_vid_t *neighbor, graph_eid_t *eid, uint32 *count, uint8 *entry, uint16 entry_cap, uint16 *entry_size);
status_t graph_data_append(uint8 *page, uint32 page_size, graph_vid_t neighbor, graph_eid_t eid);
status_t graph_data_append_ex(uint8 *page, uint32 page_size, graph_vid_t neighbor, graph_eid_t eid, const uint8 *payload,
    uint16 payload_len, uint8 ordered, uint8 sort_desc, int64 sort_key, uint16 sort_state);
status_t graph_data_append_exw(uint8 *page, uint32 page_size, graph_vid_t neighbor, graph_eid_t eid, const uint8 *payload,
    uint16 payload_len, uint8 ordered, uint8 sort_desc, int64 sort_key, uint16 sort_state, uint8 sort_width);
status_t graph_data_split(uint8 *page, uint32 page_size, uint8 *fresh, uint32 fresh_size,
    const graph_page_identity_t *identity);
status_t graph_data_split_ex(uint8 *page, uint32 page_size, uint8 *fresh, uint32 fresh_size,
    const graph_page_identity_t *identity, uint8 sort_desc, uint8 sort_width);
status_t graph_data_scan(const uint8 *page, uint32 page_size, graph_vid_t owner, uint8 direction, uint32 edge_type,
    uint32 directory_version, graph_adj_hit_t *hits, uint32 cap, uint32 *count);
status_t graph_data_update_entry(uint8 *page, uint32 page_size, graph_eid_t eid, const uint8 *entry, uint16 entry_size,
    int64 sort_key, uint16 sort_state, uint16 *slot_id);
status_t graph_data_update_entry_ex(uint8 *page, uint32 page_size, graph_eid_t eid, const uint8 *entry, uint16 entry_size,
    int64 sort_key, uint16 sort_state, uint8 sort_desc, uint8 sort_width, uint16 *slot_id);
status_t graph_data_rewrite_payload(uint8 *page, uint32 page_size, graph_eid_t eid, const uint8 *payload,
    uint16 payload_len, int64 sort_key, uint16 sort_state, uint8 sort_desc, uint8 sort_width, graph_vid_t *neighbor,
    uint32 *next_logical, int *found);
status_t graph_data_ordered_bounds(const uint8 *page, uint32 page_size, uint8 sort_width, int64 *newest, int64 *oldest,
    uint32 *live);
status_t graph_data_delete_eid(uint8 *page, uint32 page_size, graph_eid_t eid, int *found);
status_t graph_data_reclaim_slot(uint8 *page, uint32 page_size, uint16 slot_id, int retire);
status_t graph_data_slot_generation(const uint8 *page, uint32 page_size, uint16 slot_id, uint16 *generation);
status_t graph_data_deleted_slot(const uint8 *page, uint32 page_size, uint16 slot_id, uint16 *generation, uint8 *itl_id);
status_t graph_data_bind_itl(uint8 *page, uint32 page_size, graph_eid_t eid, uint8 itl_id);
status_t graph_data_bind_slot_itl(uint8 *page, uint32 page_size, uint16 slot_id, uint8 itl_id);
uint16 graph_data_itl_limit(uint32 page_size);
status_t graph_promote_image(const uint8 *packed, uint32 packed_size, graph_vid_t owner, uint8 direction,
    uint32 edge_type, uint16 schema_layout_id, graph_vid_t neighbor, graph_eid_t eid, uint8 *dir_page,
    uint32 dir_size, const graph_page_identity_t *dir_identity, uint8 *data_page, uint32 data_size,
    const graph_page_identity_t *data_identity, graph_adj_descriptor_t *root);
status_t graph_promote_image_ex(const uint8 *packed, uint32 packed_size, graph_vid_t owner, uint8 direction,
    uint32 edge_type, uint16 schema_layout_id, graph_vid_t neighbor, graph_eid_t eid, const uint8 *payload,
    uint16 payload_len, uint8 ordered, uint8 sort_desc, int64 sort_key, uint8 sort_width, uint8 *dir_page,
    uint32 dir_size, const graph_page_identity_t *dir_identity, uint8 *data_page, uint32 data_size,
    const graph_page_identity_t *data_identity, graph_adj_descriptor_t *root);

#ifdef __cplusplus
}
#endif

#endif
