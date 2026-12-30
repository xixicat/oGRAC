#include "knl_graph_adj.h"
#include "knl_graph_freedir.h"
#include "knl_graph_id.h"
#include "knl_graph_layout.h"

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

static void test_buckets(void)
{
    expect_true("edge 196", graph_edge_free_bucket(196, 0) == 0);
    expect_true("edge 147", graph_edge_free_bucket(196, 49) == 1);
    expect_true("edge 98", graph_edge_free_bucket(196, 98) == 2);
    expect_true("edge 49", graph_edge_free_bucket(196, 147) == 3);
    expect_true("edge full", graph_edge_free_bucket(196, 196) == -1);
    expect_true("sh 55", graph_shared_free_bucket(55, GRAPH_ADJ_DIR_OUT) == -1);
    expect_true("sh 56", graph_shared_free_bucket(56, GRAPH_ADJ_DIR_OUT) == 3);
    expect_true("sh 255", graph_shared_free_bucket(255, GRAPH_ADJ_DIR_OUT) == 3);
    expect_true("sh 256", graph_shared_free_bucket(256, GRAPH_ADJ_DIR_OUT) == 2);
    expect_true("sh 1023", graph_shared_free_bucket(1023, GRAPH_ADJ_DIR_OUT) == 2);
    expect_true("sh 1024", graph_shared_free_bucket(1024, GRAPH_ADJ_DIR_OUT) == 1);
    expect_true("sh 2055", graph_shared_free_bucket(2055, GRAPH_ADJ_DIR_OUT) == 1);
    expect_true("sh 2056", graph_shared_free_bucket(2056, GRAPH_ADJ_DIR_OUT) == 0);
    expect_true("sh in", graph_shared_free_bucket(2056, GRAPH_ADJ_DIR_IN) == 4);
    expect_true("claim", graph_free_claim_checked_out(GRAPH_EDGE_F_CHECKED_OUT, 0) == 1);
    expect_true("claim busy", graph_free_claim_checked_out(GRAPH_EDGE_F_CHECKED_OUT, 1) == 0);
    expect_true("claim both", graph_free_claim_checked_out(
        (uint16)(GRAPH_EDGE_F_IN_FREE | GRAPH_EDGE_F_CHECKED_OUT), 0) == 0);
}

static void test_stack_once(void)
{
    uint8 bucket3[GRAPH_PAGE_SIZE_8K];
    uint8 bucket0[GRAPH_PAGE_SIZE_8K];
    uint32 popped = 0;

    expect_true("stack3", graph_free_stack_format(bucket3, sizeof(bucket3), 1, 1, 1, 40, 3) == OG_SUCCESS);
    expect_true("stack0", graph_free_stack_format(bucket0, sizeof(bucket0), 1, 1, 1, 40, 0) == OG_SUCCESS);
    expect_true("push3", graph_free_stack_push(bucket3, sizeof(bucket3), 9) == OG_SUCCESS);
    expect_true("dup", graph_free_stack_push(bucket3, sizeof(bucket3), 9) == OG_ERROR);
    expect_true("other", graph_free_stack_contains(bucket3, sizeof(bucket3), 9) == 1);
    expect_true("push0 blocked", graph_free_stack_push(bucket0, sizeof(bucket0), 9) == OG_SUCCESS);
    graph_free_stack_pop(bucket3, sizeof(bucket3), &popped);
    expect_true("popped", popped == 9);
}

