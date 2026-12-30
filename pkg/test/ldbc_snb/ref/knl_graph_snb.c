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
 * knl_graph_snb.c
 *
 *
 * IDENTIFICATION
 * test/ldbc_snb/ref/knl_graph_snb.c
 *
 * -------------------------------------------------------------------------
 */
#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "knl_graph_snb_priv.h"
#include <errno.h>
#include <stdio.h>
#include <string.h>

#define SNB_LINE_MAX 8192

static uint32 snb_hash_i64(int64 key)
{
    uint64 mixed = (uint64)key;
    mixed ^= mixed >> 30;
    mixed *= 0xbf58476d1ce4e5b9ULL;
    mixed ^= mixed >> 27;
    mixed *= 0x94d049bb133111ebULL;
    mixed ^= mixed >> 31;
    return (uint32)mixed;
}

void snb_i64map_free(snb_i64map_t *map)
{
    free(map->slots);
    map->slots = NULL;
    map->cap = 0;
    map->count = 0;
}

static status_t snb_i64map_grow(snb_i64map_t *map)
{
    uint32 cap = map->cap == 0 ? 16u : map->cap * 2u;
    snb_i64_slot_t *slots = (snb_i64_slot_t *)calloc(cap, sizeof(snb_i64_slot_t));
    uint32 mask;
    uint32 i;
    if (slots == NULL) {
        return OG_ERROR;
    }
    mask = cap - 1u;
    for (i = 0; i < map->cap; i++) {
        uint32 slot;
        if (!map->slots[i].used) {
            continue;
        }
        slot = snb_hash_i64(map->slots[i].key) & mask;
        while (slots[slot].used) {
            slot = (slot + 1u) & mask;
        }
        slots[slot] = map->slots[i];
    }
    free(map->slots);
    map->slots = slots;
    map->cap = cap;
    return OG_SUCCESS;
}

status_t snb_i64map_put(snb_i64map_t *map, int64 key, uint32 value)
{
    uint32 mask;
    uint32 slot;
    if (map->cap == 0 || map->count * 10u >= map->cap * 7u) {
        if (snb_i64map_grow(map) != OG_SUCCESS) {
            return OG_ERROR;
        }
    }
    mask = map->cap - 1u;
    slot = snb_hash_i64(key) & mask;
    while (map->slots[slot].used) {
        if (map->slots[slot].key == key) {
            map->slots[slot].value = value;
            return OG_SUCCESS;
        }
        slot = (slot + 1u) & mask;
    }
    map->slots[slot].used = 1;
    map->slots[slot].key = key;
    map->slots[slot].value = value;
    map->count++;
    return OG_SUCCESS;
}

bool32 snb_i64map_get(const snb_i64map_t *map, int64 key, uint32 *value)
{
    uint32 mask;
    uint32 slot;
    uint32 start;
    if (map->cap == 0) {
        return OG_FALSE;
    }
    mask = map->cap - 1u;
    start = snb_hash_i64(key) & mask;
    slot = start;
    do {
        if (!map->slots[slot].used) {
            return OG_FALSE;
        }
        if (map->slots[slot].key == key) {
            *value = map->slots[slot].value;
            return OG_TRUE;
        }
        slot = (slot + 1u) & mask;
    } while (slot != start);
    return OG_FALSE;
}

status_t snb_require_index(const snb_i64map_t *map, int64 id, uint32 *out, const char *what)
{
    if (!snb_i64map_get(map, id, out)) {
        fprintf(stderr, "missing %s %lld\n", what, (long long)id);
        return OG_ERROR;
    }
    return OG_SUCCESS;
}

char *snb_arena_str(snb_graph_t *graph, const char *text)
{
    size_t len = strlen(text) + 1u;
    snb_arena_block_t *block = graph->arena;
    char *out;
    if (block == NULL || block->cap - block->used < len) {
        size_t cap = len < (1u << 20) ? (1u << 20) : len;
        block = (snb_arena_block_t *)malloc(sizeof(snb_arena_block_t) + cap);
        if (block == NULL) {
            return NULL;
        }
        block->next = graph->arena;
        block->used = 0;
        block->cap = cap;
        graph->arena = block;
    }
    out = block->data + block->used;
    memcpy(out, text, len);
    block->used += len;
    return out;
}

char *snb_arena_optional(snb_graph_t *graph, const char *text)
{
    if (text == NULL || text[0] == '\0') {
        return NULL;
    }
    return snb_arena_str(graph, text);
}

status_t snb_add_vertex(snb_graph_t *graph, int64 external_id)
{
    uint16 part = (uint16)((uint64)external_id % SNB_PARTITIONS);
    uint32 sequence = graph->id_seq[part]++;
    graph_vid_t vid;
    if (graph_make_vid(part, sequence, 1, &vid) != OG_SUCCESS) {
        return OG_ERROR;
    }
    graph->vertex_count++;
    (void)vid;
    return OG_SUCCESS;
}

status_t snb_add_edge(snb_graph_t *graph, int64 external_src)
{
    uint16 part = (uint16)((uint64)external_src % SNB_PARTITIONS);
    uint8 slot = graph->edge_slot;
    graph_eid_t eid;
    if (graph_make_eid(&graph->layout, part, graph->edge_page, slot, 1, &eid) != OG_SUCCESS) {
        return OG_ERROR;
    }
    if (slot == 255u) {
        graph->edge_slot = 0;
        graph->edge_page++;
    } else {
        graph->edge_slot = (uint8)(slot + 1u);
    }
    graph->edge_count++;
    (void)eid;
    return OG_SUCCESS;
}

static status_t snb_parse_i64(const char *text, int64 *out)
{
    char *end = NULL;
    long long value;
    errno = 0;
    value = strtoll(text, &end, 10);
    if (end == text || *end != '\0' || errno != 0) {
        return OG_ERROR;
    }
    *out = (int64)value;
    return OG_SUCCESS;
}

static status_t snb_scan_csv(snb_graph_t *graph, const char *path,
    status_t (*fn)(snb_graph_t *, char **, uint32))
{
    FILE *fp = fopen(path, "r");
    char *line;
    uint32 row = 0;
    status_t status = OG_SUCCESS;
    if (fp == NULL) {
        fprintf(stderr, "cannot open %s\n", path);
        return OG_ERROR;
    }
    line = (char *)malloc(SNB_LINE_MAX);
    if (line == NULL) {
        fclose(fp);
        return OG_ERROR;
    }
    while (fgets(line, SNB_LINE_MAX, fp) != NULL) {
        size_t len = strlen(line);
        char *fields[64];
        uint32 nfields = 0;
        char *cursor;
        if (len > 0 && line[len - 1u] != '\n' && !feof(fp)) {
            fprintf(stderr, "line too long in %s\n", path);
            status = OG_ERROR;
            break;
        }
        while (len > 0 && (line[len - 1u] == '\n' || line[len - 1u] == '\r')) {
            line[--len] = '\0';
        }
        if (row++ == 0) {
            continue;
        }
        cursor = line;
        for (;;) {
            char *bar;
            if (nfields >= 64u) {
                status = OG_ERROR;
                break;
            }
            fields[nfields++] = cursor;
            bar = strchr(cursor, '|');
            if (bar == NULL) {
                break;
            }
            *bar = '\0';
            cursor = bar + 1;
        }
        if (status != OG_SUCCESS || fn(graph, fields, nfields) != OG_SUCCESS) {
            status = OG_ERROR;
            break;
        }
    }
    free(line);
    fclose(fp);
    return status;
}

static status_t snb_path(char *out, size_t out_len, const char *root, const char *dir, const char *name)
{
    int wrote = snprintf(out, out_len, "%s/%s/%s", root, dir, name);
    if (wrote < 0 || (size_t)wrote >= out_len) {
        return OG_ERROR;
    }
    return OG_SUCCESS;
}

static status_t snb_push_u32(uint32 **items, uint32 *count, uint32 *cap, uint32 value)
{
    if (*count == *cap) {
        uint32 next = *cap == 0 ? 4u : *cap * 2u;
        uint32 *grown = (uint32 *)realloc(*items, next * sizeof(uint32));
        if (grown == NULL) {
            return OG_ERROR;
        }
        *items = grown;
        *cap = next;
    }
    (*items)[(*count)++] = value;
    return OG_SUCCESS;
}

