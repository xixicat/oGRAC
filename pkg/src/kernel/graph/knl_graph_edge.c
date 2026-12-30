#include "knl_graph_edge.h"

#include "knl_graph_inline.h"
#include "knl_graph_reclaim.h"
#include "knl_graph_edgeimg.h"
#include "knl_graph_freedir.h"
#include "knl_graph_packed.h"
#include "knl_graph_excl.h"
#include "knl_graph_shard.h"
#include "knl_graph_adj.h"
#include "knl_graph_redo.h"
#include "knl_graph_slot.h"
#include "knl_graph_vertex.h"
#include "knl_graph_dc.h"
#include "knl_graph_segment_internal.h"
#include "knl_graph_route.h"
#include "knl_session.h"
#include "knl_context.h"
#include "knl_interface.h"
#include "knl_undo.h"
#include "knl_tran.h"
#include "cm_row.h"
#include "cm_error.h"
#include "cm_text.h"
#include "cm_date.h"
#include "dml_defs.h"
#include "xact_defs.h"
#include "knl_buffer.h"
#include "knl_log.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define GRAPH_EDGE_DIR_OUT 1u
#define GRAPH_EDGE_DIR_IN 2u
#define GRAPH_EDGE_DIR_BOTH 3u

static const char *edge_prop(const graph_ddl_def_t *def, const char *name);

typedef struct st_edge_put {
    uint16 entry_size;
    uint8 payload[16];
    uint16 payload_len;
    uint8 payload_bytes;
    uint8 ordered;
    uint8 sort_desc;
    uint8 sort_width;
    int64 sort_key;
    uint16 sort_state;
} edge_put_t;

static uint32 g_graph_edge_slot_reads = 0;

typedef struct st_edge_inline_rt {
    graph_layout_ref_t layout;
    graph_inline_proj_t edge[8];
    graph_inline_proj_t out[8];
    graph_inline_proj_t in[8];
    uint32 edge_n;
    uint32 out_n;
    uint32 in_n;
    uint16 slot_size;
    uint16 out_entry;
    uint16 in_entry;
} edge_inline_rt_t;

uint32 graph_edge_slot_read_count(void)
{
    return g_graph_edge_slot_reads;
}

void graph_edge_slot_read_reset(void)
{
    g_graph_edge_slot_reads = 0;
}

typedef struct st_graph_span {
    uint16 offset;
    uint16 length;
} graph_span_t;

static void edge_copy(char *dst, uint32 cap, const char *src)
{
    uint32 i;

    if (dst == NULL || cap == 0) {
        return;
    }
    if (src == NULL) {
        dst[0] = '\0';
        return;
    }
    for (i = 0; i + 1 < cap && src[i] != '\0'; i++) {
        dst[i] = src[i];
    }
    dst[i] = '\0';
}

static int edge_eq(const char *left, const char *right)
{
    if (left == NULL || right == NULL) {
        return 0;
    }
    while (*left != '\0' && *right != '\0') {
        unsigned char a = (unsigned char)*left;
        unsigned char b = (unsigned char)*right;
        if (a >= 'A' && a <= 'Z') {
            a = (unsigned char)(a + 32);
        }
        if (b >= 'A' && b <= 'Z') {
            b = (unsigned char)(b + 32);
        }
        if (a != b) {
            return 0;
        }
        left++;
        right++;
    }
    return *left == *right;
}

static status_t edge_resolve_token(knl_session_t *session, char *value)
{
    char resolved[GRAPH_PROP_VALUE_LEN];

    if (value == NULL || value[0] != '$') {
        return OG_SUCCESS;
    }
    OG_RETURN_IFERR(graph_bind_get(session->id, value + 1, resolved, sizeof(resolved)));
    edge_copy(value, GRAPH_PROP_VALUE_LEN, resolved);
    return OG_SUCCESS;
}

static status_t edge_open_mode(knl_session_t *session, graph_ddl_def_t *def, uint32 partition, uint8 kind,
    graph_disk_seg_t *seg, int create)
{
    uint32 saved_part = def->map_partition;
    uint8 saved_kind = def->map_kind;
    status_t status;

    def->map_partition = partition;
    def->map_kind = kind;
    status = graph_open_segment(session, def, seg, create ? OG_TRUE : OG_FALSE);
    def->map_partition = saved_part;
    def->map_kind = saved_kind;
    if (status == OG_SUCCESS) {
        seg->session = session;
    }
    return status;
}

static status_t edge_open(knl_session_t *session, graph_ddl_def_t *def, uint32 partition, uint8 kind,
    graph_disk_seg_t *seg)
{
    return edge_open_mode(session, def, partition, kind, seg, 1);
}

static status_t edge_read_hwm(graph_disk_seg_t *seg, uint32 *hwm);

static status_t edge_bind_for(graph_disk_seg_t *seg, uint32 logical)
{
    uint32 pages = graph_extent_page_count(seg);
    uint32 hwm = 0;

    if (pages == 0) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "graph extent");
        return OG_ERROR;
    }
    seg->logical_extent = logical / pages;
    if (edge_read_hwm(seg, &hwm) == OG_SUCCESS && hwm / pages > seg->logical_extent) {
        seg->logical_extent = hwm / pages;
    }
    return graph_bind_extent(seg);
}

static status_t edge_map(graph_disk_seg_t *seg, uint32 logical, page_id_t *physical)
{
    uint8 level = 0;
    status_t status;

    status = graph_resolve_page(seg, logical, physical, &level);
    if (status == OG_SUCCESS) {
        return OG_SUCCESS;
    }
    cm_reset_error();
    OG_RETURN_IFERR(edge_bind_for(seg, logical));
    return graph_resolve_page(seg, logical, physical, &level);
}

static void edge_fill_identity(graph_page_identity_t *identity, graph_disk_seg_t *seg, uint32 logical)
{
    errno_t ret = memset_sp(identity, sizeof(*identity), 0, sizeof(*identity));

    knl_securec_check(ret);
    identity->identity_version = 1;
    identity->identity_bytes = (uint8)sizeof(*identity);
    identity->segment_kind = seg->kind;
    identity->graph_id = seg->graph_id;
    identity->segment_id = seg->segment_id;
    identity->logical_page_no = logical;
    identity->mapping_epoch = 1;
    identity->virtual_partition_id = seg->virtual_partition_id;
    identity->page_generation = 1;
}

static status_t edge_format_image(graph_disk_seg_t *seg, page_id_t physical, page_type_t type, uint8 *image,
    uint32 body_size)
{
    knl_session_t *session = seg->session;
    status_t status;

    if (body_size == 0 || body_size > 4096) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "graph page body");
        return OG_ERROR;
    }
    log_atomic_op_begin(session);
    status = graph_format_logged(session, seg->space, physical, type, image + PAGE_HEAD_SIZE, body_size);
    log_atomic_op_end(session);
    return status;
}

static int edge_pcn_byte(uint32 offset, uint32 size)
{
    uint32 pcn_at = (uint32)OFFSET_OF(page_head_t, pcn);
    uint32 tail_at = size - (uint32)sizeof(page_tail_t);

    return (offset >= pcn_at && offset < pcn_at + (uint32)sizeof(uint32)) || offset >= tail_at;
}

static uint32 edge_diff(const uint8 *before, const uint8 *after, uint32 size, graph_span_t *spans, uint32 cap)
{
    uint32 i = 0;
    uint32 count = 0;

    while (i < size) {
        uint32 start;
        uint32 gap = 0;
        if (edge_pcn_byte(i, size) || before[i] == after[i]) {
            i++;
            continue;
        }
        start = i;
        while (i < size) {
            if (edge_pcn_byte(i, size)) {
                break;
            }
            if (before[i] != after[i]) {
                gap = 0;
                i++;
                continue;
            }
            gap++;
            if (gap > 16u) {
                i -= gap - 1u;
                break;
            }
            i++;
        }
        if (count >= cap || i - start > 8192u) {
            return UINT32_MAX;
        }
        spans[count].offset = (uint16)start;
        spans[count].length = (uint16)(i - start);
        count++;
    }
    return count;
}

static status_t edge_write_spans(knl_session_t *session, page_id_t physical, uint8 *before, uint8 *after,
    graph_span_t *spans, uint32 count)
{
    uint32 i;
    uint32 need = 64;
    errno_t ret;

    for (i = 0; i < count; i++) {
        need += (uint32)sizeof(undo_graph_update_t) + spans[i].length;
    }
    if (session->rm->txn == NULL && tx_begin(session) != OG_SUCCESS) {
        return OG_ERROR;
    }
    if (undo_multi_prepare(session, count == 0 ? 1 : count, need, OG_TRUE, OG_FALSE) != OG_SUCCESS) {
        return OG_ERROR;
    }
    log_atomic_op_begin(session);
    buf_enter_page(session, physical, LATCH_MODE_X, ENTER_PAGE_NORMAL);
    if (CURR_PAGE(session) == NULL) {
        buf_leave_page(session, OG_FALSE);
        log_atomic_op_end(session);
        return OG_ERROR;
    }
    for (i = 0; i < count; i++) {
        if (memcmp((uint8 *)CURR_PAGE(session) + spans[i].offset, before + spans[i].offset, spans[i].length) != 0) {
            buf_leave_page(session, OG_FALSE);
            log_atomic_op_end(session);
            return OG_EAGAIN;
        }
    }
    for (i = 0; i < count; i++) {
        undo_data_t undo;
        undo_graph_update_t head;
        rd_graph_update_bytes_t redo;
        uint8 *undo_buf = (uint8 *)cm_push(session->stack, sizeof(head) + spans[i].length);
        char *redo_buf = (char *)cm_push(session->stack, sizeof(redo) + spans[i].length);

        if (undo_buf == NULL || redo_buf == NULL) {
            buf_leave_page(session, OG_TRUE);
            log_atomic_op_end(session);
            return OG_ERROR;
        }
        graph_apply_page_bytes(session, (char *)CURR_PAGE(session), spans[i].offset,
            (const char *)(after + spans[i].offset), spans[i].length);
        head.offset = spans[i].offset;
        head.size = spans[i].length;
        ret = memcpy_sp(undo_buf, sizeof(head) + spans[i].length, &head, sizeof(head));
        knl_securec_check(ret);
        ret = memcpy_sp(undo_buf + sizeof(head), spans[i].length, before + spans[i].offset, spans[i].length);
        knl_securec_check(ret);
        ret = memset_sp(&undo, sizeof(undo), 0, sizeof(undo));
        knl_securec_check(ret);
        undo.type = UNDO_GRAPH_UPDATE_BYTES;
        undo.size = (uint32)sizeof(head) + spans[i].length;
        undo.data = (char *)undo_buf;
        undo.ssn = session->rm->ssn;
        SET_ROWID_PAGE(&undo.rowid, physical);
        if (i > 0) {
            undo_page_info_t *info = UNDO_GET_PAGE_INFO(session, OG_TRUE);
            undo.snapshot.undo_page = info->undo_rid.page_id;
            undo.snapshot.undo_slot = (uint16)(info->undo_rid.slot - 1u);
        }
        undo_write(session, &undo, OG_TRUE, OG_FALSE);
        ret = memset_sp(&redo, sizeof(redo), 0, sizeof(redo));
        knl_securec_check(ret);
        redo.page_id = physical;
        redo.offset = spans[i].offset;
        redo.size = spans[i].length;
        ret = memcpy_sp(redo_buf, sizeof(redo) + spans[i].length, &redo, sizeof(redo));
        knl_securec_check(ret);
        ret = memcpy_sp(redo_buf + sizeof(redo), spans[i].length, after + spans[i].offset, spans[i].length);
        knl_securec_check(ret);
        log_put(session, RD_GRAPH_UPDATE_BYTES, redo_buf, (uint32)sizeof(redo) + spans[i].length, LOG_ENTRY_FLAG_NONE);
        cm_pop(session->stack);
        cm_pop(session->stack);
    }
    buf_leave_page(session, count > 0 ? OG_TRUE : OG_FALSE);
    log_atomic_op_end(session);
    return log_flush(session, NULL, NULL, NULL, NULL);
}

static status_t edge_publish(knl_session_t *session, page_id_t physical, uint8 *before, uint8 *after)
{
    graph_span_t spans[64];
    uint32 count;
    uint32 attempt;

    count = edge_diff(before, after, DEFAULT_PAGE_SIZE(session), spans, 64);
    if (count == UINT32_MAX) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "graph page delta");
        return OG_ERROR;
    }
    if (count == 0) {
        return OG_SUCCESS;
    }
    for (attempt = 0; attempt < 3; attempt++) {
        status_t status = edge_write_spans(session, physical, before, after, spans, count);
        if (status != OG_EAGAIN) {
            return status;
        }
    }
    OG_THROW_ERROR(ERR_INVALID_PARAMETER, "graph page retry");
    return OG_ERROR;
}

static graph_free_dir_header_t *edge_free_header(uint8 *page)
{
    return (graph_free_dir_header_t *)(page + PAGE_HEAD_SIZE + sizeof(graph_page_identity_t));
}

static status_t edge_read_copy(knl_session_t *session, page_id_t physical, uint8 *image, page_type_t expect)
{
    errno_t ret;

    buf_enter_page(session, physical, LATCH_MODE_S, ENTER_PAGE_NORMAL);
    if (CURR_PAGE(session) == NULL || ((page_head_t *)CURR_PAGE(session))->type != (uint8)expect) {
        uint8 got = CURR_PAGE(session) == NULL ? 0 : ((page_head_t *)CURR_PAGE(session))->type;
        OG_LOG_RUN_INF("GRAPH_EDGE_PAGE expect=%u got=%u file=%u page=%u", (uint32)expect, (uint32)got,
            (uint32)physical.file, physical.page);
        buf_leave_page(session, OG_FALSE);
        return OG_ERROR;
    }
    ret = memcpy_sp(image, DEFAULT_PAGE_SIZE(session), CURR_PAGE(session), DEFAULT_PAGE_SIZE(session));
    knl_securec_check(ret);
    buf_leave_page(session, OG_FALSE);
    return OG_SUCCESS;
}

static status_t edge_read_hwm(graph_disk_seg_t *seg, uint32 *hwm)
{
    uint8 body[sizeof(graph_page_identity_t) + sizeof(graph_segment_head_t)];
    graph_segment_head_t *head = (graph_segment_head_t *)(body + sizeof(graph_page_identity_t));

    OG_RETURN_IFERR(graph_read_bytes(seg->session, seg->entry, PAGE_TYPE_GRAPH_SEG_HEAD, body, sizeof(body)));
    *hwm = head->next_logical_page_no;
    return OG_SUCCESS;
}

static status_t edge_log_free(knl_session_t *session, page_id_t physical, uint32 logical, uint16 count, uint16 flags,
    uint8 pop)
{
    rd_graph_free_dir_t redo;
    errno_t ret = memset_sp(&redo, sizeof(redo), 0, sizeof(redo));

    knl_securec_check(ret);
    redo.page_id = physical;
    redo.logical_page = logical;
    redo.entry_count = count;
    redo.flags = flags;
    redo.kind = pop ? 1 : 2;
    log_put(session, pop ? RD_GRAPH_FREE_POP : RD_GRAPH_FREE_PUSH, &redo, sizeof(redo), LOG_ENTRY_FLAG_NONE);
    return OG_SUCCESS;
}