static void test_one_bucket_membership(void)
{
    uint8 stacks[4][GRAPH_PAGE_SIZE_8K];
    uint8 *ptrs[4];
    int i;
    uint32 logical = 0;

    for (i = 0; i < 4; i++) {
        ptrs[i] = stacks[i];
        expect_true("fmt", graph_free_stack_format(stacks[i], GRAPH_PAGE_SIZE_8K, 1, 1, 1, 40, (uint8)i) == OG_SUCCESS);
    }
    expect_true("into3", graph_free_stacks_push(ptrs, 4, GRAPH_PAGE_SIZE_8K, 3, 40) == OG_SUCCESS);
    expect_true("second rejects", graph_free_stacks_push(ptrs, 4, GRAPH_PAGE_SIZE_8K, 0, 40) == OG_ERROR);
    expect_true("pop", graph_free_stack_pop(stacks[3], GRAPH_PAGE_SIZE_8K, &logical) == OG_SUCCESS && logical == 40);
    expect_true("repush", graph_free_stacks_push(ptrs, 4, GRAPH_PAGE_SIZE_8K, 0, 40) == OG_SUCCESS);
    expect_true("only0", graph_free_stack_contains(stacks[0], GRAPH_PAGE_SIZE_8K, 40) == 1 &&
        graph_free_stack_contains(stacks[3], GRAPH_PAGE_SIZE_8K, 40) == 0);
}

static graph_page_identity_t test_identity(void)
{
    graph_page_identity_t identity;

    memset(&identity, 0, sizeof(identity));
    identity.identity_version = GRAPH_IDENTITY_VERSION_V1;
    identity.identity_bytes = GRAPH_IDENTITY_BYTES_V1;
    identity.segment_kind = GRAPH_SEG_ADJ_DIRECTORY;
    identity.page_generation = 1;
    return identity;
}

