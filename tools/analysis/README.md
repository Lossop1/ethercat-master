# 报告与日志的离线判读工具

**按问题找工具，不要按文件名猜。** 这里每个脚本只回答一类问题；用法写在脚本头部。

## 先问“我要看什么”

| 我想知道 | 用哪个 |
| --- | --- |
| 这一轮跑成什么样（三行结论） | `report_summary.py` |
| 报告里全部内容（除 accesses） | `report_digest.py` |
| 多轮并排对照（一行一轮） | `report_row.py` → `series_index.py` → `series_verdict.py` |
| 报告为什么几百 MB | `report_size.py` |
| 在台架上就地抽几个字段（不下载整份） | `extract_report.py` |
| 从超大单行 JSON 里抠一段窗口 | `json_probe.py` / `ring_dump.py` |

## 判据类（给出“通过/不通过”，有退出码）

| 脚本 | 回答 |
| --- | --- |
| `ab_verdict.py` | 两组报告的 A/B 判据，把帧距缺口与停机序言缺口分开 |
| `inline_verdict.py` | 序言并入周期之后的 A/B 判据 |
| `series_verdict.py` | 整个系列一句话结论（`--strict` 更严） |
| `stop_criterion.py` | 从一轮实跑推出停机判据掩码候选 |

## 现场与时间

| 脚本 | 回答 |
| --- | --- |
| `trace_tail.py` | 故障前最后 N 拍的过程数据 |
| `trace_window.py` | 某个异常窗口的逐拍表 |
| `trace_busy_windows.py` | 周期那拍慢，是自己的活慢还是线程被抢 |
| `shutdown_dump.py` | 停机序言四个块的读数 |
| `motion_speed.py` | 一条轴真正走了多快（逐拍差分） |
| `anomalies.py` | 主站日志 → 异常表 |
| `panel_transcript.py` | 面板 pty 转录 → 可判定结论 |
| `uprobe_offsets.py` | ELF 符号的文件偏移，给 ftrace uprobe 用 |

## 约定

- **冻结**：不再新增同类脚本。要新能力先改既有脚本，或先补正式能力（例如统一的报告查看器）。
- **按需合并**：只有当同一件事要连着跑两三个脚本时才合并，并同步更新
  `tests/checks/analysis_tools_check.py` 与文档里的命令。
- 这些脚本**不在产品使用路径上**，客户可以不看。
