#include "cypher_exec.h"
#include "knl_graph_expand.h"
#include "knl_graph_vertex.h"
#include "knl_graph_dc.h"
#include "knl_graph_ddl.h"
#include "cm_error.h"
#include "dml_parser.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#define CYPHER_BIND_CAP 16
#define CYPHER_WORK_CAP 100000

typedef struct st_cypher_val {
    char text[CYPHER_TEXT];
    uint8 is_null;
} cypher_val_t;

typedef struct st_cypher_slot {
    char name[CYPHER_NAME];
    uint8 kind;
    graph_vid_t vid;
    graph_eid_t eid;
    uint32 type_id;
    uint32 property_table_id;
    uint8 hops;
    graph_eid_t edges[6];
    uint32 edge_type_id;
} cypher_slot_t;

typedef struct st_cypher_row {
    cypher_slot_t slots[CYPHER_BIND_CAP];
    uint32 slot_count;
    graph_vid_t cursor_vid;
    uint32 cursor_type;
    uint32 cursor_table;
    uint8 cursor_set;
} cypher_row_t;

static cypher_slot_t *cypher_find_slot(cypher_row_t *row, const char *name)
{
    uint32 i;
    if (name == NULL || name[0] == '\0') {
        return NULL;
    }
    for (i = 0; i < row->slot_count; i++) {
        if (strcasecmp(row->slots[i].name, name) == 0) {
            return &row->slots[i];
        }
    }
    return NULL;
}

static status_t cypher_put_slot(cypher_row_t *row, const cypher_slot_t *slot)
{
    cypher_slot_t *old = cypher_find_slot(row, slot->name);
    if (old != NULL) {
        if (old->kind == slot->kind && old->vid == slot->vid && old->eid == slot->eid) {
            return OG_SUCCESS;
        }
        return OG_ERROR;
    }
    if (slot->name[0] == '\0') {
        return OG_SUCCESS;
    }
    if (row->slot_count >= CYPHER_BIND_CAP) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "binding limit");
        return OG_ERROR;
    }
    row->slots[row->slot_count++] = *slot;
    return OG_SUCCESS;
}

static status_t cypher_type_of(knl_session_t *session, cypher_query_t *query, uint32 type_id,
    graph_vertex_type_ref_t *ref)
{
    bool32 found = OG_FALSE;
    OG_RETURN_IFERR(graph_dc_open(session));
    if (graph_dc_find_vertex_type_id(session, query->graph_id, type_id, &found, ref) != OG_SUCCESS || !found) {
        graph_dc_close(session);
        OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "vertex type", query->graph_name);
        return OG_ERROR;
    }
    graph_dc_close(session);
    return OG_SUCCESS;
}

static int cypher_labels_ok(const graph_vertex_view_t *view, const cypher_node_t *node)
{
    uint32 i;
    for (i = 0; i < node->label_count; i++) {
        if (node->label_ordinal[i] >= 31 || (view->label_set_id & (1u << node->label_ordinal[i])) == 0) {
            return 0;
        }
    }
    return 1;
}

static status_t cypher_read_prop(knl_session_t *session, cypher_query_t *query, cypher_row_t *row, const char *var,
    const char *prop, cypher_val_t *out)
{
    cypher_slot_t *slot = cypher_find_slot(row, var);
    graph_vertex_view_t view;
    rowid_t rowid;
    bool32 is_null = OG_TRUE;

    out->is_null = 1;
    out->text[0] = '\0';
    if (slot == NULL) {
        OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "unknown variable");
        return OG_ERROR;
    }
    if (slot->kind == 2) {
        OG_RETURN_IFERR(graph_query_edge_prop(session, query->graph_name, query->schema, query->graph_id,
            slot->edge_type_id, query->virtual_partitions, slot->eid, prop, query->query_scn, out->text,
            sizeof(out->text), &is_null));
        out->is_null = is_null ? 1 : 0;
        return OG_SUCCESS;
    }
    OG_RETURN_IFERR(graph_get_vertex(session, query->graph_name, slot->vid, query->query_scn, NULL, &view));
    if (!view.visible || !view.has_prop) {
        return OG_SUCCESS;
    }
    memset(&rowid, 0, sizeof(rowid));
    rowid.file = view.prop_file;
    rowid.page = view.prop_page;
    rowid.slot = view.prop_slot;
    OG_RETURN_IFERR(graph_query_vertex_prop(session, query->schema, slot->property_table_id, rowid, prop,
        query->query_scn, out->text, sizeof(out->text), &is_null));
    out->is_null = is_null ? 1 : 0;
    return OG_SUCCESS;
}

static int cypher_number(const char *text, double *out)
{
    char *end = NULL;
    if (text == NULL || text[0] == '\0') {
        return 0;
    }
    *out = strtod(text, &end);
    return end != text && end != NULL && *end == '\0';
}

static status_t cypher_eval(knl_session_t *session, cypher_query_t *query, cypher_row_t *row, int32 expr,
    cypher_val_t *out);

static status_t cypher_eval_all(knl_session_t *session, cypher_query_t *query, cypher_row_t *row, cypher_expr_t *expr,
    cypher_val_t *out)
{
    cypher_slot_t *path = cypher_find_slot(row, expr->var);
    uint8 i;

    out->is_null = 0;
    snprintf(out->text, sizeof(out->text), "1");
    if (path == NULL || path->kind != 3) {
        OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "path expected");
        return OG_ERROR;
    }
    for (i = 0; i < path->hops; i++) {
        cypher_row_t copy = *row;
        cypher_slot_t edge;
        cypher_val_t pred;
        memset(&edge, 0, sizeof(edge));
        snprintf(edge.name, sizeof(edge.name), "%s", expr->prop);
        edge.kind = 2;
        edge.eid = path->edges[i];
        edge.edge_type_id = path->edge_type_id;
        if (cypher_put_slot(&copy, &edge) != OG_SUCCESS) {
            copy.slots[0] = edge;
        }
        OG_RETURN_IFERR(cypher_eval(session, query, &copy, expr->arg, &pred));
        if (pred.is_null || strcmp(pred.text, "1") != 0) {
            snprintf(out->text, sizeof(out->text), "0");
            return OG_SUCCESS;
        }
    }
    return OG_SUCCESS;
}

