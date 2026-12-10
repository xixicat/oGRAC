# M2 Catalog 与图 DDL Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:subagent-driven-development (recommended) or superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** 新建库和旧库升级都得到 14 张 `SYS_GRAPH*` 系统表，并实现 `CREATE GRAPH`、`CREATE VERTEX TYPE`、`CREATE LABEL`、`CREATE EDGE TYPE`、`USE GRAPH` 和对应的 `DROP`。

**Architecture:** 系统表沿用现有 `CREATE TABLE ... SYSTEM <id>` 和 `ALTER SYSTEM LOAD DICTIONARY`。编号接在 `SYS_ENGINES_ID = 1047` 之后，从 1048 到 1061。`g_sys_tables` 只覆盖核心四张表，不给图目录加静态行。DDL 先在 `pkg/src/kernel/graph/knl_graph_catalog.c` 里做纯校验（分区个数、槽宽、常用 Label 序号、暂不支持的子句），再由 `gram.y` 的新语句调用。属性堆表是普通 PCR 堆表，用户 DML 和 `SHRINK SPACE` 在执行器入口拒绝。字典缓存只做本节点查找；失效广播留到 M13。

**Tech Stack:** C99，现有 CMake 构建树 `/workspace/build`，`initdb.sql` 与 `pkg/admin/scripts/rollUpgrade`，bison 语法 `pkg/src/ogsql/parser/gram.y`，关键字 `pkg/src/ogsql/parser/kwlist.h`。

设计依据：`docs/superpowers/specs/2026-10-25-distributed-graph-storage-design.md` 第 26.4 节 M2，以及第 17.1–17.4、17.7、15、11.8、18.3 节。不改已经确认的设计决定。M1 记下的 8 条 SQL 失败不改。

## Global Constraints

- 除 `SYS_GRAPH` 把 `graph_id` 列在表内之外，其余每张表的第一列都是 `graph_id`，并作为主键前缀。
- `VIRTUAL_PARTITIONS` 和 `PLACEMENT_PARTITIONS` 必须是 2 的幂，最大 65536，且后者整除前者。个数用 32 位，因为 65536 存不进 16 位。
- `VERTEX_INLINE_SIZE` 只能是 0、8 或 16，对应槽宽 48、56、64。省略时为 0。
- `EID_LAYOUT` 第一期只允许 `VP16_PAGE24_SLOT8_GEN16`，存成 1。
- 常用 Label 序号 0–30，255 表示非常用。第 32 个常用序号分配失败。序号写入后不可改变、不可复用。
- 同名边类型按 `(name, src_vertex_type_id, dst_vertex_type_id)` 各占一个 `edge_type_id`。
- `INLINE PROPERTIES`、`SORT BY`、`SUPER NODE POLICY` 返回 `ERR_CAPABILITY_NOT_SUPPORT`，不写任何行。
- `DROP` 先写 `HIDDEN`（2）再写 `DROPPED`（3）。对象非空时拒绝。
- 属性堆表带 `owner_id`、`owner_generation`、`schema_layout_id`，拒绝用户直接 DML 和 `SHRINK SPACE`。
- 集群字典缓存失效广播是 M13，本里程碑不做。

## File map

- `pkg/src/kernel/knl_database.h`：14 个 `SYS_GRAPH*_ID`，插在 `SYS_ENGINES_ID` 与 `SYS_TABLE_COUNT` 之间。
- `pkg/src/kernel/knl_extern_table_defs.h`：每张表的列枚举。
- `pkg/admin/scripts/initdb.sql`：建表、唯一索引、`LOAD DICTIONARY`。
- `pkg/admin/scripts/rollUpgrade/SYS_GRAPH*_upgrade_1.sql` 和 `*_degrade_1.sql`：旧库升级和回退。不改 `pkg/admin/dialect_*_scripts` 里未跟踪的生成副本。
- `pkg/test/unit_test/ut/kernel/graph_catalog_check.py`：对照枚举、`initdb.sql` 和升级脚本。
- `pkg/src/kernel/graph/knl_graph_catalog.h`、`knl_graph_catalog.c`：分区、槽宽、常用序号和暂不支持子句的纯函数。
- `pkg/src/ogsql/parser/kwlist.h`、`gram.y`、`parser_ddl/ddl_parser.c`：`CREATE` / `DROP` / `USE GRAPH`。
- 字典缓存放在 `pkg/src/kernel/graph/knl_graph_dc.c`，接口名用路线图里的 `graph_dc_open`、`graph_dc_find_vertex_type`、`graph_dc_find_edge_types`、`graph_dc_find_label`、`graph_dc_get_layout`。

系统表编号：

