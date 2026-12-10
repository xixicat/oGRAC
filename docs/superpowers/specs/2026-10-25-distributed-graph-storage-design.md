# oGRAC 分布式属性图存储设计

状态：待总体确认（含第 26 节第一期实施计划）
日期：2026-10-25
范围：广告与搜索场景的分布式属性图，第一期架构、持久化设计与实施顺序

本文汇总已讨论并确认的设计思路、数据结构、用户接口、适用场景和选择原因。第 26 节是第一期实施计划。确认本文后按该节编码。

## 1. 阅读方式

本文按以下顺序组织：

1. 业务场景和设计目标。
2. 总体架构及选择原因。
3. 集群一致性、分区和远程访问。
4. 编号化的数据结构和字段用途。
5. 复杂查询如何使用这些结构完成遍历。
6. 用户接口、Schema 变更和分区变更。
7. 模块落点、分期范围、第一期实施计划和待确认清单。

文中的编号 `01`–`28` 与数据结构关系图一致，后续评审可直接引用编号。

## 2. 业务场景

### 2.1 规模与延迟

| 项目 | 目标 |
|---|---|
| 第一期规模 | 十亿级顶点、百亿级边 |
| 后续规模 | 百亿级顶点 |
| 查询构成 | 1–2 跳占 60%–70%，3–6 跳占 30%–40% |
| 延迟 | P99 小于 30 ms |
| 超级节点 | 单点邻居可能超过 100 万 |
| 读一致性 | 事务快照、语句级强一致、最终一致均可配置，默认语句级强一致 |
| 写入阶段 | 第一期一写多读，架构预留分区亲和的多写多读 |
| 后续能力 | 向量召回图起点，以及按向量条件过滤边 |

### 2.2 典型业务图

广告搜索场景同时包含用户行为、广告关系和员工权限：

```text
顶点：
User:Person:Employee:Manager
Campaign
Advertisement
Query
Interest
Department

边：
(User)-[:SEARCHED]->(Query)
(User)-[:CLICKED]->(Advertisement)
(User)-[:INTERESTED_IN]->(Interest)
(Employee)-[:BELONGS_TO]->(Department)
(Manager)-[:MANAGES]->(Campaign)
(Advertisement)-[:BELONGS_TO]->(Campaign)
(Advertisement)-[:TARGETS]->(Interest)
(Advertisement)-[:SIMILAR]->(Advertisement)
```

一个用户顶点的类型是 `User`。`Person`、`Employee`、`Manager` 是挂在这个类型上的 Label。查询里类型名和 Label 都写在冒号后面，所以一个用户可以同时匹配 `User`、`Person`、`Employee`、`Manager`。

边属性过滤是核心路径，例如点击时间、权重、状态、相似分和有效期。完整 JSON、审计信息和向量本体属于冷属性。

### 2.3 三条代表性查询

#### 低度关系与时间有效性

```cypher
MATCH (u:User:Employee:Manager {external_id: $user_id})
      -[m:MANAGES]->(c:Campaign)
WHERE m.status = 1
  AND m.valid_from <= $now
  AND (m.valid_to IS NULL OR m.valid_to > $now)
RETURN id(c)
```

这类查询度数低、过滤字段固定，适合从顶点快速进入指定 Edge Type。

#### 向量召回起点

```cypher
CALL graph.vector.query(
    'ad_graph', 'Advertisement', 'embedding', $query_vector, 500
)
YIELD vid, distance
WHERE distance < 0.25
RETURN vid, distance
```

向量索引返回 VID，再按虚拟分区分桶并批量读取顶点页。

#### 短历史过滤加有限深度扩展

```cypher
MATCH (u:User {external_id: $user_id})
      -[click:CLICKED]->(seed:Advertisement)
WHERE click.timestamp >= $seven_days_ago
  AND click.status = 1
  AND click.weight >= 0.6

MATCH path =
      (seed)-[similar:SIMILAR*1..3]->(candidate:Advertisement)
WHERE ALL(e IN relationships(path) WHERE e.score >= 0.75)
  AND id(candidate) IN $vector_candidate_vids
RETURN candidate,
       MAX(click.weight) AS click_score,
       MIN(length(path)) AS graph_distance
ORDER BY click_score DESC, graph_distance
LIMIT 100
```

这条查询同时覆盖属性过滤、1–3 跳扩展、跨分区 Frontier 和最终少量属性读取，是存储与执行设计的主要验证场景。

## 3. 总体架构

### 3.1 选择的路线

采用“原生图访问方法 + oGRAC 一致性底座”：

```text
OpenCypher 前端
    → 图优化器与执行器
    → 图访问方法
    → oGRAC Buffer、PCR MVCC、Redo/Undo、DTC/DRC/DCS、Extent
    → 共享存储
```

复用：

- 页面头尾、校验和、Buffer Pool；
- PCR ITL、Undo、Redo、恢复；
- Extent 和表空间分配；
- DTC 页面传输、DRC 锁目录、DCS 本地可用性判断；
- 会话、事务、SCN 和网络协议。

新增：

- 固定槽顶点页和规范边页；
- 按 Edge Type 组织的邻接目录与邻接页；
- Label Set、ID Map、图分区 Catalog；
- `GraphScan`、`GraphExpand`、`PathExpand` 和图优化器；
- 后续 `VectorSeed`、`EdgeVectorFilter`。

### 3.2 选择原因

关系表映射可以最快接入 SQL，但每一跳都退化成索引探测和 Join。百亿边和 30 ms P99 下，重复 B-tree 探测与远程页访问难以稳定控制。

独立图事务引擎可以定制页面格式，但需要重新实现 MVCC、日志、恢复、集群锁和故障处理，第一期风险过高。

混合方案把性能关键的邻接布局做成原生页面，把正确性继续交给 oGRAC。图页通过现有 `buf_enter_page()` 和 `dtc_read_page()` 访问，DRC 自动管理页面 Owner。

### 3.3 分层边界

| 层 | 职责 |
|---|---|
| OpenCypher | 查询语言、模式匹配、路径和返回结果 |
| 图 DDL | 图、Label、Edge Type、内嵌属性、分区和超级节点策略 |
| 优化器 | 起点选择、Expand 顺序、本地执行或移动计算、批量大小 |
| 执行器 | Frontier 去重、分层扩展、过滤、聚合和限流 |
| 图访问方法 | VID/EID 定位、邻接读取、属性解码、布局迁移 |
| oGRAC Kernel | 页面锁、事务、日志、恢复、集群一致性 |
| 共享存储 | 所有计算节点读写同一份页面和日志 |

## 4. 一致性与多写

### 4.1 三种读模式

| 模式 | 语义 | 实现方向 |
|---|---|---|
| `STATEMENT` | 查询开始前已提交的数据对该语句可见，默认 | 使用查询 SCN，必要时构造 CR |
| `TRANSACTION` | 整个事务使用同一个快照 SCN | 所有跳使用事务 SCN 和 CR |
| `EVENTUAL` | 同一语句仍使用一个快照 SCN，但这个 SCN 可以落后于集群最新 SCN | 使用本节点已经应用的关闭 SCN |

一次图遍历中的所有页面使用同一个查询 SCN。`STATEMENT` 和 `TRANSACTION` 取集群已经提交的 SCN。`EVENTUAL` 不改成每页各读各的缓存版本，否则一次多跳遍历会把不同时刻的边拼在一起。

`EVENTUAL` 采用和 CockroachDB follower read、Oracle Active Data Guard 只读快照相同的做法：选择本节点本地已关闭、已应用的 SCN，整条语句都按这个 SCN 构造 CR。Neo4j Causal Cluster 的 READ_REPLICA 也是读一个可能落后的已提交点，而不是读未提交页面。Cassandra 的 ONE 会把不同副本上的不同写入拼进同一次读，图遍历不采用这种语义。

本会话若刚提交过写入，`EVENTUAL` 至少提升到该提交 SCN，保证读到自己的写。`current_scn - local_scn` 超过 Catalog 中的 `max_staleness_scn` 时，本次语句改为向写节点取 `STATEMENT` 快照。允许落后多少由基准测试决定，语句内部只有一个 SCN 这条规则不变。

### 4.2 第一期一写多读

所有图分区的 `preferred_instance` 指向同一个写节点：

- 写请求路由到该节点；
- 其他节点通过 DRC S 副本或 CR 页面读取；
- 写节点持有相关页面的 X Owner 时，普通读写不再访问远程 DRC Master。

### 4.3 多写预留

多写按图分区并行，页面仍保持单一 X Owner：

```text
节点 0：Placement Partition A
节点 1：Placement Partition B
节点 2：Placement Partition C
```

不同节点写不同页面集合。DRC 仍拒绝两个节点同时持有同一页的 X 权限。跨分区边和同分区边使用同一条加锁规则：数据页按物理 `page_id` 升序获取 X Latch，规则见第 16.5 节。分区号不参与排序，否则 A→B 与 B→A 仍会交叉等待。

跨分区原子提交继续使用 oGRAC 事务、Undo 和 Redo。第一期不引入新的分布式提交协议。

## 5. 分区、DRC 与远程访问

### 5.1 五个概念

| 概念 | 作用 | 是否编码进 VID |
|---|---|---|
| Virtual Partition | 稳定的数据桶，用于定位 Segment | 是，16 bit |
| Placement Partition | 一组 Virtual Partition 的调度和迁移单位 | 否 |
| Preferred Instance | 当前建议执行和缓存的计算节点 | 否 |
| DRC Partition | 按 `page_id` 哈希管理锁目录 | 否 |
| Page Owner | 当前持有页面 S 或 X 状态的节点 | 否 |

定位链路：

```text
VID
 → Virtual Partition
 → Segment Extent Map
 → page_id
 → DRC Partition
 → Page Owner
```

DRC Master 管理资源目录，不表示页面数据位于该节点。当前节点已有满足锁模式的本地页时，读写直接访问本地 Buffer：

- 有效 S 或 X：本地读；
- 有效 X：本地写；
- 仅有 S 且需要写：向 Master 申请升级并失效其他副本；
- 本地无有效页或 SCN 不满足：通过 DRC 定位 Owner 或构造 CR。

### 5.2 图分区的价值

图分区解决数据共置、查询路由、写入亲和和在线迁移。它让 VID 自带稳定数据桶，遍历时无需查询全局目录即可知道 Segment 和首选节点。

同一图分区的页面可以分散到多个 DRC Partition。这样可以分散 DRC Master 压力。查询本地性依赖 Page Owner 和 Preferred Instance，而不是把所有页面强行映射到同一个 DRC Partition。

### 5.3 远程访问控制

远程访问存在，但按页和按层批量处理：

```text
Frontier
 → 按 Virtual Partition 分桶
 → VID 与 page_id 去重
 → 少量远程页：批量 DCS Prefetch
 → 大量跨分区 Frontier：把计算发送到目标 Preferred Instance
 → 每层每个分区一次批量交换
```

目标是把网络复杂度从“每条边一次请求”降为“每一跳每个相关分区一次批量交换”。

### 5.4 分区键

分区键在创建顶点时计算：

```text
virtual_partition_id =
    hash(graph_id, partition_key) mapped into virtual partition space
```

分区键要求稳定、分散，并尽量让高频关联对象共置。动态 Label 和会修改的属性不作为分区键。

广告场景可以按租户、广告主、地域或稳定业务主键组合分区。具体键和分区数量通过边切割率测试确定，编码容量预留 65536 个 Virtual Partition。

Virtual Partition 一旦写入 VID 就不再改变，因此不能使用会随节点数变化的一致性哈希。业界固定槽位的做法是 Redis Cluster 的 16384 个 hash slot，以及 NebulaGraph 的 `hash(vid) % partition`：逻辑分区数量固定，迁移的是分区到机器的归属。CockroachDB 和 TiKV 则把连续 key range 作为搬迁单位。图这里把两者合成连续区间：

```text
vps_per_placement = virtual_partition_count / placement_partition_count
placement_id      = virtual_partition_id / vps_per_placement
```

两个数量在创建图时都取 2 的幂，除法是移位。默认 65536 个 Virtual Partition、1024 个 Placement 时，每个 Placement 连续覆盖 64 个 Virtual Partition。`SYS_GRAPH_PLACEMENT` 保存区间 `[vp_start, vp_end]`、Preferred Instance、`route_epoch` 和 `ONLINE/MIGRATING`，不为每个 Virtual Partition 存一行。在线平衡按整个区间搬迁，和 Redis 搬 slot 范围、CockroachDB 搬 range 一样；VID 里的 Virtual Partition 不变。

## 6. 标识体系

### 6.1 VID 与 EID

VID 使用以下 64-bit 布局：

```text
+-----------------------+------------------------+--------------------+
| virtual_partition_id  | local_sequence         | generation         |
| 16 bit                | 32 bit                 | 16 bit             |
+-----------------------+------------------------+--------------------+
```

选择 `u64` 是因为 `u32` 约 42.9 亿的上限不能覆盖百亿级顶点。

| 字段 | 用途 | 选择原因 |
|---|---|---|
| `virtual_partition_id` | 稳定数据桶 | 节点和 DRC Master 会变化，不能编码进永久 ID |
| `local_sequence` | 分区内固定槽号 | 通过除法和取模 O(1) 得到逻辑页和槽 |
| `generation` | 槽重用代次 | 防止删除后的旧边指向新对象 |

16 bit generation 提供 65536 次代次，适合广告数据的增删。代次回绕后该槽退休。generation 不替代 SCN 或 MVCC。

单分区 32 bit sequence 约支持 42.9 亿槽。百亿总体规模由多个 Virtual Partition 共同承载。

边默认属于源顶点的 Virtual Partition，使出边记录与源顶点共置。

EID 同样使用 64 bit，但中间 32 bit 是物理无关的 Edge Location：

```text
+-----------------------+------------------------+----------+--------------------+
| virtual_partition_id  | logical_page_no        | slot_id  | generation         |
| 16 bit                | 24 bit                 | 8 bit    | 16 bit             |
+-----------------------+------------------------+----------+--------------------+
```

`logical_page_no` 定位 Virtual Partition 的 Edge Segment 中的逻辑页，`slot_id` 定位该页中的固定槽。8KB 页面中最小 Canonical Edge Slot 是 40B，单页自然不超过 256 个槽。数据库页可以是 8KB、16KB 或 32KB，更大页面也必须把 `slots_per_page` 限制为 256，剩余空间留空，因此 8-bit `slot_id` 足够。

```c
typedef uint64 graph_vid_t; /* 16+32+16，见上文布局 */
typedef uint64 graph_eid_t; /* 16+24+8+16，见上文布局 */
```

24-bit `logical_page_no` 可表示 16,777,216 个 Edge Page，即每个 Virtual Partition 约 128GiB 的原始页面地址空间。扣除页头、PCR ITL 和分配 Bitmap 后，按 40B–64B Slot 估算，单个 Virtual Partition 可保存约 17 亿–31 亿条 Canonical Edge。百亿条边即使只使用 1,024 个 Virtual Partition，平均每分区也只有约 977 万条边，第一期余量充足。

不从 generation 借位扩大页号。generation 用于阻止 Slot 复用后的陈旧 EID 命中新边，缩短为 8 bit 或 12 bit 会显著增加高频增删场景的回绕风险。Catalog 预留 `eid_layout_version`；若未来明确要求单个 Virtual Partition 超过上述容量，可以增加 `VP12_PAGE28_GEN16` 或更宽 EID，而不是静默改变现有编码。

Edge Slot删除后再次分配时 generation递增；generation即将回绕时该Slot永久退休。第一期中，一个已经分配的 `logical_page_no` 永久绑定其Edge Type、Schema Layout、Slot宽度和逻辑页身份：即使所有Slot都已删除，也不能把该逻辑页号重新格式化或重新分配给另一种Layout。允许在保持全部Slot字节、generation、页面身份和Layout不变的前提下搬迁整个Extent，并原子递增 `extent_epoch`。这样旧EID不会因为页面重格式化而按新的 `slot_size` 命中另一条边。系统在逻辑页号使用率达到75%时告警；回收该限制需要未来EID格式增加页面代次，不能复用当前Slot generation。

### 6.2 External ID

`external_id` 是业务主键，例如 `user_id`、`ad_id`、`campaign_id`。它在 ID Namespace 内唯一且创建后不变。

```text
(graph_id, id_namespace_id, external_id) → VID
```

使用 ID Namespace 而不是 Label，因为一个顶点的 Label 可以增减，业务身份保持不变。

创建顶点时，ID Map、Vertex Slot 和属性记录在同一事务提交，并使 `label_set_id` 包含类型名，规则见第 15 节。可见顶点的这个字不能是 0。首次查询通过 ID Map 得到 VID；后续遍历直接使用 VID。

ID Map 复用现有 PCR B-tree，不新增页面类型。键是 `(graph_id, id_namespace_id, external_id)`，值是 VID。Label 倒排同样复用 PCR B-tree，键是 `(graph_id, label_id, virtual_partition_id, vid)`。

### 6.3 三种地址

| 标识 | 含义 | 稳定性 |
|---|---|---|
| External ID | 业务身份 | 稳定 |
| VID/EID | 图内部身份和逻辑槽 | 分区键不变时稳定 |
| `rowid_t` | 当前内部物理位置 | 业务表的 RowID 可能因迁移改变；图属性行的 RowID 在行存活期间不变 |

业务表记录通过稳定业务主键关联。业务表的物理 RowID 可以缓存，但访问时需要校验。图槽里保存的属性行 RowID 按第 13 节的规则保持不变。

## 7. 编号化存储关系

```text
01 Graph Partition / Segment Map
 ├─02 Vertex Page
 │   ├─03 Vertex Page Header + PCR ITLs
 │   └─04 Vertex Slot Array
 │       └─05 Vertex Slot
 │           ├─06 vertex_meta
 │           ├─07 Vertex Inline Properties
 │           ├─08 vertex_property_rowid ───────────────┐
 │           ├─09 OUT Adjacency Descriptor             │
 │           ├─10 IN Adjacency Descriptor              │
 ├─14 Adjacency Directory ─────────────────────┐   │
 └─15 Adjacency Data Page                     │   │
     └─16 Adjacency Entry                     │   │
         ├─ neighbor_vid ─────────────────────┼───┤
         └─ full EID ─────────────────────────┤   │
17 Edge Page                                  │   │
 ├─18 Edge Page Header + PCR ITLs             │   │
 └─19 Canonical Edge Slot <───────────────────┘   │
     ├─20 edge_meta + src_vid + dst_vid           │
     ├─21 EDGE Inline Properties                  │
     └─22 edge_property_rowid ───────────────┐    │
23 Property Data Page <──────────────────────┴────┘
 ├─24 Vertex Property Row <─────────────────────────────08
 └─25 Edge Property Row
26 Target Vertex Page
 └─27 VID Locator <──── 16 neighbor_vid
28 EID Locator <─────── 16 full EID

Phase 1不在 `05` 中物理分配编号 `11`–`13`。它们只保留为未来图级统一Inline Edge扩展：

```text
11 Reserved Inline Edge Area
 ├─12 neighbor_vid
 └─13 full EID或edge_token
```

`26` 不是新页面类型，而是通过 `27` 定位到的另一张 `02 Vertex Page`。`27/28` 是运行时定位结果，不持久化到数据页。
```

新增页面类型：

```text
PAGE_TYPE_GRAPH_SEG_HEAD
PAGE_TYPE_GRAPH_EXTENT_MAP
PAGE_TYPE_GRAPH_VERTEX
PAGE_TYPE_GRAPH_EDGE
PAGE_TYPE_GRAPH_ADJ_DIR
PAGE_TYPE_GRAPH_ADJ_DATA
PAGE_TYPE_GRAPH_FREE_DIR
```

`PAGE_TYPE_GRAPH_FREE_DIR` 只出现在 Edge Segment 中，保存按 Schema Layout 分组的空闲边页号。属性行不使用新的页面类型，继续使用 `PAGE_TYPE_PCRH_DATA`。

属性页复用 `PAGE_TYPE_PCRH_DATA` 和 LOB。所有结构使用显式字节布局和编译期尺寸断言，不使用依赖编译器的位域。

### 7.1 持久化ABI约定

以下结构是设计约束，不允许实现阶段自行改变字段宽度：

- 持久化结构使用 `#pragma pack(4)` 和固定宽度整数；
- Graph ID本身不编码在VID/EID中，所有定位接口必须同时接收 `graph_handle`；
- generation 0无效，首次分配从1开始；即将回绕时退休对应Slot或对象；
- 保留字段、未使用Inline预算和对齐字节写零；
- 所有页先校验oGRAC `page_head_t` 的Page Type、PCN和Checksum，再校验Graph页身份；
- Graph持久化字段使用明确的Little-Endian读写辅助函数；不允许在不同字节序平台直接强转结构；
- `page_head_t`、`page_tail_t` 和 `pcr_itl_t` 继续复用现有32B、8B和24B格式。

固定槽页必须在格式化时预留不可增长的PCR ITL区域。否则扩展ITL会移动Slot起始偏移，破坏VID/EID的直接计算：

```text
slots_per_page是满足以下不等式的最大整数n：

align8(sizeof(page_head_t)
     + sizeof(graph_page_identity_t)
     + sizeof(type_specific_header)
     + itl_capacity * sizeof(pcr_itl_t)
     + ceil(n / 8))
+ n * slot_size
+ sizeof(page_tail_t)
<= page_size

allocation_bitmap_bytes = ceil(slots_per_page / 8)
slot_area_offset = align8(上述固定头、ITL和Bitmap区域)
```

`itl_capacity`、`slot_area_offset`、`slot_size` 和 `slots_per_page` 在页面生命周期内不可改变。ITL耗尽时等待或复用已清理ITL，不能扩展固定ITL区域。

格式化时的默认 ITL 容量按页面并发而不是按槽宽估计。顶点页和边页上会有不同事务同时修改不同槽，目录页通常只跟着一个顶点的结构变更，邻接数据页在超级节点上更热，映射页由分配路径串行，空闲目录的弹出和归还不属于用户事务：

| 页面 | 默认 `itl_capacity` | 8KB、默认槽宽下的槽数 |
|---|---:|---:|
| Vertex Page | 8 | 48B 槽为 164，64B 槽为 123 |
| Edge Page | 8 | 40B 槽为 196；结果若超过 256 则截断为 256 |
| Adjacency Directory | 独占目录页 4；共页 Packed 页 16 | 变长对象，不按固定槽计算 |
| Adjacency Data | 16 | 变长对象 |
| Free Directory | 0 | 索引项或页号栈；弹出和归还不用 ITL，见第 9.1 节 |
| Extent Map、Segment Head | 2 | 无数据槽 |

8KB 顶点页在 8 个 ITL 下，页头、24B 身份、24B 顶点头、192B ITL 和页尾先占用 280B，再留 Bitmap 并对齐，48B 槽得到 164 个。把 ITL 从 4 提到 8 只减少约 2 个槽，但同一页上的并发更新不必互相等待同一个 ITL。16KB 和 32KB 仍使用上表容量；边页即使算出超过 256 个槽，也保持 `slots_per_page <= 256`。

### 7.2 `01 Graph Partition / Segment Map`

每个 `(graph_id, virtual_partition_id, segment_kind)` 有独立逻辑Segment。第一期Segment Kind为：

```text
1 GRAPH_SEG_VERTEX
2 GRAPH_SEG_EDGE
3 GRAPH_SEG_ADJ_DIRECTORY
4 GRAPH_SEG_ADJ_DATA
```

0 非法。公共 Identity 的 `segment_kind` 使用这组编号。

图 Segment 复用现有表空间的 Entry 登记，不另做一套 Extent 分配器。创建时由 Space Manager 分配 Entry Page，页类型为 `PAGE_TYPE_GRAPH_SEG_HEAD`，再把 `tablespace_id` 和 `page_id_t entry` 写入 `SYS_GRAPH_SEGMENT`。这和堆表 `db_update_table_entry`、索引 `db_update_index_entry`、LOB `db_update_lob_entry` 的登记方式相同。以后的物理 Extent 仍挂在该 Entry 的 `page_head_t.next_ext` 上。Graph Extent Map 只把逻辑页翻译到这些已经分配的物理 Extent，不代替表空间分配和数据文件高水位。

Extent Map页的Root和Child都必须携带期望的Epoch与Generation，不能只保存Physical Page ID：

```c
typedef struct st_graph_mapping_page_ref {
    pagid_data_t physical_page_id;  /* 6B */
    uint16 flags;
    uint32 ref_epoch;
    uint16 page_generation;
    uint16 reserved_zero;
} graph_mapping_page_ref_t;         /* 16B */
```

每个Segment选择固定的Logical Extent大小，默认128页且必须是2的幂。Segment Head的Graph扩展部分为60B：

```c
typedef struct st_graph_segment_head {
    uint8  segment_format_version;  /* V1=1 */
    uint8  header_bytes;            /* V1=60 */
    uint16 virtual_partition_id;
    uint32 graph_id;
    uint32 segment_id;
    graph_mapping_page_ref_t extent_map_root;
    uint32 next_logical_page_no;
    uint32 allocated_page_count;
    uint32 retired_page_count;
    uint32 route_epoch;
    uint16 default_slot_size;
    uint16 default_slots_per_page;
    uint16 fixed_itl_capacity;
    uint16 flags;
    uint16 logical_extent_pages;     /* default 128 */
    uint16 reserved_zero;
    uint32 free_layout_directory;
} graph_segment_head_t;             /* 60B */
```

Segment Head 字段的用途：

- `next_logical_page_no` 是下一个可分配的逻辑页号。Edge Segment 不得分配超过 `0xFFFFFF` 的页号，因为 EID 只有 24 bit 页号。
- `allocated_page_count` 统计已经交给 Extent Map 的逻辑页，`retired_page_count` 统计永久退休、不能重新格式化的逻辑页。
- `route_epoch` 是该分区 Segment 的路由代次。在线改变 Preferred Instance 时递增，旧请求带着旧代次结束，新请求读取新的 Catalog 路由。
- `default_slot_size`、`default_slots_per_page` 和 `fixed_itl_capacity` 只用于槽宽固定的 Vertex Segment，并复制到每张 Vertex Page。Edge Segment 的槽宽按页面 Layout 决定，这三个字段写 0。
- `free_layout_directory` 是空闲页目录索引页的逻辑页号。Edge Segment 用它按 Layout 和空闲槽比例分桶。Adjacency Directory Segment 用它把共享目录页按方向和剩余字节分成八桶。Vertex Segment 第一期写 0，第二期用它记录高水位以下仍有空槽的页，见第 8.2 节。Adjacency Data Segment 写 0。
- `flags` 在 V1 没有已分配的位，必须写 0；读到非 0 视为损坏。

`graph_mapping_page_ref_t.flags` 和 Extent Map Header 的 `flags` 同样在 V1 必须为 0。引用是否有效由 `ref_epoch`、`page_generation` 和 Entry 的 `PRESENT/RETIRED` 判断。

主路径使用Extent Map。每个20B Entry把一个Logical Extent映射到一个连续Physical Extent：

```c
typedef struct st_graph_extent_map_entry {
    pagid_data_t physical_first_page; /* 6B */
    uint16 page_count;
    uint32 extent_epoch;
    uint32 mapping_version;
    uint16 allocation_generation;
    uint16 flags;                   /* PRESENT/RETIRED */
} graph_extent_map_entry_t;         /* 20B */
```

`allocation_generation` 在Physical Extent每次被空间分配器重新分配时递增，并与表空间分配记录及DRC Extent映射资源身份比较，用于阻止旧Extent映射ABA；它不能替代其中每个Logical Page的 `page_generation`。纯物理搬迁必须保留所有Logical Page的Page Generation。

`MAPPING_BUSY` 仅是Logical Extent Mapping X Guard保护下的易失运行态，不写入持久化Entry，避免Crash留下永久阻塞状态。

`PAGE_TYPE_GRAPH_EXTENT_MAP` 每张Leaf保存256个Extent Entry。普通Segment使用Chunked Extent Array；超过单层容量或Logical Extent空间稀疏时，`level>0` 页面使用256个Child Reference按Logical Extent Number组织：

```c
typedef struct st_graph_extent_map_header {
    uint8  extent_map_format_version; /* V1=1 */
    uint8  header_bytes;              /* V1=24 */
    uint8  level;                     /* 0=256个Extent Entry */
    uint8  reserved_zero;
    uint32 graph_id;
    uint32 segment_id;
    uint32 base_logical_extent_no;
    uint16 entry_count;
    uint16 flags;
    uint32 chunk_epoch;
} graph_extent_map_header_t;        /* 24B */

typedef graph_mapping_page_ref_t graph_extent_map_child_t; /* 16B */
```

Extent Map每层固定Fanout 256。Level 0覆盖256个Logical Extent，Level L覆盖 `256^(L+1)` 个Logical Extent；覆盖范围和Base对齐使用64-bit Checked Arithmetic，避免32-bit Root计算溢出。`base_logical_extent_no` 必须按本层覆盖范围对齐，分支下标按Logical Extent Number对应层的8-bit数字计算。

正常页面定位：

```text
logical_extent_no = logical_page_no / logical_extent_pages
page_offset       = logical_page_no % logical_extent_pages
extent_entry      = lookup_extent(logical_extent_no)
physical_page_id  = extent_entry.physical_first_page + page_offset
```

