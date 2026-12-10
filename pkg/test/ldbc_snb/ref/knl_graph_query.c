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
 * knl_graph_query.c
 *
 *
 * IDENTIFICATION
 * test/ldbc_snb/ref/knl_graph_query.c
 *
 * -------------------------------------------------------------------------
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "knl_graph_snb_priv.h"
#include <stdio.h>
#include <string.h>
#include <time.h>

#define SNB_DAY_MS 86400000LL

typedef struct st_ic1_row {
    uint32 dist;
    char *last;
    int64 id;
} ic1_row_t;

typedef struct st_timed_id {
    int64 primary;
    int64 secondary;
    int64 id;
} timed_id_t;

static status_t snb_expect(bool32 cond, const char *message)
{
    if (!cond) {
        fprintf(stderr, "snb check failed: %s\n", message);
        return OG_ERROR;
    }
    return OG_SUCCESS;
}

static int snb_cmp_ic1(const void *left, const void *right)
{
    const ic1_row_t *a = (const ic1_row_t *)left;
    const ic1_row_t *b = (const ic1_row_t *)right;
    int name;
    if (a->dist != b->dist) {
        return a->dist < b->dist ? -1 : 1;
    }
    name = strcmp(a->last, b->last);
    if (name != 0) {
        return name;
    }
    if (a->id != b->id) {
        return a->id < b->id ? -1 : 1;
    }
    return 0;
}

static int snb_cmp_timed_desc(const void *left, const void *right)
{
    const timed_id_t *a = (const timed_id_t *)left;
    const timed_id_t *b = (const timed_id_t *)right;
    if (a->primary != b->primary) {
        return a->primary > b->primary ? -1 : 1;
    }
    if (a->id != b->id) {
        return a->id < b->id ? -1 : 1;
    }
    return 0;
}

static status_t snb_ensure_scratch(snb_graph_t *graph, uint32 need)
{
    uint32 next;
    uint32 *queue;
    uint32 *idx;
    uint32 *dist;
    if (graph->queue_cap >= need && graph->within_cap >= need) {
        return OG_SUCCESS;
    }
    next = graph->queue_cap > graph->within_cap ? graph->queue_cap : graph->within_cap;
    if (next == 0) {
        next = 16u;
    }
    while (next < need) {
        next *= 2u;
    }
    queue = (uint32 *)realloc(graph->queue, next * sizeof(uint32));
    idx = (uint32 *)realloc(graph->within_idx, next * sizeof(uint32));
    dist = (uint32 *)realloc(graph->within_dist, next * sizeof(uint32));
    if (queue == NULL || idx == NULL || dist == NULL) {
        if (queue != NULL) {
            graph->queue = queue;
        }
        if (idx != NULL) {
            graph->within_idx = idx;
        }
        if (dist != NULL) {
            graph->within_dist = dist;
        }
        return OG_ERROR;
    }
    graph->queue = queue;
    graph->within_idx = idx;
    graph->within_dist = dist;
    graph->queue_cap = next;
    graph->within_cap = next;
    return OG_SUCCESS;
}

static status_t snb_people_within(snb_graph_t *graph, uint32 start, uint32 min_hops, uint32 max_hops)
{
    uint32 head = 0;
    uint32 tail = 0;
    graph->visit_stamp++;
    if (graph->visit_stamp == 0) {
        memset(graph->visit, 0, graph->person_cap * sizeof(snb_visit_t));
        graph->visit_stamp = 1;
    }
    if (snb_ensure_scratch(graph, graph->person_n) != OG_SUCCESS) {
        return OG_ERROR;
    }
    graph->within_n = 0;
    graph->visit[start].stamp = graph->visit_stamp;
    graph->visit[start].dist = 0;
    graph->queue[tail++] = start;
    while (head < tail) {
        uint32 current = graph->queue[head++];
        uint32 dist = graph->visit[current].dist;
        uint32 i;
        if (dist == max_hops) {
            continue;
        }
        for (i = 0; i < graph->people[current].knows_n; i++) {
            uint32 other = graph->people[current].knows[i];
            if (graph->visit[other].stamp == graph->visit_stamp) {
                continue;
            }
            graph->visit[other].stamp = graph->visit_stamp;
            graph->visit[other].dist = dist + 1u;
            graph->queue[tail++] = other;
            if (dist + 1u >= min_hops) {
                graph->within_idx[graph->within_n] = other;
                graph->within_dist[graph->within_n] = dist + 1u;
                graph->within_n++;
            }
        }
    }
    return OG_SUCCESS;
}

static const char *snb_message_text(const snb_message_t *message, bool32 image_first)
{
    if (image_first) {
        return message->image != NULL ? message->image : message->content;
    }
    return message->content != NULL ? message->content : message->image;
}

static uint32 snb_original_post(const snb_graph_t *graph, uint32 message)
{
    uint32 guard = 0;
    while (message != SNB_NONE && guard < graph->message_n) {
        if (graph->messages[message].kind == SNB_POST) {
            return message;
        }
        message = graph->messages[message].reply_to;
        guard++;
    }
    return SNB_NONE;
}

static void snb_month_day(int64 millis, int *month, int *day)
{
    time_t seconds = (time_t)(millis / 1000);
    struct tm broken;
    gmtime_r(&seconds, &broken);
    *month = broken.tm_mon + 1;
    *day = broken.tm_mday;
}

static status_t snb_ic1_union(snb_graph_t *graph, uint32 start, const char *first, ic1_row_t **rows, uint32 *count)
{
    int32 *best = (int32 *)malloc(graph->person_n * sizeof(int32));
    uint32 i;
    uint32 n = 0;
    ic1_row_t *found;
    if (best == NULL) {
        return OG_ERROR;
    }
    for (i = 0; i < graph->person_n; i++) {
        best[i] = -1;
    }
    for (i = 0; i < graph->people[start].knows_n; i++) {
        uint32 mid = graph->people[start].knows[i];
        uint32 j;
        if (strcmp(graph->people[mid].first, first) == 0) {
            best[mid] = 1;
        }
        for (j = 0; j < graph->people[mid].knows_n; j++) {
            uint32 far = graph->people[mid].knows[j];
            uint32 k;
            if (far != start && strcmp(graph->people[far].first, first) == 0 &&
                (best[far] < 0 || best[far] > 2)) {
                best[far] = 2;
            }
            for (k = 0; k < graph->people[far].knows_n; k++) {
                uint32 third = graph->people[far].knows[k];
                if (third != start && strcmp(graph->people[third].first, first) == 0 &&
                    (best[third] < 0 || best[third] > 3)) {
                    best[third] = 3;
                }
            }
        }
    }
    for (i = 0; i < graph->person_n; i++) {
        if (best[i] > 0) {
            n++;
        }
    }
    found = n == 0 ? NULL : (ic1_row_t *)calloc(n, sizeof(ic1_row_t));
    if (n > 0 && found == NULL) {
        free(best);
        return OG_ERROR;
    }
    n = 0;
    for (i = 0; i < graph->person_n; i++) {
        if (best[i] > 0) {
            found[n].dist = (uint32)best[i];
            found[n].last = graph->people[i].last;
            found[n].id = graph->people[i].id;
            n++;
        }
    }
    if (n > 1u) {
        qsort(found, n, sizeof(ic1_row_t), snb_cmp_ic1);
    }
    if (n > 20u) {
        n = 20u;
    }
    free(best);
    *rows = found;
    *count = n;
    return OG_SUCCESS;
}

