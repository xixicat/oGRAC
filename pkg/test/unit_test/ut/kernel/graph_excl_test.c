#include "knl_graph_excl.h"
#include "knl_graph_layout.h"

#include <stdio.h>
#include <string.h>

static int fail(const char *msg)
{
    fprintf(stderr, "graph excl fail: %s\n", msg);
    return 1;
}

static void fill_identity(graph_page_identity_t *identity, uint32 logical, uint8 kind)
{
    memset(identity, 0, sizeof(*identity));
    identity->identity_version = 1;
    identity->identity_bytes = (uint8)sizeof(*identity);
    identity->segment_kind = kind;
    identity->graph_id = 1;
    identity->segment_id = 1;
    identity->logical_page_no = logical;
    identity->mapping_epoch = 1;
    identity->virtual_partition_id = 0;
    identity->page_generation = 1;
}

int main(void)
{
    uint8 shared[GRAPH_PAGE_SIZE_8K];
    uint8 dir[GRAPH_PAGE_SIZE_8K];
    uint8 data[GRAPH_PAGE_SIZE_8K];
    uint8 fresh[GRAPH_PAGE_SIZE_8K];
    graph_page_identity_t shared_id;
    graph_page_identity_t dir_id;
    graph_page_identity_t data_id;
    graph_page_identity_t fresh_id;
    graph_adj_descriptor_t root;
    graph_adj_hit_t hits[64];
    graph_adj_hit_t left[64];
    graph_adj_hit_t right[64];
    uint32 count = 0;
    uint32 left_n = 0;
    uint32 right_n = 0;
    uint32 i;
    uint16 slot = 0;
    graph_vid_t owner = 1;
    uint32 saved_next;

    if (graph_excl_kind_ok(0, 0) || graph_excl_kind_ok(6, 0) || graph_excl_kind_ok(15, 1) ||
        !graph_excl_kind_ok(GRAPH_OBJ_KIND_OWNER_LISTS, 1) || graph_excl_kind_ok(GRAPH_OBJ_KIND_DIR_ENTRY, 1) ||
        !graph_excl_kind_ok(GRAPH_OBJ_KIND_DIR_ENTRY, 0)) {
        return fail("kind");
    }
    if (graph_excl_locator_ok(GRAPH_OBJ_KIND_TYPE_LIST, 2, 1) ||
        !graph_excl_locator_ok(GRAPH_OBJ_KIND_TYPE_LIST, 1, 1) ||
        graph_excl_locator_ok(GRAPH_OBJ_KIND_DIR_ENTRY, 2, GRAPH_LOCATOR_DATA_PAGE) ||
        !graph_excl_locator_ok(GRAPH_OBJ_KIND_DIR_ENTRY, 1, GRAPH_LOCATOR_DATA_PAGE) ||
        !graph_excl_locator_ok(GRAPH_OBJ_KIND_SHARD_ARRAY, 2, 1)) {
        return fail("locator");
    }

    fill_identity(&shared_id, 1, GRAPH_SEG_ADJ_DIRECTORY);
    fill_identity(&dir_id, 2, GRAPH_SEG_ADJ_DIRECTORY);
    fill_identity(&data_id, 1, GRAPH_SEG_ADJ_DATA);
    fill_identity(&fresh_id, 2, GRAPH_SEG_ADJ_DATA);
    if (graph_shared_format(shared, sizeof(shared), GRAPH_ADJ_DIR_OUT, &shared_id) != OG_SUCCESS) {
        return fail("shared format");
    }
    for (i = 0; i < 32; i++) {
        if (graph_packed_put(shared, sizeof(shared), owner, 7, 1, 100 + i, 1000 + i, &slot) != OG_SUCCESS) {
            return fail("packed put");
        }
    }
    if (!graph_excl_should_promote(shared, sizeof(shared), owner, 7)) {
        return fail("should promote");
    }
    if (graph_promote_image(shared, sizeof(shared), owner, GRAPH_ADJ_DIR_OUT, 7, 1, 200, 2000, dir, sizeof(dir),
        &dir_id, data, sizeof(data), &data_id, &root) != OG_SUCCESS) {
        return fail("promote");
    }
    if (root.root.logical_page_no != 2 || root.root.object_slot != 0 || root.root.generation != 1) {
        return fail("root");
    }
    {
        graph_adj_dir_entry_t entry;
        if (graph_excl_read_dir(dir, sizeof(dir), owner, GRAPH_ADJ_DIR_OUT, 1, 0, &entry) != OG_SUCCESS ||
            entry.edge_type_id != 7 || entry.root_locator.object_slot != GRAPH_LOCATOR_DATA_PAGE ||
            entry.shard_count != 1 || entry.edge_count != 33) {
            return fail("dir entry");
        }
    }
    if (graph_data_scan(data, sizeof(data), owner, GRAPH_ADJ_DIR_OUT, 7, 1, hits, 64, &count) != OG_SUCCESS ||
        count != 33 || hits[32].eid != 2000) {
        return fail("scan 33");
    }

    saved_next = ((graph_adj_data_page_header_t *)(data + GRAPH_PAGE_HEAD_SIZE + sizeof(graph_page_identity_t)))
        ->next_page.logical_page_no;
    if (graph_data_split(data, sizeof(data), fresh, sizeof(fresh), &fresh_id) != OG_SUCCESS) {
        return fail("split");
    }
    if (((graph_adj_data_page_header_t *)(data + GRAPH_PAGE_HEAD_SIZE + sizeof(graph_page_identity_t)))
        ->next_page.logical_page_no != saved_next) {
        return fail("split kept next");
    }
    if (graph_data_scan(data, sizeof(data), owner, GRAPH_ADJ_DIR_OUT, 7, 1, left, 64, &left_n) != OG_SUCCESS ||
        graph_data_scan(fresh, sizeof(fresh), owner, GRAPH_ADJ_DIR_OUT, 7, 1, right, 64, &right_n) != OG_SUCCESS ||
        left_n + right_n != 33 || left_n == 0 || right_n == 0) {
        return fail("split scan");
    }
    {
        uint8 ordered[GRAPH_PAGE_SIZE_8K];
        graph_page_identity_t ordered_id;
        graph_adj_hit_t ordered_hits[8];
        uint32 ordered_n = 0;
        uint32 keys[5] = { 10, 30, 20, 50, 40 };
        uint32 expect[5] = { 50, 40, 30, 20, 10 };
        fill_identity(&ordered_id, 3, GRAPH_SEG_ADJ_DATA);
        if (graph_data_format_ex(ordered, sizeof(ordered), owner, GRAPH_ADJ_DIR_OUT, 7, 1, 1, GRAPH_ENTRY_SIZE_32,
            GRAPH_ENTRY_FORMAT_32, 0x80, 1, &ordered_id) != OG_SUCCESS) {
            return fail("ordered format");
        }
        for (i = 0; i < 5; i++) {
            uint8 payload[16];
            uint16 bitmap = 1;
            int32 key = (int32)keys[i];
            memset(payload, 0, sizeof(payload));
            memcpy(payload, &bitmap, sizeof(bitmap));
            memcpy(payload + 2, &key, sizeof(key));
            if (graph_data_append_exw(ordered, sizeof(ordered), 300 + i, 3000 + i, payload, 16, 1, 1, key, 1, 4) !=
                OG_SUCCESS) {
                return fail("ordered append");
            }
        }
        if (graph_data_scan(ordered, sizeof(ordered), owner, GRAPH_ADJ_DIR_OUT, 7, 1, ordered_hits, 8, &ordered_n) !=
            OG_SUCCESS || ordered_n != 5) {
            return fail("ordered scan");
        }
        for (i = 0; i < 5; i++) {
            int32 key = 0;
            memcpy(&key, ordered_hits[i].inline_bytes + 2, sizeof(key));
            if ((uint32)key != expect[i]) {
                return fail("ordered desc");
            }
        }
        {
            uint8 split_page[GRAPH_PAGE_SIZE_8K];
            graph_page_identity_t split_id;
            graph_adj_hit_t left_hits[8];
            graph_adj_hit_t right_hits[8];
            uint32 left_n = 0;
            uint32 right_n = 0;
            fill_identity(&split_id, 4, GRAPH_SEG_ADJ_DATA);
            if (graph_data_split_ex(ordered, sizeof(ordered), split_page, sizeof(split_page), &split_id, 1, 4) !=
                OG_SUCCESS) {
                return fail("ordered split");
            }
            if (graph_data_scan(ordered, sizeof(ordered), owner, GRAPH_ADJ_DIR_OUT, 7, 1, left_hits, 8, &left_n) !=
                OG_SUCCESS ||
                graph_data_scan(split_page, sizeof(split_page), owner, GRAPH_ADJ_DIR_OUT, 7, 1, right_hits, 8,
                    &right_n) != OG_SUCCESS ||
                left_n + right_n != 5 || left_n == 0 || right_n == 0) {
                return fail("ordered split scan");
            }
            for (i = 1; i < left_n; i++) {
                int32 prev = 0;
                int32 cur = 0;
                memcpy(&prev, left_hits[i - 1].inline_bytes + 2, sizeof(prev));
                memcpy(&cur, left_hits[i].inline_bytes + 2, sizeof(cur));
                if (prev < cur) {
                    return fail("ordered split left");
                }
            }
            for (i = 1; i < right_n; i++) {
                int32 prev = 0;
                int32 cur = 0;
                memcpy(&prev, right_hits[i - 1].inline_bytes + 2, sizeof(prev));
                memcpy(&cur, right_hits[i].inline_bytes + 2, sizeof(cur));
                if (prev < cur) {
                    return fail("ordered split right");
                }
            }
        }
        {
            uint8 full[GRAPH_PAGE_SIZE_8K];
            uint8 split_page[GRAPH_PAGE_SIZE_8K];
            graph_page_identity_t full_id;
            graph_page_identity_t split_id;
            uint32 filled = 0;
            uint32 again = 0;
            fill_identity(&full_id, 5, GRAPH_SEG_ADJ_DATA);
            fill_identity(&split_id, 6, GRAPH_SEG_ADJ_DATA);
            if (graph_data_format_ex(full, sizeof(full), owner, GRAPH_ADJ_DIR_OUT, 7, 1, 1, GRAPH_ENTRY_SIZE_32,
                GRAPH_ENTRY_FORMAT_32, 0x80, 1, &full_id) != OG_SUCCESS) {
                return fail("split refill format");
            }
            for (i = 0; i < 400; i++) {
                uint8 payload[16];
                uint16 bitmap = 1;
                int32 key = (int32)(1000 + i);
                status_t st;
                memset(payload, 0, sizeof(payload));
                memcpy(payload, &bitmap, sizeof(bitmap));
                memcpy(payload + 2, &key, sizeof(key));
                st = graph_data_append_exw(full, sizeof(full), 400 + i, 4000 + i, payload, 16, 1, 1, key, 1, 4);
                if (st == OG_EAGAIN) {
                    break;
                }
                if (st != OG_SUCCESS) {
                    return fail("split refill append");
                }
                filled++;
            }
            if (filled < 40 || graph_data_split_ex(full, sizeof(full), split_page, sizeof(split_page), &split_id, 1,
                4) != OG_SUCCESS) {
                return fail("split refill split");
            }
            for (i = 0; i < 400; i++) {
                uint8 payload[16];
                uint16 bitmap = 1;
                int32 key = (int32)(2000 + i);
                status_t st;
                memset(payload, 0, sizeof(payload));
                memcpy(payload, &bitmap, sizeof(bitmap));
                memcpy(payload + 2, &key, sizeof(key));
                st = graph_data_append_exw(full, sizeof(full), 800 + i, 8000 + i, payload, 16, 1, 1, key, 1, 4);
                if (st == OG_EAGAIN) {
                    break;
                }
                if (st != OG_SUCCESS) {
                    return fail("split refill again");
                }
                again++;
            }
            if (again < filled / 4) {
                return fail("split refill space");
            }
        }
        {
            uint8 reclaim_page[GRAPH_PAGE_SIZE_8K];
            graph_page_identity_t reclaim_id;
            graph_adj_data_page_header_t *reclaim_header;
            graph_adj_hit_t reclaim_hits[4];
            uint32 reclaim_n = 0;
            uint8 payload[16];
            uint16 bitmap = 1;
            int32 key = 20;
            uint16 slot_count;
            uint16 generation = 0;

            fill_identity(&reclaim_id, 7, GRAPH_SEG_ADJ_DATA);
            if (graph_data_format_ex(reclaim_page, sizeof(reclaim_page), owner, GRAPH_ADJ_DIR_OUT, 7, 1, 1,
                GRAPH_ENTRY_SIZE_32, GRAPH_ENTRY_FORMAT_32, 0x80, 1, &reclaim_id) != OG_SUCCESS) {
                return fail("reclaim format");
            }
            memset(payload, 0, sizeof(payload));
            memcpy(payload, &bitmap, sizeof(bitmap));
            memcpy(payload + 2, &key, sizeof(key));
            if (graph_data_append_exw(reclaim_page, sizeof(reclaim_page), 11, 1100, payload, 16, 1, 1, key, 1, 4) !=
                OG_SUCCESS) {
                return fail("reclaim append");
            }
            key = 10;
            memcpy(payload + 2, &key, sizeof(key));
            if (graph_data_append_exw(reclaim_page, sizeof(reclaim_page), 12, 1200, payload, 16, 1, 1, key, 1, 4) !=
                OG_SUCCESS) {
                return fail("reclaim append 2");
            }
            if (graph_data_delete_eid(reclaim_page, sizeof(reclaim_page), 1100, NULL) != OG_SUCCESS) {
                return fail("reclaim delete");
            }
            reclaim_header = (graph_adj_data_page_header_t *)(reclaim_page + GRAPH_PAGE_HEAD_SIZE +
                sizeof(graph_page_identity_t));
            if (reclaim_header->ordered_count != 2 || reclaim_header->live_count != 1) {
                return fail("delete kept order");
            }
            if (graph_data_scan(reclaim_page, sizeof(reclaim_page), owner, GRAPH_ADJ_DIR_OUT, 7, 1, reclaim_hits, 4,
                &reclaim_n) != OG_SUCCESS || reclaim_n != 1) {
                return fail("delete scan");
            }
            slot_count = reclaim_header->slot_count;
            if (graph_data_reclaim_slot(reclaim_page, sizeof(reclaim_page), 0, 0) != OG_SUCCESS) {
                return fail("reclaim slot");
            }
            if (reclaim_header->ordered_count != 1 || reclaim_header->slot_count != slot_count) {
                return fail("reclaim order");
            }
            key = 30;
            memcpy(payload + 2, &key, sizeof(key));
            if (graph_data_append_exw(reclaim_page, sizeof(reclaim_page), 13, 1300, payload, 16, 1, 1, key, 1, 4) !=
                OG_SUCCESS) {
                return fail("reclaim reuse append");
            }
            if (reclaim_header->slot_count != slot_count ||
                graph_data_slot_generation(reclaim_page, sizeof(reclaim_page), 0, &generation) != OG_SUCCESS ||
                generation != 2) {
                return fail("reclaim generation");
            }
            if (graph_data_scan(reclaim_page, sizeof(reclaim_page), owner, GRAPH_ADJ_DIR_OUT, 7, 1, reclaim_hits, 4,
                &reclaim_n) != OG_SUCCESS || reclaim_n != 2) {
                return fail("reclaim scan");
            }
            {
                int32 first = 0;
                int32 second = 0;
                memcpy(&first, reclaim_hits[0].inline_bytes + 2, sizeof(first));
                memcpy(&second, reclaim_hits[1].inline_bytes + 2, sizeof(second));
                if (first != 30 || second != 10) {
                    return fail("reclaim order");
                }
            }
        }
    }
    printf("graph excl ok\n");
    return 0;
}
