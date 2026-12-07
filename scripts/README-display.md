# 显控脚本使用说明

以下命令均在显控节点发起，通过 SSH 连接存储服务器 STORAGE
（`manager@192.168.10.19`）。命令中的输入数据路径是 STORAGE 上的路径。
所有脚本均接受 `--observation-id`，其值与录制时使用的 `Observation_ID` 一致。
脚本统一位于 STORAGE 的 `/opt/Spectral_line_tools/`。
Python 脚本默认在 `/data` 查找观测目录，
也可用 `--storage-root` 指定其他根目录。

谱线和基带的默认结果图沿用原始数据文件的主名，将
`.sdfits` 或 `.vdif` 换成 `.png`，并在对应的图片目录中保留原始相对路径。

| 功能 | 执行位置 | 显控读取的结果 |
| --- | --- | --- |
| 汇总基带文件 | SSH 到存储服务器执行 | 退出码和传输日志 |
| 读取谱线头信息 | SSH 到存储服务器执行 | 标准输出中的一个 JSON 对象 |
| 读取基带帧头 | SSH 到存储服务器执行 | 标准输出中每帧一行 JSON |
| 绘制谱线频谱图 | SSH 到存储服务器执行 | 每个 SDFITS 文件一张 PNG，标准输出返回文件列表 |
| 绘制基带频谱图 | SSH 到存储服务器执行 | 每个 VDIF 文件的首帧一张 PNG，标准输出返回文件列表 |
| 绘制总功率时序图 | SSH 到存储服务器执行 | PNG 保存在存储服务器 |

## 1. 汇总基带数据

等本次观测的所有录制节点都关闭文件后，从显控主机执行：

~~~sh
ssh -o BatchMode=yes manager@192.168.10.19 \
  /opt/Spectral_line_tools/transfer_baseband.sh --observation-id scan001
~~~

- 将 `scan001` 替换为录制配置中的 `Observation_ID`，六台节点应使用同一编号。
- 默认从 GPU0–GPU5 的 `/data/<Observation_ID>/` 拉取，归档到存储端的 `/data/<Observation_ID>/<GPU节点>/`。例如 `/data/scan001/GPU0/384-640MHz_sb00_AX_0000.vdif`。
- **退出码 0** 表示汇总和所选清理流程成功。非零表示失败，显控应保留并显示输出中的错误信息。
- **默认清理源文件。** 全部指定来源汇总成功后，rsync 逐文件核验并删除已确认的源 VDIF。任一来源汇总失败时不会进入清理。若清理阶段失败，已核验的部分文件可能已删除。
- 只需复制时，在 `--observation-id` 前加 `--keep-source`。

如果只有部分节点参加，或同一节点用了第二块盘，使用部署人员提供的实际来源参数。例如：

~~~sh
ssh -o BatchMode=yes manager@192.168.10.19 \
  "RSYNC_RSH='ssh -o BatchMode=yes -b 192.168.101.11' \
   /opt/Spectral_line_tools/transfer_baseband.sh /data scan001 \
   GPU0=manager@192.168.101.20:/data/scan001 \
   GPU0=manager@192.168.101.20:/data1/scan001"
~~~

同名来源标签归入同一节点目录。两个来源提供同一相对文件路径时，脚本会报告冲突。

## 2. 读取谱线头信息

~~~sh
ssh -o BatchMode=yes manager@192.168.10.19 \
  '/usr/bin/python3 /opt/Spectral_line_tools/dump_spectrum_header.py --observation-id scan001'
~~~

读取观测目录内的全部 `.sdfits`。标准输出是一个 JSON 对象，包含 `observation_id`
和 `files` 数组。每项包含文件相对路径 `file`、`primary_header`、`table_header`、
`row_count`、`row_index` 和 `row_metadata`。默认读取每个文件的第一条积分，
可用 `--row` 指定其他行，行号从 0 开始。输出省略 `DATA` 谱数组。

## 3. 读取基带帧头

~~~sh
ssh -o BatchMode=yes manager@192.168.10.19 \
  '/usr/bin/python3 /opt/Spectral_line_tools/dump_vdif_header.py --observation-id scan001'
~~~

递归读取该观测目录下的 `.vdif`。标准输出每帧一行 JSON，包含文件相对路径 `file`、
帧偏移、帧号、线程号和量化位数。省略 `--count` 时读取每个文件的首帧。

## 4. 绘制谱线频谱图

~~~sh
ssh -o BatchMode=yes manager@192.168.10.19 \
  '/usr/bin/python3 /opt/Spectral_line_tools/plot_spectrum_result.py --observation-id scan001'
~~~

每个 SDFITS 文件生成一张频谱图。横轴显示通道中心频率（`Frequency (MHz)`），纵轴显示 XX、YY
积分累计功率（`Power (a.u.)`），两轴均显示主刻度网格。默认逐通道累加文件中的所有积分行，
要求各行频率轴一致。
需要查看单条积分时可用 `--row`，行号从 0 开始。
例如 `--row 0` 生成以 `_row0.png` 结尾的图片。
这用于直接查看观测结果，图中的功率单位为仪器单位。标准输出返回包含
`observation_id` 和 `plots` 的 JSON，图片保存在 STORAGE 的
`/data/<Observation_ID>/spectrum_plots/`，返回路径相对于观测目录。
例如 `510-514MHz_sb00_A_w0.sdfits` 对应
`spectrum_plots/510-514MHz_sb00_A_w0.png`。

## 5. 绘制基带首帧频谱图

~~~sh
ssh -o BatchMode=yes manager@192.168.10.19 \
  '/usr/bin/python3 /opt/Spectral_line_tools/plot_baseband_result.py --observation-id scan001'
~~~

每个 VDIF 文件只读取第一帧，对 4096 个复采样点计算频谱。横轴为频率
（`Frequency (MHz)`，基带中心为 0），纵轴为每个 FFT 频点的功率（`Power (dBFS)`），
两轴均显示主刻度网格。如果首帧无效，脚本报告错误。
标准输出返回 `observation_id` 和 `plots`。图片保存在 STORAGE 的
`/data/<Observation_ID>/baseband_plots/`，并保留输入文件的相对目录，
例如 `baseband_plots/GPU0/384-640MHz_sb00_AX_0000.png`。

谱线和基带默认使用 STORAGE 上进程可用的全部逻辑 CPU，每个绘图进程一次处理一个文件。
实际并发数自动取可用逻辑 CPU 数与待绘文件数的较小值。

## 6. 绘制连续谱总功率时序图

~~~sh
ssh -o BatchMode=yes manager@192.168.10.19 \
  '/usr/bin/python3 /opt/Spectral_line_tools/plot_continuum_time.py --observation-id scan001'
~~~

脚本读取观测目录中的 `tp.fits`，图片保存在 STORAGE 的
`/data/<Observation_ID>/continuum.png`。横轴为 UTC 积分开始时刻，
纵轴为累计总功率，有效积分以散点显示。