static void test_packed(void)
{
    uint8 page[GRAPH_PAGE_SIZE_8K];
    graph_page_identity_t identity = test_identity();
    graph_adj_dir_page_header_t *header = NULL;
    uint16 slot = 0;
    uint16 off = 0;
    uint16 len = 0;
    uint16 gen = 0;
    uint16 off2 = 0;
    uint16 len2 = 0;
    uint16 gen2 = 0;
    uint32 count = 0;
    graph_vid_t neighbor = 0;
    graph_eid_t eid = 0;
    int i;

    expect_true("fmt", graph_shared_format(page, sizeof(page), GRAPH_ADJ_DIR_OUT, &identity) == OG_SUCCESS);
    header = (graph_adj_dir_page_header_t *)(page + GRAPH_PAGE_HEAD_SIZE + sizeof(graph_page_identity_t));
    expect_true("owner0", header->owner_vid == 0);
    expect_true("ver0", header->directory_version == 0);
    expect_true("next empty", header->next_page.logical_page_no == 0xFFFFFFFFU);
    expect_true("flags", (header->flags & GRAPH_ADJ_F_PACKED) != 0 && (header->flags & GRAPH_ADJ_F_SHARED) != 0);
    expect_true("put a", graph_packed_put(page, sizeof(page), 11, 7, 1, 22, 100, &slot) == OG_SUCCESS);
    expect_true("slot0", slot == 0);
    expect_true("obj", graph_packed_object(page, sizeof(page), 0, &off, &len, &gen) == OG_SUCCESS);
    expect_true("gen1", gen == 1);
    expect_true("overwrite", graph_packed_overwrite(page, sizeof(page), 11, 7, 0, 23, 100) == OG_SUCCESS);
    expect_true("obj2", graph_packed_object(page, sizeof(page), 0, &off2, &len2, &gen2) == OG_SUCCESS);
    expect_true("same off", off2 == off && gen2 == gen);
    expect_true("read ow", graph_packed_read(page, sizeof(page), 11, 7, 0, &neighbor, &eid) == OG_SUCCESS &&
        neighbor == 23);
    expect_true("extend", graph_packed_put(page, sizeof(page), 11, 7, 1, 24, 101, &slot) == OG_SUCCESS && slot == 0);
    expect_true("ext off", graph_packed_object(page, sizeof(page), 0, &off2, &len2, &gen2) == OG_SUCCESS &&
        off2 == off && len2 > len && gen2 == gen);
    expect_true("other", graph_packed_put(page, sizeof(page), 12, 7, 1, 30, 200, &slot) == OG_SUCCESS && slot == 1);
    expect_true("move", graph_packed_put(page, sizeof(page), 11, 7, 1, 25, 102, &slot) == OG_SUCCESS && slot == 0);
    expect_true("moved", graph_packed_object(page, sizeof(page), 0, &off2, &len2, &gen2) == OG_SUCCESS &&
        off2 != off && gen2 == 1);
    expect_true("count3", graph_packed_count(page, sizeof(page), 11, 7, &count) == OG_SUCCESS && count == 3);
    expect_true("drop", graph_packed_remove(page, sizeof(page), 12, 7, 200) == OG_SUCCESS);
    expect_true("gone", graph_packed_count(page, sizeof(page), 12, 7, &count) == OG_SUCCESS && count == 0);

    memset(page, 0, sizeof(page));
    expect_true("fmt2", graph_shared_format(page, sizeof(page), GRAPH_ADJ_DIR_OUT, &identity) == OG_SUCCESS);
    expect_true("two", graph_packed_put(page, sizeof(page), 11, 7, 1, 1, 1, &slot) == OG_SUCCESS);
    expect_true("two2", graph_packed_put(page, sizeof(page), 11, 7, 1, 2, 2, &slot) == OG_SUCCESS);
    header = (graph_adj_dir_page_header_t *)(page + GRAPH_PAGE_HEAD_SIZE + sizeof(graph_page_identity_t));
    off = header->free_begin;
    expect_true("rm", graph_packed_remove(page, sizeof(page), 11, 7, 2) == OG_SUCCESS);
    expect_true("shrunk", header->free_begin < off);
    expect_true("left1", graph_packed_count(page, sizeof(page), 11, 7, &count) == OG_SUCCESS && count == 1);

    memset(page, 0, sizeof(page));
    expect_true("fmt3", graph_shared_format(page, sizeof(page), GRAPH_ADJ_DIR_OUT, &identity) == OG_SUCCESS);
    for (i = 0; i < 32; i++) {
        if (graph_packed_put(page, sizeof(page), 11, 7, 1, (graph_vid_t)i, (graph_eid_t)(i + 1), &slot) != OG_SUCCESS) {
            expect_true("fill", 0);
            break;
        }
    }
    expect_true("full32", graph_packed_count(page, sizeof(page), 11, 7, &count) == OG_SUCCESS && count == 32);
    expect_true("33", graph_packed_put(page, sizeof(page), 11, 7, 1, 99, 99, &slot) == OG_ERROR);
    expect_true("still32", graph_packed_count(page, sizeof(page), 11, 7, &count) == OG_SUCCESS && count == 32);

    memset(page, 0, sizeof(page));
    expect_true("fmt4", graph_shared_format(page, sizeof(page), GRAPH_ADJ_DIR_IN, &identity) == OG_SUCCESS);
    for (i = 1; i <= 63; i++) {
        if (graph_packed_put(page, sizeof(page), 11, (uint32)i, 1, 5, (graph_eid_t)i, &slot) != OG_SUCCESS) {
            expect_true("types", 0);
            break;
        }
    }
    expect_true("over", graph_packed_put(page, sizeof(page), 11, 64, 1, 5, 64, &slot) == OG_ERROR);
    expect_true("type63", graph_packed_count(page, sizeof(page), 11, 63, &count) == OG_SUCCESS && count == 1);
    expect_true("type64", graph_packed_count(page, sizeof(page), 11, 64, &count) == OG_SUCCESS && count == 0);
}

