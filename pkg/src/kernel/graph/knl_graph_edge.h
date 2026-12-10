#ifndef __KNL_GRAPH_EDGE_H__
#define __KNL_GRAPH_EDGE_H__

#include "knl_graph_ddl.h"

#ifdef __cplusplus
extern "C" {
#endif

status_t knl_graph_edge_exec(knl_handle_t session, graph_ddl_def_t *def);

#ifdef __cplusplus
}
#endif

#endif
