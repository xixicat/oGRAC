#ifndef __KNL_GRAPH_FREEDIR_H__
#define __KNL_GRAPH_FREEDIR_H__

#include "knl_graph_persistent.h"

#ifdef __cplusplus
extern "C" {
#endif

#define GRAPH_FREE_ROLE_INDEX 1u
#define GRAPH_FREE_ROLE_STACK 2u
#define GRAPH_FREE_EDGE_BUCKETS 4u
#define GRAPH_FREE_SHARED_BUCKETS 8u
#define GRAPH_ADJ_DIR_OUT 1u
#define GRAPH_ADJ_DIR_IN 2u
#define GRAPH_EDGE_F_IN_FREE 0x0001u
#define GRAPH_EDGE_F_CHECKED_OUT 0x0002u
#define GRAPH_SHARED_MIN_FREE 56u
#define GRAPH_PACKED_MAX_BYTES 2048u
#define GRAPH_PACKED_MAX_ENTRIES 32u

/* -1 means the page stays out of the directory. */
int graph_edge_free_bucket(uint16 slots_per_page, uint16 used_slots);
int graph_shared_free_bucket(uint32 free_bytes, uint8 direction);
int graph_free_claim_checked_out(uint16 flags, uint16 active_itl);

status_t graph_free_index_format(uint8 *page, uint32 page_size, uint32 graph_id, uint32 segment_id);
status_t graph_free_stack_format(uint8 *page, uint32 page_size, uint32 graph_id, uint32 segment_id,
    uint16 schema_layout_id, uint16 slot_size, uint8 bucket_id);
status_t graph_free_stack_push(uint8 *page, uint32 page_size, uint32 logical_page);
status_t graph_free_stack_pop(uint8 *page, uint32 page_size, uint32 *logical_page);
int graph_free_stack_contains(const uint8 *page, uint32 page_size, uint32 logical_page);
int graph_free_stacks_hold(uint8 **pages, uint32 page_count, uint32 page_size, uint32 logical_page);
status_t graph_free_stacks_push(uint8 **pages, uint32 page_count, uint32 page_size, int bucket, uint32 logical_page);
status_t graph_free_index_set(uint8 *page, uint32 page_size, uint16 schema_layout_id, uint16 slot_size,
    uint8 bucket_id, uint32 head_logical_page, uint32 page_count);
status_t graph_free_index_find(const uint8 *page, uint32 page_size, uint16 schema_layout_id, uint16 slot_size,
    uint8 bucket_id, graph_free_dir_index_entry_t *entry);

#ifdef __cplusplus
}
#endif

#endif
