#include "cypher_parse.h"
#include "cm_error.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

typedef struct st_cypher_lex {
    const char *sql;
    uint32 len;
    uint32 pos;
} cypher_lex_t;

static status_t cypher_parse_expr(cypher_lex_t *lex, cypher_query_t *query, int32 *out);
static status_t cypher_parse_cmp(cypher_lex_t *lex, cypher_query_t *query, int32 *out);
static status_t cypher_parse_node(cypher_lex_t *lex, cypher_query_t *query, cypher_node_t *node);

static void cypher_skip(cypher_lex_t *lex)
{
    for (;;) {
        while (lex->pos < lex->len && isspace((unsigned char)lex->sql[lex->pos])) {
            lex->pos++;
        }
        if (lex->pos + 1 < lex->len && lex->sql[lex->pos] == '/' && lex->sql[lex->pos + 1] == '/') {
            lex->pos += 2;
            while (lex->pos < lex->len && lex->sql[lex->pos] != '\n') {
                lex->pos++;
            }
            continue;
        }
        if (lex->pos + 1 < lex->len && lex->sql[lex->pos] == '/' && lex->sql[lex->pos + 1] == '*') {
            lex->pos += 2;
            while (lex->pos + 1 < lex->len && !(lex->sql[lex->pos] == '*' && lex->sql[lex->pos + 1] == '/')) {
                lex->pos++;
            }
            if (lex->pos + 1 < lex->len) {
                lex->pos += 2;
            }
            continue;
        }
        break;
    }
}

static int cypher_peek(cypher_lex_t *lex)
{
    cypher_skip(lex);
    return lex->pos < lex->len ? (unsigned char)lex->sql[lex->pos] : 0;
}

static int cypher_take(cypher_lex_t *lex, char ch)
{
    if (cypher_peek(lex) != (unsigned char)ch) {
        return 0;
    }
    lex->pos++;
    return 1;
}

static int cypher_word_eq(const char *word, const char *expect)
{
    return strcasecmp(word, expect) == 0;
}

static status_t cypher_ident(cypher_lex_t *lex, char *out, uint32 cap)
{
    uint32 n = 0;

    cypher_skip(lex);
    if (lex->pos >= lex->len || !(isalpha((unsigned char)lex->sql[lex->pos]) || lex->sql[lex->pos] == '_')) {
        OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "identifier expected");
        return OG_ERROR;
    }
    while (lex->pos < lex->len && (isalnum((unsigned char)lex->sql[lex->pos]) || lex->sql[lex->pos] == '_')) {
        if (n + 1 >= cap) {
            OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "identifier too long");
            return OG_ERROR;
        }
        out[n++] = lex->sql[lex->pos++];
    }
    out[n] = '\0';
    return OG_SUCCESS;
}

static int cypher_try_word(cypher_lex_t *lex, const char *word)
{
    uint32 save = lex->pos;
    char got[CYPHER_NAME];

    if (cypher_ident(lex, got, sizeof(got)) != OG_SUCCESS) {
        lex->pos = save;
        cm_reset_error();
        return 0;
    }
    if (!cypher_word_eq(got, word)) {
        lex->pos = save;
        return 0;
    }
    return 1;
}

static status_t cypher_expect_word(cypher_lex_t *lex, const char *word)
{
    if (!cypher_try_word(lex, word)) {
        OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, word);
        return OG_ERROR;
    }
    return OG_SUCCESS;
}

static int32 cypher_new_expr(cypher_query_t *query)
{
    cypher_expr_t *expr;

    if (query->expr_count >= CYPHER_MAX_EXPR) {
        OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "expression limit");
        return -1;
    }
    expr = &query->exprs[query->expr_count];
    memset(expr, 0, sizeof(*expr));
    expr->left = -1;
    expr->right = -1;
    expr->arg = -1;
    expr->extra = -1;
    return (int32)query->expr_count++;
}

static int32 cypher_new_pattern(cypher_query_t *query)
{
    if (query->pattern_count >= CYPHER_MAX_PAT) {
        OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "too many patterns");
        return -1;
    }
    memset(&query->patterns[query->pattern_count], 0, sizeof(cypher_pattern_t));
    return (int32)query->pattern_count++;
}

static status_t cypher_parse_string(cypher_lex_t *lex, char *out, uint32 cap)
{
    char quote = (char)cypher_peek(lex);
    uint32 n = 0;

    lex->pos++;
    while (lex->pos < lex->len && lex->sql[lex->pos] != quote) {
        if (n + 1 >= cap) {
            OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "literal too long");
            return OG_ERROR;
        }
        out[n++] = lex->sql[lex->pos++];
    }
    if (lex->pos >= lex->len) {
        OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "unterminated literal");
        return OG_ERROR;
    }
    lex->pos++;
    out[n] = '\0';
    return OG_SUCCESS;
}

static int cypher_looks_like_pattern(cypher_lex_t *lex)
{
    uint32 save = lex->pos;
    cypher_query_t *dummy;
    cypher_node_t node;
    int yes = 0;

    if (cypher_peek(lex) != '(') {
        return 0;
    }
    dummy = (cypher_query_t *)calloc(1, sizeof(cypher_query_t));
    if (dummy == NULL) {
        return 0;
    }
    if (cypher_parse_node(lex, dummy, &node) != OG_SUCCESS) {
        free(dummy);
        lex->pos = save;
        cm_reset_error();
        return 0;
    }
    yes = (cypher_peek(lex) == '-' || cypher_peek(lex) == '<');
    free(dummy);
    lex->pos = save;
    cm_reset_error();
    return yes;
}

