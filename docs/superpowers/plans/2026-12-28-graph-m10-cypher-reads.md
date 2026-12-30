# M10 基本读查询 Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [x]`) syntax for tracking.

**Goal:** 在已有的顶点、边和邻接存储上实现第 17.6 节基本层的 Cypher 读取，使小图上的每种子句、同一查询 SCN 下的多跳、固定的 `EXPLAIN`，以及 IS1、IS3、IS4、IS5、IC2、IC8 都能在本分支 `ogracd` 上得到可核对的结果。

**Architecture:** 现有手写解析器只认识单点 `MATCH` 和一跳。M10 把基本层查询解析成独立的查询树，绑定到当前图的类型、Label 和属性，再生成 `PLAN_NODE_GRAPH_SCAN`、`PLAN_NODE_GRAPH_EXPAND`、`PLAN_NODE_GRAPH_PATH`。执行时整条语句使用同一个查询 SCN。Frontier 先按 VID 去重，再按 Virtual Partition 分桶。属性和边属性从规范属性表读取；邻接 Inline 过滤留在 M7。结果按列返回给客户端，不再只写运行日志。

**Tech Stack:** C99，`/workspace/build` 的 CMake，验收用本分支编出的 `ogracd` 和 `ogsql`。

设计依据：`docs/superpowers/specs/2026-10-25-distributed-graph-storage-design.md` 第 26.4 节 M10，以及第 16.2–16.4、17.6 基本层、第 21 节的 `graph_expand`。不改已经确认的设计决定。不改已记录的 8 条 SQL 失败。不做 M7 内联属性、M8 删除回收、M9 超点。不进入 M11。

## Global Constraints

- 语法继续走现有手写解析器。不重新生成 bison。已有的顶点 `CREATE`、一跳 `MATCH`、建边和 `AS OF SCN` 的解析结果保持可用。
- 未执行 `USE GRAPH` 就提交 Cypher 时返回明确错误。
- 基本层包括：定点 `MATCH`；指定边类型的一跳和 `*1..6`；Label、顶点属性和边属性过滤；`WHERE`、`RETURN`、聚合、`DISTINCT`、`ORDER BY`、`SKIP`、`LIMIT`；参数；`id(vertex)` 返回 VID，`id(edge)` 返回 EID；`coalesce`、`toInteger`；`EXPLAIN`。
- `WITH`、`OPTIONAL MATCH`、`UNWIND`、`collect`、`head`、`size`、`CASE`、列表、`shortestPath`、无上界变长路径、并列边类型留在 M11。读到这些语法时返回明确的不支持，不生成计划。
- 一条语句里的全部顶点、边和邻接读取使用同一个查询 SCN。多跳不得在跳与跳之间改用更新后的 SCN。
- 属性过滤读规范属性行。不写 Inline 投影，不启用 `ENTRY_24` 或 `ENTRY_32`。状态 `10` 的回读和谓词下推留在 M7。
- `DIRECT` 仍只读。`SUPERNODE_SHARDED` 和 `MIGRATING` 的读取返回不支持。共页、独占目录和邻接数据页沿用 M5、M6 的扫描。
- Frontier 在本节点内去重并按 Virtual Partition 分桶。远程拉页和把桶送到其他节点留在 M13。`EXPLAIN` 仍打印分区交换和预取节点，单节点上它们的文字固定为本地执行。
- 按 Label 扫描全图走已有的 `G_LABEL` 倒排。已知 VID 的 Label 判断读槽内 `label_set_id`。
- Cypher 的 NULL、比较和排序不默认等于现有 SQL 表达式。差异逐项记入验收记录。
- 不改 8 条既有 SQL 失败，不改 redo 200–206，不改顶点槽和邻接页布局。
- 验收通过后停住，不开始 M11。

## 当前实现

