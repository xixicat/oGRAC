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
 * snb_golden.c
 *
 * Prints the Interactive read results of the in-memory reference graph.
 * Column order matches the official PostgreSQL queries. List order and the
 * IC14 weight tie-break are the rulings in pkg/test/ldbc_snb/golden/rulings.txt.
 *
 * IDENTIFICATION
 * test/ldbc_snb/ref/snb_golden.c
 *
 * -------------------------------------------------------------------------
 */
#include "knl_graph_snb_priv.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <sys/stat.h>

static const snb_graph_t *g_sort = NULL;

static bool32 snb_i64(const char *text, int64 *out)
{
    char *end = NULL;
    long long value = strtoll(text, &end, 10);
    if (end == text || *end != '\0') {
        return OG_FALSE;
    }
    *out = (int64)value;
    return OG_TRUE;
}

static bool32 snb_find_person(const snb_graph_t *graph, const char *text, uint32 *idx)
{
    int64 id;
    if (snb_i64(text, &id) == OG_FALSE) {
        return OG_FALSE;
    }
    return snb_i64map_get(&graph->person_by_id, id, idx);
}

static void snb_date(int64 ms, char *out, size_t cap)
{
    time_t sec = (time_t)(ms / 1000);
    struct tm broken;
    gmtime_r(&sec, &broken);
    strftime(out, cap, "%Y-%m-%d", &broken);
}

static int snb_minutes(int64 like_ms, int64 message_ms)
{
    int64 diff = like_ms - message_ms;
    int64 seconds;
    if (diff >= 0) {
        seconds = diff / 1000;
    } else {
        seconds = -(((-diff) + 999) / 1000);
    }
    return (int)(seconds / 60);
}

static bool32 snb_birthday_hit(int64 birthday, int month)
{
    time_t sec = (time_t)(birthday / 1000);
    struct tm broken;
    int next = month % 12 + 1;
    gmtime_r(&sec, &broken);
    if (broken.tm_mon + 1 == month && broken.tm_mday >= 21) {
        return OG_TRUE;
    }
    if (broken.tm_mon + 1 == next && broken.tm_mday < 22) {
        return OG_TRUE;
    }
    return OG_FALSE;
}

static void emit_str(FILE *fp, const char *text)
{
    const unsigned char *cursor;
    fputc('"', fp);
    for (cursor = (const unsigned char *)text; *cursor != 0; cursor++) {
        if (*cursor == '"' || *cursor == '\\') {
            fprintf(fp, "\\%c", *cursor);
        } else if (*cursor == '\n') {
            fputs("\\n", fp);
        } else if (*cursor == '\r') {
            fputs("\\r", fp);
        } else if (*cursor == '\t') {
            fputs("\\t", fp);
        } else if (*cursor < 0x20) {
            fprintf(fp, "\\u%04x", *cursor);
        } else {
            fputc(*cursor, fp);
        }
    }
    fputc('"', fp);
}

static void emit_text(FILE *fp, const char *text)
{
    if (text == NULL) {
        fputs("null", fp);
        return;
    }
    emit_str(fp, text);
}

static const char *snb_image_or_content(const snb_message_t *message)
{
    if (message->image != NULL) {
        return message->image;
    }
    return message->content;
}

static status_t snb_reach(const snb_graph_t *graph, uint32 start, int32 limit, int32 *dist)
{
    uint32 *queue = (uint32 *)malloc((size_t)graph->person_n * sizeof(uint32));
    uint32 head = 0;
    uint32 tail = 0;
    uint32 i;
    if (queue == NULL) {
        return OG_ERROR;
    }
    for (i = 0; i < graph->person_n; i++) {
        dist[i] = -1;
    }
    dist[start] = 0;
    queue[tail++] = start;
    while (head < tail) {
        uint32 cur = queue[head++];
        uint32 edge;
        if (dist[cur] >= limit) {
            continue;
        }
        for (edge = 0; edge < graph->people[cur].knows_n; edge++) {
            uint32 next = graph->people[cur].knows[edge];
            if (dist[next] < 0) {
                dist[next] = dist[cur] + 1;
                queue[tail++] = next;
            }
        }
    }
    free(queue);
    return OG_SUCCESS;
}

static int cmp_str_ptr(const void *left, const void *right)
{
    const char *const *a = (const char *const *)left;
    const char *const *b = (const char *const *)right;
    return strcmp(*a, *b);
}

static void emit_sorted_strings(FILE *fp, char **items, uint32 count)
{
    char **copy = count == 0 ? NULL : (char **)malloc((size_t)count * sizeof(char *));
    uint32 i;
    fputc('[', fp);
    if (count > 0 && copy != NULL) {
        for (i = 0; i < count; i++) {
            copy[i] = items[i];
        }
        qsort(copy, count, sizeof(char *), cmp_str_ptr);
        for (i = 0; i < count; i++) {
            if (i > 0) {
                fputc(',', fp);
            }
            emit_str(fp, copy[i]);
        }
    }
    fputc(']', fp);
    free(copy);
}

typedef struct st_triple {
    const char *name;
    int32 year;
    const char *place;
} triple_t;

static int cmp_triple(const void *left, const void *right)
{
    const triple_t *a = (const triple_t *)left;
    const triple_t *b = (const triple_t *)right;
    int name = strcmp(a->name, b->name);
    int place;
    if (name != 0) {
        return name;
    }
    if (a->year != b->year) {
        return a->year < b->year ? -1 : 1;
    }
    place = strcmp(a->place, b->place);
    return place;
}

static void emit_triples(FILE *fp, const snb_graph_t *graph, const uint32 *orgs, const int32 *years, uint32 count)
{
    triple_t *rows = count == 0 ? NULL : (triple_t *)malloc((size_t)count * sizeof(triple_t));
    uint32 i;
    fputc('[', fp);
    if (count > 0 && rows != NULL) {
        for (i = 0; i < count; i++) {
            rows[i].name = graph->orgs[orgs[i]].name;
            rows[i].year = years[i];
            rows[i].place = graph->places[graph->orgs[orgs[i]].place].name;
        }
        qsort(rows, count, sizeof(triple_t), cmp_triple);
        for (i = 0; i < count; i++) {
            if (i > 0) {
                fputc(',', fp);
            }
            fprintf(fp, "[");
            emit_str(fp, rows[i].name);
            fprintf(fp, ",%d,", rows[i].year);
            emit_str(fp, rows[i].place);
            fputc(']', fp);
        }
    }
    fputc(']', fp);
    free(rows);
}

typedef struct st_param_row {
    char **values;
} param_row_t;

typedef struct st_param_file {
    char **keys;
    uint32 key_n;
    param_row_t *rows;
    uint32 row_n;
} param_file_t;

static char *snb_dup(const char *text)
{
    size_t len = strlen(text);
    char *copy = (char *)malloc(len + 1u);
    if (copy == NULL) {
        return NULL;
    }
    memcpy(copy, text, len + 1u);
    return copy;
}

static void snb_free_params(param_file_t *file)
{
    uint32 row;
    uint32 key;
    if (file->keys != NULL) {
        for (key = 0; key < file->key_n; key++) {
            free(file->keys[key]);
        }
    }
    free(file->keys);
    for (row = 0; row < file->row_n; row++) {
        for (key = 0; key < file->key_n; key++) {
            free(file->rows[row].values[key]);
        }
        free(file->rows[row].values);
    }
    free(file->rows);
}

static status_t snb_load_params(const char *root, int number, param_file_t *file)
{
    char path[1024];
    FILE *fp;
    char line[8192];
    memset(file, 0, sizeof(*file));
    snprintf(path, sizeof(path), "%s/substitution_parameters/interactive_%d_param.txt", root, number);
    fp = fopen(path, "r");
    if (fp == NULL) {
        return OG_ERROR;
    }
    if (fgets(line, sizeof(line), fp) == NULL) {
        fclose(fp);
        return OG_ERROR;
    }
    {
        char *cursor = line;
        uint32 cap = 0;
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
            line[--len] = '\0';
        }
        for (;;) {
            char *bar = strchr(cursor, '|');
            if (bar != NULL) {
                *bar = '\0';
            }
            if (file->key_n == cap) {
                cap = cap == 0 ? 4u : cap * 2u;
                file->keys = (char **)realloc(file->keys, cap * sizeof(char *));
                if (file->keys == NULL) {
                    fclose(fp);
                    return OG_ERROR;
                }
            }
            file->keys[file->key_n] = snb_dup(cursor);
            if (file->keys[file->key_n] == NULL) {
                fclose(fp);
                return OG_ERROR;
            }
            file->key_n++;
            if (bar == NULL) {
                break;
            }
            cursor = bar + 1;
        }
    }
    while (fgets(line, sizeof(line), fp) != NULL) {
        char *cursor = line;
        uint32 field = 0;
        size_t len = strlen(line);
        param_row_t *grown;
        while (len > 0 && (line[len - 1] == '\n' || line[len - 1] == '\r')) {
            line[--len] = '\0';
        }
        if (len == 0) {
            continue;
        }
        grown = (param_row_t *)realloc(file->rows, (file->row_n + 1u) * sizeof(param_row_t));
        if (grown == NULL) {
            fclose(fp);
            return OG_ERROR;
        }
        file->rows = grown;
        file->rows[file->row_n].values = (char **)calloc(file->key_n, sizeof(char *));
        if (file->rows[file->row_n].values == NULL) {
            fclose(fp);
            return OG_ERROR;
        }
        for (;;) {
            char *bar = strchr(cursor, '|');
            if (bar != NULL) {
                *bar = '\0';
            }
            if (field < file->key_n) {
                file->rows[file->row_n].values[field] = snb_dup(cursor);
            }
            field++;
            if (bar == NULL) {
                break;
            }
            cursor = bar + 1;
        }
        file->row_n++;
    }
    fclose(fp);
    return OG_SUCCESS;
}