最终解析顺序固定为：

```text
1. 获取Logical Extent的Mapping Read Guard
2. 根据logical_extent_no读取Extent Entry并校验：
      PRESENT=1，RETIRED=0
      page_offset < page_count <= logical_extent_pages
      allocation_generation匹配表空间分配记录及DRC Extent资源身份
3. 使用Checked Page-ID Addition计算physical_first_page + page_offset，
   Physical Extent不得跨Datafile边界
4. 将physical page_id交给DRC定位Page Owner并Pin Buffer
5. 校验Page Identity.mapping_epoch == Extent Entry.extent_epoch
6. 复读Guard保护下的Extent Entry.mapping_version
7. 释放Mapping Read Guard；Buffer Pin继续保护物理页
```

如果步骤5或6发现身份或版本不匹配，必须Unpin已进入的Buffer、丢弃对应Extent翻译缓存、释放Guard并从步骤1重新解析；禁止返回旧Resolution。

Extent Cache Key是 `(graph_id, vpart, segment_kind, logical_extent_no)`，Cache Entry必须同时携带并匹配当前 `mapping_version` 和 `allocation_generation`；DRC Extent映射资源也携带相同Allocation Generation。普通热路径只执行一次Extent Cache查询、代次比较和页内偏移加法。

每个Logical Extent有集群级Mapping S/X Guard，可复用DRC的新映射资源类型：

- Reader持有S Guard直到完成映射解析、Buffer Pin和Page Identity复验；
- Writer持有S Guard直到取得页面DRC X和Page Latch、再次校验mapping_version、完成页面修改并生成Redo；
- Publisher持有X Guard完成最终复制、WAL持久化、缓存失效确认和映射发布；
- X Guard阻止新的Reader取得旧版本，并等待已存在的S Guard退出；
- `graph_page_resolve()` 必须返回或持有Guard，不能只返回一个可能立即过期的Physical Page ID。

Per-Extent Guard只串行化同一Logical Extent，不能代替共享Extent Map页的并发控制。固定Entry更新必须取得Leaf Page DRC X/Page Latch。`graph_mapping_page_ref_t.ref_epoch` 必须等于所引用Extent Map节点的 `chunk_epoch`。

Extent级Radix增长固定使用完整修改路径Copy-on-Write：从待修改Leaf到Root的所有路径节点都创建不可达副本，副本内的Child Reference从下到上组装；每个新节点递增 `chunk_epoch`，其Parent中的新Reference同步设置 `ref_epoch`。不得原地CAS已发布Parent的Child Reference。WAL发布顺序固定为“全部新路径节点内容与Redo持久化 → 以完整旧Root Reference元组 `(physical_page_id, ref_epoch, page_generation)` 对Segment Head中的Root执行唯一CAS → Commit/Flush”。恢复时只允许旧Root完整可达或新Root及其全部子节点完整可达，不能出现已发布Parent指向未持久化Child。Root CAS失败时丢弃整条未发布新路径并从Root重试；CAS失败或Crash时未被已提交Root引用的新节点作为孤儿空间回收。

整Extent搬迁流程：

```text
获取Logical Extent Mapping X Guard，进入易失的MAPPING_BUSY状态
 → 按Logical Page顺序获取所有源页DRC X与Page Latch，冻结写入
 → 复制到连续的新Physical Extent
 → 保留每页page_generation，写入新的extent_epoch
 → 校验页面身份与Checksum
 → 先持久化新页面Redo/数据，再写映射发布Redo
 → 原子发布新Extent Entry：
      mapping_version递增
 → 广播并等待Extent翻译缓存失效确认
 → 失效旧DRC资源后释放写冻结和Mapping X Guard
 → 等待旧Buffer Pin、DCS传输和延迟响应结束
 → 回收旧Extent
```

映射切换对查询SCN透明，不创建两个逻辑版本；发布前旧映射有效，发布后新映射有效。复制期间禁止未捕获的并发写；第一期使用上述阻塞式X Guard和Page Latch，后续才考虑Redo Catch-up或Dual Write。映射变更按Logical Extent串行化；实现也可以对预期 `mapping_version` 使用CAS，失败后重新解析并重试。

WAL顺序必须保证“新页面内容 → 新映射元数据 → Commit/Flush”。恢复后只能得到完整旧映射或完整新映射；未发布的新Extent作为孤儿空间回收。

旧Physical Page复用前必须完成DRC失效确认、DCS传输结束、Buffer Pin归零、Mapping Read Guard退出以及延迟响应隔离。仅依赖Page Identity不构成ABA屏障。

`extent_epoch`、`ref_epoch`、`mapping_version` 和 `chunk_epoch` 不得在陈旧引用仍可能存在时回绕复用。接近回绕时执行集群映射缓存与DRC全局静默并推进Allocation/Page Generation；无法证明安全时退休对应映射身份。

第一期Graph坏页修复复用oGRAC现有ABR的页面获取、Redo回放和原位写回机制，不改变Graph逻辑到物理映射。现有ABR只校验通用PCN、Page ID或Checksum，Graph Page接入时必须增加写回前身份校验：

```text
Standby ABR：
  修复后的页面字节 → 原Buffer及原page_id
  → 写回原Datafile的原Page Offset

Backup + Redo ABR：
  从Backup取得同一page_id
  → 应用Redo到最新状态
  → RESTORE FLUSHPAGE写回原file/page offset
```

ABR请求上下文按Page Type取得期望身份：

- Vertex、Edge、Adjacency数据页：从受Mapping Read Guard保护的Extent Entry和Logical Page Offset取得；
- Segment Head：从Catalog中的Segment入口取得；
- Root Extent Map页：从Segment Head的 `extent_map_root` 取得；
- Child Extent Map页：从受保护的Parent Reference取得。

上下文必须包含期望的Page ID、Page Type，以及适用于该页的Graph、Segment、Virtual Partition、Segment Kind、Logical Page/Base、Mapping Epoch、Page Generation和Radix Level。Identity Version和Page Type Format Version不要求由Locator重复保存；ABR必须把修复页中的版本校验为当前集群兼容矩阵明确支持的组合，并按该组合注册的Header长度解析，禁止由损坏页自行定义长度。接收或Redo完成后，必须先校验修复页的Page ID、Graph Page Identity、Page Type、版本支持状态、对应类型Header和PCN，再计算/验证Checksum；任一项不匹配都必须中止，禁止重算Checksum后写回。原位写回成功后再次校验Buffer中的Graph Page Identity和Checksum。

若原位置永久不可写，由存储层完成坏块重映射，或由数据库执行上述整Extent搬迁；第一期不提供Graph单页映射覆盖。Catalog仅预留 `GRAPH_MAP_FEATURE_PAGE_EXCEPTION` 格式特性位，第一期始终关闭且不分配对应Page Type或持久化结构；未来启用必须增加Mapping Format Version并提供迁移流程。

Segment Head与映射元数据页的公共身份规则为：

```text
Segment Head：
  logical_page_no    = UINT32_MAX
  mapping_epoch      = 0
  page_generation    = 1
  segment_format_version = Segment Head格式版本

Extent Map Page：
  logical_page_no    = base_logical_extent_no
  mapping_epoch      = Parent Reference.ref_epoch
  page_generation    = Parent Reference.page_generation
  extent_map_format_version = Extent Map格式版本
  level              = Extent Radix层级
```

映射元数据页首次分配generation为1；同一物理页回收并用于新的映射页身份时递增generation，回绕前退休。读取时同时校验Base、Level和Segment ID，因此不同层级或覆盖范围不能互相替代。

数据页映射Key是：

```text
(graph_id, virtual_partition_id, segment_kind, logical_extent_no)
```

Extent Map更新与页面分配使用同一事务和Redo。读取物理页后必须反向校验Graph、Segment、Virtual Partition、Logical Page和Extent Epoch。Page Generation由Adjacency Root Locator等上层对象身份校验，不能与 `allocation_generation` 混用。Vertex Logical Page使用32 bit；Edge EID只允许24-bit Logical Page；Adjacency Locator使用32-bit Logical Page。

### 7.3 Graph页面公共身份

每张原生Graph页面在现有 `page_head_t` 后保存24B公共身份。公共Identity只管理Graph身份格式；Vertex、Edge、Segment、Extent Map和Adjacency等具体页面格式分别由各自类型Header管理：

```c
typedef struct st_graph_page_identity {
    uint8  identity_version;        /* V1=1 */
    uint8  identity_bytes;          /* V1=24 */
    uint8  segment_kind;
    uint8  reserved_zero;
    uint32 graph_id;
    uint32 segment_id;
    uint32 logical_page_no;
    uint32 mapping_epoch;
    uint16 virtual_partition_id;
    uint16 page_generation;
} graph_page_identity_t;            /* 24B */
```

兼容前缀的前4B位置和语义永久不变。V1要求 `identity_version=1`、`identity_bytes=24`；未来Identity版本只能在24B之后追加4B对齐字段，不能重排V1字段。读取器先校验 `identity_version`，再以 `identity_bytes` 定位Page Type Header；未知Identity版本必须拒绝，不能猜测解析。`identity_bytes` 必须不小于24、不超过252且为4的倍数。滚动升级期间，在所有节点支持新Identity版本前不得写入该版本。

`page_generation` 保护页级Root Locator。数据页的 `mapping_epoch` 取Extent Entry的 `extent_epoch`，防止读取到搬迁前的物理映射；Segment Head固定为0，Extent Map页取Parent Reference的 `ref_epoch`。公共Identity不再保存 `page_layout_version`、通用 `header_bytes`、通用Flags或独立CRC；具体格式版本和Header长度属于各Page Type Header，完整性由现有整页Checksum保护。

所有原生Graph Page Type Header都以固定2B兼容前缀开始：

```text
uint8 <page_type>_format_version   /* 0非法，V1=1，1–254正式版本，255保留 */
uint8 header_bytes                 /* 包含该Page Type Header自身，不含公共Identity */
```

每个受支持的Page Type Format Version都在兼容矩阵中注册唯一的精确 `header_bytes`；读取时要求Header长度等于该注册值、为4的倍数，并且不超过扣除 `page_head_t`、公共Identity和 `page_tail_t` 后的页面剩余空间。同一Format Version不得改变Header长度或字段语义。未来版本只能在V1 Header末尾追加字段，同时递增Format Version和 `header_bytes`；支持该新版本的读取器可以用长度跳过自己不消费但已注册的扩展字段，旧读取器必须因未知版本拒绝，不能仅凭长度继续解析。

每个Page Type独立递增自己的8-bit格式版本，版本不回绕、不复用；0非法，1–254为正式版本，255保留。`identity_version` 变化不强迫所有Page Type升级，某个Page Type升级也不改变公共Identity版本。滚动升级期间，每个Identity或Page Type新版本都必须先进入集群兼容矩阵，只有所有可能读取、恢复或接管该页的节点均声明支持后才允许写入。Extent Map的 `level`、Edge/Adjacency的 `schema_layout_id` 与格式版本分别表达树层级、业务Schema和物理编码，禁止混用。

本文定义的是尚未落盘的初始V1 ABI；此前文档中的32B无版本Identity只是设计草案，不属于可读取的V0格式，也不提供原位兼容。如果已有实验数据按旧草案写盘，必须离线重建或显式迁移，不能由V1读取器启发式识别。“新读取器读取旧版本”仅指未来V2及以后读取已正式落盘的V1页面。

Adjacency/Directory Logical Page第一次格式化时 `page_generation=1`。第一期不把已回收的Adjacency/Directory Logical Page Number重新分配给新的页面身份，而是永久退休；Object Slot可以在原页面身份内通过自身generation复用。因此8B `graph_adj_locator_t` 不会发生“Page Generation和Object Generation同时回绕”的ABA。整Extent物理搬迁保持Page Generation不变、只递增Extent Epoch。

### 7.4 Locator分类

持久化邻接Locator使用8B：

```c
typedef struct st_graph_adj_locator {
    uint32 logical_page_no;
    uint16 object_slot;
    uint16 generation;
} graph_adj_locator_t;              /* 8B */
```

语义：

- `logical_page_no=UINT32_MAX && generation=0`：无效Locator；
- `object_slot=UINT16_MAX`：Root是整张页面，generation校验Page Identity；
- 其他值：Root是Slotted Page中的对象，generation校验对象槽；
- Locator省略Graph、Virtual Partition和Segment Kind，它们由当前Graph、Owner VID、方向和Mode确定。

属性仍使用现有8B `rowid_t`，但Property Row必须反向校验Owner ID和generation。VID/EID Locator是运行时结构：

```c
typedef struct st_graph_page_resolution {
    page_id_t physical_page_id;
    uint32 mapping_epoch;
    uint32 mapping_version;
    uint16 page_generation;
    uint16 reserved_zero;
} graph_page_resolution_t;         /* 20B */

typedef struct st_graph_slot_location {
    page_id_t physical_page_id;
    uint32 mapping_epoch;
    uint32 mapping_version;
    uint16 slot_id;
    uint16 slot_size;
} graph_slot_location_t;            /* 20B */
```

`27 VID Locator` 和 `28 EID Locator` 都使用该结构；它们只存在于Buffer/执行器上下文中。Mapping Guard是运行时不透明对象，不进入持久化结构。

`graph_page_resolution_t.page_generation=0` 表示Extent映射层没有Page Generation期望值，调用方必须用VID/EID或Adjacency Root语义完成对象代次校验。

### 7.5 编号结构定义索引

| 编号 | 具体定义 |
|---|---|
| 01 | `graph_segment_head_t`及Extent Map结构 |
| 02–04 | `graph_page_identity_t`、`graph_vertex_page_header_t`、固定ITL/Bitmap/Slot Array布局 |
| 05–10 | 三种 `graph_vertex_slot_*_t`、`graph_vertex_meta_t`、`graph_adj_descriptor_t` |
| 11–13 | Phase 1不持久化；仅保留未来图级Inline Edge格式 |
| 14 | `graph_adj_dir_page_header_t`、`graph_adj_dir_entry_t`、Packed/Shard/Migration对象 |
| 15–16 | `graph_adj_data_page_header_t`、`graph_adj_slot_t`、`graph_adj_entry_base_t`及方向Inline Payload |
| 17–22 | `graph_edge_page_header_t`、四种 `graph_edge_slot_*_t`、`graph_edge_meta_t`、空闲目录 |
| 23–25 | 普通 PCR Heap 表和系统列，不插入私有行前缀 |
| 26 | 与02相同，由目标VID定位，不是新Page Type |
| 27–28 | 运行时 `graph_slot_location_t`，不持久化 |

### 7.6 Redo 与 Undo

图页面使用新的日志区间 `LOG_TYPE_GRAPH = 200` 到 239。现有区间已经占用 Heap 35、Undo 70、B-tree 90、Lob 130、PCR Heap 150、PCR B-tree 180 和 Punch 240，固定槽修改不能复用 `RD_HEAP_*` 或 `RD_PCRH_*`。属性行和 ID Map、Label 倒排仍使用现有 PCR Heap 与 PCR B-tree 日志。

第一期图日志为：

| 记录 | 作用 |
|---|---|
| `RD_GRAPH_FORMAT_PAGE` | 格式化页头、固定 ITL、Bitmap 或空闲目录容量 |
| `RD_GRAPH_ALLOC_SLOT` | 初始化槽或邻接对象，并置分配位 |
| `RD_GRAPH_DELETE_MARK` | 写入删除状态，保留分配位 |
| `RD_GRAPH_UPDATE_BYTES` | 覆盖槽、描述符、目录项或页头中的一段字节 |
| `RD_GRAPH_SET_ADJ_ROOT` | 同时写入 Mode Nibble 和 Descriptor Root |
| `RD_GRAPH_DIR_PUBLISH` | 写入 `directory_version` 和 `next_page` |
| `RD_GRAPH_EXTENT_PUBLISH` | 写入新的 Extent Entry |
| `RD_GRAPH_FREE_PUSH` / `RD_GRAPH_FREE_POP` | 压入或弹出空闲边页号 |
| `RD_GRAPH_RECLAIM_SLOT` | 快照结束后清 Bitmap bit 并递减 `used_slots` |

Undo 挂在该页 PCR ITL 上，内容分两类。

只属于一个事务的字节保存前镜像。一个顶点槽、边槽、邻接项或目录对象被某个事务的 ITL 占住之后，别的事务不能改它。回滚时把这段字节写回，只记录实际修改的字节范围。

一页上多个事务共用的内容不保存旧值。Undo 只记录做了什么操作，回滚时在当前页面上做相反的操作：

| 共用内容 | Undo 记录 | 回滚的做法 |
|---|---|---|
| 分配位图、`used_slots` | 分配了槽 n | 清第 n 位，`used_slots` 减 1 |
| `free_hint` | 不记录 | 清位后取它和 n 的较小值；原值是 `UINT16_MAX` 时取 n |
| `live_count`、`live_object_count` | 加了 1 或减了 1 | 做相反的加减 |
| `ordered_slot` 数组、`ordered_count` | 放入了槽 n，或挪动了槽 n | 放入的拿掉；挪动的先写回该项的字节，再按写回后的键重新二分定位 |
| `slot_count`、`object_count` | 不记录 | 高水位不回退，空出来的 Side Slot 留给以后复用 |
| `free_begin` | 不记录 | 被撤销的负载正好在末尾时收回，否则留作空洞，等页面整理 |

写回旧值会抹掉别的事务。T1 分配槽 0，T2 分配同一个位图字节里的槽 1，T1 回滚时写回旧字节，槽 1 的分配位就丢了，这个槽会被再分配一次。顺序数组也一样，写回旧数组会让别的事务插入的项从数组里消失。

空闲目录页不写用户事务的 Undo，规则见第 9.1 节。

CR 与 PCR Heap 相同：复制页面，对提交 SCN 晚于查询 SCN 的 ITL 按上面两类规则应用 Undo。不把整页前镜像作为常规 Undo。

## 8. 顶点存储

### 8.1 图级固定槽宽

同一个图中的 `05 Vertex Slot` 宽度固定。创建图时从 0B、8B 和 16B 三档 Vertex Inline Property 预算中选择，默认 0B：

| 编号 | 字段 | 大小 | 用途 |
|---|---|---:|---|
| 06 | `vertex_meta` | 16B | 状态、代次、Label Set、Schema、ITL、邻接模式 |
| 07 | `inline_properties` | 0B、8B 或 16B | 定长热顶点属性 |
| 08 | `property_rowid` | 8B | 指向 `24 Vertex Property Row` |
| 09 | `out_adj` | 12B | 出邻接根；只有 `DIRECT` 的计数是精确总出度 |
| 10 | `in_adj` | 12B | 入邻接根；只有 `DIRECT` 的计数是精确总入度 |

三档布局分别为：

| Graph Profile | Inline 预算 | Vertex Slot 总宽度 |
|---|---:|---:|
| `COMPACT` | 0B | 48B |
| `INLINE_8` | 8B | 56B |
| `INLINE_16` | 16B | 64B |

0B 表示不保存 Inline Property 值，但 `vertex_meta`、两位状态位和 `property_rowid` 仍然存在。不同 Vertex Type 可以定义不同的 Inline 表达式，但编码总宽度不得超过图级预算；未使用的预算字节写零。图级固定槽宽使 VID 定位不依赖 Vertex Type 或 `schema_layout_id`。

```c
typedef struct st_graph_vertex_meta {
    uint16 flags;
    uint16 generation;
    uint32 label_set_id;           /* bit31=0 常用Label位图；bit31=1 外部Label Set */
    uint16 schema_layout_id;
    uint16 inline_property_state_bitmap;
    uint8  itl_id;
    uint8  reserved_zero[2];
    uint8  adjacency_modes;
} graph_vertex_meta_t; /* 16B */
```

`flags` 的持久化位定义为：

```text
bit 0  ALLOCATED
bit 1  DELETED
bit 2  HAS_PROPERTY_ROW
bit 3  OUT_ADJ_PRESENT
bit 4  IN_ADJ_PRESENT
bit 5  SUPERNODE
bit 6  MIGRATING
bit 7  FROZEN
bit 8  RETIRED
bit 9–15 reserved
```

删除标记受MVCC保护，旧快照结束后才允许回收。读取VID时必须同时满足 `ALLOCATED`、非可见删除且 `VID.generation == vertex_meta.generation`。

`label_set_id` 复用这 32 bit 保存多 Label，编码见第 15 节。`schema_layout_id` 决定当前图级预算中的热属性如何解码。`inline_property_state_bitmap` 使用两位表示一个 Inline 投影的状态：

```text
00：NULL或属性不存在
01：Inline值有效
10：Inline值失效，必须回读规范原值
11：保留
```

16 bit 最多描述 8 个 Inline 投影。Schema Layout 为每个投影分配稳定的 ordinal 0–7；`bits[2*n, 2*n+1]` 对应 ordinal `n`。不在 Inline Layout 中的冷属性不占 ordinal。`itl_id` 指向 `03` 中的 PCR ITL。

OUT和IN可以采用不同的邻接模式，因此 `adjacency_modes` 拆成两个Nibble：

```text
bits 0–3：OUT mode
bits 4–7：IN mode

0 NO_ADJACENCY
1 DIRECT
2 PACKED_DIRECTORY
3 EXTERNAL_DIRECTORY
4 SUPERNODE_SHARDED
5 MIGRATING
6–15 reserved
```

实现使用掩码和移位读写，不使用C位域。`09 out_adj` 和 `10 in_adj` 使用完全相同的12B结构：

```c
typedef struct st_graph_adj_descriptor {
    graph_adj_locator_t root;       /* 8B */
    uint32 edge_count_hint;         /* 4B */
} graph_adj_descriptor_t;           /* 12B */
```

Descriptor描述整个方向的邻接集合，不描述单条边，因此不保存 `neighbor_vid`。每个邻居的完整64-bit VID保存在 `16 Adjacency Entry` 中。Root按Mode解释：

| Mode | `root` 指向 |
|---|---|
| `NO_ADJACENCY` | 无效Locator |
| `DIRECT` | 单一Edge Type的第一张Adjacency Data Page |
| `PACKED_DIRECTORY` | 共页上的本顶点 Packed 对象 |
| `EXTERNAL_DIRECTORY` | 独占目录链的第一页，`object_slot = UINT16_MAX` |
| `SUPERNODE_SHARDED` | 与 `EXTERNAL_DIRECTORY` 相同。区别只是该方向只有一种边，并且它的目录项指向分片数组 |
| `MIGRATING` | 迁移对象。只在离开 `DIRECT` 时使用，第一期不产生 |

`edge_count_hint` 只在 `DIRECT` 下是精确值。`PACKED_DIRECTORY` 的精确值是共页对象里的 `total_edge_count`。能在原共页完成的插入不回写顶点槽；换到另一张共页时只更新 Locator，不回写 hint。该方向回到 `NO_ADJACENCY` 时 hint 写 0。`EXTERNAL/SUPERNODE/MIGRATING` 下它是优化器统计提示，`UINT32_MAX` 表示饱和。执行器只能用提示估算成本，不能用提示值 0 判定没有边。Directory Entry 和 Shard Entry 的 `edge_count` 也是这种提示。热路径不为了加减它们去闩目录页。邻接数据页拆页、分片结构切换和后台汇总时才刷新。提示为 0 不能跳过这一片。

三个Vertex Slot档位具有明确物理偏移：

```c
typedef struct st_graph_vertex_slot_0 {
    graph_vertex_meta_t meta;       /* offset 0  */
    rowid_t property_rowid;         /* offset 16 */
    graph_adj_descriptor_t out_adj; /* offset 24 */
    graph_adj_descriptor_t in_adj;  /* offset 36 */
} graph_vertex_slot_0_t;            /* 48B */

typedef struct st_graph_vertex_slot_8 {
    graph_vertex_slot_0_t base;     /* offset 0  */
    uint8 inline_values[8];         /* offset 48 */
} graph_vertex_slot_8_t;            /* 56B */

typedef struct st_graph_vertex_slot_16 {
    graph_vertex_slot_0_t base;     /* offset 0  */
    uint8 inline_values[16];        /* offset 48 */
} graph_vertex_slot_16_t;           /* 64B */
```

三个档位共享相同的48B公共前缀：Meta固定在offset 0、Property RowID固定在offset 16、OUT Descriptor固定在offset 24、IN Descriptor固定在offset 36；Inline Payload统一追加在offset 48。这样邻接遍历、属性行访问、MVCC和恢复代码不需要根据Vertex Inline档位切换公共字段偏移，并与Canonical Edge Slot的“公共前缀 + 尾部Inline Payload”布局一致。

编译期必须断言三个结构的总大小、公共字段偏移以及Inline Payload起始偏移。

### 8.2 顶点页

`02 Vertex Page` 从低地址到高地址为：

```text
page_head_t
graph_page_identity_t
graph_vertex_page_header_t
fixed PCR ITL array
allocation bitmap
fixed vertex slots
page_tail_t
```

`03 Vertex Page Header` 的类型扩展部分为24B：

```c
typedef struct st_graph_vertex_page_header {
    uint8  vertex_format_version;   /* V1=1 */
    uint8  header_bytes;            /* V1=24 */
    uint16 slot_size;               /* 48/56/64 */
    uint16 slots_per_page;
    uint16 used_slots;
    uint16 free_hint;
    uint16 bitmap_offset;
    uint16 bitmap_bytes;
    uint16 itl_offset;
    uint16 slot_area_offset;
    uint8  itl_count;
    uint8  itl_capacity;
    uint16 flags;
    uint16 reserved_zero;
} graph_vertex_page_header_t;       /* 24B */
```

Vertex Allocation Bitmap固定放在预留PCR ITL数组之后、Vertex Slot Array之前，不是Header中的C数组。页面格式化时按以下公式持久化位置和长度：

```text
itl_offset =
    sizeof(page_head_t)
  + graph_page_identity_t.identity_bytes
  + graph_vertex_page_header_t.header_bytes

bitmap_offset =
    itl_offset
  + itl_capacity * sizeof(pcr_itl_t)

bitmap_bytes =
    ceil(slots_per_page / 8)

slot_area_offset =
    align8(bitmap_offset + bitmap_bytes)
```

Slot `n` 使用LSB-first位序：

```text
byte = bitmap[n >> 3]
mask = 1U << (n & 7)

(byte & mask) == 0  → 未分配，可复用
(byte & mask) != 0  → 已分配，或删除后仍被旧快照保留
```

最后一个Bitmap字节中超出 `slots_per_page` 的尾部保留bit在格式化时写1，扫描器仍必须以 `slots_per_page` 为上界。`used_slots` 等于有效Slot范围内置位数，不包括尾部保留bit；它统计正在使用、等待安全回收和永久退休的物理Slot，不等于当前可见顶点数。

`free_hint` 是Slot编号，只是可陈旧的扫描起点，不是空闲状态的权威来源。插入在Page Latch下从 `free_hint` 开始扫描Bitmap并最多回绕一次；找到Slot `n` 后，首次分配设置 `generation=1`，复用时要求旧generation小于 `UINT16_MAX` 并递增，然后初始化Slot、置位Bitmap和递增 `used_slots`。若递增后 `used_slots == slots_per_page`，Hint写 `UINT16_MAX`；否则写 `(n + 1) % slots_per_page`，允许暂时指向另一个已置位Slot。Hint指向已分配Slot不构成损坏，扫描器继续查找。

Bitmap是物理分配依据；Vertex Meta、PCR ITL和Undo决定事务可见性。删除只先写MVCC删除状态。只有删除事务已提交且不会回滚、所有可能读取删除前版本的快照均结束、对应Undo不再需要该Slot后，后台清理才可以回收。

安全回收必须在同一Page Latch和Redo原子单元中清除Bitmap bit、递减 `used_slots` 并设置 `free_hint = deleted_slot_id`（原Hint有效时可取二者较小值）。Slot中原generation继续保留，等待下次分配时递增。若被删除Slot的generation已经是 `UINT16_MAX`，则设置Vertex Meta `RETIRED`、永久保留Bitmap bit和 `used_slots`，不得把该Slot加入空闲候选。

插入时的Slot初始化、Bitmap置位、`used_slots/free_hint`更新同样必须在一个Page Latch和Redo原子单元中，恢复后不得出现“bit已置位但Slot未初始化”。页面读取和恢复必须校验：

```text
itl_offset == sizeof(page_head_t) + identity_bytes + header_bytes
itl_count <= itl_capacity
bitmap_offset == itl_offset + itl_capacity * sizeof(pcr_itl_t)
bitmap_bytes  == ceil(slots_per_page / 8)
slot_area_offset == align8(bitmap_offset + bitmap_bytes)
slot_area_offset + slots_per_page * slot_size <= page_size - sizeof(page_tail_t)
尾部保留bit全部为1
used_slots == popcount(bitmap[0 .. slots_per_page))
used_slots == slots_per_page  → free_hint == UINT16_MAX
used_slots < slots_per_page   → free_hint < slots_per_page
RETIRED Slot的Bitmap bit必须为1且generation == UINT16_MAX
```

`04` 中的槽宽在图级别固定，因此：

```text
logical_page = local_sequence / slots_per_page
slot_id      = local_sequence % slots_per_page
page_id      = graph_page_resolve(VERTEX, logical_page)
```

