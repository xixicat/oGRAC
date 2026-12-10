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
 * graph_layout_test.c
 *
 *
 * IDENTIFICATION
 * src/test/unit_test/ut/kernel/graph_layout_test.c
 *
 * -------------------------------------------------------------------------
 */
#include "knl_graph_def.h"
#include "knl_graph_layout.h"
#include "knl_graph_persistent.h"

#include <stddef.h>
#include <stdio.h>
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

static void expect_size(const char *name, size_t actual, size_t expected)
{
    expect_u32(name, (uint32)actual, (uint32)expected);
}

static void test_struct_sizes(void)
{
    expect_size("mapping ref", sizeof(graph_mapping_page_ref_t), 16);
    expect_size("segment head", sizeof(graph_segment_head_t), 60);
    expect_size("extent entry", sizeof(graph_extent_map_entry_t), 20);
    expect_size("extent header", sizeof(graph_extent_map_header_t), 24);
    expect_size("extent child", sizeof(graph_extent_map_child_t), 16);
    expect_size("identity", sizeof(graph_page_identity_t), 24);
    expect_size("adj locator", sizeof(graph_adj_locator_t), 8);
    expect_size("page resolution", sizeof(graph_page_resolution_t), 20);
    expect_size("slot location", sizeof(graph_slot_location_t), 20);
    expect_size("vertex meta", sizeof(graph_vertex_meta_t), 16);
    expect_size("adj descriptor", sizeof(graph_adj_descriptor_t), 12);
    expect_size("vertex slot 0", sizeof(graph_vertex_slot_0_t), 48);
    expect_size("vertex slot 8", sizeof(graph_vertex_slot_8_t), 56);
    expect_size("vertex slot 16", sizeof(graph_vertex_slot_16_t), 64);
    expect_size("vertex page header", sizeof(graph_vertex_page_header_t), 24);
    expect_size("inline edge prefix", sizeof(graph_inline_edge_ref_t), 16);
    expect_size("edge meta", sizeof(graph_edge_meta_t), 16);
    expect_size("edge slot 0", sizeof(graph_edge_slot_0_t), 40);
    expect_size("edge slot 8", sizeof(graph_edge_slot_8_t), 48);
    expect_size("edge slot 16", sizeof(graph_edge_slot_16_t), 56);
    expect_size("edge slot 24", sizeof(graph_edge_slot_24_t), 64);
    expect_size("edge page header", sizeof(graph_edge_page_header_t), 32);
    expect_size("free dir header", sizeof(graph_free_dir_header_t), 32);
    expect_size("free dir index", sizeof(graph_free_dir_index_entry_t), 16);
    expect_size("adj dir entry", sizeof(graph_adj_dir_entry_t), 32);
    expect_size("adj object slot", sizeof(graph_adj_object_slot_t), 8);
    expect_size("adj dir header", sizeof(graph_adj_dir_page_header_t), 36);
    expect_size("shared owner", sizeof(graph_shared_owner_header_t), 16);
    expect_size("packed list", sizeof(graph_packed_adj_list_header_t), 16);
    expect_size("shard entry", sizeof(graph_adj_shard_entry_t), 32);
    expect_size("migration", sizeof(graph_adj_migration_t), 32);
    expect_size("adj entry", sizeof(graph_adj_entry_base_t), 16);
    expect_size("adj payload 8", sizeof(graph_adj_inline_payload_8_t), 8);
    expect_size("adj payload 16", sizeof(graph_adj_inline_payload_16_t), 16);
    expect_size("adj slot", sizeof(graph_adj_slot_t), 8);
    expect_size("adj data header", sizeof(graph_adj_data_page_header_t), 56);
}

