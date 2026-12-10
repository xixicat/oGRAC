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
 * knl_graph_def.h
 *
 *
 * IDENTIFICATION
 * src/kernel/graph/knl_graph_def.h
 *
 * -------------------------------------------------------------------------
 */
#ifndef __KNL_GRAPH_DEF_H__
#define __KNL_GRAPH_DEF_H__

#include "knl_graph_persistent.h"

#ifdef __cplusplus
extern "C" {
#endif

#define GRAPH_VERTEX_INLINE_PROJECTION_MAX 8u
#define GRAPH_EDGE_PROFILE_AUTO 0u
#define GRAPH_EDGE_PROFILE_COMPACT 1u
#define GRAPH_EDGE_PROFILE_INLINE_8 2u
#define GRAPH_EDGE_PROFILE_INLINE_16 3u
#define GRAPH_EDGE_PROFILE_INLINE_24 4u

typedef struct st_graph_vertex_def {
    uint8 inline_budget;
    uint8 projection_count;
    uint16 encoded_width;
} graph_vertex_def_t;

typedef struct st_graph_edge_def {
    uint8 slot_profile;
    uint8 projection_count;
    uint16 encoded_width;
    uint8 out_encoded_width;
    uint8 out_projection_count;
    uint8 in_encoded_width;
    uint8 in_projection_count;
    uint8 out_sort_key;
    uint8 out_sort_desc;
    uint8 in_sort_key;
    uint8 in_sort_desc;
} graph_edge_def_t;

status_t graph_validate_vertex_def(const graph_vertex_def_t *def);
status_t graph_validate_edge_def(const graph_edge_def_t *def);

#ifdef __cplusplus
}
#endif

#endif