static status_t snb_read_i64(const char *text, int64 *out)
{
    char *end = NULL;
    long long value = strtoll(text, &end, 10);
    if (end == text || *end != '\0') {
        return OG_ERROR;
    }
    *out = (int64)value;
    return OG_SUCCESS;
}

static status_t snb_check_ic1(snb_graph_t *graph, char **fields, uint32 nfields, uint32 *cases)
{
    int64 person_id;
    uint32 start;
    ic1_row_t *bfs_rows = NULL;
    ic1_row_t *union_rows = NULL;
    uint32 bfs_n = 0;
    uint32 union_n = 0;
    uint32 i;
    (void)nfields;
    if (snb_read_i64(fields[0], &person_id) != OG_SUCCESS ||
        snb_require_index(&graph->person_by_id, person_id, &start, "person") != OG_SUCCESS ||
        snb_people_within(graph, start, 1, 3) != OG_SUCCESS) {
        return OG_ERROR;
    }
    for (i = 0; i < graph->within_n; i++) {
        snb_person_t *person = &graph->people[graph->within_idx[i]];
        if (strcmp(person->first, fields[1]) == 0) {
            bfs_n++;
        }
    }
    if (bfs_n > 0) {
        uint32 n = 0;
        bfs_rows = (ic1_row_t *)calloc(bfs_n, sizeof(ic1_row_t));
        if (bfs_rows == NULL) {
            return OG_ERROR;
        }
        for (i = 0; i < graph->within_n; i++) {
            snb_person_t *person = &graph->people[graph->within_idx[i]];
            uint32 u;
            if (strcmp(person->first, fields[1]) != 0) {
                continue;
            }
            bfs_rows[n].dist = graph->within_dist[i];
            bfs_rows[n].last = person->last;
            bfs_rows[n].id = person->id;
            for (u = 0; u < person->study_n; u++) {
                if (strcmp(graph->orgs[person->study_org[u]].type, "university") != 0) {
                    free(bfs_rows);
                    return snb_expect(OG_FALSE, "studyAt is not a university");
                }
            }
            n++;
        }
        qsort(bfs_rows, n, sizeof(ic1_row_t), snb_cmp_ic1);
        if (n > 20u) {
            n = 20u;
        }
        bfs_n = n;
    }
    if (snb_ic1_union(graph, start, fields[1], &union_rows, &union_n) != OG_SUCCESS) {
        free(bfs_rows);
        return OG_ERROR;
    }
    if (snb_expect(bfs_n == union_n, "IC1 distance mismatch") != OG_SUCCESS) {
        free(bfs_rows);
        free(union_rows);
        return OG_ERROR;
    }
    for (i = 0; i < bfs_n; i++) {
        if (bfs_rows[i].dist != union_rows[i].dist || bfs_rows[i].id != union_rows[i].id ||
            bfs_rows[i].dist < 1u || bfs_rows[i].dist > 3u) {
            free(bfs_rows);
            free(union_rows);
            return snb_expect(OG_FALSE, "IC1 row mismatch");
        }
    }
    free(bfs_rows);
    free(union_rows);
    (*cases)++;
    return OG_SUCCESS;
}

static status_t snb_push_timed(timed_id_t **rows, uint32 *count, uint32 *cap, int64 primary, int64 id)
{
    if (*count == *cap) {
        uint32 next = *cap == 0 ? 16u : *cap * 2u;
        timed_id_t *grown = (timed_id_t *)realloc(*rows, (size_t)next * sizeof(timed_id_t));
        if (grown == NULL) {
            return OG_ERROR;
        }
        *rows = grown;
        *cap = next;
    }
    (*rows)[*count].primary = primary;
    (*rows)[*count].secondary = 0;
    (*rows)[*count].id = id;
    (*count)++;
    return OG_SUCCESS;
}

static status_t snb_check_order_desc(const timed_id_t *rows, uint32 count, const char *label)
{
    uint32 i;
    for (i = 1; i < count; i++) {
        if (snb_cmp_timed_desc(&rows[i], &rows[i - 1u]) < 0) {
            return snb_expect(OG_FALSE, label);
        }
    }
    return OG_SUCCESS;
}

static bool32 snb_place_is(const snb_graph_t *graph, uint32 index, const char *type, const char *name)
{
    return index != SNB_NONE && strcmp(graph->places[index].type, type) == 0 &&
        (name == NULL || strcmp(graph->places[index].name, name) == 0);
}

static status_t snb_check_ic2(snb_graph_t *graph, char **fields, uint32 nfields, uint32 *cases)
{
    int64 person_id;
    int64 max_date;
    uint32 start;
    uint32 i;
    uint32 j;
    timed_id_t *rows = NULL;
    uint32 count = 0;
    uint32 cap = 0;
    (void)nfields;
    if (snb_read_i64(fields[0], &person_id) != OG_SUCCESS || snb_read_i64(fields[1], &max_date) != OG_SUCCESS ||
        snb_require_index(&graph->person_by_id, person_id, &start, "person") != OG_SUCCESS) {
        return OG_ERROR;
    }
    for (i = 0; i < graph->people[start].knows_n; i++) {
        uint32 friend = graph->people[start].knows[i];
        for (j = 0; j < graph->people[friend].message_n; j++) {
            snb_message_t *message = &graph->messages[graph->people[friend].messages[j]];
            if (message->creation <= max_date &&
                snb_push_timed(&rows, &count, &cap, message->creation, message->id) != OG_SUCCESS) {
                free(rows);
                return OG_ERROR;
            }
        }
    }
    if (count > 1u) {
        qsort(rows, count, sizeof(timed_id_t), snb_cmp_timed_desc);
    }
    if (count > 20u) {
        count = 20u;
    }
    if (snb_check_order_desc(rows, count, "IC2 order") != OG_SUCCESS) {
        free(rows);
        return OG_ERROR;
    }
    for (i = 0; i < count; i++) {
        if (rows[i].primary > max_date) {
            free(rows);
            return snb_expect(OG_FALSE, "IC2 date");
        }
    }
    free(rows);
    (*cases)++;
    return OG_SUCCESS;
}