static status_t snb_ensure_people(snb_graph_t *graph)
{
    uint32 cap = graph->person_cap == 0 ? 16u : graph->person_cap * 2u;
    snb_person_t *people;
    snb_visit_t *visit;
    if (graph->person_n < graph->person_cap) {
        return OG_SUCCESS;
    }
    people = (snb_person_t *)realloc(graph->people, cap * sizeof(snb_person_t));
    if (people == NULL) {
        return OG_ERROR;
    }
    graph->people = people;
    visit = (snb_visit_t *)realloc(graph->visit, cap * sizeof(snb_visit_t));
    if (visit == NULL) {
        return OG_ERROR;
    }
    memset(visit + graph->person_cap, 0, (cap - graph->person_cap) * sizeof(snb_visit_t));
    graph->visit = visit;
    graph->person_cap = cap;
    return OG_SUCCESS;
}

static status_t snb_push_ptr(void ***items, uint32 *count, uint32 *cap, void *value)
{
    if (*count == *cap) {
        uint32 next = *cap == 0 ? 4u : *cap * 2u;
        void **grown = (void **)realloc(*items, next * sizeof(void *));
        if (grown == NULL) {
            return OG_ERROR;
        }
        *items = grown;
        *cap = next;
    }
    (*items)[(*count)++] = value;
    return OG_SUCCESS;
}

static status_t snb_push_strings(snb_graph_t *graph, const char *text, char ***items, uint32 *count, uint32 *cap)
{
    char *copy;
    char *cursor;
    if (text[0] == '\0') {
        return OG_SUCCESS;
    }
    copy = (char *)malloc(strlen(text) + 1u);
    if (copy == NULL) {
        return OG_ERROR;
    }
    strcpy(copy, text);
    cursor = copy;
    for (;;) {
        char *semi = strchr(cursor, ';');
        char *owned;
        if (semi != NULL) {
            *semi = '\0';
        }
        owned = snb_arena_str(graph, cursor);
        if (owned == NULL || snb_push_ptr((void ***)items, count, cap, owned) != OG_SUCCESS) {
            free(copy);
            return OG_ERROR;
        }
        if (semi == NULL) {
            break;
        }
        cursor = semi + 1;
    }
    free(copy);
    return OG_SUCCESS;
}

static status_t snb_push_ids(snb_graph_t *graph, const char *text, const snb_i64map_t *map,
    uint32 **items, uint32 *count, uint32 *cap, const char *what)
{
    char *copy;
    (void)graph;
    char *cursor;
    if (text[0] == '\0') {
        return OG_SUCCESS;
    }
    copy = (char *)malloc(strlen(text) + 1u);
    if (copy == NULL) {
        return OG_ERROR;
    }
    strcpy(copy, text);
    cursor = copy;
    for (;;) {
        char *semi = strchr(cursor, ';');
        int64 id;
        uint32 index;
        if (semi != NULL) {
            *semi = '\0';
        }
        if (snb_parse_i64(cursor, &id) != OG_SUCCESS ||
            snb_require_index(map, id, &index, what) != OG_SUCCESS ||
            snb_push_u32(items, count, cap, index) != OG_SUCCESS) {
            free(copy);
            return OG_ERROR;
        }
        if (semi == NULL) {
            break;
        }
        cursor = semi + 1;
    }
    free(copy);
    return OG_SUCCESS;
}

static status_t snb_push_pairs(snb_graph_t *graph, const char *text, uint32 **orgs, int32 **years,
    uint32 *count, uint32 *cap)
{
    char *copy;
    char *cursor;
    (void)graph;
    if (text[0] == '\0') {
        return OG_SUCCESS;
    }
    copy = (char *)malloc(strlen(text) + 1u);
    if (copy == NULL) {
        return OG_ERROR;
    }
    strcpy(copy, text);
    cursor = copy;
    for (;;) {
        char *semi = strchr(cursor, ';');
        char *comma;
        int64 org_id;
        int64 year;
        uint32 org_index;
        uint32 next;
        uint32 *grown_orgs;
        int32 *grown_years;
        if (semi != NULL) {
            *semi = '\0';
        }
        comma = strchr(cursor, ',');
        if (comma == NULL) {
            free(copy);
            return OG_ERROR;
        }
        *comma = '\0';
        if (snb_parse_i64(cursor, &org_id) != OG_SUCCESS || snb_parse_i64(comma + 1, &year) != OG_SUCCESS ||
            snb_require_index(&graph->org_by_id, org_id, &org_index, "organisation") != OG_SUCCESS) {
            free(copy);
            return OG_ERROR;
        }
        if (*count == *cap) {
            next = *cap == 0 ? 4u : *cap * 2u;
            grown_orgs = (uint32 *)realloc(*orgs, next * sizeof(uint32));
            if (grown_orgs == NULL) {
                free(copy);
                return OG_ERROR;
            }
            *orgs = grown_orgs;
            grown_years = (int32 *)realloc(*years, next * sizeof(int32));
            if (grown_years == NULL) {
                free(copy);
                return OG_ERROR;
            }
            *years = grown_years;
            *cap = next;
        }
        (*orgs)[*count] = org_index;
        (*years)[*count] = (int32)year;
        (*count)++;
        if (semi == NULL) {
            break;
        }
        cursor = semi + 1;
    }
    free(copy);
    return OG_SUCCESS;
}

static bool32 snb_person_knows(const snb_person_t *person, uint32 other)
{
    uint32 i;
    for (i = 0; i < person->knows_n; i++) {
        if (person->knows[i] == other) {
            return OG_TRUE;
        }
    }
    return OG_FALSE;
}

static status_t snb_push_knows(snb_person_t *person, uint32 other, int64 created)
{
    if (person->knows_n == person->knows_cap) {
        uint32 next = person->knows_cap == 0 ? 4u : person->knows_cap * 2u;
        uint32 *ids = (uint32 *)realloc(person->knows, next * sizeof(uint32));
        int64 *dates;
        if (ids == NULL) {
            return OG_ERROR;
        }
        person->knows = ids;
        dates = (int64 *)realloc(person->knows_date, next * sizeof(int64));
        if (dates == NULL) {
            return OG_ERROR;
        }
        person->knows_date = dates;
        person->knows_cap = next;
    }
    person->knows[person->knows_n] = other;
    person->knows_date[person->knows_n] = created;
    person->knows_n++;
    return OG_SUCCESS;
}

static status_t snb_knows_link(snb_graph_t *graph, uint32 left, uint32 right, int64 created)
{
    snb_person_t *a = &graph->people[left];
    snb_person_t *b = &graph->people[right];
    if (snb_person_knows(a, right)) {
        return OG_SUCCESS;
    }
    if (snb_push_knows(a, right, created) != OG_SUCCESS || snb_push_knows(b, left, created) != OG_SUCCESS) {
        return OG_ERROR;
    }
    return snb_add_edge(graph, a->id);
}

static status_t snb_on_place(snb_graph_t *graph, char **fields, uint32 nfields)
{
    snb_place_t *place;
    int64 id;
    uint32 cap;
    (void)nfields;
    if (snb_parse_i64(fields[0], &id) != OG_SUCCESS || snb_add_vertex(graph, id) != OG_SUCCESS) {
        return OG_ERROR;
    }
    if (graph->place_n == graph->place_cap) {
        cap = graph->place_cap == 0 ? 16u : graph->place_cap * 2u;
        place = (snb_place_t *)realloc(graph->places, cap * sizeof(snb_place_t));
        if (place == NULL) {
            return OG_ERROR;
        }
        graph->places = place;
        graph->place_cap = cap;
    }
    place = &graph->places[graph->place_n];
    memset(place, 0, sizeof(*place));
    place->id = id;
    place->name = snb_arena_str(graph, fields[1]);
    place->type = snb_arena_str(graph, fields[3]);
    place->parent = SNB_NONE;
    if (place->name == NULL || place->type == NULL ||
        snb_i64map_put(&graph->place_by_id, id, graph->place_n) != OG_SUCCESS) {
        return OG_ERROR;
    }
    graph->place_n++;
    return OG_SUCCESS;
}

