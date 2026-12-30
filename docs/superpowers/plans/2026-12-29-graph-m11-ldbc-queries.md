# M11 LDBC 查询子集 Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** 在 M10 基本读查询上实现第 17.6 节第二层，使每个特性有一组小图手算回归，并且官方 21 条读查询文本都能解析、绑定并生成计划。

**Architecture:** 继续走现有手写 Cypher 解析器。查询树从单段 `MATCH … RETURN` 扩成子句管道：`MATCH`、`OPTIONAL MATCH`、`WITH`、`UNWIND`、`CREATE`、`RETURN`。绑定把同名边类型解析成与两端顶点类型相容的全部 `edge_type_id`。执行器增加列表和路径两种值。变长路径按边去重、不进入环；`shortestPath` 和 `allShortestPaths` 用 BFS，不改写查询。一条 `CREATE` 可以同时建顶点和边，顶点可带多个 Label。多值属性按第 17.2 节在返回时拆成列表。

**Tech Stack:** C99，`/workspace/build` 的 CMake，验收用本分支编出的 `ogracd` 和 `ogsql`。

设计依据：`docs/superpowers/specs/2026-10-25-distributed-graph-storage-design.md` 第 17.2、17.6、26.4 节 M11。第 26.4 节为准。不改已经确认的设计决定。不改已记录的 8 条 SQL 失败。不做 M7 内联属性、M8 删除回收、M9 超点。不进入 M12。

## Global Constraints

- 语法继续走现有手写解析器。不重新生成 bison。M10 已验收的查询结果保持可用。旧语句 `MATCH (n:Type {id:'...'}) RETURN n.name` 和一跳 `RETURN r.since` 仍走原路径。
- 未执行 `USE GRAPH` 就提交 Cypher 时返回明确错误。
- 第 17.6 节第二层全部实现，不擅自收窄：`WITH`、`OPTIONAL MATCH`、`UNWIND`、`collect`、`head`、`size`、`CASE`、列表、列表下标、列表推导、模式推导、`reduce`、模式谓词、无上界变长路径 `*0..` 和 `*`、并列边类型、`shortestPath`、`allShortestPaths`、`nodes()`、`relationships()`、`length()`、`startNode()`、`endNode()`、`datetime({epochMillis: ...})` 的 `.month` 和 `.day`。
- 最短路径不能靠改写查询回避。其余特性如果要收窄，必须改第 17.6 节，并在实施记录里给出改写和等价理由。本计划不收窄。
- 官方 21 条读查询的文本都能解析、绑定并生成计划。文本里出现、且第 17.6 节未单列的运算符（`IN`、算术、`floor`、`toFloat`、映射、`not()`、节点相等、`WITH` 后的 `WHERE`、`collect(DISTINCT)`、`count(DISTINCT)`）一并实现，否则这些原文无法绑定。这不是收窄。
- 一条语句里的全部顶点、边和邻接读取使用同一个查询 SCN。
- 属性过滤读规范属性行。不写 Inline 投影。不做 M7、M8、M9、M12。
- 同名边类型按端点解析：`[:IS_LOCATED_IN]` 绑成与两端顶点类型相容的那些 `edge_type_id`。
- 多值属性存成一列分隔字符串或 JSON，返回时拆成列表。本实现按分号分隔；若值以 `[` 开头则按 JSON 数组拆。
- 无上界路径按边去重，不进入环。`*0..` 包含零跳，即起点自身。
- 列表和路径是执行器里的新值类型。
- 不改 8 条既有 SQL 失败，不改它们的期望文件、测试脚本或 `cm_util.c`。
- 已有图不要 `DROP`。验收用新图名。
- 验收通过前不提交。提交只包含 M11 源码和本计划。
- 验收通过后停住，不开始 M12。

## 当前实现

