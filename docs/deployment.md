# Deployment guide

## Local deployment on a compute node

Run from this checkout on Debian or Ubuntu between observations. Stop
any manually started receiver first. Use root or a sudo-capable account.
Deployment targets only this host. No SSH, Ansible inventory or new service
account is required. Existing CUDA and DPDK installations are reused. Missing
toolkits are requested from configured APT repositories. CUDA must support sm_86.

```sh
bash deploy_local.sh
```

Use `bash deploy_local.sh --skip-deps` only when system dependencies and the monitor
virtual environment are already installed.
The script builds and tests before stopping the installed service. It installs
the executable and FITS template under `/opt/Spectral_line`, updates the systemd
unit and leaves the service stopped with the existing boot policy.
Every local deployment, including `--skip-deps`, uses `config.yaml` from the
directory where you run the command. Missing, empty or unreadable files stop
deployment before installation. A changed installed configuration is backed
up as `config.yaml.~1~`, `config.yaml.~2~`, etc. No hostname lookup is used.
Run `git pull --ff-only`
and repeat the command to upgrade. Check the installed configuration and
data mounts before starting the receiver after Recorder is ready.

```sh
sudo systemctl start spectral-line
sudo systemctl status spectral-line --no-pager -l
```

The script installs, enables and restarts the local monitor using the invoking
user and primary group (the original user under sudo, root for direct root
execution). It creates no users or groups. The receiver still runs as root.
Logging policies, Avahi, network settings and kernel tuning are unchanged.

## Scope and assumptions

Before enabling FPGA transmission, wait for one
`FPGA_RX_READY ServerID=0 Observation_ID=20261218141843 RX_queues=16`
message from each participating receiver for the current service invocation.
The values shown are examples. Manual runs without an ID use `manual`.
The marker means both DPDK ports and flow rules are configured and all
enabled RX workers have reached their polling loops. It does not confirm
physical link status or Recorder readiness. Skipped nodes emit no marker.

The original [server/subband allocation workbook](数据分配新.xlsx) is included
unchanged. The static YAML files follow its `服务器角度` sheet:

| Configuration | Server | ETH0 input IPv4 | ETH1 input IPv4 | IF reference (MHz) | Configured RF coverage (MHz) |
|---|---|---|---|---|---|
| GPU0.yaml | server1 | 10.17.16.11 | 10.17.16.12 | 384-1408 | 29984-31008 |
| GPU1.yaml | server2 | 10.17.16.13 | 10.17.16.14 | 1408-2432 | 31008-32032 |
| GPU2.yaml | server3 | 10.17.16.15 | 10.17.16.16 | 2432-3456 | 32032-33056 |
| GPU3.yaml | server4 | 10.17.16.17 | 10.17.16.18 | 3456-4480 | 33056-34080 |
| GPU4.yaml | server5 | 10.17.16.19 | 10.17.16.20 | 384-1408 | 33984-35008 |
| GPU5.yaml | server6 | 10.17.16.21 | 10.17.16.22 | 1408-2432 | 35008-36032 |
| GPU6.yaml | server7 | 10.17.16.23 | 10.17.16.24 | 2432-3456 | 36032-37056 |
| GPU7.yaml | server8 | 10.17.16.25 | 10.17.16.26 | 3456-4480 | 37056-38080 |

The root `config.yaml` defaults to GPU0/server1. Each server has four 256 MHz
frequency bands, each represented by adjacent beam A/B entries. Two input
streams (V/H) feed each entry. The YAML `start_freq`, `end_freq` and window
`center_freq` use the workbook's RF values in Hz. The IF ranges remain input
references only; server1/server5 (and the other corresponding pairs) have
matching IF ranges but different configured RF ranges. Window centers are
the midpoint of their RF start/end frequencies; each bandwidth remains 256 MHz.
The workbook allocates 33984–34080 MHz to both server4 and server5, a 96 MHz
overlap. It is preserved in the supplied YAML; verify this overlap against the
actual receiver allocation before combining adjacent server spectra.

The SDFITS writers in both projects label these frequencies `FREQTYPE=RF`.
Processing nodes must supply RF values; the writers do not apply an LO or
sideband conversion. Confirm that the configured RF mapping and increasing
channel-frequency order match the actual LO and sideband. Do not add the LO
again to already-RF frequency values.