`slots_per_page` 由页面大小、页头、ITL 和图级槽宽计算，并写入 Graph Catalog、Segment Header 与 Page Header。Vertex Inline预算创建图后不可在线修改，因为改变槽宽会改变所有 `local_sequence` 对应的逻辑页和槽号；需要更大预算时必须重建图或执行未来提供的整图重写流程。

顶点段的 `next_logical_page_no` 是逻辑页高水位，已经格式化的页是 `[0, next_logical_page_no)`。序号不另存计数器：

```text
local_sequence = logical_page_no * slots_per_page + slot_id
```

第一期只在高水位末页上分配。末页仍有可分配槽时，沿用该页的 `free_hint` 和位图；末页没有可分配槽时，格式化 `next_logical_page_no` 指向的新页，然后把高水位加一。下一个序号放不进 32 位就拒绝分配。第一期不扫描高水位以下的页，因此那些页上已经清掉的槽先留着。

高水位以下的回收协议写在这里，实现放到第二期。安全回收把某个槽的位图清 0 之后，如果该页低于高水位，并且出现了可分配槽，就把这个逻辑页号记入顶点段的回收集合。之后的分配先取回收集合里的页，取不到才推进高水位。退休槽占住的页不进入回收集合。复用的仍是原来的 `local_sequence`，VID 不因为回收而改变。第一期 `free_layout_directory` 保持 0，不建这个集合。第二期再用现有的 `PAGE_TYPE_GRAPH_FREE_DIR` 保存这些页号，键是 `schema_layout_id = 0`、图级 `slot_size`、桶号 0。

### 8.3 可选 Inline Edge

图级固定 Vertex Slot 后，不能再按 Vertex Type 追加不同大小的 `11 Optional Inline Edge Area`，否则同一图的槽宽将不再固定。因此第一期不在 Vertex Slot 中启用 Inline Edge，编号 `11`–`13` 只作为未来格式扩展点；低度边放在多个顶点共用的 Packed 页上。

如果后续基准测试证明 Inline Edge 的收益足够大，只能在创建图时增加统一的 `VERTEX_INLINE_ADJACENCY_SIZE`，把固定的 OUT/IN 数组计入该图所有 Vertex Slot，而不能按 Vertex Type 改变槽宽。预留的元素格式为：

```c
typedef struct st_graph_inline_edge_ref {
    graph_vid_t neighbor_vid;       /* 编号12，8B */
    uint64 edge_token;              /* 编号13，8B；仅混合 Edge Type 使用 */
    uint8 inline_properties[N];     /* 方向对应的 OUT 或 IN Inline Properties */
} graph_inline_edge_ref_t;
```

未来只评估每个方向 1 或 2 条，最多评估到4条。8条和12条不纳入设计，因为它们显著降低顶点页密度，并让每次增删边都修改顶点页。

普通邻接页保存完整 EID。`edge_token` 只在混合多个 Edge Type 的顶点内嵌数组中使用，其布局为：

```text
edge_local_sequence 32 bit
generation          16 bit
compact_type_code   16 bit
```

它省略分区，换取 Edge Type。出边分区取当前顶点分区，入边分区取 `neighbor_vid` 中的源顶点分区。

## 9. 规范边存储

每条逻辑边有唯一的 `19 Canonical Edge Slot`。边不要求整个图使用同一种槽宽，而是保证单个 Edge Page 内的 Slot 固定。基础 Slot 为 40B，按 `EDGE INLINE PROPERTIES` 的编码预算扩展为 48B、56B 或 64B：

| 编号 | 内容 | 大小 | 用途 |
|---|---|---:|---|
| 20 | `edge_meta + src_vid + dst_vid` | 32B | 类型、代次、Schema、ITL、端点 |
| 21 | EDGE Inline Properties | 0B–24B | 边属性的规范热值 |
| 22 | `property_rowid` | 8B | 指向 `25 Edge Property Row` |

计算公式为：

```text
slot_size = align8(40 + edge_inline_value_size)
```

| Edge Slot Profile | Inline Value 预算 | Slot 宽度 |
|---|---:|---:|
| `COMPACT` | 0B | 40B |
| `INLINE_8` | 1B–8B | 48B |
| `INLINE_16` | 9B–16B | 56B |
| `INLINE_24` | 17B–24B | 64B |

Edge Meta 中的 `inline_property_state_bitmap` 不占用上述 Inline Value 预算。默认 `EDGE_SLOT_PROFILE=AUTO`，系统选择容纳声明表达式的最小档位。用户也可以显式指定 Profile 为后续 Schema 预留空间；实际编码宽度超过显式预算时 DDL 失败，不允许任意字节宽度以避免产生过多页面类别。

```c
typedef struct st_graph_edge_meta {
    uint16 flags;
    uint16 generation;
    uint32 edge_type_id;
    uint16 schema_layout_id;
    uint16 inline_property_state_bitmap;
    uint8  itl_id;
    uint8  property_mode;
    uint8  validity_flags;
    uint8  reserved_zero;
} graph_edge_meta_t;                /* 16B */
```

Edge Meta `flags` 的持久化位定义为：

```text
bit 0  ALLOCATED
bit 1  DELETED
bit 2  RETIRED
bit 3  HAS_PROPERTY_ROW
bit 4  OUT_ADJ_COPY_PRESENT
bit 5  IN_ADJ_COPY_PRESENT
bit 6  TEMPORAL
bit 7  HAS_VECTOR_REF
bit 8  MIGRATING
bit 9–15 reserved
```

`property_mode` 表示规范属性的存放位置：

```text
0 NONE             无属性负载，property_rowid 为 INVALID_ROWID
1 CANONICAL_SLOT   只在 Edge Slot 的 Inline Value 中
2 SLOT_AND_ROW     Inline Value 与 Property Row 同时存在
3 PROPERTY_ROW     只在 Property Row 中
4 LOB              Property Row 中保存 LOB Locator
5 VECTOR_REF       Property Row 中保存向量引用
6–255 非法
```

`validity_flags` 在 V1 没有独立语义，必须写 0。投影是否有效由 `inline_property_state_bitmap` 的两位状态决定；读到非 0 视为损坏。

Canonical Edge Slot的共同前缀和物理偏移为：

```c
typedef struct st_graph_edge_slot_0 {
    graph_edge_meta_t meta;         /* offset 0  */
    graph_vid_t src_vid;            /* offset 16 */
    graph_vid_t dst_vid;            /* offset 24 */
    rowid_t property_rowid;         /* offset 32 */
} graph_edge_slot_0_t;              /* 40B */

typedef struct st_graph_edge_slot_8 {
    graph_edge_slot_0_t base;       /* offset 0  */
    uint8 inline_values[8];         /* offset 40 */
} graph_edge_slot_8_t;              /* 48B */

typedef struct st_graph_edge_slot_16 {
    graph_edge_slot_0_t base;       /* offset 0  */
    uint8 inline_values[16];        /* offset 40 */
} graph_edge_slot_16_t;             /* 56B */

typedef struct st_graph_edge_slot_24 {
    graph_edge_slot_0_t base;       /* offset 0  */
    uint8 inline_values[24];        /* offset 40 */
} graph_edge_slot_24_t;             /* 64B */
```

编号 `21 EDGE Inline Properties` 在逻辑关系图中列于 `22` 之前，但物理上放在40B公共前缀之后，使四个档位共享相同的Meta、端点和Property RowID偏移。

`17 Edge Page` 统一使用 `PAGE_TYPE_GRAPH_EDGE`，不为 40B、48B、56B、64B 分别增加 Page Type。具体页面类别由以下字段共同确定：

```text
graph_id
+ PAGE_TYPE_GRAPH_EDGE
+ edge_type_id
+ schema_layout_id
+ edge_format_version
```

页面头持久化上述全部身份字段以及 `slot_size` 和 `slots_per_page`。同一页面中的所有Slot必须具有相同的Edge Type、Schema Layout和Slot宽度；页面清空后这些字段也不可改变。`edge_type_id` 虽然可以通过 `schema_layout_id` 查询，仍冗余保存在页头中，用于恢复、页面转储和损坏校验。

`17/18` 的完整页面布局为：

```text
page_head_t
graph_page_identity_t
graph_edge_page_header_t
fixed PCR ITL array
allocation bitmap
fixed canonical edge slots
page_tail_t
```

`18 Edge Page Header` 的类型扩展部分为32B：

```c
typedef struct st_graph_edge_page_header {
    uint8  edge_format_version;     /* V1=1 */
    uint8  header_bytes;            /* V1=32 */
    uint16 schema_layout_id;
    uint32 edge_type_id;
    uint16 slot_size;               /* 40/48/56/64 */
    uint16 slots_per_page;          /* 必须 <= 256 */
    uint16 used_slots;
    uint16 free_hint;
    uint16 bitmap_offset;
    uint16 bitmap_bytes;
    uint16 itl_offset;
    uint16 slot_area_offset;
    uint8  itl_count;
    uint8  itl_capacity;
    uint16 flags;
    uint8  reserved_zero[4];
} graph_edge_page_header_t;         /* 32B */
```

Vertex Page Header 的 `flags` 在 V1 必须为 0。Edge Page Header 的 `flags` 只使用低 2 位，其余位必须为 0：

```text
bit 0  IN_FREE_DIRECTORY  页在某个空闲桶中
bit 1  CHECKED_OUT        已被一个事务弹出，尚未归还
bit 2–15 保留
```

`IN_FREE_DIRECTORY` 与 `CHECKED_OUT` 不能同时为 1。两位都为 0 表示这页没有可分配槽，也不在目录中。页面的槽状态仍由 Bitmap、`used_slots`、`free_hint` 和 Slot Meta 表达。

EID的8-bit `slot_id` 允许0–255，页面格式化时必须验证 `slots_per_page <= 256`。Allocation Bitmap是Slot复用和恢复扫描的物理分配依据；边的查询可见性仍由Meta、ITL和Undo决定。

Edge Allocation Bitmap固定放在预留PCR ITL数组之后、Canonical Edge Slot Array之前：

```text
itl_offset =
    sizeof(page_head_t)
  + graph_page_identity_t.identity_bytes
  + graph_edge_page_header_t.header_bytes

bitmap_offset =
    itl_offset
  + itl_capacity * sizeof(pcr_itl_t)

bitmap_bytes =
    ceil(slots_per_page / 8)

slot_area_offset =
    align8(bitmap_offset + bitmap_bytes)
```

Edge Slot也使用 `bitmap[slot_id >> 3]` 和 `1U << (slot_id & 7)` 的LSB-first位序。0表示未分配，1表示已分配、等待安全回收或永久退休；最后一个字节超出 `slots_per_page` 的尾部保留bit初始化为1，且不计入 `used_slots`。`used_slots` 等于有效Slot范围内的置位数，不等于当前可见边数。

`free_hint`只是可陈旧的扫描起点。插入在Page Latch下从Hint开始并最多回绕一次，以Bitmap找到Slot `n`；分配完成后，满页写 `UINT16_MAX`，否则写 `(n + 1) % slots_per_page`。首次分配generation为1，复用时递增且禁止从 `UINT16_MAX` 回绕。

删除边时先保留Bitmap bit并依赖Edge Meta、ITL和Undo提供旧版本可见性。只有删除事务已提交且不会回滚、旧快照结束并且Undo不再需要该Slot后，才能在同一Page Latch和Redo原子单元中清bit、递减 `used_slots`、保留generation并降低Hint。generation已经为 `UINT16_MAX` 时设置Edge Meta `RETIRED`，保持bit和 `used_slots`不变并永久禁止复用。

Edge Page读取和恢复必须执行与Vertex Page相同的精确Offset、长度、尾部bit、`used_slots/free_hint`和RETIRED校验，并额外验证 `slots_per_page <= 256`。Edge Slot初始化、Bitmap置位、计数和Hint更新也必须属于同一Page Latch和Redo原子单元。

每个 Virtual Partition 使用一个逻辑 Edge Segment，内部页面可以属于不同 Edge Type 和Layout。Segment按Layout和剩余空槽比例登记仍有空槽的页。EID中的 `logical_page_no` 通过Extent Map计算物理 `page_id`，再使用页面头中的固定 `slot_size` 计算：

```text
slot_address = slot_area + slot_id * slot_size
```

随后校验 Slot generation。这样不同Edge Type可以使用不同槽宽，同时保持EID直接定位。

### 9.1 空闲边页目录

`free_layout_directory` 是第一张 `PAGE_TYPE_GRAPH_FREE_DIR` 索引页的逻辑页号。Edge Segment 和 Adjacency Directory Segment 使用它。Vertex Segment 第一期写 0，第二期的回收集合也用这种页，见第 8.2 节。Adjacency Data Segment 写 0。空闲页号不写进 Edge Page Header，避免为了空闲链改变 32B 边页头。

目录有两种角色，页头相同：

```c
typedef struct st_graph_free_dir_header {
    uint8  free_dir_format_version; /* V1=1 */
    uint8  header_bytes;            /* V1=32 */
    uint8  page_role;               /* 1=INDEX，2=STACK */
    uint8  flags;                   /* V1=0 */
    uint32 graph_id;
    uint32 segment_id;
    uint16 schema_layout_id;        /* STACK 页；INDEX 页写 0 */
    uint16 slot_size;               /* STACK 页；INDEX 页写 0 */
    uint16 entry_count;
    uint16 entry_capacity;
    uint32 next_logical_page_no;    /* UINT32_MAX 表示链尾 */
    uint8  itl_count;               /* V1=0 */
    uint8  itl_capacity;            /* V1=0 */
    uint8  bucket_id;               /* STACK 页：边段 0–3，邻接目录段 0–7；INDEX 页写 0 */
    uint8  reserved_zero;
    uint32 reserved_zero2;
} graph_free_dir_header_t;          /* 32B */
```

索引页为每个 `(schema_layout_id, slot_size, bucket_id)` 保存一项：

```c
typedef struct st_graph_free_dir_index_entry {
    uint16 schema_layout_id;
    uint16 slot_size;
    uint8  bucket_id;               /* 边段 0–3，邻接目录段 0–7 */
    uint8  flags;                   /* V1=0 */
    uint16 reserved_zero;
    uint32 page_count;              /* 本桶页数，每页最多一项 */
    uint32 head_logical_page_no;    /* UINT32_MAX 表示空桶 */
} graph_free_dir_index_entry_t;     /* 16B */
```

栈页的负载是 `uint32 logical_page_no[entry_capacity]`。一条链只保存同一个 Layout、槽宽和桶。`entry_count` 是栈顶。栈页满了就再分配一张栈页并更新对应索引项的 `head_logical_page_no`。`entry_capacity` 在格式化时固定，数组不向 ITL 区域生长。同一个逻辑页号在全部桶中最多出现一次。

边页按可分配槽占 `slots_per_page` 的比例分四桶。可分配槽是位图中为 0 的槽，退休槽保持为 1，不计入。分配从桶 3 向桶 0 查找第一条非空链：

```text
allocatable = slots_per_page - used_slots
allocatable == 0                         不进入目录
allocatable * 4 <= slots_per_page        桶 3，最满
allocatable * 2 <= slots_per_page        桶 2
allocatable * 4 <= slots_per_page * 3    桶 1
其余                                     桶 0，最空
```

弹出的是桶的栈顶，因此并发事务拿到不同的边页。归还时压回目标桶的栈顶，单写时会继续填满同一页。页被弹出后不留在错误的桶里；下一次从该桶取到它时，按当时的位图放回正确的桶。不在栈中间删除页号。

弹出和归还各是一个独立的原子日志操作，和堆表修改空闲页映射的做法相同：只写 Redo，不写用户事务的 Undo，也不占空闲目录页的 ITL。事务回滚不改目录页上的栈。栈顶是多个事务共用的，回滚时写回旧栈顶会丢掉别的事务压入的页号。

1. 先读出最满的非空桶的栈顶页号，再按 `page_id` 顺序持有空闲目录页和这张边页；栈顶已经变了就重来。同一个原子操作弹出这一页，把边页标志从 `IN_FREE_DIRECTORY` 改成 `CHECKED_OUT`，并为本事务在这张边页上占一个 ITL，写 `RD_GRAPH_FREE_POP`。边页没有可用的 ITL 时把它留在栈顶，改试更空的下一个桶；所有桶都占不到，就格式化一张新页。然后释放这两张页。
2. 按第 16.5 节的 `page_id` 顺序获取边页和其他数据页，在边页上分配槽。
3. 释放数据页后，再按 `page_id` 顺序同时持有目录页和该边页，重读位图。仍有可分配槽就把页压入对应桶并改回 `IN_FREE_DIRECTORY`；没有可分配槽就清除两位标志。写 `RD_GRAPH_FREE_PUSH`。语句失败或事务回滚时，会话先归还手里还没归还的页。
4. 安全回收或事务回滚使一页重新出现可分配槽时，只有标志两位都是 0 才压入目录。`CHECKED_OUT` 的页由弹出它的事务归还，别的事务不再压入。两位同时为 1 视为损坏。
5. 实例崩溃会留下没有人归还的 `CHECKED_OUT` 页。第 1 步占的 ITL 用来认出它们：页是 `CHECKED_OUT`，而页上每个 ITL 的事务都已经结束，说明弹出它的事务没有归还就结束了。持有这张页 X 闩的写入、回滚或回收发现这种情况时，按当前位图把它归还。

回滚之后，一页可能留在和实际空槽数不符的桶里。这不算损坏，下一次从该桶取到它时按当时的位图放回正确的桶。归还前先释放已经持有的数据页，再只把空闲目录页和这一张数据页按 `page_id` 顺序重新取齐，避免一边持有顶点页或邻接页、一边等待目录页。

Adjacency Directory Segment 复用同一页格式，键是 `schema_layout_id=0`、`slot_size=0` 和桶号。共享目录页不混方向，所以桶也按方向分开：OUT 页用桶号 0–3，IN 页用桶号 4–7，每个方向的四档按第 10.3 节的剩余字节划分。取页和归还都只在本方向的四条链里进行。边段的 `schema_layout_id` 从 1 起编，不会占用这八条键。

规范边是属性事实来源。出邻接和入邻接中的属性是为遍历准备的副本。

`flags` 表示已使用、已删除、永久退休、存在属性行、存在出邻接副本、存在入邻接副本、时态边、关联向量和迁移状态。`property_mode` 表示属性位于规范槽、规范槽加属性行、仅属性行、LOB 或向量引用。

跨分区边必须满足以下损坏校验规则：

```text
Canonical Edge所在Virtual Partition == src_vid.virtual_partition_id
OUT Adjacency所在Virtual Partition    == src_vid.virtual_partition_id
IN Adjacency所在Virtual Partition     == dst_vid.virtual_partition_id
EID.virtual_partition_id              == src_vid.virtual_partition_id
OUT Entry.neighbor_vid                == dst_vid
IN Entry.neighbor_vid                 == src_vid
```

## 10. 邻接目录

### 10.1 作用

`14 Adjacency Directory` 是顶点级 Edge Type 路由表：

```text
(vertex, direction, edge_type)
    → format、count、schema、sort、shard policy、root
```

它解决以下场景：

- 一个顶点同时拥有 `CLICKED`、`SEARCHED`、`MANAGES` 等多种边；
- OUT 与 IN 的属性宽度、排序和过滤方式不同；
- 优化器需要按 Edge Type 读取度数；
- 超级节点需要保存大量分片入口；
- 在线重建时原子切换根指针；
- 每种边独立选择 Schema Layout、排序和分片策略。

如果所有边共用一个邻接指针，查询 `MANAGES` 时可能扫描大量 `CLICKED` 边。目录让查询直接进入目标 Edge Type。

### 10.2 为什么不放进顶点槽

Edge Type 数量随顶点变化。把完整目录放进固定槽会浪费低度顶点空间，并在增加 Edge Type 时破坏 O(1) 槽定位。顶点槽只保留 12B 的 `09/10` 描述符。

### 10.3 四种物理形态

目录是逻辑对象。低度顶点不独占邻接页。一个方向上的低度边放进共页 Packed 对象，多个顶点的对象共用同一张目录页。对象变大后，这个顶点才获得自己的独占目录页和邻接数据页。

| 模式 | 场景 | 物理形式 |
|---|---|---|
| `DIRECT` | 单一 Edge Type 的独占邻接数据页 | 描述符直接指向邻接数据页。自动切换不进入此模式 |
| `PACKED_DIRECTORY` | 低度，一种或多种边 | 描述符指向共页上的本顶点对象 |
| `EXTERNAL_DIRECTORY` | 对象超过共页预算 | 本顶点独占的目录页 |
| `SUPERNODE_SHARDED` | 只有一种边，且度数超过阈值 | 仍是本顶点独占的目录页，这种边的目录项指向分片数组 |

外部目录项为 32B：

```c
typedef struct st_graph_adj_dir_entry {
    uint32 edge_type_id;
    uint8  direction;
    uint8  entry_format;
    uint16 shard_count;
    uint64 edge_count;
    graph_adj_locator_t root_locator;
    uint32 flags;
    uint16 schema_layout_id;
    uint8  shard_policy;
    uint8  sort_key_id;
} graph_adj_dir_entry_t;            /* 32B */
```

`entry_format` 与邻接项宽度对应，Directory Entry 和 Adjacency Data Page 使用同一编号：

```text
0 ENTRY_16    只有 16B neighbor_vid + EID
1 ENTRY_24    16B 基础项加 8B 方向 Inline Payload
2 ENTRY_32    16B 基础项加 16B 方向 Inline Payload
3–255 非法
```

`shard_policy` 的编号是：`0 HASH_NEIGHBOR`、`1 RANGE_NEIGHBOR`、`2 RANGE_TIME`、`3 EDGE_SUBTYPE`、`4 EDGE_TYPE_HASH`。未分片时写 0，同时 `shard_count=1`。`sort_key_id` 使用该目录项 `direction` 对应的排序字节。OUT 项复制 `out_sort_ordinal`，IN 项复制 `in_sort_ordinal`。编码是：

```text
0x00              这一边不排序
bit 7 = 1         这一边有排序键
bits 0–2          该方向自己的投影 ordinal 0–7
bits 3–6          必须为 0
其他组合          损坏
```

投影序号从 0 开始，并且只编号这一边的 Inline 投影。OUT 的序号 0 和 IN 的序号 0 可以是不同属性。`CLICKED` 两边都按各自的 `timestamp` 降序时，两边的字节都是 `0x80`。只给一边写 `SORT BY` 时，另一边是 `0x00`。字节 0 只表示这一边不排序，不能再表示“按第 0 号投影排序”。

升降序放在目录项 `flags` 的 bit 0：0 是升序，1 是降序。`sort_key_id == 0x00` 时这一位必须为 0。`flags` bit 0 必须等于该方向的 `sort_desc`。bit 1 是 `MIGRATING`：为 1 时 `root_locator` 指向迁移对象，这种边正在按第 14 节搬到新的分片组。`flags` 的其余位在 V1 必须为 0。项的分配和删除状态仍放在 Side Slot 中。

排序属性必须出现在这一边的 Inline 投影里，第一期每一边只有一个排序键。状态 `00` 的 NULL 在升序时排在所有值之后，降序时排在所有值之前。状态 `01` 按该投影的编码类型做数值比较：有符号整数按有符号比较，无符号整数按无符号比较，浮点按 SQL 的比较规则。不能按字节序比较，否则有符号时间的负数会排到正数后面。状态 `10` 的 Inline 字节不参与比较，插入和改位置时按规范原值决定位置。

Directory和Adjacency Data都采用带generation和ITL的8B Side Slot：

```c
typedef struct st_graph_adj_object_slot {
    uint16 object_offset;
    uint16 object_length;
    uint16 generation;
    uint8  itl_id;
    uint8  flags;                    /* 低 4 位是状态，高 4 位是对象种类 */
} graph_adj_object_slot_t;           /* 8B */
```

Side Slot `flags` 的低 4 位是状态：`bit 0 ALLOCATED`、`bit 1 DELETED`、`bit 2 MOVED`、`bit 3 COPIED`。`graph_adj_slot_t` 使用相同的四位。`MOVED` 只表示页面整理后的偏移已经改变，Locator 仍使用原来的 `object_slot` 和 `generation`。`COPIED` 只用在邻接数据页上，表示这条邻接项在迁移的新结构里已经有一份，用法见第 14 节；目录页上这一位必须为 0。

目录页 Side Slot 的高 4 位是对象种类。读取先看种类，再按对应的结构解析，不靠长度或上下文猜：

```text
0     非法
1     DIR_ENTRY     一条 graph_adj_dir_entry_t，32B
2     OWNER_LISTS   共页上一个顶点一个方向的对象：主人头加一个或多个小列表
3     TYPE_LIST     独占目录页上一种边的小列表：列表头加邻接项
4     SHARD_ARRAY   graph_adj_shard_entry_t 数组，项数等于目录项的 shard_count
5     MIGRATION     一个 graph_adj_migration_t，32B
6–15  非法
```

邻接数据页 `graph_adj_slot_t` 的高 4 位必须为 0。共页上只允许 `OWNER_LISTS`，独占目录页上只允许其余四种。

独占目录里每种边恰好有一条 `DIR_ENTRY`，按边类型查找时只比较这一种对象。小列表、分片数组和迁移对象都由自己的目录项到达，不靠枚举页面发现。目录项的 `root_locator` 有四种指向：

| `root_locator` | 指向 | 目录项上的其他字段 |
|---|---|---|
| `object_slot = UINT16_MAX` | 这种边的邻接数据页链的第一页 | `shard_count = 1` |
| 对象槽，种类 `TYPE_LIST` | 本目录链上的小列表 | `shard_count = 1` |
| 对象槽，种类 `SHARD_ARRAY` | 本目录链上的分片数组 | `shard_count > 1` |
| 对象槽，种类 `MIGRATION` | 迁移对象 | `flags` 的 `MIGRATING` 为 1；`shard_count` 和 `shard_policy` 仍描述旧结构 |

`object_slot` 是稳定数组下标，页面整理只能修改 `object_offset`，不能改变Slot编号和generation。Directory Entry的MVCC归属于对应Side Slot，不在32B Payload中重复保存ITL。

`PAGE_TYPE_GRAPH_ADJ_DIR` 页面由以下部分组成：

```text
page_head_t
graph_page_identity_t
graph_adj_dir_page_header_t
directory/packed/shard/migration object payloads →
free space
← graph_adj_object_slot_t array
← PCR ITL array
page_tail_t
```

类型扩展头为36B：

```c
typedef struct st_graph_adj_dir_page_header {
    uint8  adj_dir_format_version;  /* offset 0,  V1=1 */
    uint8  header_bytes;            /* offset 1,  V1=36 */
    uint8  direction;               /* offset 2 */
    uint8  flags;                   /* offset 3 */

    graph_vid_t owner_vid;          /* offset 4 */

    uint16 object_count;            /* offset 12，Side Slot高水位 */
    uint16 live_object_count;       /* offset 14 */
    uint32 directory_version;       /* offset 16，固定32 bit */

    uint16 free_begin;              /* offset 20 */
    uint16 free_end;                /* offset 22 */
    uint8  itl_count;               /* offset 24 */
    uint8  itl_capacity;            /* offset 25 */
    uint16 reserved_zero;           /* offset 26 */

    graph_adj_locator_t next_page;  /* offset 28 */
} graph_adj_dir_page_header_t;      /* 36B */
```

前2B兼容前缀保持不变。`flags` 使用紧随前缀的第3字节，不占用兼容前缀。字段按“页面身份、对象统计、页内空间、后继页”排列，自然满足4B对齐，没有隐式填充。该格式尚未落盘，因此直接作为V1布局。

V1不保存 `directory_level` 和 `prev_page`。第一期目录不是多层树。没有 `SHARED` 的独占目录页，由该顶点这个方向的已发布根沿 `next_page` 到达全部目录页，空 Locator 表示链尾。这与邻接数据页只保留 `next_page` 的规则相同。拆分页或合并页时，从已发布根扫描得到前驱，只修改前驱的 `next_page`，并在 Undo 中记录旧值；不能从链中页反向查找前驱。独占目录页的扫描必须校验页头 `owner_vid`、`direction` 和 Page Generation，并拒绝回环。`directory_version` 与本次读到的根比较，规则见本节后文。

`SHARED` 页的 `next_page` 固定为空 Locator，不参与任何顶点的目录链。空闲共享页只出现在第 9.1 节的字节桶中。读取一个共页对象时只使用顶点 Locator 里的 `object_slot`，并校验页标志含 `SHARED`、页头 `owner_vid` 为 0、`directory_version` 为 0、对象主人等于当前顶点。所有仍被旧快照、缓存、Buffer Pin 或 DRC 引用的页面，在引用退出前不得回收。

`object_count` 是包含已删除Slot的高水位。读取枚举全部 `object_count` 个Side Slot，不能用 `live_object_count` 提前停止。`live_object_count` 必须小于或等于 `object_count`，只用于统计和一致性校验；两者不一致时以Slot数组为准并继续完整扫描。oGRAC页面最大32KB，页头、24B身份、36B目录头和页尾至少占用100B，最小目录对象为8B Side Slot加16B Payload。因此一页最多约1361个对象，远小于65535。两个计数都固定16 bit，增加到 `UINT16_MAX` 时返回错误，禁止回绕成0。

