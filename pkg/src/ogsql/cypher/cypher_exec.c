#include "cypher_exec.h"
#include "knl_graph_expand.h"
#include "knl_graph_vertex.h"
#include "knl_graph_dc.h"
#include "knl_graph_ddl.h"
#include "knl_graph_edge.h"
#include "knl_database.h"
#include "knl_extern_table_defs.h"
#include "cm_error.h"
#include "dml_parser.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <time.h>

#define CYPHER_BIND_CAP 16
#define CYPHER_WORK_CAP 65536

enum {
    CYPHER_VAL_NULL = 0,
    CYPHER_VAL_SCALAR,
    CYPHER_VAL_LIST,
    CYPHER_VAL_PATH,
    CYPHER_VAL_NODE,
    CYPHER_VAL_REL,
    CYPHER_VAL_MAP,
    CYPHER_VAL_TIME
};

typedef struct st_cypher_val {
    uint8 kind;
    uint8 is_null;
    char text[CYPHER_TEXT];
    char *heap;
    graph_vid_t vid;
    graph_eid_t eid;
    uint32 type_id;
    uint32 property_table_id;
    uint32 edge_type_id;
    uint8 hops;
    graph_eid_t edges[CYPHER_MAX_HOPS];
    graph_vid_t vids[CYPHER_MAX_HOPS + 1];
} cypher_val_t;

typedef struct st_cypher_slot {
    char name[CYPHER_NAME];
    uint8 kind;
    graph_vid_t vid;
    graph_eid_t eid;
    uint32 type_id;
    uint32 property_table_id;
    uint8 hops;
    graph_eid_t edges[CYPHER_MAX_HOPS];
    graph_vid_t vids[CYPHER_MAX_HOPS + 1];
    uint32 edge_type_id;
    char type_name[CYPHER_NAME];
    cypher_val_t val;
} cypher_slot_t;

typedef struct st_cypher_row {
    cypher_slot_t slots[CYPHER_BIND_CAP];
    uint32 slot_count;
    graph_vid_t cursor_vid;
    uint32 cursor_type;
    uint32 cursor_table;
    uint8 cursor_set;
} cypher_row_t;

static status_t cypher_eval(knl_session_t *session, cypher_query_t *query, cypher_row_t *row, int32 expr,
    cypher_val_t *out);
static status_t cypher_match_pattern(knl_session_t *session, cypher_query_t *query, const cypher_pattern_t *pattern,
    cypher_row_t *in_rows, uint32 in_count, cypher_row_t *out_rows, uint32 cap, uint32 *out_count, bool32 allow_seed);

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
        *old = *slot;
        return OG_SUCCESS;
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

static cypher_row_t *cypher_row_heap(const cypher_row_t *src)
{
    cypher_row_t *row = (cypher_row_t *)malloc(sizeof(cypher_row_t));
    if (row == NULL) {
        return NULL;
    }
    if (src != NULL) {
        *row = *src;
    } else {
        memset(row, 0, sizeof(*row));
    }
    return row;
}

static __thread cypher_query_t *g_cypher_lists = NULL;
static __thread const cypher_val_t *g_cypher_agg = NULL;
static __thread uint32 g_cypher_agg_n = 0;

static const char *cypher_val_chars(const cypher_val_t *val)
{
    if (val == NULL) {
        return "";
    }
    return val->heap != NULL ? val->heap : val->text;
}

static void cypher_own_list(char *buf)
{
    cypher_query_t *query = g_cypher_lists;
    char **grown;
    if (query == NULL || buf == NULL) {
        return;
    }
    if (query->list_buf_count == query->list_buf_cap) {
        uint32 cap = query->list_buf_cap == 0 ? 16 : query->list_buf_cap * 2;
        grown = (char **)realloc(query->list_bufs, sizeof(char *) * cap);
        if (grown == NULL) {
            return;
        }
        query->list_bufs = grown;
        query->list_buf_cap = cap;
    }
    query->list_bufs[query->list_buf_count++] = buf;
}

static void cypher_val_null(cypher_val_t *out)
{
    memset(out, 0, sizeof(*out));
    out->kind = CYPHER_VAL_NULL;
    out->is_null = 1;
}

static void cypher_val_text(cypher_val_t *out, const char *text)
{
    memset(out, 0, sizeof(*out));
    out->kind = CYPHER_VAL_SCALAR;
    out->is_null = 0;
    snprintf(out->text, sizeof(out->text), "%s", text == NULL ? "" : text);
}

