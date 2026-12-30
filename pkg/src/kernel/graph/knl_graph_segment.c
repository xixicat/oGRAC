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
 * knl_graph_segment.c
 *
 *
 * IDENTIFICATION
 * src/kernel/graph/knl_graph_segment.c
 *
 * -------------------------------------------------------------------------
 */
#include "knl_graph_segment_internal.h"
#include "knl_graph_redo.h"
#include "knl_database.h"
#include "knl_extern_table_defs.h"
#include "knl_dc.h"
#include "knl_session.h"
#include "knl_context.h"
#include "knl_interface.h"
#include "knl_space_base.h"
#include "knl_space_manage.h"
#include "knl_datafile.h"
#include "knl_buffer.h"
#include "knl_buffer_access.h"
#include "knl_page.h"
#include "cm_row.h"
#include "cm_text.h"
#include "cm_error.h"
#include "cm_log.h"
#include "dml_defs.h"
#include "dtc_dls.h"
#include "knl_graph_route.h"
#include "knl_graph_cluster.h"
#include "knl_graph_dc.h"

#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#pragma pack(4)
typedef struct st_graph_segment_page_body {
    graph_page_identity_t identity;
    graph_segment_head_t head;
} graph_segment_page_body_t;

typedef struct st_graph_extent_page_body {
    graph_page_identity_t identity;
    graph_extent_map_header_t header;
    union {
        graph_extent_map_entry_t entries[GRAPH_EXTENT_FANOUT];
        graph_mapping_page_ref_t children[GRAPH_EXTENT_FANOUT];
    };
} graph_extent_page_body_t;
#pragma pack()

typedef char graph_extent_body_fits[(sizeof(graph_extent_page_body_t) + sizeof(rd_graph_format_page_t) < 8192) ? 1 : -1];

uint16 graph_extent_page_count(const graph_disk_seg_t *seg)
{
    if (seg == NULL || seg->logical_extent_pages == 0) {
        return (uint16)GRAPH_LOGICAL_EXTENT_PAGES;
    }
    return seg->logical_extent_pages;
}

static void graph_unpack_page(const pagid_data_t src, page_id_t *id)
{
    errno_t ret = memset_sp(id, sizeof(*id), 0, sizeof(*id));
    knl_securec_check(ret);
    ret = memcpy_sp(id, sizeof(*id), src, sizeof(pagid_data_t));
    knl_securec_check(ret);
}

static int graph_ref_empty(const graph_mapping_page_ref_t *ref)
{
    return ref->page_generation == 0 && ref->ref_epoch == 0;
}

static uint32 graph_file_pages(knl_session_t *session, uint16 file)
{
    datafile_t *df = DATAFILE_GET(session, file);
    uint32 page_size = DEFAULT_PAGE_SIZE(session);
    uint64 pages;

    if (df->ctrl == NULL || df->ctrl->size <= 0 || page_size == 0) {
        return 0;
    }
    pages = (uint64)df->ctrl->size / page_size;
    if (pages > 0xFFFFFFFFULL) {
        pages = 0xFFFFFFFFULL;
    }
    return (uint32)pages;
}

static page_type_t graph_data_page_type(uint8 kind)
{
    if (kind == GRAPH_SEG_EDGE) {
        return PAGE_TYPE_GRAPH_EDGE;
    }
    if (kind == GRAPH_SEG_ADJ_DIRECTORY) {
        return PAGE_TYPE_GRAPH_ADJ_DIR;
    }
    if (kind == GRAPH_SEG_ADJ_DATA) {
        return PAGE_TYPE_GRAPH_ADJ_DATA;
    }
    return PAGE_TYPE_GRAPH_VERTEX;
}

static void graph_fill_identity(graph_page_identity_t *identity, const graph_disk_seg_t *seg, uint32 logical_page,
    uint32 mapping_epoch, uint16 page_generation)
{
    errno_t ret = memset_sp(identity, sizeof(*identity), 0, sizeof(*identity));
    knl_securec_check(ret);
    identity->identity_version = 1;
    identity->identity_bytes = (uint8)sizeof(*identity);
    identity->segment_kind = seg->kind;
    identity->graph_id = seg->graph_id;
    identity->segment_id = seg->segment_id;
    identity->logical_page_no = logical_page;
    identity->mapping_epoch = mapping_epoch;
    identity->virtual_partition_id = seg->virtual_partition_id;
    identity->page_generation = page_generation;
}

static status_t graph_aligned_base(uint32 extent_no, uint8 level, uint32 *base)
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

static status_t graph_slot_of(uint32 extent_no, uint32 base, uint8 level, uint16 *slot)
{
    uint64 coverage;
    uint64 child;
    uint64 index;

    if (graph_extent_level_coverage(level, &coverage) != OG_SUCCESS) {
        return OG_ERROR;
    }
    child = 1;
    if (level > 0 && graph_extent_level_coverage((uint8)(level - 1), &child) != OG_SUCCESS) {
        return OG_ERROR;
    }
    if ((uint64)extent_no < base || (uint64)extent_no >= (uint64)base + coverage || child == 0) {
        return OG_ERROR;
    }
    index = ((uint64)extent_no - base) / child;
    if (index >= GRAPH_EXTENT_FANOUT) {
        return OG_ERROR;
    }
    *slot = (uint16)index;
    return OG_SUCCESS;
}

static int graph_base_covers(uint32 extent_no, uint32 base, uint8 level)
{
    uint64 coverage;

    if (graph_extent_level_coverage(level, &coverage) != OG_SUCCESS) {
        return 0;
    }
    return (uint64)extent_no >= base && (uint64)extent_no < (uint64)base + coverage;
}

void graph_maybe_crash(knl_session_t *session, const char *point)
{
    const char *env = getenv("GRAPH_CRASH_POINT");

    if (env == NULL || strcmp(env, point) != 0) {
        return;
    }
    if (log_flush(session, NULL, NULL, NULL, NULL) != OG_SUCCESS) {
        return;
    }
    OG_LOG_RUN_INF("GRAPH_CRASH point=%s", point);
    _exit(42);
}

