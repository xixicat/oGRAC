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
 * knl_graph_persistent.h
 *
 *
 * IDENTIFICATION
 * src/upgrade_check/knl_graph_persistent.h
 *
 * -------------------------------------------------------------------------
 */
#ifndef __KNL_GRAPH_PERSISTENT_H__
#define __KNL_GRAPH_PERSISTENT_H__

#include "cm_defs.h"
#include "knl_defs_persistent.h"
#include "knl_graph_id.h"

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

#define GRAPH_PAGE_HEAD_SIZE 32u
#define GRAPH_PAGE_TAIL_SIZE 8u
#define GRAPH_PCR_ITL_SIZE 24u
#define GRAPH_IDENTITY_VERSION_V1 1u
#define GRAPH_IDENTITY_BYTES_V1 24u
#define GRAPH_FORMAT_VERSION_V1 1u
#define GRAPH_FORMAT_VERSION_RESERVED 255u
#define GRAPH_EDGE_SLOTS_PER_PAGE_MAX 256u

#define GRAPH_SEG_VERTEX 1u
#define GRAPH_SEG_EDGE 2u
#define GRAPH_SEG_ADJ_DIRECTORY 3u
#define GRAPH_SEG_ADJ_DATA 4u

#define GRAPH_VERTEX_FLAG_ALLOCATED 0x0001u
#define GRAPH_VERTEX_FLAG_DELETED 0x0002u
#define GRAPH_VERTEX_FLAG_HAS_PROPERTY_ROW 0x0004u
#define GRAPH_VERTEX_FLAG_OUT_ADJ_PRESENT 0x0008u
#define GRAPH_VERTEX_FLAG_IN_ADJ_PRESENT 0x0010u
#define GRAPH_VERTEX_FLAG_SUPERNODE 0x0020u
#define GRAPH_VERTEX_FLAG_MIGRATING 0x0040u
#define GRAPH_VERTEX_FLAG_FROZEN 0x0080u
#define GRAPH_VERTEX_FLAG_RETIRED 0x0100u

#define GRAPH_ADJ_MODE_NONE 0u
#define GRAPH_ADJ_MODE_DIRECT 1u
#define GRAPH_ADJ_MODE_PACKED 2u
#define GRAPH_ADJ_MODE_EXTERNAL 3u
#define GRAPH_ADJ_MODE_SHARDED 4u
#define GRAPH_ADJ_MODE_MIGRATING 5u
#define GRAPH_ADJ_MODE_OUT_MASK 0x0fu
#define GRAPH_ADJ_MODE_IN_SHIFT 4u

#define GRAPH_EDGE_FLAG_ALLOCATED 0x0001u
#define GRAPH_EDGE_FLAG_DELETED 0x0002u
#define GRAPH_EDGE_FLAG_RETIRED 0x0004u
#define GRAPH_EDGE_FLAG_HAS_PROPERTY_ROW 0x0008u
#define GRAPH_EDGE_FLAG_OUT_ADJ_COPY 0x0010u
#define GRAPH_EDGE_FLAG_IN_ADJ_COPY 0x0020u
#define GRAPH_EDGE_FLAG_TEMPORAL 0x0040u
#define GRAPH_EDGE_FLAG_HAS_VECTOR_REF 0x0080u
#define GRAPH_EDGE_FLAG_MIGRATING 0x0100u

#define GRAPH_EDGE_PROP_NONE 0u
#define GRAPH_EDGE_PROP_CANONICAL_SLOT 1u
#define GRAPH_EDGE_PROP_SLOT_AND_ROW 2u
#define GRAPH_EDGE_PROP_PROPERTY_ROW 3u
#define GRAPH_EDGE_PROP_LOB 4u
#define GRAPH_EDGE_PROP_VECTOR_REF 5u

#define GRAPH_FREE_DIR_INDEX 1u
#define GRAPH_FREE_DIR_STACK 2u

#define GRAPH_ADJ_ENTRY_16 0u
#define GRAPH_ADJ_ENTRY_24 1u
#define GRAPH_ADJ_ENTRY_32 2u