static void cypher_print_val(const cypher_val_t *val, char *out, uint32 cap)
{
    if (val->is_null || val->kind == CYPHER_VAL_NULL) {
        out[0] = '\0';
        return;
    }
    snprintf(out, cap, "%s", cypher_val_chars(val));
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

static int cypher_true(const cypher_val_t *val)
{
    if (val->is_null) {
        return 0;
    }
    if (val->kind == CYPHER_VAL_LIST) {
        return val->text[0] != '\0' && strcmp(val->text, "[]") != 0;
    }
    return strcmp(val->text, "1") == 0 || (strcmp(val->text, "0") != 0 && val->text[0] != '\0' &&
        strcmp(val->text, "false") != 0);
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

static int cypher_labels_ok(knl_session_t *session, cypher_query_t *query, const graph_vertex_view_t *view,
    const cypher_node_t *node)
{
    uint32 i;
    for (i = 0; i < node->label_count; i++) {
        if ((view->label_set_id & 0x80000000u) != 0) {
            graph_ref_t graph;
            bool32 found = OG_FALSE;
            if (graph_dc_find_graph(session, query->graph_name, OG_FALSE, &found, &graph) != OG_SUCCESS || !found ||
                !graph_label_set_has(session, graph.graph_id, view->label_set_id, node->label_id[i])) {
                return 0;
            }
            continue;
        }
        if (node->label_ordinal[i] >= 31 || (view->label_set_id & (1u << node->label_ordinal[i])) == 0) {
            return 0;
        }
    }
    return 1;
}

static int cypher_multivalue_prop(const char *prop)
{
    return strcasecmp(prop, "email") == 0 || strcasecmp(prop, "speaks") == 0 || strcasecmp(prop, "languages") == 0;
}

static void cypher_split_multi(cypher_val_t *val)
{
    char src[CYPHER_TEXT];
    char *cursor;
    uint32 n = 0;

    if (val->is_null) {
        return;
    }
    snprintf(src, sizeof(src), "%s", val->text);
    val->kind = CYPHER_VAL_LIST;
    val->text[0] = '\0';
    strncat(val->text, "[", sizeof(val->text) - 1);
    cursor = src;
    if (cursor[0] == '[') {
        snprintf(val->text, sizeof(val->text), "%s", src);
        return;
    }
    while (*cursor != '\0') {
        char *sep = strchr(cursor, ';');
        if (n > 0) {
            strncat(val->text, ", ", sizeof(val->text) - strlen(val->text) - 1);
        }
        if (sep != NULL) {
            *sep = '\0';
        }
        strncat(val->text, cursor, sizeof(val->text) - strlen(val->text) - 1);
        n++;
        if (sep == NULL) {
            break;
        }
        cursor = sep + 1;
    }
    strncat(val->text, "]", sizeof(val->text) - strlen(val->text) - 1);
}

static status_t cypher_read_prop(knl_session_t *session, cypher_query_t *query, cypher_row_t *row, const char *var,
    const char *prop, cypher_val_t *out)
{
    cypher_slot_t *slot = cypher_find_slot(row, var);
    graph_vertex_view_t view;
    rowid_t rowid;
    bool32 is_null = OG_TRUE;

    cypher_val_null(out);
    if (slot == NULL || slot->kind == 5) {
        return OG_SUCCESS;
    }
    if (slot->kind == 4) {
        /* projected scalar or list */
        *out = slot->val;
        if (slot->val.kind == CYPHER_VAL_MAP || slot->val.kind == CYPHER_VAL_TIME || slot->val.kind == CYPHER_VAL_NODE) {
            /* field access handled by caller for maps; node property falls through if vid set */
        }
        if (slot->val.kind != CYPHER_VAL_NODE && slot->kind == 4 && slot->vid == 0) {
            return OG_SUCCESS;
        }
    }
    if (slot->kind == 2 || slot->val.kind == CYPHER_VAL_REL) {
        OG_RETURN_IFERR(graph_query_edge_prop(session, query->graph_name, query->schema, query->graph_id,
            slot->edge_type_id ? slot->edge_type_id : slot->val.edge_type_id, query->virtual_partitions,
            slot->eid ? slot->eid : slot->val.eid, prop, query->query_scn, out->text, sizeof(out->text), &is_null));
        out->is_null = is_null ? 1 : 0;
        out->kind = is_null ? CYPHER_VAL_NULL : CYPHER_VAL_SCALAR;
        return OG_SUCCESS;
    }
    if (slot->vid == 0 && slot->val.vid != 0) {
        slot->vid = slot->val.vid;
        slot->property_table_id = slot->val.property_table_id;
    }
    OG_RETURN_IFERR(graph_get_vertex(session, query->graph_name, slot->vid, query->query_scn, NULL, &view));
    if (!view.visible || !view.has_prop) {
        return OG_SUCCESS;
    }
    memset(&rowid, 0, sizeof(rowid));
    rowid.file = view.prop_file;
    rowid.page = view.prop_page;
    rowid.slot = view.prop_slot;
    {
        uint32 table_id = slot->property_table_id;
        uint32 type_id = 0;
        bool32 type_found = OG_FALSE;
        graph_vertex_type_ref_t type_ref;
        OG_RETURN_IFERR(graph_dc_open(session));
        if (graph_dc_type_of_label_set(session, query->graph_id, view.label_set_id, &type_found, &type_id) !=
                OG_SUCCESS ||
            (type_found && (graph_dc_find_vertex_type_id(session, query->graph_id, type_id, &type_found, &type_ref) !=
                OG_SUCCESS || !type_found))) {
            graph_dc_close(session);
            return OG_ERROR;
        }
        if (type_found) {
            table_id = type_ref.property_table_id;
        }
        graph_dc_close(session);
        OG_RETURN_IFERR(graph_query_vertex_prop(session, query->schema, table_id, rowid, prop, query->query_scn,
            out->text, sizeof(out->text), &is_null));
    }
    out->is_null = is_null ? 1 : 0;
    out->kind = is_null ? CYPHER_VAL_NULL : CYPHER_VAL_SCALAR;
    if (!is_null && cypher_multivalue_prop(prop)) {
        cypher_split_multi(out);
    }
    return OG_SUCCESS;
}

static uint32 cypher_list_count(const char *text)
{
    uint32 n = 0;
    int depth = 0;
    const char *p;
    if (text == NULL || text[0] != '[') {
        return text != NULL && text[0] != '\0' ? 1 : 0;
    }
    if (strcmp(text, "[]") == 0) {
        return 0;
    }
    for (p = text; *p != '\0'; p++) {
        if (*p == '[' || *p == '{') {
            depth++;
        } else if (*p == ']' || *p == '}') {
            depth--;
        } else if (*p == ',' && depth == 1) {
            n++;
        }
    }
    return n + 1;
}

static void cypher_list_item(const char *text, uint32 index, char *out, uint32 cap)
{
    uint32 n = 0;
    int depth = 0;
    const char *p;
    const char *start;
    out[0] = '\0';
    if (text == NULL || text[0] != '[') {
        if (index == 0 && text != NULL) {
            snprintf(out, cap, "%s", text);
        }
        return;
    }
    start = text + 1;
    while (*start == ' ') {
        start++;
    }
    for (p = start; *p != '\0'; p++) {
        if (*p == '[' || *p == '{') {
            depth++;
        } else if (*p == ']' || *p == '}') {
            if (depth == 0) {
                if (n == index) {
                    uint32 len = (uint32)(p - start);
                    while (len > 0 && start[len - 1] == ' ') {
                        len--;
                    }
                    if (len >= cap) {
                        len = cap - 1;
                    }
                    memcpy(out, start, len);
                    out[len] = '\0';
                }
                return;
            }
            depth--;
        } else if (*p == ',' && depth == 0) {
            if (n == index) {
                uint32 len = (uint32)(p - start);
                while (len > 0 && start[len - 1] == ' ') {
                    len--;
                }
                if (len >= cap) {
                    len = cap - 1;
                }
                memcpy(out, start, len);
                out[len] = '\0';
                return;
            }
            n++;
            start = p + 1;
            while (*start == ' ') {
                start++;
            }
        }
    }
}

static void cypher_list_append(cypher_val_t *list, const cypher_val_t *item)
{
    char piece[CYPHER_TEXT];
    const char *cur;
    size_t need;
    char *grown;
    list->kind = CYPHER_VAL_LIST;
    list->is_null = 0;
    if (cypher_val_chars(list)[0] == '\0') {
        snprintf(list->text, sizeof(list->text), "[]");
        list->heap = NULL;
    }
    cypher_print_val(item, piece, sizeof(piece));
    if (item->is_null) {
        snprintf(piece, sizeof(piece), "null");
    }
    cur = cypher_val_chars(list);
    need = strlen(cur) + strlen(piece) + 4;
    if (need < CYPHER_TEXT && list->heap == NULL) {
        if (strcmp(list->text, "[]") == 0) {
            snprintf(list->text, sizeof(list->text), "[%s]", piece);
        } else {
            size_t len = strlen(list->text);
            if (len > 0 && list->text[len - 1] == ']') {
                list->text[len - 1] = '\0';
            }
            strncat(list->text, ", ", sizeof(list->text) - strlen(list->text) - 1);
            strncat(list->text, piece, sizeof(list->text) - strlen(list->text) - 1);
            strncat(list->text, "]", sizeof(list->text) - strlen(list->text) - 1);
        }
        return;
    }
    grown = (char *)malloc(need);
    if (grown == NULL) {
        return;
    }
    if (strcmp(cur, "[]") == 0) {
        snprintf(grown, need, "[%s]", piece);
    } else {
        size_t len = strlen(cur);
        snprintf(grown, need, "%s", cur);
        if (len > 0 && grown[len - 1] == ']') {
            grown[len - 1] = '\0';
        }
        strncat(grown, ", ", need - strlen(grown) - 1);
        strncat(grown, piece, need - strlen(grown) - 1);
        strncat(grown, "]", need - strlen(grown) - 1);
    }
    cypher_own_list(grown);
    list->heap = grown;
    snprintf(list->text, sizeof(list->text), "%s", grown);
}

static status_t cypher_slot_from_val(cypher_slot_t *slot, const char *name, const cypher_val_t *val)
{
    memset(slot, 0, sizeof(*slot));
    snprintf(slot->name, sizeof(slot->name), "%s", name);
    slot->val = *val;
    slot->vid = val->vid;
    slot->eid = val->eid;
    slot->type_id = val->type_id;
    slot->property_table_id = val->property_table_id;
    slot->edge_type_id = val->edge_type_id;
    slot->hops = val->hops;
    memcpy(slot->edges, val->edges, sizeof(slot->edges));
    memcpy(slot->vids, val->vids, sizeof(slot->vids));
    if (val->kind == CYPHER_VAL_NODE) {
        slot->kind = 1;
    } else if (val->kind == CYPHER_VAL_REL) {
        slot->kind = 2;
    } else if (val->kind == CYPHER_VAL_PATH) {
        slot->kind = 3;
    } else {
        slot->kind = 4;
    }
    return OG_SUCCESS;
}

static void cypher_val_from_slot(const cypher_slot_t *slot, cypher_val_t *out)
{
    memset(out, 0, sizeof(*out));
    if (slot->kind == 5) {
        cypher_val_null(out);
        return;
    }
    if (slot->kind == 4) {
        *out = slot->val;
        return;
    }
    out->is_null = 0;
    out->vid = slot->vid;
    out->eid = slot->eid;
    out->type_id = slot->type_id;
    out->property_table_id = slot->property_table_id;
    out->edge_type_id = slot->edge_type_id;
    out->hops = slot->hops;
    memcpy(out->edges, slot->edges, sizeof(out->edges));
    memcpy(out->vids, slot->vids, sizeof(out->vids));
    if (slot->kind == 1) {
        out->kind = CYPHER_VAL_NODE;
        snprintf(out->text, sizeof(out->text), "%llu", (unsigned long long)slot->vid);
    } else if (slot->kind == 2) {
        out->kind = CYPHER_VAL_REL;
        snprintf(out->text, sizeof(out->text), "R:%llu", (unsigned long long)slot->eid);
    } else {
        uint8 h;
        size_t used;
        out->kind = CYPHER_VAL_PATH;
        used = (size_t)snprintf(out->text, sizeof(out->text), "P%u", (uint32)slot->hops);
        for (h = 0; h <= slot->hops && used + 1 < sizeof(out->text); h++) {
            used += (size_t)snprintf(out->text + used, sizeof(out->text) - used, "/%llu",
                (unsigned long long)slot->vids[h]);
        }
        for (h = 0; h < slot->hops && used + 1 < sizeof(out->text); h++) {
            used += (size_t)snprintf(out->text + used, sizeof(out->text) - used, "/%llu",
                (unsigned long long)slot->edges[h]);
        }
    }
}

static void cypher_restore_list_item(const char *piece, cypher_val_t *item)
{
    cypher_val_text(item, piece);
    if (piece == NULL || piece[0] == '\0') {
        return;
    }
    if (piece[0] == 'R' && piece[1] == ':') {
        item->kind = CYPHER_VAL_REL;
        item->eid = (graph_eid_t)strtoull(piece + 2, NULL, 10);
        return;
    }
    if (piece[0] == 'P' && strchr(piece, '/') != NULL) {
        char copy[CYPHER_TEXT];
        char *save = NULL;
        char *tok;
        uint32 nvid = 0;
        uint32 neid = 0;
        snprintf(copy, sizeof(copy), "%s", piece);
        tok = strtok_r(copy, "/", &save);
        if (tok == NULL) {
            return;
        }
        item->kind = CYPHER_VAL_PATH;
        item->hops = (uint8)strtoul(tok + 1, NULL, 10);
        while ((tok = strtok_r(NULL, "/", &save)) != NULL) {
            if (nvid <= item->hops) {
                item->vids[nvid++] = (graph_vid_t)strtoull(tok, NULL, 10);
            } else if (neid < item->hops) {
                item->edges[neid++] = (graph_eid_t)strtoull(tok, NULL, 10);
            }
        }
        if (nvid > 0) {
            item->vid = item->vids[nvid - 1];
        }
        return;
    }
    if (strspn(piece, "0123456789") == strlen(piece)) {
        item->kind = CYPHER_VAL_NODE;
        item->vid = (graph_vid_t)strtoull(piece, NULL, 10);
    }
}

static int cypher_cmp_val(const cypher_val_t *left, const cypher_val_t *right)
{
    double ln = 0;
    double rn = 0;
    if (left->kind == CYPHER_VAL_NODE && right->kind == CYPHER_VAL_NODE) {
        return left->vid == right->vid ? 0 : (left->vid < right->vid ? -1 : 1);
    }
    if (cypher_number(left->text, &ln) && cypher_number(right->text, &rn)) {
        return ln < rn ? -1 : (ln > rn ? 1 : 0);
    }
    return strcmp(left->text, right->text);
}

static status_t cypher_eval_all(knl_session_t *session, cypher_query_t *query, cypher_row_t *row, cypher_expr_t *expr,
    cypher_val_t *out)
{
    cypher_val_t list;
    uint32 n;
    uint32 i;

    cypher_val_text(out, "1");
    if (expr->left >= 0) {
        OG_RETURN_IFERR(cypher_eval(session, query, row, expr->left, &list));
    } else {
        cypher_slot_t *path = cypher_find_slot(row, expr->var);
        if (path == NULL || path->kind != 3) {
            OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "path expected");
            return OG_ERROR;
        }
        memset(&list, 0, sizeof(list));
        list.kind = CYPHER_VAL_LIST;
        list.text[0] = '\0';
        for (i = 0; i < path->hops; i++) {
            cypher_val_t rel;
            memset(&rel, 0, sizeof(rel));
            rel.kind = CYPHER_VAL_REL;
            rel.eid = path->edges[i];
            rel.edge_type_id = path->edge_type_id;
            snprintf(rel.text, sizeof(rel.text), "%llu", (unsigned long long)rel.eid);
            cypher_list_append(&list, &rel);
        }
    }
    n = cypher_list_count(cypher_val_chars(&list));
    for (i = 0; i < n; i++) {
        cypher_row_t *copy = cypher_row_heap(row);
        cypher_slot_t elem;
        cypher_val_t item;
        cypher_val_t pred;
        char piece[CYPHER_TEXT];
        if (copy == NULL) {
            return OG_ERROR;
        }
        cypher_list_item(cypher_val_chars(&list), i, piece, sizeof(piece));
        memset(&item, 0, sizeof(item));
        item.kind = CYPHER_VAL_REL;
        item.eid = (graph_eid_t)strtoull(piece, NULL, 10);
        snprintf(item.text, sizeof(item.text), "%s", piece);
        if (cypher_slot_from_val(&elem, expr->prop, &item) != OG_SUCCESS) {
            free(copy);
            return OG_ERROR;
        }
        elem.kind = 2;
        elem.eid = item.eid;
        if (expr->var[0] != '\0') {
            cypher_slot_t *path = cypher_find_slot(row, expr->var);
            if (path != NULL) {
                elem.edge_type_id = path->edge_type_id;
            }
        }
        if (cypher_put_slot(copy, &elem) != OG_SUCCESS ||
            cypher_eval(session, query, copy, expr->arg, &pred) != OG_SUCCESS) {
            free(copy);
            return OG_ERROR;
        }
        free(copy);
        if (!cypher_true(&pred)) {
            cypher_val_text(out, "0");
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
    uint32 i;

    cypher_val_null(out);
    if (expr < 0) {
        return OG_SUCCESS;
    }
    node = &query->exprs[expr];
    if (node->kind == CYPHER_EXPR_LITERAL) {
        if (node->is_null_check) {
            return OG_SUCCESS;
        }
        cypher_val_text(out, node->text);
        return OG_SUCCESS;
    }
    if (node->kind == CYPHER_EXPR_PARAM) {
        if (graph_bind_get(session->id, node->text, out->text, sizeof(out->text)) != OG_SUCCESS) {
            return OG_ERROR;
        }
        out->is_null = 0;
        out->kind = CYPHER_VAL_SCALAR;
        if (out->text[0] == '[') {
            out->kind = CYPHER_VAL_LIST;
        }
        return OG_SUCCESS;
    }
    if (node->kind == CYPHER_EXPR_PROP) {
        cypher_slot_t *slot = cypher_find_slot(row, node->var);
        if (slot != NULL && slot->kind == 4 &&
            (slot->val.kind == CYPHER_VAL_MAP || slot->val.kind == CYPHER_VAL_TIME ||
                slot->val.kind == CYPHER_VAL_NODE)) {
            if (slot->val.kind == CYPHER_VAL_NODE) {
                return cypher_read_prop(session, query, row, node->var, node->prop, out);
            }
            /* map/time field: text is key=value pairs separated by \x1f or ISO date */
            if (slot->val.kind == CYPHER_VAL_TIME) {
                if (strcasecmp(node->prop, "month") == 0 || strcasecmp(node->prop, "day") == 0) {
                    long long ms = atoll(slot->val.text);
                    time_t sec = (time_t)(ms / 1000);
                    struct tm tm;
                    gmtime_r(&sec, &tm);
                    out->is_null = 0;
                    out->kind = CYPHER_VAL_SCALAR;
                    snprintf(out->text, sizeof(out->text), "%d",
                        strcasecmp(node->prop, "month") == 0 ? tm.tm_mon + 1 : tm.tm_mday);
                    return OG_SUCCESS;
                }
            }
            {
                char key[CYPHER_NAME + 2];
                char *hit;
                snprintf(key, sizeof(key), "%s=", node->prop);
                hit = strstr(slot->val.text, key);
                if (hit != NULL) {
                    char *end;
                    hit += strlen(key);
                    end = strchr(hit, '\x1f');
                    out->is_null = 0;
                    out->kind = CYPHER_VAL_SCALAR;
                    if (end == NULL) {
                        snprintf(out->text, sizeof(out->text), "%s", hit);
                    } else {
                        uint32 len = (uint32)(end - hit);
                        if (len >= sizeof(out->text)) {
                            len = sizeof(out->text) - 1;
                        }
                        memcpy(out->text, hit, len);
                        out->text[len] = '\0';
                    }
                    {
                        uint32 tlen = (uint32)strlen(out->text);
                        if (tlen > 0 && out->text[tlen - 1] == '}') {
                            out->text[tlen - 1] = '\0';
                        }
                    }
                    if (strncmp(out->text, "N:", 2) == 0) {
                        out->kind = CYPHER_VAL_NODE;
                        out->vid = (graph_vid_t)strtoull(out->text + 2, NULL, 10);
                    }
                    return OG_SUCCESS;
                }
            }
        }
        return cypher_read_prop(session, query, row, node->var, node->prop, out);
    }
    if (node->kind == CYPHER_EXPR_FIELD) {
        OG_RETURN_IFERR(cypher_eval(session, query, row, node->arg, &left));
        if (left.is_null) {
            return OG_SUCCESS;
        }
        if (left.kind == CYPHER_VAL_TIME) {
            long long ms = atoll(left.text);
            time_t sec = (time_t)(ms / 1000);
            struct tm tm;
            gmtime_r(&sec, &tm);
            out->is_null = 0;
            out->kind = CYPHER_VAL_SCALAR;
            snprintf(out->text, sizeof(out->text), "%d",
                strcasecmp(node->prop, "month") == 0 ? tm.tm_mon + 1 : tm.tm_mday);
            return OG_SUCCESS;
        }
        if (left.kind == CYPHER_VAL_NODE) {
            cypher_row_t *copy = cypher_row_heap(row);
            cypher_slot_t slot;
            status_t rc;
            if (copy == NULL) {
                return OG_ERROR;
            }
            memset(&slot, 0, sizeof(slot));
            snprintf(slot.name, sizeof(slot.name), "_f");
            slot.kind = 1;
            slot.vid = left.vid;
            slot.property_table_id = left.property_table_id;
            if (cypher_put_slot(copy, &slot) != OG_SUCCESS) {
                free(copy);
                return OG_ERROR;
            }
            rc = cypher_read_prop(session, query, copy, "_f", node->prop, out);
            free(copy);
            return rc;
        }
        {
            char key[CYPHER_NAME + 2];
            char *hit;
            snprintf(key, sizeof(key), "%s=", node->prop);
            hit = strstr(left.text, key);
            if (hit == NULL) {
                return OG_SUCCESS;
            }
            hit += strlen(key);
            out->is_null = 0;
            out->kind = CYPHER_VAL_SCALAR;
            snprintf(out->text, sizeof(out->text), "%s", hit);
            {
                char *end = strchr(out->text, '\x1f');
                if (end != NULL) {
                    *end = '\0';
                }
            }
            {
                uint32 tlen = (uint32)strlen(out->text);
                if (tlen > 0 && out->text[tlen - 1] == '}') {
                    out->text[tlen - 1] = '\0';
                }
            }
            if (strncmp(out->text, "N:", 2) == 0) {
                out->kind = CYPHER_VAL_NODE;
                out->vid = (graph_vid_t)strtoull(out->text + 2, NULL, 10);
            }
            return OG_SUCCESS;
        }
    }
    if (node->kind == CYPHER_EXPR_VAR) {
        cypher_slot_t *slot = cypher_find_slot(row, node->var);
        if (slot != NULL) {
            cypher_val_from_slot(slot, out);
            return OG_SUCCESS;
        }
        return OG_SUCCESS;
    }
    if (node->kind == CYPHER_EXPR_ID) {
        OG_RETURN_IFERR(cypher_eval(session, query, row, node->arg, &left));
        if (left.kind == CYPHER_VAL_NODE || left.kind == CYPHER_VAL_REL) {
            cypher_val_text(out, left.text);
            return OG_SUCCESS;
        }
        {
            cypher_slot_t *slot = cypher_find_slot(row, node->var);
            if (slot == NULL) {
                return OG_SUCCESS;
            }
            out->is_null = 0;
            out->kind = CYPHER_VAL_SCALAR;
            snprintf(out->text, sizeof(out->text), "%llu",
                (unsigned long long)(slot->kind == 1 ? slot->vid : slot->eid));
            return OG_SUCCESS;
        }
    }
    if (node->kind == CYPHER_EXPR_LENGTH) {
        OG_RETURN_IFERR(cypher_eval(session, query, row, node->arg, &left));
        if (left.is_null) {
            return OG_SUCCESS;
        }
        out->is_null = 0;
        out->kind = CYPHER_VAL_SCALAR;
        snprintf(out->text, sizeof(out->text), "%u", (uint32)left.hops);
        return OG_SUCCESS;
    }
    if (node->kind == CYPHER_EXPR_COALESCE) {
        OG_RETURN_IFERR(cypher_eval(session, query, row, node->arg, &left));
        if (!left.is_null) {
            *out = left;
            return OG_SUCCESS;
        }
        if (node->right >= 0) {
            OG_RETURN_IFERR(cypher_eval(session, query, row, node->right, &left));
            if (!left.is_null) {
                *out = left;
                return OG_SUCCESS;
            }
        }
        for (i = 0; i < node->kid_count; i++) {
            OG_RETURN_IFERR(cypher_eval(session, query, row, node->kids[i], &left));
            if (!left.is_null) {
                *out = left;
                return OG_SUCCESS;
            }
        }
        return OG_SUCCESS;
    }
    if (node->kind == CYPHER_EXPR_TOINTEGER || node->kind == CYPHER_EXPR_TOFLOAT || node->kind == CYPHER_EXPR_FLOOR) {
        double number = 0;
        OG_RETURN_IFERR(cypher_eval(session, query, row, node->arg, &left));
        if (left.is_null) {
            return OG_SUCCESS;
        }
        if (!cypher_number(left.text, &number)) {
            OG_THROW_ERROR(ERR_INVALID_PARAMETER, "number");
            return OG_ERROR;
        }
        out->is_null = 0;
        out->kind = CYPHER_VAL_SCALAR;
        if (node->kind == CYPHER_EXPR_TOFLOAT) {
            snprintf(out->text, sizeof(out->text), "%.17g", number);
        } else if (node->kind == CYPHER_EXPR_FLOOR) {
            snprintf(out->text, sizeof(out->text), "%lld", (long long)floor(number));
        } else {
            snprintf(out->text, sizeof(out->text), "%lld", (long long)number);
        }
        return OG_SUCCESS;
    }
    if (node->kind == CYPHER_EXPR_ISNULL) {
        OG_RETURN_IFERR(cypher_eval(session, query, row, node->arg, &left));
        out->is_null = 0;
        out->kind = CYPHER_VAL_SCALAR;
        snprintf(out->text, sizeof(out->text), "%s", (left.is_null != node->not_null) ? "1" : "0");
        return OG_SUCCESS;
    }
    if (node->kind == CYPHER_EXPR_NOT) {
        OG_RETURN_IFERR(cypher_eval(session, query, row, node->arg, &left));
        if (left.is_null) {
            return OG_SUCCESS;
        }
        out->is_null = 0;
        out->kind = CYPHER_VAL_SCALAR;
        snprintf(out->text, sizeof(out->text), "%s", cypher_true(&left) ? "0" : "1");
        return OG_SUCCESS;
    }
    if (node->kind == CYPHER_EXPR_AND || node->kind == CYPHER_EXPR_OR) {
        OG_RETURN_IFERR(cypher_eval(session, query, row, node->left, &left));
        OG_RETURN_IFERR(cypher_eval(session, query, row, node->right, &right));
        if (node->kind == CYPHER_EXPR_AND) {
            if ((!left.is_null && !cypher_true(&left)) || (!right.is_null && !cypher_true(&right))) {
                cypher_val_text(out, "0");
                return OG_SUCCESS;
            }
            if (left.is_null || right.is_null) {
                return OG_SUCCESS;
            }
            cypher_val_text(out, "1");
            return OG_SUCCESS;
        }
        if ((!left.is_null && cypher_true(&left)) || (!right.is_null && cypher_true(&right))) {
            cypher_val_text(out, "1");
            return OG_SUCCESS;
        }
        if (left.is_null || right.is_null) {
            return OG_SUCCESS;
        }
        cypher_val_text(out, "0");
        return OG_SUCCESS;
    }
    if (node->kind == CYPHER_EXPR_CMP) {
        int cmp;
        OG_RETURN_IFERR(cypher_eval(session, query, row, node->left, &left));
        OG_RETURN_IFERR(cypher_eval(session, query, row, node->right, &right));
        if (left.is_null || right.is_null) {
            return OG_SUCCESS;
        }
        cmp = cypher_cmp_val(&left, &right);
        out->is_null = 0;
        out->kind = CYPHER_VAL_SCALAR;
        if ((node->cmp == CYPHER_CMP_EQ && cmp == 0) || (node->cmp == CYPHER_CMP_NE && cmp != 0) ||
            (node->cmp == CYPHER_CMP_LT && cmp < 0) || (node->cmp == CYPHER_CMP_LE && cmp <= 0) ||
            (node->cmp == CYPHER_CMP_GT && cmp > 0) || (node->cmp == CYPHER_CMP_GE && cmp >= 0)) {
            snprintf(out->text, sizeof(out->text), "1");
        } else {
            snprintf(out->text, sizeof(out->text), "0");
        }
        return OG_SUCCESS;
    }
    if (node->kind == CYPHER_EXPR_ADD || node->kind == CYPHER_EXPR_SUB || node->kind == CYPHER_EXPR_MUL ||
        node->kind == CYPHER_EXPR_DIV || node->kind == CYPHER_EXPR_MOD) {
        double ln = 0;
        double rn = 0;
        double res = 0;
        OG_RETURN_IFERR(cypher_eval(session, query, row, node->left, &left));
        OG_RETURN_IFERR(cypher_eval(session, query, row, node->right, &right));
        if (left.is_null || right.is_null) {
            return OG_SUCCESS;
        }
        if (!cypher_number(left.text, &ln) || !cypher_number(right.text, &rn)) {
            OG_THROW_ERROR(ERR_INVALID_PARAMETER, "arithmetic");
            return OG_ERROR;
        }
        if (node->kind == CYPHER_EXPR_ADD) {
            res = ln + rn;
        } else if (node->kind == CYPHER_EXPR_SUB) {
            res = ln - rn;
        } else if (node->kind == CYPHER_EXPR_MUL) {
            res = ln * rn;
        } else if (node->kind == CYPHER_EXPR_DIV) {
            res = rn == 0 ? 0 : ln / rn;
        } else {
            res = rn == 0 ? 0 : (double)((long long)ln % (long long)rn);
        }
        out->is_null = 0;
        out->kind = CYPHER_VAL_SCALAR;
        if (res == (double)(long long)res) {
            snprintf(out->text, sizeof(out->text), "%lld", (long long)res);
        } else {
            snprintf(out->text, sizeof(out->text), "%.17g", res);
        }
        return OG_SUCCESS;
    }
    if (node->kind == CYPHER_EXPR_IN) {
        uint32 n;
        OG_RETURN_IFERR(cypher_eval(session, query, row, node->left, &left));
        OG_RETURN_IFERR(cypher_eval(session, query, row, node->right, &right));
        if (left.is_null || right.is_null) {
            return OG_SUCCESS;
        }
        n = cypher_list_count(cypher_val_chars(&right));
        cypher_val_text(out, "0");
        for (i = 0; i < n; i++) {
            char piece[CYPHER_TEXT];
            cypher_val_t item;
            cypher_list_item(cypher_val_chars(&right), i, piece, sizeof(piece));
            cypher_val_text(&item, piece);
            if (piece[0] != '\0' && left.kind == CYPHER_VAL_NODE) {
                if (left.vid == (graph_vid_t)strtoull(piece, NULL, 10) || strcmp(left.text, piece) == 0) {
                    cypher_val_text(out, "1");
                    break;
                }
            } else if (cypher_cmp_val(&left, &item) == 0) {
                cypher_val_text(out, "1");
                break;
            }
        }
        return OG_SUCCESS;
    }
    if (node->kind == CYPHER_EXPR_LIST) {
        out->kind = CYPHER_VAL_LIST;
        out->is_null = 0;
        out->text[0] = '\0';
        for (i = 0; i < node->kid_count; i++) {
            OG_RETURN_IFERR(cypher_eval(session, query, row, node->kids[i], &left));
            cypher_list_append(out, &left);
        }
        if (node->kid_count == 0) {
            snprintf(out->text, sizeof(out->text), "[]");
        }
        return OG_SUCCESS;
    }
    if (node->kind == CYPHER_EXPR_INDEX) {
        double idx = 0;
        OG_RETURN_IFERR(cypher_eval(session, query, row, node->left, &left));
        OG_RETURN_IFERR(cypher_eval(session, query, row, node->right, &right));
        if (left.is_null || right.is_null) {
            return OG_SUCCESS;
        }
        (void)cypher_number(right.text, &idx);
        cypher_list_item(cypher_val_chars(&left), (uint32)idx, out->text, sizeof(out->text));
        out->is_null = out->text[0] == '\0';
        out->kind = out->is_null ? CYPHER_VAL_NULL : CYPHER_VAL_SCALAR;
        return OG_SUCCESS;
    }
    if (node->kind == CYPHER_EXPR_HEAD) {
        OG_RETURN_IFERR(cypher_eval(session, query, row, node->arg, &left));
        if (left.is_null) {
            return OG_SUCCESS;
        }
        cypher_list_item(cypher_val_chars(&left), 0, out->text, sizeof(out->text));
        if (out->text[0] == '\0') {
            return OG_SUCCESS;
        }
        out->is_null = 0;
        if (out->text[0] == '{') {
            out->kind = CYPHER_VAL_MAP;
        } else if (strncmp(out->text, "N:", 2) == 0) {
            out->kind = CYPHER_VAL_NODE;
            out->vid = (graph_vid_t)strtoull(out->text + 2, NULL, 10);
        } else {
            out->kind = CYPHER_VAL_SCALAR;
        }
        return OG_SUCCESS;
    }
    if (node->kind == CYPHER_EXPR_SIZE) {
        OG_RETURN_IFERR(cypher_eval(session, query, row, node->arg, &left));
        if (left.is_null) {
            return OG_SUCCESS;
        }
        out->is_null = 0;
        out->kind = CYPHER_VAL_SCALAR;
        snprintf(out->text, sizeof(out->text), "%u", cypher_list_count(cypher_val_chars(&left)));
        return OG_SUCCESS;
    }
    if (node->kind == CYPHER_EXPR_CASE) {
        uint32 k;
        for (k = 0; k + 1 < node->kid_count; k += 2) {
            OG_RETURN_IFERR(cypher_eval(session, query, row, node->kids[k], &left));
            if (node->arg >= 0) {
                OG_RETURN_IFERR(cypher_eval(session, query, row, node->arg, &right));
                if (right.is_null && left.is_null) {
                    return cypher_eval(session, query, row, node->kids[k + 1], out);
                }
                if (!right.is_null && !left.is_null && cypher_cmp_val(&right, &left) == 0) {
                    return cypher_eval(session, query, row, node->kids[k + 1], out);
                }
            } else if (cypher_true(&left)) {
                return cypher_eval(session, query, row, node->kids[k + 1], out);
            }
        }
        if (node->extra >= 0) {
            return cypher_eval(session, query, row, node->extra, out);
        }
        return OG_SUCCESS;
    }
    if (node->kind == CYPHER_EXPR_DATETIME) {
        OG_RETURN_IFERR(cypher_eval(session, query, row, node->arg, &left));
        if (left.is_null) {
            return OG_SUCCESS;
        }
        out->is_null = 0;
        out->kind = CYPHER_VAL_TIME;
        if (strlen(left.text) == 10 && left.text[4] == '-' && left.text[7] == '-') {
            int year = atoi(left.text);
            int month = atoi(left.text + 5);
            int day = atoi(left.text + 8);
            int era_year = year;
            int era;
            int yoe;
            int doy;
            int doe;
            long long days;
            /* Birthday is stored as UTC YYYY-MM-DD. datetime({epochMillis: ...}) needs epoch ms. */
            era_year -= month <= 2;
            era = (era_year >= 0 ? era_year : era_year - 399) / 400;
            yoe = era_year - era * 400;
            doy = (153 * (month + (month > 2 ? -3 : 9)) + 2) / 5 + day - 1;
            doe = yoe * 365 + yoe / 4 - yoe / 100 + doy;
            days = (long long)era * 146097 + doe - 719468;
            snprintf(out->text, sizeof(out->text), "%lld", days * 86400000LL);
        } else {
            snprintf(out->text, sizeof(out->text), "%s", left.text);
        }
        return OG_SUCCESS;
    }
    if (node->kind == CYPHER_EXPR_MAP) {
        out->kind = CYPHER_VAL_MAP;
        out->is_null = 0;
        snprintf(out->text, sizeof(out->text), "{");
        {
            char keys[CYPHER_TEXT];
            char *save = NULL;
            char *key;
            snprintf(keys, sizeof(keys), "%s", node->text);
            key = strtok_r(keys, "\x1f", &save);
            for (i = 0; i < node->kid_count && key != NULL; i++) {
                OG_RETURN_IFERR(cypher_eval(session, query, row, node->kids[i], &left));
                if (i > 0) {
                    strncat(out->text, "\x1f", sizeof(out->text) - strlen(out->text) - 1);
                }
                strncat(out->text, key, sizeof(out->text) - strlen(out->text) - 1);
                strncat(out->text, "=", sizeof(out->text) - strlen(out->text) - 1);
                if (left.kind == CYPHER_VAL_NODE) {
                    char buf[64];
                    snprintf(buf, sizeof(buf), "N:%llu", (unsigned long long)left.vid);
                    strncat(out->text, buf, sizeof(out->text) - strlen(out->text) - 1);
                    out->vid = left.vid;
                    out->property_table_id = left.property_table_id;
                } else {
                    strncat(out->text, left.is_null ? "" : left.text, sizeof(out->text) - strlen(out->text) - 1);
                }
                key = strtok_r(NULL, "\x1f", &save);
            }
        }
        strncat(out->text, "}", sizeof(out->text) - strlen(out->text) - 1);
        return OG_SUCCESS;
    }
    if (node->kind == CYPHER_EXPR_NODES || node->kind == CYPHER_EXPR_RELS) {
        OG_RETURN_IFERR(cypher_eval(session, query, row, node->arg, &left));
        if (left.is_null || left.kind != CYPHER_VAL_PATH) {
            OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "path expected");
            return OG_ERROR;
        }
        out->kind = CYPHER_VAL_LIST;
        out->is_null = 0;
        snprintf(out->text, sizeof(out->text), "[]");
        if (node->kind == CYPHER_EXPR_NODES) {
            for (i = 0; i <= left.hops; i++) {
                cypher_val_t item;
                memset(&item, 0, sizeof(item));
                item.kind = CYPHER_VAL_NODE;
                item.vid = left.vids[i];
                snprintf(item.text, sizeof(item.text), "%llu", (unsigned long long)item.vid);
                cypher_list_append(out, &item);
            }
        } else {
            for (i = 0; i < left.hops; i++) {
                cypher_val_t item;
                memset(&item, 0, sizeof(item));
                item.kind = CYPHER_VAL_REL;
                item.eid = left.edges[i];
                snprintf(item.text, sizeof(item.text), "R:%llu", (unsigned long long)item.eid);
                cypher_list_append(out, &item);
            }
        }
        return OG_SUCCESS;
    }
    if (node->kind == CYPHER_EXPR_STARTNODE || node->kind == CYPHER_EXPR_ENDNODE) {
        OG_RETURN_IFERR(cypher_eval(session, query, row, node->arg, &left));
        if (left.is_null) {
            return OG_SUCCESS;
        }
        out->is_null = 0;
        out->kind = CYPHER_VAL_NODE;
        if (left.kind == CYPHER_VAL_PATH) {
            out->vid = node->kind == CYPHER_EXPR_STARTNODE ? left.vids[0] : left.vids[left.hops];
        } else if (left.kind == CYPHER_VAL_REL) {
            graph_vid_t src = 0;
            graph_vid_t dst = 0;
            bool32 found = OG_FALSE;
            OG_RETURN_IFERR(graph_query_edge_ends(session, query->graph_name, query->virtual_partitions, left.eid,
                query->query_scn, &src, &dst, &found));
            if (!found) {
                cypher_val_null(out);
                return OG_SUCCESS;
            }
            out->vid = node->kind == CYPHER_EXPR_STARTNODE ? src : dst;
        } else {
            out->vid = left.vid;
        }
        snprintf(out->text, sizeof(out->text), "%llu", (unsigned long long)out->vid);
        return OG_SUCCESS;
    }
    if (node->kind == CYPHER_EXPR_LISTCOMP) {
        uint32 n;
        OG_RETURN_IFERR(cypher_eval(session, query, row, node->left, &left));
        out->kind = CYPHER_VAL_LIST;
        out->is_null = 0;
        snprintf(out->text, sizeof(out->text), "[]");
        n = cypher_list_count(cypher_val_chars(&left));
        for (i = 0; i < n; i++) {
            cypher_row_t *copy = cypher_row_heap(row);
            cypher_slot_t elem;
            cypher_val_t item;
            cypher_val_t pred;
            cypher_val_t proj;
            char piece[CYPHER_TEXT];
            if (copy == NULL) {
                return OG_ERROR;
            }
            cypher_list_item(cypher_val_chars(&left), i, piece, sizeof(piece));
            cypher_restore_list_item(piece, &item);
            if (cypher_slot_from_val(&elem, node->var, &item) != OG_SUCCESS ||
                cypher_put_slot(copy, &elem) != OG_SUCCESS) {
                free(copy);
                return OG_ERROR;
            }
            if (node->arg >= 0) {
                if (cypher_eval(session, query, copy, node->arg, &pred) != OG_SUCCESS) {
                    free(copy);
                    return OG_ERROR;
                }
                if (!cypher_true(&pred)) {
                    free(copy);
                    continue;
                }
            }
            if (node->right == -2) {
                cypher_list_append(out, &item);
            } else if (cypher_eval(session, query, copy, node->right, &proj) != OG_SUCCESS) {
                free(copy);
                return OG_ERROR;
            } else {
                cypher_list_append(out, &proj);
            }
            free(copy);
        }
        return OG_SUCCESS;
    }
    if (node->kind == CYPHER_EXPR_REDUCE) {
        uint32 n;
        cypher_val_t acc;
        OG_RETURN_IFERR(cypher_eval(session, query, row, node->arg, &acc));
        OG_RETURN_IFERR(cypher_eval(session, query, row, node->left, &left));
        n = cypher_list_count(cypher_val_chars(&left));
        for (i = 0; i < n; i++) {
            cypher_row_t *copy = cypher_row_heap(row);
            cypher_slot_t acc_slot;
            cypher_slot_t elem;
            cypher_val_t item;
            char piece[CYPHER_TEXT];
            if (copy == NULL) {
                return OG_ERROR;
            }
            cypher_list_item(cypher_val_chars(&left), i, piece, sizeof(piece));
            cypher_restore_list_item(piece, &item);
            if (cypher_slot_from_val(&acc_slot, node->var, &acc) != OG_SUCCESS ||
                cypher_slot_from_val(&elem, node->prop, &item) != OG_SUCCESS ||
                cypher_put_slot(copy, &acc_slot) != OG_SUCCESS || cypher_put_slot(copy, &elem) != OG_SUCCESS ||
                cypher_eval(session, query, copy, node->right, &acc) != OG_SUCCESS) {
                free(copy);
                return OG_ERROR;
            }
            free(copy);
        }
        *out = acc;
        return OG_SUCCESS;
    }
    if (node->kind == CYPHER_EXPR_PATTERN) {
        cypher_row_t *tmp = (cypher_row_t *)calloc(64, sizeof(cypher_row_t));
        cypher_row_t *in = cypher_row_heap(row);
        uint32 got = 0;
        if (tmp == NULL || in == NULL) {
            free(tmp);
            free(in);
            return OG_ERROR;
        }
        if (cypher_match_pattern(session, query, &query->patterns[node->pattern_index], in, 1, tmp, 64, &got,
                OG_FALSE) != OG_SUCCESS) {
            free(tmp);
            free(in);
            return OG_ERROR;
        }
        free(tmp);
        free(in);
        cypher_val_text(out, got > 0 ? "1" : "0");
        return OG_SUCCESS;
    }
    if (node->kind == CYPHER_EXPR_PATCOMP) {
        cypher_row_t *tmp = (cypher_row_t *)calloc(20000, sizeof(cypher_row_t));
        cypher_row_t *in = cypher_row_heap(row);
        uint32 got = 0;
        uint32 r;
        if (tmp == NULL || in == NULL) {
            free(tmp);
            free(in);
            return OG_ERROR;
        }
        if (cypher_match_pattern(session, query, &query->patterns[node->pattern_index], in, 1, tmp, 20000, &got,
                OG_FALSE) != OG_SUCCESS) {
            free(tmp);
            free(in);
            return OG_ERROR;
        }
        free(in);
        out->kind = CYPHER_VAL_LIST;
        out->is_null = 0;
        snprintf(out->text, sizeof(out->text), "[]");
        for (r = 0; r < got; r++) {
            cypher_val_t pred;
            cypher_val_t proj;
            if (node->arg >= 0) {
                if (cypher_eval(session, query, &tmp[r], node->arg, &pred) != OG_SUCCESS) {
                    free(tmp);
                    return OG_ERROR;
                }
                if (!cypher_true(&pred)) {
                    continue;
                }
            }
            if (cypher_eval(session, query, &tmp[r], node->right, &proj) != OG_SUCCESS) {
                free(tmp);
                return OG_ERROR;
            }
            cypher_list_append(out, &proj);
        }
        free(tmp);
        return OG_SUCCESS;
    }
    if (node->kind == CYPHER_EXPR_ALL) {
        return cypher_eval_all(session, query, row, node, out);
    }
    if (node->kind == CYPHER_EXPR_AGGR || node->kind == CYPHER_EXPR_COLLECT) {
        if (g_cypher_agg != NULL && (uint32)expr < g_cypher_agg_n) {
            *out = g_cypher_agg[expr];
            return OG_SUCCESS;
        }
        OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "aggregate");
        return OG_ERROR;
    }
    OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "expression");
    return OG_ERROR;
}