- `sql_parse_match_vertex` 只接受一个顶点模式，或一跳之后直接 `RETURN` 一个属性。
- `graph_scan_pattern` 只取一个 Label，属性值最长 `GRAPH_NAME_LEN`。
- `knl_graph_vertex_exec` 把点查和一跳结果写入运行日志。`ogsql -q` 对这类语句只打印 `Succeed`。
- 顶点创建只把类型名对应的那一个常用 Label 写入 `label_set_id` 和 `G_LABEL`。用户已选范围 B：M10 增加创建时附加 `COMMON` Label 的最小写入。`SET n:Label`、`REMOVE n:Label`、删除和回收仍属于 M8。一条 `CREATE` 同时建顶点和边仍属于 M11。
- `pkg/src/ogsql/cypher/` 尚不存在。第 21 节把独立 Parser、Binder、Lowering 放在该目录。

## 已选定的范围 B

用户选定 B。M10 在读查询之外只增加下面这些，用来让第 26.4 节的验收查询能跑：

- 创建顶点时可以附加已经注册、且带 `COMMON` 的 Label。写法是 `CREATE (n:Type:Label {...})`。恰好一个名字是顶点类型，其余必须是该类型上的 `COMMON` Label。类型 Label 必须在集合里。全部是常用 Label 时，`label_set_id` 写成位图，并为每个 Label 写一条 `G_LABEL` 倒排。不实现 `SET n:Label`、`REMOVE n:Label`、删除、回收，也不实现一条语句同时建顶点和边。
- `relationships(path)`、`length(path)` 和 `ALL(e IN relationships(path) WHERE ...)` 只做到第 2.3 节第二条查询需要的程度。`nodes()`、`startNode()`、`endNode()`、列表值、列表下标和其它列表函数仍留在 M11。
- 不改其他设计决定。不做 M7 内联、M8、M9，不进入 M11。

## File map

- Create: `pkg/src/ogsql/cypher/cypher_parse.c`、`cypher_parse.h`：基本层语法树。
- Create: `pkg/src/ogsql/cypher/cypher_bind.c`、`cypher_bind.h`：名称绑定到当前图。
- Create: `pkg/src/ogsql/cypher/cypher_exec.c`、`cypher_exec.h`：扫描、扩展、路径、过滤和投影。
- Create: `pkg/src/kernel/graph/knl_graph_expand.c`、`knl_graph_expand.h`：`graph_expand`，Frontier 去重和分桶。
- Modify: `pkg/src/ogsql/parser_ddl/ddl_graph_parser.c`：`MATCH`、`EXPLAIN` 转入新解析器。旧的单属性 `RETURN` 仍走原路径，避免改掉 M4、M5 已验收的语句。`CREATE (n:Type:Label {...})` 收下附加 Label。
- Modify: `pkg/src/kernel/graph/knl_graph_ddl.h`：创建语句保存附加 Label 名。
- Modify: `pkg/src/kernel/graph/knl_graph_vertex.c`：创建时写入常用 Label 位图和每条 `G_LABEL`。整数和浮点属性按列类型写入和读出。
- Modify: `pkg/src/kernel/graph/knl_graph_edge.c`：向查询暴露邻接扫描和边属性读取。浮点边属性按列类型写入。
- Modify: `pkg/src/ogsql/executor/ddl_executor.c`：查询结果按列返回。
- Modify: `pkg/src/ogsql/ogsql_stmt.c`：有结果列的图查询按结果集回包，未取完时保留语句上下文。
- Modify: `pkg/src/ogsql/parser/dml_parser.c`：`EXPLAIN MATCH` 进入图查询解析。
- Modify: `pkg/src/kernel/graph/knl_graph_vertex.h`：查询语句的执行入口。
- Modify: `pkg/src/kernel/BUILD.bazel`、相关 CMake 清单。
- Test: 本分支 `ogracd` 上的小图脚本，以及 LDBC 参考答案对照。

### Task 1: 基本层语法树

**Files:**
- Create: `pkg/src/ogsql/cypher/cypher_parse.h`
- Create: `pkg/src/ogsql/cypher/cypher_parse.c`
- Test: 解析失败时返回语法错误，不执行

