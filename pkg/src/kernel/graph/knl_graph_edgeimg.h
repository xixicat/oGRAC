#ifndef __KNL_GRAPH_EDGEIMG_H__
#define __KNL_GRAPH_EDGEIMG_H__

#include "knl_graph_layout.h"

#ifdef __cplusplus
extern "C" {
#endif

#define GRAPH_EDGE_ITL_CAPACITY 8u
#define GRAPH_EDGE_M_ALLOCATED 0x0001u
#define GRAPH_EDGE_M_HAS_PROPERTY 0x0008u
#define GRAPH_EDGE_M_OUT_COPY 0x0010u
#define GRAPH_EDGE_M_IN_COPY 0x0020u
#define GRAPH_EDGE_PROP_ROW 3u

status_t graph_edge_format(uint8 *page, uint32 page_size, uint32 edge_type_id, uint16 schema_layout_id,
    uint16 slot_size, const graph_page_identity_t *identity);
status_t graph_edge_alloc(uint8 *page, uint32 page_size, uint16 *slot_id, uint8 itl_id, graph_vid_t src_vid,
    graph_vid_t dst_vid);
status_t graph_edge_reclaim_slot(uint8 *page, uint32 page_size, uint16 slot_id, int retire);
status_t graph_edge_apply_alloc(uint8 *page, uint32 page_size, uint16 slot_id, uint16 free_hint, uint16 used_slots,
    uint8 itl_id, uint8 itl_count, const uint8 *itl_bytes, uint16 itl_bytes_len, const uint8 *slot_image,
    uint16 slot_image_size);
status_t graph_edge_apply_undo(uint8 *page, uint32 page_size, uint16 slot_id, uint16 free_hint, uint16 used_slots,
    const uint8 *slot_image, uint16 slot_image_size);
graph_edge_page_header_t *graph_edge_header(uint8 *page, uint32 page_size);
uint8 *graph_edge_slot_bytes(uint8 *page, uint32 page_size, uint16 slot_id);

#ifdef __cplusplus
}
#endif

#endif
