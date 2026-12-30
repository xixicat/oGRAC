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
 * knl_graph_extent.c
 *
 *
 * IDENTIFICATION
 * src/kernel/graph/knl_graph_extent.c
 *
 * -------------------------------------------------------------------------
 */
#include "knl_graph_extent.h"
#include "knl_graph_compat.h"
#include "knl_graph_layout.h"

#include <string.h>

static void pack_pagid(pagid_data_t dst, uint16 file, uint32 page)
{
    page_id_t id;

    id.page = page;
    id.file = file;
    id.aligned = 0;
    (void)memcpy(dst, &id, sizeof(pagid_data_t));
}

static void unpack_pagid(const pagid_data_t src, page_id_t *id)
{
    (void)memcpy(id, src, sizeof(pagid_data_t));
    id->aligned = 0;
}

static int ref_is_empty(const graph_mapping_page_ref_t *ref)
{
    return ref->page_generation == 0 && ref->ref_epoch == 0;
}

status_t graph_extent_level_coverage(uint8 level, uint64 *coverage)
{
    if (coverage == NULL || level > GRAPH_EXTENT_LEVEL_MAX) {
        return OG_ERROR;
    }
    /* 256^(level+1) = 2^(8*(level+1)). Level 3 is 2^32 and does not fit in uint32. */
    *coverage = 1ULL << (8u * ((uint32)level + 1u));
    return OG_SUCCESS;
}

status_t graph_extent_root_level(uint32 logical_extent_no, uint8 *level)
{
    uint8 candidate;

    if (level == NULL) {
        return OG_ERROR;
    }
    for (candidate = 0; candidate <= GRAPH_EXTENT_LEVEL_MAX; candidate++) {
        uint64 coverage;

        if (graph_extent_level_coverage(candidate, &coverage) != OG_SUCCESS) {
            return OG_ERROR;
        }
        if ((uint64)logical_extent_no < coverage) {
            *level = candidate;
            return OG_SUCCESS;
        }
    }
    return OG_ERROR;
}

status_t graph_logical_page_split(uint32 logical_page, uint16 extent_pages, uint32 *extent_no, uint32 *page_offset)
{
    uint64 page;
    uint64 pages;

    if (extent_no == NULL || page_offset == NULL || extent_pages == 0) {
        return OG_ERROR;
    }
    if ((extent_pages & (uint16)(extent_pages - 1u)) != 0) {
        return OG_ERROR;
    }
    page = logical_page;
    pages = extent_pages;
    *extent_no = (uint32)(page / pages);
    *page_offset = (uint32)(page % pages);
    return OG_SUCCESS;
}

status_t graph_extent_entry_accept(const graph_extent_map_entry_t *entry, uint32 page_offset,
    uint16 logical_extent_pages, uint32 file_page_count, page_id_t *physical)
{
    page_id_t first;
    uint64 end;

    if (entry == NULL || physical == NULL || logical_extent_pages == 0 || file_page_count == 0) {
        return OG_ERROR;
    }
    if ((entry->flags & GRAPH_EXTENT_PRESENT) == 0 || (entry->flags & GRAPH_EXTENT_RETIRED) != 0) {
        return OG_ERROR;
    }
    if (entry->page_count == 0 || entry->page_count > logical_extent_pages || page_offset >= entry->page_count) {
        return OG_ERROR;
    }
    unpack_pagid(entry->physical_first_page, &first);
    end = (uint64)first.page + entry->page_count;
    if (end > file_page_count || (uint64)first.page + page_offset >= file_page_count) {
        return OG_ERROR;
    }
    physical->page = first.page + page_offset;
    physical->file = first.file;
    physical->aligned = 0;
    return OG_SUCCESS;
}

static status_t aligned_base(uint32 extent_no, uint8 level, uint32 *base)
{
    uint64 coverage;
    uint64 base64;

    if (graph_extent_level_coverage(level, &coverage) != OG_SUCCESS) {
        return OG_ERROR;
    }
    base64 = (uint64)extent_no - ((uint64)extent_no % coverage);
    if (base64 > 0xFFFFFFFFULL) {
        return OG_ERROR;
    }
    *base = (uint32)base64;
    return OG_SUCCESS;
}