static status_t snb_on_place_part(snb_graph_t *graph, char **fields, uint32 nfields)
{
    int64 child_id;
    int64 parent_id;
    uint32 child;
    uint32 parent;
    (void)nfields;
    if (snb_parse_i64(fields[0], &child_id) != OG_SUCCESS || snb_parse_i64(fields[1], &parent_id) != OG_SUCCESS ||
        snb_require_index(&graph->place_by_id, child_id, &child, "place") != OG_SUCCESS ||
        snb_require_index(&graph->place_by_id, parent_id, &parent, "place") != OG_SUCCESS) {
        return OG_ERROR;
    }
    graph->places[child].parent = parent;
    return snb_add_edge(graph, child_id);
}

static status_t snb_on_org(snb_graph_t *graph, char **fields, uint32 nfields)
{
    snb_org_t *org;
    int64 id;
    uint32 cap;
    (void)nfields;
    if (snb_parse_i64(fields[0], &id) != OG_SUCCESS || snb_add_vertex(graph, id) != OG_SUCCESS) {
        return OG_ERROR;
    }
    if (graph->org_n == graph->org_cap) {
        cap = graph->org_cap == 0 ? 16u : graph->org_cap * 2u;
        org = (snb_org_t *)realloc(graph->orgs, cap * sizeof(snb_org_t));
        if (org == NULL) {
            return OG_ERROR;
        }
        graph->orgs = org;
        graph->org_cap = cap;
    }
    org = &graph->orgs[graph->org_n];
    memset(org, 0, sizeof(*org));
    org->id = id;
    org->type = snb_arena_str(graph, fields[1]);
    org->name = snb_arena_str(graph, fields[2]);
    org->place = SNB_NONE;
    if (org->type == NULL || org->name == NULL || snb_i64map_put(&graph->org_by_id, id, graph->org_n) != OG_SUCCESS) {
        return OG_ERROR;
    }
    graph->org_n++;
    return OG_SUCCESS;
}

static status_t snb_on_org_place(snb_graph_t *graph, char **fields, uint32 nfields)
{
    int64 org_id;
    int64 place_id;
    uint32 org;
    uint32 place;
    (void)nfields;
    if (snb_parse_i64(fields[0], &org_id) != OG_SUCCESS || snb_parse_i64(fields[1], &place_id) != OG_SUCCESS ||
        snb_require_index(&graph->org_by_id, org_id, &org, "organisation") != OG_SUCCESS ||
        snb_require_index(&graph->place_by_id, place_id, &place, "place") != OG_SUCCESS) {
        return OG_ERROR;
    }
    graph->orgs[org].place = place;
    return snb_add_edge(graph, org_id);
}

static status_t snb_on_class(snb_graph_t *graph, char **fields, uint32 nfields)
{
    snb_tagclass_t *tagclass;
    int64 id;
    uint32 cap;
    (void)nfields;
    if (snb_parse_i64(fields[0], &id) != OG_SUCCESS || snb_add_vertex(graph, id) != OG_SUCCESS) {
        return OG_ERROR;
    }
    if (graph->class_n == graph->class_cap) {
        cap = graph->class_cap == 0 ? 16u : graph->class_cap * 2u;
        tagclass = (snb_tagclass_t *)realloc(graph->classes, cap * sizeof(snb_tagclass_t));
        if (tagclass == NULL) {
            return OG_ERROR;
        }
        graph->classes = tagclass;
        graph->class_cap = cap;
    }
    tagclass = &graph->classes[graph->class_n];
    memset(tagclass, 0, sizeof(*tagclass));
    tagclass->id = id;
    tagclass->name = snb_arena_str(graph, fields[1]);
    tagclass->parent = SNB_NONE;
    if (tagclass->name == NULL || snb_i64map_put(&graph->class_by_id, id, graph->class_n) != OG_SUCCESS) {
        return OG_ERROR;
    }
    graph->class_n++;
    return OG_SUCCESS;
}

static status_t snb_on_subclass(snb_graph_t *graph, char **fields, uint32 nfields)
{
    int64 child_id;
    int64 parent_id;
    uint32 child;
    uint32 parent;
    (void)nfields;
    if (snb_parse_i64(fields[0], &child_id) != OG_SUCCESS || snb_parse_i64(fields[1], &parent_id) != OG_SUCCESS ||
        snb_require_index(&graph->class_by_id, child_id, &child, "tagclass") != OG_SUCCESS ||
        snb_require_index(&graph->class_by_id, parent_id, &parent, "tagclass") != OG_SUCCESS) {
        return OG_ERROR;
    }
    graph->classes[child].parent = parent;
    return snb_add_edge(graph, child_id);
}

static status_t snb_on_tag(snb_graph_t *graph, char **fields, uint32 nfields)
{
    snb_tag_t *tag;
    int64 id;
    uint32 cap;
    (void)nfields;
    if (snb_parse_i64(fields[0], &id) != OG_SUCCESS || snb_add_vertex(graph, id) != OG_SUCCESS) {
        return OG_ERROR;
    }
    if (graph->tag_n == graph->tag_cap) {
        cap = graph->tag_cap == 0 ? 16u : graph->tag_cap * 2u;
        tag = (snb_tag_t *)realloc(graph->tags, cap * sizeof(snb_tag_t));
        if (tag == NULL) {
            return OG_ERROR;
        }
        graph->tags = tag;
        graph->tag_cap = cap;
    }
    tag = &graph->tags[graph->tag_n];
    memset(tag, 0, sizeof(*tag));
    tag->id = id;
    tag->name = snb_arena_str(graph, fields[1]);
    tag->class_index = SNB_NONE;
    if (tag->name == NULL || snb_i64map_put(&graph->tag_by_id, id, graph->tag_n) != OG_SUCCESS) {
        return OG_ERROR;
    }
    graph->tag_n++;
    return OG_SUCCESS;
}

static status_t snb_on_tag_type(snb_graph_t *graph, char **fields, uint32 nfields)
{
    int64 tag_id;
    int64 class_id;
    uint32 tag;
    uint32 tagclass;
    (void)nfields;
    if (snb_parse_i64(fields[0], &tag_id) != OG_SUCCESS || snb_parse_i64(fields[1], &class_id) != OG_SUCCESS ||
        snb_require_index(&graph->tag_by_id, tag_id, &tag, "tag") != OG_SUCCESS ||
        snb_require_index(&graph->class_by_id, class_id, &tagclass, "tagclass") != OG_SUCCESS) {
        return OG_ERROR;
    }
    graph->tags[tag].class_index = tagclass;
    return snb_add_edge(graph, tag_id);
}

static status_t snb_on_person(snb_graph_t *graph, char **fields, uint32 nfields)
{
    snb_person_t *person;
    int64 id;
    (void)nfields;
    if (snb_parse_i64(fields[0], &id) != OG_SUCCESS || snb_add_vertex(graph, id) != OG_SUCCESS ||
        snb_ensure_people(graph) != OG_SUCCESS) {
        return OG_ERROR;
    }
    person = &graph->people[graph->person_n];
    memset(person, 0, sizeof(*person));
    person->id = id;
    person->first = snb_arena_str(graph, fields[1]);
    person->last = snb_arena_str(graph, fields[2]);
    person->gender = snb_arena_str(graph, fields[3]);
    person->ip = snb_arena_str(graph, fields[6]);
    person->browser = snb_arena_str(graph, fields[7]);
    person->city = SNB_NONE;
    if (person->first == NULL || person->last == NULL || person->gender == NULL || person->ip == NULL ||
        person->browser == NULL || snb_parse_i64(fields[4], &person->birthday) != OG_SUCCESS ||
        snb_parse_i64(fields[5], &person->creation) != OG_SUCCESS ||
        snb_push_strings(graph, fields[8], &person->langs, &person->lang_n, &person->lang_cap) != OG_SUCCESS ||
        snb_push_strings(graph, fields[9], &person->emails, &person->email_n, &person->email_cap) != OG_SUCCESS ||
        snb_i64map_put(&graph->person_by_id, id, graph->person_n) != OG_SUCCESS) {
        return OG_ERROR;
    }
    graph->person_n++;
    return OG_SUCCESS;
}

