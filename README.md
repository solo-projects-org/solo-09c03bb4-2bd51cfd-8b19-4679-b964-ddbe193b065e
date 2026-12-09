# 收图查重服务（64 位感知哈希 · FastAPI + C++ 加速）

编辑收图时，根据一批 64 位感知哈希（十六进制）在图库中查找可能来源的旧稿。
**同一篇稿的多个裁图版本只占一个候选名额**；每个名额给出稿号、该稿在库的
最佳版本号和汉明距离。结果按距离由近到远返回，平局规则：

- 稿内同距：取**较小版本号**；
- 稿间同距：按**稿号升序**。

误收版本可批量下架；任一下架目标是未知版本号时**整批退回、库不变**。
下架期间检索照常服务，每批检索只使用**该批开始那一刻**的在库名单（快照隔离）。

## 架构

```
src/                         原生 C++ 引擎
  phash_engine.{h,cpp}       不可变快照(RCU/SoA)、两路检索、批量下架
  phash_capi.{h,cpp}         C ABI（ctypes 调用）、线程安全的 store
  native_test.cpp            C++ 正确性自测 + 原生基准
backend/
  native.py                  ctypes 绑定
  schemas.py                 Pydantic 入参/出参、十六进制哈希校验
  app.py                     FastAPI：/search /delist /status /healthz
scripts/
  generate_fixture.py        固定种子夹具（20 万版本 + 32 来图 + Python 穷举答案）
  benchmark.py               预热后双路耗时/临时内存/下架耗时基准
tests/
  run_verification.py        双路对 Python 穷举、下架前后一致性、混合 k、平局
  test_api.py                HTTP 层（TestClient），含 409 整批退回
  stress_concurrency.py      检索/下架并发压力 + 快照隔离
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

## 设计要点与边界

- 汉明距离精确计算（位计数），无近似、无索引漏召回；加速路只是换了数据布局、
  位计数向量化和有界堆，语义与穷举路相同。
- 临时内存高水位由 C++ 侧 `Metrics` 记录路线 scratch（槽位表/touched/堆或
  哈希表/分组数组），不含不可变库本体；进程整体占用另报 RSS。
- 下架是写时复制：旧快照在最后一个引用（含在飞检索）结束后自动释放。
- 入参在 Pydantic 层校验哈希位数与 k 范围，非法请求返回 422。
