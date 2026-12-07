# 显控脚本使用说明

以下命令均在显控节点发起，通过 SSH 连接存储服务器 STORAGE
（`manager@192.168.10.19`）。命令中的输入数据路径是 STORAGE 上的路径。
四项功能均接受 `--observation-id`，其值与录制时使用的 `Observation_ID` 一致。
脚本统一位于 STORAGE 的 `/opt/Spectral_line_tools/`。
Python 脚本默认在 `/data` 查找观测目录，
也可用 `--storage-root` 指定其他根目录。

| 功能 | 执行位置 | 显控读取的结果 |
| --- | --- | --- |
| 汇总基带文件 | SSH 到存储服务器执行 | 退出码和传输日志 |
| 读取谱线头信息 | SSH 到存储服务器执行 | 标准输出中的一个 JSON 对象 |
| 读取基带帧头 | SSH 到存储服务器执行 | 标准输出中每帧一行 JSON |
| 绘制总功率时序图 | SSH 到存储服务器执行 | 生成 PNG 后取回显控节点 |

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

## 4. 绘制总功率时序图

~~~sh
ssh -o BatchMode=yes manager@192.168.10.19 \
  '/usr/bin/python3 /opt/Spectral_line_tools/plot_continuum_time.py --observation-id scan001' &&
scp -o BatchMode=yes manager@192.168.10.19:/data/scan001/continuum.png ./scan001-continuum.png
~~~

脚本读取观测目录中的 `tp.fits`，生成同目录的 `continuum.png`。
绘图成功后，`scp` 将其取回显控节点，显控读取本地
`./scan001-continuum.png`。横轴为 UTC 积分开始时刻，纵轴为累计总功率，有效积分以散点显示。
