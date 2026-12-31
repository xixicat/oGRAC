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
 * graph_catalog_ddl_test.c
 *
 *
 * IDENTIFICATION
 * src/test/unit_test/ut/kernel/graph_catalog_ddl_test.c
 *
 * -------------------------------------------------------------------------
 */
#include "knl_graph_catalog.h"

#include <stdio.h>

static int g_failures = 0;

static void expect_status(const char *name, status_t actual, status_t expected)
{
    if (actual != expected) {
        printf("FAIL %s: status %d, expected %d\n", name, (int)actual, (int)expected);
        g_failures++;
    }
}

static void expect_u16(const char *name, uint16 actual, uint16 expected)
{
    if (actual != expected) {
        printf("FAIL %s: %u, expected %u\n", name, (unsigned)actual, (unsigned)expected);
        g_failures++;
    }
}

static void check_partitions(void)
{
    expect_status("65536/1024", graph_check_partition_counts(65536, 1024), OG_SUCCESS);
    expect_status("65536/65536", graph_check_partition_counts(65536, 65536), OG_SUCCESS);
    expect_status("8/1", graph_check_partition_counts(8, 1), OG_SUCCESS);
    expect_status("not power of two", graph_check_partition_counts(3, 1), OG_ERROR);
    expect_status("placement not power of two", graph_check_partition_counts(1024, 3), OG_ERROR);
    expect_status("placement does not divide", graph_check_partition_counts(8, 16), OG_ERROR);
    expect_status("zero", graph_check_partition_counts(0, 1), OG_ERROR);
    expect_status("above 65536", graph_check_partition_counts(131072, 1), OG_ERROR);
}

static void check_inline_size(void)
{
    uint16 slot = 0;

    expect_status("inline 0", graph_check_vertex_inline_size(0, &slot), OG_SUCCESS);
    expect_u16("slot 48", slot, 48);
    expect_status("inline 8", graph_check_vertex_inline_size(8, &slot), OG_SUCCESS);
    expect_u16("slot 56", slot, 56);
    expect_status("inline 16", graph_check_vertex_inline_size(16, &slot), OG_SUCCESS);
    expect_u16("slot 64", slot, 64);
    expect_status("inline 4", graph_check_vertex_inline_size(4, &slot), OG_ERROR);
    expect_status("inline 32", graph_check_vertex_inline_size(32, &slot), OG_ERROR);
    expect_status("null slot", graph_check_vertex_inline_size(0, NULL), OG_ERROR);
}

static void check_ordinal(void)
{
    uint8 ordinal = 0;

    expect_status("first common", graph_alloc_common_ordinal(0, OG_TRUE, &ordinal), OG_SUCCESS);
    expect_u16("ordinal 0", ordinal, 0);
    expect_status("last common", graph_alloc_common_ordinal(30, OG_TRUE, &ordinal), OG_SUCCESS);
    expect_u16("ordinal 30", ordinal, 30);
    expect_status("32nd common", graph_alloc_common_ordinal(31, OG_TRUE, &ordinal), OG_ERROR);
    expect_status("uncommon", graph_alloc_common_ordinal(31, OG_FALSE, &ordinal), OG_SUCCESS);
    expect_u16("ordinal 255", ordinal, 255);
    expect_status("uncommon early", graph_alloc_common_ordinal(0, OG_FALSE, &ordinal), OG_SUCCESS);
    expect_u16("ordinal 255 again", ordinal, 255);
    expect_status("null ordinal", graph_alloc_common_ordinal(0, OG_TRUE, NULL), OG_ERROR);
}

static void check_clause_flags(void)
{
    expect_status("no clause", graph_ddl_reject_unsupported(0), OG_SUCCESS);
    expect_status("inline", graph_ddl_reject_unsupported(GRAPH_DDL_INLINE_PROPERTIES), OG_SUCCESS);
    expect_status("sort", graph_ddl_reject_unsupported(GRAPH_DDL_SORT_BY), OG_SUCCESS);
    expect_status("super node", graph_ddl_reject_unsupported(GRAPH_DDL_SUPER_NODE_POLICY), OG_SUCCESS);
    expect_status("all three",
        graph_ddl_reject_unsupported(GRAPH_DDL_INLINE_PROPERTIES | GRAPH_DDL_SORT_BY | GRAPH_DDL_SUPER_NODE_POLICY),
        OG_SUCCESS);
}

int main(void)
{
    check_partitions();
    check_inline_size();
    check_ordinal();
    check_clause_flags();
    if (g_failures != 0) {
        printf("%d graph catalog ddl checks failed\n", g_failures);
        return 1;
    }
    printf("graph catalog ddl checks passed\n");
    return 0;
}