status_t graph_format_logged(knl_session_t *session, space_t *space, page_id_t page_id, page_type_t type,
    const void *body, uint32 body_size)
{
    char buf[sizeof(rd_graph_format_page_t) + sizeof(graph_extent_page_body_t)];
    rd_graph_format_page_t *redo = (rd_graph_format_page_t *)buf;
    page_head_t *page = NULL;
    uint8 options = ENTER_PAGE_NO_READ;
    errno_t ret;

    if (body_size > sizeof(graph_extent_page_body_t) ||
        sizeof(rd_graph_format_page_t) + body_size > PAGE_VALID_SIZE(session)) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "graph page body");
        return OG_ERROR;
    }
    ret = memset_sp(redo, sizeof(*redo), 0, sizeof(*redo));
    knl_securec_check(ret);
    redo->page_id = page_id;
    redo->extent_size = space->ctrl->extent_size;
    redo->page_type = (uint8)type;
    redo->body_size = body_size;
    ret = memcpy_sp(buf + sizeof(*redo), sizeof(buf) - sizeof(*redo), body, body_size);
    knl_securec_check(ret);
    if (type == PAGE_TYPE_GRAPH_SEG_HEAD) {
        options |= ENTER_PAGE_RESIDENT;
    }
    buf_enter_page(session, page_id, LATCH_MODE_X, options);
    page = (page_head_t *)CURR_PAGE(session);
    page_init(session, page, page_id, type);
    page->ext_size = spc_ext_id_by_size(space->ctrl->extent_size);
    ret = memcpy_sp((char *)page + PAGE_HEAD_SIZE, PAGE_VALID_SIZE(session), body, body_size);
    knl_securec_check(ret);
    log_put(session, RD_GRAPH_FORMAT_PAGE, buf, (uint32)sizeof(*redo) + body_size, LOG_ENTRY_FLAG_NONE);
    buf_leave_page(session, OG_TRUE);
    return OG_SUCCESS;
}

static status_t graph_alloc_page(knl_session_t *session, space_t *space, page_id_t *page)
{
    log_atomic_op_begin(session);
    if (spc_alloc_extent(session, space, space->ctrl->extent_size, page, OG_FALSE) != OG_SUCCESS) {
        log_atomic_op_end(session);
        OG_THROW_ERROR(ERR_ALLOC_EXTENT, space->ctrl->name);
        return OG_ERROR;
    }
    log_atomic_op_end(session);
    return OG_SUCCESS;
}

static status_t graph_format_new(knl_session_t *session, space_t *space, page_id_t page_id, page_type_t type,
    const void *body, uint32 body_size)
{
    status_t status;

    log_atomic_op_begin(session);
    status = graph_format_logged(session, space, page_id, type, body, body_size);
    log_atomic_op_end(session);
    return status;
}

status_t graph_read_bytes(knl_session_t *session, page_id_t page_id, page_type_t expect, void *body,
    uint32 body_size)
{
    page_head_t *page = NULL;
    errno_t ret;

    buf_enter_page(session, page_id, LATCH_MODE_S, ENTER_PAGE_NORMAL);
    page = (page_head_t *)CURR_PAGE(session);
    if (page->type != (uint8)expect) {
        buf_leave_page(session, OG_FALSE);
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "graph page type");
        return OG_ERROR;
    }
    ret = memcpy_sp(body, body_size, (char *)page + PAGE_HEAD_SIZE, body_size);
    knl_securec_check(ret);
    buf_leave_page(session, OG_FALSE);
    return OG_SUCCESS;
}

static void graph_ref_from_body(graph_mapping_page_ref_t *ref, page_id_t page, const graph_extent_page_body_t *body)
{
    errno_t ret = memset_sp(ref, sizeof(*ref), 0, sizeof(*ref));
    knl_securec_check(ret);
    TO_PAGID_DATA(page, ref->physical_page_id);
    ref->ref_epoch = body->header.chunk_epoch;
    ref->page_generation = body->identity.page_generation;
}

static uint16 graph_count_entries(const graph_extent_page_body_t *body)
{
    uint16 i;
    uint16 count = 0;

    for (i = 0; i < GRAPH_EXTENT_FANOUT; i++) {
        if ((body->entries[i].flags & GRAPH_EXTENT_PRESENT) != 0 &&
            (body->entries[i].flags & GRAPH_EXTENT_RETIRED) == 0) {
            count++;
        }
    }
    return count;
}

static uint16 graph_count_children(const graph_extent_page_body_t *body)
{
    uint16 i;
    uint16 count = 0;

    for (i = 0; i < GRAPH_EXTENT_FANOUT; i++) {
        if (!graph_ref_empty(&body->children[i])) {
            count++;
        }
    }
    return count;
}

static status_t graph_format_data_pages(graph_disk_seg_t *seg)
{
    uint32 i;

    for (i = 0; i < seg->data_count; i++) {
        graph_page_identity_t identity;
        page_id_t page_id = seg->data_first;
        uint64 logical = (uint64)seg->logical_extent * graph_extent_page_count(seg) + i;

        if (logical > 0xFFFFFFFFULL) {
            OG_THROW_ERROR(ERR_INVALID_PARAMETER, "logical page");
            return OG_ERROR;
        }
        page_id.page += i;
        graph_fill_identity(&identity, seg, (uint32)logical, 1, 1);
        if (graph_format_new(seg->session, seg->space, page_id, graph_data_page_type(seg->kind), &identity,
            (uint32)sizeof(identity)) != OG_SUCCESS) {
            return OG_ERROR;
        }
    }
    return OG_SUCCESS;
}

static void graph_init_map_body(graph_extent_page_body_t *body, graph_disk_seg_t *seg, uint32 base, uint8 level)
{
    errno_t ret = memset_sp(body, sizeof(*body), 0, sizeof(*body));
    knl_securec_check(ret);
    graph_fill_identity(&body->identity, seg, base, 1, 1);
    body->header.extent_map_format_version = 1;
    body->header.header_bytes = (uint8)sizeof(body->header);
    body->header.level = level;
    body->header.graph_id = seg->graph_id;
    body->header.segment_id = seg->segment_id;
    body->header.base_logical_extent_no = base;
    body->header.chunk_epoch = 1;
}

