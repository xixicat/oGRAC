# M0 基线与参考答案 Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** 让 `ogracd` 不再链入 LDBC 内存原型，把 ID 测试接进不启动实例的构建目标，并用两套独立实现写出 Interactive v1 的参考答案。

**Architecture:** 原型只是测试参考模型，从 `pkg/src/kernel/graph/` 挪到 `pkg/test/ldbc_snb/ref/`。内核目录只留 `knl_graph_id`。CMake 用 `aux_source_directory(.../graph)`，文件挪走后不再进入 `ogkernel`；Bazel 清单要删对应两行。参考答案仍按设计文档第 26.1 节，两套结果一致才落盘。

**Tech Stack:** C99，现有 CMake 构建树 `/workspace/build`（源码路径与 `/home/regress/ogracKernel` 是同一目录），gcc，`nm`。

设计依据：`docs/superpowers/specs/2026-10-25-distributed-graph-storage-design.md` 第 26.4 节 M0。不改第 26 节已经确认的决定。

## Global Constraints

- 代码留在 `cursor/graph-id-encoding-b39a`，不新开 PR。
- 内核目录不再出现 `snb_` 源文件。
- 原型可以继续用 `malloc` 和 `printf`，因为它已经不在 `pkg/src/kernel/` 下。
- ID 测试目标不链接 `ogkernel`，也不启动数据库实例。

---

### Task 1: 把原型移出内核构建

**Files:**
- Move: `pkg/src/kernel/graph/knl_graph_snb.c` → `pkg/test/ldbc_snb/ref/knl_graph_snb.c`
- Move: `pkg/src/kernel/graph/knl_graph_snb.h` → `pkg/test/ldbc_snb/ref/knl_graph_snb.h`
- Move: `pkg/src/kernel/graph/knl_graph_snb_priv.h` → `pkg/test/ldbc_snb/ref/knl_graph_snb_priv.h`
- Move: `pkg/src/kernel/graph/knl_graph_query.c` → `pkg/test/ldbc_snb/ref/knl_graph_query.c`
- Modify: `pkg/src/kernel/BUILD.bazel`（删掉 `graph/knl_graph_query.c` 和 `graph/knl_graph_snb.c`）
- Modify: `pkg/test/ldbc_snb/run.sh`（改编译路径，改用 `platform/huawei_security/include`，去掉桩头文件）
- Keep: `pkg/src/kernel/graph/knl_graph_id.h`、`knl_graph_id.c`

`pkg/src/kernel/CMakeLists.txt` 的 `aux_source_directory(.../graph)` 不用改。挪走文件后再跑一次 CMake，旧的 `.o` 才会从 `ogkernel` 里消失。

- [x] **Step 1: 移动四个文件，并把文件头里的 IDENTIFICATION 改成新路径**

- [x] **Step 2: 从 Bazel 清单删除两行**

- [x] **Step 3: 独立编译原型，确认还能链接**

Run:

```bash
sh pkg/test/ldbc_snb/run.sh
```

Expected: 进程退出码 0，最后一行是 `ldbc snb interactive cases passed`。这只说明原型还能跑，不是第 26.1 节的「用例通过」。

- [x] **Step 4: 增量重编内核并检查符号**

```bash
cmake -S /home/regress/ogracKernel -B /workspace/build
cmake --build /workspace/build --target ogkernel ogracd -j 4
nm -g --defined-only output/bin/ogracd | grep snb_ || echo 'no snb_ symbols'
```

Expected: `no snb_ symbols`。构建失败时先看是不是旧的 graph 对象还被列进链接，而不是去改设计。

### Task 2: 把 ID 测试接进不启动实例的目标

**Files:**
- Modify: `pkg/test/unit_test/ut/kernel/CMakeLists.txt`
- Modify: `CI/script/Dev_unit_test.sh`
- Existing test: `pkg/test/unit_test/ut/kernel/graph_id_test.c`（已有 `main`，不改断言）

新增可执行文件 `knl_graph_id_test`。它只编译 `graph_id_test.c` 和 `knl_graph_id.c`，包含目录是 `pkg/src/kernel/graph`、`pkg/src/common`、`platform/huawei_security/include`。不链接 `ogkernel`、`ogserver`。

`Dev_unit_test.sh` 在 `knl_test` 之后运行这个二进制。它的 `main` 不读参数，不能给它传 `--gtest_output`。