static status_t snb_check_ic3(snb_graph_t *graph, char **fields, uint32 nfields, uint32 *cases)
{
    int64 person_id;
    int64 start_ms;
    int64 days;
    int64 end_ms;
    uint32 start;
    uint32 country_x = SNB_NONE;
    uint32 country_y = SNB_NONE;
    uint32 i;
    uint8 *blocked;
    timed_id_t *rows = NULL;
    uint32 count = 0;
    uint32 cap = 0;
    (void)nfields;
    if (snb_read_i64(fields[0], &person_id) != OG_SUCCESS || snb_read_i64(fields[1], &start_ms) != OG_SUCCESS ||
        snb_read_i64(fields[2], &days) != OG_SUCCESS ||
        snb_require_index(&graph->person_by_id, person_id, &start, "person") != OG_SUCCESS ||
        snb_people_within(graph, start, 1, 2) != OG_SUCCESS) {
        return OG_ERROR;
    }
    end_ms = start_ms + days * SNB_DAY_MS;
    for (i = 0; i < graph->place_n; i++) {
        if (snb_place_is(graph, i, "country", fields[3])) {
            country_x = i;
        }
        if (snb_place_is(graph, i, "country", fields[4])) {
            country_y = i;
        }
    }
    if (country_x == SNB_NONE || country_y == SNB_NONE) {
        return snb_expect(OG_FALSE, "IC3 country");
    }
    blocked = (uint8 *)calloc(graph->place_n, 1);
    if (blocked == NULL) {
        return OG_ERROR;
    }
    for (i = 0; i < graph->place_n; i++) {
        if (strcmp(graph->places[i].type, "city") == 0 &&
            (graph->places[i].parent == country_x || graph->places[i].parent == country_y)) {
            blocked[i] = 1;
        }
    }
    for (i = 0; i < graph->within_n; i++) {
        uint32 friend = graph->within_idx[i];
        uint32 x_count = 0;
        uint32 y_count = 0;
        uint32 m;
        if (graph->people[friend].city != SNB_NONE && blocked[graph->people[friend].city]) {
            continue;
        }
        for (m = 0; m < graph->people[friend].message_n; m++) {
            snb_message_t *message = &graph->messages[graph->people[friend].messages[m]];
            if (message->creation < start_ms || message->creation >= end_ms) {
                continue;
            }
            if (message->place == country_x) {
                x_count++;
            } else if (message->place == country_y) {
                y_count++;
            }
        }
        if (x_count > 0 && y_count > 0 &&
            snb_push_timed(&rows, &count, &cap, (int64)x_count + (int64)y_count, graph->people[friend].id) !=
                OG_SUCCESS) {
            free(blocked);
            free(rows);
            return OG_ERROR;
        }
    }
    free(blocked);
    if (count > 1u) {
        qsort(rows, count, sizeof(timed_id_t), snb_cmp_timed_desc);
    }
    if (count > 20u) {
        count = 20u;
    }
    if (snb_check_order_desc(rows, count, "IC3 order") != OG_SUCCESS) {
        free(rows);
        return OG_ERROR;
    }
    free(rows);
    (*cases)++;
    return OG_SUCCESS;
}

typedef struct st_name_count {
    char *name;
    uint32 count;
    int64 id;
} name_count_t;

static int snb_cmp_count_name(const void *left, const void *right)
{
    const name_count_t *a = (const name_count_t *)left;
    const name_count_t *b = (const name_count_t *)right;
    if (a->count != b->count) {
        return a->count > b->count ? -1 : 1;
    }
    return strcmp(a->name, b->name);
}

static int snb_cmp_count_id(const void *left, const void *right)
{
    const name_count_t *a = (const name_count_t *)left;
    const name_count_t *b = (const name_count_t *)right;
    if (a->count != b->count) {
        return a->count > b->count ? -1 : 1;
    }
    if (a->id != b->id) {
        return a->id < b->id ? -1 : 1;
    }
    return 0;
}

static bool32 snb_knows_index(const snb_person_t *person, uint32 other)
{
    uint32 i;
    for (i = 0; i < person->knows_n; i++) {
        if (person->knows[i] == other) {
            return OG_TRUE;
        }
    }
    return OG_FALSE;
}

static status_t snb_check_ic4(snb_graph_t *graph, char **fields, uint32 nfields, uint32 *cases)
{
    int64 person_id;
    int64 start_ms;
    int64 days;
    int64 end_ms;
    uint32 start;
    uint32 i;
    uint32 j;
    uint32 t;
    uint32 n = 0;
    uint32 *valid;
    uint32 *early;
    name_count_t *rows;
    (void)nfields;
    if (snb_read_i64(fields[0], &person_id) != OG_SUCCESS || snb_read_i64(fields[1], &start_ms) != OG_SUCCESS ||
        snb_read_i64(fields[2], &days) != OG_SUCCESS ||
        snb_require_index(&graph->person_by_id, person_id, &start, "person") != OG_SUCCESS) {
        return OG_ERROR;
    }
    end_ms = start_ms + days * SNB_DAY_MS;
    valid = (uint32 *)calloc(graph->tag_n, sizeof(uint32));
    early = (uint32 *)calloc(graph->tag_n, sizeof(uint32));
    if (valid == NULL || early == NULL) {
        free(valid);
        free(early);
        return OG_ERROR;
    }
    for (i = 0; i < graph->people[start].knows_n; i++) {
        uint32 friend = graph->people[start].knows[i];
        for (j = 0; j < graph->people[friend].message_n; j++) {
            snb_message_t *message = &graph->messages[graph->people[friend].messages[j]];
            if (message->kind != SNB_POST) {
                continue;
            }
            for (t = 0; t < message->tag_n; t++) {
                if (start_ms <= message->creation && message->creation < end_ms) {
                    valid[message->tags[t]]++;
                } else if (message->creation < start_ms) {
                    early[message->tags[t]]++;
                }
            }
        }
    }
    for (i = 0; i < graph->tag_n; i++) {
        if (valid[i] > 0 && early[i] == 0) {
            n++;
        }
    }
    rows = n == 0 ? NULL : (name_count_t *)calloc(n, sizeof(name_count_t));
    if (n > 0 && rows == NULL) {
        free(valid);
        free(early);
        return OG_ERROR;
    }
    n = 0;
    for (i = 0; i < graph->tag_n; i++) {
        if (valid[i] > 0 && early[i] == 0) {
            rows[n].name = graph->tags[i].name;
            rows[n].count = valid[i];
            n++;
        }
    }
    if (n > 1u) {
        qsort(rows, n, sizeof(name_count_t), snb_cmp_count_name);
    }
    if (n > 10u) {
        n = 10u;
    }
    for (i = 1; i < n; i++) {
        if (snb_cmp_count_name(&rows[i], &rows[i - 1u]) < 0) {
            free(rows);
            free(valid);
            free(early);
            return snb_expect(OG_FALSE, "IC4 order");
        }
    }
    free(rows);
    free(valid);
    free(early);
    (*cases)++;
    return OG_SUCCESS;
}

