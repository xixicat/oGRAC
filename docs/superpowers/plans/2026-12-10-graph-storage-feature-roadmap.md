# oGRAC 原生图存储 Implementation Plan（总纲）

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** 在 oGRAC 内核中实现设计文档第一期的原生属性图存储与 OpenCypher 查询，并通过 `ogracd` 跑通 LDBC SNB Interactive v1 的 IC1–IC14、IS1–IS7、INS1–INS8，结果逐行对照参考答案。

**Architecture:** 新增 `PAGE_TYPE_GRAPH_*` 页面和 `pkg/src/kernel/graph/` 访问方法，直接复用 oGRAC 的 Buffer、PCR ITL/Undo/CR、Redo、表空间 Extent 和 DTC/DRC。属性行、ID Map、Label 倒排复用现有 PCR 堆表和 PCR B-tree。SQL 层新增独立的 `pkg/src/ogsql/cypher/` 前端，产出图算子（点查、Expand、PathExpand、写入），其余算子复用现有执行器。

**Tech Stack:** C99，gcc 13.3（本机 `/opt/ograc-build-bin/gcc`），CMake 3.28 与 Bazel 源文件清单并存，bison/flex（现有 `pkg/src/ogsql/parser/gram.y`、`scan.l` 同款工具链），gtest + mockcpp（`knl_test`），`pkg/test/og_regress` SQL 回归。

规格：`docs/superpowers/specs/2026-10-25-distributed-graph-storage-design.md`，下文写作「规格 §N」。本计划已写入该文档第 26 节。两者不一致时以设计文档为准。

## Global Constraints

- 持久化结构统一 `#pragma pack(4)`，小端，用显式读写函数访问，不用 C 位域（规格 §7.1、§8.1）。
- generation 为 0 非法；`graph_make_vid`、`graph_make_eid` 在写输出前校验，禁止静默截断（规格 §21）。
- 图页面使用数据库 `PAGE_SIZE`，只能是 8KB、16KB 或 32KB（规格 §17.1）。
- 固定 ITL 区不可增长。默认容量：Vertex 8，Edge 8，Adj Dir 独占 4、共页 16，Adj Data 16，Free Dir 0，Extent Map / Seg Head 2（规格 §7.1）。
- Vertex Slot 只能是 48/56/64B；Edge Slot 只能是 40/48/56/64B，且 `slots_per_page <= 256`（规格 §8.1、§9）。
- EID 布局第一期只允许 `VP16_PAGE24_SLOT8_GEN16`，Edge 逻辑页号不超过 `0xFFFFFF`（规格 §6.1、§7.2）。
- Redo 类型只用 `LOG_TYPE_GRAPH = 200`–239 区间；固定槽更新不能复用 `RD_HEAP_*`（规格 §7.6、§21）。
- 共用页面结构（位图、`used_slots`、`live_count`、`ordered_slot`/`ordered_count`）的 Undo 做反向操作，不恢复整段旧字节（规格 §7.6）。
- 数据页 X Latch 按物理 `page_id`（file，page）升序获取；Segment Head 和 Extent Map 持有期间不等待数据页 Latch；图页 Latch 不和堆页、索引页交叉持有（规格 §16.5）。
- 第一期一写多读，默认 `STATEMENT` 一致性（规格 §4）。
- 「未实现的存储修改和遍历返回明确错误，不能伪造成功」（规格 §21）。
- `cbo_join_graph_t` 不复用为属性图结构（规格 §21）。
- 内核代码遵守 oGRAC 约定：`status_t` / `OG_SUCCESS`、`OG_THROW_ERROR`、securec 系列函数、内核内存分配接口；`pkg/src/kernel/` 下不出现 `malloc`、`printf`、`strcpy`、`atoll`。
- 内核编译选项以 `build/pkg/src/kernel/CMakeFiles/ogkernel.dir/flags.make` 为准：`-std=c99 -Wall -Werror -fno-strict-aliasing -fms-extensions -fno-common`。
- 新文件带 Mulan PSL v2 文件头，与仓库现有文件一致。
- 不估算日历时间。难度用涉及的子系统、改动侵入程度、依赖和风险来描述。

### 「用例通过」的口径

本计划里一个 LDBC 用例算通过，必须同时满足：

1. 查询经 `ogsql` 或 `ogconn` 发给 `ogracd`，由服务端的 Cypher 前端和图存储执行。
2. 返回结果与 golden 文件逐行逐列相等（顺序敏感的查询比较顺序，其余先排序）。
3. golden 由两套互相独立的参考实现算出且彼此一致（见 M0）。

报告结果时分开给三个数：执行了多少条、其中有多少条有 golden 可比、比对一致多少条。只查排序、条数、端点存在的自洽检查不计入「通过」。

---

## 0. 这份文档的定位

规格横跨存储、事务、Catalog、SQL 前端、执行器、集群和运维，放进一份逐步骤的计划会失去可读性，也无法在写代码前就把每一步的代码定准。因此本文是总纲：定里程碑、边界、文件落点、接口名、验收标准和依赖。

每个里程碑开工前，再按 writing-plans 的任务格式写一份详细计划（文件名见各里程碑），内容是带完整测试代码和实现代码的 TDD 步骤。详细计划只允许使用本文「接口」小节里定下的名字；需要改名时先改本文。

## 1. 现状基线

以下各条都是本次核对过的事实，核对方式写在括号里。