- `cypher_parse_query` 只接受 `MATCH … RETURN`。`WITH`、`OPTIONAL MATCH`、`UNWIND`、`shortestPath`、无上界 `*`、并列边类型返回 `ERR_CAPABILITY_NOT_SUPPORT`。
- `relationships`、`nodes`、`startNode`、`endNode` 返回不支持。`length` 和 `ALL(e IN relationships(path) WHERE …)` 只服务 M10 第二条代表性查询。路径槽只保存最多 6 条边。
- `graph_expand` 拒绝 `min_hops < 1` 或 `max_hops > 6`。
- 绑定要求边类型名恰好对应一个 `edge_type_id`。
- `cypher_is_legacy_match` 见到 `CREATE` 就走旧路径。旧路径只处理 `MATCH (a),(b) CREATE (a)-[:T]->(b)`。
- 执行器的值只有文本标量。`CYPHER_MAX_EXPR` 为 96，装不下 IC14。
- `WITH` 是 SQL 关键字。官方 21 条读查询都以 `MATCH` 开头，语句仍走图解析。`MATCH … CREATE … WITH … UNWIND` 必须改走新解析器。

## File map

- Modify: `pkg/src/ogsql/cypher/cypher_parse.h`：提高上限；子句、表达式、边类型列表、路径种类。
- Modify: `pkg/src/ogsql/cypher/cypher_parse.c`：第二层语法；官方查询里的注释；`MATCH … CREATE` 不再一律判为旧语句。
- Modify: `pkg/src/ogsql/cypher/cypher_bind.c`：按端点收集同名边类型；绑定每个子句里的模式。
- Modify: `pkg/src/ogsql/cypher/cypher_exec.c`：管道执行；列表和路径值；最短路径；多值拆分；`CREATE` 写入。
- Modify: `pkg/src/kernel/graph/knl_graph_expand.h`、`knl_graph_expand.c`：零跳、无上界、多边类型、最短路径。
- Modify: `pkg/src/ogsql/parser_ddl/ddl_graph_parser.c`：`MATCH` 后的 `CREATE`/`WITH`/`UNWIND` 进入新解析器。
- Modify: `pkg/src/ogsql/ogsql_stmt.c`：`EXPLAIN` 计划缓冲加大，能放下最短路径和管道算子。
- Test: 本分支 `ogracd` 上的小图脚本，以及 21 条官方读查询的 `EXPLAIN`。

### Task 1: 查询树和上限

**Files:**
- Modify: `pkg/src/ogsql/cypher/cypher_parse.h`

**Interfaces:**
- Produces: `cypher_query_t` 含 `clause_count` 和 `clauses[]`。子句种类为 `MATCH`、`OPTIONAL MATCH`、`WITH`、`UNWIND`、`CREATE`、`RETURN`。表达式种类覆盖第 17.6 节第二层和 21 条原文用到的运算符。边上保存最多 `GRAPH_EDGE_TYPE_CAP` 个 `edge_type_id`。路径最多 32 跳。

- [ ] **Step 1: 提高上限。** `CYPHER_MAX_EXPR` 512，`CYPHER_MAX_PAT` 16，`CYPHER_MAX_NODE` 12，`CYPHER_MAX_REL` 11，`CYPHER_MAX_CLAUSE` 32，`CYPHER_MAX_RET` 24，`CYPHER_TEXT` 1024，`CYPHER_MAX_HOPS` 32，`CYPHER_MAX_LIST` 64。
- [ ] **Step 2: 子句结构。** 每个子句保存种类、模式列表、`WHERE`、投影、`DISTINCT`、`ORDER BY`、`SKIP`、`LIMIT`、`UNWIND` 表达式和别名、`CREATE` 模式。
- [ ] **Step 3: 边保存并列类型名和绑定后的 `edge_type_id` 列表。** `min_hops` 允许 0。`max_hops` 为 0 表示无上界，执行时按 32 跳封顶，超过则该路径停止延伸。
- [ ] **Step 4: 模式保存 `shortest` 标记：0 普通，1 `shortestPath`，2 `allShortestPaths`。**

### Task 2: 解析第二层

**Files:**
- Modify: `pkg/src/ogsql/cypher/cypher_parse.c`
- Modify: `pkg/src/ogsql/parser_ddl/ddl_graph_parser.c`

**Interfaces:**
- Consumes: 语句全文。
- Produces: `cypher_parse_query` 接受以 `MATCH` 开头、中间可含 `WITH`/`OPTIONAL MATCH`/`UNWIND`/`CREATE`、以 `RETURN` 或写子句结束的语句。`EXPLAIN MATCH` 仍把 `explain` 置 1。