#define GRAPH_ADJ_OBJECT_DIR_ENTRY 1u
#define GRAPH_ADJ_OBJECT_OWNER_LISTS 2u
#define GRAPH_ADJ_OBJECT_TYPE_LIST 3u
#define GRAPH_ADJ_OBJECT_SHARD_ARRAY 4u
#define GRAPH_ADJ_OBJECT_MIGRATION 5u

#pragma pack(4)

typedef struct st_graph_mapping_page_ref {
    pagid_data_t physical_page_id;
    uint16 flags;
    uint32 ref_epoch;
    uint16 page_generation;
    uint16 reserved_zero;
} graph_mapping_page_ref_t;

typedef struct st_graph_segment_head {
    uint8 segment_format_version;
    uint8 header_bytes;
    uint16 virtual_partition_id;
    uint32 graph_id;
    uint32 segment_id;
    graph_mapping_page_ref_t extent_map_root;
    uint32 next_logical_page_no;
    uint32 allocated_page_count;
    uint32 retired_page_count;
    uint32 route_epoch;
    uint16 default_slot_size;
    uint16 default_slots_per_page;
    uint16 fixed_itl_capacity;
    uint16 flags;
    uint16 logical_extent_pages;
    uint16 reserved_zero;
    uint32 free_layout_directory;
} graph_segment_head_t;

typedef struct st_graph_extent_map_entry {
    pagid_data_t physical_first_page;
    uint16 page_count;
    uint32 extent_epoch;
    uint32 mapping_version;
    uint16 allocation_generation;
    uint16 flags;
} graph_extent_map_entry_t;

typedef struct st_graph_extent_map_header {
    uint8 extent_map_format_version;
    uint8 header_bytes;
    uint8 level;
    uint8 reserved_zero;
    uint32 graph_id;
    uint32 segment_id;
    uint32 base_logical_extent_no;
    uint16 entry_count;
    uint16 flags;
    uint32 chunk_epoch;
} graph_extent_map_header_t;

typedef graph_mapping_page_ref_t graph_extent_map_child_t;

typedef struct st_graph_page_identity {
    uint8 identity_version;
    uint8 identity_bytes;
    uint8 segment_kind;
    uint8 reserved_zero;
    uint32 graph_id;
    uint32 segment_id;
    uint32 logical_page_no;
    uint32 mapping_epoch;
    uint16 virtual_partition_id;
    uint16 page_generation;
} graph_page_identity_t;

typedef struct st_graph_adj_locator {
    uint32 logical_page_no;
    uint16 object_slot;
    uint16 generation;
} graph_adj_locator_t;

typedef struct st_graph_page_resolution {
    page_id_t physical_page_id;
    uint32 mapping_epoch;
    uint32 mapping_version;
    uint16 page_generation;
    uint16 reserved_zero;
} graph_page_resolution_t;

typedef struct st_graph_slot_location {
    page_id_t physical_page_id;
    uint32 mapping_epoch;
    uint32 mapping_version;
    uint16 slot_id;
    uint16 slot_size;
} graph_slot_location_t;

typedef struct st_graph_vertex_meta {
    uint16 flags;
    uint16 generation;
    uint32 label_set_id;
    uint16 schema_layout_id;
    uint16 inline_property_state_bitmap;
    uint8 itl_id;
    uint8 reserved_zero[2];
    uint8 adjacency_modes;
} graph_vertex_meta_t;

typedef struct st_graph_adj_descriptor {
    graph_adj_locator_t root;
    uint32 edge_count_hint;
} graph_adj_descriptor_t;

typedef struct st_graph_vertex_slot_0 {
    graph_vertex_meta_t meta;
    rowid_t property_rowid;
    graph_adj_descriptor_t out_adj;
    graph_adj_descriptor_t in_adj;
} graph_vertex_slot_0_t;

typedef struct st_graph_vertex_slot_8 {
    graph_vertex_slot_0_t base;
    uint8 inline_values[8];
} graph_vertex_slot_8_t;