| 项 | 现状 |
|---|---|
| `pkg/src/kernel/graph/knl_graph_id.{h,c}` | VID/EID 编解码，符合规格 §6.1 和 §21 的签名。可保留。 |
| `pkg/test/unit_test/ut/kernel/graph_id_test.c` | 自带 `main`。CMake 目标 `knl_graph_id_test` 只编译它和 `knl_graph_id.c`，不链接 `ogkernel`，产物在 `output/bin/knl_graph_id_test`。`CI/script/Dev_unit_test.sh` 会运行它。 |
| `pkg/test/ldbc_snb/ref/` 下的 `knl_graph_snb.c`、`knl_graph_query.c` 及两个头文件 | 内存原型，写死 LDBC 的类型。没有页面、Buffer、Redo/Undo、MVCC、Catalog、Cypher。`snb_add_vertex` / `snb_add_edge` 调用了 ID 编码但丢弃结果，只加计数。M0 已把它移出 `pkg/src/kernel/graph/`。 |
| 原型与内核构建 | `BUILD.bazel` 只保留 `graph/knl_graph_id.c`。CMake 的 `aux_source_directory(.../graph)` 因此只编译 ID 编解码。重编后的 `ogracd` 和 `libogkernel.a` 没有 `snb_` 符号。 |
| 原型的编译 | `pkg/test/ldbc_snb/run.sh` 用真实 `securec.h` 编译 `ref/` 下的原型，独立进程退出码 0。没有链进 `ogracd`。 |
| 原型的检查强度 | IC1 用独立的 1/2/3 跳展开对照 BFS 距离；IC2、IC9 查日期上界；IC3/4/5/7/8/10/11 排序后验证自己的排序；IC6、IC12 只算不断言；IC13 只查长度不小于 -1；IC14 只走一条最短路，没有枚举全部最短路；IS1–IS7 多为存在性和排序检查。没有任何一条对照过期望结果。 |
| 结果参考答案 | `pkg/test/ldbc_snb/golden/` 已写入。官方 SQL 与 `ref/snb_golden.c` 在初始、更新后两个时点全部一致：33263 和 43615，差异数 0。裁决在 `golden/rulings.txt`。这还不是 `ogracd` 的执行结果。 |
| 规格 §7–§17 的落地 | 除 ID 编解码外都没有实现。`knl_page.h` 的页类型止于 `PAGE_TYPE_PUNCH_PAGE = 21`；`knl_log_type.h` 没有 200–239 区间；`pkg/src/ogsql/cypher/` 不存在；没有 `SYS_GRAPH*` 系统表。 |
| 构建环境 | `platform/huawei_security/include/securec.h` 在本机存在（被 `.gitignore` 忽略）。M0 增量重编了 `ogkernel`、`ogracd` 和 `knl_graph_id_test`。`do_all_test.sh` 已跑，退出码 1：280 条通过、8 条失败。脚本没有重编，装的是 2026-10-28 的 `oGRAC-DATABASE-OPENEULER2203-64bit`。这 8 条（口令 SQL 被改写成 `SQL CONTAINS:`、`og_withas` 的 `OG-00027`、`og_nanvl_remainder_a` 的 `-nan`）在这套包上本来就会失败。本分支 12 月 10 日编出的 `ogracd` 没有进这次安装，不把这 8 条当成图存储缺陷去改。 |
| PR 描述 | [PR #3](https://github.com/xixicat/oGRAC/pull/3) 原描述写了「每个顶点和边都经过 ID 编码分配」「33263 checks」和「缺 `securec.h`」，三处都不准确，随本次提交改正。 |

## 2. 规格之外需要定的事

规格第一期的范围和「跑通 LDBC 全部用例」之间有缺口。下面每条先给出本计划采用的默认做法，执行前可以改。

**D1 原型代码的去向。** 默认：`knl_graph_snb*`、`knl_graph_query.c` 移出 `pkg/src/kernel/graph/`，放到 `pkg/test/ldbc_snb/ref/`，从 `BUILD.bazel` 删掉，改造成第二套参考实现（见 M0）。理由：它不是存储实现，留在内核目录会被链进 `libogkernel`，并且违反内核编码约定。

**D2 查询范围超出规格 §17.6。** 规格第一期只有指定 Edge Type 的一跳和 `*1..6`，最短路径和更完整的写语句列在「后续」。LDBC 官方 Cypher 用到的特性按文件统计如下（`rg` 统计 `cypher/queries/`）：

| 特性 | 用到的用例 |
|---|---|
| `shortestPath` | IC1、IC13 |
| `allShortestPaths`、`reduce`、模式推导、`nodes()`/`relationships()` | IC14 |
| `OPTIONAL MATCH` | IC1、IC5、IC10、IS7 |
| 变长路径 | IC1、IC3、IC5、IC6、IC9、IC10、IC11、IC12、IC13、IC14、IS2、IS6（其中 IC12、IC13、IC14、IS2、IS6 无上界：`*0..` 或 `*`） |
| 一个模式里并列多个边类型 `[:A\|B*0..]` | IC12 |
| `WITH` 管道 | IC1、IC3–IC7、IC9–IC12、IC14、IS2、INS1、INS4、INS6、INS7 |
| `collect` | IC1、IC3、IC5、IC6、IC7、IC9、IC10、IC12、IC14 |
| `UNWIND` | IC6、IC9、IC14、INS1、INS4、INS6、INS7 |
| `CASE` | IC1、IC3、IC4、IC13、IS7、INS6 |
| 模式谓词 `NOT (a)-[..]-(b)` | IC7、IC10 |
| `datetime({epochMillis: ...})` | IC10 |
| 列表参数下标 `s[0]` | INS1 |
| 一条 `CREATE` 同时建顶点和边、顶点带两个 Label（`:Post:Message`） | INS6、INS7 |
| `CREATE` | INS1–INS8 |

`coalesce`、`toInteger` 和普通聚合是标量或聚合函数，不算扩展，放在 M10。

这些特性已写入规格 §17.6 和 §22，放在 M11。查询文本尽量用官方 Cypher 原文；确实需要改写的用例在 M12 的详细计划里逐条列出原文、改写和等价理由。

**D3 参考答案从哪里来。** 默认：用官方仓库 `postgres/queries/` 的参考 SQL 在 DuckDB 或 PostgreSQL 上跑同一份数据作为第一套参考；移出内核的原型修正后作为第二套。两套一致才写入 golden，不一致的逐条查清。LDBC 官方流程是由参考实现生成 `validation_params` 再交给 driver 校验；接官方 Java driver 放在 M12 的可选任务。

**D4 一个边类型名对应多组端点。** 规格的 `SYS_GRAPH_EDGE_TYPE` 每行只有一对 `src_vertex_type_id`、`dst_vertex_type_id`。LDBC 的 `IS_LOCATED_IN` 有 Person→Place、Message→Place、Organisation→Place 三组，`HAS_TAG` 有 Forum→Tag、Message→Tag 两组。同名边类型按端点对各占一个 `edge_type_id`，`(graph_id, name, src_vertex_type_id, dst_vertex_type_id)` 唯一；Cypher 绑定时把 `[:IS_LOCATED_IN]` 解析成与两端类型相容的那组 `edge_type_id`。存储格式不变。已写入规格 §17.4、§17.7。

**D5 Post/Comment、City/Country/Continent、University/Company 的建模。** 规格的 `CREATE LABEL` 只能挂在一个顶点类型上，不能跨类型。默认：顶点类型取 `Person`、`Forum`、`Message`、`Place`、`Organisation`、`Tag`、`TagClass` 七个，`Post`/`Comment`、`City`/`Country`/`Continent`、`University`/`Company` 作为 `COMMON` Label，共占 14 个常用序号（上限 31）。初始数据里 post 与 comment 的 id 不重叠（5924 与 2218，交集 0，本次核对），Place 与 Organisation 的 id 重叠 1460 个，所以每个顶点类型各用一个 ID Namespace。更新流里新增消息的 id 是否仍不重叠，留给 M12 的第一个任务核对。官方更新语句写的是 `(p:Post:Message {...})`，绑定时要把其中的 `Message` 认作顶点类型、`Post` 认作 Label。

**D6 多值属性。** `Person.email`、`Person.speaks` 是列表。第一期不增加列表类型，存成一列分隔字符串或 JSON，在 `RETURN` 时再拆成列表。已写入规格 §17.2。

**D7 查询怎样指定图。** 会话语句 `USE GRAPH <name>` 与 `SET GRAPH READ CONSISTENCY` 并列。已写入规格 §17.6。未执行 `USE GRAPH` 就提交 Cypher 时返回明确错误。

**D8 先后顺序。** LDBC 测试图的最大度数远低于 100000，没有删除操作，单节点即可运行，所以 M7（Inline 属性）、M8（删除与回收）、M9（超级节点）、M13（集群）、M14（运维）不在跑通 LDBC 的必经路径上。默认：先走 M0–M6、M10–M12 拿到真实的端到端结果，再补齐 M7–M9、M13、M14。代价是 M7 落地时要给已有执行器加 Inline 过滤下推。为了不改盘上格式，M1 一次定义全部持久化结构，M2 的 DDL 在 M7 之前对 `INLINE PROPERTIES`、`SORT BY` 子句报「暂不支持」。

## 3. 文件结构

### 内核

| 文件 | 职责 | 里程碑 |
|---|---|---|
| `pkg/src/upgrade_check/knl_graph_persistent.h` | 规格 §7 编号 01–28 的全部持久化结构，大小和偏移用 `CM_STATIC_ASSERT` 断言 | M1 |
| `pkg/src/kernel/buffer/knl_page.h`（改） | `PAGE_TYPE_GRAPH_SEG_HEAD` 等 7 个页类型，`PAGE_TYPE_COUNT` 随之增加；引用 `PAGE_TYPE_COUNT` / `PAGE_TYPE_END` 的 `srv_view.c`、`og_miner.c`、`knl_recovery.h`、`bak_common.c` 同步检查 | M1 |
| `pkg/src/kernel/graph/knl_graph_id.{h,c}` | 已有，VID/EID | — |
| `pkg/src/kernel/graph/knl_graph_layout.{h,c}` | 槽宽、`slots_per_page`、ITL/位图/槽区偏移计算，`graph_validate_vertex_def`、`graph_validate_edge_def` | M1 |
| `pkg/src/kernel/graph/knl_graph_page.{h,c}` | `graph_page_identity_t` 的写入和校验，各页类型 `format_version → header_bytes` 注册表 | M1 |
| `pkg/src/kernel/graph/knl_graph_segment.{h,c}` | Segment Head、Extent Map（含 Radix 增长的整路径 COW）、`graph_page_resolve`、Mapping Guard、Extent 翻译缓存 | M3 |
| `pkg/src/kernel/graph/knl_graph_log.{h,c}` | `RD_GRAPH_*` 记录的生成、回放和打印 | M3 起逐步加 |
| `pkg/src/kernel/persist/knl_log_type.h`、`knl_log_mgr.h`（改） | `LOG_TYPE_GRAPH = 200` 区间，`g_lmgrs[]` 登记回放函数 | M3 |
| `pkg/src/kernel/graph/knl_graph_undo.{h,c}` | 图 Undo 记录、回滚、CR 页构造 | M4 起逐步加 |
| `pkg/src/upgrade_check/knl_undo_persist.h`（改） | `en_undo_type` 新增图 Undo 类型 | M4 |
| `pkg/src/kernel/graph/knl_graph_vertex.{h,c}` | 顶点页格式化、槽分配、`graph_vertex_locate`、`graph_get_vertex` | M4 |
| `pkg/src/kernel/graph/knl_graph_prop.{h,c}` | 属性行读写（PCR 堆表，系统列 `owner_id`、`owner_generation`、`schema_layout_id`） | M4 |
| `pkg/src/kernel/graph/knl_graph_edge.{h,c}` | 规范边页、`graph_edge_locate`、`graph_get_edge` | M5 |
| `pkg/src/kernel/graph/knl_graph_freedir.{h,c}` | 空闲目录 INDEX/STACK 页，弹出与归还 | M5 |
| `pkg/src/kernel/graph/knl_graph_adj_dir.{h,c}` | 目录页：共页 `OWNER_LISTS`，独占页 `DIR_ENTRY`/`TYPE_LIST` | M5、M6 |
| `pkg/src/kernel/graph/knl_graph_adj_data.{h,c}` | 邻接数据页、Side Slot、顺序数组、拆页 | M6 |
| `pkg/src/kernel/graph/knl_graph_adj.{h,c}` | `graph_adj_resolve`、`graph_adj_open`/`fetch`/`close`、形态切换 | M5、M6 |
| `pkg/src/kernel/graph/knl_graph_dml.{h,c}` | 建顶点、建边、删边、删顶点、改属性的事务流程（规格 §16.5、§16.6） | M4、M5、M8 |
| `pkg/src/kernel/graph/knl_graph_inline.{h,c}` | `INLINE_*` 编解码、两位状态、`HASH32_VERIFY` | M7 |
| `pkg/src/kernel/graph/knl_graph_shard.{h,c}` | 分片数组、迁移对象、后台复制 | M9 |
| `pkg/src/kernel/graph/knl_graph_expand.{h,c}` | `graph_expand` 批量扩展 | M10 |
| `pkg/src/kernel/catalog/knl_graph_catalog.{h,c}` | `SYS_GRAPH*` 系统表读写 | M2 |
| `pkg/src/kernel/catalog/knl_graph_dc.{h,c}` | 图的字典缓存、`graph_handle_t`、Schema Layout 和 Label Set 缓存 | M2 |
| `pkg/src/kernel/catalog/knl_graph_idmap.{h,c}` | ID Map 与 Label 倒排两棵 PCR B-tree | M4 |
| `pkg/src/kernel/knl_core_table_defs.h` 或 `knl_extern_table_defs.h`、`pkg/admin/scripts/initdb.sql`（改） | 系统表定义和建库脚本 | M2 |
| `pkg/src/common/cm_error.h`（改） | `ERR_GRAPH_*` 错误码 | M1 起 |

### SQL 层

| 文件 | 职责 | 里程碑 |
|---|---|---|
| `pkg/src/ogsql/parser_ddl/ddl_graph_parser.{h,c}`，`ddl_parser.c`（改 `sql_parse_create` 等分发） | `CREATE GRAPH`、`CREATE VERTEX TYPE`、`CREATE LABEL`、`CREATE EDGE TYPE`、`ALTER EDGE TYPE ... SET SUPER NODE POLICY`、`DROP` | M2、M9 |
| `pkg/src/ogsql/executor/ddl_executor.c`（改） | 图 DDL 执行入口 | M2 |
| `pkg/src/ogsql/cypher/cypher_scan.l`、`cypher_gram.y` | OpenCypher 词法和语法 | M4 起 |
| `pkg/src/ogsql/cypher/cypher_ast.h`、`cypher_parser.{h,c}` | AST 与解析入口 | M4 起 |
| `pkg/src/ogsql/cypher/cypher_binder.{h,c}` | 名称解析、类型推导、边类型按端点解析（D4） | M4 起 |
| `pkg/src/ogsql/cypher/cypher_lower.{h,c}` | AST 到计划节点 | M4 起 |
| `pkg/src/ogsql/plan/ogsql_plan_defs.h`（改） | 图计划节点类型 | M4 起 |
| `pkg/src/ogsql/executor/ogsql_graph_scan.{h,c}` | 点查、Label 扫描 | M4、M10 |
| `pkg/src/ogsql/executor/ogsql_graph_expand.{h,c}` | 一跳 Expand | M5 |
| `pkg/src/ogsql/executor/ogsql_graph_path.{h,c}` | 变长路径、最短路径 | M10、M11 |
| `pkg/src/ogsql/executor/ogsql_graph_write.{h,c}` | `CREATE`、`SET`、`REMOVE`、`DELETE` | M4、M5、M8 |

### 集群、运维、测试

| 文件 | 职责 | 里程碑 |
|---|---|---|
| `pkg/src/cluster/dtc_graph.{h,c}` | 图页跨节点 CR、批量预取、分区路由、Mapping Guard 的 DRC 资源 | M13 |
| `pkg/src/ogbox/og_page.c`、`og_miner_desc.c`（改） | 图页转储、校验、图 Redo 打印 | M14 |
| `pkg/test/unit_test/ut/kernel/graph_*_test.cpp` | gtest 单元测试，新增独立目标 `knl_graph_test`，只链接 `ogcommon` 和图的纯逻辑对象 | M0 起 |
| `pkg/test/og_regress/sql/og_graph_*.sql`、`expected/og_graph_*.out`、`og_schedule_part2`（改） | SQL 回归 | M2 起 |
| `pkg/test/graph_recovery/` | 崩溃恢复脚本：写入、杀进程、重启、校验 | M3 起 |
| `pkg/test/ldbc_snb/` | schema DDL、装载器、查询文本、runner、golden、`ref/` 参考实现 | M0、M12 |

为了让格式逻辑不依赖实例就能测，页面操作一律分两层：纯函数层接收页面缓冲区和参数（例如 `graph_vertex_page_alloc_slot(page, ...)`），会话层负责 Latch、Redo、Undo 并调用纯函数。回放函数调用同一个纯函数。`knl_graph_test` 覆盖纯函数层，会话层由 og_regress 和崩溃恢复脚本覆盖。

## 4. 依赖与顺序

```text
M0 基线 ── M1 结构与布局 ── M2 Catalog/DDL ── M3 Segment/Extent/Redo
                                                   │
                                  M4 顶点纵切 ── M5 边与共页邻接 ── M6 独占目录与邻接数据页
                                                                        │
              ┌─────────────────────────────────────────────────────────┤
              │ LDBC 必经路径                                           │ 规格第一期补全
       M10 Cypher 读 ── M11 LDBC 扩展 ── M12 LDBC 端到端         M7 Inline ── M8 删除与回收 ── M9 超级节点
                                                                        │
                                                                 M13 集群 ── M14 运维与硬化
```

M7–M9 只依赖 M6，可以与 M10–M12 并行推进；M13 依赖 M3–M9 全部完成；M14 收口。

## 5. 里程碑

每个里程碑的结构相同：范围、对应规格、产出接口、测试、验收、风险。详细计划文件统一命名为 `docs/superpowers/plans/<日期>-graph-mNN-<名称>.md`。

### M0 基线清理与验证底座

**范围**
- [x] 按 D1 把原型移到 `pkg/test/ldbc_snb/ref/`，从 `pkg/src/kernel/BUILD.bazel` 删除两行；`pkg/src/kernel/graph/` 只留 `knl_graph_id.{h,c}`。
- [ ] 跑通完整构建：`cd build && sh Makefile.sh make_ograc_pkg_test`（README 记载的一体化目标），记录产物和失败点。`run.sh` 的桩 `securec.h` 删除，改用 `platform/huawei_security/include`。
- [ ] 新增 gtest 目标 `knl_graph_test`，把 `graph_id_test.c` 改写成 `graph_id_test.cpp` 接入，并加入 `CI/script/Dev_unit_test.sh`。
- [x] 跑通现有回归：`bash pkg/test/og_regress/do_all_test.sh`。2026-12-10 15:23（Asia/Shanghai）的那次跑的是 2026-10-28 安装包，8 条失败是该包上的既有失败。2026-12-10 15:46（Asia/Shanghai）对着本分支当天的 `ogracd`（BuildID `5ee60c77`）又跑一次：280 条通过，失败仍是那 8 条，没有新增。见 `2026-12-10-graph-m1-persistent-layout.md`。
- [x] 建 oracle：用官方 `postgres/queries/` 的 SQL 生成 IC1–IC14、IS1–IS7 在「初始数据」和「应用全部更新后」两个时点的结果；修正原型里 IC14（全部最短路）、IC6、IC12、IC13 等检查缺失或语义不全的查询，让它输出同样格式的结果；两套逐条比对，一致的写入 `pkg/test/ldbc_snb/golden/`。
- [ ] 改正 PR 描述中不准确的表述。

**验收**
- 完整构建成功，`ogracd` 中不含 `snb_` 符号（`nm output/bin/ogracd | rg snb_` 无输出）。
- `knl_graph_test` 通过；现有 og_regress 结果与改动前一致。
- golden 覆盖 21 条读查询的全部替换参数；两套参考实现之间的差异数为 0，或者每条差异都有书面结论。

**风险** 完整构建和 `do_all_test.sh` 在本机还没有跑过，可能暴露环境问题。两套参考实现对并列排序、时区、NULL 排序的处理可能不同，需要以 LDBC 规范文本为准裁决。

### M1 持久化结构、页面类型、布局计算

**规格** §6、§7.1、§7.3、§7.4、§7.5、§8.1、§8.2 的公式、§9 的公式、§10.3 和 §11 的结构定义、§23 中的大小与偏移测试项。

**产出接口**
- `knl_graph_persistent.h`：`graph_page_identity_t`(24B)、`graph_mapping_page_ref_t`(16B)、`graph_segment_head_t`(60B)、`graph_extent_map_entry_t`(20B)、`graph_extent_map_header_t`(24B)、`graph_adj_locator_t`(8B)、`graph_vertex_meta_t`(16B)、`graph_adj_descriptor_t`(12B)、`graph_vertex_slot_0_t`/`_8_t`/`_16_t`(48/56/64B)、`graph_vertex_page_header_t`(24B)、`graph_edge_meta_t`(16B)、`graph_edge_slot_0_t`/`_8_t`/`_16_t`/`_24_t`(40/48/56/64B)、`graph_edge_page_header_t`(32B)、`graph_free_dir_header_t`(32B)、`graph_free_dir_index_entry_t`(16B)、`graph_adj_dir_entry_t`(32B)、`graph_adj_object_slot_t`(8B)、`graph_adj_dir_page_header_t`(36B)、`graph_shared_owner_header_t`(16B)、`graph_packed_adj_list_header_t`(16B)、`graph_adj_shard_entry_t`(32B)、`graph_adj_migration_t`(32B)、`graph_adj_entry_base_t`(16B)、`graph_adj_inline_payload_8_t`/`_16_t`、`graph_adj_slot_t`(8B)、`graph_adj_data_page_header_t`(56B)。
- 运行时结构：`graph_page_resolution_t`、`graph_slot_location_t`。
- `status_t graph_layout_vertex_page(uint32 page_size, uint16 slot_size, uint8 itl_capacity, graph_fixed_page_layout_t *layout);`
- `status_t graph_layout_edge_page(uint32 page_size, uint16 slot_size, uint8 itl_capacity, graph_fixed_page_layout_t *layout);`（`slots_per_page` 上限 256）
- `status_t graph_validate_vertex_def(const graph_vertex_def_t *def);`、`status_t graph_validate_edge_def(const graph_edge_def_t *def);`
- `void graph_page_identity_init(...)`、`status_t graph_page_identity_verify(const page_head_t *page, const graph_page_identity_t *expect);`
- `status_t graph_page_header_bytes(uint8 page_type, uint8 format_version, uint8 *header_bytes);`

**测试**（`knl_graph_test`）每个结构的 `sizeof` 和关键字段 `offsetof`；8KB 下 48B 顶点槽 164 个、64B 顶点槽 123 个、40B 边槽 196 个；16KB、32KB 各档，边槽算出超过 256 时截为 256；位图偏移与 `align8`；尾部保留位；Identity 的 `identity_bytes` 边界和未知版本拒绝；未注册的 Format Version 拒绝。

**验收** 测试全过；完整构建通过；现有回归无变化（新页类型只是枚举值）。2026-12-10 15:46（Asia/Shanghai）对着本分支 `ogracd` 的那次回归满足这一条：280 通过，失败仍是已记录的 8 条。

**风险** `pcr_itl_t` 的大小来自 `knl_tran_persistent.h`，容量数字必须用真实 `sizeof` 复算，与规格 §7.1 给的数字不一致时回头修规格。

### M2 Catalog 与图 DDL

**规格** §17.1–§17.4、§17.7、§15 的 Catalog 部分、§11.8、§18.3 的状态机。

**范围** 14 张 `SYS_GRAPH*` 系统表及索引；`CREATE GRAPH`、`CREATE VERTEX TYPE`、`CREATE LABEL`、`CREATE EDGE TYPE`、对应的 `DROP`（`HIDDEN` → `DROPPED`，非空拒绝）；`USE GRAPH`（D7）；每个顶点类型和边类型的属性堆表（带三个系统列，拒绝用户 DML 和 `SHRINK SPACE`）；图的字典缓存和失效；常用 Label 序号分配；`schema_layout_id` 分配；同名边类型多端点（D4）。`INLINE PROPERTIES`、`SORT BY`、`SUPER NODE POLICY` 在此阶段报明确的「暂不支持」。

**产出接口**
- `status_t graph_dc_open(knl_session_t *session, text_t *name, graph_handle_t *handle);`、`void graph_dc_close(graph_handle_t *handle);`
- `status_t graph_dc_find_vertex_type(graph_handle_t *handle, text_t *name, graph_vertex_type_desc_t **desc);`
- `status_t graph_dc_find_edge_types(graph_handle_t *handle, text_t *name, uint32 src_type, uint32 dst_type, graph_edge_type_list_t *list);`
- `status_t graph_dc_find_label(graph_handle_t *handle, text_t *name, graph_label_desc_t **desc);`
- `status_t graph_dc_get_layout(graph_handle_t *handle, uint16 schema_layout_id, graph_schema_layout_t **layout);`

**测试** og_regress：建图建类型后查系统表；重名、非法 `VERTEX_INLINE_SIZE`、非 2 的幂分区数、第 32 个常用 Label、非空 `DROP`；重启后 Catalog 仍在；DDL 回滚不留行。

**验收** 回归通过；`initdb.sql` 新建库和旧库升级路径都能得到这 14 张表。

**风险** 系统表编号、`initdb.sql` 与升级脚本（`pkg/admin/scripts/rollUpgrade`）三处要一致，侵入现有 Catalog 加载路径；DDL 与字典缓存失效在集群下的广播放到 M13。

### M3 Segment、Extent Map、页定位、图 Redo 基础

**规格** §7.2、§7.3 的映射页身份规则、§7.6。

**范围** Segment 延迟创建并登记到 `SYS_GRAPH_SEGMENT`（复用 `spc_alloc_extent` 和表空间 Entry）；Extent Map 的 Level 0 和 Radix 增长（整路径 COW，Root 唯一 CAS）；`graph_page_resolve` 的七步解析和失败重试；Mapping Guard 的接口和本地实现；Extent 翻译缓存；`RD_GRAPH_FORMAT_PAGE`、`RD_GRAPH_EXTENT_PUBLISH` 及回放。

**产出接口**
- `status_t graph_segment_create(knl_session_t *session, graph_handle_t *handle, uint16 vpart, uint8 segment_kind);`
- `status_t graph_segment_alloc_page(knl_session_t *session, graph_handle_t *handle, uint16 vpart, uint8 segment_kind, uint32 *logical_page_no);`
- `status_t graph_page_resolve(graph_handle_t *handle, uint16 vpart, uint8 segment_kind, uint32 logical_page_no, uint8 access_mode, graph_mapping_guard_t *guard, graph_page_resolution_t *resolution);`
- `void graph_mapping_guard_release(graph_mapping_guard_t *guard);`

**测试** 单测：逻辑页 0、`0xFFFFFF`、`0xFFFFFFFF` 的 64 位覆盖范围计算，Radix 分支下标，Entry 的 `PRESENT`/`RETIRED`、页偏移、跨数据文件边界拒绝；回放纯函数对内存页的幂等性。崩溃恢复：分配页后在「新页 Redo 之后、映射发布之前」「映射发布之后、提交之前」杀进程，重启后只能看到完整旧映射或完整新映射。

**验收** 上述测试通过；一个 Segment 能增长到需要二级 Radix 的规模并在重启后逐页解析成功。

**风险** 这是整套存储的地基，出错会表现为后面所有里程碑的偶发损坏。整 Extent 搬迁和 ABR 身份校验不在本里程碑，放到 M14；Guard 的集群实现放到 M13，接口现在就定死。

### M4 顶点纵切：顶点页、属性行、ID Map、最小 Cypher

**规格** §6.2、§8.2、§13、§15 中建顶点必须写类型 Label 的规则、§16.1、§7.6 的 `RD_GRAPH_ALLOC_SLOT` 与逻辑 Undo。

**范围** 顶点页格式化和高水位分配；槽初始化、位图、`used_slots`、`free_hint` 在一个 Redo 原子单元里；ITL 分配、图 Undo、回滚、CR；属性行写入和身份校验；ID Map 与 Label 倒排在同一事务里维护；`graph_vertex_locate`、`graph_get_vertex`。Cypher 只做最薄的一层：`CREATE (n:Type {...})`、`MATCH (n:Type {key: $v}) RETURN n.prop, id(n)`、参数绑定。详细计划分两份：内核、前端。

**产出接口**
- `status_t graph_vertex_locate(graph_handle_t *handle, graph_vid_t vid, uint8 access_mode, graph_mapping_guard_t *guard, graph_slot_location_t *location);`
- `status_t graph_get_vertex(graph_handle_t *handle, graph_vid_t vid, knl_scn_t query_scn, graph_vertex_view_t *vertex);`
- `status_t graph_create_vertex(knl_session_t *session, graph_handle_t *handle, const graph_vertex_insert_t *req, graph_vid_t *vid);`
- `status_t graph_idmap_lookup(knl_session_t *session, graph_handle_t *handle, uint16 namespace_id, const text_t *external_id, graph_vid_t *vid, bool32 *found);`

**测试** 单测：位图 LSB 位序、`free_hint` 回绕、满页写 `UINT16_MAX`、两个事务同页各分配一槽后先分配者回滚（另一方的位和计数仍在）。回归：建顶点后点查；重复 External ID 报错；事务回滚后查不到；另一会话在提交前读不到、提交后读到；旧快照读旧值。崩溃恢复：提交后杀进程能查到，未提交的查不到，不出现「位已置但槽未初始化」。

**验收** 测试通过；10 万个顶点跨多页、多个 Virtual Partition 插入并在重启后全部点查成功。

**风险** 图页的 CR 构造是全新代码，要与 `pcr_heap` 的 ITL、Undo 语义对齐；Cypher 语法文件一旦定型，后面每个里程碑都在其上加规则，冲突表要从一开始就干净。

### M5 规范边、空闲目录、共页邻接、建边与一跳

**规格** §9、§9.1、§10.3 的共页部分、§10.4 的 `NO_ADJACENCY → PACKED_DIRECTORY`、§11.1、§16.2、§16.5。

**范围** 边页（按 Layout 分页，`ENTRY_16`）；空闲目录的弹出、归还、`CHECKED_OUT` 遗留页的认领；共页 `OWNER_LISTS` 对象的四种原地修改和换页；建边流程的 `page_id` 加锁顺序、页集合变化后的重试、端点复查；`graph_edge_locate`、`graph_get_edge`、`graph_adj_open`/`fetch`/`close` 的 `NO_ADJACENCY` 与 `PACKED` 路径。Cypher：`MATCH (a...),(b...) CREATE (a)-[:T {...}]->(b)`；一跳 `MATCH (a)-[r:T]->(b)`、`<-`、无向；边属性返回。

**产出接口**
- `status_t graph_edge_locate(...)`、`status_t graph_get_edge(...)`（签名同规格 §21）
- `status_t graph_create_edge(knl_session_t *session, graph_handle_t *handle, const graph_edge_insert_t *req, graph_eid_t *eid);`
- `status_t graph_adj_resolve(...)`、`graph_adj_open`、`graph_adj_fetch`、`graph_adj_close`（签名同规格 §21）

**测试** 单测：四档空闲桶的划分、同一逻辑页最多出现在一个桶、共页对象原地覆盖/延伸/搬到空闲区/缩短、换页后旧槽可读。回归：建边后两个方向都能扩展到对端；跨分区边的六条损坏校验规则；端点不存在报错；A→B 与 B→A 并发不死锁；建边事务回滚后三处都消失。崩溃恢复：建边提交前后各杀一次，规范边、OUT、IN 三者同有或同无。

**验收** 测试通过；每个顶点每类不超过 32 条边的图可完整读写。

**风险** 一条边同时改四到六张页，Latch 顺序、Redo 原子单元和重试路径是并发缺陷最集中的地方。

### M6 独占目录、邻接数据页、形态切换

**规格** §10.3 的独占部分、§10.4、§11.3 的页面结构、§16.2 的各 Mode 解析。

**范围** `PACKED → EXTERNAL` 的单事务晋升；独占目录链、`DIR_ENTRY`、`TYPE_LIST`；小列表改挂邻接数据页；邻接数据页 Side Slot、`live_count`、拆页、`next_page` 链；`directory_version` 规则；`DIRECT` 的读路径（自动切换不产生它，但读到要能解析）；`SUPERNODE_SHARDED` 和 `MIGRATING` 在读路径上报明确的不支持，留给 M9。顺序数组的数据结构和无排序键路径在这里落地，有排序键的插入留到 M7。

**测试** 单测：对象种类 0 和 6–15 拒绝、共页只接受 `OWNER_LISTS`、`root_locator` 与对象种类不一致判损坏、`object_count` 与 `live_object_count`。回归：第 33 条同类边触发晋升，晋升前开始的查询读到旧对象，之后的读到新结构；晋升事务回滚后顶点槽恢复；同方向第二种边类型；一个顶点 5000 条边跨多张数据页并完整扫出。崩溃恢复覆盖晋升和拆页。

**验收** 测试通过；度数到数万的顶点可读写，结果与插入集合一致。

**风险** 晋升期间旧快照的可见性完全依赖顶点槽和目录项的 CR，是 M4 的 CR 实现第一次被结构性修改检验。

### M7 Inline 属性与邻接过滤

**规格** §8.1 的顶点 Inline、§11.2–§11.8、§17.2、§17.4 的 STORAGE 子句、§16.2 的回读队列。

**范围** `INLINE_INT8`…`INLINE_FP64`、`INLINE_TIME32`/`INLINE_TIME64` 的编解码；两位状态 `00`/`01`/`10`；`OVERFLOW = REJECT | WARNING`；`HASH32_VERIFY`；表达式规范化和确定性检查；`SYS_GRAPH_INLINE_PROJ` 落表；`ENTRY_24`、`ENTRY_32`；`SORT BY` 与顺序数组的有序插入、按键提前停止；更新属性时同步规范值和各副本；执行器把谓词下推到邻接项，状态 `10` 的项按 EID 批量回读。

**测试** 规格 §23 中 Inline 相关的全部条目：边界、时区、不可变 Base、`REJECT` 的原子回滚、`WARNING` 的逐项回读、Hash 碰撞后的原值验证、降序链从链头越界即停、更新排序键不改 EID、过滤不读取未命中的规范边槽（用页访问计数验证）。

**验收** 测试通过；规格 §17.4 的 `CLICKED` 例子原样建成，三档宽度分别为 56B、`ENTRY_32`、`ENTRY_24`。

**风险** 表达式规范化匹配做得过宽会用错投影，结果直接错；先只接受直接属性和完全相同的表达式，其余回读规范值。

### M8 删除、回收、多 Label

**规格** §8.2 和 §9 的安全回收与 `RETIRED`、§15、§16.6、§7.6 的 `RD_GRAPH_DELETE_MARK`、`RD_GRAPH_RECLAIM_SLOT`。

**范围** 删边三处原子标记和计数维护；`PACKED` 删光回到 `NO_ADJACENCY`；删顶点 `RESTRICT` 与 `DETACH DELETE`，以及它与并发建边的配合顺序；后台安全回收（提交、旧快照结束、Undo 不再需要）；generation 递增与 `UINT16_MAX` 退休；`SET n:Label`、`REMOVE n:Label`、外部 Label Set 的指纹查找与逐成员比较、Label 倒排维护；`SET n.prop = ...`。顶点段高水位以下的回收按规格属于第二期，不做。

**测试** 规格 §23 中删除、回收、并发建边与删顶点、多 Label 的全部条目。

**验收** 测试通过；反复建删同一批对象后段不无限增长（边段和邻接目录段）。

**风险** 回收时机判断错误会让旧快照读到被复用的槽；回收条件统一封装成一个函数并单独测试。

### M9 超级节点分片与在线迁移

**规格** §10.3 的 `SHARD_ARRAY` 和 `MIGRATION`、§10.4 的分片触发、§14、§17.5。

**范围** `ALTER EDGE TYPE ... SET SUPER NODE POLICY`；`HASH(neighbor_vid)` 分片（第一期只做这一种，其余策略 DDL 报不支持）；迁移九步：开始、双写、`COPIED`、后台复制、等待最小快照 SCN、收尾、切换、回收；重启后重新登记；按分片裁剪和并行扫描。

**测试** 规格 §23「分片和重分片」一条里的全部断言；把 `PROMOTE_AT_DEGREE` 调到很小的值，在迁移各阶段并发读写并杀进程。

**验收** 测试通过；迁移期间和切换前后的查询结果始终等于已提交边的集合，不漏不重。

**风险** 本计划中并发正确性最难的一块，后台任务、双写和快照边界三者交织。它不在 LDBC 必经路径上，建议在 M12 之后做。

### M10 Cypher 读查询（规格第一期范围）

**规格** §16.2–§16.4、§17.6、§21 的 `graph_expand`。

**范围** 多模式 `MATCH`；Label、顶点属性、边属性过滤；指定边类型的 `*1..6` 变长路径；`WHERE`、`RETURN`、聚合、`DISTINCT`、`ORDER BY`、`SKIP`/`LIMIT`；`id()`、`coalesce`、`toInteger`；`EXPLAIN` 显示图算子；Frontier 去重和按 Virtual Partition 分桶；按 Label 的全图扫描走倒排；图算子输出接到现有的排序、聚合、Limit 算子。

**产出接口** `status_t graph_expand(graph_handle_t *handle, const graph_expand_req_t *request, graph_expand_result_t *result);`，计划节点 `PLAN_NODE_GRAPH_SCAN`、`PLAN_NODE_GRAPH_EXPAND`、`PLAN_NODE_GRAPH_PATH`。

**测试** og_regress 用小图覆盖每种子句；规格 §2.3 的三条代表性查询中不依赖向量的两条；同一查询 SCN 下多跳可见性；`EXPLAIN` 输出固定。

**验收** 回归通过；IS1、IS3、IS4、IS5、IC2、IC8 这几条不需要 M11 扩展的用例先与 golden 比对一致。

**风险** Cypher 的 NULL、类型比较和排序语义与 oGRAC 现有 SQL 表达式不完全相同，复用表达式求值时要逐项核对。

### M11 LDBC 所需的 Cypher 扩展（超出规格 §17.6）

**范围** `WITH` 管道（含中间的聚合、`ORDER BY`、`LIMIT`）；`OPTIONAL MATCH`；`UNWIND`；`collect`、`head`、`size`、`CASE`；列表类型、列表下标、列表推导、模式推导、`reduce`；模式谓词；`*0..`、`*` 无上界变长路径（按边去重，防环）和并列边类型 `[:A|B*0..]`；`shortestPath`、`allShortestPaths`（双向 BFS）；`nodes()`、`relationships()`、`length()`、`startNode()`、`endNode()`；时间函数 `datetime({epochMillis: ...})` 及 `.month`、`.day`；一条 `CREATE` 同时建顶点和边、顶点带多个 Label；多值属性拆分（D6）；同名边类型的多端点解析（D4）。范围以规格 §17.6 为准。

**测试** 每个特性一组 og_regress 用例，期望值用手工可验证的小图。

**验收** 回归通过；官方 21 条读查询的文本全部能解析、绑定并生成计划。

**风险** 这是 SQL 层工作量最大的一块，列表和路径是执行器里的新值类型，侵入表达式求值和结果集编码。若决定收窄范围，退路是按 D2 改写部分查询，但最短路径无法回避。

### M12 LDBC SNB Interactive 端到端

**范围**
- [ ] 核对更新流中新增消息 id 与已有 post/comment id 是否重叠，确认 D5。
- [ ] `pkg/test/ldbc_snb/schema.sql`：七个顶点类型、七个 Label、全部边类型。
- [ ] 装载器：读 `vanilla/static`、`vanilla/dynamic` 的 CSV，经 `ogconn` 批量执行参数化 `CREATE`。
- [ ] runner：对每条查询的每组替换参数执行并与 golden 比对；按 `update_streams` 的顺序执行 INS1–INS8（6920 条），之后再跑一遍读查询与第二时点的 golden 比对。
- [ ] 输出报告：每条查询的执行数、可比数、一致数；不一致时打印首个差异行。
- [ ] 装载和更新完成后重启实例，再跑一遍读查询。
- [ ] 可选：接入官方 Java driver 的校验模式。

**验收** 29 类操作全部经 `ogracd` 执行；21 条读查询在两个时点、全部参数上与 golden 一致率 100%；重启后结果不变；装载后的顶点数、各类边数与 CSV 行数相等。

**风险** 这里才第一次暴露存储与查询的组合缺陷，预期要回到 M4–M11 修问题。golden 自身的错误会表现为「我们错了」，所以 M0 要求两套参考一致。

### M13 集群：一写多读

**规格** §4、§5、§7.2 的 Guard 与 DRC 资源、§16.3 的远程 Frontier、§19 中第一期保留的路由字段。

**范围** 图页接入 DCS/DRC 的页面传输和跨节点 CR；Mapping Guard 改为 DRC 资源并做翻译缓存失效确认；`SYS_GRAPH_PLACEMENT` 路由和 Preferred Instance；只读节点上的查询；批量预取；图 DDL 的字典缓存失效广播；非写节点上的写入报明确错误。Placement 在线迁移、多写、`TRANSACTION`/`EVENTUAL` 的完善属于第二期。

**测试** 双节点：写节点写入后读节点按语句 SCN 读到；读节点长查询期间写节点做晋升和拆页，读结果保持快照一致；写节点故障切换后恢复完整。

**验收** 双节点上 M12 的读查询在读节点执行，与 golden 一致。

**风险** 需要可用的双节点环境；DRC 新资源类型侵入 `pkg/src/cluster/dtc_drc.*`，要与现有页面和锁资源的恢复流程一起验证。

### M14 运维与硬化

**规格** §7.2 的整 Extent 搬迁与 ABR、§7.3 的兼容矩阵、§21 的 ogbox、§23 全部剩余条目。

**范围** `ogbox` 转储每种图页并做规格列出的一致性校验；`cminer` 打印图 Redo；ABR 写回前的图身份校验；整 Extent 搬迁；Epoch 回绕前的静默或退休；滚动升级的版本门禁；Graph 段和页的系统视图；把规格 §23 的测试清单逐条对到具体测试并补齐。

**验收** 规格 §23 每一条都能指到一个通过的测试，或有书面的「第二期」标注；人为损坏每种页的关键字段后，读取、`ogbox` 校验和 ABR 都拒绝。

## 6. LDBC 用例与里程碑对应

| 用例 | 最早可通过的里程碑 | 依赖的扩展 |
|---|---|---|
| IS1、IS3、IS4、IS5、IC2、IC8 | M10 | 无 |
| IS2 | M11 | `WITH`、`*0..` |
| IS6 | M11 | `*0..` |
| IS7 | M11 | `OPTIONAL MATCH`、`CASE` |
| IC3、IC4、IC5、IC6、IC7、IC9、IC11 | M11 | `WITH`、`collect`、`UNWIND`、`CASE`、变长路径、模式谓词 |
| IC12 | M11 | 并列边类型的 `*0..`、`collect` |
| IC10 | M11 | `OPTIONAL MATCH`、带模式谓词的列表推导、时间函数 |
| IC1、IC13 | M11 | `shortestPath` |
| IC14 | M11 | `allShortestPaths`、`reduce`、模式推导 |
| INS2、INS3、INS5、INS8 | M5 | 无（`MATCH` 两个端点后 `CREATE` 一条边） |
| INS1、INS4、INS6、INS7 | M11 | `UNWIND`、`WITH`、列表下标、一条 `CREATE` 同时建顶点和边 |
| 全部 29 类对照 golden | M12 | — |

表中依据是官方 `cypher/queries/` 的原文。

## 7. 规格覆盖自查

| 规格章节 | 落在 |
|---|---|
| §4 一致性（第一期部分） | M4（语句级 CR）、M13 |
| §5 分区、DRC | M3（分区到 Segment）、M13 |
| §6 标识 | 已有 `knl_graph_id`、M4（External ID、Namespace） |
| §7.1–§7.5 | M1、M3 |
| §7.6 Redo/Undo | M3–M9 各自的记录，M14 收口 |
| §8 顶点 | M1、M4；§8.2 高水位以下回收为第二期；§8.3 Inline Edge 第一期不启用 |
| §9、§9.1 | M5 |
| §10 | M5、M6、M9 |
| §11 | M6（数据页）、M7 |
| §12 | 只是取舍说明，无实现项 |
| §13 属性页 | M2（建表）、M4（读写） |
| §14 超级节点 | M9 |
| §15 多 Label | M2（Catalog）、M4（类型 Label）、M8（SET/REMOVE、外部集合） |
| §16 | M4–M8、M10 |
| §17.1–§17.5、§17.7 | M2、M7、M9 |
| §17.6 | M10；超出部分 M11 |
| §18 Schema 变更 | §18.1 加冷属性、§18.3 的 `HIDDEN`/`DROPPED` 在 M2；§18.2 在线回填为第二期 |
| §19 分区变更 | 第二期；M2 只建 `SYS_GRAPH_PLACEMENT` |
| §20 向量 | 只保留字段，无实现项 |
| §21 模块与接口 | §3 文件结构 |
| §22 分期 | 第一期全部列项都有里程碑；第二期不在本计划 |
| §23 测试清单 | 各里程碑，M14 逐条对账 |

D2、D4、D6、D7 已写入设计文档第 17、22、24、25、26 节。

## 8. 主要风险

1. **并发与恢复的正确性无法靠功能测试证明。** M3–M9 每个里程碑都要求崩溃恢复脚本和并发用例，M14 再按规格 §23 对账。集群里已有的 SYNC_POINT 注入机制（`pkg/src/cluster/dtc_*.c` 在用）能否用于图的崩溃点，在 M3 的详细计划里确认。
2. **图页 CR 是新代码。** 它决定晋升、换页、迁移期间旧快照读到什么，M4 写错会在 M6、M9 才暴露。
3. **Cypher 前端的规模。** M10 加 M11 接近一个新的查询语言前端，是 LDBC 路径上最大的一块。
4. **golden 的可信度。** 没有官方期望输出，只能靠两套独立实现互证。
5. **规格与实现的回路。** D2、D4、D6、D7 以及 M1 复算容量时发现的任何偏差，都先改规格再写代码。
6. **此前的结论偏乐观。** 之前报告的「用例通过」不是按本文口径得出的，M0 完成之前不应引用那些数字。

## 9. 不在本计划内

规格 §22 的第二期和后续：Placement 在线迁移、多写路由、事务快照与最终一致的完善、Schema 在线回填、顶点段高水位以下的回收、向量起点和边过滤、基于统计的移动计算、分区键重建、自动切图、压缩邻接格式。