static status_t cypher_eval(knl_session_t *session, cypher_query_t *query, cypher_row_t *row, int32 expr,
    cypher_val_t *out)
{
    cypher_expr_t *node;
    cypher_val_t left;
    cypher_val_t right;

    out->is_null = 1;
    out->text[0] = '\0';
    if (expr < 0) {
        return OG_SUCCESS;
    }
    node = &query->exprs[expr];
    if (node->kind == CYPHER_EXPR_LITERAL) {
        if (node->is_null_check) {
            return OG_SUCCESS;
        }
        out->is_null = 0;
        snprintf(out->text, sizeof(out->text), "%s", node->text);
        return OG_SUCCESS;
    }
    if (node->kind == CYPHER_EXPR_PARAM) {
        if (graph_bind_get(session->id, node->text, out->text, sizeof(out->text)) != OG_SUCCESS) {
            return OG_ERROR;
        }
        out->is_null = 0;
        return OG_SUCCESS;
    }
    if (node->kind == CYPHER_EXPR_PROP) {
        return cypher_read_prop(session, query, row, node->var, node->prop, out);
    }
    if (node->kind == CYPHER_EXPR_VAR) {
        cypher_slot_t *slot = cypher_find_slot(row, node->var);
        uint32 i;
        if (slot != NULL) {
            out->is_null = 0;
            if (slot->kind == 1) {
                snprintf(out->text, sizeof(out->text), "%llu", (unsigned long long)slot->vid);
            } else {
                snprintf(out->text, sizeof(out->text), "%llu", (unsigned long long)slot->eid);
            }
            return OG_SUCCESS;
        }
        for (i = 0; i < query->ret_count; i++) {
            if (strcasecmp(query->rets[i].alias, node->var) == 0) {
                return cypher_eval(session, query, row, query->rets[i].expr, out);
            }
        }
        OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "unknown variable");
        return OG_ERROR;
    }
    if (node->kind == CYPHER_EXPR_ID) {
        cypher_slot_t *slot = cypher_find_slot(row, node->var);
        if (slot == NULL) {
            OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "unknown variable");
            return OG_ERROR;
        }
        out->is_null = 0;
        snprintf(out->text, sizeof(out->text), "%llu",
            (unsigned long long)(slot->kind == 1 ? slot->vid : slot->eid));
        return OG_SUCCESS;
    }
    if (node->kind == CYPHER_EXPR_LENGTH) {
        cypher_slot_t *slot = cypher_find_slot(row, node->var);
        if (slot == NULL || slot->kind != 3) {
            OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "path expected");
            return OG_ERROR;
        }
        out->is_null = 0;
        snprintf(out->text, sizeof(out->text), "%u", (uint32)slot->hops);
        return OG_SUCCESS;
    }
    if (node->kind == CYPHER_EXPR_COALESCE) {
        OG_RETURN_IFERR(cypher_eval(session, query, row, node->arg, &left));
        if (!left.is_null) {
            *out = left;
            return OG_SUCCESS;
        }
        return cypher_eval(session, query, row, node->right, out);
    }
    if (node->kind == CYPHER_EXPR_TOINTEGER) {
        double number = 0;
        OG_RETURN_IFERR(cypher_eval(session, query, row, node->arg, &left));
        if (left.is_null) {
            return OG_SUCCESS;
        }
        if (!cypher_number(left.text, &number)) {
            OG_THROW_ERROR(ERR_INVALID_PARAMETER, "toInteger");
            return OG_ERROR;
        }
        out->is_null = 0;
        snprintf(out->text, sizeof(out->text), "%lld", (long long)number);
        return OG_SUCCESS;
    }
    if (node->kind == CYPHER_EXPR_ISNULL) {
        OG_RETURN_IFERR(cypher_eval(session, query, row, node->arg, &left));
        out->is_null = 0;
        snprintf(out->text, sizeof(out->text), "%s",
            (left.is_null != node->not_null) ? "1" : "0");
        return OG_SUCCESS;
    }
    if (node->kind == CYPHER_EXPR_NOT) {
        OG_RETURN_IFERR(cypher_eval(session, query, row, node->arg, &left));
        if (left.is_null) {
            return OG_SUCCESS;
        }
        out->is_null = 0;
        snprintf(out->text, sizeof(out->text), "%s", strcmp(left.text, "1") == 0 ? "0" : "1");
        return OG_SUCCESS;
    }
    if (node->kind == CYPHER_EXPR_AND || node->kind == CYPHER_EXPR_OR) {
        OG_RETURN_IFERR(cypher_eval(session, query, row, node->left, &left));
        OG_RETURN_IFERR(cypher_eval(session, query, row, node->right, &right));
        if (node->kind == CYPHER_EXPR_AND) {
            if ((!left.is_null && strcmp(left.text, "0") == 0) || (!right.is_null && strcmp(right.text, "0") == 0)) {
                out->is_null = 0;
                snprintf(out->text, sizeof(out->text), "0");
                return OG_SUCCESS;
            }
            if (left.is_null || right.is_null) {
                return OG_SUCCESS;
            }
            out->is_null = 0;
            snprintf(out->text, sizeof(out->text), "1");
            return OG_SUCCESS;
        }
        if ((!left.is_null && strcmp(left.text, "1") == 0) || (!right.is_null && strcmp(right.text, "1") == 0)) {
            out->is_null = 0;
            snprintf(out->text, sizeof(out->text), "1");
            return OG_SUCCESS;
        }
        if (left.is_null || right.is_null) {
            return OG_SUCCESS;
        }
        out->is_null = 0;
        snprintf(out->text, sizeof(out->text), "0");
        return OG_SUCCESS;
    }
    if (node->kind == CYPHER_EXPR_CMP) {
        double ln = 0;
        double rn = 0;
        int cmp;
        OG_RETURN_IFERR(cypher_eval(session, query, row, node->left, &left));
        OG_RETURN_IFERR(cypher_eval(session, query, row, node->right, &right));
        if (left.is_null || right.is_null) {
            return OG_SUCCESS;
        }
        if (cypher_number(left.text, &ln) && cypher_number(right.text, &rn)) {
            cmp = ln < rn ? -1 : (ln > rn ? 1 : 0);
        } else {
            cmp = strcmp(left.text, right.text);
        }
        out->is_null = 0;
        if ((node->cmp == CYPHER_CMP_EQ && cmp == 0) || (node->cmp == CYPHER_CMP_NE && cmp != 0) ||
            (node->cmp == CYPHER_CMP_LT && cmp < 0) || (node->cmp == CYPHER_CMP_LE && cmp <= 0) ||
            (node->cmp == CYPHER_CMP_GT && cmp > 0) || (node->cmp == CYPHER_CMP_GE && cmp >= 0)) {
            snprintf(out->text, sizeof(out->text), "1");
        } else {
            snprintf(out->text, sizeof(out->text), "0");
        }
        return OG_SUCCESS;
    }
    if (node->kind == CYPHER_EXPR_ALL) {
        return cypher_eval_all(session, query, row, node, out);
    }
    OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "expression");
    return OG_ERROR;
}

