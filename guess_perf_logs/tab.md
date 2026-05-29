以下使用优化后的日志：`pthread_opt_*`、`openmp_opt_*`。`speedup = 同版本 T=1 的 guess time / 当前 guess time`。

| 版本 | 线程数 | guess time(s) | total time(s) | speedup | 备注 |
|---|---:|---:|---:|---:|---|
| serial | 1 | 0.606399 | 40.532709 | 1.000 | 串行参考 |
| pthread opt | 1 | 0.669508 | 36.827170 | 1.000 | pthread 单线程基线 |
| pthread opt | 2 | 0.612046 | 37.764262 | 1.094 | 小幅加速 |
| pthread opt | 4 | 0.578771 | 36.833481 | 1.157 | pthread 最优，约 1.16x |
| pthread opt | 8 | 0.659498 | 37.367088 | 1.015 | 基本无加速 |
| OpenMP opt | 1 | 0.599729 | 36.366864 | 1.000 | OpenMP 单线程基线 |
| OpenMP opt | 2 | 0.553176 | 37.680594 | 1.084 | 小幅加速 |
| OpenMP opt | 4 | 0.495436 | 37.220708 | 1.211 | OpenMP 最优，约 1.21x |
| OpenMP opt | 8 | 0.732569 | 37.598053 | 0.819 | 负加速 |

**是否达标**

如果课程要求只是“实现 pthread/OpenMP 并对比分析”，现在是达标的：正确性一致，优化后 pthread 和 OpenMP 都从原来的明显负加速变成了部分线程数下正加速。

如果课程要求“明显多线程加速”，结果只能算小幅达标：OpenMP 4 线程 `1.211x`，pthread 4 线程 `1.157x`，加速不高。

**性能分析**

优化有效。之前 pthread/OpenMP 多线程 `guess time` 是 2 到 4 秒级，优化后下降到 0.5 到 0.7 秒级，说明去掉 `local vector + 合并 insert` 和增加小任务串行阈值是正确方向。

最佳线程数都是 4 左右：

- pthread：T=4 最快，`0.578771s`
- OpenMP：T=4 最快，`0.495436s`

T=8 变差，原因大概率是：

```text
1. 每个计算节点 8 核，但程序还有训练、哈希、系统线程和 OpenMP/pthread runtime 开销。
2. 口令生成循环主要是 string 构造和内存写入，容易受内存带宽、cache miss、分配器开销限制。
3. 不是所有 Generate() 都足够大，线程数过多后每线程任务变小，调度成本占比上升。
4. guesses.resize 后多线程写 string 对象，仍有内存系统压力。
```

OpenMP 比 pthread 略快，可能原因是：

```text
OpenMP parallel for 的调度和循环划分比每次 pthread_create/join 更轻，且代码路径更直接。pthread 版本仍然每次大任务创建并 join 多个线程，没有线程池。
```

`total time` 没有随 `guess time` 明显下降，因为端到端时间主要被训练阶段支配，例如 `Train time` 大约 30 到 31 秒，而 `Guess time` 不到 1 秒。报告里应强调：本实验优化的是 PCFG guess 阶段，整体运行时间受训练和哈希影响，端到端 speedup 不明显符合 Amdahl 定律。
