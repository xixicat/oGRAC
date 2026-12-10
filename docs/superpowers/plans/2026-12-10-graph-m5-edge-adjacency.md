# M5 边和共享页邻接 Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [x]`) syntax for tracking.

**Goal:** 在源点所在虚分区分配规范边，把低度出边和入边写进阶段 1 的共享页 Packed 对象，并能按一条边的两个方向做一跳。

**Architecture:** 空闲桶、栈页去重和共页对象的四种改法是纯函数，放在 `knl_graph_freedir.c` 和 `knl_graph_packed.c`，单元测试不链接内核。边槽仍走 M3 的 Edge Segment 和 Extent Map，用空闲目录弹出页，不再只用顶点那种高水位。第一条边进入 `PACKED_DIRECTORY`。`DIRECT` 只提供读路径，没有任何写入把 Mode 设成 `DIRECT`。对象超过 2048B 或某一类超过 32 条时返回不支持，不建独占目录页。

**Tech Stack:** C99，`/workspace/build` 的 CMake，单元测试 `knl_graph_edge_test`，验收用本分支编出的 `ogracd`。

设计依据：`docs/superpowers/specs/2026-10-25-distributed-graph-storage-design.md` 第 26.4 节 M5，以及第 9、9.1、10.3 的共页部分、10.4 的第一条边、11.1、16.2、16.5 节。不改已经确认的设计决定。不改已记录的 8 条 SQL 失败。不进入 M6。

## Global Constraints

- 低度边放在共页 `OWNER_LISTS` 对象里。第一条边的 Mode 是 `PACKED_DIRECTORY`（2），不是 `DIRECT`（1）。
- `DIRECT` 只读。读到时按 `GRAPH_SEG_ADJ_DATA` 解析根页，校验 `owner_vid`、方向、`edge_type_id`，并且 `directory_version` 为 0。不跟随 `next_page` 链，不拆页。没有任何函数把顶点描述符写成 `DIRECT`。
- 独占目录页、`DIR_ENTRY`、`TYPE_LIST`、邻接数据页的写入和拆页留在 M6。新版本负载将超过 2048B，或某一类 `entry_count` 将超过 32 时，语句返回 `ERR_CAPABILITY_NOT_SUPPORT`，不改已经写好的页。
- `EXTERNAL_DIRECTORY`、`SUPERNODE_SHARDED`、`MIGRATING` 在读路径上返回不支持。共页上只接受种类 `OWNER_LISTS`（高 4 位为 2）。种类 0 和 6–15 视为损坏。
- 邻接项先用 `ENTRY_16`：`entry_format` 为 0，项长 16B，内容是 `neighbor_vid` 和 `eid`。没有排序键，`sort_key_id` 和 `sort_desc` 都是 0。
- 规范边槽用 `COMPACT`，40B。`property_mode` 为 0 时 `property_rowid` 无效；有用户属性时为 3，属性行在该边类型已有的 PCR 堆表里。
- 边页按可分配槽分四桶。可分配槽是位图里的 0。`allocatable == 0` 不进目录；`allocatable * 4 <= slots` 是桶 3；`allocatable * 2 <= slots` 是桶 2；`allocatable * 4 <= slots * 3` 是桶 1；其余是桶 0。分配从桶 3 向桶 0 找第一条非空链。
- 共享页按剩余字节分四档，OUT 用桶 0–3，IN 用桶 4–7。`free_bytes < 56` 不进目录；`56 <= free_bytes < 256` 是档 3；`256 <= free_bytes < 1024` 是档 2；`1024 <= free_bytes < 2056` 是档 1；`free_bytes >= 2056` 是档 0。邻接目录段的索引键是 `schema_layout_id = 0`、`slot_size = 0`。
- 同一个逻辑页号在全部桶里最多出现一次。弹出和归还只写 Redo，不写用户事务 Undo，也不占空闲目录页的 ITL。回滚不改栈。
- `IN_FREE_DIRECTORY` 与 `CHECKED_OUT` 不能同时为 1。崩溃留下的 `CHECKED_OUT` 页，在持有它的写入发现页上每个 ITL 的事务都已结束时，按当前空槽或剩余字节归还。
- 共页对象的四种改法：新版本不超过原区间就覆盖；紧邻空闲且空闲够增长部分就延伸；否则整份搬到空闲区并留下旧槽号；删除后仍有可见边就缩短。放不下且仍不超过 2048B、每一类不超过 32 条时换到另一张共页，Mode 不变，`edge_count_hint` 不改。
- 能在原共页完成的插入不回写顶点槽。第一次建立邻接和换页才更新 Locator。
- 建边加锁只覆盖这次修改的数据页，按物理 `page_id`（file，page）升序。空闲目录的弹出和归还不放进这组锁。页集合变了就释放数据页，继续使用已经分配的 EID，再重试。写完后复查两端顶点槽的 generation，不一致或已提交删除就报端点不存在并回滚。
- 跨分区边必须同时满足：规范边分区等于 `src_vid` 分区，出邻接分区等于 `src_vid` 分区，入邻接分区等于 `dst_vid` 分区，`EID` 分区等于 `src_vid` 分区，出项 `neighbor_vid` 等于 `dst_vid`，入项 `neighbor_vid` 等于 `src_vid`。
- EID 用现有的 `graph_make_eid`，布局 `VP16_PAGE24_SLOT8_GEN16`。逻辑页超过 `0x00FFFFFF` 拒绝。generation 首次为 1。
- 新 redo 只追加：`RD_GRAPH_FREE_POP = 205`，`RD_GRAPH_FREE_PUSH = 206`。不改 200–204 的语义。边槽初始化继续用 `RD_GRAPH_ALLOC_SLOT`，重放时按页类型写边页头，不把边页当成顶点页。共页字节和顶点描述符用 `RD_GRAPH_UPDATE_BYTES`。
- Cypher 增加 `MATCH` 两端再 `CREATE` 一条边，以及一跳的 `->`、`<-` 和无向 `-`。已有的顶点 `CREATE` / `MATCH` 语句不改解析结果。
- 不做删边、删点、`SET` / `REMOVE`、独占目录、分片和 M6 的邻接数据页写入。