`flags` 固定8 bit：

```text
bit 0  PACKED             共页
bit 1  EXTERNAL           某个顶点某个方向独占的目录页
bit 2  SHARDED            V1 必须为 0
bit 3  MIGRATING          V1 必须为 0
bit 4  SHARED
bit 5  IN_FREE_DIRECTORY  仅 SHARED 页：剩余空闲达到 56B，且在对应字节桶中
bit 6  CHECKED_OUT        仅 SHARED 页：已被弹出，尚未归还
bit 7  reserved，必须为 0
```

页面角色只有两种，`PACKED` 与 `EXTERNAL` 互斥。共页同时置 `PACKED` 和 `SHARED`。独占目录页只置 `EXTERNAL`，页上有没有分片数组或迁移对象都一样。一张独占目录页可以同时放目录项、小列表、分片数组和迁移对象，页级标志表达不了这些，所以 `SHARDED` 和 `MIGRATING` 两位在 V1 不使用，对象是什么由 Side Slot 的种类决定。

`SHARED` 页的 `owner_vid` 必须为 0，`direction` 仍是 OUT 或 IN，不同方向不混在一页。页上每个对象保存自己的 `owner_vid`。没有 `SHARED` 的页由页头 `owner_vid` 表示唯一主人，bit 5 和 bit 6 必须为 0。这两位不能同时为 1。弹出、归还和“重新出现空闲”的规则与第 9.1 节的边页相同。共享页的归还条件是 `free_bytes >= 56`，并压入本方向按剩余字节划分的桶。邻接目录段使用 `schema_layout_id=0`、`slot_size=0` 的八条桶链，OUT 用桶号 0–3，IN 用桶号 4–7。V1 读到 bit 2、bit 3 或 bit 7 为 1 时把页面视为损坏。

共页的 `directory_version` 固定为 0。它不是某个顶点的目录发布号，读取时不和顶点目录版本比较。独占目录页和挂在其上的邻接数据页仍使用第 10.3 节的 32-bit 发布号。`DIRECT` 没有目录页，其邻接数据页的 `directory_version` 也写 0。

目录页使用与Adjacency Data Page相同的空间规则：

```text
header_end <= free_begin <= free_end
free_end <= 固定ITL区域起点
itl_count <= itl_capacity
```

`directory_version` 固定为 32 bit。它标识一条独占目录链，不表示“当前最新版本”。链的第一页在格式化时写下这个版本，挂到这条链上的后续目录页和 Adjacency Data Page 原样复制它。原地修改已发布链时不改这个号。只有发布另一条新链时，新链使用新的 `directory_version`，旧链保持原值，不能把旧页改写成新版本。新链的版本取这个顶点这个方向上一条独占链根页的版本加 1；此前没有独占链时取 1。0 留给共页和 `DIRECT`。分片和重分片不换目录链，新分片的邻接数据页挂在原来的链上，沿用原来的版本。

读取时，根取自本次按查询 SCN 读到的顶点槽版本。期望版本取这个根页面上的 `directory_version`，沿途页面必须等于它。查询 SCN 早于换链事务的提交 SCN 时，CR 顶点槽给出旧根，就只接受旧版本；新链已经发布也不改变这个比较。拿旧页去比目录上最新的版本，会把仍应可见的邻居判成损坏。共页和 `DIRECT` 页面写 0，不参加这个比较。它不代替 Locator `generation`、查询 SCN 或 `mapping_epoch`。不采用 16 bit：版本回绕后，旧目录页可能再次通过版本比较，造成邻居重复或丢失；写入旧页面还会破坏该方向的邻接结构。版本耗尽前必须证明该方向已经没有旧页面、缓存、Buffer Pin 和 DRC 响应，否则退休对应目录身份，禁止直接回绕复用。

共页上的一个对象只属于一个顶点的一个方向，种类是 `OWNER_LISTS`。顶点描述符指向它的 Side Slot。对象以主人头开始，后面是一种或多种边的小列表：

```c
typedef struct st_graph_shared_owner_header {
    graph_vid_t owner_vid;
    uint16 list_count;
    uint16 flags;                   /* V1=0 */
    uint32 total_edge_count;        /* 各列表 entry_count 之和 */
} graph_shared_owner_header_t;      /* 16B */

typedef struct st_graph_packed_adj_list_header {
    uint32 edge_type_id;
    uint16 schema_layout_id;
    uint16 entry_size;
    uint32 entry_count;
    uint8  sort_key_id;
    uint8  sort_desc;            /* 0 升序，1 降序；无排序键时必须为 0 */
    uint16 flags;                /* V1=0 */
} graph_packed_adj_list_header_t;    /* 16B，随后是 Adjacency Entry 数组 */
```

`total_edge_count` 必须等于各可见列表的 `entry_count` 之和；不一致时以列表为准继续扫描。`entry_count` 是这个小列表中的邻接项数量。主人头的 `flags` 和列表头的 `flags` 在 V1 都必须为 0。`sort_key_id == 0x00` 时 `sort_desc` 必须为 0，否则页面损坏。列表的 `sort_key_id` 和 `sort_desc` 必须等于该页方向在 `schema_layout_id` 中保存的排序键。列表的删除和版本由对象所在的 Side Slot 与 ITL 表达。共页对象内部的每条 Entry 没有独立 Side Slot。

页上只保存对象的当前版本。被覆盖的字节、Side Slot 的旧偏移和旧长度写入该对象 ITL 的 Undo。CR 与顶点槽相同：复制页面后按查询 SCN 应用 Undo。一次插入只占用新版本比旧版本多出来的字节，不在页上再留一份完整旧对象。

8KB 共页使用 16 个 ITL。页头、身份、36B 目录头、ITL 和页尾约占 484B。一条没有方向属性的边约占 56B：16B 主人头、16B 列表头、16B 邻接项和 8B Side Slot。一页大约容纳 130 个这样的一度顶点。百亿个一度顶点在一个方向上大约是 630GB，而不是每顶点独占一页的约 80TB。没有边的顶点不占用邻接页。

新版本负载不超过 2048B、每一类不超过 32 条，并且本页放得下时，不修改顶点槽：

1. 新版本字节数不超过对象现有区间：在原区间覆盖，Undo 保存被覆盖的字节。
2. 新版本更大，且对象紧邻空闲区间、空闲字节数不少于增长部分：向空闲区间延伸。
3. 新版本更大，但原区间无法延伸，空闲区间仍能放下整份新版本：把新版本写入空闲区间，Undo 保存旧版本字节和旧 `object_offset`、`object_length`，然后把原区间并入空闲。Side Slot 编号和 generation 不变。
4. 删除后该方向仍有可见边：缩短 `object_length`，把多出来的尾部并入空闲区间。Locator 不变。该方向已经没有可见边时，不保留空对象，按第 10.4 节回到 `NO_ADJACENCY`。

空闲区间是 `free_begin` 与 `free_end` 之间的单一区间，`free_bytes = free_end - free_begin`。热路径不搬动其他顶点的对象。已删除对象在旧快照结束后才整理回这个区间，再按当时的 `free_bytes` 归还到对应桶。

本页空闲区间放不下新版本，且新版本仍不超过 2048B、每一类仍不超过 32 条时，把当前对象写到另一张共页。Mode 保持 `PACKED_DIRECTORY`，不建 Migration 对象：

1. 先释放已经持有的数据页。然后只持有空闲目录页，按下面的字节桶取出一张 `free_bytes >= needed` 的共享页。`needed` 是新版本负载字节加一个 8B Side Slot。弹出后空间已经小于 `needed` 时，把页放回实际字节数对应的桶。连续 4 次都放不下，或从选定的桶向更空的桶都是空链，就格式化一张新的共享页。
2. 释放目录页后，按物理 `page_id` 升序重新持有旧共页、新共页、顶点页和这次还要修改的规范边页。新页写入含本次修改的当前对象。顶点 Locator 改为新 Side Slot，Mode 不变。`edge_count_hint` 不在换页时更新。
3. 旧 Side Slot 保持可读。旧快照通过顶点槽 Undo 仍定位到旧对象。这次 Locator 更新的 Undo 不再被任何快照需要之后，才回收旧 Slot 的负载，Redo 使用 `RD_GRAPH_UPDATE_BYTES`。回收前这段负载不算空闲。

第一次建立邻接、换页，以及下面的删光，才会更新顶点 Locator。此后能在原页完成的增删只修改共页对象、规范边槽和空闲目录。其他顶点的插入不搬迁本对象。

新对象和换页都从该方向的共享页空闲桶取页。并发事务弹出不同的页。最小对象是一条列表加一条邻接项，负载 48B，再加一个 8B Side Slot，共 56B。每个方向的共享页按剩余字节分四档。下面的档号 0–3 对 OUT 页就是桶号 0–3，对 IN 页是桶号 4–7：

```text
free_bytes < 56                         不进入目录
56 <= free_bytes < 256                  桶 3
256 <= free_bytes < 1024                桶 2
1024 <= free_bytes < 2056               桶 1
free_bytes >= 2056                      桶 0
```

2056B 是 2048B 对象负载加一个 8B Side Slot。取页时从「桶的上界不小于 needed」的最满桶开始，向更空的桶找第一条非空链。桶 3 的上界是 255，桶 2 是 1023，桶 1 是 2055，桶 0 没有上界。用完后按当时的 `free_bytes` 归还：达到 56B 就进入对应桶，否则离开目录。

独占目录页上的小列表可以继续使用 `graph_packed_adj_list_header_t`，但整页只有一个 `owner_vid`，不再加共页主人头。每个小列表是一个种类为 `TYPE_LIST` 的对象，由这种边的目录项指向。超过预算的边进入 Adjacency Data Page，那里的每条 Entry 使用独立 `graph_adj_slot_t` 和 ITL。

一种边分片之后，它的目录项指向一个种类为 `SHARD_ARRAY` 的对象，内容是 Shard Entry 数组：

```c
typedef struct st_graph_adj_shard_entry {
    uint16 shard_id;
    uint16 flags;
    uint32 lower_bound;
    uint32 upper_bound;
    uint64 edge_count;
    graph_adj_locator_t root_locator;
    uint32 route_epoch;
} graph_adj_shard_entry_t;           /* 32B */
```

`lower_bound/upper_bound` 按Shard Policy解释为Hash、VID范围或时间桶边界。`graph_adj_shard_entry_t.flags` 在 V1 必须为 0。`route_epoch` 是这一组分片边界的发布代次。一次扫描只用本次读到的目录项版本所指的那一组分片，不把迁移前后的两组边界混在一起。`directory_version` 只用来确认页面属于这条目录链，不拿它和目录上最新的版本比较。

迁移对象只在后台复制期间存在，种类是 `MIGRATION`：

```c
typedef struct st_graph_adj_migration {
    graph_adj_locator_t old_root;
    graph_adj_locator_t new_root;
    uint32 edge_type_id;
    uint16 new_shard_count;
    uint8  new_shard_policy;
    uint8  reserved_zero;
    uint32 route_epoch;
    uint8  old_mode;
    uint8  new_mode;
    uint16 flags;
} graph_adj_migration_t;             /* 32B */
```

迁移对象挂在一个发布点上。分片和重分片的发布点是这种边的目录项：目录项 `flags` 的 `MIGRATING` 置 1，`root_locator` 指向迁移对象，两者在同一条目录链上。离开 `DIRECT` 的发布点是顶点描述符：Mode 写 `MIGRATING`，Root 指向迁移对象。

对象里不保存切换 SCN。切换事务的提交 SCN 在它写页面的时候还不存在。查询读哪一个结构，由它按查询 SCN 读到的发布点版本决定：

- 读到的发布点带 `MIGRATING`：只读 `old_root`。分片个数和策略取目录项上的值，它们仍描述旧结构。
- 读到的发布点不带 `MIGRATING`：读它指向的根。

发布点是目录项时，这个版本由目录页的 CR 给出；是顶点描述符时由顶点页的 CR 给出。查询不把新旧两个结构拼起来读，也不需要按 EID 去重。

`edge_type_id` 是正在搬迁的边类型。`new_shard_count` 和 `new_shard_policy` 描述新结构，切换时写回目录项。`old_mode/new_mode` 是写入迁移对象时该方向的 Mode 和预计切换后的 Mode，使用顶点描述符中的邻接模式编号；切换事务按当时目录里的边类型个数决定实际写入的 Mode。`route_epoch` 标识这一次迁移，`flags` 和 `reserved_zero` 在 V1 必须为 0。写入方怎样同时维护新旧结构见第 14 节。

### 10.4 形态切换

第一期使用下面的默认规则。`PROMOTE_AT_DEGREE`、分片数和每片目标边数可以由第 17.5 节的 DDL 覆盖；Packed 晋升阈值先固定，确认基准后再考虑做成参数。

| 当前形态 | 触发条件 | 新形态 |
|---|---|---|
| `NO_ADJACENCY` | 该方向第一条边 | `PACKED_DIRECTORY`，对象放在共页 |
| `PACKED_DIRECTORY` | 新版本负载将超过 2048B，或其中一类 `entry_count` 将超过 32 | `EXTERNAL_DIRECTORY` |
| `DIRECT` | 同一方向出现第二种 Edge Type | `EXTERNAL_DIRECTORY` |
| `DIRECT` | 这唯一的 Edge Type 度数达到 `PROMOTE_AT_DEGREE`，默认 100000 | `SUPERNODE_SHARDED` |
| `EXTERNAL_DIRECTORY` | 目录页上某一类小列表将超过 32 条 | Mode 不变。这种边改挂邻接数据页 |
| `EXTERNAL_DIRECTORY` | 其中某一个 Edge Type 达到 `PROMOTE_AT_DEGREE` | 这种边的目录项改为指向分片数组。该方向只有这一种边时 Mode 改为 `SUPERNODE_SHARDED`，否则 Mode 保持 `EXTERNAL_DIRECTORY` |
| `SUPERNODE_SHARDED` | 同一方向出现第二种 Edge Type | `EXTERNAL_DIRECTORY`。同一事务加一条目录项并改 Mode，根和已有分片不动 |
| `EXTERNAL_DIRECTORY` 或 `SUPERNODE_SHARDED` | 已分片的边需要改变分片个数 | Mode 不变。按第 14 节重分片 |

第一条边不进入 `DIRECT`，因此不为一度顶点分配独占邻接页。`DIRECT` 仍然表示描述符直接指向单一 Edge Type 的邻接数据页，精确计数放在顶点 `edge_count_hint`；自动切换不产生这种形态，避免后续插入为了维护精确计数而串行在顶点页上。`EXTERNAL` 即使只有一种边，Directory Entry 的 64-bit `edge_count` 也只是提示，规则见第 8.1 节。

本页放得下的修改留在共页，放不下就换到另一张共页，规则见第 10.3 节。只有对象本身超过 2048B 或某一类超过 32 条时才进入独占目录页。超过阈值的那一类改挂到独占邻接数据页；仍低于阈值的其他类可以留在独占目录页的小列表中。只有一种边且度数达到阈值时，顶点 Mode 改为 `SUPERNODE_SHARDED`。多种边里只有一种达到阈值时，不把其他边一并分片。`EXTERNAL_DIRECTORY` 和 `SUPERNODE_SHARDED` 的根都是独占目录链的第一页，两者之间改 Mode 不搬数据。`SUPERNODE_SHARDED` 要求该方向恰好有一条目录项，并且它指向分片数组。`EXTERNAL_DIRECTORY` 没有这个限制：只有一种已分片的边而 Mode 仍是 `EXTERNAL_DIRECTORY` 也合法，读法相同。

默认分片是 `HASH(neighbor_vid)`，`MIN_SHARDS=16`，每片目标 65536 条，`MAX_SHARDS=256`。第一期不因为删除而从 `EXTERNAL_DIRECTORY`、`SUPERNODE_SHARDED` 或 `DIRECT` 自动退回更低形态，避免度数在阈值附近来回切换。`PACKED_DIRECTORY` 在该方向已经没有可见边时回到 `NO_ADJACENCY`：同一事务把对象槽标为删除，Locator 置空，`edge_count_hint` 写 0。这不经过 Migration 对象。再插入仍从共页建立第一条边。

切换有两种做法。

`PACKED→EXTERNAL`，以及独占目录页上的小列表改挂邻接数据页，由触发它的那个写入事务在同一事务里完成，不写迁移对象。要搬的对象不超过 2048B，并且整体只有一个 ITL，这个事务占住它之后，别的写入要等它结束。事务建好新的目录链或数据页，把全部邻接项写过去，再原子更新顶点的 Mode 与 Root，或者目录项的 `root_locator`。新目录链使用新的 `directory_version`，旧对象不改。查询 SCN 早于这个事务提交 SCN 时，CR 给出旧的顶点槽或旧的目录项，仍然读旧对象。等在旧对象上的写入在它提交后重新读顶点槽，写进新结构。这个事务回滚时，顶点槽和目录项恢复原值，新建的页作废。

分片和重分片要搬的边太多，放不进一个事务，使用第 14 节的迁移对象。共页之间的换页只更新 Locator。

## 11. 邻接项与三类 Inline Properties

### 11.1 邻接项

`16 Adjacency Entry` 的基础部分：

```c
typedef struct st_graph_adj_entry_base {
    graph_vid_t neighbor_vid;
    graph_eid_t eid;
} graph_adj_entry_base_t; /* 16B */
```

随后可追加该方向的 Inline Properties。页面格式记录：

```text
entry_size = 16B + direction_inline_size
```

`direction_inline_size` 当前支持 0B、8B 和 16B。

OUT/IN属性负载使用相同的两位状态编码，但状态位包含在方向预算内。0B档位没有Payload结构；8B和16B使用两个明确结构，避免零长度或负长度数组：

```c
typedef struct st_graph_adj_inline_payload_8 {
    uint16 inline_property_state_bitmap;
    uint8 encoded_values[6];
} graph_adj_inline_payload_8_t;      /* 8B */

typedef struct st_graph_adj_inline_payload_16 {
    uint16 inline_property_state_bitmap;
    uint8 encoded_values[14];
} graph_adj_inline_payload_16_t;     /* 16B */
```

因此 8B 负载实际提供 6B 编码值，16B 负载提供 14B 编码值，且每个方向最多定义 8 个 Inline 投影。Vertex/Edge Slot 的状态 Bitmap 位于 Meta 中，不占用各自 16B/24B Inline Value 区。

邻接页使用与Directory相同的8B Side Slot：

```c
typedef struct st_graph_adj_slot {
    uint16 entry_offset;
    uint16 entry_length;
    uint16 generation;
    uint8  itl_id;
    uint8  flags;
} graph_adj_slot_t;                  /* 8B */
```

它保存项偏移、长度、代次、PCR ITL和删除标志。`entry_length` 必须等于页面声明的 `16 + direction_inline_size`。独占邻接数据页只包含一个 `owner_vid + direction + edge_type`，因此项内不重复保存这些字段。共页对象不使用这种页面。

OUT和IN的Entry结构相同，但 `neighbor_vid` 语义不同：

```text
OUT Entry：neighbor_vid = dst_vid
IN Entry： neighbor_vid = src_vid
```

`neighbor_vid` 是完整64-bit VID，包含对方顶点的Virtual Partition；跨分区IN遍历不依赖当前顶点分区推测源点位置。

### 11.2 用户可见的三类属性

| 用户语法 | 编号 | 物理位置 | 用途 |
|---|---|---|---|
| `EDGE INLINE PROPERTIES` | 21 | 规范 Edge Slot | 无损值或可验证派生投影，用于按 EID 点查 |
| `OUT INLINE PROPERTIES` | 16 的出方向副本 | 出邻接项 | 正向遍历过滤 |
| `IN INLINE PROPERTIES` | 16 的入方向副本 | 入邻接项 | 反向遍历过滤 |
| 未声明 Inline | 25 | Edge Property Row | JSON、大对象、低频属性 |

同一逻辑属性定义一次，通过三个存储子句声明物理投影位置。OUT 与 IN 可以不同，例如点击边的正向查询需要权重，反向查询只需要时间和状态。

适合复制的属性是定长、高频过滤、低频更新、可压缩且选择性较高的属性。字符串、JSON、LOB、完整向量和高频计数进入属性行。

更新时，事务同时修改规范值和所有已配置副本：

```text
EDGE INLINE 中存在：更新 19
OUT INLINE 中存在：更新源顶点出邻接项
IN INLINE 中存在：更新目标顶点入邻接项
```

若属性只配置在 OUT 或 IN，或者 Inline 值由任意表达式派生、使用 `HASH32_VERIFY`、或配置 `OVERFLOW=WARNING`，其规范原值必须存放在 `25`。只有可逆、无损且使用 `OVERFLOW=REJECT` 的直接属性转换，才允许由 `21` 单独承担规范值。

被更新的属性是某一边的排序键时，EID 不变。新位置仍在同一张邻接页，就只调整该页的顺序数组。新位置落到另一页，同一事务在目标页插入这条邻接项，并把原槽标为删除。

### 11.3 页面过滤

`15 Adjacency Data Page` 的页面布局为：

```text
page_head_t
graph_page_identity_t
graph_adj_data_page_header_t
Adjacency Entry payloads →
free space
← graph_adj_slot_t array
← PCR ITL array
page_tail_t
```

Phase 1类型扩展头为56B，不持久化Zone Map、Bloom Filter或页面级失效投影掩码：

```c
typedef struct st_graph_adj_data_page_header {
    uint8  adj_data_format_version; /* V1=1 */
    uint8  header_bytes;            /* V1=56 */
    uint16 schema_layout_id;
    graph_vid_t owner_vid;
    uint32 edge_type_id;
    uint8  direction;
    uint8  entry_format;
    uint16 shard_id;
    uint16 shard_count;
    uint16 entry_size;
    uint16 slot_count;
    uint16 ordered_count;           /* 顺序数组的长度；没有排序键时为 0 */
    uint32 live_count;
    uint32 flags;
    graph_adj_locator_t next_page;
    uint32 directory_version;       /* 等于所属链根页的版本；DIRECT 和共页写 0 */
    uint16 free_begin;
    uint16 free_end;
    uint8  itl_count;
    uint8  itl_capacity;
    uint16 reserved_zero2;
} graph_adj_data_page_header_t;      /* 56B */
```

`free_begin` 是下一个 Entry Payload 的写入位置。没有排序键时，`free_end` 是反向增长的 Side Slot 数组起点，可用空间为 `free_end - free_begin`。有排序键时，`free_end` 指向顺序数组，紧挨在 Side Slot 的低地址一侧：

```text
order_bytes = ordered_count * 2
ordered_slot[i] 为 uint16 槽号
Side Slot 数组起点 = align8(free_end + order_bytes)
```

顺序数组的长度是 `ordered_count`。它包含所有还没有回收的槽，已经标删除、等待回收的项也在里面。查询按 `ordered_slot[0 .. ordered_count)` 扫描，不按槽号扫描，每一项仍按 Side Slot 的 ITL 判断可见性。插入先沿页链找到键应该落入的页，再在该页的顺序数组里二分，只挪动这个数组，邻接项本体仍写在 `free_begin` 之后。

删除只在 Side Slot 上写删除标记，不动数组。这样回滚删除时不需要在页上重新找 2 字节的空位，旧快照也能在原来的位置读到这一项。安全回收时才把槽从数组里拿掉，并把 `ordered_count` 减 1。

数组是页上所有事务共用的。Undo 不保存整个旧数组，只记录“放入了槽 n”或“挪动了槽 n”，回滚时按第 7.6 节在当前数组上做相反的操作。没有排序键的页不建这个数组，`ordered_count` 为 0。页面整理可以移动 Payload 并更新 Side Slot 中的 `entry_offset`，但不能改变稳定槽号和 generation。读取时必须满足：

```text
header_end <= free_begin <= free_end
ordered_count <= slot_count
有排序键时 align8(free_end + ordered_count * 2) <= 固定ITL区域起点
无排序键时 ordered_count == 0 且 free_end <= 固定ITL区域起点
itl_count <= itl_capacity
```

页链按同一个排序键排列。`timestamp DESC` 时链头是最新的页，新的时间戳插进链头。这一页放不下新项时拆成两页：拆开后的两页各自按键有序，较新的一半留在链头，较旧的一半接在它的 `next_page` 上。两页保持原来的 `owner_vid`、方向、Edge Type、`shard_id` 和 `directory_version`。页集合因此变化时，按第 16.5 节释放数据页闩锁后重试。升序链则把最小键放在链头，新键落在范围覆盖它的那一页。

按键顺序扫描时可以停。降序链上，某一页的第一条已经小于下界，这一页的其余项和后面的页都更旧，不再打开。升序链上，某一页的第一条已经大于上界，就停止。状态 `10` 的项在比较前先取规范原值，不能因为它的 Inline 字节无效而把它排错或跳过。

`slot_count` 是 Side Slot 高水位。恢复和校验仍逐个检查这些槽，不能用 `live_count` 代替槽高水位。`live_count` 是这一页当前版本里没有标删除的项数。有排序键时它不超过 `ordered_count`。插入和删除在同一事务里加减它，回滚做相反的加减。它只描述这一页，不代替目录或分片上的提示计数。`shard_id` 从 0 开始，未分片页面的 `shard_id=0` 且 `shard_count=1`。`flags` 在 V1 必须为 0；页面身份由 `owner_vid`、`direction`、`edge_type_id` 和 `shard_id` 校验。

`next_page` 形成同一个 `(owner_vid, direction, edge_type_id, shard_id)` 的页面链。每次进入页面必须校验这些字段、Schema Layout 和 Page Generation。从独占目录链进入的页，`directory_version` 必须等于本次读到的根页上的版本。`DIRECT` 页和共页的 `directory_version` 为 0，不做这个比较。

Phase 1查询扫描页内可见Adjacency Entry及其Inline状态，不能依赖页面级范围或集合摘要跳页。Zone Map、Bloom Filter和 `invalid_projection_mask` 只有在基准测试证明收益后，才作为 `adj_data_format_version=2` 的追加字段引入；V2必须增加 `header_bytes` 并注册精确长度。已有V1页面通过后台整页重写升级，不能在原Header中原地扩展。启用V2前仍受集群兼容矩阵和全节点写入门禁约束。

Directory Entry 和 Shard Entry 的 `edge_count` 是保守提示，不决定 MVCC 可见性。提示偏小或为 0 都不能跳过可能可见的数据；恢复时可以根据可见 Entry 重新计算。数据页的 `live_count` 随该页的插入和删除在同一事务里更新。每个Vertex、Canonical Edge、Directory Object和External Adjacency Entry分别通过所在页面的Side Slot或Meta引用PCR ITL；Packed List整体使用一个Object Slot。创建一条边时这些记录可以使用不同页内ITL编号，但必须属于同一个数据库事务。

### 11.4 时间 Inline 类型

第一期不提供 `UINT32_DELTA`。只提供 `INLINE_TIME32` 和 `INLINE_TIME64`。所有 Inline CAST 目标类型都使用 `INLINE_` 前缀，避免与顶点、边属性声明中的 `TIMESTAMP`、`INTEGER` 等普通 SQL 类型重名。`HASH32_VERIFY` 是预过滤函数，可见结果类型仍是 `INTEGER`，不是另一种列类型。

时间投影写成：

```sql
CAST(timestamp AS INLINE_TIME32 WITH (
    BASE = TIMESTAMP '2020-01-01 00:00:00+00:00',
    UNIT = SECOND,
    OVERFLOW = REJECT
))
```

`INLINE_TIME32` 保存相对显式 Base 的有符号 32-bit 时间差，`INLINE_TIME64` 保存有符号 64-bit 时间差。`BASE` 和 `UNIT` 必填：

- `BASE` 必须是带明确时区或已经规范化时区的时间字面量；
- 禁止 `GRAPH_EPOCH`、`now()`、`current_time`、序列值、会话变量等动态来源；
- `UNIT` 是 `SECOND`、`MILLISECOND`、`MICROSECOND` 等明确单位；
- 编码公式是 `CAST(time_expression - base AS int32/int64)`；
- Base 写入 Schema Layout，创建后不可变，修改 Base 创建新 Layout 版本。

动态 Base 会使同一属性在不同写入时刻产生不同语义，并可能在更新后让已有 Inline 值失效，因此禁止使用。

### 11.5 通用数值 Inline 表达式

第一期不提供 `FIXED32_2`、`FIXED64_2`、`UINT8`、`UINT32_DELTA` 等业务语义 Codec。数值 Inline 统一使用扩展 CAST：

```sql
CAST(expression AS INLINE_INT32 WITH (
    BASE = 0,
    OVERFLOW = REJECT
))
```

支持的目标类型包括：

```text
INLINE_INT8 / INLINE_UINT8
INLINE_INT16 / INLINE_UINT16
INLINE_INT32 / INLINE_UINT32
INLINE_INT64 / INLINE_UINT64
INLINE_FP32 / INLINE_FP64
```

`expression` 可以引用当前顶点或边的多个属性并使用现有确定性表达式。编码公式是：

```text
encoded = CAST(expression - base AS inline_numeric_type)
```

`BASE` 可省略，默认是目标类型的零值；指定时必须是不可变数值常量。转换、舍入、NaN 和无穷处理遵循现有 SQL CAST 规则，但超出目标类型范围时使用本节定义的 `OVERFLOW` 策略。

