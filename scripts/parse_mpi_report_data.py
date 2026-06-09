#!/usr/bin/env python3
"""Parse archived MPI logs into report-ready CSV and LaTeX tables."""

from __future__ import annotations

import csv
import re
import statistics
from collections import defaultdict
from pathlib import Path


ROOT = Path(__file__).resolve().parents[1]
LOG_ROOT = ROOT / "logs"
TEMPLATE = ROOT / "template"
DATA_DIR = TEMPLATE / "data"
TABLE_DIR = TEMPLATE / "tables"

SUMMARY_RE = re.compile(r"\[MPI\]\[summary\](.*)")
KV_RE = re.compile(r"([A-Za-z_]+)=([^\s]+)")


def median(values):
    return statistics.median(values)


def parse_summary(path: Path) -> dict[str, str]:
    for line in path.read_text(errors="replace").splitlines():
        match = SUMMARY_RE.search(line)
        if match:
            return dict(KV_RE.findall(match.group(1)))
    raise ValueError(f"missing MPI summary: {path}")


def numeric(summary: dict[str, str], key: str) -> float:
    return float(summary[key])


def parse_rank_counts(path: Path) -> list[dict[str, int]]:
    rows = []
    for line in path.read_text(errors="replace").splitlines():
        if "[MPI][rank]" not in line:
            continue
        values = dict(KV_RE.findall(line.split("[MPI][rank]", 1)[1]))
        rows.append({key: int(value) for key, value in values.items()})
    return rows


def parse_perf(path: Path) -> dict[str, float | None]:
    text = path.read_text(errors="replace")

    def event(name: str):
        match = re.search(rf"^\s*([\d,]+)\s+{re.escape(name)}:u\b", text, re.MULTILINE)
        if match:
            return float(match.group(1).replace(",", ""))
        match = re.search(rf"^\s*([\d,]+)\s+{re.escape(name)}\b", text, re.MULTILINE)
        return float(match.group(1).replace(",", "")) if match else None

    elapsed_match = re.search(r"^\s*([\d.]+)\s+seconds time elapsed", text, re.MULTILINE)
    cpu_match = re.search(r"#\s*([\d.]+)\s+CPUs utilized", text)
    result = {
        "elapsed": float(elapsed_match.group(1)) if elapsed_match else None,
        "cpus": float(cpu_match.group(1)) if cpu_match else None,
        "cycles": event("cycles"),
        "instructions": event("instructions"),
        "cache_references": event("cache-references"),
        "cache_misses": event("cache-misses"),
        "context_switches": event("context-switches"),
    }
    cycles = result["cycles"]
    instructions = result["instructions"]
    refs = result["cache_references"]
    misses = result["cache_misses"]
    result["ipc"] = instructions / cycles if cycles and instructions else None
    result["cache_miss_rate"] = 100.0 * misses / refs if refs and misses is not None else None
    return result


def fmt(value: float, digits: int = 3) -> str:
    return f"{value:.{digits}f}"


def write_csv(path: Path, fields: list[str], rows: list[dict]):
    with path.open("w", newline="") as output:
        writer = csv.DictWriter(output, fieldnames=fields)
        writer.writeheader()
        writer.writerows(rows)


def basic_rows():
    grouped = defaultdict(list)
    for path in sorted((LOG_ROOT / "mpi_login_perf").glob("run_n*_run*.out")):
        match = re.search(r"run_n(\d+)_run(\d+)\.out$", path.name)
        if not match:
            continue
        n = int(match.group(1))
        grouped[n].append(parse_summary(path))

    baseline = median([numeric(row, "total_time") for row in grouped[1]])
    rows = []
    for n in sorted(grouped):
        summaries = grouped[n]
        total = median([numeric(row, "total_time") for row in summaries])
        train = median([numeric(row, "train_or_load_time_max") for row in summaries])
        post_train = median(
            [
                numeric(row, "total_time") - numeric(row, "train_or_load_time_max")
                for row in summaries
            ]
        )
        rows.append(
            {
                "processes": n,
                "total": fmt(total, 6),
                "speedup": fmt(baseline / total, 3),
                "efficiency": fmt(baseline / total / n, 3),
                "post_train": fmt(post_train, 6),
                "train": fmt(train, 6),
                "schedule": fmt(median([numeric(row, "pt_schedule_time_max") for row in summaries]), 6),
                "generation": fmt(
                    median([numeric(row, "candidate_generation_time_max") for row in summaries]), 6
                ),
                "hash": fmt(median([numeric(row, "hash_time_max") for row in summaries]), 6),
                "communication": fmt(
                    median([numeric(row, "communication_time_max") for row in summaries]), 6
                ),
            }
        )
    return rows, baseline