static status_t slot_index(uint32 extent_no, uint32 base, uint8 level, uint16 *index)
{
    uint64 coverage;
    uint64 child_coverage;
    uint64 slot;

    if (graph_extent_level_coverage(level, &coverage) != OG_SUCCESS) {
        return OG_ERROR;
    }
    if ((uint64)extent_no < base || (uint64)extent_no >= (uint64)base + coverage) {
        return OG_ERROR;
    }
    if (level == 0) {
        child_coverage = 1;
    } else if (graph_extent_level_coverage((uint8)(level - 1u), &child_coverage) != OG_SUCCESS) {
        return OG_ERROR;
    }
    slot = ((uint64)extent_no - base) / child_coverage;
    if (slot >= GRAPH_EXTENT_FANOUT) {
        return OG_ERROR;
    }
    *index = (uint16)slot;
    return OG_SUCCESS;
}

static int node_covers(const graph_extent_node_t *node, uint32 extent_no)
{
    uint64 coverage;

    if (graph_extent_level_coverage(node->header.level, &coverage) != OG_SUCCESS) {
        return 0;
    }
    return (uint64)extent_no >= node->header.base_logical_extent_no &&
        (uint64)extent_no < (uint64)node->header.base_logical_extent_no + coverage;
}

static void recount_node(graph_extent_node_t *node)
{
    uint16 i;
    uint16 used = 0;

    if (node->header.level == 0) {
        for (i = 0; i < GRAPH_EXTENT_FANOUT; i++) {
            if ((node->entries[i].flags & (GRAPH_EXTENT_PRESENT | GRAPH_EXTENT_RETIRED)) != 0) {
                used++;
            }
        }
    } else {
        for (i = 0; i < GRAPH_EXTENT_FANOUT; i++) {
            if (!ref_is_empty(&node->children[i])) {
                used++;
            }
        }
    }
    node->header.entry_count = used;
}

static status_t alloc_node(graph_extent_image_t *image, uint8 level, uint32 base, uint16 *id, uint16 *created,
    uint16 *created_count)
{
    graph_extent_node_t *node;

    if (image->node_count >= GRAPH_EXTENT_NODE_CAP || *created_count >= GRAPH_EXTENT_NODE_CAP) {
        return OG_ERROR;
    }
    *id = image->node_count;
    image->node_count++;
    node = &image->nodes[*id];
    (void)memset(node, 0, sizeof(*node));
    node->self_id = *id;
    node->formatted = 1;
    node->page_generation = 1;
    node->header.extent_map_format_version = GRAPH_FORMAT_VERSION_V1;
    node->header.header_bytes = (uint8)sizeof(graph_extent_map_header_t);
    node->header.level = level;
    node->header.graph_id = image->head.graph_id;
    node->header.segment_id = image->head.segment_id;
    node->header.base_logical_extent_no = base;
    node->header.chunk_epoch = 1;
    node->header.flags = 0;
    created[*created_count] = *id;
    (*created_count)++;
    return OG_SUCCESS;
}

static void ref_make(const graph_extent_image_t *image, uint16 node_id, graph_mapping_page_ref_t *ref)
{
    const graph_extent_node_t *node = &image->nodes[node_id];

    (void)memset(ref, 0, sizeof(*ref));
    pack_pagid(ref->physical_page_id, 0, node_id);
    ref->ref_epoch = node->header.chunk_epoch;
    ref->page_generation = node->page_generation;
    ref->flags = 0;
}

static status_t node_id_from_ref(const graph_mapping_page_ref_t *ref, uint16 *id)
{
    page_id_t page;

    if (ref_is_empty(ref)) {
        return OG_ERROR;
    }
    unpack_pagid(ref->physical_page_id, &page);
    if (page.file != 0 || page.page >= GRAPH_EXTENT_NODE_CAP) {
        return OG_ERROR;
    }
    *id = (uint16)page.page;
    return OG_SUCCESS;
}

static status_t descend_new(graph_extent_image_t *image, uint8 level, uint32 extent_no,
    const graph_extent_map_entry_t *entry, uint16 *out_id, uint16 *created, uint16 *created_count)
{
    uint32 base;
    uint16 id;
    uint16 index;
    uint16 child_id;
    graph_extent_node_t *node;

    if (aligned_base(extent_no, level, &base) != OG_SUCCESS) {
        return OG_ERROR;
    }
    if (alloc_node(image, level, base, &id, created, created_count) != OG_SUCCESS) {
        return OG_ERROR;
    }
    node = &image->nodes[id];
    if (slot_index(extent_no, base, level, &index) != OG_SUCCESS) {
        return OG_ERROR;
    }
    if (level == 0) {
        node->entries[index] = *entry;
    } else {
        if (descend_new(image, (uint8)(level - 1u), extent_no, entry, &child_id, created, created_count) !=
            OG_SUCCESS) {
            return OG_ERROR;
        }
        ref_make(image, child_id, &image->nodes[id].children[index]);
    }
    recount_node(&image->nodes[id]);
    *out_id = id;
    return OG_SUCCESS;
}