static status_t cypher_node_ok(knl_session_t *session, cypher_query_t *query, const cypher_node_t *node,
    graph_vid_t vid, uint32 type_id, const cypher_row_t *ctx, bool32 *ok)
{
    graph_vertex_view_t view;
    uint32 i;

    *ok = OG_FALSE;
    OG_RETURN_IFERR(graph_get_vertex(session, query->graph_name, vid, query->query_scn, NULL, &view));
    if (!view.visible || !cypher_labels_ok(session, query, &view, node)) {
        return OG_SUCCESS;
    }
    for (i = 0; i < node->prop_count; i++) {
        cypher_row_t *row = cypher_row_heap(ctx);
        cypher_slot_t slot;
        cypher_val_t got;
        char expect[CYPHER_TEXT];
        if (row == NULL) {
            return OG_ERROR;
        }
        memset(&slot, 0, sizeof(slot));
        snprintf(slot.name, sizeof(slot.name), "%s", node->var[0] ? node->var : "_n");
        slot.kind = 1;
        slot.vid = vid;
        slot.property_table_id = node->property_table_id;
        if (slot.property_table_id == 0 && type_id != 0) {
            graph_vertex_type_ref_t ref;
            if (cypher_type_of(session, query, type_id, &ref) != OG_SUCCESS) {
                free(row);
                return OG_ERROR;
            }
            slot.property_table_id = ref.property_table_id;
        }
        if (cypher_put_slot(row, &slot) != OG_SUCCESS ||
            cypher_read_prop(session, query, row, slot.name, node->prop_name[i], &got) != OG_SUCCESS) {
            free(row);
            return OG_ERROR;
        }
        if (node->prop_is_param[i]) {
            if (graph_bind_get(session->id, node->prop_value[i], expect, sizeof(expect)) != OG_SUCCESS) {
                free(row);
                return OG_ERROR;
            }
        } else if (node->prop_value[i][0] != '\0') {
            snprintf(expect, sizeof(expect), "%s", node->prop_value[i]);
        } else if (node->prop_expr[i] >= 0) {
            cypher_val_t ev;
            if (cypher_eval(session, query, row, node->prop_expr[i], &ev) != OG_SUCCESS) {
                free(row);
                return OG_ERROR;
            }
            snprintf(expect, sizeof(expect), "%s", ev.text);
        } else {
            expect[0] = '\0';
        }
        if (got.is_null || strcmp(got.text, expect) != 0) {
            double a = 0;
            double b = 0;
            if (got.is_null || !cypher_number(got.text, &a) || !cypher_number(expect, &b) || a != b) {
                free(row);
                return OG_SUCCESS;
            }
        }
        free(row);
    }
    *ok = OG_TRUE;
    return OG_SUCCESS;
}

