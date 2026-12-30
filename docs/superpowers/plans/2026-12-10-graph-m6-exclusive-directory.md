# M6 独占目录与邻接数据页 Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** 某一类边超过 32 条、或共页对象将超过 2048B 时，由触发它的事务在同一事务内把该方向升到 `EXTERNAL_DIRECTORY`，之后的边写进独占目录和邻接数据页，并能完整扫出。

**Architecture:** 独占目录页、`DIR_ENTRY`、`TYPE_LIST`、邻接数据页的追加和拆页是纯函数，放在 `knl_graph_excl.c`，单元测试不链接内核。内核只在 `graph_packed_put` 之前判断是否晋升；仍放得下的边继续走 M5 共页路径。独占页和数据页用高水位推进分配，不进共享空闲桶。顶点槽的 Mode 和 Locator 在晋升时改写，并让该槽的 ITL 指向这次描述符 Undo，使晋升前提交的查询和未提交晋升期间的其他会话仍读到旧的共页对象。

**Tech Stack:** C99，`/workspace/build` 的 CMake，单元测试 `knl_graph_excl_test`，验收用本分支编出的 `ogracd`。

设计依据：`docs/superpowers/specs/2026-10-25-distributed-graph-storage-design.md` 第 26.4 节 M6，以及第 10.3 的独占部分、10.4、11.3、16.2 节。不改已经确认的设计决定。不改已记录的 8 条 SQL 失败。不进入 M7、M8、M9 或 M10。

## Global Constraints

- 共页上仍放得下的边保持 M5 路径。`graph_packed_put` 在 33 条或超过 2048B 时仍返回 `OG_ERROR`，空闲区间不够时仍返回 `OG_EAGAIN`。晋升判断在 `put` 之前：这一类已经有 32 条，或对象长度加上 16B（新类型再加 16B 列表头）将超过 2048B。损坏的共页仍报 `packed adjacency`，不把每一次 `put` 失败都当成晋升。
- `PACKED` 升到 `EXTERNAL` 由触发它的事务在一个事务内完成。旧共页对象不改。顶点 Mode 改为 `EXTERNAL`，根指向目录对象槽 0，generation 为 1。`edge_count_hint` 不改。OUT 和 IN 各自晋升。
- 独占目录页类型仍是 `PAGE_TYPE_GRAPH_ADJ_DIR`，只置 `EXTERNAL`，`owner_vid` 是该顶点，方向是 OUT 或 IN，`directory_version` 从 1 起，ITL 容量 4。`PACKED` 与 `EXTERNAL` 不同时置位。`SHARDED` 和 `MIGRATING` 位保持 0。
- 邻接数据页类型是 `PAGE_TYPE_GRAPH_ADJ_DATA`，ITL 容量 16，`shard_id` 为 0，`shard_count` 为 1，`entry_size` 为 16，`flags` 为 0，`ordered_count` 为 0。
- 对象种类：0 非法，`DIR_ENTRY` 为 1（32B），`OWNER_LISTS` 为 2（只在共页），`TYPE_LIST` 为 3，`SHARD_ARRAY` 为 4，`MIGRATION` 为 5，6–15 非法。共页只接受 `OWNER_LISTS`。独占页接受 `DIR_ENTRY` 和 `TYPE_LIST`。本里程碑不写 `SHARD_ARRAY` 和 `MIGRATION`；读到时返回 `ERR_CAPABILITY_NOT_SUPPORT`（`adjacency mode`）。种类 0 或 6–15，或目录项的 `shard_count` 与对象种类不符，视为损坏，返回 `ERR_INVALID_PARAMETER`（`adjacency kind`）。
- Locator：`object_slot` 为 `UINT16_MAX` 表示邻接数据页链，此时 `shard_count` 必须为 1。`TYPE_LIST` 要求 `shard_count` 为 1。`SHARD_ARRAY` 要求 `shard_count` 大于 1。
- `directory_version` 是 32 位，标识一条链。第一条独占链用 1。后续页复制根页的版本。原地修改不递增。读者从顶点槽所读版本的根页取版本。0 留给共页和 `DIRECT`。扫描校验 `owner_vid`、方向、页类型，并拒绝环。链长上限 64 页。`next_page` 逻辑页号 `0xFFFFFFFF` 表示链尾。没有 `prev_page`。
- 数据页追加需要 16+8 字节，不够返回 `OG_EAGAIN`。`live_count` 是未删除项，`slot_count` 是高水位。无序拆页把存活槽的后一半移到新页，旧槽标 `DELETED`，旧页 `live_count` 减少。新页的 `next_page` 复制旧页原来的 `next_page`。纯函数不改旧页的 `next_page`，由调用方写入。两页都保留 owner、方向、`edge_type`、`shard_id`、`directory_version`。扫描跳过 `DELETED`。
- 晋升时，超过阈值的那一类连同新边写到一张或多张数据页。对应 `DIR_ENTRY` 的 `root_locator.object_slot` 为 `UINT16_MAX`，`logical_page_no` 是第一张数据页，`shard_count` 为 1。其余仍不超过 32 条的类型写成 `TYPE_LIST`。已经是 `EXTERNAL` 之后，某一 `TYPE_LIST` 的第 33 条把该目录项改挂数据页链，Mode 保持 `EXTERNAL`。同一方向的第二种边类型增加一条 `DIR_ENTRY` 和一条 `TYPE_LIST`。目录页放不下时链一张新目录页，`directory_version` 与根页相同。
- `DIRECT` 不由自动切换产生，读到时仍按 M5 的只读路径解析。`SUPERNODE_SHARDED` 和 `MIGRATING` 的读写返回不支持。度数达到 100000 返回不支持，不写分片。
- 邻接项仍用 `ENTRY_16`。`ordered_count` 保持 0；读到 `ordered_count` 大于 0 返回不支持。有排序键的插入留在 M7。内联属性留在 M7。
- 不新增 redo 编号。新页用 `RD_GRAPH_FORMAT_PAGE`（200），只格式化 identity 和页头。页字节和顶点描述符用 `RD_GRAPH_UPDATE_BYTES` 加 `UNDO_GRAPH_UPDATE_BYTES`。不改 200–206 的语义。
- 顶点描述符的 Undo 记录之间没有前向链。晋升发布描述符之后，把该槽 ITL 的 Undo 指针写成这次描述符 Undo，而不是 ITL 自身那条 Undo。读者复制顶点页；若该槽 ITL 对查询 SCN 不可见，只在这份副本上覆盖 `UNDO_GRAPH_UPDATE_BYTES` 的前像。Undo 已经不在就失败。本事务未提交的修改对本会话可见。`graph_undo_update_bytes` 会写活页，读者不得调用它。
- 一跳扫描：共页仍以 32 为上限。`EXTERNAL` 的一跳不得停在 32。
- 独占页和数据页用 `edge_bump_logical` 分配，不从共享空闲桶弹出，也不归还到共享桶。物理区仍是 8 页，逻辑区仍是 128 页。
- Cypher 只在边的一跳 `MATCH` 上增加 `AS OF SCN`，放在 `RETURN` 之前。顶点 `CREATE` / `MATCH` 的解析结果不变。语句仍是 `OGSQL_TYPE_GRAPH_VERTEX`。
- 不做删边、删点、内联属性、排序键插入、超级节点分片和多跳。