## File map

- `pkg/src/kernel/graph/knl_graph_freedir.h`、`knl_graph_freedir.c`：四档边桶、八档共享桶、栈的压入弹出、同一页只进一个桶、`CHECKED_OUT` 认领判断。
- `pkg/src/kernel/graph/knl_graph_packed.h`、`knl_graph_packed.c`：共页格式化、四种原地修改、换页所需字节、`ENTRY_16` 列表扫描。
- `pkg/src/kernel/graph/knl_graph_adj.h`、`knl_graph_adj.c`：`NO_ADJACENCY`、`PACKED_DIRECTORY` 和只读 `DIRECT` 的解析。`EXTERNAL` 及更高模式返回不支持。
- `pkg/src/kernel/graph/knl_graph_edge.h`、`knl_graph_edge.c`：边页、空闲目录日志、`graph_create_edge`、`graph_get_edge`、一跳。
- `pkg/src/kernel/graph/knl_graph_redo.h`、`knl_graph_redo.c`：205、206，以及边页上的槽重放。
- `pkg/src/kernel/persist/knl_log_type.h`、`knl_log_mgr.h`、`knl_abr.c`、`pkg/src/cluster/dtc_recovery.c`：登记新 redo。
- `pkg/src/ogsql/parser_ddl/ddl_graph_parser.c`、`pkg/src/kernel/graph/knl_graph_ddl.h`、`knl_graph_vertex.c`：Cypher 和执行入口。
- `pkg/test/unit_test/ut/kernel/graph_edge_test.c`。

### Task 1: 空闲桶和栈

**Files:**
- Create: `pkg/src/kernel/graph/knl_graph_freedir.h`
- Create: `pkg/src/kernel/graph/knl_graph_freedir.c`
- Test: `pkg/test/unit_test/ut/kernel/graph_edge_test.c`

**Interfaces:**
- Produces: `graph_edge_free_bucket`、`graph_shared_free_bucket`、`graph_free_stack_push`、`graph_free_stack_pop`、`graph_free_claim_checked_out`。

- [x] **Step 1: 写失败测试。** 196 个槽里可分配 196、147、98、49、0 分别落到桶 0、1、2、3 和不进目录。共享页剩余 55、56、255、256、1023、1024、2055、2056 字节分别是不进目录、档 3、档 3、档 2、档 2、档 1、档 1、档 0。IN 档再加 4。同一页压进桶 3 后再压进桶 0 失败；弹出后再压进桶 0 成功。`CHECKED_OUT` 且没有活动 ITL 时可以认领；还有活动 ITL，或者两位同时为 1，不可以。
- [x] **Step 2: 跑测试，确认断言失败。**
- [x] **Step 3: 实现桶和栈。** 栈顶是 `entry_count`。压入前扫描已有页号。
- [x] **Step 4: 测试打印这些断言通过。**