static int cypher_true(const cypher_val_t *val)
{
    return !val->is_null && strcmp(val->text, "1") == 0;
}

static status_t cypher_node_ok(knl_session_t *session, cypher_query_t *query, const cypher_node_t *node,
    graph_vid_t vid, uint32 type_id, bool32 *ok)
{
    graph_vertex_view_t view;
    uint32 i;

    *ok = OG_FALSE;
    OG_RETURN_IFERR(graph_get_vertex(session, query->graph_name, vid, query->query_scn, NULL, &view));
    if (!view.visible || !cypher_labels_ok(&view, node)) {
        return OG_SUCCESS;
    }
    for (i = 0; i < node->prop_count; i++) {
        cypher_row_t row;
        cypher_slot_t slot;
        cypher_val_t got;
        char expect[CYPHER_TEXT];
        memset(&row, 0, sizeof(row));
        memset(&slot, 0, sizeof(slot));
        snprintf(slot.name, sizeof(slot.name), "%s", node->var[0] ? node->var : "_n");
        slot.kind = 1;
        slot.vid = vid;
        slot.property_table_id = node->property_table_id;
        if (slot.property_table_id == 0 && type_id != 0) {
            graph_vertex_type_ref_t ref;
            OG_RETURN_IFERR(cypher_type_of(session, query, type_id, &ref));
            slot.property_table_id = ref.property_table_id;
        }
        row.slots[0] = slot;
        row.slot_count = 1;
        OG_RETURN_IFERR(cypher_read_prop(session, query, &row, slot.name, node->prop_name[i], &got));
        if (node->prop_is_param[i]) {
            if (graph_bind_get(session->id, node->prop_value[i], expect, sizeof(expect)) != OG_SUCCESS) {
                return OG_ERROR;
            }
        } else {
            snprintf(expect, sizeof(expect), "%s", node->prop_value[i]);
        }
        if (got.is_null || strcmp(got.text, expect) != 0) {
            double a = 0;
            double b = 0;
            if (got.is_null || !cypher_number(got.text, &a) || !cypher_number(expect, &b) || a != b) {
                return OG_SUCCESS;
            }
        }
    }
    *ok = OG_TRUE;
    return OG_SUCCESS;
}