static status_t cypher_parse_rel(cypher_lex_t *lex, cypher_query_t *query, cypher_rel_t *rel)
{
    memset(rel, 0, sizeof(*rel));
    rel->dir = 3;
    rel->min_hops = 1;
    rel->max_hops = 1;
    if (cypher_take(lex, '<')) {
        rel->dir = 2;
    }
    if (!cypher_take(lex, '-')) {
        OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "edge arrow expected");
        return OG_ERROR;
    }
    if (!cypher_take(lex, '[')) {
        OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "edge pattern expected");
        return OG_ERROR;
    }
    if (cypher_peek(lex) != ':' && cypher_peek(lex) != ']' && cypher_peek(lex) != '*') {
        OG_RETURN_IFERR(cypher_ident(lex, rel->var, sizeof(rel->var)));
    }
    if (cypher_take(lex, ':')) {
        OG_RETURN_IFERR(cypher_ident(lex, rel->types[0], CYPHER_NAME));
        rel->type_count = 1;
        snprintf(rel->type, sizeof(rel->type), "%s", rel->types[0]);
        while (cypher_take(lex, '|')) {
            if (rel->type_count >= CYPHER_MAX_TYPE) {
                OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "too many edge types");
                return OG_ERROR;
            }
            (void)cypher_take(lex, ':');
            OG_RETURN_IFERR(cypher_ident(lex, rel->types[rel->type_count], CYPHER_NAME));
            rel->type_count++;
        }
    }
    if (rel->type_count == 0) {
        OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "edge type expected");
        return OG_ERROR;
    }
    if (cypher_take(lex, '*')) {
        uint32 min_hops = 1;
        uint32 max_hops = 0;
        uint8 saw_min = 0;
        uint8 saw_dots = 0;
        if (isdigit((unsigned char)cypher_peek(lex))) {
            min_hops = 0;
            saw_min = 1;
            while (isdigit((unsigned char)cypher_peek(lex))) {
                min_hops = min_hops * 10 + (uint32)(lex->sql[lex->pos++] - '0');
            }
        }
        if (cypher_take(lex, '.')) {
            if (!cypher_take(lex, '.')) {
                OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "'..' expected");
                return OG_ERROR;
            }
            saw_dots = 1;
            if (isdigit((unsigned char)cypher_peek(lex))) {
                while (isdigit((unsigned char)cypher_peek(lex))) {
                    max_hops = max_hops * 10 + (uint32)(lex->sql[lex->pos++] - '0');
                }
            } else {
                rel->unbounded = 1;
                max_hops = CYPHER_MAX_HOPS;
            }
        } else if (!saw_min) {
            rel->unbounded = 1;
            min_hops = 1;
            max_hops = CYPHER_MAX_HOPS;
        } else {
            OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "path length");
            return OG_ERROR;
        }
        if (!saw_dots && !rel->unbounded) {
            OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "path length");
            return OG_ERROR;
        }
        if (min_hops > CYPHER_MAX_HOPS || (!rel->unbounded && (max_hops < min_hops || max_hops > CYPHER_MAX_HOPS))) {
            OG_THROW_ERROR(ERR_INVALID_PARAMETER, "path length");
            return OG_ERROR;
        }
        rel->min_hops = (uint8)min_hops;
        rel->max_hops = (uint8)max_hops;
    }
    if (cypher_take(lex, '{')) {
        while (cypher_peek(lex) != '}') {
            int32 expr = -1;
            if (rel->prop_count >= CYPHER_MAX_PROP) {
                OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "too many properties");
                return OG_ERROR;
            }
            OG_RETURN_IFERR(cypher_ident(lex, rel->prop_name[rel->prop_count], CYPHER_NAME));
            if (!cypher_take(lex, ':')) {
                OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "':' expected");
                return OG_ERROR;
            }
            OG_RETURN_IFERR(cypher_parse_expr(lex, query, &expr));
            rel->prop_expr[rel->prop_count] = expr;
            rel->prop_is_param[rel->prop_count] = 0;
            rel->prop_value[rel->prop_count][0] = '\0';
            if (expr >= 0 && query->exprs[expr].kind == CYPHER_EXPR_LITERAL) {
                snprintf(rel->prop_value[rel->prop_count], CYPHER_TEXT, "%s", query->exprs[expr].text);
            } else if (expr >= 0 && query->exprs[expr].kind == CYPHER_EXPR_PARAM) {
                rel->prop_is_param[rel->prop_count] = 1;
                snprintf(rel->prop_value[rel->prop_count], CYPHER_TEXT, "%s", query->exprs[expr].text);
            }
            rel->prop_count++;
            if (!cypher_take(lex, ',')) {
                break;
            }
        }
        if (!cypher_take(lex, '}')) {
            OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "'}' expected");
            return OG_ERROR;
        }
    }
    if (!cypher_take(lex, ']')) {
        OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "']' expected");
        return OG_ERROR;
    }
    if (!cypher_take(lex, '-')) {
        OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "edge arrow expected");
        return OG_ERROR;
    }
    if (cypher_take(lex, '>')) {
        if (rel->dir == 2) {
            OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "edge direction");
            return OG_ERROR;
        }
        rel->dir = 1;
    }
    return OG_SUCCESS;
}

static status_t cypher_parse_prop_expr(cypher_lex_t *lex, cypher_query_t *query, cypher_node_t *node)
{
    int32 expr = -1;

    if (node->prop_count >= CYPHER_MAX_PROP) {
        OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "too many properties");
        return OG_ERROR;
    }
    OG_RETURN_IFERR(cypher_ident(lex, node->prop_name[node->prop_count], CYPHER_NAME));
    if (!cypher_take(lex, ':')) {
        OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "':' expected");
        return OG_ERROR;
    }
    OG_RETURN_IFERR(cypher_parse_expr(lex, query, &expr));
    node->prop_expr[node->prop_count] = expr;
    node->prop_is_param[node->prop_count] = 0;
    node->prop_value[node->prop_count][0] = '\0';
    if (expr >= 0 && query->exprs[expr].kind == CYPHER_EXPR_LITERAL) {
        snprintf(node->prop_value[node->prop_count], CYPHER_TEXT, "%s", query->exprs[expr].text);
    } else if (expr >= 0 && query->exprs[expr].kind == CYPHER_EXPR_PARAM) {
        node->prop_is_param[node->prop_count] = 1;
        snprintf(node->prop_value[node->prop_count], CYPHER_TEXT, "%s", query->exprs[expr].text);
    }
    node->prop_count++;
    return OG_SUCCESS;
}

static status_t cypher_parse_node(cypher_lex_t *lex, cypher_query_t *query, cypher_node_t *node)
{
    memset(node, 0, sizeof(*node));
    if (!cypher_take(lex, '(')) {
        OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "vertex pattern expected");
        return OG_ERROR;
    }
    if (cypher_peek(lex) != ':' && cypher_peek(lex) != '{' && cypher_peek(lex) != ')') {
        OG_RETURN_IFERR(cypher_ident(lex, node->var, sizeof(node->var)));
    }
    while (cypher_take(lex, ':')) {
        if (node->label_count >= CYPHER_MAX_LABEL) {
            OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "too many labels");
            return OG_ERROR;
        }
        OG_RETURN_IFERR(cypher_ident(lex, node->labels[node->label_count], CYPHER_NAME));
        node->label_count++;
    }
    if (cypher_take(lex, '{')) {
        while (cypher_peek(lex) != '}') {
            OG_RETURN_IFERR(cypher_parse_prop_expr(lex, query, node));
            if (!cypher_take(lex, ',')) {
                break;
            }
        }
        if (!cypher_take(lex, '}')) {
            OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "'}' expected");
            return OG_ERROR;
        }
    }
    if (!cypher_take(lex, ')')) {
        OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "')' expected");
        return OG_ERROR;
    }
    return OG_SUCCESS;
}

static status_t cypher_parse_pattern_q(cypher_lex_t *lex, cypher_query_t *query, cypher_pattern_t *pattern)
{
    memset(pattern, 0, sizeof(*pattern));
    OG_RETURN_IFERR(cypher_parse_node(lex, query, &pattern->nodes[0]));
    pattern->node_count = 1;
    while (cypher_peek(lex) == '-' || cypher_peek(lex) == '<') {
        if (pattern->rel_count >= CYPHER_MAX_REL || pattern->node_count >= CYPHER_MAX_NODE) {
            OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "pattern too long");
            return OG_ERROR;
        }
        OG_RETURN_IFERR(cypher_parse_rel(lex, query, &pattern->rels[pattern->rel_count]));
        pattern->rel_count++;
        OG_RETURN_IFERR(cypher_parse_node(lex, query, &pattern->nodes[pattern->node_count]));
        pattern->node_count++;
    }
    return OG_SUCCESS;
}