static status_t graph_create_chain(graph_disk_seg_t *seg, uint8 level, uint32 base, page_id_t *out)
{
    graph_extent_page_body_t body;
    page_id_t page;

    if (level > GRAPH_EXTENT_LEVEL_MAX) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "extent map level");
        return OG_ERROR;
    }
    graph_init_map_body(&body, seg, base, level);
    if (level == 0) {
        uint16 slot = 0;
        if (graph_slot_of(seg->logical_extent, base, 0, &slot) != OG_SUCCESS) {
            OG_THROW_ERROR(ERR_INVALID_PARAMETER, "extent slot");
            return OG_ERROR;
        }
        TO_PAGID_DATA(seg->data_first, body.entries[slot].physical_first_page);
        body.entries[slot].page_count = seg->data_count;
        body.entries[slot].extent_epoch = 1;
        body.entries[slot].mapping_version = 1;
        body.entries[slot].allocation_generation = 1;
        body.entries[slot].flags = GRAPH_EXTENT_PRESENT;
        body.header.entry_count = graph_count_entries(&body);
    } else {
        page_id_t child;
        uint32 child_base = 0;
        uint16 slot = 0;
        graph_extent_page_body_t child_body;
        if (graph_aligned_base(seg->logical_extent, (uint8)(level - 1), &child_base) != OG_SUCCESS ||
            graph_create_chain(seg, (uint8)(level - 1), child_base, &child) != OG_SUCCESS ||
            graph_read_bytes(seg->session, child, PAGE_TYPE_GRAPH_EXTENT_MAP, &child_body, sizeof(child_body)) !=
            OG_SUCCESS ||
            graph_slot_of(seg->logical_extent, base, level, &slot) != OG_SUCCESS) {
            OG_THROW_ERROR(ERR_INVALID_PARAMETER, "extent map child");
            return OG_ERROR;
        }
        graph_ref_from_body(&body.children[slot], child, &child_body);
        body.header.entry_count = graph_count_children(&body);
    }
    if (graph_alloc_page(seg->session, seg->space, &page) != OG_SUCCESS ||
        graph_format_new(seg->session, seg->space, page, PAGE_TYPE_GRAPH_EXTENT_MAP, &body, sizeof(body)) !=
        OG_SUCCESS) {
        return OG_ERROR;
    }
    *out = page;
    return OG_SUCCESS;
}

static status_t graph_wrap_parent(graph_disk_seg_t *seg, page_id_t child, page_id_t *parent)
{
    graph_extent_page_body_t child_body;
    graph_extent_page_body_t body;
    uint8 parent_level;
    uint32 parent_base = 0;
    uint16 slot = 0;
    page_id_t page;

    if (graph_read_bytes(seg->session, child, PAGE_TYPE_GRAPH_EXTENT_MAP, &child_body, sizeof(child_body)) !=
        OG_SUCCESS) {
        return OG_ERROR;
    }
    if (child_body.header.level >= GRAPH_EXTENT_LEVEL_MAX) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "extent map level");
        return OG_ERROR;
    }
    parent_level = (uint8)(child_body.header.level + 1);
    if (graph_aligned_base(child_body.header.base_logical_extent_no, parent_level, &parent_base) != OG_SUCCESS ||
        graph_slot_of(child_body.header.base_logical_extent_no, parent_base, parent_level, &slot) != OG_SUCCESS) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "extent map parent");
        return OG_ERROR;
    }
    graph_init_map_body(&body, seg, parent_base, parent_level);
    graph_ref_from_body(&body.children[slot], child, &child_body);
    body.header.entry_count = graph_count_children(&body);
    if (graph_alloc_page(seg->session, seg->space, &page) != OG_SUCCESS ||
        graph_format_new(seg->session, seg->space, page, PAGE_TYPE_GRAPH_EXTENT_MAP, &body, sizeof(body)) !=
        OG_SUCCESS) {
        return OG_ERROR;
    }
    *parent = page;
    return OG_SUCCESS;
}

static status_t graph_cow_path(graph_disk_seg_t *seg, page_id_t current, page_id_t *out)
{
    graph_extent_page_body_t body;
    page_id_t page;
    uint16 slot = 0;

    if (graph_read_bytes(seg->session, current, PAGE_TYPE_GRAPH_EXTENT_MAP, &body, sizeof(body)) != OG_SUCCESS) {
        return OG_ERROR;
    }
    if (body.identity.page_generation == 0xFFFF) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "page generation");
        return OG_ERROR;
    }
    body.identity.page_generation++;
    if (body.header.level == 0) {
        if (graph_slot_of(seg->logical_extent, body.header.base_logical_extent_no, 0, &slot) != OG_SUCCESS) {
            OG_THROW_ERROR(ERR_INVALID_PARAMETER, "extent slot");
            return OG_ERROR;
        }
        TO_PAGID_DATA(seg->data_first, body.entries[slot].physical_first_page);
        body.entries[slot].page_count = seg->data_count;
        body.entries[slot].extent_epoch = 1;
        body.entries[slot].mapping_version = 1;
        body.entries[slot].allocation_generation = 1;
        body.entries[slot].flags = GRAPH_EXTENT_PRESENT;
        body.header.entry_count = graph_count_entries(&body);
    } else {
        page_id_t child;
        graph_extent_page_body_t child_body;
        if (graph_slot_of(seg->logical_extent, body.header.base_logical_extent_no, body.header.level, &slot) !=
            OG_SUCCESS) {
            OG_THROW_ERROR(ERR_INVALID_PARAMETER, "extent slot");
            return OG_ERROR;
        }
        if (graph_ref_empty(&body.children[slot])) {
            uint32 child_base = 0;
            if (graph_aligned_base(seg->logical_extent, (uint8)(body.header.level - 1), &child_base) != OG_SUCCESS ||
                graph_create_chain(seg, (uint8)(body.header.level - 1), child_base, &child) != OG_SUCCESS) {
                return OG_ERROR;
            }
        } else {
            graph_unpack_page(body.children[slot].physical_page_id, &child);
            if (graph_cow_path(seg, child, &child) != OG_SUCCESS) {
                return OG_ERROR;
            }
        }
        if (graph_read_bytes(seg->session, child, PAGE_TYPE_GRAPH_EXTENT_MAP, &child_body, sizeof(child_body)) !=
            OG_SUCCESS) {
            return OG_ERROR;
        }
        graph_ref_from_body(&body.children[slot], child, &child_body);
        body.header.entry_count = graph_count_children(&body);
    }
    if (graph_alloc_page(seg->session, seg->space, &page) != OG_SUCCESS ||
        graph_format_new(seg->session, seg->space, page, PAGE_TYPE_GRAPH_EXTENT_MAP, &body, sizeof(body)) !=
        OG_SUCCESS) {
        return OG_ERROR;
    }
    *out = page;
    return OG_SUCCESS;
}

