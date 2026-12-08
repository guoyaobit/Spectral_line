# 显控脚本调用指南

## 调用约定

所有示例均从显控节点发起，经 SSH 在 STORAGE（`manager@192.168.10.19`）执行。输入数据和输出图片都位于 STORAGE。脚本目录为 `/opt/Spectral_line_tools/`。

| 参数或约定 | 含义 |
| --- | --- |
| `--observation-id scan001` | 指定录制时使用的 `Observation_ID`。示例中统一用 `scan001`。 |
| `--storage-root <目录>` | Python 脚本的数据根目录，默认 `/data`。观测目录为 `<根目录>/<Observation_ID>/`。 |
| 退出码 | `0` 表示成功。非零时读取标准错误和执行日志。批量任务失败时，可能已有部分文件或输出落盘。 |
| 标准输出 | JSON 接口按各节说明解析。基带传输脚本输出的是执行日志。 |

五个 Python 入口可独立调用，只需相应的 Python 第三方库。观测编号只允许 1–64 个 ASCII 字母、数字、点、下划线和连字符，且不能是 `.` 或 `..`。显控通过 SSH 拼接命令时，应在本地校验观测编号和数值参数。

| 操作 | 脚本 | 结果 |
| --- | --- | --- |
| 汇总基带 | `transfer_baseband.sh` | VDIF 文件和传输日志 |
| 读取谱线头 | `dump_spectrum_header.py` | 一个 JSON 对象 |
| 读取基带帧头 | `dump_vdif_header.py` | 每帧一行 JSON |
| 绘制谱线频谱 | `plot_spectrum_result.py` | PNG 和图片路径列表 |
| 绘制基带频谱 | `plot_baseband_result.py` | PNG 和图片路径列表 |
| 绘制连续谱时序 | `plot_continuum_time.py` | 与连续谱 FITS 同名的 PNG 和图片路径列表 |

## 1. 汇总基带数据

录制结束且各节点关闭文件后执行。

~~~sh
ssh -o BatchMode=yes manager@192.168.10.19 \
  /opt/Spectral_line_tools/transfer_baseband.sh --observation-id scan001
~~~

简短入口从 GPU0–GPU5 的 `/data/scan001/` 拉取 VDIF 文件，存入 STORAGE 的
`/data/scan001/<节点标签>/`，例如 `/data/scan001/GPU0/`。六台节点应使用同一个观测编号。

**默认删除已核验的源 VDIF 文件。** 任一来源汇总失败时，脚本不会进入清理阶段。
清理阶段若中断，已确认的部分文件可能已经删除。仅复制时，在
`--observation-id` 前加 `--keep-source`。

只有部分节点参与、源目录不同或需要读取第二块盘时，显式列出本次需要汇总的来源。

~~~sh
ssh -o BatchMode=yes manager@192.168.10.19 \
  "RSYNC_RSH='ssh -o BatchMode=yes -b 192.168.101.11' \
   /opt/Spectral_line_tools/transfer_baseband.sh /data scan001 \
   GPU0=manager@192.168.101.20:/data/scan001 \
   GPU0=manager@192.168.101.20:/data1/scan001"
~~~

同一 SSH 地址的多个源目录可使用相同标签，归入同一个节点目录。同一标签下出现相同的相对文件路径时，脚本报告冲突并返回非零退出码。

## 2. 读取谱线头信息

~~~sh
ssh -o BatchMode=yes manager@192.168.10.19 \
  '/usr/bin/python3 /opt/Spectral_line_tools/dump_spectrum_header.py --observation-id scan001'
~~~

递归读取观测目录中的 `.sdfits`。标准输出包含 `observation_id` 和 `files`。
`files` 的每项包括：

| 字段 | 含义 |
| --- | --- |
| `file` | 相对于观测目录的文件路径 |
| `primary_header`、`table_header` | FITS 主文件头及 `SINGLE DISH` 表头 |
| `row_count` | 积分总行数 |
| `row_index`、`row_metadata` | 所选积分行号及元数据。空表时两者均为 `null`。 |

默认读取第 0 行，可用 `--row` 指定积分行。输出省略 `DATA` 谱数组。

## 3. 读取基带帧头

~~~sh
ssh -o BatchMode=yes manager@192.168.10.19 \
  '/usr/bin/python3 /opt/Spectral_line_tools/dump_vdif_header.py --observation-id scan001'
~~~

递归读取观测目录中的 `.vdif`，默认返回每个文件的首帧。使用 `--count N` 可读取每个文件的前 N 帧。
标准输出每帧一行 JSON，包含文件相对路径 `file`、字节偏移 `offset_bytes`、
帧号 `frame_number`、线程号 `thread_id`、量化位数 `bits_per_sample` 等字段。

## 4. 绘制谱线频谱图

~~~sh
ssh -o BatchMode=yes manager@192.168.10.19 \
  '/usr/bin/python3 /opt/Spectral_line_tools/plot_spectrum_result.py --observation-id scan001'
~~~

每个 SDFITS 文件生成一张图。默认沿通道累加所有积分行，要求各行频率轴一致。
横轴为通道中心频率（MHz），纵轴为 XX、YY 累计功率（a.u.）。
使用 `--row 0` 可单独绘制第 0 行，此时文件名追加 `_row0`。

图片写入 STORAGE 的 `/data/scan001/spectrum_plots/`。默认使用原 SDFITS 文件主名，例如
`510-514MHz_sb00_A_w0.png`。

## 5. 绘制基带首帧频谱图

~~~sh
ssh -o BatchMode=yes manager@192.168.10.19 \
  '/usr/bin/python3 /opt/Spectral_line_tools/plot_baseband_result.py --observation-id scan001'
~~~

每个 VDIF 文件只读取第一帧，对 4096 个复采样点做 FFT。横轴为频率（MHz，以基带中心为零），
纵轴为每个 FFT 频点的功率（dBFS）。首帧无效或截断时，脚本报告错误。

图片写入 STORAGE 的 `/data/scan001/baseband_plots/`，保留来源目录和文件主名，例如
`baseband_plots/GPU0/384-640MHz_sb00_AX_0000.png`。

三种绘图成功时，标准输出均返回含有 `observation_id` 和 `plots` 的 JSON。
`plots` 中的路径相对于观测目录。两种绘图按文件并行，进程数由可用 CPU 和待绘文件数量决定。

## 6. 绘制连续谱总功率时序图

~~~sh
ssh -o BatchMode=yes manager@192.168.10.19 \
  '/usr/bin/python3 /opt/Spectral_line_tools/plot_continuum_time.py --observation-id scan001'
~~~

脚本在指定观测目录中查找 `tp.fits`，图片沿用原文件主名，保存在同一目录。
默认路径为 `/data/<Observation_ID>/tp.png`。若目录内只有一个旧版
`continuum_*.fits` 且没有 `tp.fits`，则使用该文件并生成同名 PNG。
横轴为 UTC 积分开始时刻，纵轴为累计总功率，所有有效积分以同组散点绘制。
标准输出示例为 `{"observation_id":"scan001","plots":["tp.png"]}`。
显控在命令成功退出后，根据观测目录和返回的相对路径读取图片。
