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
    graph_eid_t edges[GRAPH_EXPAND_MAX_HOPS];
    graph_vid_t vids[GRAPH_EXPAND_MAX_HOPS + 1];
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

static int graph_seen_vid(const graph_vid_t *vids, uint8 hops, graph_vid_t vid)
{
    uint8 i;
    for (i = 0; i <= hops; i++) {
        if (vids[i] == vid) {
            return 1;
        }
    }
    return 0;
}

static uint8 graph_max_hops(const graph_expand_req_t *req)
{
    if (req->unbounded || req->max_hops == 0) {
        return GRAPH_EXPAND_MAX_HOPS;
    }
    return req->max_hops;
}

static status_t graph_neighbors(knl_handle_t session, const graph_expand_req_t *req, graph_vid_t vid, uint8 dir,
    graph_adj_hit_t *adj, uint32 cap, uint32 *count)
{
    uint32 t;
    uint32 total = 0;
    uint32 type_count = req->edge_type_count;

    *count = 0;
    if (type_count == 0) {
        return graph_query_neighbors(session, req->graph_name, req->schema, vid, dir, req->edge_type,
            req->schema_layout_id, req->query_scn, adj, cap, count);
    }
    for (t = 0; t < type_count; t++) {
        uint32 got = 0;
        if (graph_query_neighbors(session, req->graph_name, req->schema, vid, dir, req->edge_types[t],
                req->schema_layout_ids[t], req->query_scn, adj + total, cap - total, &got) != OG_SUCCESS) {
            return OG_ERROR;
        }
        total += got;
        if (total >= cap) {
            break;
        }
    }
    *count = total;
    return OG_SUCCESS;
}