static status_t cypher_parse_call(cypher_lex_t *lex, cypher_query_t *query, const char *name, int32 *out)
{
    int32 id;
    int32 arg = -1;

    if (cypher_word_eq(name, "COUNT") && cypher_take(lex, '*')) {
        if (!cypher_take(lex, ')')) {
            OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "')' expected");
            return OG_ERROR;
        }
        id = cypher_new_expr(query);
        if (id < 0) {
            return OG_ERROR;
        }
        query->exprs[id].kind = CYPHER_EXPR_AGGR;
        query->exprs[id].aggr = CYPHER_AGGR_COUNT;
        *out = id;
        return OG_SUCCESS;
    }
    if (cypher_word_eq(name, "reduce")) {
        char acc[CYPHER_NAME];
        char elem[CYPHER_NAME];
        int32 init = -1;
        int32 list = -1;
        int32 body = -1;
        OG_RETURN_IFERR(cypher_ident(lex, acc, sizeof(acc)));
        if (!cypher_take(lex, '=')) {
            OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "'=' expected");
            return OG_ERROR;
        }
        OG_RETURN_IFERR(cypher_parse_expr(lex, query, &init));
        if (!cypher_take(lex, ',')) {
            OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "',' expected");
            return OG_ERROR;
        }
        OG_RETURN_IFERR(cypher_ident(lex, elem, sizeof(elem)));
        OG_RETURN_IFERR(cypher_expect_word(lex, "IN"));
        OG_RETURN_IFERR(cypher_parse_expr(lex, query, &list));
        if (!cypher_take(lex, '|')) {
            OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "'|' expected");
            return OG_ERROR;
        }
        OG_RETURN_IFERR(cypher_parse_expr(lex, query, &body));
        if (!cypher_take(lex, ')')) {
            OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "')' expected");
            return OG_ERROR;
        }
        id = cypher_new_expr(query);
        if (id < 0) {
            return OG_ERROR;
        }
        query->exprs[id].kind = CYPHER_EXPR_REDUCE;
        query->exprs[id].arg = init;
        query->exprs[id].left = list;
        query->exprs[id].right = body;
        snprintf(query->exprs[id].var, sizeof(query->exprs[id].var), "%s", acc);
        snprintf(query->exprs[id].prop, sizeof(query->exprs[id].prop), "%s", elem);
        *out = id;
        return OG_SUCCESS;
    }
    if (cypher_word_eq(name, "COUNT") || cypher_word_eq(name, "SUM") || cypher_word_eq(name, "MIN") ||
        cypher_word_eq(name, "MAX") || cypher_word_eq(name, "AVG") || cypher_word_eq(name, "collect")) {
        uint8 distinct = 0;
        if (cypher_try_word(lex, "DISTINCT")) {
            distinct = 1;
        }
        if (cypher_peek(lex) != ')') {
            OG_RETURN_IFERR(cypher_parse_expr(lex, query, &arg));
        }
        if (!cypher_take(lex, ')')) {
            OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "')' expected");
            return OG_ERROR;
        }
        id = cypher_new_expr(query);
        if (id < 0) {
            return OG_ERROR;
        }
        query->exprs[id].arg = arg;
        query->exprs[id].distinct = distinct;
        if (cypher_word_eq(name, "collect")) {
            query->exprs[id].kind = CYPHER_EXPR_COLLECT;
        } else {
            query->exprs[id].kind = CYPHER_EXPR_AGGR;
            if (cypher_word_eq(name, "COUNT")) {
                query->exprs[id].aggr = CYPHER_AGGR_COUNT;
            } else if (cypher_word_eq(name, "SUM")) {
                query->exprs[id].aggr = CYPHER_AGGR_SUM;
            } else if (cypher_word_eq(name, "MIN")) {
                query->exprs[id].aggr = CYPHER_AGGR_MIN;
            } else if (cypher_word_eq(name, "MAX")) {
                query->exprs[id].aggr = CYPHER_AGGR_MAX;
            } else {
                query->exprs[id].aggr = CYPHER_AGGR_AVG;
            }
        }
        *out = id;
        return OG_SUCCESS;
    }
    if (cypher_peek(lex) != ')') {
        OG_RETURN_IFERR(cypher_parse_expr(lex, query, &arg));
    }
    if (cypher_word_eq(name, "coalesce")) {
        id = cypher_new_expr(query);
        if (id < 0) {
            return OG_ERROR;
        }
        query->exprs[id].kind = CYPHER_EXPR_COALESCE;
        query->exprs[id].arg = arg;
        while (cypher_take(lex, ',')) {
            int32 next = -1;
            OG_RETURN_IFERR(cypher_parse_expr(lex, query, &next));
            if (query->exprs[id].kid_count >= CYPHER_MAX_KID) {
                OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "coalesce");
                return OG_ERROR;
            }
            query->exprs[id].kids[query->exprs[id].kid_count++] = next;
        }
        if (!cypher_take(lex, ')')) {
            OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "')' expected");
            return OG_ERROR;
        }
        *out = id;
        return OG_SUCCESS;
    }
    if (!cypher_take(lex, ')')) {
        OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "')' expected");
        return OG_ERROR;
    }
    id = cypher_new_expr(query);
    if (id < 0) {
        return OG_ERROR;
    }
    query->exprs[id].arg = arg;
    if (arg >= 0 && query->exprs[arg].kind == CYPHER_EXPR_VAR) {
        snprintf(query->exprs[id].var, sizeof(query->exprs[id].var), "%s", query->exprs[arg].var);
    }
    if (cypher_word_eq(name, "id")) {
        query->exprs[id].kind = CYPHER_EXPR_ID;
    } else if (cypher_word_eq(name, "toInteger")) {
        query->exprs[id].kind = CYPHER_EXPR_TOINTEGER;
    } else if (cypher_word_eq(name, "toFloat")) {
        query->exprs[id].kind = CYPHER_EXPR_TOFLOAT;
    } else if (cypher_word_eq(name, "floor")) {
        query->exprs[id].kind = CYPHER_EXPR_FLOOR;
    } else if (cypher_word_eq(name, "length")) {
        query->exprs[id].kind = CYPHER_EXPR_LENGTH;
    } else if (cypher_word_eq(name, "head")) {
        query->exprs[id].kind = CYPHER_EXPR_HEAD;
    } else if (cypher_word_eq(name, "size")) {
        query->exprs[id].kind = CYPHER_EXPR_SIZE;
    } else if (cypher_word_eq(name, "nodes")) {
        query->exprs[id].kind = CYPHER_EXPR_NODES;
    } else if (cypher_word_eq(name, "relationships")) {
        query->exprs[id].kind = CYPHER_EXPR_RELS;
    } else if (cypher_word_eq(name, "startNode")) {
        query->exprs[id].kind = CYPHER_EXPR_STARTNODE;
    } else if (cypher_word_eq(name, "endNode")) {
        query->exprs[id].kind = CYPHER_EXPR_ENDNODE;
    } else if (cypher_word_eq(name, "not")) {
        query->exprs[id].kind = CYPHER_EXPR_NOT;
    } else {
        OG_THROW_ERROR(ERR_CAPABILITY_NOT_SUPPORT, name);
        return OG_ERROR;
    }
    *out = id;
    return OG_SUCCESS;
}

static status_t cypher_parse_postfix(cypher_lex_t *lex, cypher_query_t *query, int32 *io)
{
    for (;;) {
        if (cypher_take(lex, '[')) {
            int32 idx = -1;
            int32 id;
            OG_RETURN_IFERR(cypher_parse_expr(lex, query, &idx));
            if (!cypher_take(lex, ']')) {
                OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "']' expected");
                return OG_ERROR;
            }
            id = cypher_new_expr(query);
            if (id < 0) {
                return OG_ERROR;
            }
            query->exprs[id].kind = CYPHER_EXPR_INDEX;
            query->exprs[id].left = *io;
            query->exprs[id].right = idx;
            *io = id;
            continue;
        }
        if (cypher_peek(lex) == '.') {
            char prop[CYPHER_NAME];
            int32 id;
            lex->pos++;
            OG_RETURN_IFERR(cypher_ident(lex, prop, sizeof(prop)));
            id = cypher_new_expr(query);
            if (id < 0) {
                return OG_ERROR;
            }
            if (query->exprs[*io].kind == CYPHER_EXPR_VAR) {
                query->exprs[id].kind = CYPHER_EXPR_PROP;
                snprintf(query->exprs[id].var, sizeof(query->exprs[id].var), "%s", query->exprs[*io].var);
                snprintf(query->exprs[id].prop, sizeof(query->exprs[id].prop), "%s", prop);
            } else {
                query->exprs[id].kind = CYPHER_EXPR_FIELD;
                query->exprs[id].arg = *io;
                snprintf(query->exprs[id].prop, sizeof(query->exprs[id].prop), "%s", prop);
            }
            *io = id;
            continue;
        }
        break;
    }
    return OG_SUCCESS;
}

