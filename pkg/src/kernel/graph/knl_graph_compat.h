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
 * knl_graph_compat.h
 *
 *
 * IDENTIFICATION
 * src/kernel/graph/knl_graph_compat.h
 *
 * -------------------------------------------------------------------------
 */
#ifndef __KNL_GRAPH_COMPAT_H__
#define __KNL_GRAPH_COMPAT_H__

#include "knl_graph_layout.h"

#ifdef __cplusplus
extern "C" {
#endif

bool32 graph_compat_identity_writable(uint8 identity_version, uint8 identity_bytes);
bool32 graph_compat_format_writable(uint8 page_type, uint8 format_version);
status_t graph_page_check(const void *page, uint32 page_size, uint8 page_type,
    const graph_page_identity_t *expect);
status_t graph_compat_require_write(uint8 page_type, const graph_page_identity_t *identity);

#ifdef __cplusplus
}
#endif

#endif