### Task 2: 共页对象的四种改法

**Files:**
- Create: `pkg/src/kernel/graph/knl_graph_packed.h`
- Create: `pkg/src/kernel/graph/knl_graph_packed.c`
- Test: `pkg/test/unit_test/ut/kernel/graph_edge_test.c`

**Interfaces:**
- Produces: `graph_shared_format`、`graph_packed_put`、`graph_packed_read`、`graph_packed_needed`。

- [x] **Step 1: 写失败测试。** 8KB 共页格式化后 `owner_vid` 为 0，`directory_version` 为 0，`next_page` 为空，标志同时有 `PACKED` 和 `SHARED`。放入一条 `ENTRY_16` 后，原区间覆盖不换 `object_slot`。紧邻空闲时延伸。原区间后面被别的对象挡住时，整份搬到空闲区，槽号和 generation 不变。缩短后 `entry_count` 减少，空闲尾部并回去。第 33 条同类边返回错误，页上的 32 条还在。负载超过 2048B 返回错误。
- [x] **Step 2: 跑测试，确认断言失败。**
- [x] **Step 3: 实现共页图像。** 空闲区是 `free_begin` 到 `free_end` 的单一区间。Side Slot 从 `free_end` 向下长。热路径不搬其他顶点的对象。
- [x] **Step 4: 测试通过。**

### Task 3: 只读 DIRECT 和共页扫描

**Files:**
- Create: `pkg/src/kernel/graph/knl_graph_adj.h`
- Create: `pkg/src/kernel/graph/knl_graph_adj.c`
- Test: `pkg/test/unit_test/ut/kernel/graph_edge_test.c`

**Interfaces:**
- Produces: `graph_adj_scan_packed`、`graph_adj_scan_direct`、`graph_edge_identity_ok`、`graph_page_id_less`。

- [x] **Step 1: 写失败测试。** `NO_ADJACENCY` 的扫描结果是 0 条。共页对象主人不对、页头 `owner_vid` 不是 0、或 `directory_version` 不是 0 时拒绝。手工格式化一张 `DIRECT` 邻接数据页，`directory_version` 为 0，能读出唯一的 `neighbor_vid` 和 `eid`。`next_page` 非空时返回不支持，不拆页。`EXTERNAL` 返回不支持。六条身份都成立时 `graph_edge_identity_ok` 为真，改动任何一条都为假。两个 `page_id` 按 file、page 升序比较，顺序与输入顺序无关。
- [x] **Step 2: 跑测试，确认断言失败。**
- [x] **Step 3: 实现扫描。** `DIRECT` 函数只读入参页，不分配页，不改 Mode。
- [x] **Step 4: 测试打印 `graph edge ok`。**

### Task 4: 边页、空闲目录和建边

**Files:**
- Create: `pkg/src/kernel/graph/knl_graph_edge.h`
- Create: `pkg/src/kernel/graph/knl_graph_edge.c`
- Modify: `pkg/src/kernel/graph/knl_graph_redo.h`
- Modify: `pkg/src/kernel/graph/knl_graph_redo.c`
- Modify: `pkg/src/kernel/persist/knl_log_type.h`
- Modify: `pkg/src/kernel/persist/knl_log_mgr.h`
- Modify: `pkg/src/kernel/persist/knl_abr.c`
- Modify: `pkg/src/cluster/dtc_recovery.c`
- Modify: `pkg/src/kernel/BUILD.bazel`
- Modify: `pkg/test/unit_test/ut/kernel/CMakeLists.txt`

**Interfaces:**
- Produces: `graph_create_edge`、`graph_get_edge`、`graph_edge_locate`、`graph_adj_open`、`graph_adj_fetch`、`graph_adj_close`。

