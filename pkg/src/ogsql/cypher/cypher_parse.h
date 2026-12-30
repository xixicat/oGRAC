#ifndef __CYPHER_PARSE_H__
#define __CYPHER_PARSE_H__

#include "cm_defs.h"
#include "knl_session.h"
#include "knl_graph_dc.h"

#ifdef __cplusplus
extern "C" {
#endif

#define CYPHER_NAME 64
#define CYPHER_TEXT 1024
#define CYPHER_MAX_LABEL 8
#define CYPHER_MAX_PROP 16
#define CYPHER_MAX_NODE 12
#define CYPHER_MAX_REL 11
#define CYPHER_MAX_PAT 24
#define CYPHER_MAX_EXPR 512
#define CYPHER_MAX_RET 24
#define CYPHER_MAX_ORDER 8
#define CYPHER_MAX_ROW 200000
#define CYPHER_MAX_COL 24
#define CYPHER_MAX_CLAUSE 32
#define CYPHER_MAX_KID 16
#define CYPHER_MAX_HOPS 32
#define CYPHER_MAX_TYPE 8

enum {
    CYPHER_EXPR_NONE = 0,
    CYPHER_EXPR_LITERAL,
    CYPHER_EXPR_PARAM,
    CYPHER_EXPR_PROP,
    CYPHER_EXPR_ID,
    CYPHER_EXPR_COALESCE,
    CYPHER_EXPR_TOINTEGER,
    CYPHER_EXPR_TOFLOAT,
    CYPHER_EXPR_FLOOR,
    CYPHER_EXPR_LENGTH,
    CYPHER_EXPR_CMP,
    CYPHER_EXPR_AND,
    CYPHER_EXPR_OR,
    CYPHER_EXPR_NOT,
    CYPHER_EXPR_ISNULL,
    CYPHER_EXPR_ALL,
    CYPHER_EXPR_AGGR,
    CYPHER_EXPR_VAR,
    CYPHER_EXPR_LIST,
    CYPHER_EXPR_INDEX,
    CYPHER_EXPR_LISTCOMP,
    CYPHER_EXPR_PATCOMP,
    CYPHER_EXPR_REDUCE,
    CYPHER_EXPR_CASE,
    CYPHER_EXPR_COLLECT,
    CYPHER_EXPR_HEAD,
    CYPHER_EXPR_SIZE,
    CYPHER_EXPR_NODES,
    CYPHER_EXPR_RELS,
    CYPHER_EXPR_STARTNODE,
    CYPHER_EXPR_ENDNODE,
    CYPHER_EXPR_IN,
    CYPHER_EXPR_ADD,
    CYPHER_EXPR_SUB,
    CYPHER_EXPR_MUL,
    CYPHER_EXPR_DIV,
    CYPHER_EXPR_MOD,
    CYPHER_EXPR_DATETIME,
    CYPHER_EXPR_MAP,
    CYPHER_EXPR_PATTERN,
    CYPHER_EXPR_FIELD
};

enum {
    CYPHER_CMP_EQ = 1,
    CYPHER_CMP_NE,
    CYPHER_CMP_LT,
    CYPHER_CMP_LE,
    CYPHER_CMP_GT,
    CYPHER_CMP_GE
};

enum {
    CYPHER_AGGR_COUNT = 1,
    CYPHER_AGGR_SUM,
    CYPHER_AGGR_MIN,
    CYPHER_AGGR_MAX,
    CYPHER_AGGR_AVG
};

enum {
    CYPHER_CLAUSE_MATCH = 1,
    CYPHER_CLAUSE_OPTIONAL,
    CYPHER_CLAUSE_WITH,
    CYPHER_CLAUSE_UNWIND,
    CYPHER_CLAUSE_CREATE,
    CYPHER_CLAUSE_RETURN,
    CYPHER_CLAUSE_SET,
    CYPHER_CLAUSE_DELETE,
    CYPHER_CLAUSE_REMOVE
};

enum {
    CYPHER_SHORT_NONE = 0,
    CYPHER_SHORT_ONE,
    CYPHER_SHORT_ALL
};

typedef struct st_cypher_expr {
    uint8 kind;
    uint8 cmp;
    uint8 aggr;
    uint8 is_null_check;
    uint8 not_null;
    uint8 distinct;
    int32 left;
    int32 right;
    int32 arg;
    int32 extra;
    uint32 kid_count;
    int32 kids[CYPHER_MAX_KID];
    uint32 pattern_index;
    char text[CYPHER_TEXT];
    char var[CYPHER_NAME];
    char prop[CYPHER_NAME];
} cypher_expr_t;

typedef struct st_cypher_node {
    char var[CYPHER_NAME];
    char labels[CYPHER_MAX_LABEL][CYPHER_NAME];
    uint32 label_count;
    char prop_name[CYPHER_MAX_PROP][CYPHER_NAME];
    char prop_value[CYPHER_MAX_PROP][CYPHER_TEXT];
    uint8 prop_is_param[CYPHER_MAX_PROP];
    int32 prop_expr[CYPHER_MAX_PROP];
    uint32 prop_count;
    uint32 label_id[CYPHER_MAX_LABEL];
    uint32 label_ordinal[CYPHER_MAX_LABEL];
    uint32 vertex_type_id;
    uint32 namespace_id;
    uint32 property_table_id;
    char type_name[CYPHER_NAME];
} cypher_node_t;

typedef struct st_cypher_rel {
    char var[CYPHER_NAME];
    char type[CYPHER_NAME];
    char types[CYPHER_MAX_TYPE][CYPHER_NAME];
    uint32 type_count;
    uint8 dir;
    uint8 min_hops;
    uint8 max_hops;
    uint8 unbounded;
    uint32 edge_type_id;
    uint32 src_type_id;
    uint32 dst_type_id;
    uint16 schema_layout_id;
    uint32 property_table_id;
    uint32 edge_type_ids[GRAPH_EDGE_TYPE_CAP];
    uint16 schema_layout_ids[GRAPH_EDGE_TYPE_CAP];
    uint32 edge_type_count;
    char prop_name[CYPHER_MAX_PROP][CYPHER_NAME];
    char prop_value[CYPHER_MAX_PROP][CYPHER_TEXT];
    uint8 prop_is_param[CYPHER_MAX_PROP];
    int32 prop_expr[CYPHER_MAX_PROP];
    uint32 prop_count;
} cypher_rel_t;

typedef struct st_cypher_pattern {
    char path_var[CYPHER_NAME];
    uint8 shortest;
    cypher_node_t nodes[CYPHER_MAX_NODE];
    cypher_rel_t rels[CYPHER_MAX_REL];
    uint32 node_count;
    uint32 rel_count;
} cypher_pattern_t;

typedef struct st_cypher_ret {
    int32 expr;
    char alias[CYPHER_NAME];
} cypher_ret_t;

typedef struct st_cypher_order {
    int32 expr;
    uint8 desc;
} cypher_order_t;

typedef struct st_cypher_clause {
    uint8 kind;
    uint8 distinct;
    uint8 has_skip;
    uint8 has_limit;
    uint32 skip;
    uint32 limit;
    uint32 pattern_start;
    uint32 pattern_count;
    int32 where_expr;
    int32 unwind_expr;
    char unwind_alias[CYPHER_NAME];
    char set_var[CYPHER_NAME];
    char set_prop[CYPHER_NAME];
    char set_value[CYPHER_TEXT];
    uint8 detach;
    uint8 set_label;
    uint32 ret_count;
    cypher_ret_t rets[CYPHER_MAX_RET];
    uint32 order_count;
    cypher_order_t orders[CYPHER_MAX_ORDER];
} cypher_clause_t;

typedef struct st_cypher_query {
    uint8 explain;
    uint8 distinct;
    uint8 has_skip;
    uint8 has_limit;
    uint8 has_write;
    uint32 skip;
    uint32 limit;
    uint32 pattern_count;
    cypher_pattern_t patterns[CYPHER_MAX_PAT];
    uint32 clause_count;
    cypher_clause_t clauses[CYPHER_MAX_CLAUSE];
    int32 where_expr;
    uint32 expr_count;
    cypher_expr_t exprs[CYPHER_MAX_EXPR];
    uint32 ret_count;
    cypher_ret_t rets[CYPHER_MAX_RET];
    uint32 order_count;
    cypher_order_t orders[CYPHER_MAX_ORDER];
    uint32 graph_id;
    uint32 virtual_partitions;
    uint64 query_scn;
    uint64 as_of_scn;
    uint8 as_of_set;
    char graph_name[129];
    char schema[68];
    uint32 row_count;
    uint32 col_count;
    uint32 sent_rows;
    char *cells;
    uint8 *nulls;
    char col_name[CYPHER_MAX_COL][CYPHER_NAME];
    char **list_bufs;
    uint32 list_buf_count;
    uint32 list_buf_cap;
} cypher_query_t;

bool32 cypher_is_legacy_match(const char *sql, uint32 len);
status_t cypher_parse_query(const char *sql, uint32 len, cypher_query_t *query);
status_t cypher_bind_query(knl_handle_t session, const char *graph_name, const char *schema, cypher_query_t *query);
status_t cypher_execute_query(knl_handle_t session, cypher_query_t *query);
status_t cypher_explain_text(const cypher_query_t *query, char *out, uint32 cap);

#ifdef __cplusplus
}
#endif

#endif