static const char *snb_param(const param_file_t *file, const param_row_t *row, const char *key)
{
    uint32 i;
    for (i = 0; i < file->key_n; i++) {
        if (strcmp(file->keys[i], key) == 0) {
            return row->values[i];
        }
    }
    return NULL;
}

static FILE *snb_open_query(const char *dir, const char *name, const char *snapshot)
{
    char path[1024];
    FILE *fp;
    snprintf(path, sizeof(path), "%s/%s.json", dir, name);
    fp = fopen(path, "w");
    if (fp == NULL) {
        return NULL;
    }
    fprintf(fp, "{\"query\":");
    emit_str(fp, name);
    fprintf(fp, ",\"snapshot\":");
    emit_str(fp, snapshot);
    fputs(",\"cases\":[", fp);
    return fp;
}

static void snb_close_query(FILE *fp)
{
    fputs("]}\n", fp);
    fclose(fp);
}

static void snb_begin_case(FILE *fp, int *first_case, const param_file_t *file, const param_row_t *row)
{
    uint32 i;
    if (*first_case) {
        *first_case = 0;
    } else {
        fputc(',', fp);
    }
    fputs("{\"params\":{", fp);
    for (i = 0; i < file->key_n; i++) {
        if (i > 0) {
            fputc(',', fp);
        }
        emit_str(fp, file->keys[i]);
        fputc(':', fp);
        emit_str(fp, row->values[i]);
    }
    fputs("},\"rows\":[", fp);
}

static void snb_begin_case_one(FILE *fp, int *first_case, const char *key, const char *value)
{
    if (*first_case) {
        *first_case = 0;
    } else {
        fputc(',', fp);
    }
    fputs("{\"params\":{", fp);
    emit_str(fp, key);
    fputc(':', fp);
    emit_str(fp, value);
    fputs("},\"rows\":[", fp);
}

typedef struct st_ic1 {
    uint32 idx;
    int32 dist;
} ic1_t;

static int cmp_ic1_row(const void *left, const void *right)
{
    const ic1_t *a = (const ic1_t *)left;
    const ic1_t *b = (const ic1_t *)right;
    const snb_person_t *pa = &g_sort->people[a->idx];
    const snb_person_t *pb = &g_sort->people[b->idx];
    int name;
    if (a->dist != b->dist) {
        return a->dist < b->dist ? -1 : 1;
    }
    name = strcmp(pa->last, pb->last);
    if (name != 0) {
        return name;
    }
    if (pa->id < pb->id) {
        return -1;
    }
    return pa->id > pb->id ? 1 : 0;
}

static status_t snb_emit_ic1(const snb_graph_t *graph, const char *root, const char *dir, const char *snapshot)
{
    param_file_t file;
    FILE *fp;
    int first_case = 1;
    uint32 row;
    int32 *dist = (int32 *)malloc((size_t)graph->person_n * sizeof(int32));
    if (dist == NULL || snb_load_params(root, 1, &file) != OG_SUCCESS) {
        free(dist);
        return OG_ERROR;
    }
    fp = snb_open_query(dir, "interactive-complex-1", snapshot);
    if (fp == NULL) {
        snb_free_params(&file);
        free(dist);
        return OG_ERROR;
    }
    for (row = 0; row < file.row_n; row++) {
        uint32 start;
        ic1_t *found = NULL;
        uint32 count = 0;
        uint32 i;
        const char *person = snb_param(&file, &file.rows[row], "personId");
        const char *first = snb_param(&file, &file.rows[row], "firstName");
        snb_begin_case(fp, &first_case, &file, &file.rows[row]);
        if (snb_find_person(graph, person, &start) == OG_TRUE &&
            snb_reach(graph, start, 3, dist) == OG_SUCCESS) {
            for (i = 0; i < graph->person_n; i++) {
                if (dist[i] >= 1 && dist[i] <= 3 && strcmp(graph->people[i].first, first) == 0) {
                    count++;
                }
            }
            found = count == 0 ? NULL : (ic1_t *)malloc((size_t)count * sizeof(ic1_t));
            count = 0;
            if (found != NULL) {
                for (i = 0; i < graph->person_n; i++) {
                    if (dist[i] >= 1 && dist[i] <= 3 && strcmp(graph->people[i].first, first) == 0) {
                        found[count].idx = i;
                        found[count].dist = dist[i];
                        count++;
                    }
                }
                g_sort = graph;
                qsort(found, count, sizeof(ic1_t), cmp_ic1_row);
                if (count > 20u) {
                    count = 20u;
                }
                for (i = 0; i < count; i++) {
                    const snb_person_t *who = &graph->people[found[i].idx];
                    char birthday[16];
                    if (i > 0) {
                        fputc(',', fp);
                    }
                    snb_date(who->birthday, birthday, sizeof(birthday));
                    fprintf(fp, "[%lld,", (long long)who->id);
                    emit_str(fp, who->last);
                    fprintf(fp, ",%d,", found[i].dist);
                    emit_str(fp, birthday);
                    fprintf(fp, ",%lld,", (long long)who->creation);
                    emit_str(fp, who->gender);
                    fputc(',', fp);
                    emit_str(fp, who->browser);
                    fputc(',', fp);
                    emit_str(fp, who->ip);
                    fputc(',', fp);
                    emit_sorted_strings(fp, who->emails, who->email_n);
                    fputc(',', fp);
                    emit_sorted_strings(fp, who->langs, who->lang_n);
                    fputc(',', fp);
                    emit_str(fp, graph->places[who->city].name);
                    fputc(',', fp);
                    emit_triples(fp, graph, who->study_org, who->study_year, who->study_n);
                    fputc(',', fp);
                    emit_triples(fp, graph, who->work_org, who->work_year, who->work_n);
                    fputc(']', fp);
                }
            }
        }
        fputs("]}", fp);
        free(found);
    }
    snb_close_query(fp);
    snb_free_params(&file);
    free(dist);
    return OG_SUCCESS;
}

typedef struct st_timed_msg {
    uint32 message;
    uint32 person;
    int64 when;
    int64 id;
} timed_msg_t;

static int cmp_msg_recent(const void *left, const void *right)
{
    const timed_msg_t *a = (const timed_msg_t *)left;
    const timed_msg_t *b = (const timed_msg_t *)right;
    if (a->when != b->when) {
        return a->when > b->when ? -1 : 1;
    }
    if (a->id < b->id) {
        return -1;
    }
    return a->id > b->id ? 1 : 0;
}

static int cmp_is2(const void *left, const void *right)
{
    const timed_msg_t *a = (const timed_msg_t *)left;
    const timed_msg_t *b = (const timed_msg_t *)right;
    if (a->when != b->when) {
        return a->when > b->when ? -1 : 1;
    }
    if (a->id != b->id) {
        return a->id > b->id ? -1 : 1;
    }
    return 0;
}

static status_t snb_collect_friend_messages(const snb_graph_t *graph, const int32 *dist, int32 min_dist,
    int32 max_dist, int64 bound, int strict_less, timed_msg_t **rows, uint32 *count)
{
    uint32 i;
    uint32 n = 0;
    uint32 cap = 0;
    timed_msg_t *found = NULL;
    for (i = 0; i < graph->person_n; i++) {
        uint32 m;
        if (dist[i] < min_dist || dist[i] > max_dist) {
            continue;
        }
        for (m = 0; m < graph->people[i].message_n; m++) {
            snb_message_t *message = &graph->messages[graph->people[i].messages[m]];
            if (strict_less) {
                if (message->creation >= bound) {
                    continue;
                }
            } else if (message->creation > bound) {
                continue;
            }
            if (n == cap) {
                cap = cap == 0 ? 16u : cap * 2u;
                found = (timed_msg_t *)realloc(found, (size_t)cap * sizeof(timed_msg_t));
                if (found == NULL) {
                    return OG_ERROR;
                }
            }
            found[n].message = graph->people[i].messages[m];
            found[n].person = i;
            found[n].when = message->creation;
            found[n].id = message->id;
            n++;
        }
    }
    if (n > 1u) {
        qsort(found, n, sizeof(timed_msg_t), cmp_msg_recent);
    }
    if (n > 20u) {
        n = 20u;
    }
    *rows = found;
    *count = n;
    return OG_SUCCESS;
}

static void emit_message_rows(FILE *fp, const snb_graph_t *graph, const timed_msg_t *rows, uint32 count)
{
    uint32 i;
    for (i = 0; i < count; i++) {
        const snb_person_t *who = &graph->people[rows[i].person];
        const snb_message_t *message = &graph->messages[rows[i].message];
        if (i > 0) {
            fputc(',', fp);
        }
        fprintf(fp, "[%lld,", (long long)who->id);
        emit_str(fp, who->first);
        fputc(',', fp);
        emit_str(fp, who->last);
        fprintf(fp, ",%lld,", (long long)message->id);
        emit_text(fp, snb_image_or_content(message));
        fprintf(fp, ",%lld]", (long long)message->creation);
    }
}

static status_t snb_emit_ic2(const snb_graph_t *graph, const char *root, const char *dir, const char *snapshot)
{
    param_file_t file;
    FILE *fp;
    int first_case = 1;
    uint32 row;
    int32 *dist = (int32 *)malloc((size_t)graph->person_n * sizeof(int32));
    if (dist == NULL || snb_load_params(root, 2, &file) != OG_SUCCESS) {
        free(dist);
        return OG_ERROR;
    }
    fp = snb_open_query(dir, "interactive-complex-2", snapshot);
    if (fp == NULL) {
        free(dist);
        snb_free_params(&file);
        return OG_ERROR;
    }
    for (row = 0; row < file.row_n; row++) {
        uint32 start;
        timed_msg_t *found = NULL;
        uint32 count = 0;
        int64 bound = 0;
        snb_begin_case(fp, &first_case, &file, &file.rows[row]);
        if (snb_i64(snb_param(&file, &file.rows[row], "maxDate"), &bound) == OG_TRUE &&
            snb_find_person(graph, snb_param(&file, &file.rows[row], "personId"), &start) == OG_TRUE &&
            snb_reach(graph, start, 1, dist) == OG_SUCCESS &&
            snb_collect_friend_messages(graph, dist, 1, 1, bound, 0, &found, &count) == OG_SUCCESS) {
            emit_message_rows(fp, graph, found, count);
        }
        fputs("]}", fp);
        free(found);
    }
    snb_close_query(fp);
    snb_free_params(&file);
    free(dist);
    return OG_SUCCESS;
}

