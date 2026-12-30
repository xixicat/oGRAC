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
 * knl_graph_compat.c
 *
 *
 * IDENTIFICATION
 * src/kernel/graph/knl_graph_compat.c
 *
 * -------------------------------------------------------------------------
 */
#include "knl_graph_compat.h"

bool32 graph_compat_identity_writable(uint8 identity_version, uint8 identity_bytes)
{
    return (identity_version == GRAPH_IDENTITY_VERSION_V1 && identity_bytes == GRAPH_IDENTITY_BYTES_V1) ?
        OG_TRUE : OG_FALSE;
}

bool32 graph_compat_format_writable(uint8 page_type, uint8 format_version)
{
    uint8 header_bytes = 0;

    if (format_version != GRAPH_FORMAT_VERSION_V1) {
        return OG_FALSE;
    }
    return graph_page_header_bytes(page_type, format_version, &header_bytes) == OG_SUCCESS ? OG_TRUE : OG_FALSE;
}

status_t graph_page_check(const void *page, uint32 page_size, uint8 page_type,
    const graph_page_identity_t *expect)
{
    const uint8 *bytes = (const uint8 *)page;
    const graph_page_identity_t *identity;
    uint8 format_version;
    uint8 header_bytes;
    uint8 registered = 0;

    if (page == NULL) {
        return OG_ERROR;
    }
    if (page_size != GRAPH_PAGE_SIZE_8K && page_size != GRAPH_PAGE_SIZE_16K && page_size != GRAPH_PAGE_SIZE_32K) {
        return OG_ERROR;
    }
    if (bytes[6] != page_type) {
        return OG_ERROR;
    }
    identity = (const graph_page_identity_t *)(bytes + GRAPH_PAGE_HEAD_SIZE);
    if (graph_compat_identity_writable(identity->identity_version, identity->identity_bytes) != OG_TRUE) {
        return OG_ERROR;
    }
    if (graph_page_identity_verify(identity, expect) != OG_SUCCESS) {
        return OG_ERROR;
    }
    format_version = bytes[GRAPH_PAGE_HEAD_SIZE + GRAPH_IDENTITY_BYTES_V1];
    header_bytes = bytes[GRAPH_PAGE_HEAD_SIZE + GRAPH_IDENTITY_BYTES_V1 + 1];
    if (graph_compat_format_writable(page_type, format_version) != OG_TRUE) {
        return OG_ERROR;
    }
    if (graph_page_header_bytes(page_type, format_version, &registered) != OG_SUCCESS ||
        header_bytes != registered) {
        return OG_ERROR;
    }
    if ((uint32)GRAPH_PAGE_HEAD_SIZE + GRAPH_IDENTITY_BYTES_V1 + header_bytes + GRAPH_PAGE_TAIL_SIZE > page_size) {
        return OG_ERROR;
    }
    return OG_SUCCESS;
}

status_t graph_compat_require_write(uint8 page_type, const graph_page_identity_t *identity)
{
    if (identity == NULL ||
        graph_compat_identity_writable(identity->identity_version, identity->identity_bytes) != OG_TRUE ||
        graph_page_identity_verify(identity, NULL) != OG_SUCCESS ||
        graph_compat_format_writable(page_type, GRAPH_FORMAT_VERSION_V1) != OG_TRUE) {
        return OG_ERROR;
    }
    return OG_SUCCESS;
}
