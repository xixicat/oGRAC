#include "knl_graph_expand.h"
#include "knl_graph_freedir.h"
#include "knl_session.h"
#include "cm_error.h"

#include <stdlib.h>
#include <string.h>

#define GRAPH_FRONTIER_CAP 4096u
#define GRAPH_DIR_BOTH 3u

typedef struct st_graph_frontier {
    graph_vid_t vid;
    uint8 hops;
    graph_eid_t edges[6];
} graph_frontier_t;

static int graph_seen_eid(const graph_eid_t *edges, uint8 hops, graph_eid_t eid)
{
    uint8 i;

    for (i = 0; i < hops; i++) {
        if (edges[i] == eid) {
            return 1;
        }
    }
    return 0;
}

status_t graph_expand(knl_handle_t session, const graph_expand_req_t *req, graph_expand_hit_t *hits, uint32 cap,
    uint32 *count)
{
    graph_frontier_t *frontier = NULL;
    graph_frontier_t *next = NULL;
    graph_adj_hit_t *adj = NULL;
    uint32 frontier_count = 1;
    uint8 hop;
    uint32 i;
    knl_session_t *knl = (knl_session_t *)session;

    *count = 0;
    if (req == NULL || req->min_hops < 1 || req->max_hops < req->min_hops || req->max_hops > 6) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "path length");
        return OG_ERROR;
    }
    CM_SAVE_STACK(knl->stack);
    frontier = (graph_frontier_t *)cm_push(knl->stack, sizeof(graph_frontier_t) * GRAPH_FRONTIER_CAP);
    next = (graph_frontier_t *)cm_push(knl->stack, sizeof(graph_frontier_t) * GRAPH_FRONTIER_CAP);
    if (frontier == NULL || next == NULL) {
        CM_RESTORE_STACK(knl->stack);
        OG_THROW_ERROR(ERR_ALLOC_MEMORY, (uint64)sizeof(graph_frontier_t) * GRAPH_FRONTIER_CAP, "graph frontier");
        return OG_ERROR;
    }
    adj = (graph_adj_hit_t *)malloc(sizeof(graph_adj_hit_t) * GRAPH_EXPAND_HIT_CAP);
    if (adj == NULL) {
        CM_RESTORE_STACK(knl->stack);
        OG_THROW_ERROR(ERR_ALLOC_MEMORY, (uint64)sizeof(graph_adj_hit_t) * GRAPH_EXPAND_HIT_CAP, "graph expand");
        return OG_ERROR;
    }
    frontier[0].vid = req->start;
    frontier[0].hops = 0;
    memset(frontier[0].edges, 0, sizeof(frontier[0].edges));
    for (hop = 1; hop <= req->max_hops; hop++) {
        uint32 next_count = 0;
        for (i = 0; i < frontier_count; i++) {
            uint32 adj_count = 0;
            uint32 hit;
            uint8 dirs[2];
            uint32 dir_count = 0;
            uint32 d;

            if (req->direction == GRAPH_ADJ_DIR_IN) {
                dirs[0] = GRAPH_ADJ_DIR_IN;
                dir_count = 1;
            } else if (req->direction == GRAPH_DIR_BOTH) {
                dirs[0] = GRAPH_ADJ_DIR_OUT;
                dirs[1] = GRAPH_ADJ_DIR_IN;
                dir_count = 2;
            } else {
                dirs[0] = GRAPH_ADJ_DIR_OUT;
                dir_count = 1;
            }
            for (d = 0; d < dir_count; d++) {
                if (graph_query_neighbors(session, req->graph_name, req->schema, frontier[i].vid, dirs[d],
                    req->edge_type, req->schema_layout_id, req->query_scn, adj, GRAPH_EXPAND_HIT_CAP,
                    &adj_count) != OG_SUCCESS) {
                    free(adj);
                    CM_RESTORE_STACK(knl->stack);
                    return OG_ERROR;
                }
                for (hit = 0; hit < adj_count; hit++) {
                    if (graph_seen_eid(frontier[i].edges, frontier[i].hops, adj[hit].eid)) {
                        continue;
                    }
                    if (hop >= req->min_hops) {
                        if (*count >= cap) {
                            free(adj);
                            CM_RESTORE_STACK(knl->stack);
                            OG_THROW_ERROR(ERR_INVALID_PARAMETER, "expand capacity");
                            return OG_ERROR;
                        }
                        hits[*count].vid = adj[hit].neighbor_vid;
                        hits[*count].eid = adj[hit].eid;
                        hits[*count].hops = hop;
                        memcpy(hits[*count].edges, frontier[i].edges, sizeof(frontier[i].edges));
                        hits[*count].edges[hop - 1] = adj[hit].eid;
                        (*count)++;
                    }
                    if (hop < req->max_hops) {
                        if (next_count >= GRAPH_FRONTIER_CAP) {
                            free(adj);
                            CM_RESTORE_STACK(knl->stack);
                            OG_THROW_ERROR(ERR_INVALID_PARAMETER, "frontier capacity");
                            return OG_ERROR;
                        }
                        next[next_count].vid = adj[hit].neighbor_vid;
                        next[next_count].hops = hop;
                        memcpy(next[next_count].edges, frontier[i].edges, sizeof(frontier[i].edges));
                        next[next_count].edges[hop - 1] = adj[hit].eid;
                        next_count++;
                    }
                }
            }
        }
        memcpy(frontier, next, sizeof(graph_frontier_t) * next_count);
        frontier_count = next_count;
        if (frontier_count == 0) {
            break;
        }
    }
    free(adj);
    CM_RESTORE_STACK(knl->stack);
    return OG_SUCCESS;
}