typedef struct st_ic3 {
    uint32 idx;
    uint32 x;
    uint32 y;
} ic3_t;

static int cmp_ic3(const void *left, const void *right)
{
    const ic3_t *a = (const ic3_t *)left;
    const ic3_t *b = (const ic3_t *)right;
    uint32 at = a->x + a->y;
    uint32 bt = b->x + b->y;
    if (at != bt) {
        return at > bt ? -1 : 1;
    }
    if (g_sort->people[a->idx].id < g_sort->people[b->idx].id) {
        return -1;
    }
    return 1;
}

static const char *snb_country_name(const snb_graph_t *graph, uint32 person)
{
    uint32 city = graph->people[person].city;
    uint32 parent;
    if (city == SNB_NONE) {
        return NULL;
    }
    parent = graph->places[city].parent;
    if (parent == SNB_NONE) {
        return NULL;
    }
    return graph->places[parent].name;
}

static status_t snb_emit_ic3(const snb_graph_t *graph, const char *root, const char *dir, const char *snapshot)
{
    param_file_t file;
    FILE *fp;
    int first_case = 1;
    uint32 row;
    int32 *dist = (int32 *)malloc((size_t)graph->person_n * sizeof(int32));
    if (dist == NULL || snb_load_params(root, 3, &file) != OG_SUCCESS) {
        free(dist);
        return OG_ERROR;
    }
    fp = snb_open_query(dir, "interactive-complex-3", snapshot);
    if (fp == NULL) {
        free(dist);
        snb_free_params(&file);
        return OG_ERROR;
    }
    for (row = 0; row < file.row_n; row++) {
        uint32 start;
        int64 start_ms = 0;
        int64 days = 0;
        const char *country_x = snb_param(&file, &file.rows[row], "countryXName");
        const char *country_y = snb_param(&file, &file.rows[row], "countryYName");
        ic3_t *found = NULL;
        uint32 count = 0;
        uint32 i;
        snb_begin_case(fp, &first_case, &file, &file.rows[row]);
        if (snb_find_person(graph, snb_param(&file, &file.rows[row], "personId"), &start) == OG_TRUE &&
            snb_i64(snb_param(&file, &file.rows[row], "startDate"), &start_ms) == OG_TRUE &&
            snb_i64(snb_param(&file, &file.rows[row], "durationDays"), &days) == OG_TRUE &&
            snb_reach(graph, start, 2, dist) == OG_SUCCESS) {
            int64 end_ms = start_ms + days * 86400000LL;
            for (i = 0; i < graph->person_n; i++) {
                const char *home;
                uint32 x = 0;
                uint32 y = 0;
                uint32 m;
                if (dist[i] < 1 || dist[i] > 2) {
                    continue;
                }
                home = snb_country_name(graph, i);
                if (home == NULL || strcmp(home, country_x) == 0 || strcmp(home, country_y) == 0) {
                    continue;
                }
                for (m = 0; m < graph->people[i].message_n; m++) {
                    snb_message_t *message = &graph->messages[graph->people[i].messages[m]];
                    const char *where;
                    if (message->creation < start_ms || message->creation >= end_ms || message->place == SNB_NONE) {
                        continue;
                    }
                    where = graph->places[message->place].name;
                    if (strcmp(where, country_x) == 0) {
                        x++;
                    } else if (strcmp(where, country_y) == 0) {
                        y++;
                    }
                }
                if (x > 0 && y > 0) {
                    ic3_t *grown = (ic3_t *)realloc(found, (count + 1u) * sizeof(ic3_t));
                    if (grown == NULL) {
                        free(found);
                        snb_close_query(fp);
                        snb_free_params(&file);
                        free(dist);
                        return OG_ERROR;
                    }
                    found = grown;
                    found[count].idx = i;
                    found[count].x = x;
                    found[count].y = y;
                    count++;
                }
            }
            g_sort = graph;
            if (count > 1u) {
                qsort(found, count, sizeof(ic3_t), cmp_ic3);
            }
            if (count > 20u) {
                count = 20u;
            }
            for (i = 0; i < count; i++) {
                const snb_person_t *who = &graph->people[found[i].idx];
                if (i > 0) {
                    fputc(',', fp);
                }
                fprintf(fp, "[%lld,", (long long)who->id);
                emit_str(fp, who->first);
                fputc(',', fp);
                emit_str(fp, who->last);
                fprintf(fp, ",%u,%u,%u]", found[i].x, found[i].y, found[i].x + found[i].y);
            }
        }
        fputs("]}", fp);
        free(found);
    }
    snb_close_query(fp);
    snb_free_params(&file);
    free(dist);
    return OG_SUCCESS;
}

typedef struct st_count_name {
    const char *name;
    uint32 count;
    int64 id;
} count_name_t;

static int cmp_count_name(const void *left, const void *right)
{
    const count_name_t *a = (const count_name_t *)left;
    const count_name_t *b = (const count_name_t *)right;
    int name;
    if (a->count != b->count) {
        return a->count > b->count ? -1 : 1;
    }
    name = strcmp(a->name, b->name);
    if (name != 0) {
        return name;
    }
    if (a->id < b->id) {
        return -1;
    }
    return a->id > b->id ? 1 : 0;
}

static status_t snb_emit_ic4(const snb_graph_t *graph, const char *root, const char *dir, const char *snapshot)
{
    param_file_t file;
    FILE *fp;
    int first_case = 1;
    uint32 row;
    int32 *dist = (int32 *)malloc((size_t)graph->person_n * sizeof(int32));
    uint8 *old_tag = (uint8 *)malloc(graph->tag_n == 0 ? 1u : graph->tag_n);
    uint32 *counts = (uint32 *)malloc((graph->tag_n == 0 ? 1u : graph->tag_n) * sizeof(uint32));
    if (dist == NULL || old_tag == NULL || counts == NULL || snb_load_params(root, 4, &file) != OG_SUCCESS) {
        free(dist);
        free(old_tag);
        free(counts);
        return OG_ERROR;
    }
    fp = snb_open_query(dir, "interactive-complex-4", snapshot);
    if (fp == NULL) {
        free(dist);
        free(old_tag);
        free(counts);
        snb_free_params(&file);
        return OG_ERROR;
    }
    for (row = 0; row < file.row_n; row++) {
        uint32 start;
        int64 start_ms = 0;
        int64 days = 0;
        count_name_t *found = NULL;
        uint32 count = 0;
        uint32 i;
        snb_begin_case(fp, &first_case, &file, &file.rows[row]);
        memset(old_tag, 0, graph->tag_n);
        memset(counts, 0, (size_t)graph->tag_n * sizeof(uint32));
        if (snb_find_person(graph, snb_param(&file, &file.rows[row], "personId"), &start) == OG_TRUE &&
            snb_i64(snb_param(&file, &file.rows[row], "startDate"), &start_ms) == OG_TRUE &&
            snb_i64(snb_param(&file, &file.rows[row], "durationDays"), &days) == OG_TRUE &&
            snb_reach(graph, start, 1, dist) == OG_SUCCESS) {
            int64 end_ms = start_ms + days * 86400000LL;
            for (i = 0; i < graph->person_n; i++) {
                uint32 m;
                if (dist[i] != 1) {
                    continue;
                }
                for (m = 0; m < graph->people[i].message_n; m++) {
                    snb_message_t *message = &graph->messages[graph->people[i].messages[m]];
                    uint32 t;
                    if (message->kind != SNB_POST || message->creation >= start_ms) {
                        continue;
                    }
                    for (t = 0; t < message->tag_n; t++) {
                        old_tag[message->tags[t]] = 1;
                    }
                }
            }
            for (i = 0; i < graph->person_n; i++) {
                uint32 m;
                if (dist[i] != 1) {
                    continue;
                }
                for (m = 0; m < graph->people[i].message_n; m++) {
                    snb_message_t *message = &graph->messages[graph->people[i].messages[m]];
                    uint32 t;
                    if (message->kind != SNB_POST || message->creation < start_ms || message->creation >= end_ms) {
                        continue;
                    }
                    for (t = 0; t < message->tag_n; t++) {
                        if (old_tag[message->tags[t]] == 0) {
                            counts[message->tags[t]]++;
                        }
                    }
                }
            }
            for (i = 0; i < graph->tag_n; i++) {
                if (counts[i] == 0) {
                    continue;
                }
                found = (count_name_t *)realloc(found, (count + 1u) * sizeof(count_name_t));
                found[count].name = graph->tags[i].name;
                found[count].count = counts[i];
                found[count].id = graph->tags[i].id;
                count++;
            }
            if (count > 1u) {
                qsort(found, count, sizeof(count_name_t), cmp_count_name);
            }
            if (count > 10u) {
                count = 10u;
            }
            for (i = 0; i < count; i++) {
                if (i > 0) {
                    fputc(',', fp);
                }
                fputc('[', fp);
                emit_str(fp, found[i].name);
                fprintf(fp, ",%u]", found[i].count);
            }
        }
        fputs("]}", fp);
        free(found);
    }
    snb_close_query(fp);
    snb_free_params(&file);
    free(dist);
    free(old_tag);
    free(counts);
    return OG_SUCCESS;
}

typedef struct st_ic5 {
    uint32 forum;
    uint32 count;
} ic5_t;