**Interfaces:**
- Produces: `cypher_parse_query(lex_t *lex, cypher_query_t *query)`。`cypher_query_t` 保存模式、`WHERE`、`RETURN` 项、`DISTINCT`、`ORDER BY`、`SKIP`、`LIMIT`，以及是否为 `EXPLAIN`。

- [x] **Step 1: 定义查询树。** 一个模式节点是顶点或边。顶点保存变量、Label 列表和属性等值条件。边保存变量、一个边类型、方向，以及 `*min..max`。`min` 和 `max` 都在 1 到 6 之间，且 `min <= max`。没有 `*` 时按一跳。
- [x] **Step 2: 解析 `WHERE`、`RETURN`、聚合、`DISTINCT`、`ORDER BY`、`SKIP`、`LIMIT`。** 表达式接受属性、字面量、参数、`id()`、`coalesce`、`toInteger`、比较、`AND`、`OR`、`NOT`、`IS NULL`、`IS NOT NULL`。聚合接受 `COUNT`、`SUM`、`MIN`、`MAX`、`AVG`。
- [x] **Step 3: 拒绝 M11 语法。** `WITH`、`OPTIONAL MATCH`、`UNWIND`、`shortestPath`、无上界 `*`、并列边类型、列表返回 `ERR_CAPABILITY_NOT_SUPPORT`。
- [x] **Step 4: 把 `MATCH` 和 `EXPLAIN MATCH` 接到新解析器。** 旧语句 `MATCH (n:Type {id:'...'}) RETURN n.name, id(n)` 和一跳 `RETURN r.since` 的结果不变。
- [x] **Step 5: 解析第二条代表性查询用到的 `relationships(path)`、`length(path)` 和 `ALL(e IN relationships(path) WHERE ...)`。** `nodes()`、`startNode()`、`endNode()`、列表值、列表下标和其它列表函数返回不支持。
- [x] **Step 6: `CREATE (n:Type:Label {...})` 收下多个 Label 名。** 恰好一个名字在执行时解析为顶点类型。`SET`、`REMOVE` 和一条语句同时建顶点和边仍拒绝。

### Task 2: 绑定

**Files:**
- Create: `pkg/src/ogsql/cypher/cypher_bind.h`
- Create: `pkg/src/ogsql/cypher/cypher_bind.c`

**Interfaces:**
- Consumes: `cypher_query_t`，当前会话的 `curr_graph`。
- Produces: `cypher_bind_query(knl_session_t *session, cypher_query_t *query)`。每个 Label 得到 `label_id` 和 `common_ordinal`。每个属性得到所属类型和列号。每个边类型得到 `edge_type_id`。

- [x] **Step 1: 未 `USE GRAPH` 时返回明确错误。**
- [x] **Step 2: 未知 Label、未知边类型、未知属性返回明确错误。** 变量先定义后使用。
- [x] **Step 3: 参数 `$name` 从会话已绑定的值读取。** 没有绑定值时返回明确错误。

### Task 3: 扫描、扩展和路径

**Files:**
- Create: `pkg/src/kernel/graph/knl_graph_expand.h`
- Create: `pkg/src/kernel/graph/knl_graph_expand.c`
- Create: `pkg/src/ogsql/cypher/cypher_exec.h`
- Create: `pkg/src/ogsql/cypher/cypher_exec.c`
- Modify: `pkg/src/kernel/BUILD.bazel`

**Interfaces:**
- Produces: `graph_expand(session, request, result)`。`request` 含查询 SCN、起点 VID、方向、边类型、最小跳数和最大跳数。`result` 含终点 VID、边 EID 和跳数。

