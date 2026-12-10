# M4 顶点垂直分区 Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [x]`) syntax for tracking.

**Goal:** 在顶点段上按逻辑页高水位分配顶点槽，同一事务写入属性行、ID Map 和类型 Label 倒排，并能用最薄的 Cypher 建点、按外部 ID 点查。

**Architecture:** 槽位图、`free_hint` 和页内分配是纯函数，放在 `knl_graph_slot.c`，单元测试不链接内核。顶点段仍走 M3 的 Segment 和 Extent Map。第一期只格式化高水位末页；末页满了才格式化下一页并把 `next_logical_page_no` 加一。槽初始化、位图、`used_slots` 和 `free_hint` 写在一条 `RD_GRAPH_ALLOC_SLOT` 里。回滚只清自己的位，不把位图字节写回旧值。属性行走该顶点类型已有的 PCR 堆表。ID Map 和 Label 倒排各是一张带唯一 PCR B-tree 的堆表，入口记在 `SYS_GRAPH_INDEX`。

**Tech Stack:** C99，`/workspace/build` 的 CMake，单元测试 `knl_graph_slot_test`，验收用本分支编出的 `ogracd`。

设计依据：`docs/superpowers/specs/2026-10-25-distributed-graph-storage-design.md` 第 26.4 节 M4，以及第 6.2、8.2、13、15、16.1 节和 `RD_GRAPH_ALLOC_SLOT`。不改已经确认的设计决定。不改已记录的 8 条 SQL 失败。不进入 M5。

## Global Constraints

- 第一期只在高水位末页上分配。末页还有可分配槽时，从该页的 `free_hint` 扫描位图，最多回绕一次。末页没有可分配槽时，格式化 `next_logical_page_no` 指向的新页，然后把高水位加一。
- 不扫描高水位以下的页。那些页上已经清掉的槽先留着。`free_layout_directory` 保持 0，不建 `PAGE_TYPE_GRAPH_FREE_DIR`。
- 序号是 `logical_page_no * slots_per_page + slot_id`，放不进 32 位就拒绝分配。VID 用现有的 `graph_make_vid`，generation 首次为 1。
- 位图是最低位在前。尾部超出 `slots_per_page` 的位格式化时写 1。`used_slots` 不含这些尾部位。
- 找到槽 `n` 后，`used_slots == slots_per_page` 时 `free_hint` 写 `UINT16_MAX`，否则写 `(n + 1) % slots_per_page`。
- 槽初始化、位图置位、`used_slots` 和 `free_hint` 在同一个页闩和一条 redo 里完成。恢复后不能出现“位已置位但槽未初始化”。
- 位图和 `used_slots` 是多个事务共用的。Undo 只记录“分配了槽 n”。回滚清第 n 位、`used_slots` 减 1，`free_hint` 取当前值和 n 的较小值；原来是 `UINT16_MAX` 时取 n。不把整段位图写回旧字节。
- 顶点页默认 `itl_capacity` 是 8。可见顶点的 `label_set_id` 不能是 0。类型名是常用 Label 时，这个字是 `1 << common_ordinal`。
- 属性行、ID Map、Label 倒排和顶点槽在同一个事务里提交。属性行写入后核对 `owner_id` 和 generation。
- ID Map 的键是 `(namespace_id, external_id)`，值是 VID。Label 倒排的键是 `(label_id, virtual_partition_id, vid)`。图级身份由每图一张表和 `SYS_GRAPH_INDEX` 的 `graph_id` 表达。索引种类 1 是 ID Map，2 是 Label 倒排。
- 顶点段的 `logical_extent_pages` 取表空间 Extent 页数，只要它是 8 到 128 之间的 2 的幂。这样逻辑页号连续。其它 Segment 仍用 128，不改变 M3 已有段的入口。
- 顶点段发布 Extent 时不把 `next_logical_page_no` 跳到 Extent 末尾。高水位只由顶点分配每次加一。
- Cypher 只接受 `CREATE (n:Type {...})` 和 `MATCH (n:Type {key: $v}) RETURN n.prop, id(n)`。`$name` 从本会话的 `GRAPH BIND` 取值。`AS OF SCN` 用来读旧快照。
- 不做删点、安全回收、`SET`/`REMOVE` Label、边、M5 的邻接。

