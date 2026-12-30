#ifndef __KNL_GRAPH_PACKED_H__
#define __KNL_GRAPH_PACKED_H__

#include "knl_graph_freedir.h"

#ifdef __cplusplus
extern "C" {
#endif

#define GRAPH_ADJ_F_PACKED 0x01u
#define GRAPH_ADJ_F_EXTERNAL 0x02u
#define GRAPH_ADJ_F_SHARED 0x10u
#define GRAPH_ADJ_F_IN_FREE 0x20u
#define GRAPH_ADJ_F_CHECKED_OUT 0x40u
#define GRAPH_OBJ_KIND_OWNER_LISTS 2u
#define GRAPH_OBJ_ST_ALLOCATED 0x01u
#define GRAPH_OBJ_ST_DELETED 0x02u
#define GRAPH_SHARED_ITL_CAPACITY 16u
#define GRAPH_ENTRY_FORMAT_16 0u
#define GRAPH_ENTRY_FORMAT_24 1u
#define GRAPH_ENTRY_FORMAT_32 2u
#define GRAPH_ENTRY_SIZE_16 16u
#define GRAPH_ENTRY_SIZE_24 24u
#define GRAPH_ENTRY_SIZE_32 32u

int graph_entry_size_ok(uint16 entry_size);
uint16 graph_entry_size_of_payload(uint8 payload_bytes);
uint8 graph_entry_format_of_size(uint16 entry_size);
status_t graph_shared_format(uint8 *page, uint32 page_size, uint8 direction, const graph_page_identity_t *identity);
status_t graph_packed_put(uint8 *page, uint32 page_size, graph_vid_t owner, uint32 edge_type, uint16 schema_layout_id,
    graph_vid_t neighbor, graph_eid_t eid, uint16 *object_slot);
status_t graph_packed_put_ex(uint8 *page, uint32 page_size, graph_vid_t owner, uint32 edge_type, uint16 schema_layout_id,
    graph_vid_t neighbor, graph_eid_t eid, uint16 entry_size, const uint8 *payload, uint16 payload_len, uint8 sort_key,
    uint8 sort_desc, uint16 *object_slot);
status_t graph_packed_overwrite(uint8 *page, uint32 page_size, graph_vid_t owner, uint32 edge_type, uint32 index,
    graph_vid_t neighbor, graph_eid_t eid);
status_t graph_packed_overwrite_payload(uint8 *page, uint32 page_size, graph_vid_t owner, uint32 edge_type,
    graph_eid_t eid, const uint8 *payload, uint16 payload_len);
status_t graph_packed_remove(uint8 *page, uint32 page_size, graph_vid_t owner, uint32 edge_type, graph_eid_t eid);
status_t graph_packed_count(const uint8 *page, uint32 page_size, graph_vid_t owner, uint32 edge_type, uint32 *count);
int graph_packed_has_owner(const uint8 *page, uint32 page_size, graph_vid_t owner);
status_t graph_packed_object(const uint8 *page, uint32 page_size, uint16 object_slot, uint16 *offset, uint16 *length,
    uint16 *generation);
status_t graph_packed_read(const uint8 *page, uint32 page_size, graph_vid_t owner, uint32 edge_type, uint32 index,
    graph_vid_t *neighbor, graph_eid_t *eid);
status_t graph_packed_read_ex(const uint8 *page, uint32 page_size, graph_vid_t owner, uint32 edge_type, uint32 index,
    graph_vid_t *neighbor, graph_eid_t *eid, uint8 *entry, uint16 entry_cap, uint16 *entry_size);
status_t graph_packed_export(const uint8 *page, uint32 page_size, graph_vid_t owner, uint8 *image, uint16 *image_len);
status_t graph_packed_adopt(uint8 *page, uint32 page_size, const uint8 *image, uint16 image_len, uint16 *object_slot);
status_t graph_packed_drop_owner(uint8 *page, uint32 page_size, graph_vid_t owner);

#ifdef __cplusplus
}
#endif

#endif
