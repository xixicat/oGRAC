#include "snb_conn.h"

#include "ogconn.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

struct st_snb_conn {
    ogconn_conn_t conn;
    ogconn_stmt_t stmt;
    char error[512];
};

static void snb_set_error(snb_conn_t *conn, const char *fallback)
{
    int code = 0;
    const char *message = NULL;
    if (conn == NULL) {
        return;
    }
    ogconn_get_error(conn->conn, &code, &message);
    snprintf(conn->error, sizeof(conn->error), "OG-%05d %s", code, message != NULL ? message : fallback);
}

const char *snb_conn_error(snb_conn_t *conn)
{
    return conn == NULL ? "no connection" : conn->error;
}

int snb_conn_open(snb_conn_t **out)
{
    snb_conn_t *conn;
    const char *home;
    char server_path[512];
    char passwd[256];
    FILE *fp;
    size_t n;
    int ssl_mode = 0;

    home = getenv("OGDB_DATA");
    if (home == NULL || home[0] == '\0') {
        home = getenv("OGDB_HOME");
    }
    if (home == NULL || home[0] == '\0') {
        fprintf(stderr, "OGDB_DATA is required\n");
        return -1;
    }
    conn = (snb_conn_t *)calloc(1, sizeof(*conn));
    if (conn == NULL) {
        return -1;
    }
    if (ogconn_alloc_conn(&conn->conn) != OGCONN_SUCCESS) {
        free(conn);
        return -1;
    }
    snprintf(server_path, sizeof(server_path), "%s/protect/uds_emerg.server", home);
    snprintf(passwd, sizeof(passwd), "%s/protect/priv.bin", home);
    fp = fopen(passwd, "rb");
    if (fp == NULL) {
        fprintf(stderr, "cannot read %s\n", passwd);
        ogconn_free_conn(conn->conn);
        free(conn);
        return -1;
    }
    n = fread(passwd, 1, sizeof(passwd) - 1, fp);
    fclose(fp);
    passwd[n] = '\0';
    (void)ogconn_set_conn_attr(conn->conn, OGCONN_ATTR_SSL_MODE, &ssl_mode, sizeof(ssl_mode));
    (void)ogconn_set_conn_attr(conn->conn, OGCONN_ATTR_UDS_SERVER_PATH, server_path, (uint32)strlen(server_path));
    if (ogconn_connect(conn->conn, "uds", "SYSDBA", passwd) != OGCONN_SUCCESS) {
        snb_set_error(conn, "connect");
        fprintf(stderr, "connect failed: %s\n", conn->error);
        ogconn_free_conn(conn->conn);
        free(conn);
        return -1;
    }
    if (ogconn_alloc_stmt(conn->conn, &conn->stmt) != OGCONN_SUCCESS) {
        snb_set_error(conn, "stmt");
        ogconn_disconnect(conn->conn);
        ogconn_free_conn(conn->conn);
        free(conn);
        return -1;
    }
    *out = conn;
    return 0;
}

void snb_conn_close(snb_conn_t *conn)
{
    if (conn == NULL) {
        return;
    }
    if (conn->stmt != NULL) {
        ogconn_free_stmt(conn->stmt);
    }
    if (conn->conn != NULL) {
        ogconn_disconnect(conn->conn);
        ogconn_free_conn(conn->conn);
    }
    free(conn);
}

int snb_conn_exec(snb_conn_t *conn, const char *sql)
{
    if (ogconn_prepare(conn->stmt, sql) != OGCONN_SUCCESS) {
        snb_set_error(conn, "prepare");
        return -1;
    }
    if (ogconn_execute(conn->stmt) != OGCONN_SUCCESS) {
        snb_set_error(conn, "execute");
        return -1;
    }
    return 0;
}

void snb_result_free(snb_result_t *result)
{
    if (result == NULL) {
        return;
    }
    free(result->cells);
    free(result->nulls);
    result->cells = NULL;
    result->nulls = NULL;
    result->row_count = 0;
    result->col_count = 0;
}

int snb_conn_query(snb_conn_t *conn, const char *sql, snb_result_t *result)
{
    uint32 col_count = 0;
    uint32 rows = 0;
    uint32 cap = 64;
    uint32 c;

    memset(result, 0, sizeof(*result));
    if (ogconn_prepare(conn->stmt, sql) != OGCONN_SUCCESS) {
        snb_set_error(conn, "prepare");
        return -1;
    }
    if (ogconn_execute(conn->stmt) != OGCONN_SUCCESS) {
        snb_set_error(conn, "execute");
        return -1;
    }
    if (ogconn_get_column_count(conn->stmt, &col_count) != OGCONN_SUCCESS) {
        snb_set_error(conn, "column count");
        return -1;
    }
    if (col_count > SNB_MAX_COL) {
        snprintf(conn->error, sizeof(conn->error), "too many columns");
        return -1;
    }
    result->col_count = col_count;
    result->cells = (char *)calloc((size_t)cap * col_count, SNB_CELL);
    result->nulls = (uint8_t *)calloc((size_t)cap * col_count, 1);
    if (result->cells == NULL || result->nulls == NULL) {
        snb_result_free(result);
        return -1;
    }
    for (;;) {
        if (ogconn_fetch(conn->stmt, &rows) != OGCONN_SUCCESS) {
            snb_set_error(conn, "fetch");
            snb_result_free(result);
            return -1;
        }
        if (rows == 0) {
            break;
        }
        if (result->row_count >= SNB_MAX_ROW) {
            snprintf(conn->error, sizeof(conn->error), "too many rows");
            snb_result_free(result);
            return -1;
        }
        if (result->row_count >= cap) {
            uint32 next = cap * 2;
            char *cells = (char *)realloc(result->cells, (size_t)next * col_count * SNB_CELL);
            uint8_t *nulls = (uint8_t *)realloc(result->nulls, (size_t)next * col_count);
            if (cells == NULL || nulls == NULL) {
                free(cells);
                snb_result_free(result);
                return -1;
            }
            result->cells = cells;
            result->nulls = nulls;
            memset(result->nulls + (size_t)cap * col_count, 0, (size_t)(next - cap) * col_count);
            cap = next;
        }
        for (c = 0; c < col_count; c++) {
            char *cell = result->cells + ((size_t)result->row_count * col_count + c) * SNB_CELL;
            cell[0] = '\0';
            if (ogconn_column_as_string(conn->stmt, c, cell, SNB_CELL) != OGCONN_SUCCESS) {
                result->nulls[result->row_count * col_count + c] = 1;
                cell[0] = '\0';
            }
        }
        result->row_count++;
    }
    return 0;
}