允许任意表达式不代表优化器可以任意改写谓词。Inline 投影保存规范化表达式 AST。只有查询中出现相同规范化表达式，或者优化器能证明转换可逆且保持比较顺序时，才使用该 Inline 投影做过滤；否则回读规范原值。

禁止在 Inline 表达式中使用：

- `now()`、`current_time` 等时间相关函数；
- 随机函数、序列和会话状态；
- 子查询、聚合、窗口函数；
- 外部表或其他顶点、边的属性；
- 未标记为确定性的用户函数。

### 11.6 Overflow 语义与失效值

所有 `INLINE_TIME*`、`INLINE_INT*`、`INLINE_UINT*` 和 `INLINE_FP*` 目标类型支持：

```text
OVERFLOW = REJECT | WARNING
```

默认是 `REJECT`。

`REJECT` 表示转换溢出或失败时拒绝整条 SQL，事务不得留下部分 Vertex、Edge 或 Adjacency 修改。

`WARNING` 表示规范原值写入成功，但对应 Inline 投影失效：

1. 将 Vertex/Edge Meta 或 OUT/IN 负载中对应投影的两位状态设置为 `10`；
2. 保留或写入 Property Row 中的规范原值；
3. 返回 SQL Warning；
4. 查询命中该项时批量回读规范原值，再执行原始谓词。

状态 `00` 表示逻辑 NULL，不需要回读；状态 `01` 才允许直接解码 Inline 字节。状态 `10` 不能被当作 NULL 或“不匹配”。

OUT/IN `inline_property_state_bitmap` 属于8B或16B方向负载预算，不额外扩大Entry。Phase 1没有页面级 `invalid_projection_mask`，执行器必须逐Entry识别状态 `10` 并回读规范值。未来V2页面摘要也只能跳过状态 `01` 的值，不能因摘要不匹配而跳过状态 `10` 的Entry。

`WARNING` 保证SQL成功和结果正确，但可能降低查询性能。精确失效计数由后台统计扫描写入Catalog统计，不属于Adjacency Page持久化头；系统视图基于该统计暴露每个Inline投影的失效率，超过阈值时建议修改Base、目标类型或移除该投影。

### 11.7 `HASH32_VERIFY`

提供确定性函数：

```sql
HASH32_VERIFY(expression1, expression2, ...)
```

它将一个或多个表达式映射为 32-bit Hash，适合复合键等值预过滤。函数采用固定版本的持久化 Hash 算法和规范序列化：

- 参数顺序参与 Hash；
- 每个参数包含类型标签、NULL 标记和长度，禁止字符串简单拼接；
- 字符串遵循声明的字符集和 Collation 规范化；
- 时间统一到 Schema 声明的时区和精度；
- Hash 算法版本记录在 Schema Layout 中，跨节点和升级保持一致。`hash_algo_version=1` 表示对规范字节串调用内核 `cm_hash_raw`。函数实现变化时必须增加版本号，旧 Layout 仍使用原来的版本。

`HASH32_VERIFY` 永远不是规范值。Hash 命中后必须读取原始表达式涉及的属性并执行原谓词验证。它不能单独用于唯一约束、外键、排序或范围过滤。

示例：

```sql
HASH32_VERIFY(tenant_id, campaign_id) AS tenant_campaign_hash
```

查询优化器只有在能保留并执行原始 `(tenant_id, campaign_id)` 等值条件时才能使用该 Hash。用户可见 SQL 类型是 `INTEGER`，物理上按 32 bit 原始位模式保存。

### 11.8 Inline 字节排列与 Schema Layout

多个 Inline 值按投影 ordinal 从小到大紧凑存放，小端，字段之间不补齐。顶点和规范边的两位状态在 Meta 中，不占 `inline_values`。OUT/IN 负载的前 2B 是状态位图，紧随其后的编码值同样紧凑排列。预算末尾未使用的字节写零。

不按 2、4 或 8 字节对齐。8B、16B 和 24B 预算里，对齐填充会占掉很大比例；当前平台上一次非对齐的 4B 或 8B 读取相对一次页面访问可以忽略。广告图顶点示例的 16B 预算按下面的偏移解码：

```text
offset 0   status            INLINE_INT8    1B
offset 1   region_id         INLINE_UINT16  2B
offset 3   user_level        INLINE_INT32   4B
offset 7   last_active_time  INLINE_TIME64  8B
offset 15  未使用，写 0
```

点击边的 16B EDGE INLINE 则是 timestamp 8B、weight 4B、status 2B、device_type 2B，从 offset 0 连续排放。

`schema_layout_id` 指向一份不可变的布局记录，列在 `SYS_GRAPH_SCHEMA_LAYOUT` 和 `SYS_GRAPH_INLINE_PROJ`。编号在图内统一从 1 递增，0 非法。顶点布局和边布局共用这一把计数器，DDL 在 Catalog 锁下取当前最大值加 1。一份边布局同时描述 EDGE、OUT、IN 三类投影，并分别保存 OUT 和 IN 的排序键；一份顶点布局只描述顶点投影，四个排序列写 0。记录创建后不修改表达式、目标类型、Base、单位、溢出策略、编码宽度、Hash 版本和排序键。变更布局或排序时分配新的 `schema_layout_id`。

## 12. Inline Edge 的取舍

Inline Edge 能让低度拓扑查询在读到 `05` 后直接获得 `12 neighbor_vid`，减少一次邻接页访问。它不能高效支持复杂边属性过滤；一旦复制较多属性，顶点槽会迅速变大。

100 亿顶点下，图级槽宽对空间影响显著：

| 图级布局 | 顶点槽 | 原始槽空间量级 |
|---|---:|---:|
| `COMPACT` | 48B | 约 480GB |
| `INLINE_8` | 56B | 约 560GB |
| `INLINE_16` | 64B | 约 640GB |

此数量未计入页头、ITL、空洞和副本。更大的槽还会降低顶点页缓存密度。

因此默认值为：

```text
Vertex Inline Size = 0B
Vertex Slot = 48B
Inline Edge Capacity = 0
低度邻接 = 多个顶点共用的 Packed 页
普通邻接 = 独占目录页和带 OUT/IN Inline Properties 的邻接页
超级节点 = 分片邻接段
```

第一期包括 `BELONGS_TO`、`CREATED_BY` 和低度 `CLICKED` 在内的边，都先进入共页 Packed 对象。对象超过 2048B 或 32 条后，该顶点才进入独占邻接页。本页空间不够时换到另一张共页，不因为邻页挤满而提前独占。能在原页完成的后续插入不回写顶点槽，因此不为了维护顶点槽计数而争抢顶点页 X Owner。

未来若启用 Inline Edge，它没有独立 ITL，其变化记录在顶点槽版本和Undo中；同一顶点槽上的内嵌边更新会串行化。第一期因此把低度边放在共页对象中，而不是放进顶点槽。

## 13. 属性页

`23 Property Data Page` 复用 PCR Heap，不在行头和列值之间插入私有的 24B 图身份头。堆行已经有自己的 `row_head_t`、NULL 位图、变长列和 LOB Locator。再插入一层私有头会让普通堆扫描把这 24B 当成用户列，也重复保存堆行自己已经知道的行长。

每个顶点类型、每个边类型各有一张普通 PCR 堆表，表号记在对应的类型 Catalog 中。冷属性、JSON、Label 附加属性、审计信息和向量 ID 都是这张表的普通列。大对象继续用 LOB，向量本体仍在后续独立的 Vector Segment 中，图行只保存引用。

身份校验做成系统列，而不是页格式：

| 系统列 | 类型 | 作用 |
|---|---|---|
| `owner_id` | `UINT64` | 顶点行存 VID，边行存 EID |
| `owner_generation` | `UINT16` | 必须等于 `owner_id` 中的 generation |
| `schema_layout_id` | `UINT16` | 这一行写入时的布局；可以与槽的布局不同 |

`08` 和 `22` 仍保存现有 8B `rowid_t`。没有属性行时写 `INVALID_ROWID`。读取使用现有 PCR Heap 接口，并沿用堆行迁移链。取回行之后先比较身份：顶点行的 `owner_id` 必须等于槽的 VID，边行必须等于槽的 EID，`owner_generation` 必须等于该槽的 generation。这两个字段不匹配，视为损坏，不能把该行返回给其他顶点或边。

槽里的 RowID 在这条属性行存活期间不变，所以不存在“陈旧 RowID”这种正常情况：

- 行内更新变长时，PCR Heap 用行迁移链处理，行的 RowID 不变。
- 属性表是图的内部表，不接受用户直接执行的 DML，也不接受 `ALTER TABLE ... SHRINK SPACE` 这类会移动行、改变 RowID 的操作。
- 属性表需要整理时由图代码完成。同一事务插入新行、把槽里的 RowID 改成新行、删除旧行。按旧快照读的查询通过 CR 读到旧槽和旧行。

`schema_layout_id` 不要求与槽相等。槽和属性行的布局都必须属于同一个顶点类型或同一个边类型，并且都不是 0。两者可以一个仍是旧布局、一个已经是该类型更新后的布局。第 18.2 节把新布局才有的值先写入属性行、规范槽暂时保持旧布局时，用的就是这种组合。读取时槽用槽的布局解码，属性行用行上的布局解码，不能拿槽的布局去解释属性行。布局属于其他类型时视为损坏。业务表的物理位置继续单独缓存，并用业务主键校验。

这样 `ADD PROPERTY` 可以直接使用现有加列能力。图代码不需要教堆扫描器跳过私有前缀。

## 14. 超级节点

一种边超过配置度数后，它的目录项改为指向分片数组。该方向只有这一种边时，顶点 Mode 写成 `SUPERNODE_SHARDED`。分片策略包括：

- 按邻居 VID 哈希；
- 按邻居 VID 范围；
- 按时间范围；
- 按 Edge Subtype；
- 按 Edge Type 加邻居哈希。

默认按邻居 VID 哈希，使百万级邻接可并行扫描。时间窗口查询为主的边使用时间范围分片。

一个方向上的边不是一条溢出链。一种边分片之后，每个分片有自己的 `next_page` 邻接数据页链，分片之间靠 Shard Entry 并列。查询只打开本次读到的目录项版本所指的那一组分片里、边界覆盖目标的那些。

分片和重分片把一种边从旧结构搬到一组新分片。旧结构是一条邻接数据页链，或者一组旧分片。边太多，搬迁放不进一个事务，所以由后台分批复制。复制期间读和写都不停，写入方同时维护新旧两个结构：

```text
旧结构   搬迁期间一直完整。带 MIGRATING 的查询只读它
新结构   后台逐步补齐。切换之后的查询只读它
```

步骤如下。

1. 开始。一个事务在这条目录链上建好新的分片数组和每个分片的第一张邻接数据页，写入迁移对象，再把这种边的目录项置 `MIGRATING` 并指向迁移对象。新页沿用这条链的 `directory_version`，新分片项的 `route_epoch` 取旧值加 1。这个事务回滚时，新建的对象全部撤销。
2. 写入方怎样知道在搬迁。写入的每条语句都重新读目录项，不跨语句缓存。读的是最新的已提交版本；目录项上有未提交的修改时，按它的上一个已提交版本处理。读到 `MIGRATING` 就按第 3 步双写。
3. 双写。插入在同一事务里写旧结构和新结构各一份，旧结构那一份的 Side Slot 从一开始就带 `COPIED`。删除和修改先改旧结构的那一项；这一项带 `COPIED` 时，再按分片规则和 EID 在新结构里找到对应的项，做同样的修改。不带 `COPIED` 的项只改旧结构。修改排序键时，新旧两处各自按第 11.2 节的规则调整位置。在旧结构里找不到要改的项时，重新读目录项后重试。新旧两处的页按第 16.5 节的顺序一起加锁，回滚时两处一起撤销。
4. 没读到 `MIGRATING` 的写入方。开始事务提交之前读过目录项的语句不知道搬迁，它只写旧结构，插入的项不带 `COPIED`。这类写入由后台复制补上。任何写入方碰到带 `COPIED` 的项，都必须重新读目录项，再按第 3 步处理，不能只改旧结构。
5. 后台复制。后台沿旧结构的页链逐页扫描，不靠 EID 的大小判断进度。对每一条没有 `COPIED`、也没有被已提交事务删除的项：这一项的 ITL 上还有未结束的事务时，本遍跳过；否则在一个事务里占住它的 ITL，给它置 `COPIED`，并把它插入新结构。这个事务回滚时，标记和新结构里的那一项一起撤销。一批处理若干项，一批一个事务。一条项只可能由它的插入者或后台放进新结构一次，两者靠旧项上的 `COPIED` 和 ITL 互斥。邻接数据页拆页搬动邻接项时保留 `COPIED`。
6. 等待。集群里所有会话的最小快照 SCN 超过开始事务的提交 SCN 之后，第 4 步那类不知情的语句已经全部结束，此后旧结构里不会再出现新的不带 `COPIED` 的项。最小快照 SCN 就是内核用来判断 Undo 能否回收的那个值。
7. 收尾。后台继续整遍扫描，直到一遍下来每条项要么带 `COPIED`，要么已经被已提交的事务删除。碰到不带 `COPIED`、但 ITL 上还有未结束事务的项，等那个事务结束后重扫。
8. 切换。一个事务修改目录项：`root_locator` 指向新分片数组，`shard_count` 和 `shard_policy` 写成新值，清掉 `MIGRATING`，并把迁移对象标成删除。该方向只有这一条目录项时，同一事务把顶点 Mode 写成 `SUPERNODE_SHARDED`。切换不阻塞写入：第 7 步之后新旧结构里的有效项一一对应，仍在进行的写入事务都在双写，它们的新结构那一份带着自己的 ITL，提交与否照常判断。
9. 回收。切换之前读过目录项的语句还会双写旧结构，按旧快照读的查询还会读旧结构。最小快照 SCN 超过切换事务的提交 SCN，并且旧页上的 Undo、Buffer Pin 和 DRC 引用都结束之后，才回收旧结构的页、旧分片数组和迁移对象。

读的规则见第 10.3 节。查询读到带 `MIGRATING` 的目录项版本就读旧结构，读到切换之后的版本就读新结构。新结构里由后台复制进来的项，提交 SCN 是复制事务的 SCN，早于切换事务，所以切换之后的查询都能看到它们。

行锁冲突始终能在一处发现。搬迁期间所有写入方都先改旧结构里的那一项，在它的 ITL 上排队。切换之后新来的写入方只改新结构，而仍在双写的事务也改新结构，两者在新结构那一项的 ITL 上排队。

迁移任务不另建 Catalog。实例重启后，第一个读到 `MIGRATING` 目录项的读或写把这种边重新登记给后台。后台从旧页链的开头重新扫描，已经带 `COPIED` 的项直接跳过。

离开 `DIRECT` 使用相同的步骤，发布点换成顶点描述符。第一期不自动产生 `DIRECT`，也不实现这条路径。

分片分散到多个页面和 DRC bucket。每一片内部仍是一条 `next_page` 链。

## 15. 多 Label

`vertex_meta.label_set_id` 的 32 bit 同时承担两种编码，最高位区分模式：

```text
bit 31 = 0    常用 Label 内联位图
  bits 0–30   common_ordinal 0–30，一位对应一个常用 Label
  0           当前没有任何 Label

bit 31 = 1    外部 Label Set
  bits 0–30   非 0 的 label_set_id
  0x80000000  非法
```

一个图最多注册 31 个常用 Label。`CREATE VERTEX TYPE` 把类型名注册为 `label_role = TYPE` 的 Label，并分配 0–30 的 `common_ordinal`。类型名不使用 `COMMON`；31 个序号用完后，创建顶点类型失败。`CREATE LABEL ... ON VERTEX TYPE ... COMMON` 把可选身份注册为 `label_role = LABEL`，并分配下一个序号。没有 `COMMON` 的 Label 把 `common_ordinal` 写成 255。序号写入 `SYS_GRAPH_LABEL` 后不可改变、不可复用。常用序号用完后，带 `COMMON` 的 Label 创建失败；不带 `COMMON` 的 Label 仍可创建。第一期不允许把已有 Label 在常用与非常用之间在线转换，因为这会改变所有顶点槽中这 32 bit 的含义。

顶点当前的 Label 全部属于常用集合时，直接把对应位写入槽内，不创建 Label Set 行，判断时也不查 Dictionary Cache。例如 `User=0`、`Person=1`、`Employee=2`、`Manager=3`：

```text
{User, Person, Employee, Manager} = 0x0000000F
{User, Person, Employee}          = 0x00000007
```

只要集合中有一个非常用 Label，低 31 位就不再是位图，而是外部集合编号。外部集合保存完整成员，包含其中的常用 Label。顶点同时拥有常用 `User` 和非常用 `Contractor` 时写成 `0x80000000 | set_id`，该 `set_id` 的成员是 `{User, Contractor}`。不能只把非常用 Label 放进外部集合，否则常用 Label 的判断会丢失。

创建顶点的同一事务必须让这个字包含类型名。成员全是常用 Label 时，把类型名的常用位置 1。成员里有非常用 Label 时，外部集合的 `label_id` 列表必须包含类型名。可见顶点的 `label_set_id` 不能是 0，否则 `(u:User)` 匹配不到这个顶点。全 0 只出现在尚未初始化或已经删除、对当前 SCN 不可见的槽上。

从已知 VID 判断一个或多个 Label 时只读取这一个 32 bit 字：

```text
word = label_set_id
bit31 = 0:
    common_ordinal 为 255 → 不包含
    否则测试 bits[common_ordinal]
    多个常用 Label 一次做位图包含判断
bit31 = 1:
    用 bits 0–30 查询 Dictionary Cache
    Cache 保存该集合的全部 label_id
    常用 Label 和非常用 Label 都按 label_id 判断
    非常用 Label 的 common_ordinal 是 255，没有可以测试的位
```

Catalog：

```text
SYS_GRAPH_LABEL                 /* common_ordinal 为 0–30 或 255；255 表示非常用 */
SYS_GRAPH_LABEL_SET             /* 只保存无法放入内联位图的完整集合 */
SYS_GRAPH_LABEL_SET_MEMBER
```

外部 `label_set_id` 按完整成员复用，集合内容不可变。编号 0 保留。查找已有集合时先用成员指纹找候选，指纹相同还要按 `label_id` 升序逐个比较成员；成员不同就新建集合，不能因为指纹碰撞复用另一组成员。已发布给顶点槽、Undo、快照或缓存的编号不得改指另一组成员；31 bit 编号耗尽时拒绝新的不同集合，禁止回绕。

顶点改用新集合后，旧集合及其成员行仍然保留。没有任何可见顶点、Undo 或仍可能读到旧字的快照引用它时，才允许删除。缓存可以继续保留这份不可变内容。

从 Label 扫描全图时仍使用按分区组织的倒排索引。内联位图只加速已知 VID 的判断，不代替倒排：

```text
(graph_id, label_id, virtual_partition_id) → compressed VID list
```

添加或删除 Label 时在同一事务中计算新的完整集合，并更新顶点槽与倒排索引。新集合能放入常用位图时写回 bit31 为 0 的字；否则创建或复用外部 Label Set，再写回 `0x80000000 | set_id`。旧快照通过 CR 读取旧字。VID、分区和顶点页位置保持不变。Label 附加属性默认进入所属顶点类型的属性行，不改变图级固定槽宽。类型名不能用 `REMOVE` 去掉。

## 16. 复杂查询的遍历流程

以第 2.3 节的组合查询为例。

### 16.1 用户入口

```text
(graph_id, User namespace, external_id)
 → ID Map
 → user VID
 → 27 VID Locator
 → 02/04/05 User Vertex Slot
```

读取 `06.label_set_id`。可见顶点的这个字不能是 0。`User` 为常用 Label 且 bit31 为 0 时，直接测试它的 `common_ordinal`；bit31 为 1 时，用低 31 位读取外部集合的 `label_id` 列表并确认包含 `User`。

### 16.2 第一跳 CLICKED

```text
以query_scn构造Vertex Slot CR版本
 → 校验VID generation、删除状态和Label
 → 读取adjacency_modes低4-bit及09 OUT Descriptor
 → 将Descriptor复制到执行器并释放Vertex Page latch
 → 按Mode解析Root
 → 定位CLICKED OUT
 → 逐Entry扫描OUT Inline时间投影，状态10的项回读规范值
 → 16中按PCR可见性读取neighbor_vid、EID及OUT Inline属性
 → 得到seed VID和click EID
```

按Mode解析Root：

```text
NO_ADJACENCY
 → 返回空集

DIRECT
 → Root按GRAPH_SEG_ADJ_DATA解析
 → 校验页面owner_vid、OUT、edge_type_id=CLICKED

PACKED_DIRECTORY
 → Root按GRAPH_SEG_ADJ_DIRECTORY解析
 → 页标志含 SHARED，页头 owner_vid 为 0
 → 对象主人头的 owner_vid 等于当前顶点
 → 在该对象的列表中查找CLICKED

EXTERNAL_DIRECTORY 或 SUPERNODE_SHARDED
 → Root 是独占目录链的第一页
 → 以query_scn构造目录页的CR版本
 → 在种类为 DIR_ENTRY 的对象里按edge_type_id查找graph_adj_dir_entry_t
 → 目录项带 MIGRATING：读迁移对象，只走 old_root
 → root_locator 指向数据页链：从第一页开始扫描
 → root_locator 指向 TYPE_LIST：读小列表
 → root_locator 指向 SHARD_ARRAY：根据邻居Hash、VID范围或时间谓词裁剪Shard

MIGRATING
 → 第一期不产生；读到时报不支持
```

进入每张Adjacency Page时必须校验：

```text
page_type和graph_page_identity
direction == OUT
edge_type_id == CLICKED
schema_layout_id可读
root locator generation匹配
SHARED 页：页头 owner_vid 为 0，next_page 为空 Locator，对象主人等于当前顶点，directory_version 为 0
独占页：页头 owner_vid 等于当前顶点
独占目录链上的页：directory_version 等于本次读到的根页上的版本
DIRECT 或共页：directory_version 为 0，不做目录版本比较
```

扫描Entry时：

1. 通过Side Slot的 `itl_id` 和Undo判断 `query_scn` 可见性；
2. 使用OUT Inline状态和值执行 `timestamp/status/weight` 谓词；
3. 状态 `10`、属性未Inline、需要返回完整边或执行 `HASH32_VERIFY` 时，把EID加入回读队列；
4. 回读队列按 `EID.virtual_partition_id + logical_page_no` 排序并批量通过 `28` 读取 `19/25`；
5. 其余命中项直接输出完整 `neighbor_vid`，不读取Canonical Edge。

Vertex Page latch不能跨Adjacency Page访问持有，Adjacency Page latch也不能跨远程Frontier发送持有，避免跨页和跨节点Latch链。

### 16.3 后续 SIMILAR 跳

每一层执行：

```text
当前 VID Frontier
 → 去重
 → 按 Virtual Partition 分桶
 → 批量读取本地顶点与邻接
 → 用 SIMILAR 的 score 过滤
 → 生成下一层 Frontier
```

远程页数量少时批量拉取页面；某一分区 Frontier 很大时，把该桶发送到目标 Preferred Instance 继续执行。

IN遍历采用相同流程，但读取 `adjacency_modes` 高4-bit及 `10 in_adj`。IN Entry中：

```text
neighbor_vid = src_vid
EID.virtual_partition_id = src_vid.virtual_partition_id
```

因此目标顶点的IN邻接页位于目标分区，而返回的源顶点可以位于任意分区。执行器先扫描本地IN邻接集合，再按完整 `neighbor_vid.virtual_partition_id` 对源顶点Frontier分桶；不能假设源点与当前目标顶点同分区。

### 16.4 结果物化

最终候选执行：

```text
candidate VID → 26/05 → 07 热属性 → 必要时 08/24
```

中间顶点不读取完整属性。向量候选集先按 VID 建立过滤集合，再与图扩展结果相交。

### 16.5 写一条边

创建 `A -[CLICKED]-> B`：

```text
1. 从 A 的 Virtual Partition 分配 EID
2. 写 19，保存 20、21、22
3. 在 A 的分区写 16 的 OUT 项：neighbor_vid=B、eid=新EID
4. 在 B 的分区写 16 的 IN 项：neighbor_vid=A、eid=同一EID
5. 必要时创建或扩展 14、15
6. 写 Undo/Redo
7. 复查 A 和 B 的顶点槽，规则见下面第 6 条
8. 同一事务提交
```

任一页面修改失败，事务整体回滚。

加锁只覆盖这次真正修改的页，并且遵守固定顺序：

1. Segment Head 和 Extent Map 只在分配或格式化逻辑页时持有。持有它们时不得等待数据页 Latch。中途发现需要新页，就释放已经持有的数据页 Latch，完成分配和格式化，再重新按顺序获取。
2. 顶点页、规范边页、邻接页和目录页按物理 `page_id`（file，page）升序获取 X Latch。远程页的 DRC X Owner 也按这个顺序申请，后一页必须等前一页授予之后再申请。A→B 与 B→A 因此不会交叉等待。同一页内按 `slot_id` 或 `object_slot` 升序修改。空闲目录页不放进这组锁里；它的弹出和归还按第 9.1 节单独进行，归还时只和被弹出的那一张页按 `page_id` 排序。
3. 属性堆表和 PCR B-tree 使用它们原有的加锁顺序。先插入属性行并释放堆页和索引页，得到 `rowid_t`，再执行第 2 步把 RowID 写入图槽。图页 Latch 不和堆页、索引页交叉持有。
4. 第一次发布、换到另一张共页、该方向删光后回到 `NO_ADJACENCY`，或改变 Mode 时，该顶点页加入第 2 步。能在原共页完成的插入只修改共页对象、规范边槽和空闲目录，不回写两端顶点槽。`DIRECT` 的精确计数在顶点槽，因此插入要锁住该方向的主人顶点页。`EXTERNAL` 和 `SUPERNODE_SHARDED` 的热路径不修改顶点槽，也不修改 Directory Entry 或 Shard Entry 的 `edge_count`。插入和删除只加减已经要闩住的那张邻接数据页的 `live_count`。
5. 分裂导致页集合变化时，释放全部数据页 Latch，把新页加入集合后重试。重试继续使用已经分配的 EID，不能再分配一条边。
6. 两条邻接项写完并释放数据页 Latch 之后，再读一次 A 和 B 的顶点槽。这一次读页上的当前版本，不读快照。VID 的 generation 与槽不一致，或者槽已经被已提交的事务删除，这条语句报端点不存在并回滚。槽上的删除标记属于另一个未结束的事务时，在这个槽的 ITL 上等它结束，再重新判断。本事务自己的修改按已生效处理。插入开始时已经读过这两个槽；复查时顶点页的 LSN 没有变，可以直接通过。

第 6 条和第 16.6 节删除顶点的检查配成一对。插入先写邻接项、后看顶点槽；删除顶点先标顶点槽、后看邻接。两边至少有一边能看到对方，不会出现边提交了而端点已经删除的情况。

第一次创建邻接、共页换页，以及 `PACKED` 删光后回到 `NO_ADJACENCY`，都在 Vertex Slot 的 PCR ITL 下原子更新 Mode Nibble 和 Descriptor Root。换页不改变 Mode，也不写迁移对象。`PACKED→EXTERNAL` 由触发它的事务先完整构造新目录链，再按同样方式发布，同样不写迁移对象，规则见第 10.4 节。分片和重分片的发布点是目录项，不是顶点槽：顶点的 Root 不变，后台按第 14 节搬迁，切换事务最多只改 Mode。旧查询通过 CR 顶点槽或 CR 目录项读到旧结构；只有旧快照结束后才回收旧对象。Mode 和 Root 不能分两次无版本写入。

### 16.6 删除边和顶点

删除一条边在同一事务中标记：

```text
Canonical Edge Slot
源顶点OUT Adjacency Entry
目标顶点IN Adjacency Entry
```

同一事务还要维护这两条邻接项所在位置的计数：在邻接数据页上把 `live_count` 减 1；在共页对象或独占目录页的小列表里把 `entry_count` 减 1，共页对象的 `total_edge_count` 也减 1。Directory Entry 和 Shard Entry 的 `edge_count` 是提示，删除不去改它，由第 8.1 节列出的时机刷新，不能用来判断没有边。

三个可见记录必须原子删除。该方向是 `PACKED_DIRECTORY` 且删完后已经没有可见边时，同一事务还要删除共页对象槽，并把顶点这个方向设为 `NO_ADJACENCY`。`EXTERNAL` 和 `SUPERNODE_SHARDED` 删光之后保持原来的 Mode 和目录，第一期不退回共页。只有早于删除SCN的查询全部结束后，Adjacency Object Slot和Canonical Edge Slot才允许递增generation并复用。

第一期普通 `DELETE vertex` 采用 `RESTRICT`：只要任一方向存在边就拒绝。`DETACH DELETE` 同步删除所有入边、出边和Canonical Edge后再删除Vertex；不提供可能留下悬空 `neighbor_vid` 的异步清理。Vertex Slot只有在全部邻接清理且旧快照结束后才能复用。

删除顶点和并发的建边按下面的顺序配合，两种删除都一样：

