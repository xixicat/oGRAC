# M12 LDBC SNB Interactive 端到端 Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** 在本分支 `ogracd` 上跑通 LDBC SNB Interactive v1 的 29 类操作：装载官方 vanilla 数据，两个时点对照 21 条读查询的全部参数，按更新流执行 INS1–INS8，重启后再跑一遍读查询。

**Architecture:** 装载器和运行器是独立的 C 程序，经 `ogconn` 以本地 sysdba 连到 `ogracd`。装载器用 `GRAPH BIND` 加参数化 `CREATE` 写入顶点和边。运行器对每条读查询绑定参数、取回结果，与 `pkg/test/ldbc_snb/golden/` 逐行逐列比较。更新按官方 Cypher 原文执行。比对失败时改对应里程碑的服务端代码，不在运行器里改写查询或放宽比较。

**Tech Stack:** C99，`ogconn`，`/workspace/build` 的 CMake，本分支编出的 `ogracd` 和 `ogsql`。

设计依据：`docs/superpowers/specs/2026-10-25-distributed-graph-storage-design.md` 第 26.4 节 M12，以及第 17.2、17.6、26.5 节。第 26.4 节为准。不改已经确认的设计决定。不改已记录的 8 条 SQL 失败。不做 M7 内联属性、M8 删除回收、M9 超点。不进入 M13。

## Global Constraints

- 顶点类型取 `Person`、`Forum`、`Message`、`Place`、`Organisation`、`Tag`、`TagClass`。`Post`、`Comment`、`City`、`Country`、`Continent`、`University`、`Company` 作为 `COMMON` Label。顶点类型名本身也占常用序号，合计 14 个。
- 每个顶点类型各用一个 ID Namespace。初始数据里 post 与 comment 的 id 不相交；Place 与 Organisation 的 id 相交。
- 官方更新写 `(p:Post:Message {...})` 时，`Message` 是顶点类型，`Post` 是 Label。
- 装载器读官方 `vanilla/static` 和 `vanilla/dynamic`，经 `ogconn` 批量执行参数化 `CREATE`。
- 运行器对每条查询的每组替换参数执行并与参考答案比对，再按更新流顺序执行 INS1–INS8，然后用第二个时点的参考答案再跑一遍读查询。装载和更新完成后重启，再跑一遍读查询。
- 29 类操作全部经 `ogracd` 执行。21 条读查询在两个时点、全部参数上与参考答案一致。重启后结果不变。装载后的顶点数和各类边数等于 CSV 行数。
- 输出三个数：执行数、可比数、一致数。不一致时给出第一条差异。
- 顺序敏感的查询比较顺序，其余先排序再比。时间列是纪元毫秒。日期列是 UTC 的 `YYYY-MM-DD`。IC14 权重是一位小数。
- 不改 8 条既有 SQL 失败，不改它们的期望文件、测试脚本或 `cm_util.c`。
- 已有图不要 `DROP`。验收用新图名 `g_m12`。
- 验收通过前不提交。提交只包含 M12 源码、装载/运行脚本和本计划。
- 验收通过后停住，不开始 M13。

## 开工前核对

对 `/tmp/ldbc-snb-interactive-v1/cypher/test-data` 已核对：

- 初始 post 5924、comment 2218，id 交集 0。
- 更新流新增 post 1271、comment 1296；与初始 post、初始 comment、以及彼此的 id 交集都是 0。
- Place 1460、Organisation 7955，id 交集 1460。每个顶点类型必须各用一个 ID Namespace。
- 建模仍然成立。

## 当前实现里会挡住端到端的缺口

这些是前面里程碑的组合缺陷，修在对应代码里，不在运行器里绕过：