## File map

- `pkg/src/kernel/graph/knl_graph_slot.h`、`knl_graph_slot.c`：页图像上的格式化、分配、回滚、位图。
- `pkg/src/kernel/graph/knl_graph_vertex.h`、`knl_graph_vertex.c`：段上的高水位、redo/undo、属性行、两棵索引、点查。
- `pkg/src/kernel/graph/knl_graph_redo.h`、`knl_graph_redo.c`：`RD_GRAPH_ALLOC_SLOT`、`RD_GRAPH_UNDO_ALLOC`、`RD_GRAPH_UPDATE_BYTES`。
- `pkg/src/kernel/graph/knl_graph_segment.c`：顶点段的 Extent 页数和高水位归属。
- `pkg/src/upgrade_check/knl_undo_persist.h`、`pkg/src/kernel/xact/knl_tran.c`：图 Undo 类型。
- `pkg/src/ogsql/parser_ddl/ddl_graph_parser.c`：Cypher 和 `GRAPH BIND` / `GRAPH LOAD` / `GRAPH CHECK`。
- `pkg/test/unit_test/ut/kernel/graph_slot_test.c`。

### Task 1: 页内槽分配

**Files:**
- Create: `pkg/src/kernel/graph/knl_graph_slot.h`
- Create: `pkg/src/kernel/graph/knl_graph_slot.c`
- Test: `pkg/test/unit_test/ut/kernel/graph_slot_test.c`

**Interfaces:**
- Produces: `graph_slot_format`、`graph_slot_alloc`、`graph_slot_undo_alloc`、`graph_slot_bit`、`graph_phase1_target`。

- [x] **Step 1: 写失败测试。** 8KB、48B、8 个 ITL 得到 164 个槽。槽 0 置最低位。两个分配都成功后，撤销第一个，第二个位和 `used_slots == 1` 还在。满页后 `free_hint` 是 `UINT16_MAX`。`free_hint` 指到已占用槽时回绕找到前面的空槽。高水位 2 且末页未满时，目标页是 1，不是 0。
- [x] **Step 2: 跑 `knl_graph_slot_test`，确认断言失败。**
- [x] **Step 3: 实现页图像函数。** 分配只改当前页。`graph_phase1_target` 在末页满时返回 `hwm` 并把新高水位设为 `hwm + 1`。
- [x] **Step 4: 测试打印 `graph slot ok`。**

### Task 2: 槽 redo 和逻辑 Undo

**Files:**
- Modify: `pkg/src/kernel/persist/knl_log_type.h`
- Modify: `pkg/src/kernel/graph/knl_graph_redo.h`、`knl_graph_redo.c`
- Modify: `pkg/src/kernel/persist/knl_log_mgr.h`
- Modify: `pkg/src/kernel/persist/knl_abr.c`
- Modify: `pkg/src/cluster/dtc_recovery.c`
- Modify: `pkg/src/upgrade_check/knl_undo_persist.h`
- Modify: `pkg/src/kernel/xact/knl_tran.c`

**Interfaces:**
- Produces: `RD_GRAPH_ALLOC_SLOT = 202`，`RD_GRAPH_UNDO_ALLOC = 203`，`RD_GRAPH_UPDATE_BYTES = 204`。
- Produces: `UNDO_GRAPH_ALLOC_SLOT = 56`，`UNDO_GRAPH_UPDATE_BYTES = 57`。

