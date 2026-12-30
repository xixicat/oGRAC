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
 * knl_graph_def.c
 *
 *
 * IDENTIFICATION
 * src/kernel/graph/knl_graph_def.c
 *
 * -------------------------------------------------------------------------
 */
#include "knl_graph_def.h"

static status_t graph_projection_width(uint8 projection_count, uint16 encoded_width, uint16 width_limit)
{
    if (projection_count > GRAPH_VERTEX_INLINE_PROJECTION_MAX) {
        return OG_ERROR;
    }
    if (encoded_width > width_limit) {
        return OG_ERROR;
    }
    if ((projection_count == 0) != (encoded_width == 0)) {
        return OG_ERROR;
    }
    return OG_SUCCESS;
}

status_t graph_validate_vertex_def(const graph_vertex_def_t *def)
{
    if (def == NULL) {
        return OG_ERROR;
    }
    if (def->inline_budget != 0 && def->inline_budget != 8 && def->inline_budget != 16) {
        return OG_ERROR;
    }
    return graph_projection_width(def->projection_count, def->encoded_width, def->inline_budget);
}

static status_t graph_edge_slot_size(uint8 profile, uint16 encoded_width, uint16 *slot_size)
{
    uint16 chosen;

    if (encoded_width > 24) {
        return OG_ERROR;
    }
    if (profile == GRAPH_EDGE_PROFILE_AUTO) {
        if (encoded_width == 0) {
            chosen = 40;
        } else if (encoded_width <= 8) {
            chosen = 48;
        } else if (encoded_width <= 16) {
            chosen = 56;
        } else {
            chosen = 64;
        }
    } else if (profile == GRAPH_EDGE_PROFILE_COMPACT) {
        if (encoded_width != 0) {
            return OG_ERROR;
        }
        chosen = 40;
    } else if (profile == GRAPH_EDGE_PROFILE_INLINE_8) {
        if (encoded_width > 8) {
            return OG_ERROR;
        }
        chosen = 48;
    } else if (profile == GRAPH_EDGE_PROFILE_INLINE_16) {
        if (encoded_width > 16) {
            return OG_ERROR;
        }
        chosen = 56;
    } else if (profile == GRAPH_EDGE_PROFILE_INLINE_24) {
        chosen = 64;
    } else {
        return OG_ERROR;
    }
    *slot_size = chosen;
    return OG_SUCCESS;
}

static status_t graph_direction_width(uint8 encoded_width, uint8 projection_count)
{
    if (projection_count > GRAPH_VERTEX_INLINE_PROJECTION_MAX) {
        return OG_ERROR;
    }
    if ((encoded_width == 0) != (projection_count == 0)) {
        return OG_ERROR;
    }
    if (encoded_width > 14) {
        return OG_ERROR;
    }
    return OG_SUCCESS;
}

static status_t graph_sort_key(uint8 sort_key, uint8 sort_desc, uint8 projection_count)
{
    uint8 ordinal;

    if (sort_desc > 1) {
        return OG_ERROR;
    }
    if (sort_key == 0) {
        if (sort_desc != 0) {
            return OG_ERROR;
        }
        return OG_SUCCESS;
    }
    if ((sort_key & 0x80u) == 0 || (sort_key & 0x78u) != 0) {
        return OG_ERROR;
    }
    ordinal = (uint8)(sort_key & 0x07u);
    if (ordinal >= projection_count) {
        return OG_ERROR;
    }
    return OG_SUCCESS;
}

status_t graph_validate_edge_def(const graph_edge_def_t *def)
{
    uint16 slot_size;

    if (def == NULL) {
        return OG_ERROR;
    }
    if (graph_projection_width(def->projection_count, def->encoded_width, 24) != OG_SUCCESS) {
        return OG_ERROR;
    }
    if (graph_edge_slot_size(def->slot_profile, def->encoded_width, &slot_size) != OG_SUCCESS) {
        return OG_ERROR;
    }
    if (graph_direction_width(def->out_encoded_width, def->out_projection_count) != OG_SUCCESS ||
        graph_direction_width(def->in_encoded_width, def->in_projection_count) != OG_SUCCESS) {
        return OG_ERROR;
    }
    if (graph_sort_key(def->out_sort_key, def->out_sort_desc, def->out_projection_count) != OG_SUCCESS ||
        graph_sort_key(def->in_sort_key, def->in_sort_desc, def->in_projection_count) != OG_SUCCESS) {
        return OG_ERROR;
    }
    (void)slot_size;
    return OG_SUCCESS;
}