static status_t snb_on_person_city(snb_graph_t *graph, char **fields, uint32 nfields)
{
    int64 person_id;
    int64 place_id;
    uint32 person;
    uint32 place;
    (void)nfields;
    if (snb_parse_i64(fields[0], &person_id) != OG_SUCCESS || snb_parse_i64(fields[1], &place_id) != OG_SUCCESS ||
        snb_require_index(&graph->person_by_id, person_id, &person, "person") != OG_SUCCESS ||
        snb_require_index(&graph->place_by_id, place_id, &place, "place") != OG_SUCCESS) {
        return OG_ERROR;
    }
    graph->people[person].city = place;
    return snb_add_edge(graph, person_id);
}

static status_t snb_on_interest(snb_graph_t *graph, char **fields, uint32 nfields)
{
    int64 person_id;
    int64 tag_id;
    uint32 person;
    uint32 tag;
    (void)nfields;
    if (snb_parse_i64(fields[0], &person_id) != OG_SUCCESS || snb_parse_i64(fields[1], &tag_id) != OG_SUCCESS ||
        snb_require_index(&graph->person_by_id, person_id, &person, "person") != OG_SUCCESS ||
        snb_require_index(&graph->tag_by_id, tag_id, &tag, "tag") != OG_SUCCESS ||
        snb_push_u32(&graph->people[person].interests, &graph->people[person].interest_n,
            &graph->people[person].interest_cap, tag) != OG_SUCCESS) {
        return OG_ERROR;
    }
    return snb_add_edge(graph, person_id);
}

static status_t snb_on_study(snb_graph_t *graph, char **fields, uint32 nfields)
{
    int64 person_id;
    int64 org_id;
    int64 year;
    uint32 person;
    uint32 org;
    snb_person_t *who;
    (void)nfields;
    if (snb_parse_i64(fields[0], &person_id) != OG_SUCCESS || snb_parse_i64(fields[1], &org_id) != OG_SUCCESS ||
        snb_parse_i64(fields[2], &year) != OG_SUCCESS ||
        snb_require_index(&graph->person_by_id, person_id, &person, "person") != OG_SUCCESS ||
        snb_require_index(&graph->org_by_id, org_id, &org, "organisation") != OG_SUCCESS) {
        return OG_ERROR;
    }
    who = &graph->people[person];
    if (snb_push_pairs(graph, "", &who->study_org, &who->study_year, &who->study_n, &who->study_cap) != OG_SUCCESS) {
        return OG_ERROR;
    }
    if (who->study_n == who->study_cap) {
        uint32 next = who->study_cap == 0 ? 4u : who->study_cap * 2u;
        uint32 *orgs = (uint32 *)realloc(who->study_org, next * sizeof(uint32));
        int32 *years;
        if (orgs == NULL) {
            return OG_ERROR;
        }
        who->study_org = orgs;
        years = (int32 *)realloc(who->study_year, next * sizeof(int32));
        if (years == NULL) {
            return OG_ERROR;
        }
        who->study_year = years;
        who->study_cap = next;
    }
    who->study_org[who->study_n] = org;
    who->study_year[who->study_n] = (int32)year;
    who->study_n++;
    return snb_add_edge(graph, person_id);
}

static status_t snb_on_work(snb_graph_t *graph, char **fields, uint32 nfields)
{
    int64 person_id;
    int64 org_id;
    int64 year;
    uint32 person;
    uint32 org;
    snb_person_t *who;
    (void)nfields;
    if (snb_parse_i64(fields[0], &person_id) != OG_SUCCESS || snb_parse_i64(fields[1], &org_id) != OG_SUCCESS ||
        snb_parse_i64(fields[2], &year) != OG_SUCCESS ||
        snb_require_index(&graph->person_by_id, person_id, &person, "person") != OG_SUCCESS ||
        snb_require_index(&graph->org_by_id, org_id, &org, "organisation") != OG_SUCCESS) {
        return OG_ERROR;
    }
    who = &graph->people[person];
    if (who->work_n == who->work_cap) {
        uint32 next = who->work_cap == 0 ? 4u : who->work_cap * 2u;
        uint32 *orgs = (uint32 *)realloc(who->work_org, next * sizeof(uint32));
        int32 *years;
        if (orgs == NULL) {
            return OG_ERROR;
        }
        who->work_org = orgs;
        years = (int32 *)realloc(who->work_year, next * sizeof(int32));
        if (years == NULL) {
            return OG_ERROR;
        }
        who->work_year = years;
        who->work_cap = next;
    }
    who->work_org[who->work_n] = org;
    who->work_year[who->work_n] = (int32)year;
    who->work_n++;
    return snb_add_edge(graph, person_id);
}

static status_t snb_on_knows(snb_graph_t *graph, char **fields, uint32 nfields)
{
    int64 left_id;
    int64 right_id;
    int64 created;
    uint32 left;
    uint32 right;
    (void)nfields;
    if (snb_parse_i64(fields[0], &left_id) != OG_SUCCESS || snb_parse_i64(fields[1], &right_id) != OG_SUCCESS ||
        snb_parse_i64(fields[2], &created) != OG_SUCCESS ||
        snb_require_index(&graph->person_by_id, left_id, &left, "person") != OG_SUCCESS ||
        snb_require_index(&graph->person_by_id, right_id, &right, "person") != OG_SUCCESS) {
        return OG_ERROR;
    }
    return snb_knows_link(graph, left, right, created);
}

static status_t snb_on_forum(snb_graph_t *graph, char **fields, uint32 nfields)
{
    snb_forum_t *forum;
    int64 id;
    uint32 cap;
    (void)nfields;
    if (snb_parse_i64(fields[0], &id) != OG_SUCCESS || snb_add_vertex(graph, id) != OG_SUCCESS) {
        return OG_ERROR;
    }
    if (graph->forum_n == graph->forum_cap) {
        cap = graph->forum_cap == 0 ? 16u : graph->forum_cap * 2u;
        forum = (snb_forum_t *)realloc(graph->forums, cap * sizeof(snb_forum_t));
        if (forum == NULL) {
            return OG_ERROR;
        }
        graph->forums = forum;
        graph->forum_cap = cap;
    }
    forum = &graph->forums[graph->forum_n];
    memset(forum, 0, sizeof(*forum));
    forum->id = id;
    forum->title = snb_arena_str(graph, fields[1]);
    forum->moderator = SNB_NONE;
    if (forum->title == NULL || snb_parse_i64(fields[2], &forum->creation) != OG_SUCCESS ||
        snb_i64map_put(&graph->forum_by_id, id, graph->forum_n) != OG_SUCCESS) {
        return OG_ERROR;
    }
    graph->forum_n++;
    return OG_SUCCESS;
}

static status_t snb_on_moderator(snb_graph_t *graph, char **fields, uint32 nfields)
{
    int64 forum_id;
    int64 person_id;
    uint32 forum;
    uint32 person;
    (void)nfields;
    if (snb_parse_i64(fields[0], &forum_id) != OG_SUCCESS || snb_parse_i64(fields[1], &person_id) != OG_SUCCESS ||
        snb_require_index(&graph->forum_by_id, forum_id, &forum, "forum") != OG_SUCCESS ||
        snb_require_index(&graph->person_by_id, person_id, &person, "person") != OG_SUCCESS) {
        return OG_ERROR;
    }
    graph->forums[forum].moderator = person;
    return snb_add_edge(graph, forum_id);
}

static status_t snb_on_forum_tag(snb_graph_t *graph, char **fields, uint32 nfields)
{
    int64 forum_id;
    int64 tag_id;
    uint32 forum;
    uint32 tag;
    (void)nfields;
    if (snb_parse_i64(fields[0], &forum_id) != OG_SUCCESS || snb_parse_i64(fields[1], &tag_id) != OG_SUCCESS ||
        snb_require_index(&graph->forum_by_id, forum_id, &forum, "forum") != OG_SUCCESS ||
        snb_require_index(&graph->tag_by_id, tag_id, &tag, "tag") != OG_SUCCESS ||
        snb_push_u32(&graph->forums[forum].tags, &graph->forums[forum].tag_n, &graph->forums[forum].tag_cap, tag) !=
            OG_SUCCESS) {
        return OG_ERROR;
    }
    return snb_add_edge(graph, forum_id);
}

