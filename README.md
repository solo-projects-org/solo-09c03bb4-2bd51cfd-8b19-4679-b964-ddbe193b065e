# 收图查重服务（64 位感知哈希 · FastAPI + C++ 加速）

编辑收图时，根据一批 64 位感知哈希（十六进制）在图库中查找可能来源的旧稿。
**同一篇稿的多个裁图版本只占一个候选名额**；每个名额给出稿号、该稿在库的
最佳版本号和汉明距离。结果按距离由近到远返回，平局规则：

- 稿内同距：取**较小版本号**；
- 稿间同距：按**稿号升序**。

误收版本可批量下架；任一下架目标是未知版本号时**整批退回、库不变**。
下架期间检索照常服务，每批检索只使用**该批开始那一刻**的在库名单（快照隔离）。

## 图库盘点 `/inventory`

配图版权核对需要把**可能共用配图的旧稿交给同一人**。逐图 `/search` 只给单图
候选，盘点 API 则在全库层面给出可直接派审的稿件分组。请求只带一个 0..2 的
汉明距离上限 `max_distance`：

- **连边**：两篇稿各自的在库图版中，只要有**一对**感知哈希距离不超过上限，
  两篇稿就连一条边，边权取这对稿之间**最近图版对**的距离；
- **分组**：边的传递闭包构成连通分量，间接相连的稿件归到同一组；只返回
  含 **2 篇及以上**稿件的组，单稿不列出；
- **最少连接**：每组给一棵最小生成树（边数 = 稿数 − 1，能连起全组的最少
  连接）；多套生成树取**总距离最小**的一套，并以
  `(距离, 稿号a, 稿号b)` 全序打破平局，结果确定可复现；
- 每条连接标明两侧**稿号、版本号与距离**（版本号即实现该最近图版对的两个
  在库版本）。

盘点与检索共用同一套 RCU 快照：请求开始时 pin 住当前在库版本，期间下架照常
生效且不中断盘点；本次盘点始终按开始时的名单作答，**下一次盘点**按更新后的
名单重新计算。

### 精确且省内存的近邻枚举

不能对 20 万版本做 O(n²) 两两比较。把 64 位哈希切成 **21/21/22 位三段**：
两哈希汉明距离 ≤ 2 时至多在两段上不同，因此**至少有一段完全相同**。为三段
各建一个有序分块索引，枚举“同块”版本对再用精确位计数剔除误报即可。该方案
**无近似、无漏召回**，阈值 0/1/2 同一条代码路径。

内存只随**不同稿件对数量**增长（开放寻址边表，槽位定长 16 字节），分块索引
按段逐个构建、枚举后即释放，任一时刻只驻留一份 16 字节/版本的索引。分组索引
与工作内存的高水位由 C++ 侧 `Metrics` 统计，经响应 `peak_scratch_bytes` 上报。

## 架构

```
src/                         原生 C++ 引擎
  phash_engine.{h,cpp}       不可变快照(RCU/SoA)、两路检索、批量下架
  phash_inventory.{h,cpp}    图库盘点：三段分块索引、稿件图、连通分量、Kruskal MST
  phash_capi.{h,cpp}         C ABI（ctypes 调用）、线程安全的 store
  native_test.cpp            C++ 正确性自测 + 原生基准（含盘点 oracle 对拍）
backend/
  native.py                  ctypes 绑定
  schemas.py                 Pydantic 入参/出参、十六进制哈希校验
  app.py                     FastAPI：/search /delist /inventory /status /healthz
scripts/
  generate_fixture.py        固定种子夹具（20 万版本 + 32 来图 + Python 穷举答案）
  benchmark.py               预热后双路耗时/临时内存/下架耗时基准
  benchmark_inventory.py     盘点耗时（对 ref 检索中位比）与 64 MiB 内存预算核对
tests/
  run_verification.py        双路对 Python 穷举、下架前后一致性、混合 k、平局
  test_inventory.py          盘点对独立 Python oracle：分组/MST/版本号/无漏召回
  test_api.py                HTTP 层（TestClient），含 409 整批退回与盘点
  stress_concurrency.py      检索/下架并发压力 + 快照隔离
  stress_inventory.py        盘点/下架并发压力 + 盘点快照隔离
examples/                    curl 与 Python 可调用示例
```

### 两路原生检索（结果契约完全一致）

| 路线 | 实现 |
|---|---|
| `ref`（逐图穷举参考） | 每图线性扫描全部在库版本，`unordered_map` 维护每稿最佳版本，最后全量排序。刻意朴素，作为正确性预言机 |
| `engine`（加速引擎） | SoA 连续哈希数组；AVX2 `vpshufb` 四位查表 + `vpsadbw` 一次算 4 个汉明距离（CPUID 运行时分发，无 AVX2 时回退标量 POPCNT）；稠密稿号槽位表替代哈希表；收集阶段用容量为 k 的有界堆，避免全量排序 |