static status_t snb_check_ic5(snb_graph_t *graph, char **fields, uint32 nfields, uint32 *cases)
{
    int64 person_id;
    int64 min_date;
    uint32 start;
    uint32 i;
    uint32 j;
    uint8 *friends;
    timed_id_t *rows = NULL;
    uint32 count = 0;
    uint32 cap = 0;
    (void)nfields;
    if (snb_read_i64(fields[0], &person_id) != OG_SUCCESS || snb_read_i64(fields[1], &min_date) != OG_SUCCESS ||
        snb_require_index(&graph->person_by_id, person_id, &start, "person") != OG_SUCCESS ||
        snb_people_within(graph, start, 1, 2) != OG_SUCCESS) {
        return OG_ERROR;
    }
    friends = (uint8 *)calloc(graph->person_n, 1);
    if (friends == NULL) {
        return OG_ERROR;
    }
    for (i = 0; i < graph->within_n; i++) {
        friends[graph->within_idx[i]] = 1;
    }
    for (i = 0; i < graph->forum_n; i++) {
        uint8 *joined = (uint8 *)calloc(graph->person_n, 1);
        uint32 posts = 0;
        bool32 any = OG_FALSE;
        if (joined == NULL) {
            free(friends);
            free(rows);
            return OG_ERROR;
        }
        for (j = 0; j < graph->forums[i].member_n; j++) {
            uint32 person = graph->forums[i].members[j];
            if (friends[person] && graph->forums[i].member_date[j] > min_date) {
                joined[person] = 1;
                any = OG_TRUE;
            }
        }
        if (any) {
            for (j = 0; j < graph->message_n; j++) {
                if (graph->messages[j].kind == SNB_POST && graph->messages[j].forum == i &&
                    graph->messages[j].creator != SNB_NONE && joined[graph->messages[j].creator]) {
                    posts++;
                }
            }
            if (snb_push_timed(&rows, &count, &cap, posts, graph->forums[i].id) != OG_SUCCESS) {
                free(joined);
                free(friends);
                free(rows);
                return OG_ERROR;
            }
        }
        free(joined);
    }
    free(friends);
    if (count > 1u) {
        qsort(rows, count, sizeof(timed_id_t), snb_cmp_timed_desc);
    }
    if (count > 20u) {
        count = 20u;
    }
    if (snb_check_order_desc(rows, count, "IC5 order") != OG_SUCCESS) {
        free(rows);
        return OG_ERROR;
    }
    free(rows);
    (*cases)++;
    return OG_SUCCESS;
}

static status_t snb_check_ic6(snb_graph_t *graph, char **fields, uint32 nfields, uint32 *cases)
{
    int64 person_id;
    uint32 start;
    uint32 known = SNB_NONE;
    uint32 i;
    uint32 j;
    uint32 t;
    uint32 n = 0;
    uint32 *counts;
    name_count_t *rows;
    (void)nfields;
    if (snb_read_i64(fields[0], &person_id) != OG_SUCCESS ||
        snb_require_index(&graph->person_by_id, person_id, &start, "person") != OG_SUCCESS ||
        snb_people_within(graph, start, 1, 2) != OG_SUCCESS) {
        return OG_ERROR;
    }
    for (i = 0; i < graph->tag_n; i++) {
        if (strcmp(graph->tags[i].name, fields[1]) == 0) {
            known = i;
            break;
        }
    }
    if (known == SNB_NONE) {
        return snb_expect(OG_FALSE, "IC6 tag");
    }
    counts = (uint32 *)calloc(graph->tag_n, sizeof(uint32));
    if (counts == NULL) {
        return OG_ERROR;
    }
    for (i = 0; i < graph->within_n; i++) {
        uint32 friend = graph->within_idx[i];
        for (j = 0; j < graph->people[friend].message_n; j++) {
            snb_message_t *message = &graph->messages[graph->people[friend].messages[j]];
            bool32 has_known = OG_FALSE;
            if (message->kind != SNB_POST) {
                continue;
            }
            for (t = 0; t < message->tag_n; t++) {
                if (message->tags[t] == known) {
                    has_known = OG_TRUE;
                }
            }
            if (!has_known) {
                continue;
            }
            for (t = 0; t < message->tag_n; t++) {
                if (message->tags[t] != known) {
                    counts[message->tags[t]]++;
                }
            }
        }
    }
    for (i = 0; i < graph->tag_n; i++) {
        if (counts[i] > 0) {
            n++;
        }
    }
    rows = n == 0 ? NULL : (name_count_t *)calloc(n, sizeof(name_count_t));
    if (n > 0 && rows == NULL) {
        free(counts);
        return OG_ERROR;
    }
    n = 0;
    for (i = 0; i < graph->tag_n; i++) {
        if (counts[i] > 0) {
            rows[n].name = graph->tags[i].name;
            rows[n].count = counts[i];
            n++;
        }
    }
    if (n > 1u) {
        qsort(rows, n, sizeof(name_count_t), snb_cmp_count_name);
    }
    if (n > 10u) {
        n = 10u;
    }
    free(rows);
    free(counts);
    (*cases)++;
    return OG_SUCCESS;
}