## File map

- Create: `pkg/src/kernel/graph/knl_graph_excl.h`、`knl_graph_excl.c`：种类和 Locator 校验、晋升判断、独占目录页和数据页格式化、写入目录项和小列表、数据页追加、拆页、扫描。
- Create: `pkg/test/unit_test/ut/kernel/graph_excl_test.c`。
- Modify: `pkg/src/kernel/graph/knl_graph_edge.c`：晋升、独占目录写入、数据页链、顶点描述符 CR、`EXTERNAL` 扫描。
- Modify: `pkg/src/ogsql/parser_ddl/ddl_graph_parser.c`：边 `MATCH` 的 `AS OF SCN`。
- Modify: `pkg/src/kernel/BUILD.bazel`、`pkg/test/unit_test/ut/kernel/CMakeLists.txt`。

### Task 1: 独占页纯函数

**Files:**
- Create: `pkg/src/kernel/graph/knl_graph_excl.h`
- Create: `pkg/src/kernel/graph/knl_graph_excl.c`
- Test: `pkg/test/unit_test/ut/kernel/graph_excl_test.c`

**Interfaces:**
- Produces: `graph_excl_kind_ok`、`graph_excl_locator_ok`、`graph_excl_should_promote`、`graph_excl_format`、`graph_data_format`、`graph_excl_put_dir`、`graph_excl_put_list`、`graph_data_append`、`graph_data_split`、`graph_data_scan`、`graph_excl_read_dir`、`graph_promote_image`。

- [x] **Step 1: 写失败的单元测试。** 种类 0 和 6–15 拒绝；共页种类检查拒绝非 `OWNER_LISTS`；`shard_count` 与种类不符判损坏；32 条共页对象在第 33 条之前判定晋升；晋升后目录槽 0 是 `DIR_ENTRY`，数据页扫出 33 条；拆页后两边的 EID 合起来与拆页前一致，且纯函数不改旧页 `next_page`。
- [x] **Step 2: 实现纯函数。** 目录 ITL 容量 4，数据页 ITL 容量 16。`graph_promote_image` 把根逻辑页填成目录页，对象槽 0，generation 1，Mode 为 `EXTERNAL`。
- [x] **Step 3: 编译并运行。** 测试打印 `graph excl ok`。

### Task 2: 内核晋升和独占写入

**Files:**
- Modify: `pkg/src/kernel/graph/knl_graph_edge.c`
- Modify: `pkg/src/kernel/BUILD.bazel`
- Modify: `pkg/test/unit_test/ut/kernel/CMakeLists.txt`

