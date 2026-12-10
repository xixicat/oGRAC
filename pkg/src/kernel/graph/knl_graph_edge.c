#include "knl_graph_edge.h"

#include "knl_graph_edgeimg.h"
#include "knl_graph_freedir.h"
#include "knl_graph_packed.h"
#include "knl_graph_adj.h"
#include "knl_graph_redo.h"
#include "knl_graph_slot.h"
#include "knl_graph_vertex.h"
#include "knl_graph_dc.h"
#include "knl_graph_segment_internal.h"
#include "knl_session.h"
#include "knl_context.h"
#include "knl_interface.h"
#include "knl_undo.h"
#include "knl_tran.h"
#include "cm_row.h"
#include "cm_error.h"
#include "cm_text.h"
#include "dml_defs.h"
#include "xact_defs.h"
#include "knl_buffer.h"
#include "knl_log.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define GRAPH_EDGE_DIR_OUT 1u
#define GRAPH_EDGE_DIR_IN 2u
#define GRAPH_EDGE_DIR_BOTH 3u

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
    char resolved[GRAPH_NAME_LEN];

    if (value == NULL || value[0] != '$') {
        return OG_SUCCESS;
    }
    OG_RETURN_IFERR(graph_bind_get(session->id, value + 1, resolved, sizeof(resolved)));
    edge_copy(value, GRAPH_NAME_LEN, resolved);
    return OG_SUCCESS;
}

