#define _GNU_SOURCE
#include "snb_conn.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define MAX_LINE 8192
#define MAX_FIELD 20
#define MAX_EVENT 12000

typedef struct st_golden_case {
    char params[8][2][128];
    uint32_t param_count;
    char *rows_json;
} golden_case_t;

typedef struct st_golden {
    char query[64];
    uint32_t case_count;
    golden_case_t *cases;
    int order_sensitive;
} golden_t;

typedef struct st_event {
    long long when;
    int op;
    int seq;
    int nfields;
    char *fields[MAX_FIELD];
} event_t;

static snb_conn_t *g_conn;
static uint32_t g_executed;
static uint32_t g_comparable;
static uint32_t g_matched;
static int g_have_diff;
static char g_diff[2048];

static const char *g_queries[] = {
    "interactive-short-1", "interactive-short-2", "interactive-short-3", "interactive-short-4",
    "interactive-short-5", "interactive-short-6", "interactive-short-7", "interactive-complex-1",
    "interactive-complex-2", "interactive-complex-3", "interactive-complex-4", "interactive-complex-5",
    "interactive-complex-6", "interactive-complex-7", "interactive-complex-8", "interactive-complex-9",
    "interactive-complex-10", "interactive-complex-11", "interactive-complex-12", "interactive-complex-13",
    "interactive-complex-14"
};

static int query_ordered(const char *name)
{
    if (strcmp(name, "interactive-short-1") == 0 || strcmp(name, "interactive-short-4") == 0 ||
        strcmp(name, "interactive-short-5") == 0 || strcmp(name, "interactive-short-6") == 0 ||
        strcmp(name, "interactive-complex-13") == 0) {
        return 0;
    }
    return 1;
}

static void set_diff(const char *text)
{
    if (!g_have_diff) {
        snprintf(g_diff, sizeof(g_diff), "%s", text);
        g_have_diff = 1;
    }
}

static char *read_file(const char *path)
{
    FILE *fp = fopen(path, "rb");
    long n;
    char *buf;
    if (fp == NULL) {
        fprintf(stderr, "cannot open %s\n", path);
        return NULL;
    }
    fseek(fp, 0, SEEK_END);
    n = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    buf = (char *)malloc((size_t)n + 1);
    if (buf == NULL) {
        fclose(fp);
        return NULL;
    }
    if (fread(buf, 1, (size_t)n, fp) != (size_t)n) {
        free(buf);
        fclose(fp);
        return NULL;
    }
    buf[n] = '\0';
    fclose(fp);
    return buf;
}

static const char *skip_ws(const char *p)
{
    while (*p != '\0' && isspace((unsigned char)*p)) {
        p++;
    }
    return p;
}

static const char *parse_json_string(const char *p, char *out, size_t cap)
{
    size_t n = 0;
    p = skip_ws(p);
    if (*p != '"') {
        return NULL;
    }
    p++;
    while (*p != '\0' && *p != '"') {
        char ch = *p++;
        if (ch == '\\' && *p != '\0') {
            ch = *p++;
            if (ch == 'n') {
                ch = '\n';
            } else if (ch == 't') {
                ch = '\t';
            }
        }
        if (n + 1 < cap) {
            out[n++] = ch;
        }
    }
    if (*p != '"') {
        return NULL;
    }
    out[n] = '\0';
    return p + 1;
}

static const char *find_key(const char *json, const char *key)
{
    char pat[80];
    const char *p;
    snprintf(pat, sizeof(pat), "\"%s\"", key);
    p = strstr(json, pat);
    if (p == NULL) {
        return NULL;
    }
    p += strlen(pat);
    p = skip_ws(p);
    if (*p != ':') {
        return NULL;
    }
    return skip_ws(p + 1);
}