- [x] **Step 1: 共页路径先调用 `graph_excl_should_promote`。** 不晋升时仍走原来的 `edge_mutate_shared`，包括 `OG_EAGAIN` 换共页。
- [x] **Step 2: 晋升在同一事务内分配目录页，必要时分配数据页，格式化后发布，再改顶点描述符。** 描述符发布后，槽 ITL 指向这次描述符 Undo。日志写 `GRAPH_EDGE_PROMOTE`。
- [x] **Step 3: `EXTERNAL` 顶点沿目录链追加。** 命中 `TYPE_LIST` 时原地换成新列表并删除旧槽；满 32 条改挂数据页。没有该类型时增加 `DIR_ENTRY` 和 `TYPE_LIST`。目录页满则链下一页。数据页满则拆页并写 `GRAPH_EDGE_SPLIT`。度数到 100000 返回不支持。
- [x] **Step 4: 建边的身份校验在晋升后用更大的命中缓冲，仍要求找到新 EID。** `DIRECT`、`SHARDED`、`MIGRATING` 的写入仍返回不支持。

### Task 3: 可见性和一跳

**Files:**
- Modify: `pkg/src/kernel/graph/knl_graph_edge.c`
- Modify: `pkg/src/ogsql/parser_ddl/ddl_graph_parser.c`

- [x] **Step 1: 边扫描读取顶点槽时按查询 SCN 做描述符 CR。** 其他会话在未提交晋升期间读到旧的共页对象。`AS OF SCN` 早于晋升提交时也读到旧对象。
- [x] **Step 2: `EXTERNAL` 扫描目录链和数据页链，跳过 `DELETED`，不在 32 条处停止。** 共页扫描上限不变。
- [x] **Step 3: 边 `MATCH` 在 `RETURN` 前接受 `AS OF SCN`。** 顶点语句的解析不变。

### Task 4: 本分支 ogracd 验收

- [x] **Step 1: 新建图 `g_m6`。** 一个顶点先写入 32 条同类边并提交，一跳仍是 32。第 33 条触发晋升。
- [x] **Step 2: 第 33 条未提交时，另一会话仍读到 32。** 回滚后仍是 32，顶点槽回到 `PACKED`。
- [x] **Step 3: 记录晋升前的 SCN，提交第 33 条。** 当前查询读到 33。`AS OF` 该 SCN 仍读到 32。
- [x] **Step 4: 同一方向再写第二种边类型。** 原来的类型仍是 33，新类型是 1。
- [x] **Step 5: 同一顶点写到 5000 条边并提交。** 不同 EID 的数量是 5000，日志里至少两张数据逻辑页。
- [x] **Step 6: `GRAPH_CRASH_POINT=edge` 覆盖晋升或拆页。** 重启后这条未提交边不在，已提交的边还在。5000 条提交后 `kill -9` 本分支 `ogracd`，重启后仍是 5000。cms 不动。

验收通过后停住，不开始 M7。

## 本分支验收记录

2026-12-28，Asia/Shanghai。`knl_graph_excl_test` 打印 `graph excl ok`。本分支 `ogracd` 使用 `CMS_HOME=/home/ogracdba/data`。

图 `g_m6` 的顶点页在多次提交后 ITL 已满，无法再分配 5000 个邻居。5000 条边和随后的崩溃恢复改在 `g_m6c` 上做。晋升可见性在 `g_m6c` 的 `promo` 上重做了一遍。

- 15:15，`promo` 先提交 32 条 `Knows`，一跳 32，没有 `GRAPH_EDGE_PROMOTE`。第 33 条未提交时日志为 `GRAPH_EDGE_PROMOTE owner=82051073 dir=261 data=512`，另一会话仍读到 32。`ROLLBACK` 后仍是 32。
- 记录 SCN `31568536096468993` 后提交第 33 条。当前查询 33 条。`AS OF SCN 31568536096468993` 仍是 32 条。再写一条 `Likes` 后，`Knows` 仍是 33，`Likes` 是 1。
- 15:14，`hub` 提交 5000 条 `Knows`。不同 EID 5000，邻居 5000。扫描日志覆盖 31 张数据逻辑页，此前有 30 次 `GRAPH_EDGE_SPLIT`。15:16 重启后仍是 5000。
- 15:16，`GRAPH_CRASH_POINT=edge` 下 `crashp` 的第 33 条触发晋升后进程退出。15:17 去掉该环境变量重启，`crashp` 仍是 32，`hub` 仍是 5000。
- 15:18，5000 条已提交后 `kill -9` 本分支 `ogracd`。cms 进程 1786 仍在。重启后 `hub` 仍是 5000 个不同 EID。
- 为覆盖拆页，`hub` 继续写入已提交边。数据页 515 的 `live_count` 到 320 后，15:19 在 `GRAPH_CRASH_POINT=edge` 下插入 `f280`，日志 `GRAPH_EDGE_SPLIT logical=515 next=516`，进程退出。重启后 `f280` 不在，`hub` 仍是 5280 个不同 EID，页 515 的 `live_count` 仍是 320。

M7 未开始。
