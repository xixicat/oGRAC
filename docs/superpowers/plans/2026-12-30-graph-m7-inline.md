# M7 Inline 属性与邻接过滤 Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [x]`) syntax for tracking.

**Goal:** 让顶点、规范边和 OUT/IN 邻接项保存 Inline 投影，查询用邻接项上的值过滤，未命中的边不读规范边槽。

**Architecture:** 编解码、两位状态、溢出和 `HASH32_VERIFY` 放在不启动实例的 `knl_graph_inline.c`。DDL 把 `INLINE PROPERTIES` 和 `SORT BY` 写入 `SYS_GRAPH_SCHEMA_LAYOUT` 与 `SYS_GRAPH_INLINE_PROJ`。建边按布局写 48/56/64B 规范槽和 `ENTRY_24`/`ENTRY_32`。有排序键的数据页维护 `ordered_slot`。执行器把直接属性谓词下推到邻接扫描；状态 `10` 的项按 EID 批量回读。表达式匹配只接受直接属性，以及与投影文本完全相同的表达式。

**Tech Stack:** C99，`/workspace/build` 的 CMake，单元测试 `knl_graph_inline_test`，验收用本分支编出的 `ogracd`。

设计依据：`docs/superpowers/specs/2026-10-25-distributed-graph-storage-design.md` 第 26.4 节 M7，以及第 8.1、11.2–11.8、17.2、17.4、16.2 节和第 23 节 Inline、时间和 Hash 测试项。第 26.4 节为准。不改已经确认的设计决定。不改已记录的 8 条 SQL 失败。不进入 M8、M9 或 M13。

## Global Constraints

- 持久化结构沿用 M1 的 `#pragma pack(4)` 定义。两位状态：`00` NULL，`01` 有效 Inline，`10` 失效并回读规范值，`11` 保留。
- 顶点 Inline 预算仍是图级 0/8/16B，槽宽 48/56/64B，公共前缀偏移不变。边槽 `align8(40 + edge_inline_value_size)`，只能是 40/48/56/64B。
- OUT/IN 负载含 2B 状态位图。0B 为 `ENTRY_16`，8B 为 `ENTRY_24`，16B 为 `ENTRY_32`。每个方向最多 8 个投影。编码值紧凑小端，不按 2/4/8 对齐，末尾未用字节写 0。
- `INLINE_TIME32`/`INLINE_TIME64` 的 `BASE` 和 `UNIT` 必填。`BASE` 必须是带时区的时间字面量。禁止 `GRAPH_EPOCH`、`now()`、`current_time`。
- `OVERFLOW` 默认 `REJECT`。`WARNING` 把对应投影状态写成 `10`，规范原值写入属性行，语句成功并给出警告。`WARNING`、`HASH32_VERIFY`、非直接属性表达式、或只出现在 OUT/IN 的属性，规范原值必须留在属性行。
- 只有可逆、无损且 `OVERFLOW=REJECT` 的直接属性，才允许由规范边槽单独承担规范值。
- 表达式匹配先只接受直接属性，以及与投影完全相同的表达式。其余回读规范值。
- `HASH32_VERIFY` 的 `hash_algo_version=1` 对规范字节串调用 `cm_hash_raw`。Hash 命中后必须回读原属性并执行原谓词。Hash 不能单独用于排序或范围过滤。
- `SORT BY` 的属性必须属于该方向 Inline 投影，每边一个键。省略时 `sort_ordinal=0x00` 且 `sort_desc=0`。`CLICKED` 两边 timestamp 降序都是 `0x80`。
- 有排序键时按 `ordered_slot[0 .. ordered_count)` 扫描。降序链上某一页第一条已经小于下界，这一页其余项和后面的页都不再打开。状态 `10` 的项比较前先取规范原值。
- 更新排序键不改变 EID。新位置仍在同一页只改顺序数组；落到另一页则在目标页插入并把原槽标删除。
- 更新属性时，同一事务修改规范值和已经配置的 EDGE/OUT/IN 副本。
- 过滤未命中的边不读取规范边槽。用边槽读取计数验证。
- 已有无 Inline 的图保持 M5/M6 的 40B 槽和 `ENTRY_16`。M12 读查询结果不能被改坏。
- 不实现删除、回收、多 Label 写入、超级节点分片。`SUPER NODE POLICY` 仍返回不支持。
- 验收通过前不提交。提交只包含 M7 源码、测试和本计划。已有图不要 `DROP`。验收用新图名。