static status_t edge_open(knl_session_t *session, graph_ddl_def_t *def, uint32 partition, uint8 kind,
    graph_disk_seg_t *seg)
{
    uint32 saved_part = def->map_partition;
    uint8 saved_kind = def->map_kind;
    status_t status;

    def->map_partition = partition;
    def->map_kind = kind;
    status = graph_open_segment(session, def, seg, OG_TRUE);
    def->map_partition = saved_part;
    def->map_kind = saved_kind;
    if (status == OG_SUCCESS) {
        seg->session = session;
    }
    return status;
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

static uint32 edge_diff(const uint8 *before, const uint8 *after, uint32 size, graph_span_t *spans, uint32 cap)
{
    uint32 i = 0;
    uint32 count = 0;

    while (i < size) {
        uint32 start;
        uint32 gap = 0;
        if (before[i] == after[i]) {
            i++;
            continue;
        }
        start = i;
        while (i < size) {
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
    if (undo_prepare(session, need, OG_TRUE, OG_FALSE) != OG_SUCCESS) {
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
        ret = memcpy_sp((uint8 *)CURR_PAGE(session) + spans[i].offset, spans[i].length, after + spans[i].offset,
            spans[i].length);
        knl_securec_check(ret);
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
    graph_span_t spans[16];
    uint32 count;
    uint32 attempt;

    count = edge_diff(before, after, DEFAULT_PAGE_SIZE(session), spans, 16);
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

static status_t edge_format_edge_page(graph_disk_seg_t *seg, uint32 logical, page_id_t physical, uint32 edge_type,
    uint16 schema)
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
    status = graph_edge_format(image, DEFAULT_PAGE_SIZE(session), edge_type, schema, &identity);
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
    if (undo_prepare(session, (uint32)sizeof(undo_head) + 64, OG_TRUE, OG_FALSE) != OG_SUCCESS) {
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
    if (header->itl_count >= header->itl_capacity) {
        uint8 i;
        int found = 0;
        for (i = 0; i < header->itl_count; i++) {
            pcr_itl_t *old = (pcr_itl_t *)((uint8 *)CURR_PAGE(session) + header->itl_offset +
                (uint32)i * sizeof(pcr_itl_t));
            if (!old->is_active) {
                itl_id = i;
                found = 1;
                break;
            }
        }
        if (!found) {
            buf_leave_page(session, OG_FALSE);
            log_atomic_op_end(session);
            return OG_EAGAIN;
        }
    } else {
        itl_id = header->itl_count;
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
        undo_page_info_t *undo_page = UNDO_GET_PAGE_INFO(session, OG_TRUE);
        *itl = g_init_pcr_itl;
        tx_init_pcr_itl(session, itl, &undo_page->undo_rid, session->rm->xid, session->rm->ssn);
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

static status_t edge_take_canonical(graph_disk_seg_t *seg, uint32 edge_type, uint16 schema, graph_vid_t src,
    graph_vid_t dst, uint32 *logical, page_id_t *physical, uint16 *slot_id)
{
    int bucket;
    uint16 slots = 0;
    uint16 used = 0;
    status_t status = OG_ERROR;

    for (bucket = 3; bucket >= 0; bucket--) {
        status = edge_pop_bucket(seg, schema, 40, bucket, logical, physical);
        if (status == OG_SUCCESS && *logical == 0) {
            status = OG_ERROR;
        }
        if (status == OG_SUCCESS) {
            break;
        }
        cm_reset_error();
    }
    if (status != OG_SUCCESS) {
        OG_RETURN_IFERR(edge_bump_logical(seg, logical));
        if (*logical == 0) {
            OG_THROW_ERROR(ERR_INVALID_PARAMETER, "graph logical page");
            return OG_ERROR;
        }
        OG_RETURN_IFERR(edge_map(seg, *logical, physical));
        OG_RETURN_IFERR(edge_format_edge_page(seg, *logical, *physical, edge_type, schema));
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
        OG_RETURN_IFERR(edge_format_edge_page(seg, *logical, *physical, edge_type, schema));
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
        (void)edge_push_bucket(seg, schema, 40, bucket, *logical, *physical, GRAPH_EDGE_F_IN_FREE);
    }
    return OG_SUCCESS;
}

static uint16 edge_itl_limit(uint32 page_size)
{
    return (uint16)(page_size - GRAPH_PAGE_TAIL_SIZE - (uint32)GRAPH_SHARED_ITL_CAPACITY * sizeof(pcr_itl_t));
}

static int edge_itl_visible(knl_session_t *session, pcr_itl_t *itl)
{
    txn_info_t info;

    if (itl == NULL || !itl->is_active) {
        return 1;
    }
    if (session->rm != NULL && itl->xid.value == session->rm->xid.value) {
        return 1;
    }
    tx_get_pcr_itl_info(session, OG_FALSE, itl, &info);
    if (info.status == (uint8)XACT_END) {
        return info.scn <= session->query_scn;
    }
    return 0;
}

static status_t edge_mutate_shared(knl_session_t *session, page_id_t physical, graph_vid_t owner, uint32 edge_type,
    uint16 schema, graph_vid_t neighbor, graph_eid_t eid, uint16 *object_slot, uint16 *generation)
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
    status = graph_packed_put(after, page_size, owner, edge_type, schema, neighbor, eid, object_slot);
    if (status != OG_SUCCESS) {
        CM_RESTORE_STACK(session->stack);
        if (status == OG_EAGAIN) {
            return OG_EAGAIN;
        }
        OG_THROW_ERROR(ERR_CAPABILITY_NOT_SUPPORT, "shared adjacency above 32 entries or 2048 bytes");
        return OG_ERROR;
    }
    header = (graph_adj_dir_page_header_t *)(after + PAGE_HEAD_SIZE + sizeof(graph_page_identity_t));
    itl_id = header->itl_count < GRAPH_SHARED_ITL_CAPACITY ? header->itl_count : 0;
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

static status_t edge_load_vertex(knl_session_t *session, graph_ddl_def_t *def, graph_vid_t vid, page_id_t *physical,
    uint16 *slot_id, graph_vertex_slot_0_t *slot, uint16 *generation)
{
    graph_vid_fields_t fields;
    graph_disk_seg_t seg;
    graph_vertex_view_t view;
    uint32 logical = 0;
    uint8 level = 0;
    uint8 *image = NULL;
    graph_vertex_slot_0_t *got = NULL;

    memset(&view, 0, sizeof(view));
    OG_RETURN_IFERR(graph_decode_vid(vid, &fields));
    OG_RETURN_IFERR(graph_get_vertex(session, def->graph_name, vid, 0, NULL, &view));
    if (!view.visible || (view.generation != 0 && view.generation != fields.generation)) {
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
    if (image == NULL || edge_read_copy(session, *physical, image, PAGE_TYPE_GRAPH_VERTEX) != OG_SUCCESS) {
        CM_RESTORE_STACK(session->stack);
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "vertex page");
        return OG_ERROR;
    }
    got = (graph_vertex_slot_0_t *)graph_slot_bytes(image, DEFAULT_PAGE_SIZE(session), *slot_id);
    if (got == NULL || (got->meta.flags & GRAPH_VERTEX_FLAG_DELETED) != 0) {
        CM_RESTORE_STACK(session->stack);
        OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "graph vertex", def->graph_name);
        return OG_ERROR;
    }
    *slot = *got;
    *generation = got->meta.generation;
    CM_RESTORE_STACK(session->stack);
    return OG_SUCCESS;
}

static uint8 edge_mode_of(const graph_vertex_slot_0_t *slot, uint8 direction)
{
    if (direction == GRAPH_ADJ_DIR_IN) {
        return (uint8)(slot->meta.adjacency_modes >> GRAPH_ADJ_MODE_IN_SHIFT);
    }
    return (uint8)(slot->meta.adjacency_modes & GRAPH_ADJ_MODE_OUT_MASK);
}

static status_t edge_store_descriptor(knl_session_t *session, page_id_t physical, uint16 slot_id, uint8 direction,
    graph_adj_locator_t locator)
{
    uint8 *before = NULL;
    uint8 *after = NULL;
    graph_vertex_slot_0_t *slot = NULL;
    uint16 offset;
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
    if (slot == NULL) {
        CM_RESTORE_STACK(session->stack);
        return OG_ERROR;
    }
    if (direction == GRAPH_ADJ_DIR_IN) {
        slot->meta.adjacency_modes = (uint8)((slot->meta.adjacency_modes & GRAPH_ADJ_MODE_OUT_MASK) |
            (GRAPH_ADJ_MODE_PACKED << GRAPH_ADJ_MODE_IN_SHIFT));
        slot->meta.flags = (uint16)(slot->meta.flags | GRAPH_VERTEX_FLAG_IN_ADJ_PRESENT);
        slot->in_adj.root = locator;
    } else {
        slot->meta.adjacency_modes = (uint8)((slot->meta.adjacency_modes & ~GRAPH_ADJ_MODE_OUT_MASK) |
            GRAPH_ADJ_MODE_PACKED);
        slot->meta.flags = (uint16)(slot->meta.flags | GRAPH_VERTEX_FLAG_OUT_ADJ_PRESENT);
        slot->out_adj.root = locator;
    }
    offset = (uint16)((uint8 *)slot - after);
    (void)offset;
    status = edge_publish(session, physical, before, after);
    CM_RESTORE_STACK(session->stack);
    return status;
}

static status_t edge_attach(knl_session_t *session, graph_ddl_def_t *def, graph_disk_seg_t *seg, graph_vid_t owner,
    uint8 direction, uint32 edge_type, uint16 schema, graph_vid_t neighbor, graph_eid_t eid, page_id_t vertex_page,
    uint16 vertex_slot, graph_vertex_slot_0_t *vertex)
{
    uint8 mode = edge_mode_of(vertex, direction);
    uint32 logical = 0;
    page_id_t physical;
    uint16 object_slot = 0;
    uint16 generation = 1;
    graph_adj_locator_t locator;
    int bucket;
    status_t status;
    graph_adj_dir_page_header_t *header = NULL;
    uint8 *image = NULL;

    if (mode == GRAPH_ADJ_MODE_DIRECT || mode == GRAPH_ADJ_MODE_EXTERNAL || mode == GRAPH_ADJ_MODE_SHARDED ||
        mode == GRAPH_ADJ_MODE_MIGRATING) {
        OG_THROW_ERROR(ERR_CAPABILITY_NOT_SUPPORT, "adjacency mode");
        return OG_ERROR;
    }
    if (mode == GRAPH_ADJ_MODE_PACKED &&
        (direction == GRAPH_ADJ_DIR_IN ? vertex->in_adj.root.logical_page_no : vertex->out_adj.root.logical_page_no) !=
        0) {
        graph_adj_descriptor_t *desc = direction == GRAPH_ADJ_DIR_IN ? &vertex->in_adj : &vertex->out_adj;
        logical = desc->root.logical_page_no;
        OG_RETURN_IFERR(edge_map(seg, logical, &physical));
        status = edge_mutate_shared(session, physical, owner, edge_type, schema, neighbor, eid, &object_slot,
            &generation);
        if (status == OG_SUCCESS) {
            return OG_SUCCESS;
        }
        if (status != OG_EAGAIN) {
            return status;
        }
        cm_reset_error();
    }
    for (bucket = 3; bucket >= 0; bucket--) {
        status = edge_pop_bucket(seg, 0, 0, bucket + (direction == GRAPH_ADJ_DIR_IN ? 4 : 0), &logical, &physical);
        if (status == OG_SUCCESS && logical == 0) {
            status = OG_ERROR;
        }
        if (status == OG_SUCCESS) {
            status = edge_mutate_shared(session, physical, owner, edge_type, schema, neighbor, eid, &object_slot,
                &generation);
            if (status == OG_SUCCESS) {
                break;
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
        status = edge_mutate_shared(session, physical, owner, edge_type, schema, neighbor, eid, &object_slot,
            &generation);
        if (status != OG_SUCCESS) {
            return status;
        }
    }
    locator.logical_page_no = logical;
    locator.object_slot = object_slot;
    locator.generation = generation;
    OG_RETURN_IFERR(edge_store_descriptor(session, vertex_page, vertex_slot, direction, locator));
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
    if (column->datatype == OG_TYPE_INTEGER || column->datatype == OG_TYPE_UINT32) {
        return row_put_int32(ra, (int32)strtol(value, NULL, 10));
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
    uint32 edge_type, uint16 schema, const graph_vertex_slot_0_t *vertex, graph_adj_hit_t *hits, uint32 *count);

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
    if (edge_mode_of(&src_slot_image, GRAPH_ADJ_DIR_OUT) > GRAPH_ADJ_MODE_PACKED ||
        edge_mode_of(&dst_slot_image, GRAPH_ADJ_DIR_IN) > GRAPH_ADJ_MODE_PACKED) {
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
    if (edge_take_canonical(&edge_seg, edge_type->edge_type_id, (uint16)edge_type->schema_layout_id, src, dst,
        &logical, &edge_page, &edge_slot) != OG_SUCCESS) {
        knl_rollback(session, &savepoint);
        return OG_ERROR;
    }
    layout.virtual_partition_count = graph.virtual_partitions;
    layout.eid_layout = GRAPH_EID_LAYOUT_V1;
    if (graph_make_eid(&layout, src_fields.virtual_partition_id, logical, (uint8)edge_slot, 1, &eid) != OG_SUCCESS) {
        knl_rollback(session, &savepoint);
        return OG_ERROR;
    }
    if (def->prop_count > 0) {
        if (edge_insert_prop(session, def, graph.graph_id, edge_type->edge_type_id, edge_type->schema_layout_id, eid,
            &rowid) != OG_SUCCESS ||
            edge_patch_rowid(session, edge_page, edge_slot, rowid) != OG_SUCCESS) {
            knl_rollback(session, &savepoint);
            return OG_ERROR;
        }
    }
    if (edge_open(session, def, src_fields.virtual_partition_id, GRAPH_SEG_ADJ_DIRECTORY, &out_seg) != OG_SUCCESS ||
        edge_attach(session, def, &out_seg, src, GRAPH_ADJ_DIR_OUT, edge_type->edge_type_id,
            (uint16)edge_type->schema_layout_id, dst, eid, src_page, src_slot, &src_slot_image) != OG_SUCCESS ||
        edge_open(session, def, dst_fields.virtual_partition_id, GRAPH_SEG_ADJ_DIRECTORY, &in_seg) != OG_SUCCESS ||
        edge_attach(session, def, &in_seg, dst, GRAPH_ADJ_DIR_IN, edge_type->edge_type_id,
            (uint16)edge_type->schema_layout_id, src, eid, dst_page, dst_slot, &dst_slot_image) != OG_SUCCESS) {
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

        if (edge_scan_one(session, def, src, GRAPH_ADJ_DIR_OUT, edge_type->edge_type_id,
            (uint16)edge_type->schema_layout_id, &src_slot_image, hits, &count) != OG_SUCCESS) {
            knl_rollback(session, &savepoint);
            return OG_ERROR;
        }
        for (hit = 0; hit < count; hit++) {
            if (hits[hit].eid == eid) {
                out_neighbor = hits[hit].neighbor_vid;
            }
        }
        if (edge_scan_one(session, def, dst, GRAPH_ADJ_DIR_IN, edge_type->edge_type_id,
            (uint16)edge_type->schema_layout_id, &dst_slot_image, hits, &count) != OG_SUCCESS) {
            knl_rollback(session, &savepoint);
            return OG_ERROR;
        }
        for (hit = 0; hit < count; hit++) {
            if (hits[hit].eid == eid) {
                in_neighbor = hits[hit].neighbor_vid;
            }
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
    cursor->isolevel = ISOLATION_CURR_COMMITTED;
    cursor->query_scn = DB_CURR_SCN(session);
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
            if (size != OG_NULL_VALUE_LEN && size > 0 && size < cap) {
                if (memcpy_sp(out, cap, CURSOR_COLUMN_DATA(cursor, i), size) == EOK) {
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

static status_t edge_scan_one(knl_session_t *session, graph_ddl_def_t *def, graph_vid_t owner, uint8 direction,
    uint32 edge_type, uint16 schema, const graph_vertex_slot_0_t *vertex, graph_adj_hit_t *hits, uint32 *count)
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
    if (mode != GRAPH_ADJ_MODE_PACKED && mode != GRAPH_ADJ_MODE_DIRECT) {
        OG_THROW_ERROR(ERR_CAPABILITY_NOT_SUPPORT, "adjacency mode");
        return OG_ERROR;
    }
    OG_RETURN_IFERR(graph_decode_vid(owner, &fields));
    OG_RETURN_IFERR(edge_open(session, def, fields.virtual_partition_id,
        mode == GRAPH_ADJ_MODE_DIRECT ? GRAPH_SEG_ADJ_DATA : GRAPH_SEG_ADJ_DIRECTORY, &seg));
    if (graph_resolve_page(&seg, desc.root.logical_page_no, &physical, &level) != OG_SUCCESS) {
        OG_LOG_RUN_INF("GRAPH_EDGE_SCAN_FAIL where=resolve logical=%u mode=%u", desc.root.logical_page_no,
            (uint32)mode);
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "adjacency page");
        return OG_ERROR;
    }
    CM_SAVE_STACK(session->stack);
    image = (uint8 *)cm_push(session->stack, page_size);
    if (image == NULL || edge_read_copy(session, physical, image,
        mode == GRAPH_ADJ_MODE_DIRECT ? PAGE_TYPE_GRAPH_ADJ_DATA : PAGE_TYPE_GRAPH_ADJ_DIR) != OG_SUCCESS) {
        CM_RESTORE_STACK(session->stack);
        OG_LOG_RUN_INF("GRAPH_EDGE_SCAN_FAIL where=read file=%u page=%u mode=%u", (uint32)physical.file,
            physical.page, (uint32)mode);
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "adjacency page");
        return OG_ERROR;
    }
    if (mode == GRAPH_ADJ_MODE_DIRECT) {
        status_t status = graph_adj_scan_direct(image, page_size, owner, direction, edge_type, hits,
            GRAPH_ADJ_SCAN_CAP, count);
        CM_RESTORE_STACK(session->stack);
        return status;
    }
    slot = (graph_adj_object_slot_t *)(image + edge_itl_limit(page_size) -
        (uint32)(desc.root.object_slot + 1u) * sizeof(*slot));
    itl = (pcr_itl_t *)(image + edge_itl_limit(page_size) + (uint32)slot->itl_id * sizeof(*itl));
    if (slot->itl_id < GRAPH_SHARED_ITL_CAPACITY && !edge_itl_visible(session, itl)) {
        CM_RESTORE_STACK(session->stack);
        *count = 0;
        return OG_SUCCESS;
    }
    if (graph_adj_scan_packed(image, page_size, owner, edge_type, hits, GRAPH_ADJ_SCAN_CAP, count) != OG_SUCCESS) {
        graph_adj_dir_page_header_t *adj = (graph_adj_dir_page_header_t *)(image + PAGE_HEAD_SIZE +
            sizeof(graph_page_identity_t));
        uint32 listed = 0;
        (void)graph_packed_count(image, page_size, owner, edge_type, &listed);
        OG_LOG_RUN_INF(
            "GRAPH_EDGE_SCAN_FAIL where=packed flags=%u owner_hdr=%llu ver=%u next=%u objects=%u listed=%u",
            (uint32)adj->flags, (unsigned long long)adj->owner_vid, adj->directory_version,
            adj->next_page.logical_page_no, (uint32)adj->object_count, listed);
        CM_RESTORE_STACK(session->stack);
        OG_THROW_ERROR(ERR_INVALID_PARAMETER, "packed adjacency");
        return OG_ERROR;
    }
    (void)schema;
    CM_RESTORE_STACK(session->stack);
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
    graph_adj_hit_t hits[GRAPH_ADJ_SCAN_CAP];
    graph_eid_t seen[GRAPH_ADJ_SCAN_CAP * 2];
    uint32 seen_count = 0;
    uint32 count = 0;
    uint8 dirs[2];
    uint32 dir_count = 0;

    for (n = 0; n < def->prop_count; n++) {
        OG_RETURN_IFERR(edge_resolve_token(session, def->props[n].value));
    }
    OG_RETURN_IFERR(edge_resolve_token(session, def->src_key));
    knl_set_session_scn(session, OG_INVALID_ID64);
    OG_RETURN_IFERR(graph_dc_open(session));
    if (graph_dc_find_graph(session, def->graph_name, OG_FALSE, &found, &graph) != OG_SUCCESS || !found) {
        graph_dc_close(session);
        OG_THROW_ERROR(ERR_OBJECT_NOT_EXISTS, "graph", def->graph_name);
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
    OG_RETURN_IFERR(edge_load_vertex(session, def, src, &src_page, &src_slot, &slot, &src_gen));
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
    for (n = 0; n < dir_count; n++) {
        for (i = 0; i < edge_count; i++) {
            uint32 hit;
            if (edge_scan_one(session, def, src, dirs[n], edges[i].edge_type_id, (uint16)edges[i].schema_layout_id,
                &slot, hits, &count) != OG_SUCCESS) {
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
                if (seen_count < sizeof(seen) / sizeof(seen[0])) {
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
        return edge_create(session, def);
    }
    if (def->vertex_op == GRAPH_VERTEX_OP_MATCH_EDGE) {
        return edge_match(session, def);
    }
    OG_THROW_ERROR(ERR_INVALID_PARAMETER, "graph edge op");
    return OG_ERROR;
}