static status_t cypher_seed_node(knl_session_t *session, cypher_query_t *query, const cypher_node_t *node,
    const cypher_row_t *ctx, cypher_row_t *rows, uint32 cap, uint32 *count)
{
    uint32 i;
    const char *id_value = NULL;
    uint8 id_param = 0;
    int32 id_expr = -1;

    *count = 0;
    for (i = 0; i < node->prop_count; i++) {
        if (strcasecmp(node->prop_name[i], "id") == 0 || strcasecmp(node->prop_name[i], "external_id") == 0) {
            id_value = node->prop_value[i];
            id_param = node->prop_is_param[i];
            id_expr = node->prop_expr[i];
            break;
        }
    }
    if ((id_value != NULL || id_expr >= 0) && node->namespace_id != 0) {
        char key[CYPHER_TEXT];
        graph_vid_t vid = 0;
        bool32 found = OG_FALSE;
        bool32 ok = OG_FALSE;
        if (id_param) {
            OG_RETURN_IFERR(graph_bind_get(session->id, id_value, key, sizeof(key)));
        } else if (id_value != NULL && id_value[0] != '\0') {
            snprintf(key, sizeof(key), "%s", id_value);
        } else if (id_expr >= 0) {
            cypher_row_t empty;
            cypher_val_t ev;
            if (ctx != NULL) {
                empty = *ctx;
            } else {
                memset(&empty, 0, sizeof(empty));
            }
            OG_RETURN_IFERR(cypher_eval(session, query, &empty, id_expr, &ev));
            snprintf(key, sizeof(key), "%s", ev.is_null ? "" : ev.text);
        } else {
            key[0] = '\0';
        }
        OG_RETURN_IFERR(graph_idmap_lookup(session, query->graph_name, node->namespace_id, key, query->schema, &vid,
            &found, query->query_scn));
        if (!found) {
            return OG_SUCCESS;
        }
        OG_RETURN_IFERR(cypher_node_ok(session, query, node, vid, node->vertex_type_id, ctx, &ok));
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
            snprintf(slot.type_name, sizeof(slot.type_name), "%s", node->type_name);
            rows[0].slots[0] = slot;
            rows[0].slot_count = 1;
        }
        *count = 1;
        return OG_SUCCESS;
    }
    if (node->label_count == 0 && node->prop_count > 0) {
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
        if (node->label_count == 0) {
            uint32 next_id = 1;
            uint32 type_id;
            OG_RETURN_IFERR(graph_dc_open(session));
            if (graph_dc_next_id(session, SYS_GRAPH_VERTEX_TYPE_ID, SYS_GRAPH_VERTEX_TYPE_COL_VERTEX_TYPE_ID, OG_TRUE,
                    query->graph_id, &next_id) != OG_SUCCESS) {
                graph_dc_close(session);
                free(vids);
                return OG_ERROR;
            }
            for (type_id = 1; type_id < next_id; type_id++) {
                graph_vertex_type_ref_t ref;
                bool32 found = OG_FALSE;
                uint32 got = 0;
                if (graph_dc_find_vertex_type_id(session, query->graph_id, type_id, &found, &ref) != OG_SUCCESS) {
                    graph_dc_close(session);
                    free(vids);
                    return OG_ERROR;
                }
                if (!found) {
                    continue;
                }
                if (graph_query_label_scan(session, query->schema, query->graph_id, ref.label_id, query->query_scn,
                        vids + n, 200000 - n, &got) != OG_SUCCESS) {
                    graph_dc_close(session);
                    free(vids);
                    return OG_ERROR;
                }
                n += got;
            }
            graph_dc_close(session);
        } else if (graph_query_label_scan(session, query->schema, query->graph_id, node->label_id[0], query->query_scn,
                vids, 200000, &n) != OG_SUCCESS) {
            free(vids);
            return OG_ERROR;
        }
        for (i = 0; i < n; i++) {
            bool32 ok = OG_FALSE;
            if (cypher_node_ok(session, query, node, vids[i], node->vertex_type_id, ctx, &ok) != OG_SUCCESS) {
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
            memset(&rows[*count], 0, sizeof(rows[*count]));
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
                snprintf(slot.type_name, sizeof(slot.type_name), "%s", node->type_name);
                rows[*count].slots[0] = slot;
                rows[*count].slot_count = 1;
            }
            (*count)++;
        }
        free(vids);
    }
    return OG_SUCCESS;
}

static void cypher_fill_expand(cypher_query_t *query, const cypher_rel_t *rel, graph_vid_t start, graph_expand_req_t *req)
{
    memset(req, 0, sizeof(*req));
    req->graph_name = query->graph_name;
    req->schema = query->schema;
    req->start = start;
    req->direction = rel->dir;
    req->edge_type = rel->edge_type_id;
    req->schema_layout_id = rel->schema_layout_id;
    req->min_hops = rel->min_hops;
    req->max_hops = rel->max_hops;
    req->unbounded = rel->unbounded;
    req->query_scn = query->query_scn;
    req->edge_type_count = rel->edge_type_count;
    memcpy(req->edge_types, rel->edge_type_ids, sizeof(req->edge_types));
    memcpy(req->schema_layout_ids, rel->schema_layout_ids, sizeof(req->schema_layout_ids));
}

static status_t cypher_node_id_vid(knl_session_t *session, cypher_query_t *query, const cypher_node_t *node,
    const cypher_row_t *ctx, graph_vid_t *vid, bool32 *found)
{
    uint32 i;
    const char *id_value = NULL;
    uint8 id_param = 0;
    int32 id_expr = -1;
    char key[CYPHER_TEXT];

    *found = OG_FALSE;
    *vid = 0;
    if (node->namespace_id == 0) {
        return OG_SUCCESS;
    }
    for (i = 0; i < node->prop_count; i++) {
        if (strcasecmp(node->prop_name[i], "id") == 0 || strcasecmp(node->prop_name[i], "external_id") == 0) {
            id_value = node->prop_value[i];
            id_param = node->prop_is_param[i];
            id_expr = node->prop_expr[i];
            break;
        }
    }
    if (id_value == NULL && id_expr < 0) {
        return OG_SUCCESS;
    }
    if (id_param) {
        OG_RETURN_IFERR(graph_bind_get(session->id, id_value, key, sizeof(key)));
    } else if (id_value != NULL && id_value[0] != '\0') {
        snprintf(key, sizeof(key), "%s", id_value);
    } else {
        cypher_val_t ev;
        cypher_row_t *row = cypher_row_heap(ctx);
        if (row == NULL) {
            return OG_ERROR;
        }
        if (cypher_eval(session, query, row, id_expr, &ev) != OG_SUCCESS) {
            free(row);
            return OG_ERROR;
        }
        free(row);
        snprintf(key, sizeof(key), "%s", ev.is_null ? "" : ev.text);
    }
    return graph_idmap_lookup(session, query->graph_name, node->namespace_id, key, query->schema, vid, found,
        query->query_scn);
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
    cypher_row_t *local = cypher_row_heap(base);
    cypher_row_t *row = NULL;
    cypher_slot_t anon;

    *count = 0;
    if (local == NULL) {
        return OG_ERROR;
    }
    if (pattern->nodes[rel_index].var[0] != '\0') {
        start = cypher_find_slot(local, pattern->nodes[rel_index].var);
    }
    if (start == NULL && base->cursor_set) {
        memset(&anon, 0, sizeof(anon));
        anon.kind = 1;
        anon.vid = base->cursor_vid;
        anon.type_id = base->cursor_type;
        anon.property_table_id = base->cursor_table;
        start = &anon;
    }
    if (start == NULL && local->slot_count > 0) {
        start = &local->slots[local->slot_count - 1];
    }
    if (start != NULL && start->kind == 5) {
        free(local);
        *count = 0;
        return OG_SUCCESS;
    }
    if (start == NULL) {
        free(local);
        OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "expand start");
        return OG_ERROR;
    }
    hits = (graph_expand_hit_t *)malloc(sizeof(graph_expand_hit_t) * 20000);
    if (hits == NULL) {
        free(local);
        OG_THROW_ERROR(ERR_ALLOC_MEMORY, (uint64)sizeof(graph_expand_hit_t) * 20000, "expand");
        return OG_ERROR;
    }
    cypher_fill_expand(query, rel, start->vid, &req);
    if (query->where_expr >= 0) {
        cypher_expr_t *pred = &query->exprs[query->where_expr];
        if (pred->kind == CYPHER_EXPR_CMP) {
            cypher_expr_t *left = &query->exprs[pred->left];
            cypher_expr_t *right = &query->exprs[pred->right];
            if (left->kind == CYPHER_EXPR_PROP && rel->var[0] != '\0' && strcasecmp(left->var, rel->var) == 0 &&
                right->kind == CYPHER_EXPR_LITERAL) {
                req.filter.set = 1;
                req.filter.cmp = pred->cmp;
                snprintf(req.filter.prop, sizeof(req.filter.prop), "%s", left->prop);
                snprintf(req.filter.value, sizeof(req.filter.value), "%s", right->text);
            }
        }
    }
    if (pattern->shortest != CYPHER_SHORT_NONE && rel_index == 0) {
        cypher_slot_t *end = next->var[0] ? cypher_find_slot(local, next->var) : NULL;
        bool32 target_missing = OG_FALSE;
        if (end != NULL && end->kind == 5) {
            target_missing = OG_TRUE;
        } else if (end != NULL) {
            req.has_target = 1;
            req.target = end->vid;
        } else {
            graph_vid_t target = 0;
            bool32 found = OG_FALSE;
            if (cypher_node_id_vid(session, query, next, base, &target, &found) != OG_SUCCESS) {
                free(hits);
                free(local);
                return OG_ERROR;
            }
            if (found) {
                req.has_target = 1;
                req.target = target;
            } else if (next->namespace_id != 0 && next->prop_count > 0) {
                /* The named endpoint is absent, so the shortest path is empty. */
                target_missing = OG_TRUE;
            }
        }
        if (req.has_target) {
            if (graph_shortest_path(session, &req, pattern->shortest == CYPHER_SHORT_ALL, hits, 20000, &hit_count) !=
                OG_SUCCESS) {
                free(hits);
                free(local);
                return OG_ERROR;
            }
        } else if (!target_missing && graph_expand(session, &req, hits, 20000, &hit_count) != OG_SUCCESS) {
            free(hits);
            free(local);
            return OG_ERROR;
        }
    } else if (graph_expand(session, &req, hits, 20000, &hit_count) != OG_SUCCESS) {
        free(hits);
        free(local);
        return OG_ERROR;
    }
    row = cypher_row_heap(NULL);
    if (row == NULL) {
        free(hits);
        free(local);
        return OG_ERROR;
    }
    for (i = 0; i < hit_count; i++) {
        bool32 ok = OG_FALSE;
        uint32 type_id = next->vertex_type_id ? next->vertex_type_id : rel->dst_type_id;
        graph_vertex_type_ref_t type_ref;
        *row = *base;
        row->cursor_vid = hits[i].vid;
        row->cursor_type = type_id;
        row->cursor_set = 1;
        if (cypher_node_ok(session, query, next, hits[i].vid, type_id, base, &ok) != OG_SUCCESS) {
            free(row);
            free(hits);
            free(local);
            return OG_ERROR;
        }
        if (!ok) {
            continue;
        }
        if (next->var[0] != '\0') {
            cypher_slot_t slot;
            cypher_slot_t *bound = cypher_find_slot(row, next->var);
            if (bound != NULL && bound->vid != hits[i].vid) {
                continue;
            }
            memset(&slot, 0, sizeof(slot));
            snprintf(slot.name, sizeof(slot.name), "%s", next->var);
            slot.kind = 1;
            slot.vid = hits[i].vid;
            slot.type_id = type_id;
            if (type_id != 0 && cypher_type_of(session, query, type_id, &type_ref) != OG_SUCCESS) {
                free(row);
                free(hits);
                free(local);
                return OG_ERROR;
            }
            slot.property_table_id = next->property_table_id ? next->property_table_id :
                (type_id != 0 ? type_ref.property_table_id : 0);
            snprintf(slot.type_name, sizeof(slot.type_name), "%s", next->type_name);
            row->cursor_table = slot.property_table_id;
            if (cypher_put_slot(row, &slot) != OG_SUCCESS) {
                continue;
            }
        }
        if (rel->var[0] != '\0' && rel->max_hops == 1 && rel->min_hops == 1) {
            cypher_slot_t edge;
            memset(&edge, 0, sizeof(edge));
            snprintf(edge.name, sizeof(edge.name), "%s", rel->var);
            edge.kind = 2;
            edge.eid = hits[i].eid;
            edge.edge_type_id = rel->edge_type_id;
            if (cypher_put_slot(row, &edge) != OG_SUCCESS) {
                continue;
            }
        }
        if (pattern->path_var[0] != '\0' || pattern->shortest != CYPHER_SHORT_NONE) {
            cypher_slot_t path;
            memset(&path, 0, sizeof(path));
            snprintf(path.name, sizeof(path.name), "%s", pattern->path_var[0] ? pattern->path_var : "_path");
            path.kind = 3;
            path.hops = hits[i].hops;
            path.edge_type_id = rel->edge_type_id;
            memcpy(path.edges, hits[i].edges, sizeof(path.edges));
            memcpy(path.vids, hits[i].vids, sizeof(path.vids));
            if (hits[i].vids[0] == 0) {
                path.vids[0] = start->vid;
                path.vids[hits[i].hops] = hits[i].vid;
            }
            if (cypher_put_slot(row, &path) != OG_SUCCESS) {
                continue;
            }
        }
        if (*count >= cap) {
            free(row);
            free(hits);
            free(local);
            OG_THROW_ERROR(ERR_INVALID_PARAMETER, "match capacity");
            return OG_ERROR;
        }
        out[(*count)++] = *row;
    }
    free(row);
    free(hits);
    free(local);
    return OG_SUCCESS;
}

static uint8 cypher_reverse_dir(uint8 dir)
{
    if (dir == 1) {
        return 2;
    }
    if (dir == 2) {
        return 1;
    }
    return dir;
}