- [ ] **Step 1: 跳过 `//` 行注释和 `/* */` 块注释。** 官方查询文件带这些注释；`ogsql -f` 验收时会收成一行，解析器仍要能吃掉残留注释。
- [ ] **Step 2: 解析管道。** `MATCH` 后可以跟逗号分隔的多个模式。`OPTIONAL MATCH`、`WITH`、`UNWIND`、`CREATE` 按出现顺序进入子句列表。`WITH` 接受投影、`DISTINCT`、`ORDER BY`、`SKIP`、`LIMIT` 和随后的 `WHERE`。
- [ ] **Step 3: 解析表达式。** 列表 `[…]`、下标、列表推导、模式推导、`reduce`、`CASE` 两种写法、`collect`/`head`/`size`、路径函数、`datetime({epochMillis: …})`、`.month`/`.day`、映射 `{k: v}` 及字段访问、`IN`、算术、`floor`、`toFloat`、`not()`、模式谓词。
- [ ] **Step 4: 解析路径。** `*0..`、`*`、`*1..3`、`*2..2`。并列类型 `[:HAS_TYPE|IS_SUBCLASS_OF*0..]`。`shortestPath((a)-[:KNOWS*1..3]-(b))` 和 `allShortestPaths(...)`。
- [ ] **Step 5: `cypher_is_legacy_match`。** 含 `WITH`、`OPTIONAL`、`UNWIND`、`shortestPath`、`allShortestPaths`、列表、或 `MATCH` 之后新建顶点的 `CREATE` 时返回假。旧的两点一边 `CREATE` 仍返回真。
- [ ] **Step 6: 解析失败返回语法错误，不执行。** M10 已支持的语句解析结果不变。

### Task 3: 绑定

**Files:**
- Modify: `pkg/src/ogsql/cypher/cypher_bind.c`

**Interfaces:**
- Consumes: 解析后的 `cypher_query_t` 和当前图。
- Produces: 每个 Label、属性、边类型完成绑定。同名边类型写入全部相容的 `edge_type_id`。

- [ ] **Step 1: 未 `USE GRAPH` 时返回明确错误。**
- [ ] **Step 2: 对每个子句里的每个模式绑定 Label 和属性。** `WITH` 之后的变量沿用已绑定的名字。
- [ ] **Step 3: 边类型按名字取出全部 `(name, src, dst)`。** 若模式两端已有顶点类型，只保留端点相容的那些。一个都不剩则报未知边类型。无向模式同时接受正向和反向端点。
- [ ] **Step 4: 参数仍从 `GRAPH BIND` 读取。** 绑定阶段只检查参数存在。

### Task 4: 扩展、无上界路径和最短路径

**Files:**
- Modify: `pkg/src/kernel/graph/knl_graph_expand.h`
- Modify: `pkg/src/kernel/graph/knl_graph_expand.c`
- Modify: `pkg/src/ogsql/cypher/cypher_exec.c`

**Interfaces:**
- Produces: `graph_expand` 接受 `min_hops == 0`、无上界、以及多个 `edge_type_id`。`graph_shortest_path` 返回一条最短路径；`all` 为真时返回全部最短路径。

- [ ] **Step 1: `min_hops == 0` 时先交出起点，跳数为 0，边列表为空。**
- [ ] **Step 2: 每一跳对请求里的每个边类型取邻居。** 路径不重复同一条边，不进入已经过的顶点。
- [ ] **Step 3: 无上界时继续扩展，直到前沿为空或达到 32 跳。**
- [ ] **Step 4: `shortestPath` 用 BFS。** 第一次到达终点的路径就是最短路径。不可达时该模式不产出行；`OPTIONAL` 或 `CASE path IS NULL` 把缺失路径当成 NULL。
- [ ] **Step 5: `allShortestPaths` 收集同一最短长度的全部路径。**
- [ ] **Step 6: 同一语句只取一次查询 SCN。**

### Task 5: 列表、路径和管道执行

**Files:**
- Modify: `pkg/src/ogsql/cypher/cypher_exec.c`
- Modify: `pkg/src/ogsql/ogsql_stmt.c`

**Interfaces:**
- Produces: 执行器值种类为标量、列表、路径、节点、边、映射、时间。`RETURN` 把列表印成 `[a, b]`，把路径印成跳数。