static int cmp_ic5(const void *left, const void *right)
{
    const ic5_t *a = (const ic5_t *)left;
    const ic5_t *b = (const ic5_t *)right;
    if (a->count != b->count) {
        return a->count > b->count ? -1 : 1;
    }
    if (g_sort->forums[a->forum].id < g_sort->forums[b->forum].id) {
        return -1;
    }
    return g_sort->forums[a->forum].id > g_sort->forums[b->forum].id ? 1 : 0;
}

static status_t snb_emit_ic5(const snb_graph_t *graph, const char *root, const char *dir, const char *snapshot)
{
    param_file_t file;
    FILE *fp;
    int first_case = 1;
    uint32 row;
    int32 *dist = (int32 *)malloc((size_t)graph->person_n * sizeof(int32));
    if (dist == NULL || snb_load_params(root, 5, &file) != OG_SUCCESS) {
        free(dist);
        return OG_ERROR;
    }
    fp = snb_open_query(dir, "interactive-complex-5", snapshot);
    if (fp == NULL) {
        free(dist);
        snb_free_params(&file);
        return OG_ERROR;
    }
    for (row = 0; row < file.row_n; row++) {
        uint32 start;
        int64 min_date = 0;
        ic5_t *found = NULL;
        uint32 count = 0;
        uint32 forum;
        snb_begin_case(fp, &first_case, &file, &file.rows[row]);
        if (snb_find_person(graph, snb_param(&file, &file.rows[row], "personId"), &start) == OG_TRUE &&
            snb_i64(snb_param(&file, &file.rows[row], "minDate"), &min_date) == OG_TRUE &&
            snb_reach(graph, start, 2, dist) == OG_SUCCESS) {
            for (forum = 0; forum < graph->forum_n; forum++) {
                uint32 member;
                uint32 posts = 0;
                bool32 hit = OG_FALSE;
                uint8 *member_hit = (uint8 *)calloc(graph->person_n == 0 ? 1u : graph->person_n, 1u);
                if (member_hit == NULL) {
                    free(found);
                    snb_close_query(fp);
                    snb_free_params(&file);
                    free(dist);
                    return OG_ERROR;
                }
                for (member = 0; member < graph->forums[forum].member_n; member++) {
                    uint32 person = graph->forums[forum].members[member];
                    if (dist[person] >= 1 && dist[person] <= 2 &&
                        graph->forums[forum].member_date[member] >= min_date) {
                        member_hit[person] = 1;
                        hit = OG_TRUE;
                    }
                }
                if (hit == OG_TRUE) {
                    for (member = 0; member < graph->person_n; member++) {
                        uint32 m;
                        if (member_hit[member] == 0) {
                            continue;
                        }
                        for (m = 0; m < graph->people[member].message_n; m++) {
                            if (graph->messages[graph->people[member].messages[m]].forum == forum) {
                                posts++;
                            }
                        }
                    }
                    found = (ic5_t *)realloc(found, (count + 1u) * sizeof(ic5_t));
                    found[count].forum = forum;
                    found[count].count = posts;
                    count++;
                }
                free(member_hit);
            }
            g_sort = graph;
            if (count > 1u) {
                qsort(found, count, sizeof(ic5_t), cmp_ic5);
            }
            if (count > 20u) {
                count = 20u;
            }
            for (forum = 0; forum < count; forum++) {
                if (forum > 0) {
                    fputc(',', fp);
                }
                fputc('[', fp);
                emit_str(fp, graph->forums[found[forum].forum].title);
                fprintf(fp, ",%u]", found[forum].count);
            }
        }
        fputs("]}", fp);
        free(found);
    }
    snb_close_query(fp);
    snb_free_params(&file);
    free(dist);
    return OG_SUCCESS;
}

static bool32 snb_message_has_tag_name(const snb_graph_t *graph, const snb_message_t *message, const char *name)
{
    uint32 i;
    for (i = 0; i < message->tag_n; i++) {
        if (strcmp(graph->tags[message->tags[i]].name, name) == 0) {
            return OG_TRUE;
        }
    }
    return OG_FALSE;
}

static status_t snb_emit_ic6(const snb_graph_t *graph, const char *root, const char *dir, const char *snapshot)
{
    param_file_t file;
    FILE *fp;
    int first_case = 1;
    uint32 row;
    int32 *dist = (int32 *)malloc((size_t)graph->person_n * sizeof(int32));
    uint32 *counts = (uint32 *)calloc(graph->tag_n == 0 ? 1u : graph->tag_n, sizeof(uint32));
    if (dist == NULL || counts == NULL || snb_load_params(root, 6, &file) != OG_SUCCESS) {
        free(dist);
        free(counts);
        return OG_ERROR;
    }
    fp = snb_open_query(dir, "interactive-complex-6", snapshot);
    if (fp == NULL) {
        free(dist);
        free(counts);
        snb_free_params(&file);
        return OG_ERROR;
    }
    for (row = 0; row < file.row_n; row++) {
        uint32 start;
        const char *tag_name = snb_param(&file, &file.rows[row], "tagName");
        count_name_t *found = NULL;
        uint32 count = 0;
        uint32 i;
        snb_begin_case(fp, &first_case, &file, &file.rows[row]);
        memset(counts, 0, (size_t)graph->tag_n * sizeof(uint32));
        if (snb_find_person(graph, snb_param(&file, &file.rows[row], "personId"), &start) == OG_TRUE &&
            snb_reach(graph, start, 2, dist) == OG_SUCCESS) {
            for (i = 0; i < graph->person_n; i++) {
                uint32 m;
                if (dist[i] < 1 || dist[i] > 2) {
                    continue;
                }
                for (m = 0; m < graph->people[i].message_n; m++) {
                    snb_message_t *message = &graph->messages[graph->people[i].messages[m]];
                    uint32 t;
                    if (message->kind != SNB_POST || snb_message_has_tag_name(graph, message, tag_name) == OG_FALSE) {
                        continue;
                    }
                    for (t = 0; t < message->tag_n; t++) {
                        if (strcmp(graph->tags[message->tags[t]].name, tag_name) != 0) {
                            counts[message->tags[t]]++;
                        }
                    }
                }
            }
            for (i = 0; i < graph->tag_n; i++) {
                if (counts[i] == 0) {
                    continue;
                }
                found = (count_name_t *)realloc(found, (count + 1u) * sizeof(count_name_t));
                found[count].name = graph->tags[i].name;
                found[count].count = counts[i];
                found[count].id = graph->tags[i].id;
                count++;
            }
            if (count > 1u) {
                qsort(found, count, sizeof(count_name_t), cmp_count_name);
            }
            if (count > 10u) {
                count = 10u;
            }
            for (i = 0; i < count; i++) {
                if (i > 0) {
                    fputc(',', fp);
                }
                fputc('[', fp);
                emit_str(fp, found[i].name);
                fprintf(fp, ",%u]", found[i].count);
            }
        }
        fputs("]}", fp);
        free(found);
    }
    snb_close_query(fp);
    snb_free_params(&file);
    free(dist);
    free(counts);
    return OG_SUCCESS;
}

typedef struct st_ic7 {
    uint32 person;
    uint32 message;
    int64 when;
} ic7_t;

static int cmp_ic7_person(const void *left, const void *right)
{
    const ic7_t *a = (const ic7_t *)left;
    const ic7_t *b = (const ic7_t *)right;
    if (a->when != b->when) {
        return a->when > b->when ? -1 : 1;
    }
    if (g_sort->people[a->person].id < g_sort->people[b->person].id) {
        return -1;
    }
    return g_sort->people[a->person].id > g_sort->people[b->person].id ? 1 : 0;
}

static int cmp_ic7_row(const void *left, const void *right)
{
    const ic7_t *a = (const ic7_t *)left;
    const ic7_t *b = (const ic7_t *)right;
    if (a->when != b->when) {
        return a->when > b->when ? -1 : 1;
    }
    if (g_sort->people[a->person].id < g_sort->people[b->person].id) {
        return -1;
    }
    if (g_sort->people[a->person].id > g_sort->people[b->person].id) {
        return 1;
    }
    if (g_sort->messages[a->message].id < g_sort->messages[b->message].id) {
        return -1;
    }
    return g_sort->messages[a->message].id > g_sort->messages[b->message].id ? 1 : 0;
}

