# 显控脚本调用指南

从显控节点通过 SSH 调用 STORAGE（`192.168.10.19`）上的脚本。下文使用观测编号 `scan001`，调用时替换为实际的 `Observation_ID`。文件路径均指 STORAGE 上的路径。

| 需要完成的操作 | 调用入口 | 成功后读取 |
| --- | --- | --- |
| [生成整次观测的结果图](#统一绘图) | `plot_observation.py` | 一份 JSON 清单，包含图片路径、说明文件路径和原始文件头 |
| [将基带数据汇总到 STORAGE](#汇总基带数据) | `transfer_baseband.sh` | 传输日志和退出码 |
| [读取原始文件头](#读取原始文件头) | `dump_vdif_header.py`、`dump_sdfits_header.py`、`dump_continuum_header.py` | 每个原始文件一行 JSON |
| [单独绘图或选择谱线积分行](#单独绘图) | `plot_baseband_result.py`、`plot_spectrum_result.py`、`plot_continuum_time.py` | 一份 JSON 图片路径列表 |
| [处理调用失败](#返回值与故障定位) | 所有入口 | 退出码和标准错误 |

**基带观测**须先完成数据汇总，再读取帧头或绘图。**谱线和连续谱观测**使用 Recorder 已写入 STORAGE 的文件，可直接查询或绘图。

## 指定数据目录（`--storage-root`）

按观测编号绘图或读取文件头时，所有 Python 入口都按 `<storage-root>/<observation-id>/` 定位原始文件。
**`--storage-root` 填写观测编号的上一级目录。** 脚本会自动拼接观测编号。

| 调用参数 | STORAGE 上的观测目录 | 图片目录 | JSON 目录 |
| --- | --- | --- | --- |
| `--observation-id scan001` | `/data/scan001/` | `/data/scan001/plots/` | `/data/scan001/json/` |
| `--storage-root /observations --observation-id scan001` | `/observations/scan001/` | `/observations/scan001/plots/` | `/observations/scan001/json/` |

例如，原始文件为 `/observations/scan001/tp.fits`。在显控节点执行以下命令生成结果图。

```sh
ssh -o BatchMode=yes manager@192.168.10.19 \
  '/usr/bin/python3 /opt/Spectral_line_tools/plot_observation.py --storage-root /observations --observation-id scan001'
```

读取同一文件的连续谱头，结果写入 `/observations/scan001/tp.fits.json`。

```sh
ssh -o BatchMode=yes manager@192.168.10.19 \
  '/usr/bin/python3 /opt/Spectral_line_tools/dump_continuum_header.py --storage-root /observations --observation-id scan001'
```

该参数只对本次调用生效，不修改录制路径。基带汇总脚本 `transfer_baseband.sh` 使用位置参数指定目标根目录，见[仅汇总指定来源](#仅汇总指定来源)。

## 统一绘图

```sh
ssh -o BatchMode=yes manager@192.168.10.19 \
  '/usr/bin/python3 /opt/Spectral_line_tools/plot_observation.py --observation-id scan001'
```

脚本自动查找本次观测已有的数据，按文件并行绘图。只需有一种可绘制的数据。图片保存在 `plots/`，每张图的说明文件和汇总清单保存在同级的 `json/`。旧版留在 `plots/` 下的 JSON 不会自动迁移或更新。

### 读取清单并显示图片

命令成功时，标准输出与 `json/manifest.json` 内容一致。显控可直接读取 `headers`，无需再次调用读头脚本。以下基带示例仅展示部分帧头字段。

```json
{
  "observation_id": "scan001",
  "plots": ["plots/29984-30240MHz_sb00_A_X_0000.png"],
  "metadata": ["json/29984-30240MHz_sb00_A_X_0000.json"],
  "headers": [{
    "file": "GPU0/29984-30240MHz_sb00_A_X_0000.vdif",
    "frame_number": 8,
    "bits_per_sample": 8
  }]
}
```

1. 确认 SSH 退出码为 `0`，将标准输出解析为一个 JSON 对象。
2. 三个数组等长。按相同下标读取图片路径 `plots[i]`、说明文件路径 `metadata[i]` 和原始文件头对象 `headers[i]`。`headers[i].file` 是原始文件的相对路径。
3. 将相对路径拼接到观测目录。例如上图位于 `/data/scan001/plots/29984-30240MHz_sb00_A_X_0000.png`。

文件头字段与[读取原始文件头](#读取原始文件头)的默认输出一致。基带只返回参与绘图的 0000 分卷首帧头。谱线和连续谱返回主头、表头、总行数和第 0 行元数据，不含 `DATA`。第 0 行仅用于展示元数据，绘图仍使用下表所列的数据范围。

每次生成时最后更新清单。**只显示本次成功返回的清单中的图片**，目录中可能留有之前生成的文件。

### 图片命名和数据范围

| 类型 | 图片名示例 | 每张图包含的数据 |
| --- | --- | --- |
| 4 · 基带 | `29984-30240MHz_sb00_A_X_0000.png` | 一个极化的 0000 分卷首帧，4096 点 FFT |
| 5 · 谱线 | `29984-30240MHz_sb00_A_w0.png` | 一个 SDFITS 文件中所有积分行的 XX、YY 分通道累加值，包含不同 CAL 状态 |
| 6 · 连续谱 | `tp.png` | 所有有效积分的 UTC 起始时刻与总功率，CAL ON/OFF 在同一组散点中显示 |

**图片沿用原始结果文件的完整主名，仅将扩展名替换为 `.png`。** 图片说明文件使用同一主名和 `.json` 扩展名。新录制的基带文件使用 `A_X` 等分隔写法，旧文件中的 `AX`、`part0000` 原样保留。

文件名中 `sb00`–`sb31` 为子带，`A`、`B` 为波束，`X`、`Y` 为极化，`w0`–`w3` 为谱线窗口。

### 单张图片的说明文件

以下内容对应上例中的 `metadata[0]`。其中 `header` 与清单中的 `headers[0]` 相同，示例仅展示部分帧头字段。

```json
{
  "observation_id": "scan001",
  "source": "GPU0/29984-30240MHz_sb00_A_X_0000.vdif",
  "header": {
    "file": "GPU0/29984-30240MHz_sb00_A_X_0000.vdif",
    "frame_number": 8,
    "bits_per_sample": 8
  },
  "image": "plots/29984-30240MHz_sb00_A_X_0000.png",
  "type": 4,
  "mode": "baseband",
  "start_mhz": 29984.0,
  "end_mhz": 30240.0,
  "subband": "sb00",
  "beam": "A",
  "polarization": "X",
  "volume": "0000",
  "frame_index": 0,
  "frequency_reference": "baseband center",
  "x_unit": "MHz",
  "y_unit": "dBFS"
}
```

| 适用范围 | 字段与含义 |
| --- | --- |
| 全部图片 | `observation_id`、`source`、`image` 标识观测、原文件和图片。两个路径都相对于观测目录。 |
| 全部图片 | `type` 为类型编号，`mode` 为 `baseband`、`spectrum` 或 `continuum`，`x_unit` 和 `y_unit` 为坐标单位。 |
| 基带、谱线 | `start_mhz`、`end_mhz`、`subband`、`beam` 取自文件名。基带横轴显示相对中心的频偏，谱线横轴显示通道中心频率。 |
| 仅基带 | `polarization` 为极化，`volume` 为分卷字符串，`frame_index` 为从 0 开始的帧索引，`frequency_reference` 为频率参考点。 |
| 仅谱线 | `window` 为窗口编号，`polarizations` 为 `["XX", "YY"]`，`integration` 为 `sum_all_rows`。 |

## 汇总基带数据

**请在录制结束、各节点关闭文件后执行。默认每传完一个文件就删除 GPU 上对应的源文件。** 如果要保留源文件和目录，在 `--observation-id` 前加 `--keep-source`。同一观测目录一次只能运行一个汇总任务。

```sh
ssh -o BatchMode=yes root@192.168.10.19 \
  '/opt/Spectral_line_tools/transfer_baseband.sh --observation-id scan001'
```

| 项目 | 默认行为 |
| --- | --- |
| 传输网络 | STORAGE 从 `192.168.101.11` 连接 GPU0–GPU5（`192.168.101.20`–`192.168.101.25`），使用 root 公钥登录，需已核验主机密钥。 |
| 来源 | 每台节点的 `/data/scan001/` 和 `/data1/scan001/`，各节点使用同一个观测编号。 |
| 去向 | 两块盘的数据合并到 `/data/scan001/<节点标签>/`，例如 `/data/scan001/GPU0/`。 |
| 并发 | 每个源目录默认 2 路 SSH，六台双盘最多 24 路。可在 STORAGE 设置 `BASEBAND_STREAMS_PER_DISK` 为 1–4。按文件大小分配任务，单文件只走一路。 |
| 进度 | 日志列出各目录文件数、每个文件的路径和大小。各路分别显示进度，`Aggregate transfer` 汇总总大小、传输耗时和平均总速率，不含清点和目录清理。 |

### 清点、删除和重试

- **清点**：仅处理清点时列出的文件。缺失目录会跳过，所有来源目录均缺失、SSH 失败或权限不足时返回非零退出码。
- **空目录和空文件**：默认删除空的源观测目录，STORAGE 不为它创建节点目录。零字节 VDIF 文件和观测目录内的空子目录仍会迁移。
- **防止覆盖**：同一节点两块盘出现相同相对路径，或零字节源文件与目标非空文件同名时，脚本报告冲突并停止。
- **传输**：保留 rsync 内置传输校验，跳过传输前的整批校验和计算。全部成功后逐层清理已空的源目录，保留含其他文件的目录。
- **重试**：可重新执行原命令。已成功迁移的源文件可能已删除。仍在源端的文件会从头传输，即使目标文件大小和修改时间相同。

### 仅汇总指定来源

以下示例只汇总 GPU0 的两块盘。同一 SSH 地址可共用节点标签。要保留源文件，将 `--keep-source` 放在存储根目录 `/data` 之前。

```sh
ssh -o BatchMode=yes root@192.168.10.19 \
  "RSYNC_RSH='ssh -o BatchMode=yes -b 192.168.101.11' \
   /opt/Spectral_line_tools/transfer_baseband.sh /data scan001 \
   GPU0=root@192.168.101.20:/data/scan001 \
   GPU0=root@192.168.101.20:/data1/scan001"
```

## 读取原始文件头

三个脚本均按**每个原始文件一行 JSON** 输出，同时在原文件旁更新同名的 `.json` 文件。显控应逐行解析标准输出。字段 `file` 是原文件相对于观测目录的路径。

| 入口 | 按观测编号查找 | 默认读取 | 生成文件示例 |
| --- | --- | --- | --- |
| `dump_vdif_header.py` | 递归查找所有 `.vdif` 分卷 | 每卷首帧 | `GPU0/29984-30240MHz_sb00_A_X_0001.vdif.json` |
| `dump_sdfits_header.py` | 递归查找所有 `.sdfits` | 每个文件的主头、表头和第 0 行元数据 | `29984-30240MHz_sb00_A_w0.sdfits.json` |
| `dump_continuum_header.py` | 观测目录下的 `tp.fits` | 主头、表头和第 0 行元数据 | `tp.fits.json` |

以连续谱为例，统一绘图将文件头写入 `json/tp.json` 和 `json/manifest.json`。单独运行读头脚本才会在原始文件旁生成 `tp.fits.json`。

### 基带帧头

```sh
ssh -o BatchMode=yes manager@192.168.10.19 \
  '/usr/bin/python3 /opt/Spectral_line_tools/dump_vdif_header.py --observation-id scan001'
```

读取帧头覆盖所有分卷，绘图只使用首卷。默认直接返回首帧字段，包括字节偏移 `offset_bytes`、帧号 `frame_number`、线程号 `thread_id` 和量化位数 `bits_per_sample`。使用 `--count N` 且 N 大于 1 时，每个文件仍只返回一行 JSON，其中 `frames` 数组最多包含 N 帧。

### 谱线文件头

```sh
ssh -o BatchMode=yes manager@192.168.10.19 \
  '/usr/bin/python3 /opt/Spectral_line_tools/dump_sdfits_header.py --observation-id scan001'
```

旧入口 `dump_spectrum_header.py` 仍返回含 `files` 数组的对象。按文件逐行解析时使用上面的新入口。

### 连续谱文件头

```sh
ssh -o BatchMode=yes manager@192.168.10.19 \
  '/usr/bin/python3 /opt/Spectral_line_tools/dump_continuum_header.py --observation-id scan001'
```

要判断连续谱是否持续写入，可间隔调用并比较 `row_count`。同一积分窗口的 CAL ON 和 CAL OFF 可能各占一行，因此行数不一定等于窗口数。

### FITS 返回字段

两个 FITS 入口默认读取第 0 行，可追加 `--row N` 选择从 0 开始的行号。脚本对每个匹配文件使用同一行号，任一文件行号越界都会报错。空表允许查询第 0 行。

| 字段 | 含义 |
| --- | --- |
| `primary_header` | 主文件头。旧文件缺少的关键字保持缺省。 |
| `table_header` | 谱线为 `SINGLE DISH` 表头，连续谱为 `CONTINUUM` 表头。 |
| `row_count` | 当前表的总行数，取自 `NAXIS2`。 |
| `row_index` | 所选行号，空表为 `null`。 |
| `row_metadata` | 所选行的元数据，省略 `DATA`。空表为 `null`。 |

连续谱的 `TIME` 为 UTC 积分起点（MJD），`CAL_ON` 为噪声源状态（0 关、1 开）。新版主头的 `INTTIME` 为窗口长度，行内的 `EXPOSURE` 为该状态的有效曝光，单位均为秒。旧文件的 `INTTIME` 可能记录首行曝光，脚本按原值返回。

## 单独绘图

只需某类图片或指定谱线积分行时，可使用以下命令。它们沿用各自的输出目录，不更新 `json/manifest.json`。成功时返回一个 JSON 对象，例如 `{"observation_id":"scan001","plots":["tp.png"]}`。

| 入口 | 相对于观测目录的输出示例 | 坐标 |
| --- | --- | --- |
| `plot_baseband_result.py` | `baseband_plots/GPU0/29984-30240MHz_sb00_A_X_0000.png` | 基带频偏（MHz）与每个 FFT 频点的功率（dBFS） |
| `plot_spectrum_result.py` | `spectrum_plots/29984-30240MHz_sb00_A_w0.png` | 通道中心频率（MHz）与 XX、YY 功率（a.u.） |
| `plot_continuum_time.py` | `tp.png` | UTC 积分起始时刻与累计总功率（仪器单位） |

### 基带首帧频谱

```sh
ssh -o BatchMode=yes manager@192.168.10.19 \
  '/usr/bin/python3 /opt/Spectral_line_tools/plot_baseband_result.py --observation-id scan001'
```

保留来源目录和原文件主名。支持 `_0000.vdif` 和旧命名 `_part0000.vdif`。缺少首卷时跳过该路，不使用后续分卷替代。首帧无效或截断时会报错。

### 谱线频谱

```sh
ssh -o BatchMode=yes manager@192.168.10.19 \
  '/usr/bin/python3 /opt/Spectral_line_tools/plot_spectrum_result.py --observation-id scan001'
```

默认累加全部积分行，要求频率轴一致。仅查看第一行时，在远程命令的引号内追加 `--row 0`。单行图片写入 `spectrum_plots/row0/`，保留原文件主名，避免覆盖全积分图。谱线和基带均按文件并行，进程数取决于可用 CPU 和文件数量。

### 连续谱总功率时序

```sh
ssh -o BatchMode=yes manager@192.168.10.19 \
  '/usr/bin/python3 /opt/Spectral_line_tools/plot_continuum_time.py --observation-id scan001'
```

优先读取 `tp.fits`。缺少该文件时，单独绘图要求观测目录下只有一个旧版 `continuum_*.fits`，统一绘图会逐个绘制旧版文件。例如 `continuum_01.fits` 在单独绘图时生成同目录的 `continuum_01.png`，在统一绘图时生成 `plots/continuum_01.png`。

## 返回值与故障定位

显控拼接 SSH 命令前应校验参数。观测编号限 1–64 个 ASCII 字母、数字、点、下划线和连字符，不能为 `.` 或 `..`。

| 现象 | 处理方法 |
| --- | --- |
| 退出码为 `0` | 按入口读取传输日志、单个 JSON 对象或逐行 JSON。 |
| 退出码为 `255` | 优先检查显控到 STORAGE 的 SSH 连接、账号和认证。 |
| 其他非零退出码 | 查看标准错误。批量操作可能已生成部分文件，勿将已有输出作为本次成功结果。 |
| 统一绘图提示 `duplicate` | 检查报错列出的两个来源。统一绘图不保留 GPU 子目录，重名时会停止。 |
| 统一绘图提示 `unrecognized result filename` | 检查频段、子带、波束、极化或窗口字段是否符合命名规则。 |
| 找不到可绘制的数据 | 核对观测编号与根目录。基带还需确认已汇总且有 0000 分卷，连续谱需确认有有效数据行。 |
