#include "knl_graph_reclaim.h"

#include <stdio.h>

static int fail(const char *msg)
{
    fprintf(stderr, "graph reclaim fail: %s\n", msg);
    return 1;
}

int main(void)
{
    if (graph_slot_reclaimable(0, 20, 10, 0, 1) != GRAPH_RECLAIM_NO) {
        return fail("uncommitted");
    }
    if (graph_slot_reclaimable(1, 10, 10, 0, 1) != GRAPH_RECLAIM_NO) {
        return fail("snapshot");
    }
    if (graph_slot_reclaimable(1, 9, 10, 0, 1) != GRAPH_RECLAIM_NO) {
        return fail("older snapshot");
    }
    if (graph_slot_reclaimable(1, 20, 10, 1, 1) != GRAPH_RECLAIM_NO) {
        return fail("undo");
    }
    if (graph_slot_reclaimable(1, 20, 10, 0, 1) != GRAPH_RECLAIM_YES) {
        return fail("ready");
    }
    if (graph_slot_reclaimable(1, 20, 10, 0, 0xFFFFu) != GRAPH_RECLAIM_RETIRE) {
        return fail("retire");
    }
    printf("graph reclaim ok\n");
    return 0;
}
