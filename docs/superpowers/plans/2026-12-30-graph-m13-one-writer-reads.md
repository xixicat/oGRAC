# M13 一写多读 Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** 图页走现有页面传输和跨节点 CR，读节点按语句 SCN 读到写节点已提交的数据，非写节点上的图写入返回明确错误。

**Architecture:** 第一期所有 Placement 的 `preferred_instance` 仍是创建时写入的写节点。图数据页继续经 `buf_enter_page` 进入现有 DCS。快照落后于页上已提交版本时，读节点向页 Owner 发 `CR_TYPE_GRAPH` 的 PCR 请求，由 Owner 按查询 SCN 构造 CR 页。每个 Logical Extent 的 Mapping Guard 改为 DRC latch。Extent 翻译缓存按 `(graph_id, vpart, segment_kind, logical_extent_no)` 保存，并在映射发布后失效。读节点按 `SYS_GRAPH_PLACEMENT` 决定本节点执行还是把大 Frontier 送到 Preferred Instance。

**Tech Stack:** C99，`/workspace/build` 的 CMake，验收用本分支编出的 `ogracd` 和 `ogsql`。

设计依据：`docs/superpowers/specs/2026-10-25-distributed-graph-storage-design.md` 第 26.4 节 M13，以及第 4、5、7.2、16.3、19 节。第 26.4 节为准。不改已经确认的设计决定。不改已记录的 8 条 SQL 失败。不进入 M14。Placement 在线迁移、多写，以及 `TRANSACTION`、`EVENTUAL` 的完善属于第二期，本计划不做。

## Global Constraints

- 第一期一写多读。所有图分区的 `preferred_instance` 指向同一个写节点。写请求只在该节点执行。
- 默认一致性是 `STATEMENT`。一次图遍历的所有页面使用同一个查询 SCN。
- 解析顺序保持第 7.2 节七步。身份或 `mapping_version` 不符时丢弃翻译缓存，从步骤 1 重试。
- Mapping Guard：Reader 和 Writer 持有 S，Publisher 持有 X。X 阻止新的 S，并等待已有 S 退出。`MAPPING_BUSY` 不写盘。
- Extent Cache Key 是 `(graph_id, vpart, segment_kind, logical_extent_no)`，命中时必须同时匹配 `mapping_version` 和 `allocation_generation`。
- 远程页少时批量拉页。某一分区的 Frontier 大时，把该桶送到目标 Preferred Instance。本计划把「少」定为不超过 `BUF_MAX_PREFETCH_NUM`（128）张远程页，把「大」定为该分区 Frontier 顶点数大于 128。这两个数字是实施阈值，不改设计条文。
- 非写节点上的图写入和会改图 Catalog 的 DDL 返回 `ERR_OPERATIONS_NOT_SUPPORT`。`USE GRAPH` 和读查询不拒绝。
- 图 DDL 提交后，对 `SYS_GRAPH` 到 `SYS_GRAPH_INDEX` 这 14 张表做本地字典失效，并调用现有 `dtc_broadcast_invalidate_dc`。
- 已有图不要 `DROP`。验收用新图名。双节点验收通过前不提交。提交只包含 M13 源码、测试和本计划。
- 不开始 M14。
- 不改 `og_resource_manager`、`og_withas`、`bison_parser_1`、`bison_parser_2`、`bison_parser_dcl`、`bison_sys_param_all`、`bison_parser_ddl`、`og_nanvl_remainder_a` 的期望文件、测试脚本或 `cm_util.c`。

## File map

- Create: `pkg/src/kernel/graph/knl_graph_cluster.h`、`knl_graph_cluster.c`：路由、写节点检查、预取判定、Extent 缓存键、跨节点 CR 入口。
- Modify: `pkg/src/kernel/graph/knl_graph_extent.h`、`knl_graph_extent.c`：Mapping Guard 改为 S/X。
- Modify: `pkg/src/kernel/graph/knl_graph_segment.c`：解析走 DRC Guard 和翻译缓存；发布时 X Guard 并失效缓存。
- Modify: `pkg/src/kernel/graph/knl_graph_dc.h`、`knl_graph_dc.c`：按 Virtual Partition 读 `SYS_GRAPH_PLACEMENT`。
- Modify: `pkg/src/kernel/graph/knl_graph_ddl.c`、`knl_graph_vertex.c`、`knl_graph_edge.c`：写路径检查写节点；DDL 后广播字典失效；快照读走图 CR。
- Modify: `pkg/src/kernel/graph/knl_graph_expand.c`：Frontier 按 Virtual Partition 分桶，按第 16.3 节预取或送桶。
- Modify: `pkg/src/common/cm_spinlock.h`：`DR_TYPE_GRAPH_MAP`。
- Modify: `pkg/src/cluster/dtc_dcs.h`、`dtc_dcs.c`：`CR_TYPE_GRAPH`。
- Modify: `pkg/src/mec/mes_type.h`、`pkg/src/cluster/dtc_context.c`：`MES_CMD_GRAPH_FRONTIER`、`MES_CMD_GRAPH_EXTENT_INVAL`。
- Modify: `pkg/src/kernel/BUILD.bazel`、`pkg/test/unit_test/ut/kernel/CMakeLists.txt`。
- Create: `pkg/test/unit_test/ut/kernel/graph_cluster_test.c`。

