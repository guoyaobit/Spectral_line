# 处理结果数据格式

本文说明 `observation_mode: 1`（谱线）和 `observation_mode: 2`（连续谱）
产生的网络数据格式。基带模式（`observation_mode: 0`）不使用此格式，而是直接写入
VDIF 帧文件。

## 传输方式和消息边界

处理程序使用 ZeroMQ `PUSH` socket，经 TCP 向 `Storage_node_ip` 和各子带配置的
`port` 发送结果。每个 ZeroMQ message 都是一个完整、独立的“子带－波束－窗口－
积分周期”结果，不进行应用层分片：

```text
+---------------------------+----------------------+----------------------+
| transport header (24 B)   | spectrum_header      | payload              |
| version 2                 | 103 B, version 3     | mode-dependent       |
+---------------------------+----------------------+----------------------+
offset 0                    offset 24              offset 127
```

TCP/ZeroMQ 端口只负责建立连接，不表示子带编号、波束或窗口。多个子带可以共用端口，
Recorder 必须从消息头识别数据身份。当前发送端采用非阻塞发送；Writer 未运行、连接尚未
建立或 ZeroMQ 队列已满时，会整条丢弃该结果，不会阻塞 GPU 处理。因此，TCP 连接内的
字节传输可靠，但本协议不是离线缓存或持久消息队列。

GPU 到发送线程的结果环形队列满时，处理端记录日志并丢弃本次完整积分，
不修改仍被发送线程占用的槽位。丢弃发生在网络发送尝试之前，因此不能仅凭
网络 sequence 缺口统计这部分损失，还需查看处理端的丢弃日志。

谱线处理端使用两套 raw 输入和 FFT 输出缓冲区，让下一块上传与上一块计算重叠。
raw 复用等待转换完成，FFT 输出复用等待对应积分完成；同一路转换、PFB 和 FFT
按流顺序执行，保护共享 PFB 历史环。主机接收批次上传完成后才允许取下一批，
积分结果回传完成后才发布结果槽位。移频合入积分读取索引，通道排列保持不变。
每个子带新增显存为 `20 × Nfft` 字节（65536 点时约 1.25 MiB）。

三种模式均按 VDIF 帧位置补零。8 位偏移二进制的零电平为 `0x80`。
基带模式补写带无效标记的 VDIF 帧。谱线在 PFB 前仅填充缺失的极化和帧，
保留已收到的采样。接收端补出的整批空帧也按零输入处理。队列满导致整批未入队时，
仍按时间中断处理，不在接收线程回填已丢弃的批次。

谱线校准模式逐帧检查两路输入。单极化缺帧时使用另一极化同一帧的噪声源状态，
双极化同时缺帧时状态未知。只有全部帧均为相同 ON 或 OFF 状态的块才进入状态连续性判断；
切换、未知状态或两路不一致后，需重新积满四个同状态块，才接受 PFB 输出。
这部分剔除会减少有效曝光，ON/OFF 在同一窗口内分别累计有效 FFT 块。

所有多字节字段均按当前 x86-64 主机的原生小端序发送，浮点数采用 IEEE-754。
协议没有进行网络字节序转换；非小端接收机必须显式转换。两个结构均按 1 字节对齐，
不得使用编译器默认填充。

## Transport header（24 字节）

| 偏移 | 长度 | 类型 | 字段 | 说明 |
|---:|---:|---|---|---|
| 0 | 4 | `uint32_t` | `magic` | 固定为 `0x534C5A31`（标识 `SLZ1`） |
| 4 | 2 | `uint16_t` | `version` | 当前为 `2` |
| 6 | 2 | `uint16_t` | `server_id` | 发送服务器编号，当前有效范围 `0–7` |
| 8 | 8 | `uint64_t` | `sequence` | 发送进程内单调递增序号 |
| 16 | 4 | `uint32_t` | `message_bytes` | 后续 body 长度，即 `103 + payload_bytes`，不含本头 |
| 20 | 4 | `uint32_t` | `reserved` | 保留，固定为 `0` |

传输版本 2 不计算或校验消息 CRC32C。发送端与 Recorder 必须配套更新；
版本 1 消息不再接受。消息头和 payload 长度检查、数据身份和序号检查保留。
`Observation_ID` 的一次性 CRC32C 编号计算保持不变。

`sequence` 在每次发送尝试时递增，因此序号缺口可能表示 Writer 不可用、发送队列已满
或链路中断时发送端主动丢弃了完整结果。Recorder 按
`(server_id, subband_id, window_id, beam_id)` 分流后检查顺序。

## `spectrum_header`（103 字节，version 3）

