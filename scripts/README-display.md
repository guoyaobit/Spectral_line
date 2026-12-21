# 显控脚本调用指南

## 调用约定

所有示例均从显控节点发起，经 SSH 在 STORAGE（`192.168.10.19`）执行。基带汇总使用 `root`，其他示例使用 `manager`。
脚本目录为 `/opt/Spectral_line_tools/`。查询和绘图读取 STORAGE 上的文件，
生成的图片也留在 STORAGE。基带汇总的源文件位于 GPU 节点。

| 参数或约定 | 含义 |
| --- | --- |
| `--observation-id scan001` | 指定录制时使用的 `Observation_ID`。示例中统一用 `scan001`。 |
| `--storage-root <目录>` | Python 脚本的数据根目录，默认 `/data`。观测目录为 `<根目录>/<Observation_ID>/`。 |
| 退出码 | 通过 SSH 调用时，`0` 表示远程命令成功，`255` 通常表示 SSH 连接或认证失败。其余非零值按命令失败处理，查看标准错误和执行日志。批量任务失败时，部分文件可能已经落盘。 |
| 标准输出 | 基带汇总输出执行日志。查询和绘图的 JSON 格式见各节。若退出码非零，标准输出可能不完整，不能作为成功结果使用。 |

观测编号只允许 1–64 个 ASCII 字母、数字、点、下划线和连字符，且不能是 `.` 或 `..`。显控通过 SSH 拼接命令时，应在本地校验观测编号和数值参数。

| 操作 | 脚本 | 结果 |
| --- | --- | --- |
| 一键生成观测结果图 | `plot_observation.py` | `plots/` 下的 PNG、同名 JSON 和 `manifest.json` |
| 汇总基带 | `transfer_baseband.sh` | VDIF 文件和传输日志 |
| 读取谱线头 | `dump_sdfits_header.py` | 每个 SDFITS 文件生成一个 JSON，默认读取首条积分 |
| 读取连续谱头 | `dump_continuum_header.py` | 每个 `tp.fits` 生成一个 JSON，默认读取首行元数据 |
| 读取基带帧头 | `dump_vdif_header.py` | 每个 VDIF 文件生成一个 JSON，默认读取首帧 |
| 绘制谱线频谱 | `plot_spectrum_result.py` | PNG 和图片路径列表 |
| 绘制基带频谱 | `plot_baseband_result.py` | 仅绘制 0000 分卷，返回 PNG 路径列表 |
| 绘制连续谱时序 | `plot_continuum_time.py` | 与连续谱 FITS 同名的 PNG 和图片路径列表 |

## 一键生成观测结果图

~~~sh
ssh -o BatchMode=yes manager@192.168.10.19 \
  '/usr/bin/python3 /opt/Spectral_line_tools/plot_observation.py --observation-id scan001'
~~~

脚本复用同目录下的三个绘图脚本，自动选择观测目录中已有的数据类型。基带数据需先完成汇总。
所有结果图平铺在 STORAGE 的 `/data/scan001/plots/`，不改变原始文件名和实时监控图。

| 类型编号 | 数据处理 | 图片名示例 |
| --- | --- | --- |
| 4 | 每路基带仅绘制 0000 分卷第一帧，波束与极化分开命名 | `29984-30240MHz_sb00_A_X_0000.png` |
| 5 | 每个 SDFITS 文件按通道累加全部积分行，绘制 XX、YY | `29984-30240MHz_sb00_A_w0.png` |
| 6 | 连续谱总功率随 UTC 时间变化 | `tp.png` |

标准输出与 `plots/manifest.json` 内容一致。以下示例只有连续谱数据。

~~~json
{"observation_id":"scan001","plots":["plots/tp.png"],"metadata":["plots/tp.json"]}
~~~

`plots` 和 `metadata` 按下标一一对应，路径均相对于观测目录。每张图的同名 JSON 包含
`observation_id`、`source`（原文件路径）、`image`、`type`、`mode`、`x_unit` 和 `y_unit`。
基带和谱线还包含文件名中的频率范围 `start_mhz`、`end_mhz`、子带 `subband` 和波束 `beam`。
基带另有 `polarization`、`volume` 和 `frame_index`，横轴为相对中心的频偏。谱线另有 `window`、`polarizations` 和 `integration`。

不同输入对应同一图片名时命令失败并报告冲突文件。重复生成时最后更新清单，显控仅显示本次成功返回的清单中的图片。
需要单独调用某一种绘图命令时，见第 4–6 节，原有输出目录不变。