static void graph_fill_dirs(uint8 direction, uint8 *dirs, uint32 *dir_count)
{
    if (direction == GRAPH_ADJ_DIR_IN) {
        dirs[0] = GRAPH_ADJ_DIR_IN;
        *dir_count = 1;
    } else if (direction == GRAPH_DIR_BOTH) {
        dirs[0] = GRAPH_ADJ_DIR_OUT;
        dirs[1] = GRAPH_ADJ_DIR_IN;
        *dir_count = 2;
    } else {
        dirs[0] = GRAPH_ADJ_DIR_OUT;
        *dir_count = 1;
    }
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
    uint8 max_hops;

    *count = 0;
    if (req == NULL || req->max_hops < req->min_hops) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "path length");
        return OG_ERROR;
    }
    max_hops = graph_max_hops(req);
    if (req->min_hops == 0) {
        if (*count >= cap) {
            OG_THROW_ERROR(ERR_INVALID_PARAMETER, "expand capacity");
            return OG_ERROR;
        }
        hits[0].vid = req->start;
        hits[0].eid = 0;
        hits[0].hops = 0;
        memset(hits[0].edges, 0, sizeof(hits[0].edges));
        hits[0].vids[0] = req->start;
        (*count)++;
    }
    if (max_hops == 0) {
        return OG_SUCCESS;
    }
    frontier = (graph_frontier_t *)malloc(sizeof(graph_frontier_t) * GRAPH_FRONTIER_CAP);
    next = (graph_frontier_t *)malloc(sizeof(graph_frontier_t) * GRAPH_FRONTIER_CAP);
    if (frontier == NULL || next == NULL) {
        free(frontier);
        free(next);
        OG_THROW_ERROR(ERR_ALLOC_MEMORY, (uint64)sizeof(graph_frontier_t) * GRAPH_FRONTIER_CAP, "graph frontier");
        return OG_ERROR;
    }
    adj = (graph_adj_hit_t *)malloc(sizeof(graph_adj_hit_t) * GRAPH_EXPAND_HIT_CAP);
    if (adj == NULL) {
        free(frontier);
        free(next);
        OG_THROW_ERROR(ERR_ALLOC_MEMORY, (uint64)sizeof(graph_adj_hit_t) * GRAPH_EXPAND_HIT_CAP, "graph expand");
        return OG_ERROR;
    }
    frontier[0].vid = req->start;
    frontier[0].hops = 0;
    memset(frontier[0].edges, 0, sizeof(frontier[0].edges));
    frontier[0].vids[0] = req->start;
    for (hop = 1; hop <= max_hops; hop++) {
        uint32 next_count = 0;
        for (i = 0; i < frontier_count; i++) {
            uint32 adj_count = 0;
            uint32 hit;
            uint8 dirs[2];
            uint32 dir_count = 0;
            uint32 d;

            graph_fill_dirs(req->direction, dirs, &dir_count);
            for (d = 0; d < dir_count; d++) {
                if (graph_neighbors(session, req, frontier[i].vid, dirs[d], adj, GRAPH_EXPAND_HIT_CAP, &adj_count) !=
                    OG_SUCCESS) {
                    free(adj);
                    free(frontier);
                    free(next);
                    return OG_ERROR;
                }
                for (hit = 0; hit < adj_count; hit++) {
                    if (graph_seen_eid(frontier[i].edges, frontier[i].hops, adj[hit].eid) ||
                        graph_seen_vid(frontier[i].vids, frontier[i].hops, adj[hit].neighbor_vid)) {
                        continue;
                    }
                    if (hop >= req->min_hops) {
                        if (*count >= cap) {
                            free(adj);
                            free(frontier);
                            free(next);
                            OG_THROW_ERROR(ERR_INVALID_PARAMETER, "expand capacity");
                            return OG_ERROR;
                        }
                        hits[*count].vid = adj[hit].neighbor_vid;
                        hits[*count].eid = adj[hit].eid;
                        hits[*count].hops = hop;
                        memcpy(hits[*count].edges, frontier[i].edges, sizeof(frontier[i].edges));
                        memcpy(hits[*count].vids, frontier[i].vids, sizeof(frontier[i].vids));
                        hits[*count].edges[hop - 1] = adj[hit].eid;
                        hits[*count].vids[hop] = adj[hit].neighbor_vid;
                        (*count)++;
                    }
                    if (hop < max_hops) {
                        if (next_count >= GRAPH_FRONTIER_CAP) {
                            free(adj);
                            free(frontier);
                            free(next);
                            OG_THROW_ERROR(ERR_INVALID_PARAMETER, "frontier capacity");
                            return OG_ERROR;
                        }
                        next[next_count].vid = adj[hit].neighbor_vid;
                        next[next_count].hops = hop;
                        memcpy(next[next_count].edges, frontier[i].edges, sizeof(frontier[i].edges));
                        memcpy(next[next_count].vids, frontier[i].vids, sizeof(frontier[i].vids));
                        next[next_count].edges[hop - 1] = adj[hit].eid;
                        next[next_count].vids[hop] = adj[hit].neighbor_vid;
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
    free(frontier);
    free(next);
    return OG_SUCCESS;
}

status_t graph_shortest_path(knl_handle_t session, const graph_expand_req_t *req, uint8 all_paths,
    graph_expand_hit_t *hits, uint32 cap, uint32 *count)
{
    graph_expand_hit_t *all = NULL;
    uint32 all_count = 0;
    uint32 i;
    uint8 best = 0xFF;
    graph_expand_req_t walk = *req;

    *count = 0;
    if (!req->has_target) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "shortest path");
        return OG_ERROR;
    }
    if (req->start == req->target && req->min_hops == 0) {
        hits[0].vid = req->start;
        hits[0].eid = 0;
        hits[0].hops = 0;
        hits[0].vids[0] = req->start;
        *count = 1;
        return OG_SUCCESS;
    }
    all = (graph_expand_hit_t *)malloc(sizeof(graph_expand_hit_t) * cap);
    if (all == NULL) {
        OG_THROW_ERROR(ERR_ALLOC_MEMORY, (uint64)sizeof(graph_expand_hit_t) * cap, "shortest path");
        return OG_ERROR;
    }
    walk.has_target = 0;
    if (graph_expand(session, &walk, all, cap, &all_count) != OG_SUCCESS) {
        free(all);
        return OG_ERROR;
    }
    for (i = 0; i < all_count; i++) {
        if (all[i].vid == req->target && all[i].hops < best) {
            best = all[i].hops;
        }
    }
    if (best == 0xFF) {
        free(all);
        return OG_SUCCESS;
    }
    for (i = 0; i < all_count; i++) {
        if (all[i].vid != req->target || all[i].hops != best) {
            continue;
        }
        if (*count >= cap) {
            free(all);
            OG_THROW_ERROR(ERR_INVALID_PARAMETER, "expand capacity");
            return OG_ERROR;
        }
        hits[(*count)++] = all[i];
        if (!all_paths) {
            break;
        }
    }
    free(all);
    return OG_SUCCESS;
}
