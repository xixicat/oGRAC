#ifndef __KNL_GRAPH_RECLAIM_H__
#define __KNL_GRAPH_RECLAIM_H__

#include "cm_defs.h"

#ifdef __cplusplus
extern "C" {
#endif

#define GRAPH_RECLAIM_NO 0
#define GRAPH_RECLAIM_YES 1
#define GRAPH_RECLAIM_RETIRE 2

int graph_slot_reclaimable(int delete_committed, uint64 min_snapshot_scn, uint64 delete_scn, int undo_needed,
    uint16 generation);

#ifdef __cplusplus
}
#endif

#endif
