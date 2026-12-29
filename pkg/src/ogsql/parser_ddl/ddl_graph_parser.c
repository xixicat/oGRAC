/* -------------------------------------------------------------------------
 *  This file is part of the oGRAC project.
 * Copyright (c) 2024 Huawei Technologies Co.,Ltd.
 *
 * oGRAC is licensed under Mulan PSL v2.
 * You can use this software according to the terms and conditions of the Mulan PSL v2.
 * You may obtain a copy of Mulan PSL v2 at:
 *
 *          http://license.coscl.org.cn/MulanPSL2
 *
 * THIS SOFTWARE IS PROVIDED ON AN "AS IS" BASIS, WITHOUT WARRANTIES OF ANY KIND,
 * EITHER EXPRESS OR IMPLIED, INCLUDING BUT NOT LIMITED TO NON-INFRINGEMENT,
 * MERCHANTABILITY OR FIT FOR A PARTICULAR PURPOSE.
 * See the Mulan PSL v2 for more details.
 * -------------------------------------------------------------------------
 *
 * ddl_graph_parser.c
 *
 *
 * IDENTIFICATION
 * src/ogsql/parser_ddl/ddl_graph_parser.c
 *
 * -------------------------------------------------------------------------
 */
#include "ddl_parser.h"
#include "knl_graph_ddl.h"
#include "knl_graph_vertex.h"
#include "cypher_parse.h"
#include "cypher_exec.h"
#include "ogsql_parser.h"
#include "cm_lex.h"
#include "cm_text.h"
#include "cm_error.h"
#include <stdlib.h>
#include <string.h>

static status_t graph_copy_word(word_t *word, char *dst, uint32 dst_size)
{
    text_t *text = &word->text.value;

    if (text->len == 0 || text->len >= dst_size) {
        OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "graph name is empty or too long");
        return OG_ERROR;
    }
    return cm_text2str(text, dst, dst_size);
}

static status_t graph_fetch_name(lex_t *lex, char *dst, uint32 dst_size)
{
    word_t word;

    OG_RETURN_IFERR(lex_expected_fetch(lex, &word));
    if (word.type == WORD_TYPE_EOF) {
        OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "name expected");
        return OG_ERROR;
    }
    return graph_copy_word(&word, dst, dst_size);
}

static status_t graph_set_schema(sql_stmt_t *stmt, graph_ddl_def_t *def)
{
    errno_t err;

    if (stmt->session->curr_schema[0] == '\0') {
        OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "current schema is empty");
        return OG_ERROR;
    }
    err = strcpy_s(def->schema, sizeof(def->schema), stmt->session->curr_schema);
    if (err != EOK) {
        OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "schema name is too long");
        return OG_ERROR;
    }
    return OG_SUCCESS;
}

static status_t graph_alloc_def(sql_stmt_t *stmt, graph_ddl_def_t **def)
{
    errno_t err;

    OG_RETURN_IFERR(sql_alloc_mem(stmt->context, sizeof(graph_ddl_def_t), (void **)def));
    err = memset_s(*def, sizeof(graph_ddl_def_t), 0, sizeof(graph_ddl_def_t));
    if (err != EOK) {
        OG_THROW_ERROR(ERR_SYSTEM_CALL, err);
        return OG_ERROR;
    }
    (*def)->virtual_partitions = 4;
    (*def)->placement_partitions = 4;
    (*def)->consistency = GRAPH_CONSISTENCY_STATEMENT;
    (*def)->eid_layout = GRAPH_EID_LAYOUT_V1;
    return graph_set_schema(stmt, *def);
}

static bool32 graph_text_has(text_t *text, const char *word)
{
    uint32 i;
    uint32 word_len = (uint32)strlen(word);

    if (text->len < word_len) {
        return OG_FALSE;
    }
    for (i = 0; i + word_len <= text->len; i++) {
        text_t part;
        part.str = text->str + i;
        part.len = word_len;
        if (cm_text_str_equal_ins(&part, word)) {
            return OG_TRUE;
        }
    }
    return OG_FALSE;
}

static status_t graph_parse_datatype(lex_t *lex, graph_prop_def_t *prop)
{
    word_t word;
    bool32 has_bracket = OG_FALSE;

    OG_RETURN_IFERR(lex_expected_fetch(lex, &word));
    if (cm_text_str_equal_ins(&word.text.value, "INTEGER") || cm_text_str_equal_ins(&word.text.value, "INT")) {
        prop->datatype = OG_TYPE_INTEGER;
        prop->size = 4;
    } else if (cm_text_str_equal_ins(&word.text.value, "BIGINT")) {
        prop->datatype = OG_TYPE_BIGINT;
        prop->size = 8;
    } else if (cm_text_str_equal_ins(&word.text.value, "SMALLINT")) {
        prop->datatype = OG_TYPE_SMALLINT;
        prop->size = 2;
    } else if (cm_text_str_equal_ins(&word.text.value, "TINYINT")) {
        prop->datatype = OG_TYPE_TINYINT;
        prop->size = 1;
    } else if (cm_text_str_equal_ins(&word.text.value, "FLOAT")) {
        prop->datatype = OG_TYPE_FLOAT;
        prop->size = 4;
    } else if (cm_text_str_equal_ins(&word.text.value, "DOUBLE") || cm_text_str_equal_ins(&word.text.value, "REAL")) {
        prop->datatype = OG_TYPE_REAL;
        prop->size = 8;
    } else if (cm_text_str_equal_ins(&word.text.value, "NUMBER") || cm_text_str_equal_ins(&word.text.value, "DECIMAL")) {
        prop->datatype = OG_TYPE_NUMBER;
        prop->size = 22;
    } else if (cm_text_str_equal_ins(&word.text.value, "TIMESTAMP") || cm_text_str_equal_ins(&word.text.value, "DATE")) {
        prop->datatype = cm_text_str_equal_ins(&word.text.value, "DATE") ? OG_TYPE_DATE : OG_TYPE_TIMESTAMP;
        prop->size = 8;
    } else if (cm_text_str_equal_ins(&word.text.value, "BOOLEAN")) {
        prop->datatype = OG_TYPE_BOOLEAN;
        prop->size = 4;
    } else if (cm_text_str_equal_ins(&word.text.value, "JSON")) {
        prop->datatype = OG_TYPE_VARCHAR;
        prop->size = 4000;
    } else if (cm_text_str_equal_ins(&word.text.value, "VARCHAR") ||
        cm_text_str_equal_ins(&word.text.value, "VARCHAR2") || cm_text_str_equal_ins(&word.text.value, "CHAR")) {
        uint32 size = 0;
        word_t bracket;
        prop->datatype = cm_text_str_equal_ins(&word.text.value, "CHAR") ? OG_TYPE_CHAR : OG_TYPE_VARCHAR;
        OG_RETURN_IFERR(lex_try_fetch_bracket(lex, &bracket, &has_bracket));
        if (!has_bracket) {
            OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "character type length expected");
            return OG_ERROR;
        }
        size = 0;
        for (uint32 i = 0; i < bracket.text.len && bracket.text.str[i] >= '0' && bracket.text.str[i] <= '9'; i++) {
            size = size * 10 + (uint32)(bracket.text.str[i] - '0');
        }
        if (size == 0 || size > 8000) {
            OG_THROW_ERROR(ERR_INVALID_PARAMETER, "character length");
            return OG_ERROR;
        }
        prop->size = (uint16)size;
    } else {
        OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "unsupported graph property type");
        return OG_ERROR;
    }
    prop->nullable = 1;
    if (lex_try_fetch(lex, "NOT", &has_bracket) != OG_SUCCESS) {
        return OG_ERROR;
    }
    if (has_bracket) {
        OG_RETURN_IFERR(lex_expected_fetch_word(lex, "NULL"));
        prop->nullable = 0;
    }
    return OG_SUCCESS;
}

