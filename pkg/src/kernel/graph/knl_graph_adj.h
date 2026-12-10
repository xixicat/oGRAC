#ifndef __KNL_GRAPH_ADJ_H__
#define __KNL_GRAPH_ADJ_H__

#include "knl_graph_packed.h"

#ifdef __cplusplus
extern "C" {
#endif

#define GRAPH_ADJ_SCAN_CAP 32u

typedef struct st_graph_adj_hit {
    graph_vid_t neighbor_vid;
    graph_eid_t eid;
} graph_adj_hit_t;

status_t graph_adj_scan_packed(const uint8 *page, uint32 page_size, graph_vid_t owner, uint32 edge_type,
    graph_adj_hit_t *hits, uint32 cap, uint32 *count);
status_t graph_adj_scan_direct(const uint8 *page, uint32 page_size, graph_vid_t owner, uint8 direction,
    uint32 edge_type, graph_adj_hit_t *hits, uint32 cap, uint32 *count);
int graph_edge_identity_ok(uint16 edge_part, uint16 out_part, uint16 in_part, uint16 eid_part, graph_vid_t src_vid,
    graph_vid_t dst_vid, graph_vid_t out_neighbor, graph_vid_t in_neighbor);
int graph_page_id_less(uint16 file_a, uint32 page_a, uint16 file_b, uint32 page_b);

#ifdef __cplusplus
}
#endif

#endif