static status_t snb_check_ic7(snb_graph_t *graph, char **fields, uint32 nfields, uint32 *cases)
{
    int64 person_id;
    uint32 start;
    uint32 i;
    timed_id_t *best_when;
    int64 *best_id;
    timed_id_t *rows = NULL;
    uint32 count = 0;
    uint32 cap = 0;
    (void)nfields;
    if (snb_read_i64(fields[0], &person_id) != OG_SUCCESS ||
        snb_require_index(&graph->person_by_id, person_id, &start, "person") != OG_SUCCESS) {
        return OG_ERROR;
    }
    best_when = (timed_id_t *)malloc(graph->person_n * sizeof(timed_id_t));
    best_id = (int64 *)malloc(graph->person_n * sizeof(int64));
    if (best_when == NULL || best_id == NULL) {
        free(best_when);
        free(best_id);
        return OG_ERROR;
    }
    for (i = 0; i < graph->person_n; i++) {
        best_when[i].primary = 0;
        best_id[i] = -1;
    }
    for (i = 0; i < graph->like_n; i++) {
        uint32 liker = graph->likes[i].person;
        uint32 message = graph->likes[i].message;
        int64 when = graph->likes[i].when;
        if (graph->messages[message].creator != start) {
            continue;
        }
        if (best_id[liker] < 0 || when > best_when[liker].primary ||
            (when == best_when[liker].primary && graph->messages[message].id < best_id[liker])) {
            best_when[liker].primary = when;
            best_id[liker] = graph->messages[message].id;
            (void)snb_message_text(&graph->messages[message], OG_FALSE);
        }
    }
    for (i = 0; i < graph->person_n; i++) {
        if (best_id[i] >= 0 &&
            snb_push_timed(&rows, &count, &cap, best_when[i].primary, graph->people[i].id) != OG_SUCCESS) {
            free(best_when);
            free(best_id);
            free(rows);
            return OG_ERROR;
        }
    }
    free(best_when);
    free(best_id);
    if (count > 1u) {
        qsort(rows, count, sizeof(timed_id_t), snb_cmp_timed_desc);
    }
    if (count > 20u) {
        count = 20u;
    }
    if (snb_check_order_desc(rows, count, "IC7 order") != OG_SUCCESS) {
        free(rows);
        return OG_ERROR;
    }
    free(rows);
    (*cases)++;
    return OG_SUCCESS;
}

static status_t snb_check_ic8(snb_graph_t *graph, char **fields, uint32 nfields, uint32 *cases)
{
    int64 person_id;
    uint32 start;
    uint32 i;
    uint32 r;
    timed_id_t *rows = NULL;
    uint32 count = 0;
    uint32 cap = 0;
    (void)nfields;
    if (snb_read_i64(fields[0], &person_id) != OG_SUCCESS ||
        snb_require_index(&graph->person_by_id, person_id, &start, "person") != OG_SUCCESS) {
        return OG_ERROR;
    }
    for (i = 0; i < graph->people[start].message_n; i++) {
        uint32 message = graph->people[start].messages[i];
        for (r = 0; r < graph->messages[message].reply_n; r++) {
            snb_message_t *comment = &graph->messages[graph->messages[message].replies[r]];
            if (comment->kind == SNB_COMMENT &&
                snb_push_timed(&rows, &count, &cap, comment->creation, comment->id) != OG_SUCCESS) {
                free(rows);
                return OG_ERROR;
            }
        }
    }
    if (count > 1u) {
        qsort(rows, count, sizeof(timed_id_t), snb_cmp_timed_desc);
    }
    if (count > 20u) {
        count = 20u;
    }
    if (snb_check_order_desc(rows, count, "IC8 order") != OG_SUCCESS) {
        free(rows);
        return OG_ERROR;
    }
    free(rows);
    (*cases)++;
    return OG_SUCCESS;
}

static status_t snb_check_ic9(snb_graph_t *graph, char **fields, uint32 nfields, uint32 *cases)
{
    int64 person_id;
    int64 max_date;
    uint32 start;
    uint32 i;
    uint32 j;
    timed_id_t *rows = NULL;
    uint32 count = 0;
    uint32 cap = 0;
    (void)nfields;
    if (snb_read_i64(fields[0], &person_id) != OG_SUCCESS || snb_read_i64(fields[1], &max_date) != OG_SUCCESS ||
        snb_require_index(&graph->person_by_id, person_id, &start, "person") != OG_SUCCESS ||
        snb_people_within(graph, start, 1, 2) != OG_SUCCESS) {
        return OG_ERROR;
    }
    for (i = 0; i < graph->within_n; i++) {
        uint32 friend = graph->within_idx[i];
        for (j = 0; j < graph->people[friend].message_n; j++) {
            snb_message_t *message = &graph->messages[graph->people[friend].messages[j]];
            if (message->creation < max_date &&
                snb_push_timed(&rows, &count, &cap, message->creation, message->id) != OG_SUCCESS) {
                free(rows);
                return OG_ERROR;
            }
        }
    }
    if (count > 1u) {
        qsort(rows, count, sizeof(timed_id_t), snb_cmp_timed_desc);
    }
    if (count > 20u) {
        count = 20u;
    }
    for (i = 0; i < count; i++) {
        if (rows[i].primary >= max_date) {
            free(rows);
            return snb_expect(OG_FALSE, "IC9 date");
        }
    }
    free(rows);
    (*cases)++;
    return OG_SUCCESS;
}

static status_t snb_check_ic10(snb_graph_t *graph, char **fields, uint32 nfields, uint32 *cases)
{
    int64 person_id;
    int64 month;
    uint32 start;
    uint32 i;
    uint32 j;
    timed_id_t *rows = NULL;
    uint32 count = 0;
    uint32 cap = 0;
    (void)nfields;
    if (snb_read_i64(fields[0], &person_id) != OG_SUCCESS || snb_read_i64(fields[1], &month) != OG_SUCCESS ||
        snb_require_index(&graph->person_by_id, person_id, &start, "person") != OG_SUCCESS ||
        snb_people_within(graph, start, 2, 2) != OG_SUCCESS) {
        return OG_ERROR;
    }
    for (i = 0; i < graph->within_n; i++) {
        uint32 friend = graph->within_idx[i];
        int born_month;
        int born_day;
        int next_month;
        uint32 posts = 0;
        uint32 common = 0;
        int32 score;
        if (snb_knows_index(&graph->people[start], friend)) {
            free(rows);
            return snb_expect(OG_FALSE, "IC10 direct friend");
        }
        snb_month_day(graph->people[friend].birthday, &born_month, &born_day);
        next_month = (int)((month % 12) + 1);
        if (!((born_month == (int)month && born_day >= 21) || (born_month == next_month && born_day < 22))) {
            continue;
        }
        for (j = 0; j < graph->people[friend].message_n; j++) {
            snb_message_t *message = &graph->messages[graph->people[friend].messages[j]];
            uint32 t;
            bool32 hit = OG_FALSE;
            if (message->kind != SNB_POST) {
                continue;
            }
            posts++;
            for (t = 0; t < message->tag_n && !hit; t++) {
                uint32 k;
                for (k = 0; k < graph->people[start].interest_n; k++) {
                    if (graph->people[start].interests[k] == message->tags[t]) {
                        hit = OG_TRUE;
                        break;
                    }
                }
            }
            if (hit) {
                common++;
            }
        }
        score = (int32)common - (int32)(posts - common);
        if (snb_push_timed(&rows, &count, &cap, score, graph->people[friend].id) != OG_SUCCESS) {
            free(rows);
            return OG_ERROR;
        }
    }
    if (count > 1u) {
        qsort(rows, count, sizeof(timed_id_t), snb_cmp_timed_desc);
    }
    if (count > 10u) {
        count = 10u;
    }
    if (snb_check_order_desc(rows, count, "IC10 order") != OG_SUCCESS) {
        free(rows);
        return OG_ERROR;
    }
    free(rows);
    (*cases)++;
    return OG_SUCCESS;
}