static status_t snb_on_member(snb_graph_t *graph, char **fields, uint32 nfields)
{
    int64 forum_id;
    int64 person_id;
    int64 joined;
    uint32 forum;
    uint32 person;
    snb_forum_t *owned;
    (void)nfields;
    if (snb_parse_i64(fields[0], &forum_id) != OG_SUCCESS || snb_parse_i64(fields[1], &person_id) != OG_SUCCESS ||
        snb_parse_i64(fields[2], &joined) != OG_SUCCESS ||
        snb_require_index(&graph->forum_by_id, forum_id, &forum, "forum") != OG_SUCCESS ||
        snb_require_index(&graph->person_by_id, person_id, &person, "person") != OG_SUCCESS) {
        return OG_ERROR;
    }
    owned = &graph->forums[forum];
    if (snb_push_u32(&owned->members, &owned->member_n, &owned->member_cap, person) != OG_SUCCESS) {
        return OG_ERROR;
    }
    owned->member_n--;
    {
        int64 *dates = (int64 *)realloc(owned->member_date, owned->member_cap * sizeof(int64));
        if (dates == NULL) {
            return OG_ERROR;
        }
        owned->member_date = dates;
    }
    owned->members[owned->member_n] = person;
    owned->member_date[owned->member_n] = joined;
    owned->member_n++;
    return snb_add_edge(graph, forum_id);
}

static status_t snb_new_message(snb_graph_t *graph, int64 id, uint8 kind, char *image, char *content, int64 created)
{
    snb_message_t *message;
    uint32 cap;
    if (snb_add_vertex(graph, id) != OG_SUCCESS) {
        return OG_ERROR;
    }
    if (graph->message_n == graph->message_cap) {
        cap = graph->message_cap == 0 ? 16u : graph->message_cap * 2u;
        message = (snb_message_t *)realloc(graph->messages, cap * sizeof(snb_message_t));
        if (message == NULL) {
            return OG_ERROR;
        }
        graph->messages = message;
        graph->message_cap = cap;
    }
    message = &graph->messages[graph->message_n];
    memset(message, 0, sizeof(*message));
    message->id = id;
    message->kind = kind;
    message->image = image;
    message->content = content;
    message->creation = created;
    message->creator = SNB_NONE;
    message->place = SNB_NONE;
    message->forum = SNB_NONE;
    message->reply_to = SNB_NONE;
    if (snb_i64map_put(&graph->message_by_id, id, graph->message_n) != OG_SUCCESS) {
        return OG_ERROR;
    }
    graph->message_n++;
    return OG_SUCCESS;
}

static status_t snb_on_post(snb_graph_t *graph, char **fields, uint32 nfields)
{
    int64 id;
    int64 created;
    (void)nfields;
    if (snb_parse_i64(fields[0], &id) != OG_SUCCESS || snb_parse_i64(fields[2], &created) != OG_SUCCESS) {
        return OG_ERROR;
    }
    return snb_new_message(graph, id, SNB_POST, snb_arena_optional(graph, fields[1]),
        snb_arena_optional(graph, fields[6]), created);
}

static status_t snb_on_comment(snb_graph_t *graph, char **fields, uint32 nfields)
{
    int64 id;
    int64 created;
    (void)nfields;
    if (snb_parse_i64(fields[0], &id) != OG_SUCCESS || snb_parse_i64(fields[1], &created) != OG_SUCCESS) {
        return OG_ERROR;
    }
    return snb_new_message(graph, id, SNB_COMMENT, NULL, snb_arena_optional(graph, fields[4]), created);
}

static status_t snb_on_creator(snb_graph_t *graph, char **fields, uint32 nfields)
{
    int64 message_id;
    int64 person_id;
    uint32 message;
    uint32 person;
    (void)nfields;
    if (snb_parse_i64(fields[0], &message_id) != OG_SUCCESS || snb_parse_i64(fields[1], &person_id) != OG_SUCCESS ||
        snb_require_index(&graph->message_by_id, message_id, &message, "message") != OG_SUCCESS ||
        snb_require_index(&graph->person_by_id, person_id, &person, "person") != OG_SUCCESS ||
        snb_push_u32(&graph->people[person].messages, &graph->people[person].message_n,
            &graph->people[person].message_cap, message) != OG_SUCCESS) {
        return OG_ERROR;
    }
    graph->messages[message].creator = person;
    return snb_add_edge(graph, person_id);
}

static status_t snb_on_message_place(snb_graph_t *graph, char **fields, uint32 nfields)
{
    int64 message_id;
    int64 place_id;
    uint32 message;
    uint32 place;
    (void)nfields;
    if (snb_parse_i64(fields[0], &message_id) != OG_SUCCESS || snb_parse_i64(fields[1], &place_id) != OG_SUCCESS ||
        snb_require_index(&graph->message_by_id, message_id, &message, "message") != OG_SUCCESS ||
        snb_require_index(&graph->place_by_id, place_id, &place, "place") != OG_SUCCESS) {
        return OG_ERROR;
    }
    graph->messages[message].place = place;
    return snb_add_edge(graph, message_id);
}

static status_t snb_on_message_tag(snb_graph_t *graph, char **fields, uint32 nfields)
{
    int64 message_id;
    int64 tag_id;
    uint32 message;
    uint32 tag;
    (void)nfields;
    if (snb_parse_i64(fields[0], &message_id) != OG_SUCCESS || snb_parse_i64(fields[1], &tag_id) != OG_SUCCESS ||
        snb_require_index(&graph->message_by_id, message_id, &message, "message") != OG_SUCCESS ||
        snb_require_index(&graph->tag_by_id, tag_id, &tag, "tag") != OG_SUCCESS ||
        snb_push_u32(&graph->messages[message].tags, &graph->messages[message].tag_n,
            &graph->messages[message].tag_cap, tag) != OG_SUCCESS) {
        return OG_ERROR;
    }
    return snb_add_edge(graph, message_id);
}

static status_t snb_on_container(snb_graph_t *graph, char **fields, uint32 nfields)
{
    int64 forum_id;
    int64 post_id;
    uint32 forum;
    uint32 post;
    (void)nfields;
    if (snb_parse_i64(fields[0], &forum_id) != OG_SUCCESS || snb_parse_i64(fields[1], &post_id) != OG_SUCCESS ||
        snb_require_index(&graph->forum_by_id, forum_id, &forum, "forum") != OG_SUCCESS ||
        snb_require_index(&graph->message_by_id, post_id, &post, "post") != OG_SUCCESS) {
        return OG_ERROR;
    }
    graph->messages[post].forum = forum;
    return snb_add_edge(graph, forum_id);
}

static status_t snb_on_reply(snb_graph_t *graph, char **fields, uint32 nfields)
{
    int64 child_id;
    int64 parent_id;
    uint32 child;
    uint32 parent;
    (void)nfields;
    if (snb_parse_i64(fields[0], &child_id) != OG_SUCCESS || snb_parse_i64(fields[1], &parent_id) != OG_SUCCESS ||
        snb_require_index(&graph->message_by_id, child_id, &child, "comment") != OG_SUCCESS ||
        snb_require_index(&graph->message_by_id, parent_id, &parent, "message") != OG_SUCCESS ||
        snb_push_u32(&graph->messages[parent].replies, &graph->messages[parent].reply_n,
            &graph->messages[parent].reply_cap, child) != OG_SUCCESS) {
        return OG_ERROR;
    }
    graph->messages[child].reply_to = parent;
    return snb_add_edge(graph, child_id);
}

static status_t snb_on_like(snb_graph_t *graph, char **fields, uint32 nfields)
{
    int64 person_id;
    int64 message_id;
    int64 created;
    uint32 person;
    uint32 message;
    snb_like_t *like;
    uint32 cap;
    (void)nfields;
    if (snb_parse_i64(fields[0], &person_id) != OG_SUCCESS || snb_parse_i64(fields[1], &message_id) != OG_SUCCESS ||
        snb_parse_i64(fields[2], &created) != OG_SUCCESS ||
        snb_require_index(&graph->person_by_id, person_id, &person, "person") != OG_SUCCESS ||
        snb_require_index(&graph->message_by_id, message_id, &message, "message") != OG_SUCCESS) {
        return OG_ERROR;
    }
    if (graph->like_n == graph->like_cap) {
        cap = graph->like_cap == 0 ? 16u : graph->like_cap * 2u;
        like = (snb_like_t *)realloc(graph->likes, cap * sizeof(snb_like_t));
        if (like == NULL) {
            return OG_ERROR;
        }
        graph->likes = like;
        graph->like_cap = cap;
    }
    graph->likes[graph->like_n].person = person;
    graph->likes[graph->like_n].message = message;
    graph->likes[graph->like_n].when = created;
    graph->like_n++;
    return snb_add_edge(graph, person_id);
}