- [x] **Step 1: 增加 `RD_GRAPH_FREE_POP = 205` 和 `RD_GRAPH_FREE_PUSH = 206`。** 重放只改栈顶、页计数和边页或共享页的两位标志。不改 `RD_TYPE_END`。`RD_GRAPH_ALLOC_SLOT` 看到 `PAGE_TYPE_GRAPH_EDGE` 时写 `graph_edge_page_header_t` 的 `used_slots` 和 `free_hint`。
- [x] **Step 2: 边段第一次分配时格式化空闲目录索引页，`free_layout_directory` 指向它。** 顶点段保持 0。弹出按第 9.1 节单独做原子日志。没有可分配页就格式化新页，边页槽宽 40B，`slots_per_page` 不超过 256。
- [x] **Step 3: `graph_create_edge` 从源点分区分配 EID，写规范槽、源点出邻接、终点入邻接。** 有属性时先插入属性行并释放堆页，再写图页。数据页按 `page_id` 升序进入。失败回滚到本语句保存点。`GRAPH_CRASH_POINT=edge` 在这三条 redo 刷盘之后、提交之前退出。
- [x] **Step 4: 编译 `ogkernel` 和 `knl_graph_edge_test`。** 测试打印 `graph edge ok`。

### Task 5: 最薄的边 Cypher

**Files:**
- Modify: `pkg/src/kernel/graph/knl_graph_ddl.h`
- Modify: `pkg/src/ogsql/parser_ddl/ddl_graph_parser.c`
- Modify: `pkg/src/kernel/graph/knl_graph_vertex.c`

- [x] **Step 1: `MATCH (a:Type {id: '...'}),(b:Type {id: '...'}) CREATE (a)-[:Edge {...}]->(b)` 使用当前图。** 边类型按名称和两端顶点类型解析。属性写入边属性堆表。
- [x] **Step 2: `MATCH (a)-[r:Edge]->(b)`、`<-` 和无向 `-` 做一跳。** `RETURN r.prop, id(b)` 写 `GRAPH_EDGE_RESULT`。无向把出边和入边都扫出来，同一条 EID 只出现一次。
- [x] **Step 3: 端点不存在时语句失败，不留下半条边。** 已有顶点 `CREATE` 和 `MATCH` 的解析不变。

### Task 6: 本分支 ogracd 验收

- [x] **Step 1: 建图、建两个顶点类型或一个类型、建边类型、建两个顶点、`CREATE` 一条边。** 正向和反向都能点到对端，边属性能读回。再 `CREATE` 一个不存在的端点，语句失败。
- [x] **Step 2: 两个端点落在不同虚分区。** 日志里的六条身份校验都成立。
- [x] **Step 3: 一个会话插入边后不提交，另一个会话一跳看不到。** 回滚后规范边、出邻接和入邻接都看不到。提交后两个方向都能看到。
- [x] **Step 4: `GRAPH_CRASH_POINT=edge` 在三条 redo 刷盘、提交前退出。** 重启后这条边三个位置都没有。提交之后杀进程，重启后三个位置都在。
- [x] **Step 5: 每个顶点每一类边不超过 32 条。** 重启后一跳结果与插入集合一致。A→B 与 B→A 按 `page_id` 升序加锁，两句都能完成，不交叉等待。

验收通过后停住，不开始 M6。

## 本分支验收记录

`knl_graph_edge_test` 打印 `graph edge ok`。本分支 `ogracd` 上，`g_m5b`（虚分区 4）的 `hub` 写出 32 条 `Knows`。一跳正向读回 `n00`–`n31`，反向 `n00` 读到 `prop=n00`。第 33 条返回 OG-00101（`shared adjacency above 32 entries or 2048 bytes`），没有升成独占目录。

缺端点 `nosuch` 返回 OG-00708，源点已有的边还在。`r→s` 写入后 `ROLLBACK`，正向和反向都没有匹配。`p→q` 与 `q→p` 的 `GRAPH_EDGE_CHECK` 都是 `ok=1`，分区分别是边 3 / 出 3 / 入 0 和边 0 / 出 0 / 入 1（2026-12-10 20:18 Asia/Shanghai）。

未提交的 `w0→w1` 本会话能读到 `prop=hold3`。另一会话看到活动事务（`status=1`）且没有匹配；`COMMIT` 之后 `status=0`，正向读到 `hold3`（2026-12-10 20:21 Asia/Shanghai）。同一时刻的 `k0→k1` 和 `k1→k0` 都完成，没有交叉等待。

`GRAPH_CRASH_POINT=edge` 在 `c0→c1` 刷盘后退出（日志 `GRAPH_CRASH point=edge`，2026-12-10 20:24 Asia/Shanghai）。不带这个环境变量重启，`c0` 和 `c1` 都没有这条边，`hub` 的 32 条和 `k0`/`k1` 还在。随后 `kill -9` 本进程再重启，`hub` 仍是 32 条，`k0` 读到 `ka`，`k1` 读到 `kb`，`c0` 仍然没有。cms 进程没有动。到此停住，不开始 M6。