typedef struct st_graph_vertex_slot_16 {
    graph_vertex_slot_0_t base;
    uint8 inline_values[16];
} graph_vertex_slot_16_t;

typedef struct st_graph_vertex_page_header {
    uint8 vertex_format_version;
    uint8 header_bytes;
    uint16 slot_size;
    uint16 slots_per_page;
    uint16 used_slots;
    uint16 free_hint;
    uint16 bitmap_offset;
    uint16 bitmap_bytes;
    uint16 itl_offset;
    uint16 slot_area_offset;
    uint8 itl_count;
    uint8 itl_capacity;
    uint16 flags;
    uint16 reserved_zero;
} graph_vertex_page_header_t;

/* Numbers 11-13 are not persisted in phase 1. This is the reserved 16B prefix. */
typedef struct st_graph_inline_edge_ref {
    graph_vid_t neighbor_vid;
    uint64 edge_token;
} graph_inline_edge_ref_t;

typedef struct st_graph_edge_meta {
    uint16 flags;
    uint16 generation;
    uint32 edge_type_id;
    uint16 schema_layout_id;
    uint16 inline_property_state_bitmap;
    uint8 itl_id;
    uint8 property_mode;
    uint8 validity_flags;
    uint8 reserved_zero;
} graph_edge_meta_t;

typedef struct st_graph_edge_slot_0 {
    graph_edge_meta_t meta;
    graph_vid_t src_vid;
    graph_vid_t dst_vid;
    rowid_t property_rowid;
} graph_edge_slot_0_t;

typedef struct st_graph_edge_slot_8 {
    graph_edge_slot_0_t base;
    uint8 inline_values[8];
} graph_edge_slot_8_t;

typedef struct st_graph_edge_slot_16 {
    graph_edge_slot_0_t base;
    uint8 inline_values[16];
} graph_edge_slot_16_t;

typedef struct st_graph_edge_slot_24 {
    graph_edge_slot_0_t base;
    uint8 inline_values[24];
} graph_edge_slot_24_t;

typedef struct st_graph_edge_page_header {
    uint8 edge_format_version;
    uint8 header_bytes;
    uint16 schema_layout_id;
    uint32 edge_type_id;
    uint16 slot_size;
    uint16 slots_per_page;
    uint16 used_slots;
    uint16 free_hint;
    uint16 bitmap_offset;
    uint16 bitmap_bytes;
    uint16 itl_offset;
    uint16 slot_area_offset;
    uint8 itl_count;
    uint8 itl_capacity;
    uint16 flags;
    uint8 reserved_zero[4];
} graph_edge_page_header_t;

typedef struct st_graph_free_dir_header {
    uint8 free_dir_format_version;
    uint8 header_bytes;
    uint8 page_role;
    uint8 flags;
    uint32 graph_id;
    uint32 segment_id;
    uint16 schema_layout_id;
    uint16 slot_size;
    uint16 entry_count;
    uint16 entry_capacity;
    uint32 next_logical_page_no;
    uint8 itl_count;
    uint8 itl_capacity;
    uint8 bucket_id;
    uint8 reserved_zero;
    uint32 reserved_zero2;
} graph_free_dir_header_t;

typedef struct st_graph_free_dir_index_entry {
    uint16 schema_layout_id;
    uint16 slot_size;
    uint8 bucket_id;
    uint8 flags;
    uint16 reserved_zero;
    uint32 page_count;
    uint32 head_logical_page_no;
} graph_free_dir_index_entry_t;

typedef struct st_graph_adj_dir_entry {
    uint32 edge_type_id;
    uint8 direction;
    uint8 entry_format;
    uint16 shard_count;
    uint64 edge_count;
    graph_adj_locator_t root_locator;
    uint32 flags;
    uint16 schema_layout_id;
    uint8 shard_policy;
    uint8 sort_key_id;
} graph_adj_dir_entry_t;