static status_t cypher_seed_node(knl_session_t *session, cypher_query_t *query, const cypher_node_t *node,
    cypher_row_t *rows, uint32 cap, uint32 *count)
{
    uint32 i;
    const char *id_value = NULL;
    uint8 id_param = 0;

    *count = 0;
    for (i = 0; i < node->prop_count; i++) {
        if (strcasecmp(node->prop_name[i], "id") == 0 || strcasecmp(node->prop_name[i], "external_id") == 0) {
            id_value = node->prop_value[i];
            id_param = node->prop_is_param[i];
            break;
        }
    }
    if (id_value != NULL && node->namespace_id != 0) {
        char key[CYPHER_TEXT];
        graph_vid_t vid = 0;
        bool32 found = OG_FALSE;
        bool32 ok = OG_FALSE;
        if (id_param) {
            OG_RETURN_IFERR(graph_bind_get(session->id, id_value, key, sizeof(key)));
        } else {
            snprintf(key, sizeof(key), "%s", id_value);
        }
        OG_RETURN_IFERR(graph_idmap_lookup(session, query->graph_name, node->namespace_id, key, query->schema, &vid,
            &found, query->query_scn));
        if (!found) {
            return OG_SUCCESS;
        }
        OG_RETURN_IFERR(cypher_node_ok(session, query, node, vid, node->vertex_type_id, &ok));
        if (!ok) {
            return OG_SUCCESS;
        }
        rows[0].slot_count = 0;
        rows[0].cursor_vid = vid;
        rows[0].cursor_type = node->vertex_type_id;
        rows[0].cursor_table = node->property_table_id;
        rows[0].cursor_set = 1;
        if (node->var[0] != '\0') {
            cypher_slot_t slot;
            memset(&slot, 0, sizeof(slot));
            snprintf(slot.name, sizeof(slot.name), "%s", node->var);
            slot.kind = 1;
            slot.vid = vid;
            slot.type_id = node->vertex_type_id;
            slot.property_table_id = node->property_table_id;
            rows[0].slots[0] = slot;
            rows[0].slot_count = 1;
        }
        *count = 1;
        return OG_SUCCESS;
    }
    if (node->label_count == 0) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "label or id expected");
        return OG_ERROR;
    }
    {
        graph_vid_t *vids = (graph_vid_t *)malloc(sizeof(graph_vid_t) * 200000);
        uint32 n = 0;
        if (vids == NULL) {
            OG_THROW_ERROR(ERR_ALLOC_MEMORY, (uint64)sizeof(graph_vid_t) * 200000, "label scan");
            return OG_ERROR;
        }
        if (graph_query_label_scan(session, query->schema, query->graph_id, node->label_id[0], query->query_scn, vids,
                200000, &n) != OG_SUCCESS) {
            free(vids);
            return OG_ERROR;
        }
        for (i = 0; i < n; i++) {
            bool32 ok = OG_FALSE;
            if (cypher_node_ok(session, query, node, vids[i], node->vertex_type_id, &ok) != OG_SUCCESS) {
                free(vids);
                return OG_ERROR;
            }
            if (!ok) {
                continue;
            }
            if (*count >= cap) {
                free(vids);
                OG_THROW_ERROR(ERR_INVALID_PARAMETER, "match capacity");
                return OG_ERROR;
            }
            rows[*count].slot_count = 0;
            rows[*count].cursor_vid = vids[i];
            rows[*count].cursor_type = node->vertex_type_id;
            rows[*count].cursor_table = node->property_table_id;
            rows[*count].cursor_set = 1;
            if (node->var[0] != '\0') {
                cypher_slot_t slot;
                memset(&slot, 0, sizeof(slot));
                snprintf(slot.name, sizeof(slot.name), "%s", node->var);
                slot.kind = 1;
                slot.vid = vids[i];
                slot.type_id = node->vertex_type_id;
                slot.property_table_id = node->property_table_id;
                rows[*count].slots[0] = slot;
                rows[*count].slot_count = 1;
            }
            (*count)++;
        }
        free(vids);
    }
    return OG_SUCCESS;
}

static uint32 cypher_endpoint_type(const cypher_rel_t *rel, uint8 dir, int start)
{
    if (dir == 1) {
        return start ? rel->src_type_id : rel->dst_type_id;
    }
    if (dir == 2) {
        return start ? rel->dst_type_id : rel->src_type_id;
    }
    return start ? rel->src_type_id : rel->dst_type_id;
}

static status_t cypher_expand_row(knl_session_t *session, cypher_query_t *query, const cypher_pattern_t *pattern,
    const cypher_row_t *base, uint32 rel_index, cypher_row_t *out, uint32 cap, uint32 *count)
{
    const cypher_rel_t *rel = &pattern->rels[rel_index];
    const cypher_node_t *next = &pattern->nodes[rel_index + 1];
    cypher_slot_t *start = NULL;
    graph_expand_req_t req;
    graph_expand_hit_t *hits = NULL;
    uint32 hit_count = 0;
    uint32 i;
    cypher_row_t local = *base;

    *count = 0;
    if (pattern->nodes[rel_index].var[0] != '\0') {
        start = cypher_find_slot(&local, pattern->nodes[rel_index].var);
    }
    cypher_slot_t anon;
    if (start == NULL && base->cursor_set) {
        memset(&anon, 0, sizeof(anon));
        anon.kind = 1;
        anon.vid = base->cursor_vid;
        anon.type_id = base->cursor_type;
        anon.property_table_id = base->cursor_table;
        start = &anon;
    }
    if (start == NULL && local.slot_count > 0) {
        start = &local.slots[local.slot_count - 1];
    }
    if (start == NULL) {
        OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "expand start");
        return OG_ERROR;
    }
    hits = (graph_expand_hit_t *)malloc(sizeof(graph_expand_hit_t) * 20000);
    if (hits == NULL) {
        OG_THROW_ERROR(ERR_ALLOC_MEMORY, (uint64)sizeof(graph_expand_hit_t) * 20000, "expand");
        return OG_ERROR;
    }
    memset(&req, 0, sizeof(req));
    req.graph_name = query->graph_name;
    req.schema = query->schema;
    req.start = start->vid;
    req.direction = rel->dir;
    req.edge_type = rel->edge_type_id;
    req.schema_layout_id = rel->schema_layout_id;
    req.min_hops = rel->min_hops;
    req.max_hops = rel->max_hops;
    req.query_scn = query->query_scn;
    if (graph_expand(session, &req, hits, 20000, &hit_count) != OG_SUCCESS) {
        free(hits);
        return OG_ERROR;
    }
    for (i = 0; i < hit_count; i++) {
        bool32 ok = OG_FALSE;
        uint32 type_id = cypher_endpoint_type(rel, rel->dir, 0);
        cypher_row_t row = *base;
        graph_vertex_type_ref_t type_ref;
        if (next->vertex_type_id != 0) {
            type_id = next->vertex_type_id;
        }
        row.cursor_vid = hits[i].vid;
        row.cursor_type = type_id;
        row.cursor_set = 1;
        if (cypher_node_ok(session, query, next, hits[i].vid, type_id, &ok) != OG_SUCCESS) {
            free(hits);
            return OG_ERROR;
        }
        if (!ok) {
            continue;
        }
        if (next->var[0] != '\0') {
            cypher_slot_t slot;
            memset(&slot, 0, sizeof(slot));
            snprintf(slot.name, sizeof(slot.name), "%s", next->var);
            slot.kind = 1;
            slot.vid = hits[i].vid;
            slot.type_id = type_id;
            if (cypher_type_of(session, query, type_id, &type_ref) != OG_SUCCESS) {
                free(hits);
                return OG_ERROR;
            }
            slot.property_table_id = next->property_table_id ? next->property_table_id : type_ref.property_table_id;
            row.cursor_table = slot.property_table_id;
            if (cypher_put_slot(&row, &slot) != OG_SUCCESS) {
                continue;
            }
        }
        if (rel->var[0] != '\0' && rel->max_hops == 1) {
            cypher_slot_t edge;
            memset(&edge, 0, sizeof(edge));
            snprintf(edge.name, sizeof(edge.name), "%s", rel->var);
            edge.kind = 2;
            edge.eid = hits[i].eid;
            edge.edge_type_id = rel->edge_type_id;
            if (cypher_put_slot(&row, &edge) != OG_SUCCESS) {
                continue;
            }
        }
        if (pattern->path_var[0] != '\0') {
            cypher_slot_t path;
            memset(&path, 0, sizeof(path));
            snprintf(path.name, sizeof(path.name), "%s", pattern->path_var);
            path.kind = 3;
            path.hops = hits[i].hops;
            path.edge_type_id = rel->edge_type_id;
            memcpy(path.edges, hits[i].edges, sizeof(path.edges));
            if (cypher_put_slot(&row, &path) != OG_SUCCESS) {
                continue;
            }
        }
        if (*count >= cap) {
            free(hits);
            OG_THROW_ERROR(ERR_INVALID_PARAMETER, "match capacity");
            return OG_ERROR;
        }
        out[(*count)++] = row;
    }
    free(hits);
    return OG_SUCCESS;
}