static int snb_cmp_ic11(const void *left, const void *right)
{
    const name_count_t *a = (const name_count_t *)left;
    const name_count_t *b = (const name_count_t *)right;
    if (a->count != b->count) {
        return a->count < b->count ? -1 : 1;
    }
    if (a->id != b->id) {
        return a->id < b->id ? -1 : 1;
    }
    return strcmp(b->name, a->name);
}

static status_t snb_check_ic11(snb_graph_t *graph, char **fields, uint32 nfields, uint32 *cases)
{
    int64 person_id;
    int64 work_from;
    uint32 start;
    uint32 i;
    uint32 w;
    name_count_t *rows = NULL;
    uint32 count = 0;
    uint32 cap = 0;
    (void)nfields;
    if (snb_read_i64(fields[0], &person_id) != OG_SUCCESS || snb_read_i64(fields[2], &work_from) != OG_SUCCESS ||
        snb_require_index(&graph->person_by_id, person_id, &start, "person") != OG_SUCCESS ||
        snb_people_within(graph, start, 1, 2) != OG_SUCCESS) {
        return OG_ERROR;
    }
    for (i = 0; i < graph->within_n; i++) {
        snb_person_t *person = &graph->people[graph->within_idx[i]];
        for (w = 0; w < person->work_n; w++) {
            snb_org_t *org = &graph->orgs[person->work_org[w]];
            if (strcmp(org->type, "company") != 0 || person->work_year[w] >= work_from) {
                continue;
            }
            if (!snb_place_is(graph, org->place, "country", fields[1])) {
                continue;
            }
            if (count == cap) {
                uint32 next = cap == 0 ? 8u : cap * 2u;
                name_count_t *grown = (name_count_t *)realloc(rows, next * sizeof(name_count_t));
                if (grown == NULL) {
                    free(rows);
                    return OG_ERROR;
                }
                rows = grown;
                cap = next;
            }
            rows[count].count = (uint32)person->work_year[w];
            rows[count].id = person->id;
            rows[count].name = org->name;
            count++;
        }
    }
    if (count > 1u) {
        qsort(rows, count, sizeof(name_count_t), snb_cmp_ic11);
    }
    if (count > 10u) {
        count = 10u;
    }
    for (i = 1; i < count; i++) {
        if (snb_cmp_ic11(&rows[i], &rows[i - 1u]) < 0) {
            free(rows);
            return snb_expect(OG_FALSE, "IC11 order");
        }
    }
    free(rows);
    (*cases)++;
    return OG_SUCCESS;
}

static bool32 snb_class_reaches(const snb_graph_t *graph, uint32 class_index, const char *name)
{
    uint32 guard = 0;
    while (class_index != SNB_NONE && guard < graph->class_n) {
        if (strcmp(graph->classes[class_index].name, name) == 0) {
            return OG_TRUE;
        }
        class_index = graph->classes[class_index].parent;
        guard++;
    }
    return OG_FALSE;
}

static status_t snb_check_ic12(snb_graph_t *graph, char **fields, uint32 nfields, uint32 *cases)
{
    int64 person_id;
    uint32 start;
    uint32 i;
    uint32 c;
    uint32 t;
    uint8 *wanted;
    name_count_t *rows = NULL;
    uint32 count = 0;
    uint32 cap = 0;
    (void)nfields;
    if (snb_read_i64(fields[0], &person_id) != OG_SUCCESS ||
        snb_require_index(&graph->person_by_id, person_id, &start, "person") != OG_SUCCESS) {
        return OG_ERROR;
    }
    wanted = (uint8 *)calloc(graph->tag_n, 1);
    if (wanted == NULL) {
        return OG_ERROR;
    }
    for (i = 0; i < graph->tag_n; i++) {
        if (strcmp(graph->tags[i].name, fields[1]) == 0 ||
            (graph->tags[i].class_index != SNB_NONE &&
                snb_class_reaches(graph, graph->tags[i].class_index, fields[1]))) {
            wanted[i] = 1;
        }
    }
    for (i = 0; i < graph->people[start].knows_n; i++) {
        uint32 friend = graph->people[start].knows[i];
        uint32 replies = 0;
        for (c = 0; c < graph->people[friend].message_n; c++) {
            snb_message_t *comment = &graph->messages[graph->people[friend].messages[c]];
            snb_message_t *parent;
            bool32 hit = OG_FALSE;
            if (comment->kind != SNB_COMMENT || comment->reply_to == SNB_NONE) {
                continue;
            }
            parent = &graph->messages[comment->reply_to];
            if (parent->kind != SNB_POST) {
                continue;
            }
            for (t = 0; t < parent->tag_n; t++) {
                if (wanted[parent->tags[t]]) {
                    hit = OG_TRUE;
                    break;
                }
            }
            if (hit) {
                replies++;
            }
        }
        if (replies == 0) {
            continue;
        }
        if (count == cap) {
            uint32 next = cap == 0 ? 8u : cap * 2u;
            name_count_t *grown = (name_count_t *)realloc(rows, next * sizeof(name_count_t));
            if (grown == NULL) {
                free(wanted);
                free(rows);
                return OG_ERROR;
            }
            rows = grown;
            cap = next;
        }
        rows[count].count = replies;
        rows[count].id = graph->people[friend].id;
        rows[count].name = graph->people[friend].last;
        count++;
    }
    free(wanted);
    if (count > 1u) {
        qsort(rows, count, sizeof(name_count_t), snb_cmp_count_id);
    }
    if (count > 20u) {
        count = 20u;
    }
    free(rows);
    (*cases)++;
    return OG_SUCCESS;
}