static status_t graph_publish_root(graph_disk_seg_t *seg, page_id_t root_page)
{
    graph_extent_page_body_t root_body;
    graph_segment_page_body_t head_body;
    rd_graph_extent_publish_t redo;
    page_head_t *page = NULL;
    graph_segment_head_t *head = NULL;
    uint64 next_page;
    errno_t ret;

    if (graph_read_bytes(seg->session, root_page, PAGE_TYPE_GRAPH_EXTENT_MAP, &root_body, sizeof(root_body)) !=
        OG_SUCCESS) {
        return OG_ERROR;
    }
    if (graph_map_guard_enter_x(seg->session, seg->graph_id, seg->virtual_partition_id, seg->kind,
            seg->logical_extent) != OG_SUCCESS) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "graph mapping guard");
        return OG_ERROR;
    }
    log_atomic_op_begin(seg->session);
    buf_enter_page(seg->session, seg->entry, LATCH_MODE_X, ENTER_PAGE_NORMAL);
    page = (page_head_t *)CURR_PAGE(seg->session);
    if (page->type != PAGE_TYPE_GRAPH_SEG_HEAD) {
        buf_leave_page(seg->session, OG_FALSE);
        log_atomic_op_end(seg->session);
        graph_map_guard_leave_x(seg->session, seg->graph_id, seg->virtual_partition_id, seg->kind,
            seg->logical_extent);
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "graph segment page");
        return OG_ERROR;
    }
    ret = memcpy_sp(&head_body, sizeof(head_body), (char *)page + PAGE_HEAD_SIZE, sizeof(head_body));
    knl_securec_check(ret);
    head = &head_body.head;
    graph_ref_from_body(&head->extent_map_root, root_page, &root_body);
    next_page = ((uint64)seg->logical_extent + 1) * (head->logical_extent_pages == 0 ?
        GRAPH_LOGICAL_EXTENT_PAGES : head->logical_extent_pages);
    if (next_page > 0xFFFFFFFFULL) {
        next_page = 0xFFFFFFFFULL;
    }
    if (seg->kind != GRAPH_SEG_VERTEX && head->next_logical_page_no < (uint32)next_page) {
        head->next_logical_page_no = (uint32)next_page;
    }
    if ((uint64)head->allocated_page_count + seg->data_count > 0xFFFFFFFFULL) {
        buf_leave_page(seg->session, OG_FALSE);
        log_atomic_op_end(seg->session);
        graph_map_guard_leave_x(seg->session, seg->graph_id, seg->virtual_partition_id, seg->kind,
            seg->logical_extent);
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "allocated page count");
        return OG_ERROR;
    }
    head->allocated_page_count += seg->data_count;
    ret = memcpy_sp((char *)page + PAGE_HEAD_SIZE, PAGE_VALID_SIZE(seg->session), &head_body, sizeof(head_body));
    knl_securec_check(ret);
    ret = memset_sp(&redo, sizeof(redo), 0, sizeof(redo));
    knl_securec_check(ret);
    redo.page_id = seg->entry;
    redo.root = head->extent_map_root;
    redo.next_logical_page_no = head->next_logical_page_no;
    redo.allocated_page_count = head->allocated_page_count;
    log_put(seg->session, RD_GRAPH_EXTENT_PUBLISH, &redo, sizeof(redo), LOG_ENTRY_FLAG_NONE);
    buf_leave_page(seg->session, OG_TRUE);
    log_atomic_op_end(seg->session);
    graph_map_guard_leave_x(seg->session, seg->graph_id, seg->virtual_partition_id, seg->kind,
        seg->logical_extent);
    graph_extent_cache_broadcast(seg->session, seg->graph_id, seg->virtual_partition_id, seg->kind);
    seg->root_level = root_body.header.level;
    OG_LOG_RUN_INF("GRAPH_EXTENT logical=%u file=%u page=%u count=%u level=%u", seg->logical_extent,
        (uint32)seg->data_first.file, seg->data_first.page, (uint32)seg->data_count, (uint32)seg->root_level);
    return OG_SUCCESS;
}

