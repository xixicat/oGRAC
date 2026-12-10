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
 * graph_extent_test.c
 *
 *
 * IDENTIFICATION
 * src/test/unit_test/ut/kernel/graph_extent_test.c
 *
 * -------------------------------------------------------------------------
 */
#include "knl_graph_extent.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int g_failures = 0;

static void expect_status(const char *name, status_t actual, status_t expected)
{
    if (actual != expected) {
        printf("FAIL %s: status %d, expected %d\n", name, (int)actual, (int)expected);
        g_failures++;
    }
}

static void expect_u32(const char *name, uint32 actual, uint32 expected)
{
    if (actual != expected) {
        printf("FAIL %s: %u, expected %u\n", name, actual, expected);
        g_failures++;
    }
}

static void expect_u64(const char *name, uint64 actual, uint64 expected)
{
    if (actual != expected) {
        printf("FAIL %s: %llu, expected %llu\n", name, (unsigned long long)actual, (unsigned long long)expected);
        g_failures++;
    }
}

static void pack_page(pagid_data_t dst, uint16 file, uint32 page)
{
    page_id_t id;

    id.page = page;
    id.file = file;
    id.aligned = 0;
    (void)memcpy(dst, &id, sizeof(pagid_data_t));
}

static graph_extent_map_entry_t make_entry(uint16 file, uint32 page, uint16 count)
{
    graph_extent_map_entry_t entry;

    (void)memset(&entry, 0, sizeof(entry));
    pack_page(entry.physical_first_page, file, page);
    entry.page_count = count;
    entry.extent_epoch = 1;
    entry.mapping_version = 1;
    entry.allocation_generation = 1;
    entry.flags = GRAPH_EXTENT_PRESENT;
    return entry;
}

static void test_coverage(void)
{
    uint32 extent_no;
    uint32 offset;
    uint8 level;
    uint64 coverage;

    expect_status("split 0", graph_logical_page_split(0, 128, &extent_no, &offset), OG_SUCCESS);
    expect_u32("extent 0", extent_no, 0);
    expect_u32("offset 0", offset, 0);
    expect_status("level 0", graph_extent_root_level(extent_no, &level), OG_SUCCESS);
    expect_u32("root level 0", level, 0);
    expect_status("cov 0", graph_extent_level_coverage(level, &coverage), OG_SUCCESS);
    expect_u64("coverage 0", coverage, 256);

    expect_status("split ffffff", graph_logical_page_split(0xFFFFFFU, 128, &extent_no, &offset), OG_SUCCESS);
    expect_u32("extent ffffff", extent_no, 131071);
    expect_u32("offset ffffff", offset, 127);
    expect_status("level ffffff", graph_extent_root_level(extent_no, &level), OG_SUCCESS);
    expect_u32("root level ffffff", level, 2);
    expect_status("cov ffffff", graph_extent_level_coverage(level, &coverage), OG_SUCCESS);
    expect_u64("coverage ffffff", coverage, 16777216ULL);

    expect_status("split max", graph_logical_page_split(0xFFFFFFFFU, 128, &extent_no, &offset), OG_SUCCESS);
    expect_u32("extent max", extent_no, 33554431);
    expect_u32("offset max", offset, 127);
    expect_status("level max", graph_extent_root_level(extent_no, &level), OG_SUCCESS);
    expect_u32("root level max", level, 3);
    expect_status("cov max", graph_extent_level_coverage(level, &coverage), OG_SUCCESS);
    expect_u64("coverage max", coverage, 4294967296ULL);
    expect_status("level 7", graph_extent_level_coverage(7, &coverage), OG_ERROR);
    expect_status("odd extent", graph_logical_page_split(1, 3, &extent_no, &offset), OG_ERROR);
}

