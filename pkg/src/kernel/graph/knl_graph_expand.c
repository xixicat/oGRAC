#include "knl_graph_expand.h"
#include "knl_graph_freedir.h"
#include "knl_graph_route.h"
#include "knl_graph_cluster.h"
#include "knl_graph_id.h"
#include "knl_graph_segment_internal.h"
#include "knl_session.h"
#include "knl_context.h"
#include "knl_buffer.h"
#include "knl_buffer_access.h"
#include "cm_error.h"
#include "dtc_drc.h"

#include <stdio.h>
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
        return graph_query_neighbors_ex(session, req->graph_name, req->schema, vid, dir, req->edge_type,
            req->schema_layout_id, req->query_scn, req->filter.set ? &req->filter : NULL, adj, cap, count);
    }
    for (t = 0; t < type_count; t++) {
        uint32 got = 0;
        if (graph_query_neighbors_ex(session, req->graph_name, req->schema, vid, dir, req->edge_types[t],
                req->schema_layout_ids[t], req->query_scn, req->filter.set ? &req->filter : NULL, adj + total,
                cap - total, &got) != OG_SUCCESS) {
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
        knl_session_t *ks = (knl_session_t *)session;
        graph_ref_t graph;
        bool32 graph_found = OG_FALSE;
        uint16 buckets[GRAPH_FRONTIER_CAP];
        uint8 bucket_choice[GRAPH_FRONTIER_CAP];
        uint32 bucket_n = 0;
        uint32 b;

        if (req->graph_name != NULL) {
            (void)graph_dc_find_graph(session, req->graph_name, OG_FALSE, &graph_found, &graph);
        }
        for (i = 0; i < frontier_count; i++) {
            graph_vid_fields_t fields;
            uint32 seen = 0;
            if (graph_decode_vid(frontier[i].vid, &fields) != OG_SUCCESS) {
                continue;
            }
            for (b = 0; b < bucket_n; b++) {
                if (buckets[b] == fields.virtual_partition_id) {
                    seen = 1;
                    break;
                }
            }
            if (!seen && bucket_n < GRAPH_FRONTIER_CAP) {
                buckets[bucket_n] = fields.virtual_partition_id;
                bucket_choice[bucket_n] = GRAPH_PREFETCH_PULL;
                bucket_n++;
            }
        }
        for (b = 0; b < bucket_n; b++) {
            uint32 bucket_count = 0;
            uint32 remote_pages = 0;
            graph_placement_ref_t place;
            bool32 place_found = OG_FALSE;
            uint8 choice = GRAPH_PREFETCH_PULL;

            for (i = 0; i < frontier_count; i++) {
                graph_vid_fields_t fields;
                if (graph_decode_vid(frontier[i].vid, &fields) == OG_SUCCESS &&
                    fields.virtual_partition_id == buckets[b]) {
                    bucket_count++;
                }
            }
            if (graph_found) {
                (void)graph_dc_find_placement(session, graph.graph_id, buckets[b], &place_found, &place);
                if (place_found && place.state == GRAPH_STATUS_MIGRATING) {
                    free(adj);
                    free(frontier);
                    free(next);
                    OG_THROW_ERROR(ERR_OPERATIONS_NOT_SUPPORT, "graph placement migrating");
                    return OG_ERROR;
                }
            }
            if (place_found && DB_IS_CLUSTER(ks) && !graph_route_local(place.preferred_instance, ks->kernel->id)) {
                for (i = 0; i < frontier_count; i++) {
                    graph_vid_fields_t fields;
                    graph_ddl_def_t def;
                    graph_disk_seg_t seg;
                    page_id_t physical;
                    uint8 level = 0;
                    uint8 owner = 0;
                    drc_res_action_e action = 0;
                    if (graph_decode_vid(frontier[i].vid, &fields) != OG_SUCCESS ||
                        fields.virtual_partition_id != buckets[b]) {
                        continue;
                    }
                    memset(&def, 0, sizeof(def));
                    snprintf(def.graph_name, sizeof(def.graph_name), "%s", req->graph_name);
                    def.map_partition = fields.virtual_partition_id;
                    def.map_kind = GRAPH_SEG_VERTEX;
                    if (graph_open_segment(ks, &def, &seg, OG_FALSE) == OG_SUCCESS &&
                        graph_resolve_page(&seg, 0, &physical, &level) == OG_SUCCESS &&
                        drc_get_page_owner_id(ks, physical, &owner, &action) == OG_SUCCESS &&
                        owner != ks->kernel->id) {
                        remote_pages++;
                    }
                }
                if (graph_prefetch_choice(remote_pages, bucket_count, &choice) != 0) {
                    choice = GRAPH_PREFETCH_PULL;
                }
                bucket_choice[b] = choice;
                if (choice == GRAPH_PREFETCH_PULL) {
                    for (i = 0; i < frontier_count && remote_pages <= GRAPH_PREFETCH_PAGE_MAX; i++) {
                        graph_vid_fields_t fields;
                        graph_ddl_def_t def;
                        graph_disk_seg_t seg;
                        page_id_t physical;
                        uint8 level = 0;
                        if (graph_decode_vid(frontier[i].vid, &fields) != OG_SUCCESS ||
                            fields.virtual_partition_id != buckets[b]) {
                            continue;
                        }
                        memset(&def, 0, sizeof(def));
                        snprintf(def.graph_name, sizeof(def.graph_name), "%s", req->graph_name);
                        def.map_partition = fields.virtual_partition_id;
                        def.map_kind = GRAPH_SEG_VERTEX;
                        if (graph_open_segment(ks, &def, &seg, OG_FALSE) == OG_SUCCESS &&
                            graph_resolve_page(&seg, 0, &physical, &level) == OG_SUCCESS) {
                            buf_enter_page(ks, physical, LATCH_MODE_S, ENTER_PAGE_TRY_PREFETCH);
                            buf_leave_page(ks, OG_FALSE);
                        }
                    }
                }
            }
        }
        for (i = 0; i < frontier_count; i++) {
            uint32 adj_count = 0;
            uint32 hit;
            uint8 dirs[2];
            uint32 dir_count = 0;
            uint32 d;
            graph_vid_fields_t fields;
            graph_placement_ref_t place;
            bool32 place_found = OG_FALSE;
            uint8 choice = GRAPH_PREFETCH_PULL;

            if (graph_decode_vid(frontier[i].vid, &fields) == OG_SUCCESS && graph_found) {
                (void)graph_dc_find_placement(session, graph.graph_id, fields.virtual_partition_id, &place_found,
                    &place);
                for (b = 0; b < bucket_n; b++) {
                    if (buckets[b] == fields.virtual_partition_id) {
                        choice = bucket_choice[b];
                        break;
                    }
                }
            }

            graph_fill_dirs(req->direction, dirs, &dir_count);
            for (d = 0; d < dir_count; d++) {
                if (choice == GRAPH_PREFETCH_SHIP && place_found && DB_IS_CLUSTER(ks) &&
                    !graph_route_local(place.preferred_instance, ks->kernel->id)) {
                    uint32 t;
                    uint32 type_count = req->edge_type_count == 0 ? 1 : req->edge_type_count;
                    adj_count = 0;
                    for (t = 0; t < type_count; t++) {
                        uint32 got = 0;
                        uint32 et = req->edge_type_count == 0 ? req->edge_type : req->edge_types[t];
                        uint16 sl = req->edge_type_count == 0 ? req->schema_layout_id : req->schema_layout_ids[t];
                        if (graph_ship_frontier(ks, (uint8)place.preferred_instance, req->graph_name, req->query_scn,
                                dirs[d], et, sl, &frontier[i].vid, 1, adj + adj_count, GRAPH_EXPAND_HIT_CAP - adj_count,
                                &got) != OG_SUCCESS) {
                            free(adj);
                            free(frontier);
                            free(next);
                            return OG_ERROR;
                        }
                        adj_count += got;
                        if (adj_count >= GRAPH_EXPAND_HIT_CAP) {
                            break;
                        }
                    }
                } else if (graph_neighbors(session, req, frontier[i].vid, dirs[d], adj, GRAPH_EXPAND_HIT_CAP,
                    &adj_count) != OG_SUCCESS) {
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

#define SP_HASH 65536u
#define SP_NODE_CAP 200000u
#define SP_PARENT_CAP 400000u

typedef struct st_sp_node {
    graph_vid_t vid;
    uint8 dist;
    uint32 parent_begin;
    uint32 parent_count;
} sp_node_t;

typedef struct st_sp_parent {
    uint32 prev;
    graph_eid_t eid;
} sp_parent_t;

static uint32 sp_hash(graph_vid_t vid)
{
    return (uint32)(vid ^ (vid >> 32)) & (SP_HASH - 1);
}

static int32 sp_find(const int32 *table, const sp_node_t *nodes, graph_vid_t vid)
{
    uint32 slot = sp_hash(vid);
    uint32 n;
    for (n = 0; n < SP_HASH; n++) {
        int32 idx = table[(slot + n) & (SP_HASH - 1)];
        if (idx < 0) {
            return -1;
        }
        if (nodes[idx].vid == vid) {
            return idx;
        }
    }
    return -1;
}

static status_t sp_insert(int32 *table, sp_node_t *nodes, uint32 *node_count, graph_vid_t vid, uint8 dist, int32 *idx)
{
    uint32 slot = sp_hash(vid);
    uint32 n;
    if (*node_count >= SP_NODE_CAP) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "shortest path");
        return OG_ERROR;
    }
    for (n = 0; n < SP_HASH; n++) {
        uint32 at = (slot + n) & (SP_HASH - 1);
        if (table[at] < 0) {
            table[at] = (int32)*node_count;
            nodes[*node_count].vid = vid;
            nodes[*node_count].dist = dist;
            nodes[*node_count].parent_begin = 0;
            nodes[*node_count].parent_count = 0;
            *idx = (int32)*node_count;
            (*node_count)++;
            return OG_SUCCESS;
        }
    }
    OG_THROW_ERROR(ERR_INVALID_PARAMETER, "shortest path");
    return OG_ERROR;
}

static status_t sp_add_parent(sp_node_t *node, sp_parent_t *parents, uint32 *parent_count, uint32 prev, graph_eid_t eid)
{
    uint32 i;
    for (i = 0; i < node->parent_count; i++) {
        if (parents[node->parent_begin + i].prev == prev && parents[node->parent_begin + i].eid == eid) {
            return OG_SUCCESS;
        }
    }
    if (*parent_count >= SP_PARENT_CAP) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "shortest path");
        return OG_ERROR;
    }
    if (node->parent_count == 0) {
        node->parent_begin = *parent_count;
    } else if (node->parent_begin + node->parent_count != *parent_count) {
        /* Parents of one node stay contiguous only while that node is the latest writer.
         * A later node may have appended, so copy this node's parents to the end. */
        uint32 begin = *parent_count;
        for (i = 0; i < node->parent_count; i++) {
            if (*parent_count >= SP_PARENT_CAP) {
                OG_THROW_ERROR(ERR_INVALID_PARAMETER, "shortest path");
                return OG_ERROR;
            }
            parents[(*parent_count)++] = parents[node->parent_begin + i];
        }
        node->parent_begin = begin;
    }
    parents[*parent_count].prev = prev;
    parents[*parent_count].eid = eid;
    (*parent_count)++;
    node->parent_count++;
    return OG_SUCCESS;
}

static status_t sp_emit_paths(const sp_node_t *nodes, const sp_parent_t *parents, int32 at, uint8 all_paths,
    graph_vid_t *vids, graph_eid_t *edges, uint8 depth, graph_expand_hit_t *hits, uint32 cap, uint32 *count)
{
    const sp_node_t *node = &nodes[at];
    uint32 i;
    uint32 emitted = 0;

    vids[depth] = node->vid;
    if (node->dist == 0) {
        uint8 hops = depth;
        uint8 h;
        if (*count >= cap) {
            OG_THROW_ERROR(ERR_INVALID_PARAMETER, "expand capacity");
            return OG_ERROR;
        }
        hits[*count].hops = hops;
        hits[*count].vid = vids[0];
        hits[*count].eid = hops > 0 ? edges[0] : 0;
        for (h = 0; h <= hops; h++) {
            hits[*count].vids[h] = vids[hops - h];
        }
        for (h = 0; h < hops; h++) {
            hits[*count].edges[h] = edges[hops - 1 - h];
        }
        (*count)++;
        return OG_SUCCESS;
    }
    for (i = 0; i < node->parent_count; i++) {
        const sp_parent_t *parent = &parents[node->parent_begin + i];
        edges[depth] = parent->eid;
        if (sp_emit_paths(nodes, parents, (int32)parent->prev, all_paths, vids, edges, (uint8)(depth + 1), hits, cap,
                count) != OG_SUCCESS) {
            return OG_ERROR;
        }
        emitted++;
        if (!all_paths && emitted > 0) {
            break;
        }
    }
    return OG_SUCCESS;
}

status_t graph_shortest_path(knl_handle_t session, const graph_expand_req_t *req, uint8 all_paths,
    graph_expand_hit_t *hits, uint32 cap, uint32 *count)
{
    int32 *table = NULL;
    sp_node_t *nodes = NULL;
    sp_parent_t *parents = NULL;
    uint32 *queue = NULL;
    graph_adj_hit_t *adj = NULL;
    uint32 node_count = 0;
    uint32 parent_count = 0;
    uint32 qhead = 0;
    uint32 qtail = 0;
    uint8 max_hops;
    int32 start_idx = -1;
    int32 target_idx = -1;
    graph_vid_t vids[GRAPH_EXPAND_MAX_HOPS + 1];
    graph_eid_t edges[GRAPH_EXPAND_MAX_HOPS];
    uint8 dirs[2];
    uint32 dir_count = 0;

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
    max_hops = graph_max_hops(req);
    table = (int32 *)malloc(sizeof(int32) * SP_HASH);
    nodes = (sp_node_t *)malloc(sizeof(sp_node_t) * SP_NODE_CAP);
    parents = (sp_parent_t *)malloc(sizeof(sp_parent_t) * SP_PARENT_CAP);
    queue = (uint32 *)malloc(sizeof(uint32) * SP_NODE_CAP);
    adj = (graph_adj_hit_t *)malloc(sizeof(graph_adj_hit_t) * GRAPH_EXPAND_HIT_CAP);
    if (table == NULL || nodes == NULL || parents == NULL || queue == NULL || adj == NULL) {
        free(table);
        free(nodes);
        free(parents);
        free(queue);
        free(adj);
        OG_THROW_ERROR(ERR_ALLOC_MEMORY, (uint64)SP_NODE_CAP, "shortest path");
        return OG_ERROR;
    }
    memset(table, 0xFF, sizeof(int32) * SP_HASH);
    if (sp_insert(table, nodes, &node_count, req->start, 0, &start_idx) != OG_SUCCESS) {
        free(table);
        free(nodes);
        free(parents);
        free(queue);
        free(adj);
        return OG_ERROR;
    }
    queue[qtail++] = (uint32)start_idx;
    graph_fill_dirs(req->direction, dirs, &dir_count);
    while (qhead < qtail) {
        uint32 cur = queue[qhead++];
        uint32 d;
        if (nodes[cur].dist >= max_hops) {
            continue;
        }
        if (target_idx >= 0 && nodes[cur].dist >= nodes[target_idx].dist) {
            continue;
        }
        for (d = 0; d < dir_count; d++) {
            uint32 adj_count = 0;
            uint32 hit;
            if (graph_neighbors(session, req, nodes[cur].vid, dirs[d], adj, GRAPH_EXPAND_HIT_CAP, &adj_count) !=
                OG_SUCCESS) {
                free(table);
                free(nodes);
                free(parents);
                free(queue);
                free(adj);
                return OG_ERROR;
            }
            for (hit = 0; hit < adj_count; hit++) {
                int32 next = sp_find(table, nodes, adj[hit].neighbor_vid);
                uint8 next_dist = (uint8)(nodes[cur].dist + 1);
                if (next < 0) {
                    if (sp_insert(table, nodes, &node_count, adj[hit].neighbor_vid, next_dist, &next) != OG_SUCCESS) {
                        free(table);
                        free(nodes);
                        free(parents);
                        free(queue);
                        free(adj);
                        return OG_ERROR;
                    }
                    queue[qtail++] = (uint32)next;
                } else if (nodes[next].dist < next_dist) {
                    continue;
                }
                if (sp_add_parent(&nodes[next], parents, &parent_count, cur, adj[hit].eid) != OG_SUCCESS) {
                    free(table);
                    free(nodes);
                    free(parents);
                    free(queue);
                    free(adj);
                    return OG_ERROR;
                }
                if (adj[hit].neighbor_vid == req->target && next_dist >= req->min_hops) {
                    target_idx = next;
                }
            }
        }
    }
    if (target_idx >= 0) {
        if (sp_emit_paths(nodes, parents, target_idx, all_paths, vids, edges, 0, hits, cap, count) != OG_SUCCESS) {
            free(table);
            free(nodes);
            free(parents);
            free(queue);
            free(adj);
            return OG_ERROR;
        }
    }
    free(table);
    free(nodes);
    free(parents);
    free(queue);
    free(adj);
    return OG_SUCCESS;
}