static status_t graph_parse_column_text(lex_t *lex, graph_ddl_def_t *def, sql_text_t *text)
{
    if (text->len == 0) {
        return OG_SUCCESS;
    }
    OG_RETURN_IFERR(lex_push(lex, text));
    for (;;) {
        word_t word;
        status_t status = lex_fetch(lex, &word);
        if (status != OG_SUCCESS) {
            lex_pop(lex);
            return OG_ERROR;
        }
        if (word.type == WORD_TYPE_EOF) {
            break;
        }
        if (cm_text_str_equal_ins(&word.text.value, ",")) {
            continue;
        }
        if (cm_text_str_equal_ins(&word.text.value, "EXTERNAL")) {
            word_t key_bracket;
            bool32 key_bracket_found = OG_FALSE;
            if (lex_expected_fetch_word(lex, "KEY") != OG_SUCCESS ||
                lex_try_fetch_bracket(lex, &key_bracket, &key_bracket_found) != OG_SUCCESS) {
                lex_pop(lex);
                return OG_ERROR;
            }
            continue;
        }
        if (def->prop_count >= GRAPH_MAX_PROPS) {
            lex_pop(lex);
            OG_THROW_ERROR(ERR_INVALID_PARAMETER, "property count");
            return OG_ERROR;
        }
        if (graph_copy_word(&word, def->props[def->prop_count].name, GRAPH_NAME_LEN) != OG_SUCCESS ||
            graph_parse_datatype(lex, &def->props[def->prop_count]) != OG_SUCCESS) {
            lex_pop(lex);
            return OG_ERROR;
        }
        def->prop_count++;
    }
    lex_pop(lex);
    return OG_SUCCESS;
}

static status_t graph_parse_columns(lex_t *lex, graph_ddl_def_t *def)
{
    word_t bracket;
    bool32 has_bracket = OG_FALSE;

    OG_RETURN_IFERR(lex_try_fetch_bracket(lex, &bracket, &has_bracket));
    if (!has_bracket) {
        return OG_SUCCESS;
    }
    return graph_parse_column_text(lex, def, &bracket.text);
}

static status_t graph_parse_storage(lex_t *lex, graph_ddl_def_t *def)
{
    word_t bracket;
    bool32 found = OG_FALSE;

    OG_RETURN_IFERR(lex_try_fetch_bracket(lex, &bracket, &found));
    if (!found) {
        OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "STORAGE options expected");
        return OG_ERROR;
    }
    if (graph_text_has(&bracket.text.value, "SUPER")) {
        def->clause_flags |= GRAPH_DDL_SUPER_NODE_POLICY;
    }
    if (graph_text_has(&bracket.text.value, "SORT")) {
        def->clause_flags |= GRAPH_DDL_SORT_BY;
    }
    if (graph_text_has(&bracket.text.value, "INLINE") || graph_text_has(&bracket.text.value, "COMPACT") ||
        graph_text_has(&bracket.text.value, "INLINE_8") || graph_text_has(&bracket.text.value, "INLINE_16") ||
        graph_text_has(&bracket.text.value, "INLINE_24")) {
        def->clause_flags |= GRAPH_DDL_INLINE_PROPERTIES;
    }
    return OG_SUCCESS;
}

static status_t graph_parse_partition_keys(lex_t *lex, graph_ddl_def_t *def)
{
    word_t bracket;
    bool32 found = OG_FALSE;

    OG_RETURN_IFERR(lex_expected_fetch_word(lex, "BY"));
    OG_RETURN_IFERR(lex_expected_fetch_word(lex, "HASH"));
    OG_RETURN_IFERR(lex_try_fetch_bracket(lex, &bracket, &found));
    if (!found || bracket.text.len == 0) {
        OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "partition key expected");
        return OG_ERROR;
    }
    OG_RETURN_IFERR(lex_push(lex, &bracket.text));
    for (;;) {
        word_t word;
        if (lex_fetch(lex, &word) != OG_SUCCESS) {
            lex_pop(lex);
            return OG_ERROR;
        }
        if (word.type == WORD_TYPE_EOF) {
            break;
        }
        if (cm_text_str_equal_ins(&word.text.value, ",")) {
            continue;
        }
        if (def->part_key_count >= GRAPH_MAX_PART_KEYS) {
            lex_pop(lex);
            OG_THROW_ERROR(ERR_INVALID_PARAMETER, "partition key count");
            return OG_ERROR;
        }
        if (graph_copy_word(&word, def->part_keys[def->part_key_count], GRAPH_NAME_LEN) != OG_SUCCESS) {
            lex_pop(lex);
            return OG_ERROR;
        }
        def->part_key_count++;
    }
    lex_pop(lex);
    return OG_SUCCESS;
}