status_t graph_bind_extent(graph_disk_seg_t *seg)
{
    graph_segment_page_body_t head_body;
    page_id_t top;
    uint8 need = 0;
    uint64 last;

    if (seg->space->ctrl->extent_size == 0) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "extent size");
        return OG_ERROR;
    }
    seg->data_count = (uint16)seg->space->ctrl->extent_size;
    if (seg->data_count > graph_extent_page_count(seg)) {
        seg->data_count = graph_extent_page_count(seg);
    }
    last = (uint64)seg->logical_extent * graph_extent_page_count(seg) + seg->data_count - 1;
    if (seg->kind == GRAPH_SEG_EDGE && last > GRAPH_EDGE_MAX_LOGICAL_PAGE) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "edge logical page");
        return OG_ERROR;
    }
    if (graph_extent_root_level(seg->logical_extent, &need) != OG_SUCCESS) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "logical extent");
        return OG_ERROR;
    }
    if (graph_alloc_page(seg->session, seg->space, &seg->data_first) != OG_SUCCESS) {
        return OG_ERROR;
    }
    if ((uint64)seg->data_first.page + seg->data_count > graph_file_pages(seg->session, seg->data_first.file)) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "extent file");
        return OG_ERROR;
    }
    if (graph_read_bytes(seg->session, seg->entry, PAGE_TYPE_GRAPH_SEG_HEAD, &head_body, sizeof(head_body)) !=
        OG_SUCCESS) {
        return OG_ERROR;
    }
    if (graph_ref_empty(&head_body.head.extent_map_root)) {
        uint32 base = 0;
        if (graph_format_data_pages(seg) != OG_SUCCESS ||
            graph_aligned_base(seg->logical_extent, need, &base) != OG_SUCCESS ||
            graph_create_chain(seg, need, base, &top) != OG_SUCCESS) {
            return OG_ERROR;
        }
    } else {
        graph_unpack_page(head_body.head.extent_map_root.physical_page_id, &top);
        for (;;) {
            graph_extent_page_body_t body;
            if (graph_read_bytes(seg->session, top, PAGE_TYPE_GRAPH_EXTENT_MAP, &body, sizeof(body)) != OG_SUCCESS) {
                return OG_ERROR;
            }
            if (graph_base_covers(seg->logical_extent, body.header.base_logical_extent_no, body.header.level) &&
                body.header.level >= need) {
                break;
            }
            if (graph_wrap_parent(seg, top, &top) != OG_SUCCESS) {
                return OG_ERROR;
            }
        }
        if (graph_format_data_pages(seg) != OG_SUCCESS || graph_cow_path(seg, top, &top) != OG_SUCCESS) {
            return OG_ERROR;
        }
    }
    graph_maybe_crash(seg->session, "format");
    if (graph_publish_root(seg, top) != OG_SUCCESS) {
        return OG_ERROR;
    }
    graph_maybe_crash(seg->session, "publish");
    return OG_SUCCESS;
}

static uint32 graph_col_uint32(knl_cursor_t *cursor, uint32 id)
{
    if (CURSOR_COLUMN_SIZE(cursor, id) != sizeof(uint32)) {
        return 0;
    }
    return *(uint32 *)CURSOR_COLUMN_DATA(cursor, id);
}

static bool32 graph_col_name_eq(knl_cursor_t *cursor, uint32 id, const char *name)
{
    text_t text;

    if (name == NULL || CURSOR_COLUMN_SIZE(cursor, id) == OG_NULL_VALUE_LEN) {
        return OG_FALSE;
    }
    text.str = CURSOR_COLUMN_DATA(cursor, id);
    text.len = CURSOR_COLUMN_SIZE(cursor, id);
    return cm_text_str_equal_ins(&text, name);
}

static status_t graph_lookup_graph(knl_session_t *session, graph_ddl_def_t *def, graph_disk_seg_t *seg)
{
    knl_cursor_t *cursor = NULL;
    bool32 found = OG_FALSE;
    uint32 partitions = 0;

    if (graph_dc_reload_table(session, SYS_GRAPH_ID) != OG_SUCCESS) {
        return OG_ERROR;
    }
    CM_SAVE_STACK(session->stack);
    cursor = knl_push_cursor(session);
    knl_open_sys_cursor(session, cursor, CURSOR_ACTION_SELECT, SYS_GRAPH_ID, OG_INVALID_ID32);
    for (;;) {
        if (knl_fetch(session, cursor) != OG_SUCCESS) {
            CM_RESTORE_STACK(session->stack);
            return OG_ERROR;
        }
        if (cursor->eof) {
            break;
        }
        if (!graph_col_name_eq(cursor, SYS_GRAPH_COL_NAME, def->graph_name) ||
            graph_col_uint32(cursor, SYS_GRAPH_COL_STATUS) == GRAPH_STATUS_DROPPED) {
            continue;
        }
        seg->graph_id = graph_col_uint32(cursor, SYS_GRAPH_COL_GRAPH_ID);
        seg->space = SPACE_GET(session, graph_col_uint32(cursor, SYS_GRAPH_COL_TABLESPACE_ID));
        partitions = graph_col_uint32(cursor, SYS_GRAPH_COL_VIRTUAL_PARTITION_COUNT);
        found = OG_TRUE;
        break;
    }
    CM_RESTORE_STACK(session->stack);
    if (!found) {
        OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "graph", def->graph_name);
        return OG_ERROR;
    }
    if (def->map_kind < GRAPH_SEG_VERTEX || def->map_kind > GRAPH_SEG_ADJ_DATA || def->map_partition >= partitions) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "graph segment");
        return OG_ERROR;
    }
    if (!spc_valid_space_object(session, seg->space->ctrl->id)) {
        OG_THROW_ERROR(ERR_SPACE_HAS_REPLACED, seg->space->ctrl->name, seg->space->ctrl->name);
        return OG_ERROR;
    }
    seg->session = session;
    seg->segment_id = 1;
    seg->virtual_partition_id = (uint16)def->map_partition;
    seg->kind = def->map_kind;
    seg->logical_extent = def->map_extent_no;
    return OG_SUCCESS;
}

static status_t graph_find_segment(knl_session_t *session, graph_disk_seg_t *seg, bool32 *found)
{
    knl_cursor_t *cursor = NULL;

    *found = OG_FALSE;
    if (graph_dc_reload_table(session, SYS_GRAPH_SEGMENT_ID) != OG_SUCCESS) {
        return OG_ERROR;
    }
    CM_SAVE_STACK(session->stack);
    cursor = knl_push_cursor(session);
    knl_open_sys_cursor(session, cursor, CURSOR_ACTION_SELECT, SYS_GRAPH_SEGMENT_ID, OG_INVALID_ID32);
    for (;;) {
        if (knl_fetch(session, cursor) != OG_SUCCESS) {
            CM_RESTORE_STACK(session->stack);
            return OG_ERROR;
        }
        if (cursor->eof) {
            break;
        }
        if (graph_col_uint32(cursor, SYS_GRAPH_SEGMENT_COL_GRAPH_ID) != seg->graph_id ||
            graph_col_uint32(cursor, SYS_GRAPH_SEGMENT_COL_VIRTUAL_PARTITION_ID) != seg->virtual_partition_id ||
            graph_col_uint32(cursor, SYS_GRAPH_SEGMENT_COL_SEGMENT_KIND) != seg->kind) {
            continue;
        }
        seg->entry.vmid = 0;
        seg->entry.file = (uint16)graph_col_uint32(cursor, SYS_GRAPH_SEGMENT_COL_ENTRY_FILE);
        seg->entry.page = graph_col_uint32(cursor, SYS_GRAPH_SEGMENT_COL_ENTRY_PAGE);
        *found = OG_TRUE;
        break;
    }
    CM_RESTORE_STACK(session->stack);
    return OG_SUCCESS;
}

