#include "cypher_parse.h"
#include "knl_graph_dc.h"
#include "knl_graph_vertex.h"
#include "cm_error.h"

#include <stdio.h>
#include <string.h>

static status_t cypher_bind_label(knl_session_t *session, uint32 graph_id, cypher_node_t *node)
{
    uint32 i;
    uint32 type_count = 0;

    for (i = 0; i < node->label_count; i++) {
        graph_label_ref_t label;
        bool32 found = OG_FALSE;
        if (graph_dc_find_label(session, graph_id, node->labels[i], OG_FALSE, &found, &label) != OG_SUCCESS) {
            return OG_ERROR;
        }
        if (!found) {
            OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "label", node->labels[i]);
            return OG_ERROR;
        }
        node->label_id[i] = label.label_id;
        node->label_ordinal[i] = label.common_ordinal;
        if (label.role == GRAPH_LABEL_ROLE_TYPE) {
            graph_vertex_type_ref_t type_ref;
            bool32 type_found = OG_FALSE;
            if (graph_dc_find_vertex_type(session, graph_id, node->labels[i], OG_FALSE, &type_found, &type_ref) !=
                    OG_SUCCESS ||
                !type_found) {
                OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "vertex type", node->labels[i]);
                return OG_ERROR;
            }
            node->vertex_type_id = type_ref.vertex_type_id;
            node->namespace_id = type_ref.namespace_id;
            node->property_table_id = type_ref.property_table_id;
            type_count++;
        } else if (node->vertex_type_id == 0) {
            graph_vertex_type_ref_t type_ref;
            bool32 type_found = OG_FALSE;
            if (graph_dc_find_vertex_type_id(session, graph_id, label.vertex_type_id, &type_found, &type_ref) !=
                    OG_SUCCESS ||
                !type_found) {
                OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "vertex type", node->labels[i]);
                return OG_ERROR;
            }
            node->vertex_type_id = type_ref.vertex_type_id;
            node->namespace_id = type_ref.namespace_id;
            node->property_table_id = type_ref.property_table_id;
        }
    }
    if (type_count > 1) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "vertex type label");
        return OG_ERROR;
    }
    return OG_SUCCESS;
}

status_t cypher_bind_query(knl_handle_t handle, const char *graph_name, const char *schema, cypher_query_t *query)
{
    knl_session_t *session = (knl_session_t *)handle;
    graph_ref_t graph;
    bool32 found = OG_FALSE;
    uint32 p;
    uint32 i;

    if (graph_name == NULL || graph_name[0] == '\0') {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "USE GRAPH");
        return OG_ERROR;
    }
    snprintf(query->graph_name, sizeof(query->graph_name), "%s", graph_name);
    if (schema != NULL) {
        snprintf(query->schema, sizeof(query->schema), "%s", schema);
    }
    OG_RETURN_IFERR(graph_dc_open(session));
    if (graph_dc_find_graph(session, graph_name, OG_FALSE, &found, &graph) != OG_SUCCESS || !found) {
        graph_dc_close(session);
        OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "graph", graph_name);
        return OG_ERROR;
    }
    query->graph_id = graph.graph_id;
    query->virtual_partitions = graph.virtual_partitions;
    for (p = 0; p < query->pattern_count; p++) {
        cypher_pattern_t *pattern = &query->patterns[p];
        for (i = 0; i < pattern->node_count; i++) {
            if (cypher_bind_label(session, graph.graph_id, &pattern->nodes[i]) != OG_SUCCESS) {
                graph_dc_close(session);
                return OG_ERROR;
            }
        }
        for (i = 0; i < pattern->rel_count; i++) {
            graph_edge_type_ref_t edges[GRAPH_EDGE_TYPE_CAP];
            uint32 count = 0;
            if (graph_dc_find_edge_types(session, graph.graph_id, pattern->rels[i].type, OG_FALSE, edges,
                    GRAPH_EDGE_TYPE_CAP, &count) != OG_SUCCESS) {
                graph_dc_close(session);
                return OG_ERROR;
            }
            if (count != 1) {
                graph_dc_close(session);
                OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "edge type", pattern->rels[i].type);
                return OG_ERROR;
            }
            pattern->rels[i].edge_type_id = edges[0].edge_type_id;
            pattern->rels[i].src_type_id = edges[0].src_vertex_type_id;
            pattern->rels[i].dst_type_id = edges[0].dst_vertex_type_id;
            pattern->rels[i].schema_layout_id = (uint16)edges[0].schema_layout_id;
            pattern->rels[i].property_table_id = edges[0].property_table_id;
        }
    }
    graph_dc_close(session);
    for (i = 0; i < query->expr_count; i++) {
        if (query->exprs[i].kind == CYPHER_EXPR_PARAM) {
            char value[GRAPH_NAME_LEN];
            if (graph_bind_get(session->id, query->exprs[i].text, value, sizeof(value)) != OG_SUCCESS) {
                return OG_ERROR;
            }
        }
    }
    return OG_SUCCESS;
}
