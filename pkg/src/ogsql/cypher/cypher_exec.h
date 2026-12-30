#ifndef __CYPHER_EXEC_H__
#define __CYPHER_EXEC_H__

#include "cypher_parse.h"
#include "ogsql_stmt.h"

status_t cypher_prepare_columns(sql_stmt_t *stmt, cypher_query_t *query);
status_t cypher_send_rows(sql_stmt_t *stmt, cypher_query_t *query);
status_t cypher_run_statement(sql_stmt_t *stmt);
void cypher_free_query(cypher_query_t *query);
status_t cypher_explain_text(const cypher_query_t *query, char *out, uint32 cap);

#endif