static status_t snb_emit_ic7(const snb_graph_t *graph, const char *root, const char *dir, const char *snapshot)
{
    param_file_t file;
    FILE *fp;
    int first_case = 1;
    uint32 row;
    if (snb_load_params(root, 7, &file) != OG_SUCCESS) {
        return OG_ERROR;
    }
    fp = snb_open_query(dir, "interactive-complex-7", snapshot);
    if (fp == NULL) {
        snb_free_params(&file);
        return OG_ERROR;
    }
    for (row = 0; row < file.row_n; row++) {
        uint32 start;
        int64 *latest = (int64 *)malloc((size_t)graph->person_n * sizeof(int64));
        uint8 *seen = (uint8 *)calloc(graph->person_n == 0 ? 1u : graph->person_n, 1u);
        ic7_t *people = NULL;
        ic7_t *rows = NULL;
        uint32 people_n = 0;
        uint32 row_n = 0;
        uint32 i;
        snb_begin_case(fp, &first_case, &file, &file.rows[row]);
        if (latest != NULL && seen != NULL &&
            snb_find_person(graph, snb_param(&file, &file.rows[row], "personId"), &start) == OG_TRUE) {
            for (i = 0; i < graph->like_n; i++) {
                snb_message_t *message = &graph->messages[graph->likes[i].message];
                if (message->creator != start) {
                    continue;
                }
                if (seen[graph->likes[i].person] == 0 || graph->likes[i].when > latest[graph->likes[i].person]) {
                    latest[graph->likes[i].person] = graph->likes[i].when;
                    seen[graph->likes[i].person] = 1;
                }
            }
            for (i = 0; i < graph->person_n; i++) {
                if (seen[i] == 0) {
                    continue;
                }
                people = (ic7_t *)realloc(people, (people_n + 1u) * sizeof(ic7_t));
                people[people_n].person = i;
                people[people_n].when = latest[i];
                people[people_n].message = 0;
                people_n++;
            }
            g_sort = graph;
            if (people_n > 1u) {
                qsort(people, people_n, sizeof(ic7_t), cmp_ic7_person);
            }
            if (people_n > 20u) {
                people_n = 20u;
            }
            for (i = 0; i < graph->like_n; i++) {
                uint32 liker = graph->likes[i].person;
                uint32 p;
                snb_message_t *message = &graph->messages[graph->likes[i].message];
                if (message->creator != start) {
                    continue;
                }
                for (p = 0; p < people_n; p++) {
                    if (people[p].person == liker && people[p].when == graph->likes[i].when) {
                        rows = (ic7_t *)realloc(rows, (row_n + 1u) * sizeof(ic7_t));
                        rows[row_n].person = liker;
                        rows[row_n].message = graph->likes[i].message;
                        rows[row_n].when = graph->likes[i].when;
                        row_n++;
                    }
                }
            }
            if (row_n > 1u) {
                qsort(rows, row_n, sizeof(ic7_t), cmp_ic7_row);
            }
            for (i = 0; i < row_n; i++) {
                const snb_person_t *who = &graph->people[rows[i].person];
                const snb_message_t *message = &graph->messages[rows[i].message];
                int knows = 0;
                uint32 k;
                for (k = 0; k < graph->people[start].knows_n; k++) {
                    if (graph->people[start].knows[k] == rows[i].person) {
                        knows = 1;
                    }
                }
                if (i > 0) {
                    fputc(',', fp);
                }
                fprintf(fp, "[%lld,", (long long)who->id);
                emit_str(fp, who->first);
                fputc(',', fp);
                emit_str(fp, who->last);
                fprintf(fp, ",%lld,%lld,", (long long)rows[i].when, (long long)message->id);
                emit_text(fp, snb_image_or_content(message));
                fprintf(fp, ",%d,%d]", snb_minutes(rows[i].when, message->creation), knows == 1 ? 0 : 1);
            }
        }
        fputs("]}", fp);
        free(latest);
        free(seen);
        free(people);
        free(rows);
    }
    snb_close_query(fp);
    snb_free_params(&file);
    return OG_SUCCESS;
}

static int cmp_ic8(const void *left, const void *right)
{
    const timed_msg_t *a = (const timed_msg_t *)left;
    const timed_msg_t *b = (const timed_msg_t *)right;
    if (a->when != b->when) {
        return a->when > b->when ? -1 : 1;
    }
    if (a->id < b->id) {
        return -1;
    }
    return a->id > b->id ? 1 : 0;
}

static status_t snb_emit_ic8(const snb_graph_t *graph, const char *root, const char *dir, const char *snapshot)
{
    param_file_t file;
    FILE *fp;
    int first_case = 1;
    uint32 row;
    if (snb_load_params(root, 8, &file) != OG_SUCCESS) {
        return OG_ERROR;
    }
    fp = snb_open_query(dir, "interactive-complex-8", snapshot);
    if (fp == NULL) {
        snb_free_params(&file);
        return OG_ERROR;
    }
    for (row = 0; row < file.row_n; row++) {
        uint32 start;
        timed_msg_t *found = NULL;
        uint32 count = 0;
        uint32 m;
        snb_begin_case(fp, &first_case, &file, &file.rows[row]);
        if (snb_find_person(graph, snb_param(&file, &file.rows[row], "personId"), &start) == OG_TRUE) {
            for (m = 0; m < graph->people[start].message_n; m++) {
                snb_message_t *parent = &graph->messages[graph->people[start].messages[m]];
                uint32 r;
                for (r = 0; r < parent->reply_n; r++) {
                    snb_message_t *reply = &graph->messages[parent->replies[r]];
                    found = (timed_msg_t *)realloc(found, (count + 1u) * sizeof(timed_msg_t));
                    found[count].message = parent->replies[r];
                    found[count].person = reply->creator;
                    found[count].when = reply->creation;
                    found[count].id = reply->id;
                    count++;
                }
            }
            if (count > 1u) {
                qsort(found, count, sizeof(timed_msg_t), cmp_ic8);
            }
            if (count > 20u) {
                count = 20u;
            }
            for (m = 0; m < count; m++) {
                const snb_person_t *who = &graph->people[found[m].person];
                const snb_message_t *message = &graph->messages[found[m].message];
                if (m > 0) {
                    fputc(',', fp);
                }
                fprintf(fp, "[%lld,", (long long)who->id);
                emit_str(fp, who->first);
                fputc(',', fp);
                emit_str(fp, who->last);
                fprintf(fp, ",%lld,%lld,", (long long)message->creation, (long long)message->id);
                emit_text(fp, message->content);
                fputc(']', fp);
            }
        }
        fputs("]}", fp);
        free(found);
    }
    snb_close_query(fp);
    snb_free_params(&file);
    return OG_SUCCESS;
}

static status_t snb_emit_ic9(const snb_graph_t *graph, const char *root, const char *dir, const char *snapshot)
{
    param_file_t file;
    FILE *fp;
    int first_case = 1;
    uint32 row;
    int32 *dist = (int32 *)malloc((size_t)graph->person_n * sizeof(int32));
    if (dist == NULL || snb_load_params(root, 9, &file) != OG_SUCCESS) {
        free(dist);
        return OG_ERROR;
    }
    fp = snb_open_query(dir, "interactive-complex-9", snapshot);
    if (fp == NULL) {
        free(dist);
        snb_free_params(&file);
        return OG_ERROR;
    }
    for (row = 0; row < file.row_n; row++) {
        uint32 start;
        timed_msg_t *found = NULL;
        uint32 count = 0;
        int64 bound = 0;
        snb_begin_case(fp, &first_case, &file, &file.rows[row]);
        if (snb_i64(snb_param(&file, &file.rows[row], "maxDate"), &bound) == OG_TRUE &&
            snb_find_person(graph, snb_param(&file, &file.rows[row], "personId"), &start) == OG_TRUE &&
            snb_reach(graph, start, 2, dist) == OG_SUCCESS &&
            snb_collect_friend_messages(graph, dist, 1, 2, bound, 1, &found, &count) == OG_SUCCESS) {
            emit_message_rows(fp, graph, found, count);
        }
        fputs("]}", fp);
        free(found);
    }
    snb_close_query(fp);
    snb_free_params(&file);
    free(dist);
    return OG_SUCCESS;
}

typedef struct st_ic10 {
    uint32 idx;
    int score;
} ic10_t;

static int cmp_ic10(const void *left, const void *right)
{
    const ic10_t *a = (const ic10_t *)left;
    const ic10_t *b = (const ic10_t *)right;
    if (a->score != b->score) {
        return a->score > b->score ? -1 : 1;
    }
    if (g_sort->people[a->idx].id < g_sort->people[b->idx].id) {
        return -1;
    }
    return 1;
}

static int snb_ic10_score(const snb_graph_t *graph, uint32 start, uint32 friend)
{
    uint32 common = 0;
    uint32 other = 0;
    uint32 m;
    uint8 *interest = (uint8 *)calloc(graph->tag_n == 0 ? 1u : graph->tag_n, 1u);
    uint32 i;
    if (interest == NULL) {
        return 0;
    }
    for (i = 0; i < graph->people[start].interest_n; i++) {
        interest[graph->people[start].interests[i]] = 1;
    }
    for (m = 0; m < graph->people[friend].message_n; m++) {
        snb_message_t *message = &graph->messages[graph->people[friend].messages[m]];
        uint32 t;
        bool32 hit = OG_FALSE;
        if (message->kind != SNB_POST) {
            continue;
        }
        for (t = 0; t < message->tag_n; t++) {
            if (interest[message->tags[t]] != 0) {
                hit = OG_TRUE;
            }
        }
        if (hit == OG_TRUE) {
            common++;
        } else {
            other++;
        }
    }
    free(interest);
    return (int)common - (int)other;
}

static status_t snb_emit_ic10(const snb_graph_t *graph, const char *root, const char *dir, const char *snapshot)
{
    param_file_t file;
    FILE *fp;
    int first_case = 1;
    uint32 row;
    int32 *dist = (int32 *)malloc((size_t)graph->person_n * sizeof(int32));
    if (dist == NULL || snb_load_params(root, 10, &file) != OG_SUCCESS) {
        free(dist);
        return OG_ERROR;
    }
    fp = snb_open_query(dir, "interactive-complex-10", snapshot);
    if (fp == NULL) {
        free(dist);
        snb_free_params(&file);
        return OG_ERROR;
    }
    for (row = 0; row < file.row_n; row++) {
        uint32 start;
        int64 month = 0;
        ic10_t *found = NULL;
        uint32 count = 0;
        uint32 i;
        snb_begin_case(fp, &first_case, &file, &file.rows[row]);
        if (snb_find_person(graph, snb_param(&file, &file.rows[row], "personId"), &start) == OG_TRUE &&
            snb_i64(snb_param(&file, &file.rows[row], "month"), &month) == OG_TRUE &&
            snb_reach(graph, start, 2, dist) == OG_SUCCESS) {
            for (i = 0; i < graph->person_n; i++) {
                if (dist[i] != 2 || snb_birthday_hit(graph->people[i].birthday, (int)month) == OG_FALSE) {
                    continue;
                }
                found = (ic10_t *)realloc(found, (count + 1u) * sizeof(ic10_t));
                found[count].idx = i;
                found[count].score = snb_ic10_score(graph, start, i);
                count++;
            }
            g_sort = graph;
            if (count > 1u) {
                qsort(found, count, sizeof(ic10_t), cmp_ic10);
            }
            if (count > 10u) {
                count = 10u;
            }
            for (i = 0; i < count; i++) {
                const snb_person_t *who = &graph->people[found[i].idx];
                if (i > 0) {
                    fputc(',', fp);
                }
                fprintf(fp, "[%lld,", (long long)who->id);
                emit_str(fp, who->first);
                fputc(',', fp);
                emit_str(fp, who->last);
                fprintf(fp, ",%d,", found[i].score);
                emit_str(fp, who->gender);
                fputc(',', fp);
                emit_str(fp, graph->places[who->city].name);
                fputc(']', fp);
            }
        }
        fputs("]}", fp);
        free(found);
    }
    snb_close_query(fp);
    snb_free_params(&file);
    free(dist);
    return OG_SUCCESS;
}