- `GRAPH BIND` 的值上限是 `GRAPH_NAME_LEN`（129）。更新流的 tag id 列表最长 374，email 最长 146。INS1、INS4、INS6、INS7 绑不上。
- `CREATE` 边上的属性映射在解析时被丢掉。INS2、INS3、INS5、INS8 以及 INS1 的 `STUDY_AT`/`WORKS_AT` 写不进 `creationDate`、`joinDate`、`classYear`、`workFrom`。
- `MATCH (message:Message {id: $replyToPostId + $replyToCommentId + 1})` 的 id 是表达式。`cypher_seed_node` 只拿字面量或参数做 ID Map 查找，INS7 找不到父消息。
- 执行器中间结果上限 `CYPHER_WORK_CAP` 为 8000。IC 查询在好友消息展开后可能超过这个数。装载后的消息是 8142，更新后是 10709。
- `GRAPH BIND` 的双引号值走标识符词法，长度上限 64。装载值和更新参数里有超过 64 字节且含撇号的文本。绑定改用单引号，撇号写成 `''`，解析时还原。
- 绑定槽只有 32 个，会话结束时不释放。多次连接之后新的 `GRAPH BIND` 报绑定表满。会话释放时清掉该会话的绑定。
- 独占目录页上的类型列表每次追加都新写一份，旧份只标删除。目录页被删份占满后，未满 32 条的列表无法再追加，插入报 adjacency mode。放不下时改走已有的数据页链。
- 旧路径的 MATCH ... CREATE 边把端点标签原样当作顶点类型名。`:Post`、`:Comment` 是 Message 上的标签，建边时报 vertex type 不存在。建边和按边匹配时，标签名解析到所属顶点类型。
- 无标签端点做反向扩展时，邻居沿用了边定义的终点类型。`(:Person)<-[:HAS_CREATOR]-(message)` 的 message 被当成 Person，读属性时打开了错误的属性表。读属性时按顶点自己的标签集合确定顶点类型和属性表。
- WITH 子句解析了 ORDER BY、SKIP、LIMIT 和 DISTINCT，执行时只做了投影。interactive-short-2 的 LIMIT 10 没有生效。WITH 投影之后按子句做去重、排序、跳过和截断。
- RETURN 的 ORDER BY 只把裸别名对到结果列。`toInteger(personId)` 在匹配行上找不到别名，得到空值，同时间的好友没有按 id 排序。排序时把返回列别名补进用于求值的行。
- `NOT` 只作用在一个基本表达式上，比较运算在它外面。`WHERE NOT p=friend` 被解析成 `(NOT p)=friend`，三行全部被滤掉。`NOT` 的操作数改成比较表达式，优先级低于 `=`、`<>` 和 `IN`。
- 带分组键的聚合在输入为空时仍交出一行空值。IC1 在没有合格好友时，后面的 `MATCH (friend)-[:IS_LOCATED_IN]->` 拿空顶点去读，`graph_get_vertex` 失败且没有错误信息。有分组键时输入为空就交出零行。解不出的顶点标识按不可见处理。
- `WITH DISTINCT` 比较投影槽的文本。顶点槽的文本是空的，不同好友被收成一行。去重时顶点比 VID，边比 EID。
- `WITH` 聚合之后的 `WHERE` 没有执行。IC4 的 `postCount > 0` 没有滤掉计数为 0 的标签。聚合投影之后按该 `WHERE` 过滤。
- `WITH forum, collect(friend) AS friends` 之后，`friend` 离开作用域。IC5 的 `OPTIONAL MATCH (friend)<-[:HAS_CREATOR]-...` 从没有标签的未绑定变量开始，执行器报 unbound pattern start。没有标签也没有 id 的起点按全部顶点类型的标签扫描。
- `count(post)` 把空值也算进去。可选匹配失败时帖子为空，计数应忽略空值。`count(*)` 仍按行计数。一组里的值全是空时，`count(post)` 交出 0，不交出空值。
- 前一个 MATCH 或 WITH 交出零行时，后一个 MATCH 把空输入当成查询起点，重新扫描起点。interactive-short-2 里没有消息的人因此扫出全部消息，得到 8142 行。只有查询的第一个 MATCH 的第一个模式可以在空输入上播种。之后的空输入保持零行。
- 模式的第一个节点未绑定、后面的节点已经绑定时，执行器仍从第一个节点扫描。interactive-complex-5 的 `OPTIONAL MATCH (friend)<-[:HAS_CREATOR]-(post)<-[:CONTAINER_OF]-(forum)` 在 `forum` 已绑定后仍扫描全部顶点，一个论坛就要数秒。已有输入行时，从第一个已绑定节点沿反向边走回模式起点，再按原方向展开。
- 节点属性里的表达式在空行上求值。`WITH knownTag.id AS knownTagId` 之后，`(:Tag {id: knownTagId})` 看不到 `knownTagId`，interactive-complex-6 得到 0 行。属性表达式改在当前输入行上求值。
- `collect` 把列表写进 1024 字节的文本。interactive-complex-6 的 `collect(distinct friend)` 在大约 63 个好友处截断，后面的好友和标签丢失。超过 1024 字节的列表改放到语句结束时释放的堆缓冲。
- `head(collect(...))` 里再出现 `collect` 时，外层投影没有执行内层聚合。interactive-complex-7 因此得不到点赞人列表。投影时先求内层聚合，再求外层表达式。
- 专用会话线程的栈是 512KB。`cypher_row_t` 约 36KB，查询在栈上复制整行时 interactive-complex-10 把 `ogracd` 打崩。中间行改放到语句结束时释放的堆缓冲。
- 生日按 UTC 的 `YYYY-MM-DD` 存放。`datetime({epochMillis: friend.birthday})` 把这个日期当成纪元毫秒，得到 1980 年附近的月份和日期。日期字符串先换成 UTC 零点的纪元毫秒，再取 `.month` 和 `.day`。
- `graph_shortest_path` 调用 `graph_expand`，IC13 和 IC14 在好友展开后超过 frontier 容量，返回 OG-00202。最短路径改成按顶点做 BFS。无上界的 `*` 仍受 `GRAPH_EXPAND_MAX_HOPS` 限制。起点等于终点且允许 0 跳时交出零跳路径。走不到的目标交出零条路径。
- 最短路径的终点原先只从已绑定变量取。IC14 的 `person2` 在展开前没有绑定，查询仍走 `graph_expand`。终点未绑定但节点带 `{id: ...}` 时，先按该 id 查出 VID。命名端点不存在时最短路径为空，不再调用 `graph_expand`。
- `MATCH` 的最短路径找不到路时仍交出一行空路径。IC1 里走不到的好友因此多出一行。`MATCH` 找不到路就丢掉该行。`OPTIONAL MATCH` 找不到路时保留该行，路径为空。
- `collect` 和 `UNWIND` 只保留文本，列表按逗号切开。路径改写成 `P{hops}/{vid}/.../{eid}/...`，关系改写成 `R:{eid}`。`UNWIND`、列表推导和 `reduce` 再把这些项还原成路径、关系和顶点。
- `startNode` 和 `endNode` 作用在关系上时，按边标识读出两端顶点。
- 模式推导的匹配行上限是 256。IC14 的回复到帖子模式交出 1109 行，后面的路径被截断。上限提到 20000。
- 查询以 `OPTIONAL MATCH` 开头时，没有输入行可保留。失败的可选匹配也没有把新变量标成空。第一子句从一行空行开始。可选匹配失败时，新引入的变量标成空。读变量、读属性、匹配起点、反向锚点和最短路径终点都把这种空槽当成缺失。
- 前面的 `MATCH` 或 `UNWIND` 交出零行时，`CREATE` 仍虚构一行。INS6 的 `$tagIds` 为空时，`UNWIND` 得到零行，随后对没有标签、没有绑定的节点执行创建，报 OG-00601。零行输入上的 `CREATE` 保持零行。以 `CREATE` 开头的查询仍在子句循环前放入一行空行。
- `CREATE` 把求值为空的属性写成空字符串。更新后的帖子没有 `imageFile`，`coalesce(imageFile, content)` 把空字符串当成有值，interactive-short-2 读出空内容。求值为空的属性不写入，读出为 NULL。`coalesce` 仍把空字符串当成有值。

