# M3 Segment、Extent Map 与 Redo Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** 第一次写入时建立图 Segment，用现有表空间登记 `SYS_GRAPH_SEGMENT`，并用单层或基数路径的 Extent Map 把逻辑页翻译成物理页。映射只通过一次根引用发布，重启后只能看到完整的旧映射或完整的新映射。

**Architecture:** 纯函数放在 `pkg/src/kernel/graph/knl_graph_extent.c`，单元测试不链接整份内核。Segment Head、Extent Entry 和映射引用沿用 `knl_graph_persistent.h` 里已经定死的布局。Redo 类型使用设计第 7.6 节的区间 `LOG_TYPE_GRAPH = 200`。`RD_GRAPH_FORMAT_PAGE` 和 `RD_GRAPH_EXTENT_PUBLISH` 登记到现有 `g_lmgrs`，重放时把记录写到当前页。映射是否完整由 `graph_extent_recover` 决定：只重放最后一个 `COMMIT` 之前的格式化页和根发布。物理 Extent 仍由现有表空间分配，本里程碑不另写分配器。

**Tech Stack:** C99，`/workspace/build` 里的 CMake，单元测试目标 `knl_graph_extent_test`。

设计依据：`docs/superpowers/specs/2026-10-25-distributed-graph-storage-design.md` 第 26.4 节 M3，以及第 7.2、7.3、7.6 节。不改已经确认的设计决定。整区搬迁和 ABR 留在 M14，映射守卫的集群广播留在 M13。不改已记录的 8 条 SQL 失败。

## Global Constraints

- Segment Kind 使用第 7.2 节的编号：1 顶点、2 边、3 邻接目录、4 邻接数据。
- 逻辑 Extent 默认 128 页，必须是 2 的幂。Edge Segment 的逻辑页号不得大于 `0xFFFFFF`。
- Extent Map 扇出 256。Level 0 覆盖 256 个逻辑 Extent，Level L 覆盖 `256^(L+1)`。覆盖范围和基址对齐用 64 位，Level 3 的覆盖是 `4294967296`，不能先收成 32 位。
- V1 的映射引用 `flags` 和 Extent Map Header `flags` 必须是 0。Entry 的 `PRESENT` 是 `flags` bit 0，`RETIRED` 是 bit 1。有效项必须 `PRESENT=1` 且 `RETIRED=0`。设计只给了这两个名字，没有给位号；位号是这次落地时定的，不改其它设计决定。
- 引用上的 `ref_epoch`、`page_generation` 必须和子页一致。不一致返回 `OG_EAGAIN`，调用方丢掉这次解析再读。
- 物理 Extent 的 `first.page + page_count` 不得越过该数据文件的页数，也不得让 `uint32` 回绕。
- 发布顺序是：先写齐新路径上每一页的格式化记录，再写一条根引用发布，最后提交。提交点之前的恢复只能看到旧根。新根的每个子引用都必须指向已经格式化的页。
- `MAPPING_BUSY` 只存在于单节点守卫，不写进 Entry。

## File map

- `pkg/src/kernel/graph/knl_graph_extent.h`、`knl_graph_extent.c`：覆盖计算、Entry 检查、COW 路径、恢复。
- `pkg/src/kernel/graph/knl_graph_redo.h`、`knl_graph_redo.c`：两条 redo 的记录和页重放。
- `pkg/src/kernel/persist/knl_log_type.h`：`LOG_TYPE_GRAPH = 200`，`RD_GRAPH_FORMAT_PAGE`、`RD_GRAPH_EXTENT_PUBLISH`。
- `pkg/src/kernel/persist/knl_log_mgr.h`：登记两条重放。
- `pkg/src/kernel/tablespace/knl_space_log.c`、`pkg/src/kernel/persist/knl_abr.c`：格式化页必须重放。
- `pkg/src/cluster/dtc_recovery.c`：从格式化记录取出页号。
- `pkg/test/unit_test/ut/kernel/graph_extent_test.c` 和对应的 CMake 目标。
- `pkg/src/kernel/BUILD.bazel`：把新的 `.c` 加进 `ogkernel`。

### Task 1: 覆盖范围和 Entry 检查

**Files:**
- Create: `pkg/src/kernel/graph/knl_graph_extent.h`
- Create: `pkg/src/kernel/graph/knl_graph_extent.c`
- Test: `pkg/test/unit_test/ut/kernel/graph_extent_test.c`

- [x] **Step 1: 写失败测试。** 逻辑页 `0`、`0xFFFFFF`、`0xFFFFFFFF` 在 Extent 大小 128 下的 Extent 号分别是 `0`、`131071`、`33554431`。对应根层级的 64 位覆盖必须严格大于 Extent 号，其中 `0xFFFFFFFF` 的覆盖是 `4294967296`。Level 7 拒绝。缺 `PRESENT`、带 `RETIRED`、页偏移越界、Extent 越过数据文件或 `uint32` 回绕都拒绝。
- [ ] **Step 2: 跑测试，确认断言失败。** 实现和测试是一起编译的，没有单独留下一次失败运行。通过结果是 `knl_graph_extent_test` 打印 `graph extent ok`。
- [x] **Step 3: 实现 `graph_extent_level_coverage`、`graph_logical_page_split`、`graph_extent_root_level`、`graph_extent_entry_accept`。**
- [x] **Step 4: 测试通过。**

