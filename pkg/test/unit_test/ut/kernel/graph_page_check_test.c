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
 * graph_page_check_test.c
 *
 *
 * IDENTIFICATION
 * src/test/unit_test/ut/kernel/graph_page_check_test.c
 *
 * -------------------------------------------------------------------------
 */
#include "knl_graph_compat.h"
#include "knl_graph_layout.h"
#include "knl_graph_persistent.h"

#include <stdio.h>
#include <string.h>

static int g_failures = 0;

static void fill_page(uint8 *page, uint8 page_type, uint8 segment_kind, uint8 header_bytes)
{
    graph_page_identity_t *identity;

    memset(page, 0, GRAPH_PAGE_SIZE_8K);
    page[6] = page_type;
    identity = (graph_page_identity_t *)(page + GRAPH_PAGE_HEAD_SIZE);
    identity->identity_version = GRAPH_IDENTITY_VERSION_V1;
    identity->identity_bytes = GRAPH_IDENTITY_BYTES_V1;
    identity->segment_kind = segment_kind;
    identity->graph_id = 11;
    identity->segment_id = 4;
    identity->logical_page_no = 2;
    identity->mapping_epoch = 1;
    identity->page_generation = 1;
    page[GRAPH_PAGE_HEAD_SIZE + GRAPH_IDENTITY_BYTES_V1] = GRAPH_FORMAT_VERSION_V1;
    page[GRAPH_PAGE_HEAD_SIZE + GRAPH_IDENTITY_BYTES_V1 + 1] = header_bytes;
}

static void check_one(const char *name, uint8 page_type, uint8 segment_kind, uint8 header_bytes)
{
    uint8 page[GRAPH_PAGE_SIZE_8K];

    fill_page(page, page_type, segment_kind, header_bytes);
    if (graph_page_check(page, GRAPH_PAGE_SIZE_8K, page_type, NULL) != OG_SUCCESS) {
        printf("FAIL %s valid\n", name);
        g_failures++;
    }
    {
        graph_page_identity_t expect = *(graph_page_identity_t *)(page + GRAPH_PAGE_HEAD_SIZE);

        ((graph_page_identity_t *)(page + GRAPH_PAGE_HEAD_SIZE))->graph_id = 99;
        if (graph_page_check(page, GRAPH_PAGE_SIZE_8K, page_type, &expect) == OG_SUCCESS) {
            printf("FAIL %s corrupt graph_id\n", name);
            g_failures++;
        }
    }
    fill_page(page, page_type, segment_kind, header_bytes);
    ((graph_page_identity_t *)(page + GRAPH_PAGE_HEAD_SIZE))->page_generation = 0;
    if (graph_page_check(page, GRAPH_PAGE_SIZE_8K, page_type, NULL) == OG_SUCCESS) {
        printf("FAIL %s generation 0\n", name);
        g_failures++;
    }
    fill_page(page, page_type, segment_kind, header_bytes);
    page[GRAPH_PAGE_HEAD_SIZE + GRAPH_IDENTITY_BYTES_V1] = 2;
    if (graph_page_check(page, GRAPH_PAGE_SIZE_8K, page_type, NULL) == OG_SUCCESS) {
        printf("FAIL %s format 2\n", name);
        g_failures++;
    }
}

int main(void)
{
    check_one("seg head", GRAPH_PAGE_TYPE_SEG_HEAD, GRAPH_SEG_VERTEX, 60);
    check_one("extent map", GRAPH_PAGE_TYPE_EXTENT_MAP, GRAPH_SEG_VERTEX, 24);
    check_one("vertex", GRAPH_PAGE_TYPE_VERTEX, GRAPH_SEG_VERTEX, 24);
    check_one("edge", GRAPH_PAGE_TYPE_EDGE, GRAPH_SEG_EDGE, 32);
    check_one("adj dir", GRAPH_PAGE_TYPE_ADJ_DIR, GRAPH_SEG_ADJ_DIRECTORY, 36);
    check_one("adj data", GRAPH_PAGE_TYPE_ADJ_DATA, GRAPH_SEG_ADJ_DATA, 56);
    check_one("free dir", GRAPH_PAGE_TYPE_FREE_DIR, GRAPH_SEG_EDGE, 32);

    if (g_failures != 0) {
        printf("graph page check failed %d\n", g_failures);
        return 1;
    }
    printf("graph page check ok\n");
    return 0;
}