## File map

- Create: `pkg/src/kernel/graph/knl_graph_inline.h`、`knl_graph_inline.c`
- Create: `pkg/test/unit_test/ut/kernel/graph_inline_test.c`
- Modify: `pkg/src/kernel/graph/knl_graph_ddl.h`、`knl_graph_ddl.c`、`knl_graph_catalog.c`、`knl_graph_dc.c`、`knl_graph_dc.h`
- Modify: `pkg/src/ogsql/parser_ddl/ddl_graph_parser.c`
- Modify: `pkg/src/kernel/graph/knl_graph_edgeimg.c`、`knl_graph_edgeimg.h`：边页接受 40/48/56/64B
- Modify: `pkg/src/kernel/graph/knl_graph_packed.c`、`knl_graph_excl.c`：按 `entry_size` 读写，排序数组
- Modify: `pkg/src/kernel/graph/knl_graph_edge.c`、`knl_graph_vertex.c`、`knl_graph_expand.c`、`knl_graph_adj.h`
- Modify: `pkg/src/ogsql/cypher/cypher_exec.c`
- Modify: `pkg/src/kernel/BUILD.bazel`、`pkg/test/unit_test/ut/kernel/CMakeLists.txt`、`graph_catalog_ddl_test.c`、`graph_edge_test.c`

### Task 1: Inline 编解码纯函数

**Files:**
- Create: `pkg/src/kernel/graph/knl_graph_inline.h`
- Create: `pkg/src/kernel/graph/knl_graph_inline.c`
- Test: `pkg/test/unit_test/ut/kernel/graph_inline_test.c`

**Interfaces:**
- Produces: `graph_inline_width`、`graph_inline_encode`、`graph_inline_decode`、`graph_inline_state_get`/`set`、`graph_inline_time_encode`、`graph_hash32_verify`、`graph_inline_payload_bytes`、`graph_inline_entry_format`、`graph_inline_edge_slot_size`、`graph_inline_expr_match`。

- [x] **Step 1: 写失败的单元测试。** 覆盖全部 `INLINE_INT*`/`UINT*`/`FP*` 往返；`INLINE_TIME32`/`TIME64` 的 Base、时区、秒/毫秒/微秒；越界 `REJECT` 失败、`WARNING` 得到状态 `10`；`00`/`01`/`10`；`HASH32_VERIFY` 参数顺序、NULL、类型标签改变哈希，碰撞后仍要原值；直接属性匹配成功，不同表达式不匹配；`CLICKED` 宽度得到边槽 56、OUT 负载 16、IN 负载 8。
- [x] **Step 2: 运行测试，确认因函数缺失而失败。**
- [x] **Step 3: 实现纯函数。** 小端紧凑编码。时间公式 `CAST(time - base AS int32/int64)`。Hash 版本 1 调用与 `cm_hash_raw` 相同的规范字节串。
- [x] **Step 4: 编译并运行。** 测试打印 `graph inline ok`。

### Task 2: DDL、Catalog 与布局落表

**Files:**
- Modify: `pkg/src/ogsql/parser_ddl/ddl_graph_parser.c`
- Modify: `pkg/src/kernel/graph/knl_graph_ddl.h`、`knl_graph_ddl.c`、`knl_graph_catalog.c`、`knl_graph_dc.c`
- Modify: `pkg/test/unit_test/ut/kernel/graph_catalog_ddl_test.c`

- [x] **Step 1: 解析 `STORAGE` 里的 `INLINE PROPERTIES`、`EDGE`/`OUT`/`IN INLINE PROPERTIES`、`EDGE_SLOT_PROFILE`、`OUT`/`IN ADJACENCY (SORT BY ...)`。** 把投影写入 `graph_ddl_def_t`。
- [x] **Step 2: `INLINE PROPERTIES` 和 `SORT BY` 不再一律拒绝。** `SUPER NODE POLICY` 仍拒绝。动态 Base、非确定函数、超过预算、第 9 个投影、排序键不在该方向投影里，DDL 失败且不留行。
- [x] **Step 3: 写入布局行。** 边布局记录 `edge_inline_bytes`、`out_inline_bytes`、`in_inline_bytes`、槽宽、排序字节。每个投影写 `SYS_GRAPH_INLINE_PROJ`。`CLICKED` 的 OUT/IN timestamp 都是投影 0，排序字节 `0x80`，`sort_desc=1`。
- [x] **Step 4: 顶点类型按图级 `VERTEX_INLINE_SIZE` 校验编码宽度。** 预算为 0 时声明 Vertex Inline 失败。

