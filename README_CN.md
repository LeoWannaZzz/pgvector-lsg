<p align="center">
  <img src="logo.svg" width="96" height="96" alt="Unified LSG">
</p>

<h1 align="center">pgvector-LSG</h1>

<p align="center"><strong>PostgreSQL 向量检索 · 采样-导航一体化的局部缩放图索引</strong></p>

<p align="center">
  <a href="https://github.com/LeoWannaZzz/pgvector-lsg/releases"><img src="https://img.shields.io/badge/Unified_LSG-1.0-126E82" alt="Unified LSG 1.0"></a>
  <a href="https://github.com/pgvector/pgvector/tree/v0.8.0"><img src="https://img.shields.io/badge/pgvector-0.8.0-336791" alt="pgvector 0.8.0"></a>
  <a href="#测试"><img src="https://img.shields.io/badge/tested_on-PostgreSQL_16-336791" alt="Tested locally on PostgreSQL 16"></a>
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-PostgreSQL-26734D" alt="PostgreSQL License"></a>
</p>

<p align="center">
  <a href="README.md">English</a> ·
  <a href="#安装">安装</a> ·
  <a href="#快速上手">快速上手</a> ·
  <a href="#参数说明">参数</a> ·
  <a href="#实验数据">实验数据</a> ·
  <a href="#开发指南">开发指南</a> ·
  <a href="#论文与引用">论文</a> ·
  <a href="https://github.com/LeoWannaZzz/pgvector-lsg/releases">版本发布</a> ·
  <a href="#authors-and-contact">联系</a>
</p>

**Unified LSG** 为 pgvector 的 HNSW 索引提供可选的局部缩放构建方式。构建时，索引从采样节点中估算每个向量的邻域半径，据此调整底层图的连接。查询时，同一批采样节点组成的上层图为搜索提供导航。

