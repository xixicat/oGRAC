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
 * knl_graph_catalog.h
 *
 *
 * IDENTIFICATION
 * src/kernel/graph/knl_graph_catalog.h
 *
 * -------------------------------------------------------------------------
 */
#ifndef __KNL_GRAPH_CATALOG_H__
#define __KNL_GRAPH_CATALOG_H__

#include "cm_defs.h"

#ifdef __cplusplus
extern "C" {
#endif

#define GRAPH_PARTITION_COUNT_MAX 65536u
#define GRAPH_COMMON_LABEL_LIMIT 31u
#define GRAPH_COMMON_ORDINAL_NONE 255u
#define GRAPH_DDL_INLINE_PROPERTIES 0x1u
#define GRAPH_DDL_SORT_BY 0x2u
#define GRAPH_DDL_SUPER_NODE_POLICY 0x4u

status_t graph_check_partition_counts(uint32 virtual_count, uint32 placement_count);
status_t graph_check_vertex_inline_size(uint16 inline_size, uint16 *slot_size);
status_t graph_alloc_common_ordinal(uint8 used_count, bool32 wants_common, uint8 *ordinal);
status_t graph_ddl_reject_unsupported(uint32 clause_flags);

#ifdef __cplusplus
}
#endif

#endif