static status_t edge_ensure_index(graph_disk_seg_t *seg, page_id_t *index_page)
{
    knl_session_t *session = seg->session;
    uint32 page_size = DEFAULT_PAGE_SIZE(session);
    uint8 *image = NULL;
    graph_page_identity_t identity;
    page_head_t *page = NULL;
    status_t status = OG_SUCCESS;

    OG_RETURN_IFERR(edge_map(seg, 0, index_page));
    buf_enter_page(session, *index_page, LATCH_MODE_S, ENTER_PAGE_NORMAL);
    page = (page_head_t *)CURR_PAGE(session);
    if (page != NULL) {
        graph_page_identity_t *ident = (graph_page_identity_t *)((uint8 *)page + PAGE_HEAD_SIZE);
        int ours = ident->graph_id == seg->graph_id && ident->segment_id == seg->segment_id &&
            ident->logical_page_no == 0 && ident->virtual_partition_id == seg->virtual_partition_id;
        if (ours && page->type == PAGE_TYPE_GRAPH_FREE_DIR) {
            buf_leave_page(session, OG_FALSE);
            return OG_SUCCESS;
        }
        if (ours && page->type == PAGE_TYPE_GRAPH_EDGE) {
            graph_edge_page_header_t *edge = graph_edge_header((uint8 *)page, DEFAULT_PAGE_SIZE(session));
            if (edge != NULL && edge->used_slots > 0) {
                buf_leave_page(session, OG_FALSE);
                OG_THROW_ERROR(ERR_INVALID_PARAMETER, "graph free index");
                return OG_ERROR;
            }
        }
        if (ours && page->type == PAGE_TYPE_GRAPH_ADJ_DIR) {
            graph_adj_dir_page_header_t *adj = (graph_adj_dir_page_header_t *)((uint8 *)page + PAGE_HEAD_SIZE +
                sizeof(graph_page_identity_t));
            if (adj->object_count > 0 || (adj->flags & GRAPH_ADJ_F_SHARED) != 0) {
                buf_leave_page(session, OG_FALSE);
                OG_THROW_ERROR(ERR_INVALID_PARAMETER, "graph free index");
                return OG_ERROR;
            }
        }
    }
    buf_leave_page(session, OG_FALSE);
    CM_SAVE_STACK(session->stack);
    image = (uint8 *)cm_push(session->stack, page_size);
    if (image == NULL) {
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    edge_fill_identity(&identity, seg, 0);
    if (graph_free_index_format(image, page_size, seg->graph_id, seg->segment_id) != OG_SUCCESS) {
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    *(graph_page_identity_t *)(image + PAGE_HEAD_SIZE) = identity;
    edge_free_header(image)->next_logical_page_no = 1;
    status = edge_format_image(seg, *index_page, PAGE_TYPE_GRAPH_FREE_DIR, image,
        (uint32)(sizeof(graph_page_identity_t) + sizeof(graph_free_dir_header_t)));
    CM_RESTORE_STACK(session->stack);
    return status;
}

static status_t edge_bump_logical(graph_disk_seg_t *seg, uint32 *logical)
{
    knl_session_t *session = seg->session;
    page_id_t index_page;
    uint32 hwm = 0;
    uint32 next;
    uint32 attempt;

    OG_RETURN_IFERR(edge_ensure_index(seg, &index_page));
    for (attempt = 0; attempt < 4; attempt++) {
        uint8 *image = NULL;
        graph_free_dir_header_t *header = NULL;
        CM_SAVE_STACK(session->stack);
        image = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
        if (image == NULL || edge_read_copy(session, index_page, image, PAGE_TYPE_GRAPH_FREE_DIR) != OG_SUCCESS) {
            CM_RESTORE_STACK(session->stack);
            return OG_ERROR;
        }
        header = edge_free_header(image);
        {
            uint32 observed = header->next_logical_page_no;
            page_id_t probe;
            next = observed;
            if (next == 0xFFFFFFFFU || next == 0) {
                next = 1;
            }
            if (edge_read_hwm(seg, &hwm) != OG_SUCCESS) {
                CM_RESTORE_STACK(session->stack);
                return OG_ERROR;
            }
            if (next >= hwm || edge_map(seg, next, &probe) != OG_SUCCESS) {
                uint32 pages = graph_extent_page_count(seg);
                cm_reset_error();
                if (next >= hwm) {
                    CM_RESTORE_STACK(session->stack);
                    OG_RETURN_IFERR(edge_bind_for(seg, next));
                    continue;
                }
                next = seg->logical_extent * pages;
                if (next == 0) {
                    next = 1;
                }
                if (edge_map(seg, next, &probe) != OG_SUCCESS) {
                    CM_RESTORE_STACK(session->stack);
                    return OG_ERROR;
                }
            }
            log_atomic_op_begin(session);
            buf_enter_page(session, index_page, LATCH_MODE_X, ENTER_PAGE_NORMAL);
            header = edge_free_header((uint8 *)CURR_PAGE(session));
            if (header->next_logical_page_no != observed) {
                buf_leave_page(session, OG_FALSE);
                log_atomic_op_end(session);
                CM_RESTORE_STACK(session->stack);
                continue;
            }
            {
                uint16 offset = (uint16)((uint8 *)&header->next_logical_page_no - (uint8 *)CURR_PAGE(session));
                rd_graph_update_bytes_t redo;
                char buf[sizeof(redo) + sizeof(uint32)];
                errno_t ret;
                header->next_logical_page_no = next + 1;
                ret = memset_sp(&redo, sizeof(redo), 0, sizeof(redo));
                knl_securec_check(ret);
                redo.page_id = index_page;
                redo.offset = offset;
                redo.size = sizeof(uint32);
                ret = memcpy_sp(buf, sizeof(buf), &redo, sizeof(redo));
                knl_securec_check(ret);
                ret = memcpy_sp(buf + sizeof(redo), sizeof(uint32), &header->next_logical_page_no, sizeof(uint32));
                knl_securec_check(ret);
                log_put(session, RD_GRAPH_UPDATE_BYTES, buf, (uint32)sizeof(buf), LOG_ENTRY_FLAG_NONE);
            }
            buf_leave_page(session, OG_TRUE);
            log_atomic_op_end(session);
            CM_RESTORE_STACK(session->stack);
            *logical = next;
            return log_flush(session, NULL, NULL, NULL, NULL);
        }
    }
    OG_THROW_ERROR(ERR_INVALID_PARAMETER, "graph logical page");
    return OG_ERROR;
}

static status_t edge_stack_page(graph_disk_seg_t *seg, uint16 schema, uint16 slot_size, uint8 bucket,
    uint32 *stack_logical, page_id_t *stack_physical)
{
    knl_session_t *session = seg->session;
    page_id_t index_page;
    uint8 *image = NULL;
    graph_free_dir_index_entry_t entry;
    graph_page_identity_t identity;

    OG_RETURN_IFERR(edge_ensure_index(seg, &index_page));
    {
    CM_SAVE_STACK(session->stack);
    image = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
    if (image == NULL || edge_read_copy(session, index_page, image, PAGE_TYPE_GRAPH_FREE_DIR) != OG_SUCCESS) {
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    if (graph_free_index_find(image, DEFAULT_PAGE_SIZE(session), schema, slot_size, bucket, &entry) == OG_SUCCESS &&
        entry.head_logical_page_no != 0xFFFFFFFFU) {
        *stack_logical = entry.head_logical_page_no;
        CM_RESTORE_STACK(session->stack);
        return edge_map(seg, *stack_logical, stack_physical);
    }
    CM_RESTORE_STACK(session->stack);
    }
    OG_RETURN_IFERR(edge_bump_logical(seg, stack_logical));
    OG_RETURN_IFERR(edge_map(seg, *stack_logical, stack_physical));
    {
    CM_SAVE_STACK(session->stack);
    image = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
    if (image == NULL) {
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    edge_fill_identity(&identity, seg, *stack_logical);
    if (graph_free_stack_format(image, DEFAULT_PAGE_SIZE(session), seg->graph_id, seg->segment_id, schema, slot_size,
        bucket) != OG_SUCCESS) {
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    *(graph_page_identity_t *)(image + PAGE_HEAD_SIZE) = identity;
    if (edge_format_image(seg, *stack_physical, PAGE_TYPE_GRAPH_FREE_DIR, image,
        (uint32)(sizeof(graph_page_identity_t) + sizeof(graph_free_dir_header_t))) != OG_SUCCESS) {
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    if (edge_read_copy(session, index_page, image, PAGE_TYPE_GRAPH_FREE_DIR) != OG_SUCCESS ||
        graph_free_index_set(image, DEFAULT_PAGE_SIZE(session), schema, slot_size, bucket, *stack_logical, 0) !=
        OG_SUCCESS) {
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    {
        uint8 *after = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
        status_t status;
        if (after == NULL) {
            CM_RESTORE_STACK(session->stack);
            return OG_ERROR;
        }
        memcpy(after, image, DEFAULT_PAGE_SIZE(session));
        if (edge_read_copy(session, index_page, image, PAGE_TYPE_GRAPH_FREE_DIR) != OG_SUCCESS) {
            CM_RESTORE_STACK(session->stack);
            return OG_ERROR;
        }
        status = edge_publish(session, index_page, image, after);
        CM_RESTORE_STACK(session->stack);
        return status;
    }
    }
}

static status_t edge_pop_bucket(graph_disk_seg_t *seg, uint16 schema, uint16 slot_size, int bucket,
    uint32 *logical, page_id_t *physical)
{
    uint32 stack_logical = 0;
    page_id_t stack_page;
    knl_session_t *session = seg->session;
    graph_free_dir_header_t *header = NULL;

    if (bucket < 0) {
        return OG_ERROR;
    }
    if (edge_stack_page(seg, schema, slot_size, (uint8)bucket, &stack_logical, &stack_page) != OG_SUCCESS) {
        return OG_ERROR;
    }
    log_atomic_op_begin(session);
    buf_enter_page(session, stack_page, LATCH_MODE_X, ENTER_PAGE_NORMAL);
    if (CURR_PAGE(session) == NULL || graph_free_stack_pop((uint8 *)CURR_PAGE(session), DEFAULT_PAGE_SIZE(session),
        logical) != OG_SUCCESS) {
        buf_leave_page(session, OG_FALSE);
        log_atomic_op_end(session);
        return OG_ERROR;
    }
    header = edge_free_header((uint8 *)CURR_PAGE(session));
    (void)edge_log_free(session, stack_page, 0xFFFFFFFFU, header->entry_count, 0, 1);
    buf_leave_page(session, OG_TRUE);
    log_atomic_op_end(session);
    OG_RETURN_IFERR(log_flush(session, NULL, NULL, NULL, NULL));
    return edge_map(seg, *logical, physical);
}

static status_t edge_push_bucket(graph_disk_seg_t *seg, uint16 schema, uint16 slot_size, int bucket, uint32 logical,
    page_id_t data_page, uint16 flags)
{
    uint32 stack_logical = 0;
    page_id_t stack_page;
    knl_session_t *session = seg->session;
    graph_free_dir_header_t *header = NULL;
    page_type_t data_type;

    if (bucket < 0) {
        return OG_SUCCESS;
    }
    OG_RETURN_IFERR(edge_stack_page(seg, schema, slot_size, (uint8)bucket, &stack_logical, &stack_page));
    if (graph_page_id_less(data_page.file, data_page.page, stack_page.file, stack_page.page)) {
        log_atomic_op_begin(session);
        buf_enter_page(session, data_page, LATCH_MODE_X, ENTER_PAGE_NORMAL);
        data_type = (page_type_t)((page_head_t *)CURR_PAGE(session))->type;
        if (data_type == PAGE_TYPE_GRAPH_EDGE) {
            graph_edge_header((uint8 *)CURR_PAGE(session), DEFAULT_PAGE_SIZE(session))->flags = flags;
        } else {
            ((graph_adj_dir_page_header_t *)((uint8 *)CURR_PAGE(session) + PAGE_HEAD_SIZE +
                sizeof(graph_page_identity_t)))->flags = (uint8)flags;
        }
        (void)edge_log_free(session, data_page, logical, 0, flags, 0);
        buf_enter_page(session, stack_page, LATCH_MODE_X, ENTER_PAGE_NORMAL);
        if (graph_free_stack_push((uint8 *)CURR_PAGE(session), DEFAULT_PAGE_SIZE(session), logical) != OG_SUCCESS) {
            buf_leave_page(session, OG_TRUE);
            buf_leave_page(session, OG_TRUE);
            log_atomic_op_end(session);
            return OG_ERROR;
        }
        header = edge_free_header((uint8 *)CURR_PAGE(session));
        (void)edge_log_free(session, stack_page, logical, header->entry_count, flags, 0);
        buf_leave_page(session, OG_TRUE);
        buf_leave_page(session, OG_TRUE);
        log_atomic_op_end(session);
        return log_flush(session, NULL, NULL, NULL, NULL);
    }
    log_atomic_op_begin(session);
    buf_enter_page(session, stack_page, LATCH_MODE_X, ENTER_PAGE_NORMAL);
    if (graph_free_stack_push((uint8 *)CURR_PAGE(session), DEFAULT_PAGE_SIZE(session), logical) != OG_SUCCESS) {
        buf_leave_page(session, OG_FALSE);
        log_atomic_op_end(session);
        return OG_ERROR;
    }
    header = edge_free_header((uint8 *)CURR_PAGE(session));
    (void)edge_log_free(session, stack_page, logical, header->entry_count, flags, 0);
    buf_enter_page(session, data_page, LATCH_MODE_X, ENTER_PAGE_NORMAL);
    data_type = (page_type_t)((page_head_t *)CURR_PAGE(session))->type;
    if (data_type == PAGE_TYPE_GRAPH_EDGE) {
        graph_edge_header((uint8 *)CURR_PAGE(session), DEFAULT_PAGE_SIZE(session))->flags = flags;
    } else {
        ((graph_adj_dir_page_header_t *)((uint8 *)CURR_PAGE(session) + PAGE_HEAD_SIZE +
            sizeof(graph_page_identity_t)))->flags = (uint8)flags;
    }
    (void)edge_log_free(session, data_page, logical, 0, flags, 0);
    buf_leave_page(session, OG_TRUE);
    buf_leave_page(session, OG_TRUE);
    log_atomic_op_end(session);
    return log_flush(session, NULL, NULL, NULL, NULL);
}

static status_t edge_load_inline(knl_session_t *session, uint32 graph_id, uint16 schema, edge_inline_rt_t *rt)
{
    bool32 found = OG_FALSE;

    memset(rt, 0, sizeof(*rt));
    rt->slot_size = 40;
    rt->out_entry = GRAPH_ENTRY_SIZE_16;
    rt->in_entry = GRAPH_ENTRY_SIZE_16;
    if (graph_dc_get_layout_ref(session, graph_id, schema, &found, &rt->layout) != OG_SUCCESS || !found) {
        return OG_SUCCESS;
    }
    if (rt->layout.slot_size == 40 || rt->layout.slot_size == 48 || rt->layout.slot_size == 56 ||
        rt->layout.slot_size == 64) {
        rt->slot_size = (uint16)rt->layout.slot_size;
    }
    rt->out_entry = graph_entry_size_of_payload((uint8)rt->layout.out_inline_bytes);
    rt->in_entry = graph_entry_size_of_payload((uint8)rt->layout.in_inline_bytes);
    if (rt->out_entry == 0) {
        rt->out_entry = GRAPH_ENTRY_SIZE_16;
    }
    if (rt->in_entry == 0) {
        rt->in_entry = GRAPH_ENTRY_SIZE_16;
    }
    (void)graph_dc_load_inline_proj(session, graph_id, schema, GRAPH_INLINE_DIR_EDGE, rt->edge, 8, &rt->edge_n);
    (void)graph_dc_load_inline_proj(session, graph_id, schema, GRAPH_INLINE_DIR_OUT, rt->out, 8, &rt->out_n);
    (void)graph_dc_load_inline_proj(session, graph_id, schema, GRAPH_INLINE_DIR_IN, rt->in, 8, &rt->in_n);
    return OG_SUCCESS;
}

static status_t edge_encode_proj(const graph_inline_proj_t *proj, uint32 count, const graph_ddl_def_t *def,
    uint16 *bitmap, uint8 *values, uint16 cap, uint16 *written)
{
    uint8 states[8];
    uint8 packed_values[8 * GRAPH_INLINE_VALUE_MAX];
    uint32 i;

    *bitmap = 0;
    memset(states, 0, sizeof(states));
    memset(packed_values, 0, sizeof(packed_values));
    for (i = 0; i < count; i++) {
        const char *text = edge_prop(def, proj[i].property_name);
        uint16 state = GRAPH_INLINE_STATE_NULL;
        uint8 *out = packed_values + i * GRAPH_INLINE_VALUE_MAX;

        if (proj[i].target_type == GRAPH_INLINE_HASH32) {
            uint8 canon[256];
            uint32 used = 0;
            uint32 p;
            uint32 hash;
            for (p = 0; p < def->prop_count; p++) {
                const char *val = def->props[p].value;
                if (graph_hash32_append(canon, sizeof(canon), &used, 1, val == NULL || val[0] == '\0',
                    (const uint8 *)val, val == NULL ? 0 : (uint32)strlen(val)) != OG_SUCCESS) {
                    return OG_ERROR;
                }
            }
            hash = graph_hash32_bytes(canon, used);
            memcpy(out, &hash, sizeof(hash));
            states[i] = GRAPH_INLINE_STATE_VALID;
        } else if (text == NULL) {
            states[i] = GRAPH_INLINE_STATE_NULL;
        } else if (proj[i].target_type == GRAPH_INLINE_FP32 || proj[i].target_type == GRAPH_INLINE_FP64) {
            if (graph_inline_encode_fp(proj[i].target_type, strtod(text, NULL), 0, proj[i].overflow, out,
                proj[i].encoded_width, &state) != OG_SUCCESS) {
                return OG_ERROR;
            }
            states[i] = (uint8)state;
        } else if (proj[i].target_type == GRAPH_INLINE_TIME32 || proj[i].target_type == GRAPH_INLINE_TIME64) {
            int64 unix_us = 0;
            if (graph_inline_parse_time_us(text, &unix_us) != OG_SUCCESS ||
                graph_inline_time_encode(proj[i].target_type, unix_us, proj[i].base_time_us, proj[i].unit,
                    proj[i].overflow, out, proj[i].encoded_width, &state) != OG_SUCCESS) {
                return OG_ERROR;
            }
            states[i] = (uint8)state;
        } else {
            if (graph_inline_encode_int(proj[i].target_type, (int64)strtoll(text, NULL, 10), proj[i].base_int,
                proj[i].overflow, out, proj[i].encoded_width, &state) != OG_SUCCESS) {
                return OG_ERROR;
            }
            states[i] = (uint8)state;
        }
        *bitmap = graph_inline_state_set(*bitmap, (uint8)i, states[i]);
    }
    return graph_inline_pack_values(proj, (uint8)count, states, packed_values, values, cap, written);
}

static void edge_dir_payload(const graph_inline_proj_t *proj, uint32 count, uint16 bitmap, const uint8 *values,
    uint16 value_len, uint8 payload_bytes, uint8 *payload)
{
    memset(payload, 0, 16);
    if (payload_bytes == 0) {
        return;
    }
    memcpy(payload, &bitmap, sizeof(bitmap));
    if (value_len > 0) {
        uint16 n = value_len;
        if (n > (uint16)(payload_bytes - 2)) {
            n = (uint16)(payload_bytes - 2);
        }
        memcpy(payload + 2, values, n);
    }
    (void)proj;
    (void)count;
}

static int64 edge_sort_key_of(const graph_inline_proj_t *proj, uint32 count, uint8 sort_ordinal, uint16 bitmap,
    const uint8 *values, uint16 value_len, uint16 *state)
{
    uint8 ordinal;
    uint8 raw[GRAPH_INLINE_VALUE_MAX];
    int64 decoded = 0;

    *state = GRAPH_INLINE_STATE_VALID;
    if ((sort_ordinal & 0x80u) == 0 || count == 0) {
        return 0;
    }
    ordinal = (uint8)(sort_ordinal & 0x7u);
    if (ordinal >= count) {
        return 0;
    }
    if (graph_inline_unpack_value(proj, (uint8)count, ordinal, bitmap, values, value_len, raw, sizeof(raw), state) !=
        OG_SUCCESS) {
        return 0;
    }
    if (*state != GRAPH_INLINE_STATE_VALID) {
        return 0;
    }
    /* Page order compares the encoded bytes, not the decoded timestamp. */
    if (proj[ordinal].encoded_width == 1) {
        int8 b1 = 0;
        memcpy(&b1, raw, 1);
        return b1;
    }
    if (proj[ordinal].encoded_width == 2) {
        int16 b2 = 0;
        memcpy(&b2, raw, 2);
        return b2;
    }
    if (proj[ordinal].encoded_width == 4) {
        int32 b4 = 0;
        memcpy(&b4, raw, 4);
        return b4;
    }
    memcpy(&decoded, raw, proj[ordinal].encoded_width > 8 ? 8 : proj[ordinal].encoded_width);
    return decoded;
}

static status_t edge_fill_put(const edge_inline_rt_t *rt, uint8 direction, const graph_ddl_def_t *def, edge_put_t *put)
{
    const graph_inline_proj_t *proj = direction == GRAPH_ADJ_DIR_IN ? rt->in : rt->out;
    uint32 count = direction == GRAPH_ADJ_DIR_IN ? rt->in_n : rt->out_n;
    uint16 bitmap = 0;
    uint8 values[24];
    uint16 written = 0;
    uint8 sort_ordinal = direction == GRAPH_ADJ_DIR_IN ? (uint8)rt->layout.in_sort_ordinal :
        (uint8)rt->layout.out_sort_ordinal;

    memset(put, 0, sizeof(*put));
    put->entry_size = direction == GRAPH_ADJ_DIR_IN ? rt->in_entry : rt->out_entry;
    put->payload_bytes = put->entry_size > GRAPH_ENTRY_SIZE_16 ? (uint8)(put->entry_size - GRAPH_ENTRY_SIZE_16) : 0;
    put->sort_desc = direction == GRAPH_ADJ_DIR_IN ? (uint8)rt->layout.in_sort_desc : (uint8)rt->layout.out_sort_desc;
    put->ordered = (sort_ordinal & 0x80u) != 0;
    if (count == 0 || put->payload_bytes == 0) {
        return OG_SUCCESS;
    }
    if (edge_encode_proj(proj, count, def, &bitmap, values, sizeof(values), &written) != OG_SUCCESS) {
        return OG_ERROR;
    }
    edge_dir_payload(proj, count, bitmap, values, written, put->payload_bytes, put->payload);
    put->payload_len = put->payload_bytes;
    put->sort_state = GRAPH_INLINE_STATE_VALID;
    if (put->ordered) {
        uint8 ordinal = (uint8)(sort_ordinal & 0x7u);
        put->sort_width = ordinal < count ? proj[ordinal].encoded_width : 4;
        put->sort_key = edge_sort_key_of(proj, count, sort_ordinal, bitmap, values, written, &put->sort_state);
    }
    return OG_SUCCESS;
}

static status_t edge_write_inline(knl_session_t *session, page_id_t physical, uint16 slot_id, const uint8 *values,
    uint16 value_len)
{
    uint8 *before = NULL;
    uint8 *after = NULL;
    uint8 *slot = NULL;
    graph_edge_page_header_t *header = NULL;
    status_t status;

    if (value_len == 0) {
        return OG_SUCCESS;
    }
    CM_SAVE_STACK(session->stack);
    before = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
    after = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
    if (before == NULL || after == NULL || edge_read_copy(session, physical, before, PAGE_TYPE_GRAPH_EDGE) !=
        OG_SUCCESS) {
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    memcpy(after, before, DEFAULT_PAGE_SIZE(session));
    header = graph_edge_header(after, DEFAULT_PAGE_SIZE(session));
    slot = graph_edge_slot_bytes(after, DEFAULT_PAGE_SIZE(session), slot_id);
    if (header == NULL || slot == NULL || header->slot_size < 40 + value_len) {
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    memcpy(slot + 40, values, value_len);
    status = edge_publish(session, physical, before, after);
    CM_RESTORE_STACK(session->stack);
    return status;
}

static status_t edge_format_edge_page(graph_disk_seg_t *seg, uint32 logical, page_id_t physical, uint32 edge_type,
    uint16 schema, uint16 slot_size)
{
    knl_session_t *session = seg->session;
    uint8 *image = NULL;
    graph_page_identity_t identity;
    graph_edge_page_header_t *header = NULL;
    uint32 body;
    status_t status;

    CM_SAVE_STACK(session->stack);
    image = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
    if (image == NULL) {
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    edge_fill_identity(&identity, seg, logical);
    status = graph_edge_format(image, DEFAULT_PAGE_SIZE(session), edge_type, schema, slot_size, &identity);
    header = graph_edge_header(image, DEFAULT_PAGE_SIZE(session));
    if (status != OG_SUCCESS || header == NULL) {
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    body = (uint32)header->bitmap_offset + header->bitmap_bytes - PAGE_HEAD_SIZE;
    status = edge_format_image(seg, physical, PAGE_TYPE_GRAPH_EDGE, image, body);
    CM_RESTORE_STACK(session->stack);
    return status;
}

static status_t edge_format_shared(graph_disk_seg_t *seg, uint32 logical, page_id_t physical, uint8 direction)
{
    knl_session_t *session = seg->session;
    uint8 *image = NULL;
    graph_page_identity_t identity;
    status_t status;

    CM_SAVE_STACK(session->stack);
    image = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
    if (image == NULL) {
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    buf_enter_page(session, physical, LATCH_MODE_S, ENTER_PAGE_NORMAL);
    if (CURR_PAGE(session) != NULL && ((page_head_t *)CURR_PAGE(session))->type == PAGE_TYPE_GRAPH_ADJ_DIR) {
        graph_page_identity_t *ident = (graph_page_identity_t *)((uint8 *)CURR_PAGE(session) + PAGE_HEAD_SIZE);
        graph_adj_dir_page_header_t *header = (graph_adj_dir_page_header_t *)((uint8 *)ident + sizeof(*ident));
        int ours = ident->graph_id == seg->graph_id && ident->segment_id == seg->segment_id &&
            ident->logical_page_no == logical && (header->flags & GRAPH_ADJ_F_SHARED) != 0;
        if (ours) {
            buf_leave_page(session, OG_FALSE);
            CM_RESTORE_STACK(session->stack);
            return OG_SUCCESS;
        }
    }
    buf_leave_page(session, OG_FALSE);
    edge_fill_identity(&identity, seg, logical);
    identity.segment_kind = GRAPH_SEG_ADJ_DIRECTORY;
    status = graph_shared_format(image, DEFAULT_PAGE_SIZE(session), direction, &identity);
    if (status == OG_SUCCESS) {
        status = edge_format_image(seg, physical, PAGE_TYPE_GRAPH_ADJ_DIR, image,
            (uint32)(sizeof(graph_page_identity_t) + sizeof(graph_adj_dir_page_header_t)));
    }
    CM_RESTORE_STACK(session->stack);
    return status;
}

static status_t edge_alloc_on_page(knl_session_t *session, page_id_t physical, graph_vid_t src, graph_vid_t dst,
    uint16 *slot_id)
{
    uint32 page_size = DEFAULT_PAGE_SIZE(session);
    uint8 itl_id = 0;
    undo_data_t undo;
    undo_graph_alloc_t undo_head;
    rd_graph_alloc_slot_t redo;
    graph_edge_page_header_t *header = NULL;
    uint8 *slot = NULL;
    uint8 *before = NULL;
    char *redo_buf = NULL;
    uint32 redo_bytes;
    errno_t ret;

    if (session->rm->txn == NULL && tx_begin(session) != OG_SUCCESS) {
        return OG_ERROR;
    }
    if (undo_multi_prepare(session, 3, (uint32)sizeof(undo_head) + 64 + (uint32)sizeof(pcr_itl_t), OG_TRUE,
            OG_FALSE) != OG_SUCCESS) {
        return OG_ERROR;
    }
    log_atomic_op_begin(session);
    buf_enter_page(session, physical, LATCH_MODE_X, ENTER_PAGE_NORMAL);
    header = graph_edge_header((uint8 *)CURR_PAGE(session), page_size);
    if (header == NULL) {
        buf_leave_page(session, OG_FALSE);
        log_atomic_op_end(session);
        return OG_ERROR;
    }
    {
        uint8 i;
        int found = 0;
        for (i = 0; i < header->itl_count; i++) {
            pcr_itl_t *old = (pcr_itl_t *)((uint8 *)CURR_PAGE(session) + header->itl_offset +
                (uint32)i * sizeof(pcr_itl_t));
            if (old->is_active && old->xid.value == session->rm->xid.value) {
                itl_id = i;
                found = 1;
                break;
            }
        }
        if (!found) {
            uint8 reuse = 0xFF;
            for (i = 0; i < header->itl_count; i++) {
                pcr_itl_t *old = (pcr_itl_t *)((uint8 *)CURR_PAGE(session) + header->itl_offset +
                    (uint32)i * sizeof(pcr_itl_t));
                txn_info_t info;
                if (old->is_active) {
                    tx_get_pcr_itl_info(session, OG_FALSE, old, &info);
                    if (info.status != (uint8)XACT_END) {
                        continue;
                    }
                    old->scn = info.scn;
                    old->is_owscn = (uint16)info.is_owscn;
                    old->is_active = 0;
                }
                if (reuse == 0xFF) {
                    reuse = i;
                }
            }
            if (header->itl_count < header->itl_capacity) {
                itl_id = header->itl_count;
                found = 1;
            } else if (reuse != 0xFF) {
                uint16 held_id;
                itl_id = reuse;
                found = 1;
                for (held_id = 0; held_id < header->slots_per_page; held_id++) {
                    graph_edge_slot_0_t *held = (graph_edge_slot_0_t *)graph_edge_slot_bytes(
                        (uint8 *)CURR_PAGE(session), page_size, held_id);
                    rd_graph_update_bytes_t redo;
                    char log_buf[sizeof(rd_graph_update_bytes_t) + 1];
                    uint16 offset;
                    if (held == NULL || (held->meta.flags & GRAPH_EDGE_M_ALLOCATED) == 0 ||
                        held->meta.itl_id != itl_id) {
                        continue;
                    }
                    held->meta.itl_id = GRAPH_ITL_DETACHED;
                    offset = (uint16)((uint8 *)&held->meta.itl_id - (uint8 *)CURR_PAGE(session));
                    memset(&redo, 0, sizeof(redo));
                    redo.page_id = physical;
                    redo.offset = offset;
                    redo.size = 1;
                    memcpy(log_buf, &redo, sizeof(redo));
                    log_buf[sizeof(redo)] = (char)GRAPH_ITL_DETACHED;
                    log_put(session, RD_GRAPH_UPDATE_BYTES, log_buf, (uint32)sizeof(redo) + 1, LOG_ENTRY_FLAG_NONE);
                }
            }
        }
        if (!found) {
            buf_leave_page(session, OG_FALSE);
            log_atomic_op_end(session);
            return OG_EAGAIN;
        }
    }
    if (graph_edge_alloc((uint8 *)CURR_PAGE(session), page_size, slot_id, itl_id, src, dst) != OG_SUCCESS) {
        buf_leave_page(session, OG_FALSE);
        log_atomic_op_end(session);
        return OG_ERROR;
    }
    header = graph_edge_header((uint8 *)CURR_PAGE(session), page_size);
    slot = graph_edge_slot_bytes((uint8 *)CURR_PAGE(session), page_size, *slot_id);
    {
        pcr_itl_t *itl = (pcr_itl_t *)((uint8 *)CURR_PAGE(session) + header->itl_offset +
            (uint32)itl_id * sizeof(pcr_itl_t));
        pcr_itl_t before_itl = *itl;
        undo_rowid_t undo_rid = UNDO_GET_PAGE_INFO(session, OG_TRUE)->undo_rid;
        undo_data_t itl_undo;
        undo_graph_update_t itl_head;
        uint8 itl_buf[sizeof(undo_graph_update_t) + sizeof(pcr_itl_t)];
        uint16 itl_off = (uint16)(header->itl_offset + (uint32)itl_id * sizeof(pcr_itl_t));

        itl_head.offset = itl_off;
        itl_head.size = (uint16)sizeof(before_itl);
        memcpy(itl_buf, &itl_head, sizeof(itl_head));
        memcpy(itl_buf + sizeof(itl_head), &before_itl, sizeof(before_itl));
        memset(&itl_undo, 0, sizeof(itl_undo));
        itl_undo.type = UNDO_GRAPH_UPDATE_BYTES;
        itl_undo.size = (uint32)sizeof(itl_head) + sizeof(before_itl);
        itl_undo.data = (char *)itl_buf;
        itl_undo.ssn = session->rm->ssn;
        SET_ROWID_PAGE(&itl_undo.rowid, physical);
        undo_write(session, &itl_undo, OG_TRUE, OG_FALSE);
        *itl = g_init_pcr_itl;
        tx_init_pcr_itl(session, itl, &undo_rid, session->rm->xid, session->rm->ssn);
        if (header->itl_count <= itl_id) {
            header->itl_count = (uint8)(itl_id + 1);
        }
    }
    before = (uint8 *)cm_push(session->stack, header->slot_size + (uint32)sizeof(undo_head));
    if (before == NULL || slot == NULL) {
        buf_leave_page(session, OG_TRUE);
        log_atomic_op_end(session);
        return OG_ERROR;
    }
    ret = memset_sp(before, header->slot_size + (uint32)sizeof(undo_head), 0,
        header->slot_size + (uint32)sizeof(undo_head));
    knl_securec_check(ret);
    undo_head.slot_id = *slot_id;
    undo_head.slot_size = header->slot_size;
    undo_head.before_size = header->slot_size;
    ret = memcpy_sp(before, sizeof(undo_head), &undo_head, sizeof(undo_head));
    knl_securec_check(ret);
    ret = memset_sp(&undo, sizeof(undo), 0, sizeof(undo));
    knl_securec_check(ret);
    undo.type = UNDO_GRAPH_ALLOC_SLOT;
    undo.size = (uint32)sizeof(undo_head) + header->slot_size;
    undo.data = (char *)before;
    undo.ssn = session->rm->ssn;
    SET_ROWID_PAGE(&undo.rowid, physical);
    undo.rowid.slot = *slot_id;
    undo_write(session, &undo, OG_TRUE, OG_FALSE);
    ret = memset_sp(&redo, sizeof(redo), 0, sizeof(redo));
    knl_securec_check(ret);
    redo.page_id = physical;
    redo.slot_id = *slot_id;
    redo.free_hint = header->free_hint;
    redo.used_slots = header->used_slots;
    redo.slot_size = header->slot_size;
    redo.itl_id = itl_id;
    redo.itl_count = header->itl_count;
    redo.itl_bytes = (uint16)sizeof(pcr_itl_t);
    redo_bytes = (uint32)sizeof(redo) + sizeof(pcr_itl_t) + header->slot_size;
    redo_buf = (char *)cm_push(session->stack, redo_bytes);
    if (redo_buf == NULL) {
        cm_pop(session->stack);
        buf_leave_page(session, OG_TRUE);
        log_atomic_op_end(session);
        return OG_ERROR;
    }
    ret = memcpy_sp(redo_buf, redo_bytes, &redo, sizeof(redo));
    knl_securec_check(ret);
    ret = memcpy_sp(redo_buf + sizeof(redo), sizeof(pcr_itl_t),
        (uint8 *)CURR_PAGE(session) + header->itl_offset + (uint32)itl_id * sizeof(pcr_itl_t), sizeof(pcr_itl_t));
    knl_securec_check(ret);
    ret = memcpy_sp(redo_buf + sizeof(redo) + sizeof(pcr_itl_t), header->slot_size, slot, header->slot_size);
    knl_securec_check(ret);
    log_put(session, RD_GRAPH_ALLOC_SLOT, redo_buf, redo_bytes, LOG_ENTRY_FLAG_NONE);
    cm_pop(session->stack);
    cm_pop(session->stack);
    buf_leave_page(session, OG_TRUE);
    log_atomic_op_end(session);
    return log_flush(session, NULL, NULL, NULL, NULL);
}

static int edge_itl_committed(knl_session_t *session, uint8 *page, graph_edge_page_header_t *header,
    graph_edge_slot_0_t *body, uint64 *delete_scn)
{
    pcr_itl_t *itl = NULL;
    txn_info_t info;

    *delete_scn = 0;
    if (body->meta.itl_id == GRAPH_ITL_DETACHED) {
        return 1;
    }
    if (body->meta.itl_id >= header->itl_count) {
        return 0;
    }
    itl = (pcr_itl_t *)(page + header->itl_offset + (uint32)body->meta.itl_id * sizeof(pcr_itl_t));
    if (itl->is_active) {
        tx_get_pcr_itl_info(session, OG_FALSE, itl, &info);
        if (info.status != (uint8)XACT_END) {
            return 0;
        }
        *delete_scn = info.scn;
        return 1;
    }
    *delete_scn = itl->scn;
    return 1;
}

static status_t edge_reclaim_page(knl_session_t *session, page_id_t physical)
{
    uint32 page_size = DEFAULT_PAGE_SIZE(session);
    graph_edge_page_header_t *header = NULL;
    uint16 i;
    uint64 min_snapshot = DB_CURR_SCN(session);
    int changed = 0;

    log_atomic_op_begin(session);
    buf_enter_page(session, physical, LATCH_MODE_X, ENTER_PAGE_NORMAL);
    header = graph_edge_header((uint8 *)CURR_PAGE(session), page_size);
    if (header == NULL) {
        buf_leave_page(session, OG_FALSE);
        log_atomic_op_end(session);
        return OG_SUCCESS;
    }
    for (i = 0; i < header->slots_per_page; i++) {
        graph_edge_slot_0_t *body = (graph_edge_slot_0_t *)graph_edge_slot_bytes((uint8 *)CURR_PAGE(session), page_size,
            i);
        uint64 delete_scn = 0;
        int decision;
        if (body == NULL || (body->meta.flags & GRAPH_EDGE_FLAG_DELETED) == 0 ||
            (body->meta.flags & GRAPH_EDGE_FLAG_RETIRED) != 0) {
            continue;
        }
        if (!edge_itl_committed(session, (uint8 *)CURR_PAGE(session), header, body, &delete_scn)) {
            continue;
        }
        decision = graph_slot_reclaimable(1, min_snapshot, delete_scn, 0, body->meta.generation);
        if (decision == GRAPH_RECLAIM_NO) {
            continue;
        }
        if (graph_edge_reclaim_slot((uint8 *)CURR_PAGE(session), page_size, i, decision == GRAPH_RECLAIM_RETIRE) !=
            OG_SUCCESS) {
            continue;
        }
        changed = 1;
    }
    if (changed) {
        rd_graph_update_bytes_t redo;
        char buf[sizeof(rd_graph_update_bytes_t) + 64];
        uint16 n = header->bitmap_bytes > 64 ? 64 : header->bitmap_bytes;
        memset(&redo, 0, sizeof(redo));
        redo.page_id = physical;
        redo.offset = header->bitmap_offset;
        redo.size = n;
        memcpy(buf, &redo, sizeof(redo));
        memcpy(buf + sizeof(redo), (uint8 *)CURR_PAGE(session) + header->bitmap_offset, n);
        log_put(session, RD_GRAPH_UPDATE_BYTES, buf, (uint32)sizeof(redo) + n, LOG_ENTRY_FLAG_NONE);
        redo.offset = (uint16)((uint8 *)&header->used_slots - (uint8 *)CURR_PAGE(session));
        redo.size = (uint16)(sizeof(header->used_slots) + sizeof(header->free_hint));
        memcpy(buf, &redo, sizeof(redo));
        memcpy(buf + sizeof(redo), &header->used_slots, redo.size);
        log_put(session, RD_GRAPH_UPDATE_BYTES, buf, (uint32)sizeof(redo) + redo.size, LOG_ENTRY_FLAG_NONE);
    }
    buf_leave_page(session, changed ? OG_TRUE : OG_FALSE);
    log_atomic_op_end(session);
    return changed ? log_flush(session, NULL, NULL, NULL, NULL) : OG_SUCCESS;
}

static status_t edge_reclaim_segment(graph_disk_seg_t *seg, uint16 schema, uint16 slot_size)
{
    uint32 hwm = 0;
    uint32 logical;

    if (edge_read_hwm(seg, &hwm) != OG_SUCCESS || hwm <= 1) {
        return OG_SUCCESS;
    }
    for (logical = 1; logical < hwm; logical++) {
        page_id_t physical;
        uint8 level = 0;
        uint8 *image = NULL;
        graph_edge_page_header_t *header = NULL;
        uint16 slots = 0;
        uint16 used = 0;
        uint16 flags = 0;
        int bucket;

        /* Resolve only. edge_map binds a missing logical page and would grow the segment. */
        if (graph_resolve_page(seg, logical, &physical, &level) != OG_SUCCESS) {
            cm_reset_error();
            continue;
        }
        image = (uint8 *)cm_push(seg->session->stack, DEFAULT_PAGE_SIZE(seg->session));
        if (image == NULL || edge_read_copy(seg->session, physical, image, PAGE_TYPE_GRAPH_EDGE) != OG_SUCCESS) {
            if (image != NULL) {
                cm_pop(seg->session->stack);
            }
            cm_reset_error();
            continue;
        }
        header = graph_edge_header(image, DEFAULT_PAGE_SIZE(seg->session));
        if (header == NULL || header->schema_layout_id != schema || header->slot_size != slot_size) {
            cm_pop(seg->session->stack);
            continue;
        }
        cm_pop(seg->session->stack);
        if (edge_reclaim_page(seg->session, physical) != OG_SUCCESS) {
            cm_reset_error();
            continue;
        }
        image = (uint8 *)cm_push(seg->session->stack, DEFAULT_PAGE_SIZE(seg->session));
        if (image == NULL || edge_read_copy(seg->session, physical, image, PAGE_TYPE_GRAPH_EDGE) != OG_SUCCESS) {
            if (image != NULL) {
                cm_pop(seg->session->stack);
            }
            cm_reset_error();
            continue;
        }
        header = graph_edge_header(image, DEFAULT_PAGE_SIZE(seg->session));
        if (header != NULL && header->schema_layout_id == schema && header->slot_size == slot_size) {
            slots = header->slots_per_page;
            used = header->used_slots;
            flags = header->flags;
        }
        cm_pop(seg->session->stack);
        bucket = graph_edge_free_bucket(slots, used);
        if (bucket >= 0 && (flags & GRAPH_EDGE_F_IN_FREE) == 0) {
            (void)edge_push_bucket(seg, schema, slot_size, bucket, logical, physical, GRAPH_EDGE_F_IN_FREE);
        }
    }
    return OG_SUCCESS;
}

static status_t edge_take_canonical(graph_disk_seg_t *seg, uint32 edge_type, uint16 schema, uint16 slot_size,
    graph_vid_t src, graph_vid_t dst, uint32 *logical, page_id_t *physical, uint16 *slot_id)
{
    int bucket;
    uint16 slots = 0;
    uint16 used = 0;
    status_t status = OG_ERROR;

    if (slot_size == 0) {
        slot_size = 40;
    }
    for (bucket = 3; bucket >= 0; bucket--) {
        status = edge_pop_bucket(seg, schema, slot_size, bucket, logical, physical);
        if (status == OG_SUCCESS && *logical == 0) {
            status = OG_ERROR;
        }
        if (status == OG_SUCCESS) {
            break;
        }
        cm_reset_error();
    }
    if (status != OG_SUCCESS) {
        (void)edge_reclaim_segment(seg, schema, slot_size);
        for (bucket = 3; bucket >= 0; bucket--) {
            status = edge_pop_bucket(seg, schema, slot_size, bucket, logical, physical);
            if (status == OG_SUCCESS && *logical == 0) {
                status = OG_ERROR;
            }
            if (status == OG_SUCCESS) {
                break;
            }
            cm_reset_error();
        }
    }
    if (status != OG_SUCCESS) {
        OG_RETURN_IFERR(edge_bump_logical(seg, logical));
        if (*logical == 0) {
            OG_THROW_ERROR(ERR_INVALID_PARAMETER, "graph logical page");
            return OG_ERROR;
        }
        OG_RETURN_IFERR(edge_map(seg, *logical, physical));
        OG_RETURN_IFERR(edge_format_edge_page(seg, *logical, *physical, edge_type, schema, slot_size));
    }
    status = edge_alloc_on_page(seg->session, *physical, src, dst, slot_id);
    if (status == OG_EAGAIN) {
        cm_reset_error();
        OG_RETURN_IFERR(edge_bump_logical(seg, logical));
        if (*logical == 0) {
            OG_THROW_ERROR(ERR_INVALID_PARAMETER, "graph logical page");
            return OG_ERROR;
        }
        OG_RETURN_IFERR(edge_map(seg, *logical, physical));
        OG_RETURN_IFERR(edge_format_edge_page(seg, *logical, *physical, edge_type, schema, slot_size));
        status = edge_alloc_on_page(seg->session, *physical, src, dst, slot_id);
    }
    OG_RETURN_IFERR(status);
    {
        graph_edge_page_header_t *header = NULL;
        uint8 *image = (uint8 *)cm_push(seg->session->stack, DEFAULT_PAGE_SIZE(seg->session));
        if (image != NULL && edge_read_copy(seg->session, *physical, image, PAGE_TYPE_GRAPH_EDGE) == OG_SUCCESS) {
            header = graph_edge_header(image, DEFAULT_PAGE_SIZE(seg->session));
            if (header != NULL) {
                slots = header->slots_per_page;
                used = header->used_slots;
            }
        }
        cm_pop(seg->session->stack);
    }
    bucket = graph_edge_free_bucket(slots, used);
    if (bucket >= 0) {
        (void)edge_push_bucket(seg, schema, slot_size, bucket, *logical, *physical, GRAPH_EDGE_F_IN_FREE);
    }
    return OG_SUCCESS;
}

static uint16 edge_itl_limit(uint32 page_size)
{
    return (uint16)(page_size - GRAPH_PAGE_TAIL_SIZE - (uint32)GRAPH_SHARED_ITL_CAPACITY * sizeof(pcr_itl_t));
}

static uint8 edge_pick_shared_itl(knl_session_t *session, uint8 *page, graph_adj_dir_page_header_t *header)
{
    uint8 i;
    uint8 reuse = 0xFF;
    uint16 limit = edge_itl_limit(DEFAULT_PAGE_SIZE(session));

    if (session->rm != NULL) {
        for (i = 0; i < header->itl_count; i++) {
            pcr_itl_t *held = (pcr_itl_t *)(page + limit + (uint32)i * sizeof(pcr_itl_t));
            if (held->is_active && held->xid.value == session->rm->xid.value) {
                return i;
            }
        }
    }
    for (i = 0; i < header->itl_count; i++) {
        pcr_itl_t *held = (pcr_itl_t *)(page + limit + (uint32)i * sizeof(pcr_itl_t));
        txn_info_t info;
        if (held->is_active) {
            tx_get_pcr_itl_info(session, OG_FALSE, held, &info);
            if (info.status != (uint8)XACT_END) {
                continue;
            }
            held->scn = info.scn;
            held->is_owscn = (uint16)info.is_owscn;
            held->is_active = 0;
        }
        if (reuse == 0xFF) {
            reuse = i;
        }
    }
    if (header->itl_count < header->itl_capacity) {
        return header->itl_count;
    }
    if (reuse == 0xFF) {
        return 0xFF;
    }
    for (i = 0; i < header->object_count; i++) {
        graph_adj_object_slot_t *held = (graph_adj_object_slot_t *)(page + limit -
            (uint32)(i + 1u) * sizeof(graph_adj_object_slot_t));
        if (held->itl_id == reuse) {
            held->itl_id = GRAPH_ITL_DETACHED;
        }
    }
    return reuse;
}

static int edge_itl_visible(knl_session_t *session, pcr_itl_t *itl)
{
    txn_info_t info;

    if (itl == NULL) {
        return 0;
    }
    if (session->rm != NULL && session->rm->txn != NULL && itl->xid.value == session->rm->xid.value) {
        return 1;
    }
    tx_get_pcr_itl_info(session, OG_FALSE, itl, &info);
    if (info.status == (uint8)XACT_END) {
        return info.scn <= session->query_scn;
    }
    return 0;
}

static status_t edge_mutate_shared(knl_session_t *session, page_id_t physical, graph_vid_t owner, uint32 edge_type,
    uint16 schema, graph_vid_t neighbor, graph_eid_t eid, const edge_put_t *put, uint16 *object_slot,
    uint16 *generation)
{
    uint32 page_size = DEFAULT_PAGE_SIZE(session);
    uint8 *before = NULL;
    uint8 *after = NULL;
    graph_adj_dir_page_header_t *header = NULL;
    graph_adj_object_slot_t *slot = NULL;
    pcr_itl_t itl;
    undo_page_info_t *undo_page = NULL;
    uint8 itl_id;
    uint16 offset = 0;
    uint16 length = 0;
    status_t status;

    CM_SAVE_STACK(session->stack);
    before = (uint8 *)cm_push(session->stack, page_size);
    after = (uint8 *)cm_push(session->stack, page_size);
    if (before == NULL || after == NULL || edge_read_copy(session, physical, before, PAGE_TYPE_GRAPH_ADJ_DIR) !=
        OG_SUCCESS) {
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    memcpy(after, before, page_size);
    if (put != NULL && put->entry_size > GRAPH_ENTRY_SIZE_16) {
        status = graph_packed_put_ex(after, page_size, owner, edge_type, schema, neighbor, eid, put->entry_size,
            put->payload, put->payload_len, put->ordered ? 0x80 : 0, put->sort_desc, object_slot);
    } else {
        status = graph_packed_put(after, page_size, owner, edge_type, schema, neighbor, eid, object_slot);
    }
    if (status != OG_SUCCESS) {
        CM_RESTORE_STACK(session->stack);
        if (status == OG_EAGAIN) {
            return OG_EAGAIN;
        }
        OG_THROW_ERROR(ERR_CAPABILITY_NOT_SUPPORT, "shared adjacency above 32 entries or 2048 bytes");
        return OG_ERROR;
    }
    header = (graph_adj_dir_page_header_t *)(after + PAGE_HEAD_SIZE + sizeof(graph_page_identity_t));
    itl_id = edge_pick_shared_itl(session, after, header);
    if (itl_id == 0xFF) {
        CM_RESTORE_STACK(session->stack);
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "adjacency itl");
        return OG_ERROR;
    }
    if (session->rm->txn == NULL && tx_begin(session) != OG_SUCCESS) {
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    if (undo_prepare(session, 64, OG_TRUE, OG_FALSE) != OG_SUCCESS) {
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    undo_page = UNDO_GET_PAGE_INFO(session, OG_TRUE);
    itl = g_init_pcr_itl;
    tx_init_pcr_itl(session, &itl, &undo_page->undo_rid, session->rm->xid, session->rm->ssn);
    slot = (graph_adj_object_slot_t *)(after + edge_itl_limit(page_size) -
        (uint32)(*object_slot + 1u) * sizeof(graph_adj_object_slot_t));
    slot->itl_id = itl_id;
    if (header->itl_count <= itl_id) {
        header->itl_count = (uint8)(itl_id + 1u);
    }
    memcpy(after + edge_itl_limit(page_size) + (uint32)itl_id * sizeof(pcr_itl_t), &itl, sizeof(itl));
    status = edge_publish(session, physical, before, after);
    if (status == OG_SUCCESS && graph_packed_object(after, page_size, *object_slot, &offset, &length, generation) !=
        OG_SUCCESS) {
        status = OG_ERROR;
    }
    CM_RESTORE_STACK(session->stack);
    return status;
}

static status_t edge_export_owner(knl_session_t *session, page_id_t physical, graph_vid_t owner, uint8 *image,
    uint16 *image_len)
{
    uint8 *page = NULL;
    status_t status;

    CM_SAVE_STACK(session->stack);
    page = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
    if (page == NULL || edge_read_copy(session, physical, page, PAGE_TYPE_GRAPH_ADJ_DIR) != OG_SUCCESS) {
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    status = graph_packed_export(page, DEFAULT_PAGE_SIZE(session), owner, image, image_len);
    CM_RESTORE_STACK(session->stack);
    return status;
}

static status_t edge_adopt_shared(knl_session_t *session, page_id_t physical, const uint8 *image, uint16 image_len,
    uint16 *object_slot, uint16 *generation)
{
    uint32 page_size = DEFAULT_PAGE_SIZE(session);
    uint8 *before = NULL;
    uint8 *after = NULL;
    graph_adj_dir_page_header_t *header = NULL;
    graph_adj_object_slot_t *slot = NULL;
    pcr_itl_t itl;
    undo_page_info_t *undo_page = NULL;
    uint8 itl_id;
    uint8 i;
    uint16 offset = 0;
    uint16 length = 0;
    status_t status;

    CM_SAVE_STACK(session->stack);
    before = (uint8 *)cm_push(session->stack, page_size);
    after = (uint8 *)cm_push(session->stack, page_size);
    if (before == NULL || after == NULL || edge_read_copy(session, physical, before, PAGE_TYPE_GRAPH_ADJ_DIR) !=
        OG_SUCCESS) {
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    memcpy(after, before, page_size);
    status = graph_packed_adopt(after, page_size, image, image_len, object_slot);
    if (status != OG_SUCCESS) {
        CM_RESTORE_STACK(session->stack);
        return status;
    }
    header = (graph_adj_dir_page_header_t *)(after + PAGE_HEAD_SIZE + sizeof(graph_page_identity_t));
    itl_id = edge_pick_shared_itl(session, after, header);
    if (itl_id == 0xFF) {
        CM_RESTORE_STACK(session->stack);
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "adjacency itl");
        return OG_ERROR;
    }
    (void)i;
    if (session->rm->txn == NULL && tx_begin(session) != OG_SUCCESS) {
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    if (undo_prepare(session, 64, OG_TRUE, OG_FALSE) != OG_SUCCESS) {
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    undo_page = UNDO_GET_PAGE_INFO(session, OG_TRUE);
    itl = g_init_pcr_itl;
    tx_init_pcr_itl(session, &itl, &undo_page->undo_rid, session->rm->xid, session->rm->ssn);
    slot = (graph_adj_object_slot_t *)(after + edge_itl_limit(page_size) -
        (uint32)(*object_slot + 1u) * sizeof(graph_adj_object_slot_t));
    slot->itl_id = itl_id;
    if (header->itl_count <= itl_id) {
        header->itl_count = (uint8)(itl_id + 1u);
    }
    memcpy(after + edge_itl_limit(page_size) + (uint32)itl_id * sizeof(pcr_itl_t), &itl, sizeof(itl));
    status = edge_publish(session, physical, before, after);
    if (status == OG_SUCCESS && graph_packed_object(after, page_size, *object_slot, &offset, &length, generation) !=
        OG_SUCCESS) {
        status = OG_ERROR;
    }
    CM_RESTORE_STACK(session->stack);
    return status;
}

static status_t edge_drop_owner(knl_session_t *session, page_id_t physical, graph_vid_t owner)
{
    uint32 page_size = DEFAULT_PAGE_SIZE(session);
    uint8 *before = NULL;
    uint8 *after = NULL;
    status_t status;

    CM_SAVE_STACK(session->stack);
    before = (uint8 *)cm_push(session->stack, page_size);
    after = (uint8 *)cm_push(session->stack, page_size);
    if (before == NULL || after == NULL || edge_read_copy(session, physical, before, PAGE_TYPE_GRAPH_ADJ_DIR) !=
        OG_SUCCESS) {
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    memcpy(after, before, page_size);
    if (graph_packed_drop_owner(after, page_size, owner) != OG_SUCCESS) {
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    status = edge_publish(session, physical, before, after);
    CM_RESTORE_STACK(session->stack);
    return status;
}

static int edge_slot_visible(knl_session_t *session, pcr_itl_t *itl, uint64 query_scn)
{
    txn_info_t info;

    if (itl == NULL) {
        return 0;
    }
    if (session->rm != NULL && session->rm->txn != NULL && itl->xid.value == session->rm->xid.value) {
        return 1;
    }
    tx_get_pcr_itl_info(session, OG_FALSE, itl, &info);
    if (info.status == (uint8)XACT_BEGIN || info.status == (uint8)XACT_PHASE1) {
        return 0;
    }
    if (info.status != (uint8)XACT_END) {
        return 0;
    }
    return info.scn <= query_scn;
}

static int edge_cr_overlay(knl_session_t *session, uint8 *image, uint32 page_size, pcr_itl_t *itl)
{
    page_id_t undo_page;
    undo_row_t *row = NULL;
    undo_graph_update_t head;
    uint8 *before = NULL;

    if (itl == NULL || itl->undo_page.page == 0) {
        return 0;
    }
    undo_page = PAGID_U2N(itl->undo_page);
    buf_enter_page(session, undo_page, LATCH_MODE_S, ENTER_PAGE_NORMAL);
    if (CURR_PAGE(session) == NULL) {
        buf_leave_page(session, OG_FALSE);
        return 0;
    }
    row = UNDO_ROW(session, CURR_PAGE(session), itl->undo_slot);
    if (row == NULL || row->xid.value != itl->xid.value || row->type != UNDO_GRAPH_UPDATE_BYTES ||
        row->data_size < sizeof(head)) {
        buf_leave_page(session, OG_FALSE);
        return 0;
    }
    memcpy(&head, row->data, sizeof(head));
    if (head.size == 0 || (uint32)head.offset + head.size > page_size ||
        row->data_size < sizeof(head) + head.size) {
        buf_leave_page(session, OG_FALSE);
        return 0;
    }
    before = (uint8 *)row->data + sizeof(head);
    memcpy(image + head.offset, before, head.size);
    buf_leave_page(session, OG_FALSE);
    return 1;
}

static int edge_cr_apply_row(uint8 *image, uint32 page_size, page_id_t physical, undo_row_t *row)
{
    undo_graph_update_t head;
    page_id_t row_page;

    if (row == NULL || row->type != UNDO_GRAPH_UPDATE_BYTES || row->data_size < sizeof(head)) {
        return 0;
    }
    row_page = GET_ROWID_PAGE(row->rowid);
    if (row_page.page != physical.page || row_page.file != physical.file) {
        return 0;
    }
    memcpy(&head, row->data, sizeof(head));
    if (head.size == 0 || (uint32)head.offset + head.size > page_size ||
        row->data_size < sizeof(head) + head.size) {
        return 0;
    }
    memcpy(image + head.offset, (uint8 *)row->data + sizeof(head), head.size);
    return 1;
}

static int edge_cr_page(knl_session_t *session, uint8 *image, uint32 page_size, page_id_t physical, pcr_itl_t *itl)
{
    page_id_t undo_page;
    uint16 first_slot;
    uint16 last_slot;
    uint16 slot;
    uint64 xid;
    int applied = 0;

    if (itl == NULL || itl->undo_page.page == 0) {
        return 0;
    }
    /* itl points into image. Restoring the ITL span changes itl->xid, so keep the xid being undone. */
    xid = itl->xid.value;
    undo_page = PAGID_U2N(itl->undo_page);
    first_slot = itl->undo_slot;
    last_slot = first_slot;
    buf_enter_page(session, undo_page, LATCH_MODE_S, ENTER_PAGE_NORMAL);
    if (CURR_PAGE(session) == NULL) {
        buf_leave_page(session, OG_FALSE);
        return 0;
    }
    {
        undo_page_t *page = (undo_page_t *)CURR_PAGE(session);
        undo_row_t *row = UNDO_ROW(session, page, first_slot);
        if (row == NULL || row->xid.value != xid) {
            buf_leave_page(session, OG_FALSE);
            return 0;
        }
        while ((uint16)(last_slot + 1u) < page->rows) {
            undo_row_t *next = UNDO_ROW(session, page, (uint16)(last_slot + 1u));
            if (next == NULL || next->xid.value != xid) {
                break;
            }
            last_slot++;
        }
        slot = (uint16)(last_slot + 1u);
        while (slot > first_slot) {
            undo_row_t *item;
            slot--;
            item = UNDO_ROW(session, page, slot);
            if (item != NULL && item->xid.value == xid && edge_cr_apply_row(image, page_size, physical, item)) {
                applied++;
            }
        }
    }
    buf_leave_page(session, OG_FALSE);
    return applied > 0;
}

static status_t edge_load_vertex_scn(knl_session_t *session, graph_ddl_def_t *def, graph_vid_t vid, uint64 query_scn,
    page_id_t *physical, uint16 *slot_id, graph_vertex_slot_0_t *slot, uint16 *generation)
{
    graph_vid_fields_t fields;
    graph_disk_seg_t seg;
    graph_vertex_view_t view;
    uint32 logical = 0;
    uint8 level = 0;
    uint8 *image = NULL;
    graph_vertex_slot_0_t *got = NULL;
    graph_vertex_page_header_t *header = NULL;
    pcr_itl_t *itl = NULL;
    uint32 page_size = DEFAULT_PAGE_SIZE(session);

    memset(&view, 0, sizeof(view));
    OG_RETURN_IFERR(graph_decode_vid(vid, &fields));
    if (query_scn == 0) {
        knl_set_session_scn(session, OG_INVALID_ID64);
        query_scn = session->query_scn;
    } else {
        knl_set_session_scn(session, query_scn);
    }
    OG_RETURN_IFERR(graph_get_vertex(session, def->graph_name, vid, query_scn, NULL, &view));
    if (view.generation != 0 && view.generation != fields.generation) {
        OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "graph vertex", def->graph_name);
        return OG_ERROR;
    }
    if (view.slot_id == 0 && view.logical_page == 0 && view.generation == 0) {
        OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "graph vertex", def->graph_name);
        return OG_ERROR;
    }
    *generation = view.generation == 0 ? fields.generation : view.generation;
    *slot_id = view.slot_id;
    logical = view.logical_page;
    if (view.slots_per_page == 0) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "vertex page");
        return OG_ERROR;
    }
    OG_RETURN_IFERR(edge_open(session, def, fields.virtual_partition_id, GRAPH_SEG_VERTEX, &seg));
    OG_RETURN_IFERR(graph_resolve_page(&seg, logical, physical, &level));
    CM_SAVE_STACK(session->stack);
    image = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
    if (image == NULL || graph_read_cr_image(session, *physical, query_scn, image, PAGE_TYPE_GRAPH_VERTEX) !=
        OG_SUCCESS) {
        CM_RESTORE_STACK(session->stack);
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "vertex page");
        return OG_ERROR;
    }
    got = (graph_vertex_slot_0_t *)graph_slot_bytes(image, page_size, *slot_id);
    header = graph_slot_header(image, page_size);
    if (got == NULL || header == NULL || (got->meta.flags & GRAPH_VERTEX_FLAG_ALLOCATED) == 0 ||
        (got->meta.itl_id >= header->itl_capacity && got->meta.itl_id != GRAPH_ITL_DETACHED)) {
        CM_RESTORE_STACK(session->stack);
        OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "graph vertex", def->graph_name);
        return OG_ERROR;
    }
    if (got->meta.itl_id == GRAPH_ITL_DETACHED) {
        itl = NULL;
    } else {
        itl = (pcr_itl_t *)(image + header->itl_offset + (uint32)got->meta.itl_id * sizeof(pcr_itl_t));
    }
    if (got->meta.itl_id != GRAPH_ITL_DETACHED && !edge_slot_visible(session, itl, query_scn)) {
        if (!edge_cr_overlay(session, image, page_size, itl)) {
            CM_RESTORE_STACK(session->stack);
            OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "graph vertex", def->graph_name);
            return OG_ERROR;
        }
        got = (graph_vertex_slot_0_t *)graph_slot_bytes(image, page_size, *slot_id);
        if (got == NULL || (got->meta.flags & GRAPH_VERTEX_FLAG_ALLOCATED) == 0 ||
            got->meta.generation != fields.generation) {
            CM_RESTORE_STACK(session->stack);
            OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "graph vertex", def->graph_name);
            return OG_ERROR;
        }
    } else if (!view.visible && (got->meta.flags & GRAPH_VERTEX_FLAG_DELETED) == 0) {
        CM_RESTORE_STACK(session->stack);
        OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "graph vertex", def->graph_name);
        return OG_ERROR;
    }
    *slot = *got;
    *generation = got->meta.generation;
    CM_RESTORE_STACK(session->stack);
    return OG_SUCCESS;
}

static status_t edge_load_vertex(knl_session_t *session, graph_ddl_def_t *def, graph_vid_t vid, page_id_t *physical,
    uint16 *slot_id, graph_vertex_slot_0_t *slot, uint16 *generation)
{
    return edge_load_vertex_scn(session, def, vid, 0, physical, slot_id, slot, generation);
}

static uint8 edge_mode_of(const graph_vertex_slot_0_t *slot, uint8 direction)
{
    if (direction == GRAPH_ADJ_DIR_IN) {
        return (uint8)(slot->meta.adjacency_modes >> GRAPH_ADJ_MODE_IN_SHIFT);
    }
    return (uint8)(slot->meta.adjacency_modes & GRAPH_ADJ_MODE_OUT_MASK);
}

static status_t edge_arm_vertex_itl(knl_session_t *session, page_id_t physical, uint16 slot_id, uint8 itl_id,
    undo_rowid_t desc_rid)
{
    uint32 page_size = DEFAULT_PAGE_SIZE(session);
    graph_vertex_page_header_t *header = NULL;
    graph_vertex_slot_0_t *slot = NULL;
    pcr_itl_t *itl = NULL;
    pcr_itl_t before_itl;
    uint8 before_count = 0;
    undo_data_t undo;
    undo_graph_update_t head;
    rd_graph_update_bytes_t redo;
    uint8 *undo_buf = NULL;
    char *redo_buf = NULL;
    uint16 itl_off;
    errno_t ret;

    if (session->rm->txn == NULL && tx_begin(session) != OG_SUCCESS) {
        return OG_ERROR;
    }
    if (undo_multi_prepare(session, 2, 64 + sizeof(head) + sizeof(pcr_itl_t) + 8, OG_TRUE, OG_FALSE) != OG_SUCCESS) {
        return OG_ERROR;
    }
    log_atomic_op_begin(session);
    buf_enter_page(session, physical, LATCH_MODE_X, ENTER_PAGE_NORMAL);
    header = graph_slot_header((uint8 *)CURR_PAGE(session), page_size);
    slot = (graph_vertex_slot_0_t *)graph_slot_bytes((uint8 *)CURR_PAGE(session), page_size, slot_id);
    if (header == NULL || slot == NULL || itl_id >= header->itl_capacity) {
        buf_leave_page(session, OG_FALSE);
        log_atomic_op_end(session);
        return OG_ERROR;
    }
    itl_off = (uint16)(header->itl_offset + (uint32)itl_id * sizeof(pcr_itl_t));
    itl = (pcr_itl_t *)((uint8 *)CURR_PAGE(session) + itl_off);
    before_itl = *itl;
    before_count = header->itl_count;
    undo_buf = (uint8 *)cm_push(session->stack, sizeof(head) + sizeof(before_itl) + 1);
    redo_buf = (char *)cm_push(session->stack, sizeof(redo) + sizeof(before_itl) + 1);
    if (undo_buf == NULL || redo_buf == NULL) {
        buf_leave_page(session, OG_FALSE);
        log_atomic_op_end(session);
        return OG_ERROR;
    }
    head.offset = itl_off;
    head.size = (uint16)sizeof(before_itl);
    memcpy(undo_buf, &head, sizeof(head));
    memcpy(undo_buf + sizeof(head), &before_itl, sizeof(before_itl));
    memset(&undo, 0, sizeof(undo));
    undo.type = UNDO_GRAPH_UPDATE_BYTES;
    undo.size = (uint32)sizeof(head) + sizeof(before_itl);
    undo.data = (char *)undo_buf;
    undo.ssn = session->rm->ssn;
    SET_ROWID_PAGE(&undo.rowid, physical);
    undo_write(session, &undo, OG_TRUE, OG_FALSE);
    *itl = g_init_pcr_itl;
    tx_init_pcr_itl(session, itl, &desc_rid, session->rm->xid, session->rm->ssn);
    if (header->itl_count <= itl_id) {
        header->itl_count = (uint8)(itl_id + 1);
    }
    redo.page_id = physical;
    redo.offset = itl_off;
    redo.size = (uint16)sizeof(before_itl);
    memcpy(redo_buf, &redo, sizeof(redo));
    memcpy(redo_buf + sizeof(redo), itl, sizeof(before_itl));
    log_put(session, RD_GRAPH_UPDATE_BYTES, redo_buf, (uint32)sizeof(redo) + sizeof(before_itl), LOG_ENTRY_FLAG_NONE);
    if (header->itl_count != before_count) {
        undo_graph_update_t count_head;
        uint8 *count_undo = (uint8 *)cm_push(session->stack, sizeof(count_head) + 1);
        if (count_undo == NULL) {
            buf_leave_page(session, OG_TRUE);
            log_atomic_op_end(session);
            return OG_ERROR;
        }
        count_head.offset = (uint16)((uint8 *)&header->itl_count - (uint8 *)CURR_PAGE(session));
        count_head.size = 1;
        memcpy(count_undo, &count_head, sizeof(count_head));
        count_undo[sizeof(count_head)] = before_count;
        undo.type = UNDO_GRAPH_UPDATE_BYTES;
        undo.size = (uint32)sizeof(count_head) + 1;
        undo.data = (char *)count_undo;
        undo_write(session, &undo, OG_TRUE, OG_FALSE);
        redo.offset = count_head.offset;
        redo.size = 1;
        memcpy(redo_buf, &redo, sizeof(redo));
        redo_buf[sizeof(redo)] = (char)header->itl_count;
        log_put(session, RD_GRAPH_UPDATE_BYTES, redo_buf, (uint32)sizeof(redo) + 1, LOG_ENTRY_FLAG_NONE);
        cm_pop(session->stack);
    }
    cm_pop(session->stack);
    cm_pop(session->stack);
    buf_leave_page(session, OG_TRUE);
    log_atomic_op_end(session);
    (void)ret;
    return log_flush(session, NULL, NULL, NULL, NULL);
}

static status_t edge_store_descriptor(knl_session_t *session, page_id_t physical, uint16 slot_id, uint8 direction,
    uint8 mode, graph_adj_locator_t locator)
{
    uint8 *before = NULL;
    uint8 *after = NULL;
    graph_vertex_slot_0_t *slot = NULL;
    graph_vertex_page_header_t *header = NULL;
    uint8 itl_id = 0;
    undo_rowid_t desc_rid;
    undo_page_info_t *undo_page = NULL;
    status_t status;

    CM_SAVE_STACK(session->stack);
    before = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
    after = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
    if (before == NULL || after == NULL ||
        edge_read_copy(session, physical, before, PAGE_TYPE_GRAPH_VERTEX) != OG_SUCCESS) {
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    memcpy(after, before, DEFAULT_PAGE_SIZE(session));
    slot = (graph_vertex_slot_0_t *)graph_slot_bytes(after, DEFAULT_PAGE_SIZE(session), slot_id);
    header = graph_slot_header(after, DEFAULT_PAGE_SIZE(session));
    if (slot == NULL || header == NULL) {
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    if (direction == GRAPH_ADJ_DIR_IN) {
        slot->meta.adjacency_modes = (uint8)((slot->meta.adjacency_modes & GRAPH_ADJ_MODE_OUT_MASK) |
            (mode << GRAPH_ADJ_MODE_IN_SHIFT));
        if (mode == GRAPH_ADJ_MODE_NONE) {
            slot->meta.flags = (uint16)(slot->meta.flags & ~GRAPH_VERTEX_FLAG_IN_ADJ_PRESENT);
        } else {
            slot->meta.flags = (uint16)(slot->meta.flags | GRAPH_VERTEX_FLAG_IN_ADJ_PRESENT);
        }
        slot->in_adj.root = locator;
    } else {
        slot->meta.adjacency_modes = (uint8)((slot->meta.adjacency_modes & ~GRAPH_ADJ_MODE_OUT_MASK) | mode);
        if (mode == GRAPH_ADJ_MODE_NONE) {
            slot->meta.flags = (uint16)(slot->meta.flags & ~GRAPH_VERTEX_FLAG_OUT_ADJ_PRESENT);
        } else {
            slot->meta.flags = (uint16)(slot->meta.flags | GRAPH_VERTEX_FLAG_OUT_ADJ_PRESENT);
        }
        slot->out_adj.root = locator;
    }
    if (mode == GRAPH_ADJ_MODE_EXTERNAL) {
        CM_RESTORE_STACK(session->stack);
        if (graph_vertex_prepare_itl(session, physical, &itl_id) != OG_SUCCESS) {
            OG_THROW_ERROR(ERR_INVALID_PARAMETER, "vertex itl");
            return OG_ERROR;
        }
        CM_SAVE_STACK(session->stack);
        before = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
        after = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
        if (before == NULL || after == NULL ||
            edge_read_copy(session, physical, before, PAGE_TYPE_GRAPH_VERTEX) != OG_SUCCESS) {
            CM_RESTORE_STACK(session->stack);
            return OG_ERROR;
        }
        memcpy(after, before, DEFAULT_PAGE_SIZE(session));
        slot = (graph_vertex_slot_0_t *)graph_slot_bytes(after, DEFAULT_PAGE_SIZE(session), slot_id);
        header = graph_slot_header(after, DEFAULT_PAGE_SIZE(session));
        if (slot == NULL || header == NULL) {
            CM_RESTORE_STACK(session->stack);
            return OG_ERROR;
        }
        if (direction == GRAPH_ADJ_DIR_IN) {
            slot->meta.adjacency_modes = (uint8)((slot->meta.adjacency_modes & GRAPH_ADJ_MODE_OUT_MASK) |
                (mode << GRAPH_ADJ_MODE_IN_SHIFT));
            if (mode == GRAPH_ADJ_MODE_NONE) {
                slot->meta.flags = (uint16)(slot->meta.flags & ~GRAPH_VERTEX_FLAG_IN_ADJ_PRESENT);
            } else {
                slot->meta.flags = (uint16)(slot->meta.flags | GRAPH_VERTEX_FLAG_IN_ADJ_PRESENT);
            }
            slot->in_adj.root = locator;
        } else {
            slot->meta.adjacency_modes = (uint8)((slot->meta.adjacency_modes & ~GRAPH_ADJ_MODE_OUT_MASK) | mode);
            if (mode == GRAPH_ADJ_MODE_NONE) {
                slot->meta.flags = (uint16)(slot->meta.flags & ~GRAPH_VERTEX_FLAG_OUT_ADJ_PRESENT);
            } else {
                slot->meta.flags = (uint16)(slot->meta.flags | GRAPH_VERTEX_FLAG_OUT_ADJ_PRESENT);
            }
            slot->out_adj.root = locator;
        }
        slot->meta.itl_id = itl_id;
    }
    status = edge_publish(session, physical, before, after);
    if (status != OG_SUCCESS || mode != GRAPH_ADJ_MODE_EXTERNAL) {
        CM_RESTORE_STACK(session->stack);
        return status;
    }
    undo_page = UNDO_GET_PAGE_INFO(session, OG_TRUE);
    desc_rid = undo_page->undo_rid;
    if (desc_rid.slot == 0) {
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    desc_rid.slot--;
    CM_RESTORE_STACK(session->stack);
    return edge_arm_vertex_itl(session, physical, slot_id, itl_id, desc_rid);
}

static status_t edge_publish_built(knl_session_t *session, page_id_t physical, page_type_t type, uint8 *built)
{
    uint8 *before = NULL;
    status_t status;

    CM_SAVE_STACK(session->stack);
    before = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
    if (before == NULL || edge_read_copy(session, physical, before, type) != OG_SUCCESS) {
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    memcpy(built, before, PAGE_HEAD_SIZE);
    memcpy(built + DEFAULT_PAGE_SIZE(session) - GRAPH_PAGE_TAIL_SIZE, before + DEFAULT_PAGE_SIZE(session) -
        GRAPH_PAGE_TAIL_SIZE, GRAPH_PAGE_TAIL_SIZE);
    status = edge_publish(session, physical, before, built);
    CM_RESTORE_STACK(session->stack);
    return status;
}

static status_t edge_format_then_publish(graph_disk_seg_t *seg, uint32 logical, page_id_t physical, page_type_t type,
    uint8 *built, uint32 body_size)
{
    OG_RETURN_IFERR(edge_format_image(seg, physical, type, built, body_size));
    return edge_publish_built(seg->session, physical, type, built);
}

static status_t edge_promote(knl_session_t *session, graph_ddl_def_t *def, graph_disk_seg_t *dir_seg, graph_vid_t owner,
    uint8 direction, uint32 edge_type, uint16 schema, graph_vid_t neighbor, graph_eid_t eid, page_id_t vertex_page,
    uint16 vertex_slot, const graph_vertex_slot_0_t *vertex, const edge_put_t *put)
{
    graph_adj_descriptor_t desc = direction == GRAPH_ADJ_DIR_IN ? vertex->in_adj : vertex->out_adj;
    graph_disk_seg_t data_seg;
    graph_vid_fields_t fields;
    page_id_t packed_page;
    page_id_t dir_page;
    page_id_t data_page;
    uint32 dir_logical = 0;
    uint32 data_logical = 0;
    uint8 level = 0;
    uint8 *packed = NULL;
    uint8 *dir = NULL;
    uint8 *data = NULL;
    graph_page_identity_t dir_id;
    graph_page_identity_t data_id;
    graph_adj_descriptor_t root;
    uint32 packed_count = 0;
    status_t status;

    OG_RETURN_IFERR(graph_decode_vid(owner, &fields));
    OG_RETURN_IFERR(edge_map(dir_seg, desc.root.logical_page_no, &packed_page));
    memset(&data_seg, 0, sizeof(data_seg));
    {
        CM_SAVE_STACK(session->stack);
        packed = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
        dir = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
        data = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
        if (packed == NULL || dir == NULL || data == NULL ||
            edge_read_copy(session, packed_page, packed, PAGE_TYPE_GRAPH_ADJ_DIR) != OG_SUCCESS ||
            graph_packed_count(packed, DEFAULT_PAGE_SIZE(session), owner, edge_type, &packed_count) != OG_SUCCESS) {
            CM_RESTORE_STACK(session->stack);
            OG_THROW_ERROR(ERR_INVALID_PARAMETER, "packed adjacency");
            return OG_ERROR;
        }
        CM_RESTORE_STACK(session->stack);
    }
    OG_RETURN_IFERR(edge_bump_logical(dir_seg, &dir_logical));
    OG_RETURN_IFERR(edge_map(dir_seg, dir_logical, &dir_page));
    if (packed_count >= GRAPH_PACKED_MAX_ENTRIES) {
        OG_RETURN_IFERR(edge_open(session, def, fields.virtual_partition_id, GRAPH_SEG_ADJ_DATA, &data_seg));
        OG_RETURN_IFERR(edge_bump_logical(&data_seg, &data_logical));
        OG_RETURN_IFERR(edge_map(&data_seg, data_logical, &data_page));
    }
    {
        CM_SAVE_STACK(session->stack);
        packed = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
        dir = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
        data = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
        if (packed == NULL || dir == NULL || data == NULL ||
            edge_read_copy(session, packed_page, packed, PAGE_TYPE_GRAPH_ADJ_DIR) != OG_SUCCESS) {
            CM_RESTORE_STACK(session->stack);
            return OG_ERROR;
        }
        edge_fill_identity(&dir_id, dir_seg, dir_logical);
        dir_id.segment_kind = GRAPH_SEG_ADJ_DIRECTORY;
        edge_fill_identity(&data_id, &data_seg, data_logical);
        data_id.segment_kind = GRAPH_SEG_ADJ_DATA;
        status = graph_promote_image_ex(packed, DEFAULT_PAGE_SIZE(session), owner, direction, edge_type, schema, neighbor,
            eid, put == NULL ? NULL : put->payload, put == NULL ? 0 : put->payload_len, put == NULL ? 0 : put->ordered,
            put == NULL ? 0 : put->sort_desc, put == NULL ? 0 : put->sort_key, put == NULL ? 0 : put->sort_width, dir,
            DEFAULT_PAGE_SIZE(session), &dir_id, packed_count >= GRAPH_PACKED_MAX_ENTRIES ? data : NULL,
            DEFAULT_PAGE_SIZE(session), &data_id, &root);
        if (status != OG_SUCCESS) {
            CM_RESTORE_STACK(session->stack);
            OG_THROW_ERROR(ERR_INVALID_PARAMETER, "packed adjacency");
            return OG_ERROR;
        }
        status = edge_format_then_publish(dir_seg, dir_logical, dir_page, PAGE_TYPE_GRAPH_ADJ_DIR, dir,
            (uint32)(sizeof(graph_page_identity_t) + sizeof(graph_adj_dir_page_header_t)));
        if (status == OG_SUCCESS && packed_count >= GRAPH_PACKED_MAX_ENTRIES) {
            status = edge_format_then_publish(&data_seg, data_logical, data_page, PAGE_TYPE_GRAPH_ADJ_DATA, data,
                (uint32)(sizeof(graph_page_identity_t) + sizeof(graph_adj_data_page_header_t)));
        }
        CM_RESTORE_STACK(session->stack);
    }
    if (status != OG_SUCCESS) {
        return status;
    }
    OG_LOG_RUN_INF("GRAPH_EDGE_PROMOTE owner=%llu dir=%u data=%u", (unsigned long long)owner, dir_logical,
        data_logical);
    return edge_store_descriptor(session, vertex_page, vertex_slot, direction, GRAPH_ADJ_MODE_EXTERNAL, root.root);
}

static uint8 edge_pick_data_itl(knl_session_t *session, uint8 *page, graph_adj_data_page_header_t *header)
{
    uint8 i;
    uint8 reuse = 0xFF;
    uint16 limit = graph_data_itl_limit(DEFAULT_PAGE_SIZE(session));

    if (session->rm != NULL) {
        for (i = 0; i < header->itl_count; i++) {
            pcr_itl_t *held = (pcr_itl_t *)(page + limit + (uint32)i * sizeof(pcr_itl_t));
            if (held->is_active && held->xid.value == session->rm->xid.value) {
                return i;
            }
        }
    }
    for (i = 0; i < header->itl_count; i++) {
        pcr_itl_t *held = (pcr_itl_t *)(page + limit + (uint32)i * sizeof(pcr_itl_t));
        txn_info_t info;
        if (held->is_active) {
            tx_get_pcr_itl_info(session, OG_FALSE, held, &info);
            if (info.status != (uint8)XACT_END) {
                continue;
            }
        }
        reuse = i;
        break;
    }
    if (header->itl_count < header->itl_capacity) {
        return header->itl_count;
    }
    if (reuse != 0xFF) {
        uint16 slot;
        for (slot = 0; slot < header->slot_count; slot++) {
            uint16 generation = 0;
            uint8 itl_id = 0;
            if (graph_data_deleted_slot(page, DEFAULT_PAGE_SIZE(session), slot, &generation, &itl_id) == OG_SUCCESS &&
                itl_id == reuse) {
                (void)graph_data_bind_slot_itl(page, DEFAULT_PAGE_SIZE(session), slot, GRAPH_ITL_DETACHED);
            }
        }
    }
    return reuse;
}

static status_t edge_stamp_data_delete(knl_session_t *session, uint8 *after, graph_eid_t eid)
{
    graph_adj_data_page_header_t *header = (graph_adj_data_page_header_t *)(after + PAGE_HEAD_SIZE +
        sizeof(graph_page_identity_t));
    uint8 itl_id;
    pcr_itl_t itl;
    undo_page_info_t *undo_page = NULL;
    uint16 limit = graph_data_itl_limit(DEFAULT_PAGE_SIZE(session));

    if (header == NULL) {
        return OG_ERROR;
    }
    itl_id = edge_pick_data_itl(session, after, header);
    if (itl_id == 0xFF) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "adjacency itl");
        return OG_ERROR;
    }
    if (session->rm->txn == NULL && tx_begin(session) != OG_SUCCESS) {
        return OG_ERROR;
    }
    if (undo_prepare(session, 64, OG_TRUE, OG_FALSE) != OG_SUCCESS) {
        return OG_ERROR;
    }
    undo_page = UNDO_GET_PAGE_INFO(session, OG_TRUE);
    itl = g_init_pcr_itl;
    tx_init_pcr_itl(session, &itl, &undo_page->undo_rid, session->rm->xid, session->rm->ssn);
    if (header->itl_count <= itl_id) {
        header->itl_count = (uint8)(itl_id + 1u);
    }
    memcpy(after + limit + (uint32)itl_id * sizeof(pcr_itl_t), &itl, sizeof(itl));
    return graph_data_bind_itl(after, DEFAULT_PAGE_SIZE(session), eid, itl_id);
}

static int edge_data_itl_committed(knl_session_t *session, uint8 *page, graph_adj_data_page_header_t *header,
    uint8 itl_id, uint64 *delete_scn)
{
    pcr_itl_t *itl;
    txn_info_t info;
    uint16 limit = graph_data_itl_limit(DEFAULT_PAGE_SIZE(session));

    *delete_scn = 0;
    if (itl_id == GRAPH_ITL_DETACHED) {
        return 1;
    }
    if (itl_id >= header->itl_count) {
        return 0;
    }
    itl = (pcr_itl_t *)(page + limit + (uint32)itl_id * sizeof(pcr_itl_t));
    if (itl->is_active) {
        tx_get_pcr_itl_info(session, OG_FALSE, itl, &info);
        if (info.status != (uint8)XACT_END) {
            return 0;
        }
        *delete_scn = info.scn;
        return 1;
    }
    *delete_scn = itl->scn;
    return 1;
}

static int edge_reclaim_data_image(knl_session_t *session, uint8 *page)
{
    graph_adj_data_page_header_t *header = (graph_adj_data_page_header_t *)(page + PAGE_HEAD_SIZE +
        sizeof(graph_page_identity_t));
    uint16 i;
    uint64 min_snapshot = DB_CURR_SCN(session);
    int changed = 0;

    if (header == NULL) {
        return 0;
    }
    for (i = 0; i < header->slot_count; i++) {
        uint16 generation = 0;
        uint8 itl_id = 0;
        uint64 delete_scn = 0;
        int decision;
        if (graph_data_deleted_slot(page, DEFAULT_PAGE_SIZE(session), i, &generation, &itl_id) != OG_SUCCESS) {
            continue;
        }
        if (!edge_data_itl_committed(session, page, header, itl_id, &delete_scn)) {
            continue;
        }
        decision = graph_slot_reclaimable(1, min_snapshot, delete_scn, 0, generation);
        if (decision == GRAPH_RECLAIM_NO) {
            continue;
        }
        if (graph_data_reclaim_slot(page, DEFAULT_PAGE_SIZE(session), i, decision == GRAPH_RECLAIM_RETIRE) !=
            OG_SUCCESS) {
            continue;
        }
        changed = 1;
    }
    return changed;
}

static status_t edge_data_append_chain(knl_session_t *session, graph_disk_seg_t *data_seg, graph_vid_t owner,
    uint8 direction, uint32 edge_type, uint16 schema, uint32 directory_version, uint32 first_logical,
    graph_vid_t neighbor, graph_eid_t eid, const edge_put_t *put)
{
    uint32 logical = first_logical;
    uint32 seen[GRAPH_EXCL_CHAIN_CAP];
    uint32 steps = 0;
    uint32 degree = 0;

    while (logical != 0xFFFFFFFFU && steps < GRAPH_EXCL_CHAIN_CAP) {
        page_id_t physical;
        uint8 level = 0;
        uint8 *before = NULL;
        uint8 *after = NULL;
        graph_adj_data_page_header_t *header = NULL;
        status_t status;
        uint32 i;

        for (i = 0; i < steps; i++) {
            if (seen[i] == logical) {
                OG_THROW_ERROR(ERR_INVALID_PARAMETER, "adjacency page");
                return OG_ERROR;
            }
        }
        seen[steps++] = logical;
        OG_RETURN_IFERR(edge_map(data_seg, logical, &physical));
        CM_SAVE_STACK(session->stack);
        before = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
        after = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
        if (before == NULL || after == NULL ||
            edge_read_copy(session, physical, before, PAGE_TYPE_GRAPH_ADJ_DATA) != OG_SUCCESS) {
            CM_RESTORE_STACK(session->stack);
            return OG_ERROR;
        }
        memcpy(after, before, DEFAULT_PAGE_SIZE(session));
        header = (graph_adj_data_page_header_t *)(after + PAGE_HEAD_SIZE + sizeof(graph_page_identity_t));
        if (header->owner_vid != owner || header->direction != direction || header->edge_type_id != edge_type ||
            header->directory_version != directory_version) {
            CM_RESTORE_STACK(session->stack);
            OG_THROW_ERROR(ERR_INVALID_PARAMETER, "adjacency page");
            return OG_ERROR;
        }
        degree += header->live_count;
        (void)degree;
        if (put != NULL && put->ordered && put->sort_desc && header->next_page.logical_page_no != 0xFFFFFFFFU) {
            int64 newest = 0;
            int64 oldest = 0;
            uint32 live = 0;
            if (graph_data_ordered_bounds(after, DEFAULT_PAGE_SIZE(session), put->sort_width, &newest, &oldest,
                &live) == OG_SUCCESS && live > 0 && put->sort_key < oldest) {
                logical = header->next_page.logical_page_no;
                CM_RESTORE_STACK(session->stack);
                continue;
            }
        }
        if (put != NULL && put->entry_size > GRAPH_ENTRY_SIZE_16) {
            status = graph_data_append_exw(after, DEFAULT_PAGE_SIZE(session), neighbor, eid, put->payload,
                put->payload_len, put->ordered, put->sort_desc, put->sort_key, put->sort_state, put->sort_width);
        } else {
            status = graph_data_append(after, DEFAULT_PAGE_SIZE(session), neighbor, eid);
        }
        if (status == OG_SUCCESS) {
            status = edge_publish(session, physical, before, after);
            CM_RESTORE_STACK(session->stack);
            return status;
        }
        if (status != OG_EAGAIN) {
            CM_RESTORE_STACK(session->stack);
            return OG_ERROR;
        }
        if (edge_reclaim_data_image(session, after)) {
            if (edge_publish(session, physical, before, after) != OG_SUCCESS ||
                edge_read_copy(session, physical, before, PAGE_TYPE_GRAPH_ADJ_DATA) != OG_SUCCESS) {
                CM_RESTORE_STACK(session->stack);
                return OG_ERROR;
            }
            memcpy(after, before, DEFAULT_PAGE_SIZE(session));
            if (put != NULL && put->entry_size > GRAPH_ENTRY_SIZE_16) {
                status = graph_data_append_exw(after, DEFAULT_PAGE_SIZE(session), neighbor, eid, put->payload,
                    put->payload_len, put->ordered, put->sort_desc, put->sort_key, put->sort_state, put->sort_width);
            } else {
                status = graph_data_append(after, DEFAULT_PAGE_SIZE(session), neighbor, eid);
            }
            if (status == OG_SUCCESS) {
                status = edge_publish(session, physical, before, after);
                CM_RESTORE_STACK(session->stack);
                return status;
            }
            if (status != OG_EAGAIN) {
                CM_RESTORE_STACK(session->stack);
                return OG_ERROR;
            }
            header = (graph_adj_data_page_header_t *)(after + PAGE_HEAD_SIZE + sizeof(graph_page_identity_t));
        }
        if ((put == NULL || !put->ordered || !put->sort_desc) &&
            header->next_page.logical_page_no != 0xFFFFFFFFU) {
            logical = header->next_page.logical_page_no;
            CM_RESTORE_STACK(session->stack);
            continue;
        }
        {
            uint32 fresh_logical = 0;
            page_id_t fresh_page;
            uint8 *fresh = NULL;
            graph_page_identity_t identity;
            uint32 old_next = header->next_page.logical_page_no;

            CM_RESTORE_STACK(session->stack);
            OG_RETURN_IFERR(edge_bump_logical(data_seg, &fresh_logical));
            OG_RETURN_IFERR(edge_map(data_seg, fresh_logical, &fresh_page));
            CM_SAVE_STACK(session->stack);
            before = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
            after = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
            fresh = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
            if (before == NULL || after == NULL || fresh == NULL ||
                edge_read_copy(session, physical, before, PAGE_TYPE_GRAPH_ADJ_DATA) != OG_SUCCESS) {
                CM_RESTORE_STACK(session->stack);
                return OG_ERROR;
            }
            memcpy(after, before, DEFAULT_PAGE_SIZE(session));
            edge_fill_identity(&identity, data_seg, fresh_logical);
            identity.segment_kind = GRAPH_SEG_ADJ_DATA;
            if (graph_data_split_ex(after, DEFAULT_PAGE_SIZE(session), fresh, DEFAULT_PAGE_SIZE(session), &identity,
                    put == NULL ? 0 : put->sort_desc, put == NULL ? 0 : put->sort_width) != OG_SUCCESS) {
                CM_RESTORE_STACK(session->stack);
                return OG_ERROR;
            }
            if (put != NULL && put->ordered && put->sort_desc) {
                int64 newest = 0;
                int64 oldest = 0;
                uint32 live = 0;
                uint8 *dest = after;
                if (graph_data_ordered_bounds(after, DEFAULT_PAGE_SIZE(session), put->sort_width, &newest, &oldest,
                    &live) == OG_SUCCESS && live > 0 && put->sort_key < oldest) {
                    dest = fresh;
                }
                if (graph_data_append_exw(dest, DEFAULT_PAGE_SIZE(session), neighbor, eid, put->payload,
                    put->payload_len, put->ordered, put->sort_desc, put->sort_key, put->sort_state,
                    put->sort_width) != OG_SUCCESS) {
                    CM_RESTORE_STACK(session->stack);
                    return OG_ERROR;
                }
            } else if (put != NULL && put->entry_size > GRAPH_ENTRY_SIZE_16) {
                if (graph_data_append_exw(fresh, DEFAULT_PAGE_SIZE(session), neighbor, eid, put->payload,
                    put->payload_len, put->ordered, put->sort_desc, put->sort_key, put->sort_state,
                    put->sort_width) != OG_SUCCESS) {
                    CM_RESTORE_STACK(session->stack);
                    return OG_ERROR;
                }
            } else if (graph_data_append(fresh, DEFAULT_PAGE_SIZE(session), neighbor, eid) != OG_SUCCESS) {
                CM_RESTORE_STACK(session->stack);
                return OG_ERROR;
            }
            header = (graph_adj_data_page_header_t *)(after + PAGE_HEAD_SIZE + sizeof(graph_page_identity_t));
            header->next_page.logical_page_no = fresh_logical;
            header->next_page.object_slot = GRAPH_LOCATOR_DATA_PAGE;
            if (edge_publish(session, physical, before, after) != OG_SUCCESS) {
                CM_RESTORE_STACK(session->stack);
                return OG_ERROR;
            }
            CM_RESTORE_STACK(session->stack);
            OG_RETURN_IFERR(edge_format_then_publish(data_seg, fresh_logical, fresh_page, PAGE_TYPE_GRAPH_ADJ_DATA,
                fresh, (uint32)(sizeof(graph_page_identity_t) + sizeof(graph_adj_data_page_header_t))));
            (void)old_next;
            (void)schema;
            return OG_SUCCESS;
        }
    }
    OG_THROW_ERROR(ERR_INVALID_PARAMETER, "adjacency page");
    return OG_ERROR;
}

#define GRAPH_DIR_FLAG_MIGRATING 0x2u
#define GRAPH_SHARD_WAIT_CAP 64u

typedef struct st_graph_shard_wait {
    graph_vid_t owner;
    uint32 edge_type;
    uint8 direction;
    uint8 used;
    uint64 start_scn;
    uint64 switch_scn;
} graph_shard_wait_t;

static graph_shard_wait_t g_shard_wait[GRAPH_SHARD_WAIT_CAP];

static graph_shard_wait_t *edge_shard_wait(graph_vid_t owner, uint8 direction, uint32 edge_type, int create)
{
    uint32 i;
    graph_shard_wait_t *free_slot = NULL;

    for (i = 0; i < GRAPH_SHARD_WAIT_CAP; i++) {
        if (g_shard_wait[i].used && g_shard_wait[i].owner == owner && g_shard_wait[i].direction == direction &&
            g_shard_wait[i].edge_type == edge_type) {
            return &g_shard_wait[i];
        }
        if (!g_shard_wait[i].used && free_slot == NULL) {
            free_slot = &g_shard_wait[i];
        }
    }
    if (!create || free_slot == NULL) {
        return NULL;
    }
    free_slot->used = 1;
    free_slot->owner = owner;
    free_slot->direction = direction;
    free_slot->edge_type = edge_type;
    free_slot->start_scn = 0;
    free_slot->switch_scn = 0;
    return free_slot;
}

static status_t edge_mark_migration_deleted(knl_session_t *session, graph_disk_seg_t *dir_seg,
    const graph_adj_locator_t *root);

static status_t edge_scan_data_chain(knl_session_t *session, graph_ddl_def_t *def, graph_vid_t owner, uint8 direction,
    uint32 edge_type, uint16 schema, uint32 version, uint32 first_logical, uint64 query_scn, graph_adj_hit_t *hits,
    uint32 cap, uint32 *count);

static status_t edge_find_dir_entry(knl_session_t *session, graph_disk_seg_t *dir_seg, graph_vid_t owner,
    uint8 direction, uint32 edge_type, uint32 root_logical, uint32 *dir_logical, page_id_t *dir_page,
    uint16 *dir_slot, graph_adj_dir_entry_t *entry, uint32 *version)
{
    uint32 logical = root_logical;
    uint32 steps = 0;

    while (logical != 0xFFFFFFFFU && steps < GRAPH_EXCL_CHAIN_CAP) {
        page_id_t physical;
        uint8 level = 0;
        uint8 *image = NULL;
        graph_adj_dir_page_header_t *header = NULL;
        status_t found;

        steps++;
        OG_RETURN_IFERR(edge_map(dir_seg, logical, &physical));
        CM_SAVE_STACK(session->stack);
        image = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
        if (image == NULL || edge_read_copy(session, physical, image, PAGE_TYPE_GRAPH_ADJ_DIR) != OG_SUCCESS) {
            CM_RESTORE_STACK(session->stack);
            return OG_ERROR;
        }
        header = (graph_adj_dir_page_header_t *)(image + PAGE_HEAD_SIZE + sizeof(graph_page_identity_t));
        if (*version == 0) {
            *version = header->directory_version;
        }
        found = graph_excl_find_type(image, DEFAULT_PAGE_SIZE(session), owner, direction, *version, edge_type,
            dir_slot, entry);
        CM_RESTORE_STACK(session->stack);
        if (found == OG_SUCCESS) {
            *dir_logical = logical;
            *dir_page = physical;
            return OG_SUCCESS;
        }
        logical = header->next_page.logical_page_no;
    }
    return OG_ERROR;
}

static status_t edge_read_migration(knl_session_t *session, graph_disk_seg_t *dir_seg, const graph_adj_locator_t *root,
    graph_adj_migration_t *migration)
{
    page_id_t physical;
    uint8 level = 0;
    uint8 *image = NULL;
    status_t status;

    OG_RETURN_IFERR(graph_resolve_page(dir_seg, root->logical_page_no, &physical, &level));
    CM_SAVE_STACK(session->stack);
    image = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
    if (image == NULL || edge_read_copy(session, physical, image, PAGE_TYPE_GRAPH_ADJ_DIR) != OG_SUCCESS) {
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    status = graph_excl_read_object(image, DEFAULT_PAGE_SIZE(session), root->object_slot, GRAPH_OBJ_KIND_MIGRATION,
        (uint8 *)migration, (uint16)sizeof(*migration));
    CM_RESTORE_STACK(session->stack);
    return status;
}

static status_t edge_policy_of(knl_session_t *session, graph_ddl_def_t *def, uint32 edge_type, uint32 *promote,
    uint16 *min_shards, uint16 *max_shards, uint32 *target)
{
    graph_ref_t graph;
    graph_edge_type_ref_t edges[GRAPH_EDGE_TYPE_CAP];
    uint32 count = 0;
    uint32 i;
    bool32 found = OG_FALSE;

    *promote = 100000;
    *min_shards = 16;
    *max_shards = 256;
    *target = 65536;
    if (def == NULL || graph_dc_find_graph(session, def->graph_name, OG_FALSE, &found, &graph) != OG_SUCCESS ||
        !found) {
        return OG_SUCCESS;
    }
    if (graph_dc_find_edge_types(session, graph.graph_id, NULL, OG_FALSE, edges, GRAPH_EDGE_TYPE_CAP, &count) !=
        OG_SUCCESS) {
        return OG_SUCCESS;
    }
    for (i = 0; i < count; i++) {
        if (edges[i].edge_type_id != edge_type) {
            continue;
        }
        if (edges[i].promote_at_degree != 0) {
            *promote = edges[i].promote_at_degree;
        }
        if (edges[i].min_shards >= 2) {
            *min_shards = (uint16)edges[i].min_shards;
        }
        if (edges[i].max_shards >= *min_shards) {
            *max_shards = (uint16)edges[i].max_shards;
        }
        if (edges[i].target_edges_per_shard != 0) {
            *target = edges[i].target_edges_per_shard;
        }
        break;
    }
    return OG_SUCCESS;
}

static status_t edge_chain_degree(knl_session_t *session, graph_disk_seg_t *data_seg, uint32 first, uint32 *degree)
{
    uint32 logical = first;
    uint32 steps = 0;

    *degree = 0;
    while (logical != 0xFFFFFFFFU && steps < GRAPH_EXCL_CHAIN_CAP) {
        page_id_t physical;
        uint8 level = 0;
        uint8 *image = NULL;
        graph_adj_data_page_header_t *header = NULL;

        steps++;
        OG_RETURN_IFERR(graph_resolve_page(data_seg, logical, &physical, &level));
        CM_SAVE_STACK(session->stack);
        image = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
        if (image == NULL || edge_read_copy(session, physical, image, PAGE_TYPE_GRAPH_ADJ_DATA) != OG_SUCCESS) {
            CM_RESTORE_STACK(session->stack);
            return OG_ERROR;
        }
        header = (graph_adj_data_page_header_t *)(image + PAGE_HEAD_SIZE + sizeof(graph_page_identity_t));
        *degree += header->live_count;
        logical = header->next_page.logical_page_no;
        CM_RESTORE_STACK(session->stack);
    }
    return OG_SUCCESS;
}

static status_t edge_put_dir_object(knl_session_t *session, graph_disk_seg_t *dir_seg, graph_vid_t owner,
    uint8 direction, uint32 version, uint32 dir_logical, page_id_t dir_page, uint8 kind, const uint8 *bytes,
    uint16 length, graph_adj_locator_t *locator)
{
    uint8 *before = NULL;
    uint8 *after = NULL;
    uint16 slot = 0;
    status_t status;

    CM_SAVE_STACK(session->stack);
    before = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
    after = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
    if (before == NULL || after == NULL ||
        edge_read_copy(session, dir_page, before, PAGE_TYPE_GRAPH_ADJ_DIR) != OG_SUCCESS) {
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    memcpy(after, before, DEFAULT_PAGE_SIZE(session));
    status = graph_excl_put_object(after, DEFAULT_PAGE_SIZE(session), kind, bytes, length, &slot);
    if (status == OG_SUCCESS) {
        status = edge_publish(session, dir_page, before, after);
        CM_RESTORE_STACK(session->stack);
        if (status != OG_SUCCESS) {
            return status;
        }
        locator->logical_page_no = dir_logical;
        locator->object_slot = slot;
        locator->generation = 1;
        return OG_SUCCESS;
    }
    CM_RESTORE_STACK(session->stack);
    if (status != OG_EAGAIN) {
        return OG_ERROR;
    }
    cm_reset_error();
    {
        uint32 next_logical = 0;
        page_id_t next_page;
        uint8 *fresh = NULL;
        graph_page_identity_t identity;
        graph_adj_dir_page_header_t *header = NULL;

        OG_RETURN_IFERR(edge_bump_logical(dir_seg, &next_logical));
        OG_RETURN_IFERR(edge_map(dir_seg, next_logical, &next_page));
        CM_SAVE_STACK(session->stack);
        before = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
        after = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
        fresh = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
        if (before == NULL || after == NULL || fresh == NULL ||
            edge_read_copy(session, dir_page, before, PAGE_TYPE_GRAPH_ADJ_DIR) != OG_SUCCESS) {
            CM_RESTORE_STACK(session->stack);
            return OG_ERROR;
        }
        memcpy(after, before, DEFAULT_PAGE_SIZE(session));
        header = (graph_adj_dir_page_header_t *)(after + PAGE_HEAD_SIZE + sizeof(graph_page_identity_t));
        edge_fill_identity(&identity, dir_seg, next_logical);
        identity.segment_kind = GRAPH_SEG_ADJ_DIRECTORY;
        if (graph_excl_format(fresh, DEFAULT_PAGE_SIZE(session), owner, direction, version, &identity) != OG_SUCCESS ||
            graph_excl_put_object(fresh, DEFAULT_PAGE_SIZE(session), kind, bytes, length, &slot) != OG_SUCCESS) {
            CM_RESTORE_STACK(session->stack);
            return OG_ERROR;
        }
        header->next_page.logical_page_no = next_logical;
        header->next_page.object_slot = GRAPH_LOCATOR_DATA_PAGE;
        if (edge_publish(session, dir_page, before, after) != OG_SUCCESS ||
            edge_format_then_publish(dir_seg, next_logical, next_page, PAGE_TYPE_GRAPH_ADJ_DIR, fresh,
                (uint32)(sizeof(graph_page_identity_t) + sizeof(graph_adj_dir_page_header_t))) != OG_SUCCESS) {
            CM_RESTORE_STACK(session->stack);
            return OG_ERROR;
        }
        CM_RESTORE_STACK(session->stack);
        locator->logical_page_no = next_logical;
        locator->object_slot = slot;
        locator->generation = 1;
        return OG_SUCCESS;
    }
}

static status_t edge_start_migration(knl_session_t *session, graph_ddl_def_t *def, graph_vid_t owner, uint8 direction,
    uint32 edge_type, uint16 schema, const graph_vertex_slot_0_t *vertex)
{
    graph_adj_descriptor_t desc = direction == GRAPH_ADJ_DIR_IN ? vertex->in_adj : vertex->out_adj;
    graph_vid_fields_t fields;
    graph_disk_seg_t dir_seg;
    graph_disk_seg_t data_seg;
    graph_adj_dir_entry_t entry;
    graph_adj_migration_t migration;
    graph_adj_shard_entry_t shards[256];
    uint32 version = 0;
    uint32 dir_logical = 0;
    page_id_t dir_page;
    uint16 dir_slot = 0;
    uint32 promote = 0;
    uint16 min_shards = 0;
    uint16 max_shards = 0;
    uint32 target = 0;
    uint32 degree = 0;
    uint16 shard_count;
    uint16 i;
    graph_adj_locator_t shard_root;
    graph_adj_locator_t mig_root;
    uint8 *before = NULL;
    uint8 *after = NULL;

    if (edge_mode_of(vertex, direction) != GRAPH_ADJ_MODE_EXTERNAL) {
        return OG_SUCCESS;
    }
    OG_RETURN_IFERR(graph_decode_vid(owner, &fields));
    OG_RETURN_IFERR(edge_open(session, def, fields.virtual_partition_id, GRAPH_SEG_ADJ_DIRECTORY, &dir_seg));
    if (edge_find_dir_entry(session, &dir_seg, owner, direction, edge_type, desc.root.logical_page_no, &dir_logical,
        &dir_page, &dir_slot, &entry, &version) != OG_SUCCESS) {
        cm_reset_error();
        return OG_SUCCESS;
    }
    if ((entry.flags & GRAPH_DIR_FLAG_MIGRATING) != 0 || entry.shard_count > 1 ||
        entry.root_locator.object_slot != GRAPH_LOCATOR_DATA_PAGE) {
        return OG_SUCCESS;
    }
    OG_RETURN_IFERR(edge_open(session, def, fields.virtual_partition_id, GRAPH_SEG_ADJ_DATA, &data_seg));
    OG_RETURN_IFERR(edge_chain_degree(session, &data_seg, entry.root_locator.logical_page_no, &degree));
    OG_RETURN_IFERR(edge_policy_of(session, def, edge_type, &promote, &min_shards, &max_shards, &target));
    if (degree < promote) {
        return OG_SUCCESS;
    }
    shard_count = graph_shard_count_for(degree, min_shards, max_shards, target);
    if (shard_count < 2 || shard_count > 256) {
        return OG_SUCCESS;
    }
    memset(shards, 0, sizeof(shards));
    for (i = 0; i < shard_count; i++) {
        uint32 data_logical = 0;
        page_id_t data_page;
        uint8 *data = NULL;
        graph_page_identity_t identity;
        uint32 lower = 0;
        uint32 upper = 0;

        OG_RETURN_IFERR(edge_bump_logical(&data_seg, &data_logical));
        OG_RETURN_IFERR(edge_map(&data_seg, data_logical, &data_page));
        CM_SAVE_STACK(session->stack);
        data = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
        edge_fill_identity(&identity, &data_seg, data_logical);
        identity.segment_kind = GRAPH_SEG_ADJ_DATA;
        if (data == NULL ||
            graph_data_format(data, DEFAULT_PAGE_SIZE(session), owner, direction, edge_type, schema, version,
                &identity) != OG_SUCCESS ||
            graph_data_set_shard(data, DEFAULT_PAGE_SIZE(session), i, shard_count) != OG_SUCCESS ||
            edge_format_then_publish(&data_seg, data_logical, data_page, PAGE_TYPE_GRAPH_ADJ_DATA, data,
                (uint32)(sizeof(graph_page_identity_t) + sizeof(graph_adj_data_page_header_t))) != OG_SUCCESS) {
            CM_RESTORE_STACK(session->stack);
            return OG_ERROR;
        }
        CM_RESTORE_STACK(session->stack);
        if (graph_shard_bounds(shard_count, i, &lower, &upper) != 0) {
            return OG_ERROR;
        }
        shards[i].shard_id = i;
        shards[i].lower_bound = lower;
        shards[i].upper_bound = upper;
        shards[i].root_locator.logical_page_no = data_logical;
        shards[i].root_locator.object_slot = GRAPH_LOCATOR_DATA_PAGE;
        shards[i].root_locator.generation = 1;
        shards[i].route_epoch = 1;
    }
    OG_RETURN_IFERR(edge_put_dir_object(session, &dir_seg, owner, direction, version, dir_logical, dir_page,
        GRAPH_OBJ_KIND_SHARD_ARRAY, (const uint8 *)shards, (uint16)(shard_count * sizeof(shards[0])), &shard_root));
    memset(&migration, 0, sizeof(migration));
    migration.old_root = entry.root_locator;
    migration.new_root = shard_root;
    migration.edge_type_id = edge_type;
    migration.new_shard_count = shard_count;
    migration.new_shard_policy = GRAPH_SHARD_POLICY_HASH;
    migration.route_epoch = 1;
    migration.old_mode = GRAPH_ADJ_MODE_EXTERNAL;
    migration.new_mode = GRAPH_ADJ_MODE_SHARDED;
    OG_RETURN_IFERR(edge_find_dir_entry(session, &dir_seg, owner, direction, edge_type, desc.root.logical_page_no,
        &dir_logical, &dir_page, &dir_slot, &entry, &version));
    OG_RETURN_IFERR(edge_put_dir_object(session, &dir_seg, owner, direction, version, dir_logical, dir_page,
        GRAPH_OBJ_KIND_MIGRATION, (const uint8 *)&migration, (uint16)sizeof(migration), &mig_root));
    OG_RETURN_IFERR(edge_find_dir_entry(session, &dir_seg, owner, direction, edge_type, desc.root.logical_page_no,
        &dir_logical, &dir_page, &dir_slot, &entry, &version));
    entry.flags |= GRAPH_DIR_FLAG_MIGRATING;
    entry.root_locator = mig_root;
    CM_SAVE_STACK(session->stack);
    before = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
    after = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
    if (before == NULL || after == NULL ||
        edge_read_copy(session, dir_page, before, PAGE_TYPE_GRAPH_ADJ_DIR) != OG_SUCCESS) {
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    memcpy(after, before, DEFAULT_PAGE_SIZE(session));
    if (graph_excl_write_dir(after, DEFAULT_PAGE_SIZE(session), dir_slot, &entry) != OG_SUCCESS ||
        edge_publish(session, dir_page, before, after) != OG_SUCCESS) {
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    CM_RESTORE_STACK(session->stack);
    OG_LOG_RUN_INF("GRAPH_SHARD_START owner=%llu dir=%u shards=%u degree=%u", (unsigned long long)owner,
        (uint32)direction, (uint32)shard_count, degree);
    return OG_SUCCESS;
}

static status_t edge_read_shards(knl_session_t *session, graph_disk_seg_t *dir_seg, const graph_adj_locator_t *root,
    uint16 shard_count, graph_adj_shard_entry_t *shards)
{
    page_id_t physical;
    uint8 level = 0;
    uint8 *image = NULL;
    status_t status;

    OG_RETURN_IFERR(graph_resolve_page(dir_seg, root->logical_page_no, &physical, &level));
    CM_SAVE_STACK(session->stack);
    image = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
    if (image == NULL || edge_read_copy(session, physical, image, PAGE_TYPE_GRAPH_ADJ_DIR) != OG_SUCCESS) {
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    status = graph_excl_read_object(image, DEFAULT_PAGE_SIZE(session), root->object_slot, GRAPH_OBJ_KIND_SHARD_ARRAY,
        (uint8 *)shards, (uint16)(shard_count * sizeof(*shards)));
    CM_RESTORE_STACK(session->stack);
    return status;
}

static status_t edge_mark_old_copied(knl_session_t *session, graph_disk_seg_t *data_seg, uint32 first, graph_eid_t eid)
{
    uint32 logical = first;
    uint32 steps = 0;

    while (logical != 0xFFFFFFFFU && steps < GRAPH_EXCL_CHAIN_CAP) {
        page_id_t physical;
        uint8 level = 0;
        uint8 *before = NULL;
        uint8 *after = NULL;
        graph_adj_data_page_header_t *header = NULL;
        int found = 0;

        steps++;
        OG_RETURN_IFERR(graph_resolve_page(data_seg, logical, &physical, &level));
        CM_SAVE_STACK(session->stack);
        before = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
        after = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
        if (before == NULL || after == NULL ||
            edge_read_copy(session, physical, before, PAGE_TYPE_GRAPH_ADJ_DATA) != OG_SUCCESS) {
            CM_RESTORE_STACK(session->stack);
            return OG_ERROR;
        }
        memcpy(after, before, DEFAULT_PAGE_SIZE(session));
        if (graph_data_mark_copied(after, DEFAULT_PAGE_SIZE(session), eid, &found) != OG_SUCCESS) {
            CM_RESTORE_STACK(session->stack);
            return OG_ERROR;
        }
        header = (graph_adj_data_page_header_t *)(after + PAGE_HEAD_SIZE + sizeof(graph_page_identity_t));
        logical = header->next_page.logical_page_no;
        if (found) {
            status_t status = edge_publish(session, physical, before, after);
            CM_RESTORE_STACK(session->stack);
            return status;
        }
        CM_RESTORE_STACK(session->stack);
    }
    return OG_ERROR;
}

static status_t edge_dual_write(knl_session_t *session, graph_ddl_def_t *def, graph_vid_t owner, uint8 direction,
    uint32 edge_type, uint16 schema, uint32 version, const graph_adj_migration_t *migration, graph_vid_t neighbor,
    graph_eid_t eid, const edge_put_t *put)
{
    graph_vid_fields_t fields;
    graph_disk_seg_t dir_seg;
    graph_disk_seg_t data_seg;
    graph_adj_shard_entry_t shards[256];
    uint16 shard = 0;

    if (migration->new_shard_count < 2 || migration->new_shard_count > 256 ||
        graph_shard_of(neighbor, migration->new_shard_count, &shard) != 0) {
        return OG_ERROR;
    }
    OG_RETURN_IFERR(graph_decode_vid(owner, &fields));
    OG_RETURN_IFERR(edge_open(session, def, fields.virtual_partition_id, GRAPH_SEG_ADJ_DIRECTORY, &dir_seg));
    OG_RETURN_IFERR(edge_read_shards(session, &dir_seg, &migration->new_root, migration->new_shard_count, shards));
    OG_RETURN_IFERR(edge_open(session, def, fields.virtual_partition_id, GRAPH_SEG_ADJ_DATA, &data_seg));
    OG_RETURN_IFERR(edge_mark_old_copied(session, &data_seg, migration->old_root.logical_page_no, eid));
    return edge_data_append_chain(session, &data_seg, owner, direction, edge_type, schema, version,
        shards[shard].root_locator.logical_page_no, neighbor, eid, put);
}

static int edge_chain_copy_ready(knl_session_t *session, graph_disk_seg_t *data_seg, uint32 first)
{
    uint32 logical = first;
    uint32 steps = 0;

    while (logical != 0xFFFFFFFFU && steps < GRAPH_EXCL_CHAIN_CAP) {
        page_id_t physical;
        uint8 level = 0;
        uint8 *image = NULL;
        graph_adj_data_page_header_t *header = NULL;
        uint16 i;

        steps++;
        if (graph_resolve_page(data_seg, logical, &physical, &level) != OG_SUCCESS) {
            return 0;
        }
        CM_SAVE_STACK(session->stack);
        image = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
        if (image == NULL || edge_read_copy(session, physical, image, PAGE_TYPE_GRAPH_ADJ_DATA) != OG_SUCCESS) {
            CM_RESTORE_STACK(session->stack);
            return 0;
        }
        header = (graph_adj_data_page_header_t *)(image + PAGE_HEAD_SIZE + sizeof(graph_page_identity_t));
        for (i = 0; i < header->slot_count; i++) {
            graph_adj_hit_t hit;
            uint32 one = 0;
            if (graph_data_scan(image, DEFAULT_PAGE_SIZE(session), header->owner_vid, header->direction,
                header->edge_type_id, header->directory_version, &hit, 1, &one) != OG_SUCCESS) {
                break;
            }
            (void)hit;
            (void)one;
            break;
        }
        for (i = 0; i < header->slot_count; i++) {
            const graph_adj_slot_t *slot = (const graph_adj_slot_t *)(image +
                graph_data_itl_limit(DEFAULT_PAGE_SIZE(session)) - (uint32)(i + 1u) * sizeof(graph_adj_slot_t));
            graph_adj_entry_base_t item;
            if ((slot->flags & 0x01u) == 0 || (slot->flags & 0x02u) != 0) {
                continue;
            }
            memcpy(&item, image + slot->entry_offset, sizeof(item));
            if ((slot->flags & 0x08u) == 0) {
                CM_RESTORE_STACK(session->stack);
                return 0;
            }
        }
        logical = header->next_page.logical_page_no;
        CM_RESTORE_STACK(session->stack);
    }
    return 1;
}

static status_t edge_copy_batch(knl_session_t *session, graph_ddl_def_t *def, graph_vid_t owner, uint8 direction,
    uint32 edge_type, uint16 schema, uint32 version, const graph_adj_migration_t *migration)
{
    graph_vid_fields_t fields;
    graph_disk_seg_t dir_seg;
    graph_disk_seg_t data_seg;
    graph_adj_shard_entry_t shards[256];
    uint32 logical = migration->old_root.logical_page_no;
    uint32 steps = 0;
    uint32 copied = 0;

    OG_RETURN_IFERR(graph_decode_vid(owner, &fields));
    OG_RETURN_IFERR(edge_open(session, def, fields.virtual_partition_id, GRAPH_SEG_ADJ_DIRECTORY, &dir_seg));
    OG_RETURN_IFERR(edge_read_shards(session, &dir_seg, &migration->new_root, migration->new_shard_count, shards));
    OG_RETURN_IFERR(edge_open(session, def, fields.virtual_partition_id, GRAPH_SEG_ADJ_DATA, &data_seg));
    while (logical != 0xFFFFFFFFU && steps < GRAPH_EXCL_CHAIN_CAP && copied < 16) {
        page_id_t physical;
        uint8 level = 0;
        uint8 *image = NULL;
        graph_adj_data_page_header_t *header = NULL;
        uint16 i;
        uint32 next;

        steps++;
        OG_RETURN_IFERR(graph_resolve_page(&data_seg, logical, &physical, &level));
        CM_SAVE_STACK(session->stack);
        image = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
        if (image == NULL || edge_read_copy(session, physical, image, PAGE_TYPE_GRAPH_ADJ_DATA) != OG_SUCCESS) {
            CM_RESTORE_STACK(session->stack);
            return OG_ERROR;
        }
        header = (graph_adj_data_page_header_t *)(image + PAGE_HEAD_SIZE + sizeof(graph_page_identity_t));
        next = header->next_page.logical_page_no;
        for (i = 0; i < header->slot_count && copied < 16; i++) {
            const graph_adj_slot_t *slot = (const graph_adj_slot_t *)(image +
                graph_data_itl_limit(DEFAULT_PAGE_SIZE(session)) - (uint32)(i + 1u) * sizeof(graph_adj_slot_t));
            graph_adj_entry_base_t item;
            edge_put_t put;
            uint16 shard = 0;
            uint8 raw[32];

            if ((slot->flags & 0x01u) == 0 || (slot->flags & 0x02u) != 0 || (slot->flags & 0x08u) != 0 ||
                slot->entry_length < sizeof(item) || slot->entry_length > sizeof(raw)) {
                continue;
            }
            memcpy(raw, image + slot->entry_offset, slot->entry_length);
            memcpy(&item, raw, sizeof(item));
            memset(&put, 0, sizeof(put));
            put.entry_size = slot->entry_length;
            put.payload_len = (uint16)(slot->entry_length - GRAPH_ENTRY_SIZE_16);
            if (put.payload_len > 0) {
                memcpy(put.payload, raw + GRAPH_ENTRY_SIZE_16, put.payload_len);
            }
            CM_RESTORE_STACK(session->stack);
            if (graph_shard_of(item.neighbor_vid, migration->new_shard_count, &shard) != 0 ||
                edge_mark_old_copied(session, &data_seg, migration->old_root.logical_page_no, item.eid) != OG_SUCCESS ||
                edge_data_append_chain(session, &data_seg, owner, direction, edge_type, schema, version,
                    shards[shard].root_locator.logical_page_no, item.neighbor_vid, item.eid,
                    put.entry_size > GRAPH_ENTRY_SIZE_16 ? &put : NULL) != OG_SUCCESS) {
                return OG_ERROR;
            }
            copied++;
            CM_SAVE_STACK(session->stack);
            image = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
            if (image == NULL || edge_read_copy(session, physical, image, PAGE_TYPE_GRAPH_ADJ_DATA) != OG_SUCCESS) {
                CM_RESTORE_STACK(session->stack);
                return OG_ERROR;
            }
            header = (graph_adj_data_page_header_t *)(image + PAGE_HEAD_SIZE + sizeof(graph_page_identity_t));
        }
        logical = next;
        CM_RESTORE_STACK(session->stack);
    }
    return OG_SUCCESS;
}

static status_t edge_switch_migration(knl_session_t *session, graph_ddl_def_t *def, graph_vid_t owner, uint8 direction,
    uint32 edge_type, const graph_vertex_slot_0_t *vertex, const graph_adj_migration_t *migration)
{
    graph_adj_descriptor_t desc = direction == GRAPH_ADJ_DIR_IN ? vertex->in_adj : vertex->out_adj;
    graph_vid_fields_t fields;
    graph_disk_seg_t dir_seg;
    graph_adj_dir_entry_t entry;
    uint32 version = 0;
    uint32 dir_logical = 0;
    page_id_t dir_page;
    uint16 dir_slot = 0;
    uint8 *before = NULL;
    uint8 *after = NULL;
    page_id_t vertex_page;
    uint16 vertex_slot = 0;
    uint16 generation = 0;
    graph_vertex_slot_0_t slot;

    OG_RETURN_IFERR(graph_decode_vid(owner, &fields));
    OG_RETURN_IFERR(edge_open(session, def, fields.virtual_partition_id, GRAPH_SEG_ADJ_DIRECTORY, &dir_seg));
    OG_RETURN_IFERR(edge_find_dir_entry(session, &dir_seg, owner, direction, edge_type, desc.root.logical_page_no,
        &dir_logical, &dir_page, &dir_slot, &entry, &version));
    if ((entry.flags & GRAPH_DIR_FLAG_MIGRATING) == 0) {
        return OG_SUCCESS;
    }
    {
        graph_adj_locator_t migration_root = entry.root_locator;
        entry.flags = (uint32)(entry.flags & ~GRAPH_DIR_FLAG_MIGRATING);
        entry.root_locator = migration->new_root;
        entry.shard_count = migration->new_shard_count;
        entry.shard_policy = migration->new_shard_policy;
        CM_SAVE_STACK(session->stack);
        before = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
        after = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
        if (before == NULL || after == NULL ||
            edge_read_copy(session, dir_page, before, PAGE_TYPE_GRAPH_ADJ_DIR) != OG_SUCCESS) {
            CM_RESTORE_STACK(session->stack);
            return OG_ERROR;
        }
        memcpy(after, before, DEFAULT_PAGE_SIZE(session));
        if (graph_excl_write_dir(after, DEFAULT_PAGE_SIZE(session), dir_slot, &entry) != OG_SUCCESS ||
            edge_publish(session, dir_page, before, after) != OG_SUCCESS) {
            CM_RESTORE_STACK(session->stack);
            return OG_ERROR;
        }
        CM_RESTORE_STACK(session->stack);
        OG_RETURN_IFERR(edge_mark_migration_deleted(session, &dir_seg, &migration_root));
        {
            graph_shard_wait_t *wait = edge_shard_wait(owner, direction, edge_type, 1);
            if (wait != NULL) {
                wait->switch_scn = DB_CURR_SCN(session);
            }
        }
        OG_RETURN_IFERR(edge_load_vertex(session, def, owner, &vertex_page, &vertex_slot, &slot, &generation));
        OG_LOG_RUN_INF("GRAPH_SHARD_SWITCH owner=%llu dir=%u shards=%u", (unsigned long long)owner, (uint32)direction,
            (uint32)migration->new_shard_count);
        {
            uint32 logical = desc.root.logical_page_no;
            uint32 steps = 0;
            uint32 dir_entries = 0;
            while (logical != 0xFFFFFFFFU && steps < GRAPH_EXCL_CHAIN_CAP) {
                page_id_t physical;
                uint8 level = 0;
                uint8 *image = NULL;
                graph_adj_dir_page_header_t *header = NULL;
                uint16 i;

                steps++;
                OG_RETURN_IFERR(graph_resolve_page(&dir_seg, logical, &physical, &level));
                CM_SAVE_STACK(session->stack);
                image = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
                if (image == NULL || edge_read_copy(session, physical, image, PAGE_TYPE_GRAPH_ADJ_DIR) != OG_SUCCESS) {
                    CM_RESTORE_STACK(session->stack);
                    return OG_ERROR;
                }
                header = (graph_adj_dir_page_header_t *)(image + PAGE_HEAD_SIZE + sizeof(graph_page_identity_t));
                for (i = 0; i < header->object_count; i++) {
                    uint16 limit = (uint16)(DEFAULT_PAGE_SIZE(session) - 8 -
                        (uint32)GRAPH_EXCL_ITL_CAPACITY * 24);
                    graph_adj_object_slot_t *obj = (graph_adj_object_slot_t *)(image + limit -
                        (uint32)(i + 1u) * sizeof(graph_adj_object_slot_t));
                    if ((obj->flags & 0x02u) == 0 && (obj->flags >> 4) == GRAPH_OBJ_KIND_DIR_ENTRY) {
                        dir_entries++;
                    }
                }
                logical = header->next_page.logical_page_no;
                CM_RESTORE_STACK(session->stack);
            }
            if (dir_entries <= 1) {
                return edge_store_descriptor(session, vertex_page, vertex_slot, direction, GRAPH_ADJ_MODE_SHARDED,
                    desc.root);
            }
        }
        return OG_SUCCESS;
    }
    return OG_SUCCESS;
}

static uint64 edge_min_snapshot(knl_session_t *session)
{
    return KNL_GET_SCN(&session->kernel->min_scn);
}

static status_t edge_mark_migration_deleted(knl_session_t *session, graph_disk_seg_t *dir_seg,
    const graph_adj_locator_t *root)
{
    page_id_t physical;
    uint8 level = 0;
    uint8 *before = NULL;
    uint8 *after = NULL;
    graph_adj_dir_page_header_t *header = NULL;
    graph_adj_object_slot_t *slot = NULL;
    uint16 limit;

    OG_RETURN_IFERR(graph_resolve_page(dir_seg, root->logical_page_no, &physical, &level));
    CM_SAVE_STACK(session->stack);
    before = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
    after = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
    if (before == NULL || after == NULL ||
        edge_read_copy(session, physical, before, PAGE_TYPE_GRAPH_ADJ_DIR) != OG_SUCCESS) {
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    memcpy(after, before, DEFAULT_PAGE_SIZE(session));
    header = (graph_adj_dir_page_header_t *)(after + PAGE_HEAD_SIZE + sizeof(graph_page_identity_t));
    limit = (uint16)(DEFAULT_PAGE_SIZE(session) - GRAPH_PAGE_TAIL_SIZE -
        (uint32)GRAPH_EXCL_ITL_CAPACITY * GRAPH_PCR_ITL_SIZE);
    if (root->object_slot >= header->object_count) {
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    slot = (graph_adj_object_slot_t *)(after + limit - (uint32)(root->object_slot + 1u) * sizeof(graph_adj_object_slot_t));
    if ((slot->flags & GRAPH_OBJ_ST_DELETED) == 0) {
        slot->flags = (uint8)(slot->flags | GRAPH_OBJ_ST_DELETED);
        if (header->live_object_count > 0) {
            header->live_object_count--;
        }
    }
    if (edge_publish(session, physical, before, after) != OG_SUCCESS) {
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    CM_RESTORE_STACK(session->stack);
    return OG_SUCCESS;
}

static status_t edge_retire_old_chain(knl_session_t *session, graph_disk_seg_t *data_seg, uint32 first)
{
    uint32 logical = first;
    uint32 steps = 0;

    while (logical != 0xFFFFFFFFU && steps < GRAPH_EXCL_CHAIN_CAP) {
        page_id_t physical;
        uint8 level = 0;
        uint8 *before = NULL;
        uint8 *after = NULL;
        graph_adj_data_page_header_t *header = NULL;
        uint32 next;

        steps++;
        OG_RETURN_IFERR(graph_resolve_page(data_seg, logical, &physical, &level));
        CM_SAVE_STACK(session->stack);
        before = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
        after = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
        if (before == NULL || after == NULL ||
            edge_read_copy(session, physical, before, PAGE_TYPE_GRAPH_ADJ_DATA) != OG_SUCCESS) {
            CM_RESTORE_STACK(session->stack);
            return OG_ERROR;
        }
        memcpy(after, before, DEFAULT_PAGE_SIZE(session));
        header = (graph_adj_data_page_header_t *)(after + PAGE_HEAD_SIZE + sizeof(graph_page_identity_t));
        next = header->next_page.logical_page_no;
        header->flags |= 0x80000000u;
        header->live_count = 0;
        if (edge_publish(session, physical, before, after) != OG_SUCCESS) {
            CM_RESTORE_STACK(session->stack);
            return OG_ERROR;
        }
        CM_RESTORE_STACK(session->stack);
        logical = next;
    }
    return OG_SUCCESS;
}

static status_t edge_reclaim_switched(knl_session_t *session, graph_ddl_def_t *def, graph_vid_t owner, uint8 direction,
    uint32 edge_type, const graph_vertex_slot_0_t *vertex)
{
    graph_adj_descriptor_t desc = direction == GRAPH_ADJ_DIR_IN ? vertex->in_adj : vertex->out_adj;
    graph_vid_fields_t fields;
    graph_disk_seg_t dir_seg;
    graph_disk_seg_t data_seg;
    uint32 logical = desc.root.logical_page_no;
    uint32 steps = 0;
    uint64 min_snapshot = edge_min_snapshot(session);

    OG_RETURN_IFERR(graph_decode_vid(owner, &fields));
    OG_RETURN_IFERR(edge_open(session, def, fields.virtual_partition_id, GRAPH_SEG_ADJ_DIRECTORY, &dir_seg));
    while (logical != 0xFFFFFFFFU && steps < GRAPH_EXCL_CHAIN_CAP) {
        page_id_t physical;
        uint8 level = 0;
        uint8 *image = NULL;
        graph_adj_dir_page_header_t *header = NULL;
        uint16 i;
        uint16 limit;

        steps++;
        OG_RETURN_IFERR(graph_resolve_page(&dir_seg, logical, &physical, &level));
        CM_SAVE_STACK(session->stack);
        image = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
        if (image == NULL || edge_read_copy(session, physical, image, PAGE_TYPE_GRAPH_ADJ_DIR) != OG_SUCCESS) {
            CM_RESTORE_STACK(session->stack);
            return OG_ERROR;
        }
        header = (graph_adj_dir_page_header_t *)(image + PAGE_HEAD_SIZE + sizeof(graph_page_identity_t));
        limit = (uint16)(DEFAULT_PAGE_SIZE(session) - GRAPH_PAGE_TAIL_SIZE -
            (uint32)GRAPH_EXCL_ITL_CAPACITY * GRAPH_PCR_ITL_SIZE);
        for (i = 0; i < header->object_count; i++) {
            graph_adj_object_slot_t *slot = (graph_adj_object_slot_t *)(image + limit -
                (uint32)(i + 1u) * sizeof(graph_adj_object_slot_t));
            graph_adj_migration_t migration;
            graph_adj_dir_entry_t entry;
            uint32 dir_logical = 0;
            page_id_t dir_page;
            uint16 dir_slot = 0;
            uint32 version = 0;
            uint64 switch_scn = 0;

            if ((slot->flags & GRAPH_OBJ_ST_DELETED) == 0 || (uint8)(slot->flags >> 4) != GRAPH_OBJ_KIND_MIGRATION ||
                slot->object_length < sizeof(migration)) {
                continue;
            }
            memcpy(&migration, image + slot->object_offset, sizeof(migration));
            if (migration.edge_type_id != edge_type) {
                continue;
            }
            CM_RESTORE_STACK(session->stack);
            if (edge_find_dir_entry(session, &dir_seg, owner, direction, edge_type, desc.root.logical_page_no,
                &dir_logical, &dir_page, &dir_slot, &entry, &version) != OG_SUCCESS) {
                cm_reset_error();
                return OG_SUCCESS;
            }
            if ((entry.flags & GRAPH_DIR_FLAG_MIGRATING) != 0) {
                return OG_SUCCESS;
            }
            {
                graph_shard_wait_t *wait = edge_shard_wait(owner, direction, edge_type, 0);
                switch_scn = wait == NULL ? 0 : wait->switch_scn;
            }
            if (switch_scn != 0 && min_snapshot <= switch_scn) {
                return OG_SUCCESS;
            }
            OG_RETURN_IFERR(edge_open(session, def, fields.virtual_partition_id, GRAPH_SEG_ADJ_DATA, &data_seg));
            {
                page_id_t old_page;
                uint8 old_level = 0;
                uint8 *old_image = NULL;
                graph_adj_data_page_header_t *old_header = NULL;
                if (graph_resolve_page(&data_seg, migration.old_root.logical_page_no, &old_page, &old_level) !=
                    OG_SUCCESS) {
                    return OG_ERROR;
                }
                CM_SAVE_STACK(session->stack);
                old_image = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
                if (old_image == NULL ||
                    edge_read_copy(session, old_page, old_image, PAGE_TYPE_GRAPH_ADJ_DATA) != OG_SUCCESS) {
                    CM_RESTORE_STACK(session->stack);
                    return OG_ERROR;
                }
                old_header = (graph_adj_data_page_header_t *)(old_image + PAGE_HEAD_SIZE + sizeof(graph_page_identity_t));
                if ((old_header->flags & 0x80000000u) != 0) {
                    CM_RESTORE_STACK(session->stack);
                    return OG_SUCCESS;
                }
                CM_RESTORE_STACK(session->stack);
            }
            OG_LOG_RUN_INF("GRAPH_SHARD_RECLAIM owner=%llu dir=%u old=%u", (unsigned long long)owner, (uint32)direction,
                migration.old_root.logical_page_no);
            return edge_retire_old_chain(session, &data_seg, migration.old_root.logical_page_no);
        }
        logical = header->next_page.logical_page_no;
        CM_RESTORE_STACK(session->stack);
    }
    return OG_SUCCESS;
}

static status_t edge_drive_migration(knl_session_t *session, graph_ddl_def_t *def, graph_vid_t owner, uint8 direction,
    uint32 edge_type, uint16 schema, const graph_vertex_slot_0_t *vertex)
{
    graph_adj_descriptor_t desc = direction == GRAPH_ADJ_DIR_IN ? vertex->in_adj : vertex->out_adj;
    graph_vid_fields_t fields;
    graph_disk_seg_t dir_seg;
    graph_disk_seg_t data_seg;
    graph_adj_dir_entry_t entry;
    graph_adj_migration_t migration;
    uint32 version = 0;
    uint32 dir_logical = 0;
    page_id_t dir_page;
    uint16 dir_slot = 0;
    uint8 mode = edge_mode_of(vertex, direction);

    if (mode != GRAPH_ADJ_MODE_EXTERNAL && mode != GRAPH_ADJ_MODE_SHARDED) {
        return OG_SUCCESS;
    }
    OG_RETURN_IFERR(graph_decode_vid(owner, &fields));
    OG_RETURN_IFERR(edge_open_mode(session, def, fields.virtual_partition_id, GRAPH_SEG_ADJ_DIRECTORY, &dir_seg, 0));
    if (edge_find_dir_entry(session, &dir_seg, owner, direction, edge_type, desc.root.logical_page_no, &dir_logical,
        &dir_page, &dir_slot, &entry, &version) != OG_SUCCESS) {
        cm_reset_error();
        return OG_SUCCESS;
    }
    if ((entry.flags & GRAPH_DIR_FLAG_MIGRATING) == 0) {
        return edge_reclaim_switched(session, def, owner, direction, edge_type, vertex);
    }
    OG_RETURN_IFERR(edge_read_migration(session, &dir_seg, &entry.root_locator, &migration));
    OG_RETURN_IFERR(edge_copy_batch(session, def, owner, direction, edge_type, schema, version, &migration));
    OG_RETURN_IFERR(edge_open_mode(session, def, fields.virtual_partition_id, GRAPH_SEG_ADJ_DATA, &data_seg, 0));
    if (!edge_chain_copy_ready(session, &data_seg, migration.old_root.logical_page_no)) {
        return OG_SUCCESS;
    }
    {
        graph_shard_wait_t *wait = edge_shard_wait(owner, direction, edge_type, 1);
        uint64 start_scn = wait == NULL ? 0 : wait->start_scn;
        if (wait != NULL && wait->start_scn == 0) {
            wait->start_scn = DB_CURR_SCN(session);
            return OG_SUCCESS;
        }
        if (start_scn != 0 && edge_min_snapshot(session) <= start_scn) {
            return OG_SUCCESS;
        }
    }
    return edge_switch_migration(session, def, owner, direction, edge_type, vertex, &migration);
}

static status_t edge_scan_shards(knl_session_t *session, graph_ddl_def_t *def, graph_vid_t owner, uint8 direction,
    uint32 edge_type, uint16 schema, uint32 version, graph_disk_seg_t *dir_seg, const graph_adj_locator_t *root,
    uint16 shard_count, uint64 query_scn, graph_adj_hit_t *hits, uint32 cap, uint32 *count)
{
    graph_adj_shard_entry_t shards[256];
    uint16 i;
    uint32 total = 0;

    if (shard_count < 2 || shard_count > 256) {
        return OG_ERROR;
    }
    {
        page_id_t shard_page;
        uint8 shard_level = 0;
        uint8 *shard_image = NULL;
        OG_RETURN_IFERR(graph_resolve_page(dir_seg, root->logical_page_no, &shard_page, &shard_level));
        CM_SAVE_STACK(session->stack);
        shard_image = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
        if (shard_image == NULL ||
            graph_read_cr_image(session, shard_page, query_scn, shard_image, PAGE_TYPE_GRAPH_ADJ_DIR) != OG_SUCCESS ||
            graph_excl_read_object(shard_image, DEFAULT_PAGE_SIZE(session), root->object_slot, GRAPH_OBJ_KIND_SHARD_ARRAY,
                (uint8 *)shards, (uint16)(shard_count * sizeof(*shards))) != OG_SUCCESS) {
            CM_RESTORE_STACK(session->stack);
            return OG_ERROR;
        }
        CM_RESTORE_STACK(session->stack);
    }
    OG_LOG_RUN_INF("GRAPH_SHARD_OPEN owner=%llu shards=%u", (unsigned long long)owner, (uint32)shard_count);
    for (i = 0; i < shard_count; i++) {
        uint32 one = 0;
        if (edge_scan_data_chain(session, def, owner, direction, edge_type, schema, version,
            shards[i].root_locator.logical_page_no, query_scn, hits + total, cap - total, &one) != OG_SUCCESS) {
            return OG_ERROR;
        }
        total += one;
    }
    *count = total;
    return OG_SUCCESS;
}

static status_t edge_attach_external(knl_session_t *session, graph_ddl_def_t *def, graph_disk_seg_t *dir_seg,
    graph_vid_t owner, uint8 direction, uint32 edge_type, uint16 schema, graph_vid_t neighbor, graph_eid_t eid,
    const graph_vertex_slot_0_t *vertex, const edge_put_t *put)
{
    graph_adj_descriptor_t desc = direction == GRAPH_ADJ_DIR_IN ? vertex->in_adj : vertex->out_adj;
    graph_disk_seg_t data_seg;
    graph_vid_fields_t fields;
    uint32 logical = desc.root.logical_page_no;
    uint32 version = 0;
    uint32 steps = 0;
    uint32 seen[GRAPH_EXCL_CHAIN_CAP];
    uint32 list_count = 0;
    graph_adj_entry_base_t list_entries[GRAPH_PACKED_MAX_ENTRIES + 1];
    int opened_data = 0;

    OG_RETURN_IFERR(graph_decode_vid(owner, &fields));
    while (logical != 0xFFFFFFFFU && steps < GRAPH_EXCL_CHAIN_CAP) {
        page_id_t physical;
        uint8 level = 0;
        uint8 *before = NULL;
        uint8 *after = NULL;
        graph_adj_dir_page_header_t *header = NULL;
        graph_adj_dir_entry_t entry;
        uint16 dir_slot = 0;
        status_t found;
        uint32 i;

        for (i = 0; i < steps; i++) {
            if (seen[i] == logical) {
                OG_THROW_ERROR(ERR_INVALID_PARAMETER, "adjacency page");
                return OG_ERROR;
            }
        }
        seen[steps++] = logical;
        OG_RETURN_IFERR(edge_map(dir_seg, logical, &physical));
        CM_SAVE_STACK(session->stack);
        before = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
        after = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
        if (before == NULL || after == NULL ||
            edge_read_copy(session, physical, before, PAGE_TYPE_GRAPH_ADJ_DIR) != OG_SUCCESS) {
            CM_RESTORE_STACK(session->stack);
            return OG_ERROR;
        }
        header = (graph_adj_dir_page_header_t *)(before + PAGE_HEAD_SIZE + sizeof(graph_page_identity_t));
        if (header->owner_vid != owner || header->direction != direction ||
            (header->flags & GRAPH_ADJ_F_EXTERNAL) == 0) {
            CM_RESTORE_STACK(session->stack);
            OG_THROW_ERROR(ERR_INVALID_PARAMETER, "adjacency page");
            return OG_ERROR;
        }
        if (version == 0) {
            version = header->directory_version;
        } else if (header->directory_version != version) {
            CM_RESTORE_STACK(session->stack);
            OG_THROW_ERROR(ERR_INVALID_PARAMETER, "adjacency page");
            return OG_ERROR;
        }
        found = graph_excl_find_type(before, DEFAULT_PAGE_SIZE(session), owner, direction, version, edge_type,
            &dir_slot, &entry);
        if (found == OG_SUCCESS) {
            uint8 kind_slot_flags;
            graph_adj_object_slot_t *target = NULL;
            uint16 limit = (uint16)(DEFAULT_PAGE_SIZE(session) - GRAPH_PAGE_TAIL_SIZE -
                (uint32)GRAPH_EXCL_ITL_CAPACITY * GRAPH_PCR_ITL_SIZE);
            uint32 at = (uint32)limit - (uint32)(entry.root_locator.object_slot + 1u) *
                sizeof(graph_adj_object_slot_t);

            if ((entry.flags & GRAPH_DIR_FLAG_MIGRATING) != 0 || entry.shard_count > 1 ||
                entry.root_locator.object_slot == GRAPH_LOCATOR_DATA_PAGE) {
                graph_adj_migration_t migration;
                uint32 first = entry.root_locator.logical_page_no;
                int migrating = (entry.flags & GRAPH_DIR_FLAG_MIGRATING) != 0;

                CM_RESTORE_STACK(session->stack);
                if (!opened_data) {
                    OG_RETURN_IFERR(edge_open(session, def, fields.virtual_partition_id, GRAPH_SEG_ADJ_DATA,
                        &data_seg));
                    opened_data = 1;
                }
                if (migrating) {
                    OG_RETURN_IFERR(edge_read_migration(session, dir_seg, &entry.root_locator, &migration));
                    first = migration.old_root.logical_page_no;
                } else if (entry.shard_count > 1) {
                    graph_adj_shard_entry_t shards[256];
                    uint16 shard = 0;
                    if (entry.shard_count > 256 || graph_shard_of(neighbor, entry.shard_count, &shard) != 0) {
                        return OG_ERROR;
                    }
                    OG_RETURN_IFERR(edge_read_shards(session, dir_seg, &entry.root_locator, entry.shard_count, shards));
                    first = shards[shard].root_locator.logical_page_no;
                } else if (!graph_excl_locator_ok(GRAPH_OBJ_KIND_DIR_ENTRY, entry.shard_count,
                    entry.root_locator.object_slot)) {
                    OG_THROW_ERROR(ERR_INVALID_PARAMETER, "adjacency kind");
                    return OG_ERROR;
                }
                OG_RETURN_IFERR(edge_data_append_chain(session, &data_seg, owner, direction, edge_type, schema, version,
                    first, neighbor, eid, put));
                if (migrating) {
                    return edge_dual_write(session, def, owner, direction, edge_type, schema, version, &migration,
                        neighbor, eid, put);
                }
                return OG_SUCCESS;
            }
            if (entry.shard_count != 1 || entry.root_locator.logical_page_no != logical ||
                at + sizeof(*target) > DEFAULT_PAGE_SIZE(session)) {
                CM_RESTORE_STACK(session->stack);
                OG_THROW_ERROR(ERR_INVALID_PARAMETER, "adjacency kind");
                return OG_ERROR;
            }
            target = (graph_adj_object_slot_t *)(before + at);
            kind_slot_flags = target->flags;
            if ((kind_slot_flags >> 4) == GRAPH_OBJ_KIND_SHARD_ARRAY ||
                (kind_slot_flags >> 4) == GRAPH_OBJ_KIND_MIGRATION) {
                CM_RESTORE_STACK(session->stack);
                OG_THROW_ERROR(ERR_CAPABILITY_NOT_SUPPORT, "adjacency mode");
                return OG_ERROR;
            }
            if ((kind_slot_flags >> 4) != GRAPH_OBJ_KIND_TYPE_LIST) {
                CM_RESTORE_STACK(session->stack);
                OG_THROW_ERROR(ERR_INVALID_PARAMETER, "adjacency kind");
                return OG_ERROR;
            }
            {
                uint32 n;
                memcpy(after, before, DEFAULT_PAGE_SIZE(session));
                if (graph_excl_list_read(before, DEFAULT_PAGE_SIZE(session), entry.root_locator.object_slot, 0, NULL,
                    NULL, &list_count) != OG_SUCCESS || list_count > GRAPH_PACKED_MAX_ENTRIES) {
                    CM_RESTORE_STACK(session->stack);
                    OG_THROW_ERROR(ERR_INVALID_PARAMETER, "adjacency kind");
                    return OG_ERROR;
                }
                for (n = 0; n < list_count; n++) {
                    if (graph_excl_list_read(before, DEFAULT_PAGE_SIZE(session), entry.root_locator.object_slot, n,
                        &list_entries[n].neighbor_vid, &list_entries[n].eid, &list_count) != OG_SUCCESS) {
                        CM_RESTORE_STACK(session->stack);
                        return OG_ERROR;
                    }
                }
                if (list_count < GRAPH_PACKED_MAX_ENTRIES) {
                    uint16 new_slot = 0;
                    graph_adj_object_slot_t *old_slot = (graph_adj_object_slot_t *)(after + at);
                    graph_adj_object_slot_t *dir_obj = NULL;
                    uint32 dir_at = (uint32)limit - (uint32)(dir_slot + 1u) * sizeof(graph_adj_object_slot_t);

                    list_entries[list_count].neighbor_vid = neighbor;
                    list_entries[list_count].eid = eid;
                    list_count++;
                    if (graph_excl_put_list(after, DEFAULT_PAGE_SIZE(session), edge_type, schema, list_entries,
                        list_count, &new_slot) == OG_SUCCESS) {
                        old_slot->flags = (uint8)(old_slot->flags | GRAPH_OBJ_ST_DELETED);
                        dir_obj = (graph_adj_object_slot_t *)(after + dir_at);
                        entry.root_locator.object_slot = new_slot;
                        entry.edge_count = list_count;
                        memcpy(after + dir_obj->object_offset, &entry, sizeof(entry));
                        header = (graph_adj_dir_page_header_t *)(after + PAGE_HEAD_SIZE + sizeof(graph_page_identity_t));
                        if (header->live_object_count > 0) {
                            header->live_object_count--;
                        }
                        header->live_object_count++;
                        found = edge_publish(session, physical, before, after);
                        CM_RESTORE_STACK(session->stack);
                        return found;
                    }
                    list_count--;
                }
            }
            CM_RESTORE_STACK(session->stack);
            {
                uint32 data_logical = 0;
                page_id_t data_page;
                uint8 *data = NULL;
                graph_page_identity_t identity;
                uint32 n;

                OG_RETURN_IFERR(edge_open(session, def, fields.virtual_partition_id, GRAPH_SEG_ADJ_DATA, &data_seg));
                OG_RETURN_IFERR(edge_bump_logical(&data_seg, &data_logical));
                OG_RETURN_IFERR(edge_map(&data_seg, data_logical, &data_page));
                CM_SAVE_STACK(session->stack);
                before = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
                after = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
                data = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
                if (before == NULL || after == NULL || data == NULL ||
                    edge_read_copy(session, physical, before, PAGE_TYPE_GRAPH_ADJ_DIR) != OG_SUCCESS) {
                    CM_RESTORE_STACK(session->stack);
                    return OG_ERROR;
                }
                memcpy(after, before, DEFAULT_PAGE_SIZE(session));
                edge_fill_identity(&identity, &data_seg, data_logical);
                identity.segment_kind = GRAPH_SEG_ADJ_DATA;
                if (graph_data_format(data, DEFAULT_PAGE_SIZE(session), owner, direction, edge_type, schema, version,
                    &identity) != OG_SUCCESS) {
                    CM_RESTORE_STACK(session->stack);
                    return OG_ERROR;
                }
                for (n = 0; n < list_count; n++) {
                    if (graph_data_append(data, DEFAULT_PAGE_SIZE(session), list_entries[n].neighbor_vid,
                        list_entries[n].eid) != OG_SUCCESS) {
                        CM_RESTORE_STACK(session->stack);
                        return OG_ERROR;
                    }
                }
                if (graph_data_append(data, DEFAULT_PAGE_SIZE(session), neighbor, eid) != OG_SUCCESS) {
                    CM_RESTORE_STACK(session->stack);
                    return OG_ERROR;
                }
                {
                    uint16 limit2 = (uint16)(DEFAULT_PAGE_SIZE(session) - GRAPH_PAGE_TAIL_SIZE -
                        (uint32)GRAPH_EXCL_ITL_CAPACITY * GRAPH_PCR_ITL_SIZE);
                    uint32 list_at = (uint32)limit2 - (uint32)(entry.root_locator.object_slot + 1u) *
                        sizeof(graph_adj_object_slot_t);
                    uint32 dir_at = (uint32)limit2 - (uint32)(dir_slot + 1u) * sizeof(graph_adj_object_slot_t);
                    graph_adj_object_slot_t *list_slot = (graph_adj_object_slot_t *)(after + list_at);
                    graph_adj_object_slot_t *dir_obj = (graph_adj_object_slot_t *)(after + dir_at);

                    list_slot->flags = (uint8)(list_slot->flags | GRAPH_OBJ_ST_DELETED);
                    entry.root_locator.logical_page_no = data_logical;
                    entry.root_locator.object_slot = GRAPH_LOCATOR_DATA_PAGE;
                    entry.edge_count = list_count + 1;
                    memcpy(after + dir_obj->object_offset, &entry, sizeof(entry));
                }
                if (edge_format_then_publish(&data_seg, data_logical, data_page, PAGE_TYPE_GRAPH_ADJ_DATA, data,
                    (uint32)(sizeof(graph_page_identity_t) + sizeof(graph_adj_data_page_header_t))) != OG_SUCCESS ||
                    edge_publish(session, physical, before, after) != OG_SUCCESS) {
                    CM_RESTORE_STACK(session->stack);
                    return OG_ERROR;
                }
                CM_RESTORE_STACK(session->stack);
                return OG_SUCCESS;
            }
        }
        if (found != OG_EAGAIN) {
            CM_RESTORE_STACK(session->stack);
            OG_THROW_ERROR(ERR_INVALID_PARAMETER, "adjacency kind");
            return OG_ERROR;
        }
        if (header->next_page.logical_page_no != 0xFFFFFFFFU) {
            logical = header->next_page.logical_page_no;
            CM_RESTORE_STACK(session->stack);
            continue;
        }
        {
            graph_adj_entry_base_t one;
            graph_adj_dir_entry_t added;
            uint16 new_dir = 0;
            uint16 new_list = 0;

            memcpy(after, before, DEFAULT_PAGE_SIZE(session));
            one.neighbor_vid = neighbor;
            one.eid = eid;
            memset(&added, 0, sizeof(added));
            added.edge_type_id = edge_type;
            added.direction = direction;
            added.entry_format = GRAPH_ENTRY_FORMAT_16;
            added.shard_count = 1;
            added.edge_count = 1;
            added.schema_layout_id = schema;
            if (graph_excl_put_dir(after, DEFAULT_PAGE_SIZE(session), &added, &new_dir) == OG_SUCCESS &&
                graph_excl_put_list(after, DEFAULT_PAGE_SIZE(session), edge_type, schema, &one, 1, &new_list) ==
                OG_SUCCESS) {
                uint16 limit = (uint16)(DEFAULT_PAGE_SIZE(session) - GRAPH_PAGE_TAIL_SIZE -
                    (uint32)GRAPH_EXCL_ITL_CAPACITY * GRAPH_PCR_ITL_SIZE);
                uint32 dir_at = (uint32)limit - (uint32)(new_dir + 1u) * sizeof(graph_adj_object_slot_t);
                graph_adj_object_slot_t *dir_obj = (graph_adj_object_slot_t *)(after + dir_at);

                added.root_locator.logical_page_no = logical;
                added.root_locator.object_slot = new_list;
                added.root_locator.generation = 1;
                memcpy(after + dir_obj->object_offset, &added, sizeof(added));
                found = edge_publish(session, physical, before, after);
                CM_RESTORE_STACK(session->stack);
                return found;
            }
            CM_RESTORE_STACK(session->stack);
            {
                uint32 next_logical = 0;
                page_id_t next_page;
                uint8 *fresh = NULL;
                graph_page_identity_t identity;

                OG_RETURN_IFERR(edge_bump_logical(dir_seg, &next_logical));
                OG_RETURN_IFERR(edge_map(dir_seg, next_logical, &next_page));
                CM_SAVE_STACK(session->stack);
                before = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
                after = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
                fresh = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
                if (before == NULL || after == NULL || fresh == NULL ||
                    edge_read_copy(session, physical, before, PAGE_TYPE_GRAPH_ADJ_DIR) != OG_SUCCESS) {
                    CM_RESTORE_STACK(session->stack);
                    return OG_ERROR;
                }
                memcpy(after, before, DEFAULT_PAGE_SIZE(session));
                edge_fill_identity(&identity, dir_seg, next_logical);
                identity.segment_kind = GRAPH_SEG_ADJ_DIRECTORY;
                if (graph_excl_format(fresh, DEFAULT_PAGE_SIZE(session), owner, direction, version, &identity) !=
                    OG_SUCCESS) {
                    CM_RESTORE_STACK(session->stack);
                    return OG_ERROR;
                }
                one.neighbor_vid = neighbor;
                one.eid = eid;
                memset(&added, 0, sizeof(added));
                added.edge_type_id = edge_type;
                added.direction = direction;
                added.shard_count = 1;
                added.edge_count = 1;
                added.schema_layout_id = schema;
                if (graph_excl_put_dir(fresh, DEFAULT_PAGE_SIZE(session), &added, &new_dir) != OG_SUCCESS ||
                    graph_excl_put_list(fresh, DEFAULT_PAGE_SIZE(session), edge_type, schema, &one, 1, &new_list) !=
                    OG_SUCCESS) {
                    CM_RESTORE_STACK(session->stack);
                    return OG_ERROR;
                }
                {
                    uint16 limit = (uint16)(DEFAULT_PAGE_SIZE(session) - GRAPH_PAGE_TAIL_SIZE -
                        (uint32)GRAPH_EXCL_ITL_CAPACITY * GRAPH_PCR_ITL_SIZE);
                    uint32 dir_at = (uint32)limit - (uint32)(new_dir + 1u) * sizeof(graph_adj_object_slot_t);
                    graph_adj_object_slot_t *dir_obj = (graph_adj_object_slot_t *)(fresh + dir_at);
                    graph_adj_dir_page_header_t *old_header = (graph_adj_dir_page_header_t *)(after + PAGE_HEAD_SIZE +
                        sizeof(graph_page_identity_t));

                    added.root_locator.logical_page_no = next_logical;
                    added.root_locator.object_slot = new_list;
                    added.root_locator.generation = 1;
                    memcpy(fresh + dir_obj->object_offset, &added, sizeof(added));
                    old_header->next_page.logical_page_no = next_logical;
                }
                if (edge_publish(session, physical, before, after) != OG_SUCCESS ||
                    edge_format_then_publish(dir_seg, next_logical, next_page, PAGE_TYPE_GRAPH_ADJ_DIR, fresh,
                        (uint32)(sizeof(graph_page_identity_t) + sizeof(graph_adj_dir_page_header_t))) !=
                    OG_SUCCESS) {
                    CM_RESTORE_STACK(session->stack);
                    return OG_ERROR;
                }
                CM_RESTORE_STACK(session->stack);
                return OG_SUCCESS;
            }
        }
    }
    OG_THROW_ERROR(ERR_INVALID_PARAMETER, "adjacency page");
    return OG_ERROR;
}

static status_t edge_attach(knl_session_t *session, graph_ddl_def_t *def, graph_disk_seg_t *seg, graph_vid_t owner,
    uint8 direction, uint32 edge_type, uint16 schema, graph_vid_t neighbor, graph_eid_t eid, page_id_t vertex_page,
    uint16 vertex_slot, graph_vertex_slot_0_t *vertex, const edge_put_t *put)
{
    uint8 mode = edge_mode_of(vertex, direction);
    uint32 logical = 0;
    uint32 old_logical = 0;
    page_id_t physical;
    page_id_t old_physical;
    uint16 object_slot = 0;
    uint16 generation = 1;
    uint16 owner_len = 0;
    uint8 owner_image[GRAPH_PACKED_MAX_BYTES];
    int relocating = 0;
    graph_adj_locator_t locator;
    int bucket;
    status_t status;
    graph_adj_dir_page_header_t *header = NULL;
    uint8 *image = NULL;

    if (mode == GRAPH_ADJ_MODE_DIRECT || mode == GRAPH_ADJ_MODE_MIGRATING) {
        OG_THROW_ERROR(ERR_CAPABILITY_NOT_SUPPORT, "adjacency mode");
        return OG_ERROR;
    }
    if (mode == GRAPH_ADJ_MODE_EXTERNAL || mode == GRAPH_ADJ_MODE_SHARDED) {
        status_t attached = edge_attach_external(session, def, seg, owner, direction, edge_type, schema, neighbor, eid,
            vertex, put);
        if (attached == OG_SUCCESS) {
            graph_vertex_slot_0_t fresh;
            page_id_t fresh_page;
            uint16 fresh_slot = 0;
            uint16 fresh_gen = 0;
                if (edge_load_vertex(session, def, owner, &fresh_page, &fresh_slot, &fresh, &fresh_gen) == OG_SUCCESS) {
                    (void)edge_start_migration(session, def, owner, direction, edge_type, schema, &fresh);
                }
        }
        return attached;
    }
    if (mode == GRAPH_ADJ_MODE_PACKED &&
        (direction == GRAPH_ADJ_DIR_IN ? vertex->in_adj.root.logical_page_no : vertex->out_adj.root.logical_page_no) !=
        0) {
        graph_adj_descriptor_t *desc = direction == GRAPH_ADJ_DIR_IN ? &vertex->in_adj : &vertex->out_adj;
        logical = desc->root.logical_page_no;
        OG_RETURN_IFERR(edge_map(seg, logical, &physical));
        {
            uint8 *probe = NULL;
            int promote = 0;
            CM_SAVE_STACK(session->stack);
            probe = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
            if (probe == NULL || edge_read_copy(session, physical, probe, PAGE_TYPE_GRAPH_ADJ_DIR) != OG_SUCCESS) {
                CM_RESTORE_STACK(session->stack);
                OG_THROW_ERROR(ERR_INVALID_PARAMETER, "packed adjacency");
                return OG_ERROR;
            }
            promote = graph_excl_should_promote(probe, DEFAULT_PAGE_SIZE(session), owner, edge_type);
            CM_RESTORE_STACK(session->stack);
            if (promote) {
                return edge_promote(session, def, seg, owner, direction, edge_type, schema, neighbor, eid, vertex_page,
                    vertex_slot, vertex, put);
            }
        }
        status = edge_mutate_shared(session, physical, owner, edge_type, schema, neighbor, eid, put, &object_slot,
            &generation);
        if (status == OG_SUCCESS) {
            return OG_SUCCESS;
        }
        if (status != OG_EAGAIN) {
            return status;
        }
        cm_reset_error();
        if (edge_export_owner(session, physical, owner, owner_image, &owner_len) != OG_SUCCESS) {
            OG_THROW_ERROR(ERR_INVALID_PARAMETER, "packed adjacency");
            return OG_ERROR;
        }
        old_logical = logical;
        old_physical = physical;
        relocating = 1;
    }
    for (bucket = 3; bucket >= 0; bucket--) {
        status = edge_pop_bucket(seg, 0, 0, bucket + (direction == GRAPH_ADJ_DIR_IN ? 4 : 0), &logical, &physical);
        if (status == OG_SUCCESS && (logical == 0 || (relocating && logical == old_logical))) {
            status = OG_ERROR;
        }
        if (status == OG_SUCCESS) {
            if (relocating) {
                status = edge_adopt_shared(session, physical, owner_image, owner_len, &object_slot, &generation);
                if (status == OG_SUCCESS) {
                    status = edge_mutate_shared(session, physical, owner, edge_type, schema, neighbor, eid, put,
                        &object_slot, &generation);
                }
            } else {
                status = edge_mutate_shared(session, physical, owner, edge_type, schema, neighbor, eid, put, &object_slot,
                    &generation);
            }
            if (status == OG_SUCCESS) {
                break;
            }
            if (relocating && status == OG_EAGAIN) {
                (void)edge_drop_owner(session, physical, owner);
            }
            if (status != OG_EAGAIN) {
                return status;
            }
        }
        cm_reset_error();
        status = OG_ERROR;
    }
    if (status != OG_SUCCESS) {
        OG_RETURN_IFERR(edge_bump_logical(seg, &logical));
        if (logical == 0) {
            OG_THROW_ERROR(ERR_INVALID_PARAMETER, "graph logical page");
            return OG_ERROR;
        }
        OG_RETURN_IFERR(edge_map(seg, logical, &physical));
        OG_RETURN_IFERR(edge_format_shared(seg, logical, physical, direction));
        if (relocating) {
            status = edge_adopt_shared(session, physical, owner_image, owner_len, &object_slot, &generation);
            if (status == OG_SUCCESS) {
                status = edge_mutate_shared(session, physical, owner, edge_type, schema, neighbor, eid, put, &object_slot,
                    &generation);
            }
        } else {
            status = edge_mutate_shared(session, physical, owner, edge_type, schema, neighbor, eid, put, &object_slot,
                &generation);
        }
        if (status != OG_SUCCESS) {
            return status;
        }
    }
    locator.logical_page_no = logical;
    locator.object_slot = object_slot;
    locator.generation = generation;
    OG_RETURN_IFERR(edge_store_descriptor(session, vertex_page, vertex_slot, direction, GRAPH_ADJ_MODE_PACKED,
        locator));
    if (relocating && edge_drop_owner(session, old_physical, owner) != OG_SUCCESS) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "packed adjacency");
        return OG_ERROR;
    }
    image = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
    if (image != NULL && edge_read_copy(session, physical, image, PAGE_TYPE_GRAPH_ADJ_DIR) == OG_SUCCESS) {
        header = (graph_adj_dir_page_header_t *)(image + PAGE_HEAD_SIZE + sizeof(graph_page_identity_t));
        bucket = graph_shared_free_bucket((uint32)header->free_end - header->free_begin, direction);
        if (bucket >= 0) {
            (void)edge_push_bucket(seg, 0, 0, bucket, logical, physical,
                (uint16)(GRAPH_ADJ_F_PACKED | GRAPH_ADJ_F_SHARED | GRAPH_ADJ_F_IN_FREE));
        }
    }
    if (image != NULL) {
        cm_pop(session->stack);
    }
    return OG_SUCCESS;
}

static status_t edge_open_table(knl_session_t *session, const char *schema, const char *table, knl_dictionary_t *dc)
{
    text_t owner;
    text_t name;
    char owner_buf[GRAPH_SCHEMA_LEN];
    char name_buf[GRAPH_NAME_LEN];

    edge_copy(owner_buf, sizeof(owner_buf), schema);
    edge_copy(name_buf, sizeof(name_buf), table);
    cm_str2text(owner_buf, &owner);
    cm_str2text(name_buf, &name);
    if (knl_open_dc(session, &owner, &name, dc) != OG_SUCCESS) {
        cm_reset_error();
        OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "graph table", table);
        return OG_ERROR;
    }
    return OG_SUCCESS;
}

static const char *edge_prop(const graph_ddl_def_t *def, const char *name)
{
    uint32 i;

    for (i = 0; i < def->prop_count; i++) {
        if (edge_eq(def->props[i].name, name)) {
            return def->props[i].value;
        }
    }
    return NULL;
}

static status_t edge_put_typed(row_assist_t *ra, knl_column_t *column, const char *value)
{
    if (value == NULL) {
        return row_put_null(ra);
    }
    if (column->datatype == OG_TYPE_BIGINT) {
        return row_put_int64(ra, (int64)strtoll(value, NULL, 10));
    }
    if (column->datatype == OG_TYPE_INTEGER || column->datatype == OG_TYPE_UINT32 ||
        column->datatype == OG_TYPE_SMALLINT || column->datatype == OG_TYPE_TINYINT) {
        return row_put_int32(ra, (int32)strtol(value, NULL, 10));
    }
    if (column->datatype == OG_TYPE_REAL) {
        return row_put_real(ra, strtod(value, NULL));
    }
    if (column->datatype == OG_TYPE_FLOAT) {
        float fv = (float)strtod(value, NULL);
        CM_CHECK_ROW_FREE(ra, sizeof(float));
        *(float *)CM_CURR_ROW_PTR(ra) = fv;
        ra->head->size += (uint16)sizeof(float);
        row_set_column_bits(ra, COL_BITS_4);
        ra->col_id++;
        return OG_SUCCESS;
    }
    if (column->datatype == OG_TYPE_TIMESTAMP || column->datatype == OG_TYPE_DATE) {
        int64 unix_us = 0;
        if (graph_inline_parse_time_us(value, &unix_us) != OG_SUCCESS) {
            return row_put_str(ra, value);
        }
        return row_put_timestamp(ra, unix_us + CM_UNIX_EPOCH);
    }
    return row_put_str(ra, value);
}

static status_t edge_insert_prop(knl_session_t *session, graph_ddl_def_t *def, uint32 graph_id, uint32 edge_type,
    uint32 schema_layout, graph_eid_t eid, rowid_t *rowid)
{
    char table[GRAPH_NAME_LEN];
    knl_dictionary_t dc;
    knl_cursor_t *cursor = NULL;
    row_assist_t ra;
    dc_entity_t *entity = NULL;
    uint32 i;
    status_t status = OG_SUCCESS;
    int ret = snprintf_s(table, sizeof(table), sizeof(table) - 1, "GET_%u_%u", graph_id, edge_type);

    if (ret < 0) {
        return OG_ERROR;
    }
    OG_RETURN_IFERR(edge_open_table(session, def->schema, table, &dc));
    entity = DC_ENTITY(&dc);
    CM_SAVE_STACK(session->stack);
    cursor = knl_push_cursor(session);
    cursor->action = CURSOR_ACTION_INSERT;
    cursor->scan_mode = SCAN_MODE_TABLE_FULL;
    if (knl_open_cursor(session, cursor, &dc) != OG_SUCCESS) {
        CM_RESTORE_STACK(session->stack);
        knl_close_dc(&dc);
        return OG_ERROR;
    }
    row_init(&ra, (char *)cursor->row, HEAP_MAX_ROW_SIZE(session), entity->column_count);
    for (i = 0; status == OG_SUCCESS && i < entity->column_count; i++) {
        knl_column_t *column = DC_GET_COLUMN_PTR(entity, i);
        if (i == 0) {
            status = row_put_int64(&ra, (int64)eid);
        } else if (i == 1) {
            status = row_put_int32(&ra, 1);
        } else if (i == 2) {
            status = row_put_int32(&ra, (int32)schema_layout);
        } else if (column != NULL && column->name != NULL) {
            status = edge_put_typed(&ra, column, edge_prop(def, column->name));
        } else {
            status = row_put_null(&ra);
        }
    }
    if (status != OG_SUCCESS || knl_internal_insert(session, cursor) != OG_SUCCESS) {
        knl_close_cursor(session, cursor);
        CM_RESTORE_STACK(session->stack);
        knl_close_dc(&dc);
        return OG_ERROR;
    }
    *rowid = cursor->rowid;
    knl_close_cursor(session, cursor);
    CM_RESTORE_STACK(session->stack);
    knl_close_dc(&dc);
    return OG_SUCCESS;
}

static status_t edge_patch_rowid(knl_session_t *session, page_id_t physical, uint16 slot_id, rowid_t rowid)
{
    uint8 *before = NULL;
    uint8 *after = NULL;
    graph_edge_slot_0_t *slot = NULL;
    status_t status;

    CM_SAVE_STACK(session->stack);
    before = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
    after = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
    if (before == NULL || after == NULL || edge_read_copy(session, physical, before, PAGE_TYPE_GRAPH_EDGE) !=
        OG_SUCCESS) {
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    memcpy(after, before, DEFAULT_PAGE_SIZE(session));
    slot = (graph_edge_slot_0_t *)graph_edge_slot_bytes(after, DEFAULT_PAGE_SIZE(session), slot_id);
    if (slot == NULL) {
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    slot->property_rowid = rowid;
    slot->meta.flags = (uint16)(slot->meta.flags | GRAPH_EDGE_FLAG_HAS_PROPERTY_ROW);
    slot->meta.property_mode = GRAPH_EDGE_PROP_ROW;
    status = edge_publish(session, physical, before, after);
    CM_RESTORE_STACK(session->stack);
    return status;
}

static status_t edge_scan_one(knl_session_t *session, graph_ddl_def_t *def, graph_vid_t owner, uint8 direction,
    uint32 edge_type, uint16 schema, const graph_vertex_slot_0_t *vertex, uint64 query_scn, graph_adj_hit_t *hits,
    uint32 cap, uint32 *count);
static status_t edge_scan_data_chain(knl_session_t *session, graph_ddl_def_t *def, graph_vid_t owner, uint8 direction,
    uint32 edge_type, uint16 schema, uint32 version, uint32 first_logical, uint64 query_scn, graph_adj_hit_t *hits,
    uint32 cap, uint32 *count);

static int edge_cmp_i64(int64 left, int64 right, uint8 cmp)
{
    if (cmp == 1) {
        return left == right;
    }
    if (cmp == 2) {
        return left != right;
    }
    if (cmp == 3) {
        return left < right;
    }
    if (cmp == 4) {
        return left <= right;
    }
    if (cmp == 5) {
        return left > right;
    }
    if (cmp == 6) {
        return left >= right;
    }
    return 1;
}

static status_t edge_apply_filter(knl_session_t *session, graph_ddl_def_t *def, uint32 graph_id,
    uint32 virtual_partitions, uint32 edge_type, uint16 schema, uint8 direction, graph_adj_hit_t *hits, uint32 *count)
{
    edge_inline_rt_t rt;
    const graph_inline_proj_t *proj;
    uint32 nproj;
    uint32 i;
    uint32 kept = 0;
    uint32 invalid_n = 0;
    uint8 ordinal = 0;
    int found = 0;
    int64 *decoded = NULL;
    uint8 *keep = NULL;
    uint32 *invalid = NULL;

    if (def == NULL || !def->filter_set || count == NULL) {
        return OG_SUCCESS;
    }
    OG_RETURN_IFERR(edge_load_inline(session, graph_id, schema, &rt));
    proj = direction == GRAPH_ADJ_DIR_IN ? rt.in : rt.out;
    nproj = direction == GRAPH_ADJ_DIR_IN ? rt.in_n : rt.out_n;
    for (i = 0; i < nproj; i++) {
        if (edge_eq(proj[i].property_name, def->filter_prop) ||
            graph_inline_expr_match(&proj[i], def->filter_prop)) {
            ordinal = (uint8)i;
            found = 1;
            break;
        }
    }
    if (!found) {
        return OG_SUCCESS;
    }
    if (*count == 0) {
        return OG_SUCCESS;
    }
    CM_SAVE_STACK(session->stack);
    decoded = (int64 *)cm_push(session->stack, sizeof(int64) * (*count));
    keep = (uint8 *)cm_push(session->stack, *count);
    invalid = (uint32 *)cm_push(session->stack, sizeof(uint32) * (*count));
    if (decoded == NULL || keep == NULL || invalid == NULL) {
        CM_RESTORE_STACK(session->stack);
        OG_THROW_ERROR(ERR_ALLOC_MEMORY, (uint64)(*count) * 16u, "inline filter");
        return OG_ERROR;
    }
    for (i = 0; i < *count; i++) {
        uint16 bitmap = hits[i].inline_state;
        uint16 state = GRAPH_INLINE_STATE_NULL;
        uint8 raw[GRAPH_INLINE_VALUE_MAX];
        uint16 payload_len = hits[i].entry_size > GRAPH_ENTRY_SIZE_16 ?
            (uint16)(hits[i].entry_size - GRAPH_ENTRY_SIZE_16) : 0;

        decoded[i] = 0;
        keep[i] = 1;
        if (payload_len >= 2) {
            memcpy(&bitmap, hits[i].inline_bytes, sizeof(bitmap));
        }
        if (payload_len > 2 &&
            graph_inline_unpack_value(proj, (uint8)nproj, ordinal, bitmap, hits[i].inline_bytes + 2,
                (uint16)(payload_len - 2), raw, sizeof(raw), &state) == OG_SUCCESS) {
            if (state == GRAPH_INLINE_STATE_INVALID) {
                invalid[invalid_n++] = i;
            } else if (state == GRAPH_INLINE_STATE_VALID) {
                if (proj[ordinal].target_type == GRAPH_INLINE_TIME32 ||
                    proj[ordinal].target_type == GRAPH_INLINE_TIME64) {
                    (void)graph_inline_time_decode(proj[ordinal].target_type, raw, proj[ordinal].encoded_width,
                        proj[ordinal].base_time_us, proj[ordinal].unit, &decoded[i]);
                } else if (proj[ordinal].target_type == GRAPH_INLINE_FP32 ||
                    proj[ordinal].target_type == GRAPH_INLINE_FP64) {
                    double dv = 0;
                    (void)graph_inline_decode_fp(proj[ordinal].target_type, raw, proj[ordinal].encoded_width, 0, &dv);
                    decoded[i] = (int64)dv;
                } else {
                    (void)graph_inline_decode_int(proj[ordinal].target_type, raw, proj[ordinal].encoded_width,
                        proj[ordinal].base_int, &decoded[i]);
                }
            } else {
                keep[i] = 0;
            }
        }
    }
    for (i = 1; i < invalid_n; i++) {
        uint32 cur = invalid[i];
        uint32 j = i;
        while (j > 0 && hits[invalid[j - 1]].eid > hits[cur].eid) {
            invalid[j] = invalid[j - 1];
            j--;
        }
        invalid[j] = cur;
    }
    for (i = 0; i < invalid_n; i++) {
        uint32 hit = invalid[i];
        char text[GRAPH_PROP_VALUE_LEN];
        bool32 is_null = OG_TRUE;
        text[0] = '\0';
        if (graph_query_edge_prop(session, def->graph_name, def->schema, graph_id, edge_type, virtual_partitions,
            hits[hit].eid, def->filter_prop, 0, text, sizeof(text), &is_null) == OG_SUCCESS && !is_null) {
            if (proj[ordinal].target_type == GRAPH_INLINE_TIME32 ||
                proj[ordinal].target_type == GRAPH_INLINE_TIME64) {
                (void)graph_inline_parse_time_us(text, &decoded[hit]);
            } else {
                decoded[hit] = (int64)strtoll(text, NULL, 10);
            }
        }
    }
    for (i = 0; i < *count; i++) {
        int64 bound = 0;
        if (keep[i]) {
            if (proj[ordinal].target_type == GRAPH_INLINE_TIME32 || proj[ordinal].target_type == GRAPH_INLINE_TIME64) {
                (void)graph_inline_parse_time_us(def->filter_value, &bound);
            } else {
                bound = (int64)strtoll(def->filter_value, NULL, 10);
            }
            {
                uint8 cmp = 1;
                if (def->filter_op[0] == '>' && def->filter_op[1] == '=') {
                    cmp = 6;
                } else if (def->filter_op[0] == '>') {
                    cmp = 5;
                } else if (def->filter_op[0] == '<' && def->filter_op[1] == '=') {
                    cmp = 4;
                } else if (def->filter_op[0] == '<' && def->filter_op[1] == '>') {
                    cmp = 2;
                } else if (def->filter_op[0] == '<') {
                    cmp = 3;
                } else if (def->filter_op[0] == '!') {
                    cmp = 2;
                }
                keep[i] = (uint8)edge_cmp_i64(decoded[i], bound, cmp);
            }
        }
        if (keep[i]) {
            hits[kept++] = hits[i];
        }
    }
    *count = kept;
    CM_RESTORE_STACK(session->stack);
    return OG_SUCCESS;
}

static status_t edge_resolve_endpoint(knl_session_t *session, uint32 graph_id, char *name, uint32 cap)
{
    graph_vertex_type_ref_t type_ref;
    graph_label_ref_t label;
    bool32 found = OG_FALSE;

    if (graph_dc_find_vertex_type(session, graph_id, name, OG_FALSE, &found, &type_ref) != OG_SUCCESS) {
        return OG_ERROR;
    }
    if (found) {
        return OG_SUCCESS;
    }
    found = OG_FALSE;
    if (graph_dc_find_label(session, graph_id, name, OG_FALSE, &found, &label) != OG_SUCCESS) {
        return OG_ERROR;
    }
    if (!found) {
        return OG_SUCCESS;
    }
    return graph_dc_vertex_type_name(session, graph_id, label.vertex_type_id, name, cap);
}

static status_t edge_create(knl_session_t *session, graph_ddl_def_t *def)
{
    graph_ref_t graph;
    graph_vertex_type_ref_t src_type;
    graph_vertex_type_ref_t dst_type;
    graph_edge_type_ref_t edges[GRAPH_EDGE_TYPE_CAP];
    graph_edge_type_ref_t *edge_type = NULL;
    uint32 edge_count = 0;
    uint32 i;
    bool32 found = OG_FALSE;
    graph_vid_t src = 0;
    graph_vid_t dst = 0;
    graph_eid_t eid = 0;
    graph_vid_fields_t src_fields;
    graph_vid_fields_t dst_fields;
    graph_eid_fields_t eid_fields;
    graph_id_layout_t layout;
    graph_disk_seg_t edge_seg;
    graph_disk_seg_t out_seg;
    graph_disk_seg_t in_seg;
    page_id_t edge_page;
    page_id_t src_page;
    page_id_t dst_page;
    uint16 edge_slot = 0;
    uint16 src_slot = 0;
    uint16 dst_slot = 0;
    uint32 logical = 0;
    graph_vertex_slot_0_t src_slot_image;
    graph_vertex_slot_0_t dst_slot_image;
    uint16 src_gen = 0;
    uint16 dst_gen = 0;
    uint16 src_gen_before = 0;
    uint16 dst_gen_before = 0;
    knl_savepoint_t savepoint;
    rowid_t rowid;
    uint32 n;
    edge_inline_rt_t inline_rt;
    edge_put_t out_put;
    edge_put_t in_put;
    uint16 edge_bitmap = 0;
    uint8 edge_values[24];
    uint16 edge_written = 0;

    for (n = 0; n < def->prop_count; n++) {
        OG_RETURN_IFERR(edge_resolve_token(session, def->props[n].value));
    }
    OG_RETURN_IFERR(edge_resolve_token(session, def->src_key));
    OG_RETURN_IFERR(edge_resolve_token(session, def->dst_key));
    OG_RETURN_IFERR(graph_dc_open(session));
    found = OG_FALSE;
    if (graph_dc_find_graph(session, def->graph_name, OG_FALSE, &found, &graph) != OG_SUCCESS || !found) {
        graph_dc_close(session);
        OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "graph", def->graph_name);
        return OG_ERROR;
    }
    if (edge_resolve_endpoint(session, graph.graph_id, def->src_name, sizeof(def->src_name)) != OG_SUCCESS ||
        edge_resolve_endpoint(session, graph.graph_id, def->dst_name, sizeof(def->dst_name)) != OG_SUCCESS) {
        graph_dc_close(session);
        return OG_ERROR;
    }
    found = OG_FALSE;
    if (graph_dc_find_vertex_type(session, graph.graph_id, def->src_name, OG_FALSE, &found, &src_type) != OG_SUCCESS ||
        !found ||
        (found = OG_FALSE, graph_dc_find_vertex_type(session, graph.graph_id, def->dst_name, OG_FALSE, &found,
        &dst_type)) != OG_SUCCESS ||
        !found) {
        graph_dc_close(session);
        OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "vertex type", def->src_name);
        return OG_ERROR;
    }
    if (graph_dc_find_edge_types(session, graph.graph_id, def->object_name, OG_FALSE, edges, GRAPH_EDGE_TYPE_CAP,
        &edge_count) != OG_SUCCESS) {
        graph_dc_close(session);
        return OG_ERROR;
    }
    for (i = 0; i < edge_count; i++) {
        if (edges[i].src_vertex_type_id == src_type.vertex_type_id &&
            edges[i].dst_vertex_type_id == dst_type.vertex_type_id) {
            edge_type = &edges[i];
            break;
        }
    }
    graph_dc_close(session);
    if (edge_type == NULL) {
        OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "edge type", def->object_name);
        return OG_ERROR;
    }
    OG_RETURN_IFERR(edge_load_inline(session, graph.graph_id, (uint16)edge_type->schema_layout_id, &inline_rt));
    if (inline_rt.edge_n > 0 &&
        edge_encode_proj(inline_rt.edge, inline_rt.edge_n, def, &edge_bitmap, edge_values, sizeof(edge_values),
            &edge_written) != OG_SUCCESS) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "inline overflow");
        return OG_ERROR;
    }
    if (edge_fill_put(&inline_rt, GRAPH_ADJ_DIR_OUT, def, &out_put) != OG_SUCCESS ||
        edge_fill_put(&inline_rt, GRAPH_ADJ_DIR_IN, def, &in_put) != OG_SUCCESS) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "inline overflow");
        return OG_ERROR;
    }
    found = OG_FALSE;
    OG_RETURN_IFERR(graph_idmap_lookup(session, def->graph_name, src_type.namespace_id, def->src_key, def->schema,
        &src, &found, 0));
    if (!found) {
        OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "graph vertex", def->src_key);
        return OG_ERROR;
    }
    found = OG_FALSE;
    OG_RETURN_IFERR(graph_idmap_lookup(session, def->graph_name, dst_type.namespace_id, def->dst_key, def->schema,
        &dst, &found, 0));
    if (!found) {
        OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "graph vertex", def->dst_key);
        return OG_ERROR;
    }
    OG_RETURN_IFERR(edge_load_vertex(session, def, src, &src_page, &src_slot, &src_slot_image, &src_gen));
    OG_RETURN_IFERR(edge_load_vertex(session, def, dst, &dst_page, &dst_slot, &dst_slot_image, &dst_gen));
    if (edge_mode_of(&src_slot_image, GRAPH_ADJ_DIR_OUT) == GRAPH_ADJ_MODE_DIRECT ||
        edge_mode_of(&src_slot_image, GRAPH_ADJ_DIR_OUT) == GRAPH_ADJ_MODE_MIGRATING ||
        edge_mode_of(&dst_slot_image, GRAPH_ADJ_DIR_IN) == GRAPH_ADJ_MODE_DIRECT ||
        edge_mode_of(&dst_slot_image, GRAPH_ADJ_DIR_IN) == GRAPH_ADJ_MODE_MIGRATING) {
        OG_THROW_ERROR(ERR_CAPABILITY_NOT_SUPPORT, "adjacency mode");
        return OG_ERROR;
    }
    src_gen_before = src_gen;
    dst_gen_before = dst_gen;
    OG_RETURN_IFERR(graph_decode_vid(src, &src_fields));
    OG_RETURN_IFERR(graph_decode_vid(dst, &dst_fields));
    if (session->rm->txn == NULL && tx_begin(session) != OG_SUCCESS) {
        return OG_ERROR;
    }
    knl_savepoint(session, &savepoint);
    OG_RETURN_IFERR(edge_open(session, def, src_fields.virtual_partition_id, GRAPH_SEG_EDGE, &edge_seg));
    if (edge_take_canonical(&edge_seg, edge_type->edge_type_id, (uint16)edge_type->schema_layout_id, inline_rt.slot_size,
        src, dst, &logical, &edge_page, &edge_slot) != OG_SUCCESS) {
        knl_rollback(session, &savepoint);
        return OG_ERROR;
    }
    if (edge_write_inline(session, edge_page, edge_slot, edge_values, edge_written) != OG_SUCCESS) {
        knl_rollback(session, &savepoint);
        return OG_ERROR;
    }
    layout.virtual_partition_count = graph.virtual_partitions;
    layout.eid_layout = GRAPH_EID_LAYOUT_V1;
    if (graph_make_eid(&layout, src_fields.virtual_partition_id, logical, (uint8)edge_slot, 1, &eid) != OG_SUCCESS) {
        knl_rollback(session, &savepoint);
        return OG_ERROR;
    }
    if (def->prop_count > 0 || inline_rt.edge_n > 0 || inline_rt.out_n > 0 || inline_rt.in_n > 0) {
        if (edge_insert_prop(session, def, graph.graph_id, edge_type->edge_type_id, edge_type->schema_layout_id, eid,
            &rowid) != OG_SUCCESS ||
            edge_patch_rowid(session, edge_page, edge_slot, rowid) != OG_SUCCESS) {
            knl_rollback(session, &savepoint);
            return OG_ERROR;
        }
    }
    if (edge_open(session, def, src_fields.virtual_partition_id, GRAPH_SEG_ADJ_DIRECTORY, &out_seg) != OG_SUCCESS ||
        edge_attach(session, def, &out_seg, src, GRAPH_ADJ_DIR_OUT, edge_type->edge_type_id,
            (uint16)edge_type->schema_layout_id, dst, eid, src_page, src_slot, &src_slot_image, &out_put) !=
        OG_SUCCESS ||
        edge_open(session, def, dst_fields.virtual_partition_id, GRAPH_SEG_ADJ_DIRECTORY, &in_seg) != OG_SUCCESS ||
        edge_attach(session, def, &in_seg, dst, GRAPH_ADJ_DIR_IN, edge_type->edge_type_id,
            (uint16)edge_type->schema_layout_id, src, eid, dst_page, dst_slot, &dst_slot_image, &in_put) !=
        OG_SUCCESS) {
        knl_rollback(session, &savepoint);
        return OG_ERROR;
    }
    if (edge_load_vertex(session, def, src, &src_page, &src_slot, &src_slot_image, &src_gen) != OG_SUCCESS ||
        src_slot_image.meta.generation != src_gen_before ||
        edge_load_vertex(session, def, dst, &dst_page, &dst_slot, &dst_slot_image, &dst_gen) != OG_SUCCESS ||
        dst_slot_image.meta.generation != dst_gen_before) {
        knl_rollback(session, &savepoint);
        OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "graph vertex", def->src_key);
        return OG_ERROR;
    }
    OG_RETURN_IFERR(graph_decode_eid(&layout, eid, &eid_fields));
    {
        graph_adj_hit_t hits[GRAPH_ADJ_SCAN_CAP];
        graph_adj_hit_t *wide = hits;
        uint32 wide_cap = GRAPH_ADJ_SCAN_CAP;
        uint32 count = 0;
        uint32 hit;
        graph_vid_t out_neighbor = 0;
        graph_vid_t in_neighbor = 0;
        uint16 edge_part = 0xFFFF;
        uint16 out_part = 0xFFFF;
        uint16 in_part = 0xFFFF;
        page_id_t physical;
        uint8 level = 0;
        uint8 *image = NULL;
        int ok;

        if (edge_mode_of(&src_slot_image, GRAPH_ADJ_DIR_OUT) == GRAPH_ADJ_MODE_EXTERNAL ||
            edge_mode_of(&dst_slot_image, GRAPH_ADJ_DIR_IN) == GRAPH_ADJ_MODE_EXTERNAL ||
            edge_mode_of(&src_slot_image, GRAPH_ADJ_DIR_OUT) == GRAPH_ADJ_MODE_SHARDED ||
            edge_mode_of(&dst_slot_image, GRAPH_ADJ_DIR_IN) == GRAPH_ADJ_MODE_SHARDED) {
            wide = (graph_adj_hit_t *)cm_push(session->stack, 8192u * sizeof(graph_adj_hit_t));
            if (wide == NULL) {
                knl_rollback(session, &savepoint);
                return OG_ERROR;
            }
            wide_cap = 8192;
        }
        if (edge_scan_one(session, def, src, GRAPH_ADJ_DIR_OUT, edge_type->edge_type_id,
            (uint16)edge_type->schema_layout_id, &src_slot_image, session->query_scn, wide, wide_cap, &count) !=
            OG_SUCCESS) {
            knl_rollback(session, &savepoint);
            return OG_ERROR;
        }
        for (hit = 0; hit < count; hit++) {
            if (wide[hit].eid == eid) {
                out_neighbor = wide[hit].neighbor_vid;
            }
        }
        if (edge_scan_one(session, def, dst, GRAPH_ADJ_DIR_IN, edge_type->edge_type_id,
            (uint16)edge_type->schema_layout_id, &dst_slot_image, session->query_scn, wide, wide_cap, &count) !=
            OG_SUCCESS) {
            knl_rollback(session, &savepoint);
            return OG_ERROR;
        }
        for (hit = 0; hit < count; hit++) {
            if (wide[hit].eid == eid) {
                in_neighbor = wide[hit].neighbor_vid;
            }
        }
        if (wide != hits) {
            cm_pop(session->stack);
        }
        CM_SAVE_STACK(session->stack);
        image = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
        if (image != NULL && edge_read_copy(session, edge_page, image, PAGE_TYPE_GRAPH_EDGE) == OG_SUCCESS) {
            edge_part = ((graph_page_identity_t *)(image + PAGE_HEAD_SIZE))->virtual_partition_id;
        }
        if (image != NULL &&
            graph_resolve_page(&out_seg, src_slot_image.out_adj.root.logical_page_no, &physical, &level) ==
            OG_SUCCESS &&
            edge_read_copy(session, physical, image, PAGE_TYPE_GRAPH_ADJ_DIR) == OG_SUCCESS) {
            out_part = ((graph_page_identity_t *)(image + PAGE_HEAD_SIZE))->virtual_partition_id;
        }
        if (image != NULL &&
            graph_resolve_page(&in_seg, dst_slot_image.in_adj.root.logical_page_no, &physical, &level) ==
            OG_SUCCESS &&
            edge_read_copy(session, physical, image, PAGE_TYPE_GRAPH_ADJ_DIR) == OG_SUCCESS) {
            in_part = ((graph_page_identity_t *)(image + PAGE_HEAD_SIZE))->virtual_partition_id;
        }
        CM_RESTORE_STACK(session->stack);
        ok = graph_edge_identity_ok(edge_part, out_part, in_part, eid_fields.virtual_partition_id, src, dst,
            out_neighbor, in_neighbor);
        OG_LOG_RUN_INF(
            "GRAPH_EDGE_CHECK edge_part=%u out_part=%u in_part=%u eid_part=%u src=%llu dst=%llu out_neighbor=%llu in_neighbor=%llu ok=%d",
            (uint32)edge_part, (uint32)out_part, (uint32)in_part, (uint32)eid_fields.virtual_partition_id,
            (unsigned long long)src, (unsigned long long)dst, (unsigned long long)out_neighbor,
            (unsigned long long)in_neighbor, ok);
        if (!ok) {
            knl_rollback(session, &savepoint);
            OG_THROW_ERROR(ERR_INVALID_PARAMETER, "graph edge identity");
            return OG_ERROR;
        }
    }
    if (log_flush(session, NULL, NULL, NULL, NULL) != OG_SUCCESS) {
        knl_rollback(session, &savepoint);
        return OG_ERROR;
    }
    graph_maybe_crash(session, "edge");
    OG_LOG_RUN_INF("GRAPH_EDGE_RESULT op=create src=%s dst=%s eid=%llu type=%s", def->src_key, def->dst_key,
        (unsigned long long)eid, def->object_name);
    return OG_SUCCESS;
}

static status_t edge_read_prop(knl_session_t *session, const char *schema, uint32 graph_id, uint32 edge_type,
    rowid_t rowid, const char *prop_name, char *out, uint32 cap)
{
    char table[GRAPH_NAME_LEN];
    knl_dictionary_t dc;
    knl_cursor_t *cursor = NULL;
    dc_entity_t *entity = NULL;
    bool32 found = OG_FALSE;
    uint32 i;
    int ret = snprintf_s(table, sizeof(table), sizeof(table) - 1, "GET_%u_%u", graph_id, edge_type);

    out[0] = '\0';
    if (ret < 0 || prop_name == NULL || prop_name[0] == '\0' || IS_INVALID_ROWID(rowid)) {
        return OG_SUCCESS;
    }
    if (edge_open_table(session, schema, table, &dc) != OG_SUCCESS) {
        cm_reset_error();
        return OG_SUCCESS;
    }
    entity = DC_ENTITY(&dc);
    CM_SAVE_STACK(session->stack);
    cursor = knl_push_cursor(session);
    cursor->action = CURSOR_ACTION_SELECT;
    cursor->scan_mode = SCAN_MODE_ROWID;
    cursor->rowid = rowid;
    if (knl_open_cursor(session, cursor, &dc) != OG_SUCCESS) {
        CM_RESTORE_STACK(session->stack);
        knl_close_dc(&dc);
        return OG_ERROR;
    }
    cursor->isolevel = ISOLATION_READ_COMMITTED;
    cursor->query_scn = session->query_scn;
    cursor->ssn = (session->rm == NULL) ? 1 : session->rm->ssn + 1;
    if (knl_fetch_by_rowid(session, cursor, &found) != OG_SUCCESS) {
        knl_close_cursor(session, cursor);
        CM_RESTORE_STACK(session->stack);
        knl_close_dc(&dc);
        return OG_ERROR;
    }
    if (found) {
        for (i = 3; i < entity->column_count; i++) {
            knl_column_t *column = DC_GET_COLUMN_PTR(entity, i);
            uint32 size;
            if (column == NULL || column->name == NULL || !edge_eq(column->name, prop_name)) {
                continue;
            }
            size = CURSOR_COLUMN_SIZE(cursor, i);
            if (size != OG_NULL_VALUE_LEN && size > 0) {
                if (column->datatype == OG_TYPE_BIGINT && size == sizeof(int64)) {
                    (void)snprintf_s(out, cap, cap - 1, "%lld", (long long)(*(int64 *)CURSOR_COLUMN_DATA(cursor, i)));
                } else if ((column->datatype == OG_TYPE_INTEGER || column->datatype == OG_TYPE_UINT32 ||
                    column->datatype == OG_TYPE_SMALLINT || column->datatype == OG_TYPE_TINYINT) &&
                    size == sizeof(int32)) {
                    (void)snprintf_s(out, cap, cap - 1, "%d", *(int32 *)CURSOR_COLUMN_DATA(cursor, i));
                } else if (column->datatype == OG_TYPE_REAL && size == sizeof(double)) {
                    (void)snprintf_s(out, cap, cap - 1, "%.17g", *(double *)CURSOR_COLUMN_DATA(cursor, i));
                } else if (column->datatype == OG_TYPE_FLOAT && size == sizeof(float)) {
                    (void)snprintf_s(out, cap, cap - 1, "%.9g", (double)(*(float *)CURSOR_COLUMN_DATA(cursor, i)));
                } else if ((column->datatype == OG_TYPE_TIMESTAMP || column->datatype == OG_TYPE_DATE) &&
                    size == sizeof(int64)) {
                    text_t fmt;
                    text_t text;
                    char stamp[40];
                    cm_str2text((char *)"YYYY-MM-DD HH24:MI:SS", &fmt);
                    text.str = stamp;
                    text.len = 0;
                    if (cm_timestamp2text((timestamp_t) * (int64 *)CURSOR_COLUMN_DATA(cursor, i), &fmt, &text,
                        sizeof(stamp)) == OG_SUCCESS) {
                        (void)snprintf_s(out, cap, cap - 1, "%s+00:00", stamp);
                    }
                } else if (size < cap && memcpy_sp(out, cap, CURSOR_COLUMN_DATA(cursor, i), size) == EOK) {
                    out[size] = '\0';
                }
            }
            break;
        }
    }
    knl_close_cursor(session, cursor);
    CM_RESTORE_STACK(session->stack);
    knl_close_dc(&dc);
    return OG_SUCCESS;
}

static status_t edge_scan_data_chain(knl_session_t *session, graph_ddl_def_t *def, graph_vid_t owner, uint8 direction,
    uint32 edge_type, uint16 schema, uint32 version, uint32 first_logical, uint64 query_scn, graph_adj_hit_t *hits,
    uint32 cap, uint32 *count)
{
    graph_vid_fields_t fields;
    graph_disk_seg_t seg;
    uint32 logical = first_logical;
    uint32 steps = 0;
    uint32 total = 0;

    OG_RETURN_IFERR(graph_decode_vid(owner, &fields));
    OG_RETURN_IFERR(edge_open_mode(session, def, fields.virtual_partition_id, GRAPH_SEG_ADJ_DATA, &seg, 0));
    while (logical != 0xFFFFFFFFU && steps < GRAPH_EXCL_CHAIN_CAP) {
        page_id_t physical;
        uint8 level = 0;
        uint8 *image = NULL;
        graph_adj_data_page_header_t *header = NULL;
        uint32 page_count = 0;

        steps++;
        OG_RETURN_IFERR(graph_resolve_page(&seg, logical, &physical, &level));
        CM_SAVE_STACK(session->stack);
        image = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
        if (image == NULL || graph_read_cr_image(session, physical, query_scn, image, PAGE_TYPE_GRAPH_ADJ_DATA) !=
            OG_SUCCESS) {
            CM_RESTORE_STACK(session->stack);
            OG_THROW_ERROR(ERR_INVALID_PARAMETER, "adjacency page");
            return OG_ERROR;
        }
        header = (graph_adj_data_page_header_t *)(image + PAGE_HEAD_SIZE + sizeof(graph_page_identity_t));
        if (graph_data_scan(image, DEFAULT_PAGE_SIZE(session), owner, direction, edge_type, version,
            hits + total, cap - total, &page_count) != OG_SUCCESS) {
            CM_RESTORE_STACK(session->stack);
            OG_THROW_ERROR(ERR_INVALID_PARAMETER, "adjacency page");
            return OG_ERROR;
        }
        if (def != NULL && def->filter_set && header->ordered_count != 0 && page_count > 0) {
            uint32 before = total;
            uint8 sort_desc = 0;
            total += page_count;
            *count = page_count;
            {
                graph_ref_t graph;
                bool32 found = OG_FALSE;
                edge_inline_rt_t rt;
                if (graph_dc_find_graph(session, def->graph_name, OG_FALSE, &found, &graph) == OG_SUCCESS && found) {
                    if (edge_load_inline(session, graph.graph_id, schema, &rt) == OG_SUCCESS) {
                        sort_desc = direction == GRAPH_ADJ_DIR_IN ? (uint8)rt.layout.in_sort_desc :
                            (uint8)rt.layout.out_sort_desc;
                    }
                    if (sort_desc && def->filter_op[0] == '>') {
                        uint32 one = 1;
                        graph_adj_hit_t first = hits[before];
                        (void)edge_apply_filter(session, def, graph.graph_id, graph.virtual_partitions, edge_type,
                            schema, direction, &first, &one);
                        if (one == 0) {
                            CM_RESTORE_STACK(session->stack);
                            *count = before;
                            return OG_SUCCESS;
                        }
                    }
                    (void)edge_apply_filter(session, def, graph.graph_id, graph.virtual_partitions, edge_type, schema,
                        direction, hits + before, count);
                }
            }
            if (*count == 0 && page_count > 0 && (def->filter_op[0] == '>' || def->filter_op[0] == '<')) {
                CM_RESTORE_STACK(session->stack);
                *count = before;
                return OG_SUCCESS;
            }
            total = before + *count;
            logical = header->next_page.logical_page_no;
            CM_RESTORE_STACK(session->stack);
            continue;
        }
        total += page_count;
        logical = header->next_page.logical_page_no;
        CM_RESTORE_STACK(session->stack);
    }
    if (logical != 0xFFFFFFFFU) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "adjacency page");
        return OG_ERROR;
    }
    *count = total;
    return OG_SUCCESS;
}

static status_t edge_scan_external(knl_session_t *session, graph_ddl_def_t *def, graph_vid_t owner, uint8 direction,
    uint32 edge_type, uint16 schema, const graph_vertex_slot_0_t *vertex, uint64 query_scn, graph_adj_hit_t *hits,
    uint32 cap, uint32 *count)
{
    graph_adj_descriptor_t desc = direction == GRAPH_ADJ_DIR_IN ? vertex->in_adj : vertex->out_adj;
    graph_vid_fields_t fields;
    graph_disk_seg_t seg;
    uint32 logical = desc.root.logical_page_no;
    uint32 version = 0;
    uint32 steps = 0;

    *count = 0;
    OG_RETURN_IFERR(graph_decode_vid(owner, &fields));
    OG_RETURN_IFERR(edge_open_mode(session, def, fields.virtual_partition_id, GRAPH_SEG_ADJ_DIRECTORY, &seg, 0));
    while (logical != 0xFFFFFFFFU && steps < GRAPH_EXCL_CHAIN_CAP) {
        page_id_t physical;
        uint8 level = 0;
        uint8 *image = NULL;
        graph_adj_dir_page_header_t *header = NULL;
        graph_adj_dir_entry_t entry;
        uint16 dir_slot = 0;
        status_t found;

        steps++;
        OG_RETURN_IFERR(graph_resolve_page(&seg, logical, &physical, &level));
        CM_SAVE_STACK(session->stack);
        image = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
        if (image == NULL || graph_read_cr_image(session, physical, query_scn, image, PAGE_TYPE_GRAPH_ADJ_DIR) !=
            OG_SUCCESS) {
            CM_RESTORE_STACK(session->stack);
            OG_THROW_ERROR(ERR_INVALID_PARAMETER, "adjacency page");
            return OG_ERROR;
        }
        header = (graph_adj_dir_page_header_t *)(image + PAGE_HEAD_SIZE + sizeof(graph_page_identity_t));
        if (header->owner_vid != owner || header->direction != direction ||
            (header->flags & GRAPH_ADJ_F_EXTERNAL) == 0) {
            CM_RESTORE_STACK(session->stack);
            OG_THROW_ERROR(ERR_INVALID_PARAMETER, "adjacency page");
            return OG_ERROR;
        }
        if (version == 0) {
            version = header->directory_version;
        }
        found = graph_excl_find_type(image, DEFAULT_PAGE_SIZE(session), owner, direction, version, edge_type,
            &dir_slot, &entry);
        if (found == OG_SUCCESS) {
            if ((entry.flags & GRAPH_DIR_FLAG_MIGRATING) != 0) {
                graph_adj_migration_t migration;
                uint32 first;
                CM_RESTORE_STACK(session->stack);
                OG_RETURN_IFERR(edge_read_migration(session, &seg, &entry.root_locator, &migration));
                first = migration.old_root.logical_page_no;
                return edge_scan_data_chain(session, def, owner, direction, edge_type, schema, version, first, query_scn,
                    hits, cap, count);
            }
            if (entry.shard_count > 1) {
                CM_RESTORE_STACK(session->stack);
                return edge_scan_shards(session, def, owner, direction, edge_type, schema, version, &seg,
                    &entry.root_locator, entry.shard_count, query_scn, hits, cap, count);
            }
            if (entry.root_locator.object_slot == GRAPH_LOCATOR_DATA_PAGE) {
                uint32 first = entry.root_locator.logical_page_no;
                CM_RESTORE_STACK(session->stack);
                return edge_scan_data_chain(session, def, owner, direction, edge_type, schema, version, first, query_scn,
                    hits, cap, count);
            }
            {
                uint32 n = 0;
                uint32 i;
                if (graph_excl_list_read(image, DEFAULT_PAGE_SIZE(session), entry.root_locator.object_slot, 0, NULL,
                    NULL, &n) != OG_SUCCESS || n > cap) {
                    CM_RESTORE_STACK(session->stack);
                    OG_THROW_ERROR(ERR_INVALID_PARAMETER, "adjacency kind");
                    return OG_ERROR;
                }
                for (i = 0; i < n; i++) {
                    uint8 raw[GRAPH_ENTRY_SIZE_32];
                    uint16 entry_size = GRAPH_ENTRY_SIZE_16;
                    if (graph_excl_list_read_ex(image, DEFAULT_PAGE_SIZE(session), entry.root_locator.object_slot, i,
                        &hits[i].neighbor_vid, &hits[i].eid, &n, raw, sizeof(raw), &entry_size) != OG_SUCCESS) {
                        CM_RESTORE_STACK(session->stack);
                        return OG_ERROR;
                    }
                    hits[i].entry_size = entry_size;
                    hits[i].inline_state = 0;
                    memset(hits[i].inline_bytes, 0, sizeof(hits[i].inline_bytes));
                    if (entry_size > GRAPH_ENTRY_SIZE_16) {
                        uint16 nb = (uint16)(entry_size - GRAPH_ENTRY_SIZE_16);
                        memcpy(hits[i].inline_bytes, raw + GRAPH_ENTRY_SIZE_16, nb);
                        memcpy(&hits[i].inline_state, hits[i].inline_bytes, sizeof(hits[i].inline_state));
                    }
                }
                *count = n;
                CM_RESTORE_STACK(session->stack);
                if (def != NULL && def->filter_set) {
                    graph_ref_t graph;
                    bool32 graph_found = OG_FALSE;
                    if (graph_dc_find_graph(session, def->graph_name, OG_FALSE, &graph_found, &graph) == OG_SUCCESS &&
                        graph_found) {
                        return edge_apply_filter(session, def, graph.graph_id, graph.virtual_partitions, edge_type,
                            schema, direction, hits, count);
                    }
                }
                return OG_SUCCESS;
            }
        }
        if (found != OG_EAGAIN) {
            CM_RESTORE_STACK(session->stack);
            OG_THROW_ERROR(ERR_INVALID_PARAMETER, "adjacency kind");
            return OG_ERROR;
        }
        logical = header->next_page.logical_page_no;
        CM_RESTORE_STACK(session->stack);
    }
    return OG_SUCCESS;
}

static status_t edge_scan_one(knl_session_t *session, graph_ddl_def_t *def, graph_vid_t owner, uint8 direction,
    uint32 edge_type, uint16 schema, const graph_vertex_slot_0_t *vertex, uint64 query_scn, graph_adj_hit_t *hits,
    uint32 cap, uint32 *count)
{
    uint8 mode = edge_mode_of(vertex, direction);
    graph_adj_descriptor_t desc = direction == GRAPH_ADJ_DIR_IN ? vertex->in_adj : vertex->out_adj;
    graph_vid_fields_t fields;
    graph_disk_seg_t seg;
    page_id_t physical;
    uint8 level = 0;
    uint8 *image = NULL;
    graph_adj_object_slot_t *slot = NULL;
    pcr_itl_t *itl = NULL;
    uint32 page_size = DEFAULT_PAGE_SIZE(session);

    *count = 0;
    if (mode == GRAPH_ADJ_MODE_NONE) {
        return OG_SUCCESS;
    }
    if (mode == GRAPH_ADJ_MODE_EXTERNAL || mode == GRAPH_ADJ_MODE_SHARDED) {
        status_t scanned = edge_scan_external(session, def, owner, direction, edge_type, schema, vertex, query_scn, hits,
            cap, count);
        if (scanned == OG_SUCCESS) {
            (void)edge_drive_migration(session, def, owner, direction, edge_type, schema, vertex);
        }
        return scanned;
    }
    if (mode != GRAPH_ADJ_MODE_PACKED && mode != GRAPH_ADJ_MODE_DIRECT) {
        OG_THROW_ERROR(ERR_CAPABILITY_NOT_SUPPORT, "adjacency mode");
        return OG_ERROR;
    }
    OG_RETURN_IFERR(graph_decode_vid(owner, &fields));
    OG_RETURN_IFERR(edge_open(session, def, fields.virtual_partition_id,
        mode == GRAPH_ADJ_MODE_DIRECT ? GRAPH_SEG_ADJ_DATA : GRAPH_SEG_ADJ_DIRECTORY, &seg));
    if (graph_resolve_page(&seg, desc.root.logical_page_no, &physical, &level) != OG_SUCCESS) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "adjacency page");
        return OG_ERROR;
    }
    CM_SAVE_STACK(session->stack);
    image = (uint8 *)cm_push(session->stack, page_size);
    if (image == NULL || graph_read_cr_image(session, physical, query_scn, image,
        mode == GRAPH_ADJ_MODE_DIRECT ? PAGE_TYPE_GRAPH_ADJ_DATA : PAGE_TYPE_GRAPH_ADJ_DIR) != OG_SUCCESS) {
        CM_RESTORE_STACK(session->stack);
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "adjacency page");
        return OG_ERROR;
    }
    if (mode == GRAPH_ADJ_MODE_DIRECT) {
        status_t status = graph_adj_scan_direct(image, page_size, owner, direction, edge_type, hits, cap, count);
        CM_RESTORE_STACK(session->stack);
        if (status == OG_SUCCESS && def != NULL && def->filter_set) {
            graph_ref_t graph;
            bool32 found = OG_FALSE;
            if (graph_dc_find_graph(session, def->graph_name, OG_FALSE, &found, &graph) == OG_SUCCESS && found) {
                return edge_apply_filter(session, def, graph.graph_id, graph.virtual_partitions, edge_type, schema,
                    direction, hits, count);
            }
        }
        return status;
    }
    slot = (graph_adj_object_slot_t *)(image + edge_itl_limit(page_size) -
        (uint32)(desc.root.object_slot + 1u) * sizeof(*slot));
    itl = (pcr_itl_t *)(image + edge_itl_limit(page_size) + (uint32)slot->itl_id * sizeof(*itl));
    {
        uint32 attempt;
        for (attempt = 0; attempt < 32 && slot->itl_id < GRAPH_SHARED_ITL_CAPACITY &&
            !edge_itl_visible(session, itl); attempt++) {
            if (!edge_cr_page(session, image, page_size, physical, itl)) {
                CM_RESTORE_STACK(session->stack);
                *count = 0;
                return OG_SUCCESS;
            }
            slot = (graph_adj_object_slot_t *)(image + edge_itl_limit(page_size) -
                (uint32)(desc.root.object_slot + 1u) * sizeof(*slot));
            itl = (pcr_itl_t *)(image + edge_itl_limit(page_size) + (uint32)slot->itl_id * sizeof(*itl));
        }
        if (slot->itl_id < GRAPH_SHARED_ITL_CAPACITY && !edge_itl_visible(session, itl)) {
            CM_RESTORE_STACK(session->stack);
            *count = 0;
            return OG_SUCCESS;
        }
    }
    if (graph_adj_scan_packed(image, page_size, owner, edge_type, hits, cap, count) != OG_SUCCESS) {
        CM_RESTORE_STACK(session->stack);
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "packed adjacency");
        return OG_ERROR;
    }
    CM_RESTORE_STACK(session->stack);
    if (def != NULL && def->filter_set) {
        graph_ref_t graph;
        bool32 found = OG_FALSE;
        status_t find_status = graph_dc_find_graph(session, def->graph_name, OG_FALSE, &found, &graph);
        if (find_status == OG_SUCCESS && found) {
            return edge_apply_filter(session, def, graph.graph_id, graph.virtual_partitions, edge_type, schema,
                direction, hits, count);
        }
    }
    (void)schema;
    return OG_SUCCESS;
}

static status_t edge_match(knl_session_t *session, graph_ddl_def_t *def)
{
    graph_ref_t graph;
    graph_vertex_type_ref_t src_type;
    graph_edge_type_ref_t edges[GRAPH_EDGE_TYPE_CAP];
    uint32 edge_count = 0;
    uint32 i;
    uint32 n;
    bool32 found = OG_FALSE;
    graph_vid_t src = 0;
    page_id_t src_page;
    uint16 src_slot = 0;
    uint16 src_gen = 0;
    graph_vertex_slot_0_t slot;
    graph_adj_hit_t *hits = NULL;
    graph_eid_t *seen = NULL;
    uint32 hit_cap = 8192;
    uint32 seen_count = 0;
    uint32 count = 0;
    uint8 dirs[2];
    uint32 dir_count = 0;

    for (n = 0; n < def->prop_count; n++) {
        OG_RETURN_IFERR(edge_resolve_token(session, def->props[n].value));
    }
    OG_RETURN_IFERR(edge_resolve_token(session, def->src_key));
    if (def->as_of_set) {
        knl_set_session_scn(session, def->as_of_scn);
    } else {
        knl_set_session_scn(session, OG_INVALID_ID64);
    }
    OG_RETURN_IFERR(graph_dc_open(session));
    if (graph_dc_find_graph(session, def->graph_name, OG_FALSE, &found, &graph) != OG_SUCCESS || !found) {
        graph_dc_close(session);
        OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "graph", def->graph_name);
        return OG_ERROR;
    }
    if (edge_resolve_endpoint(session, graph.graph_id, def->src_name, sizeof(def->src_name)) != OG_SUCCESS) {
        graph_dc_close(session);
        return OG_ERROR;
    }
    found = OG_FALSE;
    if (graph_dc_find_vertex_type(session, graph.graph_id, def->src_name, OG_FALSE, &found, &src_type) != OG_SUCCESS ||
        !found) {
        graph_dc_close(session);
        OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "vertex type", def->src_name);
        return OG_ERROR;
    }
    if (graph_dc_find_edge_types(session, graph.graph_id, def->object_name, OG_FALSE, edges, GRAPH_EDGE_TYPE_CAP,
        &edge_count) != OG_SUCCESS) {
        graph_dc_close(session);
        return OG_ERROR;
    }
    graph_dc_close(session);
    found = OG_FALSE;
    OG_RETURN_IFERR(graph_idmap_lookup(session, def->graph_name, src_type.namespace_id, def->src_key, def->schema,
        &src, &found, 0));
    if (!found) {
        OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "graph vertex", def->src_key);
        return OG_ERROR;
    }
    OG_RETURN_IFERR(edge_load_vertex_scn(session, def, src, def->as_of_set ? def->as_of_scn : 0, &src_page, &src_slot,
        &slot, &src_gen));
    if (def->edge_dir == GRAPH_EDGE_DIR_IN) {
        dirs[0] = GRAPH_ADJ_DIR_IN;
        dir_count = 1;
    } else if (def->edge_dir == GRAPH_EDGE_DIR_BOTH) {
        dirs[0] = GRAPH_ADJ_DIR_OUT;
        dirs[1] = GRAPH_ADJ_DIR_IN;
        dir_count = 2;
    } else {
        dirs[0] = GRAPH_ADJ_DIR_OUT;
        dir_count = 1;
    }
    hits = (graph_adj_hit_t *)cm_push(session->stack, hit_cap * sizeof(graph_adj_hit_t));
    seen = (graph_eid_t *)cm_push(session->stack, hit_cap * sizeof(graph_eid_t));
    if (hits == NULL || seen == NULL) {
        return OG_ERROR;
    }
    for (n = 0; n < dir_count; n++) {
        for (i = 0; i < edge_count; i++) {
            uint32 hit;
            if (edge_scan_one(session, def, src, dirs[n], edges[i].edge_type_id, (uint16)edges[i].schema_layout_id,
                &slot, def->as_of_set ? def->as_of_scn : session->query_scn, hits, hit_cap, &count) != OG_SUCCESS) {
                return OG_ERROR;
            }
            for (hit = 0; hit < count; hit++) {
                char prop[GRAPH_NAME_LEN];
                graph_eid_fields_t eid_fields;
                graph_id_layout_t layout;
                page_id_t edge_page;
                graph_disk_seg_t edge_seg;
                uint8 *image = NULL;
                graph_edge_slot_0_t *body = NULL;
                uint8 level = 0;
                uint32 seen_i;
                int duplicate = 0;
                for (seen_i = 0; seen_i < seen_count; seen_i++) {
                    if (seen[seen_i] == hits[hit].eid) {
                        duplicate = 1;
                        break;
                    }
                }
                if (duplicate) {
                    continue;
                }
                if (seen_count < hit_cap) {
                    seen[seen_count++] = hits[hit].eid;
                }
                prop[0] = '\0';
                layout.virtual_partition_count = graph.virtual_partitions;
                layout.eid_layout = GRAPH_EID_LAYOUT_V1;
                if (graph_decode_eid(&layout, hits[hit].eid, &eid_fields) != OG_SUCCESS) {
                    continue;
                }
                if (edge_open(session, def, eid_fields.virtual_partition_id, GRAPH_SEG_EDGE, &edge_seg) == OG_SUCCESS &&
                    graph_resolve_page(&edge_seg, eid_fields.logical_page_no, &edge_page, &level) == OG_SUCCESS) {
                    image = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
                    if (image != NULL && edge_read_copy(session, edge_page, image, PAGE_TYPE_GRAPH_EDGE) ==
                        OG_SUCCESS) {
                        g_graph_edge_slot_reads++;
                        body = (graph_edge_slot_0_t *)graph_edge_slot_bytes(image, DEFAULT_PAGE_SIZE(session),
                            eid_fields.slot_id);
                        if (body != NULL) {
                            (void)edge_read_prop(session, def->schema, graph.graph_id, edges[i].edge_type_id,
                                body->property_rowid, def->return_prop, prop, sizeof(prop));
                        }
                    }
                    if (image != NULL) {
                        cm_pop(session->stack);
                    }
                }
                OG_LOG_RUN_INF("GRAPH_EDGE_RESULT op=match src=%s neighbor=%llu eid=%llu prop=%s dir=%u",
                    def->src_key, (unsigned long long)hits[hit].neighbor_vid, (unsigned long long)hits[hit].eid, prop,
                    (uint32)dirs[n]);
            }
        }
    }
    return OG_SUCCESS;
}