static status_t graph_insert_segment(knl_session_t *session, graph_disk_seg_t *seg)
{
    knl_cursor_t *cursor = NULL;
    row_assist_t ra;
    status_t status;

    if (graph_dc_reload_table(session, SYS_GRAPH_SEGMENT_ID) != OG_SUCCESS) {
        return OG_ERROR;
    }
    CM_SAVE_STACK(session->stack);
    cursor = knl_push_cursor(session);
    knl_open_sys_cursor(session, cursor, CURSOR_ACTION_INSERT, SYS_GRAPH_SEGMENT_ID, OG_INVALID_ID32);
    row_init(&ra, (char *)cursor->row, HEAP_MAX_ROW_SIZE(session), SYS_GRAPH_SEGMENT_COL_COUNT);
    status = row_put_uint32(&ra, seg->graph_id);
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, seg->virtual_partition_id);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, seg->kind);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, seg->segment_id);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, seg->space->ctrl->id);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, seg->entry.file);
    }
    if (status == OG_SUCCESS) {
        status = row_put_uint32(&ra, seg->entry.page);
    }
    if (status != OG_SUCCESS || knl_internal_insert(session, cursor) != OG_SUCCESS) {
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    CM_RESTORE_STACK(session->stack);
    OG_LOG_RUN_INF("GRAPH_SEGMENT graph=%u partition=%u kind=%u file=%u page=%u", seg->graph_id,
        (uint32)seg->virtual_partition_id, (uint32)seg->kind, (uint32)seg->entry.file, seg->entry.page);
    return OG_SUCCESS;
}

static status_t graph_create_segment(graph_disk_seg_t *seg)
{
    graph_segment_page_body_t body;
    errno_t ret;

    ret = memset_sp(&body, sizeof(body), 0, sizeof(body));
    knl_securec_check(ret);
    graph_fill_identity(&body.identity, seg, OG_INVALID_ID32, 0, 1);
    body.head.segment_format_version = 1;
    body.head.header_bytes = (uint8)sizeof(body.head);
    body.head.virtual_partition_id = seg->virtual_partition_id;
    body.head.graph_id = seg->graph_id;
    body.head.segment_id = seg->segment_id;
    body.head.logical_extent_pages = graph_extent_page_count(seg);
    TO_PAGID_DATA(INVALID_PAGID, body.head.extent_map_root.physical_page_id);

    log_atomic_op_begin(seg->session);
    if (spc_alloc_extent(seg->session, seg->space, seg->space->ctrl->extent_size, &seg->entry, OG_FALSE) !=
        OG_SUCCESS) {
        log_atomic_op_end(seg->session);
        OG_THROW_ERROR(ERR_ALLOC_EXTENT, seg->space->ctrl->name);
        return OG_ERROR;
    }
    spc_create_segment(seg->session, seg->space);
    if (graph_format_logged(seg->session, seg->space, seg->entry, PAGE_TYPE_GRAPH_SEG_HEAD, &body, sizeof(body)) !=
        OG_SUCCESS) {
        log_atomic_op_end(seg->session);
        return OG_ERROR;
    }
    log_atomic_op_end(seg->session);
    return graph_insert_segment(seg->session, seg);
}

static status_t graph_load_extent_pages(graph_disk_seg_t *seg)
{
    graph_segment_page_body_t body;

    if (graph_read_bytes(seg->session, seg->entry, PAGE_TYPE_GRAPH_SEG_HEAD, &body, sizeof(body)) != OG_SUCCESS) {
        return OG_ERROR;
    }
    seg->logical_extent_pages = body.head.logical_extent_pages;
    if (seg->logical_extent_pages == 0) {
        seg->logical_extent_pages = (uint16)GRAPH_LOGICAL_EXTENT_PAGES;
    }
    return OG_SUCCESS;
}

static void graph_choose_extent_pages(graph_disk_seg_t *seg)
{
    uint32 extent_pages;

    seg->logical_extent_pages = (uint16)GRAPH_LOGICAL_EXTENT_PAGES;
    if (seg->kind != GRAPH_SEG_VERTEX || seg->space == NULL || seg->space->ctrl == NULL) {
        return;
    }
    extent_pages = seg->space->ctrl->extent_size;
    if (extent_pages >= 8 && extent_pages <= GRAPH_LOGICAL_EXTENT_PAGES &&
        (extent_pages & (extent_pages - 1)) == 0) {
        seg->logical_extent_pages = (uint16)extent_pages;
    }
}

status_t graph_open_segment(knl_session_t *session, graph_ddl_def_t *def, graph_disk_seg_t *seg, bool32 create)
{
    bool32 found = OG_FALSE;
    errno_t ret = memset_sp(seg, sizeof(*seg), 0, sizeof(*seg));
    knl_securec_check(ret);
    if (graph_lookup_graph(session, def, seg) != OG_SUCCESS || graph_find_segment(session, seg, &found) != OG_SUCCESS) {
        return OG_ERROR;
    }
    if (!found) {
        if (!create) {
            OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "graph segment", def->graph_name);
            return OG_ERROR;
        }
        graph_choose_extent_pages(seg);
        return graph_create_segment(seg);
    }
    return graph_load_extent_pages(seg);
}