static void test_field_offsets(void)
{
    expect_size("vertex property", offsetof(graph_vertex_slot_0_t, property_rowid), 16);
    expect_size("vertex out", offsetof(graph_vertex_slot_0_t, out_adj), 24);
    expect_size("vertex in", offsetof(graph_vertex_slot_0_t, in_adj), 36);
    expect_size("vertex inline 8", offsetof(graph_vertex_slot_8_t, inline_values), 48);
    expect_size("vertex inline 16", offsetof(graph_vertex_slot_16_t, inline_values), 48);
    expect_size("edge src", offsetof(graph_edge_slot_0_t, src_vid), 16);
    expect_size("edge dst", offsetof(graph_edge_slot_0_t, dst_vid), 24);
    expect_size("edge property", offsetof(graph_edge_slot_0_t, property_rowid), 32);
    expect_size("edge inline 8", offsetof(graph_edge_slot_8_t, inline_values), 40);
    expect_size("edge inline 16", offsetof(graph_edge_slot_16_t, inline_values), 40);
    expect_size("edge inline 24", offsetof(graph_edge_slot_24_t, inline_values), 40);
    expect_size("dir owner", offsetof(graph_adj_dir_page_header_t, owner_vid), 4);
    expect_size("dir objects", offsetof(graph_adj_dir_page_header_t, object_count), 12);
    expect_size("dir version", offsetof(graph_adj_dir_page_header_t, directory_version), 16);
    expect_size("dir free", offsetof(graph_adj_dir_page_header_t, free_begin), 20);
    expect_size("dir next", offsetof(graph_adj_dir_page_header_t, next_page), 28);
    expect_size("identity graph", offsetof(graph_page_identity_t, graph_id), 4);
    expect_size("identity logical", offsetof(graph_page_identity_t, logical_page_no), 12);
}

static void expect_layout(const char *name, uint32 page_size, uint16 slot_size, int vertex,
    uint16 slots, uint16 itl_offset, uint16 bitmap_offset, uint16 bitmap_bytes, uint16 slot_area)
{
    graph_fixed_page_layout_t layout;
    status_t status;

    if (vertex) {
        status = graph_layout_vertex_page(page_size, slot_size, 8, &layout);
    } else {
        status = graph_layout_edge_page(page_size, slot_size, 8, &layout);
    }
    expect_status(name, status, OG_SUCCESS);
    if (status != OG_SUCCESS) {
        return;
    }
    expect_u32(name, layout.slots_per_page, slots);
    if (itl_offset != 0) {
        expect_u32(name, layout.itl_offset, itl_offset);
        expect_u32(name, layout.bitmap_offset, bitmap_offset);
        expect_u32(name, layout.bitmap_bytes, bitmap_bytes);
        expect_u32(name, layout.slot_area_offset, slot_area);
    }
}

static void test_slot_counts(void)
{
    expect_layout("8k vertex 48", 8192, 48, 1, 164, 80, 272, 21, 296);
    expect_layout("8k vertex 64", 8192, 64, 1, 123, 80, 272, 16, 288);
    expect_layout("8k edge 40", 8192, 40, 0, 196, 88, 280, 25, 312);
    expect_layout("16k vertex 48", 16384, 48, 1, 334, 0, 0, 0, 0);
    expect_layout("16k vertex 64", 16384, 64, 1, 251, 0, 0, 0, 0);
    expect_layout("16k edge 40", 16384, 40, 0, 256, 88, 280, 32, 312);
    expect_layout("32k vertex 48", 32768, 48, 1, 675, 0, 0, 0, 0);
    expect_layout("32k vertex 64", 32768, 64, 1, 506, 0, 0, 0, 0);
    expect_layout("32k edge 40", 32768, 40, 0, 256, 88, 280, 32, 312);
    expect_status("odd page", graph_layout_vertex_page(4096, 48, 8, NULL), OG_ERROR);
    expect_status("edge slot 32", graph_layout_edge_page(8192, 32, 8, NULL), OG_ERROR);
    expect_status("vertex slot 40", graph_layout_vertex_page(8192, 40, 8, NULL), OG_ERROR);
}

