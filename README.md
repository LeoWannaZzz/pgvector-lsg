<a name="pgvector-lsg"></a>

<p align="center">
  <img src="logo.svg" width="96" height="96" alt="pgvector-LSG">
</p>

<h1 align="center">pgvector-LSG</h1>

<p align="center">
  <strong>Local Scaling Graph for PostgreSQL — unified sampling and navigation inside pgvector's HNSW index</strong>
</p>

<p align="center">
  <a href="https://github.com/LeoWannaZzz/pgvector-lsg/releases"><img src="https://img.shields.io/badge/Unified_LSG-1.0-126E82" alt="Unified LSG 1.0"></a>
  <a href="https://github.com/LeoWannaZzz/pgvector-lsg/actions/workflows/build.yml"><img src="https://github.com/LeoWannaZzz/pgvector-lsg/actions/workflows/build.yml/badge.svg" alt="CI Build"></a>
  <a href="https://github.com/LeoWannaZzz/pgvector-lsg/actions/workflows/build.yml"><img src="https://img.shields.io/badge/PostgreSQL-13--18-336791" alt="PostgreSQL 13-18"></a>
  <a href="https://github.com/pgvector/pgvector/tree/v0.8.0"><img src="https://img.shields.io/badge/pgvector-0.8.0-336791" alt="pgvector 0.8.0"></a>
  <a href="LICENSE"><img src="https://img.shields.io/badge/license-PostgreSQL-26734D" alt="PostgreSQL License"></a>
</p>

<p align="center">
  <a href="README_CN.md">简体中文</a> ·
  <a href="#why-pgvector-lsg">Why LSG</a> ·
  <a href="#installation">Installation</a> ·
  <a href="#quick-start">Quick Start</a> ·
  <a href="#options-and-limitations">Options &amp; Limits</a> ·
  <a href="#benchmarks">Benchmarks</a> ·
  <a href="#how-it-works">How It Works</a> ·
  <a href="#maintenance-and-migration">Maintenance</a> ·
  <a href="#development-and-testing">Development</a> ·
  <a href="#paper-and-citation">Citation</a>
</p>

---

## Why pgvector-LSG

On high-dimensional or unevenly distributed embeddings (such as `Word2Vec` and `GloVe`), standard HNSW suffers from *hubness*: dense clusters absorb graph edges while sparse regions become hard to reach, causing recall to plateau even at large `ef_search`.