static int load_golden(const char *path, golden_t *golden)
{
    char *json = read_file(path);
    const char *p;
    const char *cases;
    if (json == NULL) {
        return -1;
    }
    memset(golden, 0, sizeof(*golden));
    p = find_key(json, "query");
    if (p == NULL || parse_json_string(p, golden->query, sizeof(golden->query)) == NULL) {
        free(json);
        return -1;
    }
    golden->order_sensitive = query_ordered(golden->query);
    cases = find_key(json, "cases");
    if (cases == NULL || *cases != '[') {
        free(json);
        return -1;
    }
    p = cases + 1;
    while (*(p = skip_ws(p)) != '\0' && *p != ']') {
        golden_case_t *grown;
        golden_case_t *item;
        const char *params;
        const char *rows;
        if (*p == ',') {
            p++;
            continue;
        }
        if (*p != '{') {
            free(json);
            return -1;
        }
        grown = (golden_case_t *)realloc(golden->cases, (golden->case_count + 1) * sizeof(golden_case_t));
        if (grown == NULL) {
            free(json);
            return -1;
        }
        golden->cases = grown;
        item = &golden->cases[golden->case_count];
        memset(item, 0, sizeof(*item));
        params = find_key(p, "params");
        rows = find_key(p, "rows");
        if (params == NULL || rows == NULL || *params != '{') {
            free(json);
            return -1;
        }
        params++;
        while (*(params = skip_ws(params)) != '\0' && *params != '}') {
            char key[64];
            char val[128];
            if (*params == ',') {
                params++;
                continue;
            }
            params = parse_json_string(params, key, sizeof(key));
            if (params == NULL) {
                free(json);
                return -1;
            }
            params = skip_ws(params);
            if (*params != ':') {
                free(json);
                return -1;
            }
            params = skip_ws(params + 1);
            if (*params == '"') {
                params = parse_json_string(params, val, sizeof(val));
            } else {
                size_t n = 0;
                while (*params != '\0' && *params != ',' && *params != '}' && !isspace((unsigned char)*params)) {
                    if (n + 1 < sizeof(val)) {
                        val[n++] = *params;
                    }
                    params++;
                }
                val[n] = '\0';
            }
            if (params == NULL || item->param_count >= 8) {
                free(json);
                return -1;
            }
            snprintf(item->params[item->param_count][0], sizeof(item->params[item->param_count][0]), "%s", key);
            snprintf(item->params[item->param_count][1], sizeof(item->params[item->param_count][1]), "%s", val);
            item->param_count++;
        }
        {
            int depth = 0;
            const char *start = rows;
            const char *q = rows;
            if (*q != '[') {
                free(json);
                return -1;
            }
            do {
                if (*q == '[') {
                    depth++;
                } else if (*q == ']') {
                    depth--;
                } else if (*q == '"') {
                    q++;
                    while (*q != '\0' && *q != '"') {
                        if (*q == '\\' && q[1] != '\0') {
                            q++;
                        }
                        q++;
                    }
                }
                q++;
            } while (*q != '\0' && depth > 0);
            item->rows_json = (char *)malloc((size_t)(q - start) + 1);
            if (item->rows_json == NULL) {
                free(json);
                return -1;
            }
            memcpy(item->rows_json, start, (size_t)(q - start));
            item->rows_json[q - start] = '\0';
        }
        golden->case_count++;
        p = rows;
        {
            int depth = 0;
            do {
                if (*p == '[') {
                    depth++;
                } else if (*p == ']') {
                    depth--;
                } else if (*p == '"') {
                    p++;
                    while (*p != '\0' && *p != '"') {
                        if (*p == '\\' && p[1] != '\0') {
                            p++;
                        }
                        p++;
                    }
                }
                p++;
            } while (*p != '\0' && depth > 0);
        }
        p = strchr(p, '}');
        if (p == NULL) {
            free(json);
            return -1;
        }
        p++;
    }
    free(json);
    return 0;
}

static void free_golden(golden_t *golden)
{
    uint32_t i;
    for (i = 0; i < golden->case_count; i++) {
        free(golden->cases[i].rows_json);
    }
    free(golden->cases);
}

static int bind_param(const char *name, const char *value)
{
    char sql[2048];
    char quoted[1600];
    size_t n = 0;
    const char *p;

    if (strchr(value, '"') != NULL) {
        fprintf(stderr, "param %s contains quote\n", name);
        return -1;
    }
    for (p = value; *p != '\0'; p++) {
        if (n + 2 >= sizeof(quoted)) {
            fprintf(stderr, "param %s too long\n", name);
            return -1;
        }
        if (*p == '\'') {
            quoted[n++] = '\'';
        }
        quoted[n++] = *p;
    }
    quoted[n] = '\0';
    snprintf(sql, sizeof(sql), "GRAPH BIND %s '%s'", name, quoted);
    if (snb_conn_exec(g_conn, sql) != 0) {
        fprintf(stderr, "bind %s failed: %s\n", name, snb_conn_error(g_conn));
        return -1;
    }
    return 0;
}

static char *load_query_text(const char *query_dir, const char *name)
{
    char path[512];
    char *raw;
    char *out;
    const char *p;
    size_t n = 0;
    snprintf(path, sizeof(path), "%s/%s.cypher", query_dir, name);
    raw = read_file(path);
    if (raw == NULL) {
        return NULL;
    }
    out = (char *)malloc(strlen(raw) + 1);
    if (out == NULL) {
        free(raw);
        return NULL;
    }
    p = raw;
    while (*p != '\0') {
        if (p[0] == '/' && p[1] == '/') {
            while (*p != '\0' && *p != '\n') {
                p++;
            }
            continue;
        }
        if (p[0] == '/' && p[1] == '*') {
            p += 2;
            while (*p != '\0' && !(p[0] == '*' && p[1] == '/')) {
                p++;
            }
            if (*p != '\0') {
                p += 2;
            }
            continue;
        }
        if (*p == '\n' || *p == '\r' || *p == '\t' || *p == ' ') {
            if (n == 0 || out[n - 1] != ' ') {
                out[n++] = ' ';
            }
        } else {
            out[n++] = *p;
        }
        p++;
    }
    out[n] = '\0';
    free(raw);
    return out;
}

static void replace_all(char *sql, size_t cap, const char *from, const char *to)
{
    char *hit = strstr(sql, from);
    size_t from_n = strlen(from);
    size_t to_n = strlen(to);
    while (hit != NULL) {
        size_t tail = strlen(hit + from_n);
        if ((size_t)(hit - sql) + to_n + tail + 1 > cap) {
            return;
        }
        memmove(hit + to_n, hit + from_n, tail + 1);
        memcpy(hit, to, to_n);
        hit = strstr(hit + to_n, from);
    }
}