static void test_bitmap_tail(void)
{
    uint8 bitmap[21];

    (void)memset(bitmap, 0, sizeof(bitmap));
    expect_status("tail 164", graph_bitmap_mark_tail(bitmap, 21, 164), OG_SUCCESS);
    expect_u32("tail mask", bitmap[20], 0xF0u);
    expect_u32("tail low byte", bitmap[0], 0);
    expect_status("tail length", graph_bitmap_mark_tail(bitmap, 20, 164), OG_ERROR);
}

static void test_identity_and_format(void)
{
    graph_page_identity_t identity;
    graph_identity_fields_t fields;
    uint8 header_bytes = 0;

    (void)memset(&fields, 0, sizeof(fields));
    fields.segment_kind = GRAPH_SEG_VERTEX;
    fields.graph_id = 7;
    fields.segment_id = 3;
    fields.logical_page_no = 9;
    fields.mapping_epoch = 4;
    fields.virtual_partition_id = 2;
    fields.page_generation = 1;
    expect_status("identity init", graph_page_identity_init(&identity, &fields), OG_SUCCESS);
    expect_u32("identity version", identity.identity_version, GRAPH_IDENTITY_VERSION_V1);
    expect_u32("identity bytes", identity.identity_bytes, GRAPH_IDENTITY_BYTES_V1);
    expect_status("identity verify", graph_page_identity_verify(&identity, &identity), OG_SUCCESS);

    identity.identity_version = 2;
    expect_status("unknown identity", graph_page_identity_verify(&identity, NULL), OG_ERROR);
    identity.identity_version = GRAPH_IDENTITY_VERSION_V1;
    identity.identity_bytes = 28;
    expect_status("identity length", graph_page_identity_verify(&identity, NULL), OG_ERROR);
    fields.page_generation = 0;
    expect_status("generation 0", graph_page_identity_init(&identity, &fields), OG_ERROR);

    expect_status("vertex format",
        graph_page_header_bytes(GRAPH_PAGE_TYPE_VERTEX, GRAPH_FORMAT_VERSION_V1, &header_bytes), OG_SUCCESS);
    expect_u32("vertex header", header_bytes, 24);
    expect_status("format match",
        graph_page_format_check(GRAPH_PAGE_TYPE_VERTEX, GRAPH_FORMAT_VERSION_V1, 24), OG_SUCCESS);
    expect_status("format length",
        graph_page_format_check(GRAPH_PAGE_TYPE_VERTEX, GRAPH_FORMAT_VERSION_V1, 28), OG_ERROR);
    expect_status("format 0", graph_page_header_bytes(GRAPH_PAGE_TYPE_EDGE, 0, &header_bytes), OG_ERROR);
    expect_status("format 2", graph_page_header_bytes(GRAPH_PAGE_TYPE_EDGE, 2, &header_bytes), OG_ERROR);
    expect_status("format 255",
        graph_page_header_bytes(GRAPH_PAGE_TYPE_ADJ_DATA, GRAPH_FORMAT_VERSION_RESERVED, &header_bytes), OG_ERROR);
    expect_status("format type", graph_page_header_bytes(1, GRAPH_FORMAT_VERSION_V1, &header_bytes), OG_ERROR);
    expect_status("seg head bytes",
        graph_page_format_check(GRAPH_PAGE_TYPE_SEG_HEAD, GRAPH_FORMAT_VERSION_V1, 60), OG_SUCCESS);
    expect_status("extent bytes",
        graph_page_format_check(GRAPH_PAGE_TYPE_EXTENT_MAP, GRAPH_FORMAT_VERSION_V1, 24), OG_SUCCESS);
    expect_status("edge bytes", graph_page_format_check(GRAPH_PAGE_TYPE_EDGE, GRAPH_FORMAT_VERSION_V1, 32), OG_SUCCESS);
    expect_status("adj dir bytes",
        graph_page_format_check(GRAPH_PAGE_TYPE_ADJ_DIR, GRAPH_FORMAT_VERSION_V1, 36), OG_SUCCESS);
    expect_status("adj data bytes",
        graph_page_format_check(GRAPH_PAGE_TYPE_ADJ_DATA, GRAPH_FORMAT_VERSION_V1, 56), OG_SUCCESS);
    expect_status("free dir bytes",
        graph_page_format_check(GRAPH_PAGE_TYPE_FREE_DIR, GRAPH_FORMAT_VERSION_V1, 32), OG_SUCCESS);
}