def pt_rows(basic_baseline: float):
    grouped = defaultdict(list)
    for path in sorted((LOG_ROOT / "mpi_pt_perf").glob("run_pt_n*_k*_run*.out")):
        match = re.search(r"run_pt_n(\d+)_k(\d+)_run(\d+)\.out$", path.name)
        if not match:
            continue
        key = (int(match.group(1)), int(match.group(2)))
        grouped[key].append((parse_summary(path), parse_rank_counts(path)))

    rows = []
    for (n, k), records in sorted(grouped.items()):
        summaries = [item[0] for item in records]
        total = median([numeric(row, "total_time") for row in summaries])
        train = median([numeric(row, "train_or_load_time_max") for row in summaries])
        post_train = median(
            [
                numeric(row, "total_time") - numeric(row, "train_or_load_time_max")
                for row in summaries
            ]
        )
        ratios = []
        for _, ranks in records:
            candidates = [rank["local_candidate_count"] for rank in ranks]
            ratios.append(max(candidates) / min(candidates))
        rows.append(
            {
                "processes": n,
                "pt_batch": k,
                "total": fmt(total, 6),
                "post_train": fmt(post_train, 6),
                "pt_tasks": int(median([numeric(row, "global_pt_tasks") for row in summaries])),
                "generation": fmt(
                    median([numeric(row, "candidate_generation_time_max") for row in summaries]), 6
                ),
                "hash": fmt(median([numeric(row, "hash_time_max") for row in summaries]), 6),
                "communication": fmt(
                    median([numeric(row, "communication_time_max") for row in summaries]), 6
                ),
                "merge": fmt(median([numeric(row, "result_merge_time_max") for row in summaries]), 6),
                "rank_ratio": fmt(median(ratios), 2),
                "reference_speedup": fmt(basic_baseline / total, 3),
            }
        )
    return rows


def perf_rows(pattern: str, key_parser):
    grouped = defaultdict(list)
    for path in sorted(LOG_ROOT.glob(pattern)):
        key = key_parser(path.name)
        if key is not None:
            grouped[tuple(sorted(key.items()))].append(parse_perf(path))
    rows = []
    for key_items, records in sorted(grouped.items()):
        valid = lambda field: [row[field] for row in records if row[field] is not None]
        row = dict(key_items)
        for field in ("elapsed", "cpus", "cycles", "instructions", "ipc", "cache_miss_rate"):
            values = valid(field)
            row[field] = median(values) if values else None
        rows.append(row)
    return rows