static void test_entry_reject(void)
{
    graph_extent_map_entry_t entry = make_entry(1, 90, 20);
    page_id_t physical;

    entry.flags = 0;
    expect_status("missing present", graph_extent_entry_accept(&entry, 0, 128, 1000, &physical), OG_ERROR);
    entry.flags = (uint16)(GRAPH_EXTENT_PRESENT | GRAPH_EXTENT_RETIRED);
    expect_status("retired", graph_extent_entry_accept(&entry, 0, 128, 1000, &physical), OG_ERROR);
    entry.flags = GRAPH_EXTENT_PRESENT;
    expect_status("offset past count", graph_extent_entry_accept(&entry, 20, 128, 1000, &physical), OG_ERROR);
    expect_status("cross file", graph_extent_entry_accept(&entry, 0, 128, 100, &physical), OG_ERROR);
    entry = make_entry(1, 0xFFFFFFF0U, 32);
    expect_status("page wrap", graph_extent_entry_accept(&entry, 0, 128, 0xFFFFFFFFU, &physical), OG_ERROR);
    entry = make_entry(1, 90, 10);
    expect_status("accept", graph_extent_entry_accept(&entry, 9, 128, 100, &physical), OG_SUCCESS);
    expect_u32("physical page", physical.page, 99);
    expect_u32("physical file", physical.file, 1);
}

static void resolve_page(const graph_extent_image_t *image, const char *name, uint32 logical_page, uint32 expect_page)
{
    graph_page_resolution_t out;

    expect_status(name, graph_page_resolve(image, logical_page, 100000, &out), OG_SUCCESS);
    expect_u32(name, out.physical_page_id.page, expect_page);
}

static void test_crash_and_radix(void)
{
    graph_extent_image_t *image;
    graph_extent_map_entry_t extent0 = make_entry(1, 1000, 128);
    graph_extent_map_entry_t extent256 = make_entry(1, 2000, 128);
    graph_extent_map_entry_t extent_max = make_entry(1, 3000, 128);
    graph_page_resolution_t out;
    uint16 root_id;
    page_id_t root_page;
    uint16 saved_generation;
    uint32 page;
    uint32 extent_no;
    uint32 offset;

    image = (graph_extent_image_t *)calloc(1, sizeof(*image));
    if (image == NULL) {
        printf("FAIL alloc image\n");
        g_failures++;
        return;
    }
    expect_status("init", graph_extent_image_init(image, 7, 1, GRAPH_SEG_VERTEX), OG_SUCCESS);
    expect_status("commit 0", graph_extent_write(image, 0, &extent0, GRAPH_WRITE_COMMIT), OG_SUCCESS);
    expect_status("format only", graph_extent_write(image, 256, &extent256, GRAPH_WRITE_FORMAT), OG_SUCCESS);
    expect_status("recover format", graph_extent_recover(image), OG_SUCCESS);
    resolve_page(image, "old page 0 after format", 0, 1000);
    expect_status("new hidden after format", graph_page_resolve(image, 256U * 128U, 100000, &out), OG_ERROR);

    expect_status("publish only", graph_extent_write(image, 256, &extent256, GRAPH_WRITE_PUBLISH), OG_SUCCESS);
    expect_status("recover publish", graph_extent_recover(image), OG_SUCCESS);
    resolve_page(image, "old page 0 after publish", 0, 1000);
    expect_status("new hidden after publish", graph_page_resolve(image, 256U * 128U, 100000, &out), OG_ERROR);

    expect_status("commit 256", graph_extent_write(image, 256, &extent256, GRAPH_WRITE_COMMIT), OG_SUCCESS);
    expect_status("recover radix", graph_extent_recover(image), OG_SUCCESS);
    (void)memcpy(&root_page, image->published_root.physical_page_id, sizeof(pagid_data_t));
    root_id = (uint16)root_page.page;
    expect_u32("second level", image->nodes[root_id].header.level, 1);
    for (page = 0; page < 128; page++) {
        resolve_page(image, "extent 0 page", page, 1000 + page);
    }
    for (page = 0; page < 128; page++) {
        resolve_page(image, "extent 256 page", 256U * 128U + page, 2000 + page);
    }
    expect_status("missing extent", graph_page_resolve(image, 128, 100000, &out), OG_ERROR);

    saved_generation = image->nodes[root_id].page_generation;
    image->nodes[root_id].page_generation++;
    expect_status("generation mismatch", graph_page_resolve(image, 0, 100000, &out), OG_EAGAIN);
    image->nodes[root_id].page_generation = saved_generation;
    image->nodes[root_id].header.flags = 1;
    expect_status("header flags", graph_page_resolve(image, 0, 100000, &out), OG_ERROR);
    image->nodes[root_id].header.flags = 0;

    expect_status("split max page", graph_logical_page_split(0xFFFFFFFFU, 128, &extent_no, &offset), OG_SUCCESS);
    expect_status("commit max", graph_extent_write(image, extent_no, &extent_max, GRAPH_WRITE_COMMIT), OG_SUCCESS);
    expect_status("recover max", graph_extent_recover(image), OG_SUCCESS);
    resolve_page(image, "page max", 0xFFFFFFFFU, 3127);
    resolve_page(image, "page 0 still", 0, 1000);
    (void)memcpy(&root_page, image->published_root.physical_page_id, sizeof(pagid_data_t));
    expect_u32("level 3", image->nodes[root_page.page].header.level, 3);
    free(image);
}