static status_t graph_parse_tail(lex_t *lex, graph_ddl_def_t *def, bool32 allow_namespace, bool32 allow_partition,
    bool32 allow_common)
{
    for (;;) {
        bool32 found = OG_FALSE;

        if (allow_namespace) {
            OG_RETURN_IFERR(lex_try_fetch(lex, "ID", &found));
            if (found) {
                OG_RETURN_IFERR(lex_expected_fetch_word(lex, "NAMESPACE"));
                OG_RETURN_IFERR(graph_fetch_name(lex, def->namespace_name, GRAPH_NAME_LEN));
                continue;
            }
        }
        if (allow_partition) {
            OG_RETURN_IFERR(lex_try_fetch(lex, "PARTITION", &found));
            if (found) {
                OG_RETURN_IFERR(graph_parse_partition_keys(lex, def));
                continue;
            }
        }
        if (allow_common) {
            OG_RETURN_IFERR(lex_try_fetch(lex, "COMMON", &found));
            if (found) {
                def->common_label = OG_TRUE;
                continue;
            }
        }
        OG_RETURN_IFERR(lex_try_fetch(lex, "STORAGE", &found));
        if (found) {
            OG_RETURN_IFERR(graph_parse_storage(lex, def));
            continue;
        }
        {
            word_t column_bracket;
            OG_RETURN_IFERR(lex_try_fetch_bracket(lex, &column_bracket, &found));
            if (found) {
                OG_RETURN_IFERR(graph_parse_column_text(lex, def, &column_bracket.text));
                continue;
            }
        }
        break;
    }
    return lex_expected_end(lex);
}

static status_t graph_parse_options(lex_t *lex, graph_ddl_def_t *def)
{
    bool32 has_options = OG_FALSE;
    bool32 virtual_set = OG_FALSE;
    bool32 placement_set = OG_FALSE;
    word_t bracket;

    OG_RETURN_IFERR(lex_try_fetch(lex, "OPTIONS", &has_options));
    if (!has_options) {
        return OG_SUCCESS;
    }
    OG_RETURN_IFERR(lex_try_fetch_bracket(lex, &bracket, &has_options));
    if (!has_options) {
        OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "OPTIONS list expected");
        return OG_ERROR;
    }
    OG_RETURN_IFERR(lex_push(lex, &bracket.text));
    for (;;) {
        word_t word;
        uint32 number = 0;
        if (lex_fetch(lex, &word) != OG_SUCCESS) {
            lex_pop(lex);
            return OG_ERROR;
        }
        if (word.type == WORD_TYPE_EOF) {
            break;
        }
        if (cm_text_str_equal_ins(&word.text.value, ",")) {
            continue;
        }
        if (lex_expected_fetch_word(lex, "=") != OG_SUCCESS) {
            lex_pop(lex);
            return OG_ERROR;
        }
        if (cm_text_str_equal_ins(&word.text.value, "DEFAULT_CONSISTENCY")) {
            word_t value;
            if (lex_expected_fetch_string(lex, &value) != OG_SUCCESS) {
                lex_pop(lex);
                return OG_ERROR;
            }
            if (cm_text_str_equal_ins(&value.text.value, "STATEMENT")) {
                def->consistency = GRAPH_CONSISTENCY_STATEMENT;
            } else if (cm_text_str_equal_ins(&value.text.value, "TRANSACTION")) {
                def->consistency = GRAPH_CONSISTENCY_TRANSACTION;
            } else if (cm_text_str_equal_ins(&value.text.value, "EVENTUAL")) {
                def->consistency = GRAPH_CONSISTENCY_EVENTUAL;
            } else {
                lex_pop(lex);
                OG_THROW_ERROR(ERR_INVALID_PARAMETER, "DEFAULT_CONSISTENCY");
                return OG_ERROR;
            }
        } else if (cm_text_str_equal_ins(&word.text.value, "VIRTUAL_PARTITIONS")) {
            if (lex_expected_fetch_uint32(lex, &number) != OG_SUCCESS) {
                lex_pop(lex);
                return OG_ERROR;
            }
            def->virtual_partitions = number;
            virtual_set = OG_TRUE;
        } else if (cm_text_str_equal_ins(&word.text.value, "PLACEMENT_PARTITIONS")) {
            if (lex_expected_fetch_uint32(lex, &number) != OG_SUCCESS) {
                lex_pop(lex);
                return OG_ERROR;
            }
            def->placement_partitions = number;
            placement_set = OG_TRUE;
        } else if (cm_text_str_equal_ins(&word.text.value, "VERTEX_INLINE_SIZE")) {
            if (lex_expected_fetch_uint32(lex, &number) != OG_SUCCESS) {
                lex_pop(lex);
                return OG_ERROR;
            }
            def->inline_size = (uint16)number;
        } else if (cm_text_str_equal_ins(&word.text.value, "EID_LAYOUT")) {
            word_t value;
            if (lex_expected_fetch_string(lex, &value) != OG_SUCCESS) {
                lex_pop(lex);
                return OG_ERROR;
            }
            if (!cm_text_str_equal_ins(&value.text.value, "VP16_PAGE24_SLOT8_GEN16")) {
                lex_pop(lex);
                OG_THROW_ERROR(ERR_INVALID_PARAMETER, "EID_LAYOUT");
                return OG_ERROR;
            }
            def->eid_layout = GRAPH_EID_LAYOUT_V1;
        } else {
            lex_pop(lex);
            OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "unknown graph option");
            return OG_ERROR;
        }
    }
    lex_pop(lex);
    if (virtual_set && !placement_set) {
        def->placement_partitions = def->virtual_partitions;
    } else if (placement_set && !virtual_set) {
        def->virtual_partitions = def->placement_partitions;
    }
    return OG_SUCCESS;
}

status_t sql_parse_create_graph(sql_stmt_t *stmt)
{
    graph_ddl_def_t *def = NULL;
    lex_t *lex = stmt->session->lex;

    OG_RETURN_IFERR(graph_alloc_def(stmt, &def));
    OG_RETURN_IFERR(graph_fetch_name(lex, def->graph_name, GRAPH_NAME_LEN));
    OG_RETURN_IFERR(graph_parse_options(lex, def));
    OG_RETURN_IFERR(lex_expected_end(lex));
    stmt->context->entry = def;
    stmt->context->type = OGSQL_TYPE_CREATE_GRAPH;
    return OG_SUCCESS;
}