static status_t cypher_parse_primary(cypher_lex_t *lex, cypher_query_t *query, int32 *out)
{
    int32 id;
    char name[CYPHER_NAME];

    if (cypher_looks_like_pattern(lex)) {
        int32 p = cypher_new_pattern(query);
        if (p < 0) {
            return OG_ERROR;
        }
        OG_RETURN_IFERR(cypher_parse_pattern_q(lex, query, &query->patterns[p]));
        id = cypher_new_expr(query);
        if (id < 0) {
            return OG_ERROR;
        }
        query->exprs[id].kind = CYPHER_EXPR_PATTERN;
        query->exprs[id].pattern_index = (uint32)p;
        *out = id;
        return OG_SUCCESS;
    }
    if (cypher_take(lex, '(')) {
        OG_RETURN_IFERR(cypher_parse_expr(lex, query, out));
        if (!cypher_take(lex, ')')) {
            OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "')' expected");
            return OG_ERROR;
        }
        return cypher_parse_postfix(lex, query, out);
    }
    if (cypher_peek(lex) == '\'' || cypher_peek(lex) == '"') {
        id = cypher_new_expr(query);
        if (id < 0) {
            return OG_ERROR;
        }
        query->exprs[id].kind = CYPHER_EXPR_LITERAL;
        OG_RETURN_IFERR(cypher_parse_string(lex, query->exprs[id].text, sizeof(query->exprs[id].text)));
        *out = id;
        return cypher_parse_postfix(lex, query, out);
    }
    if (cypher_peek(lex) == '$') {
        lex->pos++;
        OG_RETURN_IFERR(cypher_ident(lex, name, sizeof(name)));
        id = cypher_new_expr(query);
        if (id < 0) {
            return OG_ERROR;
        }
        query->exprs[id].kind = CYPHER_EXPR_PARAM;
        snprintf(query->exprs[id].text, sizeof(query->exprs[id].text), "%s", name);
        *out = id;
        return cypher_parse_postfix(lex, query, out);
    }
    if (cypher_peek(lex) == '[') {
        lex->pos++;
        id = cypher_new_expr(query);
        if (id < 0) {
            return OG_ERROR;
        }
        if (cypher_peek(lex) == '(') {
            int32 p = cypher_new_pattern(query);
            int32 pred = -1;
            int32 proj = -1;
            if (p < 0) {
                return OG_ERROR;
            }
            OG_RETURN_IFERR(cypher_parse_pattern_q(lex, query, &query->patterns[p]));
            if (cypher_try_word(lex, "WHERE")) {
                OG_RETURN_IFERR(cypher_parse_expr(lex, query, &pred));
            }
            if (!cypher_take(lex, '|')) {
                OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "'|' expected");
                return OG_ERROR;
            }
            OG_RETURN_IFERR(cypher_parse_expr(lex, query, &proj));
            if (!cypher_take(lex, ']')) {
                OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "']' expected");
                return OG_ERROR;
            }
            query->exprs[id].kind = CYPHER_EXPR_PATCOMP;
            query->exprs[id].pattern_index = (uint32)p;
            query->exprs[id].arg = pred;
            query->exprs[id].right = proj;
            *out = id;
            return cypher_parse_postfix(lex, query, out);
        }
        if (cypher_peek(lex) != ']') {
            uint32 save = lex->pos;
            char elem[CYPHER_NAME];
            if (cypher_ident(lex, elem, sizeof(elem)) == OG_SUCCESS && cypher_try_word(lex, "IN")) {
                int32 list = -1;
                int32 pred = -1;
                int32 proj = -1;
                OG_RETURN_IFERR(cypher_parse_expr(lex, query, &list));
                if (cypher_try_word(lex, "WHERE")) {
                    OG_RETURN_IFERR(cypher_parse_expr(lex, query, &pred));
                }
                if (cypher_take(lex, '|')) {
                    OG_RETURN_IFERR(cypher_parse_expr(lex, query, &proj));
                } else {
                    proj = -2;
                }
                if (!cypher_take(lex, ']')) {
                    OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "']' expected");
                    return OG_ERROR;
                }
                query->exprs[id].kind = CYPHER_EXPR_LISTCOMP;
                snprintf(query->exprs[id].var, sizeof(query->exprs[id].var), "%s", elem);
                query->exprs[id].left = list;
                query->exprs[id].arg = pred;
                query->exprs[id].right = proj;
                *out = id;
                return cypher_parse_postfix(lex, query, out);
            }
            lex->pos = save;
            cm_reset_error();
        }
        query->exprs[id].kind = CYPHER_EXPR_LIST;
        while (cypher_peek(lex) != ']') {
            int32 item = -1;
            if (query->exprs[id].kid_count >= CYPHER_MAX_KID) {
                OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "list too long");
                return OG_ERROR;
            }
            OG_RETURN_IFERR(cypher_parse_expr(lex, query, &item));
            query->exprs[id].kids[query->exprs[id].kid_count++] = item;
            if (!cypher_take(lex, ',')) {
                break;
            }
        }
        if (!cypher_take(lex, ']')) {
            OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "']' expected");
            return OG_ERROR;
        }
        *out = id;
        return cypher_parse_postfix(lex, query, out);
    }
    if (cypher_peek(lex) == '{') {
        lex->pos++;
        if (cypher_try_word(lex, "epochMillis")) {
            int32 arg = -1;
            if (!cypher_take(lex, ':')) {
                OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "':' expected");
                return OG_ERROR;
            }
            OG_RETURN_IFERR(cypher_parse_expr(lex, query, &arg));
            if (!cypher_take(lex, '}')) {
                OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "'}' expected");
                return OG_ERROR;
            }
            id = cypher_new_expr(query);
            if (id < 0) {
                return OG_ERROR;
            }
            query->exprs[id].kind = CYPHER_EXPR_DATETIME;
            query->exprs[id].arg = arg;
            *out = id;
            return cypher_parse_postfix(lex, query, out);
        }
        id = cypher_new_expr(query);
        if (id < 0) {
            return OG_ERROR;
        }
        query->exprs[id].kind = CYPHER_EXPR_MAP;
        while (cypher_peek(lex) != '}') {
            char key[CYPHER_NAME];
            int32 val = -1;
            if (query->exprs[id].kid_count >= CYPHER_MAX_KID) {
                OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "map too long");
                return OG_ERROR;
            }
            OG_RETURN_IFERR(cypher_ident(lex, key, sizeof(key)));
            if (!cypher_take(lex, ':')) {
                OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "':' expected");
                return OG_ERROR;
            }
            OG_RETURN_IFERR(cypher_parse_expr(lex, query, &val));
            query->exprs[id].kids[query->exprs[id].kid_count] = val;
            /* store keys in text as key\x1f pairs by appending */
            if (query->exprs[id].kid_count == 0) {
                query->exprs[id].text[0] = '\0';
            }
            strncat(query->exprs[id].text, key, sizeof(query->exprs[id].text) - strlen(query->exprs[id].text) - 1);
            strncat(query->exprs[id].text, "\x1f", sizeof(query->exprs[id].text) - strlen(query->exprs[id].text) - 1);
            query->exprs[id].kid_count++;
            if (!cypher_take(lex, ',')) {
                break;
            }
        }
        if (!cypher_take(lex, '}')) {
            OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "'}' expected");
            return OG_ERROR;
        }
        *out = id;
        return cypher_parse_postfix(lex, query, out);
    }
    if (isdigit((unsigned char)cypher_peek(lex)) ||
        (cypher_peek(lex) == '-' && lex->pos + 1 < lex->len && isdigit((unsigned char)lex->sql[lex->pos + 1]))) {
        uint32 n = 0;
        id = cypher_new_expr(query);
        if (id < 0) {
            return OG_ERROR;
        }
        query->exprs[id].kind = CYPHER_EXPR_LITERAL;
        if (lex->sql[lex->pos] == '-') {
            query->exprs[id].text[n++] = lex->sql[lex->pos++];
        }
        while (lex->pos < lex->len && (isdigit((unsigned char)lex->sql[lex->pos]) || lex->sql[lex->pos] == '.')) {
            if (n + 1 >= CYPHER_TEXT) {
                OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "number too long");
                return OG_ERROR;
            }
            query->exprs[id].text[n++] = lex->sql[lex->pos++];
        }
        query->exprs[id].text[n] = '\0';
        *out = id;
        return cypher_parse_postfix(lex, query, out);
    }
    OG_RETURN_IFERR(cypher_ident(lex, name, sizeof(name)));
    if (cypher_word_eq(name, "CASE")) {
        int32 head = -1;
        int32 id_case = cypher_new_expr(query);
        uint8 simple = 0;
        if (id_case < 0) {
            return OG_ERROR;
        }
        query->exprs[id_case].kind = CYPHER_EXPR_CASE;
        if (!cypher_try_word(lex, "WHEN")) {
            OG_RETURN_IFERR(cypher_parse_expr(lex, query, &head));
            simple = 1;
            query->exprs[id_case].arg = head;
            OG_RETURN_IFERR(cypher_expect_word(lex, "WHEN"));
        }
        for (;;) {
            int32 when_e = -1;
            int32 then_e = -1;
            OG_RETURN_IFERR(cypher_parse_expr(lex, query, &when_e));
            OG_RETURN_IFERR(cypher_expect_word(lex, "THEN"));
            OG_RETURN_IFERR(cypher_parse_expr(lex, query, &then_e));
            if (query->exprs[id_case].kid_count + 2 > CYPHER_MAX_KID) {
                OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "CASE");
                return OG_ERROR;
            }
            query->exprs[id_case].kids[query->exprs[id_case].kid_count++] = when_e;
            query->exprs[id_case].kids[query->exprs[id_case].kid_count++] = then_e;
            if (!cypher_try_word(lex, "WHEN")) {
                break;
            }
        }
        (void)simple;
        if (cypher_try_word(lex, "ELSE")) {
            OG_RETURN_IFERR(cypher_parse_expr(lex, query, &query->exprs[id_case].extra));
        }
        OG_RETURN_IFERR(cypher_expect_word(lex, "END"));
        *out = id_case;
        return cypher_parse_postfix(lex, query, out);
    }
    if (cypher_word_eq(name, "ALL") && cypher_take(lex, '(')) {
        char elem[CYPHER_NAME];
        int32 list = -1;
        int32 pred = -1;
        OG_RETURN_IFERR(cypher_ident(lex, elem, sizeof(elem)));
        OG_RETURN_IFERR(cypher_expect_word(lex, "IN"));
        OG_RETURN_IFERR(cypher_parse_expr(lex, query, &list));
        OG_RETURN_IFERR(cypher_expect_word(lex, "WHERE"));
        OG_RETURN_IFERR(cypher_parse_expr(lex, query, &pred));
        if (!cypher_take(lex, ')')) {
            OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "')' expected");
            return OG_ERROR;
        }
        id = cypher_new_expr(query);
        if (id < 0) {
            return OG_ERROR;
        }
        query->exprs[id].kind = CYPHER_EXPR_ALL;
        query->exprs[id].arg = pred;
        query->exprs[id].left = list;
        snprintf(query->exprs[id].prop, sizeof(query->exprs[id].prop), "%s", elem);
        if (list >= 0 && query->exprs[list].kind == CYPHER_EXPR_RELS) {
            snprintf(query->exprs[id].var, sizeof(query->exprs[id].var), "%s", query->exprs[list].var);
        }
        *out = id;
        return OG_SUCCESS;
    }
    if (cypher_word_eq(name, "NULL")) {
        id = cypher_new_expr(query);
        if (id < 0) {
            return OG_ERROR;
        }
        query->exprs[id].kind = CYPHER_EXPR_LITERAL;
        query->exprs[id].is_null_check = 1;
        *out = id;
        return OG_SUCCESS;
    }
    if (cypher_word_eq(name, "TRUE") || cypher_word_eq(name, "FALSE")) {
        id = cypher_new_expr(query);
        if (id < 0) {
            return OG_ERROR;
        }
        query->exprs[id].kind = CYPHER_EXPR_LITERAL;
        snprintf(query->exprs[id].text, sizeof(query->exprs[id].text), "%s", cypher_word_eq(name, "TRUE") ? "1" : "0");
        *out = id;
        return OG_SUCCESS;
    }
    if (cypher_word_eq(name, "shortestPath") || cypher_word_eq(name, "allShortestPaths")) {
        int32 p;
        if (!cypher_take(lex, '(')) {
            OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "'(' expected");
            return OG_ERROR;
        }
        p = cypher_new_pattern(query);
        if (p < 0) {
            return OG_ERROR;
        }
        OG_RETURN_IFERR(cypher_parse_pattern_q(lex, query, &query->patterns[p]));
        query->patterns[p].shortest = cypher_word_eq(name, "allShortestPaths") ? CYPHER_SHORT_ALL : CYPHER_SHORT_ONE;
        if (!cypher_take(lex, ')')) {
            OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "')' expected");
            return OG_ERROR;
        }
        id = cypher_new_expr(query);
        if (id < 0) {
            return OG_ERROR;
        }
        query->exprs[id].kind = CYPHER_EXPR_PATTERN;
        query->exprs[id].pattern_index = (uint32)p;
        *out = id;
        return OG_SUCCESS;
    }
    if (cypher_word_eq(name, "datetime") && cypher_take(lex, '(')) {
        int32 arg = -1;
        if (!cypher_take(lex, '{')) {
            OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "'{' expected");
            return OG_ERROR;
        }
        OG_RETURN_IFERR(cypher_expect_word(lex, "epochMillis"));
        if (!cypher_take(lex, ':')) {
            OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "':' expected");
            return OG_ERROR;
        }
        OG_RETURN_IFERR(cypher_parse_expr(lex, query, &arg));
        if (!cypher_take(lex, '}') || !cypher_take(lex, ')')) {
            OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "datetime");
            return OG_ERROR;
        }
        id = cypher_new_expr(query);
        if (id < 0) {
            return OG_ERROR;
        }
        query->exprs[id].kind = CYPHER_EXPR_DATETIME;
        query->exprs[id].arg = arg;
        *out = id;
        return cypher_parse_postfix(lex, query, out);
    }
    if (cypher_take(lex, '(')) {
        OG_RETURN_IFERR(cypher_parse_call(lex, query, name, out));
        return cypher_parse_postfix(lex, query, out);
    }
    id = cypher_new_expr(query);
    if (id < 0) {
        return OG_ERROR;
    }
    query->exprs[id].kind = CYPHER_EXPR_VAR;
    snprintf(query->exprs[id].var, sizeof(query->exprs[id].var), "%s", name);
    *out = id;
    return cypher_parse_postfix(lex, query, out);
}