### Task 1: 路由、预取判定和缓存键

**Files:**
- Create: `pkg/src/kernel/graph/knl_graph_cluster.h`
- Create: `pkg/src/kernel/graph/knl_graph_cluster.c`
- Test: `pkg/test/unit_test/ut/kernel/graph_cluster_test.c`

- [ ] **Step 1: 写失败的单元测试。** 同一 VID 的 Virtual Partition 稳定。`preferred_instance` 等于本节点时本地执行。远程页 1 到 128 且 Frontier 不超过 128 时拉页。某一分区 Frontier 为 129 时送桶。缓存键在 `mapping_version` 或 `allocation_generation` 变化后不命中。非写节点写入判定为拒绝。
- [ ] **Step 2: 运行测试，确认因函数缺失而失败。**
- [ ] **Step 3: 实现纯函数。** `graph_place_id`、`graph_route_local`、`graph_prefetch_choice`、`graph_extent_cache_hit`、`graph_write_allowed`。不链接内核。
- [ ] **Step 4: 编译并运行。** 测试打印 `graph cluster ok`。

### Task 2: Mapping Guard 改为 DRC 资源

**Files:**
- Modify: `pkg/src/common/cm_spinlock.h`
- Modify: `pkg/src/kernel/graph/knl_graph_extent.h`、`knl_graph_extent.c`
- Modify: `pkg/src/kernel/graph/knl_graph_segment.c`
- Test: `pkg/test/unit_test/ut/kernel/graph_cluster_test.c`

- [ ] **Step 1: 单元测试增加 S/X 互斥。** 两个 S 可以同时进入。X 在任一 S 未离开前失败。X 离开后 S 可以再进入。
- [ ] **Step 2: 纯函数 Guard 改为按 Extent 记录 S 计数和 X 标志。** 单节点单元测试不启动实例，继续用进程内表。
- [ ] **Step 3: 会话路径用 `DR_TYPE_GRAPH_MAP` 的 DLS latch。** 资源身份包含 `graph_id`、Virtual Partition、Segment Kind 和 Logical Extent 号。解析和写页持有 S。`graph_publish_root` 持有 X。
- [ ] **Step 4: 现有 `knl_graph_extent_test` 仍通过。**

### Task 3: Extent 翻译缓存和失效

**Files:**
- Modify: `pkg/src/kernel/graph/knl_graph_segment.c`
- Modify: `pkg/src/kernel/graph/knl_graph_cluster.c`

- [ ] **Step 1: 解析先查缓存。** 命中且 `mapping_version`、`allocation_generation` 一致时，只做页内偏移加法，再 Pin 物理页并复验 Page Identity。
- [ ] **Step 2: 步骤 5 或 6 失败时删除该键，释放 Guard，从步骤 1 重试。**
- [ ] **Step 3: 映射发布后删除该 Segment 的缓存项。** 集群上广播 `MES_CMD_GRAPH_EXTENT_INVAL`，收到后删除同一键。
- [ ] **Step 4: 单节点上连续解析同一逻辑页，第二次走缓存；发布新 Extent 后再解析得到新物理页。**

### Task 4: 图页接入页面传输和跨节点 CR

**Files:**
- Modify: `pkg/src/cluster/dtc_dcs.h`、`dtc_dcs.c`
- Modify: `pkg/src/kernel/graph/knl_graph_cluster.c`、`knl_graph_edge.c`、`knl_graph_vertex.c`

- [ ] **Step 1: 图数据页、Extent Map 和 Segment Head 继续用 `buf_enter_page`。** 集群就绪时这条路径已经走 `dtc_read_page`，不另写一套传页。
- [ ] **Step 2: 增加 `CR_TYPE_GRAPH`。** Owner 收到 PCR 请求后读图页，按查询 SCN 用现有图 Undo 构造 CR 页并回传。
- [ ] **Step 3: 读节点在页上已提交 SCN 新于查询 SCN，或本节点不是页 Owner 且需要快照时，走图 PCR。** 单节点仍用本地 Undo 覆盖。
- [ ] **Step 4: 单节点回归：提交后点查可见；旧快照在晋升后仍读到旧邻接。**