status_t sql_parse_create_vertex_type(sql_stmt_t *stmt)
{
    graph_ddl_def_t *def = NULL;
    lex_t *lex = stmt->session->lex;
    uint32 saved_props;

    OG_RETURN_IFERR(lex_expected_fetch_word(lex, "TYPE"));
    OG_RETURN_IFERR(graph_alloc_def(stmt, &def));
    OG_RETURN_IFERR(graph_fetch_name(lex, def->object_name, GRAPH_NAME_LEN));
    OG_RETURN_IFERR(lex_expected_fetch_word(lex, "IN"));
    OG_RETURN_IFERR(lex_expected_fetch_word(lex, "GRAPH"));
    OG_RETURN_IFERR(graph_fetch_name(lex, def->graph_name, GRAPH_NAME_LEN));
    saved_props = def->prop_count;
    OG_RETURN_IFERR(graph_parse_columns(lex, def));
    if (def->prop_count == saved_props) {
        OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "vertex property list expected");
        return OG_ERROR;
    }
    OG_RETURN_IFERR(graph_parse_tail(lex, def, OG_TRUE, OG_TRUE, OG_FALSE));
    stmt->context->entry = def;
    stmt->context->type = OGSQL_TYPE_CREATE_VERTEX_TYPE;
    return OG_SUCCESS;
}

status_t sql_parse_create_label(sql_stmt_t *stmt)
{
    graph_ddl_def_t *def = NULL;
    lex_t *lex = stmt->session->lex;

    OG_RETURN_IFERR(graph_alloc_def(stmt, &def));
    OG_RETURN_IFERR(graph_fetch_name(lex, def->object_name, GRAPH_NAME_LEN));
    OG_RETURN_IFERR(lex_expected_fetch_word(lex, "ON"));
    OG_RETURN_IFERR(lex_expected_fetch_word(lex, "VERTEX"));
    OG_RETURN_IFERR(lex_expected_fetch_word(lex, "TYPE"));
    OG_RETURN_IFERR(graph_fetch_name(lex, def->src_name, GRAPH_NAME_LEN));
    OG_RETURN_IFERR(lex_expected_fetch_word(lex, "IN"));
    OG_RETURN_IFERR(lex_expected_fetch_word(lex, "GRAPH"));
    OG_RETURN_IFERR(graph_fetch_name(lex, def->graph_name, GRAPH_NAME_LEN));
    OG_RETURN_IFERR(graph_parse_tail(lex, def, OG_FALSE, OG_FALSE, OG_TRUE));
    stmt->context->entry = def;
    stmt->context->type = OGSQL_TYPE_CREATE_GRAPH_LABEL;
    return OG_SUCCESS;
}

status_t sql_parse_create_edge_type(sql_stmt_t *stmt)
{
    graph_ddl_def_t *def = NULL;
    lex_t *lex = stmt->session->lex;

    OG_RETURN_IFERR(lex_expected_fetch_word(lex, "TYPE"));
    OG_RETURN_IFERR(graph_alloc_def(stmt, &def));
    OG_RETURN_IFERR(graph_fetch_name(lex, def->object_name, GRAPH_NAME_LEN));
    OG_RETURN_IFERR(lex_expected_fetch_word(lex, "IN"));
    OG_RETURN_IFERR(lex_expected_fetch_word(lex, "GRAPH"));
    OG_RETURN_IFERR(graph_fetch_name(lex, def->graph_name, GRAPH_NAME_LEN));
    OG_RETURN_IFERR(lex_expected_fetch_word(lex, "FROM"));
    OG_RETURN_IFERR(graph_fetch_name(lex, def->src_name, GRAPH_NAME_LEN));
    OG_RETURN_IFERR(lex_expected_fetch_word(lex, "TO"));
    OG_RETURN_IFERR(graph_fetch_name(lex, def->dst_name, GRAPH_NAME_LEN));
    def->has_from_to = OG_TRUE;
    OG_RETURN_IFERR(graph_parse_columns(lex, def));
    OG_RETURN_IFERR(graph_parse_tail(lex, def, OG_FALSE, OG_FALSE, OG_FALSE));
    stmt->context->entry = def;
    stmt->context->type = OGSQL_TYPE_CREATE_EDGE_TYPE;
    return OG_SUCCESS;
}

status_t sql_parse_drop_graph(sql_stmt_t *stmt)
{
    graph_ddl_def_t *def = NULL;

    OG_RETURN_IFERR(graph_alloc_def(stmt, &def));
    OG_RETURN_IFERR(graph_fetch_name(stmt->session->lex, def->graph_name, GRAPH_NAME_LEN));
    OG_RETURN_IFERR(lex_expected_end(stmt->session->lex));
    stmt->context->entry = def;
    stmt->context->type = OGSQL_TYPE_DROP_GRAPH;
    return OG_SUCCESS;
}

status_t sql_parse_drop_vertex_type(sql_stmt_t *stmt)
{
    graph_ddl_def_t *def = NULL;
    lex_t *lex = stmt->session->lex;

    OG_RETURN_IFERR(lex_expected_fetch_word(lex, "TYPE"));
    OG_RETURN_IFERR(graph_alloc_def(stmt, &def));
    OG_RETURN_IFERR(graph_fetch_name(lex, def->object_name, GRAPH_NAME_LEN));
    OG_RETURN_IFERR(lex_expected_fetch_word(lex, "IN"));
    OG_RETURN_IFERR(lex_expected_fetch_word(lex, "GRAPH"));
    OG_RETURN_IFERR(graph_fetch_name(lex, def->graph_name, GRAPH_NAME_LEN));
    OG_RETURN_IFERR(lex_expected_end(lex));
    stmt->context->entry = def;
    stmt->context->type = OGSQL_TYPE_DROP_VERTEX_TYPE;
    return OG_SUCCESS;
}

status_t sql_parse_drop_label(sql_stmt_t *stmt)
{
    graph_ddl_def_t *def = NULL;
    lex_t *lex = stmt->session->lex;

    OG_RETURN_IFERR(graph_alloc_def(stmt, &def));
    OG_RETURN_IFERR(graph_fetch_name(lex, def->object_name, GRAPH_NAME_LEN));
    OG_RETURN_IFERR(lex_expected_fetch_word(lex, "IN"));
    OG_RETURN_IFERR(lex_expected_fetch_word(lex, "GRAPH"));
    OG_RETURN_IFERR(graph_fetch_name(lex, def->graph_name, GRAPH_NAME_LEN));
    OG_RETURN_IFERR(lex_expected_end(lex));
    stmt->context->entry = def;
    stmt->context->type = OGSQL_TYPE_DROP_GRAPH_LABEL;
    return OG_SUCCESS;
}