status_t knl_graph_edge_exec(knl_handle_t handle, graph_ddl_def_t *def)
{
    knl_session_t *session = (knl_session_t *)handle;

    if (def == NULL || def->graph_name[0] == '\0') {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "graph edge");
        return OG_ERROR;
    }
    if (def->vertex_op == GRAPH_VERTEX_OP_CREATE_EDGE) {
        OG_RETURN_IFERR(graph_require_writer_name(session, def->graph_name));
        return edge_create(session, def);
    }
    if (def->vertex_op == GRAPH_VERTEX_OP_MATCH_EDGE) {
        return edge_match(session, def);
    }
    if (def->vertex_op == GRAPH_VERTEX_OP_SET_EDGE) {
        OG_RETURN_IFERR(graph_require_writer_name(session, def->graph_name));
        return graph_update_edge_prop(session, def);
    }
    OG_THROW_ERROR(ERR_INVALID_PARAMETER, "graph edge op");
    return OG_ERROR;
}

static status_t edge_update_dir_copy(knl_session_t *session, graph_ddl_def_t *def, graph_vid_t owner, uint8 direction,
    uint32 edge_type, uint16 schema, graph_eid_t eid, const edge_put_t *put)
{
    graph_adj_hit_t hits[GRAPH_ADJ_SCAN_CAP];
    uint32 count = 0;
    uint32 i;
    page_id_t physical;
    uint16 slot_id = 0;
    uint16 generation = 0;
    graph_vertex_slot_0_t slot;
    graph_vid_fields_t fields;
    graph_disk_seg_t seg;
    uint8 *before = NULL;
    uint8 *after = NULL;
    uint8 mode;

    OG_RETURN_IFERR(edge_load_vertex(session, def, owner, &physical, &slot_id, &slot, &generation));
    mode = edge_mode_of(&slot, direction);
    if (mode == GRAPH_ADJ_MODE_PACKED) {
        graph_adj_descriptor_t desc = direction == GRAPH_ADJ_DIR_IN ? slot.in_adj : slot.out_adj;
        OG_RETURN_IFERR(graph_decode_vid(owner, &fields));
        OG_RETURN_IFERR(edge_open(session, def, fields.virtual_partition_id, GRAPH_SEG_ADJ_DIRECTORY, &seg));
        OG_RETURN_IFERR(edge_map(&seg, desc.root.logical_page_no, &physical));
        CM_SAVE_STACK(session->stack);
        before = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
        after = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
        if (before == NULL || after == NULL ||
            edge_read_copy(session, physical, before, PAGE_TYPE_GRAPH_ADJ_DIR) != OG_SUCCESS) {
            CM_RESTORE_STACK(session->stack);
            return OG_ERROR;
        }
        memcpy(after, before, DEFAULT_PAGE_SIZE(session));
        if (graph_packed_overwrite_payload(after, DEFAULT_PAGE_SIZE(session), owner, edge_type, eid, put->payload,
            put->payload_len) != OG_SUCCESS) {
            CM_RESTORE_STACK(session->stack);
            return OG_ERROR;
        }
        if (edge_publish(session, physical, before, after) != OG_SUCCESS) {
            CM_RESTORE_STACK(session->stack);
            return OG_ERROR;
        }
        CM_RESTORE_STACK(session->stack);
        return OG_SUCCESS;
    }
    if (mode == GRAPH_ADJ_MODE_EXTERNAL || mode == GRAPH_ADJ_MODE_SHARDED) {
        graph_adj_descriptor_t desc = direction == GRAPH_ADJ_DIR_IN ? slot.in_adj : slot.out_adj;
        graph_disk_seg_t data_seg;
        uint32 logical;
        uint32 version = 0;
        uint32 steps = 0;
        int found_entry = 0;

        OG_RETURN_IFERR(graph_decode_vid(owner, &fields));
        OG_RETURN_IFERR(edge_open(session, def, fields.virtual_partition_id, GRAPH_SEG_ADJ_DIRECTORY, &seg));
        logical = desc.root.logical_page_no;
        while (logical != 0xFFFFFFFFU && steps < GRAPH_EXCL_CHAIN_CAP && !found_entry) {
            graph_adj_dir_page_header_t *header = NULL;
            graph_adj_dir_entry_t entry;
            uint16 dir_slot = 0;
            status_t hit;
            uint32 first = 0;

            steps++;
            OG_RETURN_IFERR(edge_map(&seg, logical, &physical));
            CM_SAVE_STACK(session->stack);
            before = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
            if (before == NULL || edge_read_copy(session, physical, before, PAGE_TYPE_GRAPH_ADJ_DIR) != OG_SUCCESS) {
                CM_RESTORE_STACK(session->stack);
                return OG_ERROR;
            }
            header = (graph_adj_dir_page_header_t *)(before + PAGE_HEAD_SIZE + sizeof(graph_page_identity_t));
            if (version == 0) {
                version = header->directory_version;
            }
            hit = graph_excl_find_type(before, DEFAULT_PAGE_SIZE(session), owner, direction, version, edge_type,
                &dir_slot, &entry);
            if (hit == OG_SUCCESS && ((entry.flags & GRAPH_DIR_FLAG_MIGRATING) != 0 || entry.shard_count > 1 ||
                entry.root_locator.object_slot == GRAPH_LOCATOR_DATA_PAGE)) {
                first = entry.root_locator.logical_page_no;
                if ((entry.flags & GRAPH_DIR_FLAG_MIGRATING) != 0) {
                    graph_adj_migration_t migration;
                    CM_RESTORE_STACK(session->stack);
                    OG_RETURN_IFERR(edge_read_migration(session, &seg, &entry.root_locator, &migration));
                    first = migration.old_root.logical_page_no;
                    CM_SAVE_STACK(session->stack);
                    before = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
                    if (before == NULL) {
                        CM_RESTORE_STACK(session->stack);
                        return OG_ERROR;
                    }
                } else if (entry.shard_count > 1) {
                    graph_adj_shard_entry_t shards[256];
                    uint16 shard = 0;
                    graph_vid_t neighbor = 0;
                    int located = 0;
                    CM_RESTORE_STACK(session->stack);
                    OG_RETURN_IFERR(edge_read_shards(session, &seg, &entry.root_locator, entry.shard_count, shards));
                    OG_RETURN_IFERR(edge_open_mode(session, def, fields.virtual_partition_id, GRAPH_SEG_ADJ_DATA,
                        &data_seg, 0));
                    for (shard = 0; shard < entry.shard_count && !located; shard++) {
                        uint32 walk = shards[shard].root_locator.logical_page_no;
                        uint32 guard = 0;
                        while (walk != 0xFFFFFFFFU && guard < GRAPH_EXCL_CHAIN_CAP && !located) {
                            page_id_t walk_page;
                            uint8 walk_level = 0;
                            uint8 *walk_image;
                            graph_adj_data_page_header_t *walk_header;
                            guard++;
                            OG_RETURN_IFERR(graph_resolve_page(&data_seg, walk, &walk_page, &walk_level));
                            CM_SAVE_STACK(session->stack);
                            walk_image = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
                            if (walk_image == NULL ||
                                edge_read_copy(session, walk_page, walk_image, PAGE_TYPE_GRAPH_ADJ_DATA) != OG_SUCCESS) {
                                CM_RESTORE_STACK(session->stack);
                                return OG_ERROR;
                            }
                            walk_header = (graph_adj_data_page_header_t *)(walk_image + PAGE_HEAD_SIZE +
                                sizeof(graph_page_identity_t));
                            {
                                uint16 s;
                                for (s = 0; s < walk_header->slot_count; s++) {
                                    const graph_adj_slot_t *slot = (const graph_adj_slot_t *)(walk_image +
                                        graph_data_itl_limit(DEFAULT_PAGE_SIZE(session)) -
                                        (uint32)(s + 1u) * sizeof(graph_adj_slot_t));
                                    graph_adj_entry_base_t item;
                                    if ((slot->flags & 0x01u) == 0 || (slot->flags & 0x02u) != 0) {
                                        continue;
                                    }
                                    memcpy(&item, walk_image + slot->entry_offset, sizeof(item));
                                    if (item.eid == eid) {
                                        neighbor = item.neighbor_vid;
                                        located = 1;
                                        break;
                                    }
                                }
                            }
                            walk = walk_header->next_page.logical_page_no;
                            CM_RESTORE_STACK(session->stack);
                        }
                    }
                    if (!located || graph_shard_of(neighbor, entry.shard_count, &shard) != 0) {
                        return OG_ERROR;
                    }
                    first = shards[shard].root_locator.logical_page_no;
                    CM_SAVE_STACK(session->stack);
                    before = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
                    if (before == NULL) {
                        CM_RESTORE_STACK(session->stack);
                        return OG_ERROR;
                    }
                }
                {
                    uint32 data_head = first;
                CM_RESTORE_STACK(session->stack);
                OG_RETURN_IFERR(edge_open_mode(session, def, fields.virtual_partition_id, GRAPH_SEG_ADJ_DATA, &data_seg,
                    0));
                while (first != 0xFFFFFFFFU && !found_entry) {
                    uint8 level = 0;
                    uint32 next = 0xFFFFFFFFU;
                    graph_vid_t neighbor = 0;
                    OG_RETURN_IFERR(graph_resolve_page(&data_seg, first, &physical, &level));
                    CM_SAVE_STACK(session->stack);
                    before = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
                    after = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
                    if (before == NULL || after == NULL ||
                        edge_read_copy(session, physical, before, PAGE_TYPE_GRAPH_ADJ_DATA) != OG_SUCCESS) {
                        CM_RESTORE_STACK(session->stack);
                        return OG_ERROR;
                    }
                    memcpy(after, before, DEFAULT_PAGE_SIZE(session));
                    if (graph_data_rewrite_payload(after, DEFAULT_PAGE_SIZE(session), eid, put->payload, put->payload_len,
                        put->sort_key, put->sort_state, put->sort_desc, put->sort_width, &neighbor, &next,
                        &found_entry) != OG_SUCCESS) {
                        CM_RESTORE_STACK(session->stack);
                        return OG_ERROR;
                    }
                    if (found_entry && edge_publish(session, physical, before, after) != OG_SUCCESS) {
                        CM_RESTORE_STACK(session->stack);
                        return OG_ERROR;
                    }
                    if (found_entry && put->ordered && put->sort_desc) {
                        uint32 target = data_head;
                        uint32 walk = target;
                        uint32 guard = 0;
                        int moved = 0;
                        while (walk != 0xFFFFFFFFU && guard < GRAPH_EXCL_CHAIN_CAP) {
                            page_id_t walk_page;
                            uint8 walk_level = 0;
                            uint8 *walk_image;
                            graph_adj_data_page_header_t *walk_header;
                            int64 newest = 0;
                            int64 oldest = 0;
                            uint32 live = 0;
                            guard++;
                            if (graph_resolve_page(&data_seg, walk, &walk_page, &walk_level) != OG_SUCCESS) {
                                CM_RESTORE_STACK(session->stack);
                                return OG_ERROR;
                            }
                            walk_image = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
                            if (walk_image == NULL ||
                                edge_read_copy(session, walk_page, walk_image, PAGE_TYPE_GRAPH_ADJ_DATA) != OG_SUCCESS) {
                                CM_RESTORE_STACK(session->stack);
                                return OG_ERROR;
                            }
                            walk_header = (graph_adj_data_page_header_t *)(walk_image + PAGE_HEAD_SIZE +
                                sizeof(graph_page_identity_t));
                            if (graph_data_ordered_bounds(walk_image, DEFAULT_PAGE_SIZE(session), put->sort_width,
                                &newest, &oldest, &live) != OG_SUCCESS) {
                                CM_RESTORE_STACK(session->stack);
                                return OG_ERROR;
                            }
                            if (live == 0 || put->sort_key >= oldest ||
                                walk_header->next_page.logical_page_no == 0xFFFFFFFFU) {
                                target = walk;
                                break;
                            }
                            walk = walk_header->next_page.logical_page_no;
                        }
                        if (target != first) {
                            int deleted = 0;
                            if (edge_read_copy(session, physical, before, PAGE_TYPE_GRAPH_ADJ_DATA) != OG_SUCCESS) {
                                CM_RESTORE_STACK(session->stack);
                                return OG_ERROR;
                            }
                            memcpy(after, before, DEFAULT_PAGE_SIZE(session));
                            if (graph_data_delete_eid(after, DEFAULT_PAGE_SIZE(session), eid, &deleted) != OG_SUCCESS ||
                                !deleted || edge_stamp_data_delete(session, after, eid) != OG_SUCCESS ||
                                edge_publish(session, physical, before, after) != OG_SUCCESS) {
                                CM_RESTORE_STACK(session->stack);
                                return OG_ERROR;
                            }
                            moved = 1;
                        }
                        CM_RESTORE_STACK(session->stack);
                        if (moved) {
                            return edge_data_append_chain(session, &data_seg, owner, direction, edge_type, schema,
                                version, data_head, neighbor, eid, put);
                        }
                        return OG_SUCCESS;
                    }
                    CM_RESTORE_STACK(session->stack);
                    first = next;
                }
                return found_entry ? OG_SUCCESS : OG_ERROR;
                }
            }
            logical = header->next_page.logical_page_no;
            CM_RESTORE_STACK(session->stack);
            if (hit != OG_SUCCESS && hit != OG_EAGAIN) {
                return OG_ERROR;
            }
        }
        OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "graph edge", "adjacency");
        return OG_ERROR;
    }
    (void)hits;
    (void)count;
    (void)i;
    (void)schema;
    return OG_SUCCESS;
}