1. 先在顶点槽上写删除标记。这一步占住槽的 ITL。该方向第一次发布邻接也要占这个 ITL，所以它会在这里排队。
2. 释放顶点页 Latch，再检查 OUT 和 IN 两个方向的邻接。检查读页上的当前版本，不读快照。`DETACH DELETE` 在这一步先删掉当前版本里的边，再做检查。
3. 存在已提交且没有删除的邻接项：`RESTRICT` 报错，语句回滚，顶点槽的删除标记随之撤销。
4. 某条邻接项上有另一个未结束事务的插入或删除：在这条项的 ITL 上等它结束，再从第 2 步重新检查。未提交的删除也要等，因为它回滚之后这条边仍然存在。
5. 两个方向都没有上面两种情况，删除才算通过。

建边在第 16.5 节第 6 条等顶点槽，删除顶点在这里等邻接项，两者可能互相等待。这种情况由现有的事务死锁检测处理，其中一方回滚。

## 17. 用户接口

以下 DDL 是 oGRAC 的 OpenCypher 扩展。

### 17.1 创建图

```sql
CREATE GRAPH ad_graph
OPTIONS (
    DEFAULT_CONSISTENCY = 'STATEMENT',
    VIRTUAL_PARTITIONS = 65536,
    PLACEMENT_PARTITIONS = 1024,
    VERTEX_INLINE_SIZE = 16,
    EID_LAYOUT = 'VP16_PAGE24_SLOT8_GEN16'
);
```

图页面使用数据库已有的 `PAGE_SIZE`，只能是 8KB、16KB 或 32KB。图不能单独指定页大小，因为 Buffer、表空间和 Redo 都以数据库页大小为单位。

`VIRTUAL_PARTITIONS` 是 VID 编码空间。物理 Segment 按实际出现的数据延迟创建。`PLACEMENT_PARTITIONS` 是当前迁移和调度粒度。

`VERTEX_INLINE_SIZE` 只能是 0、8 或 16，省略时默认为 0，对应 48B、56B、64B Vertex Slot。该参数在图创建后不可在线修改。`EID_LAYOUT` 第一期只允许 `VP16_PAGE24_SLOT8_GEN16`；显式记录布局版本是为了后续增加更大单分区地址空间，而不是在现有格式中借用 generation。

会话可覆盖一致性：

```sql
SET GRAPH READ CONSISTENCY = 'TRANSACTION';
SET GRAPH READ CONSISTENCY = 'EVENTUAL';
```

### 17.2 顶点类型

```sql
CREATE VERTEX TYPE User IN GRAPH ad_graph (
    external_id      VARCHAR(64) NOT NULL,
    tenant_id        BIGINT NOT NULL,
    status           SMALLINT,
    region_id        INTEGER,
    user_level       INTEGER,
    last_active_time TIMESTAMP,
    profile          JSON,
    embedding_id     BIGINT,

    EXTERNAL KEY (external_id)
)
ID NAMESPACE User
STORAGE (
    INLINE PROPERTIES (
        CAST(status AS INLINE_INT8 WITH (
            OVERFLOW = REJECT
        )) AS status,
        CAST(region_id AS INLINE_UINT16 WITH (
            OVERFLOW = REJECT
        )) AS region_id,
        CAST(user_level AS INLINE_INT32 WITH (
            OVERFLOW = REJECT
        )) AS user_level,
        CAST(last_active_time AS INLINE_TIME64 WITH (
            BASE = TIMESTAMP '1970-01-01 00:00:00+00:00',
            UNIT = MICROSECOND,
            OVERFLOW = REJECT
        )) AS last_active_time
    )
)
PARTITION BY HASH (tenant_id, external_id);
```

DDL 根据图的 `VERTEX_INLINE_SIZE` 校验编码宽度，且 Inline 投影不超过 8 个；图级预算为0时不允许声明 Vertex Inline Properties。变长属性自动进入 `24`。第一期没有列表类型。多值属性存成一列分隔字符串或 JSON，返回结果时再拆成列表。Vertex/Edge 的两位状态使用Meta中已有的 `inline_property_state_bitmap`，不占用图级Inline预算。顶点类型名同时注册为 Label，并取得一个不可变的常用序号。广告图中的 `User` 取得序号 0。这条语法不写 `COMMON`。31 个常用序号用完后，`CREATE VERTEX TYPE` 失败。

第一期不提供按 Vertex Type 配置的 `VERTEX INLINE ADJACENCY`，因为它会破坏同一图Vertex Slot宽度固定的约束。低度边放在多个顶点共用的 Packed 页上。

### 17.3 Label

```sql
CREATE LABEL Person ON VERTEX TYPE User IN GRAPH ad_graph
COMMON;

CREATE LABEL Employee ON VERTEX TYPE User IN GRAPH ad_graph
COMMON (
    employee_no VARCHAR(32),
    department_id BIGINT
);

CREATE LABEL Manager ON VERTEX TYPE User IN GRAPH ad_graph
COMMON (
    management_level SMALLINT
);

CREATE LABEL Contractor ON VERTEX TYPE User IN GRAPH ad_graph;
```

`CREATE VERTEX TYPE` 决定属性表、Inline 布局、分区键和 ID Namespace。`CREATE LABEL` 只注册可选身份，不建立第二种顶点模式。`COMMON` 为该 Label 分配不可变的常用序号，使只包含常用 Label 的顶点把成员放进 `label_set_id` 的低 31 位。没有 `COMMON` 时 `common_ordinal` 写 255；顶点一旦带上这种 Label，整字改为外部 Label Set。`Person`、`Employee`、`Manager` 依次取得序号 1、2、3。`Contractor` 是非常用 Label。Label 上声明的列写入该顶点类型的 `SYS_GRAPH_PROPERTY`，列名在类型内唯一，值放在该类型的属性行。查询仍写成 `(u:User:Employee)`。

```cypher
MATCH (u:User {external_id: $id})
SET u:Employee:Manager;

MATCH (u:User {external_id: $id})
REMOVE u:Manager;
```

### 17.4 边类型

```sql
CREATE EDGE TYPE CLICKED IN GRAPH ad_graph
FROM User TO Advertisement (
    timestamp   TIMESTAMP NOT NULL,
    weight      FLOAT,
    status      SMALLINT,
    device_type SMALLINT,
    detail      JSON
)
STORAGE (
    EDGE_SLOT_PROFILE = AUTO,
    EDGE INLINE PROPERTIES (
        CAST(timestamp AS INLINE_TIME64 WITH (
            BASE = TIMESTAMP '1970-01-01 00:00:00+00:00',
            UNIT = MICROSECOND,
            OVERFLOW = REJECT
        )) AS timestamp,
        CAST(weight AS INLINE_FP32 WITH (
            OVERFLOW = REJECT
        )) AS weight,
        CAST(status AS INLINE_INT16 WITH (
            OVERFLOW = REJECT
        )) AS status,
        CAST(device_type AS INLINE_INT16 WITH (
            OVERFLOW = REJECT
        )) AS device_type
    ),
    OUT INLINE PROPERTIES (
        CAST(timestamp AS INLINE_TIME32 WITH (
            BASE = TIMESTAMP '2026-01-01 00:00:00+00:00',
            UNIT = SECOND,
            OVERFLOW = WARNING
        )) AS timestamp,
        CAST(weight AS INLINE_FP32 WITH (
            OVERFLOW = REJECT
        )) AS weight,
        CAST(status AS INLINE_INT8 WITH (
            OVERFLOW = REJECT
        )) AS status,
        CAST(device_type AS INLINE_INT8 WITH (
            OVERFLOW = REJECT
        )) AS device_type
    ),
    IN INLINE PROPERTIES (
        CAST(timestamp AS INLINE_TIME32 WITH (
            BASE = TIMESTAMP '2026-01-01 00:00:00+00:00',
            UNIT = SECOND,
            OVERFLOW = WARNING
        )) AS timestamp,
        CAST(status AS INLINE_INT8 WITH (
            OVERFLOW = REJECT
        )) AS status
    ),
    OUT ADJACENCY (
        SORT BY timestamp DESC
    ),
    IN ADJACENCY (
        SORT BY timestamp DESC
    )
);
```

同一个名字可以对应多组端点。每一组 `(name, src_vertex_type_id, dst_vertex_type_id)` 各占一个 `edge_type_id`，页面格式不变。`[:IS_LOCATED_IN]` 在绑定时解析成与两端顶点类型相容的那些 `edge_type_id`；端点类型不相容的同名边不会被这条模式扫到。

第一期 DDL 不接受 `ZONEMAP`，也不接受修改已有排序键的 `ALTER`。邻接页不保存 Zone Map，排序只决定该方向的 `sort_key_id`、`sort_desc` 和写入顺序。例子里 OUT 和 IN 的 `timestamp` 都是各自投影的序号 0，因此 `out_sort_ordinal` 和 `in_sort_ordinal` 都是 `0x80`，两个 `sort_desc` 都是 1。省略某一边的 `SORT BY` 时，那一边写 `0x00` 和 `sort_desc=0`。`SORT BY` 的属性必须属于这一边的 Inline 投影，每一边只能有一个键。`detail` 未列入 Inline 子句，进入 `25`，也不能作为排序键。例子中的 EDGE INLINE 编码值为 16B，因此 AUTO 选择 56B Canonical Edge Slot。OUT 的编码值是 10B，加上 2B 状态位图后选用 16B 负载，`entry_format` 为 `ENTRY_32`。IN 的编码值是 5B，加上 2B 状态位图后选用 8B 负载，`entry_format` 为 `ENTRY_24`。这三档分别写入 `edge_inline_bytes`、`out_inline_bytes` 和 `in_inline_bytes`。显式配置支持 `COMPACT`、`INLINE_8`、`INLINE_16` 和 `INLINE_24`；编码宽度分别校验：EDGE INLINE 不超过所选预算且投影不超过 8 个；OUT 与 IN 各自不超过所选的 8B 或 16B，其中 2B `inline_property_state_bitmap` 计入方向预算。`entry_format` 由方向负载宽度决定：0B 是 `ENTRY_16`，8B 是 `ENTRY_24`，16B 是 `ENTRY_32`。

例子中的 OUT/IN `timestamp` 使用 `WARNING`，因此完整时间戳必须保留在规范 Edge Slot 或 `25`。超出2026 Base的 `INLINE_TIME32` 秒范围时，边写入仍成功，但邻接项对应状态设置为`10`，查询批量回读规范时间戳。默认策略仍是 `REJECT`。

### 17.5 超级节点策略

```sql
ALTER EDGE TYPE CLICKED IN GRAPH ad_graph
SET SUPER NODE POLICY (
    PROMOTE_AT_DEGREE = 100000,
    SHARD BY HASH(neighbor_vid),
    SHARDS = AUTO,
    MIN_SHARDS = 16,
    MAX_SHARDS = 256,
    TARGET_EDGES_PER_SHARD = 65536
);
```

时间范围策略写为 `SHARD BY RANGE(timestamp)`。

### 17.6 查询接口

会话先指定图：

```sql
USE GRAPH ad_graph;
```

未执行 `USE GRAPH` 就提交 Cypher 时返回明确错误。`SET GRAPH READ CONSISTENCY` 仍然只覆盖当前会话的读模式。

第一期查询分两层。

基本层：

- 定点 `MATCH`；
- 指定 Edge Type 的一跳和 `*1..6` 有限变长路径；
- Label、顶点属性和边属性过滤；
- `WHERE`、`RETURN`、聚合、`DISTINCT`、`ORDER BY`、`LIMIT`；
- 参数绑定；
- `id(vertex)` 返回 VID，`id(edge)` 返回 EID；
- `coalesce`、`toInteger`；
- `EXPLAIN` 显示 Expand、分区交换和预取计划。

为跑通 LDBC SNB Interactive v1 而纳入第一期的子集。查询尽量使用官方 Cypher 原文；某条必须改写时，实施记录保留原文、改写和等价理由：

- `WITH` 管道，包括中间的聚合、`ORDER BY` 和 `LIMIT`；
- `OPTIONAL MATCH`；
- `UNWIND`；
- `collect`、`head`、`size`、`CASE`；
- 列表、列表下标、列表推导、模式推导和 `reduce`；
- 模式谓词，例如 `NOT (a)-[:KNOWS]-(b)`；
- 无上界变长路径 `*0..` 和 `*`，按边去重，不进入环；
- 一个模式里并列多个边类型，例如 `[:HAS_TYPE|IS_SUBCLASS_OF*0..]`；
- `shortestPath` 和 `allShortestPaths`；
- `nodes()`、`relationships()`、`length()`、`startNode()`、`endNode()`；
- `datetime({epochMillis: ...})` 以及结果上的 `.month`、`.day`；
- 一条 `CREATE` 同时建立顶点和边。顶点可以带多个 Label，例如 `(p:Post:Message {...})`：其中恰好一个是顶点类型名，其余是该类型上的 Label。

后续增加：

- 向量起点过程；
- 边向量过滤；
- 上面两层没有覆盖的 OpenCypher 语句。

写入接口包括按 External ID 创建顶点、按 Edge Type 创建边、更新属性和删除对象。所有结构修改都在数据库事务中执行。多值属性的存法见第 17.2 节。

### 17.7 Catalog

Catalog 使用现有系统表机制。ID Map 和 Label 倒排是 PCR B-tree，不是下面这些堆表。除 `SYS_GRAPH` 把 `graph_id` 列在表内之外，其余每张表的第一列都是 `graph_id UINT32`，并作为主键前缀；下面只列出其余列。

`SYS_GRAPH`：

| 列 | 类型 | 说明 |
|---|---|---|
| `graph_id` | `UINT32` | 主键 |
| `name` | `VARCHAR(128)` | 库内唯一 |
| `default_consistency` | `UINT8` | 1 `STATEMENT`，2 `TRANSACTION`，3 `EVENTUAL` |
| `virtual_partition_count` | `UINT32` | 2 的幂，最大 65536 |
| `placement_partition_count` | `UINT32` | 2 的幂，且能整除上一列，最大 65536 |
| `vertex_inline_size` | `UINT16` | 0、8 或 16 |
| `vertex_slot_size` | `UINT16` | 48、56 或 64 |
| `eid_layout` | `UINT8` | 1 表示 `VP16_PAGE24_SLOT8_GEN16` |
| `map_features` | `UINT32` | bit 0 为 `GRAPH_MAP_FEATURE_PAGE_EXCEPTION`，V1 必须为 0 |
| `max_staleness_scn` | `UINT64` | `EVENTUAL` 允许落后的 SCN 距离 |
| `schema_epoch` | `UINT64` | 布局发布号 |
| `tablespace_id` | `UINT32` | 图 Segment 和属性表所在表空间 |
| `status` | `UINT8` | 1 `ONLINE`，2 `MIGRATING`，3 `DROPPED` |
| `created_scn` | `UINT64` | 创建 SCN |

两个个数列使用 `UINT32`，是因为 65536 存不进 `UINT16`。VID、EID、页身份、Segment Head 和 Placement 区间里的分区号仍是 16 bit。65536 个分区时末尾编号是 65535，`vp_start`、`vp_end` 和 `placement_id` 保持 `UINT16`。个数超过 65536 才会加宽这些标识字段。

`SYS_GRAPH_PLACEMENT` 的主键是 `(graph_id, vp_start)`：

| 列 | 类型 | 说明 |
|---|---|---|
| `vp_start`、`vp_end` | `UINT16` | 闭区间，区间之间不重叠且覆盖 `0 .. count-1` |
| `placement_id` | `UINT16` | 调度单位 |
| `preferred_instance` | `UINT16` | 当前首选节点 |
| `route_epoch` | `UINT32` | 路由代次 |
| `state` | `UINT8` | 1 `ONLINE`，2 `MIGRATING` |

`SYS_GRAPH_SEGMENT` 的主键是 `(graph_id, virtual_partition_id, segment_kind)`：

| 列 | 类型 | 说明 |
|---|---|---|
| `virtual_partition_id` | `UINT16` | 数据桶 |
| `segment_kind` | `UINT8` | 第 7.2 节的 1–4 |
| `segment_id` | `UINT32` | Segment 编号 |
| `tablespace_id` | `UINT32` | 表空间 |
| `entry_file` | `UINT16` | Entry Page 的 file |
| `entry_page` | `UINT32` | Entry Page 的 page，类型为 `PAGE_TYPE_GRAPH_SEG_HEAD` |

`SYS_GRAPH_ID_NAMESPACE` 的主键是 `(graph_id, namespace_id)`，`(graph_id, name)` 唯一：

| 列 | 类型 | 说明 |
|---|---|---|
| `namespace_id` | `UINT16` | 命名空间 |
| `name` | `VARCHAR(128)` | 例如 `User` |
| `vertex_type_id` | `UINT32` | 所属顶点类型 |

`SYS_GRAPH_VERTEX_TYPE` 的主键是 `(graph_id, vertex_type_id)`，名称在图内唯一：

| 列 | 类型 | 说明 |
|---|---|---|
| `name` | `VARCHAR(128)` | 类型名，同时是一个 Label |
| `namespace_id` | `UINT16` | External ID 命名空间 |
| `label_id` | `UINT32` | 类型名对应的 Label |
| `current_schema_layout_id` | `UINT16` | 新顶点使用的布局 |
| `property_table_id` | `UINT32` | 冷属性 PCR 堆表 |
| `status` | `UINT8` | 1 `ACTIVE`，2 `HIDDEN`，3 `DROPPED` |

`SYS_GRAPH_PARTITION_KEY` 的主键是 `(graph_id, vertex_type_id, key_ordinal)`，列是 `property_id UINT32`。分区表达式由这些属性按 ordinal 组成。

`SYS_GRAPH_EDGE_TYPE` 的主键是 `(graph_id, edge_type_id)`。名称单独不唯一，`(graph_id, name, src_vertex_type_id, dst_vertex_type_id)` 唯一：

| 列 | 类型 | 说明 |
|---|---|---|
| `name` | `VARCHAR(128)` | 边类型名 |
| `src_vertex_type_id`、`dst_vertex_type_id` | `UINT32` | 端点类型 |
| `slot_profile` | `UINT8` | 0 `AUTO`，1 `COMPACT`，2 `INLINE_8`，3 `INLINE_16`，4 `INLINE_24` |
| `current_schema_layout_id` | `UINT16` | 新边使用的布局 |
| `property_table_id` | `UINT32` | 冷边属性堆表 |
| `out_sort_ordinal`、`in_sort_ordinal` | `UINT8` | 各自方向的排序字节；`0x00` 不排序，bit 7 为 1 时低 3 位是该方向投影序号 0–7 |
| `out_sort_desc`、`in_sort_desc` | `UINT8` | 0 升序，1 降序；对应 ordinal 为 `0x00` 时必须为 0 |
| `promote_at_degree` | `UINT32` | 默认 100000 |
| `shard_policy` | `UINT8` | 第 10.3 节的 0–4 |
| `min_shards`、`max_shards` | `UINT16` | 默认 16 和 256 |
| `target_edges_per_shard` | `UINT32` | 默认 65536 |
| `status` | `UINT8` | 与顶点类型相同 |

`SYS_GRAPH_LABEL` 的主键是 `(graph_id, label_id)`，`(graph_id, name)` 唯一：

| 列 | 类型 | 说明 |
|---|---|---|
| `name` | `VARCHAR(128)` | Label 名 |
| `vertex_type_id` | `UINT32` | `TYPE` 行指向本类型；`LABEL` 行指向 `ON VERTEX TYPE` 的类型 |
| `label_role` | `UINT8` | 1 `TYPE`，2 `LABEL` |
| `common_ordinal` | `UINT8` | 0–30；255 表示非常用 |
| `status` | `UINT8` | 1 `ACTIVE`，2 `HIDDEN`，3 `DROPPED`；与顶点类型相同，不用单独的 `RETIRED` |

`SYS_GRAPH_PROPERTY` 的主键是 `(graph_id, property_id)`：

| 列 | 类型 | 说明 |
|---|---|---|
| `owner_kind` | `UINT8` | 1 顶点类型，2 边类型 |
| `owner_type_id` | `UINT32` | 顶点类型或边类型 |
| `name` | `VARCHAR(128)` | 属性名 |
| `sql_type` | `UINT16` | 普通 SQL 类型编号 |
| `nullable` | `UINT8` | 0 或 1 |
| `ordinal` | `UINT16` | 类型内的声明顺序 |
| `max_bytes` | `UINT32` | 变长属性的声明上限，定长类型写 0 |

`SYS_GRAPH_SCHEMA_LAYOUT` 的主键是 `(graph_id, schema_layout_id)`。编号 0 非法，创建后整行不可变：

| 列 | 类型 | 说明 |
|---|---|---|
| `owner_kind`、`owner_type_id` | `UINT8`、`UINT32` | 顶点类型或边类型 |
| `edge_inline_bytes` | `UINT16` | 规范边的编码值宽度，0–24。顶点布局记顶点 Inline 值宽度 |
| `out_inline_bytes` | `UINT8` | OUT 整段负载，含 2 字节状态位图，只能是 0、8 或 16。顶点布局写 0 |
| `in_inline_bytes` | `UINT8` | IN 整段负载，规则与 OUT 相同。顶点布局写 0 |
| `slot_size` | `UINT16` | 边布局为 40/48/56/64；顶点布局写图级槽宽 |
| `hash_algo_version` | `UINT16` | 1 表示 `cm_hash_raw` |
| `out_sort_ordinal`、`in_sort_ordinal`、`out_sort_desc`、`in_sort_desc` | `UINT8` | 从边类型复制；顶点布局四列都写 0 |
| `status` | `UINT8` | 1 `ACTIVE`，2 `HISTORICAL` |

`SYS_GRAPH_INLINE_PROJ` 的主键是 `(graph_id, schema_layout_id, direction, ordinal)`：

| 列 | 类型 | 说明 |
|---|---|---|
| `direction` | `UINT8` | 1 `VERTEX`，2 `EDGE`，3 `OUT`，4 `IN` |
| `ordinal` | `UINT8` | 0–7，也是紧凑编码顺序 |
| `property_id` | `UINT32` | 直接属性；表达式投影写 0 |
| `expression_text` | `VARCHAR(1024)` | 规范化表达式，直接属性可为空 |
| `target_type` | `UINT16` | `INLINE_*` 类型编号 |
| `encoded_width` | `UINT8` | 紧凑编码占用的字节 |
| `base_kind` | `UINT8` | 0 无，1 整数，2 时间字面量 |
| `base_int` | `INT64` | 整数 Base；其他种类写 0 |
| `base_time_text` | `VARCHAR(64)` | 规范化时间字面量 |
| `unit` | `UINT8` | 0 无，1 `SECOND`，2 `MILLISECOND`，3 `MICROSECOND` |
| `overflow` | `UINT8` | 1 `REJECT`，2 `WARNING` |

`SYS_GRAPH_LABEL_SET` 的主键是 `(graph_id, label_set_id)`。`label_set_id` 是 31 bit 非 0 编号。列还包括 `member_count UINT16` 和 `member_fingerprint UINT64`。指纹是按 `label_id` 升序拼接后的 `cm_hash_raw`，只用来查找候选集合。指纹相同必须再按 `label_id` 升序比较全部成员，成员不同不能复用。

`SYS_GRAPH_LABEL_SET_MEMBER` 的主键是 `(graph_id, label_set_id, label_id)`，没有其他列。

`SYS_GRAPH_INDEX` 登记两条 PCR B-tree。主键是 `(graph_id, index_kind)`：

| 列 | 类型 | 说明 |
|---|---|---|
| `index_kind` | `UINT8` | 1 ID Map，2 Label 倒排 |
| `tablespace_id` | `UINT32` | 索引表空间 |
| `entry_file`、`entry_page` | `UINT16`、`UINT32` | B-tree Entry |

ID Map 的键是 `(graph_id, namespace_id, external_id)`，值是 VID。Label 倒排的键是 `(graph_id, label_id, virtual_partition_id, vid)`，没有额外值。

## 18. Schema 变更

### 18.1 增加冷属性

```sql
ALTER VERTEX TYPE User ADD PROPERTY risk_level INTEGER;
```

只发布新的 Catalog 版本。旧记录缺少该属性时返回 NULL 或默认值，不重写顶点页。

### 18.2 改变内嵌布局

```sql
ALTER VERTEX TYPE User
SET INLINE PROPERTIES (status, region_id, user_level, risk_level);
```

流程：

```text
PREPARE   校验宽度并创建 schema_layout_id
PUBLISH   广播 Schema Epoch，失效旧执行计划
DUAL READ 按记录中的 schema_layout_id 解码
BACKFILL  按页转换，写 Undo/Redo，记录进度
SWITCH    新布局成为默认写入格式
GC        等待旧快照结束后回收
```

Vertex Inline表达式只能在图级预算内变更，因此Vertex Slot宽度不变，可以在原Segment中按Layout版本双读和回填。回填过程中槽和属性行可以暂时使用该类型的不同布局，按第 13 节各自解码。超过图级预算的变更必须拒绝，用户需要重建图；第一期不提供改变 `VERTEX_INLINE_SIZE` 的在线迁移。

Edge Inline表达式变更会创建新的 `schema_layout_id`。`EDGE_SLOT_PROFILE=AUTO` 对每个新Layout重新计算最小可用档位，因此新Layout可以比旧Layout更窄、同宽或更宽；显式Profile则继续使用用户指定的预算。新写入进入新Layout的Edge Page，旧边保留在旧Layout页面并继续按页头解码，不强制迁移且EID不变。更新旧边时，新Layout才有的值先写入Property Row，规范槽可以暂时保持旧布局。属性行和槽只要属于同一边类型，就按第 13 节各自解码，这个差异不是损坏。后台迁移Canonical Edge不属于第一期范围。

改变 OUT 或 IN 的排序键也会创建新的 `schema_layout_id`，并按新顺序重写该方向的邻接项。第一期 DDL 不提供这个 `ALTER`。已有布局里的四个排序列不可修改。

### 18.3 删除和类型变更

删除先把顶点类型、边类型或 Label 的 `status` 改成 `HIDDEN`，等待旧查询结束后再物理清理，并把 `status` 改成 `DROPPED`。Label 使用这同一组状态，不另设 `RETIRED`。`DROPPED` 之后原来的 `common_ordinal` 仍然保留，不分配给新的 Label 或顶点类型。仍有可见顶点引用该类型、仍有可见边使用该边类型，或仍有顶点的 Label 位图、外部 Label Set 包含该 Label 时，删除顶点类型或 Label 失败。`DROP GRAPH` 在任一 Segment、属性表或索引仍存在时失败。第一期不在线清空非空图。

安全扩展可以延迟转换，例如更窄整数扩展到更宽整数。不兼容转换要求显式转换表达式、后台校验和错误处理策略。

## 19. 分区变更

### 19.1 在线移动

```sql
ALTER GRAPH ad_graph
REBALANCE PLACEMENT PARTITIONS
TO INSTANCES (0, 1, 2, 3);
```

```text
选择若干 SYS_GRAPH_PLACEMENT 区间
 → 标记 MIGRATING
 → 预热目标节点
 → 更新 preferred_instance 和 route_epoch
 → 新请求进入目标节点
 → 等待旧请求结束
 → 标记 ONLINE
```

搬迁单位是第 5.4 节的连续 Virtual Partition 区间，不是单个顶点。VID 不变。Preferred Instance 是性能提示，节点故障后由 DRC 保证可访问性，并更新路由。

### 19.2 调整 Placement 数量

```sql
ALTER GRAPH ad_graph
SET PLACEMENT PARTITIONS 2048
ONLINE;
```

新的 Placement 数量必须是 2 的幂，并且能整除 Virtual Partition 数量。该操作重写 `SYS_GRAPH_PLACEMENT` 的连续区间，不修改 VID 和边引用。

### 19.3 修改分区键

```sql
ALTER GRAPH ad_graph
REPARTITION BY HASH(region_id, external_id)
MODE REBUILD;
```

分区键决定 Virtual Partition，进而影响 VID。已有数据默认通过重建新布局并切换读流量来完成。

第一期不提供Forwarding模式，因为修改VID还需要同步重写Canonical Edge端点、OUT/IN `neighbor_vid`、ID Map和源分区EID，单个转发指针不足以保证一致性。修改分区键只能执行完整Graph Rebuild并切换读流量。单个顶点不因短期热点改写 VID；热点通过副本、Preferred Instance 和邻接分片处理。

## 20. 向量能力预留

第一期数据结构保留以下接入点：

- 顶点或边属性中的 `vector_id`；
- 邻接项中的可选量化摘要；
- `VectorSeed` 输出 VID Frontier；
- `EdgeVectorFilter` 对一批 EID 批量过滤。

向量索引可使用 oGRAC 页面和分区路由，但其存储格式独立于邻接项。图执行器把向量结果当作普通 Frontier，继续复用分区批量扩展。

## 21. 模块划分与代码落点