| 偏移 | 长度 | 类型 | 字段 | 单位/含义 |
|---:|---:|---|---|---|
| 0 | 4 | `uint32_t` | `magic` | 固定为 `0x534C5231`（标识 `SLR1`） |
| 4 | 2 | `uint16_t` | `version` | 当前为 `3` |
| 6 | 8 | `uint64_t` | `timestamp_ns` | 固定积分窗口中心，仅谱线补偿 PFB 延迟，UTC Unix ns |
| 14 | 4 | `uint32_t` | `obs_id` | `Observation_ID` 的 CRC32C；手动自动编号时为 `0` |
| 18 | 4 | `uint32_t` | `integration_id` | 该窗口的积分序号，从 `0` 开始递增 |
| 22 | 2 | `uint16_t` | `subband_id` | 全局子带编号 `0–31` |
| 24 | 2 | `uint16_t` | `window_id` | 当前子带内的窗口编号，从 `0` 开始 |
| 26 | 8 | `double` | `subband_start_freq` | 子带起始频率，Hz |
| 34 | 8 | `double` | `subband_end_freq` | 子带截止频率，Hz |
| 42 | 8 | `double` | `start_freq_hz` | payload 第 0 个频率通道的中心频率，Hz |
| 50 | 8 | `double` | `channel_bw_hz` | 相邻频率通道间隔，Hz |
| 58 | 4 | `uint32_t` | `n_channels` | 谱线为窗口通道数，连续谱保留兼容值 65536 |
| 62 | 1 | `uint8_t` | `stokes` | 谱线结果中每通道的浮点数个数，当前为 `4` |
| 63 | 2 | `uint16_t` | `pkt_id` | 兼容字段；完整 ZeroMQ message 固定为 `0` |
| 65 | 2 | `uint16_t` | `total_pkt` | 兼容字段；无应用层分片，固定为 `1` |
| 67 | 4 | `float` | `exposure` | 实际累计的有效积分时长，s；不含空白和其他噪声源状态 |
| 71 | 1 | `uint8_t` | `noise_state` | 噪声源状态：`0=OFF`、`1=ON`、`2=BLANK` |
| 72 | 1 | `uint8_t` | `cal_mode` | `0=普通观测`、`1=噪声源标定观测` |
| 73 | 1 | `uint8_t` | `beam_id` | `0=波束 A`、`1=波束 B` |
| 74 | 1 | `uint8_t` | `reserved2` | 保留，当前为 `0` |
| 75 | 8 | `double` | `ra` | 赤经；当前未配置时为 `0` |
| 83 | 8 | `double` | `dec` | 赤纬；当前未配置时为 `0` |
| 91 | 4 | `uint32_t` | `flags` | 保留标志，当前为 `0` |
| 95 | 8 | `uint64_t` | `integration_start_ns` | 固定积分窗口起始时间，仅谱线补偿 PFB 延迟，UTC Unix ns |

校准模式允许同一状态跨多个周期累计，因此时间跨度可以大于有效曝光。
Recorder 和本地 SDFITS 的 `TIME`、首行 `DATE-OBS/MJD-OBS/STTMJD` 使用显式开始时间，
不得从中心时间减去半个有效曝光反推。v3 与 v2 不兼容，处理端和 Recorder 必须配套更新。

由于采用小端序，在线路上两个 magic 的 4 个原始字节分别为 `31 5a 4c 53` 和
`31 52 4c 53`；接收端应按小端 `uint32_t` 比较上述数值，而不是直接比较 ASCII 字节串。

全局子带编号由处理服务器和本机子带共同确定：

```text
subband_id = ServerID * 4 + local_subband_id / 2
```

每两个相邻的本机配置槽位共享一个全局子带编号，每台服务器最多使用 4 个编号。
各槽位的频率范围和输出窗口独立配置。如果两条启用的相邻槽位声明了相同波束，
后一个槽位会使用另一个输出波束标识，并记录启动警告。
`subband_id` 与 ZeroMQ/TCP 端口号没有换算关系。

时间戳是整个积分周期中心对应的 UTC Unix 纳秒数，来源于 VDIF 包头，已处理 UTC 闰秒。
仅谱线补偿 PFB 群时延。它不是消息到达 Recorder 的系统时间。

## 谱线 payload（`observation_mode: 1`）

payload 长度必须为：

```text
payload_bytes = n_channels * 4 * sizeof(float)
```

数据按频率通道优先连续排列：

```text
channel 0: float4[0], float4[1], float4[2], float4[3]
channel 1: float4[0], float4[1], float4[2], float4[3]
...
```

设同一通道的两个极化复数 FFT 输出为
`X = Xre + j*Xim`、`Y = Yre + j*Yim`，当前四个 `float` 的实际含义为：

| 分量 | 当前累加量 |
|---:|---|
| `float4[0]` | `Xre² + Xim²` |
| `float4[1]` | `Yre² + Yim²` |
| `float4[2]` | `Xre * Yim` |
| `float4[3]` | `Xim * Yre` |

这些值是积分周期内的累加和，当前不会在发送前除以 FFT 次数或做归一化。虽然字段名
`stokes` 当前为 `4`，payload 仍是上表中的四个原始累加量，并非已经换算好的标准
Stokes `I/Q/U/V`。当前没有 `output_type` 配置项；类型 3 的历史计算保持不变。
不得将最后两个分量直接当作标准复交叉相关的实部/虚部来转换 IQUV。