官方 Cypher 原文与参考答案的已记录差异，按第 17.6 节保留原文、改写和理由。理由在 `golden/rulings.txt`，M10 验收已按同一口径比较：

- IS4、IC2、IC7、IC9 原文是 `coalesce(content, imageFile)`。参考答案用官方 SQL 的 `COALESCE(imageFile, content)`。运行器执行前把这四处改成 imageFile 在前。
- IS4 原文先返回 `creationDate`，再返回内容。参考答案的列顺序是内容、`creationDate`。运行器执行前交换这两列。
- IC12 原文是 `count(DISTINCT comment)`。参考答案按官方 SQL 的 `count(*)`，即评论和标签的连接行数。运行器执行前改成 `count(*)`。
- IC1 的邮箱、语言、大学、公司，以及 IC12 的标签名，官方原文和 `collect` 都不规定顺序。参考答案按 `golden/rulings.txt` 做字典序。查询仍执行原文。比较前把这些列表列按字典序排好，元素集合仍逐项比较。
- 参考答案里的列表是 JSON，字符串带引号。执行器按 M11 把列表印成 `[a, b]`。比较时去掉列表里的空白和引号，两边都收成同一种写法。
- IC3、IC4 的官方 Cypher 使用 `$endDate`。替换参数文件给的是 `startDate` 和 `durationDays`。参考答案按 `startDate + durationDays * 86400000` 计算结束时刻。运行器按同一公式绑定 `endDate`，查询原文不改。
- IC13 原文是 `MATCH (person1:Person {id: $person1Id}), (person2:Person {id: $person2Id}), path = shortestPath(...)`。`golden/rulings.txt` 写明 3279 和 3280 不在图里，两边都返回 -1。官方 `MATCH` 在任一人不存在时交出零行，参考答案是一行 -1。运行器执行前改成 `OPTIONAL MATCH` 这两个人和这条最短路径，任一为空时返回 -1，否则返回 `length(path)`。理由是参考答案按人不在图里返回 -1，而不是缺行。
- IC14 的权重按 `golden/rulings.txt` 收成一位小数。权重相同的路径按路径上的人员标识升序。查询仍执行原文。比较前按权重降序、人员标识升序排好。
- 每条 Cypher 语句 `malloc` 一份约 10MB 的查询对象，语句结束时没有释放。连续跑完全部短查询会把 `ogracd` 的内存涨到十几 GB，进程被系统杀掉。语句上下文释放时释放查询对象和结果单元格。
- 顶点页、边页和共页邻接页在事务提交后不清理 ITL，也不复用已结束事务的 ITL。顶点页容量是 8。装载每 200 条语句提交一次，同一页在第 9 个事务上返回 `vertex itl`。按设计在 ITL 用尽时清理已结束事务，并把仍指向该 ITL 的已提交槽标成已脱离，再复用这个 ITL。

