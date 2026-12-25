<p align="center">
  <img src="logo.svg" width="96" height="96" alt="Unified LSG">
</p>

<h1 align="center">pgvector-LSG</h1>

<p align="center"><strong>Local Scaling Graph for PostgreSQL with unified sampling and navigation</strong></p>

<p align="center">
  <a href="https://github.com/LeoWannaZzz/pgvector-lsg/releases"><img src="https://img.shields.io/badge/Unified_LSG-1.0-126E82" alt="Unified LSG 1.0"></a>
  <a href="https://github.com/pgvector/pgvector/tree/v0.8.0"><img src="https://img.shields.io/badge/pgvector-0.8.0-336791" alt="pgvector 0.8.0"></a>
  <a href="#tests"><img src="https://img.shields.io/badge/tested_on-PostgreSQL_16-336791" alt="Tested locally on PostgreSQL 16"></a>
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-PostgreSQL-26734D" alt="PostgreSQL License"></a>
</p>

<p align="center">
  <a href="README_CN.md">简体中文</a> ·
  <a href="#install">Install</a> ·
  <a href="#try-it">Quick start</a> ·
  <a href="#options">Options</a> ·
  <a href="#measurements">Benchmarks</a> ·
  <a href="#developer-guide">Development</a> ·
  <a href="#paper-and-citation">Paper</a> ·
  <a href="https://github.com/LeoWannaZzz/pgvector-lsg/releases">Releases</a> ·
  <a href="#authors-and-contact">Contact</a>
</p>

**Unified LSG** adds optional local scaling to pgvector’s HNSW index. During construction, the index estimates a neighborhood radius for each vector from a sample and uses it to select edges in the base graph. At query time, the same sample graph guides the search.