static status_t cow_node(graph_extent_image_t *image, uint16 src_id, uint32 extent_no,
    const graph_extent_map_entry_t *entry, uint16 *out_id, uint16 *created, uint16 *created_count)
{
    graph_extent_node_t *src = &image->nodes[src_id];
    graph_extent_node_t *copy;
    uint16 id;
    uint16 index;
    uint16 child_id;
    uint16 child_src;

    if (image->node_count >= GRAPH_EXTENT_NODE_CAP || *created_count >= GRAPH_EXTENT_NODE_CAP) {
        return OG_ERROR;
    }
    id = image->node_count;
    image->node_count++;
    copy = &image->nodes[id];
    *copy = *src;
    copy->self_id = id;
    copy->formatted = 1;
    copy->page_generation = (uint16)(src->page_generation + 1u);
    if (copy->page_generation == 0) {
        copy->page_generation = 1;
    }
    copy->header.flags = 0;
    created[*created_count] = id;
    (*created_count)++;
    if (slot_index(extent_no, copy->header.base_logical_extent_no, copy->header.level, &index) != OG_SUCCESS) {
        return OG_ERROR;
    }
    if (copy->header.level == 0) {
        copy->entries[index] = *entry;
    } else if (ref_is_empty(&copy->children[index])) {
        if (descend_new(image, (uint8)(copy->header.level - 1u), extent_no, entry, &child_id, created,
            created_count) != OG_SUCCESS) {
            return OG_ERROR;
        }
        ref_make(image, child_id, &image->nodes[id].children[index]);
    } else {
        if (node_id_from_ref(&copy->children[index], &child_src) != OG_SUCCESS) {
            return OG_ERROR;
        }
        if (cow_node(image, child_src, extent_no, entry, &child_id, created, created_count) != OG_SUCCESS) {
            return OG_ERROR;
        }
        ref_make(image, child_id, &image->nodes[id].children[index]);
    }
    recount_node(&image->nodes[id]);
    *out_id = id;
    return OG_SUCCESS;
}

static status_t wrap_root(graph_extent_image_t *image, uint16 *top, uint32 extent_no, uint16 *created,
    uint16 *created_count)
{
    uint8 need;

    if (graph_extent_root_level(extent_no, &need) != OG_SUCCESS) {
        return OG_ERROR;
    }
    while (image->nodes[*top].header.level < need || !node_covers(&image->nodes[*top], extent_no)) {
        uint16 parent_id;
        uint32 parent_base;
        uint32 old_base;
        uint16 index;
        uint8 parent_level;

        if (image->nodes[*top].header.level >= GRAPH_EXTENT_LEVEL_MAX) {
            return OG_ERROR;
        }
        parent_level = (uint8)(image->nodes[*top].header.level + 1u);
        old_base = image->nodes[*top].header.base_logical_extent_no;
        if (aligned_base(old_base, parent_level, &parent_base) != OG_SUCCESS) {
            return OG_ERROR;
        }
        if (alloc_node(image, parent_level, parent_base, &parent_id, created, created_count) != OG_SUCCESS) {
            return OG_ERROR;
        }
        if (slot_index(old_base, parent_base, parent_level, &index) != OG_SUCCESS) {
            return OG_ERROR;
        }
        ref_make(image, *top, &image->nodes[parent_id].children[index]);
        recount_node(&image->nodes[parent_id]);
        *top = parent_id;
    }
    return OG_SUCCESS;
}

static status_t node_complete(const graph_extent_image_t *image, uint16 id, uint8 depth)
{
    const graph_extent_node_t *node;
    uint16 i;

    if (depth > GRAPH_EXTENT_LEVEL_MAX || id >= image->node_count) {
        return OG_ERROR;
    }
    node = &image->nodes[id];
    if (!node->formatted || node->header.flags != 0 || node->header.reserved_zero != 0) {
        return OG_ERROR;
    }
    if (node->header.level == 0) {
        return OG_SUCCESS;
    }
    for (i = 0; i < GRAPH_EXTENT_FANOUT; i++) {
        uint16 child;

        if (ref_is_empty(&node->children[i])) {
            continue;
        }
        if (node->children[i].flags != 0 || node->children[i].reserved_zero != 0) {
            return OG_ERROR;
        }
        if (node_id_from_ref(&node->children[i], &child) != OG_SUCCESS) {
            return OG_ERROR;
        }
        if (child >= image->node_count || !image->nodes[child].formatted) {
            return OG_ERROR;
        }
        if (node->children[i].page_generation != image->nodes[child].page_generation ||
            node->children[i].ref_epoch != image->nodes[child].header.chunk_epoch) {
            return OG_ERROR;
        }
        if (node_complete(image, child, (uint8)(depth + 1u)) != OG_SUCCESS) {
            return OG_ERROR;
        }
    }
    return OG_SUCCESS;
}