- [x] **Step 1: 重放 `RD_GRAPH_ALLOC_SLOT` 时写槽字节、置位、写入 `used_slots` 和 `free_hint`，并写对应 ITL。** 重放两次结果相同。
- [x] **Step 2: `RD_GRAPH_UNDO_ALLOC` 清指定位、写回该槽的前镜像，并写入回滚后的计数和 hint。** 位已经是 0 时不把 `used_slots` 再减一次。
- [x] **Step 3: `tx_undo_one_row` 认出这两种 Undo。** 回滚函数自己清位，不恢复其它槽的位。
- [x] **Step 4: 两条 redo 都允许在 nolog 页重放，DTC 能从记录开头读出页号。**

### Task 3: 高水位和点查

**Files:**
- Create: `pkg/src/kernel/graph/knl_graph_vertex.h`
- Create: `pkg/src/kernel/graph/knl_graph_vertex.c`
- Modify: `pkg/src/kernel/graph/knl_graph_segment.c`

**Interfaces:**
- Consumes: `graph_open_segment`、`graph_bind_extent`、`graph_resolve_page`、`graph_format_logged`。
- Produces: `graph_vertex_locate`、`graph_get_vertex`、`graph_create_vertex`、`graph_idmap_lookup`。

```c
typedef struct st_graph_vertex_insert {
    uint32 namespace_id;
    uint32 label_id;
    uint32 schema_layout_id;
    uint16 common_ordinal;
    uint16 virtual_partition_id;
    uint32 property_table_id;
    char external_id[128];
} graph_vertex_insert_t;

status_t graph_vertex_locate(knl_session_t *session, graph_vid_t vid, graph_slot_location_t *location);
status_t graph_get_vertex(knl_session_t *session, graph_vid_t vid, knl_scn_t query_scn,
    graph_vertex_view_t *vertex);
status_t graph_create_vertex(knl_session_t *session, graph_ddl_def_t *def, graph_vid_t *vid);
status_t graph_idmap_lookup(knl_session_t *session, uint32 graph_id, uint32 namespace_id,
    const char *external_id, graph_vid_t *vid, bool32 *found);
```

- [x] **Step 1: 顶点段创建时，Extent 页数等于表空间 Extent 页数（2 的幂且不超过 128）。** 发布顶点 Extent 不推进 `next_logical_page_no`。
- [x] **Step 2: 分配只读段头的高水位。** 末页未满就在末页取槽。末页满了先格式化下一页并提交新的高水位，再在新页取槽 0。
- [x] **Step 3: `graph_get_vertex` 按查询 SCN 判断 ITL。** 未提交且不是本事务的槽不可见。已提交但 SCN 晚于查询 SCN 的槽不可见。`label_set_id` 为 0 不可见。
- [x] **Step 4: 下一个序号超过 32 位时返回错误，不推进高水位。**

### Task 4: 属性行、ID Map、Label 倒排

**Files:**
- Modify: `pkg/src/kernel/graph/knl_graph_vertex.c`

- [x] **Step 1: 每个图第一次建顶点时创建 `G_IDMAP_<graph_id>` 和 `G_LABEL_<graph_id>`。** 唯一索引分别是 `(NAMESPACE_ID, EXTERNAL_ID)` 和 `(LABEL_ID, VPART, VID)`。把索引入口写入 `SYS_GRAPH_INDEX`。
- [x] **Step 2: 同一事务里分配槽、插入属性行、插入 ID Map、插入类型 Label。** 属性行的 `OWNER_ID` 是 VID，`OWNER_GENERATION` 是 1。插入后读回这两列，不一致就回滚到本语句的保存点。
- [x] **Step 3: 重复的外部 ID 返回“对象已存在”，不留下新槽。**
- [x] **Step 4: `graph_idmap_lookup` 走 ID Map 的唯一索引，不扫整表。**

### Task 5: 最薄 Cypher

**Files:**
- Modify: `pkg/src/kernel/graph/knl_graph_ddl.h`
- Modify: `pkg/src/ogsql/parser_ddl/ddl_graph_parser.c`
- Modify: `pkg/src/ogsql/parser/ogsql_parser.c`
- Modify: `pkg/src/ogsql/parser_ddl/ddl_parser.c`
- Modify: `pkg/src/ogsql/ogsql_context.h`
- Modify: `pkg/src/ogsql/executor/ddl_executor.c`
- Modify: `pkg/src/ogsql/executor/ogsql_privilege.c`

