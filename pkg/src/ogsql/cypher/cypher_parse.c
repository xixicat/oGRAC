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

static void cypher_skip(cypher_lex_t *lex)
{
    while (lex->pos < lex->len && isspace((unsigned char)lex->sql[lex->pos])) {
        lex->pos++;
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
    if (query->expr_count >= CYPHER_MAX_EXPR) {
        OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "expression limit");
        return -1;
    }
    memset(&query->exprs[query->expr_count], 0, sizeof(cypher_expr_t));
    query->exprs[query->expr_count].left = -1;
    query->exprs[query->expr_count].right = -1;
    query->exprs[query->expr_count].arg = -1;
    return (int32)query->expr_count++;
}

static status_t cypher_parse_expr(cypher_lex_t *lex, cypher_query_t *query, int32 *out);
static status_t cypher_parse_where(cypher_lex_t *lex, cypher_query_t *query);

static status_t cypher_parse_primary(cypher_lex_t *lex, cypher_query_t *query, int32 *out)
{
    int32 id;
    char name[CYPHER_NAME];

    if (cypher_take(lex, '(')) {
        OG_RETURN_IFERR(cypher_parse_expr(lex, query, out));
        if (!cypher_take(lex, ')')) {
            OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "')' expected");
            return OG_ERROR;
        }
        return OG_SUCCESS;
    }
    if (cypher_peek(lex) == '\'' || cypher_peek(lex) == '"') {
        char quote = (char)cypher_peek(lex);
        uint32 n = 0;
        lex->pos++;
        id = cypher_new_expr(query);
        if (id < 0) {
            return OG_ERROR;
        }
        query->exprs[id].kind = CYPHER_EXPR_LITERAL;
        while (lex->pos < lex->len && lex->sql[lex->pos] != quote) {
            if (n + 1 >= CYPHER_TEXT) {
                OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "literal too long");
                return OG_ERROR;
            }
            query->exprs[id].text[n++] = lex->sql[lex->pos++];
        }
        if (lex->pos >= lex->len) {
            OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "unterminated literal");
            return OG_ERROR;
        }
        lex->pos++;
        query->exprs[id].text[n] = '\0';
        *out = id;
        return OG_SUCCESS;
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
        return OG_SUCCESS;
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
        return OG_SUCCESS;
    }
    OG_RETURN_IFERR(cypher_ident(lex, name, sizeof(name)));
    if (cypher_word_eq(name, "ALL") && cypher_take(lex, '(')) {
        char elem[CYPHER_NAME];
        char path[CYPHER_NAME];
        int32 pred = -1;
        int32 id;
        OG_RETURN_IFERR(cypher_ident(lex, elem, sizeof(elem)));
        OG_RETURN_IFERR(cypher_expect_word(lex, "IN"));
        OG_RETURN_IFERR(cypher_expect_word(lex, "relationships"));
        if (!cypher_take(lex, '(')) {
            OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "'(' expected");
            return OG_ERROR;
        }
        OG_RETURN_IFERR(cypher_ident(lex, path, sizeof(path)));
        if (!cypher_take(lex, ')')) {
            OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "')' expected");
            return OG_ERROR;
        }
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
        snprintf(query->exprs[id].var, sizeof(query->exprs[id].var), "%s", path);
        snprintf(query->exprs[id].prop, sizeof(query->exprs[id].prop), "%s", elem);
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
    if (cypher_take(lex, '(')) {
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
        if (!cypher_word_eq(name, "ALL")) {
            OG_RETURN_IFERR(cypher_parse_expr(lex, query, &arg));
        }
        if (cypher_word_eq(name, "id") || cypher_word_eq(name, "coalesce") || cypher_word_eq(name, "toInteger") ||
            cypher_word_eq(name, "length") || cypher_word_eq(name, "COUNT") || cypher_word_eq(name, "SUM") ||
            cypher_word_eq(name, "MIN") || cypher_word_eq(name, "MAX") || cypher_word_eq(name, "AVG")) {
            int32 second = -1;
            if (cypher_word_eq(name, "coalesce") && cypher_take(lex, ',')) {
                OG_RETURN_IFERR(cypher_parse_expr(lex, query, &second));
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
            query->exprs[id].right = second;
            if (cypher_word_eq(name, "id")) {
                query->exprs[id].kind = CYPHER_EXPR_ID;
                snprintf(query->exprs[id].var, sizeof(query->exprs[id].var), "%s", query->exprs[arg].var);
            } else if (cypher_word_eq(name, "coalesce")) {
                query->exprs[id].kind = CYPHER_EXPR_COALESCE;
            } else if (cypher_word_eq(name, "toInteger")) {
                query->exprs[id].kind = CYPHER_EXPR_TOINTEGER;
            } else if (cypher_word_eq(name, "length")) {
                query->exprs[id].kind = CYPHER_EXPR_LENGTH;
                snprintf(query->exprs[id].var, sizeof(query->exprs[id].var), "%s", query->exprs[arg].var);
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
        if (cypher_word_eq(name, "relationships") || cypher_word_eq(name, "nodes") || cypher_word_eq(name, "startNode") ||
            cypher_word_eq(name, "endNode")) {
            OG_THROW_ERROR(ERR_CAPABILITY_NOT_SUPPORT, name);
            return OG_ERROR;
        }
        OG_THROW_ERROR(ERR_CAPABILITY_NOT_SUPPORT, name);
        return OG_ERROR;
    }
    if (cypher_take(lex, '.')) {
        char prop[CYPHER_NAME];
        OG_RETURN_IFERR(cypher_ident(lex, prop, sizeof(prop)));
        id = cypher_new_expr(query);
        if (id < 0) {
            return OG_ERROR;
        }
        query->exprs[id].kind = CYPHER_EXPR_PROP;
        snprintf(query->exprs[id].var, sizeof(query->exprs[id].var), "%s", name);
        snprintf(query->exprs[id].prop, sizeof(query->exprs[id].prop), "%s", prop);
        *out = id;
        return OG_SUCCESS;
    }
    id = cypher_new_expr(query);
    if (id < 0) {
        return OG_ERROR;
    }
    query->exprs[id].kind = CYPHER_EXPR_VAR;
    snprintf(query->exprs[id].var, sizeof(query->exprs[id].var), "%s", name);
    *out = id;
    return OG_SUCCESS;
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
    return cypher_parse_primary(lex, query, out);
}

static status_t cypher_parse_cmp(cypher_lex_t *lex, cypher_query_t *query, int32 *out)
{
    int32 left = -1;
    uint8 cmp = 0;
    uint8 not_null = 0;

    OG_RETURN_IFERR(cypher_parse_not(lex, query, &left));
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
        OG_RETURN_IFERR(cypher_parse_not(lex, query, &right));
        id = cypher_new_expr(query);
        if (id < 0) {
            return OG_ERROR;
        }
        query->exprs[id].kind = CYPHER_EXPR_CMP;
        query->exprs[id].cmp = cmp;
        query->exprs[id].left = left;
        query->exprs[id].right = right;
        *out = id;
        return OG_SUCCESS;
    }
    *out = left;
    return OG_SUCCESS;
}

static status_t cypher_parse_and(cypher_lex_t *lex, cypher_query_t *query, int32 *out)
{
    int32 left = -1;

    OG_RETURN_IFERR(cypher_parse_cmp(lex, query, &left));
    while (cypher_try_word(lex, "AND")) {
        int32 right = -1;
        int32 id;
        OG_RETURN_IFERR(cypher_parse_cmp(lex, query, &right));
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

static status_t cypher_parse_value(cypher_lex_t *lex, char *out, uint32 cap, uint8 *is_param)
{
    uint32 n = 0;

    *is_param = 0;
    cypher_skip(lex);
    if (lex->pos < lex->len && lex->sql[lex->pos] == '$') {
        lex->pos++;
        *is_param = 1;
        return cypher_ident(lex, out, cap);
    }
    if (lex->pos < lex->len && (lex->sql[lex->pos] == '\'' || lex->sql[lex->pos] == '"')) {
        char quote = lex->sql[lex->pos++];
        while (lex->pos < lex->len && lex->sql[lex->pos] != quote) {
            if (n + 1 >= cap) {
                OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "property value too long");
                return OG_ERROR;
            }
            out[n++] = lex->sql[lex->pos++];
        }
        if (lex->pos >= lex->len) {
            OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "unterminated property");
            return OG_ERROR;
        }
        lex->pos++;
        out[n] = '\0';
        return OG_SUCCESS;
    }
    while (lex->pos < lex->len && lex->sql[lex->pos] != ',' && lex->sql[lex->pos] != '}' &&
        !isspace((unsigned char)lex->sql[lex->pos])) {
        if (n + 1 >= cap) {
            OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "property value too long");
            return OG_ERROR;
        }
        out[n++] = lex->sql[lex->pos++];
    }
    out[n] = '\0';
    if (n == 0) {
        OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "property value expected");
        return OG_ERROR;
    }
    return OG_SUCCESS;
}