typedef struct st_ic11 {
    uint32 person;
    uint32 org;
    int32 year;
} ic11_t;

static int cmp_ic11(const void *left, const void *right)
{
    const ic11_t *a = (const ic11_t *)left;
    const ic11_t *b = (const ic11_t *)right;
    int name;
    if (a->year != b->year) {
        return a->year < b->year ? -1 : 1;
    }
    if (g_sort->people[a->person].id != g_sort->people[b->person].id) {
        return g_sort->people[a->person].id < g_sort->people[b->person].id ? -1 : 1;
    }
    name = strcmp(g_sort->orgs[a->org].name, g_sort->orgs[b->org].name);
    return -name;
}

static status_t snb_emit_ic11(const snb_graph_t *graph, const char *root, const char *dir, const char *snapshot)
{
    param_file_t file;
    FILE *fp;
    int first_case = 1;
    uint32 row;
    int32 *dist = (int32 *)malloc((size_t)graph->person_n * sizeof(int32));
    if (dist == NULL || snb_load_params(root, 11, &file) != OG_SUCCESS) {
        free(dist);
        return OG_ERROR;
    }
    fp = snb_open_query(dir, "interactive-complex-11", snapshot);
    if (fp == NULL) {
        free(dist);
        snb_free_params(&file);
        return OG_ERROR;
    }
    for (row = 0; row < file.row_n; row++) {
        uint32 start;
        int64 year = 0;
        const char *country = snb_param(&file, &file.rows[row], "countryName");
        ic11_t *found = NULL;
        uint32 count = 0;
        uint32 i;
        snb_begin_case(fp, &first_case, &file, &file.rows[row]);
        if (snb_find_person(graph, snb_param(&file, &file.rows[row], "personId"), &start) == OG_TRUE &&
            snb_i64(snb_param(&file, &file.rows[row], "workFromYear"), &year) == OG_TRUE &&
            snb_reach(graph, start, 2, dist) == OG_SUCCESS) {
            for (i = 0; i < graph->person_n; i++) {
                uint32 w;
                if (dist[i] < 1 || dist[i] > 2) {
                    continue;
                }
                for (w = 0; w < graph->people[i].work_n; w++) {
                    snb_org_t *org = &graph->orgs[graph->people[i].work_org[w]];
                    if (graph->people[i].work_year[w] < year &&
                        strcmp(graph->places[org->place].name, country) == 0) {
                        found = (ic11_t *)realloc(found, (count + 1u) * sizeof(ic11_t));
                        found[count].person = i;
                        found[count].org = graph->people[i].work_org[w];
                        found[count].year = graph->people[i].work_year[w];
                        count++;
                    }
                }
            }
            g_sort = graph;
            if (count > 1u) {
                qsort(found, count, sizeof(ic11_t), cmp_ic11);
            }
            if (count > 10u) {
                count = 10u;
            }
            for (i = 0; i < count; i++) {
                const snb_person_t *who = &graph->people[found[i].person];
                if (i > 0) {
                    fputc(',', fp);
                }
                fprintf(fp, "[%lld,", (long long)who->id);
                emit_str(fp, who->first);
                fputc(',', fp);
                emit_str(fp, who->last);
                fputc(',', fp);
                emit_str(fp, graph->orgs[found[i].org].name);
                fprintf(fp, ",%d]", found[i].year);
            }
        }
        fputs("]}", fp);
        free(found);
    }
    snb_close_query(fp);
    snb_free_params(&file);
    free(dist);
    return OG_SUCCESS;
}

typedef struct st_ic12 {
    uint32 person;
    uint32 count;
    char **names;
    uint32 name_n;
} ic12_t;

static int cmp_ic12(const void *left, const void *right)
{
    const ic12_t *a = (const ic12_t *)left;
    const ic12_t *b = (const ic12_t *)right;
    if (a->count != b->count) {
        return a->count > b->count ? -1 : 1;
    }
    if (g_sort->people[a->person].id < g_sort->people[b->person].id) {
        return -1;
    }
    return 1;
}

static bool32 snb_class_under(const snb_graph_t *graph, uint32 class_index, const uint8 *selected)
{
    while (class_index != SNB_NONE) {
        if (selected[class_index] != 0) {
            return OG_TRUE;
        }
        class_index = graph->classes[class_index].parent;
    }
    return OG_FALSE;
}

static status_t snb_emit_ic12(const snb_graph_t *graph, const char *root, const char *dir, const char *snapshot)
{
    param_file_t file;
    FILE *fp;
    int first_case = 1;
    uint32 row;
    uint8 *selected = (uint8 *)calloc(graph->class_n == 0 ? 1u : graph->class_n, 1u);
    uint8 *tag_ok = (uint8 *)calloc(graph->tag_n == 0 ? 1u : graph->tag_n, 1u);
    if (selected == NULL || tag_ok == NULL || snb_load_params(root, 12, &file) != OG_SUCCESS) {
        free(selected);
        free(tag_ok);
        return OG_ERROR;
    }
    fp = snb_open_query(dir, "interactive-complex-12", snapshot);
    if (fp == NULL) {
        free(selected);
        free(tag_ok);
        snb_free_params(&file);
        return OG_ERROR;
    }
    for (row = 0; row < file.row_n; row++) {
        uint32 start;
        const char *class_name = snb_param(&file, &file.rows[row], "tagClassName");
        ic12_t *found = NULL;
        uint32 count = 0;
        uint32 i;
        snb_begin_case(fp, &first_case, &file, &file.rows[row]);
        memset(selected, 0, graph->class_n);
        memset(tag_ok, 0, graph->tag_n);
        for (i = 0; i < graph->class_n; i++) {
            if (strcmp(graph->classes[i].name, class_name) == 0) {
                selected[i] = 1;
            }
        }
        for (i = 0; i < graph->tag_n; i++) {
            if (graph->tags[i].class_index != SNB_NONE &&
                snb_class_under(graph, graph->tags[i].class_index, selected) == OG_TRUE) {
                tag_ok[i] = 1;
            }
        }
        if (snb_find_person(graph, snb_param(&file, &file.rows[row], "personId"), &start) == OG_TRUE) {
            for (i = 0; i < graph->people[start].knows_n; i++) {
                uint32 friend = graph->people[start].knows[i];
                uint32 m;
                uint8 *used = (uint8 *)calloc(graph->tag_n == 0 ? 1u : graph->tag_n, 1u);
                uint32 replies = 0;
                char **names = NULL;
                uint32 name_n = 0;
                if (used == NULL) {
                    continue;
                }
                for (m = 0; m < graph->people[friend].message_n; m++) {
                    snb_message_t *comment = &graph->messages[graph->people[friend].messages[m]];
                    snb_message_t *post;
                    uint32 t;
                    if (comment->kind != SNB_COMMENT || comment->reply_to == SNB_NONE) {
                        continue;
                    }
                    post = &graph->messages[comment->reply_to];
                    if (post->kind != SNB_POST) {
                        continue;
                    }
                    for (t = 0; t < post->tag_n; t++) {
                        if (tag_ok[post->tags[t]] == 0) {
                            continue;
                        }
                        replies++;
                        if (used[post->tags[t]] == 0) {
                            used[post->tags[t]] = 1;
                            names = (char **)realloc(names, (name_n + 1u) * sizeof(char *));
                            names[name_n++] = graph->tags[post->tags[t]].name;
                        }
                    }
                }
                if (replies > 0) {
                    found = (ic12_t *)realloc(found, (count + 1u) * sizeof(ic12_t));
                    found[count].person = friend;
                    found[count].count = replies;
                    found[count].names = names;
                    found[count].name_n = name_n;
                    count++;
                } else {
                    free(names);
                }
                free(used);
            }
            g_sort = graph;
            if (count > 1u) {
                qsort(found, count, sizeof(ic12_t), cmp_ic12);
            }
            if (count > 20u) {
                count = 20u;
            }
            for (i = 0; i < count; i++) {
                const snb_person_t *who = &graph->people[found[i].person];
                if (i > 0) {
                    fputc(',', fp);
                }
                fprintf(fp, "[%lld,", (long long)who->id);
                emit_str(fp, who->first);
                fputc(',', fp);
                emit_str(fp, who->last);
                fputc(',', fp);
                emit_sorted_strings(fp, found[i].names, found[i].name_n);
                fprintf(fp, ",%u]", found[i].count);
            }
            for (i = 0; i < count; i++) {
                free(found[i].names);
            }
        }
        fputs("]}", fp);
        free(found);
    }
    snb_close_query(fp);
    snb_free_params(&file);
    free(selected);
    free(tag_ok);
    return OG_SUCCESS;
}