static status_t snb_load_one(snb_graph_t *graph, const char *root, const char *dir, const char *name,
    status_t (*fn)(snb_graph_t *, char **, uint32))
{
    char path[1024];
    if (snb_path(path, sizeof(path), root, dir, name) != OG_SUCCESS) {
        return OG_ERROR;
    }
    return snb_scan_csv(graph, path, fn);
}

status_t snb_graph_load(snb_graph_t *graph, const char *root)
{
    const char *statdir = "vanilla/static";
    const char *dyndir = "vanilla/dynamic";
    if (snb_load_one(graph, root, statdir, "place_0_0.csv", snb_on_place) != OG_SUCCESS ||
        snb_load_one(graph, root, statdir, "place_isPartOf_place_0_0.csv", snb_on_place_part) != OG_SUCCESS ||
        snb_load_one(graph, root, statdir, "organisation_0_0.csv", snb_on_org) != OG_SUCCESS ||
        snb_load_one(graph, root, statdir, "organisation_isLocatedIn_place_0_0.csv", snb_on_org_place) != OG_SUCCESS ||
        snb_load_one(graph, root, statdir, "tagclass_0_0.csv", snb_on_class) != OG_SUCCESS ||
        snb_load_one(graph, root, statdir, "tagclass_isSubclassOf_tagclass_0_0.csv", snb_on_subclass) != OG_SUCCESS ||
        snb_load_one(graph, root, statdir, "tag_0_0.csv", snb_on_tag) != OG_SUCCESS ||
        snb_load_one(graph, root, statdir, "tag_hasType_tagclass_0_0.csv", snb_on_tag_type) != OG_SUCCESS ||
        snb_load_one(graph, root, dyndir, "person_0_0.csv", snb_on_person) != OG_SUCCESS ||
        snb_load_one(graph, root, dyndir, "person_isLocatedIn_place_0_0.csv", snb_on_person_city) != OG_SUCCESS ||
        snb_load_one(graph, root, dyndir, "person_hasInterest_tag_0_0.csv", snb_on_interest) != OG_SUCCESS ||
        snb_load_one(graph, root, dyndir, "person_studyAt_organisation_0_0.csv", snb_on_study) != OG_SUCCESS ||
        snb_load_one(graph, root, dyndir, "person_workAt_organisation_0_0.csv", snb_on_work) != OG_SUCCESS ||
        snb_load_one(graph, root, dyndir, "person_knows_person_0_0.csv", snb_on_knows) != OG_SUCCESS ||
        snb_load_one(graph, root, dyndir, "forum_0_0.csv", snb_on_forum) != OG_SUCCESS ||
        snb_load_one(graph, root, dyndir, "forum_hasModerator_person_0_0.csv", snb_on_moderator) != OG_SUCCESS ||
        snb_load_one(graph, root, dyndir, "forum_hasTag_tag_0_0.csv", snb_on_forum_tag) != OG_SUCCESS ||
        snb_load_one(graph, root, dyndir, "forum_hasMember_person_0_0.csv", snb_on_member) != OG_SUCCESS ||
        snb_load_one(graph, root, dyndir, "post_0_0.csv", snb_on_post) != OG_SUCCESS ||
        snb_load_one(graph, root, dyndir, "comment_0_0.csv", snb_on_comment) != OG_SUCCESS ||
        snb_load_one(graph, root, dyndir, "post_hasCreator_person_0_0.csv", snb_on_creator) != OG_SUCCESS ||
        snb_load_one(graph, root, dyndir, "comment_hasCreator_person_0_0.csv", snb_on_creator) != OG_SUCCESS ||
        snb_load_one(graph, root, dyndir, "post_isLocatedIn_place_0_0.csv", snb_on_message_place) != OG_SUCCESS ||
        snb_load_one(graph, root, dyndir, "comment_isLocatedIn_place_0_0.csv", snb_on_message_place) != OG_SUCCESS ||
        snb_load_one(graph, root, dyndir, "post_hasTag_tag_0_0.csv", snb_on_message_tag) != OG_SUCCESS ||
        snb_load_one(graph, root, dyndir, "comment_hasTag_tag_0_0.csv", snb_on_message_tag) != OG_SUCCESS ||
        snb_load_one(graph, root, dyndir, "forum_containerOf_post_0_0.csv", snb_on_container) != OG_SUCCESS ||
        snb_load_one(graph, root, dyndir, "comment_replyOf_post_0_0.csv", snb_on_reply) != OG_SUCCESS ||
        snb_load_one(graph, root, dyndir, "comment_replyOf_comment_0_0.csv", snb_on_reply) != OG_SUCCESS ||
        snb_load_one(graph, root, dyndir, "person_likes_post_0_0.csv", snb_on_like) != OG_SUCCESS ||
        snb_load_one(graph, root, dyndir, "person_likes_comment_0_0.csv", snb_on_like) != OG_SUCCESS) {
        return OG_ERROR;
    }
    return OG_SUCCESS;
}

static status_t snb_on_like_direct(snb_graph_t *graph, uint32 person, uint32 message, int64 created, int64 person_id);

static status_t snb_add_like(snb_graph_t *graph, uint32 person, uint32 message, int64 created, int64 person_id)
{
    uint32 i;
    for (i = 0; i < graph->like_n; i++) {
        if (graph->likes[i].person == person && graph->likes[i].message == message) {
            graph->likes[i].when = created;
            return snb_add_edge(graph, person_id);
        }
    }
    return snb_on_like_direct(graph, person, message, created, person_id);
}

static status_t snb_on_like_direct(snb_graph_t *graph, uint32 person, uint32 message, int64 created, int64 person_id)
{
    snb_like_t *like;
    uint32 cap;
    if (graph->like_n == graph->like_cap) {
        cap = graph->like_cap == 0 ? 16u : graph->like_cap * 2u;
        like = (snb_like_t *)realloc(graph->likes, cap * sizeof(snb_like_t));
        if (like == NULL) {
            return OG_ERROR;
        }
        graph->likes = like;
        graph->like_cap = cap;
    }
    graph->likes[graph->like_n].person = person;
    graph->likes[graph->like_n].message = message;
    graph->likes[graph->like_n].when = created;
    graph->like_n++;
    return snb_add_edge(graph, person_id);
}

typedef struct st_snb_event {
    int64 when;
    uint32 seq;
    int op;
    char **fields;
    uint32 nfields;
} snb_event_t;

static int snb_cmp_event(const void *left, const void *right)
{
    const snb_event_t *a = (const snb_event_t *)left;
    const snb_event_t *b = (const snb_event_t *)right;
    if (a->when < b->when) {
        return -1;
    }
    if (a->when > b->when) {
        return 1;
    }
    return (a->seq > b->seq) - (a->seq < b->seq);
}

static void snb_free_events(snb_event_t *events, uint32 count)
{
    uint32 i;
    uint32 field;
    for (i = 0; i < count; i++) {
        for (field = 0; field < events[i].nfields; field++) {
            free(events[i].fields[field]);
        }
        free(events[i].fields);
    }
    free(events);
}