官方文本用词与读查询不一致、但第 17.6 节要求按原文执行的两处，建图时同时声明，不改查询文本：

- 读查询写 `[:WORK_AT]` 和 `friend.speaks`。INS1 写 `[:WORKS_AT]` 和 `languages: $languages`。图里同时建 `WORK_AT` 与 `WORKS_AT`，Person 同时有 `speaks` 与 `languages`。装载把 CSV 的 `language` 同时写入这两列，把 `person_workAt` 写成 `WORK_AT`。INS1 按原文写 `WORKS_AT` 和 `languages`。读查询仍按原文读 `WORK_AT` 和 `speaks`。更新后若 IC1/IC11 看不到新人的工作关系，第一条差异会暴露出来，再回到写入路径修，不在运行器里改查询。

生日：CSV 和更新流是 UTC 纪元毫秒。参考答案的日期列是 UTC 的 `YYYY-MM-DD`。装载和 INS1 绑定时把生日换成这个日期字符串，与 M10 装载和 `golden/rulings.txt` 一致。

## File map

- Create: `pkg/test/ldbc_snb/e2e/snb_conn.c`、`snb_conn.h`：本地 sysdba 的 `ogconn` 连接、执行、取行。
- Create: `pkg/test/ldbc_snb/e2e/snb_load.c`：读 vanilla CSV，参数化 `CREATE`。
- Create: `pkg/test/ldbc_snb/e2e/snb_run.c`：读查询比对、更新流、计数、第一条差异。
- Create: `pkg/test/ldbc_snb/e2e/schema.sql`：`g_m12` 的图、类型、Label、边类型。
- Create: `pkg/test/ldbc_snb/e2e/run_e2e.sh`：建图、装载、跑初始、更新、跑更新后、提示重启后再跑。
- Modify: `pkg/src/kernel/graph/knl_graph_ddl.h`：`bind_value` 加长到 1024。
- Modify: `pkg/src/kernel/graph/knl_graph_vertex.c`：绑定槽的值加长到 1024。
- Modify: `pkg/src/ogsql/parser_ddl/ddl_graph_parser.c`：`GRAPH BIND` 接受最长 1023 的值。
- Modify: `pkg/src/ogsql/cypher/cypher_parse.h`、`cypher_parse.c`：边上保存属性名、参数和表达式。
- Modify: `pkg/src/ogsql/cypher/cypher_exec.c`：`CREATE` 写入边属性；按 id 表达式查找顶点；提高中间结果上限。
- Modify: `pkg/src/kernel/graph/knl_graph_vertex.c`、`knl_graph_vertex.h`、`knl_graph_slot.h`、`knl_graph_edge.c`：提交后的 ITL 可清理并复用。
- Test: 本分支 `ogracd` 上的 `g_m12` 端到端。

