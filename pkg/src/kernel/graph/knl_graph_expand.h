#ifndef __KNL_GRAPH_EXPAND_H__
#define __KNL_GRAPH_EXPAND_H__

#include "knl_graph_adj.h"
#include "knl_graph_edge.h"

#ifdef __cplusplus
extern "C" {
#endif

#define GRAPH_EXPAND_HIT_CAP 8192u

typedef struct st_graph_expand_req {
    const char *graph_name;
    const char *schema;
    graph_vid_t start;
    uint8 direction;
    uint32 edge_type;
    uint16 schema_layout_id;
    uint8 min_hops;
    uint8 max_hops;
    uint64 query_scn;
} graph_expand_req_t;

typedef struct st_graph_expand_hit {
    graph_vid_t vid;
    graph_eid_t eid;
    uint8 hops;
    graph_eid_t edges[6];
} graph_expand_hit_t;

status_t graph_expand(knl_handle_t session, const graph_expand_req_t *req, graph_expand_hit_t *hits, uint32 cap,
    uint32 *count);

#ifdef __cplusplus
}
#endif

#endif