typedef struct st_graph_adj_object_slot {
    uint16 object_offset;
    uint16 object_length;
    uint16 generation;
    uint8 itl_id;
    uint8 flags;
} graph_adj_object_slot_t;

typedef struct st_graph_adj_dir_page_header {
    uint8 adj_dir_format_version;
    uint8 header_bytes;
    uint8 direction;
    uint8 flags;
    graph_vid_t owner_vid;
    uint16 object_count;
    uint16 live_object_count;
    uint32 directory_version;
    uint16 free_begin;
    uint16 free_end;
    uint8 itl_count;
    uint8 itl_capacity;
    uint16 reserved_zero;
    graph_adj_locator_t next_page;
} graph_adj_dir_page_header_t;

typedef struct st_graph_shared_owner_header {
    graph_vid_t owner_vid;
    uint16 list_count;
    uint16 flags;
    uint32 total_edge_count;
} graph_shared_owner_header_t;

typedef struct st_graph_packed_adj_list_header {
    uint32 edge_type_id;
    uint16 schema_layout_id;
    uint16 entry_size;
    uint32 entry_count;
    uint8 sort_key_id;
    uint8 sort_desc;
    uint16 flags;
} graph_packed_adj_list_header_t;

typedef struct st_graph_adj_shard_entry {
    uint16 shard_id;
    uint16 flags;
    uint32 lower_bound;
    uint32 upper_bound;
    uint64 edge_count;
    graph_adj_locator_t root_locator;
    uint32 route_epoch;
} graph_adj_shard_entry_t;

typedef struct st_graph_adj_migration {
    graph_adj_locator_t old_root;
    graph_adj_locator_t new_root;
    uint32 edge_type_id;
    uint16 new_shard_count;
    uint8 new_shard_policy;
    uint8 reserved_zero;
    uint32 route_epoch;
    uint8 old_mode;
    uint8 new_mode;
    uint16 flags;
} graph_adj_migration_t;

typedef struct st_graph_adj_entry_base {
    graph_vid_t neighbor_vid;
    graph_eid_t eid;
} graph_adj_entry_base_t;

typedef struct st_graph_adj_inline_payload_8 {
    uint16 inline_property_state_bitmap;
    uint8 encoded_values[6];
} graph_adj_inline_payload_8_t;

typedef struct st_graph_adj_inline_payload_16 {
    uint16 inline_property_state_bitmap;
    uint8 encoded_values[14];
} graph_adj_inline_payload_16_t;

typedef struct st_graph_adj_slot {
    uint16 entry_offset;
    uint16 entry_length;
    uint16 generation;
    uint8 itl_id;
    uint8 flags;
} graph_adj_slot_t;

typedef struct st_graph_adj_data_page_header {
    uint8 adj_data_format_version;
    uint8 header_bytes;
    uint16 schema_layout_id;
    graph_vid_t owner_vid;
    uint32 edge_type_id;
    uint8 direction;
    uint8 entry_format;
    uint16 shard_id;
    uint16 shard_count;
    uint16 entry_size;
    uint16 slot_count;
    uint16 ordered_count;
    uint32 live_count;
    uint32 flags;
    graph_adj_locator_t next_page;
    uint32 directory_version;
    uint16 free_begin;
    uint16 free_end;
    uint8 itl_count;
    uint8 itl_capacity;
    uint16 reserved_zero2;
} graph_adj_data_page_header_t;

#pragma pack()

/* Numbers 23-25 stay on the existing PCR heap. Number 26 is graph_page_identity_t.
 * Numbers 27 and 28 are both graph_slot_location_t. */