static status_t append_redo(graph_extent_image_t *image, const graph_wal_rec_t *rec)
{
    if (image->redo_count >= GRAPH_EXTENT_REDO_CAP) {
        return OG_ERROR;
    }
    image->redo[image->redo_count] = *rec;
    image->redo_count++;
    return OG_SUCCESS;
}

status_t graph_extent_recover(graph_extent_image_t *image)
{
    uint16 last = 0;
    uint16 i;
    uint16 max_id = 0;
    int saw_commit = 0;
    int saw_publish = 0;
    graph_mapping_page_ref_t candidate;

    if (image == NULL) {
        return OG_ERROR;
    }
    for (i = 0; i < image->redo_count; i++) {
        if (image->redo[i].kind == GRAPH_WAL_COMMIT) {
            last = (uint16)(i + 1u);
            saw_commit = 1;
        }
    }
    if (!saw_commit) {
        last = 0;
    }
    (void)memset(image->nodes, 0, sizeof(image->nodes));
    (void)memset(&image->published_root, 0, sizeof(image->published_root));
    (void)memset(&candidate, 0, sizeof(candidate));
    image->node_count = 0;
    image->head.extent_map_root = image->published_root;
    for (i = 0; i < last; i++) {
        graph_wal_rec_t *rec = &image->redo[i];

        if (rec->kind == GRAPH_WAL_FORMAT) {
            if (rec->node_id >= GRAPH_EXTENT_NODE_CAP) {
                return OG_ERROR;
            }
            image->nodes[rec->node_id] = rec->node;
            if ((uint16)(rec->node_id + 1u) > max_id) {
                max_id = (uint16)(rec->node_id + 1u);
            }
            image->node_count = max_id;
        } else if (rec->kind == GRAPH_WAL_PUBLISH) {
            uint16 root_id;

            if (node_id_from_ref(&rec->root, &root_id) != OG_SUCCESS ||
                node_complete(image, root_id, 0) != OG_SUCCESS) {
                return OG_ERROR;
            }
            candidate = rec->root;
            saw_publish = 1;
        } else if (rec->kind == GRAPH_WAL_COMMIT) {
            if (!saw_publish) {
                return OG_ERROR;
            }
            image->published_root = candidate;
            image->head.extent_map_root = candidate;
        }
    }
    image->redo_count = last;
    return OG_SUCCESS;
}

static status_t build_root(graph_extent_image_t *image, uint32 extent_no, const graph_extent_map_entry_t *entry,
    uint16 *root_id, uint16 *created, uint16 *created_count)
{
    uint16 top;
    uint8 need;

    if (ref_is_empty(&image->published_root)) {
        if (graph_extent_root_level(extent_no, &need) != OG_SUCCESS) {
            return OG_ERROR;
        }
        return descend_new(image, need, extent_no, entry, root_id, created, created_count);
    }
    if (node_id_from_ref(&image->published_root, &top) != OG_SUCCESS) {
        return OG_ERROR;
    }
    if (wrap_root(image, &top, extent_no, created, created_count) != OG_SUCCESS) {
        return OG_ERROR;
    }
    return cow_node(image, top, extent_no, entry, root_id, created, created_count);
}

status_t graph_extent_image_init(graph_extent_image_t *image, uint32 graph_id, uint32 segment_id, uint8 segment_kind)
{
    if (image == NULL || segment_kind < GRAPH_SEG_VERTEX || segment_kind > GRAPH_SEG_ADJ_DATA ||
        graph_compat_format_writable(GRAPH_PAGE_TYPE_SEG_HEAD, GRAPH_FORMAT_VERSION_V1) != OG_TRUE ||
        graph_compat_format_writable(GRAPH_PAGE_TYPE_EXTENT_MAP, GRAPH_FORMAT_VERSION_V1) != OG_TRUE) {
        return OG_ERROR;
    }
    (void)memset(image, 0, sizeof(*image));
    image->segment_kind = segment_kind;
    image->head.segment_format_version = GRAPH_FORMAT_VERSION_V1;
    image->head.header_bytes = (uint8)sizeof(graph_segment_head_t);
    image->head.graph_id = graph_id;
    image->head.segment_id = segment_id;
    image->head.logical_extent_pages = GRAPH_LOGICAL_EXTENT_PAGES;
    image->head.flags = 0;
    image->head.reserved_zero = 0;
    return OG_SUCCESS;
}

