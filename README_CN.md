<a name="pgvector-lsg"></a>

<p align="center">
  <img src="logo.svg" width="96" height="96" alt="pgvector-LSG">
</p>

<h1 align="center">pgvector-LSG</h1>

<p align="center">
  <strong>PostgreSQL 局部缩放图向量索引 · 基于 pgvector 的采样-导航一体化 HNSW 扩展</strong>
</p>

<p align="center">
  <a href="https://github.com/LeoWannaZzz/pgvector-lsg/releases"><img src="https://img.shields.io/badge/Unified_LSG-1.0-126E82" alt="Unified LSG 1.0"></a>
  <a href="https://github.com/LeoWannaZzz/pgvector-lsg/actions/workflows/build.yml"><img src="https://github.com/LeoWannaZzz/pgvector-lsg/actions/workflows/build.yml/badge.svg" alt="CI Build"></a>
  <a href="https://github.com/LeoWannaZzz/pgvector-lsg/actions/workflows/build.yml"><img src="https://img.shields.io/badge/PostgreSQL-13--18-336791" alt="PostgreSQL 13-18"></a>
  <a href="https://github.com/pgvector/pgvector/tree/v0.8.0"><img src="https://img.shields.io/badge/pgvector-0.8.0-336791" alt="pgvector 0.8.0"></a>
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-PostgreSQL-26734D" alt="PostgreSQL License"></a>
</p>

<p align="center">
  <a href="README.md">English</a> ·
  <a href="#为什么使用-pgvector-lsg">核心特性</a> ·
  <a href="#安装">安装</a> ·
  <a href="#快速上手">快速上手</a> ·
  <a href="#参数与适用限制">参数与限制</a> ·
  <a href="#基准测试">基准测试</a> ·
  <a href="#工作原理">工作原理</a> ·
  <a href="#动态维护与迁移">维护与迁移</a> ·
  <a href="#开发与测试">开发与测试</a> ·
  <a href="#论文与引用">论文引用</a>
</p>

---

## 为什么使用 pgvector-LSG

在高维或密度分布不均的向量空间中（如 `Word2Vec`、`GloVe`），原生 HNSW 容易受到**枢纽点效应（Hubness）**影响：稠密区域过度聚集图边，稀疏区域难以被有效连接，即使调大 `ef_search`，召回率依然难以收敛。