status_t knl_graph_write_extent(knl_handle_t handle, graph_ddl_def_t *def)
{
    graph_disk_seg_t seg;

    if (def == NULL) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "graph write");
        return OG_ERROR;
    }
    if (graph_open_segment((knl_session_t *)handle, def, &seg, OG_TRUE) != OG_SUCCESS) {
        return OG_ERROR;
    }
    if (graph_require_writer((knl_session_t *)handle, seg.graph_id) != OG_SUCCESS) {
        return OG_ERROR;
    }
    return graph_bind_extent(&seg);
}

status_t graph_resolve_page(graph_disk_seg_t *seg, uint32 logical_page, page_id_t *physical, uint8 *level)
{
    graph_segment_page_body_t head_body;
    graph_mapping_page_ref_t ref;
    page_id_t node;
    uint32 extent_no = 0;
    uint32 page_offset = 0;
    graph_extent_map_entry_t entry;
    uint32 seen_version = 0;
    uint8 saw_root = 0;

    if (seg->kind == GRAPH_SEG_EDGE && logical_page > GRAPH_EDGE_MAX_LOGICAL_PAGE) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "edge logical page");
        return OG_ERROR;
    }
    if (graph_logical_page_split(logical_page, graph_extent_page_count(seg), &extent_no, &page_offset) != OG_SUCCESS) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "logical page");
        return OG_ERROR;
    }
    if (graph_read_bytes(seg->session, seg->entry, PAGE_TYPE_GRAPH_SEG_HEAD, &head_body, sizeof(head_body)) !=
        OG_SUCCESS) {
        return OG_ERROR;
    }
    if (head_body.head.flags != 0 || graph_ref_empty(&head_body.head.extent_map_root)) {
        OG_LOG_RUN_INF("GRAPH_RESOLVE miss logical=%u", logical_page);
        OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "logical page", "extent map");
        return OG_ERROR;
    }
    ref = head_body.head.extent_map_root;
    graph_unpack_page(ref.physical_page_id, &node);
    if (graph_map_guard_enter_s(seg->session, seg->graph_id, seg->virtual_partition_id, seg->kind, extent_no) !=
        OG_SUCCESS) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "graph mapping guard");
        return OG_ERROR;
    }
    {
        graph_extent_cache_entry_t cached;
        if (graph_extent_cache_lookup(seg->graph_id, seg->virtual_partition_id, seg->kind, extent_no, &cached) &&
            page_offset < cached.page_count) {
            page_id_t got;
            graph_page_identity_t identity;
            page_head_t *page;
            errno_t ret;
            got.file = cached.file;
            got.page = cached.page + page_offset;
            got.aligned = 0;
            buf_enter_page(seg->session, got, LATCH_MODE_S, ENTER_PAGE_NORMAL);
            page = (page_head_t *)CURR_PAGE(seg->session);
            ret = memcpy_sp(&identity, sizeof(identity), (char *)page + PAGE_HEAD_SIZE, sizeof(identity));
            knl_securec_check(ret);
            if (identity.mapping_epoch == cached.extent_epoch && identity.logical_page_no == logical_page) {
                buf_leave_page(seg->session, OG_FALSE);
                *physical = got;
                *level = 0;
                graph_map_guard_leave_s(seg->session, seg->graph_id, seg->virtual_partition_id, seg->kind, extent_no);
                return OG_SUCCESS;
            }
            buf_leave_page(seg->session, OG_FALSE);
            graph_extent_cache_invalidate(seg->graph_id, seg->virtual_partition_id, seg->kind, extent_no);
        }
    }
    for (;;) {
        graph_extent_page_body_t body;
        uint16 slot = 0;
        if (graph_read_bytes(seg->session, node, PAGE_TYPE_GRAPH_EXTENT_MAP, &body, sizeof(body)) != OG_SUCCESS) {
            graph_map_guard_leave_s(seg->session, seg->graph_id, seg->virtual_partition_id, seg->kind, extent_no);
            return OG_ERROR;
        }
        if (body.identity.page_generation != ref.page_generation || body.identity.mapping_epoch != ref.ref_epoch ||
            body.header.flags != 0) {
            graph_map_guard_leave_s(seg->session, seg->graph_id, seg->virtual_partition_id, seg->kind, extent_no);
            return OG_EAGAIN;
        }
        if (!saw_root) {
            *level = body.header.level;
            saw_root = 1;
        }
        if (graph_slot_of(extent_no, body.header.base_logical_extent_no, body.header.level, &slot) != OG_SUCCESS) {
            graph_map_guard_leave_s(seg->session, seg->graph_id, seg->virtual_partition_id, seg->kind, extent_no);
            OG_LOG_RUN_INF("GRAPH_RESOLVE miss logical=%u", logical_page);
            OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "logical page", "extent entry");
            return OG_ERROR;
        }
        if (body.header.level == 0) {
            page_id_t got;
            page_id_t first;
            entry = body.entries[slot];
            seen_version = entry.mapping_version;
            graph_unpack_page(entry.physical_first_page, &first);
            if (graph_extent_entry_accept(&entry, page_offset, head_body.head.logical_extent_pages,
                graph_file_pages(seg->session, first.file), &got) != OG_SUCCESS) {
                graph_map_guard_leave_s(seg->session, seg->graph_id, seg->virtual_partition_id, seg->kind, extent_no);
                OG_LOG_RUN_INF("GRAPH_RESOLVE miss logical=%u", logical_page);
                OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "logical page", "extent entry");
                return OG_ERROR;
            }
            *physical = got;
            {
                graph_extent_cache_entry_t stored;
                stored.graph_id = seg->graph_id;
                stored.virtual_partition_id = seg->virtual_partition_id;
                stored.segment_kind = seg->kind;
                stored.valid = 1;
                stored.logical_extent_no = extent_no;
                stored.mapping_version = entry.mapping_version;
                stored.allocation_generation = entry.allocation_generation;
                stored.page_count = entry.page_count;
                stored.file = first.file;
                stored.page = first.page;
                stored.extent_epoch = entry.extent_epoch;
                graph_extent_cache_store(&stored);
            }
            break;
        }
        if (graph_ref_empty(&body.children[slot])) {
            graph_map_guard_leave_s(seg->session, seg->graph_id, seg->virtual_partition_id, seg->kind, extent_no);
            OG_LOG_RUN_INF("GRAPH_RESOLVE miss logical=%u", logical_page);
            OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "logical page", "extent entry");
            return OG_ERROR;
        }
        ref = body.children[slot];
        graph_unpack_page(ref.physical_page_id, &node);
        *level = body.header.level;
    }
    buf_enter_page(seg->session, *physical, LATCH_MODE_S, ENTER_PAGE_NORMAL);
    {
        graph_page_identity_t identity;
        page_head_t *page = (page_head_t *)CURR_PAGE(seg->session);
        errno_t ret = memcpy_sp(&identity, sizeof(identity), (char *)page + PAGE_HEAD_SIZE, sizeof(identity));
        knl_securec_check(ret);
        if (identity.mapping_epoch != entry.extent_epoch || identity.logical_page_no != logical_page) {
            buf_leave_page(seg->session, OG_FALSE);
            graph_extent_cache_invalidate(seg->graph_id, seg->virtual_partition_id, seg->kind, extent_no);
            graph_map_guard_leave_s(seg->session, seg->graph_id, seg->virtual_partition_id, seg->kind, extent_no);
            return OG_EAGAIN;
        }
        buf_leave_page(seg->session, OG_FALSE);
    }
    {
        graph_extent_page_body_t again;
        page_id_t leaf;
        uint16 slot = 0;
        graph_unpack_page(head_body.head.extent_map_root.physical_page_id, &leaf);
        for (;;) {
            if (graph_read_bytes(seg->session, leaf, PAGE_TYPE_GRAPH_EXTENT_MAP, &again, sizeof(again)) != OG_SUCCESS) {
                graph_map_guard_leave_s(seg->session, seg->graph_id, seg->virtual_partition_id, seg->kind, extent_no);
                return OG_ERROR;
            }
            if (graph_slot_of(extent_no, again.header.base_logical_extent_no, again.header.level, &slot) != OG_SUCCESS) {
                graph_map_guard_leave_s(seg->session, seg->graph_id, seg->virtual_partition_id, seg->kind, extent_no);
                return OG_ERROR;
            }
            if (again.header.level == 0) {
                if (again.entries[slot].mapping_version != seen_version) {
                    graph_extent_cache_invalidate(seg->graph_id, seg->virtual_partition_id, seg->kind, extent_no);
                    graph_map_guard_leave_s(seg->session, seg->graph_id, seg->virtual_partition_id, seg->kind, extent_no);
                    return OG_EAGAIN;
                }
                break;
            }
            if (graph_ref_empty(&again.children[slot])) {
                graph_map_guard_leave_s(seg->session, seg->graph_id, seg->virtual_partition_id, seg->kind, extent_no);
                return OG_EAGAIN;
            }
            graph_unpack_page(again.children[slot].physical_page_id, &leaf);
        }
    }
                graph_map_guard_leave_s(seg->session, seg->graph_id, seg->virtual_partition_id, seg->kind, extent_no);
    return OG_SUCCESS;
}