三种单独绘图命令成功后，标准输出均为一个带 `observation_id` 和 `plots` 的 JSON 对象。
在 `--observation-id` 模式下，`plots` 中的路径相对于 STORAGE 上的观测目录。
例如返回 `{"observation_id":"scan001","plots":["tp.png"]}` 时，默认根目录下的图片路径为
`/data/scan001/tp.png`。

## 1. 汇总基带数据

录制结束且各节点关闭文件后执行。STORAGE 上的 `root` 需要能通过 SSH 公钥登录各 GPU 节点的 `root` 账号，并已核验目标节点的主机密钥。

~~~sh
ssh -o BatchMode=yes root@192.168.10.19 \
  /opt/Spectral_line_tools/transfer_baseband.sh --observation-id scan001
~~~

简短入口从 GPU0–GPU5 的 `/data/scan001/` 和 `/data1/scan001/` 拉取 VDIF 文件，合并存入 STORAGE 的
`/data/scan001/<节点标签>/`，例如 `/data/scan001/GPU0/`。六台节点应使用同一个观测编号。

默认从 STORAGE 的 `192.168.101.11` 连接 `192.168.101.20` 至 `192.168.101.25`。
脚本先清点所有来源。观测目录不存在时跳过该来源，所有来源目录均不存在时返回非零退出码。
源观测目录为空时，默认删除该空目录，STORAGE 上不创建对应的节点目录。
零字节 `.vdif` 文件和观测目录内的空子目录仍会迁移到 STORAGE。
清点时遇到 SSH 连接失败、权限不足等错误，脚本返回非零退出码。
每台节点两块盘并行读取，每个源目录默认使用两路独立 SSH 连接，按文件大小分配任务，六台双盘最多同时运行 24 路。
可在 STORAGE 上用环境变量 `BASEBAND_STREAMS_PER_DISK` 设置每个目录的并发数（1～4）。单个文件只走一路连接。
传输结束后，`Aggregate transfer` 显示所有文件的总大小、传输阶段耗时和平均总速率，不含清点和目录清理时间。
两块盘的相对文件路径冲突时，脚本在传输前报错。日志显示各目录的文件数量、每个文件开始传输时的路径和大小。
同一观测目录只允许一个汇总任务运行。

**默认逐文件删除。** 脚本跳过传输前的整批校验和计算，保留 rsync 内置的传输校验。每个 VDIF 文件传输成功后，rsync 删除对应的源文件。
每路进度单独统计。可用原命令重试，中断的文件会从头传输。只要源文件仍在，即使目标文件大小和修改时间相同，也会重新传输整个文件。
全部传输成功后，脚本从子目录到观测目录逐层移除源端已清空的目录。含其他文件的目录会保留。
若零字节源文件与 STORAGE 上的非空文件同名，脚本会报告冲突并停止。
只有清点时列出的文件参与本次传输和清理。
要保留源文件和源目录，在
`--observation-id` 前加 `--keep-source`。

只有部分节点参与或源目录不同的情况下，可显式列出本次需要汇总的来源。

~~~sh
ssh -o BatchMode=yes root@192.168.10.19 \
  "RSYNC_RSH='ssh -o BatchMode=yes -b 192.168.101.11' \
   /opt/Spectral_line_tools/transfer_baseband.sh /data scan001 \
   GPU0=root@192.168.101.20:/data/scan001 \
   GPU0=root@192.168.101.20:/data1/scan001"
~~~

同一 SSH 地址的多个源目录可使用相同标签，归入同一个节点目录。同一标签下出现相同的相对文件路径时，脚本报告冲突并返回非零退出码。
显式来源模式下，只需复制时，把 `--keep-source` 放在存储根目录参数之前。

## 2. 读取谱线头信息

~~~sh
ssh -o BatchMode=yes manager@192.168.10.19 \
  '/usr/bin/python3 /opt/Spectral_line_tools/dump_sdfits_header.py --observation-id scan001'
~~~

按观测编号查询时，脚本递归读取观测目录中的 `.sdfits`。
每个文件旁生成同名的 `.sdfits.json`，例如 `510-514MHz_sb00_A_w0.sdfits.json`。
表中三个头信息脚本均在标准输出中每个原始文件返回一行 JSON。重复执行会更新对应的 JSON。
旧入口 `dump_spectrum_header.py` 仍返回原有的 `files` 数组。新入口的单个对象包含以下字段。

| 字段 | 含义 |
| --- | --- |
| `file` | 相对于观测目录的文件路径 |
| `primary_header`、`table_header` | FITS 主文件头及 `SINGLE DISH` 表头 |
| `row_count` | 积分总行数 |
| `row_index`、`row_metadata` | 所选积分行号及元数据。对空表查询第 0 行时，两者均为 `null`。 |

