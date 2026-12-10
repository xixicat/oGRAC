# M1 持久化结构与布局 Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** 把规格第 7 节编号 01–28 的持久化结构、七种图页类型，以及按页大小计算槽数和偏移的纯函数放进内核，并用不启动实例的测试锁住大小、偏移和版本拒绝。

**Architecture:** 结构只放在 `pkg/src/upgrade_check/knl_graph_persistent.h`，`#pragma pack(4)`。布局、Identity 版本和 Format Version 注册表是纯函数，放在 `pkg/src/kernel/graph/`，不碰 Buffer、Redo 或会话。页类型枚举加在 `PAGE_TYPE_PUNCH_PAGE` 之后，`PAGE_TYPE_COUNT` 跟着变大。引用这个计数的恢复视图补上新名字，避免按下标读出数组。`pcr_itl_t` 在现有升级检查里已经是 24B，与规格 §7.1 一致，本里程碑不改规格。

**Tech Stack:** C99，gcc，现有 CMake 构建树 `/workspace/build`，`CM_STATIC_ASSERT`，独立可执行文件 `knl_graph_layout_test`（不链接 `ogkernel`）。

设计依据：`docs/superpowers/specs/2026-10-25-distributed-graph-storage-design.md` 第 26.4 节 M1，以及第 7、8、9、10、11 节的结构定义。不改已经确认的设计决定。M0 的 8 条 SQL 失败已记为 2026-10-28 安装包上的既有失败，本里程碑不改那些用例。

## Global Constraints

- 结构字段宽度、ITL 默认容量、8KB 槽数（48B 顶点 164、64B 顶点 123、40B 边 196）和边页 256 槽上限都来自规格，不在实现里另定。
- 编号 11–13 第一期不落盘。头文件只保留规格给出的 16B 前缀，不把变长 `inline_properties[N]` 做成可 `sizeof` 的页面槽。
- 编号 23–25 继续用现有 PCR Heap，不新增行前缀。编号 26 就是 `graph_page_identity_t`。编号 27 和 28 都是运行时 `graph_slot_location_t`。
- 内核目录不使用 `malloc`、`printf`、`strcpy`、`atoll`。
- 代码留在 `cursor/graph-id-encoding-b39a`，推到 PR #3。

## File map

- `pkg/src/upgrade_check/knl_graph_persistent.h`：全部持久化结构和尺寸断言。
- `pkg/src/kernel/graph/knl_graph_layout.h`、`knl_graph_layout.c`：槽布局、位图尾部位、Identity 与 Format Version。
- `pkg/src/kernel/graph/knl_graph_def.h`、`knl_graph_def.c`：`graph_validate_vertex_def`、`graph_validate_edge_def`。
- `pkg/src/kernel/graph/knl_graph_abi_check.c`：只编进 `ogkernel`，断言 `page_head_t` 32B、`page_tail_t` 8B、`pcr_itl_t` 24B，以及页类型数值与布局头里的常量相同。
- `pkg/src/kernel/buffer/knl_page.h`：七个 `PAGE_TYPE_GRAPH_*`，`page_type()` 给出名字。
- `pkg/src/server/srv_view.c`：`rcy_page_names` 补到 `PAGE_TYPE_COUNT`。
- `pkg/src/ogbox/og_miner_desc.c`：新页类型有自己的分支，不再掉进默认的 “unsupported”。
- `pkg/test/unit_test/ut/kernel/graph_layout_test.c`、`CMakeLists.txt`、`CI/script/Dev_unit_test.sh`、`pkg/src/kernel/BUILD.bazel`。

---

### Task 1: 持久化结构

**Files:** `knl_graph_persistent.h`

- [x] 按规格抄结构，并 `CM_STATIC_ASSERT` 每个 `sizeof` 和关键 `offsetof`。
- [x] 顶点槽公共前缀：meta 0、property rowid 16、out 24、in 36、inline 从 48 起。
- [x] 边槽公共前缀：meta 0、src 16、dst 24、property rowid 32、inline 从 40 起。

### Task 2: 布局与版本

**Files:** `knl_graph_layout.*`、`graph_layout_test.c`

公式与规格 §7.1 相同。`itl_capacity` 由调用方传入，测试用顶点页和边页的默认值 8。边页结果大于 256 时截为 256，再按截断后的槽数重算位图和槽区偏移。

页大小只接受 8192、16384、32768。槽宽只接受顶点 48/56/64 和边 40/48/56/64。

预先算好、测试要锁住的槽数：