第 `k` 个通道的中心频率和窗口高端边界为：

```text
f_center(k) = start_freq_hz + k * channel_bw_hz
f_last_center = start_freq_hz + (n_channels - 1) * channel_bw_hz
f_high_exclusive = start_freq_hz + n_channels * channel_bw_hz
```

## 连续谱 payload（`observation_mode: 2`）

连续谱 message 的 payload 固定为一个小端 IEEE-754 `float`（4 字节），且当前
`window_id` 固定为 `0`。连续谱跳过 PFB 和 FFT，GPU 每批处理 16 帧，按帧分配积分窗口和 CAL 状态。
每个 I/Q 字节减 128 后，累计两路极化四个分量的平方和。GPU 使用 64 位无符号整数累加，
发送时将累加和转换为单精度浮点数，不除以采样点数或 127²。比较不同曝光时长的结果时，
可将累加和除以有效采样点对数（曝光秒数 × 256000000）得到平均功率。
旧版输出为 FFT 功率累加和，协议不区分这两种标度，所有节点须统一升级。

任一极化缺帧时，该帧不计入功率和曝光。校准模式还排除状态不一致和预测切换
保护区内的帧，按帧起点判定，保护区左闭右开。每个状态的有效曝光为有效帧数乘以
16 微秒。Recorder 对同一窗口、同一状态的各输入仍要求曝光差不超过 1 微秒。

连续谱消息沿用同一个 `spectrum_header`。每个启用子带覆盖完整的 256 MHz，
`window_id` 为 0，`start_freq_hz` 为子带起始频率，`n_channels` 为 65536，
`channel_bw_hz` 为 3906.25。旧版本可能在头中保留谱线窗口参数。
接收端应根据观测模式将连续谱 payload 解释为单个 `float`。

## VDIF 固定积分窗口（谱线和连续谱）

普通和标定模式共用相同时间边界。以 VDIF 参考历元为起点，窗口宽度 T 为
`integration_t` 四舍五入到纳秒，谱线最短一个 FFT 块，连续谱最短一帧。各节点须使用相同的时间基准和窗口配置。
按 FFT 块或连续谱单帧的 VDIF 起始时间分配数据，每个块只进入一个左闭右开窗口。启动预热后等待下一完整窗口。
例如 256 微秒的 FFT 配置 1 秒时，每四个窗口共 15625 块，每窗 3906 或 3907 块。

仅谱线窗口起点和中心补偿 PFB 群时延。CAL_ON、CAL_OFF 使用相同的窗口时间戳，
各自累加并报告 `exposure`（谱线为参与积分的 FFT 块数乘以块时长，包含补零采样）。
空白、无效 PFB 输出不计入曝光。没有有效块的状态不输出，不跨窗补足曝光。
谱线功率为原始累加和，比较不同曝光的结果前应先按曝光归一化。
Recorder 须按窗口起点和噪声源状态分别汇总。升级发送端前请先升级 Recorder。

Recorder 应先按消息头的 `subband_id`、`beam_id`、`timestamp_ns` 等身份字段归集来自
各服务器的独立结果，再执行连续谱组合；不能根据连接端口或消息到达顺序推断子带。

## 接收端校验要求

建议按以下顺序拒绝无效消息：

1. ZeroMQ message 至少为 `24 + 103` 字节，并且总长度等于
   `24 + transport.message_bytes`。
2. transport `magic/version`、`server_id` 正确，`reserved` 为 `0`。
3. spectrum `magic/version` 正确，且 `pkt_id == 0`、`total_pkt == 1`。
4. `subband_id <= 31`、`beam_id <= 1`、`n_channels > 0`，并验证
   `subband_id / 4 == server_id`。
5. 谱线 payload 恰好为 `n_channels * 16` 字节；连续谱 payload 恰好为 4 字节。
6. 用身份字段分流后检查 `sequence`、`integration_id` 和 `timestamp_ns`，不要用端口号
   或到达先后覆盖其他服务器、子带、波束或窗口的数据。

## Python 解码布局示例

下面只展示结构拆包；生产接收程序仍必须执行长度、版本和数据身份校验：

```python
import struct

TRANSPORT = struct.Struct("<IHHQII")
SPECTRUM = struct.Struct("<IHQIIHHddddIBHHfBBBBddIQ")

assert TRANSPORT.size == 24
assert SPECTRUM.size == 103

transport = TRANSPORT.unpack_from(message, 0)
header = SPECTRUM.unpack_from(message, TRANSPORT.size)
payload_offset = TRANSPORT.size + SPECTRUM.size  # 127
```

协议的权威定义位于
[`include/SpectrumTransport.hpp`](../include/SpectrumTransport.hpp) 和
[`include/SpectrumSender.hpp`](../include/SpectrumSender.hpp)。修改字段类型、顺序或
长度时，必须同步升级协议版本并同时更新处理程序与 Recorder；不能只修改一端。