static status_t cypher_parse_node(cypher_lex_t *lex, cypher_node_t *node)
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
            if (node->prop_count >= CYPHER_MAX_PROP) {
                OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "too many properties");
                return OG_ERROR;
            }
            OG_RETURN_IFERR(cypher_ident(lex, node->prop_name[node->prop_count], CYPHER_NAME));
            if (!cypher_take(lex, ':')) {
                OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "':' expected");
                return OG_ERROR;
            }
            OG_RETURN_IFERR(cypher_parse_value(lex, node->prop_value[node->prop_count], CYPHER_TEXT,
                &node->prop_is_param[node->prop_count]));
            node->prop_count++;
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

static status_t cypher_parse_rel(cypher_lex_t *lex, cypher_rel_t *rel)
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
        OG_RETURN_IFERR(cypher_ident(lex, rel->type, sizeof(rel->type)));
        if (cypher_peek(lex) == '|') {
            OG_THROW_ERROR(ERR_CAPABILITY_NOT_SUPPORT, "parallel edge types");
            return OG_ERROR;
        }
    }
    if (rel->type[0] == '\0') {
        OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "edge type expected");
        return OG_ERROR;
    }
    if (cypher_take(lex, '*')) {
        uint32 min_hops = 1;
        uint32 max_hops = 0;
        if (isdigit((unsigned char)cypher_peek(lex))) {
            min_hops = 0;
            while (isdigit((unsigned char)cypher_peek(lex))) {
                min_hops = min_hops * 10 + (uint32)(lex->sql[lex->pos++] - '0');
            }
        }
        if (!cypher_take(lex, '.' ) || !cypher_take(lex, '.')) {
            OG_THROW_ERROR(ERR_CAPABILITY_NOT_SUPPORT, "unbounded path");
            return OG_ERROR;
        }
        if (!isdigit((unsigned char)cypher_peek(lex))) {
            OG_THROW_ERROR(ERR_CAPABILITY_NOT_SUPPORT, "unbounded path");
            return OG_ERROR;
        }
        while (isdigit((unsigned char)cypher_peek(lex))) {
            max_hops = max_hops * 10 + (uint32)(lex->sql[lex->pos++] - '0');
        }
        if (min_hops < 1 || max_hops < min_hops || max_hops > 6) {
            OG_THROW_ERROR(ERR_INVALID_PARAMETER, "path length");
            return OG_ERROR;
        }
        rel->min_hops = (uint8)min_hops;
        rel->max_hops = (uint8)max_hops;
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
    } else if (rel->dir == 2) {
        rel->dir = 2;
    }
    return OG_SUCCESS;
}

