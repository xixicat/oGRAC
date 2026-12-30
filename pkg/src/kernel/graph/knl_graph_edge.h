#ifndef __KNL_GRAPH_EDGE_H__
#define __KNL_GRAPH_EDGE_H__

#include "knl_graph_ddl.h"
#include "knl_graph_packed.h"
#include "knl_graph_adj.h"

#ifdef __cplusplus
extern "C" {
#endif

status_t knl_graph_edge_exec(knl_handle_t session, graph_ddl_def_t *def);
status_t graph_query_neighbors(knl_handle_t session, const char *graph_name, const char *schema, graph_vid_t vid,
    uint8 direction, uint32 edge_type, uint16 schema_layout_id, uint64 query_scn, void *hits, uint32 cap,
    uint32 *count);
status_t graph_query_neighbors_ex(knl_handle_t session, const char *graph_name, const char *schema, graph_vid_t vid,
    uint8 direction, uint32 edge_type, uint16 schema_layout_id, uint64 query_scn, const graph_adj_filter_t *filter,
    void *hits, uint32 cap, uint32 *count);
status_t graph_query_edge_prop(knl_handle_t session, const char *graph_name, const char *schema, uint32 graph_id,
    uint32 edge_type, uint32 virtual_partitions, uint64 eid, const char *prop_name, uint64 query_scn, char *out,
    uint32 cap, bool32 *is_null);
status_t graph_query_edge_ends(knl_handle_t session, const char *graph_name, uint32 virtual_partitions, uint64 eid,
    uint64 query_scn, graph_vid_t *src_vid, graph_vid_t *dst_vid, bool32 *found);
status_t graph_update_edge_prop(knl_handle_t session, graph_ddl_def_t *def);
status_t graph_delete_edge(knl_handle_t session, graph_ddl_def_t *def);
status_t graph_adj_foreign_pending(knl_handle_t session, const char *graph_name, graph_vid_t vid, int *pending,
    uint64 *xid);
uint32 graph_edge_slot_read_count(void);
void graph_edge_slot_read_reset(void);

#ifdef __cplusplus
}
#endif

#endif