static char *apply_rulings(const char *name, char *sql)
{
    size_t cap = strlen(sql) + 1024;
    char *out = (char *)realloc(sql, cap);
    if (out == NULL) {
        free(sql);
        return NULL;
    }
    if (strcmp(name, "interactive-complex-13") == 0) {
        /* Official MATCH returns no row when either person is absent.
         * golden/rulings.txt: persons 3279 and 3280 are absent and the result is -1. */
        snprintf(out, cap,
            "OPTIONAL MATCH (person1:Person {id: $person1Id}) "
            "OPTIONAL MATCH (person2:Person {id: $person2Id}) "
            "OPTIONAL MATCH path = shortestPath((person1)-[:KNOWS*]-(person2)) "
            "RETURN CASE WHEN person1 IS NULL OR person2 IS NULL OR path IS NULL "
            "THEN -1 ELSE length(path) END AS shortestPathLength");
        return out;
    }
    /* golden/rulings.txt: content uses COALESCE(imageFile, content); IC12 counts join rows. */
    replace_all(out, cap, "coalesce(message.content,message.imageFile)", "coalesce(message.imageFile,message.content)");
    replace_all(out, cap, "coalesce(message.content, message.imageFile)", "coalesce(message.imageFile, message.content)");
    replace_all(out, cap, "coalesce(m.content, m.imageFile)", "coalesce(m.imageFile, m.content)");
    replace_all(out, cap, "coalesce(latestLike.msg.content, latestLike.msg.imageFile)",
        "coalesce(latestLike.msg.imageFile, latestLike.msg.content)");
    replace_all(out, cap, "count(DISTINCT comment)", "count(*)");
    if (strcmp(name, "interactive-short-4") == 0) {
        replace_all(out, cap,
            "m.creationDate as messageCreationDate, coalesce(m.imageFile, m.content) as messageContent",
            "coalesce(m.imageFile, m.content) as messageContent, m.creationDate as messageCreationDate");
        (void)name;
    }
    return out;
}

static void canon_cell(const char *in, char *out, size_t cap)
{
    const char *p = in;
    size_t n = 0;
    if (in == NULL) {
        out[0] = '\0';
        return;
    }
    while (*p == ' ') {
        p++;
    }
    if (strcmp(p, "true") == 0 || strcmp(p, "TRUE") == 0) {
        snprintf(out, cap, "1");
        return;
    }
    if (strcmp(p, "false") == 0 || strcmp(p, "FALSE") == 0) {
        snprintf(out, cap, "0");
        return;
    }
    if (p[0] == '[') {
        while (*p != '\0' && n + 1 < cap) {
            if (*p == ' ' || *p == '\n' || *p == '\r' || *p == '\t' || *p == '"') {
                p++;
                continue;
            }
            out[n++] = *p++;
        }
        out[n] = '\0';
        return;
    }
    snprintf(out, cap, "%s", p);
}

static int parse_golden_rows(const char *json, char ***rows, uint32_t *row_count, uint32_t *col_count)
{
    const char *p = skip_ws(json);
    uint32_t cap = 8;
    *row_count = 0;
    *col_count = 0;
    *rows = NULL;
    if (*p != '[') {
        return -1;
    }
    p++;
    *rows = (char **)calloc(cap, sizeof(char *));
    if (*rows == NULL) {
        return -1;
    }
    while (*(p = skip_ws(p)) != '\0' && *p != ']') {
        char *line;
        size_t used = 0;
        uint32_t cols = 0;
        if (*p == ',') {
            p++;
            continue;
        }
        if (*p != '[') {
            return -1;
        }
        p++;
        line = (char *)calloc(1, SNB_CELL);
        if (line == NULL) {
            return -1;
        }
        while (*(p = skip_ws(p)) != '\0' && *p != ']') {
            char cell[SNB_CELL];
            char canon[SNB_CELL];
            if (*p == ',') {
                p++;
                continue;
            }
            if (*p == '"') {
                p = parse_json_string(p, cell, sizeof(cell));
                if (p == NULL) {
                    free(line);
                    return -1;
                }
            } else if (*p == '[') {
                int depth = 0;
                size_t n = 0;
                do {
                    if (*p == '[') {
                        depth++;
                    } else if (*p == ']') {
                        depth--;
                    } else if (*p == '"') {
                        cell[n++] = *p++;
                        while (*p != '\0' && *p != '"') {
                            if (n + 1 < sizeof(cell)) {
                                cell[n++] = *p;
                            }
                            if (*p == '\\' && p[1] != '\0') {
                                p++;
                                if (n + 1 < sizeof(cell)) {
                                    cell[n++] = *p;
                                }
                            }
                            p++;
                        }
                    }
                    if (n + 1 < sizeof(cell)) {
                        cell[n++] = *p;
                    }
                    p++;
                } while (*p != '\0' && depth > 0);
                cell[n] = '\0';
            } else if (strncmp(p, "null", 4) == 0) {
                cell[0] = '\0';
                p += 4;
            } else {
                size_t n = 0;
                while (*p != '\0' && *p != ',' && *p != ']' && !isspace((unsigned char)*p)) {
                    if (n + 1 < sizeof(cell)) {
                        cell[n++] = *p;
                    }
                    p++;
                }
                cell[n] = '\0';
            }
            canon_cell(cell, canon, sizeof(canon));
            if (cols > 0 && used + 1 < SNB_CELL) {
                line[used++] = '\x1f';
            }
            snprintf(line + used, SNB_CELL - used, "%s", canon);
            used = strlen(line);
            cols++;
        }
        if (*p == ']') {
            p++;
        }
        if (*col_count == 0) {
            *col_count = cols;
        }
        if (*row_count >= cap) {
            char **grown;
            cap *= 2;
            grown = (char **)realloc(*rows, cap * sizeof(char *));
            if (grown == NULL) {
                free(line);
                return -1;
            }
            *rows = grown;
        }
        (*rows)[(*row_count)++] = line;
    }
    return 0;
}