The input addresses document the hardware allocation; these YAML comments do
not configure NIC addresses or DPDK device order. Confirm ETH0/ETH1 correspond
to DPDK port 0/1 on each host. The workbook's UDP ports are fixed input ports,
not `Storage_node_ip` or the independent ZeroMQ/TCP result ports. Receiver
destination IPs, management IPs, GPU assignments and other settings not
specified by the workbook are preserved.

This program is a Linux-only, hardware-coupled receiver. The current code
expects two DPDK-visible NIC ports, eight RX queues per port, CUDA-capable GPUs,
and VDIF UDP input with a 32-byte VDIF header plus an 8192-byte payload. Test
with a non-production NIC and data destination first: the program installs a
catch-all DPDK drop rule on each input port.

The runtime layout is fixed in the current source: two physical 100G DPDK
ports, eight RX queues per port, and eight subbands with X/Y polarisation
streams. Each 100G port independently receives the complete UDP destination
port range `60000` through `60007`. Adjacent UDP ports form one subband: the
even-numbered port carries X polarisation and the following odd-numbered port
carries Y polarisation.

| Fixed input UDP destination port | RX queue | Polarisation | Subband on DPDK port 0 | Subband on DPDK port 1 |
|---:|---:|:---:|---:|---:|
| 60000 | 0 | X | 0 | 4 |
| 60001 | 1 | Y | 0 | 4 |
| 60002 | 2 | X | 1 | 5 |
| 60003 | 3 | Y | 1 | 5 |
| 60004 | 4 | X | 2 | 6 |
| 60005 | 5 | Y | 2 | 6 |
| 60006 | 6 | X | 3 | 7 |
| 60007 | 7 | Y | 3 | 7 |

Packets arriving on other UDP destination ports are dropped by the catch-all
DPDK flow rule. Spectrum results leave through a kernel-managed network
interface selected by the Linux routing table. Every configured
`subbands[].port` value (`60000–60007` in the example configuration) is the
outgoing result destination ZeroMQ/TCP port on `Storage_node_ip`. It is
independent of the fixed 100G input-port mapping above and is not a local
source port.

The binary result protocol is documented in
[result-data-format.md](result-data-format.md), including the packed headers,
transport validation, spectral/continuum payloads, and the receiver-side identity
and length checks.

## Host prerequisites

- Linux with a C++17 compiler, Meson and Ninja.
- NVIDIA driver and CUDA toolkit compatible with the target GPU. The supplied
  build file uses `-arch=sm_86`; change this for other GPU architectures.
- DPDK development headers/libraries, `spdlog`, `fmt`, `yaml-cpp`, and
  `libzmq`.
- Two receive NIC ports supported by DPDK and bound to a userspace driver such
  as `vfio-pci`; huge pages and sufficient locked memory for DPDK/CUDA pinned
  buffers.
- A separate SR-IOV VF for spectrum-result transmission. It must remain bound
  to its Linux kernel driver and have connectivity to the storage node.
- Disk capacity and write bandwidth appropriate for baseband mode. Baseband
  files are rotated at 8 GiB per stream.

Example package names vary by distribution. On Debian/Ubuntu, install the build
dependencies first, then install CUDA and a DPDK version compatible with the
NIC driver. Confirm them before building:

```sh
nvidia-smi
dpdk-testpmd --version
pkg-config --modversion libdpdk spdlog fmt yaml-cpp libzmq
meson --version
```

## Prepare DPDK safely

1. Reserve huge pages according to the DPDK documentation and mount hugetlbfs.
2. Record the NIC's PCI addresses and current driver using
   `dpdk-devbind.py --status`.
3. Bind only the dedicated receive NIC ports to `vfio-pci`. Do not bind the
   kernel-managed result-transmission VF, or the NIC carrying the SSH session,
   to DPDK.
4. Give the service account access to `/dev/vfio/*`, huge pages, and enough
   `memlock` allowance; alternatively run under a controlled service with the
   required capabilities.
5. Verify that DPDK sees both ports before starting the receiver.

NIC binding changes network ownership. Keep console or out-of-band access
available while performing this step.

## Build

Run from the repository root:

```sh
rm -rf build
meson setup build
ninja -C build
```

The executable is `build/7mm`. If CUDA is not installed under
`/usr/local/cuda/lib64`, adjust the `cudart`/`cufft` lookup paths in
`meson.build` instead of copying libraries.

