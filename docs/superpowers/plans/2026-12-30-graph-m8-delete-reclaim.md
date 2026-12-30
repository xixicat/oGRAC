# M8 删除、回收与多 Label Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [x]`) syntax for tracking.

**Goal:** 删边、删顶点和安全回收按设计落地，并补上 `SET n:Label`、`REMOVE n:Label`、`SET n.prop`。

**Architecture:** 删除只写 MVCC 删除标记。规范边、OUT 项和 IN 项在同一事务里标记，并更新所在页或小列表的计数。共页方向删光后回到 `NO_ADJACENCY`。`RESTRICT` 和 `DETACH DELETE` 按第 16.6 节的顺序与并发建边配合。回收条件集中在 `graph_slot_reclaimable`，单独做单元测试。generation 递增，`UINT16_MAX` 的槽退休。顶点段高水位以下的空槽回收不做。

**Tech Stack:** C99，`/workspace/build` 的 CMake，验收用本分支编出的 `ogracd`。

设计依据：`docs/superpowers/specs/2026-10-25-distributed-graph-storage-design.md` 第 26.4 节 M8，以及第 8.2、9、15、16.6 节和第 23 节删除、回收、并发建边与删顶点、多 Label 测试项。第 26.4 节为准。不改已经确认的设计决定。不改已记录的 8 条 SQL 失败。不进入 M9 或 M13。

## Global Constraints

- 删边在同一事务里标记规范边和两条邻接项，并维护所在页或小列表的计数。
- 共页方向删光后回到 `NO_ADJACENCY`。`EXTERNAL` 删光后保持原来的 Mode 和目录。
- 普通 `DELETE` 顶点采用 `RESTRICT`。`DETACH DELETE` 先删当前版本里的边，再删顶点。
- 删除顶点先在顶点槽上写删除标记，再按当前版本检查两个方向。未结束的邻接插入或删除要等待后重查。
- 安全回收只在删除已提交、旧快照结束、Undo 不再需要该槽之后进行。回收条件放在一个函数里并单独测试。
- 回收时 generation 保留，下次分配再递增。已经是 `UINT16_MAX` 的槽退休，位图和 `used_slots` 保持不变。
- 有排序键的数据页删除只标 Side Slot，不动顺序数组。安全回收时才从数组拿掉。
- 实现 `SET n:Label`、`REMOVE n:Label`、`SET n.prop = ...`。外部 Label Set 按指纹找候选后再逐个成员比较。
- 顶点段高水位以下的空槽回收属于第二期，本里程碑不做。`free_layout_directory` 在顶点段保持 0。
- 反复建删同一批对象后，边段和邻接目录段不无限增长。
- 已有图不要 `DROP`。验收用新图名。验收通过前不提交。提交只包含 M8 源码、测试和本计划。

## File map

- Create: `pkg/src/kernel/graph/knl_graph_reclaim.h`、`knl_graph_reclaim.c`
- Create: `pkg/test/unit_test/ut/kernel/graph_reclaim_test.c`
- Modify: `pkg/src/kernel/graph/knl_graph_edge.c`、`knl_graph_edge.h`、`knl_graph_vertex.c`、`knl_graph_vertex.h`
- Modify: `pkg/src/kernel/graph/knl_graph_packed.c`、`knl_graph_excl.c`、`knl_graph_redo.c`、`knl_graph_redo.h`
- Modify: `pkg/src/ogsql/cypher/cypher_parse.c`、`cypher_parse.h`、`cypher_exec.c`
- Modify: `pkg/test/unit_test/ut/kernel/CMakeLists.txt`

### Task 1: 回收条件

**Files:**
- Create: `pkg/src/kernel/graph/knl_graph_reclaim.h`
- Create: `pkg/src/kernel/graph/knl_graph_reclaim.c`
- Test: `pkg/test/unit_test/ut/kernel/graph_reclaim_test.c`

- [x] **Step 1: 写失败的单元测试。** 未提交、旧快照仍可能读到、Undo 仍引用，三种情况都不可回收。三个条件都满足才可回收。generation 为 `UINT16_MAX` 时返回退休而不是复用。
- [x] **Step 2: 运行测试，确认因函数缺失而失败。**
- [x] **Step 3: 实现 `graph_slot_reclaimable`。** 调用方传入删除是否已提交、最小快照 SCN、删除 SCN、Undo 是否仍引用。
- [x] **Step 4: 编译并运行。** 测试打印 `graph reclaim ok`。