static status_t cypher_parse_pattern(cypher_lex_t *lex, cypher_pattern_t *pattern)
{
    memset(pattern, 0, sizeof(*pattern));
    OG_RETURN_IFERR(cypher_parse_node(lex, &pattern->nodes[0]));
    pattern->node_count = 1;
    while (cypher_peek(lex) == '-' || cypher_peek(lex) == '<') {
        if (pattern->rel_count >= CYPHER_MAX_REL) {
            OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "pattern too long");
            return OG_ERROR;
        }
        OG_RETURN_IFERR(cypher_parse_rel(lex, &pattern->rels[pattern->rel_count]));
        pattern->rel_count++;
        OG_RETURN_IFERR(cypher_parse_node(lex, &pattern->nodes[pattern->node_count]));
        pattern->node_count++;
    }
    return OG_SUCCESS;
}

static status_t cypher_parse_where(cypher_lex_t *lex, cypher_query_t *query)
{
    return cypher_parse_expr(lex, query, &query->where_expr);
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
    if (cypher_has_word(sql, len, "CREATE")) {
        return OG_TRUE;
    }
    if (cypher_has_word(sql, len, "WHERE") || cypher_has_word(sql, len, "ORDER") || cypher_has_word(sql, len, "SKIP") ||
        cypher_has_word(sql, len, "LIMIT") || cypher_has_word(sql, len, "DISTINCT") || cypher_has_word(sql, len, "WITH") ||
        cypher_has_word(sql, len, "OPTIONAL") || cypher_has_word(sql, len, "UNWIND") || strchr(sql, '*') != NULL) {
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
        /* RETURN aliases use AS. AS OF SCN stays on the old path. */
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

    memset(query, 0, sizeof(*query));
    query->where_expr = -1;
    lex.sql = sql;
    lex.len = len;
    lex.pos = 0;
    if (cypher_try_word(&lex, "EXPLAIN")) {
        query->explain = 1;
    }
    if (cypher_try_word(&lex, "WITH") || cypher_try_word(&lex, "OPTIONAL") || cypher_try_word(&lex, "UNWIND") ||
        cypher_try_word(&lex, "CREATE") || cypher_try_word(&lex, "SET") || cypher_try_word(&lex, "REMOVE") ||
        cypher_try_word(&lex, "DELETE")) {
        OG_THROW_ERROR(ERR_CAPABILITY_NOT_SUPPORT, "cypher clause");
        return OG_ERROR;
    }
    for (;;) {
        cypher_pattern_t *pattern;
        char path_var[CYPHER_NAME];
        if (query->pattern_count >= CYPHER_MAX_PAT) {
            OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "too many patterns");
            return OG_ERROR;
        }
        OG_RETURN_IFERR(cypher_expect_word(&lex, "MATCH"));
        pattern = &query->patterns[query->pattern_count];
        path_var[0] = '\0';
        if (cypher_peek(&lex) != '(') {
            OG_RETURN_IFERR(cypher_ident(&lex, path_var, sizeof(path_var)));
            if (!cypher_take(&lex, '=')) {
                OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "'=' expected");
                return OG_ERROR;
            }
        }
        OG_RETURN_IFERR(cypher_parse_pattern(&lex, pattern));
        snprintf(pattern->path_var, sizeof(pattern->path_var), "%s", path_var);
        query->pattern_count++;
        if (cypher_try_word(&lex, "WHERE")) {
            int32 clause = -1;
            OG_RETURN_IFERR(cypher_parse_expr(&lex, query, &clause));
            if (query->where_expr < 0) {
                query->where_expr = clause;
            } else {
                int32 both = cypher_new_expr(query);
                if (both < 0) {
                    return OG_ERROR;
                }
                query->exprs[both].kind = CYPHER_EXPR_AND;
                query->exprs[both].left = query->where_expr;
                query->exprs[both].right = clause;
                query->where_expr = both;
            }
        }
        {
            uint32 save = lex.pos;
            if (!cypher_try_word(&lex, "MATCH")) {
                break;
            }
            lex.pos = save;
        }
    }
    OG_RETURN_IFERR(cypher_expect_word(&lex, "RETURN"));
    if (cypher_try_word(&lex, "DISTINCT")) {
        query->distinct = 1;
    }
    for (;;) {
        cypher_ret_t *ret;
        if (query->ret_count >= CYPHER_MAX_RET) {
            OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "too many return items");
            return OG_ERROR;
        }
        ret = &query->rets[query->ret_count];
        OG_RETURN_IFERR(cypher_parse_expr(&lex, query, &ret->expr));
        if (cypher_try_word(&lex, "AS")) {
            OG_RETURN_IFERR(cypher_ident(&lex, ret->alias, sizeof(ret->alias)));
        } else {
            cypher_expr_t *expr = &query->exprs[ret->expr];
            if (expr->kind == CYPHER_EXPR_PROP) {
                snprintf(ret->alias, sizeof(ret->alias), "%s.%s", expr->var, expr->prop);
            } else if (expr->var[0] != '\0') {
                snprintf(ret->alias, sizeof(ret->alias), "%s", expr->var);
            } else {
                snprintf(ret->alias, sizeof(ret->alias), "col%u", query->ret_count);
            }
        }
        query->ret_count++;
        if (!cypher_take(&lex, ',')) {
            break;
        }
    }
    if (cypher_try_word(&lex, "ORDER")) {
        OG_RETURN_IFERR(cypher_expect_word(&lex, "BY"));
        for (;;) {
            cypher_order_t *order;
            if (query->order_count >= CYPHER_MAX_ORDER) {
                OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "too many order items");
                return OG_ERROR;
            }
            order = &query->orders[query->order_count];
            OG_RETURN_IFERR(cypher_parse_expr(&lex, query, &order->expr));
            if (cypher_try_word(&lex, "DESC")) {
                order->desc = 1;
            } else {
                (void)cypher_try_word(&lex, "ASC");
            }
            query->order_count++;
            if (!cypher_take(&lex, ',')) {
                break;
            }
        }
    }
    if (cypher_try_word(&lex, "SKIP")) {
        query->has_skip = 1;
        query->skip = 0;
        cypher_skip(&lex);
        while (isdigit((unsigned char)cypher_peek(&lex))) {
            query->skip = query->skip * 10 + (uint32)(lex.sql[lex.pos++] - '0');
        }
    }
    if (cypher_try_word(&lex, "LIMIT")) {
        query->has_limit = 1;
        query->limit = 0;
        cypher_skip(&lex);
        while (isdigit((unsigned char)cypher_peek(&lex))) {
            query->limit = query->limit * 10 + (uint32)(lex.sql[lex.pos++] - '0');
        }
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
    for (i = 0; i < query->ret_count; i++) {
        snprintf(query->col_name[i], sizeof(query->col_name[i]), "%s", query->rets[i].alias);
    }
    query->col_count = query->ret_count;
    return OG_SUCCESS;
}