- [ ] **Step 1: 按子句推进。** `MATCH` 扩展当前行。`OPTIONAL MATCH` 匹配失败时保留原行，新变量为 NULL。`WITH` 投影、过滤、聚合、排序、截断后进入下一子句。`UNWIND` 把列表拆成多行。`RETURN` 做最终投影。
- [ ] **Step 2: `collect` 聚合成列表。`head` 取第一个元素。`size` 返回列表长度。**
- [ ] **Step 3: `CASE` 两种写法。** `CASE x WHEN null` 在 `x` 为 NULL 时命中。
- [ ] **Step 4: 列表下标从 0 开始。列表推导和 `reduce` 在当前行上求值。**
- [ ] **Step 5: 模式谓词在当前行上试匹配，存在则为真。`NOT (a)-[:KNOWS]-(b)` 在不存在该边时为真。**
- [ ] **Step 6: 模式推导返回匹配结果列表。** IC14 用它对每条 `KNOWS` 边计回复权重。
- [ ] **Step 7: `nodes`、`relationships`、`startNode`、`endNode`、`length` 读路径值。**
- [ ] **Step 8: `datetime({epochMillis: n})` 按 UTC 拆出 `.month`（1–12）和 `.day`（1–31）。**
- [ ] **Step 9: 多值属性在读出后拆成列表。** 分号分隔；以 `[` 开头则按 JSON 数组。
- [ ] **Step 10: `EXPLAIN` 输出含 `GRAPH SCAN`，并按实际算子输出 `GRAPH EXPAND`、`GRAPH PATH`、`GRAPH SHORTEST`、`GRAPH OPTIONAL`、`GRAPH WITH`、`GRAPH UNWIND`，最后仍是 `GRAPH EXCHANGE local` 和 `GRAPH PREFETCH local`。** 同一语句连续两次文字相同。M10 的 `EXPLAIN MATCH` 四行输出保持不变。
- [ ] **Step 11: M10 查询的结果保持可用。**

### Task 6: 一条 CREATE 同时建顶点和边

**Files:**
- Modify: `pkg/src/ogsql/cypher/cypher_parse.c`
- Modify: `pkg/src/ogsql/cypher/cypher_exec.c`
- Modify: `pkg/src/ogsql/parser_ddl/ddl_graph_parser.c`

**Interfaces:**
- Consumes: 已有的 `graph_create_vertex` 和建边执行入口。
- Produces: `MATCH … CREATE` 在当前事务里创建缺失顶点及其边。顶点 Label 集合里恰好一个是顶点类型名，其余是该类型上的 Label。

- [ ] **Step 1: 解析 `CREATE` 模式。** 允许 `(p:Post:Message {…})`，允许在一条 `CREATE` 里写多个由逗号或连续边连接的模式。
- [ ] **Step 2: 已绑定变量只作为端点。** 未绑定且带 Label 的节点创建顶点，写入 `COMMON` Label 位图和 `G_LABEL`。
- [ ] **Step 3: 边按类型名和两端顶点类型选定唯一的 `edge_type_id`。** 找不到或找到多个则报错。
- [ ] **Step 4: `CREATE` 之后可以接 `WITH` 和 `UNWIND`，再 `MATCH` 和 `CREATE`。** 这是 INS1、INS4、INS6、INS7 的形状。小图回归覆盖这一形状。M12 才对照更新流。
- [ ] **Step 5: 不实现 `SET`、`REMOVE`、删除和回收。**

### Task 7: 本分支 ogracd 验收

- [ ] **Step 1: 用新图名建小图。** 覆盖：`WITH`、`OPTIONAL MATCH`、`UNWIND`、`collect`、`head`、`size`、`CASE`、列表和下标、列表推导、模式推导、`reduce`、模式谓词、`*0..`、并列边类型、`shortestPath`、`allShortestPaths`、路径函数、`datetime` 的 `.month`/`.day`、一条 `CREATE` 同时建顶点和边且顶点带多个 Label、同名边类型按端点解析、多值属性拆分。
- [ ] **Step 2: 每个特性的期望结果用手算写出，并与 `ogsql` 输出核对。**
- [ ] **Step 3: 在已有 LDBC 图或新建的同 schema 图上，对官方 21 条读查询文本做 `EXPLAIN`。** 每条都要解析、绑定并生成计划。不要求 M12 的全参数结果对照。
- [ ] **Step 4: 重跑 M10 小图上的基本读，确认结果仍可用。**
- [ ] **Step 5: 把验收记录补进本计划。** 通过后提交、推送、更新 PR #3 正文。停住，不开始 M12。

验收通过后停住，不开始 M12。