默认读取每个文件的第 0 行。可用 `--row` 为所有文件指定同一个从 0 开始的行号，
任一文件无法满足该行号时命令失败。输出省略 `DATA` 谱数组。

## 3. 读取基带帧头

~~~sh
ssh -o BatchMode=yes manager@192.168.10.19 \
  '/usr/bin/python3 /opt/Spectral_line_tools/dump_vdif_header.py --observation-id scan001'
~~~

递归读取所有 `.vdif` 分卷，每卷旁生成一个 JSON，例如 `GPU0/384-640MHz_sb00_AX_0001.vdif.json`。
默认读取首帧。使用 `--count N` 时，N 大于 1 的结果在一个对象的 `frames` 数组中保存最多 N 帧。
`file` 为相对路径。帧头包含字节偏移 `offset_bytes`、
帧号 `frame_number`、线程号 `thread_id`、量化位数 `bits_per_sample` 等字段。

## 4. 绘制谱线频谱图

~~~sh
ssh -o BatchMode=yes manager@192.168.10.19 \
  '/usr/bin/python3 /opt/Spectral_line_tools/plot_spectrum_result.py --observation-id scan001'
~~~

每个 SDFITS 文件生成一张图。默认将同一通道在所有积分行中的功率相加，要求各行频率轴一致。
同一文件含有不同噪声源状态时，这些行也会一并累加。
横轴为通道中心频率（MHz），纵轴为 XX、YY 累计功率（a.u.）。
使用 `--row 0` 可单独绘制第 0 行，此时文件名追加 `_row0`。

图片写入 STORAGE 的 `/data/scan001/spectrum_plots/`。默认使用原 SDFITS 文件主名，例如
`510-514MHz_sb00_A_w0.png`。

## 5. 绘制基带首帧频谱图

~~~sh
ssh -o BatchMode=yes manager@192.168.10.19 \
  '/usr/bin/python3 /opt/Spectral_line_tools/plot_baseband_result.py --observation-id scan001'
~~~

只绘制 `_0000.vdif` 和旧命名的 `_part0000.vdif`，缺少首卷时不使用后续分卷替代。绘图只读取该文件的第一帧，对 4096 个复采样点做 FFT。横轴为频率（MHz，以基带中心为零），
纵轴为每个 FFT 频点的功率（dBFS）。首帧无效或截断时，脚本报告错误。

图片写入 STORAGE 的 `/data/scan001/baseband_plots/`，保留来源目录和文件主名，例如
`baseband_plots/GPU0/384-640MHz_sb00_AX_0000.png`。

谱线和基带绘图按文件并行，进程数由可用 CPU 和待绘文件数量决定。

## 6. 绘制连续谱总功率时序图

~~~sh
ssh -o BatchMode=yes manager@192.168.10.19 \
  '/usr/bin/python3 /opt/Spectral_line_tools/plot_continuum_time.py --observation-id scan001'
~~~

脚本在指定观测目录中查找 `tp.fits`，图片沿用原文件主名，保存在同一目录。
默认路径为 `/data/<Observation_ID>/tp.png`。若目录内只有一个旧版
`continuum_*.fits` 且没有 `tp.fits`，则使用该文件并生成同名 PNG。
横轴为 UTC 积分开始时刻，纵轴为累计总功率，所有有效积分以同组散点绘制。

## 7. 读取连续谱文件头

~~~sh
ssh -o BatchMode=yes manager@192.168.10.19 \
  '/usr/bin/python3 /opt/Spectral_line_tools/dump_continuum_header.py --observation-id scan001'
~~~

脚本读取 `/data/scan001/tp.fits`，在同目录更新 `tp.fits.json`，同时向标准输出写一行相同的 JSON。
也可直接传入 FITS 文件路径。返回字段与谱线头脚本一致，`table_header` 为 `CONTINUUM` 扩展头。
默认读取第 0 行，`--row N` 从 0 开始选择。行元数据包括 `TIME`（UTC MJD）、`EXPOSURE`（秒）
和 `CAL_ON`（0 关、1 开），省略功率列。空表默认返回零行，行号和行元数据均为 `null`。

新版 `INTTIME` 是积分窗口时长，`EXPOSURE` 是单个状态的有效曝光。旧文件的 `INTTIME`
可能是首行曝光时间，脚本按原值返回。未写入的关键字不会补造。实时查看行数可读取 `row_count`。