static void edge_format_column(knl_column_t *column, knl_cursor_t *cursor, uint32 index, char *out, uint32 cap)
{
    uint32 size = CURSOR_COLUMN_SIZE(cursor, index);

    out[0] = '\0';
    if (column == NULL || size == OG_NULL_VALUE_LEN || size == 0) {
        return;
    }
    if (column->datatype == OG_TYPE_BIGINT && size == sizeof(int64)) {
        (void)snprintf_s(out, cap, cap - 1, "%lld", (long long)(*(int64 *)CURSOR_COLUMN_DATA(cursor, index)));
    } else if ((column->datatype == OG_TYPE_INTEGER || column->datatype == OG_TYPE_UINT32 ||
        column->datatype == OG_TYPE_SMALLINT || column->datatype == OG_TYPE_TINYINT) && size == sizeof(int32)) {
        (void)snprintf_s(out, cap, cap - 1, "%d", *(int32 *)CURSOR_COLUMN_DATA(cursor, index));
    } else if (column->datatype == OG_TYPE_REAL && size == sizeof(double)) {
        (void)snprintf_s(out, cap, cap - 1, "%.17g", *(double *)CURSOR_COLUMN_DATA(cursor, index));
    } else if (column->datatype == OG_TYPE_FLOAT && size == sizeof(float)) {
        (void)snprintf_s(out, cap, cap - 1, "%.9g", (double)(*(float *)CURSOR_COLUMN_DATA(cursor, index)));
    } else if ((column->datatype == OG_TYPE_TIMESTAMP || column->datatype == OG_TYPE_DATE) && size == sizeof(int64)) {
        text_t fmt;
        text_t text;
        char stamp[40];
        cm_str2text((char *)"YYYY-MM-DD HH24:MI:SS", &fmt);
        text.str = stamp;
        text.len = 0;
        if (cm_timestamp2text((timestamp_t) * (int64 *)CURSOR_COLUMN_DATA(cursor, index), &fmt, &text,
            sizeof(stamp)) == OG_SUCCESS) {
            (void)snprintf_s(out, cap, cap - 1, "%s+00:00", stamp);
        }
    } else if (size < cap && memcpy_sp(out, cap, CURSOR_COLUMN_DATA(cursor, index), size) == EOK) {
        out[size] = '\0';
    }
}

