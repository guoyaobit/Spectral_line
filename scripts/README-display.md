# 显控脚本调用指南

从显控节点通过 SSH 调用存储服务器 STORAGE（`192.168.10.19`）上的脚本。示例使用观测编号 `scan001`，调用时替换为本次观测的 `Observation_ID`。所有结果文件均保存在 STORAGE。

| 观测模式 | 调用顺序 | 显控展示 |
| --- | --- | --- |
| 基带 | [汇总基带数据](#汇总基带数据)成功后再[导出观测结果](#导出观测结果) | 每路极化的 `0000` 分卷首帧频谱及帧头 |
| 谱线 | Recorder 写完文件后[导出观测结果](#导出观测结果) | 各窗口的 XX、YY 累加功率谱及文件头 |
| 连续谱 | Recorder 写完文件后[导出观测结果](#导出观测结果) | 总功率时序图及文件头 |

按需查阅 [解析返回结果](#解析返回结果) · [指定数据目录](#指定数据目录) · [单独读取文件头](#单独读取文件头) · [单独绘图](#单独绘图) · [故障定位](#故障定位)

## 常用命令

### 汇总基带数据

仅基带模式需要此步骤。等待所有计算节点结束录制并关闭文件，同一观测一次只运行一个汇总任务。

> **默认每成功传完一个文件就删除 GPU 上对应的源文件。** 如需保留源文件和目录，在 `--observation-id` 前加 `--keep-source`。

```sh
ssh -o BatchMode=yes root@192.168.10.19 \
  '/opt/Spectral_line_tools/transfer_baseband.sh --observation-id scan001'
```

脚本输出传输日志。退出码为 `0` 后再调用导出脚本。已汇总到 STORAGE 的观测可直接导出，详见[汇总范围与重试](#汇总范围与重试)。

### 导出观测结果

三种模式共用一条命令。`export_observation.py` 为每个参与导出的原始文件生成**一张图片、一份图片说明 JSON 和一份文件头 JSON**。每次导出另有一份总清单。

基带仅导出 `0000` 分卷（含旧命名 `part0000`）。后续分卷仍参与数据汇总，统一导出时跳过，不生成图片或 JSON。需要查阅其他分卷帧头时，使用[单独读取文件头](#单独读取文件头)。

```sh
ssh -o BatchMode=yes manager@192.168.10.19 \
  '/usr/bin/python3 /opt/Spectral_line_tools/export_observation.py --observation-id scan001'
```

成功时，标准输出与 `json/manifest.json` 内容一致。显控遍历清单中的 `results`，按每条记录的 `image` 显示图片，按 `header_file` 读取文件头。

以连续谱为例，`plots/` 保存图片，`json/` 保存图片说明、文件头和本次导出的清单。

```text
/data/scan001/
├── tp.fits                原始数据
├── plots/
│   └── tp.png             总功率时序图
└── json/
    ├── tp.json            图片说明
    ├── tp.fits.json       原始文件头
    └── manifest.json      本次导出清单
```

### 指定数据目录

所有 Python 脚本都支持 `--storage-root`，默认值为 `/data`。填写**观测编号的上一级目录**，脚本会自动拼接观测编号。该参数仅对本次调用生效，不改变录制路径。

例如，原始文件为 `/observations/scan001/tp.fits`，使用以下命令。

```sh
ssh -o BatchMode=yes manager@192.168.10.19 \
  '/usr/bin/python3 /opt/Spectral_line_tools/export_observation.py --storage-root /observations --observation-id scan001'
```

此时清单位于 `/observations/scan001/json/manifest.json`。基带汇总脚本使用位置参数指定目标根目录，见[仅汇总指定来源](#仅汇总指定来源)。

## 解析返回结果

调用程序应分别读取标准输出和标准错误。先检查 SSH 退出码，成功后按下表处理标准输出。

| 调用入口 | 标准输出 | 读取方式 |
| --- | --- | --- |
| `transfer_baseband.sh` | 传输日志 | 显示进度，以退出码判断是否完成 |
| `export_observation.py` | 一个 JSON 对象 | 遍历 `results`，每条记录包含原始文件、图片和文件头 JSON 的路径 |
| `dump_*.py` | 每个原始文件一行 JSON | 逐行解析，按 `file` 识别来源 |
| 单独绘图的 `plot_*.py` | 一个 JSON 对象 | 读取 `observation_id` 和 `plots` |

### 清单字段

清单保留观测编号 `observation_id`。**`results` 中每个对象对应一个参与导出的原始文件**，包含以下三个路径，均相对于 STORAGE 上的观测目录。

| 字段 | 内容 |
| --- | --- |
| `source` | 原始数据文件，保留来源子目录 |
| `image` | 对应的 PNG 图片 |
| `header_file` | 对应的文件头 JSON，读取后可通过 `file` 核对原始文件 |

以下示例中，原始目录含 `0000` 和 `0001` 两个基带分卷，只有 `0000` 进入清单。

```json
{
  "observation_id": "scan001",
  "results": [
    {
      "source": "GPU0/29984-30240MHz_sb00_A_X_0000.vdif",
      "image": "plots/29984-30240MHz_sb00_A_X_0000.png",
      "header_file": "json/29984-30240MHz_sb00_A_X_0000.vdif.json"
    }
  ]
}
```

- 上例中 `results[0].image` 的完整路径为 `/data/scan001/plots/29984-30240MHz_sb00_A_X_0000.png`。
- 旧版显控需将四个并行数组改为遍历 `results`。文件头内容保存在 `header_file` 指向的文件中，清单不再内嵌文件头。
- 脚本最后更新清单。**只展示本次成功返回的结果**，不要扫描输出目录推断本次结果。历史文件不会自动清理或迁移。

## 图片与文件头

### 各模式的绘图范围

| 类型与模式 | 每张图使用的数据 | 横轴 | 纵轴 |
| --- | --- | --- | --- |
| `4` 基带 `baseband` | 每路极化只取 `0000` 分卷首帧，做 4096 点 FFT | 相对子带中心的频偏（MHz） | 功率（dBFS） |
| `5` 谱线 `spectrum` | 同一文件内所有积分行按通道分别累加 XX、YY，包含不同 CAL 状态 | 通道中心频率（MHz） | 功率（a.u.） |
| `6` 连续谱 `continuum` | 所有时间和功率均有效的积分行，CAL ON/OFF 合并显示 | 积分起始时刻（UTC） | 累计总功率（仪器单位） |

谱线累加要求所有积分行的频率轴一致。连续谱优先读取 `tp.fits`，缺少时统一导出会处理观测目录下的每个 `continuum_*.fits`。

### 文件命名

图片将源文件扩展名换为 `.png`，图片说明换为 `.json`，文件头保留原扩展名并追加 `.json`。

| 原始文件 | 导出文件名示例 |
| --- | --- |
| 基带 `29984-30240MHz_sb00_A_X_0000.vdif` | 图片 `29984-30240MHz_sb00_A_X_0000.png` |
| 谱线 `29984-30240MHz_sb00_A_w0.sdfits` | 文件头 `29984-30240MHz_sb00_A_w0.sdfits.json` |
| 连续谱 `tp.fits` | 图片说明 `tp.json`，文件头 `tp.fits.json` |

统一导出的文件名不带 GPU 目录前缀，来源路径保存在图片说明的 `source` 和包头的 `file` 中。

- `sb00`–`sb31` 表示子带，`A`、`B` 表示波束，`X`、`Y` 表示极化，`w0`–`w3` 表示谱线窗口。
- 旧基带文件中的 `AX` 和 `part0000` 等写法原样保留。

### 图片说明字段

图片说明仍单独保存。取 `image` 的文件名，将扩展名改为 `.json`，在观测目录的 `json/` 下读取。例如 `plots/tp.png` 的图片说明是 `json/tp.json`，文件头是 `json/tp.fits.json`。

| 适用范围 | 字段与含义 |
| --- | --- |
| 所有图片 | `observation_id` 观测编号、`source` 原始文件、`image` 图片路径 |
| 所有图片 | `type` 类型编号、`mode` 模式、`x_unit` 和 `y_unit` 坐标单位 |
| 基带、谱线 | `start_mhz`、`end_mhz`、`subband`、`beam` 取自原始文件名 |
| 基带 | `polarization` 极化、`volume` 分卷字符串、`frame_index` 帧索引、`frequency_reference` 频率参考点 |
| 谱线 | `window` 窗口、`polarizations` 为 `["XX", "YY"]`、`integration` 为 `sum_all_rows` |

### 文件头字段

**VDIF** 统一导出只读取 `0000` 分卷的首帧。常用字段包括 `offset_bytes`（字节偏移）、`seconds_from_epoch`（秒计数）、`frame_number`（秒内帧号）、`thread_id`（线程号）和 `bits_per_sample`（量化位数）。

**SDFITS 和连续谱 FITS** 默认导出第 0 行元数据。这个行号只决定文件头中展示哪一行，不限制绘图范围。

| 字段 | 含义 |
| --- | --- |
| `primary_header` | 主文件头，旧文件缺少的关键字保持缺省 |
| `table_header` | 谱线为 `SINGLE DISH` 表头，连续谱为 `CONTINUUM` 表头 |
| `row_count` | 表的总行数，取自 `NAXIS2` |
| `row_index` | 从 0 开始的行号，空表为 `null` |
| `row_metadata` | 所选行的元数据，省略 `DATA`，空表为 `null` |

连续谱的 `TIME` 为积分起点（UTC，MJD），`CAL_ON` 为噪声源状态（0 关、1 开）。新版主头的 `INTTIME` 为窗口长度，行内的 `EXPOSURE` 为该状态的有效曝光，单位均为秒。旧文件的 `INTTIME` 可能记录首行曝光，按原值返回。同一窗口的两种状态可能各占一行，`row_count` 不一定等于积分窗口数。

## 单独读取文件头

仅需要文件头、指定帧数或指定积分行时使用。以下命令均按**每个原始文件一行 JSON** 返回，并更新 `json/` 下对应的包头文件。图片、图片说明和 `manifest.json` 保持不变。

| 入口 | 按观测编号查找 | 可选参数 |
| --- | --- | --- |
| `dump_vdif_header.py` | 递归查找所有 `.vdif` 分卷 | `--count N` 读取每卷前 N 帧，默认 1。N 大于 1 时，`frames` 数组最多包含 N 帧 |
| `dump_sdfits_header.py` | 递归查找所有 `.sdfits` | `--row N` 读取每个文件第 N 行，默认 0 |
| `dump_continuum_header.py` | 观测目录下的 `tp.fits` | `--row N` 读取第 N 行，默认 0 |

```sh
# 基带，读取每个分卷的首帧
ssh -o BatchMode=yes manager@192.168.10.19 \
  '/usr/bin/python3 /opt/Spectral_line_tools/dump_vdif_header.py --observation-id scan001'

# 谱线，读取每个文件的第 0 行元数据
ssh -o BatchMode=yes manager@192.168.10.19 \
  '/usr/bin/python3 /opt/Spectral_line_tools/dump_sdfits_header.py --observation-id scan001 --row 0'

# 连续谱，读取 tp.fits 的文件头
ssh -o BatchMode=yes manager@192.168.10.19 \
  '/usr/bin/python3 /opt/Spectral_line_tools/dump_continuum_header.py --observation-id scan001'
```

- FITS 行号从 0 开始，任一文件行号越界都会报错。空表允许查询第 0 行。需要检查连续谱是否持续写入时，可间隔调用并比较 `row_count`。
- 直接指定单个文件时，用文件路径替换 `--observation-id scan001`。输出位于该文件所在目录下的 `json/`。
- 从旧版 `dump_spectrum_header.py` 迁移时，改用 `dump_sdfits_header.py` 并逐行解析，取消对外层 `files` 数组的读取。

## 单独绘图

只生成某类图片或查看指定谱线积分行时使用。成功后返回一个 JSON 对象，例如 `{"observation_id":"scan001","plots":["tp.png"]}`。这些命令不更新 `json/manifest.json`。

```sh
# 基带，绘制每路首卷的首帧
ssh -o BatchMode=yes manager@192.168.10.19 \
  '/usr/bin/python3 /opt/Spectral_line_tools/plot_baseband_result.py --observation-id scan001'

# 谱线，仅绘制第 0 行。去掉 --row 0 可累加全部积分行
ssh -o BatchMode=yes manager@192.168.10.19 \
  '/usr/bin/python3 /opt/Spectral_line_tools/plot_spectrum_result.py --observation-id scan001 --row 0'

# 连续谱，绘制总功率时序图
ssh -o BatchMode=yes manager@192.168.10.19 \
  '/usr/bin/python3 /opt/Spectral_line_tools/plot_continuum_time.py --observation-id scan001'
```

单独绘图的输出位置与统一导出不同。下表中的路径均相对于观测目录。

| 模式 | 输出位置 | 注意事项 |
| --- | --- | --- |
| 基带 | `baseband_plots/GPU0/29984-30240MHz_sb00_A_X_0000.png` | 保留来源目录。缺少首卷时跳过该路，所有路都缺首卷时报错 |
| 谱线 | `spectrum_plots/29984-30240MHz_sb00_A_w0.png` | 指定 `--row 0` 时写入 `spectrum_plots/row0/`，避免覆盖全积分图 |
| 连续谱 | `tp.png` | 缺少 `tp.fits` 时，观测目录下必须恰有一个 `continuum_*.fits`，图片与该文件同名同目录 |

## 汇总范围与重试

| 项目 | 默认行为 |
| --- | --- |
| 传输网络 | STORAGE 从 `192.168.101.11` 连接 GPU0–GPU5（`192.168.101.20`–`192.168.101.25`），使用 root 公钥登录 |
| 来源与去向 | 每台节点的 `/data/scan001/` 和 `/data1/scan001/` 合并到 STORAGE 的 `/data/scan001/<节点标签>/`，例如 `/data/scan001/GPU0/` |
| 并发 | 每个源目录默认 2 路 SSH，六台双盘最多 24 路。`BASEBAND_STREAMS_PER_DISK` 可取 1–4。按文件大小分配任务，单个文件只走一路 |
| 进度 | 日志列出文件数、路径、大小和各路进度。`Aggregate transfer` 汇总总大小、传输耗时和平均总速率，耗时不含清点和目录清理 |

**清点与冲突。** 只传输清点时列出的文件。缺失的源目录会跳过，所有源目录均缺失、SSH 失败或权限不足时返回非零退出码。同一节点两块盘有相同相对路径，或零字节源文件与非空目标文件同名时，脚本停止并报告冲突。

**空目录与空文件。** 默认清理已空的源目录，保留含其他文件的目录。空观测目录不在 STORAGE 创建节点目录。零字节 VDIF 和观测目录内的空子目录仍会迁移。零字节文件没有可读取的帧头，导出前需核对录制情况。

**失败重试。** 修正报错后重新执行原命令。默认模式下，传输成功的文件可能已从 GPU 删除。仍在源端的文件会从头传输，即使目标文件大小和修改时间相同。脚本保留 rsync 传输校验，跳过整批传输前的校验和计算。

### 仅汇总指定来源

以下示例仅汇总 GPU0 的两块盘。`/data` 是 STORAGE 的目标根目录，`scan001` 是观测编号。要保留源文件和目录，在 `/data` 前加 `--keep-source`。

```sh
ssh -o BatchMode=yes root@192.168.10.19 \
  "RSYNC_RSH='ssh -o BatchMode=yes -b 192.168.101.11' \
   /opt/Spectral_line_tools/transfer_baseband.sh /data scan001 \
   GPU0=root@192.168.101.20:/data/scan001 \
   GPU0=root@192.168.101.20:/data1/scan001"
```

## 故障定位

显控拼接命令前应校验观测编号。允许 1–64 个 ASCII 字母、数字、点、下划线和连字符，不能为 `.` 或 `..`。

| 现象 | 处理方法 |
| --- | --- |
| 退出码为 `255` | 优先检查显控到 STORAGE 的 SSH 连接、账号和认证 |
| 其他非零退出码 | 读取标准错误。部分文件可能已写入，不要把上次的清单当作本次结果 |
| 提示 `duplicate` | 检查报错中的两个来源路径。统一导出不保留 GPU 子目录，同名包头或图片会发生冲突 |
| 提示 `unrecognized result filename` | 检查原文件名中的频段、子带、波束、极化或窗口字段 |
| 未找到观测目录或数据 | 核对 `--observation-id` 和 `--storage-root`。基带还需确认传输已完成 |
| 提示 `no VDIF volume 0000` | 只有后续分卷且没有其他可导出的观测文件时，统一导出返回非零退出码。请核对首卷是否已汇总 |
| VDIF 帧头无效或文件截断 | 核对文件大小和传输状态，确认录制已结束，检查是否存在零字节分卷 |
| 谱线提示频率轴变化 | 检查各积分行的 `CRPIX3`、`CRVAL3`、`CDELT3`。可用单独绘图的 `--row N` 查看指定行 |
| 连续谱没有有效数据 | 检查 `row_count`，确认 `TIME` 和 `DATA` 中存在同时为有限值的样本 |