status_t sql_parse_drop_edge_type(sql_stmt_t *stmt)
{
    graph_ddl_def_t *def = NULL;
    lex_t *lex = stmt->session->lex;
    bool32 has_from = OG_FALSE;

    OG_RETURN_IFERR(lex_expected_fetch_word(lex, "TYPE"));
    OG_RETURN_IFERR(graph_alloc_def(stmt, &def));
    OG_RETURN_IFERR(graph_fetch_name(lex, def->object_name, GRAPH_NAME_LEN));
    OG_RETURN_IFERR(lex_expected_fetch_word(lex, "IN"));
    OG_RETURN_IFERR(lex_expected_fetch_word(lex, "GRAPH"));
    OG_RETURN_IFERR(graph_fetch_name(lex, def->graph_name, GRAPH_NAME_LEN));
    OG_RETURN_IFERR(lex_try_fetch(lex, "FROM", &has_from));
    if (has_from) {
        OG_RETURN_IFERR(graph_fetch_name(lex, def->src_name, GRAPH_NAME_LEN));
        OG_RETURN_IFERR(lex_expected_fetch_word(lex, "TO"));
        OG_RETURN_IFERR(graph_fetch_name(lex, def->dst_name, GRAPH_NAME_LEN));
        def->has_from_to = OG_TRUE;
    }
    OG_RETURN_IFERR(lex_expected_end(lex));
    stmt->context->entry = def;
    stmt->context->type = OGSQL_TYPE_DROP_EDGE_TYPE;
    return OG_SUCCESS;
}

static const char *graph_skip_space(const char *cursor, const char *end)
{
    while (cursor < end && (*cursor == ' ' || *cursor == '\t' || *cursor == '\n' || *cursor == '\r')) {
        cursor++;
    }
    return cursor;
}

static status_t graph_copy_span(char *dst, uint32 cap, const char *start, uint32 len)
{
    errno_t err;

    if (start == NULL || len == 0 || len >= cap) {
        OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "graph pattern");
        return OG_ERROR;
    }
    err = memcpy_s(dst, cap, start, len);
    if (err != EOK) {
        OG_THROW_ERROR(ERR_SYSTEM_CALL, err);
        return OG_ERROR;
    }
    dst[len] = '\0';
    return OG_SUCCESS;
}

static status_t graph_scan_pattern(const char *text, uint32 len, graph_ddl_def_t *def)
{
    const char *cursor = text;
    const char *end = text + len;
    const char *start;

    cursor = graph_skip_space(cursor, end);
    while (cursor < end && *cursor != ':' && *cursor != '{' && *cursor != ' ') {
        cursor++;
    }
    cursor = graph_skip_space(cursor, end);
    if (cursor >= end || *cursor != ':') {
        OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "vertex label expected");
        return OG_ERROR;
    }
    cursor = graph_skip_space(cursor + 1, end);
    start = cursor;
    while (cursor < end && *cursor != ' ' && *cursor != '{' && *cursor != ':' && *cursor != '\n' && *cursor != '\r' &&
        *cursor != '\t') {
        cursor++;
    }
    OG_RETURN_IFERR(graph_copy_span(def->object_name, GRAPH_NAME_LEN, start, (uint32)(cursor - start)));
    cursor = graph_skip_space(cursor, end);
    def->extra_label_count = 0;
    while (cursor < end && *cursor == ':') {
        cursor = graph_skip_space(cursor + 1, end);
        start = cursor;
        while (cursor < end && *cursor != ' ' && *cursor != '{' && *cursor != ':' && *cursor != '\n' &&
            *cursor != '\r' && *cursor != '\t') {
            cursor++;
        }
        if (def->extra_label_count >= GRAPH_MAX_LABELS) {
            OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "too many labels");
            return OG_ERROR;
        }
        OG_RETURN_IFERR(graph_copy_span(def->extra_labels[def->extra_label_count], GRAPH_NAME_LEN, start,
            (uint32)(cursor - start)));
        def->extra_label_count++;
        cursor = graph_skip_space(cursor, end);
    }
    if (cursor >= end || *cursor != '{') {
        OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "vertex properties expected");
        return OG_ERROR;
    }
    cursor++;
    while (cursor < end) {
        const char *name;
        uint32 name_len;
        char value[GRAPH_PROP_VALUE_LEN];
        cursor = graph_skip_space(cursor, end);
        if (cursor < end && (*cursor == '}' || *cursor == '\0')) {
            break;
        }
        name = cursor;
        while (cursor < end && *cursor != ':' && *cursor != ' ' && *cursor != '}') {
            cursor++;
        }
        name_len = (uint32)(cursor - name);
        cursor = graph_skip_space(cursor, end);
        if (cursor >= end || *cursor != ':') {
            OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "property value expected");
            return OG_ERROR;
        }
        cursor = graph_skip_space(cursor + 1, end);
        if (cursor < end && (*cursor == '\'' || *cursor == '"')) {
            char quote = *cursor;
            uint32 n = 0;
            cursor++;
            while (cursor < end) {
                if (*cursor == quote) {
                    if (cursor + 1 < end && cursor[1] == quote) {
                        if (n + 1 >= sizeof(value)) {
                            OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "property value too long");
                            return OG_ERROR;
                        }
                        value[n++] = quote;
                        cursor += 2;
                        continue;
                    }
                    cursor++;
                    break;
                }
                if (n + 1 >= sizeof(value)) {
                    OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "property value too long");
                    return OG_ERROR;
                }
                value[n++] = *cursor++;
            }
            value[n] = '\0';
        } else if (cursor < end && *cursor == '$') {
            start = cursor;
            cursor++;
            while (cursor < end && ((*cursor >= 'A' && *cursor <= 'Z') || (*cursor >= 'a' && *cursor <= 'z') ||
                (*cursor >= '0' && *cursor <= '9') || *cursor == '_')) {
                cursor++;
            }
            OG_RETURN_IFERR(graph_copy_span(value, sizeof(value), start, (uint32)(cursor - start)));
        } else {
            start = cursor;
            while (cursor < end && *cursor != ',' && *cursor != '}' && *cursor != ' ') {
                cursor++;
            }
            OG_RETURN_IFERR(graph_copy_span(value, sizeof(value), start, (uint32)(cursor - start)));
        }
        if (def->prop_count >= GRAPH_MAX_PROPS) {
            OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "too many vertex properties");
            return OG_ERROR;
        }
        OG_RETURN_IFERR(graph_copy_span(def->props[def->prop_count].name, GRAPH_NAME_LEN, name, name_len));
        OG_RETURN_IFERR(graph_copy_span(def->props[def->prop_count].value, GRAPH_PROP_VALUE_LEN, value,
            (uint32)strlen(value)));
        def->prop_count++;
        cursor = graph_skip_space(cursor, end);
        if (cursor < end && *cursor == ',') {
            cursor++;
        }
    }
    return OG_SUCCESS;
}

