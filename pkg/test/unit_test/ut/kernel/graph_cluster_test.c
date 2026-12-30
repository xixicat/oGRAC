#include "knl_graph_cluster.h"
#include "knl_graph_extent.h"
#include "knl_graph_id.h"

#include <stdio.h>

static int fail(const char *msg)
{
    fprintf(stderr, "graph cluster fail: %s\n", msg);
    return 1;
}

int main(void)
{
    graph_vid_t vid = 0;
    graph_vid_fields_t fields;
    uint16 place = 0;
    uint16 again = 0;
    uint8 choice = 0;
    graph_extent_cache_entry_t entry;
    graph_mapping_guard_t guard;
    uint32 writer = 0;

    if (graph_make_vid(7, 3, 1, &vid) != OG_SUCCESS) {
        return fail("vid");
    }
    if (graph_decode_vid(vid, &fields) != OG_SUCCESS || fields.virtual_partition_id != 7) {
        return fail("vpart");
    }
    if (graph_place_id(7, 65536, 1024, &place) != 0 || place != 0) {
        return fail("place");
    }
    if (graph_place_id(64, 65536, 1024, &again) != 0 || again != 1) {
        return fail("place next");
    }
    if (graph_route_local(0, 0) != 1 || graph_route_local(0, 1) != 0) {
        return fail("route");
    }
    if (graph_prefetch_choice(4, 8, &choice) != 0 || choice != GRAPH_PREFETCH_PULL) {
        return fail("pull");
    }
    if (graph_prefetch_choice(4, 129, &choice) != 0 || choice != GRAPH_PREFETCH_SHIP) {
        return fail("ship");
    }
    if (graph_prefetch_choice(200, 8, &choice) != 0 || choice != GRAPH_PREFETCH_SHIP) {
        return fail("many pages");
    }
    entry.graph_id = 1;
    entry.virtual_partition_id = 7;
    entry.segment_kind = 1;
    entry.logical_extent_no = 0;
    entry.mapping_version = 3;
    entry.allocation_generation = 2;
    entry.valid = 1;
    if (!graph_extent_cache_hit(&entry, 1, 7, 1, 0, 3, 2)) {
        return fail("cache hit");
    }
    if (graph_extent_cache_hit(&entry, 1, 7, 1, 0, 4, 2)) {
        return fail("cache version");
    }
    if (graph_extent_cache_hit(&entry, 1, 7, 1, 0, 3, 9)) {
        return fail("cache generation");
    }
    if (graph_write_allowed(0, 0) != 1 || graph_write_allowed(0, 1) != 0) {
        return fail("write");
    }
    if (graph_writer_of(0, &writer) != 0 || writer != 0) {
        return fail("writer");
    }

    guard.owner = 0;
    guard.busy = 0;
    guard.share_count = 0;
    if (graph_mapping_guard_enter_s(&guard, 1) != OG_SUCCESS) {
        return fail("s1");
    }
    if (graph_mapping_guard_enter_s(&guard, 2) != OG_SUCCESS) {
        return fail("s2");
    }
    if (graph_mapping_guard_enter(&guard, 3) != OG_ERROR) {
        return fail("x blocked");
    }
    if (graph_mapping_guard_leave_s(&guard, 1) != OG_SUCCESS ||
        graph_mapping_guard_leave_s(&guard, 2) != OG_SUCCESS) {
        return fail("s leave");
    }
    if (graph_mapping_guard_enter(&guard, 3) != OG_SUCCESS) {
        return fail("x");
    }
    if (graph_mapping_guard_enter_s(&guard, 4) != OG_ERROR) {
        return fail("s blocked");
    }
    if (graph_mapping_guard_leave(&guard, 3) != OG_SUCCESS) {
        return fail("x leave");
    }
    if (graph_mapping_guard_enter_s(&guard, 4) != OG_SUCCESS ||
        graph_mapping_guard_leave_s(&guard, 4) != OG_SUCCESS) {
        return fail("s again");
    }

    printf("graph cluster ok\n");
    return 0;
}