**pgvector-LSG** 将 [ICDE 2025 局部缩放图（LSG）方法](#论文与引用)以**采样-导航一体化（Unified LSG）**两层结构原生集成到 PostgreSQL 的 `hnsw` 索引中。相比原论文基于 Faiss 的内存静态原型，本项目补齐了完整的数据库工程能力：

- **显著提升高难度分布的召回率**：在 `ef_search = 1000` 下，`Word2Vec` 的 Recall@10 从 `0.583` 提升至 **`0.980`**；`GloVe1M` 从 `0.913` 提升至 **`0.951`**，同时保持更高的查询吞吐与近乎一致的索引体积。
- **按索引按需启用，查询零改写**：建索引时指定 `WITH (use_lsg = true)` 即可开启；默认仍为原生 HNSW，同一数据库内两种索引可并存，应用侧 `<->` L2 查询语句无需任何改动。
- **并行构建友好**：主进程在共享内存中一次性完成上层采样-导航图（`L1`）的初始化，各并行工作进程直接复用该图构建局部缩放底层（`L0`）。
- **完整支持动态维护与持久化**：节点局部邻域半径 $\mu$ 持久化落盘，支持 `INSERT`、`UPDATE`、`DELETE`、`VACUUM` 邻接修复、崩溃恢复及流复制。

> [!NOTE]
> 本项目基于 [pgvector 0.8.0](https://github.com/pgvector/pgvector/tree/v0.8.0) 开发。**`1.0`** 为 `pgvector-LSG` 发布版本，PostgreSQL 扩展名称仍为 `vector`（版本 `0.8.0`）。精确检索、IVFFlat、其余算子类、向量类型及客户端驱动均完全沿用 pgvector 0.8.0 原生接口。

---

## 安装

### 方式一：Docker 一键体验（推荐）

使用仓库自带的 [Dockerfile](Dockerfile) 即可在隔离容器中体验，避免与宿主机上的原生 pgvector 冲突：

```sh
git clone https://github.com/LeoWannaZzz/pgvector-lsg.git
cd pgvector-lsg
make docker PG_MAJOR=16
docker run --rm -e POSTGRES_PASSWORD=postgres -p 5432:5432 pgvector-lsg:pg16
```

### 方式二：源码编译安装

支持 PostgreSQL 13–18，需准备对应版本的服务端开发头文件、C 编译器、Git 和 Make，并将 `PG_CONFIG` 指向目标实例：

```sh
git clone https://github.com/LeoWannaZzz/pgvector-lsg.git
cd pgvector-lsg
export PG_CONFIG=/usr/lib/postgresql/16/bin/pg_config
"$PG_CONFIG" --version
make
sudo --preserve-env=PG_CONFIG make install
```

- **当前用户可写安装目录**：直接执行 `make install`，无需 `sudo`。
- **跨 CPU 便携编译**：先执行 `make clean`，再执行 `make OPTFLAGS=""`。
- **Windows 编译**：设置 `PGROOT`，在 Visual Studio 开发者命令提示符中依次执行 `nmake /F Makefile.win` 和 `nmake /F Makefile.win install`。

在目标数据库中启用扩展（执行一次即可）：

```sql
CREATE EXTENSION vector;
```

> [!IMPORTANT]
> **隔离与评估说明**
> - 本项目与上游 pgvector 使用同名的 `vector` 动态库和控制文件，建议通过独立 PostgreSQL 实例或 Docker 隔离部署。替换已加载的动态库后需重新连接；若 `shared_preload_libraries` 预加载了 `vector`，需重启实例；物理复制备库须安装相同版本。
> - 当前基线为 pgvector 0.8.0，早于上游针对[并行构建 HNSW](https://www.postgresql.org/about/news/pgvector-082-released-3245/) 和[构建 IVFFlat](https://www.postgresql.org/about/news/pgvector-087-released-3392/) 的安全修复，请在独立隔离环境及可信数据下进行研究与评估。

---

## 快速上手

请先向表内导入数据，再创建 LSG 索引（构建要求至少 `1,000` 条非空向量）。下面插入 5,000 条向量，使用默认参数创建 Unified LSG 索引并执行 L2 近邻检索：

```sql
CREATE TABLE items (
    id integer PRIMARY KEY,
    embedding vector(3)
);

INSERT INTO items
SELECT i, ARRAY[i, i % 97, i % 31]::vector
FROM generate_series(1, 5000) AS g(i);

CREATE INDEX items_lsg_idx
ON items USING hnsw (embedding vector_l2_ops)
WITH (use_lsg = true);

ANALYZE items;

BEGIN;
SET LOCAL hnsw.ef_search = 100;

SELECT id, embedding <-> '[101,4,8]' AS distance
FROM items
ORDER BY embedding <-> '[101,4,8]'
LIMIT 10;
COMMIT;
```

查询结果中 `id = 101` 的距离为 `0`。

- **检查索引执行计划**：小表上优化器可能优先走顺序扫描。可在事务内先执行 `SET LOCAL enable_seqscan = off;`，再运行 `EXPLAIN (COSTS OFF) SELECT ...` 确认出现 `Index Scan using items_lsg_idx`。
- **对照原生 HNSW**：省略 `WITH (use_lsg = true)` 即可创建原生 pgvector HNSW 索引。

---

## 参数与适用限制

### 索引参数

在 `CREATE INDEX` 的 `WITH` 子句中配置以下索引级参数：

| 参数 | 默认值 | 取值范围 | 说明 |
|---|---:|---|---|
| `use_lsg` | `false` | `true` / `false` | 是否对该索引启用 Unified LSG |
| `lsg_alpha` | `0.5` | $0 < \alpha \le 10$ | 局部缩放指数。值越大，对局部密度差异的归一化越强（默认 `0.5` 为平方根缩放） |
| `lsg_top_k` | `10` | `1`–`500` | 在采样层中用于估算邻域半径 $\mu$ 的近邻数量 |
| `m` | `16` | `2`–`100` | 每层最大连接数（底层 `L0` 最多保留 $2m$ 个邻居） |
| `ef_construction` | `64` | `4`–`1,000` 且 $\ge 2m$ | 构图时的动态候选集宽度 |

完整参数与大表并行构建示例：

```sql
BEGIN;
SET LOCAL maintenance_work_mem = '6GB';
SET LOCAL max_parallel_maintenance_workers = 4;

CREATE INDEX items_lsg_idx
ON items USING hnsw (embedding vector_l2_ops)
WITH (
    m = 16,
    ef_construction = 64,
    use_lsg = true,
    lsg_alpha = 0.5,
    lsg_top_k = 10
);
COMMIT;
```

### 查询参数

- `hnsw.ef_search`（默认 `40`，范围 `1`–`1,000`）控制查询时的搜索宽度，可通过 `SET` 或 `SET LOCAL` 实时调整，无需重建索引。

### 适用范围与限制

- **数据类型与距离算子**：仅支持固定维度的 `vector(n)` 列（最高 `2,000` 维）和 `vector_l2_ops`（`<->`）。其余类型（`halfvec`、`sparsevec`、`bit`）及其他距离算子仍由原生 HNSW（`use_lsg = false`）支持。
- **最小数据量**：构建 LSG 索引时表内必须至少包含 **`1,000` 条非空向量**（不支持在空表或极小表上直接建索引）。
- **样本去重约束**：去重后，`L1` 采样层中的元素数量必须严格大于 `lsg_top_k`。
- **采样层工作区内存**：采样层精确 k-NN 计算的内存上限为 `maintenance_work_mem` 的四分之一；若 `lsg_top_k` 较大时触发内存限制，可调大 `maintenance_work_mem` 或调小 `lsg_top_k`。

---

## 基准测试

在八个公开向量检索数据集上对比了原生 **HNSW** 与 **Unified LSG**（表格中每格按 `HNSW →` **`Unified LSG`** 排列）。

### 核心结论

- **显著改善不均分布的召回塌陷**：`Word2Vec` 的 Recall@10 从 `0.583` 跃升至 **`0.980`**（`+0.397`）；`GloVe1M` 从 `0.913` 提升至 **`0.951`**（`+0.038`），且 QPS 同步小幅提升（`53.93 → 54.61`）。
- **全数据集高精度且查询高效**：在 `ef_search = 1000` 下，8 个数据集的 Recall@10 均高于或持平原生 HNSW，且其中 7 个数据集的 QPS 更高（`Enron` 提升 **`+32.7%`**，`Audio` 提升 **`+22.1%`**）。
- **索引体积无膨胀**：尽管每个节点额外落盘 8 字节的局部半径 $\mu$，但两层一体化结构省去了原生 HNSW 多层上层图的邻居表开销，因此整体索引大小基本持平，在 `SIFT1M`、`GIST`、`ImageNet` 上甚至略小。
- **构建开销可控**：由于增加了采样层构建与局部半径估算，4 进程并行构建耗时约为原生 HNSW 的 `1.14×–1.59×`（三轮均值）。

### 测试配置

- **运行环境**：PostgreSQL 16，L2 Top-10 检索（`LIMIT 10`）。
- **构建参数**：`m = 16`、`ef_construction = 64`、`maintenance_work_mem = '6GB'`，最多 4 个并行构建进程；Unified LSG 使用默认参数（`lsg_alpha = 0.5`、`lsg_top_k = 10`）。
- **统计口径**：构建时间为 3 轮算术均值；Recall@10 与单连接 QPS 在同一已构建索引上以 `ef_search = 1000` 实测（预热 50 条后正式测量 100 条查询）。

### 实测结果（`ef_search = 1000`）

| 数据集 | 规模（行数 × 维度） | Recall@10 | QPS | 构建时间 (s) | 索引大小 (MB) |
|---|---:|---:|---:|---:|---:|
| Audio | 53K × 192 | 1.000 → **1.000** | 161.75 → **197.55** | 5.77 → **6.60** | 59.59 → **59.59** |
| Enron | 95K × 1,369 | 0.995 → **0.999** | 58.49 → **77.61** | 24.77 → **33.35** | 742.09 → **742.09** |
| MSong | 992K × 420 | 1.000 → **1.000** | 62.00 → **65.49** | 184.23 → **224.41** | 1,938.27 → **1,944.50** |
| Word2Vec | 1.0M × 300 | 0.583 → **0.980** | 79.84 → **62.47** | 119.58 → **189.63** | 1,562.51 → **1,562.51** |
| SIFT1M | 1.0M × 128 | 0.999 → **0.999** | 70.01 → **76.28** | 108.09 → **160.95** | 782.20 → **770.87** |
| GloVe1M | 1.19M × 100 | 0.913 → **0.951** | 53.93 → **54.61** | 142.21 → **217.91** | 846.97 → **847.68** |
| GIST | 1.0M × 960 | 0.992 → **0.998** | 26.55 → **27.95** | 367.88 → **455.58** | 7,684.14 → **7,678.48** |
| ImageNet | 2.34M × 150 | 0.992 → **0.999** | 53.90 → **54.64** | 317.08 → **469.40** | 2,062.29 → **2,032.67** |

---

## 工作原理

与原生 HNSW 随机生成多层金字塔不同，**Unified LSG** 采用**两层图结构**：同一张采样上层图（`L1`）在构建和插入阶段负责估算局部邻域半径，在查询阶段直接承担入口导航职责。

<p align="center">
  <img src="assets/unified-lsg-architecture-zh.svg" width="100%" alt="Unified LSG 采样-导航一体化结构与职责分工">
</p>

### 局部缩放距离

在底层 `L0` 执行建边与裁边时，原始平方欧氏距离 $d(a, b)$ 会按两端节点的局部邻域半径 $\mu_a$ 和 $\mu_b$ 进行归一化：

$$d_{\mathrm{LS}}(a, b) = \frac{d(a, b)^{2\alpha}}{(\mu_a \cdot \mu_b)^{\alpha}}$$

- $d$ 与 $\mu$ 均复用 pgvector 内部的平方欧氏距离支持函数；若任一端点 $\mu = 0$，则回退为原始距离。
- 除以 $(\mu_a \cdot \mu_b)^\alpha$ 会相对缩短稀疏区距离、拉长稠密区距离，从而缓解高维空间枢纽点效应，提升底层图连通性与可导航性。
- **查询语义完全不变**：查询阶段在 `L1` 与 `L0` 均按原始 L2 距离检索，SQL 算子 `<->` 仍返回标准欧氏距离。

### 构建与存储流程

1. **采样与构建 `L1`**：主进程通过蓄水池抽样选取堆元组 TID（非空行数的 `1%`，上下限 `100–10,000`）。样本节点先按原始距离连接，再经两两精确计算得到平均近邻距离 $\mu$ 与 `L1` 邻接表，并选取 $\mu$ 最大的样本作为图入口（并列时取遍历先遇到的节点）。并行构建时，主进程完成该步骤后启动工作进程，各进程共享 `L1` 并在后续堆扫描中跳过已采样 TID。
2. **构建 `L0`**：其余普通向量在 `L1` 中检索至多 `lsg_top_k` 个近邻估算自身的 $\mu$，随后按 $d_{\mathrm{LS}}$ 完成 `L0` 选边与裁边。
3. **磁盘持久化**：每个 LSG 元素元组在末尾追加 8 字节 `double` 保存 $\mu$，元信息页通过特性标志位（`HNSW_FEATURE_LSG_AVGDIS`）区分物理布局；原生 HNSW 索引完全保留上游磁盘格式。

**核心源码入口**：[src/hnswbuild.c](src/hnswbuild.c)（构建） · [src/hnswutils.c](src/hnswutils.c)（搜索与缩放） · [src/hnswinsert.c](src/hnswinsert.c)（在线插入） · [src/hnswvacuum.c](src/hnswvacuum.c)（清理修复） · [src/hnswscan.c](src/hnswscan.c)（查询扫描）

---

## 动态维护与迁移

### 增量写入与 `VACUUM`

```sql
INSERT INTO items VALUES (5001, '[5001,54,10]');
UPDATE items SET embedding = '[5001,54,11]' WHERE id = 5001;
DELETE FROM items WHERE id = 5001;
VACUUM items;
```

- **插入与更新**：新向量基于当前 `L1` 估算局部半径 $\mu$，并以 `LSG_SAMPLE_RATIO`（`0.01`）的概率独立加入 `L1`；已有节点沿用入图时保存的 $\mu$。
- **删除与清理**：PostgreSQL MVCC 控制行版本可见性，`VACUUM` 负责清理失效引用并修复邻接关系。若大量删除导致 `VACUUM` 找不到存活的 `L1` 替代入口，请执行 `REINDEX INDEX`；若剩余向量不足 `1,000` 条，可先切回原生 HNSW，待数据充足后再启用 LSG。

### 切换 LSG 与原生 HNSW

索引参数修改需重建索引才能对全部节点生效。尤其 `use_lsg` 会改变磁盘元组格式（目录选项与物理格式不一致时访问索引将报错），务必在同一事务中完成参数切换与 `REINDEX`：

```sql
BEGIN;
ALTER INDEX items_lsg_idx SET (use_lsg = false);
REINDEX INDEX items_lsg_idx;
COMMIT;
```

重新启用时将 `false` 改为 `true` 重复上述事务即可。

<details>
<summary><strong>迁回上游原生 pgvector 的操作步骤</strong></summary>

将扩展二进制切回上游 pgvector 之前，请先在 `pgvector-LSG` 仍安装的状态下完成以下清理：

1. 做好备份，并优先在独立测试实例上验证迁移流程。
2. 删除全部 LSG 索引，或按上方事务将其转换为原生 HNSW（`SET (use_lsg = false)` + `REINDEX`）。
3. 清除所有保留 HNSW 索引上的专属目录参数：
   ```sql
   ALTER INDEX items_lsg_idx RESET (use_lsg, lsg_alpha, lsg_top_k);
   ```

</details>

---

## 开发与测试

### 源码级编译常量

以下内部常量定义在 [src/hnsw.h](src/hnsw.h) 中（未注册为额外 GUC 参数）。修改后需重新编译、安装并重建受影响的索引：

| 宏定义 | 默认值 | 说明 |
|---|---:|---|
| `LSG_SAMPLE_RATIO` | `0.01` | 初始采样比例，以及在线插入进入 `L1` 的概率 |
| `LSG_MIN_SAMPLE_NUM` | `100` | 初始样本数下限 |
| `LSG_MAX_SAMPLE_NUM` | `10,000` | 初始样本数上限 |
| `LSG_MIN_BUILD_TUPLES` | `1,000` | 构建 LSG 索引所需的最低非空向量数 |

初始构建时，目标样本数按 `floor(非空向量数 × LSG_SAMPLE_RATIO)` 计算并截断至 `[100, 10,000]`（因此快速上手中的 5,000 行会抽取 100 行）。在线插入直接使用 `LSG_SAMPLE_RATIO`，不受初始样本上下限约束，也不限制 `L1` 的后续增长。

### 运行测试

安装扩展后以普通系统用户执行。Debian/Ubuntu 下使用 `pg_virtualenv` 可在临时集群中运行 SQL 回归，避免影响已有实例；TAP 测试需要 PostgreSQL 测试模块与 Perl `IPC::Run`：

```sh
# SQL 回归测试（隔离临时集群）
pg_virtualenv -t make installcheck

# 完整 TAP 测试套件
make prove_installcheck

# 可选：独立磁盘页解码与 WAL 复制一致性校验
make prove_installcheck PROVE_TESTS=test/gate/047_hnsw_lsg_ondisk_correctness.pl
```

- [test/t/045_hnsw_lsg_format.pl](test/t/045_hnsw_lsg_format.pl) — 覆盖索引参数、物理元组格式、串行/并行构建与 WAL。
- [test/t/046_hnsw_lsg_dynamic.pl](test/t/046_hnsw_lsg_dynamic.pl) — 覆盖 `INSERT`、`UPDATE`、`DELETE`、`VACUUM`、重启恢复与流复制。
- [test/gate/047_hnsw_lsg_ondisk_correctness.pl](test/gate/047_hnsw_lsg_ondisk_correctness.pl)（[解码脚本](test/gate/047_hnsw_lsg_ondisk_correctness.py)）— 独立解析磁盘页，校验邻居选择及重启/WAL 重放前后的图状态*（需 Python 3.10+、`psycopg` 3、`pageinspect`、小端架构与 8 KiB 页大小）*。

<details>
<summary><strong>本地调试编译宏</strong></summary>

以下沿用自上游的调试宏默认均关闭：

- `HNSW_MEMORY` — 输出构建与扫描内存统计，并固定构建随机种子。
- `DISABLE_LEADER_PARTICIPATION` — 关闭主进程对并行堆扫描的参与。

调试编译命令：

```sh
make clean && PG_CFLAGS="-DHNSW_MEMORY" make
```

进行性能基准测试前，请先执行 `make clean` 并以默认参数重新编译。

</details>

---

## 论文与引用

[**Boosting Accuracy and Efficiency for Vector Retrieval with Local Scaling Graph**](https://doi.org/10.1109/ICDE65448.2025.00032)<br>
Hongya Wang, Wenlong Wu, Cong Luo, Aobei Bian, Chunguang Meng, Yishuo Wu, and Ji Sun.<br>
*第 41 届 IEEE 国际数据工程会议（ICDE 2025）*，第 336–348 页。

[LSG 原始参考实现](https://github.com/19-hanhan/LSG)基于 Faiss，本项目在 PostgreSQL / pgvector 中实现了采样-导航一体化结构。如在研究中使用局部缩放图方法，请引用上述论文：

<details>
<summary>BibTeX 引用格式</summary>

```bibtex
@inproceedings{wang2025lsg,
  author    = {Hongya Wang and Wenlong Wu and Cong Luo and Aobei Bian and
               Chunguang Meng and Yishuo Wu and Ji Sun},
  title     = {Boosting Accuracy and Efficiency for Vector Retrieval with Local Scaling Graph},
  booktitle = {2025 IEEE 41st International Conference on Data Engineering (ICDE)},
  year      = {2025},
  pages     = {336--348},
  doi       = {10.1109/ICDE65448.2025.00032}
}
```

</details>

---

## 相关资源

- [版本发布](https://github.com/LeoWannaZzz/pgvector-lsg/releases) — 发布说明与源码归档
- [CHANGELOG.md](CHANGELOG.md) — Unified LSG 与上游 pgvector 变更记录
- [GitHub Actions CI](https://github.com/LeoWannaZzz/pgvector-lsg/actions/workflows/build.yml) — 多平台构建与测试矩阵
- [pgvector 0.8.0 原版文档](README_PGVECTOR.md) — 原生向量类型、运算符、IVFFlat 与客户端参考*（安装本项目请按上方[安装说明](#安装)操作）*

## 作者与联系方式

- **局部缩放图方法**：王洪亚，东华大学 — [hywang@dhu.edu.cn](mailto:hywang@dhu.edu.cn)
- **pgvector-LSG 实现与维护**：[@LeoWannaZzz](https://github.com/LeoWannaZzz)

如有使用问题、缺陷报告或改进建议，欢迎在 [GitHub Issues](https://github.com/LeoWannaZzz/pgvector-lsg/issues) 提交。反馈 Bug 时请附上 PostgreSQL 版本、操作系统、索引定义以及可复现的最小 SQL 示例。

## 许可证

沿用 [PostgreSQL License](LICENSE)。致谢 [pgvector 社区贡献者](https://github.com/pgvector/pgvector/graphs/contributors)及局部缩放图算法的原论文作者。