static status_t cypher_match_pattern(knl_session_t *session, cypher_query_t *query, const cypher_pattern_t *pattern,
    cypher_row_t *in_rows, uint32 in_count, cypher_row_t *out_rows, uint32 cap, uint32 *out_count)
{
    uint32 i;
    uint32 produced = 0;

    *out_count = 0;
    if (in_count == 0) {
        cypher_row_t *seed = (cypher_row_t *)malloc(sizeof(cypher_row_t) * cap);
        uint32 seed_count = 0;
        if (seed == NULL) {
            return OG_ERROR;
        }
        if (cypher_seed_node(session, query, &pattern->nodes[0], seed, cap, &seed_count) != OG_SUCCESS) {
            free(seed);
            return OG_ERROR;
        }
        if (pattern->rel_count == 0) {
            memcpy(out_rows, seed, sizeof(cypher_row_t) * seed_count);
            *out_count = seed_count;
            free(seed);
            return OG_SUCCESS;
        }
        in_rows = seed;
        in_count = seed_count;
        for (i = 0; i < in_count; i++) {
            uint32 got = 0;
            if (cypher_expand_row(session, query, pattern, &in_rows[i], 0, out_rows + produced, cap - produced,
                    &got) != OG_SUCCESS) {
                free(seed);
                return OG_ERROR;
            }
            produced += got;
        }
        free(seed);
    } else {
        for (i = 0; i < in_count; i++) {
            cypher_slot_t *bound = pattern->nodes[0].var[0] ? cypher_find_slot(&in_rows[i], pattern->nodes[0].var) : NULL;
            if (bound == NULL && in_rows[i].cursor_set && pattern->nodes[0].var[0] == '\0') {
                static cypher_slot_t anon;
                memset(&anon, 0, sizeof(anon));
                anon.kind = 1;
                anon.vid = in_rows[i].cursor_vid;
                anon.type_id = in_rows[i].cursor_type;
                bound = &anon;
            }
            if (bound != NULL) {
                bool32 ok = OG_FALSE;
                if (cypher_node_ok(session, query, &pattern->nodes[0], bound->vid, bound->type_id, &ok) != OG_SUCCESS) {
                    return OG_ERROR;
                }
                if (!ok) {
                    continue;
                }
                if (pattern->rel_count == 0) {
                    if (produced >= cap) {
                        return OG_ERROR;
                    }
                    out_rows[produced++] = in_rows[i];
                    continue;
                }
                {
                    uint32 got = 0;
                    if (cypher_expand_row(session, query, pattern, &in_rows[i], 0, out_rows + produced, cap - produced,
                            &got) != OG_SUCCESS) {
                        return OG_ERROR;
                    }
                    produced += got;
                }
            } else {
                OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "unbound pattern start");
                return OG_ERROR;
            }
        }
    }
    if (pattern->rel_count > 1) {
        uint32 rel;
        cypher_row_t *cur = out_rows;
        uint32 cur_count = produced;
        cypher_row_t *next = (cypher_row_t *)malloc(sizeof(cypher_row_t) * cap);
        if (next == NULL) {
            return OG_ERROR;
        }
        for (rel = 1; rel < pattern->rel_count; rel++) {
            uint32 n = 0;
            uint32 r;
            for (r = 0; r < cur_count; r++) {
                uint32 got = 0;
                if (cypher_expand_row(session, query, pattern, &cur[r], rel, next + n, cap - n, &got) != OG_SUCCESS) {
                    free(next);
                    return OG_ERROR;
                }
                n += got;
            }
            memcpy(cur, next, sizeof(cypher_row_t) * n);
            cur_count = n;
        }
        produced = cur_count;
        free(next);
    }
    *out_count = produced;
    return OG_SUCCESS;
}

