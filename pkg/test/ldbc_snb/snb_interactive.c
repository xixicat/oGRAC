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
 * snb_interactive.c
 *
 *
 * IDENTIFICATION
 * test/ldbc_snb/snb_interactive.c
 *
 * -------------------------------------------------------------------------
 */
#include "knl_graph_snb.h"
#include <stdio.h>

int main(int argc, char **argv)
{
    snb_graph_t *graph = NULL;
    snb_interactive_result_t result;
    if (argc != 2) {
        fprintf(stderr, "usage: snb_interactive <ldbc-test-data>\n");
        return 1;
    }
    if (snb_graph_create(&graph) != OG_SUCCESS) {
        return 1;
    }
    if (snb_interactive_execute(graph, argv[1], &result) != OG_SUCCESS) {
        snb_graph_destroy(graph);
        return 1;
    }
    printf("people=%u messages=%u knows_pairs=%u vertices=%u edges=%u\n", result.people, result.messages,
        result.knows_pairs, result.vertices, result.edges);
    printf("interactive cases before updates=%u after updates=%u updates=%u\n", result.cases_before,
        result.cases_after, result.updates);
    printf("ldbc snb interactive cases passed\n");
    snb_graph_destroy(graph);
    return 0;
}