## Deploy and build multiple servers with Ansible

Run commands from the controller's `Spectral_line` directory. Keep
`Spectral_Line_Recorder` next to it when targeting STORAGE. Both repositories
must already contain the versions you intend to deploy. Ansible uses local
source files, including uncommitted changes.

For a first installation, create the inventory, edit it for your cluster,
then verify the groups and SSH access. Reuse the inventory on upgrades.

```sh
cp -n ansible/inventory.example.yml ansible/inventory.yml
ansible-inventory -i ansible/inventory.yml --graph
ansible -i ansible/inventory.yml all -m ping
```

Schedule deployment between scans. Follow the [coordinated stop and start
procedure](../ansible/README.md#coordinated-start-and-stop). A full deployment
replaces compute configurations with the supplied per-node YAML files.
It preserves an existing Recorder configuration on STORAGE.

```sh
ansible-playbook -i ansible/inventory.yml ansible/deploy.yml --forks 10
```

### Software updates

Run `bash ansible/update.sh monitor` to update the monitor script and restart
only the monitor. For both programs and all display scripts, update the local
receiver and Recorder checkouts, then run `bash ansible/update.sh` between
observations. See [update scopes](../ansible/README.md#update-and-compile-code-only).
The default command runs

```sh
ansible-playbook -i ansible/inventory.yml ansible/deploy.yml --forks 10 \
  -e spectral_line_update_only=true
```

Software updates use the installed dependencies and leave configuration,
service units, virtual environments, logging, users and system tuning unchanged.
Each node builds and tests in a temporary directory before stopping the
corresponding service and replacing its binary and FITS template. The monitor
restarts. Updated receivers and Recorder stay stopped for coordinated startup.

### Full deployment settings

Only full deployments stop, disable and mask `avahi-daemon.socket` and
`avahi-daemon.service` on compute nodes where installed. Use fixed IPs or DNS
for connections that previously relied on Avahi's `.local` resolution.

Both modes build and install Recorder and deploy the display tools on
`store_node` or `spectral_line_storage_servers`. Place `Spectral_Line_Recorder`
next to the receiver checkout on the controller. The update preserves an
existing Recorder configuration and leaves Recorder stopped. Only full deployments replace its unit.
Use `--tags storage` for both storage tasks, `--tags recorder` for Recorder
alone, or `--tags storage_tools` for display tools alone. Stop senders before
updating Recorder and start Recorder first after the update.
See [storage deployment](../ansible/README.md#storage-node) and the
[display integration guide](../scripts/README-display.md).

The playbook stops the graphical display manager on every receiver and changes
the default boot target to `multi-user.target`. This leaves SSH, networking,
and system services running while preventing desktop sessions from consuming
receiver resources. Run the same operation without a rebuild with:

```sh
ansible-playbook -i ansible/inventory.yml ansible/disable-desktop.yml
```

Full deployment also installs and applies
`/etc/sysctl.d/99-spectral-line.conf`. To update only the persistent kernel
and network tuning on an existing cluster, run:

```sh
ansible-playbook -i ansible/inventory.yml ansible/configure-sysctl.yml \
  --forks 10
```

The final configured `net.core.netdev_max_backlog` is `250000`.
`net.ipv4.tcp_low_latency` is included only on kernels that expose its
`/proc/sys` node.

To restore desktop startup on a host, run `systemctl set-default
graphical.target` followed by `systemctl start display-manager.service`.

The playbook installs the non-DPDK apt build dependencies, deploys the
controller's local source under `/opt/Spectral_line`, produces
`/opt/Spectral_line/build/7mm`, creates the monitor virtual environment, and
enables and starts the monitor systemd service. The receiver service remains
disabled and stopped so that the cluster can be started in a coordinated way.
On subsequent full deployments it stops both services before the update, restarts
the monitor, and leaves the receiver stopped. For each host, it sets `ServerID`
in the deployed
`config.yaml` from the inventory variable `spectral_line_server_id`, or from
the trailing digits of the inventory hostname when the variable is omitted.
The resulting ID must be between 0 and 7. After deployment it also generates
`ansible/deployment-summary.md` on the controller with separate tables for each
receiver's management IP, local BMC IP, 100G receiver addresses, configured
storage destination, and subband frequency ranges. Linux routing selects the
result output interface automatically. The BMC IP is read with
`ipmitool lan print` (channel 1 by default, configurable with
`spectral_line_bmc_channel`). The 100G entries are discovered by mapping `mlx5_0`
and `mlx5_1` to Linux interfaces with `ibdev2netdev`, then reading each
interface's IPv4 and MAC address. A per-host `spectral_line_100g_interfaces`
inventory list can supply fallback values when discovery is unavailable. Run
`ansible-playbook -i ansible/inventory.yml ansible/summary.yml` to refresh the
summary without redeploying.

Start or stop the receiver on every inventory host from the controller:

```sh
ansible -i ansible/inventory.yml spectral_line_servers --become \
  -m systemd -a "name=spectral-line.service state=started"
ansible -i ansible/inventory.yml spectral_line_servers --become \
  -m systemd -a "name=spectral-line.service state=stopped"
```

These commands do not enable the receiver at boot.

The playbook deliberately does not install or upgrade DPDK and does not manage
GRUB, kernel command-line options, huge pages, IOMMU, NIC bindings, or host
reboots. Install the DPDK runtime and development files and prepare the other
DPDK prerequisites separately before running it. The deployment fails at its
preflight check if `pkg-config` cannot find `libdpdk`. See `ansible/README.md`
for variables, password authentication, and operational details.

## Configure

Copy and edit `config.yaml` for the observing setup. Important fields:

- `observation_mode`: `0` baseband recording, `1` spectral line, `2` continuum.
- `Observation_ID`: optional identifier shared by every GPU node and Recorder
  for one controller-managed observation, for example
  `20260924T123015Z_M87_scan003`. It must contain 1-64 ASCII letters, digits,
  `.`, `_`, or `-`. Baseband mode uses it as the directory name; spectral-line
  and continuum modes publish its CRC32C value in `spectrum_header.obs_id`
  in the version-3 header. If it is omitted, null, or an
  empty string, spectrum modes publish `obs_id=0`; baseband mode creates an
  UTC directory such as `2026-09-25_14-30-12.317Z` locally. Local SDFITS
  directories include the source and state first, e.g.
  `test_ON_2026-09-25_14-30-12.317Z`. Long source names are truncated to keep
  the directory name within 64 characters while preserving the timestamp and ON/OFF state.
- `Memory_pool_per_stream`: pinned/RAM pool in GiB. Total allocation scales with
  enabled streams; start conservatively.
- Baseband (0) ignores GPU assignment, result ports, storage IP, integration,
  calibration, spectral windows and local SDFITS settings. Only enabled slots
  0–3 require `Baseband_Folder0`, and only enabled slots 4–7 require `Baseband_Folder1`.
- Spectral line (1) uses `win_bw` and `win_channels` to determine FFT length.
  The result must be a multiple of 4096 and at least 65536. Only this mode
  reads `subbands[].windows`, `local_sdfits` and local SDFITS metadata.
- Continuum (2) sums dual-polarization time-domain power across
  256 MHz without PFB or FFT. Upgrade all senders together. The old FFT sum
  and new raw time-domain sum have different scales despite identical wire layouts.
  Recorder rejects mismatched exposures (>1 us), so even one missing
  frame on a single input can prevent a combined record.
- Modes 1 and 2 use `gpu_id` and `port` for each enabled slot and ignore baseband settings.
  `integration_t` accepts fractional seconds and must be finite and positive.
  The window is rounded to nanoseconds with a minimum of one spectral FFT or one 16 us continuum frame.
  Each FFT or frame belongs to the window containing its VDIF start. CAL ON and OFF
  share window timestamps and report separate exposures. Upgrade Recorder
  before starting senders. Use identical window settings on all nodes.
- With `cal_mode: false`, the receiver ignores the entire `noise_source` section.
- `noise_source.period_ms`, `duty_cycle` and `transition_blank_ms`: accept
  fractional values. Time values must be finite and fit integer nanoseconds;
  the cycle must be nonzero and both ON/OFF durations at least 1 ns. Duty cycle
  must be strictly between 0 and 100, and blanking time non-negative. These
  parameters describe the external noise source; they do not drive its switch.
- `subbands[].windows[].center_freq`: requested center frequency for each
  spectral window. All windows use the global `win_bw` and `win_channels`.
  Each window uses the actual FFT spacing `df = 256e6 / total_nfft`.
  Its first channel index is `round((center_freq - start_freq) / df - win_channels / 2.0)`,
  where `start_freq` is the subband start. The midpoint of `[start, end)`
  can differ from the requested center by up to half a channel. With
  `Debug: true`, startup logs show the signed offset (actual minus requested)
  and the actual output interval for each window. The spectrum header stores
  the actual center frequency of channel 0 in `start_freq_hz`; consumers derive
  the exclusive cutoff as `start_freq_hz + n_channels * channel_bw_hz` and the
  final channel center as `start_freq_hz + (n_channels - 1) * channel_bw_hz`.
- `subbands[].beam`: required beam label `A` or `B` for listed entries.
  List one to eight input slots in hardware order. Unlisted trailing slots
  are disabled automatically. Use explicit disabled entries for skipped slots
  before a later enabled slot. Beam labels, enabled states, frequency ranges, and
  windows can be configured independently. If two enabled adjacent slots share
  the same configured beam label, the second uses the other label in the
  output and a startup warning reports the assignment.
  A missing or invalid beam causes configuration validation to fail.
  Spectrum protocol version 3 writes the effective output label to
  `spectrum_header.beam_id`, where `0` means beam A and `1` means beam B. The
  field retains its original offset. The packed header is 103 bytes, including
  an explicit integration start time; sender and Recorder must both use v3.
  Adjacent configuration entries share one physical subband ID. The sender
  calculates the global `spectrum_header.subband_id` as
  `ServerID * 4 + local_config_index / 2`, producing IDs 0 through 31 across
  GPU0 through GPU7; `beam_id` keeps A and B distinct.
- `Storage_node_ip`: address of the result receiver. Linux routing selects the
  output interface for the ZeroMQ/TCP connection.
- `subbands[].port`: destination ZeroMQ/TCP port on `Storage_node_ip` for that
  subband's complete spectrum results. It does not configure a local source
  port. Port values do not identify subbands, beams, or windows; the Writer
  reads those identities from `spectrum_header`. Multiple subbands may share a
  destination port. The Writer's `result_ports` list only declares the unique
  TCP ports on which it listens, and its order has no meaning.
- `Baseband_Folder0`/`Baseband_Folder1`: writable high-throughput filesystems
  used only in baseband mode. Missing directories are created. A path sharing
  the parent or root filesystem, a read-only mount, or two paths sharing one
  filesystem trigger warnings. Recording can fill the system disk if a mount
  is missing. Shared space uses the combined write rate. Check with
  `findmnt -M /data` and `findmnt -M /data1`. The receiver never mounts disks.
  Active paths receive the same configured or
  automatically generated observation subdirectory. Files from both
  directories can be merged into the same node folder on the storage server.
  Filenames include the input frequency range, global subband, beam,
  polarization, and part number, for example `384-640MHz_sb00_A_X_0000.vdif`.
  At startup and once per second the receiver checks available space per
  active disk. The estimated rate per enabled slot is
  `2 * 62500 * (32 + 8192 * Baseband_bits / 8)` bytes/s including VDIF headers.
  Warnings repeat every minute at 300 seconds remaining and every ten seconds
  at 60 seconds. At 10 seconds or less, or on storage failure, the node refuses
  startup or stops recording with a nonzero exit. Other hosts keep running.
  No files are deleted to free space. Estimates cannot predict concurrent writes.
- `Baseband_bits` selects 8, 4 or 2 bits per component. The recorder keeps
  the high bits of FPGA offset-binary samples and swaps Q,I to VDIF I,Q.
  Update the recorder on all compute nodes and the VDIF readers on STORAGE
  between observations. Use `--legacy-7mm` for previous two's-complement I,Q
  recordings. The frame header cannot distinguish the two encodings.
- `noise_source.duty_cycle`: percentage in the open interval `(0, 100)`.
  A value of `50` means 50% of each configured period is ON.

For baseband mode, a node writes concurrently to:

```text
/data/<Observation_ID>/
/data1/<Observation_ID>/
```

After the observation has stopped, transfer both directories into the same
storage-server directory. The filenames are cluster-wide unique, so the two
local disk trees and all GPU nodes can be merged without `diskN` or `serverNN`
subdirectories:

```sh
rsync -a --partial /data/<Observation_ID>/ \
  root@STORAGE:/archive/baseband/<Observation_ID>/
rsync -a --partial /data1/<Observation_ID>/ \
  root@STORAGE:/archive/baseband/<Observation_ID>/
```

Ensure every enabled subband maps to an available GPU and that all configured
spectrum windows lie within its subband.

In all three modes, set every configured slot to `enable: false` to exclude a
receiver from a coordinated scan. The receiver logs `SKIPPED: no subbands enabled`
and exits with status 0 before creating data directories or starting acquisition.
An inactive unit is expected on this host. Keep the observation ID consistent
so its log can be archived. A missing or empty subband list is still an error.

Before starting the receiver, verify the result path (substitute the configured
address and interface if they differ):

```sh
ip link show ens81f0v0
ip route get 192.168.101.3
ip neigh show 192.168.101.3 dev ens81f0v0
```

## Install the receiver as a systemd service

The supplied unit runs the receiver from `/opt/Spectral_line`, where it finds
`config.yaml` and writes its log files. Install the unit after compiling:

```sh
sudo install -m 0644 systemd/spectral-line.service /etc/systemd/system/
sudo systemctl daemon-reload
sudo systemctl disable --now spectral-line.service
```

This installs the receiver without enabling it at boot. Start it explicitly
only when the complete receiver cluster is ready.

The controller script targets compute receivers only. For a complete scan,
follow [coordinated start and stop](../ansible/README.md#coordinated-start-and-stop).
The individual compute commands are shown below.

```sh
bash ansible/service-control.sh start
bash ansible/service-control.sh stop
```

The same script accepts `restart` and `status`. It changes the current runtime
state while keeping `spectral-line.service` disabled at boot.

Control and inspect the receiver with standard systemd commands:

```sh
sudo systemctl stop spectral-line.service
sudo systemctl restart spectral-line.service
sudo systemctl status spectral-line.service
sudo journalctl -u spectral-line.service -f
```

`systemctl status` shows the service state. Use
`journalctl -u spectral-line.service` for the receiver journal, `-f` to follow
new messages, or `--since today` to limit the time range. Systemd captures
receiver console output in the journal. Systemd does not automatically restart `7mm`; the
receiver process is expected to remain active until an explicit
`systemctl stop spectral-line.service` terminates it. An unexpected exit is
therefore visible as a failed or inactive service instead of a restart loop.

The receiver unit runs as root for DPDK/VFIO access. Do not start it until the required
GRUB reboot, huge pages, NIC binding, and `config.yaml` checks are complete.

## Start and validate

Before an observation, verify:

1. The startup log reports all enabled subband threads ready.
2. DPDK flow creation succeeds for the expected UDP ports.
3. Packet-loss counters remain at an acceptable level under representative
   traffic.
4. Spectral output reaches the storage node, or baseband files grow at the
   expected rate.
5. For 8-bit baseband output, validate a produced file with `m5test`. Validate
   4-bit/2-bit output with a compatible VDIF decoder that uses the header's
   bits-per-sample field.

When launched manually, the receiver writes its logs to the terminal.

### Log storage and rotation

For a single scan across the cluster, run
`bash ansible/observation-logs.sh 20261216174000 --summary` on the controller.
See [query logs by Observation_ID](../ansible/README.md#query-logs-by-observation_id)
for filtering and export options.

Ansible configures the persistent system journal and separate text archives.
Use the existing journal commands for live output. Each file appears after
rsyslog receives a matching new entry.

| Host | Journal command | File under `/var/log/spectral-line/` |
|---|---|---|
| Compute | `journalctl -u spectral-line.service -f` | `receiver.log` |
| Compute | `journalctl -u spectral-line-monitor.service -f` | `monitor.log` |
| STORAGE | `journalctl -u spectral-line-recorder.service -f` | `recorder.log` |

Receiver warnings use VDIF `seconds:frame` for both `expected` and `recv`.
For example, `Stream 2 gap=2 expected=173439:47227 recv=173439:47229`
indicates a two-frame sequence gap. Each stream logs the first anomaly immediately,
then summarizes nonempty 2-second intervals using the receiver clock. The first
event is included in the counts. For example:

```text
Stream 2 2s window=7 gaps=3 missing=8 max_gap=5 late/duplicate=1@173440:12
Stream 2 window=7 gaps #1-3 lost=173439:47227..173439:47228 173439:62499 173440:10..173440:14
```

Each stream numbers nonempty windows from 1 per run. Match the host, process,
stream and window to find all detail lines. Each line lists up to 64 gaps in
detection order. A single position denotes one missing frame. Both endpoints
of a range are included. The numbered entries should cover 1 through `gaps`.
During faster-than-real-time replay a full buffer emits details early with
the same window number. `missing` counts frames and `max_gap` is the longest gap.
For late/duplicate events, `count@first..last` identifies the first and last
received frames in detection order.

When the RX data queue is full, the producer drops the newly completed
batch and resumes polling without waiting for space. Older queued batches
remain intact. This limits RX stalls but cannot guarantee lossless capture.

```text
Stream 2 2s window=8 queue_full=2 dropped_received=32
Stream 2 window=8 queue_drop_ranges #1-1 lost=173439:47232..173439:47263
```

`queue_full` counts rejected batches. `dropped_received` counts actual received
frames in them, excluding missing frames. The ranges cover full batch spans,
including any input gaps. Adjacent spans are merged. Do not add their lengths
to `Lost`. Baseband output skips rejected batches, leaving VDIF time gaps.
Both modes realign the polarizations. Gaps invalidate spectral PFB history.
Continuum excludes unpaired frames from both power and exposure, keeping
the original VDIF window boundaries.

A clean interval with advancing frames triggers `recovered`. Shutdown
flushes pending counts as `final`.

At shutdown, `VDIF RX Statistics` lists
enabled streams in order and a combined `Total` row. `Received` counts packets
matching the expected length and UDP port. `Lost` counts forward sequence gaps
in frames. Late arrivals do not reverse these gaps. `Late/Dup` counts discarded
late or duplicate packets and `QFull` counts batches dropped at the RX queue.

`Loss(%)` is 100 times missing frames divided by the tracked frame span
(accepted frames plus missing frames). The span excludes packets discarded
before batch alignment and late or duplicate packets. The total uses combined
counts. A stream without aligned data shows `N/A`. Such streams and those
with gaps, late packets or queue pressure are logged as warnings.

The journald drop-in applies host-wide. It sets a 64 GiB journal budget,
a 10 GiB free-space target, up to 1024 files, 128 MiB per file, daily rotation
and up to 365 days of retention. Space limits can shorten retention.

Text archives use a separate disk budget. The project timer runs logrotate
every ten minutes with `/etc/spectral-line.logrotate` and its own state file.
It replaces the previous `/etc/logrotate.d/spectral-line` rule. Nonempty logs
rotate daily or at the first check above 128 MiB. Each log retains up to 1024
rotated files for up to 365 days. Compression starts on the next rotation.
Files can exceed the threshold between checks. Monitor free space on `/var/log`.

Verify on each host after [deploying logging](../ansible/README.md#log-storage-and-rotation).

```sh
sudo journalctl --disk-usage
systemctl list-timers spectral-line-logrotate.timer
sudo journalctl -u spectral-line-logrotate.service -n 10 --no-pager
sudo ls -lh /var/log/spectral-line/
```

Both programs select info level or higher when `Debug` is false or omitted.
Set `Debug: true` to include debug messages at the next start. Recorder
upgrades preserve the existing configuration.

### Subband monitoring

With `subband_monitor: true`, baseband, spectral-line and continuum modes
publish the first matching input frame immediately. Each stream then publishes
the first frame received in each new even VDIF second. Frame zero is not
required. Duplicate frames and packets from earlier seconds do not trigger
updates. If an entire even second is missing, the stream waits for the next
even VDIF second. Each stream writes to
`/dev/shm/server_<ServerID>_stream_<stream>.bin`. A file is created only after
its stream receives a valid packet; a subband with no input does not produce a
misleading empty monitor file. Files left by an earlier receiver process are
removed during the next receiver initialization.

## Automatic observation logs

Full Ansible deployment adds local receiver and Recorder lifecycle hooks.
STORAGE collects completed service journals over SSH into
`/data/<Observation_ID>/logs/`. Set an explicit unique ID and verify that
STORAGE can connect to each GPU data address before observing. Baseband
scans do not require Recorder. Local copies under
`/var/log/spectral-line/observations/` are compressed 30 days after the
observation ends and kept for up to 365 days. The 100 GB per-host quota can
remove older acknowledged copies sooner. Pending copies are protected.
See the [archive installation and retry
instructions](../ansible/README.md#automatic-observation-archives-on-storage).

## Install the monitor as a systemd service

The monitor runs continuously with no command-line configuration. The supplied
unit expects the checkout and virtual environment under `/opt/Spectral_line`
and a service account named `spectral-line`:

```sh
sudo useradd --system --home-dir /opt/Spectral_line --shell /usr/sbin/nologin spectral-line
sudo python3 -m venv /opt/Spectral_line/.venv
sudo /opt/Spectral_line/.venv/bin/pip install -r /opt/Spectral_line/monitor/requirements.txt
sudo install -m 0644 systemd/spectral-line-monitor.service /etc/systemd/system/
sudo systemctl daemon-reload
sudo systemctl enable --now spectral-line-monitor.service
```

The DPDK process creates monitor files with mode `0666`; ensure the active
umask still permits the service account to read them. `/dev/shm` is recreated
at boot, so the unit's `ExecStartPre` creates `/dev/shm/monitor_plots` with the
correct service-account ownership each time it starts.

To change concurrency without editing the unit, create
`/etc/default/spectral-line-monitor`:

```sh
MONITOR_PLOT_WORKERS=4
MONITOR_PLOT_INTERVAL_SECONDS=2
```

The monitor scans every second and checks each stream for changed content
every two seconds by default. Rendering time may increase the interval.
Identical snapshots are skipped. To check updates, run
`watch -n 1 stat -c %y /dev/shm/monitor_plots/manifest.json`.
The monitor accepts updates from all 16 stream files in one scan and submits
them to the process pool together. The built-in default is the smaller of 4
and the host's logical CPU count. Lower this value if monitor rendering affects
the CPU cores reserved for DPDK packet reception.

After every successful batch, `/dev/shm/monitor_plots/manifest.json` is replaced
atomically. If any changed stream fails to render, the previous manifest stays
active and the changed streams are retried during the next scan.

Monitor images are JPEG files named
`<subband>_<beam>_<polarization>_<type>_<quality>.jpg`. The global subband
display number is `ServerID * 4 + stream_id // 4 + 1`, producing IDs 1 through
32 across GPU0 through GPU7. Beam A/B and polarization X/Y are derived from
the fixed input stream order. Each plot uses all 4096 complex samples from
one 16 µs FPGA frame. Values describe the quantized subband output.

- Type `1` shows I (blue) and Q (orange) on a fixed −128 to 127 count scale.
  Mean, RMS including DC, and absolute peak are in counts.
- Type `2` shows the percentage of samples at each of the 256 codes.
  Each component sums to 100%. Rails is the combined percentage at −128
  and 127. Reaching either code alone does not prove clipping.
- Type `3` shows a rectangular-window FFT with DC retained. Frequency is
  relative to the subband center, with 62.5 kHz spacing. Power per bin is
  `|FFT(I + jQ) / (128 * 4096)|²` in linear units. A bin-centered complex
  tone of amplitude 128 counts defines 0 dBFS. Total power sums all bins
  before conversion to dBFS. The display range is −110 to +5 dBFS/bin.

High-resolution files end in `_hq.jpg`; thumbnails end in `_lq.jpg`.
Both qualities are written directly to `/dev/shm/monitor_plots/`; no
`high_resolution` or `thumbnails` subdirectories are used.

After updating the repository, refresh the environment and restart only the
monitor service:

```sh
sudo /opt/Spectral_line/.venv/bin/pip install -r /opt/Spectral_line/monitor/requirements.txt
sudo systemctl restart spectral-line-monitor.service
sudo journalctl -u spectral-line-monitor.service -f
```

The monitor's standard output and errors are also stored in the systemd
journal under `spectral-line-monitor.service`.

## Operational cautions

- The main processing and receive loops run indefinitely. Stop them through
  `systemctl stop spectral-line.service`; systemd terminates the complete
  process control group if the receiver does not exit within the stop timeout.
- CUDA host allocation and DPDK huge-page allocation can fail independently;
  monitor both host memory and GPU memory.
- Test a configuration change with recorded traffic before applying it to a
  live observation.