static status_t cypher_parse_not(cypher_lex_t *lex, cypher_query_t *query, int32 *out)
{
    if (cypher_try_word(lex, "NOT")) {
        int32 arg = -1;
        int32 id;
        OG_RETURN_IFERR(cypher_parse_not(lex, query, &arg));
        id = cypher_new_expr(query);
        if (id < 0) {
            return OG_ERROR;
        }
        query->exprs[id].kind = CYPHER_EXPR_NOT;
        query->exprs[id].arg = arg;
        *out = id;
        return OG_SUCCESS;
    }
    return cypher_parse_cmp(lex, query, out);
}

static status_t cypher_parse_mul(cypher_lex_t *lex, cypher_query_t *query, int32 *out)
{
    int32 left = -1;

    OG_RETURN_IFERR(cypher_parse_primary(lex, query, &left));
    for (;;) {
        uint8 kind = 0;
        int32 right = -1;
        int32 id;
        if (cypher_take(lex, '*')) {
            kind = CYPHER_EXPR_MUL;
        } else if (cypher_take(lex, '/')) {
            kind = CYPHER_EXPR_DIV;
        } else if (cypher_take(lex, '%')) {
            kind = CYPHER_EXPR_MOD;
        } else {
            break;
        }
        OG_RETURN_IFERR(cypher_parse_primary(lex, query, &right));
        id = cypher_new_expr(query);
        if (id < 0) {
            return OG_ERROR;
        }
        query->exprs[id].kind = kind;
        query->exprs[id].left = left;
        query->exprs[id].right = right;
        left = id;
    }
    *out = left;
    return OG_SUCCESS;
}