- [x] **Step 1: `CREATE (n:Type {id: '...', ...})` 使用 `USE GRAPH` 的当前图。** 名为 `id` 的属性是外部 ID，分区是它的哈希对虚分区数取模。
- [x] **Step 2: `GRAPH BIND name 'value'` 把参数留在本会话。** `MATCH (n:Type {id: $name}) RETURN n.prop, id(n)` 用这个值点查。字面量也可以。
- [x] **Step 3: `AS OF SCN n` 把查询 SCN 传给 `graph_get_vertex`。** 结果写一条 `GRAPH_VERTEX_RESULT` 日志。
- [x] **Step 4: `GRAPH LOAD` 和 `GRAPH CHECK` 只给本分支验收用。** 它们调用和 Cypher 相同的 `graph_create_vertex`、`graph_idmap_lookup`、`graph_get_vertex`。

### Task 6: 本分支 ogracd 验收

- [x] **Step 1: 建图、建顶点类型、`CREATE` 一条、`MATCH` 点查到同一 VID 和属性。** 再 `CREATE` 同一个外部 ID，语句失败。
- [x] **Step 2: 一个会话插入后不提交，另一个会话点查不到。** 提交后能查到。用更小的 `AS OF SCN` 查不到这条新顶点。
- [x] **Step 3: 填满一页后日志里的 `free_hint` 是 65535。** 撤销只影响自己的槽；这一条由 `knl_graph_slot_test` 覆盖位图，再在 ogracd 上把先插入的那条回滚，后插入的仍能点查。
- [x] **Step 4: `GRAPH_CRASH_POINT=slot` 在槽 redo 刷盘、事务提交前退出。** 重启后这条外部 ID 查不到，页上不存在“位已置位但槽未初始化”。提交之后杀进程，重启后点查仍在。
- [x] **Step 5: 10 万个顶点落在多个虚分区和多页上。** 重启后 `GRAPH CHECK` 全部点查成功。

验收通过后停住，不开始 M5。

## 本分支验收记录

`knl_graph_slot_test` 打印 `graph slot ok`。本分支 `ogracd` 上，`g_m4`（虚分区 4）的 `CREATE (n:Person {id: 'a', name: 'b'})` 点查到 `vid=1`、`prop=b`。再插同一个外部 ID 返回 OG-00729（`G_IDMAP_3_UK`），服务进程还在，原来的点仍能点查。

未提交的 `pend2` 另一个会话点查 `visible=0`。`COMMIT` 之后 `visible=1`、`prop=hid`。`AS OF SCN 52566446956545` 点查 `visible=0`。会话 A 插入 `rb1` 不提交，会话 B 插入并提交 `rb2`，A 回滚后 `rb2` 仍是 `visible=1`、`prop=second`，`rb1` 是 `visible=0`。两位图共享页由单元测试覆盖。

`g_m4_page`（虚分区 1）填满一页后日志是 `GRAPH_VERTEX_PAGE full=1 hint=65535 logical=0 used=164 slots=164`（2026-12-10 19:21 Asia/Shanghai）。

`GRAPH_CRASH_POINT=slot` 插入 `crash1` 后进程退出。不带这个环境变量重启，点查 `visible=0`。`crash2` 提交后 `kill -9`，再重启点查 `vid=562949953486849`、`prop=kept`、`visible=1`，`crash1` 仍然查不到（2026-12-10 19:22 Asia/Shanghai）。

`GRAPH LOAD Person COUNT 100000 PREFIX v` 记到 `done=100000`，期间有 609 条满页日志。重启后 `GRAPH_VERTEX_CHECK total=100000 misses=0`（2026-12-10 19:23 Asia/Shanghai）。到此停住，不开始 M5。