static status_t snb_emit_ic13(const snb_graph_t *graph, const char *root, const char *dir, const char *snapshot)
{
    param_file_t file;
    FILE *fp;
    int first_case = 1;
    uint32 row;
    int32 *dist = (int32 *)malloc((size_t)graph->person_n * sizeof(int32));
    if (dist == NULL || snb_load_params(root, 13, &file) != OG_SUCCESS) {
        free(dist);
        return OG_ERROR;
    }
    fp = snb_open_query(dir, "interactive-complex-13", snapshot);
    if (fp == NULL) {
        free(dist);
        snb_free_params(&file);
        return OG_ERROR;
    }
    for (row = 0; row < file.row_n; row++) {
        uint32 left;
        uint32 right;
        int length = -1;
        snb_begin_case(fp, &first_case, &file, &file.rows[row]);
        if (snb_find_person(graph, snb_param(&file, &file.rows[row], "person1Id"), &left) == OG_TRUE &&
            snb_find_person(graph, snb_param(&file, &file.rows[row], "person2Id"), &right) == OG_TRUE &&
            snb_reach(graph, left, (int32)graph->person_n, dist) == OG_SUCCESS && dist[right] >= 0) {
            length = dist[right];
        }
        fprintf(fp, "[%d]]}", length);
    }
    snb_close_query(fp);
    snb_free_params(&file);
    free(dist);
    return OG_SUCCESS;
}

typedef struct st_path {
    int64 *ids;
    uint32 n;
    int half;
} path_t;

static int snb_edge_half(const snb_graph_t *graph, uint32 left, uint32 right)
{
    int half = 0;
    uint32 i;
    for (i = 0; i < graph->message_n; i++) {
        snb_message_t *message = &graph->messages[i];
        snb_message_t *parent;
        uint32 author;
        uint32 other;
        if (message->kind != SNB_COMMENT || message->reply_to == SNB_NONE) {
            continue;
        }
        parent = &graph->messages[message->reply_to];
        author = message->creator;
        other = parent->creator;
        if (!((author == left && other == right) || (author == right && other == left))) {
            continue;
        }
        half += parent->kind == SNB_POST ? 2 : 1;
    }
    return half;
}

static int cmp_path(const void *left, const void *right)
{
    const path_t *a = (const path_t *)left;
    const path_t *b = (const path_t *)right;
    uint32 i;
    if (a->half != b->half) {
        return a->half > b->half ? -1 : 1;
    }
    for (i = 0; i < a->n && i < b->n; i++) {
        if (a->ids[i] != b->ids[i]) {
            return a->ids[i] < b->ids[i] ? -1 : 1;
        }
    }
    return a->n < b->n ? -1 : (a->n > b->n ? 1 : 0);
}

static void snb_record_path(path_t **paths, uint32 *count, const int64 *stack, uint32 depth)
{
    path_t *grown = (path_t *)realloc(*paths, (*count + 1u) * sizeof(path_t));
    uint32 i;
    if (grown == NULL) {
        return;
    }
    *paths = grown;
    grown[*count].ids = (int64 *)malloc((size_t)depth * sizeof(int64));
    grown[*count].n = depth;
    grown[*count].half = 0;
    for (i = 0; i < depth; i++) {
        grown[*count].ids[i] = stack[i];
    }
    (*count)++;
}

static void snb_shortest_dfs(const snb_graph_t *graph, const int32 *dist, uint32 target, uint32 node,
    int64 *stack, uint32 depth, uint8 *on_path, path_t **paths, uint32 *count)
{
    uint32 edge;
    if (node == target) {
        snb_record_path(paths, count, stack, depth);
        return;
    }
    for (edge = 0; edge < graph->people[node].knows_n; edge++) {
        uint32 next = graph->people[node].knows[edge];
        if (on_path[next] != 0 || dist[next] != dist[node] + 1 || dist[next] > dist[target]) {
            continue;
        }
        on_path[next] = 1;
        stack[depth] = graph->people[next].id;
        snb_shortest_dfs(graph, dist, target, next, stack, depth + 1u, on_path, paths, count);
        on_path[next] = 0;
    }
}

static status_t snb_emit_ic14(const snb_graph_t *graph, const char *root, const char *dir, const char *snapshot)
{
    param_file_t file;
    FILE *fp;
    int first_case = 1;
    uint32 row;
    int32 *dist = (int32 *)malloc((size_t)graph->person_n * sizeof(int32));
    if (dist == NULL || snb_load_params(root, 14, &file) != OG_SUCCESS) {
        free(dist);
        return OG_ERROR;
    }
    fp = snb_open_query(dir, "interactive-complex-14", snapshot);
    if (fp == NULL) {
        free(dist);
        snb_free_params(&file);
        return OG_ERROR;
    }
    for (row = 0; row < file.row_n; row++) {
        uint32 left;
        uint32 right;
        path_t *paths = NULL;
        uint32 count = 0;
        uint32 i;
        snb_begin_case(fp, &first_case, &file, &file.rows[row]);
        if (snb_find_person(graph, snb_param(&file, &file.rows[row], "person1Id"), &left) == OG_TRUE &&
            snb_find_person(graph, snb_param(&file, &file.rows[row], "person2Id"), &right) == OG_TRUE &&
            snb_reach(graph, left, (int32)graph->person_n, dist) == OG_SUCCESS && dist[right] >= 0) {
            int64 *stack = (int64 *)malloc((size_t)(dist[right] + 1) * sizeof(int64));
            uint8 *on_path = (uint8 *)calloc(graph->person_n == 0 ? 1u : graph->person_n, 1u);
            if (stack != NULL && on_path != NULL) {
                stack[0] = graph->people[left].id;
                on_path[left] = 1;
                snb_shortest_dfs(graph, dist, right, left, stack, 1u, on_path, &paths, &count);
            }
            free(stack);
            free(on_path);
            for (i = 0; i < count; i++) {
                uint32 step;
                paths[i].half = 0;
                for (step = 1; step < paths[i].n; step++) {
                    uint32 a;
                    uint32 b;
                    snb_i64map_get(&graph->person_by_id, paths[i].ids[step - 1u], &a);
                    snb_i64map_get(&graph->person_by_id, paths[i].ids[step], &b);
                    paths[i].half += snb_edge_half(graph, a, b);
                }
            }
            if (count > 1u) {
                qsort(paths, count, sizeof(path_t), cmp_path);
            }
            for (i = 0; i < count; i++) {
                uint32 step;
                if (i > 0) {
                    fputc(',', fp);
                }
                fputc('[', fp);
                fputc('[', fp);
                for (step = 0; step < paths[i].n; step++) {
                    if (step > 0) {
                        fputc(',', fp);
                    }
                    fprintf(fp, "%lld", (long long)paths[i].ids[step]);
                }
                fprintf(fp, "],\"%d.%d\"]", paths[i].half / 2, (paths[i].half % 2) * 5);
                free(paths[i].ids);
            }
        }
        fputs("]}", fp);
        free(paths);
    }
    snb_close_query(fp);
    snb_free_params(&file);
    free(dist);
    return OG_SUCCESS;
}

static int cmp_person_id(const void *left, const void *right)
{
    const uint32 *a = (const uint32 *)left;
    const uint32 *b = (const uint32 *)right;
    if (g_sort->people[*a].id < g_sort->people[*b].id) {
        return -1;
    }
    return g_sort->people[*a].id > g_sort->people[*b].id ? 1 : 0;
}

static int cmp_message_id(const void *left, const void *right)
{
    const uint32 *a = (const uint32 *)left;
    const uint32 *b = (const uint32 *)right;
    if (g_sort->messages[*a].id < g_sort->messages[*b].id) {
        return -1;
    }
    return g_sort->messages[*a].id > g_sort->messages[*b].id ? 1 : 0;
}

static void snb_id_text(int64 id, char *out, size_t cap)
{
    snprintf(out, cap, "%lld", (long long)id);
}