static status_t cypher_parse_add(cypher_lex_t *lex, cypher_query_t *query, int32 *out)
{
    int32 left = -1;

    OG_RETURN_IFERR(cypher_parse_mul(lex, query, &left));
    for (;;) {
        uint8 kind = 0;
        int32 right = -1;
        int32 id;
        if (cypher_take(lex, '+')) {
            kind = CYPHER_EXPR_ADD;
        } else if (cypher_peek(lex) == '-' && !(lex->pos + 1 < lex->len && lex->sql[lex->pos + 1] == '-')) {
            cypher_skip(lex);
            if (lex->pos < lex->len && lex->sql[lex->pos] == '-') {
                lex->pos++;
                kind = CYPHER_EXPR_SUB;
            }
        }
        if (kind == 0) {
            break;
        }
        OG_RETURN_IFERR(cypher_parse_mul(lex, query, &right));
        id = cypher_new_expr(query);
        if (id < 0) {
            return OG_ERROR;
        }
        query->exprs[id].kind = kind;
        query->exprs[id].left = left;
        query->exprs[id].right = right;
        left = id;
    }
    *out = left;
    return OG_SUCCESS;
}

static status_t cypher_parse_cmp(cypher_lex_t *lex, cypher_query_t *query, int32 *out)
{
    int32 left = -1;
    uint8 cmp = 0;
    uint8 not_null = 0;

    OG_RETURN_IFERR(cypher_parse_add(lex, query, &left));
    if (cypher_try_word(lex, "IS")) {
        int32 id;
        if (cypher_try_word(lex, "NOT")) {
            not_null = 1;
        }
        OG_RETURN_IFERR(cypher_expect_word(lex, "NULL"));
        id = cypher_new_expr(query);
        if (id < 0) {
            return OG_ERROR;
        }
        query->exprs[id].kind = CYPHER_EXPR_ISNULL;
        query->exprs[id].arg = left;
        query->exprs[id].not_null = not_null;
        *out = id;
        return OG_SUCCESS;
    }
    if (cypher_try_word(lex, "IN")) {
        int32 right = -1;
        int32 id;
        OG_RETURN_IFERR(cypher_parse_add(lex, query, &right));
        id = cypher_new_expr(query);
        if (id < 0) {
            return OG_ERROR;
        }
        query->exprs[id].kind = CYPHER_EXPR_IN;
        query->exprs[id].left = left;
        query->exprs[id].right = right;
        *out = id;
        return OG_SUCCESS;
    }
    cypher_skip(lex);
    if (lex->pos + 1 < lex->len && lex->sql[lex->pos] == '<' && lex->sql[lex->pos + 1] == '>') {
        cmp = CYPHER_CMP_NE;
        lex->pos += 2;
    } else if (lex->pos + 1 < lex->len && lex->sql[lex->pos] == '<' && lex->sql[lex->pos + 1] == '=') {
        cmp = CYPHER_CMP_LE;
        lex->pos += 2;
    } else if (lex->pos + 1 < lex->len && lex->sql[lex->pos] == '>' && lex->sql[lex->pos + 1] == '=') {
        cmp = CYPHER_CMP_GE;
        lex->pos += 2;
    } else if (cypher_peek(lex) == '=') {
        cmp = CYPHER_CMP_EQ;
        lex->pos++;
    } else if (cypher_peek(lex) == '<') {
        cmp = CYPHER_CMP_LT;
        lex->pos++;
    } else if (cypher_peek(lex) == '>') {
        cmp = CYPHER_CMP_GT;
        lex->pos++;
    }
    if (cmp != 0) {
        int32 right = -1;
        int32 id;
        OG_RETURN_IFERR(cypher_parse_add(lex, query, &right));
        id = cypher_new_expr(query);
        if (id < 0) {
            return OG_ERROR;
        }
        query->exprs[id].kind = CYPHER_EXPR_CMP;
        query->exprs[id].cmp = cmp;
        query->exprs[id].left = left;
        query->exprs[id].right = right;
        left = id;
        /* chained comparison: a <= x < b */
        cypher_skip(lex);
        cmp = 0;
        if (lex->pos + 1 < lex->len && lex->sql[lex->pos] == '<' && lex->sql[lex->pos + 1] == '=') {
            cmp = CYPHER_CMP_LE;
            lex->pos += 2;
        } else if (cypher_peek(lex) == '<') {
            cmp = CYPHER_CMP_LT;
            lex->pos++;
        } else if (lex->pos + 1 < lex->len && lex->sql[lex->pos] == '>' && lex->sql[lex->pos + 1] == '=') {
            cmp = CYPHER_CMP_GE;
            lex->pos += 2;
        } else if (cypher_peek(lex) == '>') {
            cmp = CYPHER_CMP_GT;
            lex->pos++;
        }
        if (cmp != 0) {
            int32 right2 = -1;
            int32 cmp2;
            int32 both;
            OG_RETURN_IFERR(cypher_parse_add(lex, query, &right2));
            cmp2 = cypher_new_expr(query);
            both = cypher_new_expr(query);
            if (cmp2 < 0 || both < 0) {
                return OG_ERROR;
            }
            query->exprs[cmp2].kind = CYPHER_EXPR_CMP;
            query->exprs[cmp2].cmp = cmp;
            query->exprs[cmp2].left = right;
            query->exprs[cmp2].right = right2;
            query->exprs[both].kind = CYPHER_EXPR_AND;
            query->exprs[both].left = left;
            query->exprs[both].right = cmp2;
            left = both;
        }
        *out = left;
        return OG_SUCCESS;
    }
    *out = left;
    return OG_SUCCESS;
}

static status_t cypher_parse_and(cypher_lex_t *lex, cypher_query_t *query, int32 *out)
{
    int32 left = -1;

    OG_RETURN_IFERR(cypher_parse_not(lex, query, &left));
    while (cypher_try_word(lex, "AND")) {
        int32 right = -1;
        int32 id;
        OG_RETURN_IFERR(cypher_parse_not(lex, query, &right));
        id = cypher_new_expr(query);
        if (id < 0) {
            return OG_ERROR;
        }
        query->exprs[id].kind = CYPHER_EXPR_AND;
        query->exprs[id].left = left;
        query->exprs[id].right = right;
        left = id;
    }
    *out = left;
    return OG_SUCCESS;
}

static status_t cypher_parse_expr(cypher_lex_t *lex, cypher_query_t *query, int32 *out)
{
    int32 left = -1;

    OG_RETURN_IFERR(cypher_parse_and(lex, query, &left));
    while (cypher_try_word(lex, "OR")) {
        int32 right = -1;
        int32 id;
        OG_RETURN_IFERR(cypher_parse_and(lex, query, &right));
        id = cypher_new_expr(query);
        if (id < 0) {
            return OG_ERROR;
        }
        query->exprs[id].kind = CYPHER_EXPR_OR;
        query->exprs[id].left = left;
        query->exprs[id].right = right;
        left = id;
    }
    *out = left;
    return OG_SUCCESS;
}