status_t graph_extent_write(graph_extent_image_t *image, uint32 logical_extent_no,
    const graph_extent_map_entry_t *entry, uint8 phase)
{
    uint16 created[GRAPH_EXTENT_NODE_CAP];
    uint16 created_count = 0;
    uint16 root_id;
    uint16 i;
    graph_wal_rec_t rec;

    if (image == NULL || entry == NULL || phase < GRAPH_WRITE_FORMAT || phase > GRAPH_WRITE_COMMIT) {
        return OG_ERROR;
    }
    if (graph_extent_recover(image) != OG_SUCCESS) {
        return OG_ERROR;
    }
    if (build_root(image, logical_extent_no, entry, &root_id, created, &created_count) != OG_SUCCESS) {
        return OG_ERROR;
    }
    for (i = 0; i < created_count; i++) {
        (void)memset(&rec, 0, sizeof(rec));
        rec.kind = GRAPH_WAL_FORMAT;
        rec.node_id = created[i];
        rec.node = image->nodes[created[i]];
        if (append_redo(image, &rec) != OG_SUCCESS) {
            return OG_ERROR;
        }
    }
    (void)memset(&rec, 0, sizeof(rec));
    ref_make(image, root_id, &rec.root);
    if (phase >= GRAPH_WRITE_PUBLISH) {
        rec.kind = GRAPH_WAL_PUBLISH;
        rec.node_id = root_id;
        if (append_redo(image, &rec) != OG_SUCCESS) {
            return OG_ERROR;
        }
    }
    if (phase >= GRAPH_WRITE_COMMIT) {
        rec.kind = GRAPH_WAL_COMMIT;
        if (append_redo(image, &rec) != OG_SUCCESS) {
            return OG_ERROR;
        }
        image->published_root = rec.root;
        image->head.extent_map_root = rec.root;
    }
    return OG_SUCCESS;
}

status_t graph_page_resolve(const graph_extent_image_t *image, uint32 logical_page, uint32 file_page_count,
    graph_page_resolution_t *out)
{
    graph_mapping_page_ref_t ref;
    uint32 extent_no;
    uint32 page_offset;
    uint8 depth;

    if (image == NULL || out == NULL) {
        return OG_ERROR;
    }
    if (image->segment_kind == GRAPH_SEG_EDGE && logical_page > GRAPH_EDGE_MAX_LOGICAL_PAGE) {
        return OG_ERROR;
    }
    if (graph_logical_page_split(logical_page, image->head.logical_extent_pages, &extent_no, &page_offset) !=
        OG_SUCCESS) {
        return OG_ERROR;
    }
    if (ref_is_empty(&image->published_root)) {
        return OG_ERROR;
    }
    ref = image->published_root;
    for (depth = 0; depth <= GRAPH_EXTENT_LEVEL_MAX; depth++) {
        uint16 id;
        uint16 index;
        const graph_extent_node_t *node;
        page_id_t physical;

        if (ref.flags != 0 || ref.reserved_zero != 0) {
            return OG_ERROR;
        }
        if (node_id_from_ref(&ref, &id) != OG_SUCCESS || id >= image->node_count || !image->nodes[id].formatted) {
            return OG_ERROR;
        }
        node = &image->nodes[id];
        if (node->header.flags != 0) {
            return OG_ERROR;
        }
        if (ref.page_generation != node->page_generation || ref.ref_epoch != node->header.chunk_epoch) {
            return OG_EAGAIN;
        }
        if (slot_index(extent_no, node->header.base_logical_extent_no, node->header.level, &index) != OG_SUCCESS) {
            return OG_ERROR;
        }
        if (node->header.level == 0) {
            if (graph_extent_entry_accept(&node->entries[index], page_offset, image->head.logical_extent_pages,
                file_page_count, &physical) != OG_SUCCESS) {
                return OG_ERROR;
            }
            (void)memset(out, 0, sizeof(*out));
            out->physical_page_id = physical;
            out->mapping_epoch = node->entries[index].extent_epoch;
            out->mapping_version = node->entries[index].mapping_version;
            out->page_generation = 0;
            return OG_SUCCESS;
        }
        ref = node->children[index];
        if (ref_is_empty(&ref)) {
            return OG_ERROR;
        }
    }
    return OG_ERROR;
}

