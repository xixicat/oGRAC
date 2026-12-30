# M9 超级节点 Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [x]`) syntax for tracking.

**Goal:** 一种边超过晋升阈值后，按 `HASH(neighbor_vid)` 分片，迁移期间读写不停，重启后结果仍等于已提交边集。

**Architecture:** `ALTER EDGE TYPE ... SET SUPER NODE POLICY` 只接受 `SHARD BY HASH(neighbor_vid)`，其余策略返回不支持。度数超过 `PROMOTE_AT_DEGREE` 时，目录项进入第 14 节的九步迁移。搬迁期间查询只读旧结构，写入方双写。切换后查询只打开本次读到的那一组分片。重启后第一个读到 `MIGRATING` 的语句重新登记后台任务。

**Tech Stack:** C99，`/workspace/build` 的 CMake，验收用本分支编出的 `ogracd`。

设计依据：`docs/superpowers/specs/2026-10-25-distributed-graph-storage-design.md` 第 26.4 节 M9，以及第 10.3 的分片数组和迁移对象、10.4、14、17.5 节和第 23 节「分片和重分片」。第 26.4 节为准。不改已经确认的设计决定。不改已记录的 8 条 SQL 失败。不进入 M13。

## Global Constraints

- 第一期只实现 `HASH(neighbor_vid)`。`RANGE`、subtype 和其他策略的 DDL 返回不支持，不写盘。
- 分片和重分片不换目录链，新分片页沿用原来的 `directory_version`。`route_epoch` 取旧值加 1。
- 搬迁期间带 `MIGRATING` 的查询只读旧结构。切换后的查询只读新结构。不把两组分片拼在一起。
- 双写的插入、删除和修改在新旧结构里一致。不知情的写入由后台补上。
- 复制事务回滚后，`COPIED` 和新结构里的项一起消失。
- 切换不阻塞写入。最小快照 SCN 超过切换提交 SCN 之前不回收旧结构。
- 重启后后台从头扫描，跳过已带 `COPIED` 的项。每个分片保留自己的 `next_page` 链。
- 已有图不要 `DROP`。验收用新图名。验收通过前不提交。提交只包含 M9 源码、测试和本计划。
- 不开始 M13。

## File map

- Modify: `pkg/src/ogsql/parser_ddl/ddl_graph_parser.c`、`pkg/src/kernel/graph/knl_graph_ddl.c`、`knl_graph_catalog.c`
- Modify: `pkg/src/kernel/graph/knl_graph_excl.c`、`knl_graph_excl.h`、`knl_graph_edge.c`、`knl_graph_edge.h`
- Create: `pkg/src/kernel/graph/knl_graph_shard.c`、`knl_graph_shard.h`
- Create: `pkg/test/unit_test/ut/kernel/graph_shard_test.c`
- Modify: `pkg/test/unit_test/ut/kernel/CMakeLists.txt`、`pkg/src/kernel/BUILD.bazel`

### Task 1: 分片路由

**Files:**
- Create: `pkg/src/kernel/graph/knl_graph_shard.h`
- Create: `pkg/src/kernel/graph/knl_graph_shard.c`
- Test: `pkg/test/unit_test/ut/kernel/graph_shard_test.c`

- [x] **Step 1: 写失败的单元测试。** 同一 `neighbor_vid` 和同一分片数总是落到同一片。分片数变化后边界覆盖全部哈希空间，没有空洞和重叠。
- [x] **Step 2: 运行测试，确认因函数缺失而失败。**
- [x] **Step 3: 实现 `graph_shard_hash` 和 `graph_shard_bounds`。** 哈希只依赖邻居 VID 的 8 字节，不依赖会话状态。
- [x] **Step 4: 编译并运行。** 测试打印 `graph shard ok`。

### Task 2: SUPER NODE POLICY DDL

**Files:**
- Modify: `pkg/src/ogsql/parser_ddl/ddl_graph_parser.c`
- Modify: `pkg/src/kernel/graph/knl_graph_ddl.c`、`knl_graph_catalog.c`

- [x] **Step 1: 解析第 17.5 节的 `ALTER EDGE TYPE ... SET SUPER NODE POLICY`。**
- [x] **Step 2: `HASH(neighbor_vid)` 更新 `SYS_GRAPH_EDGE_TYPE` 的晋升阈值、策略、最小分片、最大分片和每片目标边数。**
- [x] **Step 3: 其他 `SHARD BY` 返回不支持，目录行不变。**
- [x] **Step 4: `SHARDS = AUTO` 按度数和每片目标边数计算分片数，并夹在最小和最大之间。**

### Task 3: 开始迁移

**Files:**
- Modify: `pkg/src/kernel/graph/knl_graph_excl.c`、`knl_graph_edge.c`

- [x] **Step 1: 独占目录允许 `SHARD_ARRAY` 和 `MIGRATION` 对象。**
- [x] **Step 2: 度数超过阈值时，一个事务建好新分片数组、每片第一张数据页和迁移对象，再把目录项置 `MIGRATING`。**
- [x] **Step 3: 该事务回滚后，目录项仍指向旧结构，查询结果不变。**
- [x] **Step 4: 带 `MIGRATING` 的查询只读旧结构，结果完整。**

### Task 4: 双写和后台复制

**Files:**
- Modify: `pkg/src/kernel/graph/knl_graph_edge.c`、`knl_graph_excl.c`

- [x] **Step 1: 读到 `MIGRATING` 的插入同时写旧结构和新分片，旧项带 `COPIED`。**
- [x] **Step 2: 删除和修改先改旧项。旧项带 `COPIED` 时，新结构里的对应项做同样修改。**
- [x] **Step 3: 后台按旧页链扫描。没有 `COPIED` 且已提交的项，在一个事务里置 `COPIED` 并插入新结构。**
- [x] **Step 4: 复制事务回滚后，`COPIED` 和新项一起消失。拆页保留 `COPIED`。**

### Task 5: 切换、回收和重启

**Files:**
- Modify: `pkg/src/kernel/graph/knl_graph_edge.c`、`knl_graph_shard.c`

- [x] **Step 1: 一遍扫描里每条项都已 `COPIED` 或已提交删除后，切换目录项到新分片数组并清除 `MIGRATING`。**
- [x] **Step 2: 该方向只有这一种边时，顶点 Mode 写成 `SUPERNODE_SHARDED`。有其他边时保持 `EXTERNAL_DIRECTORY`。**
- [x] **Step 3: 切换后的查询只打开本次读到的分片组，结果不漏边、不重复。**
- [x] **Step 4: 最小快照 SCN 超过切换提交 SCN 之前不回收旧结构。**
- [x] **Step 5: 重启后第一个读到 `MIGRATING` 的读或写重新登记后台，扫描跳过已 `COPIED` 的项。**

### Task 6: 本分支 ogracd 验收

- [x] **Step 1: 新建图，写入合法的 `HASH(neighbor_vid)` 策略。** `RANGE` 策略返回不支持，目录不变。
- [x] **Step 2: 把 `PROMOTE_AT_DEGREE` 调小，写入超过阈值的边。** 迁移期间并发读写，结果等于已提交边集。
- [x] **Step 3: 在开始、复制和切换阶段杀进程。** 重启后邻居集合等于已提交边，不漏边、不重复。
- [x] **Step 4: 切换后每个分片有自己的页链。** 查询只打开本次读到的那一组。不 `DROP` 已有图。不开始 M13。

## 验收口径

第 23 节「分片和重分片」的断言全部通过。晋升阈值调小后，迁移各阶段并发读写并杀进程，重启后结果仍等于已提交边的集合。