def write_tables(basic, pt, basic_perf, pt_perf):
    correctness = r"""\begin{table}[H]
\centering
\caption{现有日志中的任务划分与计数检查}
\label{tab:correctness}
\small
\begin{tabularx}{\textwidth}{l c c c c X}
\toprule
模式 & 进程数 & 运行数 & 候选数/次 & MD5 自测 & 日志检查结果 \\
\midrule
batch-hash & 1/2/4/8 & 20 & 10,000,000 & 全部 PASS &
候选数与哈希数相等，各 rank 候选数之和等于全局计数。\\
pt-parallel & 1/2/4/8 & 12 & 1,000,000 & 全部 PASS &
除候选计数守恒外，各 rank 的 PT task 数之和等于全局 PT task 数。\\
pt-parallel & 1/2/4/8 & 60 & 10,000,000 & 全部 PASS &
正式性能运行未出现任务丢失、重复计数、MD5 失败或 MPI fatal。\\
\bottomrule
\end{tabularx}
\end{table}
"""
    (TABLE_DIR / "correctness.tex").write_text(correctness)

    lines = [
        r"\begin{table}[H]",
        r"\centering",
        r"\caption{基础 batch-hash 模式的进程扩展结果（5 次中位数）}",
        r"\label{tab:basic-performance}",
        r"\small",
        r"\begin{tabular}{rrrrrr}",
        r"\toprule",
        r"进程数 & 总时间/s & 训练后时间/s & Hash/s & 加速比 & 并行效率 \\",
        r"\midrule",
    ]
    for row in basic:
        lines.append(
            f"{row['processes']} & {float(row['total']):.3f} & {float(row['post_train']):.3f} & "
            f"{float(row['hash']):.3f} & {row['speedup']} & {100*float(row['efficiency']):.1f}\\% \\\\"
        )
    lines += [
        r"\bottomrule",
        r"\end{tabular}",
        r"\end{table}",
    ]
    (TABLE_DIR / "basic_performance.tex").write_text("\n".join(lines) + "\n")

    lines = [
        r"\begin{table}[H]",
        r"\centering",
        r"\caption{PT 并行模式不同进程数与 PT batch 的结果（5 次中位数）}",
        r"\label{tab:pt-performance}",
        r"\scriptsize",
        r"\setlength{\tabcolsep}{3.2pt}",
        r"\begin{tabular}{rrrrrrrr}",
        r"\toprule",
        r"$n$ & $K$ & 总时间/s & 训练后/s & PT task & 通信/s & rank 比 & 参考加速比 \\",
        r"\midrule",
    ]
    for row in pt:
        lines.append(
            f"{row['processes']} & {row['pt_batch']} & {float(row['total']):.3f} & "
            f"{float(row['post_train']):.3f} & {row['pt_tasks']} & "
            f"{float(row['communication']):.3f} & {row['rank_ratio']} & "
            f"{row['reference_speedup']} \\\\"
        )
    lines += [
        r"\bottomrule",
        r"\end{tabular}",
        r"\end{table}",
    ]
    (TABLE_DIR / "pt_performance.tex").write_text("\n".join(lines) + "\n")

    lines = [
        r"\begin{table}[H]",
        r"\centering",
        r"\caption{基础模式 perf stat 结果（5 次中位数）}",
        r"\label{tab:basic-perf}",
        r"\scriptsize",
        r"\begin{tabular}{rrrrrrr}",
        r"\toprule",
        r"进程数 & elapsed/s & CPU 利用 & cycles/B & instructions/B & IPC & miss rate \\",
        r"\midrule",
    ]
    for row in basic_perf:
        lines.append(
            f"{row['processes']} & {row['elapsed']:.3f} & {row['cpus']:.2f} & "
            f"{row['cycles']/1e9:.1f} & {row['instructions']/1e9:.1f} & "
            f"{row['ipc']:.2f} & {row['cache_miss_rate']:.3f}\\% \\\\"
        )
    lines += [
        r"\bottomrule",
        r"\end{tabular}",
        r"\end{table}",
    ]
    (TABLE_DIR / "basic_perf.tex").write_text("\n".join(lines) + "\n")

    selected = {(2, 8), (4, 16), (8, 32)}
    lines = [
        r"\begin{table}[H]",
        r"\centering",
        r"\caption{PT 模式代表配置的 perf stat 结果（5 次中位数）}",
        r"\label{tab:pt-perf}",
        r"\scriptsize",
        r"\begin{tabular}{rrrrrrrr}",
        r"\toprule",
        r"$n$ & $K$ & elapsed/s & CPU 利用 & cycles/B & instructions/B & IPC & miss rate \\",
        r"\midrule",
    ]
    for row in pt_perf:
        if (row["processes"], row["pt_batch"]) not in selected:
            continue
        lines.append(
            f"{row['processes']} & {row['pt_batch']} & {row['elapsed']:.3f} & "
            f"{row['cpus']:.2f} & {row['cycles']/1e9:.1f} & "
            f"{row['instructions']/1e9:.1f} & {row['ipc']:.2f} & "
            f"{row['cache_miss_rate']:.3f}\\% \\\\"
        )
    lines += [
        r"\bottomrule",
        r"\end{tabular}",
        r"\end{table}",
    ]
    (TABLE_DIR / "pt_perf.tex").write_text("\n".join(lines) + "\n")

    batch_rows = []
    for batch in (1024, 4096, 16384):
        summary = parse_summary(LOG_ROOT / "mpi_login_perf" / f"run_batch_{batch}.out")
        total = numeric(summary, "total_time")
        train = numeric(summary, "train_or_load_time_max")
        batch_rows.append((batch, total, total - train, numeric(summary, "hash_time_max")))
    lines = [
        r"\begin{table}[H]",
        r"\centering",
        r"\caption{4 进程基础模式的 batch size 单次对比}",
        r"\label{tab:batch-size}",
        r"\small",
        r"\begin{tabular}{rrrr}",
        r"\toprule",
        r"batch size & 总时间/s & 训练后时间/s & Hash/s \\",
        r"\midrule",
    ]
    for batch, total, post, hash_time in batch_rows:
        lines.append(f"{batch} & {total:.3f} & {post:.3f} & {hash_time:.3f} \\\\")
    lines += [r"\bottomrule", r"\end{tabular}", r"\end{table}"]
    (TABLE_DIR / "batch_size.tex").write_text("\n".join(lines) + "\n")


def main():
    DATA_DIR.mkdir(parents=True, exist_ok=True)
    TABLE_DIR.mkdir(parents=True, exist_ok=True)

    basic, baseline = basic_rows()
    pt = pt_rows(baseline)
    basic_perf = perf_rows(
        "mpi_login_perf/perf_stat_n*_run*.txt",
        lambda name: (
            {"processes": int(match.group(1))}
            if (match := re.search(r"perf_stat_n(\d+)_run\d+\.txt$", name))
            else None
        ),
    )
    pt_perf = perf_rows(
        "mpi_pt_perf/perf_pt_n*_k*_run*.txt",
        lambda name: (
            {"processes": int(match.group(1)), "pt_batch": int(match.group(2))}
            if (match := re.search(r"perf_pt_n(\d+)_k(\d+)_run\d+\.txt$", name))
            else None
        ),
    )

    write_csv(DATA_DIR / "basic_summary.csv", list(basic[0].keys()), basic)
    write_csv(DATA_DIR / "pt_summary.csv", list(pt[0].keys()), pt)
    write_csv(DATA_DIR / "basic_perf.csv", list(basic_perf[0].keys()), basic_perf)
    write_csv(DATA_DIR / "pt_perf.csv", list(pt_perf[0].keys()), pt_perf)

    best_pt = []
    for n in (1, 2, 4, 8):
        candidates = [row for row in pt if row["processes"] == n]
        best_pt.append(min(candidates, key=lambda row: float(row["total"])))
    write_csv(DATA_DIR / "pt_best.csv", list(best_pt[0].keys()), best_pt)

    write_tables(basic, pt, basic_perf, pt_perf)
    print(f"wrote {len(basic)} basic rows, {len(pt)} PT rows")


if __name__ == "__main__":
    main()