static status_t snb_emit_shorts(const snb_graph_t *graph, const char *dir, const char *snapshot)
{
    uint32 *people = (uint32 *)malloc((size_t)graph->person_n * sizeof(uint32));
    uint32 *messages = (uint32 *)malloc((size_t)graph->message_n * sizeof(uint32));
    FILE *is1;
    FILE *is2;
    FILE *is3;
    FILE *is4;
    FILE *is5;
    FILE *is6;
    FILE *is7;
    int first1 = 1;
    int first2 = 1;
    int first3 = 1;
    int first4 = 1;
    int first5 = 1;
    int first6 = 1;
    int first7 = 1;
    uint32 i;
    if (people == NULL || messages == NULL) {
        free(people);
        free(messages);
        return OG_ERROR;
    }
    for (i = 0; i < graph->person_n; i++) {
        people[i] = i;
    }
    for (i = 0; i < graph->message_n; i++) {
        messages[i] = i;
    }
    g_sort = graph;
    qsort(people, graph->person_n, sizeof(uint32), cmp_person_id);
    qsort(messages, graph->message_n, sizeof(uint32), cmp_message_id);
    is1 = snb_open_query(dir, "interactive-short-1", snapshot);
    is2 = snb_open_query(dir, "interactive-short-2", snapshot);
    is3 = snb_open_query(dir, "interactive-short-3", snapshot);
    is4 = snb_open_query(dir, "interactive-short-4", snapshot);
    is5 = snb_open_query(dir, "interactive-short-5", snapshot);
    is6 = snb_open_query(dir, "interactive-short-6", snapshot);
    is7 = snb_open_query(dir, "interactive-short-7", snapshot);
    if (is1 == NULL || is2 == NULL || is3 == NULL || is4 == NULL || is5 == NULL || is6 == NULL || is7 == NULL) {
        free(people);
        free(messages);
        return OG_ERROR;
    }
    for (i = 0; i < graph->person_n; i++) {
        const snb_person_t *who = &graph->people[people[i]];
        char id[32];
        char birthday[16];
        timed_msg_t *mine = NULL;
        uint32 mine_n = 0;
        uint32 m;
        uint32 k;
        snb_id_text(who->id, id, sizeof(id));
        snb_date(who->birthday, birthday, sizeof(birthday));
        snb_begin_case_one(is1, &first1, "personId", id);
        fprintf(is1, "[");
        emit_str(is1, who->first);
        fputc(',', is1);
        emit_str(is1, who->last);
        fputc(',', is1);
        emit_str(is1, birthday);
        fputc(',', is1);
        emit_str(is1, who->ip);
        fputc(',', is1);
        emit_str(is1, who->browser);
        fprintf(is1, ",%lld,", (long long)graph->places[who->city].id);
        emit_str(is1, who->gender);
        fprintf(is1, ",%lld]]}", (long long)who->creation);
        for (m = 0; m < who->message_n; m++) {
            snb_message_t *message = &graph->messages[who->messages[m]];
            mine = (timed_msg_t *)realloc(mine, (mine_n + 1u) * sizeof(timed_msg_t));
            mine[mine_n].message = who->messages[m];
            mine[mine_n].when = message->creation;
            mine[mine_n].id = message->id;
            mine_n++;
        }
        if (mine_n > 1u) {
            qsort(mine, mine_n, sizeof(timed_msg_t), cmp_msg_recent);
        }
        if (mine_n > 10u) {
            mine_n = 10u;
        }
        for (m = 0; m < mine_n; m++) {
            uint32 cursor = mine[m].message;
            while (graph->messages[cursor].reply_to != SNB_NONE) {
                cursor = graph->messages[cursor].reply_to;
            }
            mine[m].person = cursor;
            mine[m].id = graph->messages[cursor].id;
        }
        if (mine_n > 1u) {
            qsort(mine, mine_n, sizeof(timed_msg_t), cmp_is2);
        }
        snb_begin_case_one(is2, &first2, "personId", id);
        for (m = 0; m < mine_n; m++) {
            const snb_message_t *message = &graph->messages[mine[m].message];
            const snb_message_t *root = &graph->messages[mine[m].person];
            const snb_person_t *author = &graph->people[root->creator];
            const char *text = snb_image_or_content(message);
            if (m > 0) {
                fputc(',', is2);
            }
            fprintf(is2, "[%lld,", (long long)message->id);
            if (text == NULL) {
                emit_str(is2, "");
            } else {
                emit_str(is2, text);
            }
            fprintf(is2, ",%lld,%lld,%lld,", (long long)message->creation, (long long)root->id,
                (long long)author->id);
            emit_str(is2, author->first);
            fputc(',', is2);
            emit_str(is2, author->last);
            fputc(']', is2);
        }
        fputs("]}", is2);
        free(mine);
        snb_begin_case_one(is3, &first3, "personId", id);
        {
            timed_msg_t *friends = who->knows_n == 0 ? NULL : (timed_msg_t *)malloc((size_t)who->knows_n * sizeof(timed_msg_t));
            if (friends != NULL) {
                for (k = 0; k < who->knows_n; k++) {
                    friends[k].person = who->knows[k];
                    friends[k].when = who->knows_date[k];
                    friends[k].id = graph->people[who->knows[k]].id;
                }
                if (who->knows_n > 1u) {
                    qsort(friends, who->knows_n, sizeof(timed_msg_t), cmp_msg_recent);
                }
                for (k = 0; k < who->knows_n; k++) {
                    const snb_person_t *other = &graph->people[friends[k].person];
                    if (k > 0) {
                        fputc(',', is3);
                    }
                    fprintf(is3, "[%lld,", (long long)other->id);
                    emit_str(is3, other->first);
                    fputc(',', is3);
                    emit_str(is3, other->last);
                    fprintf(is3, ",%lld]", (long long)friends[k].when);
                }
            }
            free(friends);
        }
        fputs("]}", is3);
    }
    for (i = 0; i < graph->message_n; i++) {
        const snb_message_t *message = &graph->messages[messages[i]];
        const snb_person_t *author = &graph->people[message->creator];
        char id[32];
        uint32 cursor = messages[i];
        const char *text;
        uint32 r;
        snb_id_text(message->id, id, sizeof(id));
        text = snb_image_or_content(message);
        snb_begin_case_one(is4, &first4, "messageId", id);
        fputc('[', is4);
        if (text == NULL) {
            emit_str(is4, "");
        } else {
            emit_str(is4, text);
        }
        fprintf(is4, ",%lld]]}", (long long)message->creation);
        snb_begin_case_one(is5, &first5, "messageId", id);
        fprintf(is5, "[%lld,", (long long)author->id);
        emit_str(is5, author->first);
        fputc(',', is5);
        emit_str(is5, author->last);
        fputs("]]}", is5);
        while (graph->messages[cursor].reply_to != SNB_NONE) {
            cursor = graph->messages[cursor].reply_to;
        }
        snb_begin_case_one(is6, &first6, "messageId", id);
        if (graph->messages[cursor].forum != SNB_NONE) {
            const snb_forum_t *forum = &graph->forums[graph->messages[cursor].forum];
            const snb_person_t *moderator = &graph->people[forum->moderator];
            fprintf(is6, "[%lld,", (long long)forum->id);
            emit_str(is6, forum->title);
            fprintf(is6, ",%lld,", (long long)moderator->id);
            emit_str(is6, moderator->first);
            fputc(',', is6);
            emit_str(is6, moderator->last);
            fputc(']', is6);
        }
        fputs("]}", is6);
        snb_begin_case_one(is7, &first7, "messageId", id);
        {
            timed_msg_t *replies = message->reply_n == 0 ? NULL :
                (timed_msg_t *)malloc((size_t)message->reply_n * sizeof(timed_msg_t));
            if (replies != NULL) {
                for (r = 0; r < message->reply_n; r++) {
                    snb_message_t *reply = &graph->messages[message->replies[r]];
                    replies[r].message = message->replies[r];
                    replies[r].person = reply->creator;
                    replies[r].when = reply->creation;
                    replies[r].id = graph->people[reply->creator].id;
                }
                if (message->reply_n > 1u) {
                    qsort(replies, message->reply_n, sizeof(timed_msg_t), cmp_msg_recent);
                }
                for (r = 0; r < message->reply_n; r++) {
                    const snb_message_t *reply = &graph->messages[replies[r].message];
                    const snb_person_t *who = &graph->people[reply->creator];
                    int knows = 0;
                    uint32 edge;
                    for (edge = 0; edge < author->knows_n; edge++) {
                        if (author->knows[edge] == reply->creator) {
                            knows = 1;
                        }
                    }
                    if (r > 0) {
                        fputc(',', is7);
                    }
                    fprintf(is7, "[%lld,", (long long)reply->id);
                    emit_text(is7, reply->content);
                    fprintf(is7, ",%lld,%lld,", (long long)reply->creation, (long long)who->id);
                    emit_str(is7, who->first);
                    fputc(',', is7);
                    emit_str(is7, who->last);
                    fprintf(is7, ",%s]", knows ? "true" : "false");
                }
            }
            free(replies);
        }
        fputs("]}", is7);
    }
    snb_close_query(is1);
    snb_close_query(is2);
    snb_close_query(is3);
    snb_close_query(is4);
    snb_close_query(is5);
    snb_close_query(is6);
    snb_close_query(is7);
    free(people);
    free(messages);
    return OG_SUCCESS;
}

static status_t snb_golden_write(const snb_graph_t *graph, const char *root, const char *dir, const char *snapshot)
{
    if (snb_emit_ic1(graph, root, dir, snapshot) != OG_SUCCESS ||
        snb_emit_ic2(graph, root, dir, snapshot) != OG_SUCCESS ||
        snb_emit_ic3(graph, root, dir, snapshot) != OG_SUCCESS ||
        snb_emit_ic4(graph, root, dir, snapshot) != OG_SUCCESS ||
        snb_emit_ic5(graph, root, dir, snapshot) != OG_SUCCESS ||
        snb_emit_ic6(graph, root, dir, snapshot) != OG_SUCCESS ||
        snb_emit_ic7(graph, root, dir, snapshot) != OG_SUCCESS ||
        snb_emit_ic8(graph, root, dir, snapshot) != OG_SUCCESS ||
        snb_emit_ic9(graph, root, dir, snapshot) != OG_SUCCESS ||
        snb_emit_ic10(graph, root, dir, snapshot) != OG_SUCCESS ||
        snb_emit_ic11(graph, root, dir, snapshot) != OG_SUCCESS ||
        snb_emit_ic12(graph, root, dir, snapshot) != OG_SUCCESS ||
        snb_emit_ic13(graph, root, dir, snapshot) != OG_SUCCESS ||
        snb_emit_ic14(graph, root, dir, snapshot) != OG_SUCCESS ||
        snb_emit_shorts(graph, dir, snapshot) != OG_SUCCESS) {
        return OG_ERROR;
    }
    return OG_SUCCESS;
}

int main(int argc, char **argv)
{
    snb_graph_t *graph = NULL;
    uint32 updates = 0;
    char initial[1024];
    char updated[1024];
    if (argc != 3) {
        fprintf(stderr, "usage: snb_golden <test-data> <out-dir>\n");
        return 1;
    }
    snprintf(initial, sizeof(initial), "%s/initial", argv[2]);
    snprintf(updated, sizeof(updated), "%s/updated", argv[2]);
    mkdir(argv[2], 0755);
    mkdir(initial, 0755);
    mkdir(updated, 0755);
    if (snb_graph_create(&graph) != OG_SUCCESS || snb_graph_load(graph, argv[1]) != OG_SUCCESS ||
        snb_golden_write(graph, argv[1], initial, "initial") != OG_SUCCESS) {
        fprintf(stderr, "initial golden failed\n");
        snb_graph_destroy(graph);
        return 1;
    }
    if (snb_graph_apply_updates(graph, argv[1], &updates) != OG_SUCCESS ||
        snb_golden_write(graph, argv[1], updated, "updated") != OG_SUCCESS) {
        fprintf(stderr, "updated golden failed\n");
        snb_graph_destroy(graph);
        return 1;
    }
    printf("golden updates=%u\n", updates);
    snb_graph_destroy(graph);
    return 0;
}