### Task 2: 删边

**Files:**
- Modify: `pkg/src/kernel/graph/knl_graph_edge.c`、`knl_graph_packed.c`、`knl_graph_excl.c`、`knl_graph_redo.c`

- [x] **Step 1: 按 EID 标记规范边槽删除，保留分配位和 generation。**
- [x] **Step 2: 同一事务标记 OUT 和 IN 邻接项。** 数据页 `live_count` 减 1，顺序数组先不动。共页或小列表 `entry_count` 减 1。
- [x] **Step 3: 共页方向删光后删除对象槽，并把该方向设为 `NO_ADJACENCY`。** 再查这个方向返回空。
- [x] **Step 4: 回滚后边和两个方向都恢复可见。**

### Task 3: 删顶点

**Files:**
- Modify: `pkg/src/kernel/graph/knl_graph_vertex.c`、`knl_graph_edge.c`
- Modify: `pkg/src/ogsql/cypher/cypher_parse.c`、`cypher_exec.c`

- [x] **Step 1: 解析 `DELETE` 和 `DETACH DELETE`。**
- [x] **Step 2: 先写顶点槽删除标记，再按当前版本检查 OUT 和 IN。**
- [x] **Step 3: `RESTRICT` 在仍有已提交边时失败并回滚删除标记。**
- [x] **Step 4: `DETACH DELETE` 先删当前版本的边，再删顶点。** 两个事务都提交后，不存在端点已删除的边。

### Task 4: 安全回收

**Files:**
- Modify: `pkg/src/kernel/graph/knl_graph_reclaim.c`、`knl_graph_edge.c`、`knl_graph_vertex.c`、`knl_graph_excl.c`

- [x] **Step 1: 回收前调用 `graph_slot_reclaimable`。** 条件不满足时槽保持删除标记。
- [x] **Step 2: 条件满足后清位图、递减计数、保留 generation。** 数据页同时从顺序数组拿掉该项。
- [x] **Step 3: 再次分配时 generation 加 1。** `UINT16_MAX` 的槽退休，不再分配。
- [x] **Step 4: 反复建删后，边页和邻接目录页可以复用已回收槽，段不无限增长。** 顶点段不回收高水位以下的空槽。

### Task 5: 多 Label 与顶点属性

**Files:**
- Modify: `pkg/src/kernel/graph/knl_graph_vertex.c`、`knl_graph_dc.c`
- Modify: `pkg/src/ogsql/cypher/cypher_parse.c`、`cypher_exec.c`

- [x] **Step 1: 解析 `SET n:Label`、`REMOVE n:Label`、`SET n.prop`。**
- [x] **Step 2: 常用 Label 改 32 bit 字。** 非常用集合按指纹找候选，再逐个成员比较。
- [x] **Step 3: `SET n.prop` 更新属性行，必要时同步顶点 Inline。**
- [x] **Step 4: `REMOVE` 类型名 Label 失败。** 可见顶点的 Label 字不能变成 0。

### Task 6: 本分支 ogracd 验收

- [x] **Step 1: 新建图，建边后删除，两个方向都查不到。** 共页删光后该方向为 `NO_ADJACENCY`。
- [x] **Step 2: 有边时 `DELETE` 顶点失败。** `DETACH DELETE` 后顶点和边都不可见。
- [x] **Step 3: 未提交删边回滚后，等待中的 `RESTRICT` 删除被拒绝。**
- [x] **Step 4: 反复建删后边段和邻接目录段页数不随次数线性增长。**
- [x] **Step 5: `SET n:Label`、`REMOVE n:Label`、`SET n.prop` 的查询结果正确。** 不 `DROP` 已有图。不开始 M9。

## 验收口径

第 23 节的删除、回收、并发建边与删顶点、多 Label 测试项通过。反复建删同一批对象后，边段和邻接目录段不无限增长。回收条件集中在一个函数里，并单独测试。