### Task 5: Placement 路由和非写节点拒绝写入

**Files:**
- Modify: `pkg/src/kernel/graph/knl_graph_dc.h`、`knl_graph_dc.c`
- Modify: `pkg/src/kernel/graph/knl_graph_ddl.c`、`knl_graph_vertex.c`、`knl_graph_edge.c`
- Modify: `pkg/src/ogsql/cypher/cypher_exec.c`

- [ ] **Step 1: `graph_dc_find_placement` 按 `graph_id` 和 Virtual Partition 找到覆盖该区间的 `SYS_GRAPH_PLACEMENT` 行，返回 `preferred_instance`、`route_epoch` 和 `ONLINE/MIGRATING`。**
- [ ] **Step 2: 读查询在读节点执行。** 本节点是 Preferred Instance 时本地读页；否则按第 16.3 节拉页或送桶。`MIGRATING` 第一期不产生；读到该状态时返回不支持。
- [ ] **Step 3: `graph_create_vertex`、建边、删边、删顶点和会改 Catalog 的图 DDL 在本节点不是写节点时返回 `ERR_OPERATIONS_NOT_SUPPORT`。** 写节点取该图 Placement 行上的 `preferred_instance`。第一期各行相同。
- [ ] **Step 4: 单节点上本节点就是写节点，现有建图、建点和建边保持成功。**

### Task 6: 图 DDL 字典缓存失效广播

**Files:**
- Modify: `pkg/src/kernel/graph/knl_graph_ddl.c`

- [ ] **Step 1: 抽出 `graph_dc_invalidate_catalog`。** 对 14 张 `SYS_GRAPH*` 表，若 DC entry 已就绪，则 `dc_invalidate`，集群上再 `dc_invalidate_remote`。
- [ ] **Step 2: 在 `CREATE/DROP GRAPH`、顶点类型、Label、边类型和 `ALTER EDGE TYPE` 成功返回前调用。**
- [ ] **Step 3: 单节点上建类型后立刻按名查找成功。**

### Task 7: 第 16.3 节批量预取

**Files:**
- Modify: `pkg/src/kernel/graph/knl_graph_expand.c`
- Modify: `pkg/src/kernel/graph/knl_graph_cluster.c`
- Modify: `pkg/src/mec/mes_type.h`、`pkg/src/cluster/dtc_context.c`

- [ ] **Step 1: 每一跳先对当前 Frontier 的 VID 去重，再按 Virtual Partition 分桶。**
- [ ] **Step 2: 桶的 Preferred Instance 是本节点时，本地扩展。**
- [ ] **Step 3: 远程页不超过 128 且该桶不超过 128 个顶点时，解析这些顶点页和邻接页并批量预取，然后本地扩展。**
- [ ] **Step 4: 该桶超过 128 个顶点时，向 Preferred Instance 发送 `MES_CMD_GRAPH_FRONTIER`，由目标节点按同一查询 SCN 扩展并返回命中。** 单节点不发送。
- [ ] **Step 5: 单元测试覆盖分桶后同一分区的 VID 落在同一桶，以及预取判定。**

### Task 8: 构建和单节点回归

- [ ] **Step 1: 在 `/workspace/build` 用本 worktree 同步后的源码编译，或在 worktree 单独配置与 `/workspace/build` 相同的编译选项。** 把本分支 `ogracd`、`ogsql` 和库装到 `/home/regress/ogracKernel/output`。
- [ ] **Step 2: 运行 `knl_graph_cluster_test` 和既有图单元测试。**
- [ ] **Step 3: 不杀 cms。用本分支 `ogsql` 执行 `SHUTDOWN IMMEDIATE`，再按指定命令启动，等到 OPEN 且 reform status 为 6。**
- [ ] **Step 4: 用新图名做单节点回归：建图、建点、建边、提交后读到、旧快照在晋升和拆页后保持一致。已有图不 DROP。**
- [ ] **Step 5: 单节点结果只记为单节点回归，不写成双节点验收通过。**

### Task 9: 双节点验收