- [x] **Step 1: 加入 CMake 目标并编译运行**

Expected: 打印 `graph id checks passed`，退出码 0。

### Task 3: 已有 SQL 回归基线

设计要求跑一遍改动前已有的 SQL 回归。命令是仓库 README 里的：

```bash
bash pkg/test/og_regress/do_all_test.sh
```

这次改动只从内核拿掉两个未被其它内核文件引用的源文件。回归结果应与挪文件之前一致。若环境起不来，记录失败点，不把失败说成回归通过。

2026-12-10 15:23（Asia/Shanghai）在这台机器上跑了 `sudo bash pkg/test/og_regress/do_all_test.sh`，耗时 3 分 7 秒，退出码 1。`regress_output/test_result.txt` 是 `Test Result: ERROR`。280 条 `:  OK`，8 条用例失败：`og_resource_manager`、`og_withas`、`bison_parser_1`、`bison_parser_2`、`bison_parser_dcl`、`bison_sys_param_all`、`bison_parser_ddl`、`og_nanvl_remainder_a`。脚本在 `pass_build` 为空时不重新编译，装的是已有的 `oGRAC-DATABASE-OPENEULER2203-64bit` 包，不是本分支刚编出的 `ogracd`。因此这 8 条失败是这台机器上现成安装包的结果，不能算成 M0 挪文件引入的回归，也不能算 M0 验收通过。

同一套安装包上，这 8 条本来就会失败，不是图存储引入的：

- 安装包是 `oGRAC-RUN-OPENEULER2203-64bit.tar.gz`，文件时间 2026-10-28 05:00（UTC）。`output/bin/ogsql` 的 BuildID 与包内 `ogsql` 相同（`8ccc82f3a0fa417902251e2cbf96f522671d50c9`），时间也是 2026-10-28。本分支 2026-12-10 07:02（UTC）编出的 `output/bin/ogracd` 没有被脚本装进去。M0 的内核改动不在这次安装里。
- 包内 `libogcommon.so` 含有 `SQL CONTAINS:` 文本。`ogsql_regular_match_sensitive` 在非调试构建里会把口令语句改写成这段文本。上述 6 条 parser / resource 用例的差异只有这一处替换；期望文件仍是原始 SQL，而且本分支没有改这些用例、期望文件、`cm_util.c` 或 `ogsql`。
- `og_withas` 是包内服务端返回的 `OG-00027`（Stack depth limit exceeded）。`og_nanvl_remainder_a` 是包内服务端打出 `-nan`，期望文件是 `nan`。两处都不是图页代码。
- `git diff master...HEAD` 不涉及这 8 条用例、它们的期望输出、`pkg/src/common/cm_util.c` 和 `pkg/test/og_regress`。

这 8 条留在回归记录里，不改测试，也不改设计。

2026-12-10 15:46（Asia/Shanghai）用本分支当天编出的 `ogracd` 又跑了一次。安装路径 `/home/regress/og_regress/install/bin/ogracd` 的 BuildID 是 `5ee60c7780fbd2134f6511e8f9053d622abad243`，sha256 与 `/workspace/output/bin/ogracd` 相同，不是 2026-10-28 的包。`og_schedule_part1` 79 通过、8 失败，`og_schedule_part2` 201 通过、0 失败，合计 280 通过。失败名字和差异内容与上面 8 条相同，没有新增失败。细节在 `2026-12-10-graph-m1-persistent-layout.md` 的回归记录。

### Task 4: 参考答案

仍按第 26.1 节。第一套用官方 `postgres/queries/` 的 SQL。第二套是 `pkg/test/ldbc_snb/ref/` 里的原型，先补上它现在缺失的结果输出，包括 IC14 的全部最短路。两套一致才写入 `pkg/test/ldbc_snb/golden/`。这一步完成前，M0 不算验收通过，不开始 M1 的生产代码。

- [x] 两套已对照并写入 `pkg/test/ldbc_snb/golden/`。初始 33263 条、更新后 43615 条，一致 76878，差异 0。裁决在 `golden/rulings.txt`。短查询没有官方参数文件，对图里每个人员、每条消息各跑一次。Task 3 的回归已对着本分支 `ogracd` 跑完，结果与既有 8 条失败相同。
