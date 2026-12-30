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
 * knl_graph_catalog.c
 *
 *
 * IDENTIFICATION
 * src/kernel/graph/knl_graph_catalog.c
 *
 * -------------------------------------------------------------------------
 */
#include "knl_graph_catalog.h"

static bool32 graph_is_power_of_two(uint32 value)
{
    return value != 0 && (value & (value - 1)) == 0;
}

status_t graph_check_partition_counts(uint32 virtual_count, uint32 placement_count)
{
    if (!graph_is_power_of_two(virtual_count) || !graph_is_power_of_two(placement_count)) {
        return OG_ERROR;
    }
    if (virtual_count > GRAPH_PARTITION_COUNT_MAX || placement_count > GRAPH_PARTITION_COUNT_MAX) {
        return OG_ERROR;
    }
    if (virtual_count % placement_count != 0) {
        return OG_ERROR;
    }
    return OG_SUCCESS;
}

status_t graph_check_vertex_inline_size(uint16 inline_size, uint16 *slot_size)
{
    if (slot_size == NULL) {
        return OG_ERROR;
    }
    if (inline_size == 0) {
        *slot_size = 48;
        return OG_SUCCESS;
    }
    if (inline_size == 8) {
        *slot_size = 56;
        return OG_SUCCESS;
    }
    if (inline_size == 16) {
        *slot_size = 64;
        return OG_SUCCESS;
    }
    return OG_ERROR;
}

status_t graph_alloc_common_ordinal(uint8 used_count, bool32 wants_common, uint8 *ordinal)
{
    if (ordinal == NULL) {
        return OG_ERROR;
    }
    if (!wants_common) {
        *ordinal = GRAPH_COMMON_ORDINAL_NONE;
        return OG_SUCCESS;
    }
    if (used_count >= GRAPH_COMMON_LABEL_LIMIT) {
        return OG_ERROR;
    }
    *ordinal = used_count;
    return OG_SUCCESS;
}

status_t graph_ddl_reject_unsupported(uint32 clause_flags)
{
    if ((clause_flags & GRAPH_DDL_SUPER_NODE_POLICY) != 0) {
        return OG_ERROR;
    }
    return OG_SUCCESS;
}
