# 显控脚本调用指南

在显控节点执行以下 SSH 命令。把示例中的 `scan001` 换成本次观测的 `Observation_ID`。脚本在 STORAGE（`192.168.10.19`）运行，结果也保存在该服务器。

**常用入口**　[调用脚本](#导出一次观测) · [解析清单](#解析返回结果) · [基带 JSON](#基带模式) · [谱线 JSON](#谱线模式) · [连续谱 JSON](#连续谱模式) · [故障定位](#故障定位)

## 导出一次观测

| 观测模式 | 何时开始 | 从哪一步开始 |
| --- | --- | --- |
| 基带 | 所有 GPU 节点已停止录制并关闭文件 | [先汇总](#汇总基带数据)，成功后导出 |
| 基带（已汇总）、谱线、连续谱 | STORAGE 上的文件已写完 | [直接导出](#导出观测结果) |

### 汇总基带数据

**仅基带需要。** 同一观测一次只运行一个汇总任务。

> **默认会删除 GPU 源文件。** 每个文件传输成功后，脚本就会删除对应的源文件。要保留源文件和目录，请在下方命令中将 `--observation-id` 换成 `--keep-source --observation-id`。

```sh
ssh -o BatchMode=yes root@192.168.10.19 \
  '/opt/Spectral_line_tools/transfer_baseband.sh --observation-id scan001'
```

汇总脚本输出传输日志。退出码为 `0` 时继续导出。若失败，先查看[汇总范围与重试](#汇总范围与重试)。

### 导出观测结果

三种模式都用 `manager` 账号执行同一条命令。脚本按文件类型识别模式，无需传入模式编号。

```sh
ssh -o BatchMode=yes manager@192.168.10.19 \
  '/usr/bin/python3 /opt/Spectral_line_tools/export_observation.py --observation-id scan001'
```

**成功后读取标准输出中的 JSON。** 同一份清单保存在 `/data/scan001/plots/manifest.json`。若退出码非零，读取标准错误并[排查故障](#故障定位)，避免误用上次的清单。

**读取旧版基带数据**  新录制的 VDIF 默认按偏移二进制解码。对旧版 7mm 写出的 I,Q 补码文件，在导出命令末尾加 `--legacy-7mm`，例如 `--observation-id scan001 --legacy-7mm`。该选项也会按旧规则识别补零帧。正常帧头无法区分这两种编码，同一次导出请使用同一版本录制的数据。

### 结果访问权限

新建观测目录、`plots/` 和 STORAGE 上的 `logs/` 默认使用 `755`，原始数据、图片、JSON 和汇总日志默认使用 `644`。普通用户可以查看这些文件。Recorder 和基带汇总脚本以 root 运行时，会将 `plots/` 交给已有的 `manager` 账号，显控可在此更新图片和 JSON。上级目录也需允许用户进入。

### 指定数据目录

所有 Python 脚本都支持 `--storage-root`，默认值为 `/data`。填写**观测编号的上一级目录**，脚本会自动拼接观测编号。该参数仅对本次调用生效，不改变录制路径。

例如，原始文件为 `/observations/scan001/tp.fits`，使用以下命令。

```sh
ssh -o BatchMode=yes manager@192.168.10.19 \
  '/usr/bin/python3 /opt/Spectral_line_tools/export_observation.py --storage-root /observations --observation-id scan001'
```

此时清单位于 `/observations/scan001/plots/manifest.json`。基带汇总脚本使用位置参数指定目标根目录，见[仅汇总指定来源](#仅汇总指定来源)。

## 解析返回结果

拼接 SSH 命令前，校验观测编号长度为 1–64 个字符，只允许 ASCII 字母、数字、点、下划线和连字符，排除 `.` 和 `..`。分别接收标准输出和标准错误，按退出码判断调用结果。

| 调用入口 | 标准输出 | 读取方式 |
| --- | --- | --- |
| `transfer_baseband.sh` | 传输日志 | 显示进度，以退出码判断是否完成 |
| `export_observation.py` | 一个 JSON 对象 | 遍历 `results`，每条记录包含原始文件、图片和文件头 JSON 的路径 |
| `dump_*.py` | 每个原始文件一行 JSON | 逐行解析，按 `file` 识别来源 |
| 单独绘图的 `plot_*.py` | 一个 JSON 对象 | 读取 `observation_id` 和 `plots` |

### 怎样读取统一导出的清单

标准输出与 `plots/manifest.json` 内容相同。`observation_id` 是字符串，`results` 是数组。**每条记录对应一个原始文件、一张图和一个文件头 JSON。** 遍历 `results` 即可，旧版的四个并行数组已移除。

| 字段 | 类型 | 显控用途 |
| --- | --- | --- |
| `source` | 字符串 | 定位原始文件，保留 `GPU0/` 等来源目录 |
| `image` | 字符串 | 加载 PNG 图片 |
| `header_file` | 字符串 | 读取文件头 JSON，核对其中的 `file` 是否与 `source` 一致 |

三个路径都相对于 **STORAGE 上的观测目录**。例如 `image` 为 `plots/tp.png`，完整路径为 `/data/scan001/plots/tp.png`。

**图片说明另存一份 JSON。** 取 `image` 的文件名，将 `.png` 换为 `.json`，到观测目录的 `plots/` 下读取。以连续谱为例，`plots/tp.json` 描述图片坐标和模式，`plots/tp.fits.json` 保存原始文件头。

脚本最后更新清单。请读取本次成功返回的记录，或使用 `plots/manifest.json`，避免混入历史文件。

## 三种观测模式的 JSON

| 配置 `observation_mode` | 原始文件 | 图片说明 `mode` | 图片说明 `type` | 绘图范围 |
| --- | --- | --- | --- | --- |
| 0 | [基带 VDIF](#基带模式) | `baseband` | 4 | 每路极化首卷的首帧 |
| 1 | [谱线 SDFITS](#谱线模式) | `spectrum` | 5 | 每个文件的全部积分行 |
| 2 | [连续谱 FITS](#连续谱模式) | `continuum` | 6 | 时间和功率均有效的积分行 |

以下示例取自测试数据，每种模式展示一条清单记录及对应的两个 JSON 文件。实际观测可有多条记录。FITS 示例仅节选主头和表头关键字，通道数、行数和频率等数值以实际文件为准。

### 基带模式

汇总会传输全部分卷。统一导出只处理 `0000`（旧命名 `part0000`），用首帧的 4096 个复采样点计算频谱。查看其他分卷请[单独读取文件头](#单独读取文件头)。

**清单 `plots/manifest.json`**

```json
{
  "observation_id": "scan001",
  "results": [
    {
      "source": "GPU0/29984-30240MHz_sb00_A_X_0000.vdif",
      "image": "plots/29984-30240MHz_sb00_A_X_0000.png",
      "header_file": "plots/29984-30240MHz_sb00_A_X_0000.vdif.json"
    }
  ]
}
```

**图片说明 `plots/29984-30240MHz_sb00_A_X_0000.json`**

```json
{
  "subband": "sb00",
  "beam": "A",
  "polarization": "X",
  "start_mhz": 29984,
  "end_mhz": 30240,
  "x_unit": "MHz",
  "type": 4,
  "mode": "baseband",
  "volume": "0000",
  "frame_index": 0,
  "frequency_reference": "baseband center",
  "y_unit": "dBFS",
  "observation_id": "scan001",
  "source": "GPU0/29984-30240MHz_sb00_A_X_0000.vdif",
  "image": "plots/29984-30240MHz_sb00_A_X_0000.png"
}
```

`volume` 是保留前导零的字符串，`frame_index` 从 0 开始。横轴为相对子带中心的频偏（MHz），纵轴为功率（dBFS）。

**文件头 `plots/29984-30240MHz_sb00_A_X_0000.vdif.json`**

```json
{
  "offset_bytes": 0,
  "invalid": false,
  "legacy": false,
  "seconds_from_epoch": 42,
  "reference_epoch": 0,
  "frame_number": 8,
  "version": 0,
  "log2_channels": 0,
  "frame_bytes": 8224,
  "station_id": 0,
  "thread_id": 0,
  "bits_per_sample": 8,
  "complex_data": true,
  "edv": 0,
  "file": "GPU0/29984-30240MHz_sb00_A_X_0000.vdif"
}
```

`reference_epoch`、`seconds_from_epoch` 和 `frame_number` 分别表示参考历元、历元起算的秒计数和秒内帧号。`frame_bytes` 包含帧头，`offset_bytes` 是帧在文件内的字节偏移。

### 谱线模式

每个 `.sdfits` 文件生成一张图。各积分行的频率轴必须一致，脚本按通道分别累加 XX 和 YY，包含不同 CAL 状态。

**清单 `plots/manifest.json`**

```json
{
  "observation_id": "scan001",
  "results": [
    {
      "source": "29984-30240MHz_sb00_A_w0.sdfits",
      "image": "plots/29984-30240MHz_sb00_A_w0.png",
      "header_file": "plots/29984-30240MHz_sb00_A_w0.sdfits.json"
    }
  ]
}
```

**图片说明 `plots/29984-30240MHz_sb00_A_w0.json`**

```json
{
  "subband": "sb00",
  "beam": "A",
  "window": "w0",
  "start_mhz": 29984,
  "end_mhz": 30240,
  "x_unit": "MHz",
  "type": 5,
  "mode": "spectrum",
  "polarizations": [
    "XX",
    "YY"
  ],
  "integration": "sum_all_rows",
  "y_unit": "a.u.",
  "observation_id": "scan001",
  "source": "29984-30240MHz_sb00_A_w0.sdfits",
  "image": "plots/29984-30240MHz_sb00_A_w0.png"
}
```

`integration` 为 `sum_all_rows`，横轴为通道中心频率（MHz），纵轴为功率（a.u.）。`start_mhz` 和 `end_mhz` 取自文件名。

**文件头 `plots/29984-30240MHz_sb00_A_w0.sdfits.json`（节选）**

```json
{
  "primary_header": {
    "SIMPLE": true
  },
  "table_header": {
    "NAXIS2": 2,
    "EXTNAME": "SINGLE DISH",
    "NCHAN": 2,
    "NSUBBAND": 1,
    "NPOL": 2
  },
  "row_count": 2,
  "row_index": 0,
  "row_metadata": {
    "CRPIX3": 1,
    "CRVAL3": 29984000000,
    "CDELT3": 1000000
  },
  "file": "29984-30240MHz_sb00_A_w0.sdfits"
}
```

`row_index: 0` 只表示文件头展示第 0 行的元数据，绘图仍使用全部积分行。`CRPIX3`、`CRVAL3` 和 `CDELT3` 分别为参考像素、参考频率和通道频率步长。

### 连续谱模式

优先读取 `tp.fits`。该文件缺失时，统一导出会处理观测目录下的每个 `continuum_*.fits`。

**清单 `plots/manifest.json`**

```json
{
  "observation_id": "scan001",
  "results": [
    {
      "source": "tp.fits",
      "image": "plots/tp.png",
      "header_file": "plots/tp.fits.json"
    }
  ]
}
```

**图片说明 `plots/tp.json`**

```json
{
  "type": 6,
  "mode": "continuum",
  "x_unit": "UTC",
  "y_unit": "instrument units",
  "observation_id": "scan001",
  "source": "tp.fits",
  "image": "plots/tp.png"
}
```

横轴为积分起始时刻（UTC），纵轴为累计总功率（仪器单位）。CAL ON/OFF 合并显示。

**文件头 `plots/tp.fits.json`（节选）**

```json
{
  "primary_header": {
    "SIMPLE": true
  },
  "table_header": {
    "NAXIS2": 2,
    "EXTNAME": "CONTINUUM"
  },
  "row_count": 2,
  "row_index": 0,
  "row_metadata": {
    "TIME": 60000
  },
  "file": "tp.fits"
}
```

连续谱的 `TIME` 为积分起点（UTC，MJD），`CAL_ON` 为噪声源状态（0 关、1 开）。新版主头的 `INTTIME` 为窗口长度，行内的 `EXPOSURE` 为该状态的有效曝光，单位均为秒。旧文件的 `INTTIME` 可能记录首行曝光，按原值返回。同一窗口的两种状态可能各占一行，`row_count` 不一定等于积分窗口数。

### FITS 文件头通用字段

| 字段 | 含义 |
| --- | --- |
| `primary_header` | 主文件头，旧文件缺少的关键字保持缺省 |
| `table_header` | 谱线为 `SINGLE DISH` 表头，连续谱为 `CONTINUUM` 表头 |
| `row_count` | 表的总行数，取自 `NAXIS2` |
| `row_index` | 从 0 开始的行号，空表为 `null` |
| `row_metadata` | 所选行的元数据，省略 `DATA`，空表为 `null` |

### 文件名中的标识

统一导出的图片和 JSON 文件名不带 GPU 目录前缀。基带和谱线图片说明中的频段、子带和波束均取自文件名。

- `sb00`–`sb31` 表示子带，`A`、`B` 表示波束，`X`、`Y` 表示极化，`w0`–`w3` 表示谱线窗口。
- 旧基带文件中的 `AX` 和 `part0000` 等写法原样保留。

## 其他操作

[单独读取文件头](#单独读取文件头) · [单独绘图](#单独绘图) · [仅汇总指定来源](#仅汇总指定来源) · [汇总范围与重试](#汇总范围与重试)

### 单独读取文件头

仅需要文件头、指定帧数或指定积分行时使用。以下命令均按**每个原始文件一行 JSON** 返回，并写入观测目录下的 `plots/<原始文件名>.json`。

**同名文件头会被覆盖。** 使用 `--row` 或 `--count` 后，清单中的 `header_file` 指向最新导出的内容。图片、图片说明和清单保持不变。重新运行统一导出可恢复清单中各文件的默认文件头。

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
- 直接指定单个文件时，用文件路径替换 `--observation-id scan001`。输出位于该文件所在目录下的 `plots/`。
- 从旧版 `dump_spectrum_header.py` 迁移时，改用 `dump_sdfits_header.py` 并逐行解析，取消对外层 `files` 数组的读取。

### 单独绘图

只生成某类图片或查看指定谱线积分行时使用。成功后返回一个 JSON 对象，例如 `{"observation_id":"scan001","plots":["tp.png"]}`。这些命令不更新 `plots/manifest.json`。

下表列出观测根目录可写时的路径。根目录不可写时，独立绘图改用 `plots/baseband_plots/`、`plots/spectrum_plots/` 和 `plots/continuum_plots/`，以返回的 `plots` 数组为准。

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

### 清点与冲突

只传输清点时列出的文件。缺失的源目录会跳过，所有源目录均缺失、SSH 失败或权限不足时返回非零退出码。同一节点两块盘有相同相对路径，或零字节源文件与非空目标文件同名时，脚本停止并报告冲突。

### 空目录与空文件

默认清理已空的源目录，保留含其他文件的目录。空观测目录不在 STORAGE 创建节点目录。零字节 VDIF 和观测目录内的空子目录仍会迁移。零字节文件没有可读取的帧头，导出前需核对录制情况。

### 失败重试

修正报错后重新执行原命令。默认模式下，传输成功的文件可能已从 GPU 删除。仍在源端的文件会从头传输，即使目标文件大小和修改时间相同。脚本保留 rsync 传输校验，跳过整批传输前的校验和计算。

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