| 模块 | 路径 | 内容 |
|---|---|---|
| 持久化结构 | `pkg/src/upgrade_check/knl_graph_persistent.h` | 页面、槽、目录和尺寸断言 |
| 图类型与接口 | `pkg/src/kernel/graph/` | ID、布局、定义校验、访问接口 |
| 页面类型 | `pkg/src/kernel/buffer/knl_page.h` | 新 `PAGE_TYPE_GRAPH_*` |
| Catalog | `pkg/src/kernel/catalog/` | 图、Label Set、ID Map、分区 |
| 集群 | `pkg/src/cluster/` | 图页 CR、批量预取、分区路由 |
| Redo/Undo | `pkg/src/kernel/persist/`、`pkg/src/kernel/xact/` | 新的图日志类型区间和回滚；固定槽更新不能复用 `RD_HEAP_*` |
| SQL 前端 | `pkg/src/ogsql/cypher/` | 独立 OpenCypher Parser、Binder、Lowering |
| 优化与执行 | `pkg/src/ogsql/optimizer/`、`executor/` | Expand、Path、分区交换 |
| 运维 | `pkg/src/ogbox/` | 页面转储和校验 |
| 测试 | `pkg/test/unit_test/ut/kernel/` | 布局和 ID 单元测试 |

现有 `cbo_join_graph_t` 是关系 Join 图，不复用为属性图存储或执行结构。

内核接口的第一阶段形态：

```c
status_t graph_validate_vertex_def(const graph_vertex_def_t *def);
status_t graph_validate_edge_def(const graph_edge_def_t *def);

status_t graph_make_vid(uint16 vpart, uint32 sequence, uint16 generation,
    graph_vid_t *vid);
status_t graph_vertex_locate(graph_handle_t *handle,
    graph_vid_t vid, uint8 access_mode, graph_mapping_guard_t *guard,
    graph_slot_location_t *location);
status_t graph_make_eid(const graph_id_layout_t *id_layout,
    uint16 vpart, uint32 logical_page_no, uint8 slot_id, uint16 generation,
    graph_eid_t *eid);
status_t graph_decode_eid(const graph_id_layout_t *id_layout,
    graph_eid_t eid, graph_eid_fields_t *fields);
status_t graph_edge_locate(graph_handle_t *handle,
    graph_eid_t eid, uint8 access_mode, graph_mapping_guard_t *guard,
    graph_slot_location_t *location);
status_t graph_page_resolve(graph_handle_t *handle, uint16 vpart,
    uint8 segment_kind, uint32 logical_page_no, uint8 access_mode,
    graph_mapping_guard_t *guard, graph_page_resolution_t *resolution);
void graph_mapping_guard_release(graph_mapping_guard_t *guard);
status_t graph_adj_resolve(graph_handle_t *handle, graph_vid_t owner_vid,
    uint8 direction, uint8 mode, graph_adj_locator_t locator,
    knl_scn_t query_scn, graph_adj_object_view_t *object);

status_t graph_get_vertex(graph_handle_t *handle, graph_vid_t vid,
    knl_scn_t query_scn, graph_vertex_view_t *vertex);
status_t graph_get_edge(graph_handle_t *handle, graph_eid_t eid,
    knl_scn_t query_scn, graph_edge_view_t *edge);
status_t graph_adj_open(graph_handle_t *handle, graph_vid_t owner_vid,
    uint8 direction, uint32 edge_type_id, knl_scn_t query_scn,
    graph_adj_cursor_t *cursor);
status_t graph_adj_fetch(graph_adj_cursor_t *cursor,
    graph_adj_entry_view_t *entry, bool32 *eof);
void graph_adj_close(graph_adj_cursor_t *cursor);
status_t graph_expand(graph_handle_t *handle,
    const graph_expand_req_t *request, graph_expand_result_t *result);
```

`access_mode` 固定为 `GRAPH_ACCESS_READ` 或 `GRAPH_ACCESS_WRITE`。所有定位API显式接收Graph Handle，因为相同的64-bit VID/EID值在不同Graph中可以合法存在。Reader成功定位后，在Mapping Guard保护下进入并Pin Buffer、校验Page Identity和 `mapping_version`，然后可以释放Guard。Writer必须继续持有Guard直到取得DRC X和Page Latch、再次校验Version、完成修改并生成Redo，之后才能调用 `graph_mapping_guard_release()`。`graph_adj_open()` 在内部复制Vertex Descriptor后释放Vertex Page latch，再解析Directory/Data Page；`graph_adj_close()` 必须释放当前Buffer、CR Page、Mapping Guard和远程预取资源。

ID构造函数返回 `status_t`，在写入输出参数前校验generation非0、保留值、Virtual Partition范围以及 `logical_page_no <= 0xFFFFFF`；禁止静默截断超出持久化位宽的输入。`graph_adj_resolve()` 使用 `query_scn` 构造顶点槽和目录项的 CR 版本。读到的目录项带 `MIGRATING` 时返回迁移对象里的 `old_root`，否则返回目录项指向的根。

未实现的存储修改和遍历返回明确错误，不能伪造成功。

## 22. 分期实施

### 第一期

- 持久化结构、ID、布局校验和页面容量计算；
- Catalog、ID Map、Label Set；
- 顶点、规范边、DIRECT、PACKED、EXTERNAL 邻接读写；
- EDGE/OUT/IN Inline Properties；
- 第 17.6 节的基本查询，以及跑通 LDBC SNB Interactive v1 所需的查询子集；
- 语句级一致读；
- 单写节点和多读节点；
- 超级节点哈希分片；
- 页面转储、恢复和回归测试；
- 经 `ogracd` 跑通 LDBC SNB Interactive v1 的 IC1–IC14、IS1–IS7、INS1–INS8，口径见第 26.1 节。

第一期内部按第 26 节的 M0–M14 实施。先走跑通 LDBC 的路径 M0–M6、M10–M12，再补 M7 Inline 属性、M8 删除与回收、M9 超级节点、M13 集群和 M14 运维。持久化结构在 M1 一次定稿。M7 之前，`INLINE PROPERTIES`、`SORT BY` 和 `SUPER NODE POLICY` 的 DDL 返回明确的不支持，不写盘。

### 第二期

- Placement 在线迁移；
- 多写路由和跨分区事务压测；
- 事务快照与最终一致策略完善；
- Schema 在线 Backfill；
- 顶点段高水位以下的空槽回收：安全回收后把仍有可分配槽的旧页记入回收集合，分配时先取这些页；
- 向量起点和边过滤；
- 基于统计信息的移动计算选择。

### 后续

- 更完整的 OpenCypher（超出第 17.6 节已列入第一期的子集）；
- 分区键重建工具；
- 自动切图和社区分区；
- 更丰富的压缩邻接格式。

## 23. 错误处理与测试

校验失败包括：

- ID 字段越界或保留值冲突；
- 槽宽、属性宽度或页面容量超限；
- 不支持的编码、邻接模式或分片策略；
- generation 不匹配；
- Graph、Segment、Virtual Partition、Logical Page、Mapping Epoch、Page Generation、页面类型、Identity Version或Page Type Format Version不匹配；
- Extent不是PRESENT、已经RETIRED、页偏移越界或Physical Extent跨Datafile边界；
- 悬空 VID、EID 或 RowID；
- OUT/IN Mode与Descriptor Root类型不匹配；
- Adjacency owner、方向、Edge Type、Directory Version或Entry长度不匹配；
- 未指定重建模式就修改分区键；
- OUT/IN 属性无法从规范值编码或校验；
- TIME Base 不是明确时间字面量，或使用动态时间、会话状态；
- Inline 表达式包含非确定性函数、子查询或跨对象引用；
- `OVERFLOW=WARNING` 但不存在可回读的规范原值；
- `HASH32_VERIFY` 无法保留和执行原始验证谓词。

测试覆盖：

- VID/EID 边界值和往返；
- 24-bit Edge逻辑页号、8-bit Slot和16-bit generation边界；
- generation 不匹配；
- 所有持久化结构的大小和偏移；
- `graph_segment_head_t`、Extent Map和公共Page Identity的编码、恢复及反向校验；
- `graph_page_identity_t` V1固定24B，前4B兼容前缀、`identity_bytes`边界与4B对齐校验；
- 未来V2读取器读取正式V1 Identity，V1读取器拒绝未知Identity Version；此前32B无版本草案只允许迁移或重建；
- Segment、Extent Map、Vertex、Edge、Adjacency Directory和Adjacency Data格式版本独立演进，升级其中一种不改变其他Page Type版本；
- Identity及每种Page Type新版本在全体可接管节点支持前禁止写入；
- 各Page Type Header的注册版本与精确 `header_bytes` 匹配、4B对齐、页面边界、追加字段定位和未知Format Version拒绝；
- Extent主路径直接计算、Extent级Radix跨层查找和陈旧Mapping Epoch拒绝；
- Logical Page边界 `0/0xFFFFFF/0xFFFFFFFF` 的64-bit覆盖范围计算；
- Extent Entry的PRESENT/RETIRED、页偏移、Page Count、Extent Epoch和Allocation Generation校验；
- Extent Cache中 `mapping_version` 相同但 `allocation_generation` 不同的Entry必须失效；
- DRC Extent资源代次不匹配，以及Physical Extent回收重分配后的旧缓存和延迟响应必须被拒绝；
- 两个Extent并发修改同一已存在Extent Map Leaf时必须通过Page Latch串行化；
- 并发扩展Extent级Radix时，完整路径COW、唯一Root Reference CAS和失败重试；
- 复制期间并发写冻结、Resolve与Publish竞争及Mapping Guard读写互斥；
- Writer持有Mapping S Guard直到DRC X、Page Latch、页面修改和Redo生成全部完成；
- Extent翻译缓存失效确认和 `mapping_version` 校验；
- Extent级Radix增长时新路径节点先持久化、Root作为唯一发布点，以及Crash后旧树或新树原子可达；
- 新页Redo、映射发布Redo、Commit/Flush各Crash Point恢复到完整旧映射或完整新映射；
- 进入易失MAPPING_BUSY后Crash不会在持久化Entry中留下该状态；
- 两个整Extent搬迁并发时按Logical Extent串行化或CAS重试；
- DRC延迟响应、DCS传输、Buffer Pin和Mapping Guard未结束前禁止复用旧Physical Page；
- Partial Extent、Checked Page-ID Addition和Datafile边界；
- extent/ref/chunk Epoch及mapping_version回绕静默或退休；
- Standby ABR将Graph坏页修复到原Buffer与原 `page_id`，不更新Extent Map；
- Backup + Redo ABR只接受同一 `page_id`，并由 `RESTORE FLUSHPAGE` 写回原file/page offset；
- 数据页、Segment Head、Root/Child Extent Map页分别从Extent Entry、Catalog、Segment Head Root、Parent Reference构造ABR预期身份；
- ABR只接受集群兼容矩阵支持的Identity/Page Type Format Version组合，并使用注册的精确Header长度解析；
- Graph各Page Type在Checksum重算和任何写回前，按ABR请求上下文校验完整Page Identity、Page Type、PCN和Page ID；不匹配时拒绝写回；
- Graph各Page Type完成ABR原位写回后再次通过Page Identity与Checksum校验；
- 原位置永久不可写时由存储层坏块重映射或整Extent搬迁，第一期不存在单页映射覆盖；
- Phase 1拒绝启用 `GRAPH_MAP_FEATURE_PAGE_EXCEPTION`，不注册或分配对应Page Type及持久化结构；
- 8KB 页面容量；
- 固定槽页ITL区域耗尽时不移动Slot Area；
- Vertex/Edge Allocation Bitmap位于固定ITL数组和Slot Array之间，Offset/Bytes公式及页面边界校验；
- Allocation Bitmap的LSB-first位序、尾部保留bit为1、`used_slots`仅统计有效Slot；
- `free_hint`陈旧、回绕、满页 `UINT16_MAX`、删除后降低Hint及越界损坏校验；
- Slot初始化、Bitmap置位、`used_slots/free_hint`更新的Redo原子性；
- 删除事务提交且不可回滚、旧快照结束、Undo不再引用后，清bit、递减计数和降低Hint的Redo原子性；
- generation为 `UINT16_MAX` 的Vertex/Edge Slot转为RETIRED，保持Bitmap bit和 `used_slots`且永久不可复用；
- sequence 到页和槽的定位；
- 图级0/8/16B Vertex Inline预算及48/56/64B Slot定位；
- 三种Vertex Slot的48B公共前缀字段偏移完全一致，8B/16B Inline Payload都从offset 48开始；
- OUT/IN Mode Nibble独立变化及两个12B Descriptor的结构一致性；
- Descriptor Root Locator无效值、Page Root、Object Root、generation不匹配和回绕退休；
- Adjacency/Directory Logical Page回收后永久退休，Object Slot仅在原页面身份内复用；
- 40/48/56/64B Edge Page的页内固定槽定位；
- Edge Page Header与Graph、Page Type、Edge Type、Schema Layout、Edge Format Version和Slot宽度交叉校验；
- Edge逻辑页清空后不允许更换逻辑身份或Layout；保持Slot内容、Page Generation和Layout时允许整Extent物理搬迁，并要求Extent Epoch原子递增；Slot generation回绕时退休；
- Inline Edge字段保持零值，低度边进入多个顶点共用的 Packed 页；同一页的对象主人各不相同，页头 `owner_vid` 为 0；
- 共页对象超过 2048B 或单类 32 条后才切换到独占目录页；本页放不下时换到另一张共页，Mode 保持 `PACKED_DIRECTORY`；该方向没有可见边时回到 `NO_ADJACENCY`；旧快照仍读取旧对象；
- OUT 与 IN 各自保存排序字节和升降序；`0x00` 表示这一边不排序，`0x80` 表示按该方向投影 0 排序；`CLICKED` 两边的 timestamp 降序都使用 `0x80`；
- 边页空闲目录按四档空闲比例分桶；共享目录页按方向各分四桶，OUT 用桶号 0–3，IN 用桶号 4–7，OUT 的写入取不到 IN 页。有资格进入目录的页要么在唯一一个桶中，要么处于 `CHECKED_OUT`；弹出后仍满足归还条件就必须归还；
- 空闲目录的弹出和归还是只写 Redo 的独立原子操作，用户事务回滚不把页放回栈里；弹出后崩溃或事务回滚留下的 `CHECKED_OUT` 页，在页上所有 ITL 的事务结束后由下一个持有该页 X Latch 的写入、回滚或回收归还；
- 共用页面结构的逻辑 Undo：两个事务在同一页各分配一个槽，先分配的回滚后，另一个事务的位图位、`used_slots`、`live_count` 和顺序数组项都还在；
- `virtual_partition_count` 和 `placement_partition_count` 为 `UINT32`，分区号字段保持 16 bit，个数不超过 65536；
- 0/8/16B 方向属性预算；
- Adjacency Directory Header为36B，前2B兼容前缀不变，`directory_version` 仍为32 bit；
- 独占目录链只有 `next_page`，拆分和合并从已发布根扫描前驱；共页的 `next_page` 为空，空闲页走字节桶；旧引用退出前不回收页面；
- `live_object_count` 为16 bit且不超过 `object_count`，回绕被拒绝；读取按 `object_count` 扫描全部Slot；
- Directory页8 bit `flags` 的 bit 2、bit 3、bit 7 为1时拒绝解析；
- 目录页 Side Slot 的对象种类：种类 0 和 6–15 拒绝解析；共页上只接受 `OWNER_LISTS`；按边类型查找只比较 `DIR_ENTRY`；目录项的 `root_locator` 与它指向的对象种类、`shard_count` 不一致时视为损坏；
- `directory_version` 在目录页和邻接数据页都固定为32 bit；比较的是本次读到的根页版本，新链发布后旧链仍按自己的版本可读；新链版本等于上一条独占链的版本加 1，分片和重分片不改版本；16 bit回绕不得被当作当前目录，旧引用未退出时禁止复用；
- DIRECT、PACKED、EXTERNAL 和 SHARDED 的 Root 解析；`EXTERNAL_DIRECTORY` 与 `SUPERNODE_SHARDED` 解析到同一个目录根；`SUPERNODE_SHARDED` 的顶点出现第二种边后 Mode 回到 `EXTERNAL_DIRECTORY`，已有分片不动；
- Packed对象晋升External Directory、小列表改挂邻接数据页都在一个事务内完成：旧快照读取旧对象，新快照读取新结构；等在旧对象上的写入在提交后写进新结构；该事务回滚后顶点槽和目录项恢复原值；
- 分片和重分片：搬迁期间带 `MIGRATING` 的查询只读旧结构且结果完整；双写的插入、删除和修改在新旧结构里一致；不知情的写入由后台补上；已带 `COPIED` 的项被删除或修改后，新结构里的那一份同步变化；复制事务回滚后 `COPIED` 和新结构里的项一起消失；切换不阻塞写入，切换后的查询不漏边、不重复；最小快照 SCN 超过切换提交 SCN 之前不回收旧结构；重启后后台从头扫描并跳过已带 `COPIED` 的项；每个分片保留自己的 `next_page` 链；
- 建边和删除顶点并发：两个事务各自提交之后，不存在端点已删除的边；互相等待时由死锁检测回滚其中一方；未提交的删边回滚后，等待中的删除顶点按 `RESTRICT` 被拒绝；
- Directory/Adjacency Side Slot整理不改变object_slot和generation；
- OUT Entry保存dst VID、IN Entry保存src VID，并按对方VID跨分区分桶；
- 顶点段第一期只推进 `next_logical_page_no`，序号由逻辑页号和槽号算出；高水位以下的空槽回收留到第二期，复用原来的 `local_sequence`；
- 有排序键的邻接数据页按 `ordered_slot[0 .. ordered_count)` 扫描，比较使用编码类型的数值；标删除的项留在数组里，回滚删除不需要重新找空间，安全回收时才拿掉；更新排序键不改变 EID；降序链从链头读到整页越界后停止；
- Directory Entry 和 Shard Entry 的 `edge_count` 是提示，热路径只更新数据页 `live_count`；提示为 0 不能跳过数据；
- `schema_layout_id` 在图内从 1 统一编号；边布局分别记录 `edge_inline_bytes`、`out_inline_bytes` 和 `in_inline_bytes`；
- Phase 1 Adjacency Data Header为56B，不包含Zone Map、Bloom或页面级失效掩码；V2摘要只能通过新Format Version和整页重写启用；
- Property Row的 `owner_id` 和 `owner_generation` 必须等于槽，不相等视为损坏；同一类型的新旧 `schema_layout_id` 各自解码，其他类型的布局视为损坏；属性表拒绝用户直接 DML 和 `SHRINK SPACE`，行内更新变长后槽里的 RowID 不变；
- 多 Label 的 32 bit 复用：类型名自动占用常用序号，创建顶点时字内必须包含类型名，可见顶点不能是 0；`CREATE LABEL ... COMMON` 才申请序号，255 表示非常用；外部集合按 `label_id` 保存完整成员，指纹碰撞要逐成员比较；旧集合在顶点、Undo 和快照都不再引用前不删除；`common_ordinal` 不复用、`0x80000000` 拒绝；Label 的 `HIDDEN`/`DROPPED` 与顶点类型相同；
- `INLINE_TIME32`/`INLINE_TIME64` 的边界、时区、单位和不可变 Base；
- 所有 INLINE 数字目标类型的现有 CAST 语义、REJECT 原子回滚和两位状态转换；
- `00` NULL、`01` 有效 Inline、`10` 规范值回读三种状态的读写；
- WARNING 状态 `10` 必须逐Entry识别，不能被页面级判断错误排除，并能批量回读规范值；
- 任意确定性表达式的规范化匹配，以及非确定性表达式拒绝；
- `HASH32_VERIFY` 的多列、NULL、类型、Collation、参数顺序和碰撞后原值验证；
- Hash 算法版本在不同节点和恢复后的稳定性；
- 跨页创建边的原子性；
- 邻接属性过滤不读取未命中的 Edge Slot；
- 同一查询 SCN 下的多跳可见性；
- 恢复后 ID、目录和属性一致。

## 24. 已吸收的设计修正

| 早期想法 | 当前设计 | 原因 |
|---|---|---|
| VID 使用 16+40+8 | 16+32+16 | 为高频删除提供足够 generation |
| VID和EID使用相同的16+32+16解释 | VID为16+32+16；EID为16+24+8+16 | EID需要同时编码逻辑页与页内槽 |
| 固定 128B 槽和 4–8 条内嵌边作为默认 | 图级Vertex Inline为0/8/16B，默认0B；第一期不在Vertex Slot中保存Inline Edge | 保证同一图槽宽固定，并控制百亿顶点空间和顶点页争用 |
| Vertex Inline插在Meta与Property RowID之间 | 三档Vertex Slot共享48B公共前缀，Inline Payload统一追加在尾部 | 固定Property RowID和OUT/IN Descriptor偏移，复用访问、恢复与校验代码 |
| 所有Canonical Edge固定64B | Page内固定，按Layout使用40/48/56/64B | 保持直接定位，同时提高无属性边和窄边的页面密度 |
| 邻接项使用 edge_token | 普通邻接项使用完整 EID | 降低重建和恢复复杂度 |
| 用户配置 Covering Properties | 用户配置 EDGE/OUT/IN INLINE | 直接表达三个物理副本 |
| 每个顶点独立 Directory Page | 低度顶点共用 Packed 页；对象变大后才进入独占目录、邻接数据页或分片 | 低度顶点避免每人一页，超级节点仍可独立分片 |
| 图分区绑定一个 DRC 分区 | 两类分区正交 | DRC Master 可分散，本地性由 Page Owner 保证 |
| 单 Label | 32 bit `label_set_id` 复用为常用 Label 位图，放不下时使用外部 Label Set | 常见角色组合直接在顶点槽判断，同时支持任意 Label 组合 |
| 顶点类型和可选身份都叫 Tag 或都用接近的 CREATE 语法 | 类型用 `CREATE VERTEX TYPE`，可选身份用 `CREATE LABEL` | 类型决定存储模式并自动占用常用序号；只有 Label 使用 `COMMON`，非常用写 255 |
| ID Map 按 Label | ID Map 按 ID Namespace | Label 可变，业务身份不变 |
| 业务 ID 直接乘槽宽定位 | External ID 映射到 VID | 业务 ID 稀疏且需要稳定代次 |
| `UINT32_DELTA`、`FIXED32_2` 等专用 Codec | `INLINE_TIME32`/`INLINE_TIME64` 和通用扩展 CAST | 复用 SQL 转换语义，避免大量专用编码 |
| Inline 时间类型使用 `TIME32`/`TIME64` | 全部 Inline CAST 目标类型使用 `INLINE_` 前缀 | 与属性列上的 `TIMESTAMP`、`INTEGER` 等普通 SQL 类型区分 |
| 动态时间 Base 或 Page Base | Schema 中的明确不可变时间字面量 | 更新和迁移不会改变 Inline 语义 |
| Hash 值直接参与等值判断 | `HASH32_VERIFY` 预过滤后校验原值 | 处理 32-bit Hash 碰撞 |
| 一个 Hot Property Bitmap 位 | 每个投影两位的 Inline Property State | 区分 NULL、有效值和 WARNING 回读 |
| 每个Logical Page维护独立映射Entry | Extent Map主路径 + 现有原位ABR；只允许整Extent重映射 | 普通访问只做Extent翻译，避免为极低概率坏页维护第二套映射、缓存和恢复协议 |
| Phase 1邻接页持久化Zone Map、Bloom和失效掩码 | 56B Header只保留 `free_begin/free_end`；摘要延后到Format V2 | 8KB页面直接扫描成本较低，避免未经基准验证的摘要维护、删除重建和MVCC复杂度 |
| Directory Header按对齐空隙穿插字段 | 36B Header，删除 `directory_level` 和 `prev_page` | 第一期不是多层目录树；后继链从已发布根正向到达全部页面，减少拆分时要原子更新的链接 |
| Directory `live_object_count` 使用32 bit、`flags` 使用16 bit | 两者分别缩为16 bit和8 bit | 32KB页面最多约1361个最小目录对象；页级标志只校验模式，未知保留位拒绝解析 |
| `directory_version` 缩为16 bit | 目录页和邻接数据页都固定使用32 bit | 16 bit回绕会把旧目录页误认为当前目录，造成邻居重复、丢失或写入旧页面 |
| 读目录时要求页面等于当前最新 `directory_version` | 期望版本取本次按查询 SCN 读到的根页 | 新链发布后，旧快照仍要沿旧版本读到旧邻居 |
| 重分布尚未切换时，新边只写新分片 | 搬迁期间写入方同时写新旧两个结构；查询在切换前只读旧结构，切换后只读新结构 | 只写新分片时，切换前的查询会丢边 |
| 迁移对象保存 `switch_scn`，查询用它选根 | 不保存切换 SCN；查询按读到的目录项或顶点槽的 CR 版本选结构 | 切换事务写页面时还没有提交 SCN |
| 切换事务挡住新插入，再把尾部一次复制过去 | 旧项带 `COPIED` 标记；后台按页链扫描；切换不阻塞写入 | 没有现成的锁能挡住插入；EID 不单调，不能当进度；复制之后的删除和修改必须同步到新结构 |
| `PACKED→EXTERNAL` 也写迁移对象 | 触发它的事务在一个事务内搬完并发布 | 对象不超过 2048B 且只有一个 ITL，不需要后台复制 |
| 共用的位图、计数和顺序数组按旧值写 Undo | 私有字节保存旧值；共用结构记录操作，回滚时做相反的操作 | 按旧值恢复会抹掉同一页上其他事务的修改 |
| 顺序数组的长度等于 `live_count`，删除时拿掉数组项 | 新增 `ordered_count`；删除只标记，回收时才拿掉 | 回滚删除要把 2 字节放回去，页上可能已经没有空间 |
| 空闲目录的弹出和归还属于用户事务，占用 ITL | 只写 Redo 的独立原子操作，目录页 ITL 为 0 | 与现有堆表空闲页管理一致；一个长事务不再占住整条桶链 |
| 创建边不检查端点，删除顶点只看快照里的边 | 建边写完邻接项后复查两端顶点槽；删除顶点先标槽再查邻接的当前版本 | 两个并发事务各自看不到对方时，会留下指向已删除顶点的边 |
| 属性行的 RowID 可能陈旧，读后靠身份列识别 | RowID 在行存活期间不变；属性表不接受用户 DML 和收缩；身份不符只表示损坏 | 没有按 VID 或 EID 找回属性行的路径，RowID 一旦陈旧就无法修复 |
| 目录页上的对象靠上下文区分 | Side Slot `flags` 高 4 位保存对象种类 | 目录项、小列表、分片数组和迁移对象可以在同一页，按边类型查找必须只看目录项 |
| `SUPERNODE_SHARDED` 的根是单独的分片目录对象 | 根与 `EXTERNAL_DIRECTORY` 相同，都是独占目录链的第一页 | 出现第二种边时只加一条目录项并改 Mode，不搬数据 |
| 两个方向的共享页共用四条空闲桶链 | OUT 用桶号 0–3，IN 用桶号 4–7 | 共享页不混方向，共用桶会让 OUT 的写入取到 IN 页 |
| 超级节点不使用溢出页链 | 每个分片有自己的 `next_page` 链，分片之间并列 | 一个方向的边不再是一条链，每一片内部仍然是 |
| 属性行的 `schema_layout_id` 必须等于槽 | 身份列必须等于槽；同一类型的新旧布局各自解码 | 新布局的值可以先写入属性行，规范槽暂时保持旧布局 |
| 外部 Label Set 用成员位图判断非常用 Label | Cache 保存 `label_id` 集合；创建顶点时字内包含类型名 | 非常用 Label 的序号是 255，没有位可以测试；全 0 的字匹配不到类型 |
| Label 删除使用 `RETIRED` | Label 与顶点类型一样使用 `HIDDEN` 然后 `DROPPED` | 删除流程和 Catalog 枚举使用同一组状态；序号仍然不复用 |
| 公共Identity统一管理所有页面布局版本 | 24B公共Identity只管理自身版本；每种Page Type Header独立管理格式版本和长度 | 解耦公共身份与Vertex、Edge、映射及邻接格式演进，同时支持追加字段和滚动升级门禁 |
| 图单独指定 `PAGE_SIZE`，DDL 声明 `ZONEMAP` | 图使用数据库页大小；第一期邻接页不保存 Zone Map | Buffer、表空间和 Redo 只有一个页大小；页面级摘要已经推迟到 Format V2 |
| 属性行私有 24B 图身份头 | 普通 PCR 堆表加 `owner_id`、`owner_generation`、`schema_layout_id` 系统列 | 复用行格式、加列、LOB 和迁移链，避免堆扫描把私有头当成用户列 |
| 低度边的第一条进入独占邻接页 | 多个低度顶点共用 Packed 页，对象头保存 `owner_vid`；超过 2048B 或 32 条后才独占 | 一度顶点不再各占一页；百亿一度顶点从约 80TB 降到约 630GB |
| 共页放不下下一次写入就升到独占目录页 | 当前版本仍不超过 2048B 和单类 32 条时换到另一张共页；该方向没有可见边时回到 `NO_ADJACENCY` | 邻页挤满或删光边都不再把低度顶点变成独占页 |
| 排序字节 0 同时表示不排序和投影 0 | bit 7 表示有排序键，低 3 位是投影序号 0–7 | `CLICKED` 按 timestamp 排序可以落成 `0x80`，又不和“不排序”冲突 |
| OUT 和 IN 共用一个 `sort_ordinal` | `out_sort_ordinal` 与 `in_sort_ordinal` 各自保存 | 两边的投影序号 0 可以是不同属性；目录项本来就按方向分行 |
| 分区个数使用 `UINT16` | `virtual_partition_count` 和 `placement_partition_count` 使用 `UINT32` | 65536 可以入库；页上的 16 bit 分区号保持不变 |
| 空闲边页只做一条栈，弹出后可能不再归还 | 按剩余空槽分四桶，弹出的页在仍有空槽时归还到对应桶 | 并发分配拿到不同页，半空页不会从目录中消失 |
| 顶点段没有高水位以下的空槽回收 | 第一期只推进高水位；第二期把仍有空槽的旧页记入回收集合 | 序号由页号和槽号决定，回收不能改 VID；第一期不扫描全段 |
| 独占邻接页按槽号扫描 | 有排序键时用 `ordered_slot` 数组，页链按键有序 | 槽号不能改，否则 Locator 失效；追加写在页尾对不上时间降序 |
| 每次插入都更新目录上的精确计数 | 热路径只更新本数据页的 `live_count`，目录计数是提示 | 多个分片项在同一目录页时，精确计数会把插入重新串行化 |
| 边布局只有一个 `inline_value_bytes`，类型各自编号 | 图内统一编号，并分开记录 EDGE、OUT、IN 三种宽度 | 点击边的规范槽、OUT 和 IN 不是同一档宽度 |
| 第一期查询只有一跳和 `*1..6`，最短路径放在后续 | 第一期包含第 17.6 节列出的 LDBC 查询子集 | 交付目标包含全部 Interactive 用例，最短路径无法改写掉 |
| 一个边类型名只有一对端点 | 同名边类型按端点对各占一个 `edge_type_id` | `IS_LOCATED_IN`、`HAS_TAG` 各有多组端点，页面格式不因此改变 |