### Task 1: 加长 GRAPH BIND

**Files:**
- Modify: `pkg/src/kernel/graph/knl_graph_ddl.h`
- Modify: `pkg/src/kernel/graph/knl_graph_vertex.c`
- Modify: `pkg/src/ogsql/parser_ddl/ddl_graph_parser.c`

**Interfaces:**
- Produces: `GRAPH BIND name 'value'` 接受最长 1023 字节的值。`graph_bind_get` 把完整值交给调用方。

- [x] **Step 1: `graph_ddl_def_t.bind_value` 改为 `char bind_value[1024]`。**
- [x] **Step 2: `graph_bind_slot_t.value` 改为 `char value[1024]`。`graph_bind_put` 按 1024 复制。**
- [x] **Step 3: `sql_parse_graph_io` 把 BIND 值复制进 1024 字节缓冲，超过则报错。**

### Task 2: CREATE 写入边属性

**Files:**
- Modify: `pkg/src/ogsql/cypher/cypher_parse.h`
- Modify: `pkg/src/ogsql/cypher/cypher_parse.c`
- Modify: `pkg/src/ogsql/cypher/cypher_exec.c`

**Interfaces:**
- Consumes: 已有的 `knl_graph_edge_exec`，它从 `graph_ddl_def_t.props` 读边属性。
- Produces: `CREATE (a)-[:LIKES {creationDate: $creationDate}]->(b)` 把 `creationDate` 写入边。

- [x] **Step 1: `cypher_rel_t` 增加与顶点相同的属性数组：`prop_name`、`prop_value`、`prop_is_param`、`prop_expr`、`prop_count`。**
- [x] **Step 2: `cypher_parse_rel` 增加 `cypher_query_t *query`。边上 `{...}` 按 `cypher_parse_prop_expr` 同样的规则解析，不再跳过。**
- [x] **Step 3: `cypher_exec_create` 对每条边求值属性，填入 `def.props` 和 `def.prop_count`，再调用 `knl_graph_edge_exec`。**

### Task 3: 按 id 表达式查找顶点

**Files:**
- Modify: `pkg/src/ogsql/cypher/cypher_exec.c`

**Interfaces:**
- Produces: `MATCH (message:Message {id: $replyToPostId + $replyToCommentId + 1})` 用求出的 id 查 ID Map。

- [x] **Step 1: `cypher_seed_node` 在 id 既不是参数也不是字面量、但 `prop_expr >= 0` 时，先 `cypher_eval`，再用结果文本查 ID Map。**
- [x] **Step 2: `CYPHER_WORK_CAP` 从 8000 提到 65536。`CYPHER_MAX_ROW` 已是 200000，最终结果仍受它限制。**

### Task 4: ogconn 本地连接

**Files:**
- Create: `pkg/test/ldbc_snb/e2e/snb_conn.h`
- Create: `pkg/test/ldbc_snb/e2e/snb_conn.c`

