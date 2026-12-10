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
 * knl_graph_snb_priv.h
 *
 *
 * IDENTIFICATION
 * test/ldbc_snb/ref/knl_graph_snb_priv.h
 *
 * -------------------------------------------------------------------------
 */
#ifndef __KNL_GRAPH_SNB_PRIV_H__
#define __KNL_GRAPH_SNB_PRIV_H__

#include "knl_graph_snb.h"
#include "knl_graph_id.h"

#ifdef __cplusplus
extern "C" {
#endif

#define SNB_NONE 0xFFFFFFFFu
#define SNB_POST 1u
#define SNB_COMMENT 2u
#define SNB_PARTITIONS 64u

typedef struct st_snb_i64_slot {
    int64 key;
    uint32 value;
    uint8 used;
} snb_i64_slot_t;

typedef struct st_snb_i64map {
    snb_i64_slot_t *slots;
    uint32 cap;
    uint32 count;
} snb_i64map_t;

typedef struct st_snb_arena_block {
    struct st_snb_arena_block *next;
    size_t used;
    size_t cap;
    char data[];
} snb_arena_block_t;

typedef struct st_snb_place {
    int64 id;
    char *name;
    char *type;
    uint32 parent;
} snb_place_t;

typedef struct st_snb_org {
    int64 id;
    char *type;
    char *name;
    uint32 place;
} snb_org_t;

typedef struct st_snb_tagclass {
    int64 id;
    char *name;
    uint32 parent;
} snb_tagclass_t;

typedef struct st_snb_tag {
    int64 id;
    char *name;
    uint32 class_index;
} snb_tag_t;

typedef struct st_snb_person {
    int64 id;
    char *first;
    char *last;
    char *gender;
    char *ip;
    char *browser;
    int64 birthday;
    int64 creation;
    char **langs;
    uint32 lang_n;
    uint32 lang_cap;
    char **emails;
    uint32 email_n;
    uint32 email_cap;
    uint32 city;
    uint32 *interests;
    uint32 interest_n;
    uint32 interest_cap;
    uint32 *study_org;
    int32 *study_year;
    uint32 study_n;
    uint32 study_cap;
    uint32 *work_org;
    int32 *work_year;
    uint32 work_n;
    uint32 work_cap;
    uint32 *knows;
    int64 *knows_date;
    uint32 knows_n;
    uint32 knows_cap;
    uint32 *messages;
    uint32 message_n;
    uint32 message_cap;
} snb_person_t;

typedef struct st_snb_forum {
    int64 id;
    char *title;
    int64 creation;
    uint32 moderator;
    uint32 *tags;
    uint32 tag_n;
    uint32 tag_cap;
    uint32 *members;
    int64 *member_date;
    uint32 member_n;
    uint32 member_cap;
} snb_forum_t;

typedef struct st_snb_message {
    int64 id;
    uint8 kind;
    char *image;
    char *content;
    int64 creation;
    uint32 creator;
    uint32 place;
    uint32 forum;
    uint32 reply_to;
    uint32 *tags;
    uint32 tag_n;
    uint32 tag_cap;
    uint32 *replies;
    uint32 reply_n;
    uint32 reply_cap;
} snb_message_t;

typedef struct st_snb_like {
    uint32 person;
    uint32 message;
    int64 when;
} snb_like_t;

typedef struct st_snb_visit {
    uint32 stamp;
    uint32 dist;
} snb_visit_t;

struct st_snb_graph {
    snb_arena_block_t *arena;
    snb_i64map_t place_by_id;
    snb_i64map_t org_by_id;
    snb_i64map_t class_by_id;
    snb_i64map_t tag_by_id;
    snb_i64map_t person_by_id;
    snb_i64map_t forum_by_id;
    snb_i64map_t message_by_id;
    snb_place_t *places;
    uint32 place_n;
    uint32 place_cap;
    snb_org_t *orgs;
    uint32 org_n;
    uint32 org_cap;
    snb_tagclass_t *classes;
    uint32 class_n;
    uint32 class_cap;
    snb_tag_t *tags;
    uint32 tag_n;
    uint32 tag_cap;
    snb_person_t *people;
    uint32 person_n;
    uint32 person_cap;
    snb_forum_t *forums;
    uint32 forum_n;
    uint32 forum_cap;
    snb_message_t *messages;
    uint32 message_n;
    uint32 message_cap;
    snb_like_t *likes;
    uint32 like_n;
    uint32 like_cap;
    snb_visit_t *visit;
    uint32 visit_stamp;
    uint32 *queue;
    uint32 queue_cap;
    uint32 *within_idx;
    uint32 *within_dist;
    uint32 within_n;
    uint32 within_cap;
    uint32 id_seq[SNB_PARTITIONS];
    uint32 edge_page;
    uint8 edge_slot;
    uint32 vertex_count;
    uint32 edge_count;
    graph_id_layout_t layout;
};

status_t snb_i64map_put(snb_i64map_t *map, int64 key, uint32 value);
bool32 snb_i64map_get(const snb_i64map_t *map, int64 key, uint32 *value);
void snb_i64map_free(snb_i64map_t *map);

status_t snb_graph_load(snb_graph_t *graph, const char *root);
status_t snb_graph_apply_updates(snb_graph_t *graph, const char *root, uint32 *updates);

char *snb_arena_str(snb_graph_t *graph, const char *text);
char *snb_arena_optional(snb_graph_t *graph, const char *text);
status_t snb_add_vertex(snb_graph_t *graph, int64 external_id);
status_t snb_add_edge(snb_graph_t *graph, int64 external_src);
status_t snb_require_index(const snb_i64map_t *map, int64 id, uint32 *out, const char *what);

#ifdef __cplusplus
}
#endif

#endif
