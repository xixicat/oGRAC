#include "knl_graph_reclaim.h"

int graph_slot_reclaimable(int delete_committed, uint64 min_snapshot_scn, uint64 delete_scn, int undo_needed,
    uint16 generation)
{
    if (!delete_committed || undo_needed || min_snapshot_scn <= delete_scn) {
        return GRAPH_RECLAIM_NO;
    }
    if (generation == 0xFFFFu) {
        return GRAPH_RECLAIM_RETIRE;
    }
    return GRAPH_RECLAIM_YES;
}