static int cypher_cmp_text(const char *a, uint8 an, const char *b, uint8 bn, uint8 desc)
{
    double ln = 0;
    double rn = 0;
    int cmp;
    if (an && bn) {
        return 0;
    }
    if (an) {
        return desc ? -1 : 1;
    }
    if (bn) {
        return desc ? 1 : -1;
    }
    if (cypher_number(a, &ln) && cypher_number(b, &rn)) {
        cmp = ln < rn ? -1 : (ln > rn ? 1 : 0);
    } else {
        cmp = strcmp(a, b);
    }
    return desc ? -cmp : cmp;
}

status_t cypher_execute_query(knl_handle_t handle, cypher_query_t *query)
{
    knl_session_t *session = (knl_session_t *)handle;
    cypher_row_t *rows = NULL;
    cypher_row_t *next = NULL;
    uint32 count = 0;
    uint32 p;
    uint32 i;
    uint32 kept = 0;

    if (query->as_of_set) {
        knl_set_session_scn(session, query->as_of_scn);
    } else {
        knl_set_session_scn(session, OG_INVALID_ID64);
    }
    query->query_scn = session->query_scn;
    rows = (cypher_row_t *)calloc(CYPHER_WORK_CAP, sizeof(cypher_row_t));
    next = (cypher_row_t *)calloc(CYPHER_WORK_CAP, sizeof(cypher_row_t));
    if (rows == NULL || next == NULL) {
        free(rows);
        free(next);
        OG_THROW_ERROR(ERR_ALLOC_MEMORY, (uint64)sizeof(cypher_row_t) * CYPHER_WORK_CAP, "cypher rows");
        return OG_ERROR;
    }
    for (p = 0; p < query->pattern_count; p++) {
        uint32 got = 0;
        if (cypher_match_pattern(session, query, &query->patterns[p], rows, count, next, CYPHER_WORK_CAP, &got) !=
            OG_SUCCESS) {
            free(rows);
            free(next);
            return OG_ERROR;
        }
        memcpy(rows, next, sizeof(cypher_row_t) * got);
        count = got;
    }
    for (i = 0; i < count; i++) {
        cypher_val_t pred;
        if (query->where_expr >= 0) {
            if (cypher_eval(session, query, &rows[i], query->where_expr, &pred) != OG_SUCCESS) {
                free(rows);
                free(next);
                return OG_ERROR;
            }
            if (!cypher_true(&pred)) {
                continue;
            }
        }
        rows[kept++] = rows[i];
    }
    count = kept;
    query->cells = (char *)calloc((size_t)(count + 1) * (query->col_count + 1), CYPHER_TEXT);
    query->nulls = (uint8 *)calloc((size_t)(count + 1) * (query->col_count + 1), 1);
    if (query->cells == NULL || query->nulls == NULL) {
        free(rows);
        free(next);
        return OG_ERROR;
    }
    {
        uint32 has_aggr = 0;
        for (i = 0; i < query->ret_count; i++) {
            if (query->exprs[query->rets[i].expr].kind == CYPHER_EXPR_AGGR) {
                has_aggr = 1;
            }
        }
        if (has_aggr) {
            uint32 groups = 0;
            uint32 *avg_count = (uint32 *)calloc((size_t)count + 1, sizeof(uint32));
            if (avg_count == NULL) {
                free(rows);
                free(next);
                return OG_ERROR;
            }
            for (i = 0; i < count; i++) {
                char key[CYPHER_TEXT * 4];
                uint32 g;
                uint32 found = groups;
                key[0] = '\0';
                for (g = 0; g < query->ret_count; g++) {
                    cypher_val_t val;
                    if (query->exprs[query->rets[g].expr].kind == CYPHER_EXPR_AGGR) {
                        continue;
                    }
                    if (cypher_eval(session, query, &rows[i], query->rets[g].expr, &val) != OG_SUCCESS) {
                        free(rows);
                        free(next);
                        return OG_ERROR;
                    }
                    strncat(key, val.is_null ? "" : val.text, sizeof(key) - strlen(key) - 1);
                    strncat(key, "\x1f", sizeof(key) - strlen(key) - 1);
                }
                for (g = 0; g < groups; g++) {
                    if (strcmp(query->cells + ((size_t)g * query->col_count + query->col_count) * CYPHER_TEXT, key) ==
                        0) {
                        found = g;
                        break;
                    }
                }
                if (found == groups) {
                    for (g = 0; g < query->ret_count; g++) {
                        cypher_val_t val;
                        char *cell = query->cells + ((size_t)groups * query->col_count + g) * CYPHER_TEXT;
                    if (query->exprs[query->rets[g].expr].kind == CYPHER_EXPR_AGGR) {
                        cell[0] = '\0';
                        query->nulls[groups * query->col_count + g] = 1;
                        continue;
                    }
                        if (cypher_eval(session, query, &rows[i], query->rets[g].expr, &val) != OG_SUCCESS) {
                            free(rows);
                            free(next);
                            return OG_ERROR;
                        }
                        query->nulls[groups * query->col_count + g] = val.is_null;
                        snprintf(cell, CYPHER_TEXT, "%s", val.text);
                    }
                    snprintf(query->cells + ((size_t)groups * query->col_count + query->col_count) * CYPHER_TEXT,
                        CYPHER_TEXT, "%s", key);
                    groups++;
                }
                for (g = 0; g < query->ret_count; g++) {
                    cypher_expr_t *agg = &query->exprs[query->rets[g].expr];
                    cypher_val_t val;
                    char *cell;
                    double cur;
                    double add;
                    if (agg->kind != CYPHER_EXPR_AGGR) {
                        continue;
                    }
                    cell = query->cells + ((size_t)found * query->col_count + g) * CYPHER_TEXT;
                    if (agg->arg >= 0) {
                        if (cypher_eval(session, query, &rows[i], agg->arg, &val) != OG_SUCCESS) {
                            free(avg_count);
                            free(rows);
                            free(next);
                            return OG_ERROR;
                        }
                    } else {
                        val.is_null = 0;
                        snprintf(val.text, sizeof(val.text), "1");
                    }
                    if (val.is_null && agg->aggr != CYPHER_AGGR_COUNT) {
                        continue;
                    }
                    if (query->nulls[found * query->col_count + g] && agg->aggr != CYPHER_AGGR_COUNT) {
                        query->nulls[found * query->col_count + g] = 0;
                        snprintf(cell, CYPHER_TEXT, "%s", val.text);
                        if (agg->aggr == CYPHER_AGGR_AVG) {
                            avg_count[found] = 1;
                        }
                        continue;
                    }
                    cur = strtod(cell, NULL);
                    add = val.is_null ? 0 : strtod(val.text, NULL);
                    if (agg->aggr == CYPHER_AGGR_COUNT) {
                        query->nulls[found * query->col_count + g] = 0;
                        snprintf(cell, CYPHER_TEXT, "%lld", (long long)cur + 1);
                    } else if (agg->aggr == CYPHER_AGGR_SUM || agg->aggr == CYPHER_AGGR_AVG) {
                        snprintf(cell, CYPHER_TEXT, "%.17g", cur + add);
                        if (agg->aggr == CYPHER_AGGR_AVG) {
                            avg_count[found]++;
                        }
                    } else if (agg->aggr == CYPHER_AGGR_MIN) {
                        if (add < cur) {
                            snprintf(cell, CYPHER_TEXT, "%s", val.text);
                        }
                    } else if (add > cur) {
                        snprintf(cell, CYPHER_TEXT, "%s", val.text);
                    }
                }
            }
            if (count == 0 && groups == 0) {
                for (i = 0; i < query->ret_count; i++) {
                    char *cell = query->cells + i * CYPHER_TEXT;
                    if (query->exprs[query->rets[i].expr].kind == CYPHER_EXPR_AGGR &&
                        query->exprs[query->rets[i].expr].aggr == CYPHER_AGGR_COUNT) {
                        snprintf(cell, CYPHER_TEXT, "0");
                    } else {
                        query->nulls[i] = 1;
                    }
                }
                groups = 1;
            }
            for (i = 0; i < groups; i++) {
                uint32 g;
                for (g = 0; g < query->ret_count; g++) {
                    cypher_expr_t *agg = &query->exprs[query->rets[g].expr];
                    char *cell = query->cells + ((size_t)i * query->col_count + g) * CYPHER_TEXT;
                    if (agg->kind == CYPHER_EXPR_AGGR && agg->aggr == CYPHER_AGGR_AVG && avg_count[i] > 0) {
                        snprintf(cell, CYPHER_TEXT, "%.17g", strtod(cell, NULL) / (double)avg_count[i]);
                    }
                }
            }
            free(avg_count);
            query->row_count = groups;
        } else {
            uint32 out = 0;
            for (i = 0; i < count; i++) {
                uint32 c;
                uint32 dup = 0;
                for (c = 0; c < query->col_count; c++) {
                    cypher_val_t val;
                    if (cypher_eval(session, query, &rows[i], query->rets[c].expr, &val) != OG_SUCCESS) {
                        free(rows);
                        free(next);
                        return OG_ERROR;
                    }
                    query->nulls[out * query->col_count + c] = val.is_null;
                    snprintf(query->cells + ((size_t)out * query->col_count + c) * CYPHER_TEXT, CYPHER_TEXT, "%s",
                        val.text);
                }
                if (query->distinct) {
                    uint32 prev;
                    for (prev = 0; prev < out; prev++) {
                        uint32 same = 1;
                        for (c = 0; c < query->col_count; c++) {
                            if (query->nulls[prev * query->col_count + c] != query->nulls[out * query->col_count + c] ||
                                strcmp(query->cells + ((size_t)prev * query->col_count + c) * CYPHER_TEXT,
                                    query->cells + ((size_t)out * query->col_count + c) * CYPHER_TEXT) != 0) {
                                same = 0;
                                break;
                            }
                        }
                        if (same) {
                            dup = 1;
                            break;
                        }
                    }
                }
                if (!dup) {
                    out++;
                }
            }
            query->row_count = out;
        }
    }
    if (query->order_count > 0 && query->row_count > 1) {
        uint32 a;
        /* Order keys are evaluated from the matched rows, which are still in rows[0..count).
         * Projection kept the same order, so row index matches until DISTINCT drops rows.
         * Re-evaluate from projected cells when the order item names a return alias. */
        for (a = 0; a < query->row_count; a++) {
            uint32 b;
            for (b = a + 1; b < query->row_count; b++) {
                uint32 o;
                int cmp = 0;
                for (o = 0; o < query->order_count && cmp == 0; o++) {
                    cypher_val_t left;
                    cypher_val_t right;
                    uint32 c;
                    int32 expr = query->orders[o].expr;
                    int resolved = 0;
                    left.is_null = 1;
                    right.is_null = 1;
                    left.text[0] = '\0';
                    right.text[0] = '\0';
                    if (query->exprs[expr].kind == CYPHER_EXPR_VAR) {
                        for (c = 0; c < query->col_count; c++) {
                            if (strcasecmp(query->col_name[c], query->exprs[expr].var) == 0) {
                                left.is_null = query->nulls[a * query->col_count + c];
                                right.is_null = query->nulls[b * query->col_count + c];
                                snprintf(left.text, sizeof(left.text), "%s",
                                    query->cells + ((size_t)a * query->col_count + c) * CYPHER_TEXT);
                                snprintf(right.text, sizeof(right.text), "%s",
                                    query->cells + ((size_t)b * query->col_count + c) * CYPHER_TEXT);
                                resolved = 1;
                            }
                        }
                    }
                    if (!resolved && a < count && b < count) {
                        if (cypher_eval(session, query, &rows[a], expr, &left) != OG_SUCCESS ||
                            cypher_eval(session, query, &rows[b], expr, &right) != OG_SUCCESS) {
                            free(rows);
                            free(next);
                            return OG_ERROR;
                        }
                    }
                    cmp = cypher_cmp_text(left.text, left.is_null, right.text, right.is_null, query->orders[o].desc);
                }
                if (cmp > 0) {
                    cypher_row_t swap = rows[a];
                    rows[a] = rows[b];
                    rows[b] = swap;
                    for (o = 0; o < query->col_count; o++) {
                        char tmp[CYPHER_TEXT];
                        uint8 nt = query->nulls[a * query->col_count + o];
                        snprintf(tmp, sizeof(tmp), "%s", query->cells + ((size_t)a * query->col_count + o) * CYPHER_TEXT);
                        snprintf(query->cells + ((size_t)a * query->col_count + o) * CYPHER_TEXT, CYPHER_TEXT, "%s",
                            query->cells + ((size_t)b * query->col_count + o) * CYPHER_TEXT);
                        snprintf(query->cells + ((size_t)b * query->col_count + o) * CYPHER_TEXT, CYPHER_TEXT, "%s", tmp);
                        query->nulls[a * query->col_count + o] = query->nulls[b * query->col_count + o];
                        query->nulls[b * query->col_count + o] = nt;
                    }
                }
            }
        }
    }
    if (query->has_skip && query->skip < query->row_count) {
        uint32 remain = query->row_count - query->skip;
        memmove(query->cells, query->cells + (size_t)query->skip * query->col_count * CYPHER_TEXT,
            (size_t)remain * query->col_count * CYPHER_TEXT);
        memmove(query->nulls, query->nulls + (size_t)query->skip * query->col_count, remain * query->col_count);
        query->row_count = remain;
    } else if (query->has_skip) {
        query->row_count = 0;
    }
    if (query->has_limit && query->limit < query->row_count) {
        query->row_count = query->limit;
    }
    free(rows);
    free(next);
    return OG_SUCCESS;
}