建索引时，将 **use_lsg** 设为 **true** 即可启用。应用仍按 L2 距离查询，无需改写原有 SQL。完整示例见[快速上手](#快速上手)。

- **按索引配置**。创建 HNSW 索引时默认沿用原生构建方式。同一数据库中可以同时使用原生 HNSW 和 Unified LSG 索引。
- **并行构建**。主进程完成采样-导航层初始化后，各进程共享这张图，并行构建底层数据层。
- **动态维护**。索引保存节点的邻域半径，支持插入、更新和删除后的邻接修复。

本项目基于 [pgvector 0.8.0](https://github.com/pgvector/pgvector/tree/v0.8.0) 独立开发。**1.0** 是项目版本，PostgreSQL 扩展仍名为 vector，版本为 **0.8.0**。精确检索、IVFFlat、其他算子类、向量类型和客户端继续使用 pgvector 0.8.0 的原生接口。

> **评估环境**　建议在独立安装的 PostgreSQL 中使用可信数据和用户进行研究评估。当前基线早于上游针对[并行构建 HNSW](https://www.postgresql.org/about/news/pgvector-082-released-3245/) 和[构建 IVFFlat](https://www.postgresql.org/about/news/pgvector-087-released-3392/) 发布的安全修复。

## 安装

以下示例使用 Linux 和 PostgreSQL 16。先准备服务端开发文件、C 编译器、Git 和 Make，确认 `pg_config` 属于目标测试实例。

```sh
git clone https://github.com/LeoWannaZzz/pgvector-lsg.git
cd pgvector-lsg
export PG_CONFIG=/usr/lib/postgresql/16/bin/pg_config
"$PG_CONFIG" --version
make
sudo --preserve-env=PG_CONFIG make install
```

当前用户可以写入安装目录时，直接执行 `make install`。需要跨 CPU 使用的构建，可先执行 `make clean`，再执行 `make OPTFLAGS=""`。在 Windows 上设置 `PGROOT`，从 Visual Studio 开发者命令提示符依次执行 `nmake /F Makefile.win` 和 `nmake /F Makefile.win install`。

本项目和上游会写入同名动态库和扩展控制文件。建议使用独立的 PostgreSQL 安装目录区分两套构建。替换已加载的动态库后重新连接数据库。如果实例预加载了 `vector`，还需重启该测试实例。物理复制节点安装相同版本。在新数据库中执行一次以下语句。

```sql
CREATE EXTENSION vector;
```

## 快速上手

先导入向量，再构建索引。下面创建 5,000 条不同的向量，并以默认参数建立两层 LSG 索引。

```sql
CREATE TABLE items (id integer PRIMARY KEY, embedding vector(3));
INSERT INTO items
SELECT i, ARRAY[i, i % 97, i % 31]::vector
FROM generate_series(1, 5000) AS g(i);

CREATE INDEX items_lsg_idx ON items
USING hnsw (embedding vector_l2_ops)
WITH (use_lsg = true);

ANALYZE items;
BEGIN;
SET LOCAL hnsw.ef_search = 100;
EXPLAIN (COSTS OFF)
SELECT id FROM items ORDER BY embedding <-> '[101,4,8]' LIMIT 10;
SELECT id, embedding <-> '[101,4,8]' AS distance
FROM items ORDER BY embedding <-> '[101,4,8]' LIMIT 10;
COMMIT;
```

编号 101 的向量与查询向量距离为零。小表上优化器可能选择顺序扫描。检查索引路径时，可在事务内的 `EXPLAIN` 前执行 `SET LOCAL enable_seqscan = off`，观察是否出现 `Index Scan using items_lsg_idx`。查询时直接按距离算子升序排序，并指定 `LIMIT`。在新表上创建原生 HNSW 索引时，省略整个 `WITH` 子句即可。

## 参数说明

LSG 支持固定维度的 vector(n) 列和 vector_l2_ops 算子类，最多 2,000 维。下表列出的**索引级选项**在 CREATE INDEX 语句的 WITH 子句中设置。快速上手示例只开启了 use_lsg，其余四项均使用表中的默认值。

| 参数 | 默认值 | 取值 | 作用 |
|---|---:|---|---|
| `use_lsg` | `false` | 布尔值 | 对当前索引启用 Unified LSG |
| `lsg_alpha` | 0.5 | 0 < α ≤ 10 | 局部缩放的指数 |
| `lsg_top_k` | 10 | 1–500 | 估算邻域半径使用的近邻数 |
| `m` | 16 | 2–100 | HNSW 的连接数参数，底层最多保留 2m 个邻居 |
| `ef_construction` | 64 | 4–1,000 且 ≥ 2m | 构图时的候选集宽度 |

- 建索引至少需要 1,000 个非空向量。处理重复向量后，采样层的元素数必须**大于** `lsg_top_k`。样本元素不足时，可减小 `lsg_top_k` 或补充不同的向量。
- 不支持 `SET use_lsg`。要查看显式设置的索引参数，可执行 `SELECT reloptions FROM pg_class WHERE oid = 'items_lsg_idx'::regclass;`。
- `hnsw.ef_search` 是会话级查询参数，默认 40，范围为 1–1,000。提高该值通常能改善召回率，同时增加查询开销。带过滤条件的检索可参考[迭代扫描](https://github.com/pgvector/pgvector/blob/v0.8.0/README.md#iterative-index-scans)。
- 构建内存和并行度由 `maintenance_work_mem`、`max_parallel_maintenance_workers` 控制。样本精确近邻计算的工作区上限为 `maintenance_work_mem` 的四分之一。采样层需先在内存中建成，后续构建可以转入磁盘。

## 更新与重建

```sql
INSERT INTO items VALUES (5001, '[5001,54,10]');
UPDATE items SET embedding = '[5001,54,11]' WHERE id = 5001;
DELETE FROM items WHERE id = 5001;
VACUUM items;
```

新增向量在当前上层图中估算邻域半径，已有节点沿用入图时保存的半径。PostgreSQL 通过 MVCC 控制行版本的可见性，VACUUM 清理失效引用并修复连接。如果 VACUUM 找不到存活的 L1 替代入口，请重建索引。剩余向量过少时，可用下面的事务先切回原生 HNSW，待数据量充足后再启用 LSG。

要使新参数一致地应用到所有节点，需要重建索引。尤其是 `use_lsg` 会改变磁盘布局，建议在同一事务内完成选项切换和重建。

```sql
BEGIN;
ALTER INDEX items_lsg_idx SET (use_lsg = false);
REINDEX INDEX items_lsg_idx;
COMMIT;
```

重新启用时将值改为 `true`，再执行同样的步骤。目录选项与实际格式不一致时，访问该索引会报错。切回上游动态库前，先在本版本中将所有 LSG 索引转换为原生格式或删除，并对保留的索引执行 `ALTER INDEX items_lsg_idx RESET (use_lsg, lsg_alpha, lsg_top_k)` 清除专属选项。迁移前备份并在独立实例中验证。

## 实验数据

下表汇总了本项目论文第五章在八个数据集上的实验结果。两种索引均使用 L2 距离，构建时最多使用 4 个并行工作进程，m 为 16，ef_construction 为 64。Unified LSG 使用默认参数。查询返回前 10 个近邻，表中统一取 ef_search 为 100 的结果。

构建时间为三轮均值，索引占用取自论文表 5-4。每行的 Recall@10 和每秒查询数（QPS）来自同一轮测试。

| 数据集 | 索引 | 构建（秒） | 占用（MB） | Recall@10 | QPS |
|---|---|---:|---:|---:|---:|
| **Audio** | HNSW | 5.77 | 59.59 | 0.991 | 1,053.71 |
| **Audio** | Unified LSG | 6.60 | 59.59 | 0.995 | 963.18 |
| **Enron** | HNSW | 24.77 | 742.09 | 0.967 | 326.32 |
| **Enron** | Unified LSG | 33.35 | 742.09 | 0.993 | 396.74 |
| **MSong** | HNSW | 184.23 | 1,938.27 | 0.988 | 279.25 |
| **MSong** | Unified LSG | 224.41 | 1,944.50 | 0.997 | 394.51 |
| **Word2Vec** | HNSW | 119.58 | 1,562.51 | 0.469 | 283.74 |
| **Word2Vec** | Unified LSG | 189.63 | 1,562.51 | 0.906 | 304.85 |
| **SIFT1M** | HNSW | 108.09 | 782.20 | 0.989 | 348.26 |
| **SIFT1M** | Unified LSG | 160.95 | 770.87 | 0.988 | 419.99 |
| **GloVe1M** | HNSW | 142.21 | 846.97 | 0.739 | 277.40 |
| **GloVe1M** | Unified LSG | 217.91 | 847.68 | 0.631 | 365.42 |
| **GIST** | HNSW | 367.88 | 7,684.14 | 0.886 | 277.90 |
| **GIST** | Unified LSG | 455.58 | 7,678.48 | 0.926 | 293.14 |
| **ImageNet** | HNSW | 317.08 | 2,062.29 | 0.914 | 267.96 |
| **ImageNet** | Unified LSG | 469.40 | 2,032.67 | 0.970 | 244.05 |

在这一搜索宽度下，Word2Vec 的 Recall@10 从 0.469 提升至 0.906，GloVe1M 则从 0.739 降至 0.631。将 ef_search 提高到 1,000 后，GloVe1M 上原生 HNSW 和 Unified LSG 的 Recall@10 分别为 0.913 和 0.951。选择参数时，建议比较目标召回率下的吞吐量。

## 开发指南

本项目将[局部缩放图方法](#论文与引用)应用于 PostgreSQL 的 HNSW 索引，涵盖采样、查询导航和动态维护。

1. **采样与导航。** 主进程通过蓄水池抽样选取堆元组位置。样本节点先按原始距离连接，再通过两两精确计算得到平均近邻距离 μ 和 L1 邻接表。主进程选取 μ 最大的样本作为入口，若有并列则取遍历时遇到的第一个。并行构建时，主进程完成这一步后启动工作进程。各进程共用这张图，在后续扫描时跳过已采样的元组。
2. **底层构图。** 普通向量在 L1 中搜索至多 `lsg_top_k` 个邻居。两端半径均为正时，L0 建边与裁边使用 `d^(2α) / (μa × μb)^α`。d 和 μ 均按 pgvector 内部的平方欧氏距离计算。半径为零时使用原始距离。查询在两层均按原始距离检索，SQL 算子 `<->` 返回欧氏距离。
3. **动态维护。** 在线插入的节点以 1% 的概率进入 L1。LSG 元素元组尾部使用八字节保存 μ，元信息页中的特征位标明磁盘布局。原生索引沿用上游格式。代码入口包括[构建](src/hnswbuild.c)、[搜索与距离](src/hnswutils.c)、[插入](src/hnswinsert.c)、[清理](src/hnswvacuum.c)和[扫描](src/hnswscan.c)。

### 源码调节项

开发者可修改 [hnsw.h](src/hnsw.h) 中的定义，重新编译、安装并重建相关实验索引。这些调节项没有注册为额外的 LSG 会话参数。

| 定义 | 默认值 | 含义 |
|---|---:|---|
| `LSG_SAMPLE_RATIO` | 0.01 | 初始采样比例与在线插入进入 L1 的概率 |
| `LSG_MIN_SAMPLE_NUM` | 100 | 初始样本数下限 |
| `LSG_MAX_SAMPLE_NUM` | 10,000 | 初始样本数上限 |
| `LSG_MIN_BUILD_TUPLES` | 1,000 | 最低非空向量数 |

初始构建时，按非空向量数的 1% 向下取整，再将目标样本数限制在 100 到 10,000 之间。例如，快速上手示例中的 5,000 行会抽取 100 行。在线插入时，每个新节点独立地以 1% 的概率进入 L1，初始样本数上限不限制 L1 后续增长。

本地调试可使用上游保留的 `HNSW_MEMORY` 宏输出内存统计，该宏还会设置构建随机种子。`DISABLE_LEADER_PARTICIPATION` 可关闭主进程对并行堆扫描的参与。两者默认均关闭。调试构建可先执行 `make clean`，再执行 `PG_CFLAGS="-DHNSW_MEMORY" make`。性能测试使用清理后重新编译的默认版本。

### 测试

安装扩展后，以普通系统用户运行。Debian 或 Ubuntu 上的 `pg_virtualenv` 为 SQL 回归创建一次性集群。TAP 依赖 PostgreSQL 测试模块和 Perl IPC::Run。可选的磁盘页解码测试还需要 Python 3.10 以上、psycopg 3、pageinspect、小端存储及 8 KiB 数据页。

```sh
pg_virtualenv -t make installcheck
make prove_installcheck
make prove_installcheck PROVE_TESTS=test/gate/047_hnsw_lsg_ondisk_correctness.pl
```

[045](test/t/045_hnsw_lsg_format.pl) 覆盖索引参数、物理格式、构建及 WAL。[046](test/t/046_hnsw_lsg_dynamic.pl) 覆盖增删改、清理、重启和复制。[047](test/gate/047_hnsw_lsg_ondisk_correctness.py) 独立解析磁盘页，核对邻居选择及重启和 WAL 重放前后的图结构。

## 论文与引用

[**Boosting Accuracy and Efficiency for Vector Retrieval with Local Scaling Graph**](https://doi.org/10.1109/ICDE65448.2025.00032)<br>
Hongya Wang, Wenlong Wu, Cong Luo, Aobei Bian, Chunguang Meng, Yishuo Wu, Ji Sun.<br>
*第 41 届 IEEE 国际数据工程会议（ICDE 2025）*，第 336–348 页。

[LSG 原始实现](https://github.com/19-hanhan/LSG)基于 Faiss。本项目在 pgvector 中实现了采样-导航一体化结构。如在研究中使用局部缩放图方法，请引用上面的论文。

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

## 项目资源

- [版本发布](https://github.com/LeoWannaZzz/pgvector-lsg/releases) · 发布说明与源码下载
- [变更记录](CHANGELOG.md) · Unified LSG 各版本的主要改动
- [持续集成](https://github.com/LeoWannaZzz/pgvector-lsg/actions/workflows/build.yml) · 各平台的构建与测试记录
- [pgvector 0.8.0 原版文档](README_PGVECTOR.md) · 原生类型、运算符、索引及客户端参考。安装本项目请使用上方的[安装说明](#安装)。

## Authors and contact

- **Local scaling method** · Hongya Wang, Donghua University · [hywang@dhu.edu.cn](mailto:hywang@dhu.edu.cn)
- **pgvector-LSG implementation and maintenance** · [@LeoWannaZzz](https://github.com/LeoWannaZzz)

Use [GitHub Issues](https://github.com/LeoWannaZzz/pgvector-lsg/issues) for questions, bug reports and suggestions. For bugs, include your PostgreSQL version, operating system, index definition and a minimal SQL example. Remove sensitive data before posting.

## 许可证

沿用 [PostgreSQL License](LICENSE)。感谢 [pgvector 社区贡献者](https://github.com/pgvector/pgvector/graphs/contributors)和局部缩放图算法的原论文作者。
