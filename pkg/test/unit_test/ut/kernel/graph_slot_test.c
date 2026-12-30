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
 * graph_slot_test.c
 *
 *
 * IDENTIFICATION
 * src/test/unit_test/ut/kernel/graph_slot_test.c
 *
 * -------------------------------------------------------------------------
 */
#include "knl_graph_slot.h"

#include <stdio.h>
#include <string.h>

static int g_failures = 0;

static void expect_true(const char *name, int value)
{
    if (!value) {
        printf("FAIL %s\n", name);
        g_failures++;
    }
}

static void test_format_and_lsb(void)
{
    uint8 page[GRAPH_PAGE_SIZE_8K];
    graph_fixed_page_layout_t layout;
    graph_page_identity_t identity;
    graph_vertex_page_header_t *header = NULL;
    uint16 slot = 0;

    memset(&identity, 0, sizeof(identity));
    identity.identity_version = 1;
    identity.identity_bytes = (uint8)sizeof(identity);
    identity.segment_kind = GRAPH_SEG_VERTEX;
    identity.page_generation = 1;
    expect_true("layout", graph_layout_vertex_page(GRAPH_PAGE_SIZE_8K, 48, GRAPH_VERTEX_ITL_CAPACITY, &layout) ==
        OG_SUCCESS);
    expect_true("slots 164", layout.slots_per_page == 164);
    expect_true("format", graph_slot_format(page, GRAPH_PAGE_SIZE_8K, 48, GRAPH_VERTEX_ITL_CAPACITY, &identity) ==
        OG_SUCCESS);
    header = graph_slot_header(page, GRAPH_PAGE_SIZE_8K);
    expect_true("header", header != NULL && header->slots_per_page == 164 && header->free_hint == 0 &&
        header->used_slots == 0);
    expect_true("alloc0", graph_slot_alloc(page, GRAPH_PAGE_SIZE_8K, &slot, 0, 1, 1) == OG_SUCCESS && slot == 0);
    expect_true("lsb", (page[header->bitmap_offset] & 0x01) != 0);
    expect_true("hint1", header->free_hint == 1 && header->used_slots == 1);
}

static void test_two_tx_undo(void)
{
    uint8 page[GRAPH_PAGE_SIZE_8K];
    graph_page_identity_t identity;
    graph_vertex_page_header_t *header = NULL;
    uint8 before[64];
    uint16 slot = 0;
    uint16 second = 0;

    memset(&identity, 0, sizeof(identity));
    identity.identity_version = 1;
    identity.identity_bytes = (uint8)sizeof(identity);
    identity.segment_kind = GRAPH_SEG_VERTEX;
    identity.page_generation = 1;
    memset(before, 0, sizeof(before));
    expect_true("format", graph_slot_format(page, GRAPH_PAGE_SIZE_8K, 48, GRAPH_VERTEX_ITL_CAPACITY, &identity) ==
        OG_SUCCESS);
    expect_true("a", graph_slot_alloc(page, GRAPH_PAGE_SIZE_8K, &slot, 0, 1, 1) == OG_SUCCESS);
    expect_true("b", graph_slot_alloc(page, GRAPH_PAGE_SIZE_8K, &second, 1, 1, 1) == OG_SUCCESS && second == 1);
    expect_true("undo a", graph_slot_undo_alloc(page, GRAPH_PAGE_SIZE_8K, slot, before, 48) == OG_SUCCESS);
    header = graph_slot_header(page, GRAPH_PAGE_SIZE_8K);
    expect_true("bit0 clear", graph_slot_bit(page, GRAPH_PAGE_SIZE_8K, 0) == 0);
    expect_true("bit1 stays", graph_slot_bit(page, GRAPH_PAGE_SIZE_8K, 1) == 1);
    expect_true("used 1", header->used_slots == 1);
}

static void test_full_and_wrap(void)
{
    uint8 page[GRAPH_PAGE_SIZE_8K];
    graph_page_identity_t identity;
    graph_vertex_page_header_t *header = NULL;
    uint8 before[64];
    uint16 slot = 0;
    uint16 i;

    memset(&identity, 0, sizeof(identity));
    identity.identity_version = 1;
    identity.identity_bytes = (uint8)sizeof(identity);
    identity.segment_kind = GRAPH_SEG_VERTEX;
    identity.page_generation = 1;
    memset(before, 0, sizeof(before));
    expect_true("format", graph_slot_format(page, GRAPH_PAGE_SIZE_8K, 48, GRAPH_VERTEX_ITL_CAPACITY, &identity) ==
        OG_SUCCESS);
    header = graph_slot_header(page, GRAPH_PAGE_SIZE_8K);
    for (i = 0; i < header->slots_per_page; i++) {
        if (graph_slot_alloc(page, GRAPH_PAGE_SIZE_8K, &slot, 0, 1, 1) != OG_SUCCESS || slot != i) {
            expect_true("fill", 0);
            return;
        }
    }
    expect_true("full hint", header->free_hint == 65535 && header->used_slots == header->slots_per_page);
    expect_true("full reject", graph_slot_alloc(page, GRAPH_PAGE_SIZE_8K, &slot, 0, 1, 1) != OG_SUCCESS);
    expect_true("undo 5", graph_slot_undo_alloc(page, GRAPH_PAGE_SIZE_8K, 5, before, 48) == OG_SUCCESS);
    expect_true("hint after undo", header->free_hint == 5);
    header->free_hint = 9;
    expect_true("wrap alloc", graph_slot_alloc(page, GRAPH_PAGE_SIZE_8K, &slot, 0, 1, 1) == OG_SUCCESS && slot == 5);
    expect_true("full again", header->free_hint == 65535);
}

static void test_phase1_hwm(void)
{
    uint32 page = 99;
    uint32 hwm = 99;

    expect_true("first", graph_slot_phase1_target(0, 0, &page, &hwm) == OG_SUCCESS && page == 0 && hwm == 1);
    expect_true("last open", graph_slot_phase1_target(2, 0, &page, &hwm) == OG_SUCCESS && page == 1 && hwm == 2);
    expect_true("last full", graph_slot_phase1_target(2, 1, &page, &hwm) == OG_SUCCESS && page == 2 && hwm == 3);
}

int main(void)
{
    test_format_and_lsb();
    test_two_tx_undo();
    test_full_and_wrap();
    test_phase1_hwm();
    if (g_failures != 0) {
        printf("graph slot failures %d\n", g_failures);
        return 1;
    }
    printf("graph slot ok\n");
    return 0;
}