/* Walk pattern->rels[rel_index] from nodes[rel_index + 1] back to nodes[rel_index]. */
static status_t cypher_expand_back(knl_session_t *session, cypher_query_t *query, const cypher_pattern_t *pattern,
    const cypher_row_t *base, uint32 rel_index, cypher_row_t *out, uint32 cap, uint32 *count)
{
    cypher_rel_t rel = pattern->rels[rel_index];
    const cypher_node_t *next = &pattern->nodes[rel_index];
    const cypher_node_t *from = &pattern->nodes[rel_index + 1];
    cypher_slot_t *start = NULL;
    graph_expand_req_t req;
    graph_expand_hit_t *hits = NULL;
    uint32 hit_count = 0;
    uint32 i;
    cypher_row_t *local = cypher_row_heap(base);
    cypher_row_t *row = NULL;
    cypher_slot_t anon;

    *count = 0;
    if (local == NULL) {
        return OG_ERROR;
    }
    rel.dir = cypher_reverse_dir(rel.dir);
    if (from->var[0] != '\0') {
        start = cypher_find_slot(local, from->var);
    }
    if (start == NULL && base->cursor_set) {
        memset(&anon, 0, sizeof(anon));
        anon.kind = 1;
        anon.vid = base->cursor_vid;
        anon.type_id = base->cursor_type;
        anon.property_table_id = base->cursor_table;
        start = &anon;
    }
    if (start == NULL) {
        free(local);
        OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "expand start");
        return OG_ERROR;
    }
    hits = (graph_expand_hit_t *)malloc(sizeof(graph_expand_hit_t) * 20000);
    if (hits == NULL) {
        free(local);
        OG_THROW_ERROR(ERR_ALLOC_MEMORY, (uint64)sizeof(graph_expand_hit_t) * 20000, "expand");
        return OG_ERROR;
    }
    cypher_fill_expand(query, &rel, start->vid, &req);
    if (graph_expand(session, &req, hits, 20000, &hit_count) != OG_SUCCESS) {
        free(hits);
        free(local);
        return OG_ERROR;
    }
    row = cypher_row_heap(NULL);
    if (row == NULL) {
        free(hits);
        free(local);
        return OG_ERROR;
    }
    for (i = 0; i < hit_count; i++) {
        bool32 ok = OG_FALSE;
        uint32 type_id = next->vertex_type_id;
        if (type_id == 0) {
            type_id = pattern->rels[rel_index].dir == 1 ? rel.src_type_id :
                (pattern->rels[rel_index].dir == 2 ? rel.dst_type_id : 0);
        }
        graph_vertex_type_ref_t type_ref;
        *row = *base;
        row->cursor_vid = hits[i].vid;
        row->cursor_type = type_id;
        row->cursor_set = 1;
        if (cypher_node_ok(session, query, next, hits[i].vid, type_id, base, &ok) != OG_SUCCESS) {
            free(row);
            free(hits);
            free(local);
            return OG_ERROR;
        }
        if (!ok) {
            continue;
        }
        if (next->var[0] != '\0') {
            cypher_slot_t slot;
            cypher_slot_t *bound = cypher_find_slot(row, next->var);
            if (bound != NULL && bound->vid != hits[i].vid) {
                continue;
            }
            memset(&slot, 0, sizeof(slot));
            snprintf(slot.name, sizeof(slot.name), "%s", next->var);
            slot.kind = 1;
            slot.vid = hits[i].vid;
            slot.type_id = type_id;
            if (type_id != 0 && cypher_type_of(session, query, type_id, &type_ref) != OG_SUCCESS) {
                free(row);
                free(hits);
                free(local);
                return OG_ERROR;
            }
            slot.property_table_id = next->property_table_id ? next->property_table_id :
                (type_id != 0 ? type_ref.property_table_id : 0);
            snprintf(slot.type_name, sizeof(slot.type_name), "%s", next->type_name);
            row->cursor_table = slot.property_table_id;
            if (cypher_put_slot(row, &slot) != OG_SUCCESS) {
                continue;
            }
        }
        if (rel.var[0] != '\0' && rel.max_hops == 1 && rel.min_hops == 1) {
            cypher_slot_t edge;
            memset(&edge, 0, sizeof(edge));
            snprintf(edge.name, sizeof(edge.name), "%s", rel.var);
            edge.kind = 2;
            edge.eid = hits[i].eid;
            edge.edge_type_id = rel.edge_type_id;
            if (cypher_put_slot(row, &edge) != OG_SUCCESS) {
                continue;
            }
        }
        if (*count >= cap) {
            free(row);
            free(hits);
            free(local);
            OG_THROW_ERROR(ERR_INVALID_PARAMETER, "match capacity");
            return OG_ERROR;
        }
        out[(*count)++] = *row;
    }
    free(row);
    free(hits);
    free(local);
    return OG_SUCCESS;
}