- [ ] **Step 1: 确认这台机器能否在不破坏现有单节点库的前提下启动第二个数据库节点。** 当前安装的 `CLUSTER_SIZE` 是 1。
- [ ] **Step 2: 若能启动双节点：写节点提交后，读节点按语句 SCN 读到。读节点长查询期间，写节点做晋升和拆页，读结果保持快照一致。写节点故障切换后数据完整。M12 的读查询在读节点执行，与参考答案一致。**
- [ ] **Step 3: 若不能启动第二个节点：停下来写明缺什么。不提交，不声称 M13 已验收。**
- [ ] **Step 4: 双节点验收通过后才提交、推送 `cursor/graph-id-encoding-b39a`，并更新 PR #3 正文。停住，不开始 M14。**

## 验收记录

双节点验收已通过（2026-12-31）。在 `/home/pfa20rac/ograc_m13` 用独立目录起双节点集群（不动既有单节点库）：节点 0 监听 `127.0.0.1:1621`、互联端口 1701、CMS 14588；节点 1 监听 `127.0.0.2:1622`、互联端口 1702、CMS 14589，共享同一份数据文件路径。写节点为节点 0（`SYS_GRAPH_PLACEMENT` 的 `preferred_instance` 为 0）。

- 写节点提交后读节点按语句 SCN 读到：节点 0 创建 `g_m13a`、写入点边并提交，节点 1 读到相同结果；节点 1 上的写入和 DDL 返回 `OG-00130`（`ERR_OPERATIONS_NOT_SUPPORT`）。
- 长查询期间晋升和拆页快照一致：`g_m13s` 中 hub `1000` 初始 32 条 `KNOWS` 边、连接到 200 条 32 跳长链的起点 `5000`。读节点执行 `MATCH (a:Person {id: 5000})-[:KNOWS*1..32]->(x) RETURN count(*)`（约 4.2–6.7s）期间，写节点依次完成 33 条边晋升、再提交 300 条边并触发拆页；读节点返回旧快照 `6433`，写后新查询返回 `6734`。在最终二进制上用 `g_m13fix` 复验：节点 1 当前读到 hub 333 条邻接，`AS OF SCN` 旧快照读到 32 条；读节点单点 `AS OF SCN` 在旧快照下跨节点 PCR 返回旧邻接 `32`（当前 333）。
- 写节点故障切换后数据完整：`kill -9` 节点 0 后节点 1 仍能读到 hub 333 条边及既有图；重启节点 0 后 `g_m13s`、`g_m13a` 数据完整，节点 0 新写入的点在节点 1 可读到。
- M12 读查询在读节点执行与参考答案一致：`g_m12` 由节点 0 写入，节点 1 上 `snb_run --phase initial` 通过全部 33263 条 golden 检查。
- 13 个既有图单元测试全部通过（`knl_graph_cluster_test` 等）。

双节点验收中同时发现并修复了一处图 DDL 在线复制缺陷：`graph_create_property_table` 与 `graph_create_indexed_table` 直接调用 `db_create_table`，缺少普通建表路径的 `RD_CREATE_TABLE` 逻辑日志与 lrep DDL 边界；在另一节点在线时，写节点首次插入会因该节点未回放建表 DDL 而在 DC 回放中异常退出。已在上述两处补齐 `knl_create_table_log_put`（改为非静态并导出）及 `log_add_lrep_ddl_begin/end`。修复后两节点在线时新建 `g_m13fix`、建类型并首次插入，读节点日志出现 `start to replay create table GVT_5_1 / GET_5_1 / G_IDMAP_5 / G_LABEL_5`，节点保持运行并可读到写入数据。

本轮工作区中的修复与计划更新尚未提交、尚未推送，也未开始 M14。

按后续要求，M13 进行中的源码、计划和 `graph_cluster_test.c` 已提交为 `da64e8f780fba8e0291c3090ef9e03ee6b99efcc`。提交不表示双节点验收通过。

双节点验收仍未做。现库 `cluster.ini` 的 `CLUSTER_SIZE` 是 1，`DV_INSTANCE` 只有 instance 0 为 OPEN，redo 只有 instance 0 的 `redo01.dat`–`redo03.dat`。CMS `cms node -list` 只有 node0 `127.0.0.1:14587`。`CMS_PORT[1]` 与 node0 同为 14587，节点 0 只监听互联端口 1601。仓库里的双节点脚本 `CI/script/cluster_test.sh` 会 `cms gcc -reset` 并重建库，这会毁掉现有数据并需要停 CMS。在不改现网集群成员、不给现库增加第二实例 redo 的前提下，拉不起第二个数据库节点。这两步会改变现有单节点库的集群形态。按不毁掉现有数据、不杀 CMS 的限制，双节点验收停在这里。