static status_t cypher_parse_proj(cypher_lex_t *lex, cypher_query_t *query, cypher_clause_t *clause)
{
    if (cypher_try_word(lex, "DISTINCT")) {
        clause->distinct = 1;
    }
    for (;;) {
        cypher_ret_t *ret;
        if (clause->ret_count >= CYPHER_MAX_RET) {
            OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "too many return items");
            return OG_ERROR;
        }
        ret = &clause->rets[clause->ret_count];
        OG_RETURN_IFERR(cypher_parse_expr(lex, query, &ret->expr));
        if (cypher_try_word(lex, "AS")) {
            OG_RETURN_IFERR(cypher_ident(lex, ret->alias, sizeof(ret->alias)));
        } else {
            cypher_expr_t *expr = &query->exprs[ret->expr];
            if (expr->kind == CYPHER_EXPR_PROP) {
                snprintf(ret->alias, sizeof(ret->alias), "%s.%s", expr->var, expr->prop);
            } else if (expr->var[0] != '\0') {
                snprintf(ret->alias, sizeof(ret->alias), "%s", expr->var);
            } else {
                snprintf(ret->alias, sizeof(ret->alias), "col%u", clause->ret_count);
            }
        }
        clause->ret_count++;
        if (!cypher_take(lex, ',')) {
            break;
        }
    }
    if (cypher_try_word(lex, "ORDER")) {
        OG_RETURN_IFERR(cypher_expect_word(lex, "BY"));
        for (;;) {
            cypher_order_t *order;
            if (clause->order_count >= CYPHER_MAX_ORDER) {
                OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "too many order items");
                return OG_ERROR;
            }
            order = &clause->orders[clause->order_count];
            OG_RETURN_IFERR(cypher_parse_expr(lex, query, &order->expr));
            if (cypher_try_word(lex, "DESC")) {
                order->desc = 1;
            } else {
                (void)cypher_try_word(lex, "ASC");
            }
            clause->order_count++;
            if (!cypher_take(lex, ',')) {
                break;
            }
        }
    }
    if (cypher_try_word(lex, "SKIP")) {
        clause->has_skip = 1;
        cypher_skip(lex);
        while (isdigit((unsigned char)cypher_peek(lex))) {
            clause->skip = clause->skip * 10 + (uint32)(lex->sql[lex->pos++] - '0');
        }
    }
    if (cypher_try_word(lex, "LIMIT")) {
        clause->has_limit = 1;
        cypher_skip(lex);
        while (isdigit((unsigned char)cypher_peek(lex))) {
            clause->limit = clause->limit * 10 + (uint32)(lex->sql[lex->pos++] - '0');
        }
    }
    if (cypher_try_word(lex, "WHERE")) {
        OG_RETURN_IFERR(cypher_parse_expr(lex, query, &clause->where_expr));
    }
    return OG_SUCCESS;
}

static status_t cypher_parse_match_clause(cypher_lex_t *lex, cypher_query_t *query, cypher_clause_t *clause)
{
    clause->pattern_start = query->pattern_count;
    for (;;) {
        int32 p;
        char path_var[CYPHER_NAME];
        uint8 shortest = 0;
        path_var[0] = '\0';
        if (cypher_try_word(lex, "shortestPath")) {
            shortest = CYPHER_SHORT_ONE;
        } else if (cypher_try_word(lex, "allShortestPaths")) {
            shortest = CYPHER_SHORT_ALL;
        }
        if (shortest != 0) {
            if (!cypher_take(lex, '(')) {
                OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "'(' expected");
                return OG_ERROR;
            }
        } else if (cypher_peek(lex) != '(') {
            OG_RETURN_IFERR(cypher_ident(lex, path_var, sizeof(path_var)));
            if (!cypher_take(lex, '=')) {
                OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "'=' expected");
                return OG_ERROR;
            }
            if (cypher_try_word(lex, "shortestPath")) {
                shortest = CYPHER_SHORT_ONE;
            } else if (cypher_try_word(lex, "allShortestPaths")) {
                shortest = CYPHER_SHORT_ALL;
            }
            if (shortest != 0 && !cypher_take(lex, '(')) {
                OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "'(' expected");
                return OG_ERROR;
            }
        }
        p = cypher_new_pattern(query);
        if (p < 0) {
            return OG_ERROR;
        }
        OG_RETURN_IFERR(cypher_parse_pattern_q(lex, query, &query->patterns[p]));
        snprintf(query->patterns[p].path_var, sizeof(query->patterns[p].path_var), "%s", path_var);
        query->patterns[p].shortest = shortest;
        if (shortest != 0 && !cypher_take(lex, ')')) {
            OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "')' expected");
            return OG_ERROR;
        }
        clause->pattern_count++;
        if (!cypher_take(lex, ',')) {
            break;
        }
    }
    if (cypher_try_word(lex, "WHERE")) {
        OG_RETURN_IFERR(cypher_parse_expr(lex, query, &clause->where_expr));
    }
    return OG_SUCCESS;
}

static int cypher_has_word(const char *sql, uint32 len, const char *word)
{
    uint32 i;
    uint32 wlen = (uint32)strlen(word);

    for (i = 0; i + wlen <= len; i++) {
        if (strncasecmp(sql + i, word, wlen) == 0) {
            char before = i == 0 ? ' ' : sql[i - 1];
            char after = i + wlen < len ? sql[i + wlen] : ' ';
            if (!isalnum((unsigned char)before) && before != '_' && !isalnum((unsigned char)after) && after != '_') {
                return 1;
            }
        }
    }
    return 0;
}

bool32 cypher_is_legacy_match(const char *sql, uint32 len)
{
    uint32 i;
    uint32 colons = 0;
    int in_node = 0;

    if (sql == NULL) {
        return OG_TRUE;
    }
    if (cypher_has_word(sql, len, "WITH") || cypher_has_word(sql, len, "OPTIONAL") ||
        cypher_has_word(sql, len, "UNWIND") || cypher_has_word(sql, len, "shortestPath") ||
        cypher_has_word(sql, len, "allShortestPaths")) {
        return OG_FALSE;
    }
    if (cypher_has_word(sql, len, "CREATE")) {
        const char *create = NULL;
        for (i = 0; i + 6 <= len; i++) {
            if (strncasecmp(sql + i, "CREATE", 6) == 0) {
                create = sql + i + 6;
                break;
            }
        }
        if (create != NULL) {
            while (*create != '\0' && isspace((unsigned char)*create)) {
                create++;
            }
            /* MATCH (a),(b) CREATE (a)-[:T]->(b) stays on the old path.
             * CREATE that introduces a labelled vertex uses the new parser. */
            if (*create == '(') {
                const char *p = create + 1;
                while (*p != '\0' && *p != ')' && *p != ':') {
                    p++;
                }
                if (*p == ':') {
                    return OG_FALSE;
                }
            }
        }
        return OG_TRUE;
    }
    if (cypher_has_word(sql, len, "WHERE") || cypher_has_word(sql, len, "ORDER") || cypher_has_word(sql, len, "SKIP") ||
        cypher_has_word(sql, len, "LIMIT") || cypher_has_word(sql, len, "DISTINCT") || strchr(sql, '*') != NULL) {
        return OG_FALSE;
    }
    for (i = 0; i + 5 < len; i++) {
        if (strncasecmp(sql + i, "MATCH", 5) == 0 && i > 0) {
            return OG_FALSE;
        }
    }
    for (i = 0; i < len; i++) {
        if (sql[i] == '(') {
            in_node = 1;
            colons = 0;
        } else if (sql[i] == ')') {
            in_node = 0;
        } else if (in_node && sql[i] == ':') {
            colons++;
            if (colons > 1) {
                return OG_FALSE;
            }
        }
    }
    if (cypher_has_word(sql, len, "AS") && !cypher_has_word(sql, len, "SCN")) {
        const char *ret = NULL;
        for (i = 0; i + 6 <= len; i++) {
            if (strncasecmp(sql + i, "RETURN", 6) == 0) {
                ret = sql + i;
                break;
            }
        }
        if (ret != NULL && cypher_has_word(ret, (uint32)(sql + len - ret), "AS")) {
            return OG_FALSE;
        }
    }
    if (cypher_has_word(sql, len, "coalesce") || cypher_has_word(sql, len, "toInteger") ||
        cypher_has_word(sql, len, "COUNT")) {
        return OG_FALSE;
    }
    return OG_TRUE;
}