## 25. 总体确认清单

确认本文表示同意以下基线：

1. 原生图页面、复用 oGRAC 事务和 DRC。
2. VID使用16-bit虚拟分区、32-bit序号和16-bit代次；EID使用16-bit虚拟分区、24-bit逻辑页、8-bit页内槽和16-bit代次。
3. 图虚拟分区、Placement、Preferred Instance、DRC 分区和 Page Owner 互不替代。
4. 同一图的Vertex Slot固定；图创建时选择0B、8B或16B Inline预算，默认0B，对应48B、56B或64B Slot；第一期Inline Edge关闭，低度边放在多个顶点共用的 Packed 页上。共页放不下当前版本时换页，不改变 Mode；该方向没有可见边时回到无邻接。
5. 每条边有唯一Canonical Edge Slot；Edge Page内槽宽固定，不同Layout可使用40B、48B、56B或64B。
6. OUT/IN各使用相同的12B Descriptor但独立Mode；目录按Edge Type路由，并选择DIRECT、PACKED、EXTERNAL或SHARDED。
7. 用户通过 EDGE、OUT、IN INLINE PROPERTIES 控制三处属性副本。OUT 和 IN 各自保存一个排序键。有排序键的邻接数据页按槽号顺序数组扫描，比较使用编码类型的数值。布局编号在图内统一分配，并分别记录三类 Inline 宽度。
8. 多 Label 复用 32 bit `label_set_id`：常用 Label 使用内联位图，其余组合使用按 `label_id` 保存完整成员的外部 Label Set。可见顶点包含类型名。顶点类型名自动占用常用序号；可选身份用 `CREATE LABEL`，只有它使用 `COMMON`。ID Namespace 保持不变。
9. 超级节点按邻居哈希等方式分片。每个分片有自己的页链。分片和重分片期间写入方同时维护新旧两个结构，后台复制完成后切换，读和写都不停。
10. 第一期单写多读，多写通过分区亲和扩展。
11. 分区键变更默认重建；Placement 和 Preferred Instance 可在线调整。
12. 向量能力先预留 Frontier 接口，不进入第一期存储关键路径。
13. 第一期时间编码只提供显式 Base 的 `INLINE_TIME32`/`INLINE_TIME64`；数值使用通用 Inline CAST；Hash 使用 `HASH32_VERIFY` 并强制原值校验。
14. Vertex、Edge 和 OUT/IN Inline 投影使用两位状态编码，严格区分 NULL、有效值和规范原值回读。
15. Segment只使用Chunked Extent Map，超大或稀疏Segment可用Extent级Radix容器；坏页复用现有原位ABR，原位置永久不可写时使用存储层重映射或整Extent搬迁；所有Graph Page保存并反向校验公共身份。
16. 固定Vertex/Edge Slot Page预留不可增长的ITL区域；Adjacency/Directory使用带generation和ITL的8B Side Slot。页上多个事务共用的位图、计数和顺序数组按操作回滚，不按旧值恢复。空闲目录的弹出和归还不属于用户事务。
17. OUT Entry保存完整dst VID，IN Entry保存完整src VID；跨分区Frontier根据Entry中的VID分桶。
18. Property Row复用普通PCR Heap表。`owner_id` 和 generation 必须等于槽。同一类型的新旧 Schema Layout 各自解码，不插入私有24B行前缀。
19. 公共Graph Page Identity固定24B V1兼容前缀；Segment、Extent Map、Vertex、Edge和两类Adjacency页面在各自Header中独立管理8-bit Format Version与Header长度。
20. Phase 1 Adjacency Data Header为56B，只使用 `free_begin/free_end` 管理变长空间；Zone Map、Bloom Filter和页面级失效掩码延后到独立Format V2，并通过整页重写启用。
21. 第一期按第 26 节实施。LDBC 用例算通过，必须经服务端执行并与参考答案逐行一致。同名边类型可以有多组端点。Cypher 用 `USE GRAPH` 选择图。多值属性按字符串或 JSON 存放。

以下参数保留为上线前基准测试项，不改变上述结构：

- 实际 Placement Partition 数量；
- 业务分区键和边切割率；
- 各 Edge Type 的 OUT/IN 属性编码；
- 超级节点晋升阈值；
- 拉页与移动计算的切换阈值；
- Logical Extent页数；
- 最终一致模式允许的陈旧窗口。

## 26. 第一期实施计划

本节把第 22 节的第一期拆成可独立验收的里程碑。各里程碑开工时另写任务级步骤，放在 `docs/superpowers/plans/`。步骤里的类型名和函数名以第 21 节和本节为准；要改名时先改本文。不估算日历时间。

页面操作分两层。纯函数层接收页面缓冲区和参数，例如在一张顶点页上分配槽。会话层负责 Latch、Redo、Undo，并调用同一个纯函数。回放函数也调用这个纯函数。纯函数层由不启动实例的单元测试覆盖，会话层由 SQL 回归和崩溃恢复脚本覆盖。

### 26.1 交付口径

一个 LDBC 用例算通过，必须同时满足：

1. 语句经 `ogsql` 或 `ogconn` 发给 `ogracd`，由服务端的 Cypher 前端和图存储执行。
2. 返回结果与参考答案逐行逐列相等。顺序敏感的查询比较顺序，其余先排序再比。
3. 参考答案由两套互相独立的实现算出，并且彼此一致。第一套是官方参考 SQL，在 DuckDB 或 PostgreSQL 上跑同一份数据。第二套是移出内核后的内存参考实现。两套不一致时逐条查清，不以其中一套单独写入参考答案。

报告结果时分开给三个数：执行了多少条、其中多少条有参考答案可比、比对一致多少条。只检查排序、条数或端点存在，不算通过。

LDBC 官方流程是由参考实现生成 `validation_params`，再交给官方 driver 校验。接入官方 Java driver 是第 26.4 节 M12 的可选任务，不代替上面的两套对照。

### 26.2 已有实现

截至本节写入时，仓库里和图相关的代码是：

| 项 | 状态 |
|---|---|
| `pkg/src/kernel/graph/knl_graph_id.{h,c}` | VID/EID 编解码，符合第 6.1 节和第 21 节。保留。 |
| `pkg/test/unit_test/ut/kernel/graph_id_test.c` | 自带 `main` 的检查程序，没有接入 `knl_test` 或其它构建目标。 |
| `knl_graph_snb.c`、`knl_graph_query.c` 及其头文件 | 写死 LDBC 类型的内存原型。没有页面、Buffer、Redo、Undo、MVCC、Catalog 和 Cypher。建顶点和建边调用了 ID 编码后丢弃结果。直接使用 `malloc`、`fprintf`、`strcpy`。文件在 `pkg/src/kernel/graph/`，并被列进内核构建，下一次构建会链进 `libogkernel`。 |
| 原型的查询检查 | 没有对照期望结果。IC1 用另一套跳数展开核对距离；多数查询只检查自身的排序、条数或日期范围；IC6、IC12 没有断言；IC14 只走一条最短路。 |
| 第 7–17 节的其余内容 | 未实现。页类型枚举止于 `PAGE_TYPE_PUNCH_PAGE`，日志类型没有 200–239 区间，没有 `pkg/src/ogsql/cypher/`，没有 `SYS_GRAPH*` 系统表。 |
| 参考答案 | 测试数据不带期望输出。仓库里目前没有可对照的答案文件。 |

M0 把内存原型移出内核，改造成第 26.1 节的第二套参考实现。在此之前，不把该原型的运行结果称为用例通过。

### 26.3 顺序

```text
M0 基线 ── M1 结构与布局 ── M2 Catalog 与 DDL ── M3 Segment 与 Redo
                                                    │
                                   M4 顶点 ── M5 边与共页邻接 ── M6 独占目录与邻接数据页
                                                                         │
              ┌──────────────────────────────────────────────────────────┤
              │ 跑通 LDBC 的路径                                          │ 第一期其余部分
       M10 基本查询 ── M11 LDBC 查询子集 ── M12 端到端            M7 Inline ── M8 删除与回收 ── M9 超级节点
                                                                         │
                                                                  M13 一写多读 ── M14 运维与收口
```

M7–M9 只依赖 M6，可以与 M10–M12 并行。M13 依赖 M3–M9。M14 在其余里程碑之后收口。

LDBC 测试图的度数远低于默认晋升阈值 100000，更新流只有插入，单节点即可运行。因此 M7、M8、M9、M13、M14 不在跑通 LDBC 的必经路径上。先完成 M0–M6 和 M10–M12，再补这五项。代价是 M7 落地时要给已经存在的执行器补上 Inline 过滤下推。

### 26.4 里程碑

#### M0 基线与参考答案

把 `knl_graph_snb*` 和 `knl_graph_query.c` 移到 `pkg/test/ldbc_snb/ref/`，从内核构建清单删除。`pkg/src/kernel/graph/` 只保留 ID 编解码。用真实构建跑通 `ogracd`，并跑一遍改动前已有的 SQL 回归，记下基线。ID 测试接入不启动实例的单元测试目标。

用第 26.1 节的两套实现，为 IC1–IC14、IS1–IS7 生成「只装初始数据」和「应用全部更新之后」两个时点的参考答案。修正内存参考实现里缺失的检查，包括 IC14 的全部最短路。两套一致才写入 `pkg/test/ldbc_snb/golden/`。并列排序、时区和 NULL 排序有分歧时，以 LDBC 规范文本裁决。

验收：新构建出的 `ogracd` 不含 `snb_` 符号；已有回归与改动前一致；21 条读查询的全部替换参数都有参考答案，两套实现的差异数为 0，或者每条差异都有书面结论。

#### M1 持久化结构与布局计算

对应第 6、7.1、7.3、7.4、7.5、8.1、8.2、9、10.3、11 节的结构定义，以及第 23 节的大小和偏移测试。

`pkg/src/upgrade_check/knl_graph_persistent.h` 一次定义第 7 节编号 01–28 用到的全部持久化结构。页类型增加 `PAGE_TYPE_GRAPH_SEG_HEAD`、`PAGE_TYPE_GRAPH_EXTENT_MAP`、`PAGE_TYPE_GRAPH_VERTEX`、`PAGE_TYPE_GRAPH_EDGE`、`PAGE_TYPE_GRAPH_ADJ_DIR`、`PAGE_TYPE_GRAPH_ADJ_DATA`、`PAGE_TYPE_GRAPH_FREE_DIR`。同步检查引用 `PAGE_TYPE_COUNT` 的视图、转储、恢复和备份代码。

布局函数按页大小、槽宽和 ITL 容量算出 `slots_per_page` 以及 ITL、位图、槽区的偏移。边页结果超过 256 时截为 256。`graph_validate_vertex_def` 和 `graph_validate_edge_def` 在这里实现。

验收：每个结构的大小和关键字段偏移与本文一致；8KB 页上 48B 顶点槽 164 个、64B 顶点槽 123 个、40B 边槽 196 个；16KB 和 32KB 同样复算；未知 Identity 版本和未注册的 Format Version 被拒绝；完整构建通过，已有回归不变。`pcr_itl_t` 的真实大小与第 7.1 节容量数字不一致时，先改本文再改代码。

#### M2 Catalog 与图 DDL

对应第 17.1–17.4、17.7、15、11.8、18.3 节。

建立 14 张 `SYS_GRAPH*` 系统表和索引，写入 `initdb.sql` 和升级脚本。实现 `CREATE GRAPH`、`CREATE VERTEX TYPE`、`CREATE LABEL`、`CREATE EDGE TYPE`、`USE GRAPH` 和对应的 `DROP`。`DROP` 走 `HIDDEN` 再 `DROPPED`，对象非空时拒绝。每个顶点类型和边类型各建一张带 `owner_id`、`owner_generation`、`schema_layout_id` 的属性堆表，拒绝用户直接 DML 和 `SHRINK SPACE`。字典缓存提供按名查找顶点类型、按名和端点查找边类型、查找 Label 和 Schema Layout。同名边类型按第 17.4 节占多个 `edge_type_id`。常用 Label 序号和 `schema_layout_id` 在 Catalog 锁下分配。

本里程碑对 `INLINE PROPERTIES`、`SORT BY`、`SUPER NODE POLICY` 返回明确的不支持。

验收：建图建类型后能查到系统表行；重名、非法槽宽、非 2 的幂分区数、第 32 个常用 Label、非空 `DROP` 都失败；DDL 回滚不留行；重启后 Catalog 仍在。新建库和旧库升级都能得到这 14 张表。集群上的字典缓存失效广播留到 M13。

#### M3 Segment、Extent Map 与图 Redo

对应第 7.2、7.3、7.6 节。

Segment 按首次写入延迟创建，Entry 登记到 `SYS_GRAPH_SEGMENT`，Extent 仍由现有表空间分配。实现 Extent Map 的单层和 Radix 增长，增长走整路径复制，只在 Segment Head 的 Root 引用上做一次发布。`graph_page_resolve` 按第 7.2 节的七步解析，身份或版本不符时先释放再重试。Mapping Guard 的接口在这里定下来，本里程碑给出单节点实现，集群实现留到 M13。落地 `RD_GRAPH_FORMAT_PAGE` 和 `RD_GRAPH_EXTENT_PUBLISH`。

验收：逻辑页 0、`0xFFFFFF`、`0xFFFFFFFF` 的覆盖范围用 64 位计算；`PRESENT`、`RETIRED`、页偏移和跨数据文件边界被拒绝。在「新页 Redo 已写、映射尚未发布」和「映射已发布、事务尚未提交」两处杀进程，重启后只能看到完整的旧映射或完整的新映射。一个 Segment 增长到需要二级 Radix 后，重启仍能逐页解析。整 Extent 搬迁和 ABR 身份校验留到 M14。

#### M4 顶点、属性行、ID Map 与最小 Cypher

对应第 6.2、8.2、13、15、16.1 节，以及 `RD_GRAPH_ALLOC_SLOT` 和逻辑 Undo。

顶点页按高水位分配。槽初始化、位图、`used_slots` 和 `free_hint` 在同一个 Redo 原子单元里完成。实现图页的 ITL、Undo、回滚和按查询 SCN 构造 CR。属性行写入后校验 `owner_id` 和 generation。ID Map 与 Label 倒排在同一事务里维护。实现 `graph_vertex_locate`、`graph_get_vertex`、`graph_create_vertex` 和 `graph_idmap_lookup`。

Cypher 在这里只做最薄的一层：`CREATE (n:Type {...})`，以及 `MATCH (n:Type {key: $v}) RETURN n.prop, id(n)` 和参数绑定。语法文件从这一层开始，后面的里程碑只往上加规则。

验收：位图按最低位在前；`free_hint` 回绕；满页写 `UINT16_MAX`。两个事务在同一页各分配一个槽，先分配的回滚后，另一个事务的位和计数还在。重复 External ID 报错。未提交的顶点别的会话读不到，提交后读到，旧快照读旧值。提交后杀进程仍能点查，未提交的查不到，不出现「位已置位但槽未初始化」。10 万个顶点跨多页、多个 Virtual Partition，重启后全部点查成功。

#### M5 规范边、空闲目录、共页邻接

对应第 9、9.1、10.3 的共页部分、10.4 的第一条边、11.1、16.2、16.5 节。

边页按 Layout 分页，邻接项先用 `ENTRY_16`。空闲目录实现弹出、归还，以及崩溃后留下的 `CHECKED_OUT` 页的认领。共页对象支持原区间覆盖、向空闲区延伸、整份搬到空闲区、删除后缩短，放不下时换到另一张共页。建边按第 16.5 节的 `page_id` 顺序加锁，页集合变化后重试并继续使用已经分配的 EID，写完后复查两端顶点槽。实现 `graph_edge_locate`、`graph_get_edge`、`graph_create_edge`，以及 `graph_adj_resolve`、`graph_adj_open`、`graph_adj_fetch`、`graph_adj_close` 的无邻接和共页路径。

Cypher 增加：先 `MATCH` 两端再 `CREATE` 一条边；一跳的正向、反向和无向匹配；返回边属性。

验收：四档空闲桶划分正确，同一个逻辑页最多出现在一个桶。建边后两个方向都能扩展到对端。跨分区边满足第 9 节的六条身份校验。端点不存在时报错。A→B 与 B→A 并发不交叉等待。建边回滚后规范边、出邻接和入邻接一起消失。提交前后杀进程，这三处要么都在，要么都不在。每个顶点每类不超过 32 条边的图可以完整读写。

#### M6 独占目录与邻接数据页

对应第 10.3 的独占部分、10.4、11.3、16.2 节。

`PACKED` 升到 `EXTERNAL` 由触发它的事务在一个事务内完成。实现独占目录链、`DIR_ENTRY`、`TYPE_LIST`，以及小列表改挂邻接数据页。邻接数据页有 Side Slot、`live_count`、拆页和 `next_page` 链，`directory_version` 按第 10.3 节比较。`DIRECT` 不由自动切换产生，但读到时要能解析。`SUPERNODE_SHARDED` 和 `MIGRATING` 在本里程碑的读路径上返回明确的不支持。顺序数组的结构在这里落地，有排序键的插入留到 M7。

验收：对象种类 0 和 6–15 被拒绝；共页只接受 `OWNER_LISTS`；目录项指向的对象种类与 `shard_count` 不符视为损坏。第 33 条同类边触发晋升。晋升前提交的查询读到旧对象，之后的查询读到新结构；晋升事务回滚后顶点槽恢复。同一方向可以出现第二种边类型。一个顶点 5000 条边跨多张数据页，扫描结果与插入集合一致。崩溃恢复覆盖晋升和拆页。

#### M7 Inline 属性与邻接过滤

对应第 8.1、11.2–11.8、17.2、17.4、16.2 节。

实现 `INLINE_INT8` 到 `INLINE_FP64`、`INLINE_TIME32`、`INLINE_TIME64`，两位状态，`OVERFLOW` 的 `REJECT` 和 `WARNING`，以及 `HASH32_VERIFY`。表达式先只接受直接属性，以及与投影完全相同的表达式；其余回读规范值。`ENTRY_24` 和 `ENTRY_32` 在这里启用。`SORT BY` 决定顺序数组的插入位置和按键提前停止。更新属性时，同一事务修改规范值和已经配置的副本。执行器把谓词下推到邻接项，状态 `10` 的项按 EID 批量回读。

验收：第 23 节里 Inline、时间和 Hash 的测试项通过。第 17.4 节的 `CLICKED` 例子原样建成，规范槽为 56B，OUT 为 `ENTRY_32`，IN 为 `ENTRY_24`。降序链从链头读到整页越界后停止。更新排序键不改变 EID。过滤未命中的边不读取规范边槽。

#### M8 删除、回收与多 Label

对应第 8.2、9、15、16.6 节，以及 `RD_GRAPH_DELETE_MARK`、`RD_GRAPH_RECLAIM_SLOT`。

删边在同一事务里标记规范边和两条邻接项，并维护所在页或小列表的计数。共页方向删光后回到 `NO_ADJACENCY`。删顶点实现 `RESTRICT` 和 `DETACH DELETE`，与并发建边按第 16.6 节的顺序配合。安全回收只在删除已提交、旧快照结束、Undo 不再需要该槽之后进行。generation 递增，已经是 `UINT16_MAX` 的槽退休。实现 `SET n:Label`、`REMOVE n:Label`、`SET n.prop = ...`，外部 Label Set 按指纹找候选后再逐个成员比较。顶点段高水位以下的空槽回收属于第二期，本里程碑不做。

验收：第 23 节的删除、回收、并发建边与删顶点、多 Label 测试项通过。反复建删同一批对象后，边段和邻接目录段不无限增长。回收条件集中在一个函数里，并单独测试。

#### M9 超级节点

对应第 10.3 的分片数组和迁移对象、10.4、14、17.5 节。

实现 `ALTER EDGE TYPE ... SET SUPER NODE POLICY`。第一期只实现 `HASH(neighbor_vid)`，其余分片策略的 DDL 返回不支持。迁移按第 14 节的九步执行：开始、双写、`COPIED`、后台复制、等待最小快照 SCN、收尾、切换、回收，以及重启后重新登记。查询只打开本次读到的那一组分片。

验收：第 23 节「分片和重分片」的断言全部通过。把晋升阈值调小后，在迁移的各个阶段并发读写并杀进程，重启后结果仍等于已提交边的集合，不漏边、不重复。这项不在跑通 LDBC 的路径上，放在 M12 之后。

#### M10 基本读查询

对应第 16.2–16.4、17.6 的基本层，以及 `graph_expand`。

实现多模式 `MATCH`，Label、顶点属性和边属性过滤，指定边类型的 `*1..6`，`WHERE`、`RETURN`、聚合、`DISTINCT`、`ORDER BY`、`SKIP`、`LIMIT`，`id()`、`coalesce`、`toInteger` 和 `EXPLAIN`。Frontier 先去重，再按 Virtual Partition 分桶。按 Label 扫描全图走倒排。图算子的输出接到现有的排序、聚合和 Limit 算子。计划节点为 `PLAN_NODE_GRAPH_SCAN`、`PLAN_NODE_GRAPH_EXPAND`、`PLAN_NODE_GRAPH_PATH`。

验收：小图回归覆盖每种子句。第 2.3 节里不依赖向量的两条代表性查询得到预期结果。同一查询 SCN 下的多跳读到同一快照。`EXPLAIN` 的输出固定。IS1、IS3、IS4、IS5、IC2、IC8 与参考答案一致。Cypher 的 NULL、比较和排序与现有 SQL 表达式有差异的地方逐项核对，不默认等价。

#### M11 LDBC 查询子集

对应第 17.6 节的第二层。

实现 `WITH`、`OPTIONAL MATCH`、`UNWIND`、`collect`、`head`、`size`、`CASE`、列表和下标、列表推导、模式推导、`reduce`、模式谓词、无上界变长路径、并列边类型、`shortestPath`、`allShortestPaths`、路径函数，以及 `datetime({epochMillis: ...})` 的 `.month` 和 `.day`。一条 `CREATE` 可以同时建顶点和边，顶点带多个 Label。同名边类型按端点解析。多值属性按第 17.2 节拆分。

验收：每个特性有一组用小图可以手算的回归。官方 21 条读查询的文本都能解析、绑定并生成计划。列表和路径是执行器里的新值类型，这是 SQL 层最大的一块。最短路径不能靠改写查询回避；其余特性如果要收窄，必须改第 17.6 节，并在实施记录里给出改写和等价理由。

#### M12 LDBC SNB Interactive 端到端

先核对更新流里新增消息的 id 是否与已有 post、comment 的 id 重叠，确认下面的建模仍然成立。

顶点类型取 `Person`、`Forum`、`Message`、`Place`、`Organisation`、`Tag`、`TagClass`。`Post`、`Comment`、`City`、`Country`、`Continent`、`University`、`Company` 作为 `COMMON` Label，共 14 个常用序号。初始数据里 post 与 comment 的 id 不相交，Place 与 Organisation 的 id 相交，所以每个顶点类型各用一个 ID Namespace。官方更新语句写 `(p:Post:Message {...})` 时，`Message` 是顶点类型，`Post` 是 Label。

装载器读官方 `vanilla/static` 和 `vanilla/dynamic`，经 `ogconn` 批量执行参数化 `CREATE`。运行器对每条查询的每组替换参数执行并与参考答案比对，再按更新流顺序执行 INS1–INS8，然后用第二个时点的参考答案再跑一遍读查询。装载和更新完成后重启，再跑一遍读查询。

验收：29 类操作全部经 `ogracd` 执行。21 条读查询在两个时点、全部参数上与参考答案一致。重启后结果不变。装载后的顶点数和各类边数等于 CSV 行数。输出三个数：执行数、可比数、一致数。不一致时给出第一条差异。这里会暴露前面里程碑的组合缺陷，修的时候回到对应里程碑，不在运行器里绕过。

#### M13 一写多读

对应第 4、5、7.2、16.3 节，以及第 19 节里第一期保留的路由字段。

图页接入现有的页面传输和跨节点 CR。Mapping Guard 改为 DRC 资源，并确认 Extent 翻译缓存失效。读节点按 `SYS_GRAPH_PLACEMENT` 和 Preferred Instance 执行查询。非写节点上的写入返回明确错误。图 DDL 的字典缓存失效向集群广播。批量预取按第 16.3 节：远程页少时拉页，某一分区的 Frontier 大时把该桶送到目标节点。Placement 在线迁移、多写，以及 `TRANSACTION`、`EVENTUAL` 的完善属于第二期。

验收：双节点上，写节点提交后读节点按语句 SCN 读到。读节点的长查询进行期间，写节点做晋升和拆页，读结果保持快照一致。写节点故障切换后数据完整。M12 的读查询在读节点上执行，与参考答案一致。

#### M14 运维与收口

对应第 7.2 节的整 Extent 搬迁和 ABR、第 7.3 节的兼容矩阵、第 21 节的 `ogbox`，以及第 23 节尚未对上测试的条目。

`ogbox` 转储并校验每种图页。`cminer` 打印图 Redo。ABR 在重算校验和、写回之前核对图页身份，写回之后再核一次。实现整 Extent 搬迁。Epoch 接近回绕时做静默或退休。新的 Identity 或页面格式版本在全体可接管节点声明支持之前禁止写入。提供图段和图页的系统视图。

验收：第 23 节的每一条都能指到一个通过的测试，或者标明属于第二期。人为改坏每种页的关键字段后，读取、`ogbox` 校验和 ABR 都拒绝写回。

### 26.5 用例与里程碑

| 用例 | 最早可对照参考答案的里程碑 | 依赖 |
|---|---|---|
| IS1、IS3、IS4、IS5、IC2、IC8 | M10 | 无 |
| IS2 | M11 | `WITH`、`*0..` |
| IS6 | M11 | `*0..` |
| IS7 | M11 | `OPTIONAL MATCH`、`CASE` |
| IC3、IC4、IC5、IC6、IC7、IC9、IC11 | M11 | `WITH`、`collect`、`UNWIND`、`CASE`、变长路径、模式谓词 |
| IC12 | M11 | 并列边类型的 `*0..`、`collect` |
| IC10 | M11 | `OPTIONAL MATCH`、列表推导、时间函数 |
| IC1、IC13 | M11 | `shortestPath` |
| IC14 | M11 | `allShortestPaths`、`reduce`、模式推导 |
| INS2、INS3、INS5、INS8 | M5 | 先匹配两端，再创建一条边 |
| INS1、INS4、INS6、INS7 | M11 | `UNWIND`、`WITH`、列表下标、一条语句同时建顶点和边 |
| 全部 29 类对照参考答案 | M12 | — |

表中依据是官方 Interactive v1 的 Cypher 原文。

### 26.6 主要风险

1. 并发和恢复不能只靠功能测试。M3–M9 每个里程碑都有崩溃恢复和并发用例，M14 再按第 23 节逐条对账。
2. 图页的 CR 在 M4 第一次写成。晋升、换页和迁移期间旧快照读到什么，都由它决定。M4 写错会到 M6、M9 才暴露。
3. M10 和 M11 合起来接近一个新的查询前端，是跑通 LDBC 的路径上最大的一块。
4. 测试数据没有官方期望输出。参考答案的可信度来自两套独立实现彼此一致。
5. 实现中发现与本文冲突时，先改本文再改代码。M1 用真实的 `pcr_itl_t` 大小复算页容量，数字不符时也按这个顺序处理。

### 26.7 不在第一期

第 22 节的第二期和后续保持不变：Placement 在线迁移、多写路由、事务快照与最终一致的完善、Schema 在线回填、顶点段高水位以下的空槽回收、向量起点和边过滤、基于统计的移动计算、分区键重建、自动切图、压缩邻接格式，以及第 17.6 节没有列入的 OpenCypher。