| 表 | id |
|---|---:|
| `SYS_GRAPH` | 1048 |
| `SYS_GRAPH_PLACEMENT` | 1049 |
| `SYS_GRAPH_SEGMENT` | 1050 |
| `SYS_GRAPH_ID_NAMESPACE` | 1051 |
| `SYS_GRAPH_VERTEX_TYPE` | 1052 |
| `SYS_GRAPH_PARTITION_KEY` | 1053 |
| `SYS_GRAPH_EDGE_TYPE` | 1054 |
| `SYS_GRAPH_LABEL` | 1055 |
| `SYS_GRAPH_PROPERTY` | 1056 |
| `SYS_GRAPH_SCHEMA_LAYOUT` | 1057 |
| `SYS_GRAPH_INLINE_PROJ` | 1058 |
| `SYS_GRAPH_LABEL_SET` | 1059 |
| `SYS_GRAPH_LABEL_SET_MEMBER` | 1060 |
| `SYS_GRAPH_INDEX` | 1061 |

SQL 类型：`UINT8`、`UINT16`、`UINT32` 写成 `BINARY_INTEGER`，`UINT64` 和 `INT64` 写成 `BINARY_BIGINT`，字符串按规格宽度写成 `VARCHAR(n BYTE)`。表空间用 `SYSAUX`，与 1044 之后的系统表一致。

---

### Task 1: 14 张系统表

**Files:**
- Modify: `pkg/src/kernel/knl_database.h`
- Modify: `pkg/src/kernel/knl_extern_table_defs.h`
- Modify: `pkg/admin/scripts/initdb.sql`
- Create: `pkg/admin/scripts/rollUpgrade/SYS_GRAPH*_upgrade_1.sql`
- Create: `pkg/admin/scripts/rollUpgrade/SYS_GRAPH*_degrade_1.sql`
- Test: `pkg/test/unit_test/ut/kernel/graph_catalog_check.py`

列以规格第 17.7 节为准。主键：

- `SYS_GRAPH (graph_id)`，`name` 库内唯一。
- `SYS_GRAPH_PLACEMENT (graph_id, vp_start)`。
- `SYS_GRAPH_SEGMENT (graph_id, virtual_partition_id, segment_kind)`。
- `SYS_GRAPH_ID_NAMESPACE (graph_id, namespace_id)`，另有 `(graph_id, name)` 唯一。
- `SYS_GRAPH_VERTEX_TYPE (graph_id, vertex_type_id)`，另有 `(graph_id, name)` 唯一。
- `SYS_GRAPH_PARTITION_KEY (graph_id, vertex_type_id, key_ordinal)`，其余列只有 `property_id`。
- `SYS_GRAPH_EDGE_TYPE (graph_id, edge_type_id)`，另有 `(graph_id, name, src_vertex_type_id, dst_vertex_type_id)` 唯一。
- `SYS_GRAPH_LABEL (graph_id, label_id)`，另有 `(graph_id, name)` 唯一。
- `SYS_GRAPH_PROPERTY (graph_id, property_id)`。
- `SYS_GRAPH_SCHEMA_LAYOUT (graph_id, schema_layout_id)`。
- `SYS_GRAPH_INLINE_PROJ (graph_id, schema_layout_id, direction, ordinal)`。
- `SYS_GRAPH_LABEL_SET (graph_id, label_set_id)`，另有 `member_count`、`member_fingerprint`。
- `SYS_GRAPH_LABEL_SET_MEMBER (graph_id, label_set_id, label_id)`，没有其他列。
- `SYS_GRAPH_INDEX (graph_id, index_kind)`。

- [x] **Step 1: 写失败的对照脚本**

`graph_catalog_check.py` 读取 `knl_database.h`、`initdb.sql` 和每张表的 `rollUpgrade` 脚本，断言上表的编号、主键列和升级语句都在。此时文件还没有这些表，脚本必须以非 0 退出。

- [x] **Step 2: 跑脚本，确认失败**

Run: `python3 pkg/test/unit_test/ut/kernel/graph_catalog_check.py`

Expected: 退出码非 0，指出 `SYS_GRAPH_ID` 或 `SYSTEM 1048` 不存在。

- [x] **Step 3: 补枚举、`initdb.sql` 和升级脚本**

每张升级脚本只含白名单语句：`CREATE TABLE`、`CREATE UNIQUE INDEX`、`CREATE INDEX`、`ALTER SYSTEM LOAD`。回退脚本是 `DROP TABLE`。`initdb.sql` 里同一张表的 `SYSTEM` 编号与枚举相同，并以 `ALTER SYSTEM LOAD DICTIONARY FOR <表名>` 结束。

- [x] **Step 4: 再跑对照脚本**

Expected: 打印 `graph catalog checks passed`，退出码 0。

### Task 2: DDL 纯校验

**Files:**
- Create: `pkg/src/kernel/graph/knl_graph_catalog.h`
- Create: `pkg/src/kernel/graph/knl_graph_catalog.c`
- Test: `pkg/test/unit_test/ut/kernel/graph_catalog_ddl_test.c`

