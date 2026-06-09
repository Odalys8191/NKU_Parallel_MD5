# 口令猜测 MPI 并行化实验报告

## 1. 实验目标

本实验在已有串行、SIMD 和 pthread/OpenMP 实验基础上，增加一个独立的 MPI 多进程版本。目标是让多个 MPI rank 协作处理同一批候选口令，而不是用 `mpiexec` 重复启动多份完整程序。

本次基础实现采用“rank 0 生成候选 batch，各 rank 分段执行 MD5”的低侵入方案；进阶实现增加 `pt-parallel` 模式，一次取出多个 PT 并分给不同 rank 本地生成候选。原始串行入口、SIMD MD5 接口、pthread 实验成果和 MD5 测试向量均不被替换。

## 2. 原项目结构分析

- `main.cpp`：原串行/SIMD 程序入口，先执行标量和 batch MD5 自测，再训练 PCFG 模型并进入猜测循环。
- `PCFG.h`：定义 `segment`、`PT`、`model` 和 `PriorityQueue`。
- `train.cpp`：`model::train()` 读取训练口令并调用 `parse()`；`model::order()` 对 PT 和 segment value 按概率排序。
- `guessing.cpp`：`PriorityQueue::init()` 初始化全局优先队列，`PopNext()` 弹出队首 PT、生成候选并插入 child PT，`Generate()` 展开最后一个 segment 的所有 value。
- `md5.cpp` / `md5.h`：提供标量 `MD5Hash()`、批量 `MD5HashBatch()` 和仅计算不保留 digest 的 `MD5HashBatchDiscard()`。AArch64 环境可使用已有 NEON 路径。
- `correctness.cpp`：独立的 MD5 correctness 程序。

原程序的全局概率顺序由单个 `PriorityQueue` 维护。候选生成后积累在 `q.guesses`，达到阈值后调用 MD5 batch 接口。

## 3. pthread 实现分析

受保护的 pthread 实现主要并行化两个位置：

1. 训练时将密码数组按连续区间分给线程，各线程建立私有 `model`，最后由主线程合并 PT、segment 和 value 频数。
2. 猜测时按最后一个 segment 的 value 下标划分区间，线程写入预先 `resize()` 的 `guesses` 不重叠位置。

pthread 猜测实现不让多个线程同时修改优先队列，也不需要 mutex 或 atomic；`pthread_join()` 后由主线程统一更新计数。按原下标写入可以保持候选顺序，小任务则回退串行以降低线程创建开销。

可迁移到 MPI 的思路是连续区间划分、主控统一汇总和小批量控制。共享 `vector`、共享模型、共享计数器和 `pthread_join()` 不能直接迁移，因为 MPI rank 拥有独立地址空间。

本 MPI 分支没有恢复 pthread 工作区改动，pthread 分支和 stash 仅作为工程参考，避免改变当前串行/SIMD基线。

## 4. MPI 并行设计

### Rank 角色

`rank 0`：

- 统一输出 MD5 自测结果和程序配置；
- 读取训练集、训练和排序模型；
- 维护唯一的全局优先队列；
- 按原概率顺序生成候选口令；
- 将候选组成 batch 并序列化；
- 汇总命中行、候选计数和阶段耗时；
- 统一写 `--hits-out` 文件。

`rank 0..world_size-1`：

- 接收同一个候选 batch；
- 按公式处理互不重叠的区间：

```cpp
begin = rank * n / world_size;
end = (rank + 1) * n / world_size;
```

- 只对 `[begin, end)` 内候选执行 MD5；
- 将本地候选数、哈希数、命中数和耗时交给 rank 0 汇总。

### 通信协议

变长字符串使用两个连续数组表示：

```text
lengths = [每个字符串的长度]
payload = 所有字符串依次拼接的字节
```

rank 0 使用 `MPI_Bcast` 广播 batch 数量、`lengths` 和 `payload`。batch 数量为 0 表示所有 rank 结束循环。提供 `--targets` 时，目标 MD5 集合也只由 rank 0 读取，再广播给所有 rank。

命中结果按 batch 使用 `MPI_Gather`/`MPI_Gatherv` 返回 rank 0。最终计数使用 `MPI_Reduce + MPI_SUM`，阶段最大耗时和总工作量分别使用 `MPI_Reduce + MPI_MAX/SUM`。

### PT 层面进阶模式

`pt-parallel` 模式由 rank 0 一次从全局优先队列取出 `K` 个 PT，按候选数量贪心分配，并使用 `MPI_Scatterv` 发送 PT 描述。各 rank 使用训练后广播的只读 segment value 字典，在本地生成自己 PT 的候选并执行 MD5。

处理完成后，各 rank 对本地 PT 调用 `NewPTs()`，通过 `MPI_Gatherv` 返回 child PT。rank 0 校验本轮任务数、候选数和 child PT 数，并按原任务编号顺序把 child PT 插回唯一的全局优先队列。

## 5. 正确性保护