- [x] **Step 1: 定点扫描。** 有 External ID 时走 ID Map。只有 Label 时走 `G_LABEL` 倒排。每个候选按查询 SCN 读顶点槽，校验 generation、删除状态和 Label。
- [x] **Step 2: 一跳扩展。** 复制邻接描述符后释放顶点页。按 Mode 扫描共页、独占目录或数据页。DIRECT 只读。分片和迁移返回不支持。
- [x] **Step 3: `*1..6`。** 每一层 Frontier 先按 VID 去重，再按 Virtual Partition 分桶。路径不重复经过同一条边。跳数超过 6 在解析阶段拒绝。
- [x] **Step 4: 属性和边属性按查询 SCN 读规范行。** 过滤在扩展之后、投影之前执行。
- [x] **Step 5: 同一语句只取一次查询 SCN。** 多跳过程中提交的新边，这条语句看不见。
- [x] **Step 6: 创建顶点时写入附加的 `COMMON` Label。** 类型 Label 必须在集合里。其余名字必须是该类型上已注册的 `COMMON` Label。`label_set_id` 写成这些常用序号的位图，每个 Label 写一条 `G_LABEL`。不实现 `SET`、`REMOVE`、删除和回收。
- [x] **Step 7: 路径值只保留边列表和跳数。** `relationships(path)` 得到该路径上的边，`length(path)` 得到跳数，`ALL` 对每条边求 `WHERE`。第二条代表性查询用这三项过滤 `SIMILAR` 边并计算 `MIN(length(path))`。

### Task 4: 投影、聚合和结果返回

**Files:**
- Modify: `pkg/src/ogsql/cypher/cypher_exec.c`
- Modify: `pkg/src/ogsql/executor/ddl_executor.c`
- Modify: `pkg/src/kernel/graph/knl_graph_vertex.c`

- [x] **Step 1: `RETURN` 按列输出。** `id(n)` 输出 VID，`id(r)` 输出 EID。客户端能看到表头和每一行，不只看到 `Succeed`。
- [x] **Step 2: `WHERE`、`DISTINCT`、`ORDER BY`、`SKIP`、`LIMIT` 在投影结果上执行。** 聚合按 `RETURN` 里的非聚合项分组。
- [x] **Step 3: `coalesce` 返回第一个非 NULL 参数。`toInteger` 把整数或整数字符串转成整数，其他输入返回明确错误。**
- [x] **Step 4: NULL 比较。** `NULL = NULL` 不为真。`IS NULL` 和 `IS NOT NULL` 按 Cypher 判断。把每一项与同一数据上的 SQL 比较结果并列写入验收记录。

### Task 5: EXPLAIN

**Files:**
- Modify: `pkg/src/ogsql/cypher/cypher_exec.c`

- [x] **Step 1: `EXPLAIN` 不执行查询。** 输出固定包含 `GRAPH SCAN`、`GRAPH EXPAND` 或 `GRAPH PATH`、`GRAPH EXCHANGE local`、`GRAPH PREFETCH local`。同一语句连续执行两次，文字相同。

### Task 6: 本分支 ogracd 验收

- [x] **Step 1: 小图覆盖每种子句。** 定点、一跳正向、反向、无向、`*1..3`、Label 过滤、顶点属性过滤、边属性过滤、`WHERE`、`RETURN`、`COUNT`、`DISTINCT`、`ORDER BY`、`SKIP`、`LIMIT`、`id()`、`coalesce`、`toInteger`。
- [x] **Step 2: 同一查询 SCN。** 多跳查询开始后，另一会话提交一条会改变结果的边。这条查询仍读开始时的快照。下一条查询读到新边。
- [x] **Step 3: `EXPLAIN` 连续两次输出相同。**
- [x] **Step 4: NULL、比较和排序与 SQL 的差异逐项记录。**
- [x] **Step 5: 装入 LDBC 测试图的初始数据后，IS1、IS3、IS4、IS5、IC2、IC8 与 `pkg/test/ldbc_snb/golden/initial/` 一致。** 短查询按参考答案里的参数执行。IC2、IC8 用参考答案里的全部参数。IS4 和 IC2 的内容列按 `golden/rulings.txt`，与官方 SQL 的 `COALESCE(imageFile, content)` 一致。
- [x] **Step 6: 第 2.3 节两条不依赖向量的查询得到预期结果。** 第一条用创建时附加的 `Employee`、`Manager` Label。第二条用 `relationships`、`length` 和 `ALL`。向量候选过滤不在本步。属性过滤读规范属性，不依赖 M7 的 Inline。