Set **use_lsg** to **true** when creating the index. Existing L2 queries work unchanged. See the [quick start](#try-it) for a complete SQL example.

- **Per-index configuration.** Native HNSW remains the default. Native and Unified LSG indexes can coexist in one database.
- **Parallel builds.** The leader initializes the sample graph once. Participants share it while building the base layer.
- **Incremental maintenance.** The index stores each node’s radius and supports inserts, updates and graph repair after deletions.

This project builds on [pgvector 0.8.0](https://github.com/pgvector/pgvector/tree/v0.8.0). **1.0** is the project version. The PostgreSQL extension is still named vector and reports **0.8.0**. Exact search, IVFFlat, other operator classes, types and language clients retain the pgvector 0.8.0 interface.

> **Evaluation environment.** Use an isolated PostgreSQL installation with trusted data and users. This base predates upstream security fixes for [parallel HNSW builds](https://www.postgresql.org/about/news/pgvector-082-released-3245/) and [IVFFlat builds](https://www.postgresql.org/about/news/pgvector-087-released-3392/).

## Install

The examples use PostgreSQL 16 on Linux. Install the server development files, a C compiler, Git and Make. Choose the `pg_config` that belongs to the test server.

```sh
git clone https://github.com/LeoWannaZzz/pgvector-lsg.git
cd pgvector-lsg
export PG_CONFIG=/usr/lib/postgresql/16/bin/pg_config
"$PG_CONFIG" --version
make
sudo --preserve-env=PG_CONFIG make install
```

If the installation directory is writable by your account, use `make install` directly. For a portable build, use `make clean` followed by `make OPTFLAGS=""`. On Windows, set `PGROOT` and use `nmake /F Makefile.win` followed by `nmake /F Makefile.win install` from a Visual Studio developer prompt.

The fork installs the same library and control files as upstream. Use a dedicated PostgreSQL installation to keep the two builds separate. Reconnect after replacing a loaded library. If the server preloads `vector`, restart that test instance. Install the same build on physical replicas. In a fresh database, run the following once.

```sql
CREATE EXTENSION vector;
```

## Try it

Use a populated table. The example creates 5,000 distinct vectors and a two-layer LSG index with the default settings.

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

Row 101 has distance zero. The planner may prefer a sequential scan on small tables. To inspect the index path, set `SET LOCAL enable_seqscan = off` inside the transaction before `EXPLAIN` and look for `Index Scan using items_lsg_idx`. Use the distance operator directly in ascending order with a limit. To build a native HNSW index instead, omit the entire `WITH` clause on a fresh table.

## Options

LSG supports fixed-length vector(n) columns with the vector_l2_ops operator class (up to 2,000 dimensions). Set these **index options** in the WITH clause of CREATE INDEX. The quick start enables use_lsg and uses the defaults below for the other four options.

| Option | Default | Accepted values | Effect |
|---|---:|---|---|
| `use_lsg` | `false` | Boolean | Enable Unified LSG for this index. |
| `lsg_alpha` | 0.5 | 0 < α ≤ 10 | Exponent in local scaling. |
| `lsg_top_k` | 10 | 1–500 | Number of neighbors used to estimate the local scale. |
| `m` | 16 | 2–100 | HNSW connection budget. L0 holds up to 2m neighbors. |
| `ef_construction` | 64 | 4–1,000 and ≥ 2m | Candidate budget for graph construction. |

- Build with at least 1,000 non-NULL vectors. After duplicate handling, the sample must contain **more** elements than `lsg_top_k`. If the build reports too few sample elements, lower `lsg_top_k` or add distinct data.
- `SET use_lsg` is unavailable. Use `SELECT reloptions FROM pg_class WHERE oid = 'items_lsg_idx'::regclass;` to inspect explicitly stored settings.
- `hnsw.ef_search` is a session setting (default 40, range 1–1,000). Higher values usually trade throughput for recall. For filtered queries, see [iterative scans](https://github.com/pgvector/pgvector/blob/v0.8.0/README.md#iterative-index-scans).
- `maintenance_work_mem` and `max_parallel_maintenance_workers` govern builds. The exact sample-neighbor workspace is limited to one quarter of `maintenance_work_mem`. The sample graph must fit before the remaining build can spill to disk.

## Updates and rebuilds

```sql
INSERT INTO items VALUES (5001, '[5001,54,10]');
UPDATE items SET embedding = '[5001,54,11]' WHERE id = 5001;
DELETE FROM items WHERE id = 5001;
VACUUM items;
```

New vectors estimate their scale from the current upper layer. Existing nodes keep their stored scale. PostgreSQL MVCC controls visibility, and VACUUM cleans up dead references and repairs connections. If VACUUM cannot find a live L1 replacement, rebuild the index. If too few vectors remain, switch to native HNSW with the transaction below and enable LSG again once the table has enough data.

Use a rebuild to apply a change consistently to all nodes. In particular, changing `use_lsg` changes the physical layout. Keep the option change and rebuild in one transaction.

```sql
BEGIN;
ALTER INDEX items_lsg_idx SET (use_lsg = false);
REINDEX INDEX items_lsg_idx;
COMMIT;
```

To switch back, repeat with `true`. A mismatch between the catalog setting and the stored format raises an error until rebuilt. Before switching back to upstream binaries, convert or drop every LSG index and remove all fork-specific options with `ALTER INDEX items_lsg_idx RESET (use_lsg, lsg_alpha, lsg_top_k)` while the fork is still installed. Keep backups and verify the migration on a separate instance.

## Measurements

These results cover all eight datasets in Chapter 5 of the project thesis. Both indexes used L2 distance, up to four parallel maintenance workers, m = 16 and ef_construction = 64. Unified LSG used its default settings. Each query returned ten neighbors with ef_search set to 100.

Build time is the mean of three runs. Index sizes come from Table 5-4 of the thesis. Recall@10 and queries per second (QPS) in each row come from the same run.

| Dataset | Index | Build (s) | Size (MB) | Recall@10 | QPS |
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

At this search width, Recall@10 rose from 0.469 to 0.906 on Word2Vec and fell from 0.739 to 0.631 on GloVe1M. At ef_search = 1,000, GloVe1M reached 0.913 with HNSW and 0.951 with Unified LSG. When tuning an index, compare throughput at your target recall.

## Developer guide

This project integrates the [Local Scaling Graph method](#paper-and-citation) into PostgreSQL’s HNSW index lifecycle, from sampling and navigation to incremental maintenance.

1. **Sample and route.** The leader reservoir-samples heap TIDs. Sample elements first connect using raw distance. Exact pairwise distances then determine their mean neighbor distance μ and the L1 neighbor lists. The leader selects the sample with the largest μ, keeping the first one encountered in a tie. In a parallel build, the leader then launches the workers. All participants share the graph and skip sampled TIDs during the remaining scan.
2. **Build L0.** Non-sample vectors search L1 for up to `lsg_top_k` neighbors. For positive scales the L0 construction distance is `d^(2α) / (μa × μb)^α`, where d and μ use pgvector's squared L2 support function. Zero-scale connections use raw distance. Query scans use the original distance at both levels. The SQL operator `<->` returns Euclidean distance.
3. **Maintain.** Each online insert has a 1% chance of joining L1. An LSG element persists μ in an eight-byte trailer. A metapage flag distinguishes the layout. Native indexes keep the upstream format. See [build](src/hnswbuild.c), [search and distances](src/hnswutils.c), [insert](src/hnswinsert.c), [vacuum](src/hnswvacuum.c) and [scan](src/hnswscan.c).

### Source-only settings

These are developer controls. Change the definitions in [hnsw.h](src/hnsw.h), rebuild and reinstall, then rebuild affected experimental indexes. No additional LSG GUCs are registered.

| Definition | Value | Scope |
|---|---:|---|
| `LSG_SAMPLE_RATIO` | 0.01 | Initial sample fraction and online L1 probability |
| `LSG_MIN_SAMPLE_NUM` | 100 | Minimum initial sample size |
| `LSG_MAX_SAMPLE_NUM` | 10,000 | Maximum initial sample size |
| `LSG_MIN_BUILD_TUPLES` | 1,000 | Minimum non-NULL input count |

The initial build takes 1% of the non-NULL vector count, rounds down and clamps the target to 100–10,000 rows. For example, the 5,000 rows in the quick start yield a sample of 100 rows. On subsequent inserts, each new node independently joins L1 with probability 1%. The initial sample limit does not cap later L1 growth.

For local debugging, the inherited `HNSW_MEMORY` macro prints memory statistics and seeds the build RNG. `DISABLE_LEADER_PARTICIPATION` disables leader participation in the parallel heap scan. Both are disabled by default. Build a diagnostic installation with `make clean` and `PG_CFLAGS="-DHNSW_MEMORY" make`. Use a clean default build for measurements.

### Tests

Run as an unprivileged OS user after installing the extension. On Debian/Ubuntu, `pg_virtualenv` creates a disposable cluster for SQL regression. TAP requires the PostgreSQL test modules and Perl IPC::Run. The optional page decoder also needs Python 3.10+, psycopg 3, pageinspect, little-endian storage and 8 KiB pages.

```sh
pg_virtualenv -t make installcheck
make prove_installcheck
make prove_installcheck PROVE_TESTS=test/gate/047_hnsw_lsg_ondisk_correctness.pl
```

[045](test/t/045_hnsw_lsg_format.pl) covers index options, formats, builds and WAL. [046](test/t/046_hnsw_lsg_dynamic.pl) exercises inserts, updates, vacuum, restart and replication. [047](test/gate/047_hnsw_lsg_ondisk_correctness.py) independently decodes pages and compares neighbor selection and graph state across restart and WAL replay.

## Paper and citation

[**Boosting Accuracy and Efficiency for Vector Retrieval with Local Scaling Graph**](https://doi.org/10.1109/ICDE65448.2025.00032)<br>
Hongya Wang, Wenlong Wu, Cong Luo, Aobei Bian, Chunguang Meng, Yishuo Wu, and Ji Sun.<br>
*41st IEEE International Conference on Data Engineering (ICDE 2025)*, pp. 336–348.

The [original LSG implementation](https://github.com/19-hanhan/LSG) is based on Faiss. This repository implements Unified LSG in pgvector. If you use the local scaling method in your research, please cite the paper above.

<details>
<summary>BibTeX</summary>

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

## Project resources

- [Releases](https://github.com/LeoWannaZzz/pgvector-lsg/releases) · Release notes and source archives
- [Changelog](CHANGELOG.md) · Changes by Unified LSG version
- [Continuous integration](https://github.com/LeoWannaZzz/pgvector-lsg/actions/workflows/build.yml) · Build and test results by platform
- [Original pgvector 0.8.0 README](README_PGVECTOR.md) · Native types, operators, indexes and clients. To install this project, follow the [installation instructions above](#install).

## Authors and contact

- **Local scaling method** · Hongya Wang, Donghua University · [hywang@dhu.edu.cn](mailto:hywang@dhu.edu.cn)
- **pgvector-LSG implementation and maintenance** · [@LeoWannaZzz](https://github.com/LeoWannaZzz)

Use [GitHub Issues](https://github.com/LeoWannaZzz/pgvector-lsg/issues) for questions, bug reports and suggestions. For bugs, include your PostgreSQL version, operating system, index definition and a minimal SQL example. Remove sensitive data before posting.

## License

[PostgreSQL License](LICENSE). Thanks to the [pgvector contributors](https://github.com/pgvector/pgvector/graphs/contributors) and the authors of Local Scaling Graph.