static status_t snb_read_events(const char *path, snb_event_t **events, uint32 *count, uint32 *cap, uint32 *seq)
{
    FILE *fp = fopen(path, "r");
    char *line;
    if (fp == NULL) {
        fprintf(stderr, "cannot open %s\n", path);
        return OG_ERROR;
    }
    line = (char *)malloc(SNB_LINE_MAX);
    if (line == NULL) {
        fclose(fp);
        return OG_ERROR;
    }
    while (fgets(line, SNB_LINE_MAX, fp) != NULL) {
        char *split[64];
        uint32 nfields = 0;
        char *cursor = line;
        size_t len = strlen(line);
        uint32 i;
        while (len > 0 && (line[len - 1u] == '\n' || line[len - 1u] == '\r')) {
            line[--len] = '\0';
        }
        for (;;) {
            char *bar = strchr(cursor, '|');
            if (nfields >= 64u) {
                free(line);
                fclose(fp);
                return OG_ERROR;
            }
            split[nfields++] = cursor;
            if (bar == NULL) {
                break;
            }
            *bar = '\0';
            cursor = bar + 1;
        }
        if (nfields < 4u) {
            free(line);
            fclose(fp);
            return OG_ERROR;
        }
        if (*count == *cap) {
            uint32 next = *cap == 0 ? 64u : *cap * 2u;
            snb_event_t *grown = (snb_event_t *)realloc(*events, next * sizeof(snb_event_t));
            if (grown == NULL) {
                free(line);
                fclose(fp);
                return OG_ERROR;
            }
            *events = grown;
            *cap = next;
        }
        memset(&(*events)[*count], 0, sizeof(snb_event_t));
        if (snb_parse_i64(split[0], &(*events)[*count].when) != OG_SUCCESS) {
            free(line);
            fclose(fp);
            return OG_ERROR;
        }
        (*events)[*count].op = atoi(split[2]);
        (*events)[*count].seq = (*seq)++;
        (*events)[*count].nfields = nfields - 3u;
        (*events)[*count].fields = (char **)calloc((*events)[*count].nfields, sizeof(char *));
        if ((*events)[*count].fields == NULL) {
            free(line);
            fclose(fp);
            return OG_ERROR;
        }
        for (i = 0; i < (*events)[*count].nfields; i++) {
            (*events)[*count].fields[i] = strdup(split[i + 3u]);
            if ((*events)[*count].fields[i] == NULL) {
                free(line);
                fclose(fp);
                return OG_ERROR;
            }
        }
        (*count)++;
    }
    free(line);
    fclose(fp);
    return OG_SUCCESS;
}

static status_t snb_apply_one(snb_graph_t *graph, const snb_event_t *event)
{
    char **fields = event->fields;
    if (event->op == 1) {
        int64 id;
        uint32 before_study;
        uint32 before_work;
        uint32 i;
        snb_person_t *person;
        if (event->nfields < 14u || snb_parse_i64(fields[0], &id) != OG_SUCCESS ||
            snb_add_vertex(graph, id) != OG_SUCCESS || snb_ensure_people(graph) != OG_SUCCESS) {
            return OG_ERROR;
        }
        person = &graph->people[graph->person_n];
        memset(person, 0, sizeof(*person));
        person->id = id;
        person->first = snb_arena_str(graph, fields[1]);
        person->last = snb_arena_str(graph, fields[2]);
        person->gender = snb_arena_str(graph, fields[3]);
        person->ip = snb_arena_str(graph, fields[6]);
        person->browser = snb_arena_str(graph, fields[7]);
        person->city = SNB_NONE;
        if (person->first == NULL || snb_parse_i64(fields[4], &person->birthday) != OG_SUCCESS ||
            snb_parse_i64(fields[5], &person->creation) != OG_SUCCESS ||
            snb_require_index(&graph->place_by_id, atoll(fields[8]), &person->city, "city") != OG_SUCCESS ||
            snb_push_strings(graph, fields[9], &person->langs, &person->lang_n, &person->lang_cap) != OG_SUCCESS ||
            snb_push_strings(graph, fields[10], &person->emails, &person->email_n, &person->email_cap) != OG_SUCCESS ||
            snb_i64map_put(&graph->person_by_id, id, graph->person_n) != OG_SUCCESS) {
            return OG_ERROR;
        }
        graph->person_n++;
        if (snb_push_ids(graph, fields[11], &graph->tag_by_id, &person->interests, &person->interest_n,
                &person->interest_cap, "tag") != OG_SUCCESS) {
            return OG_ERROR;
        }
        for (i = 0; i < person->interest_n; i++) {
            if (snb_add_edge(graph, id) != OG_SUCCESS) {
                return OG_ERROR;
            }
        }
        before_study = person->study_n;
        if (snb_push_pairs(graph, fields[12], &person->study_org, &person->study_year, &person->study_n,
                &person->study_cap) != OG_SUCCESS) {
            return OG_ERROR;
        }
        for (i = before_study; i < person->study_n; i++) {
            if (snb_add_edge(graph, id) != OG_SUCCESS) {
                return OG_ERROR;
            }
        }
        before_work = person->work_n;
        if (snb_push_pairs(graph, fields[13], &person->work_org, &person->work_year, &person->work_n,
                &person->work_cap) != OG_SUCCESS) {
            return OG_ERROR;
        }
        for (i = before_work; i < person->work_n; i++) {
            if (snb_add_edge(graph, id) != OG_SUCCESS) {
                return OG_ERROR;
            }
        }
        return OG_SUCCESS;
    }
    if (event->op == 2 || event->op == 3) {
        int64 person_id;
        int64 message_id;
        int64 created;
        uint32 person;
        uint32 message;
        if (event->nfields < 3u || snb_parse_i64(fields[0], &person_id) != OG_SUCCESS ||
            snb_parse_i64(fields[1], &message_id) != OG_SUCCESS || snb_parse_i64(fields[2], &created) != OG_SUCCESS ||
            snb_require_index(&graph->person_by_id, person_id, &person, "person") != OG_SUCCESS ||
            snb_require_index(&graph->message_by_id, message_id, &message, "message") != OG_SUCCESS) {
            return OG_ERROR;
        }
        return snb_add_like(graph, person, message, created, person_id);
    }
    if (event->op == 4) {
        int64 forum_id;
        int64 created;
        uint32 moderator;
        if (event->nfields < 5u || snb_parse_i64(fields[0], &forum_id) != OG_SUCCESS ||
            snb_parse_i64(fields[2], &created) != OG_SUCCESS ||
            snb_require_index(&graph->person_by_id, atoll(fields[3]), &moderator, "moderator") != OG_SUCCESS) {
            return OG_ERROR;
        }
        if (snb_add_vertex(graph, forum_id) != OG_SUCCESS) {
            return OG_ERROR;
        }
        if (graph->forum_n == graph->forum_cap) {
            uint32 cap = graph->forum_cap == 0 ? 16u : graph->forum_cap * 2u;
            snb_forum_t *forums = (snb_forum_t *)realloc(graph->forums, cap * sizeof(snb_forum_t));
            if (forums == NULL) {
                return OG_ERROR;
            }
            graph->forums = forums;
            graph->forum_cap = cap;
        }
        memset(&graph->forums[graph->forum_n], 0, sizeof(snb_forum_t));
        graph->forums[graph->forum_n].id = forum_id;
        graph->forums[graph->forum_n].title = snb_arena_str(graph, fields[1]);
        graph->forums[graph->forum_n].creation = created;
        graph->forums[graph->forum_n].moderator = moderator;
        if (graph->forums[graph->forum_n].title == NULL ||
            snb_i64map_put(&graph->forum_by_id, forum_id, graph->forum_n) != OG_SUCCESS ||
            snb_add_edge(graph, forum_id) != OG_SUCCESS) {
            return OG_ERROR;
        }
        graph->forum_n++;
        {
            snb_forum_t *forum = &graph->forums[graph->forum_n - 1u];
            uint32 before = forum->tag_n;
            uint32 i;
            if (snb_push_ids(graph, fields[4], &graph->tag_by_id, &forum->tags, &forum->tag_n, &forum->tag_cap,
                    "tag") != OG_SUCCESS) {
                return OG_ERROR;
            }
            for (i = before; i < forum->tag_n; i++) {
                if (snb_add_edge(graph, forum_id) != OG_SUCCESS) {
                    return OG_ERROR;
                }
            }
        }
        return OG_SUCCESS;
    }
    if (event->op == 5) {
        char *member_fields[3];
        member_fields[0] = fields[0];
        member_fields[1] = fields[1];
        member_fields[2] = fields[2];
        return snb_on_member(graph, member_fields, 3);
    }
    if (event->op == 6) {
        int64 post_id;
        int64 created;
        int64 author_id;
        uint32 author;
        uint32 forum;
        uint32 country;
        uint32 message;
        uint32 before;
        uint32 i;
        if (event->nfields < 12u || snb_parse_i64(fields[0], &post_id) != OG_SUCCESS ||
            snb_parse_i64(fields[2], &created) != OG_SUCCESS || snb_parse_i64(fields[8], &author_id) != OG_SUCCESS ||
            snb_require_index(&graph->person_by_id, author_id, &author, "author") != OG_SUCCESS ||
            snb_require_index(&graph->forum_by_id, atoll(fields[9]), &forum, "forum") != OG_SUCCESS ||
            snb_require_index(&graph->place_by_id, atoll(fields[10]), &country, "country") != OG_SUCCESS ||
            snb_new_message(graph, post_id, SNB_POST, snb_arena_optional(graph, fields[1]),
                snb_arena_optional(graph, fields[6]), created) != OG_SUCCESS ||
            snb_require_index(&graph->message_by_id, post_id, &message, "post") != OG_SUCCESS) {
            return OG_ERROR;
        }
        graph->messages[message].creator = author;
        graph->messages[message].place = country;
        graph->messages[message].forum = forum;
        if (snb_push_u32(&graph->people[author].messages, &graph->people[author].message_n,
                &graph->people[author].message_cap, message) != OG_SUCCESS ||
            snb_add_edge(graph, author_id) != OG_SUCCESS) {
            return OG_ERROR;
        }
        before = graph->messages[message].tag_n;
        if (snb_push_ids(graph, fields[11], &graph->tag_by_id, &graph->messages[message].tags,
                &graph->messages[message].tag_n, &graph->messages[message].tag_cap, "tag") != OG_SUCCESS) {
            return OG_ERROR;
        }
        for (i = before; i < graph->messages[message].tag_n; i++) {
            if (snb_add_edge(graph, post_id) != OG_SUCCESS) {
                return OG_ERROR;
            }
        }
        return OG_SUCCESS;
    }
    if (event->op == 7) {
        int64 comment_id;
        int64 created;
        int64 author_id;
        int64 reply_post;
        int64 reply_comment;
        int64 parent_id;
        uint32 author;
        uint32 country;
        uint32 parent;
        uint32 message;
        uint32 before;
        uint32 i;
        if (event->nfields < 11u || snb_parse_i64(fields[0], &comment_id) != OG_SUCCESS ||
            snb_parse_i64(fields[1], &created) != OG_SUCCESS || snb_parse_i64(fields[6], &author_id) != OG_SUCCESS ||
            snb_parse_i64(fields[8], &reply_post) != OG_SUCCESS ||
            snb_parse_i64(fields[9], &reply_comment) != OG_SUCCESS ||
            snb_require_index(&graph->person_by_id, author_id, &author, "author") != OG_SUCCESS ||
            snb_require_index(&graph->place_by_id, atoll(fields[7]), &country, "country") != OG_SUCCESS) {
            return OG_ERROR;
        }
        parent_id = reply_post != -1 ? reply_post : reply_comment;
        if (snb_require_index(&graph->message_by_id, parent_id, &parent, "parent") != OG_SUCCESS ||
            snb_new_message(graph, comment_id, SNB_COMMENT, NULL, snb_arena_optional(graph, fields[4]), created) !=
                OG_SUCCESS ||
            snb_require_index(&graph->message_by_id, comment_id, &message, "comment") != OG_SUCCESS) {
            return OG_ERROR;
        }
        graph->messages[message].creator = author;
        graph->messages[message].place = country;
        graph->messages[message].reply_to = parent;
        if (snb_push_u32(&graph->messages[parent].replies, &graph->messages[parent].reply_n,
                &graph->messages[parent].reply_cap, message) != OG_SUCCESS ||
            snb_push_u32(&graph->people[author].messages, &graph->people[author].message_n,
                &graph->people[author].message_cap, message) != OG_SUCCESS ||
            snb_add_edge(graph, author_id) != OG_SUCCESS) {
            return OG_ERROR;
        }
        before = graph->messages[message].tag_n;
        if (snb_push_ids(graph, fields[10], &graph->tag_by_id, &graph->messages[message].tags,
                &graph->messages[message].tag_n, &graph->messages[message].tag_cap, "tag") != OG_SUCCESS) {
            return OG_ERROR;
        }
        for (i = before; i < graph->messages[message].tag_n; i++) {
            if (snb_add_edge(graph, comment_id) != OG_SUCCESS) {
                return OG_ERROR;
            }
        }
        return OG_SUCCESS;
    }
    if (event->op == 8) {
        int64 left_id;
        int64 right_id;
        int64 created;
        uint32 left;
        uint32 right;
        if (event->nfields < 3u || snb_parse_i64(fields[0], &left_id) != OG_SUCCESS ||
            snb_parse_i64(fields[1], &right_id) != OG_SUCCESS || snb_parse_i64(fields[2], &created) != OG_SUCCESS ||
            snb_require_index(&graph->person_by_id, left_id, &left, "person") != OG_SUCCESS ||
            snb_require_index(&graph->person_by_id, right_id, &right, "person") != OG_SUCCESS) {
            return OG_ERROR;
        }
        return snb_knows_link(graph, left, right, created);
    }
    fprintf(stderr, "unknown update %d\n", event->op);
    return OG_ERROR;
}

