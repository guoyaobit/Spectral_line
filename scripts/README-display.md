# 显控脚本使用说明

请在项目根目录执行以下命令。Python 依赖见 `scripts/requirements.txt`。

在 Ansible 清单的 `spectral_line_storage_servers` 组中添加存储服务器。
可用 `ansible-playbook -i ansible/inventory.yml ansible/deploy.yml --tags storage`
单独部署存储端。部署后可以直接运行 `/opt/Spectral_line_tools/transfer_baseband.sh`，
传参方式与下方示例相同。存储端运行账号需能通过 SSH 登录各 GPU 节点。

```sh
# 在存储服务器上运行，每个来源指定实际的观测目录
bash scripts/transfer_baseband.sh /data/baseband scan001 \
  GPU0=manager@GPU0:/data/scan001 \
  GPU1=manager@GPU1:/data/scan001 \
  GPU1_disk2=manager@GPU1:/data1/scan001
python scripts/dump_spectrum_header.py spectrum.sdfits --row 0
python scripts/dump_vdif_header.py capture.vdif --count 10
python scripts/plot_continuum_time.py continuum_ON.fits continuum.png
```

- **汇总基带数据**（`transfer_baseband.sh`）。在存储服务器运行，所有参与服务器均需安装 rsync，存储服务器需能通过 SSH 登录各节点。请先创建存储根目录，待所有节点完成录制后再传输。脚本逐个复制各来源的 `.vdif` 文件，保留源文件，结果保存到 `存储根目录/观测编号/来源标签/`。同一节点用多块盘时，可给每块盘使用不同的标签。单个来源无法访问、没有 VDIF 文件或传输失败时，仍会处理其他来源，最终返回非零退出码。显控应将观测所需的全部来源列入命令。使用相同参数重跑可续传。
- **读取谱线结果头信息**（`dump_spectrum_header.py`）。直接读取 Recorder 保存的 `.sdfits`，以 JSON 输出主文件头、`SINGLE DISH` 表头及指定积分行的观测元数据。行号从 0 开始，默认读取第一条积分记录。输出省略 `DATA` 谱数组。
- **读取基带帧头**（`dump_vdif_header.py`）。读取当前录制程序使用的 32 字节 VDIF 帧头，每帧输出一行 JSON。默认读取第一帧，可用 `--count` 指定读取帧数。
- **绘制总功率时序图**（`plot_continuum_time.py`）。读取 Recorder 连续谱 FITS 中的 `CONTINUUM` 表，以 UTC 积分开始时刻（`TIME`）为横轴、累计总功率（`DATA`）为纵轴，按噪声源状态分别显示 CAL ON 和 CAL OFF 数据点。散点之间不连线，保留缺测间隔。脚本直接保存 PNG，适合无桌面的服务器环境。