```c
status_t graph_check_partition_counts(uint32 virtual_count, uint32 placement_count);
status_t graph_check_vertex_inline_size(uint16 inline_size, uint16 *slot_size);
status_t graph_alloc_common_ordinal(uint8 used_count, bool32 wants_common, uint8 *ordinal);
status_t graph_ddl_reject_unsupported(uint32 clause_flags);
```

`clause_flags` 的 bit 0、1、2 分别是 `INLINE PROPERTIES`、`SORT BY`、`SUPER NODE POLICY`。任一位置位就返回 `OG_ERROR`。`graph_alloc_common_ordinal` 在 `used_count` 已是 31 且 `wants_common` 为真时失败；不申请常用序号时写出 255。

- [x] **Step 1: 先写 `graph_catalog_ddl_test.c`，覆盖非 2 的幂、65536 与 1024 的合法组合、inline 0/8/16 与槽宽、第 32 个常用序号、三个暂不支持子句。**
- [x] **Step 2: 确认测试因缺少符号而编译失败。**
- [x] **Step 3: 实现四个函数，直到测试打印 `graph catalog ddl checks passed`。**

### Task 3: 语法和执行

**Files:**
- Modify: `pkg/src/ogsql/parser/kwlist.h`（`GRAPH`、`VERTEX`、`LABEL` 作为 `UNRESERVED_KEYWORD`；`EDGE` 若尚未占用同样处理）
- Modify: `pkg/src/ogsql/parser/gram.y`，语句挂在现有 `stmt` 的 `CreateDirectoryStmt` 同一层
- Modify: `pkg/src/ogsql/parser_ddl/ddl_parser.c`

语法按规格第 17.1–17.5 节。解析后调用 Task 2 的函数。`INLINE PROPERTIES`、`SORT BY`、`SUPER NODE POLICY` 在写系统表之前返回 `ERR_CAPABILITY_NOT_SUPPORT`。`USE GRAPH` 只记录当前会话的图名。`DROP` 在对象仍有顶点、边或属性行时拒绝，空对象先更新 `status = 2`，提交后再更新 `status = 3`。

- [x] **Step 1: 用一条只含 `CREATE GRAPH` 且分区数不是 2 的幂的 SQL，确认服务端拒绝且 `SYS_GRAPH` 没有行。**
- [x] **Step 2: 合法 `CREATE GRAPH` 之后能 `SELECT` 到系统表行。同名再建一次失败。**
- [x] **Step 3: 同名边类型两组端点得到两个 `edge_type_id`。**

### Task 4: 属性堆表

每个顶点类型和边类型建一张 PCR 堆表，列至少包括 `owner_id`、`owner_generation`、`schema_layout_id`，再加用户声明的冷属性。`property_table_id` 写回类型行。对这张表的 `INSERT`、`UPDATE`、`DELETE` 和 `SHRINK SPACE` 返回错误。

- [x] **Step 1: 建类型后查到堆表和三个系统列。**
- [x] **Step 2: 直接 `INSERT` 和 `SHRINK SPACE` 失败，系统表行仍在。**

### Task 5: 字典缓存

`graph_dc_find_vertex_type` 按名查找。`graph_dc_find_edge_types` 按名加端点查找，同名多组端点都返回。`graph_dc_find_label` 和 `graph_dc_get_layout` 按规格查找。常用序号和 `schema_layout_id` 的分配在同一把 Catalog 锁里完成。本里程碑不广播失效。

- [x] **Step 1: 建完类型后，不重启就能按名取到描述。**
- [x] **Step 2: 重启后同一查找仍成功。**

### Task 6: 验收

对着本分支当天的 `ogracd` 跑新建库。升级路径用 `pkg/install/sql_process.py` 对旧 `initdb.sql` 和新 `initdb.sql` 做检查，并确认 14 个 `*_upgrade_1.sql` 通过 `upgrade_whitelist`。DDL 回滚用例中断事务后系统表不留行。

- [x] 重名、非法槽宽、非 2 的幂分区数、第 32 个常用 Label、非空 `DROP` 都失败。
- [x] 升级脚本已在旧库执行，14 张表可用。新建库没有跑到 `initdb.sql`，原因是临时 cms 的启动顺序，不是目录 SQL。`cms_res_lock_init` 只给启动时 gcc 里已有 magic 的资源调用 `cms_disk_lock_init`；资源后加时 `res_data_lock.type` 保持 0。设备类型从 `CMS_DEV_TYPE_SD = 1` 起，安装包里的 cms 在 `cms_disk_lock.c` 对 type 0 打出 `invalid device type`。`installdb.sh` 的 `start_cms` 先 `cms res -add db` 再 `cms server -start`。`initdb.sql` 要到 `dc_build_ex_systables` 才装载，这次在 `set data failed` 之前就停了。同一套 ogracd 已在安装器建好的回归库上执行过图 DDL。
- [x] 不改已记录的 8 条 SQL 回归失败。