status_t snb_graph_apply_updates(snb_graph_t *graph, const char *root, uint32 *updates)
{
    char path[1024];
    snb_event_t *events = NULL;
    uint32 count = 0;
    uint32 cap = 0;
    uint32 seq = 0;
    uint32 i;
    if (snb_path(path, sizeof(path), root, "update_streams", "updateStream_0_0_person.csv") != OG_SUCCESS ||
        snb_read_events(path, &events, &count, &cap, &seq) != OG_SUCCESS) {
        snb_free_events(events, count);
        return OG_ERROR;
    }
    if (snb_path(path, sizeof(path), root, "update_streams", "updateStream_0_0_forum.csv") != OG_SUCCESS ||
        snb_read_events(path, &events, &count, &cap, &seq) != OG_SUCCESS) {
        snb_free_events(events, count);
        return OG_ERROR;
    }
    qsort(events, count, sizeof(snb_event_t), snb_cmp_event);
    for (i = 0; i < count; i++) {
        if (snb_apply_one(graph, &events[i]) != OG_SUCCESS) {
            snb_free_events(events, count);
            return OG_ERROR;
        }
    }
    *updates = count;
    snb_free_events(events, count);
    return OG_SUCCESS;
}

status_t snb_graph_create(snb_graph_t **graph)
{
    snb_graph_t *created = (snb_graph_t *)calloc(1, sizeof(snb_graph_t));
    if (created == NULL) {
        return OG_ERROR;
    }
    created->layout.virtual_partition_count = SNB_PARTITIONS;
    created->layout.eid_layout = GRAPH_EID_LAYOUT_VP16_PAGE24_SLOT8_GEN16;
    *graph = created;
    return OG_SUCCESS;
}

void snb_graph_destroy(snb_graph_t *graph)
{
    uint32 i;
    snb_arena_block_t *block;
    if (graph == NULL) {
        return;
    }
    for (i = 0; i < graph->person_n; i++) {
        free(graph->people[i].langs);
        free(graph->people[i].emails);
        free(graph->people[i].interests);
        free(graph->people[i].study_org);
        free(graph->people[i].study_year);
        free(graph->people[i].work_org);
        free(graph->people[i].work_year);
        free(graph->people[i].knows);
        free(graph->people[i].knows_date);
        free(graph->people[i].messages);
    }
    for (i = 0; i < graph->forum_n; i++) {
        free(graph->forums[i].tags);
        free(graph->forums[i].members);
        free(graph->forums[i].member_date);
    }
    for (i = 0; i < graph->message_n; i++) {
        free(graph->messages[i].tags);
        free(graph->messages[i].replies);
    }
    free(graph->places);
    free(graph->orgs);
    free(graph->classes);
    free(graph->tags);
    free(graph->people);
    free(graph->forums);
    free(graph->messages);
    free(graph->likes);
    free(graph->visit);
    free(graph->queue);
    free(graph->within_idx);
    free(graph->within_dist);
    snb_i64map_free(&graph->place_by_id);
    snb_i64map_free(&graph->org_by_id);
    snb_i64map_free(&graph->class_by_id);
    snb_i64map_free(&graph->tag_by_id);
    snb_i64map_free(&graph->person_by_id);
    snb_i64map_free(&graph->forum_by_id);
    snb_i64map_free(&graph->message_by_id);
    block = graph->arena;
    while (block != NULL) {
        snb_arena_block_t *next = block->next;
        free(block);
        block = next;
    }
    free(graph);
}
