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
 * knl_graph_snb.h
 *
 *
 * IDENTIFICATION
 * test/ldbc_snb/ref/knl_graph_snb.h
 *
 * -------------------------------------------------------------------------
 */
#ifndef __KNL_GRAPH_SNB_H__
#define __KNL_GRAPH_SNB_H__

#include "cm_defs.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct st_snb_graph snb_graph_t;

typedef struct st_snb_interactive_result {
    uint32 cases_before;
    uint32 cases_after;
    uint32 updates;
    uint32 people;
    uint32 messages;
    uint32 knows_pairs;
    uint32 vertices;
    uint32 edges;
} snb_interactive_result_t;

status_t snb_graph_create(snb_graph_t **graph);
void snb_graph_destroy(snb_graph_t *graph);

/*
 * Load the LDBC SNB Interactive v1 reference test graph, run every complex-query
 * parameter row and every short query, apply the whole update stream, then run
 * the reads again. Vertex and edge ids are allocated by knl_graph_id.
 */
status_t snb_interactive_execute(snb_graph_t *graph, const char *test_data_root,
    snb_interactive_result_t *result);

#ifdef __cplusplus
}
#endif

#endif