static status_t edge_merge_row_props(knl_session_t *session, graph_ddl_def_t *def, uint32 graph_id, uint32 edge_type,
    rowid_t rowid)
{
    char table[GRAPH_NAME_LEN];
    knl_dictionary_t dc;
    knl_cursor_t *cursor = NULL;
    dc_entity_t *entity = NULL;
    bool32 found = OG_FALSE;
    uint32 i;
    uint32 saved = def->prop_count;
    graph_prop_def_t keep[GRAPH_MAX_PROPS];
    int ret = snprintf_s(table, sizeof(table), sizeof(table) - 1, "GET_%u_%u", graph_id, edge_type);

    if (ret < 0 || IS_INVALID_ROWID(rowid)) {
        return OG_SUCCESS;
    }
    memcpy(keep, def->props, sizeof(keep));
    OG_RETURN_IFERR(edge_open_table(session, def->schema, table, &dc));
    entity = DC_ENTITY(&dc);
    CM_SAVE_STACK(session->stack);
    cursor = knl_push_cursor(session);
    cursor->action = CURSOR_ACTION_SELECT;
    cursor->scan_mode = SCAN_MODE_ROWID;
    cursor->rowid = rowid;
    if (knl_open_cursor(session, cursor, &dc) != OG_SUCCESS || knl_fetch_by_rowid(session, cursor, &found) != OG_SUCCESS) {
        knl_close_cursor(session, cursor);
        CM_RESTORE_STACK(session->stack);
        knl_close_dc(&dc);
        return OG_ERROR;
    }
    if (found) {
        def->prop_count = 0;
        for (i = 3; i < entity->column_count && def->prop_count < GRAPH_MAX_PROPS; i++) {
            knl_column_t *column = DC_GET_COLUMN_PTR(entity, i);
            uint32 k;
            int replaced = 0;
            if (column == NULL || column->name == NULL) {
                continue;
            }
            edge_copy(def->props[def->prop_count].name, GRAPH_NAME_LEN, column->name);
            edge_format_column(column, cursor, i, def->props[def->prop_count].value, GRAPH_PROP_VALUE_LEN);
            for (k = 0; k < saved; k++) {
                if (edge_eq(keep[k].name, column->name)) {
                    edge_copy(def->props[def->prop_count].value, GRAPH_PROP_VALUE_LEN, keep[k].value);
                    replaced = 1;
                    break;
                }
            }
            (void)replaced;
            def->prop_count++;
        }
    }
    knl_close_cursor(session, cursor);
    CM_RESTORE_STACK(session->stack);
    knl_close_dc(&dc);
    return OG_SUCCESS;
}