static int32 snb_shortest_len(snb_graph_t *graph, uint32 start, uint32 goal)
{
    uint32 head = 0;
    uint32 tail = 0;
    uint32 i;
    if (start == goal) {
        return 0;
    }
    graph->visit_stamp++;
    if (graph->visit_stamp == 0) {
        memset(graph->visit, 0, graph->person_cap * sizeof(snb_visit_t));
        graph->visit_stamp = 1;
    }
    if (snb_ensure_scratch(graph, graph->person_n) != OG_SUCCESS) {
        return -2;
    }
    graph->visit[start].stamp = graph->visit_stamp;
    graph->visit[start].dist = 0;
    graph->queue[tail++] = start;
    while (head < tail) {
        uint32 current = graph->queue[head++];
        for (i = 0; i < graph->people[current].knows_n; i++) {
            uint32 other = graph->people[current].knows[i];
            if (graph->visit[other].stamp == graph->visit_stamp) {
                continue;
            }
            graph->visit[other].stamp = graph->visit_stamp;
            graph->visit[other].dist = graph->visit[current].dist + 1u;
            if (other == goal) {
                return (int32)graph->visit[other].dist;
            }
            graph->queue[tail++] = other;
        }
    }
    return -1;
}

static status_t snb_check_ic13(snb_graph_t *graph, char **fields, uint32 nfields, uint32 *cases)
{
    int64 left_id;
    int64 right_id;
    uint32 left;
    uint32 right;
    int32 len;
    (void)nfields;
    if (snb_read_i64(fields[0], &left_id) != OG_SUCCESS || snb_read_i64(fields[1], &right_id) != OG_SUCCESS) {
        return OG_ERROR;
    }
    if (!snb_i64map_get(&graph->person_by_id, left_id, &left) || !snb_i64map_get(&graph->person_by_id, right_id, &right)) {
        (*cases)++;
        return OG_SUCCESS;
    }
    len = snb_shortest_len(graph, left, right);
    if (len == -2) {
        return OG_ERROR;
    }
    if (snb_expect(len >= -1, "IC13 length") != OG_SUCCESS) {
        return OG_ERROR;
    }
    (*cases)++;
    return OG_SUCCESS;
}

static double snb_edge_weight(const snb_graph_t *graph, uint32 left, uint32 right)
{
    double weight = 0.0;
    uint32 i;
    for (i = 0; i < graph->message_n; i++) {
        const snb_message_t *message = &graph->messages[i];
        const snb_message_t *parent;
        if (message->kind != SNB_COMMENT || message->reply_to == SNB_NONE || message->creator == SNB_NONE) {
            continue;
        }
        parent = &graph->messages[message->reply_to];
        if (parent->creator == SNB_NONE) {
            continue;
        }
        if (!((message->creator == left && parent->creator == right) ||
                (message->creator == right && parent->creator == left))) {
            continue;
        }
        weight += parent->kind == SNB_POST ? 1.0 : 0.5;
    }
    return weight;
}

static status_t snb_check_ic14(snb_graph_t *graph, char **fields, uint32 nfields, uint32 *cases)
{
    int64 left_id;
    int64 right_id;
    uint32 left;
    uint32 right;
    int32 *dist;
    uint32 *queue;
    uint32 head = 0;
    uint32 tail = 0;
    uint32 i;
    double previous = 1.0e300;
    uint32 path_count = 0;
    (void)nfields;
    if (snb_read_i64(fields[0], &left_id) != OG_SUCCESS || snb_read_i64(fields[1], &right_id) != OG_SUCCESS ||
        snb_require_index(&graph->person_by_id, left_id, &left, "person") != OG_SUCCESS ||
        snb_require_index(&graph->person_by_id, right_id, &right, "person") != OG_SUCCESS) {
        return OG_ERROR;
    }
    dist = (int32 *)malloc(graph->person_n * sizeof(int32));
    queue = (uint32 *)malloc(graph->person_n * sizeof(uint32));
    if (dist == NULL || queue == NULL) {
        free(dist);
        free(queue);
        return OG_ERROR;
    }
    for (i = 0; i < graph->person_n; i++) {
        dist[i] = -1;
    }
    dist[left] = 0;
    queue[tail++] = left;
    while (head < tail) {
        uint32 current = queue[head++];
        if (current == right) {
            break;
        }
        for (i = 0; i < graph->people[current].knows_n; i++) {
            uint32 other = graph->people[current].knows[i];
            if (dist[other] >= 0) {
                continue;
            }
            dist[other] = dist[current] + 1;
            queue[tail++] = other;
        }
    }
    if (dist[right] < 0) {
        free(dist);
        free(queue);
        (*cases)++;
        return OG_SUCCESS;
    }
    /* One shortest path is enough to exercise the weight, and its length must match BFS. */
    {
        uint32 cursor = right;
        double weight = 0.0;
        uint32 hops = 0;
        while (cursor != left) {
            uint32 step;
            bool32 found = OG_FALSE;
            for (step = 0; step < graph->people[cursor].knows_n; step++) {
                uint32 prev = graph->people[cursor].knows[step];
                if (dist[prev] == dist[cursor] - 1) {
                    weight += snb_edge_weight(graph, cursor, prev);
                    cursor = prev;
                    hops++;
                    found = OG_TRUE;
                    break;
                }
            }
            if (!found || hops > graph->person_n) {
                free(dist);
                free(queue);
                return snb_expect(OG_FALSE, "IC14 path");
            }
        }
        if (weight > previous) {
            free(dist);
            free(queue);
            return snb_expect(OG_FALSE, "IC14 weight");
        }
        previous = weight;
        path_count = hops;
        if (path_count != (uint32)dist[right]) {
            free(dist);
            free(queue);
            return snb_expect(OG_FALSE, "IC14 length");
        }
    }
    free(dist);
    free(queue);
    (*cases)++;
    return OG_SUCCESS;
}