static graph_vertex_def_t vertex_def(uint8 budget, uint8 projections, uint16 width)
{
    graph_vertex_def_t def;

    def.inline_budget = budget;
    def.projection_count = projections;
    def.encoded_width = width;
    return def;
}

static graph_edge_def_t edge_def_clear(void)
{
    graph_edge_def_t def;

    (void)memset(&def, 0, sizeof(def));
    def.slot_profile = GRAPH_EDGE_PROFILE_AUTO;
    return def;
}

static void test_definitions(void)
{
    graph_vertex_def_t vertex;
    graph_edge_def_t edge;

    vertex = vertex_def(0, 0, 0);
    expect_status("vertex compact", graph_validate_vertex_def(&vertex), OG_SUCCESS);
    vertex = vertex_def(8, 1, 8);
    expect_status("vertex inline 8", graph_validate_vertex_def(&vertex), OG_SUCCESS);
    vertex = vertex_def(0, 1, 1);
    expect_status("vertex budget 0", graph_validate_vertex_def(&vertex), OG_ERROR);
    vertex = vertex_def(8, 1, 9);
    expect_status("vertex too wide", graph_validate_vertex_def(&vertex), OG_ERROR);
    vertex = vertex_def(12, 0, 0);
    expect_status("vertex budget 12", graph_validate_vertex_def(&vertex), OG_ERROR);
    vertex = vertex_def(16, 9, 1);
    expect_status("vertex projections", graph_validate_vertex_def(&vertex), OG_ERROR);
    expect_status("vertex null", graph_validate_vertex_def(NULL), OG_ERROR);

    edge = edge_def_clear();
    expect_status("edge auto 0", graph_validate_edge_def(&edge), OG_SUCCESS);
    edge.encoded_width = 16;
    edge.projection_count = 1;
    expect_status("edge auto 16", graph_validate_edge_def(&edge), OG_SUCCESS);
    edge.encoded_width = 25;
    expect_status("edge auto 25", graph_validate_edge_def(&edge), OG_ERROR);

    edge = edge_def_clear();
    edge.slot_profile = GRAPH_EDGE_PROFILE_COMPACT;
    edge.encoded_width = 1;
    edge.projection_count = 1;
    expect_status("edge compact overflow", graph_validate_edge_def(&edge), OG_ERROR);

    edge = edge_def_clear();
    edge.out_encoded_width = 6;
    edge.out_projection_count = 1;
    expect_status("edge out 8", graph_validate_edge_def(&edge), OG_SUCCESS);
    edge.out_encoded_width = 7;
    expect_status("edge out 16", graph_validate_edge_def(&edge), OG_SUCCESS);
    edge.out_encoded_width = 15;
    expect_status("edge out 15", graph_validate_edge_def(&edge), OG_ERROR);

    edge = edge_def_clear();
    edge.out_projection_count = 1;
    edge.out_encoded_width = 4;
    edge.out_sort_key = 0x80;
    edge.out_sort_desc = 1;
    expect_status("edge sort", graph_validate_edge_def(&edge), OG_SUCCESS);
    edge.out_sort_key = 0x00;
    expect_status("edge sort desc", graph_validate_edge_def(&edge), OG_ERROR);
    edge.out_sort_key = 0x88;
    edge.out_sort_desc = 0;
    expect_status("edge sort bits", graph_validate_edge_def(&edge), OG_ERROR);
    expect_status("edge null", graph_validate_edge_def(NULL), OG_ERROR);
}

int main(void)
{
    test_struct_sizes();
    test_field_offsets();
    test_slot_counts();
    test_bitmap_tail();
    test_identity_and_format();
    test_definitions();
    if (g_failures != 0) {
        printf("%d graph layout checks failed\n", g_failures);
        return 1;
    }
    printf("graph layout checks passed\n");
    return 0;
}
