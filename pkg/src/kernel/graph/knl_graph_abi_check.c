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
 * knl_graph_abi_check.c
 *
 *
 * IDENTIFICATION
 * src/kernel/graph/knl_graph_abi_check.c
 *
 * -------------------------------------------------------------------------
 */
#include "knl_page.h"
#include "knl_tran_persistent.h"
#include "knl_graph_layout.h"

CM_STATIC_ASSERT(sizeof(page_head_t) == GRAPH_PAGE_HEAD_SIZE);
CM_STATIC_ASSERT(sizeof(page_tail_t) == GRAPH_PAGE_TAIL_SIZE);
CM_STATIC_ASSERT(sizeof(pcr_itl_t) == GRAPH_PCR_ITL_SIZE);
CM_STATIC_ASSERT(PAGE_TYPE_GRAPH_SEG_HEAD == GRAPH_PAGE_TYPE_SEG_HEAD);
CM_STATIC_ASSERT(PAGE_TYPE_GRAPH_EXTENT_MAP == GRAPH_PAGE_TYPE_EXTENT_MAP);
CM_STATIC_ASSERT(PAGE_TYPE_GRAPH_VERTEX == GRAPH_PAGE_TYPE_VERTEX);
CM_STATIC_ASSERT(PAGE_TYPE_GRAPH_EDGE == GRAPH_PAGE_TYPE_EDGE);
CM_STATIC_ASSERT(PAGE_TYPE_GRAPH_ADJ_DIR == GRAPH_PAGE_TYPE_ADJ_DIR);
CM_STATIC_ASSERT(PAGE_TYPE_GRAPH_ADJ_DATA == GRAPH_PAGE_TYPE_ADJ_DATA);
CM_STATIC_ASSERT(PAGE_TYPE_GRAPH_FREE_DIR == GRAPH_PAGE_TYPE_FREE_DIR);