static status_t graph_parse_return_prop(lex_t *lex, graph_ddl_def_t *def)
{
    word_t word;

    for (;;) {
        if (lex_fetch(lex, &word) != OG_SUCCESS) {
            return OG_ERROR;
        }
        if (word.type == WORD_TYPE_EOF) {
            break;
        }
        if (word.text.len == 1 && word.text.str[0] == '.') {
            if (lex_fetch(lex, &word) != OG_SUCCESS) {
                return OG_ERROR;
            }
            if (word.type != WORD_TYPE_EOF && def->return_prop[0] == '\0' && word.text.len > 0) {
                OG_RETURN_IFERR(graph_copy_span(def->return_prop, GRAPH_NAME_LEN, word.text.str, word.text.len));
            }
            continue;
        }
        if (word.text.len > 2) {
            uint32 i;
            for (i = 0; i < word.text.len; i++) {
                if (word.text.str[i] == '.') {
                    uint32 start = i + 1;
                    if (start < word.text.len && def->return_prop[0] == '\0') {
                        OG_RETURN_IFERR(graph_copy_span(def->return_prop, GRAPH_NAME_LEN, word.text.str + start,
                            word.text.len - start));
                    }
                    break;
                }
            }
        }
    }
    return OG_SUCCESS;
}

bool32 sql_graph_peek_bracket(sql_stmt_t *stmt)
{
    lex_t *lex = stmt->session->lex;
    word_t word;
    bool32 yes = OG_FALSE;

    LEX_SAVE(lex);
    if (lex_fetch(lex, &word) == OG_SUCCESS && word.type == WORD_TYPE_BRACKET) {
        yes = OG_TRUE;
    }
    LEX_RESTORE(lex);
    cm_reset_error();
    return yes;
}

bool32 sql_graph_peek_vertex_io(sql_stmt_t *stmt)
{
    lex_t *lex = stmt->session->lex;
    word_t word;
    bool32 yes = OG_FALSE;

    LEX_SAVE(lex);
    if (lex_fetch(lex, &word) == OG_SUCCESS &&
        (cm_text_str_equal_ins(&word.text.value, "BIND") || cm_text_str_equal_ins(&word.text.value, "LOAD") ||
        cm_text_str_equal_ins(&word.text.value, "CHECK"))) {
        yes = OG_TRUE;
    }
    LEX_RESTORE(lex);
    cm_reset_error();
    return yes;
}

status_t sql_parse_create_vertex_pattern(sql_stmt_t *stmt, word_t *word)
{
    graph_ddl_def_t *def = NULL;

    OG_RETURN_IFERR(graph_alloc_def(stmt, &def));
    def->vertex_op = GRAPH_VERTEX_OP_CREATE;
    OG_RETURN_IFERR(graph_scan_pattern(word->text.str, word->text.len, def));
    OG_RETURN_IFERR(lex_expected_end(stmt->session->lex));
    stmt->context->entry = def;
    stmt->context->type = OGSQL_TYPE_GRAPH_VERTEX;
    return OG_SUCCESS;
}

static status_t graph_take_key(graph_ddl_def_t *def, char *type_name, char *key)
{
    uint32 i;
    const char *value = NULL;

    OG_RETURN_IFERR(graph_copy_span(type_name, GRAPH_NAME_LEN, def->object_name, (uint32)strlen(def->object_name)));
    for (i = 0; i < def->prop_count; i++) {
        if (cm_str_equal_ins(def->props[i].name, "id")) {
            value = def->props[i].value;
            break;
        }
    }
    if (value == NULL && def->prop_count > 0) {
        value = def->props[0].value;
    }
    if (value == NULL) {
        OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "vertex id expected");
        return OG_ERROR;
    }
    OG_RETURN_IFERR(graph_copy_span(key, GRAPH_NAME_LEN, value, (uint32)strlen(value)));
    def->prop_count = 0;
    def->object_name[0] = '\0';
    return OG_SUCCESS;
}

static status_t graph_scan_edge_body(const char *text, uint32 len, graph_ddl_def_t *def)
{
    const char *cursor = text;
    const char *end = text + len;
    const char *start;
    char wrapped[GRAPH_NAME_LEN * 4];
    uint32 body;

    cursor = graph_skip_space(cursor, end);
    while (cursor < end && *cursor != ':' && *cursor != '{' && *cursor != ' ') {
        cursor++;
    }
    cursor = graph_skip_space(cursor, end);
    if (cursor >= end || *cursor != ':') {
        OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "edge type expected");
        return OG_ERROR;
    }
    cursor = graph_skip_space(cursor + 1, end);
    start = cursor;
    while (cursor < end && *cursor != ' ' && *cursor != '{' && *cursor != '\n' && *cursor != '\r' && *cursor != '\t') {
        cursor++;
    }
    {
        uint32 type_len = (uint32)(cursor - start);
        OG_RETURN_IFERR(graph_copy_span(def->object_name, GRAPH_NAME_LEN, start, type_len));
        cursor = graph_skip_space(cursor, end);
        if (cursor >= end) {
            return OG_SUCCESS;
        }
        if (*cursor != '{') {
            OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "edge properties expected");
            return OG_ERROR;
        }
        body = (uint32)(end - cursor);
        if (body + 3 >= sizeof(wrapped)) {
            OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "edge pattern");
            return OG_ERROR;
        }
        wrapped[0] = 'x';
        wrapped[1] = ':';
        wrapped[2] = 'T';
        wrapped[3] = ' ';
        memcpy(wrapped + 4, cursor, body);
        wrapped[4 + body] = '\0';
        def->object_name[0] = '\0';
        OG_RETURN_IFERR(graph_scan_pattern(wrapped, 4 + body, def));
        return graph_copy_span(def->object_name, GRAPH_NAME_LEN, start, type_len);
    }
}