| 页 | 槽宽 | 原始槽数 | 对外槽数 |
|---|---:|---:|---:|
| 8KB 顶点 | 48 | 164 | 164 |
| 8KB 顶点 | 64 | 123 | 123 |
| 8KB 边 | 40 | 196 | 196 |
| 16KB 顶点 | 48 | 334 | 334 |
| 16KB 顶点 | 64 | 251 | 251 |
| 16KB 边 | 40 | 401 | 256 |
| 32KB 顶点 | 48 | 675 | 675 |
| 32KB 顶点 | 64 | 506 | 506 |
| 32KB 边 | 40 | 809 | 256 |

8KB、48B 顶点、8 个 ITL：`itl_offset` 80，`bitmap_offset` 272，`bitmap_bytes` 21，`slot_area_offset` 296。8KB、40B 边：`itl_offset` 88，`bitmap_offset` 280，`bitmap_bytes` 25，`slot_area_offset` 312。

Identity 只接受 version 1 且 `identity_bytes` 24。Format Version 只注册 V1 的精确 `header_bytes`：Segment Head 60、Extent Map 24、Vertex 24、Edge 32、Adj Dir 36、Adj Data 56、Free Dir 32。version 0、2、255 以及未登记的页类型都拒绝。

- [x] 先写 `graph_layout_test.c`，再写实现，直到 `knl_graph_layout_test` 打印 `graph layout checks passed`。

### Task 3: 顶点定义和边定义

**Files:** `knl_graph_def.*`

`graph_vertex_def_t` 只带图级 `inline_budget`（0、8 或 16）、投影个数和编码宽度。预算为 0 时不允许投影。投影不超过 8 个，编码宽度不超过预算。

`graph_edge_def_t` 带 `EDGE_SLOT_PROFILE`（AUTO、COMPACT、INLINE_8、INLINE_16、INLINE_24）、边编码宽度、OUT/IN 编码宽度和排序字节。AUTO 按 0 / 1–8 / 9–16 / 17–24 选 40 / 48 / 56 / 64。方向负载把 2B 状态位图算进 8B 或 16B：编码值 1–6 用 8B，7–14 用 16B，0 表示没有方向负载。排序字节只有 `0x00`，或 bit7 为 1 且 bits 3–6 为 0、ordinal 落在该方向投影范围内。

- [x] 测试覆盖预算越界、投影超过 8、AUTO 宽度 25、方向编码 15、非法排序字节。

### Task 4: 页类型接入

**Files:** `knl_page.h`、`srv_view.c`、`og_miner_desc.c`、`knl_graph_abi_check.c`、`BUILD.bazel`

新枚举从 22 到 28，`PAGE_TYPE_COUNT` 为 29。备份代码用 `page->type > PAGE_TYPE_COUNT` 判断损坏，因此 22–28 不会被当成坏页，比较本身不用改。`rcy_page_names` 原来没有 PUNCH 这一项，补上 PUNCH 和七个图页名字，长度等于 `PAGE_TYPE_COUNT`。

- [x] 增量编译 `ogkernel`、`ogserver`、`ogbox`，并链接 `ogracd`。
- [x] 运行 `knl_graph_layout_test` 和已有的 `knl_graph_id_test`。两条都打印 passed。
- [x] 现有回归对着本分支 2026-12-10 的 `ogracd` 跑过一次，结果与 2026-10-28 安装包上记下的 8 条既有失败相同，没有新增失败。

### 回归记录

2026-12-10 15:46（Asia/Shanghai）跑完 `sudo bash pkg/test/og_regress/do_all_test.sh`，退出码 1。装进 `/home/regress/og_regress/install/bin/ogracd` 的是本分支当天编出的服务端，不是 2026-10-28 的安装包：BuildID `5ee60c7780fbd2134f6511e8f9053d622abad243`，sha256 `810d8d2068ae0c0e8e23385b800f8171bffc1cc486fa174bcf1be0249d5ba57a`，与 `/workspace/output/bin/ogracd` 一致。该二进制的编译时间是 2026-12-10 15:37（Asia/Shanghai）。

`og_schedule_part1` 79 条通过、8 条失败；`og_schedule_part2` 201 条通过、0 条失败。合计 280 条通过。失败仍是这 8 条，没有别的：`og_resource_manager`、`og_withas`、`bison_parser_1`、`bison_parser_2`、`bison_parser_dcl`、`bison_sys_param_all`、`bison_parser_ddl`、`og_nanvl_remainder_a`。差异内容与上次记录相同：6 条是 `SQL CONTAINS:`，`og_withas` 是 `OG-00027`，`og_nanvl_remainder_a` 是 `-nan` 对 `nan`。这 8 条不改。页类型枚举扩大之后没有多出失败用例。
