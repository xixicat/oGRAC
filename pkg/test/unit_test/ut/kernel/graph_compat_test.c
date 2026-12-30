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
 * graph_compat_test.c
 *
 *
 * IDENTIFICATION
 * src/test/unit_test/ut/kernel/graph_compat_test.c
 *
 * -------------------------------------------------------------------------
 */
#include "knl_graph_compat.h"
#include "knl_graph_layout.h"
#include "knl_graph_persistent.h"

#include <stdio.h>
#include <string.h>

static int g_failures = 0;

static void expect_true(const char *name, int cond)
{
    if (!cond) {
        printf("FAIL %s\n", name);
        g_failures++;
    }
}

static void fill_vertex_page(uint8 *page, uint32 page_size)
{
    graph_page_identity_t *identity;
    graph_vertex_page_header_t *header;

    memset(page, 0, page_size);
    page[6] = GRAPH_PAGE_TYPE_VERTEX;
    identity = (graph_page_identity_t *)(page + GRAPH_PAGE_HEAD_SIZE);
    identity->identity_version = GRAPH_IDENTITY_VERSION_V1;
    identity->identity_bytes = GRAPH_IDENTITY_BYTES_V1;
    identity->segment_kind = GRAPH_SEG_VERTEX;
    identity->graph_id = 7;
    identity->segment_id = 3;
    identity->logical_page_no = 1;
    identity->mapping_epoch = 1;
    identity->virtual_partition_id = 0;
    identity->page_generation = 1;
    header = (graph_vertex_page_header_t *)(page + GRAPH_PAGE_HEAD_SIZE + GRAPH_IDENTITY_BYTES_V1);
    header->vertex_format_version = GRAPH_FORMAT_VERSION_V1;
    header->header_bytes = 24;
}

int main(void)
{
    uint8 page[GRAPH_PAGE_SIZE_8K];
    graph_page_identity_t expect;
    graph_vertex_page_header_t *header;

    fill_vertex_page(page, GRAPH_PAGE_SIZE_8K);
    expect = *(graph_page_identity_t *)(page + GRAPH_PAGE_HEAD_SIZE);
    expect_true("valid vertex page",
        graph_page_check(page, GRAPH_PAGE_SIZE_8K, GRAPH_PAGE_TYPE_VERTEX, &expect) == OG_SUCCESS);

    fill_vertex_page(page, GRAPH_PAGE_SIZE_8K);
    ((graph_page_identity_t *)(page + GRAPH_PAGE_HEAD_SIZE))->identity_version = 2;
    expect_true("unknown identity version",
        graph_page_check(page, GRAPH_PAGE_SIZE_8K, GRAPH_PAGE_TYPE_VERTEX, NULL) != OG_SUCCESS);

    fill_vertex_page(page, GRAPH_PAGE_SIZE_8K);
    ((graph_page_identity_t *)(page + GRAPH_PAGE_HEAD_SIZE))->identity_bytes = 20;
    expect_true("short identity",
        graph_page_check(page, GRAPH_PAGE_SIZE_8K, GRAPH_PAGE_TYPE_VERTEX, NULL) != OG_SUCCESS);

    fill_vertex_page(page, GRAPH_PAGE_SIZE_8K);
    header = (graph_vertex_page_header_t *)(page + GRAPH_PAGE_HEAD_SIZE + GRAPH_IDENTITY_BYTES_V1);
    header->vertex_format_version = 2;
    expect_true("unknown format version",
        graph_page_check(page, GRAPH_PAGE_SIZE_8K, GRAPH_PAGE_TYPE_VERTEX, NULL) != OG_SUCCESS);

    fill_vertex_page(page, GRAPH_PAGE_SIZE_8K);
    header = (graph_vertex_page_header_t *)(page + GRAPH_PAGE_HEAD_SIZE + GRAPH_IDENTITY_BYTES_V1);
    header->header_bytes = 28;
    expect_true("wrong header bytes",
        graph_page_check(page, GRAPH_PAGE_SIZE_8K, GRAPH_PAGE_TYPE_VERTEX, NULL) != OG_SUCCESS);

    expect_true("identity v1 writable", graph_compat_identity_writable(1, 24) == OG_TRUE);
    expect_true("identity v2 blocked", graph_compat_identity_writable(2, 24) == OG_FALSE);
    expect_true("vertex format v1 writable",
        graph_compat_format_writable(GRAPH_PAGE_TYPE_VERTEX, 1) == OG_TRUE);
    expect_true("vertex format v2 blocked",
        graph_compat_format_writable(GRAPH_PAGE_TYPE_VERTEX, 2) == OG_FALSE);

    if (g_failures != 0) {
        printf("graph compat failed %d\n", g_failures);
        return 1;
    }
    printf("graph compat ok\n");
    return 0;
}