status_t knl_graph_read_page(knl_handle_t handle, graph_ddl_def_t *def)
{
    graph_disk_seg_t seg;
    page_id_t physical;
    uint8 level = 0;
    status_t status;

    if (def == NULL) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "graph read");
        return OG_ERROR;
    }
    if (graph_open_segment((knl_session_t *)handle, def, &seg, OG_FALSE) != OG_SUCCESS) {
        return OG_ERROR;
    }
    seg.session = (knl_session_t *)handle;
    status = graph_resolve_page(&seg, def->map_extent_no, &physical, &level);
    if (status == OG_EAGAIN) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "graph mapping epoch");
        return OG_ERROR;
    }
    if (status != OG_SUCCESS) {
        return status;
    }
    OG_LOG_RUN_INF("GRAPH_RESOLVE logical=%u file=%u page=%u level=%u", def->map_extent_no, (uint32)physical.file,
        physical.page, (uint32)level);
    return OG_SUCCESS;
}

status_t graph_segment_set_hwm(graph_disk_seg_t *seg, uint32 hwm, uint16 slot_size, uint16 slots_per_page,
    uint16 itl_capacity)
{
    graph_segment_page_body_t head_body;
    rd_graph_extent_publish_t redo;
    page_head_t *page = NULL;
    graph_segment_head_t *head = NULL;
    errno_t ret;

    log_atomic_op_begin(seg->session);
    buf_enter_page(seg->session, seg->entry, LATCH_MODE_X, ENTER_PAGE_NORMAL);
    page = (page_head_t *)CURR_PAGE(seg->session);
    if (page->type != PAGE_TYPE_GRAPH_SEG_HEAD) {
        buf_leave_page(seg->session, OG_FALSE);
        log_atomic_op_end(seg->session);
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "graph segment page");
        return OG_ERROR;
    }
    ret = memcpy_sp(&head_body, sizeof(head_body), (char *)page + PAGE_HEAD_SIZE, sizeof(head_body));
    knl_securec_check(ret);
    head = &head_body.head;
    head->next_logical_page_no = hwm;
    if (head->default_slot_size == 0 && slot_size != 0) {
        head->default_slot_size = slot_size;
        head->default_slots_per_page = slots_per_page;
        head->fixed_itl_capacity = itl_capacity;
    }
    ret = memcpy_sp((char *)page + PAGE_HEAD_SIZE, PAGE_VALID_SIZE(seg->session), &head_body, sizeof(head_body));
    knl_securec_check(ret);
    ret = memset_sp(&redo, sizeof(redo), 0, sizeof(redo));
    knl_securec_check(ret);
    redo.page_id = seg->entry;
    redo.root = head->extent_map_root;
    redo.next_logical_page_no = head->next_logical_page_no;
    redo.allocated_page_count = head->allocated_page_count;
    log_put(seg->session, RD_GRAPH_EXTENT_PUBLISH, &redo, sizeof(redo), LOG_ENTRY_FLAG_NONE);
    buf_leave_page(seg->session, OG_TRUE);
    log_atomic_op_end(seg->session);
    return OG_SUCCESS;
}