static status_t graph_parse_arrow(lex_t *lex, graph_ddl_def_t *def)
{
    bool32 saw = OG_FALSE;
    bool32 inbound = OG_FALSE;
    bool32 outbound = OG_FALSE;
    const char *start = NULL;
    uint32 length = 0;
    char body[512];

    OG_RETURN_IFERR(lex_try_fetch_bracket(lex, &(word_t){ 0 }, &saw));
    (void)saw;
    OG_RETURN_IFERR(lex_try_fetch_char(lex, '<', &inbound));
    OG_RETURN_IFERR(lex_try_fetch_char(lex, '-', &saw));
    if (!saw) {
        OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "edge arrow expected");
        return OG_ERROR;
    }
    OG_RETURN_IFERR(lex_try_fetch_char(lex, '[', &saw));
    if (!saw) {
        OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "edge pattern expected");
        return OG_ERROR;
    }
    start = lex->curr_text->str;
    while (length < lex->curr_text->len && start[length] != ']') {
        length++;
    }
    if (length >= lex->curr_text->len || length >= sizeof(body)) {
        OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "edge pattern");
        return OG_ERROR;
    }
    memcpy(body, start, length);
    body[length] = '\0';
    (void)lex_skip(lex, length + 1);
    OG_RETURN_IFERR(graph_scan_edge_body(body, length, def));
    OG_RETURN_IFERR(lex_try_fetch_char(lex, '-', &saw));
    if (!saw) {
        OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "edge arrow expected");
        return OG_ERROR;
    }
    OG_RETURN_IFERR(lex_try_fetch_char(lex, '>', &outbound));
    if (inbound && outbound) {
        OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "edge direction");
        return OG_ERROR;
    }
    if (inbound) {
        def->edge_dir = 2;
    } else if (outbound) {
        def->edge_dir = 1;
    } else {
        def->edge_dir = 3;
    }
    OG_RETURN_IFERR(lex_try_fetch_bracket(lex, &(word_t){ 0 }, &saw));
    return OG_SUCCESS;
}

status_t sql_parse_match_vertex(sql_stmt_t *stmt)
{
    graph_ddl_def_t *def = NULL;
    lex_t *lex = stmt->session->lex;
    word_t word;
    bool32 has_as = OG_FALSE;
    bool32 comma = OG_FALSE;
    bool32 dash = OG_FALSE;
    bool32 inbound = OG_FALSE;
    sql_text_t *sql = sql_current_parse_text(stmt);
    cypher_query_t *query = NULL;

    if (sql != NULL && !cypher_is_legacy_match(sql->value.str, sql->value.len)) {
        OG_RETURN_IFERR(graph_alloc_def(stmt, &def));
        query = (cypher_query_t *)malloc(sizeof(cypher_query_t));
        if (query == NULL) {
            OG_THROW_ERROR(ERR_ALLOC_MEMORY, (uint64)sizeof(cypher_query_t), "cypher query");
            return OG_ERROR;
        }
        if (cypher_parse_query(sql->value.str, sql->value.len, query) != OG_SUCCESS) {
            cypher_free_query(query);
            return OG_ERROR;
        }
        def->vertex_op = GRAPH_VERTEX_OP_QUERY;
        def->cypher_query = query;
        stmt->context->entry = def;
        stmt->context->type = OGSQL_TYPE_GRAPH_VERTEX;
        return cypher_prepare_columns(stmt, query);
    }

    OG_RETURN_IFERR(graph_alloc_def(stmt, &def));
    def->vertex_op = GRAPH_VERTEX_OP_MATCH;
    OG_RETURN_IFERR(lex_fetch(lex, &word));
    if (word.type != WORD_TYPE_BRACKET) {
        OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "vertex pattern expected");
        return OG_ERROR;
    }
    OG_RETURN_IFERR(graph_scan_pattern(word.text.str, word.text.len, def));
    {
        LEX_SAVE(lex);
        if (lex_try_fetch_char(lex, ',', &comma) != OG_SUCCESS) {
            LEX_RESTORE(lex);
            return OG_ERROR;
        }
        LEX_RESTORE(lex);
    }
    {
        LEX_SAVE(lex);
        if (lex_try_fetch_char(lex, '-', &dash) != OG_SUCCESS) {
            LEX_RESTORE(lex);
            return OG_ERROR;
        }
        LEX_RESTORE(lex);
    }
    {
        LEX_SAVE(lex);
        if (lex_try_fetch_char(lex, '<', &inbound) != OG_SUCCESS) {
            LEX_RESTORE(lex);
            return OG_ERROR;
        }
        LEX_RESTORE(lex);
    }
    if (comma || dash || inbound) {
        OG_RETURN_IFERR(graph_take_key(def, def->src_name, def->src_key));
        if (comma) {
            word_t second;
            OG_RETURN_IFERR(lex_try_fetch_char(lex, ',', &comma));
            OG_RETURN_IFERR(lex_fetch(lex, &second));
            if (second.type != WORD_TYPE_BRACKET) {
                OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "vertex pattern expected");
                return OG_ERROR;
            }
            OG_RETURN_IFERR(graph_scan_pattern(second.text.str, second.text.len, def));
            OG_RETURN_IFERR(graph_take_key(def, def->dst_name, def->dst_key));
            OG_RETURN_IFERR(lex_expected_fetch_word(lex, "CREATE"));
            def->vertex_op = GRAPH_VERTEX_OP_CREATE_EDGE;
            OG_RETURN_IFERR(graph_parse_arrow(lex, def));
            OG_RETURN_IFERR(lex_expected_end(lex));
            stmt->context->entry = def;
            stmt->context->type = OGSQL_TYPE_GRAPH_VERTEX;
            return OG_SUCCESS;
        }
        def->vertex_op = GRAPH_VERTEX_OP_MATCH_EDGE;
        OG_RETURN_IFERR(graph_parse_arrow(lex, def));
        OG_RETURN_IFERR(lex_try_fetch(lex, "AS", &has_as));
        if (has_as) {
            OG_RETURN_IFERR(lex_expected_fetch_word(lex, "OF"));
            OG_RETURN_IFERR(lex_expected_fetch_word(lex, "SCN"));
            OG_RETURN_IFERR(lex_expected_fetch_uint64(lex, &def->as_of_scn));
            def->as_of_set = 1;
        }
        OG_RETURN_IFERR(lex_expected_fetch_word(lex, "RETURN"));
        OG_RETURN_IFERR(graph_parse_return_prop(lex, def));
        stmt->context->entry = def;
        stmt->context->type = OGSQL_TYPE_GRAPH_VERTEX;
        return OG_SUCCESS;
    }
    OG_RETURN_IFERR(lex_try_fetch(lex, "AS", &has_as));
    if (has_as) {
        OG_RETURN_IFERR(lex_expected_fetch_word(lex, "OF"));
        OG_RETURN_IFERR(lex_expected_fetch_word(lex, "SCN"));
        OG_RETURN_IFERR(lex_expected_fetch_uint64(lex, &def->as_of_scn));
        def->as_of_set = 1;
    }
    OG_RETURN_IFERR(lex_expected_fetch_word(lex, "RETURN"));
    OG_RETURN_IFERR(graph_parse_return_prop(lex, def));
    stmt->context->entry = def;
    stmt->context->type = OGSQL_TYPE_GRAPH_VERTEX;
    return OG_SUCCESS;
}