static status_t edge_update_prop_row(knl_session_t *session, graph_ddl_def_t *def, uint32 graph_id, uint32 edge_type,
    rowid_t rowid)
{
    char table[GRAPH_NAME_LEN];
    knl_dictionary_t dc;
    knl_cursor_t *cursor = NULL;
    dc_entity_t *entity = NULL;
    bool32 found = OG_FALSE;
    row_assist_t ra;
    uint32 i;
    uint16 cols[GRAPH_MAX_PROPS];
    uint16 n = 0;
    int ret = snprintf_s(table, sizeof(table), sizeof(table) - 1, "GET_%u_%u", graph_id, edge_type);

    if (ret < 0 || IS_INVALID_ROWID(rowid) || def->prop_count == 0) {
        return OG_SUCCESS;
    }
    OG_RETURN_IFERR(edge_open_table(session, def->schema, table, &dc));
    entity = DC_ENTITY(&dc);
    CM_SAVE_STACK(session->stack);
    cursor = knl_push_cursor(session);
    cursor->action = CURSOR_ACTION_UPDATE;
    cursor->scan_mode = SCAN_MODE_ROWID;
    cursor->rowid = rowid;
    cursor->update_info.data = (char *)cm_push(session->stack, OG_MAX_ROW_SIZE);
    if (cursor->update_info.data == NULL || knl_open_cursor(session, cursor, &dc) != OG_SUCCESS ||
        knl_fetch_by_rowid(session, cursor, &found) != OG_SUCCESS || !found) {
        knl_close_cursor(session, cursor);
        CM_RESTORE_STACK(session->stack);
        knl_close_dc(&dc);
        return OG_ERROR;
    }
    for (i = 3; i < entity->column_count && n < GRAPH_MAX_PROPS; i++) {
        knl_column_t *column = DC_GET_COLUMN_PTR(entity, i);
        if (column != NULL && column->name != NULL && edge_prop(def, column->name) != NULL) {
            cols[n++] = (uint16)i;
        }
    }
    cursor->update_info.count = n;
    row_init(&ra, cursor->update_info.data, OG_MAX_ROW_SIZE, n);
    for (i = 0; i < n; i++) {
        knl_column_t *column = DC_GET_COLUMN_PTR(entity, cols[i]);
        cursor->update_info.columns[i] = cols[i];
        if (edge_put_typed(&ra, column, edge_prop(def, column->name)) != OG_SUCCESS) {
            knl_close_cursor(session, cursor);
            CM_RESTORE_STACK(session->stack);
            knl_close_dc(&dc);
            return OG_ERROR;
        }
    }
    cm_decode_row(cursor->update_info.data, cursor->update_info.offsets, cursor->update_info.lens, NULL);
    if (n > 0 && knl_internal_update(session, cursor) != OG_SUCCESS) {
        knl_close_cursor(session, cursor);
        CM_RESTORE_STACK(session->stack);
        knl_close_dc(&dc);
        return OG_ERROR;
    }
    knl_close_cursor(session, cursor);
    CM_RESTORE_STACK(session->stack);
    knl_close_dc(&dc);
    return OG_SUCCESS;
}