每个 rank 都在本地静默执行原有 8 个 MD5 测试向量，同时测试标量和 batch 接口。之后使用：

```cpp
MPI_Allreduce(local_ok, global_ok, MPI_MIN)
```

执行逻辑与。只有 rank 0 输出 `[MPI] MD5 self-test: PASS/FAIL`，失败时调用 `MPI_Abort`。

训练阶段只在 rank 0 执行，因此不会出现多 rank 重复训练或交错打印。基础模式 worker 只接收候选字符串；PT 模式 worker 只接收生成所需的只读 segment value 字典和 PT 任务，不维护全局优先队列。

`mpiexec -n 1` 使用与原程序相同的训练、PT 排序、候选生成和 MD5 接口，并处理相同候选前缀。`--limit` 定义明确的候选预算，便于 n=1/2/4/8 在同一预算下比较。

正确性验证应比较：

- `global_candidates`；
- `global_hashes`；
- `global_hits`；
- `[MPI][hit]` 行或 `--hits-out` 文件；
- 各 rank 的 local count 之和。

上述多进程结果仍需要在服务器上实际验证，本文不预填通过结论。

## 6. 关键实现

- `main_mpi.cpp`：独立 MPI 入口、两种 MPI 模式、模型/PT 序列化、PT 调度、child PT 回收、MD5 自测、目标匹配、计时和汇总。
- `guessing.cpp` / `PCFG.h`：增加批量取出顶部 PT 和按概率插回 PT 的最小接口；原 `PopNext()` 保持可用。
- `Makefile`：新增 `make serial`、`make mpi`、`make mpi-pt`、`make correctness` 和 `make clean`。
- `PCFG.h`：增加 include guard，并仅在 `GUESS_USE_OPENMP` 时包含 `<omp.h>`，避免串行/MPI构建依赖 OpenMP 头文件。
- `scripts/server_build_mpi.sh`：记录环境并构建 `guess_mpi` 与 `guess_mpi_pt`。
- `scripts/server_correctness_mpi.sh`：运行 n=1/2/4/8 并保存 stdout/stderr。
- `scripts/server_perf_mpi.sh`：运行 `perf stat`，并对 n=4 生成 `perf record/report`。
- `scripts/server_correctness_mpi_pt.sh` / `scripts/server_perf_mpi_pt.sh`：测试 PT 模式的 n=1/2/4/8 与 `K=n/2n/4n`。

MPI CLI：

```text
--train PATH
--limit N
--mode batch-hash|pt-parallel
--batch-size N
--pt-batch-size N
--progress-step N
--targets FILE
--hits-out FILE
--help
```

目标文件中的每个空白分隔 token 会被检查是否为 32 位十六进制 MD5；重复 hash 会被去重。未提供 `--targets` 时仍执行真实 MD5，`global_hits` 为 0。

## 7. 本地验证情况

本地验证只记录实际执行过的命令，不代表 OpenEuler 服务器结果：

```bash
git status --short --branch
git diff --check
make clean && make
make correctness
./correctness_check
```

本地结果：

- `git diff --check`：通过。
- `make clean && make`：通过，生成原串行目标 `main`。
- `make correctness`：通过，生成 `correctness_check`。
- `./correctness_check`：成功运行，输出 `bba46eb8b53cf65d50ca54b2f8afd9db`。
- 使用单 rank MPI API 桩编译并运行两种模式：均通过内部 MD5 自测；同一小训练集完整耗尽时，两种模式均生成和哈希 29 个候选，PT 模式完成 19 个 PT task。
- 使用临时 MPI 声明头执行 `g++ -fsyntax-only`：通过。

当前本机未发现 `mpicxx` 和 `mpiexec`，因此以下内容需要服务器验证：

```bash
make mpi
make mpi-pt
mpiexec -n 1 ./guess_mpi ...
mpiexec -n 1 ./guess_mpi_pt ...
mpiexec -n 2 ./guess_mpi ...
mpiexec -n 4 ./guess_mpi ...
mpiexec -n 8 ./guess_mpi ...
perf stat ...
perf record ...
perf report ...
```

## 8. OpenEuler 服务器运行流程

本地打包和复制模板：

```bash
tar --exclude='.git' --exclude='build' --exclude='logs' \
  -czf password_guessing_mpi.tar.gz .
scp password_guessing_mpi.tar.gz USER@SERVER:/path/to/workdir/
```

服务器上：