static status_t graph_parse_load(sql_stmt_t *stmt, uint32 op)
{
    graph_ddl_def_t *def = NULL;
    lex_t *lex = stmt->session->lex;

    OG_RETURN_IFERR(graph_alloc_def(stmt, &def));
    def->vertex_op = op;
    OG_RETURN_IFERR(graph_fetch_name(lex, def->object_name, GRAPH_NAME_LEN));
    OG_RETURN_IFERR(lex_expected_fetch_word(lex, "COUNT"));
    OG_RETURN_IFERR(lex_expected_fetch_uint32(lex, &def->vertex_count));
    OG_RETURN_IFERR(lex_expected_fetch_word(lex, "PREFIX"));
    OG_RETURN_IFERR(graph_fetch_name(lex, def->external_id, GRAPH_NAME_LEN));
    OG_RETURN_IFERR(lex_expected_end(lex));
    stmt->context->entry = def;
    stmt->context->type = OGSQL_TYPE_GRAPH_VERTEX;
    return OG_SUCCESS;
}

status_t sql_parse_graph_io(sql_stmt_t *stmt)
{
    graph_ddl_def_t *def = NULL;
    lex_t *lex = stmt->session->lex;
    word_t word;
    uint32 number = 0;

    OG_RETURN_IFERR(lex_expected_fetch(lex, &word));
    if (cm_text_str_equal_ins(&word.text.value, "BIND")) {
        OG_RETURN_IFERR(graph_alloc_def(stmt, &def));
        def->vertex_op = GRAPH_VERTEX_OP_BIND;
        OG_RETURN_IFERR(graph_fetch_name(lex, def->bind_name, sizeof(def->bind_name)));
        OG_RETURN_IFERR(lex_expected_fetch(lex, &word));
        if ((word.text.len >= 2) && (word.text.str[0] == '\'' || word.text.str[0] == '"') &&
            word.text.str[word.text.len - 1] == word.text.str[0]) {
            if (word.text.len == 2) {
                def->bind_value[0] = '\0';
            } else {
                uint32 src = 1;
                uint32 dst = 0;
                uint32 end = word.text.len - 1;
                char quote = word.text.str[0];
                while (src < end) {
                    if (dst + 1 >= sizeof(def->bind_value)) {
                        OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "graph bind value");
                        return OG_ERROR;
                    }
                    if (word.text.str[src] == quote && src + 1 < end && word.text.str[src + 1] == quote) {
                        def->bind_value[dst++] = quote;
                        src += 2;
                    } else {
                        def->bind_value[dst++] = word.text.str[src++];
                    }
                }
                def->bind_value[dst] = '\0';
            }
        } else {
            OG_RETURN_IFERR(graph_copy_word(&word, def->bind_value, sizeof(def->bind_value)));
        }
        OG_RETURN_IFERR(lex_expected_end(lex));
        stmt->context->entry = def;
        stmt->context->type = OGSQL_TYPE_GRAPH_VERTEX;
        return OG_SUCCESS;
    }
    if (cm_text_str_equal_ins(&word.text.value, "LOAD")) {
        return graph_parse_load(stmt, GRAPH_VERTEX_OP_LOAD);
    }
    if (cm_text_str_equal_ins(&word.text.value, "CHECK")) {
        return graph_parse_load(stmt, GRAPH_VERTEX_OP_CHECK);
    }
    if (!cm_text_str_equal_ins(&word.text.value, "WRITE") && !cm_text_str_equal_ins(&word.text.value, "READ")) {
        OG_THROW_ERROR(ERR_SQL_SYNTAX_ERROR, "graph command expected");
        return OG_ERROR;
    }
    OG_RETURN_IFERR(graph_alloc_def(stmt, &def));
    OG_RETURN_IFERR(lex_expected_fetch_uint32(lex, &number));
    def->map_extent_no = number;
    OG_RETURN_IFERR(lex_expected_fetch_word(lex, "IN"));
    OG_RETURN_IFERR(lex_expected_fetch_word(lex, "GRAPH"));
    OG_RETURN_IFERR(graph_fetch_name(lex, def->graph_name, GRAPH_NAME_LEN));
    OG_RETURN_IFERR(lex_expected_fetch_word(lex, "PARTITION"));
    OG_RETURN_IFERR(lex_expected_fetch_uint32(lex, &number));
    def->map_partition = number;
    OG_RETURN_IFERR(lex_expected_fetch_word(lex, "KIND"));
    OG_RETURN_IFERR(lex_expected_fetch_uint32(lex, &number));
    if (number > 0xFF) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "segment kind");
        return OG_ERROR;
    }
    def->map_kind = (uint8)number;
    OG_RETURN_IFERR(lex_expected_end(lex));
    stmt->context->entry = def;
    stmt->context->type = cm_text_str_equal_ins(&word.text.value, "WRITE") ? OGSQL_TYPE_GRAPH_WRITE :
        OGSQL_TYPE_GRAPH_READ;
    return OG_SUCCESS;
}

status_t sql_parse_use_graph(sql_stmt_t *stmt)
{
    graph_ddl_def_t *def = NULL;
    lex_t *lex = stmt->session->lex;

    OG_RETURN_IFERR(lex_expected_fetch_word(lex, "GRAPH"));
    OG_RETURN_IFERR(graph_alloc_def(stmt, &def));
    OG_RETURN_IFERR(graph_fetch_name(lex, def->graph_name, GRAPH_NAME_LEN));
    OG_RETURN_IFERR(lex_expected_end(lex));
    stmt->context->entry = def;
    stmt->context->type = OGSQL_TYPE_USE_GRAPH;
    return OG_SUCCESS;
}

status_t sql_parse_alter_edge_type(sql_stmt_t *stmt)
{
    (void)stmt;
    OG_THROW_ERROR(ERR_CAPABILITY_NOT_SUPPORT, "SUPER NODE POLICY");
    return OG_ERROR;
}
