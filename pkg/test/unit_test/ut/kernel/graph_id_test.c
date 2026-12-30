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
 * graph_id_test.c
 *
 *
 * IDENTIFICATION
 * src/test/unit_test/ut/kernel/graph_id_test.c
 *
 * -------------------------------------------------------------------------
 */
#include "knl_graph_id.h"

#include <stdio.h>

static int g_failures = 0;

static void expect_status(const char *name, status_t actual, status_t expected)
{
    if (actual != expected) {
        printf("FAIL %s: status %d, expected %d\n", name, (int)actual, (int)expected);
        g_failures++;
    }
}

static void test_vid_roundtrip(void)
{
    graph_vid_t vid = 0;
    graph_vid_fields_t fields;

    expect_status("make vid", graph_make_vid(7, 0x01020304u, 9, &vid), OG_SUCCESS);
    if (vid != 0x0007010203040009ull) {
        printf("FAIL vid bits: 0x%llx\n", (unsigned long long)vid);
        g_failures++;
    }
    expect_status("decode vid", graph_decode_vid(vid, &fields), OG_SUCCESS);
    if (fields.virtual_partition_id != 7 || fields.local_sequence != 0x01020304u || fields.generation != 9) {
        printf("FAIL vid fields\n");
        g_failures++;
    }
}

static void test_vid_rejects_generation_zero(void)
{
    graph_vid_t vid = 0xA5A5A5A5A5A5A5A5ull;
    graph_vid_fields_t fields;

    fields.virtual_partition_id = 3;
    fields.local_sequence = 4;
    fields.generation = 5;
    expect_status("make vid gen 0", graph_make_vid(1, 2, 0, &vid), OG_ERROR);
    if (vid != 0xA5A5A5A5A5A5A5A5ull) {
        printf("FAIL make vid wrote output on error\n");
        g_failures++;
    }
    expect_status("decode vid gen 0", graph_decode_vid(0x0001000000020000ull, &fields), OG_ERROR);
    if (fields.generation != 5) {
        printf("FAIL decode vid wrote output on error\n");
        g_failures++;
    }
    expect_status("make vid null", graph_make_vid(1, 2, 1, NULL), OG_ERROR);
}

static void test_eid_roundtrip_and_limits(void)
{
    graph_id_layout_t layout;
    graph_eid_t eid = 0xA5A5A5A5A5A5A5A5ull;
    graph_eid_fields_t fields;

    layout.virtual_partition_count = 65536;
    layout.eid_layout = GRAPH_EID_LAYOUT_VP16_PAGE24_SLOT8_GEN16;
    expect_status("make eid", graph_make_eid(&layout, 65535, GRAPH_EID_LOGICAL_PAGE_MAX, 255, 65535, &eid), OG_SUCCESS);
    if (eid != 0xFFFFFFFFFFFFFFFFull) {
        printf("FAIL eid max bits: 0x%llx\n", (unsigned long long)eid);
        g_failures++;
    }
    expect_status("decode eid", graph_decode_eid(&layout, eid, &fields), OG_SUCCESS);
    if (fields.virtual_partition_id != 65535 || fields.logical_page_no != GRAPH_EID_LOGICAL_PAGE_MAX ||
        fields.slot_id != 255 || fields.generation != 65535) {
        printf("FAIL eid fields\n");
        g_failures++;
    }

    eid = 0xA5A5A5A5A5A5A5A5ull;
    expect_status("eid page overflow", graph_make_eid(&layout, 1, GRAPH_EID_LOGICAL_PAGE_MAX + 1u, 0, 1, &eid),
        OG_ERROR);
    if (eid != 0xA5A5A5A5A5A5A5A5ull) {
        printf("FAIL make eid truncated an oversized page number\n");
        g_failures++;
    }
    expect_status("eid gen 0", graph_make_eid(&layout, 1, 0, 0, 0, &eid), OG_ERROR);
    expect_status("eid vpart inside layout", graph_make_eid(&layout, 1, 0, 0, 1, &eid), OG_SUCCESS);
    layout.virtual_partition_count = 1;
    eid = 0xA5A5A5A5A5A5A5A5ull;
    expect_status("eid vpart rejected", graph_make_eid(&layout, 1, 0, 0, 1, &eid), OG_ERROR);
    if (eid != 0xA5A5A5A5A5A5A5A5ull) {
        printf("FAIL make eid wrote output when the partition was out of range\n");
        g_failures++;
    }
    layout.eid_layout = 2;
    expect_status("eid layout rejected", graph_id_layout_check(&layout), OG_ERROR);
    layout.eid_layout = GRAPH_EID_LAYOUT_VP16_PAGE24_SLOT8_GEN16;
    layout.virtual_partition_count = 3;
    expect_status("partition count not power of two", graph_id_layout_check(&layout), OG_ERROR);
}

static void test_vertex_sequence(void)
{
    uint32 sequence = 99;
    uint32 logical_page_no = 99;
    uint16 slot_id = 99;

    expect_status("sequence make", graph_vertex_sequence_make(2, 164, 7, &sequence), OG_SUCCESS);
    if (sequence != 2u * 164u + 7u) {
        printf("FAIL sequence value %u\n", sequence);
        g_failures++;
    }
    expect_status("sequence split", graph_vertex_sequence_split(sequence, 164, &logical_page_no, &slot_id), OG_SUCCESS);
    if (logical_page_no != 2 || slot_id != 7) {
        printf("FAIL sequence split\n");
        g_failures++;
    }
    sequence = 99;
    expect_status("slot out of page", graph_vertex_sequence_make(0, 164, 164, &sequence), OG_ERROR);
    if (sequence != 99) {
        printf("FAIL sequence make wrote output on error\n");
        g_failures++;
    }
    expect_status("sequence overflow", graph_vertex_sequence_make(UINT32_MAX, 2, 0, &sequence), OG_ERROR);
    expect_status("zero slots", graph_vertex_sequence_split(1, 0, &logical_page_no, &slot_id), OG_ERROR);
}

int main(void)
{
    test_vid_roundtrip();
    test_vid_rejects_generation_zero();
    test_eid_roundtrip_and_limits();
    test_vertex_sequence();
    if (g_failures != 0) {
        printf("%d graph id checks failed\n", g_failures);
        return 1;
    }
    printf("graph id checks passed\n");
    return 0;
}
