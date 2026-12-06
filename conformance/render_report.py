#!/usr/bin/env python3
"""Generate the standalone report from captured release evidence."""
import csv
import html
import json
import pathlib
import sys

evidence = pathlib.Path(sys.argv[1])
destination = pathlib.Path(sys.argv[2])
template = pathlib.Path(__file__).with_name("report-template.html").read_text()
suite = json.loads((evidence / "conformance.json").read_text())
matrix = json.loads((evidence / "matrix.json").read_text())


def count(key):
    cases = suite[key]
    return f"{sum(case['pass'] for case in cases)}/{len(cases)}"


def row(*cells):
    values = [html.escape(str(cell)) for cell in cells]
    return "<tr>" + "".join(f'<td{" class=num" if i == 1 else ""}>{v}</td>' for i, v in enumerate(values)) + "</tr>"


workloads = {}
for source, current in (("baseline.csv", False), ("benchmark.csv", True)):
    with (evidence / source).open() as stream:
        for record in csv.DictReader(stream):
            workloads.setdefault(record["workload"], []).append((record, current))

charts = []
for name, rows in workloads.items():
    bars = []
    peak = max(float(item["median_gbs"]) for item, _ in rows)
    for item, current in sorted(rows, key=lambda entry: not entry[1]):
        engine = html.escape(item["engine"])
        category = "" if engine.startswith("Flexser") else " peer"
        if not current:
            category = " base"
            engine = engine.removeprefix("Flexser ")
            engine = "v0.5 " + engine.replace("Flexser ", "")
        value = float(item["median_gbs"])
        detail = f"样本区间 {float(item['min_gbs']):.3f}–{float(item['max_gbs']):.3f} GB/s"
        bars.append(f'<div class="bar-row{category}" title="{detail}"><span>{engine}</span>'
                    f'<span class="bar-track" aria-hidden="true"><i class="bar" style="--pct:{value/peak:.1%}"></i></span>'
                    f'<strong>{value:.3f}</strong></div>')
    name = html.escape(name)
    size = int(rows[-1][0]["bytes"])
    charts.append(f'<figure class="chart" aria-label="{name} 吞吐"><figcaption>'
                  f'<h3>{name}</h3><small>{size / 1024:.1f} KiB</small></figcaption>{"".join(bars)}</figure>')

comparison_path = evidence / "perf-comparison.csv"
revision_path = evidence / "revision.json"
revision = json.loads(revision_path.read_text()) if revision_path.exists() else {}
benchmark_cpu = html.escape(str(revision.get("benchmark_cpu", 6)))
performance = ""
if comparison_path.exists():
    with comparison_path.open() as stream:
        comparison = list(csv.DictReader(stream))
    labels = revision.get("comparison_labels", ["优化前 1.0", "优化后 1.0", "相对优化前"])
    performance = (
        '<h3 style="margin:1.25rem 0 .45rem">历次吞吐</h3>'
        '<div class="twrap"><table><thead><tr><th scope="col">工作负载</th>'
        '<th scope="col">v0.5</th>' + "".join(f'<th scope="col">{html.escape(label)}</th>' for label in labels)
        + '</tr></thead><tbody>'
        + "".join(row(item["workload"], item["snapshot"], item["before"], item["after"], item["gain"])
                  for item in comparison)
        + f'</tbody></table></div><p class="caption">单位为 GB/s。三组交错测量使用同一基准源文件和 CPU {benchmark_cpu}。'
          '每组取七个样本的中位数，再对三组取中位数。</p>'
    )

reuse = ""
if revision.get("loc"):
    reuse = (
        '<h3 style="margin:1.25rem 0 .45rem">代码量与共享边界</h3>'
        '<div class="twrap"><table><thead><tr><th scope="col">范围</th>'
        '<th scope="col">上一交付</th><th scope="col">本次</th></tr></thead><tbody>'
        + "".join(row(*entry) for entry in revision["loc"])
        + '</tbody></table></div><p class="caption">生产源码范围为 include/，统计物理行，包含空行和注释。'
          'JSON 共享读取模块包含结构扫描、语法游标与 DOM/校验共用的遍历。'
          'YAML 仍保留 SIMD 和 libfyaml 两条语法路径，Core Schema 只实现一次。</p>'
        '<p class="caption"><a href="evidence/design-review.md">阶段提交、独立复审与原型测量</a></p>'
    )

for tag, value in {
    "BENCHMARK_CPU": benchmark_cpu,
    "CHARTS": "".join(charts),
    "PERFORMANCE": performance,
    "REUSE": reuse,
    "JSON": count("json"),
    "TOML": count("toml"),
    "XML": count("xml-local"),
    "YAMLJSON": count("yaml-json"),
    "CONFORMANCE": "".join(row(label, count(key), scope) for label, key, scope in (
        ("JSON DOM", "json", "95 y_*，188 n_*"),
        ("JSON 直读跳过校验", "json-direct", "同一组必测用例"),
        ("TOML 1.0.0", "toml", "官方清单中的全部 TOML 输入"),
        ("XML 本地", "xml-local", "无外部实体的第五版语法判定"),
        ("XML 外部", "xml-external", "实体读取关闭"),
        ("YAML 全集", "yaml-syntax", "上游所有输入的接受 / 拒绝"),
        ("YAML 值对照", "yaml-json", "上游包含单个 JSON 值的对照输入"),
    )),
    "MATRIX": "".join(row(*item) for item in matrix),
}.items():
    template = template.replace(f"@{tag}@", value)
destination.write_text(template)