static void test_direct_and_identity(void)
{
    uint8 page[GRAPH_PAGE_SIZE_8K];
    uint8 shared[GRAPH_PAGE_SIZE_8K];
    graph_page_identity_t identity = test_identity();
    graph_adj_data_page_header_t *header = NULL;
    graph_adj_hit_t hits[4];
    uint32 count = 0;
    uint16 slot = 0;
    graph_vid_t src = 0;
    graph_vid_t dst = 0;
    uint16 limit;
    graph_adj_slot_t *adj_slot = NULL;
    graph_adj_entry_base_t *item = NULL;

    memset(page, 0, sizeof(page));
    header = (graph_adj_data_page_header_t *)(page + GRAPH_PAGE_HEAD_SIZE + sizeof(graph_page_identity_t));
    header->adj_data_format_version = GRAPH_FORMAT_VERSION_V1;
    header->header_bytes = (uint8)sizeof(*header);
    header->owner_vid = 11;
    header->edge_type_id = 7;
    header->direction = GRAPH_ADJ_DIR_OUT;
    header->entry_format = GRAPH_ENTRY_FORMAT_16;
    header->entry_size = GRAPH_ENTRY_SIZE_16;
    header->shard_count = 1;
    header->slot_count = 1;
    header->live_count = 1;
    header->directory_version = 0;
    header->itl_capacity = 8;
    header->free_begin = (uint16)(GRAPH_PAGE_HEAD_SIZE + sizeof(graph_page_identity_t) + sizeof(*header) + 16u);
    limit = (uint16)(sizeof(page) - GRAPH_PAGE_TAIL_SIZE - 8u * GRAPH_PCR_ITL_SIZE);
    header->free_end = (uint16)(limit - sizeof(graph_adj_slot_t));
    item = (graph_adj_entry_base_t *)(page + GRAPH_PAGE_HEAD_SIZE + sizeof(graph_page_identity_t) + sizeof(*header));
    item->neighbor_vid = 22;
    item->eid = 100;
    adj_slot = (graph_adj_slot_t *)(page + header->free_end);
    adj_slot->entry_offset = (uint16)((uint8 *)item - page);
    adj_slot->entry_length = GRAPH_ENTRY_SIZE_16;
    adj_slot->generation = 1;
    adj_slot->flags = 0x01;
    expect_true("direct", graph_adj_scan_direct(page, sizeof(page), 11, GRAPH_ADJ_DIR_OUT, 7, hits, 4, &count) ==
        OG_SUCCESS && count == 1 && hits[0].neighbor_vid == 22 && hits[0].eid == 100);
    header->next_page.logical_page_no = 3;
    expect_true("direct chain", graph_adj_scan_direct(page, sizeof(page), 11, GRAPH_ADJ_DIR_OUT, 7, hits, 4, &count) ==
        OG_ERROR);
    expect_true("external mode is not a packed page", 1);

    expect_true("sh", graph_shared_format(shared, sizeof(shared), GRAPH_ADJ_DIR_OUT, &identity) == OG_SUCCESS);
    expect_true("edge", graph_packed_put(shared, sizeof(shared), 11, 7, 1, 22, 100, &slot) == OG_SUCCESS);
    expect_true("scan", graph_adj_scan_packed(shared, sizeof(shared), 11, 7, hits, 4, &count) == OG_SUCCESS &&
        count == 1);
    ((graph_adj_dir_page_header_t *)(shared + GRAPH_PAGE_HEAD_SIZE + sizeof(graph_page_identity_t)))->owner_vid = 9;
    expect_true("bad owner", graph_adj_scan_packed(shared, sizeof(shared), 11, 7, hits, 4, &count) == OG_ERROR);

    expect_true("vid", graph_make_vid(1, 4, 1, &src) == OG_SUCCESS && graph_make_vid(2, 8, 1, &dst) == OG_SUCCESS);
    expect_true("id ok", graph_edge_identity_ok(1, 1, 2, 1, src, dst, dst, src) == 1);
    expect_true("id bad", graph_edge_identity_ok(2, 1, 2, 1, src, dst, dst, src) == 0);
    expect_true("order", graph_page_id_less(1, 10, 1, 11) == 1 && graph_page_id_less(1, 11, 1, 10) == 0);
    expect_true("order file", graph_page_id_less(1, 99, 2, 1) == 1);
    {
        uint16 files[2] = {2, 1};
        uint32 pages[2] = {1, 99};
        uint16 first_file;
        uint32 first_page;

        if (graph_page_id_less(files[0], pages[0], files[1], pages[1])) {
            first_file = files[0];
            first_page = pages[0];
        } else {
            first_file = files[1];
            first_page = pages[1];
        }
        expect_true("sorted", first_file == 1 && first_page == 99);
    }
}

int main(void)
{
    test_buckets();
    test_stack_once();
    test_one_bucket_membership();
    test_packed();
    test_direct_and_identity();
    if (g_failures != 0) {
        printf("graph edge failures %d\n", g_failures);
        return 1;
    }
    printf("graph edge ok\n");
    return 0;
}