status_t graph_update_edge_prop(knl_handle_t handle, graph_ddl_def_t *def)
{
    knl_session_t *session = (knl_session_t *)handle;
    graph_ref_t graph;
    bool32 found = OG_FALSE;
    graph_eid_t eid = 0;
    graph_vid_t src = 0;
    graph_vid_t dst = 0;
    graph_id_layout_t layout;
    graph_eid_fields_t fields;
    graph_disk_seg_t seg;
    page_id_t physical;
    uint8 level = 0;
    uint8 *image = NULL;
    graph_edge_slot_0_t *body = NULL;
    edge_inline_rt_t rt;
    edge_put_t out_put;
    edge_put_t in_put;
    uint16 bitmap = 0;
    uint8 values[24];
    uint16 written = 0;
    uint32 edge_type = 0;
    uint16 schema_layout = 0;
    rowid_t rowid;

    if (def == NULL || def->graph_name[0] == '\0' || def->prop_count == 0) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "graph edge set");
        return OG_ERROR;
    }
    OG_RETURN_IFERR(graph_require_writer_name(session, def->graph_name));
    memset(&rowid, 0, sizeof(rowid));
    eid = (graph_eid_t)strtoull(def->src_key, NULL, 10);
    OG_RETURN_IFERR(graph_dc_open(session));
    if (graph_dc_find_graph(session, def->graph_name, OG_FALSE, &found, &graph) != OG_SUCCESS || !found) {
        graph_dc_close(session);
        return OG_ERROR;
    }
    graph_dc_close(session);
    layout.virtual_partition_count = graph.virtual_partitions;
    layout.eid_layout = GRAPH_EID_LAYOUT_V1;
    OG_RETURN_IFERR(graph_decode_eid(&layout, eid, &fields));
    OG_RETURN_IFERR(graph_query_edge_ends(session, def->graph_name, graph.virtual_partitions, eid, 0, &src, &dst,
        &found));
    if (!found) {
        return OG_ERROR;
    }
    OG_RETURN_IFERR(edge_open(session, def, fields.virtual_partition_id, GRAPH_SEG_EDGE, &seg));
    OG_RETURN_IFERR(graph_resolve_page(&seg, fields.logical_page_no, &physical, &level));
    CM_SAVE_STACK(session->stack);
    image = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
    if (image == NULL || edge_read_copy(session, physical, image, PAGE_TYPE_GRAPH_EDGE) != OG_SUCCESS) {
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    body = (graph_edge_slot_0_t *)graph_edge_slot_bytes(image, DEFAULT_PAGE_SIZE(session), fields.slot_id);
    if (body == NULL) {
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    edge_type = body->meta.edge_type_id;
    schema_layout = body->meta.schema_layout_id;
    rowid = body->property_rowid;
    CM_RESTORE_STACK(session->stack);
    OG_RETURN_IFERR(edge_load_inline(session, graph.graph_id, schema_layout, &rt));
    OG_RETURN_IFERR(edge_merge_row_props(session, def, graph.graph_id, edge_type, rowid));
    if (session->rm->txn == NULL && tx_begin(session) != OG_SUCCESS) {
        return OG_ERROR;
    }
    if (rt.edge_n > 0) {
        if (edge_encode_proj(rt.edge, rt.edge_n, def, &bitmap, values, sizeof(values), &written) != OG_SUCCESS) {
            OG_THROW_ERROR(ERR_INVALID_PARAMETER, "inline overflow");
            return OG_ERROR;
        }
        OG_RETURN_IFERR(edge_write_inline(session, physical, fields.slot_id, values, written));
    }
    if (edge_fill_put(&rt, GRAPH_ADJ_DIR_OUT, def, &out_put) != OG_SUCCESS ||
        edge_fill_put(&rt, GRAPH_ADJ_DIR_IN, def, &in_put) != OG_SUCCESS) {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "inline overflow");
        return OG_ERROR;
    }
    OG_RETURN_IFERR(edge_update_dir_copy(session, def, src, GRAPH_ADJ_DIR_OUT, edge_type, schema_layout, eid, &out_put));
    OG_RETURN_IFERR(edge_update_dir_copy(session, def, dst, GRAPH_ADJ_DIR_IN, edge_type, schema_layout, eid, &in_put));
    return edge_update_prop_row(session, def, graph.graph_id, edge_type, rowid);
}