验收通过后停住，不开始 M11。

## 本分支验收记录

验收在本分支 `ogracd` 上完成，时间 2026-12-29 11:20–11:23 Asia/Shanghai。进程是 `/home/regress/ogracKernel/output/bin/ogracd`。M7、M8、M9、M11 没有开始。8 条既有 SQL 失败没有改。

- 小图 `g_m10f`：定点返回 `ann` 和 VID `1`。正向一跳返回 `bob`。无向一跳返回 `ann`、`cara`。反向一跳返回 `ann`。`*1..2` 返回 `bob`、`cara`。`Employee` 返回 `bob`。`WHERE n.name = 'ann'` 返回 `x`。边属性 `r.since = 10` 返回 `bob` 和 `10`。`COUNT(*)` 为 3。`DISTINCT`、`ORDER BY`、`SKIP 1`、`LIMIT 1` 返回 `bob`。`coalesce` 返回 `ann`，`toInteger` 返回 `1`。旧语句 `MATCH (n:Person {id:'1'}) RETURN n.name` 仍返回 `ann`。
- `EXPLAIN MATCH` 连续两次都是 `GRAPH SCAN`、`GRAPH EXPAND`、`GRAPH EXCHANGE local`、`GRAPH PREFETCH local`。
- 同一查询 SCN：`g_snap15` 在 SCN `31879308570259457` 提交两条 `Knows` 之后，另一会话提交 `1 -> 3`。`AS OF` 该 SCN 的一跳只返回 `b`，两跳返回 `b`、`c`。当前一跳返回 `b`、`c`，当前两跳返回 `b`、`c`、`c`。
- NULL 与 SQL，数据是 `g_m10d`，`bob.note` 为空，`ann.note` 为 `x`，`cara.note` 为 `z`：
  - Cypher `n.note IS NULL` 返回 `bob`。`n.note IS NOT NULL` 返回 0 行。`n.note = n.note` 返回 0 行。
  - SQL 子查询 `WHERE note = note` 也返回 0 行。`SELECT CAST(NULL AS VARCHAR(8)) = CAST(NULL AS VARCHAR(8)) FROM SYS.DV_DATABASE` 在这个客户端上报 OG-00601，`FROM expected but = found`。
  - Cypher `ORDER BY note` 得到 `ann`、`cara`、`bob`，空 note 显示为空串。SQL `ORDER BY note` 同样把 NULL 放在最后。
  - Cypher `n.note IS NULL OR n.note = 'x'` 返回 `ann`、`bob`。
- 第 2.3 节两条查询在 `g_ad` 上：第一条返回 Campaign VID `1` 和 `281474976710657`。第二条去掉向量 `IN` 之后返回 candidate `562949953421313`，`click_score` `0.8`，`graph_distance` `1`；以及 candidate `281474976776193`，`click_score` `0.8`，`graph_distance` `2`。
- LDBC 初始图 `g_ldbc5`：222 人，8142 条消息。Paul 的入边 `KNOWS` 为 9，人员 143 的 `HAS_CREATOR` 为 138，入边 `KNOWS` 为 3，人员 153 的出边 `KNOWS` 为 30。IS1 222/222、IS3 222/222、IS4 8142/8142、IS5 8142/8142、IC2 2/2、IC8 2/2，与 `golden/initial` 一致。IS4 和 IC2 的内容列按 `COALESCE(imageFile, content)`。比较按 `ogsql` 的列宽读取，超过 64 字节的正文按完整字段核对。
- 变长扩展保留每一条不重复边的路径，不按终点 VID 丢掉较长路径，这样 `MIN(length(path))` 能得到 1 和 2。单节点上没有把 Frontier 再分到其他节点。