两路都通过同一个 C ABI 调用，CPU 特性在运行时探测，因此编译不需要全局 `-mavx2`，
在不支持 AVX2 的机器上自动走标量 POPCNT/软件位计数。

### 快照与下架（RCU）

- 快照不可变，内部为结构数组（hashes / manuscript_ids / version_ids 三条连续数组），
  由 `shared_ptr` 共享；检索开始时在锁内复制一次共享句柄，随后无锁扫描。
- 下架先在**当前快照**上校验所有 `(稿号, 版本号)` 是否存在，任一未知即整体失败；
  全部存在才构建新快照，并在锁内一次性原子切换。
- 进行中的检索持有旧快照句柄，因此天然实现“每批只用查询开始时的在库名单”，
  下架不阻塞、不中断检索。

## 快速开始

### Docker Compose（推荐）

```bash
docker compose up --build
# 另一终端
bash examples/api_examples.sh
# 或
python3 examples/api_client.py
```

### 本机直接运行（需要 g++、Python 3.11）

```bash
make            # 编译 build/libphash_engine.so 与 native_test
make fixture    # 生成固定种子夹具 data/fixture.json（含 Python 穷举答案）
make verify     # 端到端一致性 + 耗时/内存
make inventory-test   # 盘点对 Python oracle + 并发快照隔离
make inventory-bench  # 盘点耗时/内存预算核对（30×、64 MiB）
make api-test   # HTTP 层测试
make run        # 启动 uvicorn（127.0.0.1:8000）
```

## API

### `POST /search`

```json
{
  "route": "both",
  "images": [
    {"hash": "0x9f86d081884c7d65", "k": 5},
    {"hash": "0x0000000000000000", "k": 3}
  ]
}
```

- `hash`：64 位十六进制感知哈希（`0x` 可省略，大小写不敏感）。
- `k`：该图要取的候选稿数（每稿一个名额），1..1000；同一批允许每图不同 k。
- `route`：`ref` / `engine` / `both`（默认 `both`，两路在服务内再比对一次）。

返回每图按 `(distance 升序, manuscript_id 升序)` 排好的候选，含
`manuscript_id`、最佳 `version_id`、`distance`，以及批次级
`peak_scratch_bytes`（该路线临时内存高水位）和 `elapsed_ms`。

### `POST /delist`

```json
{"targets": [{"manuscript_id": 100, "version_id": 1},
             {"manuscript_id": 100, "version_id": 2}]}
```

成功返回 `removed` 与下架前后库大小；任一目标未知时返回 **HTTP 409**，
响应体 `status="rejected"` 并列出未知目标，**整批不生效**。

### `POST /inventory`

```json
{"max_distance": 2}
```

- `max_distance`：汉明距离上限，仅接受 **0、1、2**，非法值返回 422。

返回只含多篇稿件的分组，每组 `manuscripts`（稿号升序）与一棵 `tree`
（最少连接，边数 = 稿数 − 1）。每条边给出两侧稿号、实现最近图版对的版本号
和距离：

```json
{
  "library_size": 200000,
  "max_distance": 2,
  "group_count": 1,
  "groups": [
    {
      "manuscripts": [333, 777],
      "tree": [
        {"manuscript_a": 333, "manuscript_b": 777,
         "version_a": 1, "version_b": 1, "distance": 0}
      ]
    }
  ],
  "node_count": 40000,
  "edge_count": 1,
  "peak_scratch_bytes": 7348224,
  "elapsed_ms": 52.4,
  "cpu": {"avx2": true, "popcnt": true},
  "active_snapshot": "epoch-0"
}
```

- 边按 `(distance, manuscript_a, manuscript_b)` 升序，组按最小稿号升序；
- `node_count` 为当前快照在库稿件数，`edge_count` 为生成树之前的不同连边数；
- `peak_scratch_bytes` 为分组索引与工作内存合计的高水位（不含不可变库本体）。

### `GET /status` / `GET /healthz`

返回当前在库版本数、CPU 特性（popcnt/avx2）与当前快照纪元。

## 固定种子夹具

`scripts/generate_fixture.py`（种子 `20261208`）确定性生成：

- 200,000 个图库版本，分布在 40,000 篇稿，每稿 5 个裁图版本（由同一基础哈希
  翻转少量比特得到，构成同稿多近邻）；
- 32 张来图：24 张是某稿基础哈希的近拷贝（多近邻样例）+ 8 张完全随机；
- **强制同距样例**：第 0 张来图与稿 333、777 各自的 v1/v2 都恰为距离 8，
  同时覆盖稿内版本号平局（归并到 v1）与稿间稿号平局（333 在 777 前）；