```bash
mkdir -p password_guessing_mpi
tar -xzf password_guessing_mpi.tar.gz -C password_guessing_mpi
cd password_guessing_mpi
chmod +x scripts/server_build_mpi.sh \
  scripts/server_correctness_mpi.sh \
  scripts/server_perf_mpi.sh \
  scripts/server_correctness_mpi_pt.sh \
  scripts/server_perf_mpi_pt.sh

bash scripts/server_build_mpi.sh

BIN=./guess_mpi \
ARGS="--train /guessdata/Rockyou-singleLined-full.txt --limit 1000000 --batch-size 4096" \
bash scripts/server_correctness_mpi.sh

BIN=./guess_mpi \
ARGS="--train /guessdata/Rockyou-singleLined-full.txt --limit 10000000 --batch-size 4096" \
bash scripts/server_perf_mpi.sh

BIN=./guess_mpi_pt \
TRAIN=/guessdata/Rockyou-singleLined-full.txt \
LIMIT=1000000 \
HASH_BATCH=4096 \
bash scripts/server_correctness_mpi_pt.sh

BIN=./guess_mpi_pt \
TRAIN=/guessdata/Rockyou-singleLined-full.txt \
LIMIT=10000000 \
HASH_BATCH=4096 \
REPEATS=5 \
bash scripts/server_perf_mpi_pt.sh
```

若需要验证命中集合：

```bash
BIN=./guess_mpi \
ARGS="--train /guessdata/Rockyou-singleLined-full.txt --limit 1000000 \
--batch-size 4096 --targets targets_md5.txt --hits-out logs/hits.txt" \
bash scripts/server_correctness_mpi.sh
```

脚本只使用通用 `mpicxx`、`mpiexec` 和 `perf` 命令，不假设 MPI 实现是 OpenMPI 或 MPICH。

## 9. 性能实验设计

基础模式实测结果已归档在 `docs/mpi_basic_performance_analysis.md`，PT 层并行结果已归档在 `docs/mpi_pt_performance_analysis.md`。

| version | processes/threads | batch_size | total_time | candidates | hits | cycles | instructions | cache_miss_rate | speedup |
|---|---:|---:|---:|---:|---:|---:|---:|---:|---:|
| serial | 1 | - | 待测 | 待测 | 待测 | 待测 | 待测 | 待测 | 1.000 |
| MPI batch-hash | 1 | 4096 | 47.931 | 10000000 | 0 | 95.1B | 44.9B | 6.463% | 1.000 |
| MPI batch-hash | 4 | 4096 | 35.410 | 10000000 | 0 | 367.1B | 450.4B | 0.463% | 1.354 |
| MPI PT, K=16 | 4 | 4096 | 35.337 | 10000000 | 0 | 361.3B | 443.9B | 0.464% | 1.356 |
| MPI PT, K=32 | 8 | 4096 | 37.567 | 10000000 | 0 | 731.0B | 939.1B | 0.216% | 1.276 |

建议固定训练集和 `--limit`，测试 `batch_size=1024/4096/16384`，避免把不同工作量误认为加速。

## 10. 性能分析方法

程序使用 `MPI_Wtime()` 输出：

- `md5_self_test_time_max`；
- `train_or_load_time_max`；
- `model_broadcast_or_load_time_max`；
- `pt_schedule_time_max`；
- `candidate_generation_time_max`；
- `hash_time_max` 和 `hash_time_sum`；
- `communication_time_max` 和 `communication_time_sum`；
- `result_merge_time_max`；
- `total_time`。

分析时结合 `perf stat` 的 cycles、instructions、cache-references、cache-misses、branches 和 branch-misses。加速比使用相同任务预算下的 1 进程或串行时间除以多进程时间。

若 `hash_time_max` 下降但 `total_time` 变化小，应检查 rank 0 候选生成和训练占比。若 `communication_time_sum` 随进程数快速增加，应调大 batch 或改用 `MPI_Scatterv`。

## 11. 当前局限

1. rank 0 仍串行负责训练、优先队列和全部候选生成，可能成为瓶颈。
2. 基础版广播完整 batch，每个 rank 都接收所有字符串，虽然只哈希自己的区间。
3. 字符串序列化和反序列化会消耗内存带宽。
4. batch 太小会增加通信频率，太大会增加内存占用和等待时间。
5. 当前任务按候选数量静态均分，没有根据字符串长度动态负载均衡。
6. 基础模式不广播模型，因为 worker 不需要模型；这不是训练阶段并行化。
7. 基础模式的 `model_broadcast_or_load_time` 应接近 0，用于与 PT 模式保持统计字段一致。
8. PT 模式会广播候选生成所需的只读 segment value 字典，并同步等待每轮所有 PT 完成。
9. PT batch 越大并行度越高，但 child PT 延迟回队会扩大相对严格概率顺序的偏差。

## 12. 后续改进

1. 使用 `MPI_Scatterv` 只发送每个 rank 实际需要的候选字符串。
2. 已新增实验性 `pt-parallel` 模式：批量弹出 PT、发送 PT 描述、worker 本地展开候选，完成同步后由 rank 0 插回 child PT。其服务器性能和相对正确性仍需验证。
3. 在当前同步 PT batch 基础上继续实现 Master-Worker 动态调度，改善不同 PT 大小导致的负载不均衡。
4. 使用 `MPI_Isend`/`MPI_Irecv` 构建生成-哈希流水线。该项尚未实现。
5. 在每个 rank 内复用 SIMD 或 pthread/OpenMP，形成 MPI+SIMD 或 MPI+线程混合并行。
6. 根据每个 batch 的字符串总字节数而不是候选条数进行负载划分。