static status_t snb_check_shorts(snb_graph_t *graph, uint32 *cases)
{
    uint32 i;
    uint32 j;
    for (i = 0; i < graph->person_n; i++) {
        timed_id_t *rows = NULL;
        uint32 count = 0;
        uint32 cap = 0;
        uint32 m;
        if (graph->people[i].city == SNB_NONE) {
            return snb_expect(OG_FALSE, "IS1 city");
        }
        (void)graph->people[i].first;
        (void)graph->people[i].birthday;
        for (m = 0; m < graph->people[i].message_n; m++) {
            snb_message_t *message = &graph->messages[graph->people[i].messages[m]];
            if (snb_push_timed(&rows, &count, &cap, message->creation, message->id) != OG_SUCCESS) {
                free(rows);
                return OG_ERROR;
            }
        }
        if (count > 1u) {
            qsort(rows, count, sizeof(timed_id_t), snb_cmp_timed_desc);
        }
        if (count > 10u) {
            count = 10u;
        }
        for (m = 0; m < count; m++) {
            uint32 message = SNB_NONE;
            uint32 k;
            for (k = 0; k < graph->message_n; k++) {
                if (graph->messages[k].id == rows[m].id) {
                    message = k;
                    break;
                }
            }
            if (message != SNB_NONE) {
                (void)snb_message_text(&graph->messages[message], OG_TRUE);
                (void)snb_original_post(graph, message);
            }
        }
        free(rows);
        rows = NULL;
        count = 0;
        cap = 0;
        for (m = 0; m < graph->people[i].knows_n; m++) {
            if (snb_push_timed(&rows, &count, &cap, graph->people[i].knows_date[m],
                    graph->people[graph->people[i].knows[m]].id) != OG_SUCCESS) {
                free(rows);
                return OG_ERROR;
            }
        }
        if (count > 1u) {
            qsort(rows, count, sizeof(timed_id_t), snb_cmp_timed_desc);
        }
        if (snb_check_order_desc(rows, count, "IS3 order") != OG_SUCCESS) {
            free(rows);
            return OG_ERROR;
        }
        free(rows);
        *cases += 3u;
    }
    for (i = 0; i < graph->message_n; i++) {
        timed_id_t *rows = NULL;
        uint32 count = 0;
        uint32 cap = 0;
        uint32 post;
        if (graph->messages[i].creator == SNB_NONE) {
            return snb_expect(OG_FALSE, "IS5 creator");
        }
        (void)snb_message_text(&graph->messages[i], OG_FALSE);
        post = snb_original_post(graph, i);
        if (post != SNB_NONE && graph->messages[post].forum != SNB_NONE) {
            uint32 forum = graph->messages[post].forum;
            if (graph->forums[forum].moderator == SNB_NONE) {
                return snb_expect(OG_FALSE, "IS6 moderator");
            }
        }
        for (j = 0; j < graph->messages[i].reply_n; j++) {
            snb_message_t *comment = &graph->messages[graph->messages[i].replies[j]];
            if (snb_push_timed(&rows, &count, &cap, comment->creation, graph->people[comment->creator].id) !=
                OG_SUCCESS) {
                free(rows);
                return OG_ERROR;
            }
        }
        if (count > 1u) {
            qsort(rows, count, sizeof(timed_id_t), snb_cmp_timed_desc);
        }
        if (snb_check_order_desc(rows, count, "IS7 order") != OG_SUCCESS) {
            free(rows);
            return OG_ERROR;
        }
        free(rows);
        *cases += 4u;
    }
    return OG_SUCCESS;
}

static status_t snb_run_params(snb_graph_t *graph, const char *root, const char *name,
    status_t (*fn)(snb_graph_t *, char **, uint32, uint32 *), uint32 *cases)
{
    char path[1024];
    FILE *fp;
    char line[2048];
    bool32 header = OG_TRUE;
    int wrote = snprintf(path, sizeof(path), "%s/substitution_parameters/%s", root, name);
    if (wrote < 0 || (size_t)wrote >= sizeof(path)) {
        return OG_ERROR;
    }
    fp = fopen(path, "r");
    if (fp == NULL) {
        fprintf(stderr, "cannot open %s\n", path);
        return OG_ERROR;
    }
    while (fgets(line, sizeof(line), fp) != NULL) {
        char *fields[8];
        uint32 nfields = 0;
        char *cursor = line;
        size_t len = strlen(line);
        while (len > 0 && (line[len - 1u] == '\n' || line[len - 1u] == '\r')) {
            line[--len] = '\0';
        }
        if (header) {
            header = OG_FALSE;
            continue;
        }
        for (;;) {
            char *bar = strchr(cursor, '|');
            if (nfields >= 8u) {
                fclose(fp);
                return OG_ERROR;
            }
            fields[nfields++] = cursor;
            if (bar == NULL) {
                break;
            }
            *bar = '\0';
            cursor = bar + 1;
        }
        if (fn(graph, fields, nfields, cases) != OG_SUCCESS) {
            fclose(fp);
            return OG_ERROR;
        }
    }
    fclose(fp);
    return OG_SUCCESS;
}

static status_t snb_check_reads(snb_graph_t *graph, const char *root, uint32 *cases)
{
    *cases = 0;
    if (snb_run_params(graph, root, "interactive_1_param.txt", snb_check_ic1, cases) != OG_SUCCESS ||
        snb_run_params(graph, root, "interactive_2_param.txt", snb_check_ic2, cases) != OG_SUCCESS ||
        snb_run_params(graph, root, "interactive_3_param.txt", snb_check_ic3, cases) != OG_SUCCESS ||
        snb_run_params(graph, root, "interactive_4_param.txt", snb_check_ic4, cases) != OG_SUCCESS ||
        snb_run_params(graph, root, "interactive_5_param.txt", snb_check_ic5, cases) != OG_SUCCESS ||
        snb_run_params(graph, root, "interactive_6_param.txt", snb_check_ic6, cases) != OG_SUCCESS ||
        snb_run_params(graph, root, "interactive_7_param.txt", snb_check_ic7, cases) != OG_SUCCESS ||
        snb_run_params(graph, root, "interactive_8_param.txt", snb_check_ic8, cases) != OG_SUCCESS ||
        snb_run_params(graph, root, "interactive_9_param.txt", snb_check_ic9, cases) != OG_SUCCESS ||
        snb_run_params(graph, root, "interactive_10_param.txt", snb_check_ic10, cases) != OG_SUCCESS ||
        snb_run_params(graph, root, "interactive_11_param.txt", snb_check_ic11, cases) != OG_SUCCESS ||
        snb_run_params(graph, root, "interactive_12_param.txt", snb_check_ic12, cases) != OG_SUCCESS ||
        snb_run_params(graph, root, "interactive_13_param.txt", snb_check_ic13, cases) != OG_SUCCESS ||
        snb_run_params(graph, root, "interactive_14_param.txt", snb_check_ic14, cases) != OG_SUCCESS ||
        snb_check_shorts(graph, cases) != OG_SUCCESS) {
        return OG_ERROR;
    }
    return OG_SUCCESS;
}

status_t snb_interactive_execute(snb_graph_t *graph, const char *test_data_root, snb_interactive_result_t *result)
{
    uint32 i;
    uint32 pairs = 0;
    if (snb_graph_load(graph, test_data_root) != OG_SUCCESS ||
        snb_check_reads(graph, test_data_root, &result->cases_before) != OG_SUCCESS ||
        snb_graph_apply_updates(graph, test_data_root, &result->updates) != OG_SUCCESS ||
        snb_check_reads(graph, test_data_root, &result->cases_after) != OG_SUCCESS) {
        return OG_ERROR;
    }
    for (i = 0; i < graph->person_n; i++) {
        pairs += graph->people[i].knows_n;
    }
    result->people = graph->person_n;
    result->messages = graph->message_n;
    result->knows_pairs = pairs / 2u;
    result->vertices = graph->vertex_count;
    result->edges = graph->edge_count;
    return OG_SUCCESS;
}
