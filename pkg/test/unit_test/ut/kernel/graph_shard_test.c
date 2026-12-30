#include "knl_graph_shard.h"

#include <stdio.h>

static int fail(const char *msg)
{
    fprintf(stderr, "graph shard fail: %s\n", msg);
    return 1;
}

int main(void)
{
    uint32 lower = 0;
    uint32 upper = 0;
    uint32 prev_upper = 0;
    uint16 shard;
    uint16 again;
    uint16 i;
    uint64 vid = 0x0102030405060708ULL;

    if (graph_shard_of(vid, 16, &shard) != 0) {
        return fail("route");
    }
    if (graph_shard_of(vid, 16, &again) != 0 || again != shard) {
        return fail("stable");
    }
    if (shard >= 16) {
        return fail("range");
    }
    if (graph_shard_bounds(16, 0, &lower, &upper) != 0 || lower != 0) {
        return fail("first bound");
    }
    prev_upper = upper;
    for (i = 1; i < 16; i++) {
        if (graph_shard_bounds(16, i, &lower, &upper) != 0) {
            return fail("bound");
        }
        if (lower != prev_upper + 1u) {
            return fail("gap");
        }
        if (upper < lower) {
            return fail("order");
        }
        prev_upper = upper;
    }
    if (prev_upper != 0xFFFFFFFFu) {
        return fail("cover");
    }
    if (graph_shard_of(vid, 1, &shard) == 0) {
        return fail("one shard");
    }
    printf("graph shard ok\n");
    return 0;
}