**pgvector-LSG** integrates the **Local Scaling Graph (LSG)** method ([ICDE 2025](#paper-and-citation)) directly into PostgreSQL's `hnsw` index using a **Unified LSG** two-layer architecture. Unlike the original in-memory Faiss prototype, it is built for the full PostgreSQL storage engine lifecycle:

- **Higher recall on skewed spaces.** At `ef_search = 1000`, `Word2Vec` Recall@10 jumps from `0.583` to **`0.980`**, and `GloVe1M` rises from `0.913` to **`0.951`** alongside higher QPS and virtually identical index size.
- **Opt-in per index, zero query changes.** Enable with `WITH (use_lsg = true)` when creating an `hnsw` index. Native HNSW remains the default, both formats coexist in the same database, and existing `<->` L2 queries work unchanged.
- **Parallel-friendly unified graph.** The leader builds the upper sampling-and-navigation layer (`L1`) once in shared memory; parallel workers reuse it directly while constructing the locally scaled base layer (`L0`).
- **Incremental maintenance & durability.** Persists each node's local scale $\mu$ on disk and supports `INSERT`, `UPDATE`, `DELETE`, `VACUUM` graph repair, crash recovery, and physical replication.

> [!NOTE]
> Built on [pgvector 0.8.0](https://github.com/pgvector/pgvector/tree/v0.8.0). **`1.0`** is the `pgvector-LSG` release version; the PostgreSQL extension remains named `vector` (`0.8.0`). Exact search, IVFFlat, other operator classes, vector types, and language clients retain the upstream pgvector 0.8.0 interface.

---

## Installation

### Option 1: Docker (Recommended for Evaluation)

The cleanest way to try `pgvector-LSG` without affecting an existing PostgreSQL installation is via the included [Dockerfile](Dockerfile):

```sh
git clone https://github.com/LeoWannaZzz/pgvector-lsg.git
cd pgvector-lsg
make docker PG_MAJOR=16
docker run --rm -e POSTGRES_PASSWORD=postgres -p 5432:5432 pgvector-lsg:pg16
```

### Option 2: Build from Source

Requires PostgreSQL 13–18 server development headers, a C compiler, Git, and Make. Point `PG_CONFIG` to your target PostgreSQL instance:

```sh
git clone https://github.com/LeoWannaZzz/pgvector-lsg.git
cd pgvector-lsg
export PG_CONFIG=/usr/lib/postgresql/16/bin/pg_config
"$PG_CONFIG" --version
make
sudo --preserve-env=PG_CONFIG make install
```

- **Writable prefix:** Run `make install` directly without `sudo`.
- **Portable binaries** (across different CPUs): Run `make clean && make OPTFLAGS=""`.
- **Windows:** Set `PGROOT` and run `nmake /F Makefile.win` followed by `nmake /F Makefile.win install` from a Visual Studio Developer Command Prompt.

Enable the extension once per database:

```sql
CREATE EXTENSION vector;
```

> [!IMPORTANT]
> **Isolation & evaluation environment:**
> - `pgvector-LSG` installs the same `vector` shared library and control file as upstream pgvector. Use a dedicated PostgreSQL installation (or Docker) to keep the two builds separate. After replacing an already loaded library, reconnect (or restart the instance if `vector` is in `shared_preload_libraries`), and install the same build on physical replicas.
> - Because this fork is based on pgvector 0.8.0, it predates upstream security fixes for [parallel HNSW builds](https://www.postgresql.org/about/news/pgvector-082-released-3245/) and [IVFFlat builds](https://www.postgresql.org/about/news/pgvector-087-released-3392/). Use it in an isolated environment with trusted data and users.

---

## Quick Start

Populate the table **before** creating an LSG index (at least `1,000` non-NULL vectors are required). The example below inserts 5,000 distinct vectors, builds a Unified LSG index with default settings, and runs an L2 nearest-neighbor query:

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

Row `101` returns with distance `0`.

- **Verify the index plan:** On small tables, the planner may prefer a sequential scan. Run `SET LOCAL enable_seqscan = off;` before `EXPLAIN (COSTS OFF) SELECT ...` inside the transaction and look for `Index Scan using items_lsg_idx`.
- **Native HNSW baseline:** Omit `WITH (use_lsg = true)` to create a standard pgvector HNSW index.

---

## Options and Limitations

### Index Options

Pass these options in the `WITH` clause of `CREATE INDEX`:

| Option | Default | Accepted Values | Description |
|---|---:|---|---|
| `use_lsg` | `false` | `true` / `false` | Enable Unified LSG for this index. |
| `lsg_alpha` | `0.5` | $0 < \alpha \le 10$ | Local scaling exponent. Higher values apply stronger density normalization (`0.5` = square-root scaling). |
| `lsg_top_k` | `10` | `1`–`500` | Number of sample neighbors used to estimate each vector's local scale $\mu$. |
| `m` | `16` | `2`–`100` | Max connections per layer (`L0` retains up to $2m$ neighbors). |
| `ef_construction` | `64` | `4`–`1,000` and $\ge 2m$ | Dynamic candidate list size during graph construction. |

Example with explicit index options and parallel build settings for larger tables:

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

### Query-Time Parameter

- `hnsw.ef_search` (default `40`, valid range `1`–`1,000`) controls the search candidate width. Change it per session or transaction with `SET` / `SET LOCAL` — no rebuild required.

### Requirements and Limitations

- **Supported type & metric:** Fixed-length `vector(n)` columns (up to `2,000` dimensions) with `vector_l2_ops` (`<->`) only. Other types (`halfvec`, `sparsevec`, `bit`) and distance operators continue to work with native HNSW (`use_lsg = false`).
- **Minimum row count:** Building an LSG index requires at least **`1,000` non-NULL vectors** (creating an LSG index on an empty or tiny table raises an error).
- **Sample size vs. `lsg_top_k`:** After deduplicating identical vectors, the `L1` sample layer must contain strictly more elements than `lsg_top_k`.
- **Sampling workspace memory:** Exact pairwise k-NN on the sample layer is bounded to one quarter of `maintenance_work_mem`. If the check triggers on large `lsg_top_k` values, increase `maintenance_work_mem` or reduce `lsg_top_k`.

---

## Benchmarks

Evaluated on eight standard ANN benchmarks comparing native **HNSW** vs. **Unified LSG** (`HNSW →` **`Unified LSG`**).

### Highlights

- **Major accuracy gains on skewed distributions:** On `Word2Vec`, Recall@10 jumps from `0.583` to **`0.980`** (`+0.397`). On `GloVe1M`, Recall@10 improves from `0.913` to **`0.951`** (`+0.038`) while QPS also edges up (`53.93 → 54.61`).
- **Higher or matched recall across all 8 datasets** at `ef_search = 1000`, with higher QPS on 7 of 8 datasets (up to **`+32.7%`** on `Enron` and **`+22.1%`** on `Audio`).
- **Zero index-size bloat:** Despite persisting an 8-byte local scale $\mu$ per vector, Unified LSG uses virtually the same—and on `SIFT1M`, `GIST`, and `ImageNet`, slightly less—disk space than native HNSW, because the fixed two-layer layout eliminates multi-level upper-graph neighbor overhead.
- **Build-time overhead:** Parallel index builds take `1.14×–1.59×` native HNSW time (3-run mean) due to sample-layer construction and local scale estimation.

### Test Setup

- **Environment:** PostgreSQL 16, L2 Top-10 search (`LIMIT 10`).
- **Build parameters:** `m = 16`, `ef_construction = 64`, `maintenance_work_mem = '6GB'`, up to 4 parallel maintenance workers, Unified LSG defaults (`lsg_alpha = 0.5`, `lsg_top_k = 10`).
- **Measurement protocol:** Build time is the mean of 3 runs. Recall@10 and single-client QPS are measured at `ef_search = 1000` (50 warm-up queries followed by 100 timed queries) on the same built index.

### Results (`ef_search = 1000`)

| Dataset | Scale (N × D) | Recall@10 | QPS | Build (s) | Index Size (MB) |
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

## How It Works

Instead of HNSW's random multi-layer hierarchy, **Unified LSG** uses a **two-layer graph** where a single sampled upper layer (`L1`) serves both as the local-scale estimator at build/insert time and as the navigation graph at query time.

<p align="center">
  <img src="assets/unified-lsg-architecture.svg" width="100%" alt="Unified LSG Architecture and Dual-Use Layer Design">
</p>

### Local Scaling Distance

When constructing and pruning edges on `L0`, raw squared L2 distance $d(a, b)$ is normalized by the local neighborhood scales $\mu_a$ and $\mu_b$ of both endpoints:

$$d_{\mathrm{LS}}(a, b) = \frac{d(a, b)^{2\alpha}}{(\mu_a \cdot \mu_b)^{\alpha}}$$

- Both $d$ and $\mu$ use pgvector's squared L2 support function; if either endpoint has $\mu = 0$, construction falls back to raw distance.
- Dividing by $(\mu_a \cdot \mu_b)^\alpha$ shrinks relative distances in sparse regions and stretches them in dense hubs, counteracting hubness and improving graph navigability.
- **Queries remain exact in metric semantics:** index scans traverse both `L1` and `L0` using raw L2 distance, and `<->` returns standard Euclidean distance.

### Construction & Storage Lifecycle

1. **Sample & build `L1`:** The leader reservoir-samples heap TIDs (`1%` of non-NULL tuples, clamped to `100–10,000`). Sample elements are first linked by raw distance, then refined via exact pairwise distances to compute each sample's mean neighbor distance $\mu$ and `L1` neighbor list. The sample with the largest $\mu$ becomes the entry point (keeping the first encountered on ties). In parallel builds, the leader launches workers after `L1` is ready; all participants share the graph and skip already-sampled TIDs during the remaining heap scan.
2. **Build `L0`:** Each non-sample vector queries `L1` for up to `lsg_top_k` neighbors to compute its local scale $\mu$, then inserts and prunes `L0` edges using $d_{\mathrm{LS}}$.
3. **On-disk format:** LSG element tuples append an 8-byte `double` trailer for $\mu$, and a metapage feature flag (`HNSW_FEATURE_LSG_AVGDIS`) distinguishes LSG indexes from native HNSW indexes, which keep the untouched upstream layout.

**Key implementation files:** [src/hnswbuild.c](src/hnswbuild.c) · [src/hnswutils.c](src/hnswutils.c) · [src/hnswinsert.c](src/hnswinsert.c) · [src/hnswvacuum.c](src/hnswvacuum.c) · [src/hnswscan.c](src/hnswscan.c)

---

## Maintenance and Migration

### Incremental Updates and `VACUUM`

```sql
INSERT INTO items VALUES (5001, '[5001,54,10]');
UPDATE items SET embedding = '[5001,54,11]' WHERE id = 5001;
DELETE FROM items WHERE id = 5001;
VACUUM items;
```

- **Inserts & updates:** New vectors estimate $\mu$ from the current `L1` layer and independently join `L1` with probability `LSG_SAMPLE_RATIO` (`0.01`). Existing nodes retain their stored $\mu$.
- **Deletes & `VACUUM`:** PostgreSQL MVCC governs tuple visibility while `VACUUM` removes dead references and repairs neighbor links. If heavy deletions leave no live `L1` replacement entry point, run `REINDEX INDEX`. If the table drops below `1,000` vectors, switch back to native HNSW until enough data is present.

### Switching Between LSG and Native HNSW

Option changes only take effect across all nodes after a rebuild. Because toggling `use_lsg` changes the on-disk tuple layout—and accessing an index whose catalog option mismatches its physical format raises an error—always update the option and `REINDEX` in a single transaction:

```sql
BEGIN;
ALTER INDEX items_lsg_idx SET (use_lsg = false);
REINDEX INDEX items_lsg_idx;
COMMIT;
```

Repeat with `use_lsg = true` to re-enable Unified LSG.

<details>
<summary><strong>Migrating back to upstream pgvector binaries</strong></summary>

Before replacing `pgvector-LSG` with upstream pgvector binaries:

1. Keep verified backups and test the procedure on a separate instance first.
2. While `pgvector-LSG` is still installed, either **drop** every LSG index or **convert** it back to native HNSW (`SET (use_lsg = false)` + `REINDEX`).
3. Remove fork-specific catalog options from every remaining HNSW index:
   ```sql
   ALTER INDEX items_lsg_idx RESET (use_lsg, lsg_alpha, lsg_top_k);
   ```

</details>

---

## Development and Testing

### Compile-Time Sampling Constants

These developer controls live in [src/hnsw.h](src/hnsw.h) (no additional LSG GUCs are registered). After editing, recompile, reinstall, and rebuild affected indexes:

| Macro | Default | Scope |
|---|---:|---|
| `LSG_SAMPLE_RATIO` | `0.01` | Initial sample fraction and online insert probability of joining `L1` |
| `LSG_MIN_SAMPLE_NUM` | `100` | Lower clamp on initial sample size |
| `LSG_MAX_SAMPLE_NUM` | `10,000` | Upper clamp on initial sample size |
| `LSG_MIN_BUILD_TUPLES` | `1,000` | Minimum non-NULL vector count required to build an LSG index |

During initial builds, `floor(total_non_null * LSG_SAMPLE_RATIO)` is clamped to `[100, 10,000]` (so the 5,000-row quick start samples 100 rows). Online inserts use `LSG_SAMPLE_RATIO` directly; the initial sample bounds neither change this probability nor cap subsequent `L1` growth.

### Running Tests

Run as an unprivileged OS user after `make install`. Using `pg_virtualenv` (Debian/Ubuntu) avoids touching any existing PostgreSQL cluster; TAP tests require the PostgreSQL test modules and Perl `IPC::Run`:

```sh
# SQL regression suite (isolated temporary cluster)
pg_virtualenv -t make installcheck

# Full TAP test suite
make prove_installcheck

# Optional independent on-disk page & replication verifier
make prove_installcheck PROVE_TESTS=test/gate/047_hnsw_lsg_ondisk_correctness.pl
```

- [test/t/045_hnsw_lsg_format.pl](test/t/045_hnsw_lsg_format.pl) — index options, physical tuple layout, serial/parallel builds, and WAL.
- [test/t/046_hnsw_lsg_dynamic.pl](test/t/046_hnsw_lsg_dynamic.pl) — `INSERT`, `UPDATE`, `DELETE`, `VACUUM`, restart, and streaming replication.
- [test/gate/047_hnsw_lsg_ondisk_correctness.pl](test/gate/047_hnsw_lsg_ondisk_correctness.pl) ([decoder](test/gate/047_hnsw_lsg_ondisk_correctness.py)) — independently decodes raw index pages and verifies neighbor selection and graph state across restart and WAL replay *(requires Python 3.10+, `psycopg` 3, `pageinspect`, little-endian storage, and 8 KiB pages)*.

<details>
<summary><strong>Diagnostic build macros (local debugging)</strong></summary>

Two compile-time macros inherited from upstream are disabled by default:

- `HNSW_MEMORY` — logs build/scan memory statistics and seeds the build PRNG deterministically.
- `DISABLE_LEADER_PARTICIPATION` — disables leader participation in parallel heap scans.

Build a diagnostic installation with:

```sh
make clean && PG_CFLAGS="-DHNSW_MEMORY" make
```

Always rebuild cleanly with default flags before running performance benchmarks.

</details>

---

## Paper and Citation

[**Boosting Accuracy and Efficiency for Vector Retrieval with Local Scaling Graph**](https://doi.org/10.1109/ICDE65448.2025.00032)<br>
Hongya Wang, Wenlong Wu, Cong Luo, Aobei Bian, Chunguang Meng, Yishuo Wu, and Ji Sun.<br>
*41st IEEE International Conference on Data Engineering (ICDE 2025)*, pp. 336–348.

The [original LSG reference implementation](https://github.com/19-hanhan/LSG) is built on Faiss. This repository brings Unified LSG into PostgreSQL/pgvector. If you use the local scaling method in your research, please cite the paper above:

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

---

## Resources

- [Releases](https://github.com/LeoWannaZzz/pgvector-lsg/releases) — release notes and source archives
- [CHANGELOG.md](CHANGELOG.md) — version history for Unified LSG and upstream pgvector
- [GitHub Actions CI](https://github.com/LeoWannaZzz/pgvector-lsg/actions/workflows/build.yml) — multi-platform build and test matrix
- [Original pgvector 0.8.0 README](README_PGVECTOR.md) — full reference for native types, operators, IVFFlat, and language clients *(follow [Installation](#installation) above to install this fork)*

## Authors and Contact

- **Local Scaling Graph method:** Hongya Wang, Donghua University — [hywang@dhu.edu.cn](mailto:hywang@dhu.edu.cn)
- **pgvector-LSG implementation & maintenance:** [@LeoWannaZzz](https://github.com/LeoWannaZzz)

For questions, bug reports, or suggestions, please open a [GitHub Issue](https://github.com/LeoWannaZzz/pgvector-lsg/issues). When reporting a bug, include your PostgreSQL version, OS, index definition, and a minimal SQL reproducer.

## License

Released under the [PostgreSQL License](LICENSE). Built with gratitude on the work of the [pgvector contributors](https://github.com/pgvector/pgvector/graphs/contributors) and the authors of Local Scaling Graph.