static void test_segment_and_guard(void)
{
    graph_segment_catalog_t row;
    graph_segment_head_t head;
    graph_page_identity_t identity;
    page_id_t entry;
    page_id_t other;
    uint32 logical_page;
    graph_mapping_guard_t guard;

    (void)memset(&row, 0, sizeof(row));
    entry.page = 10;
    entry.file = 2;
    entry.aligned = 0;
    other.page = 99;
    other.file = 8;
    other.aligned = 0;
    expect_status("open", graph_segment_open(&row, &head, &identity, 7, 3, GRAPH_SEG_VERTEX, 4, entry), OG_SUCCESS);
    expect_u32("graph", row.graph_id, 7);
    expect_u32("vpart", row.virtual_partition_id, 3);
    expect_u32("kind", row.segment_kind, GRAPH_SEG_VERTEX);
    expect_u32("segment", row.segment_id, 1);
    expect_u32("space", row.tablespace_id, 4);
    expect_u32("file", row.entry_file, 2);
    expect_u32("page", row.entry_page, 10);
    expect_status("open again", graph_segment_open(&row, &head, &identity, 7, 3, GRAPH_SEG_VERTEX, 4, other),
        OG_SUCCESS);
    expect_u32("entry stays", row.entry_page, 10);
    expect_u32("head flags", head.flags, 0);
    expect_u32("extent pages", head.logical_extent_pages, 128);
    expect_u32("identity page", identity.logical_page_no, 0xFFFFFFFFU);

    head.next_logical_page_no = 0xFFFFFFU;
    expect_status("last edge", graph_segment_alloc_logical_page(&head, GRAPH_SEG_EDGE, &logical_page), OG_SUCCESS);
    expect_u32("edge page", logical_page, 0xFFFFFFU);
    expect_status("edge overflow", graph_segment_alloc_logical_page(&head, GRAPH_SEG_EDGE, &logical_page), OG_ERROR);

    (void)memset(&guard, 0, sizeof(guard));
    expect_status("guard", graph_mapping_guard_enter(&guard, 1), OG_SUCCESS);
    expect_status("guard busy", graph_mapping_guard_enter(&guard, 2), OG_ERROR);
    expect_status("guard leave", graph_mapping_guard_leave(&guard, 1), OG_SUCCESS);
    expect_status("guard other", graph_mapping_guard_enter(&guard, 2), OG_SUCCESS);
}

int main(void)
{
    test_coverage();
    test_entry_reject();
    test_crash_and_radix();
    test_segment_and_guard();
    if (g_failures != 0) {
        printf("%d failure(s)\n", g_failures);
        return 1;
    }
    printf("graph extent ok\n");
    return 0;
}