**Interfaces:**
- Produces: `snb_conn_open`、`snb_conn_exec`、`snb_conn_query`、`snb_conn_close`。连接方式与 `ogsql / as sysdba -D /home/ogracdba/data` 相同：URL `uds`，UDS 路径 `$OGDB_DATA/protect/uds_emerg.server`，口令读 `$OGDB_DATA/protect/priv.bin`。

- [x] **Step 1: 实现打开、执行无结果语句、执行查询并按列取字符串、关闭。**
- [x] **Step 2: 失败时打印 `ogconn_get_error` 的代码和消息。**

### Task 5: 建图 schema

**Files:**
- Create: `pkg/test/ldbc_snb/e2e/schema.sql`

- [x] **Step 1: `CREATE GRAPH g_m12 OPTIONS (VIRTUAL_PARTITIONS = 8); USE GRAPH g_m12;`**
- [x] **Step 2: 七个顶点类型，各自 `ID NAMESPACE` 等于类型名。Person 含 `id`、`firstName`、`lastName`、`gender`、`birthday`、`creationDate`、`locationIP`、`browserUsed`、`email`、`speaks`、`languages`。Message 含 `id`、`creationDate`、`locationIP`、`browserUsed`、`content`、`imageFile`、`language`、`length`。其余类型含查询用到的属性。**
- [x] **Step 3: 七个 `COMMON` Label。**
- [x] **Step 4: 边类型覆盖装载 CSV 和 INS1–INS8：`KNOWS`、`IS_LOCATED_IN`（Person/Message/Organisation→Place）、`HAS_CREATOR`、`REPLY_OF`、`HAS_INTEREST`、`HAS_TAG`（Forum→Tag 与 Message→Tag）、`HAS_TYPE`、`IS_SUBCLASS_OF`、`IS_PART_OF`、`STUDY_AT`、`WORK_AT`、`WORKS_AT`、`CONTAINER_OF`、`HAS_MODERATOR`、`HAS_MEMBER`、`LIKES`。同名边按端点各建一条。**

### Task 6: 装载器

**Files:**
- Create: `pkg/test/ldbc_snb/e2e/snb_load.c`

**Interfaces:**
- Consumes: `snb_conn_*`，官方 vanilla CSV。
- Produces: 图中顶点数和各类边数等于对应 CSV 行数。

- [x] **Step 1: 读 `place_0_0.csv`，按 `type` 建成 `Place:City` / `Place:Country` / `Place:Continent`。`GRAPH BIND` 后执行 `CREATE (n:Place:City {id: $id, name: $name, url: $url})`。**
- [x] **Step 2: 同样装载 organisation、tagclass、tag、person、forum、post、comment。Person 的 `language` 同时写入 `speaks` 和 `languages`。生日换成 UTC 日期。Post 带 Label `Post`，Comment 带 Label `Comment`。空 content / imageFile 不写该属性，读出为 NULL。**
- [x] **Step 3: 按边 CSV 执行 `MATCH` 两端后 `CREATE` 边。有属性的边带上属性。**
- [x] **Step 4: 每 200 条 `COMMIT` 一次。装载结束后用 Cypher `MATCH` 计数，与 CSV 行数比较，不等则失败。**

装载后期望行数：

| 对象 | CSV 行数 |
|---|---|
| Place | 1460 |
| Organisation | 7955 |
| TagClass | 71 |
| Tag | 16080 |
| Person | 222 |
| Forum | 805 |
| Post | 5924 |
| Comment | 2218 |
| IS_PART_OF | 1454 |
| Organisation IS_LOCATED_IN | 7955 |
| HAS_TYPE | 16080 |
| IS_SUBCLASS_OF | 70 |
| Person IS_LOCATED_IN | 222 |
| HAS_INTEREST | 4777 |
| KNOWS | 825 |
| STUDY_AT | 180 |
| WORK_AT | 485 |
| LIKES post | 759 |
| LIKES comment | 624 |
| HAS_MODERATOR | 805 |
| HAS_MEMBER | 3584 |
| Forum HAS_TAG | 5360 |
| CONTAINER_OF | 5924 |
| Post HAS_CREATOR | 5924 |
| Post IS_LOCATED_IN | 5924 |
| Post HAS_TAG | 683 |
| Comment HAS_CREATOR | 2218 |
| Comment IS_LOCATED_IN | 2218 |
| Comment HAS_TAG | 2553 |
| REPLY_OF comment | 1109 |
| REPLY_OF post | 1109 |