status_t cypher_parse_query(const char *sql, uint32 len, cypher_query_t *query)
{
    cypher_lex_t lex;
    uint32 i;
    uint8 saw_return = 0;

    memset(query, 0, sizeof(*query));
    query->where_expr = -1;
    lex.sql = sql;
    lex.len = len;
    lex.pos = 0;
    if (cypher_try_word(&lex, "EXPLAIN")) {
        query->explain = 1;
    }
    while (lex.pos < lex.len) {
        cypher_clause_t *clause;
        cypher_skip(&lex);
        if (lex.pos >= lex.len || lex.sql[lex.pos] == ';') {
            break;
        }
        if (query->clause_count >= CYPHER_MAX_CLAUSE) {
            OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "too many clauses");
            return OG_ERROR;
        }
        clause = &query->clauses[query->clause_count];
        memset(clause, 0, sizeof(*clause));
        clause->where_expr = -1;
        clause->unwind_expr = -1;
        if (cypher_try_word(&lex, "OPTIONAL")) {
            OG_RETURN_IFERR(cypher_expect_word(&lex, "MATCH"));
            clause->kind = CYPHER_CLAUSE_OPTIONAL;
            OG_RETURN_IFERR(cypher_parse_match_clause(&lex, query, clause));
        } else if (cypher_try_word(&lex, "MATCH")) {
            clause->kind = CYPHER_CLAUSE_MATCH;
            OG_RETURN_IFERR(cypher_parse_match_clause(&lex, query, clause));
        } else if (cypher_try_word(&lex, "WITH")) {
            clause->kind = CYPHER_CLAUSE_WITH;
            OG_RETURN_IFERR(cypher_parse_proj(&lex, query, clause));
        } else if (cypher_try_word(&lex, "UNWIND")) {
            clause->kind = CYPHER_CLAUSE_UNWIND;
            OG_RETURN_IFERR(cypher_parse_expr(&lex, query, &clause->unwind_expr));
            OG_RETURN_IFERR(cypher_expect_word(&lex, "AS"));
            OG_RETURN_IFERR(cypher_ident(&lex, clause->unwind_alias, sizeof(clause->unwind_alias)));
        } else if (cypher_try_word(&lex, "CREATE")) {
            clause->kind = CYPHER_CLAUSE_CREATE;
            query->has_write = 1;
            clause->pattern_start = query->pattern_count;
            for (;;) {
                int32 p = cypher_new_pattern(query);
                if (p < 0) {
                    return OG_ERROR;
                }
                OG_RETURN_IFERR(cypher_parse_pattern_q(&lex, query, &query->patterns[p]));
                clause->pattern_count++;
                if (!cypher_take(&lex, ',')) {
                    break;
                }
            }
        } else if (cypher_try_word(&lex, "DETACH")) {
            clause->kind = CYPHER_CLAUSE_DELETE;
            clause->detach = 1;
            query->has_write = 1;
            OG_RETURN_IFERR(cypher_expect_word(&lex, "DELETE"));
            OG_RETURN_IFERR(cypher_ident(&lex, clause->set_var, sizeof(clause->set_var)));
        } else if (cypher_try_word(&lex, "DELETE")) {
            clause->kind = CYPHER_CLAUSE_DELETE;
            query->has_write = 1;
            OG_RETURN_IFERR(cypher_ident(&lex, clause->set_var, sizeof(clause->set_var)));
        } else if (cypher_try_word(&lex, "REMOVE")) {
            clause->kind = CYPHER_CLAUSE_REMOVE;
            query->has_write = 1;
            OG_RETURN_IFERR(cypher_ident(&lex, clause->set_var, sizeof(clause->set_var)));
            if (!cypher_take(&lex, ':')) {
                OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "REMOVE label expected");
                return OG_ERROR;
            }
            OG_RETURN_IFERR(cypher_ident(&lex, clause->set_prop, sizeof(clause->set_prop)));
        } else if (cypher_try_word(&lex, "SET")) {
            clause->kind = CYPHER_CLAUSE_SET;
            query->has_write = 1;
            OG_RETURN_IFERR(cypher_ident(&lex, clause->set_var, sizeof(clause->set_var)));
            if (cypher_take(&lex, ':')) {
                clause->set_label = 1;
                OG_RETURN_IFERR(cypher_ident(&lex, clause->set_prop, sizeof(clause->set_prop)));
                query->clause_count++;
                continue;
            }
            if (!cypher_take(&lex, '.')) {
                OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "SET property expected");
                return OG_ERROR;
            }
            OG_RETURN_IFERR(cypher_ident(&lex, clause->set_prop, sizeof(clause->set_prop)));
            if (!cypher_take(&lex, '=')) {
                OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "SET value expected");
                return OG_ERROR;
            }
            cypher_skip(&lex);
            {
                uint32 n = 0;
                if (lex.sql[lex.pos] == '\'' || lex.sql[lex.pos] == '"') {
                    char q = lex.sql[lex.pos++];
                    while (lex.pos < lex.len && lex.sql[lex.pos] != q && n + 1 < sizeof(clause->set_value)) {
                        clause->set_value[n++] = lex.sql[lex.pos++];
                    }
                    if (lex.pos < lex.len && lex.sql[lex.pos] == q) {
                        lex.pos++;
                    }
                } else {
                    while (lex.pos < lex.len && lex.sql[lex.pos] != ' ' && lex.sql[lex.pos] != '\n' &&
                        lex.sql[lex.pos] != ';' && n + 1 < sizeof(clause->set_value)) {
                        clause->set_value[n++] = lex.sql[lex.pos++];
                    }
                }
                clause->set_value[n] = '\0';
            }
        } else if (cypher_try_word(&lex, "RETURN")) {
            clause->kind = CYPHER_CLAUSE_RETURN;
            OG_RETURN_IFERR(cypher_parse_proj(&lex, query, clause));
            saw_return = 1;
            query->clause_count++;
            break;
        } else {
            OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "cypher clause");
            return OG_ERROR;
        }
        query->clause_count++;
    }
    if (cypher_try_word(&lex, "AS")) {
        uint64 scn = 0;
        OG_RETURN_IFERR(cypher_expect_word(&lex, "OF"));
        OG_RETURN_IFERR(cypher_expect_word(&lex, "SCN"));
        cypher_skip(&lex);
        if (!isdigit((unsigned char)cypher_peek(&lex))) {
            OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "scn expected");
            return OG_ERROR;
        }
        while (isdigit((unsigned char)lex.sql[lex.pos])) {
            scn = scn * 10 + (uint64)(lex.sql[lex.pos++] - '0');
        }
        query->as_of_set = 1;
        query->as_of_scn = scn;
    }
    cypher_skip(&lex);
    if (lex.pos < lex.len && lex.sql[lex.pos] == ';') {
        lex.pos++;
        cypher_skip(&lex);
    }
    if (lex.pos < lex.len) {
        OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "unexpected cypher text");
        return OG_ERROR;
    }
    if (!saw_return && !query->has_write) {
        OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "RETURN");
        return OG_ERROR;
    }
    /* Keep M10 fields populated from the first MATCH and the RETURN clause. */
    for (i = 0; i < query->clause_count; i++) {
        cypher_clause_t *clause = &query->clauses[i];
        if ((clause->kind == CYPHER_CLAUSE_MATCH || clause->kind == CYPHER_CLAUSE_OPTIONAL) &&
            query->pattern_count > 0 && query->where_expr < 0) {
            query->where_expr = clause->where_expr;
        }
        if (clause->kind == CYPHER_CLAUSE_RETURN || (clause->kind == CYPHER_CLAUSE_WITH && query->ret_count == 0)) {
            query->distinct = clause->distinct;
            query->has_skip = clause->has_skip;
            query->has_limit = clause->has_limit;
            query->skip = clause->skip;
            query->limit = clause->limit;
            query->ret_count = clause->ret_count;
            memcpy(query->rets, clause->rets, sizeof(clause->rets));
            query->order_count = clause->order_count;
            memcpy(query->orders, clause->orders, sizeof(clause->orders));
        }
    }
    if (saw_return) {
        cypher_clause_t *ret = &query->clauses[query->clause_count - 1];
        query->ret_count = ret->ret_count;
        memcpy(query->rets, ret->rets, sizeof(ret->rets));
        query->distinct = ret->distinct;
        query->order_count = ret->order_count;
        memcpy(query->orders, ret->orders, sizeof(ret->orders));
        query->has_skip = ret->has_skip;
        query->skip = ret->skip;
        query->has_limit = ret->has_limit;
        query->limit = ret->limit;
        for (i = 0; i < query->ret_count; i++) {
            snprintf(query->col_name[i], sizeof(query->col_name[i]), "%s", query->rets[i].alias);
        }
        query->col_count = query->ret_count;
    }
    return OG_SUCCESS;
}