status_t cypher_explain_text(const cypher_query_t *query, char *out, uint32 cap)
{
    const char *op = "GRAPH SCAN";
    uint32 p;
    for (p = 0; p < query->pattern_count; p++) {
        uint32 r;
        for (r = 0; r < query->patterns[p].rel_count; r++) {
            op = query->patterns[p].rels[r].max_hops > 1 ? "GRAPH PATH" : "GRAPH EXPAND";
        }
    }
    if (snprintf(out, cap, "GRAPH SCAN\n%s\nGRAPH EXCHANGE local\nGRAPH PREFETCH local", op) < 0) {
        return OG_ERROR;
    }
    return OG_SUCCESS;
}

status_t cypher_prepare_columns(sql_stmt_t *stmt, cypher_query_t *query)
{
    uint32 i;
    if (stmt->context->rs_columns == NULL) {
        OG_RETURN_IFERR(sql_create_list(stmt, &stmt->context->rs_columns));
    }
    for (i = 0; i < query->col_count; i++) {
        rs_column_t *col = NULL;
        OG_RETURN_IFERR(cm_galist_new(stmt->context->rs_columns, sizeof(rs_column_t), (void **)&col));
        memset(col, 0, sizeof(*col));
        col->type = RS_COL_COLUMN;
        col->datatype = OG_TYPE_VARCHAR;
        col->size = CYPHER_TEXT;
        col->name.str = query->col_name[i];
        col->name.len = (uint32)strlen(query->col_name[i]);
        OG_BIT_SET(col->rs_flag, RS_NULLABLE);
    }
    return OG_SUCCESS;
}