status_t graph_segment_open(graph_segment_catalog_t *row, graph_segment_head_t *head, graph_page_identity_t *identity,
    uint32 graph_id, uint32 virtual_partition_id, uint8 segment_kind, uint32 tablespace_id, page_id_t entry)
{
    if (row == NULL || head == NULL || identity == NULL) {
        return OG_ERROR;
    }
    if (segment_kind < GRAPH_SEG_VERTEX || segment_kind > GRAPH_SEG_ADJ_DATA || virtual_partition_id > 0xFFFFU) {
        return OG_ERROR;
    }
    if (row->used) {
        return OG_SUCCESS;
    }
    if (graph_compat_format_writable(GRAPH_PAGE_TYPE_SEG_HEAD, GRAPH_FORMAT_VERSION_V1) != OG_TRUE) {
        return OG_ERROR;
    }
    (void)memset(row, 0, sizeof(*row));
    row->graph_id = graph_id;
    row->virtual_partition_id = virtual_partition_id;
    row->segment_kind = segment_kind;
    row->segment_id = 1;
    row->tablespace_id = tablespace_id;
    row->entry_file = entry.file;
    row->entry_page = entry.page;
    row->used = 1;

    (void)memset(head, 0, sizeof(*head));
    head->segment_format_version = GRAPH_FORMAT_VERSION_V1;
    head->header_bytes = (uint8)sizeof(graph_segment_head_t);
    head->virtual_partition_id = (uint16)virtual_partition_id;
    head->graph_id = graph_id;
    head->segment_id = row->segment_id;
    head->logical_extent_pages = GRAPH_LOGICAL_EXTENT_PAGES;
    head->flags = 0;

    (void)memset(identity, 0, sizeof(*identity));
    identity->identity_version = GRAPH_FORMAT_VERSION_V1;
    identity->identity_bytes = (uint8)sizeof(graph_page_identity_t);
    identity->segment_kind = segment_kind;
    identity->graph_id = graph_id;
    identity->segment_id = row->segment_id;
    identity->logical_page_no = 0xFFFFFFFFU;
    identity->mapping_epoch = 0;
    identity->virtual_partition_id = (uint16)virtual_partition_id;
    identity->page_generation = 1;
    return OG_SUCCESS;
}

status_t graph_segment_alloc_logical_page(graph_segment_head_t *head, uint8 segment_kind, uint32 *logical_page)
{
    if (head == NULL || logical_page == NULL) {
        return OG_ERROR;
    }
    if (segment_kind == GRAPH_SEG_EDGE && head->next_logical_page_no > GRAPH_EDGE_MAX_LOGICAL_PAGE) {
        return OG_ERROR;
    }
    if (head->next_logical_page_no == 0xFFFFFFFFU) {
        return OG_ERROR;
    }
    *logical_page = head->next_logical_page_no;
    head->next_logical_page_no++;
    head->allocated_page_count++;
    return OG_SUCCESS;
}

status_t graph_mapping_guard_enter(graph_mapping_guard_t *guard, uint32 owner)
{
    if (guard == NULL || guard->busy || guard->share_count != 0) {
        return OG_ERROR;
    }
    guard->busy = 1;
    guard->owner = owner;
    return OG_SUCCESS;
}

status_t graph_mapping_guard_leave(graph_mapping_guard_t *guard, uint32 owner)
{
    if (guard == NULL || !guard->busy || guard->owner != owner) {
        return OG_ERROR;
    }
    guard->busy = 0;
    guard->owner = 0;
    return OG_SUCCESS;
}

status_t graph_mapping_guard_enter_s(graph_mapping_guard_t *guard, uint32 owner)
{
    if (guard == NULL || guard->busy || guard->share_count == 0xFFFFu) {
        return OG_ERROR;
    }
    (void)owner;
    guard->share_count++;
    return OG_SUCCESS;
}

status_t graph_mapping_guard_leave_s(graph_mapping_guard_t *guard, uint32 owner)
{
    if (guard == NULL || guard->share_count == 0) {
        return OG_ERROR;
    }
    (void)owner;
    guard->share_count--;
    return OG_SUCCESS;
}