### Task 3: 写入规范槽和邻接副本

**Files:**
- Modify: `pkg/src/kernel/graph/knl_graph_edgeimg.c`、`knl_graph_edge.c`、`knl_graph_vertex.c`、`knl_graph_packed.c`、`knl_graph_excl.c`

- [x] **Step 1: 边页格式化和槽定位接受 40/48/56/64B。** 空闲目录按布局槽宽分桶。无 Inline 的边仍用 40B。
- [x] **Step 2: 建顶点把顶点 Inline 写入 offset 48，状态写入 Meta。**
- [x] **Step 3: 建边编码 EDGE/OUT/IN。** `REJECT` 溢出则整句失败。`WARNING` 溢出则状态 `10` 并保留属性行。OUT/IN 项按方向负载写成 24B 或 32B。
- [x] **Step 4: 共页、`TYPE_LIST` 和数据页按页面或列表头的 `entry_size` 读写。** 无 Inline 仍是 16。

### Task 4: 排序数组与按键停止

**Files:**
- Modify: `pkg/src/kernel/graph/knl_graph_excl.c`、`knl_graph_edge.c`

- [x] **Step 1: 有排序键的数据页在 Side Slot 低地址一侧维护 `ordered_slot`。** 插入二分后只挪数组。无排序键时 `ordered_count` 仍为 0。
- [x] **Step 2: 扫描按顺序数组。** 降序链从链头读，整页越界后停止。
- [x] **Step 3: 更新排序键不改 EID。** 同页只调数组；跨页则目标页插入、原槽标删除。
- [x] **Step 4: 拆页后两页各自按键有序。** 降序时较新的一半留在链头。

### Task 5: 过滤下推与回读

**Files:**
- Modify: `pkg/src/kernel/graph/knl_graph_adj.h`、`knl_graph_edge.c`、`knl_graph_expand.c`
- Modify: `pkg/src/ogsql/cypher/cypher_exec.c`

- [x] **Step 1: 邻接命中带上方向 Inline 字节和状态。**
- [x] **Step 2: 执行器把 `r.prop` 与常量或参数的比较下推到邻接扫描。** 状态 `01` 直接比较；`00` 按 NULL；`10` 把 EID 放入回读队列，按分区和逻辑页排序后批量读规范值。
- [x] **Step 3: 过滤未命中不读规范边槽。** 增加边槽读取计数，验收时清零后跑过滤查询。
- [x] **Step 4: 更新边属性时同一事务改规范槽、属性行和已配置副本。** Cypher `SET r.prop` 走这条路径。`SET n.prop` 留到 M8，但内核提供边属性更新。

### Task 6: 本分支 ogracd 验收

- [x] **Step 1: 新建图，原样执行第 17.4 节 `CLICKED` DDL。** 查布局：规范槽 56，OUT `ENTRY_32`，IN `ENTRY_24`。
- [x] **Step 2: 写入带时间的边，按 timestamp 过滤。** 未命中边的规范槽读取计数为 0。降序扫描在整页越界后停止。
- [x] **Step 3: 更新排序键后 EID 不变，顺序变化。**
- [x] **Step 4: `OVERFLOW=REJECT` 越界整句失败；`WARNING` 写入成功且查询回读后结果正确。**
- [x] **Step 5: 在 `g_m12g` 上重跑一条已通过的读查询，结果仍可用。** 不 `DROP` 已有图。不开始 M8。

## 验收口径

第 23 节 Inline、时间和 Hash 测试项通过。`CLICKED` 例子原样建成，三档宽度符合第 17.4 节。降序链从链头读到整页越界后停止。更新排序键不改变 EID。过滤未命中的边不读取规范边槽。M12 的一条已通过读查询仍可用。