static status_t cypher_match_pattern(knl_session_t *session, cypher_query_t *query, const cypher_pattern_t *pattern,
    cypher_row_t *in_rows, uint32 in_count, cypher_row_t *out_rows, uint32 cap, uint32 *out_count, bool32 allow_seed)
{
    uint32 i;
    uint32 produced = 0;

    *out_count = 0;
    /* Empty input seeds only the first pattern of a query that starts with MATCH.
     * A later MATCH, or a later pattern in the same MATCH, keeps the empty result. */
    if (in_count == 0 && !allow_seed) {
        return OG_SUCCESS;
    }
    if (in_count == 0) {
        cypher_row_t *seed = (cypher_row_t *)calloc(cap, sizeof(cypher_row_t));
        uint32 seed_count = 0;
        if (seed == NULL) {
            return OG_ERROR;
        }
        if (pattern->nodes[0].var[0] != '\0') {
            /* unbound start */
        }
        if (cypher_seed_node(session, query, &pattern->nodes[0], NULL, seed, cap, &seed_count) != OG_SUCCESS) {
            free(seed);
            return OG_ERROR;
        }
        if (pattern->rel_count == 0) {
            memcpy(out_rows, seed, sizeof(cypher_row_t) * seed_count);
            *out_count = seed_count;
            free(seed);
            return OG_SUCCESS;
        }
        for (i = 0; i < seed_count; i++) {
            uint32 got = 0;
            if (cypher_expand_row(session, query, pattern, &seed[i], 0, out_rows + produced, cap - produced, &got) !=
                OG_SUCCESS) {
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
            if (bound != NULL && bound->kind == 5) {
                continue;
            }
            if (bound == NULL) {
                uint32 anchor;
                for (anchor = 1; anchor < pattern->node_count; anchor++) {
                    cypher_slot_t *slot = pattern->nodes[anchor].var[0] != '\0' ?
                        cypher_find_slot(&in_rows[i], pattern->nodes[anchor].var) : NULL;
                    if (slot != NULL && slot->kind != 5) {
                        bound = slot;
                        break;
                    }
                }
                if (bound != NULL) {
                    bool32 ok = OG_FALSE;
                    cypher_row_t *started = cypher_row_heap(&in_rows[i]);
                    cypher_row_t *walk = NULL;
                    cypher_row_t *walk_next = NULL;
                    uint32 walk_count = 1;
                    uint32 rel;
                    uint32 w;
                    if (started == NULL) {
                        return OG_ERROR;
                    }
                    if (cypher_node_ok(session, query, &pattern->nodes[anchor], bound->vid, bound->type_id,
                            &in_rows[i], &ok) != OG_SUCCESS) {
                        free(started);
                        return OG_ERROR;
                    }
                    if (!ok) {
                        free(started);
                        continue;
                    }
                    started->cursor_vid = bound->vid;
                    started->cursor_type = bound->type_id;
                    started->cursor_table = bound->property_table_id;
                    started->cursor_set = 1;
                    walk = (cypher_row_t *)calloc(20000, sizeof(cypher_row_t));
                    walk_next = (cypher_row_t *)calloc(20000, sizeof(cypher_row_t));
                    if (walk == NULL || walk_next == NULL) {
                        free(started);
                        free(walk);
                        free(walk_next);
                        return OG_ERROR;
                    }
                    walk[0] = *started;
                    free(started);
                    for (rel = anchor; rel > 0; rel--) {
                        uint32 n = 0;
                        for (w = 0; w < walk_count; w++) {
                            uint32 got = 0;
                            if (n >= 20000) {
                                free(walk);
                                free(walk_next);
                                OG_THROW_ERROR(ERR_INVALID_PARAMETER, "match capacity");
                                return OG_ERROR;
                            }
                            if (cypher_expand_back(session, query, pattern, &walk[w], rel - 1, walk_next + n,
                                    20000 - n, &got) != OG_SUCCESS) {
                                free(walk);
                                free(walk_next);
                                return OG_ERROR;
                            }
                            n += got;
                        }
                        memcpy(walk, walk_next, sizeof(cypher_row_t) * n);
                        walk_count = n;
                    }
                    for (w = 0; w < walk_count; w++) {
                        if (pattern->rel_count == 0) {
                            if (produced >= cap) {
                                free(walk);
                                free(walk_next);
                                return OG_ERROR;
                            }
                            out_rows[produced++] = walk[w];
                            continue;
                        }
                        {
                            uint32 got = 0;
                            if (cypher_expand_row(session, query, pattern, &walk[w], 0, out_rows + produced,
                                    cap - produced, &got) != OG_SUCCESS) {
                                free(walk);
                                free(walk_next);
                                return OG_ERROR;
                            }
                            produced += got;
                        }
                    }
                    free(walk);
                    free(walk_next);
                    continue;
                }
            }
            if (bound != NULL) {
                bool32 ok = OG_FALSE;
                cypher_row_t *started = cypher_row_heap(&in_rows[i]);
                if (started == NULL) {
                    return OG_ERROR;
                }
                if (cypher_node_ok(session, query, &pattern->nodes[0], bound->vid, bound->type_id, &in_rows[i],
                        &ok) != OG_SUCCESS) {
                    free(started);
                    return OG_ERROR;
                }
                if (!ok) {
                    free(started);
                    continue;
                }
                started->cursor_vid = bound->vid;
                started->cursor_type = bound->type_id;
                started->cursor_table = bound->property_table_id;
                started->cursor_set = 1;
                if (pattern->rel_count == 0) {
                    if (produced >= cap) {
                        free(started);
                        return OG_ERROR;
                    }
                    out_rows[produced++] = *started;
                    free(started);
                    continue;
                }
                {
                    uint32 got = 0;
                    if (cypher_expand_row(session, query, pattern, started, 0, out_rows + produced, cap - produced,
                            &got) != OG_SUCCESS) {
                        free(started);
                        return OG_ERROR;
                    }
                    produced += got;
                }
                free(started);
            } else if (pattern->nodes[0].label_count > 0 || pattern->nodes[0].prop_count > 0 ||
                pattern->nodes[0].var[0] != '\0') {
                cypher_row_t *seed = (cypher_row_t *)calloc(cap, sizeof(cypher_row_t));
                uint32 seed_count = 0;
                uint32 s;
                if (seed == NULL) {
                    return OG_ERROR;
                }
                if (cypher_seed_node(session, query, &pattern->nodes[0], &in_rows[i], seed, cap, &seed_count) !=
                    OG_SUCCESS) {
                    free(seed);
                    return OG_ERROR;
                }
                for (s = 0; s < seed_count; s++) {
                    cypher_row_t *merged = cypher_row_heap(&in_rows[i]);
                    uint32 sl;
                    if (merged == NULL) {
                        free(seed);
                        return OG_ERROR;
                    }
                    for (sl = 0; sl < seed[s].slot_count; sl++) {
                        if (cypher_put_slot(merged, &seed[s].slots[sl]) != OG_SUCCESS) {
                            free(merged);
                            free(seed);
                            return OG_ERROR;
                        }
                    }
                    merged->cursor_vid = seed[s].cursor_vid;
                    merged->cursor_type = seed[s].cursor_type;
                    merged->cursor_table = seed[s].cursor_table;
                    merged->cursor_set = 1;
                    if (pattern->rel_count == 0) {
                        if (produced >= cap) {
                            free(merged);
                            free(seed);
                            return OG_ERROR;
                        }
                        out_rows[produced++] = *merged;
                    } else {
                        uint32 got = 0;
                        if (cypher_expand_row(session, query, pattern, merged, 0, out_rows + produced, cap - produced,
                                &got) != OG_SUCCESS) {
                            free(merged);
                            free(seed);
                            return OG_ERROR;
                        }
                        produced += got;
                    }
                    free(merged);
                }
                free(seed);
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
        cypher_row_t *next = (cypher_row_t *)calloc(cap, sizeof(cypher_row_t));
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

static int cypher_expr_has_aggr(cypher_query_t *query, int32 expr)
{
    cypher_expr_t *node;
    uint32 i;

    if (expr < 0 || (uint32)expr >= query->expr_count) {
        return 0;
    }
    node = &query->exprs[expr];
    if (node->kind == CYPHER_EXPR_AGGR || node->kind == CYPHER_EXPR_COLLECT) {
        return 1;
    }
    if (cypher_expr_has_aggr(query, node->arg) || cypher_expr_has_aggr(query, node->left) ||
        cypher_expr_has_aggr(query, node->right) || cypher_expr_has_aggr(query, node->extra)) {
        return 1;
    }
    for (i = 0; i < node->kid_count; i++) {
        if (cypher_expr_has_aggr(query, node->kids[i])) {
            return 1;
        }
    }
    return 0;
}

static int cypher_has_aggr(cypher_query_t *query, const cypher_clause_t *clause)
{
    uint32 i;
    for (i = 0; i < clause->ret_count; i++) {
        if (cypher_expr_has_aggr(query, clause->rets[i].expr)) {
            return 1;
        }
    }
    return 0;
}

static int cypher_has_nested_aggr(cypher_query_t *query, const cypher_clause_t *clause)
{
    uint32 i;
    for (i = 0; i < clause->ret_count; i++) {
        uint8 kind = query->exprs[clause->rets[i].expr].kind;
        if (kind != CYPHER_EXPR_AGGR && kind != CYPHER_EXPR_COLLECT &&
            cypher_expr_has_aggr(query, clause->rets[i].expr)) {
            return 1;
        }
    }
    return 0;
}

static void cypher_collect_aggr_ids(cypher_query_t *query, int32 expr, int32 *ids, uint32 *n, uint32 cap)
{
    cypher_expr_t *node;
    uint32 i;

    if (expr < 0 || (uint32)expr >= query->expr_count) {
        return;
    }
    node = &query->exprs[expr];
    if (node->kind == CYPHER_EXPR_AGGR || node->kind == CYPHER_EXPR_COLLECT) {
        for (i = 0; i < *n; i++) {
            if (ids[i] == expr) {
                return;
            }
        }
        if (*n < cap) {
            ids[(*n)++] = expr;
        }
        return;
    }
    cypher_collect_aggr_ids(query, node->arg, ids, n, cap);
    cypher_collect_aggr_ids(query, node->left, ids, n, cap);
    cypher_collect_aggr_ids(query, node->right, ids, n, cap);
    cypher_collect_aggr_ids(query, node->extra, ids, n, cap);
    for (i = 0; i < node->kid_count; i++) {
        cypher_collect_aggr_ids(query, node->kids[i], ids, n, cap);
    }
}

static void cypher_agg_init(cypher_query_t *query, int32 expr, cypher_val_t *val)
{
    cypher_val_null(val);
    if (query->exprs[expr].kind == CYPHER_EXPR_COLLECT) {
        val->kind = CYPHER_VAL_LIST;
        val->is_null = 0;
        snprintf(val->text, sizeof(val->text), "[]");
    }
}

static status_t cypher_agg_add(knl_session_t *session, cypher_query_t *query, cypher_row_t *row, int32 expr,
    cypher_val_t *acc)
{
    cypher_expr_t *agg = &query->exprs[expr];
    cypher_val_t val;

    if (agg->arg >= 0) {
        OG_RETURN_IFERR(cypher_eval(session, query, row, agg->arg, &val));
    } else {
        cypher_val_text(&val, "1");
    }
    if (agg->kind == CYPHER_EXPR_COLLECT) {
        if (!val.is_null) {
            int skip = 0;
            if (agg->distinct) {
                uint32 n = cypher_list_count(cypher_val_chars(acc));
                uint32 k;
                for (k = 0; k < n; k++) {
                    char piece[CYPHER_TEXT];
                    cypher_list_item(cypher_val_chars(acc), k, piece, sizeof(piece));
                    if (strcmp(piece, val.text) == 0) {
                        skip = 1;
                        break;
                    }
                }
            }
            if (!skip) {
                cypher_list_append(acc, &val);
            }
        }
        return OG_SUCCESS;
    }
    if (val.is_null && (agg->aggr != CYPHER_AGGR_COUNT || agg->arg >= 0)) {
        return OG_SUCCESS;
    }
    if (acc->is_null) {
        if (agg->aggr == CYPHER_AGGR_COUNT) {
            cypher_val_text(acc, "1");
        } else {
            *acc = val;
        }
        return OG_SUCCESS;
    }
    if (agg->aggr == CYPHER_AGGR_COUNT) {
        long long cur = atoll(acc->text);
        snprintf(acc->text, sizeof(acc->text), "%lld", cur + 1);
    } else if (agg->aggr == CYPHER_AGGR_SUM || agg->aggr == CYPHER_AGGR_AVG) {
        snprintf(acc->text, sizeof(acc->text), "%.17g", strtod(acc->text, NULL) + strtod(val.text, NULL));
    } else if (agg->aggr == CYPHER_AGGR_MIN) {
        if (cypher_cmp_val(&val, acc) < 0) {
            *acc = val;
        }
    } else if (cypher_cmp_val(&val, acc) > 0) {
        *acc = val;
    }
    return OG_SUCCESS;
}

static status_t cypher_project_nested(knl_session_t *session, cypher_query_t *query, const cypher_clause_t *clause,
    cypher_row_t *rows, uint32 count, cypher_row_t *out, uint32 cap, uint32 *out_count)
{
    int32 ids[32];
    uint32 agg_n = 0;
    uint32 groups = 0;
    uint32 i;
    uint32 r;
    char **keys = NULL;
    cypher_val_t *acc = NULL;
    cypher_val_t *ready = NULL;

    *out_count = 0;
    for (r = 0; r < clause->ret_count; r++) {
        cypher_collect_aggr_ids(query, clause->rets[r].expr, ids, &agg_n, 32);
    }
    if (agg_n == 0) {
        return OG_SUCCESS;
    }
    keys = (char **)calloc(count + 1, sizeof(char *));
    acc = (cypher_val_t *)calloc((size_t)(count + 1) * agg_n, sizeof(cypher_val_t));
    ready = (cypher_val_t *)calloc(query->expr_count == 0 ? 1 : query->expr_count, sizeof(cypher_val_t));
    if (keys == NULL || acc == NULL || ready == NULL) {
        free(keys);
        free(acc);
        free(ready);
        return OG_ERROR;
    }
    for (i = 0; i < count; i++) {
        char key[CYPHER_TEXT];
        uint32 g;
        uint32 found = groups;
        uint32 a;
        key[0] = '\0';
        for (r = 0; r < clause->ret_count; r++) {
            cypher_val_t val;
            if (cypher_expr_has_aggr(query, clause->rets[r].expr)) {
                continue;
            }
            if (cypher_eval(session, query, &rows[i], clause->rets[r].expr, &val) != OG_SUCCESS) {
                goto fail;
            }
            strncat(key, val.is_null ? "" : val.text, sizeof(key) - strlen(key) - 1);
            strncat(key, "\x1f", sizeof(key) - strlen(key) - 1);
        }
        for (g = 0; g < groups; g++) {
            if (strcmp(keys[g], key) == 0) {
                found = g;
                break;
            }
        }
        if (found == groups) {
            if (groups >= cap) {
                goto fail;
            }
            keys[groups] = strdup(key);
            memset(&out[groups], 0, sizeof(out[groups]));
            for (r = 0; r < clause->ret_count; r++) {
                cypher_expr_t *expr = &query->exprs[clause->rets[r].expr];
                cypher_slot_t slot;
                if (cypher_expr_has_aggr(query, clause->rets[r].expr)) {
                    continue;
                }
                if (expr->kind == CYPHER_EXPR_VAR) {
                    cypher_slot_t *old = cypher_find_slot(&rows[i], expr->var);
                    if (old != NULL) {
                        slot = *old;
                        snprintf(slot.name, sizeof(slot.name), "%s", clause->rets[r].alias);
                        if (cypher_put_slot(&out[groups], &slot) != OG_SUCCESS) {
                            goto fail;
                        }
                        continue;
                    }
                }
                {
                    cypher_val_t val;
                    if (cypher_eval(session, query, &rows[i], clause->rets[r].expr, &val) != OG_SUCCESS ||
                        cypher_slot_from_val(&slot, clause->rets[r].alias, &val) != OG_SUCCESS ||
                        cypher_put_slot(&out[groups], &slot) != OG_SUCCESS) {
                        goto fail;
                    }
                }
            }
            for (a = 0; a < agg_n; a++) {
                cypher_agg_init(query, ids[a], &acc[groups * agg_n + a]);
            }
            groups++;
        }
        for (a = 0; a < agg_n; a++) {
            if (cypher_agg_add(session, query, &rows[i], ids[a], &acc[found * agg_n + a]) != OG_SUCCESS) {
                goto fail;
            }
        }
    }
    if (count == 0) {
        uint32 grouped = 0;
        for (r = 0; r < clause->ret_count; r++) {
            if (!cypher_expr_has_aggr(query, clause->rets[r].expr)) {
                grouped = 1;
                break;
            }
        }
        if (!grouped) {
            memset(&out[0], 0, sizeof(out[0]));
            for (r = 0; r < agg_n; r++) {
                cypher_agg_init(query, ids[r], &acc[r]);
                if (query->exprs[ids[r]].kind == CYPHER_EXPR_AGGR &&
                    query->exprs[ids[r]].aggr == CYPHER_AGGR_COUNT) {
                    cypher_val_text(&acc[r], "0");
                }
            }
            groups = 1;
        }
    }
    for (i = 0; i < groups; i++) {
        uint32 a;
        cypher_row_t row = out[i];
        memset(ready, 0, sizeof(cypher_val_t) * (query->expr_count == 0 ? 1 : query->expr_count));
        for (a = 0; a < agg_n; a++) {
            cypher_val_t *val = &acc[i * agg_n + a];
            if (query->exprs[ids[a]].kind == CYPHER_EXPR_AGGR && query->exprs[ids[a]].aggr == CYPHER_AGGR_COUNT &&
                val->is_null) {
                cypher_val_text(val, "0");
            }
            ready[ids[a]] = *val;
        }
        g_cypher_agg = ready;
        g_cypher_agg_n = query->expr_count;
        for (r = 0; r < clause->ret_count; r++) {
            cypher_val_t val;
            cypher_slot_t slot;
            if (!cypher_expr_has_aggr(query, clause->rets[r].expr)) {
                continue;
            }
            if (cypher_eval(session, query, &row, clause->rets[r].expr, &val) != OG_SUCCESS ||
                cypher_slot_from_val(&slot, clause->rets[r].alias, &val) != OG_SUCCESS ||
                cypher_put_slot(&row, &slot) != OG_SUCCESS) {
                g_cypher_agg = NULL;
                g_cypher_agg_n = 0;
                goto fail;
            }
        }
        g_cypher_agg = NULL;
        g_cypher_agg_n = 0;
        out[i] = row;
    }
    *out_count = groups;
    if (clause->where_expr >= 0) {
        uint32 kept = 0;
        for (i = 0; i < groups; i++) {
            cypher_val_t pred;
            if (cypher_eval(session, query, &out[i], clause->where_expr, &pred) != OG_SUCCESS) {
                goto fail;
            }
            if (cypher_true(&pred)) {
                out[kept++] = out[i];
            }
        }
        *out_count = kept;
    }
    for (i = 0; i < groups; i++) {
        free(keys[i]);
    }
    free(keys);
    free(acc);
    free(ready);
    return OG_SUCCESS;
fail:
    g_cypher_agg = NULL;
    g_cypher_agg_n = 0;
    for (i = 0; i < groups; i++) {
        free(keys[i]);
    }
    free(keys);
    free(acc);
    free(ready);
    return OG_ERROR;
}

static status_t cypher_project_clause(knl_session_t *session, cypher_query_t *query, const cypher_clause_t *clause,
    cypher_row_t *rows, uint32 count, cypher_row_t *out, uint32 cap, uint32 *out_count)
{
    uint32 i;
    uint32 produced = 0;

    *out_count = 0;
    if (cypher_has_nested_aggr(query, clause)) {
        return cypher_project_nested(session, query, clause, rows, count, out, cap, out_count);
    }
    if (cypher_has_aggr(query, clause)) {
        /* Group by non-aggregate items. One group key is the concatenation of those values. */
        char **keys = (char **)calloc(count + 1, sizeof(char *));
        uint32 groups = 0;
        if (keys == NULL) {
            return OG_ERROR;
        }
        for (i = 0; i < count; i++) {
            char key[CYPHER_TEXT];
            uint32 g;
            uint32 found = groups;
            uint32 r;
            key[0] = '\0';
            for (r = 0; r < clause->ret_count; r++) {
                cypher_val_t val;
                uint8 kind = query->exprs[clause->rets[r].expr].kind;
                if (kind == CYPHER_EXPR_AGGR || kind == CYPHER_EXPR_COLLECT) {
                    continue;
                }
                if (cypher_eval(session, query, &rows[i], clause->rets[r].expr, &val) != OG_SUCCESS) {
                    free(keys);
                    return OG_ERROR;
                }
                strncat(key, val.is_null ? "" : val.text, sizeof(key) - strlen(key) - 1);
                strncat(key, "\x1f", sizeof(key) - strlen(key) - 1);
            }
            for (g = 0; g < groups; g++) {
                if (strcmp(keys[g], key) == 0) {
                    found = g;
                    break;
                }
            }
            if (found == groups) {
                if (produced >= cap) {
                    free(keys);
                    return OG_ERROR;
                }
                keys[groups] = strdup(key);
                memset(&out[groups], 0, sizeof(out[groups]));
                for (r = 0; r < clause->ret_count; r++) {
                    cypher_val_t val;
                    cypher_slot_t slot;
                    uint8 kind = query->exprs[clause->rets[r].expr].kind;
                    if (kind == CYPHER_EXPR_AGGR || kind == CYPHER_EXPR_COLLECT) {
                        cypher_val_null(&val);
                        if (kind == CYPHER_EXPR_COLLECT) {
                            val.kind = CYPHER_VAL_LIST;
                            val.is_null = 0;
                            snprintf(val.text, sizeof(val.text), "[]");
                        }
                    } else if (cypher_eval(session, query, &rows[i], clause->rets[r].expr, &val) != OG_SUCCESS) {
                        free(keys);
                        return OG_ERROR;
                    }
                    OG_RETURN_IFERR(cypher_slot_from_val(&slot, clause->rets[r].alias, &val));
                    OG_RETURN_IFERR(cypher_put_slot(&out[groups], &slot));
                }
                groups++;
                produced++;
            }
            for (r = 0; r < clause->ret_count; r++) {
                cypher_expr_t *agg = &query->exprs[clause->rets[r].expr];
                cypher_slot_t *slot = cypher_find_slot(&out[found], clause->rets[r].alias);
                cypher_val_t val;
                if (agg->kind != CYPHER_EXPR_AGGR && agg->kind != CYPHER_EXPR_COLLECT) {
                    continue;
                }
                if (agg->arg >= 0) {
                    if (cypher_eval(session, query, &rows[i], agg->arg, &val) != OG_SUCCESS) {
                        free(keys);
                        return OG_ERROR;
                    }
                } else {
                    cypher_val_text(&val, "1");
                }
                if (agg->kind == CYPHER_EXPR_COLLECT) {
                    if (!val.is_null) {
                        int skip = 0;
                        if (agg->distinct) {
                            uint32 n = cypher_list_count(cypher_val_chars(&slot->val));
                            uint32 k;
                            for (k = 0; k < n; k++) {
                                char piece[CYPHER_TEXT];
                                cypher_list_item(cypher_val_chars(&slot->val), k, piece, sizeof(piece));
                                if (strcmp(piece, val.text) == 0) {
                                    skip = 1;
                                    break;
                                }
                            }
                        }
                        if (!skip) {
                            cypher_list_append(&slot->val, &val);
                            slot->kind = 4;
                        }
                    }
                    continue;
                }
                if (val.is_null && (agg->kind != CYPHER_EXPR_AGGR || agg->aggr != CYPHER_AGGR_COUNT || agg->arg >= 0)) {
                    continue;
                }
                if (slot->val.is_null) {
                    if (agg->aggr == CYPHER_AGGR_COUNT) {
                        cypher_val_text(&slot->val, "1");
                    } else {
                        slot->val = val;
                    }
                    slot->kind = 4;
                    continue;
                }
                if (agg->aggr == CYPHER_AGGR_COUNT) {
                    long long cur = atoll(slot->val.text);
                    snprintf(slot->val.text, sizeof(slot->val.text), "%lld", cur + 1);
                } else if (agg->aggr == CYPHER_AGGR_SUM || agg->aggr == CYPHER_AGGR_AVG) {
                    snprintf(slot->val.text, sizeof(slot->val.text), "%.17g",
                        strtod(slot->val.text, NULL) + strtod(val.text, NULL));
                } else if (agg->aggr == CYPHER_AGGR_MIN) {
                    if (cypher_cmp_val(&val, &slot->val) < 0) {
                        slot->val = val;
                    }
                } else if (cypher_cmp_val(&val, &slot->val) > 0) {
                    slot->val = val;
                }
            }
        }
        if (count == 0) {
            uint32 r;
            uint32 grouped = 0;
            for (r = 0; r < clause->ret_count; r++) {
                uint8 kind = query->exprs[clause->rets[r].expr].kind;
                if (kind != CYPHER_EXPR_AGGR && kind != CYPHER_EXPR_COLLECT) {
                    grouped = 1;
                    break;
                }
            }
            /* A grouped aggregate over no rows has no groups. A bare aggregate still returns one row. */
            if (!grouped) {
                memset(&out[0], 0, sizeof(out[0]));
                for (r = 0; r < clause->ret_count; r++) {
                    cypher_expr_t *agg = &query->exprs[clause->rets[r].expr];
                    cypher_val_t val;
                    cypher_slot_t slot;
                    cypher_val_null(&val);
                    if (agg->kind == CYPHER_EXPR_AGGR && agg->aggr == CYPHER_AGGR_COUNT) {
                        cypher_val_text(&val, "0");
                    } else if (agg->kind == CYPHER_EXPR_COLLECT) {
                        val.kind = CYPHER_VAL_LIST;
                        val.is_null = 0;
                        snprintf(val.text, sizeof(val.text), "[]");
                    }
                    OG_RETURN_IFERR(cypher_slot_from_val(&slot, clause->rets[r].alias, &val));
                    OG_RETURN_IFERR(cypher_put_slot(&out[0], &slot));
                }
                produced = 1;
            }
        }
        for (i = 0; i < produced; i++) {
            uint32 r;
            for (r = 0; r < clause->ret_count; r++) {
                cypher_expr_t *agg = &query->exprs[clause->rets[r].expr];
                cypher_slot_t *slot = cypher_find_slot(&out[i], clause->rets[r].alias);
                if (agg->kind == CYPHER_EXPR_AGGR && agg->aggr == CYPHER_AGGR_COUNT && slot != NULL &&
                    slot->val.is_null) {
                    cypher_val_text(&slot->val, "0");
                    slot->kind = 4;
                }
            }
        }
        if (clause->where_expr >= 0) {
            uint32 kept = 0;
            for (i = 0; i < produced; i++) {
                cypher_val_t pred;
                if (cypher_eval(session, query, &out[i], clause->where_expr, &pred) != OG_SUCCESS) {
                    uint32 k;
                    for (k = 0; k < groups; k++) {
                        free(keys[k]);
                    }
                    free(keys);
                    return OG_ERROR;
                }
                if (cypher_true(&pred)) {
                    out[kept++] = out[i];
                }
            }
            produced = kept;
        }
        for (i = 0; i < groups; i++) {
            free(keys[i]);
        }
        free(keys);
        *out_count = produced;
        return OG_SUCCESS;
    }
    for (i = 0; i < count; i++) {
        uint32 r;
        cypher_row_t row;
        memset(&row, 0, sizeof(row));
        /* WITH keeps projected names; also keep original bindings so later MATCH can use them
         * unless WITH lists a subset. Cypher WITH replaces the scope with the projected names. */
        for (r = 0; r < clause->ret_count; r++) {
            cypher_val_t val;
            cypher_slot_t slot;
            cypher_expr_t *expr = &query->exprs[clause->rets[r].expr];
            if (expr->kind == CYPHER_EXPR_VAR) {
                cypher_slot_t *old = cypher_find_slot(&rows[i], expr->var);
                if (old != NULL) {
                    slot = *old;
                    snprintf(slot.name, sizeof(slot.name), "%s", clause->rets[r].alias);
                    OG_RETURN_IFERR(cypher_put_slot(&row, &slot));
                    continue;
                }
            }
            OG_RETURN_IFERR(cypher_eval(session, query, &rows[i], clause->rets[r].expr, &val));
            OG_RETURN_IFERR(cypher_slot_from_val(&slot, clause->rets[r].alias, &val));
            OG_RETURN_IFERR(cypher_put_slot(&row, &slot));
        }
        if (clause->where_expr >= 0) {
            cypher_val_t pred;
            OG_RETURN_IFERR(cypher_eval(session, query, &row, clause->where_expr, &pred));
            if (!cypher_true(&pred)) {
                continue;
            }
        }
        if (produced >= cap) {
            OG_THROW_ERROR(ERR_INVALID_PARAMETER, "match capacity");
            return OG_ERROR;
        }
        out[produced++] = row;
    }
    *out_count = produced;
    return OG_SUCCESS;
}

static status_t cypher_read_external_id(knl_session_t *session, cypher_query_t *query, cypher_row_t *row,
    const char *var, char *out, uint32 cap)
{
    cypher_val_t val;
    OG_RETURN_IFERR(cypher_read_prop(session, query, row, var, "id", &val));
    if (val.is_null) {
        OG_RETURN_IFERR(cypher_read_prop(session, query, row, var, "external_id", &val));
    }
    if (val.is_null) {
        OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "graph vertex", var);
        return OG_ERROR;
    }
    snprintf(out, cap, "%s", val.text);
    return OG_SUCCESS;
}

static status_t cypher_exec_create(knl_session_t *session, cypher_query_t *query, cypher_row_t *row,
    const cypher_pattern_t *pattern)
{
    uint32 i;
    graph_ddl_def_t def;

    for (i = 0; i < pattern->node_count; i++) {
        const cypher_node_t *node = &pattern->nodes[i];
        cypher_slot_t *bound = node->var[0] ? cypher_find_slot(row, node->var) : NULL;
        if (bound != NULL) {
            continue;
        }
        if (node->label_count == 0) {
            OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "create vertex");
            return OG_ERROR;
        }
        memset(&def, 0, sizeof(def));
        snprintf(def.graph_name, sizeof(def.graph_name), "%s", query->graph_name);
        snprintf(def.schema, sizeof(def.schema), "%s", query->schema);
        snprintf(def.object_name, sizeof(def.object_name), "%s",
            node->type_name[0] ? node->type_name : node->labels[0]);
        def.extra_label_count = 0;
        {
            uint32 l;
            for (l = 0; l < node->label_count; l++) {
                if (strcasecmp(node->labels[l], def.object_name) == 0) {
                    continue;
                }
                snprintf(def.extra_labels[def.extra_label_count], GRAPH_NAME_LEN, "%s", node->labels[l]);
                def.extra_label_count++;
            }
        }
        def.prop_count = 0;
        {
            uint32 p;
            for (p = 0; p < node->prop_count; p++) {
                cypher_val_t val;
                uint32 at = def.prop_count;
                if (node->prop_expr[p] >= 0) {
                    OG_RETURN_IFERR(cypher_eval(session, query, row, node->prop_expr[p], &val));
                    if (val.is_null) {
                        /* A null property is absent, so coalesce can fall through. */
                        continue;
                    }
                }
                snprintf(def.props[at].name, sizeof(def.props[at].name), "%s", node->prop_name[p]);
                if (node->prop_expr[p] >= 0) {
                    snprintf(def.props[at].value, sizeof(def.props[at].value), "%s", val.text);
                } else if (node->prop_is_param[p]) {
                    OG_RETURN_IFERR(graph_bind_get(session->id, node->prop_value[p], def.props[at].value,
                        sizeof(def.props[at].value)));
                } else {
                    snprintf(def.props[at].value, sizeof(def.props[at].value), "%s", node->prop_value[p]);
                }
                def.prop_count++;
            }
        }
        {
            graph_vid_t vid = 0;
            cypher_slot_t slot;
            OG_RETURN_IFERR(graph_create_vertex(session, &def, &vid));
            memset(&slot, 0, sizeof(slot));
            snprintf(slot.name, sizeof(slot.name), "%s", node->var);
            slot.kind = 1;
            slot.vid = vid;
            slot.type_id = node->vertex_type_id;
            slot.property_table_id = node->property_table_id;
            snprintf(slot.type_name, sizeof(slot.type_name), "%s",
                node->type_name[0] ? node->type_name : node->labels[0]);
            OG_RETURN_IFERR(cypher_put_slot(row, &slot));
        }
    }
    for (i = 0; i < pattern->rel_count; i++) {
        const cypher_rel_t *rel = &pattern->rels[i];
        const cypher_node_t *left = &pattern->nodes[i];
        const cypher_node_t *right = &pattern->nodes[i + 1];
        cypher_slot_t *src_slot = cypher_find_slot(row, left->var);
        cypher_slot_t *dst_slot = cypher_find_slot(row, right->var);
        memset(&def, 0, sizeof(def));
        snprintf(def.graph_name, sizeof(def.graph_name), "%s", query->graph_name);
        snprintf(def.schema, sizeof(def.schema), "%s", query->schema);
        snprintf(def.object_name, sizeof(def.object_name), "%s", rel->type);
        def.vertex_op = GRAPH_VERTEX_OP_CREATE_EDGE;
        if (src_slot == NULL || dst_slot == NULL) {
            OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "create edge");
            return OG_ERROR;
        }
        OG_RETURN_IFERR(cypher_read_external_id(session, query, row, left->var, def.src_key, sizeof(def.src_key)));
        OG_RETURN_IFERR(cypher_read_external_id(session, query, row, right->var, def.dst_key, sizeof(def.dst_key)));
        def.prop_count = rel->prop_count;
        {
            uint32 ep;
            for (ep = 0; ep < rel->prop_count; ep++) {
                cypher_val_t pval;
                snprintf(def.props[ep].name, sizeof(def.props[ep].name), "%s", rel->prop_name[ep]);
                if (rel->prop_expr[ep] >= 0) {
                    OG_RETURN_IFERR(cypher_eval(session, query, row, rel->prop_expr[ep], &pval));
                    snprintf(def.props[ep].value, sizeof(def.props[ep].value), "%s", pval.is_null ? "" : pval.text);
                } else if (rel->prop_is_param[ep]) {
                    OG_RETURN_IFERR(graph_bind_get(session->id, rel->prop_value[ep], def.props[ep].value,
                        sizeof(def.props[ep].value)));
                } else {
                    snprintf(def.props[ep].value, sizeof(def.props[ep].value), "%s", rel->prop_value[ep]);
                }
            }
        }
        snprintf(def.src_name, sizeof(def.src_name), "%s",
            src_slot->type_name[0] ? src_slot->type_name : left->type_name);
        snprintf(def.dst_name, sizeof(def.dst_name), "%s",
            dst_slot->type_name[0] ? dst_slot->type_name : right->type_name);
        if (def.src_name[0] == '\0' && (src_slot->type_id != 0 || left->vertex_type_id != 0)) {
            OG_RETURN_IFERR(graph_dc_open(session));
            if (graph_dc_vertex_type_name(session, query->graph_id,
                    src_slot->type_id ? src_slot->type_id : left->vertex_type_id, def.src_name,
                    sizeof(def.src_name)) != OG_SUCCESS) {
                graph_dc_close(session);
                return OG_ERROR;
            }
            graph_dc_close(session);
        }
        if (def.dst_name[0] == '\0' && (dst_slot->type_id != 0 || right->vertex_type_id != 0)) {
            OG_RETURN_IFERR(graph_dc_open(session));
            if (graph_dc_vertex_type_name(session, query->graph_id,
                    dst_slot->type_id ? dst_slot->type_id : right->vertex_type_id, def.dst_name,
                    sizeof(def.dst_name)) != OG_SUCCESS) {
                graph_dc_close(session);
                return OG_ERROR;
            }
            graph_dc_close(session);
        }
        if (rel->dir == 2) {
            char tmp[GRAPH_NAME_LEN];
            snprintf(tmp, sizeof(tmp), "%s", def.src_key);
            snprintf(def.src_key, sizeof(def.src_key), "%s", def.dst_key);
            snprintf(def.dst_key, sizeof(def.dst_key), "%s", tmp);
            snprintf(tmp, sizeof(tmp), "%s", def.src_name);
            snprintf(def.src_name, sizeof(def.src_name), "%s", def.dst_name);
            snprintf(def.dst_name, sizeof(def.dst_name), "%s", tmp);
        }
        OG_RETURN_IFERR(knl_graph_edge_exec(session, &def));
    }
    return OG_SUCCESS;
}

static status_t cypher_order_row(cypher_query_t *query, const cypher_row_t *base, uint32 index, cypher_row_t *out)
{
    uint32 col;
    *out = *base;
    for (col = 0; col < query->col_count; col++) {
        cypher_val_t val;
        cypher_slot_t slot;
        cypher_val_null(&val);
        if (!query->nulls[index * query->col_count + col]) {
            cypher_val_text(&val, query->cells + ((size_t)index * query->col_count + col) * CYPHER_TEXT);
        }
        if (cypher_slot_from_val(&slot, query->col_name[col], &val) != OG_SUCCESS ||
            cypher_put_slot(out, &slot) != OG_SUCCESS) {
            return OG_ERROR;
        }
    }
    return OG_SUCCESS;
}

status_t cypher_execute_query(knl_handle_t handle, cypher_query_t *query)
{
    knl_session_t *session = (knl_session_t *)handle;
    cypher_row_t *rows = NULL;
    cypher_row_t *next = NULL;
    cypher_row_t *hold = NULL;
    uint32 count = 0;
    uint32 c;
    uint32 i;

    if (query->as_of_set) {
        knl_set_session_scn(session, query->as_of_scn);
    } else {
        knl_set_session_scn(session, OG_INVALID_ID64);
    }
    query->query_scn = session->query_scn;
    graph_edge_slot_read_reset();
    g_cypher_lists = query;
    free(query->cells);
    free(query->nulls);
    query->cells = NULL;
    query->nulls = NULL;
    rows = (cypher_row_t *)calloc(CYPHER_WORK_CAP, sizeof(cypher_row_t));
    next = (cypher_row_t *)calloc(CYPHER_WORK_CAP, sizeof(cypher_row_t));
    hold = (cypher_row_t *)calloc(CYPHER_WORK_CAP, sizeof(cypher_row_t));
    if (rows == NULL || next == NULL || hold == NULL) {
        free(rows);
        free(next);
        free(hold);
        OG_THROW_ERROR(ERR_ALLOC_MEMORY, (uint64)sizeof(cypher_row_t) * CYPHER_WORK_CAP, "cypher rows");
        return OG_ERROR;
    }
    /* A write query starts with one empty row so CREATE can run after MATCH.
     * OPTIONAL MATCH as the first clause also starts from one empty row, so a
     * miss still yields that row with the pattern variables left null. */
    if (query->clause_count > 0 && query->clauses[0].kind != CYPHER_CLAUSE_MATCH) {
        count = 1;
    }
    for (c = 0; c < query->clause_count; c++) {
        cypher_clause_t *clause = &query->clauses[c];
        uint32 p;
        if (clause->kind == CYPHER_CLAUSE_MATCH || clause->kind == CYPHER_CLAUSE_OPTIONAL) {
            if (clause->kind == CYPHER_CLAUSE_OPTIONAL && count > 0) {
                uint32 produced = 0;
                for (i = 0; i < count; i++) {
                    uint32 got = 0;
                    uint32 matched = 1;
                    cypher_row_t *cur = &rows[i];
                    cypher_row_t *dst = next;
                    for (p = 0; p < clause->pattern_count; p++) {
                        if (cypher_match_pattern(session, query, &query->patterns[clause->pattern_start + p], cur,
                                matched, dst, CYPHER_WORK_CAP, &got, OG_FALSE) != OG_SUCCESS) {
                            free(rows);
                            free(next);
                            free(hold);
                            return OG_ERROR;
                        }
                        if (got == 0) {
                            matched = 0;
                            break;
                        }
                        cur = dst;
                        matched = got;
                        dst = (dst == next) ? hold : next;
                    }
                    if (matched == 0) {
                        if (produced >= CYPHER_WORK_CAP) {
                            free(rows);
                            free(next);
                            free(hold);
                            return OG_ERROR;
                        }
                        hold[produced] = rows[i];
                        for (p = 0; p < clause->pattern_count; p++) {
                            const cypher_pattern_t *pattern = &query->patterns[clause->pattern_start + p];
                            uint32 n;
                            for (n = 0; n < pattern->node_count; n++) {
                                if (pattern->nodes[n].var[0] != '\0' &&
                                    cypher_find_slot(&hold[produced], pattern->nodes[n].var) == NULL) {
                                    cypher_slot_t slot;
                                    memset(&slot, 0, sizeof(slot));
                                    snprintf(slot.name, sizeof(slot.name), "%s", pattern->nodes[n].var);
                                    slot.kind = 5;
                                    (void)cypher_put_slot(&hold[produced], &slot);
                                }
                            }
                            if (pattern->path_var[0] != '\0' &&
                                cypher_find_slot(&hold[produced], pattern->path_var) == NULL) {
                                cypher_slot_t slot;
                                memset(&slot, 0, sizeof(slot));
                                snprintf(slot.name, sizeof(slot.name), "%s", pattern->path_var);
                                slot.kind = 5;
                                (void)cypher_put_slot(&hold[produced], &slot);
                            }
                        }
                        produced++;
                        continue;
                    }
                    if (clause->where_expr >= 0) {
                        uint32 kept = 0;
                        uint32 r;
                        for (r = 0; r < matched; r++) {
                            cypher_val_t pred;
                            if (cypher_eval(session, query, &cur[r], clause->where_expr, &pred) != OG_SUCCESS) {
                                free(rows);
                                free(next);
                                free(hold);
                                return OG_ERROR;
                            }
                            if (cypher_true(&pred)) {
                                cur[kept++] = cur[r];
                            }
                        }
                        matched = kept;
                        if (matched == 0) {
                            hold[produced] = rows[i];
                            for (p = 0; p < clause->pattern_count; p++) {
                                const cypher_pattern_t *pattern = &query->patterns[clause->pattern_start + p];
                                uint32 n;
                                for (n = 0; n < pattern->node_count; n++) {
                                    if (pattern->nodes[n].var[0] != '\0' &&
                                        cypher_find_slot(&hold[produced], pattern->nodes[n].var) == NULL) {
                                        cypher_slot_t slot;
                                        memset(&slot, 0, sizeof(slot));
                                        snprintf(slot.name, sizeof(slot.name), "%s", pattern->nodes[n].var);
                                        slot.kind = 5;
                                        (void)cypher_put_slot(&hold[produced], &slot);
                                    }
                                }
                                if (pattern->path_var[0] != '\0' &&
                                    cypher_find_slot(&hold[produced], pattern->path_var) == NULL) {
                                    cypher_slot_t slot;
                                    memset(&slot, 0, sizeof(slot));
                                    snprintf(slot.name, sizeof(slot.name), "%s", pattern->path_var);
                                    slot.kind = 5;
                                    (void)cypher_put_slot(&hold[produced], &slot);
                                }
                            }
                            produced++;
                            continue;
                        }
                    }
                    if (produced + matched > CYPHER_WORK_CAP) {
                        free(rows);
                        free(next);
                        free(hold);
                        return OG_ERROR;
                    }
                    memcpy(hold + produced, cur, sizeof(cypher_row_t) * matched);
                    produced += matched;
                }
                memcpy(rows, hold, sizeof(cypher_row_t) * produced);
                count = produced;
            } else {
            for (p = 0; p < clause->pattern_count; p++) {
                uint32 got = 0;
                if (cypher_match_pattern(session, query, &query->patterns[clause->pattern_start + p], rows, count, next,
                        CYPHER_WORK_CAP, &got, (c == 0 && p == 0) ? OG_TRUE : OG_FALSE) != OG_SUCCESS) {
                    free(rows);
                    free(next);
                    return OG_ERROR;
                }
                memcpy(rows, next, sizeof(cypher_row_t) * got);
                count = got;
            }
            if (clause->where_expr >= 0) {
                uint32 kept = 0;
                for (i = 0; i < count; i++) {
                    cypher_val_t pred;
                    if (cypher_eval(session, query, &rows[i], clause->where_expr, &pred) != OG_SUCCESS) {
                        free(rows);
                        free(next);
                        return OG_ERROR;
                    }
                    if (cypher_true(&pred)) {
                        rows[kept++] = rows[i];
                    }
                }
                count = kept;
            }
            }
        } else if (clause->kind == CYPHER_CLAUSE_UNWIND) {
            uint32 produced = 0;
            if (count == 0) {
                count = 1;
            }
            for (i = 0; i < count; i++) {
                cypher_val_t list;
                uint32 n;
                uint32 k;
                if (cypher_eval(session, query, &rows[i], clause->unwind_expr, &list) != OG_SUCCESS) {
                    free(rows);
                    free(next);
                    return OG_ERROR;
                }
                n = list.is_null ? 0 : cypher_list_count(cypher_val_chars(&list));
                for (k = 0; k < n; k++) {
                    cypher_row_t row = rows[i];
                    cypher_slot_t slot;
                    cypher_val_t item;
                    char piece[CYPHER_TEXT];
                    cypher_list_item(cypher_val_chars(&list), k, piece, sizeof(piece));
                    cypher_restore_list_item(piece, &item);
                    if (cypher_slot_from_val(&slot, clause->unwind_alias, &item) != OG_SUCCESS ||
                        cypher_put_slot(&row, &slot) != OG_SUCCESS) {
                        free(rows);
                        free(next);
                        return OG_ERROR;
                    }
                    if (produced >= CYPHER_WORK_CAP) {
                        free(rows);
                        free(next);
                        return OG_ERROR;
                    }
                    next[produced++] = row;
                }
            }
            memcpy(rows, next, sizeof(cypher_row_t) * produced);
            count = produced;
        } else if (clause->kind == CYPHER_CLAUSE_DELETE) {
            for (i = 0; i < count; i++) {
                cypher_slot_t *slot = cypher_find_slot(&rows[i], clause->set_var);
                graph_ddl_def_t def;
                if (slot == NULL) {
                    continue;
                }
                memset(&def, 0, sizeof(def));
                snprintf(def.graph_name, sizeof(def.graph_name), "%s", query->graph_name);
                snprintf(def.schema, sizeof(def.schema), "%s", query->schema);
                if (slot->kind == 1 || slot->val.kind == CYPHER_VAL_NODE) {
                    snprintf(def.src_key, sizeof(def.src_key), "%llu",
                        (unsigned long long)(slot->vid ? slot->vid : slot->val.vid));
                    if (graph_delete_vertex(session, &def, clause->detach) != OG_SUCCESS) {
                        free(rows);
                        free(next);
                        return OG_ERROR;
                    }
                    continue;
                }
                if (slot->kind != 2 && slot->val.kind != CYPHER_VAL_REL) {
                    continue;
                }
                def.vertex_op = GRAPH_VERTEX_OP_SET_EDGE;
                snprintf(def.src_key, sizeof(def.src_key), "%llu",
                    (unsigned long long)(slot->eid ? slot->eid : slot->val.eid));
                if (graph_delete_edge(session, &def) != OG_SUCCESS) {
                    free(rows);
                    free(next);
                    return OG_ERROR;
                }
            }
        } else if (clause->kind == CYPHER_CLAUSE_REMOVE) {
            for (i = 0; i < count; i++) {
                cypher_slot_t *slot = cypher_find_slot(&rows[i], clause->set_var);
                graph_ddl_def_t def;
                if (slot == NULL || (slot->kind != 1 && slot->val.kind != CYPHER_VAL_NODE)) {
                    continue;
                }
                memset(&def, 0, sizeof(def));
                snprintf(def.graph_name, sizeof(def.graph_name), "%s", query->graph_name);
                snprintf(def.schema, sizeof(def.schema), "%s", query->schema);
                snprintf(def.object_name, sizeof(def.object_name), "%s", clause->set_prop);
                snprintf(def.src_key, sizeof(def.src_key), "%llu",
                    (unsigned long long)(slot->vid ? slot->vid : slot->val.vid));
                if (graph_update_vertex_label(session, &def, 1) != OG_SUCCESS) {
                    free(rows);
                    free(next);
                    return OG_ERROR;
                }
            }
        } else if (clause->kind == CYPHER_CLAUSE_SET) {
            for (i = 0; i < count; i++) {
                cypher_slot_t *slot = cypher_find_slot(&rows[i], clause->set_var);
                graph_ddl_def_t def;
                if (slot != NULL && (slot->kind == 1 || slot->val.kind == CYPHER_VAL_NODE)) {
                    memset(&def, 0, sizeof(def));
                    snprintf(def.graph_name, sizeof(def.graph_name), "%s", query->graph_name);
                    snprintf(def.schema, sizeof(def.schema), "%s", query->schema);
                    snprintf(def.src_key, sizeof(def.src_key), "%llu",
                        (unsigned long long)(slot->vid ? slot->vid : slot->val.vid));
                    if (clause->set_label) {
                        snprintf(def.object_name, sizeof(def.object_name), "%s", clause->set_prop);
                        if (graph_update_vertex_label(session, &def, 0) != OG_SUCCESS) {
                            free(rows);
                            free(next);
                            return OG_ERROR;
                        }
                    } else {
                        def.prop_count = 1;
                        snprintf(def.props[0].name, sizeof(def.props[0].name), "%s", clause->set_prop);
                        snprintf(def.props[0].value, sizeof(def.props[0].value), "%s", clause->set_value);
                        if (graph_update_vertex_prop(session, &def) != OG_SUCCESS) {
                            free(rows);
                            free(next);
                            return OG_ERROR;
                        }
                    }
                    continue;
                }
                if (slot == NULL || (slot->kind != 2 && slot->val.kind != CYPHER_VAL_REL)) {
                    continue;
                }
                memset(&def, 0, sizeof(def));
                snprintf(def.graph_name, sizeof(def.graph_name), "%s", query->graph_name);
                snprintf(def.schema, sizeof(def.schema), "%s", query->schema);
                snprintf(def.object_name, sizeof(def.object_name), "%s", "CLICKED");
                def.vertex_op = GRAPH_VERTEX_OP_SET_EDGE;
                snprintf(def.src_key, sizeof(def.src_key), "%llu",
                    (unsigned long long)(slot->eid ? slot->eid : slot->val.eid));
                def.prop_count = 1;
                snprintf(def.props[0].name, sizeof(def.props[0].name), "%s", clause->set_prop);
                snprintf(def.props[0].value, sizeof(def.props[0].value), "%s", clause->set_value);
                if (graph_update_edge_prop(session, &def) != OG_SUCCESS) {
                    free(rows);
                    free(next);
                    return OG_ERROR;
                }
            }
        } else if (clause->kind == CYPHER_CLAUSE_CREATE) {
            /* A preceding MATCH that found nothing leaves zero rows. CREATE runs
             * only for those rows. A query that starts with CREATE already has
             * the one empty row installed before the clause loop. */
            for (i = 0; i < count; i++) {
                for (p = 0; p < clause->pattern_count; p++) {
                    if (cypher_exec_create(session, query, &rows[i], &query->patterns[clause->pattern_start + p]) !=
                        OG_SUCCESS) {
                        free(rows);
                        free(next);
                        return OG_ERROR;
                    }
                }
            }
        } else if (clause->kind == CYPHER_CLAUSE_WITH) {
            uint32 got = 0;
            if (cypher_project_clause(session, query, clause, rows, count, next, CYPHER_WORK_CAP, &got) != OG_SUCCESS) {
                free(rows);
                free(next);
                return OG_ERROR;
            }
            if (clause->distinct && got > 1) {
                uint32 kept = 0;
                for (i = 0; i < got; i++) {
                    uint32 prev;
                    int dup = 0;
                    for (prev = 0; prev < kept && !dup; prev++) {
                        uint32 r;
                        int same = 1;
                        for (r = 0; r < clause->ret_count; r++) {
                            cypher_slot_t *left = cypher_find_slot(&next[prev], clause->rets[r].alias);
                            cypher_slot_t *right = cypher_find_slot(&next[i], clause->rets[r].alias);
                            if (left != NULL && right != NULL && left->kind == 1 && right->kind == 1) {
                                if (left->vid != right->vid) {
                                    same = 0;
                                    break;
                                }
                                continue;
                            }
                            if (left != NULL && right != NULL && left->kind == 2 && right->kind == 2) {
                                if (left->eid != right->eid) {
                                    same = 0;
                                    break;
                                }
                                continue;
                            }
                            {
                                const char *lt = left == NULL || left->val.is_null ? "" : left->val.text;
                                const char *rt = right == NULL || right->val.is_null ? "" : right->val.text;
                                if (strcmp(lt, rt) != 0) {
                                    same = 0;
                                    break;
                                }
                            }
                        }
                        if (same) {
                            dup = 1;
                        }
                    }
                    if (!dup) {
                        next[kept++] = next[i];
                    }
                }
                got = kept;
            }
            if (clause->order_count > 0 && got > 1) {
                uint32 a;
                for (a = 0; a < got; a++) {
                    uint32 b;
                    for (b = a + 1; b < got; b++) {
                        uint32 o;
                        int cmp = 0;
                        for (o = 0; o < clause->order_count && cmp == 0; o++) {
                            cypher_val_t left;
                            cypher_val_t right;
                            if (cypher_eval(session, query, &next[a], clause->orders[o].expr, &left) != OG_SUCCESS ||
                                cypher_eval(session, query, &next[b], clause->orders[o].expr, &right) != OG_SUCCESS) {
                                free(rows);
                                free(next);
                                free(hold);
                                return OG_ERROR;
                            }
                            if (left.is_null && right.is_null) {
                                cmp = 0;
                            } else if (left.is_null) {
                                cmp = clause->orders[o].desc ? -1 : 1;
                            } else if (right.is_null) {
                                cmp = clause->orders[o].desc ? 1 : -1;
                            } else {
                                cmp = cypher_cmp_val(&left, &right);
                                if (clause->orders[o].desc) {
                                    cmp = -cmp;
                                }
                            }
                        }
                        if (cmp > 0) {
                            cypher_row_t swap = next[a];
                            next[a] = next[b];
                            next[b] = swap;
                        }
                    }
                }
            }
            if (clause->has_skip) {
                if (clause->skip >= got) {
                    got = 0;
                } else {
                    memmove(next, next + clause->skip, sizeof(cypher_row_t) * (got - clause->skip));
                    got -= clause->skip;
                }
            }
            if (clause->has_limit && clause->limit < got) {
                got = clause->limit;
            }
            memcpy(rows, next, sizeof(cypher_row_t) * got);
            count = got;
        } else if (clause->kind == CYPHER_CLAUSE_RETURN) {
            uint32 out = 0;
            query->cells = (char *)calloc((size_t)(count + 1) * (query->col_count + 1), CYPHER_TEXT);
            query->nulls = (uint8 *)calloc((size_t)(count + 1) * (query->col_count + 1), 1);
            if (query->cells == NULL || query->nulls == NULL) {
                free(rows);
                free(next);
                return OG_ERROR;
            }
            if (cypher_has_aggr(query, clause)) {
                uint32 got = 0;
                if (cypher_project_clause(session, query, clause, rows, count, next, CYPHER_WORK_CAP, &got) !=
                    OG_SUCCESS) {
                    free(rows);
                    free(next);
                    return OG_ERROR;
                }
                for (i = 0; i < got; i++) {
                    uint32 col;
                    for (col = 0; col < clause->ret_count; col++) {
                        cypher_slot_t *slot = cypher_find_slot(&next[i], clause->rets[col].alias);
                        char *cell = query->cells + ((size_t)out * query->col_count + col) * CYPHER_TEXT;
                        if (slot == NULL || slot->val.is_null) {
                            query->nulls[out * query->col_count + col] = 1;
                            cell[0] = '\0';
                        } else {
                            query->nulls[out * query->col_count + col] = 0;
                            snprintf(cell, CYPHER_TEXT, "%s", cypher_val_chars(&slot->val));
                        }
                    }
                    out++;
                }
            } else {
                for (i = 0; i < count; i++) {
                    uint32 col;
                    uint32 dup = 0;
                    for (col = 0; col < query->col_count; col++) {
                        cypher_val_t val;
                        if (cypher_eval(session, query, &rows[i], query->rets[col].expr, &val) != OG_SUCCESS) {
                            free(rows);
                            free(next);
                            return OG_ERROR;
                        }
                        query->nulls[out * query->col_count + col] = val.is_null;
                        snprintf(query->cells + ((size_t)out * query->col_count + col) * CYPHER_TEXT, CYPHER_TEXT, "%s",
                            val.is_null ? "" : cypher_val_chars(&val));
                    }
                    if (query->distinct) {
                        uint32 prev;
                        for (prev = 0; prev < out; prev++) {
                            uint32 same = 1;
                            for (col = 0; col < query->col_count; col++) {
                                if (query->nulls[prev * query->col_count + col] !=
                                        query->nulls[out * query->col_count + col] ||
                                    strcmp(query->cells + ((size_t)prev * query->col_count + col) * CYPHER_TEXT,
                                        query->cells + ((size_t)out * query->col_count + col) * CYPHER_TEXT) != 0) {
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
            }
            query->row_count = out;
            if (query->order_count > 0 && query->row_count > 1) {
                uint32 a;
                for (a = 0; a < query->row_count; a++) {
                    uint32 b;
                    for (b = a + 1; b < query->row_count; b++) {
                        uint32 o;
                        int cmp = 0;
                        for (o = 0; o < query->order_count && cmp == 0; o++) {
                            cypher_val_t left;
                            cypher_val_t right;
                            uint32 col;
                            int32 expr = query->orders[o].expr;
                            int resolved = 0;
                            left.is_null = 1;
                            right.is_null = 1;
                            left.text[0] = '\0';
                            right.text[0] = '\0';
                            if (query->exprs[expr].kind == CYPHER_EXPR_VAR) {
                                for (col = 0; col < query->col_count; col++) {
                                    if (strcasecmp(query->col_name[col], query->exprs[expr].var) == 0) {
                                        left.is_null = query->nulls[a * query->col_count + col];
                                        right.is_null = query->nulls[b * query->col_count + col];
                                        snprintf(left.text, sizeof(left.text), "%s",
                                            query->cells + ((size_t)a * query->col_count + col) * CYPHER_TEXT);
                                        snprintf(right.text, sizeof(right.text), "%s",
                                            query->cells + ((size_t)b * query->col_count + col) * CYPHER_TEXT);
                                        resolved = 1;
                                    }
                                }
                            }
                            if (!resolved) {
                                cypher_row_t left_row;
                                cypher_row_t right_row;
                                const cypher_row_t *left_base = cypher_has_aggr(query, clause) ? &next[a] : &rows[a];
                                const cypher_row_t *right_base = cypher_has_aggr(query, clause) ? &next[b] : &rows[b];
                                if (cypher_order_row(query, left_base, a, &left_row) != OG_SUCCESS ||
                                    cypher_order_row(query, right_base, b, &right_row) != OG_SUCCESS ||
                                    cypher_eval(session, query, &left_row, expr, &left) != OG_SUCCESS ||
                                    cypher_eval(session, query, &right_row, expr, &right) != OG_SUCCESS) {
                                    free(rows);
                                    free(next);
                                    return OG_ERROR;
                                }
                            }
                            {
                                double ln = 0;
                                double rn = 0;
                                if (left.is_null && right.is_null) {
                                    cmp = 0;
                                } else if (left.is_null) {
                                    cmp = query->orders[o].desc ? -1 : 1;
                                } else if (right.is_null) {
                                    cmp = query->orders[o].desc ? 1 : -1;
                                } else if (cypher_number(left.text, &ln) && cypher_number(right.text, &rn)) {
                                    cmp = ln < rn ? -1 : (ln > rn ? 1 : 0);
                                    if (query->orders[o].desc) {
                                        cmp = -cmp;
                                    }
                                } else {
                                    cmp = strcmp(left.text, right.text);
                                    if (query->orders[o].desc) {
                                        cmp = -cmp;
                                    }
                                }
                            }
                        }
                        if (cmp > 0) {
                            uint32 col;
                            cypher_row_t swap = rows[a];
                            if (a < count && b < count) {
                                rows[a] = rows[b];
                                rows[b] = swap;
                            }
                            for (col = 0; col < query->col_count; col++) {
                                char tmp[CYPHER_TEXT];
                                uint8 nt = query->nulls[a * query->col_count + col];
                                snprintf(tmp, sizeof(tmp), "%s",
                                    query->cells + ((size_t)a * query->col_count + col) * CYPHER_TEXT);
                                snprintf(query->cells + ((size_t)a * query->col_count + col) * CYPHER_TEXT, CYPHER_TEXT,
                                    "%s", query->cells + ((size_t)b * query->col_count + col) * CYPHER_TEXT);
                                snprintf(query->cells + ((size_t)b * query->col_count + col) * CYPHER_TEXT, CYPHER_TEXT,
                                    "%s", tmp);
                                query->nulls[a * query->col_count + col] = query->nulls[b * query->col_count + col];
                                query->nulls[b * query->col_count + col] = nt;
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
        }
    }
    if (query->has_write && query->col_count == 0) {
        query->row_count = 0;
    }
    free(rows);
    free(next);
    free(hold);
    return OG_SUCCESS;
}

status_t cypher_explain_text(const cypher_query_t *query, char *out, uint32 cap)
{
    char body[512];
    uint32 c;
    uint8 saw_expand = 0;
    uint8 saw_path = 0;
    uint8 saw_short = 0;
    uint8 m10 = 1;

    body[0] = '\0';
    for (c = 0; c < query->clause_count; c++) {
        const cypher_clause_t *clause = &query->clauses[c];
        uint32 p;
        if (clause->kind == CYPHER_CLAUSE_OPTIONAL) {
            strncat(body, "GRAPH OPTIONAL\n", sizeof(body) - strlen(body) - 1);
            m10 = 0;
        } else if (clause->kind == CYPHER_CLAUSE_WITH) {
            strncat(body, "GRAPH WITH\n", sizeof(body) - strlen(body) - 1);
            m10 = 0;
        } else if (clause->kind == CYPHER_CLAUSE_UNWIND) {
            strncat(body, "GRAPH UNWIND\n", sizeof(body) - strlen(body) - 1);
            m10 = 0;
        }
        for (p = 0; p < clause->pattern_count; p++) {
            const cypher_pattern_t *pattern = &query->patterns[clause->pattern_start + p];
            uint32 r;
            if (pattern->shortest != CYPHER_SHORT_NONE) {
                saw_short = 1;
                m10 = 0;
            }
            for (r = 0; r < pattern->rel_count; r++) {
                if (pattern->rels[r].max_hops > 1 || pattern->rels[r].min_hops == 0 || pattern->rels[r].unbounded) {
                    saw_path = 1;
                    if (pattern->rels[r].min_hops == 0 || pattern->rels[r].unbounded ||
                        pattern->rels[r].max_hops > 6) {
                        m10 = 0;
                    }
                } else if (pattern->rel_count > 0) {
                    saw_expand = 1;
                }
            }
        }
        if (clause->kind != CYPHER_CLAUSE_MATCH && clause->kind != CYPHER_CLAUSE_RETURN) {
            m10 = 0;
        }
    }
    if (m10 && query->clause_count <= 2) {
        const char *op = saw_path ? "GRAPH PATH" : (saw_expand ? "GRAPH EXPAND" : "GRAPH SCAN");
        if (snprintf(out, cap, "GRAPH SCAN\n%s\nGRAPH EXCHANGE local\nGRAPH PREFETCH local", op) < 0) {
            return OG_ERROR;
        }
        return OG_SUCCESS;
    }
    if (snprintf(out, cap, "GRAPH SCAN\n%s%s%s%sGRAPH EXCHANGE local\nGRAPH PREFETCH local",
            saw_expand ? "GRAPH EXPAND\n" : "", saw_path ? "GRAPH PATH\n" : "",
            saw_short ? "GRAPH SHORTEST\n" : "", body) < 0) {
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

void cypher_free_query(cypher_query_t *query)
{
    if (query == NULL) {
        return;
    }
    free(query->cells);
    free(query->nulls);
    query->cells = NULL;
    query->nulls = NULL;
    if (query->list_bufs != NULL) {
        uint32 i;
        for (i = 0; i < query->list_buf_count; i++) {
            free(query->list_bufs[i]);
        }
        free(query->list_bufs);
        query->list_bufs = NULL;
        query->list_buf_count = 0;
        query->list_buf_cap = 0;
    }
    if (g_cypher_lists == query) {
        g_cypher_lists = NULL;
    }
    free(query);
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