### Task 2: 复制路径、发布和恢复

**Files:**
- Modify: `pkg/src/kernel/graph/knl_graph_extent.c`
- Test: `pkg/test/unit_test/ut/kernel/graph_extent_test.c`

- [x] **Step 1: 写失败测试。** 已提交 Extent 0 之后，再写 Extent 256。只写到格式化记录就恢复，页 0 仍在，Extent 256 不在。写到根发布但不提交，结果相同。提交之后根层级至少是 1，两个 Extent 里的每一页都能解析，代次不一致返回 `OG_EAGAIN`。
- [ ] **Step 2: 跑测试，确认还看不到新映射。** 同上，没有单独的失败运行。提交前的恢复只保留旧根，这一点由通过的测试覆盖。
- [x] **Step 3: 实现 COW。** 新页全部进入格式化记录，然后一条发布记录替换 Segment Head 的根引用。`graph_extent_recover` 只应用最后一个提交之前的记录，并拒绝子页缺失的根。
- [x] **Step 4: 提交 `0xFFFFFFFF` 所在 Extent，恢复后仍能解析。** 这一步强制升到 Level 3，覆盖计算不能用 32 位。

### Task 3: Segment 登记和单节点守卫

**Files:**
- Modify: `pkg/src/kernel/graph/knl_graph_extent.c`
- Test: `pkg/test/unit_test/ut/kernel/graph_extent_test.c`

- [x] **Step 1: 写失败测试。** 第一次 `graph_segment_open` 写入 `SYS_GRAPH_SEGMENT` 的列：`graph_id`、`virtual_partition_id`、`segment_kind`、`segment_id`、`tablespace_id`、`entry_file`、`entry_page`。第二次调用不改入口页。Segment Head 的 `flags` 为 0，`logical_extent_pages` 为 128。页身份的 `logical_page_no` 为 `UINT32_MAX`。Edge Segment 可以分到 `0xFFFFFF`，下一页失败。守卫被占用时第二次进入失败，离开后可以换所有者。
- [x] **Step 2: 实现并让测试通过。** 表空间分配仍由调用方传入入口页，函数只登记。

### Task 4: 落地两条 redo

**Files:**
- Modify: `pkg/src/kernel/persist/knl_log_type.h`
- Create: `pkg/src/kernel/graph/knl_graph_redo.h`
- Create: `pkg/src/kernel/graph/knl_graph_redo.c`
- Modify: `pkg/src/kernel/persist/knl_log_mgr.h`
- Modify: `pkg/src/kernel/tablespace/knl_space_log.c`
- Modify: `pkg/src/kernel/persist/knl_abr.c`
- Modify: `pkg/src/cluster/dtc_recovery.c`

- [x] **Step 1: 增加 `RD_GRAPH_FORMAT_PAGE = 200` 和 `RD_GRAPH_EXTENT_PUBLISH = 201`。** 不改 `RD_TYPE_END`，也不挪动已有编号。
- [x] **Step 2: 重放函数把记录拷到当前页页头之后。** 格式化页加入必须重放的名单。DTC 分析能从格式化记录读出页号。
- [x] **Step 3: 编译 `knl_graph_redo.c` 和 `knl_graph_extent_test`。** 测试通过后再提交。

### Task 5: 在本分支 ogracd 上登记 Segment 并做崩溃恢复

**Files:**
- Create: `pkg/src/kernel/graph/knl_graph_segment.c`
- Modify: `pkg/src/kernel/graph/knl_graph_redo.h`、`knl_graph_redo.c`
- Modify: 手写解析器、执行器和权限表，增加 `GRAPH WRITE` / `GRAPH READ`

内存里的 `graph_extent_recover` 和 redo 编号 200、201 不重做。格式化记录改为携带页类型和页体，重放时 `page_init` 后写到页头之后。发布记录只改 Segment Head 的根引用和两个计数。`page_id` 仍是记录的第一个字段。

- [x] **Step 1: 第一次 `GRAPH WRITE 0` 提交后，`SYS_GRAPH_SEGMENT` 有对应行，入口页是表空间分配出来的。** `g_m3` 的顶点段行是 graph 2、partition 0、kind 1、segment 1、tablespace 0、file 0、page 29930。Extent 0 的 8 页解析到 file 0 page 30074 起。
- [x] **Step 2: 在“新页 redo 已刷盘、根引用还没发布”时 `_exit`。重启后旧映射仍能逐页解析，新 Extent 不在。** `GRAPH_CRASH_POINT=format` 写 Extent 256 后进程退出。重启后逻辑页 0 和 7 仍是 30074、30081，逻辑页 32768 不在。
- [x] **Step 3: 在“根引用已发布、事务还没提交”时 `_exit`。重启后只能看到完整的旧映射或完整的新映射。** `GRAPH_CRASH_POINT=publish` 之后重启看到完整的新映射：根层级 1，Extent 0 的 8 页和 Extent 256 的 8 页都能解析，下一页 32776 不在。
- [x] **Step 4: 需要第二层基数时提交并重启，两个 Extent 的每一页都能解析。** 再正常重启一次，16 页仍解析到同一组物理页，层级仍是 1。

整区搬迁、ABR 身份和集群守卫广播不在本计划里。