### Task 7: 运行器

**Files:**
- Create: `pkg/test/ldbc_snb/e2e/snb_run.c`
- Create: `pkg/test/ldbc_snb/e2e/run_e2e.sh`

**Interfaces:**
- Consumes: 官方 21 条读查询、8 条更新、`golden/initial`、`golden/updated`、更新流。
- Produces: 打印 `executed N comparable N matched N`。失败时打印第一条差异的查询名、参数、行号、列、期望和实际。

- [x] **Step 1: 读 golden JSON。每个 case 绑定参数，执行对应 `.cypher` 原文（去掉注释后作为一条语句）。**
- [x] **Step 2: 把服务端返回的单元格规范成与 golden 相同的值：NULL、整数、一位小数、列表、日期字符串。带 `ORDER BY` 的查询按返回顺序比；其余先按行的规范文本排序再比。**
- [x] **Step 3: 短查询的参数来自 golden 里的每一个 personId / messageId。复杂查询用 substitution_parameters 的全部行，与 golden cases 对齐。**
- [x] **Step 4: `--phase initial` 只跑初始 golden。`--phase updates` 按两个更新流的时间戳合并排序后执行 INS1–INS8。`--phase updated` 跑更新后 golden。`--phase recount` 只打印计数。**
- [x] **Step 5: 更新字段映射到官方参数名。INS1 的生日换成 UTC 日期。列表参数保持分号分隔，由查询里的处理或绑定值原样进入；INS1 的 `$tagIds`、`$studyAt`、`$workAt`、`$emails`、`$languages` 按官方驱动的列表语义绑定。若当前 `GRAPH BIND` 只能绑字符串，则把官方查询里对这些参数的 `UNWIND` 所需的列表文本绑进去，并在服务端把分号列表拆成列表。这是参数进入执行器的路径，不是改查询。**
- [x] **Step 6: 任一语句执行失败记为已执行但不可比，并作为第一条差异停下。**

更新流操作码：1=INS1，2=INS2，3=INS3，4=INS4，5=INS5，6=INS6，7=INS7，8=INS8。两个文件按第一列时间戳合并，时间相同则保持读入顺序。

### Task 8: 本分支 ogracd 验收

- [x] **Step 1: 在 `/workspace/build` 编译，把本分支 `ogracd`、`ogsql` 和库装到 `/home/regress/ogracKernel/output`。**
- [x] **Step 2: 用本分支 `ogsql` 执行 `SHUTDOWN IMMEDIATE`。不杀 cms。按指定命令启动，等到 `DV_DATABASE` 为 OPEN。**
- [x] **Step 3: 用新图名 `g_m12` 建 schema，跑装载器，核对顶点数和各类边数。**
- [x] **Step 4: 跑初始时点 21 条读查询，三个计数必须相等，且等于 33263。**
- [x] **Step 5: 执行全部更新，再跑更新后时点，三个计数必须相等，且等于 43615。**
- [x] **Step 6: 再次 `SHUTDOWN IMMEDIATE` 并启动，重跑更新后读查询，结果不变。**
- [x] **Step 7: 把三个计数和重启结果补进本计划。通过后提交、推送、更新 PR #3 正文。停住，不开始 M13。**

## 验收记录

本分支 `ogracd`，图名 `g_m12g`。`g_m12` 到 `g_m12f` 是前面失败留下的图，没有删除。装载后顶点数和各类边数等于上表 CSV 行数，装载器打印 `load ok`。

- 初始时点：执行 33263，可比 33263，一致 33263。
- 更新流：6920 条，全部执行成功。
- 更新后时点：执行 43615，可比 43615，一致 43615。
- `SHUTDOWN IMMEDIATE` 后用本分支 `ogracd` 再启动。`DV_DATABASE` 为 OPEN，`DV_REFORM_STATS` 的 reform status 为 6。cms 未停。
- 重启后再跑更新后时点：执行 43615，可比 43615，一致 43615。没有第一条差异。

验收通过后停住，不开始 M13。