status_t cypher_send_rows(sql_stmt_t *stmt, cypher_query_t *query)
{
    uint32 i = query->sent_rows;
    stmt->batch_rows = 0;
    while (i < query->row_count) {
        uint32 c;
        bool32 full = OG_FALSE;
        if (sql_send_check_is_full(stmt)) {
            break;
        }
        OG_RETURN_IFERR(sql_send_row_begin(stmt, query->col_count));
        for (c = 0; c < query->col_count; c++) {
            if (query->nulls[i * query->col_count + c]) {
                OG_RETURN_IFERR(sql_send_column_null(stmt, OG_TYPE_VARCHAR));
            } else {
                text_t text;
                text.str = query->cells + ((size_t)i * query->col_count + c) * CYPHER_TEXT;
                text.len = (uint32)strlen(text.str);
                OG_RETURN_IFERR(sql_send_column_text(stmt, &text));
            }
        }
        OG_RETURN_IFERR(sql_send_row_end(stmt, &full));
        stmt->batch_rows++;
        i++;
        if (full) {
            break;
        }
    }
    query->sent_rows = i;
    stmt->total_rows = query->row_count;
    stmt->eof = (query->sent_rows >= query->row_count) ? OG_TRUE : OG_FALSE;
    return OG_SUCCESS;
}

status_t cypher_run_statement(sql_stmt_t *stmt)
{
    graph_ddl_def_t *def = (graph_ddl_def_t *)stmt->context->entry;
    cypher_query_t *query;

    if (def == NULL || def->vertex_op != GRAPH_VERTEX_OP_QUERY || def->cypher_query == NULL) {
        return OG_SUCCESS;
    }
    query = (cypher_query_t *)def->cypher_query;
    if (stmt->session->curr_graph[0] == '\0') {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "USE GRAPH");
        return OG_ERROR;
    }
    OG_RETURN_IFERR(cypher_bind_query(&stmt->session->knl_session, stmt->session->curr_graph, stmt->session->curr_schema,
        query));
    if (query->explain || stmt->is_explain) {
        return OG_SUCCESS;
    }
    return cypher_execute_query(&stmt->session->knl_session, query);
}