- 随夹具输出独立的**纯 Python 逐图穷举答案** `python_reference`，与 C++ 实现
  无共享代码，用于交叉验证。

## 实测结果（本机，预热后）

环境：Debian 12 / g++ 12.2 / Python 3.11，Intel i5-8279U（8 逻辑核，POPCNT+AVX2）。
夹具 200,000 版本、32 来图、k=5，每路线 25 次取平均（见
`data/benchmark_report.json`）：

| 指标 | 穷举参考路 `ref` | 加速引擎路 `engine` |
|---|---:|---:|
| 每批检索耗时（平均） | 306.3 ms | 39.3 ms |
| 每批检索耗时（最佳） | 278.7 ms | 35.3 ms |
| 峰值临时内存（路线 scratch 高水位） | 1923.5 KiB | 351.6 KiB |
| 进程峰值 RSS | 155.8 MiB（两路线与库共享，同一进程） | 同左 |

- 加速比约 **7.8×**；两路返回结果逐元素一致。
- 批量下架：400 个版本 **6.2 ms**（含全量校验、新快照构建与原子切换）。
- 并发压力（5.3 秒）：96 次检索与 285 次整稿下架并发，零异常、零不变量破坏；
  下架前 pin 住的批次仍读到旧名单，下架后的新检索不再命中已下架稿。

### 一致性结论

下架前与下架后，C++ 两路结果都与独立的纯 Python 逐图穷举答案**完全一致**
（`make verify` 全部通过），具体覆盖：

1. 32 图 × 每图前 5 候选，稿号/版本号/距离逐项相等；
2. 每图混合 k（1/3/10/5）截断正确；
3. 稿内同距归并到最小版本号、稿间同距按稿号排序；
4. 含未知版本号的下架批整批退回且库不变；
5. 快照 pin 在下架后仍返回旧名单，新快照排除已下架稿；
6. 下架后用缩减后的库重算 Python 穷举，两路再次逐项一致。

## 图库盘点实测（本机，预热后，20 万版本）

同机预热后，先测 32 图走 `ref` 的 `/search` 中位耗时作为基准，再测
`/inventory`（`max_distance=2`）中位耗时（脚本
`scripts/benchmark_inventory.py`，报告 `data/inventory_benchmark_report.json`）：

| 指标 | 实测 | 预算 |
|---|---:|---:|
| 32 图 `ref` `/search` 中位耗时 | 约 300–400 ms | 基准 |
| 盘点中位耗时（固定夹具，cap=2） | 约 52–65 ms | ≤ 30× 基准 |
| 盘点 / ref 中位比 | **约 0.15×** | ≤ 30× |
| 分组索引 + 工作内存高水位（固定夹具） | **约 7.0 MiB** | ≤ 64 MiB |

固定夹具的稿件之间几乎不共用配图（仅强制的 333/777 一对），为证明内存预算
在**最坏分组负载**下仍成立，基准还构造了一个约 20 万版本、含大量共享图簇
（26 万+ 跨稿连边）的密集库：

| 密集库（~20 万版本） | cap=0 | cap=1 | cap=2 |
|---|---:|---:|---:|
| 连边数 | ~4.4 万 | ~13.2 万 | ~26.0 万 |
| 工作内存高水位 | 7.2 MiB | 10.2 MiB | **17.0 MiB** |

即便在该极端负载下，分组索引与工作内存仍远低于 64 MiB。盘点正确性由两套
独立实现对拍保证：C++ 原生实现与纯 Python 穷举（稿件图 + 连通分量 +
Kruskal MST）在手工拓扑与数十组随机库上逐字段一致，并单独验证三段索引对
全部 d≤2 版本对**零漏召回**（`tests/test_inventory.py`）；并发下上百次盘点与
下架交织，零异常、快照隔离不变量保持（`tests/stress_inventory.py`）。

## 设计要点与边界

- 汉明距离精确计算（位计数），无近似、无索引漏召回；加速路只是换了数据布局、
  位计数向量化和有界堆，语义与穷举路相同。盘点的三段分块索引同样基于鸽巢原理
  精确枚举，所有候选再经位计数复核，不引入近似。
- 临时内存高水位由 C++ 侧 `Metrics` 记录路线 scratch（槽位表/touched/堆或
  哈希表/分组数组），不含不可变库本体；进程整体占用另报 RSS。盘点的
  `peak_scratch_bytes` 口径为分组索引与工作内存合计高水位。
- 下架是写时复制：旧快照在最后一个引用（含在飞检索、在飞盘点）结束后自动释放。
- 入参在 Pydantic 层校验哈希位数、k 范围与盘点距离上限（0..2），非法请求 422。
- 盘点 MST 用 `(距离, 稿号a, 稿号b)` 全序确定等权边选择，因此同库同阈值的
  生成树唯一、可复现；边权为稿件对之间的最近图版对距离。