CM_STATIC_ASSERT(sizeof(graph_mapping_page_ref_t) == 16);
CM_STATIC_ASSERT(sizeof(graph_segment_head_t) == 60);
CM_STATIC_ASSERT(sizeof(graph_extent_map_entry_t) == 20);
CM_STATIC_ASSERT(sizeof(graph_extent_map_header_t) == 24);
CM_STATIC_ASSERT(sizeof(graph_page_identity_t) == 24);
CM_STATIC_ASSERT(sizeof(graph_adj_locator_t) == 8);
CM_STATIC_ASSERT(sizeof(graph_page_resolution_t) == 20);
CM_STATIC_ASSERT(sizeof(graph_slot_location_t) == 20);
CM_STATIC_ASSERT(sizeof(graph_vertex_meta_t) == 16);
CM_STATIC_ASSERT(sizeof(graph_adj_descriptor_t) == 12);
CM_STATIC_ASSERT(sizeof(graph_vertex_slot_0_t) == 48);
CM_STATIC_ASSERT(sizeof(graph_vertex_slot_8_t) == 56);
CM_STATIC_ASSERT(sizeof(graph_vertex_slot_16_t) == 64);
CM_STATIC_ASSERT(sizeof(graph_vertex_page_header_t) == 24);
CM_STATIC_ASSERT(sizeof(graph_inline_edge_ref_t) == 16);
CM_STATIC_ASSERT(sizeof(graph_edge_meta_t) == 16);
CM_STATIC_ASSERT(sizeof(graph_edge_slot_0_t) == 40);
CM_STATIC_ASSERT(sizeof(graph_edge_slot_8_t) == 48);
CM_STATIC_ASSERT(sizeof(graph_edge_slot_16_t) == 56);
CM_STATIC_ASSERT(sizeof(graph_edge_slot_24_t) == 64);
CM_STATIC_ASSERT(sizeof(graph_edge_page_header_t) == 32);
CM_STATIC_ASSERT(sizeof(graph_free_dir_header_t) == 32);
CM_STATIC_ASSERT(sizeof(graph_free_dir_index_entry_t) == 16);
CM_STATIC_ASSERT(sizeof(graph_adj_dir_entry_t) == 32);
CM_STATIC_ASSERT(sizeof(graph_adj_object_slot_t) == 8);
CM_STATIC_ASSERT(sizeof(graph_adj_dir_page_header_t) == 36);
CM_STATIC_ASSERT(sizeof(graph_shared_owner_header_t) == 16);
CM_STATIC_ASSERT(sizeof(graph_packed_adj_list_header_t) == 16);
CM_STATIC_ASSERT(sizeof(graph_adj_shard_entry_t) == 32);
CM_STATIC_ASSERT(sizeof(graph_adj_migration_t) == 32);
CM_STATIC_ASSERT(sizeof(graph_adj_entry_base_t) == 16);
CM_STATIC_ASSERT(sizeof(graph_adj_inline_payload_8_t) == 8);
CM_STATIC_ASSERT(sizeof(graph_adj_inline_payload_16_t) == 16);
CM_STATIC_ASSERT(sizeof(graph_adj_slot_t) == 8);
CM_STATIC_ASSERT(sizeof(graph_adj_data_page_header_t) == 56);
CM_STATIC_ASSERT(offsetof(graph_vertex_slot_0_t, property_rowid) == 16);
CM_STATIC_ASSERT(offsetof(graph_vertex_slot_0_t, out_adj) == 24);
CM_STATIC_ASSERT(offsetof(graph_vertex_slot_0_t, in_adj) == 36);
CM_STATIC_ASSERT(offsetof(graph_vertex_slot_8_t, inline_values) == 48);
CM_STATIC_ASSERT(offsetof(graph_edge_slot_0_t, src_vid) == 16);
CM_STATIC_ASSERT(offsetof(graph_edge_slot_0_t, dst_vid) == 24);
CM_STATIC_ASSERT(offsetof(graph_edge_slot_0_t, property_rowid) == 32);
CM_STATIC_ASSERT(offsetof(graph_edge_slot_8_t, inline_values) == 40);
CM_STATIC_ASSERT(offsetof(graph_adj_dir_page_header_t, owner_vid) == 4);
CM_STATIC_ASSERT(offsetof(graph_adj_dir_page_header_t, next_page) == 28);
CM_STATIC_ASSERT(offsetof(graph_page_identity_t, graph_id) == 4);

#ifdef __cplusplus
}
#endif

#endif