static int cmp_row(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

static void free_rows(char **rows, uint32_t n)
{
    uint32_t i;
    for (i = 0; i < n; i++) {
        free(rows[i]);
    }
    free(rows);
}

static int list_item_span(const char *list, uint32_t index, const char **start, const char **end)
{
    const char *p = list;
    uint32_t n = 0;
    int depth = 0;

    if (list == NULL || list[0] != '[') {
        return -1;
    }
    p++;
    *start = p;
    while (*p != '\0') {
        if (*p == '[') {
            depth++;
        } else if (*p == ']') {
            if (depth == 0) {
                if (n == index) {
                    *end = p;
                    return 0;
                }
                return -1;
            }
            depth--;
        } else if (*p == ',' && depth == 0) {
            if (n == index) {
                *end = p;
                return 0;
            }
            n++;
            *start = p + 1;
        }
        p++;
    }
    return -1;
}

static uint32_t list_item_count(const char *list)
{
    uint32_t n = 0;
    const char *start;
    const char *end;
    if (list == NULL || strcmp(list, "[]") == 0) {
        return 0;
    }
    while (list_item_span(list, n, &start, &end) == 0) {
        n++;
    }
    return n;
}

static int cmp_text(const void *a, const void *b)
{
    return strcmp(*(char *const *)a, *(char *const *)b);
}

/* rulings.txt: IC1 emails/languages/universities/companies and IC12 tag names are lexicographic. */
static void sort_list_cell(char *cell, size_t cap)
{
    uint32_t n;
    uint32_t i;
    char **items;
    char out[SNB_CELL];
    size_t used = 0;

    if (cell == NULL || cell[0] != '[') {
        return;
    }
    n = list_item_count(cell);
    if (n < 2) {
        return;
    }
    items = (char **)calloc(n, sizeof(char *));
    if (items == NULL) {
        return;
    }
    for (i = 0; i < n; i++) {
        const char *start;
        const char *end;
        size_t len;
        if (list_item_span(cell, i, &start, &end) != 0) {
            break;
        }
        len = (size_t)(end - start);
        items[i] = (char *)malloc(len + 1);
        if (items[i] == NULL) {
            break;
        }
        memcpy(items[i], start, len);
        items[i][len] = '\0';
    }
    if (i == n) {
        qsort(items, n, sizeof(char *), cmp_text);
        out[used++] = '[';
        for (i = 0; i < n; i++) {
            size_t len = strlen(items[i]);
            if (i > 0 && used + 1 < sizeof(out)) {
                out[used++] = ',';
            }
            if (used + len >= sizeof(out)) {
                len = sizeof(out) - used - 1;
            }
            memcpy(out + used, items[i], len);
            used += len;
        }
        if (used + 1 < sizeof(out)) {
            out[used++] = ']';
        }
        out[used] = '\0';
        snprintf(cell, cap, "%s", out);
    }
    for (i = 0; i < n; i++) {
        free(items[i]);
    }
    free(items);
}

static void apply_list_rulings(const char *query, char *row)
{
    char *fields[MAX_FIELD];
    char copy[SNB_CELL];
    int n = 0;
    int i;
    int cols[5];
    int ncol = 0;

    if (strcmp(query, "interactive-complex-1") == 0) {
        cols[ncol++] = 8;
        cols[ncol++] = 9;
        cols[ncol++] = 11;
        cols[ncol++] = 12;
    } else if (strcmp(query, "interactive-complex-12") == 0) {
        cols[ncol++] = 3;
    } else {
        return;
    }
    snprintf(copy, sizeof(copy), "%s", row);
    fields[n++] = copy;
    for (i = 0; copy[i] != '\0' && n < MAX_FIELD; i++) {
        if (copy[i] == '\x1f') {
            copy[i] = '\0';
            fields[n++] = copy + i + 1;
        }
    }
    for (i = 0; i < ncol; i++) {
        if (cols[i] < n) {
            sort_list_cell(fields[cols[i]], SNB_CELL);
        }
    }
    row[0] = '\0';
    for (i = 0; i < n; i++) {
        if (i > 0) {
            strncat(row, "\x1f", SNB_CELL - strlen(row) - 1);
        }
        strncat(row, fields[i], SNB_CELL - strlen(row) - 1);
    }
}

static void format_ic14_weight(char *row)
{
    char *sep = strrchr(row, '\x1f');
    double weight;
    if (sep == NULL) {
        return;
    }
    weight = strtod(sep + 1, NULL);
    snprintf(sep + 1, SNB_CELL - (size_t)(sep + 1 - row), "%.1f", weight);
}

static int cmp_ic14(const void *left, const void *right)
{
    const char *a = *(const char *const *)left;
    const char *b = *(const char *const *)right;
    const char *as = strrchr(a, '\x1f');
    const char *bs = strrchr(b, '\x1f');
    double aw = as != NULL ? strtod(as + 1, NULL) : 0;
    double bw = bs != NULL ? strtod(bs + 1, NULL) : 0;
    if (aw != bw) {
        return aw > bw ? -1 : 1;
    }
    {
        const char *pa = a;
        const char *pb = b;
        while (*pa != '\0' && *pb != '\0' && (as == NULL || pa < as) && (bs == NULL || pb < bs)) {
            while (*pa != '\0' && (*pa < '0' || *pa > '9') && (as == NULL || pa < as)) {
                pa++;
            }
            while (*pb != '\0' && (*pb < '0' || *pb > '9') && (bs == NULL || pb < bs)) {
                pb++;
            }
            if ((as != NULL && pa >= as) || (bs != NULL && pb >= bs) || *pa == '\0' || *pb == '\0') {
                break;
            }
            {
                long long ia = strtoll(pa, NULL, 10);
                long long ib = strtoll(pb, NULL, 10);
                if (ia != ib) {
                    return ia < ib ? -1 : 1;
                }
                while (*pa >= '0' && *pa <= '9') {
                    pa++;
                }
                while (*pb >= '0' && *pb <= '9') {
                    pb++;
                }
            }
        }
    }
    return 0;
}

static int compare_case(const char *query, golden_case_t *item, snb_result_t *got)
{
    char **expect_rows = NULL;
    uint32_t expect_n = 0;
    uint32_t expect_cols = 0;
    char **got_rows;
    uint32_t i;
    uint32_t c;
    char detail[2048];

    if (parse_golden_rows(item->rows_json, &expect_rows, &expect_n, &expect_cols) != 0) {
        snprintf(detail, sizeof(detail), "%s golden parse failed", query);
        set_diff(detail);
        return -1;
    }
    got_rows = (char **)calloc(got->row_count == 0 ? 1 : got->row_count, sizeof(char *));
    if (got_rows == NULL) {
        free_rows(expect_rows, expect_n);
        return -1;
    }
    for (i = 0; i < got->row_count; i++) {
        char line[SNB_CELL];
        size_t used = 0;
        line[0] = '\0';
        for (c = 0; c < got->col_count; c++) {
            char canon[SNB_CELL];
            const char *cell = got->cells + ((size_t)i * got->col_count + c) * SNB_CELL;
            if (got->nulls[i * got->col_count + c]) {
                canon[0] = '\0';
            } else {
                canon_cell(cell, canon, sizeof(canon));
            }
            if (c > 0 && used + 1 < sizeof(line)) {
                line[used++] = '\x1f';
                line[used] = '\0';
            }
            snprintf(line + used, sizeof(line) - used, "%s", canon);
            used = strlen(line);
        }
        got_rows[i] = strdup(line);
    }
    for (i = 0; i < expect_n; i++) {
        apply_list_rulings(query, expect_rows[i]);
    }
    for (i = 0; i < got->row_count; i++) {
        apply_list_rulings(query, got_rows[i]);
    }
    if (strcmp(query, "interactive-complex-14") == 0) {
        for (i = 0; i < expect_n; i++) {
            format_ic14_weight(expect_rows[i]);
        }
        for (i = 0; i < got->row_count; i++) {
            format_ic14_weight(got_rows[i]);
        }
        qsort(expect_rows, expect_n, sizeof(char *), cmp_ic14);
        qsort(got_rows, got->row_count, sizeof(char *), cmp_ic14);
    }
    if (!query_ordered(query)) {
        qsort(expect_rows, expect_n, sizeof(char *), cmp_row);
        qsort(got_rows, got->row_count, sizeof(char *), cmp_row);
    }
    if (expect_n != got->row_count) {
        snprintf(detail, sizeof(detail), "%s params0=%s row count expect %u got %u", query,
            item->param_count > 0 ? item->params[0][1] : "", expect_n, got->row_count);
        set_diff(detail);
        free_rows(expect_rows, expect_n);
        free_rows(got_rows, got->row_count);
        return -1;
    }
    for (i = 0; i < expect_n; i++) {
        if (strcmp(expect_rows[i], got_rows[i]) != 0) {
            snprintf(detail, sizeof(detail), "%s row %u expect [%s] got [%s]", query, i, expect_rows[i], got_rows[i]);
            set_diff(detail);
            free_rows(expect_rows, expect_n);
            free_rows(got_rows, got->row_count);
            return -1;
        }
    }
    free_rows(expect_rows, expect_n);
    free_rows(got_rows, got->row_count);
    return 0;
}

static int run_reads(const char *golden_dir, const char *query_dir)
{
    uint32_t q;
    for (q = 0; q < sizeof(g_queries) / sizeof(g_queries[0]); q++) {
        char path[512];
        golden_t golden;
        char *sql;
        uint32_t i;
        snprintf(path, sizeof(path), "%s/%s.json", golden_dir, g_queries[q]);
        if (load_golden(path, &golden) != 0) {
            fprintf(stderr, "cannot load %s\n", path);
            return -1;
        }
        sql = load_query_text(query_dir, g_queries[q]);
        if (sql != NULL) {
            sql = apply_rulings(g_queries[q], sql);
        }
        if (sql == NULL) {
            free_golden(&golden);
            return -1;
        }
        for (i = 0; i < golden.case_count; i++) {
            uint32_t p;
            snb_result_t result;
            g_executed++;
            for (p = 0; p < golden.cases[i].param_count; p++) {
                if (bind_param(golden.cases[i].params[p][0], golden.cases[i].params[p][1]) != 0) {
                    char detail[512];
                    snprintf(detail, sizeof(detail), "%s bind failed: %s", g_queries[q], snb_conn_error(g_conn));
                    set_diff(detail);
                    free(sql);
                    free_golden(&golden);
                    return -1;
                }
            }
            /* Official Cypher uses $endDate. Substitution files store startDate and durationDays. */
            {
                const char *start = NULL;
                const char *days = NULL;
                for (p = 0; p < golden.cases[i].param_count; p++) {
                    if (strcmp(golden.cases[i].params[p][0], "startDate") == 0) {
                        start = golden.cases[i].params[p][1];
                    } else if (strcmp(golden.cases[i].params[p][0], "durationDays") == 0) {
                        days = golden.cases[i].params[p][1];
                    }
                }
                if (start != NULL && days != NULL) {
                    char end[32];
                    long long end_ms = atoll(start) + atoll(days) * 86400000LL;
                    snprintf(end, sizeof(end), "%lld", end_ms);
                    if (bind_param("endDate", end) != 0) {
                        char detail[512];
                        snprintf(detail, sizeof(detail), "%s bind failed: %s", g_queries[q], snb_conn_error(g_conn));
                        set_diff(detail);
                        free(sql);
                        free_golden(&golden);
                        return -1;
                    }
                }
            }
            if (snb_conn_query(g_conn, sql, &result) != 0) {
                char detail[1024];
                snprintf(detail, sizeof(detail), "%s execute failed: %s", g_queries[q], snb_conn_error(g_conn));
                set_diff(detail);
                free(sql);
                free_golden(&golden);
                return -1;
            }
            g_comparable++;
            if (compare_case(g_queries[q], &golden.cases[i], &result) != 0) {
                snb_result_free(&result);
                free(sql);
                free_golden(&golden);
                return -1;
            }
            g_matched++;
            snb_result_free(&result);
        }
        printf("%s cases %u\n", g_queries[q], golden.case_count);
        free(sql);
        free_golden(&golden);
        if (g_have_diff) {
            return -1;
        }
    }
    return 0;
}

static int split_line(char *line, char **fields, int max_fields)
{
    int n = 0;
    char *p = line;
    while (n < max_fields) {
        fields[n++] = p;
        p = strchr(p, '|');
        if (p == NULL) {
            break;
        }
        *p = '\0';
        p++;
    }
    if (n > 0) {
        size_t len = strlen(fields[n - 1]);
        while (len > 0 && (fields[n - 1][len - 1] == '\n' || fields[n - 1][len - 1] == '\r')) {
            fields[n - 1][--len] = '\0';
        }
    }
    return n;
}

static int read_events(const char *path, event_t *events, uint32_t *count, int *seq)
{
    FILE *fp = fopen(path, "r");
    char line[MAX_LINE];
    if (fp == NULL) {
        fprintf(stderr, "cannot open %s\n", path);
        return -1;
    }
    while (fgets(line, sizeof(line), fp) != NULL) {
        char *fields[MAX_FIELD];
        int n = split_line(line, fields, MAX_FIELD);
        int i;
        if (*count >= MAX_EVENT || n < 4) {
            fclose(fp);
            return -1;
        }
        events[*count].when = atoll(fields[0]);
        events[*count].op = atoi(fields[2]);
        events[*count].seq = (*seq)++;
        events[*count].nfields = n - 3;
        for (i = 0; i < events[*count].nfields; i++) {
            events[*count].fields[i] = strdup(fields[i + 3]);
        }
        (*count)++;
    }
    fclose(fp);
    return 0;
}

static int cmp_event(const void *a, const void *b)
{
    const event_t *left = (const event_t *)a;
    const event_t *right = (const event_t *)b;
    if (left->when < right->when) {
        return -1;
    }
    if (left->when > right->when) {
        return 1;
    }
    return left->seq - right->seq;
}

static void epoch_date(const char *ms, char *out, size_t cap)
{
    time_t sec = (time_t)(strtoll(ms, NULL, 10) / 1000);
    struct tm tm;
    gmtime_r(&sec, &tm);
    snprintf(out, cap, "%04d-%02d-%02d", tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday);
}

static void to_list(const char *src, char *out, size_t cap, int pairs)
{
    size_t n = 0;
    const char *p = src;
    out[n++] = '[';
    if (src == NULL || src[0] == '\0') {
        out[n++] = ']';
        out[n] = '\0';
        return;
    }
    while (*p != '\0' && n + 4 < cap) {
        const char *sep = strchr(p, ';');
        size_t len = sep == NULL ? strlen(p) : (size_t)(sep - p);
        if (n > 1) {
            out[n++] = ',';
        }
        if (pairs) {
            const char *comma = (const char *)memchr(p, ',', len);
            out[n++] = '[';
            if (comma != NULL) {
                memcpy(out + n, p, (size_t)(comma - p));
                n += (size_t)(comma - p);
                out[n++] = ',';
                memcpy(out + n, comma + 1, len - (size_t)(comma - p) - 1);
                n += len - (size_t)(comma - p) - 1;
            }
            out[n++] = ']';
        } else {
            memcpy(out + n, p, len);
            n += len;
        }
        if (sep == NULL) {
            break;
        }
        p = sep + 1;
    }
    out[n++] = ']';
    out[n] = '\0';
}

static int apply_event(event_t *event, char **updates)
{
    char birthday[16];
    char list[1024];
    char *f = NULL;
    (void)f;
    if (event->op == 1) {
        epoch_date(event->fields[4], birthday, sizeof(birthday));
        to_list(event->fields[11], list, sizeof(list), 0);
        if (bind_param("personId", event->fields[0]) != 0 || bind_param("personFirstName", event->fields[1]) != 0 ||
            bind_param("personLastName", event->fields[2]) != 0 || bind_param("gender", event->fields[3]) != 0 ||
            bind_param("birthday", birthday) != 0 || bind_param("creationDate", event->fields[5]) != 0 ||
            bind_param("locationIP", event->fields[6]) != 0 || bind_param("browserUsed", event->fields[7]) != 0 ||
            bind_param("cityId", event->fields[8]) != 0 || bind_param("languages", event->fields[9]) != 0 ||
            bind_param("emails", event->fields[10]) != 0 || bind_param("tagIds", list) != 0) {
            return -1;
        }
        to_list(event->fields[12], list, sizeof(list), 1);
        if (bind_param("studyAt", list) != 0) {
            return -1;
        }
        to_list(event->fields[13], list, sizeof(list), 1);
        if (bind_param("workAt", list) != 0 || snb_conn_exec(g_conn, updates[1]) != 0) {
            return -1;
        }
        return 0;
    }
    if (event->op == 2) {
        return bind_param("personId", event->fields[0]) == 0 && bind_param("postId", event->fields[1]) == 0 &&
                bind_param("creationDate", event->fields[2]) == 0 && snb_conn_exec(g_conn, updates[2]) == 0
            ? 0
            : -1;
    }
    if (event->op == 3) {
        return bind_param("personId", event->fields[0]) == 0 && bind_param("commentId", event->fields[1]) == 0 &&
                bind_param("creationDate", event->fields[2]) == 0 && snb_conn_exec(g_conn, updates[3]) == 0
            ? 0
            : -1;
    }
    if (event->op == 4) {
        to_list(event->fields[4], list, sizeof(list), 0);
        return bind_param("forumId", event->fields[0]) == 0 && bind_param("forumTitle", event->fields[1]) == 0 &&
                bind_param("creationDate", event->fields[2]) == 0 &&
                bind_param("moderatorPersonId", event->fields[3]) == 0 && bind_param("tagIds", list) == 0 &&
                snb_conn_exec(g_conn, updates[4]) == 0
            ? 0
            : -1;
    }
    if (event->op == 5) {
        return bind_param("forumId", event->fields[0]) == 0 && bind_param("personId", event->fields[1]) == 0 &&
                bind_param("joinDate", event->fields[2]) == 0 && snb_conn_exec(g_conn, updates[5]) == 0
            ? 0
            : -1;
    }
    if (event->op == 6) {
        to_list(event->nfields > 11 ? event->fields[11] : "", list, sizeof(list), 0);
        return bind_param("postId", event->fields[0]) == 0 && bind_param("imageFile", event->fields[1]) == 0 &&
                bind_param("creationDate", event->fields[2]) == 0 && bind_param("locationIP", event->fields[3]) == 0 &&
                bind_param("browserUsed", event->fields[4]) == 0 && bind_param("language", event->fields[5]) == 0 &&
                bind_param("content", event->fields[6]) == 0 && bind_param("length", event->fields[7]) == 0 &&
                bind_param("authorPersonId", event->fields[8]) == 0 && bind_param("forumId", event->fields[9]) == 0 &&
                bind_param("countryId", event->fields[10]) == 0 && bind_param("tagIds", list) == 0 &&
                snb_conn_exec(g_conn, updates[6]) == 0
            ? 0
            : -1;
    }
    if (event->op == 7) {
        to_list(event->nfields > 10 ? event->fields[10] : "", list, sizeof(list), 0);
        return bind_param("commentId", event->fields[0]) == 0 && bind_param("creationDate", event->fields[1]) == 0 &&
                bind_param("locationIP", event->fields[2]) == 0 && bind_param("browserUsed", event->fields[3]) == 0 &&
                bind_param("content", event->fields[4]) == 0 && bind_param("length", event->fields[5]) == 0 &&
                bind_param("authorPersonId", event->fields[6]) == 0 && bind_param("countryId", event->fields[7]) == 0 &&
                bind_param("replyToPostId", event->fields[8]) == 0 &&
                bind_param("replyToCommentId", event->fields[9]) == 0 && bind_param("tagIds", list) == 0 &&
                snb_conn_exec(g_conn, updates[7]) == 0
            ? 0
            : -1;
    }
    if (event->op == 8) {
        return bind_param("person1Id", event->fields[0]) == 0 && bind_param("person2Id", event->fields[1]) == 0 &&
                bind_param("creationDate", event->fields[2]) == 0 && snb_conn_exec(g_conn, updates[8]) == 0
            ? 0
            : -1;
    }
    fprintf(stderr, "unknown update %d\n", event->op);
    return -1;
}

static int run_updates(const char *data_root, const char *query_dir)
{
    event_t *events = (event_t *)calloc(MAX_EVENT, sizeof(event_t));
    uint32_t count = 0;
    int seq = 0;
    uint32_t i;
    char *updates[9];
    char path[512];
    int op;
    if (events == NULL) {
        return -1;
    }
    memset(updates, 0, sizeof(updates));
    for (op = 1; op <= 8; op++) {
        char name[32];
        snprintf(name, sizeof(name), "interactive-update-%d", op);
        updates[op] = load_query_text(query_dir, name);
        if (updates[op] == NULL) {
            free(events);
            return -1;
        }
    }
    snprintf(path, sizeof(path), "%s/update_streams/updateStream_0_0_person.csv", data_root);
    if (read_events(path, events, &count, &seq) != 0) {
        return -1;
    }
    snprintf(path, sizeof(path), "%s/update_streams/updateStream_0_0_forum.csv", data_root);
    if (read_events(path, events, &count, &seq) != 0) {
        return -1;
    }
    qsort(events, count, sizeof(event_t), cmp_event);
    for (i = 0; i < count; i++) {
        g_executed++;
        if (apply_event(&events[i], updates) != 0) {
            char detail[512];
            snprintf(detail, sizeof(detail), "INS%d failed: %s", events[i].op, snb_conn_error(g_conn));
            set_diff(detail);
            return -1;
        }
        if ((i + 1) % 200 == 0) {
            (void)snb_conn_exec(g_conn, "COMMIT");
        }
    }
    (void)snb_conn_exec(g_conn, "COMMIT");
    printf("updates %u\n", count);
    for (op = 1; op <= 8; op++) {
        free(updates[op]);
    }
    for (i = 0; i < count; i++) {
        int f;
        for (f = 0; f < events[i].nfields; f++) {
            free(events[i].fields[f]);
        }
    }
    free(events);
    return 0;
}

int main(int argc, char **argv)
{
    const char *phase = "initial";
    const char *data = "/tmp/ldbc-snb-interactive-v1/cypher/test-data";
    const char *golden_root = NULL;
    const char *query_dir = "/tmp/ldbc-snb-interactive-v1/cypher/queries";
    const char *graph = "g_m12";
    char golden_dir[512];
    char sql[128];
    int i;

    for (i = 1; i < argc; i++) {
        if (strcmp(argv[i], "--phase") == 0 && i + 1 < argc) {
            phase = argv[++i];
        } else if (strcmp(argv[i], "--data") == 0 && i + 1 < argc) {
            data = argv[++i];
        } else if (strcmp(argv[i], "--golden") == 0 && i + 1 < argc) {
            golden_root = argv[++i];
        } else if (strcmp(argv[i], "--queries") == 0 && i + 1 < argc) {
            query_dir = argv[++i];
        } else if (strcmp(argv[i], "--graph") == 0 && i + 1 < argc) {
            graph = argv[++i];
        }
    }
    if (golden_root == NULL) {
        golden_root = "pkg/test/ldbc_snb/golden";
    }
    if (snb_conn_open(&g_conn) != 0) {
        return 1;
    }
    snprintf(sql, sizeof(sql), "USE GRAPH %s", graph);
    if (snb_conn_exec(g_conn, sql) != 0) {
        fprintf(stderr, "USE GRAPH failed: %s\n", snb_conn_error(g_conn));
        snb_conn_close(g_conn);
        return 1;
    }
    if (strcmp(phase, "updates") == 0) {
        if (run_updates(data, query_dir) != 0) {
            printf("executed %u comparable %u matched %u\n", g_executed, g_comparable, g_matched);
            if (g_have_diff) {
                printf("first diff: %s\n", g_diff);
            }
            snb_conn_close(g_conn);
            return 1;
        }
    } else {
        snprintf(golden_dir, sizeof(golden_dir), "%s/%s", golden_root,
            strcmp(phase, "updated") == 0 || strcmp(phase, "restart") == 0 ? "updated" : "initial");
        if (run_reads(golden_dir, query_dir) != 0) {
            printf("executed %u comparable %u matched %u\n", g_executed, g_comparable, g_matched);
            if (g_have_diff) {
                printf("first diff: %s\n", g_diff);
            }
            snb_conn_close(g_conn);
            return 1;
        }
    }
    printf("executed %u comparable %u matched %u\n", g_executed, g_comparable, g_matched);
    if (g_have_diff) {
        printf("first diff: %s\n", g_diff);
    }
    snb_conn_close(g_conn);
    return g_have_diff ? 1 : 0;
}