status_t graph_query_neighbors(knl_handle_t handle, const char *graph_name, const char *schema, graph_vid_t vid,
    uint8 direction, uint32 edge_type, uint16 schema_layout_id, uint64 query_scn, void *hits, uint32 cap,
    uint32 *count)
{
    return graph_query_neighbors_ex(handle, graph_name, schema, vid, direction, edge_type, schema_layout_id, query_scn,
        NULL, hits, cap, count);
}

status_t graph_query_neighbors_ex(knl_handle_t handle, const char *graph_name, const char *schema, graph_vid_t vid,
    uint8 direction, uint32 edge_type, uint16 schema_layout_id, uint64 query_scn, const graph_adj_filter_t *filter,
    void *hits, uint32 cap, uint32 *count)
{
    knl_session_t *session = (knl_session_t *)handle;
    graph_ddl_def_t def;
    page_id_t physical;
    uint16 slot_id = 0;
    uint16 generation = 0;
    graph_vertex_slot_0_t slot;
    errno_t err;

    *count = 0;
    err = memset_sp(&def, sizeof(def), 0, sizeof(def));
    knl_securec_check(err);
    edge_copy(def.graph_name, GRAPH_NAME_LEN, graph_name);
    if (schema != NULL) {
        edge_copy(def.schema, GRAPH_SCHEMA_LEN, schema);
    }
    if (filter != NULL && filter->set) {
        def.filter_set = 1;
        edge_copy(def.filter_prop, GRAPH_NAME_LEN, filter->prop);
        edge_copy(def.filter_value, GRAPH_PROP_VALUE_LEN, filter->value);
        if ((def.filter_value[0] == '\'' || def.filter_value[0] == '"') && def.filter_value[1] != '\0') {
            uint32 n = (uint32)strlen(def.filter_value);
            if (n >= 2 && def.filter_value[n - 1] == def.filter_value[0]) {
                memmove(def.filter_value, def.filter_value + 1, n - 2);
                def.filter_value[n - 2] = '\0';
            }
        }
        if (filter->cmp == 1) {
            edge_copy(def.filter_op, sizeof(def.filter_op), "=");
        } else if (filter->cmp == 2) {
            edge_copy(def.filter_op, sizeof(def.filter_op), "<>");
        } else if (filter->cmp == 3) {
            edge_copy(def.filter_op, sizeof(def.filter_op), "<");
        } else if (filter->cmp == 4) {
            edge_copy(def.filter_op, sizeof(def.filter_op), "<=");
        } else if (filter->cmp == 5) {
            edge_copy(def.filter_op, sizeof(def.filter_op), ">");
        } else if (filter->cmp == 6) {
            edge_copy(def.filter_op, sizeof(def.filter_op), ">=");
        }
    }
    {
        graph_ref_t graph;
        graph_vid_fields_t fields;
        bool32 found = OG_FALSE;
        if (graph_decode_vid(vid, &fields) == OG_SUCCESS &&
            graph_dc_find_graph(session, graph_name, OG_FALSE, &found, &graph) == OG_SUCCESS && found) {
            OG_RETURN_IFERR(graph_require_readable(session, graph.graph_id, fields.virtual_partition_id));
        }
    }
    OG_RETURN_IFERR(edge_load_vertex_scn(session, &def, vid, query_scn, &physical, &slot_id, &slot, &generation));
    return edge_scan_one(session, &def, vid, direction, edge_type, schema_layout_id, &slot, query_scn,
        (graph_adj_hit_t *)hits, cap, count);
}

status_t graph_query_edge_prop(knl_handle_t handle, const char *graph_name, const char *schema, uint32 graph_id,
    uint32 edge_type, uint32 virtual_partitions, uint64 eid, const char *prop_name, uint64 query_scn, char *out,
    uint32 cap, bool32 *is_null)
{
    knl_session_t *session = (knl_session_t *)handle;
    graph_ddl_def_t def;
    graph_id_layout_t layout;
    graph_eid_fields_t fields;
    graph_disk_seg_t seg;
    page_id_t physical;
    uint8 level = 0;
    uint8 *image = NULL;
    graph_edge_slot_0_t *body = NULL;
    rowid_t property_rowid;
    char table[GRAPH_NAME_LEN];
    knl_dictionary_t dc;
    knl_cursor_t *cursor = NULL;
    dc_entity_t *entity = NULL;
    bool32 found = OG_FALSE;
    uint32 i;
    int ret;
    errno_t err;

    *is_null = OG_TRUE;
    out[0] = '\0';
    err = memset_sp(&def, sizeof(def), 0, sizeof(def));
    knl_securec_check(err);
    edge_copy(def.graph_name, GRAPH_NAME_LEN, graph_name);
    if (schema != NULL) {
        edge_copy(def.schema, GRAPH_SCHEMA_LEN, schema);
    }
    layout.virtual_partition_count = virtual_partitions;
    layout.eid_layout = GRAPH_EID_LAYOUT_V1;
    if (graph_decode_eid(&layout, eid, &fields) != OG_SUCCESS) {
        return OG_SUCCESS;
    }
    if (query_scn != 0) {
        knl_set_session_scn(session, query_scn);
    }
    OG_RETURN_IFERR(edge_open(session, &def, fields.virtual_partition_id, GRAPH_SEG_EDGE, &seg));
    OG_RETURN_IFERR(graph_resolve_page(&seg, fields.logical_page_no, &physical, &level));
    CM_SAVE_STACK(session->stack);
    image = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
    if (image == NULL || graph_read_cr_image(session, physical, query_scn == 0 ? session->query_scn : query_scn, image,
        PAGE_TYPE_GRAPH_EDGE) != OG_SUCCESS) {
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    g_graph_edge_slot_reads++;
    body = (graph_edge_slot_0_t *)graph_edge_slot_bytes(image, DEFAULT_PAGE_SIZE(session), fields.slot_id);
    if (body == NULL || IS_INVALID_ROWID(body->property_rowid)) {
        CM_RESTORE_STACK(session->stack);
        return OG_SUCCESS;
    }
    property_rowid = body->property_rowid;
    CM_RESTORE_STACK(session->stack);
    ret = snprintf_s(table, sizeof(table), sizeof(table) - 1, "GET_%u_%u", graph_id, edge_type);
    if (ret < 0 || edge_open_table(session, def.schema, table, &dc) != OG_SUCCESS) {
        cm_reset_error();
        return OG_SUCCESS;
    }
    entity = DC_ENTITY(&dc);
    {
        CM_SAVE_STACK(session->stack);
        cursor = knl_push_cursor(session);
        cursor->action = CURSOR_ACTION_SELECT;
        cursor->scan_mode = SCAN_MODE_ROWID;
        cursor->rowid = property_rowid;
    if (knl_open_cursor(session, cursor, &dc) != OG_SUCCESS) {
        knl_close_cursor(session, cursor);
        CM_RESTORE_STACK(session->stack);
        knl_close_dc(&dc);
        return OG_ERROR;
    }
    cursor->isolevel = ISOLATION_READ_COMMITTED;
    cursor->query_scn = query_scn == 0 ? session->query_scn : query_scn;
    cursor->ssn = (session->rm == NULL) ? 1 : session->rm->ssn + 1;
    if (knl_fetch_by_rowid(session, cursor, &found) != OG_SUCCESS) {
        knl_close_cursor(session, cursor);
        CM_RESTORE_STACK(session->stack);
        knl_close_dc(&dc);
        return OG_ERROR;
    }
    if (found) {
        for (i = 3; i < entity->column_count; i++) {
            knl_column_t *column = DC_GET_COLUMN_PTR(entity, i);
            uint32 size;
            if (column == NULL || column->name == NULL || !edge_eq(column->name, prop_name)) {
                continue;
            }
            size = CURSOR_COLUMN_SIZE(cursor, i);
            if (size == OG_NULL_VALUE_LEN) {
                break;
            }
            *is_null = OG_FALSE;
            if (column->datatype == OG_TYPE_BIGINT && size == sizeof(int64)) {
                (void)snprintf_s(out, cap, cap - 1, "%lld", (long long)(*(int64 *)CURSOR_COLUMN_DATA(cursor, i)));
            } else if ((column->datatype == OG_TYPE_INTEGER || column->datatype == OG_TYPE_UINT32 ||
                column->datatype == OG_TYPE_SMALLINT || column->datatype == OG_TYPE_TINYINT) &&
                size == sizeof(int32)) {
                (void)snprintf_s(out, cap, cap - 1, "%d", *(int32 *)CURSOR_COLUMN_DATA(cursor, i));
            } else if (column->datatype == OG_TYPE_REAL && size == sizeof(double)) {
                (void)snprintf_s(out, cap, cap - 1, "%.17g", *(double *)CURSOR_COLUMN_DATA(cursor, i));
            } else if (column->datatype == OG_TYPE_FLOAT && size == sizeof(float)) {
                (void)snprintf_s(out, cap, cap - 1, "%.9g", (double)(*(float *)CURSOR_COLUMN_DATA(cursor, i)));
            } else if ((column->datatype == OG_TYPE_TIMESTAMP || column->datatype == OG_TYPE_DATE) &&
                size == sizeof(int64)) {
                int64 unix_us = *(int64 *)CURSOR_COLUMN_DATA(cursor, i) + CM_UNIX_EPOCH;
                text_t fmt;
                text_t text;
                char stamp[40];
                cm_str2text((char *)"YYYY-MM-DD HH24:MI:SS", &fmt);
                text.str = stamp;
                text.len = 0;
                if (cm_timestamp2text((timestamp_t) * (int64 *)CURSOR_COLUMN_DATA(cursor, i), &fmt, &text,
                    sizeof(stamp)) == OG_SUCCESS) {
                    (void)snprintf_s(out, cap, cap - 1, "%s+00:00", stamp);
                } else {
                    (void)snprintf_s(out, cap, cap - 1, "%lld", (long long)unix_us);
                }
            } else if (size < cap) {
                if (memcpy_sp(out, cap, CURSOR_COLUMN_DATA(cursor, i), size) == EOK) {
                    out[size] = '\0';
                }
            }
            break;
        }
    }
        knl_close_cursor(session, cursor);
        CM_RESTORE_STACK(session->stack);
    }
    knl_close_dc(&dc);
    return OG_SUCCESS;
}

static status_t edge_delete_dir_copy(knl_session_t *session, graph_ddl_def_t *def, graph_vid_t owner, uint8 direction,
    uint32 edge_type, graph_eid_t eid)
{
    page_id_t physical;
    uint16 slot_id = 0;
    uint16 generation = 0;
    graph_vertex_slot_0_t slot;
    graph_vid_fields_t fields;
    graph_disk_seg_t seg;
    uint8 *before = NULL;
    uint8 *after = NULL;
    uint8 mode;

    OG_RETURN_IFERR(edge_load_vertex(session, def, owner, &physical, &slot_id, &slot, &generation));
    mode = edge_mode_of(&slot, direction);
    if (mode == GRAPH_ADJ_MODE_NONE) {
        return OG_SUCCESS;
    }
    if (mode == GRAPH_ADJ_MODE_PACKED) {
        graph_adj_descriptor_t desc = direction == GRAPH_ADJ_DIR_IN ? slot.in_adj : slot.out_adj;
        uint32 left = 0;
        int owner_gone = 0;
        OG_RETURN_IFERR(graph_decode_vid(owner, &fields));
        OG_RETURN_IFERR(edge_open(session, def, fields.virtual_partition_id, GRAPH_SEG_ADJ_DIRECTORY, &seg));
        OG_RETURN_IFERR(edge_map(&seg, desc.root.logical_page_no, &physical));
        CM_SAVE_STACK(session->stack);
        before = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
        after = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
        if (before == NULL || after == NULL ||
            edge_read_copy(session, physical, before, PAGE_TYPE_GRAPH_ADJ_DIR) != OG_SUCCESS) {
            CM_RESTORE_STACK(session->stack);
            return OG_ERROR;
        }
        memcpy(after, before, DEFAULT_PAGE_SIZE(session));
        if (graph_packed_remove(after, DEFAULT_PAGE_SIZE(session), owner, edge_type, eid) != OG_SUCCESS) {
            CM_RESTORE_STACK(session->stack);
            return OG_ERROR;
        }
        if (graph_packed_count(after, DEFAULT_PAGE_SIZE(session), owner, edge_type, &left) != OG_SUCCESS) {
            CM_RESTORE_STACK(session->stack);
            return OG_ERROR;
        }
        owner_gone = !graph_packed_has_owner(after, DEFAULT_PAGE_SIZE(session), owner);
        (void)left;
        {
            graph_adj_dir_page_header_t *dir_header =
                (graph_adj_dir_page_header_t *)(after + PAGE_HEAD_SIZE + sizeof(graph_page_identity_t));
            graph_adj_object_slot_t *held = NULL;
            uint16 i;
            uint8 itl_id;
            pcr_itl_t itl;
            undo_page_info_t *undo_page = NULL;

            for (i = 0; i < dir_header->object_count; i++) {
                graph_adj_object_slot_t *cand = (graph_adj_object_slot_t *)(after + edge_itl_limit(DEFAULT_PAGE_SIZE(session)) -
                    (uint32)(i + 1u) * sizeof(graph_adj_object_slot_t));
                graph_shared_owner_header_t *owner_hdr;
                if (cand->object_length < sizeof(*owner_hdr) ||
                    (uint32)cand->object_offset + sizeof(*owner_hdr) > DEFAULT_PAGE_SIZE(session)) {
                    continue;
                }
                owner_hdr = (graph_shared_owner_header_t *)(after + cand->object_offset);
                if (owner_hdr->owner_vid == owner) {
                    held = cand;
                    break;
                }
            }
            itl_id = edge_pick_shared_itl(session, after, dir_header);
            if (held == NULL || itl_id == 0xFF) {
                CM_RESTORE_STACK(session->stack);
                OG_THROW_ERROR(ERR_INVALID_PARAMETER, "adjacency itl");
                return OG_ERROR;
            }
            if (session->rm->txn == NULL && tx_begin(session) != OG_SUCCESS) {
                CM_RESTORE_STACK(session->stack);
                return OG_ERROR;
            }
            if (undo_prepare(session, 64, OG_TRUE, OG_FALSE) != OG_SUCCESS) {
                CM_RESTORE_STACK(session->stack);
                return OG_ERROR;
            }
            undo_page = UNDO_GET_PAGE_INFO(session, OG_TRUE);
            itl = g_init_pcr_itl;
            tx_init_pcr_itl(session, &itl, &undo_page->undo_rid, session->rm->xid, session->rm->ssn);
            held->itl_id = itl_id;
            if (dir_header->itl_count <= itl_id) {
                dir_header->itl_count = (uint8)(itl_id + 1u);
            }
            memcpy(after + edge_itl_limit(DEFAULT_PAGE_SIZE(session)) + (uint32)itl_id * sizeof(pcr_itl_t), &itl,
                sizeof(itl));
        }
        if (edge_publish(session, physical, before, after) != OG_SUCCESS) {
            CM_RESTORE_STACK(session->stack);
            return OG_ERROR;
        }
        CM_RESTORE_STACK(session->stack);
        if (owner_gone) {
            graph_adj_locator_t empty;
            memset(&empty, 0, sizeof(empty));
            OG_RETURN_IFERR(edge_load_vertex(session, def, owner, &physical, &slot_id, &slot, &generation));
            return edge_store_descriptor(session, physical, slot_id, direction, GRAPH_ADJ_MODE_NONE, empty);
        }
        return OG_SUCCESS;
    }
    if (mode == GRAPH_ADJ_MODE_EXTERNAL || mode == GRAPH_ADJ_MODE_SHARDED) {
        graph_adj_descriptor_t desc = direction == GRAPH_ADJ_DIR_IN ? slot.in_adj : slot.out_adj;
        graph_disk_seg_t data_seg;
        uint32 logical;
        uint32 version = 0;
        uint32 steps = 0;
        int found_entry = 0;

        OG_RETURN_IFERR(graph_decode_vid(owner, &fields));
        OG_RETURN_IFERR(edge_open(session, def, fields.virtual_partition_id, GRAPH_SEG_ADJ_DIRECTORY, &seg));
        logical = desc.root.logical_page_no;
        while (logical != 0xFFFFFFFFU && steps < GRAPH_EXCL_CHAIN_CAP && !found_entry) {
            graph_adj_dir_page_header_t *header = NULL;
            graph_adj_dir_entry_t entry;
            uint16 dir_slot = 0;
            status_t hit;
            uint32 first = 0;

            steps++;
            OG_RETURN_IFERR(edge_map(&seg, logical, &physical));
            CM_SAVE_STACK(session->stack);
            before = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
            if (before == NULL || edge_read_copy(session, physical, before, PAGE_TYPE_GRAPH_ADJ_DIR) != OG_SUCCESS) {
                CM_RESTORE_STACK(session->stack);
                return OG_ERROR;
            }
            header = (graph_adj_dir_page_header_t *)(before + PAGE_HEAD_SIZE + sizeof(graph_page_identity_t));
            if (version == 0) {
                version = header->directory_version;
            }
            hit = graph_excl_find_type(before, DEFAULT_PAGE_SIZE(session), owner, direction, version, edge_type,
                &dir_slot, &entry);
            if (hit == OG_SUCCESS && ((entry.flags & GRAPH_DIR_FLAG_MIGRATING) != 0 || entry.shard_count > 1 ||
                entry.root_locator.object_slot == GRAPH_LOCATOR_DATA_PAGE)) {
                first = entry.root_locator.logical_page_no;
                CM_RESTORE_STACK(session->stack);
                if ((entry.flags & GRAPH_DIR_FLAG_MIGRATING) != 0) {
                    graph_adj_migration_t migration;
                    OG_RETURN_IFERR(edge_read_migration(session, &seg, &entry.root_locator, &migration));
                    first = migration.old_root.logical_page_no;
                } else if (entry.shard_count > 1) {
                    graph_adj_shard_entry_t shards[256];
                    uint16 shard;
                    int located = 0;
                    OG_RETURN_IFERR(edge_read_shards(session, &seg, &entry.root_locator, entry.shard_count, shards));
                    OG_RETURN_IFERR(edge_open_mode(session, def, fields.virtual_partition_id, GRAPH_SEG_ADJ_DATA,
                        &data_seg, 0));
                    for (shard = 0; shard < entry.shard_count && !located; shard++) {
                        uint32 walk = shards[shard].root_locator.logical_page_no;
                        uint32 guard = 0;
                        while (walk != 0xFFFFFFFFU && guard < GRAPH_EXCL_CHAIN_CAP && !located) {
                            page_id_t walk_page;
                            uint8 walk_level = 0;
                            uint8 *walk_image;
                            graph_adj_data_page_header_t *walk_header;
                            uint16 s;
                            guard++;
                            OG_RETURN_IFERR(graph_resolve_page(&data_seg, walk, &walk_page, &walk_level));
                            CM_SAVE_STACK(session->stack);
                            walk_image = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
                            if (walk_image == NULL ||
                                edge_read_copy(session, walk_page, walk_image, PAGE_TYPE_GRAPH_ADJ_DATA) != OG_SUCCESS) {
                                CM_RESTORE_STACK(session->stack);
                                return OG_ERROR;
                            }
                            walk_header = (graph_adj_data_page_header_t *)(walk_image + PAGE_HEAD_SIZE +
                                sizeof(graph_page_identity_t));
                            for (s = 0; s < walk_header->slot_count; s++) {
                                const graph_adj_slot_t *slot = (const graph_adj_slot_t *)(walk_image +
                                    graph_data_itl_limit(DEFAULT_PAGE_SIZE(session)) -
                                    (uint32)(s + 1u) * sizeof(graph_adj_slot_t));
                                graph_adj_entry_base_t item;
                                if ((slot->flags & 0x01u) == 0 || (slot->flags & 0x02u) != 0) {
                                    continue;
                                }
                                memcpy(&item, walk_image + slot->entry_offset, sizeof(item));
                                if (item.eid == eid) {
                                    first = shards[shard].root_locator.logical_page_no;
                                    located = 1;
                                    break;
                                }
                            }
                            walk = walk_header->next_page.logical_page_no;
                            CM_RESTORE_STACK(session->stack);
                        }
                    }
                    if (!located) {
                        return OG_ERROR;
                    }
                }
                OG_RETURN_IFERR(edge_open_mode(session, def, fields.virtual_partition_id, GRAPH_SEG_ADJ_DATA, &data_seg,
                    0));
                while (first != 0xFFFFFFFFU && !found_entry) {
                    uint8 level = 0;
                    graph_adj_data_page_header_t *data_header;
                    OG_RETURN_IFERR(graph_resolve_page(&data_seg, first, &physical, &level));
                    CM_SAVE_STACK(session->stack);
                    before = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
                    after = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
                    if (before == NULL || after == NULL ||
                        edge_read_copy(session, physical, before, PAGE_TYPE_GRAPH_ADJ_DATA) != OG_SUCCESS) {
                        CM_RESTORE_STACK(session->stack);
                        return OG_ERROR;
                    }
                    memcpy(after, before, DEFAULT_PAGE_SIZE(session));
                    if (graph_data_delete_eid(after, DEFAULT_PAGE_SIZE(session), eid, &found_entry) != OG_SUCCESS) {
                        CM_RESTORE_STACK(session->stack);
                        return OG_ERROR;
                    }
                    if (found_entry && (edge_stamp_data_delete(session, after, eid) != OG_SUCCESS ||
                        edge_publish(session, physical, before, after) != OG_SUCCESS)) {
                        CM_RESTORE_STACK(session->stack);
                        return OG_ERROR;
                    }
                    data_header = (graph_adj_data_page_header_t *)(after + PAGE_HEAD_SIZE +
                        sizeof(graph_page_identity_t));
                    first = data_header->next_page.logical_page_no;
                    CM_RESTORE_STACK(session->stack);
                }
                return found_entry ? OG_SUCCESS : OG_ERROR;
            }
            logical = header->next_page.logical_page_no;
            CM_RESTORE_STACK(session->stack);
            if (hit != OG_SUCCESS && hit != OG_EAGAIN) {
                return OG_ERROR;
            }
        }
        OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "graph edge", "adjacency");
        return OG_ERROR;
    }
    OG_THROW_ERROR(ERR_CAPABILITY_NOT_SUPPORT, "adjacency mode");
    return OG_ERROR;
}

status_t graph_delete_edge(knl_handle_t handle, graph_ddl_def_t *def)
{
    knl_session_t *session = (knl_session_t *)handle;
    graph_ref_t graph;
    bool32 found = OG_FALSE;
    graph_eid_t eid = 0;
    graph_vid_t src = 0;
    graph_vid_t dst = 0;
    graph_id_layout_t layout;
    graph_eid_fields_t fields;
    graph_disk_seg_t seg;
    page_id_t physical;
    uint8 level = 0;
    uint8 *before = NULL;
    uint8 *after = NULL;
    graph_edge_slot_0_t *body = NULL;
    uint32 edge_type = 0;

    if (def == NULL || def->graph_name[0] == '\0') {
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "graph edge delete");
        return OG_ERROR;
    }
    OG_RETURN_IFERR(graph_require_writer_name(session, def->graph_name));
    eid = (graph_eid_t)strtoull(def->src_key, NULL, 10);
    OG_RETURN_IFERR(graph_dc_open(session));
    if (graph_dc_find_graph(session, def->graph_name, OG_FALSE, &found, &graph) != OG_SUCCESS || !found) {
        graph_dc_close(session);
        return OG_ERROR;
    }
    graph_dc_close(session);
    layout.virtual_partition_count = graph.virtual_partitions;
    layout.eid_layout = GRAPH_EID_LAYOUT_V1;
    OG_RETURN_IFERR(graph_decode_eid(&layout, eid, &fields));
    OG_RETURN_IFERR(graph_query_edge_ends(session, def->graph_name, graph.virtual_partitions, eid, 0, &src, &dst,
        &found));
    if (!found) {
        OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "graph edge", def->src_key);
        return OG_ERROR;
    }
    if (session->rm->txn == NULL && tx_begin(session) != OG_SUCCESS) {
        return OG_ERROR;
    }
    OG_RETURN_IFERR(edge_open(session, def, fields.virtual_partition_id, GRAPH_SEG_EDGE, &seg));
    OG_RETURN_IFERR(graph_resolve_page(&seg, fields.logical_page_no, &physical, &level));
    CM_SAVE_STACK(session->stack);
    before = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
    after = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
    if (before == NULL || after == NULL ||
        edge_read_copy(session, physical, before, PAGE_TYPE_GRAPH_EDGE) != OG_SUCCESS) {
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    memcpy(after, before, DEFAULT_PAGE_SIZE(session));
    body = (graph_edge_slot_0_t *)graph_edge_slot_bytes(after, DEFAULT_PAGE_SIZE(session), fields.slot_id);
    if (body == NULL || (body->meta.flags & GRAPH_EDGE_FLAG_DELETED) != 0) {
        CM_RESTORE_STACK(session->stack);
        OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "graph edge", def->src_key);
        return OG_ERROR;
    }
    edge_type = body->meta.edge_type_id;
    body->meta.flags = (uint16)(body->meta.flags | GRAPH_EDGE_FLAG_DELETED);
    {
        graph_edge_page_header_t *edge_header = graph_edge_header(after, DEFAULT_PAGE_SIZE(session));
        uint8 itl_id = 0xFF;
        uint8 i;
        pcr_itl_t itl;
        undo_page_info_t *undo_page = NULL;

        if (edge_header == NULL) {
            CM_RESTORE_STACK(session->stack);
            return OG_ERROR;
        }
        if (session->rm != NULL) {
            for (i = 0; i < edge_header->itl_count; i++) {
                pcr_itl_t *held = (pcr_itl_t *)(after + edge_header->itl_offset + (uint32)i * sizeof(pcr_itl_t));
                if (held->is_active && held->xid.value == session->rm->xid.value) {
                    itl_id = i;
                    break;
                }
            }
        }
        if (itl_id == 0xFF) {
            for (i = 0; i < edge_header->itl_count; i++) {
                pcr_itl_t *held = (pcr_itl_t *)(after + edge_header->itl_offset + (uint32)i * sizeof(pcr_itl_t));
                txn_info_t info;
                if (held->is_active) {
                    tx_get_pcr_itl_info(session, OG_FALSE, held, &info);
                    if (info.status != (uint8)XACT_END) {
                        continue;
                    }
                }
                itl_id = i;
                break;
            }
        }
        if (itl_id == 0xFF && edge_header->itl_count < edge_header->itl_capacity) {
            itl_id = edge_header->itl_count;
        }
        if (itl_id == 0xFF) {
            CM_RESTORE_STACK(session->stack);
            OG_THROW_ERROR(ERR_INVALID_PARAMETER, "edge itl");
            return OG_ERROR;
        }
        if (undo_prepare(session, 64, OG_TRUE, OG_FALSE) != OG_SUCCESS) {
            CM_RESTORE_STACK(session->stack);
            return OG_ERROR;
        }
        undo_page = UNDO_GET_PAGE_INFO(session, OG_TRUE);
        itl = g_init_pcr_itl;
        tx_init_pcr_itl(session, &itl, &undo_page->undo_rid, session->rm->xid, session->rm->ssn);
        body->meta.itl_id = itl_id;
        if (edge_header->itl_count <= itl_id) {
            edge_header->itl_count = (uint8)(itl_id + 1u);
        }
        memcpy(after + edge_header->itl_offset + (uint32)itl_id * sizeof(pcr_itl_t), &itl, sizeof(itl));
    }
    if (edge_publish(session, physical, before, after) != OG_SUCCESS) {
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    CM_RESTORE_STACK(session->stack);
    OG_RETURN_IFERR(edge_delete_dir_copy(session, def, src, GRAPH_ADJ_DIR_OUT, edge_type, eid));
    return edge_delete_dir_copy(session, def, dst, GRAPH_ADJ_DIR_IN, edge_type, eid);
}

status_t graph_query_edge_ends(knl_handle_t handle, const char *graph_name, uint32 virtual_partitions, uint64 eid,
    uint64 query_scn, graph_vid_t *src_vid, graph_vid_t *dst_vid, bool32 *found)
{
    knl_session_t *session = (knl_session_t *)handle;
    graph_ddl_def_t def;
    graph_id_layout_t layout;
    graph_eid_fields_t fields;
    graph_disk_seg_t seg;
    page_id_t physical;
    uint8 level = 0;
    uint8 *image = NULL;
    graph_edge_slot_0_t *body = NULL;
    errno_t err;

    *found = OG_FALSE;
    *src_vid = 0;
    *dst_vid = 0;
    err = memset_sp(&def, sizeof(def), 0, sizeof(def));
    knl_securec_check(err);
    edge_copy(def.graph_name, GRAPH_NAME_LEN, graph_name);
    layout.virtual_partition_count = virtual_partitions;
    layout.eid_layout = GRAPH_EID_LAYOUT_V1;
    if (graph_decode_eid(&layout, eid, &fields) != OG_SUCCESS) {
        return OG_SUCCESS;
    }
    if (query_scn != 0) {
        knl_set_session_scn(session, query_scn);
    }
    OG_RETURN_IFERR(edge_open(session, &def, fields.virtual_partition_id, GRAPH_SEG_EDGE, &seg));
    OG_RETURN_IFERR(graph_resolve_page(&seg, fields.logical_page_no, &physical, &level));
    CM_SAVE_STACK(session->stack);
    image = (uint8 *)cm_push(session->stack, DEFAULT_PAGE_SIZE(session));
    if (image == NULL || edge_read_copy(session, physical, image, PAGE_TYPE_GRAPH_EDGE) != OG_SUCCESS) {
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    body = (graph_edge_slot_0_t *)graph_edge_slot_bytes(image, DEFAULT_PAGE_SIZE(session), fields.slot_id);
    if (body != NULL && body->src_vid != 0 && body->dst_vid != 0 &&
        (body->meta.flags & GRAPH_EDGE_FLAG_DELETED) == 0) {
        *src_vid = body->src_vid;
        *dst_vid = body->dst_vid;
        *found = OG_TRUE;
    }
    CM_RESTORE_STACK(session->stack);
    return OG_SUCCESS;
}

static int edge_itl_foreign_active(knl_session_t *session, pcr_itl_t *itl, uint64 *xid)
{
    txn_info_t info;

    if (itl == NULL || !itl->is_active) {
        return 0;
    }
    if (session->rm != NULL && session->rm->txn != NULL && itl->xid.value == session->rm->xid.value) {
        return 0;
    }
    tx_get_pcr_itl_info(session, OG_FALSE, itl, &info);
    if (info.status == (uint8)XACT_END) {
        return 0;
    }
    *xid = itl->xid.value;
    return 1;
}

status_t graph_adj_foreign_pending(knl_handle_t handle, const char *graph_name, graph_vid_t vid, int *pending,
    uint64 *xid)
{
    knl_session_t *session = (knl_session_t *)handle;
    graph_ddl_def_t def;
    graph_vid_fields_t fields;
    page_id_t physical;
    uint16 slot_id = 0;
    uint16 generation = 0;
    graph_vertex_slot_0_t loaded;
    uint8 *image = NULL;
    graph_vertex_slot_0_t *slot = NULL;
    graph_vertex_page_header_t *header = NULL;
    uint32 page_size = DEFAULT_PAGE_SIZE(session);
    uint8 level = 0;
    errno_t err;

    *pending = 0;
    *xid = 0;
    err = memset_sp(&def, sizeof(def), 0, sizeof(def));
    knl_securec_check(err);
    edge_copy(def.graph_name, GRAPH_NAME_LEN, graph_name);
    OG_RETURN_IFERR(graph_decode_vid(vid, &fields));
    OG_RETURN_IFERR(edge_load_vertex(session, &def, vid, &physical, &slot_id, &loaded, &generation));
    CM_SAVE_STACK(session->stack);
    image = (uint8 *)cm_push(session->stack, page_size);
    if (image == NULL || edge_read_copy(session, physical, image, PAGE_TYPE_GRAPH_VERTEX) != OG_SUCCESS) {
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    header = graph_slot_header(image, page_size);
    slot = (graph_vertex_slot_0_t *)graph_slot_bytes(image, page_size, slot_id);
    if (header == NULL || slot == NULL) {
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    if (slot->meta.itl_id != GRAPH_ITL_DETACHED && slot->meta.itl_id < header->itl_capacity) {
        pcr_itl_t *itl = (pcr_itl_t *)(image + header->itl_offset + (uint32)slot->meta.itl_id * sizeof(pcr_itl_t));
        if (edge_itl_foreign_active(session, itl, xid)) {
            *pending = 1;
            CM_RESTORE_STACK(session->stack);
            return OG_SUCCESS;
        }
    }
    {
        graph_disk_seg_t dir_seg;
        uint32 hwm = 0;
        uint32 logical;

        /* Last-edge delete clears the vertex descriptor, so the deleted object is found by owner. */
        if (edge_open_mode(session, &def, fields.virtual_partition_id, GRAPH_SEG_ADJ_DIRECTORY, &dir_seg, 0) ==
            OG_SUCCESS && edge_read_hwm(&dir_seg, &hwm) == OG_SUCCESS) {
            for (logical = 1; logical < hwm; logical++) {
                page_id_t dir_page;
                uint8 *dir_image;
                uint16 i;
                if (graph_resolve_page(&dir_seg, logical, &dir_page, &level) != OG_SUCCESS) {
                    cm_reset_error();
                    continue;
                }
                dir_image = (uint8 *)cm_push(session->stack, page_size);
                if (dir_image == NULL ||
                    edge_read_copy(session, dir_page, dir_image, PAGE_TYPE_GRAPH_ADJ_DIR) != OG_SUCCESS) {
                    if (dir_image != NULL) {
                        cm_pop(session->stack);
                    }
                    cm_reset_error();
                    continue;
                }
                {
                    graph_adj_dir_page_header_t *dir_header =
                        (graph_adj_dir_page_header_t *)(dir_image + PAGE_HEAD_SIZE + sizeof(graph_page_identity_t));
                    if ((dir_header->flags & GRAPH_ADJ_F_SHARED) != 0) {
                        for (i = 0; i < dir_header->object_count; i++) {
                            graph_adj_object_slot_t *cand = (graph_adj_object_slot_t *)(dir_image +
                                edge_itl_limit(page_size) - (uint32)(i + 1u) * sizeof(graph_adj_object_slot_t));
                            graph_shared_owner_header_t *owner_hdr;
                            pcr_itl_t *itl;
                            if (cand->object_length < sizeof(*owner_hdr) ||
                                (uint32)cand->object_offset + sizeof(*owner_hdr) > page_size) {
                                continue;
                            }
                            owner_hdr = (graph_shared_owner_header_t *)(dir_image + cand->object_offset);
                            if (owner_hdr->owner_vid != vid || cand->itl_id >= dir_header->itl_count) {
                                continue;
                            }
                            itl = (pcr_itl_t *)(dir_image + edge_itl_limit(page_size) +
                                (uint32)cand->itl_id * sizeof(pcr_itl_t));
                            if (edge_itl_foreign_active(session, itl, xid)) {
                                *pending = 1;
                                CM_RESTORE_STACK(session->stack);
                                return OG_SUCCESS;
                            }
                        }
                    }
                }
                cm_pop(session->stack);
            }
        } else {
            cm_reset_error();
        }
    }
    CM_RESTORE_STACK(session->stack);
    return OG_SUCCESS;
}
