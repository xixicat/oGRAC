#ifndef SNB_CONN_H
#define SNB_CONN_H

#include <stdint.h>

#define SNB_MAX_COL 24
#define SNB_CELL 1024
#define SNB_MAX_ROW 200000

typedef struct st_snb_conn snb_conn_t;

typedef struct st_snb_result {
    uint32_t col_count;
    uint32_t row_count;
    char *cells; /* row_count * col_count * SNB_CELL */
    uint8_t *nulls;
} snb_result_t;

int snb_conn_open(snb_conn_t **out);
void snb_conn_close(snb_conn_t *conn);
int snb_conn_exec(snb_conn_t *conn, const char *sql);
int snb_conn_query(snb_conn_t *conn, const char *sql, snb_result_t *result);
void snb_result_free(snb_result_t *result);
const char *snb_conn_error(snb_conn_t *conn);

#endif
