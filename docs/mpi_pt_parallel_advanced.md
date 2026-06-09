# MPI PT 层面并行实现与评测说明

## 1. 实现目标

进阶模式通过一次从全局优先队列中取出多个 PT，让多个 MPI rank 同时完成不同 PT 的候选生成和 MD5 哈希。

该模式与基础 `batch-hash` 模式独立：

```text
guess_mpi      默认 mode=batch-hash
guess_mpi_pt   默认 mode=pt-parallel
```

两个二进制也都支持显式 `--mode batch-hash|pt-parallel`。

## 2. 调度流程

rank 0 每轮执行：

1. 根据 `--pt-batch-size K` 从优先队列顶部一次取出最多 K 个 PT。
2. 为每个 PT 记录本轮允许生成的候选数量，确保不超过全局 `--limit`。
3. 对 PT 按候选数量进行贪心负载分配，将不同 PT 分配给当前累计工作量最小的 rank。
4. 使用 `MPI_Scatterv` 发送 PT 描述，而不是发送已经生成好的候选字符串。
5. 使用 `MPI_Gatherv` 收集 worker 返回的 child PT。
6. 等待 `MPI_Reduce` 汇总本轮完成的 PT 数和候选数。
7. 检查实际完成数、候选数和 child PT 数与计划一致。
8. 按原 PT 的任务编号顺序，将 child PT 逐个插回唯一的全局优先队列。
9. 开始下一轮。

worker 每轮执行：

1. 接收一个或多个 PT 描述。
2. 使用训练后广播的只读 segment value 字典重建固定前缀。
3. 本地遍历 PT 最后一个 segment 的 value，生成候选。
4. 按 `--batch-size` 分块执行已有 MD5 batch 接口。
5. 对完成的 PT 调用 `NewPTs()`，将 child PT 连同原任务编号返回 rank 0。
6. 汇总候选数、哈希数、命中数和 PT task 数。

## 3. 模型通信

训练仍然只由 rank 0 执行。训练完成后，rank 0 一次性广播候选生成所需的只读模型：

- letters segment 的 type、length 和 `ordered_values`；
- digits segment 的 type、length 和 `ordered_values`；
- symbols segment 的 type、length 和 `ordered_values`。

worker 不需要全局 PT 频率、优先队列或 child PT 概率。worker 只构造 child PT 的状态，rank 0 使用完整训练模型计算其概率并维护全局优先级。

## 4. Child PT 正确性

处理 PT 的 rank 在完成候选生成和哈希后调用 `NewPTs()`，通过 `MPI_Gatherv` 将 child PT 返回 rank 0。rank 0 按任务编号排序结果，并校验 task 数、候选数和 child PT 数。全部检查通过后，rank 0 才调用 `InsertPT()` 逐个重新计算概率并插回队列。

该行为满足：

```text
一次取出多个 PT
→ 并行处理全部 PT
→ 等待本轮完成
→ 统一将新 PT 放回全局优先队列
```

## 5. 相对正确性

当 `K=1` 时，PT 弹出粒度接近原串行优先队列流程。

当 `K>1` 时，本轮第一个 PT 的 child PT 必须等本轮其他 PT 都完成后才插回。因此，相比严格逐 PT 串行流程，候选的全局概率顺序可能发生局部变化。

正确性评测应区分：

- 强一致项：MD5 自测、候选总数、哈希总数、无重复任务、输出文件安全；
- 相对一致项：固定候选预算下的命中集合和命中数量；
- 允许变化项：候选产生的严格全局顺序和达到同一候选预算时的边界候选。

建议先使用较大的 `--limit` 和可验证的 target 集合比较 cracked set，再讨论 K 对顺序的影响。

## 6. 构建与小规模验证

```bash
make clean
make mpi
make mpi-pt
```

小规模 correctness：

```bash
BIN=./guess_mpi_pt \
TRAIN=/guessdata/Rockyou-singleLined-full.txt \
LIMIT=1000000 \
HASH_BATCH=4096 \
bash scripts/server_correctness_mpi_pt.sh
```

重点检查：

```bash
grep -H '\[MPI\]\[summary\]' logs/mpi_pt_correctness/*.out
grep -H '\[MPI\]\[rank\]' logs/mpi_pt_correctness/*.out
grep -H '\[MPI\] MD5 self-test' logs/mpi_pt_correctness/*.out
```

每组应满足：

```text
global_candidates == LIMIT
global_hashes == LIMIT
sum(local_candidate_count) == global_candidates
sum(local_pt_count) == global_pt_tasks
```

## 7. 登录节点 Perf 工作流

正式评测：

```bash
BIN=./guess_mpi_pt \
TRAIN=/guessdata/Rockyou-singleLined-full.txt \
LIMIT=10000000 \
HASH_BATCH=4096 \
REPEATS=5 \
bash scripts/server_perf_mpi_pt.sh
```

建议先保存基础模式的同机基线，避免把不同节点或不同负载时段的数据直接相除：

```bash
BIN=./guess_mpi \
ARGS="--mode batch-hash --train /guessdata/Rockyou-singleLined-full.txt --limit 10000000 --batch-size 4096 --progress-step 0" \
OUTDIR=logs/mpi_login_perf_baseline \
bash scripts/server_perf_mpi.sh
```

脚本测试：

```text
n = 1, 2, 4, 8
K = n, 2n, 4n
每组重复 5 次
```

提取程序 summary：

```bash
grep -H '\[MPI\]\[summary\]' logs/mpi_pt_perf/run_pt_*.out
```

查看 perf stat：

```bash
for f in logs/mpi_pt_perf/perf_pt_*.txt; do
  echo "===== $f ====="
  cat "$f"
done
```

查看热点：

```bash
head -n 120 logs/mpi_pt_perf/perf_report_pt_n4_k8.txt
```

## 8. 对比方法

使用相同训练集和候选预算，对比：

| mode | processes | PT batch K | total_time | generation_time_max | hash_time_max | communication_time_max | PT tasks | speedup |
|---|---:|---:|---:|---:|---:|---:|---:|---:|
| batch-hash | 1 | - | 基础归档中位数 | - | - | - | - | 1.000 |
| batch-hash | 4 | - | 基础归档中位数 | - | - | - | - | 待引用 |
| pt-parallel | 1 | 1 | 待测 | 待测 | 待测 | 待测 | 待测 | 待算 |
| pt-parallel | 4 | 4 | 待测 | 待测 | 待测 | 待测 | 待测 | 待算 |
| pt-parallel | 4 | 8 | 待测 | 待测 | 待测 | 待测 | 待测 | 待算 |
| pt-parallel | 4 | 16 | 待测 | 待测 | 待测 | 待测 | 待测 | 待算 |

推荐分别计算：

```text
端到端 speedup = batch-hash n=1 中位时间 / PT 模式时间
同模式 speedup = PT n=1,K=1 中位时间 / PT n,K 中位时间
```

## 9. 预期限制

1. 单个超大 PT 不会被拆给多个 rank，PT 大小差异可能造成负载不均衡。
2. `K` 越大，可并行 PT 越多，但概率顺序偏差也越大。
3. 只读 segment value 模型可能较大，一次广播存在启动开销。
4. rank 0 仍负责训练、PT 弹出、child PT 概率计算和全局队列插入。
5. 当前为同步 PT batch，不是生成-哈希流水线；进阶要求 2 仍未实现。
