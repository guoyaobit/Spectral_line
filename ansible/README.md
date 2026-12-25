# Ansible cluster deployment

Run `ansible/deploy.yml` from the controller's `Spectral_line` checkout.
A full deployment targets the following inventory groups.

| Hosts | Installed components | State after deployment |
|---|---|---|
| `spectral_line_servers` | Receiver and Python monitor | Receiver stopped and disabled, monitor running and enabled |
| `store_node` or `spectral_line_storage_servers` | Recorder and display tools | Recorder stopped, boot setting preserved |

The controller supplies both source trees. Targets need access to their
package repositories. Only the compute play uses Ansible's `free` strategy.
Use `--forks 10` to build on up to ten compute nodes concurrently.

## Requirements

Controller:

- Ansible Core 2.13 or newer.
- GNU tar.
- SSH access to every target through a user that can use `sudo`.
- For Recorder updates, a local `Spectral_Line_Recorder` checkout alongside
  `Spectral_line`. See [storage node](#storage-node) for an alternate path.

All targets require Debian or Ubuntu with systemd and apt repository access.
STORAGE needs space in `/var/tmp` for a clean build and a writable observation
volume before Recorder starts.

Compute nodes additionally require the following hardware and libraries.

- A compatible NVIDIA driver and CUDA toolkit under `/usr/local/cuda`.
- A preinstalled DPDK development environment discoverable as `libdpdk` through
  `pkg-config`.
- Enough RAM and reserved huge-page capacity for the selected receiver setup.

The playbook installs Meson, Ninja, a C++ toolchain, and the remaining required
apt development libraries. DPDK and CUDA are intentionally not installed or
upgraded automatically because their versions depend on each host's NIC, GPU,
driver, and operating system.

## Configure the inventory

For a first deployment, create the local inventory and edit the addresses
and SSH user. Keep the existing inventory on upgrades.

```sh
cp -n ansible/inventory.example.yml ansible/inventory.yml
ansible-inventory -i ansible/inventory.yml --graph
ansible -i ansible/inventory.yml all -m ping
```

The deployment variables are:

- `spectral_line_install_dir`: remote source directory; default
  `/opt/Spectral_line`.
- `spectral_line_build_dir`: Meson build directory; default `build`.
- `spectral_line_update_only`: set to `true` to update and compile code on an
  existing deployment without repeating host provisioning; default `false`.
- `spectral_line_server_id`: per-host ID used to select the complete static file
  `ansible/configs/GPU<ID>.yaml`; it must be an integer from `0` through `7`.
  If omitted, the playbook uses the trailing digits of the inventory hostname,
  so hosts named `GPU0` through `GPU7` require no additional setting.
- `spectral_line_gigabit_ip`: optional management-network IP shown in the
  generated summary; it defaults to `ansible_host`.
- `spectral_line_bmc_channel`: optional IPMI LAN channel used to discover the
  local BMC IP; it defaults to channel `1`.
- `spectral_line_100g_interfaces`: optional fallback list of 100G receiver
  ports. Each entry can contain `name` (or `pci`), `ip`, and `mac`. Normally the
  summary maps `mlx5_0` and `mlx5_1` to Linux interfaces with `ibdev2netdev`
  and reads their addresses automatically. Inventory values are used only when
  that discovery produces no interfaces.

The compute service units are rendered from Ansible templates, so overriding
`spectral_line_install_dir`, `spectral_line_build_dir`, or
`spectral_line_service_user` also updates their runtime paths and account.

Use SSH keys or Ansible Vault for credentials. Do not store SSH passwords,
private keys, sudo passwords, or GitHub tokens in the inventory file. For SSH
password authentication, prompt at runtime:

```sh
ansible-playbook -i ansible/inventory.yml ansible/deploy.yml \
  --ask-pass --ask-become-pass
```

## Deploy and compile

Only full deployments stop, disable and mask the Avahi socket
and service on compute nodes where installed. This disables Avahi discovery
and `.local` name resolution through Avahi. Use fixed IPs or DNS for SSH.

### Log storage and rotation

Full deployments apply the logging policy to compute nodes
and STORAGE. The `recorder` and `storage` tags include it on STORAGE.
The `storage_tools` tag leaves logging unchanged.

To apply just the logging policy to both groups without rebuilding or
stopping the observation services, run this command between scans.

```sh
ansible-playbook -i ansible/inventory.yml ansible/deploy.yml --tags logging
```

The playbook restarts journald and rsyslog when their configurations change.
The persistent journal policy affects all services on each host. Only project
logs under `/var/log/spectral-line/` use the dedicated ten-minute timer.
See [log retention and verification](../docs/deployment.md#log-storage-and-rotation).
The logging tag does not install the Recorder binary or update its YAML settings.

### Storage node

Both deployment modes update Recorder and the display tools on hosts in
`store_node` or `spectral_line_storage_servers`. Schedule the deployment
between observations. Stop senders first, including for storage-only updates.

Keep the two repositories side by side on the controller. The playbook builds
the **current local files** from `../Spectral_Line_Recorder` relative to the
receiver repository. It does not pull from GitHub. For a different checkout,
append `-e spectral_line_recorder_source_dir=/absolute/path/to/Spectral_Line_Recorder`.

| Scope | Option |
|---|---|
| Compute nodes, Recorder and display tools | No tag filter |
| Recorder and display tools | `--tags storage` |
| Recorder only | `--tags recorder` |
| Display tools only, without stopping Recorder | `--tags storage_tools` |
| Compute nodes only | `--skip-tags storage` |
| Logging on compute and storage hosts only | `--tags logging` |

To update Recorder alone, run this command on the controller.

```sh
ansible-playbook -i ansible/inventory.yml ansible/deploy.yml --tags recorder
```

The storage host builds Recorder in a temporary directory and runs the Meson
tests before stopping the installed service. An unsuccessful build leaves
the installed binary and service untouched. The playbook installs
`build/7mm_recorder` and `vegas_SDFITS_template.txt` under
`/opt/Spectral_Line_Recorder` and leaves Recorder stopped without changing its
boot enablement. Only full deployments install a missing `config.yaml`,
replace the Recorder service unit and reload systemd.
Check the storage mount, result ports and observation settings, then run
`sudo systemctl start spectral-line-recorder` on STORAGE before starting senders.

Display tools are installed in `/opt/Spectral_line_tools/`. The playbook
checks shell syntax and Python entry points. See the
[display script instructions](../scripts/README-display.md).

### Full deployment

From the repository root on the controller, run:

```sh
ansible-playbook -i ansible/inventory.yml ansible/deploy.yml --forks 10
```

### Update and compile code only

Run from the controller checkout. The wrapper uses local files without
pulling from Git. Update both checkouts first if updating both programs.

| Command | Scope |
|---|---|
| `bash ansible/update.sh` | Compute software, Recorder and display tools |
| `bash ansible/update.sh monitor` | Monitor script only, restart monitor without stopping 7mm |
| `bash ansible/update.sh compute` | 7mm and monitor on compute nodes |
| `bash ansible/update.sh storage` | Recorder and display tools |
| `bash ansible/update.sh recorder` | Recorder only |
| `bash ansible/update.sh tools` | Display scripts only, leave Recorder running |

The default inventory is `ansible/inventory.yml`. Override it with
`SPECTRAL_LINE_INVENTORY`. The default command is equivalent to

```sh
ansible-playbook -i ansible/inventory.yml ansible/deploy.yml --forks 10 \
  -e spectral_line_update_only=true
```

Use existing installations with all dependencies present. Schedule binary
updates between observations. Each host builds and tests in `/var/tmp` before
stopping its program and installing the binary and FITS template. The installed
source tree is not refreshed. Updated receivers and Recorder stay stopped.
Start Recorder before receivers. Monitor updates restart the monitor.

Software updates preserve configuration, virtual environments, service units,
boot enablement, users, packages, Avahi, logging, desktop and network settings.
Use a full deployment for initial setup or dependency changes.

### Desktop settings

Full deployment switches every receiver to `multi-user.target` and stops its
display manager, so GPU and CPU resources are not consumed by a desktop
session. SSH, networking, and background services remain available. Apply only
this host setting without rebuilding the receiver by running:

```sh
ansible-playbook -i ansible/inventory.yml ansible/disable-desktop.yml
```

To restore graphical startup later, set `graphical.target` as the default and
start `display-manager.service` on the affected hosts.

## Apply kernel and network tuning

A full deployment installs
`/etc/sysctl.d/99-spectral-line.conf` and immediately applies it with
`sysctl -p`. The managed settings enable SysRq, increase socket buffers and
the network backlog, shorten TCP FIN timeout, disable TCP timestamps and SACK,
and configure the requested semaphore and TCP memory limits.

Apply or refresh only these settings on all existing servers with:

```sh
ansible-playbook -i ansible/inventory.yml ansible/configure-sysctl.yml \
  --forks 10
```

The requested backlog values contained both `3000` and `250000`; the
effective final value is configured once as `250000`. Some newer kernels do
not expose `net.ipv4.tcp_low_latency`. Ansible enables it when the corresponding
`/proc/sys` node exists and otherwise writes an explanatory comment so the
remaining settings still load successfully.

The controller creates a temporary archive of its current working tree. It
excludes `.git`, `build`, `.venv`, log files, Python caches, and the private inventory.
The archive is expanded into `/opt/Spectral_line` on each target, so local
controller changes are included even when they have not been pushed to GitHub.

If the services are already installed, full deployment stops them before replacing
source files and rebuilding. Every full deployment removes
the previous `build` directory before running `meson setup build` followed by
`ninja -C build`, preventing stale objects or cached configuration from
entering the new executable. It then creates `/opt/Spectral_line/.venv`,
installs `monitor/requirements.txt`, and renders the systemd units. The
monitor is enabled and started, while the receiver remains disabled and
stopped.

Stop the compute nodes first, then stop Recorder. On SIGTERM or Ctrl+C,
the receiver stops taking raw batches, discards partial integrations and
drains completed results to the sender and local SDFITS writer. ZeroMQ
allows up to 500 ms for pending sends without a disk acknowledgement.
The service enforces a 3 s stop timeout. A forced kill can lose pending
data. Check the service exit status and output logs before the next scan.

After the build, the default executable path on every server is
`/opt/Spectral_line/build/7mm`. `spectral-line.service` is not enabled at boot;
start it only after the cluster's NIC, huge-page, input, and output paths have
been validated. The playbook does not manage GRUB, kernel command-line options,
huge pages, IOMMU, NIC bindings, SR-IOV configuration, or reboots. It selects
one complete static `config.yaml` from `ansible/configs` for each server.

## Deploy static server configurations

The controller contains eight complete, directly editable configuration files:
`ansible/configs/GPU0.yaml` through `ansible/configs/GPU7.yaml`. Ansible
does not calculate or merge frequency values during deployment; it validates
and copies the file matching each host's `spectral_line_server_id`.

For controller-managed observations, use only 1-64 letters, digits, `.`, `_`,
and `-` characters and set one value on every selected GPU node with the
controller override:

```sh
ansible-playbook -i ansible/inventory.yml ansible/configure-subbands.yml \
  --forks 10 \
  -e spectral_line_observation_id=20260924T123015Z_M87_scan003
```

Without this variable, deployment uses an active `Observation_ID` stored in
each server's static YAML file. The supplied static files leave the example
commented out by default, so deployment enters manual mode and all spectrum
senders use `obs_id=0`. Uncomment the key only when the same value is also
configured on Recorder.

| Static file | Server / ServerID | ETH0 input IPv4 | ETH0 RF ranges (MHz) | ETH1 input IPv4 | ETH1 RF ranges (MHz) |
|---|---|---|---|---|---|
| `GPU0.yaml` | server1 / 0 | 10.17.16.11 | 29984–30240, 30240–30496 | 10.17.16.12 | 30496–30752, 30752–31008 |
| `GPU1.yaml` | server2 / 1 | 10.17.16.13 | 31008–31264, 31264–31520 | 10.17.16.14 | 31520–31776, 31776–32032 |
| `GPU2.yaml` | server3 / 2 | 10.17.16.15 | 32032–32288, 32288–32544 | 10.17.16.16 | 32544–32800, 32800–33056 |
| `GPU3.yaml` | server4 / 3 | 10.17.16.17 | 33056–33312, 33312–33568 | 10.17.16.18 | 33568–33824, 33824–34080 |
| `GPU4.yaml` | server5 / 4 | 10.17.16.19 | 33984–34240, 34240–34496 | 10.17.16.20 | 34496–34752, 34752–35008 |
| `GPU5.yaml` | server6 / 5 | 10.17.16.21 | 35008–35264, 35264–35520 | 10.17.16.22 | 35520–35776, 35776–36032 |
| `GPU6.yaml` | server7 / 6 | 10.17.16.23 | 36032–36288, 36288–36544 | 10.17.16.24 | 36544–36800, 36800–37056 |
| `GPU7.yaml` | server8 / 7 | 10.17.16.25 | 37056–37312, 37312–37568 | 10.17.16.26 | 37568–37824, 37824–38080 |

These ranges are RF. In the supplied production configuration each 100G
interface carries two 256 MHz frequency bands, each represented by beams A/B
(four YAML entries), in this order:

| Input UDP pair | Beam | Polarisation | Frequency selection |
|---|:---:|:---:|---|
| 60000/60001 | A | V/H | first start frequency |
| 60002/60003 | B | V/H | first start frequency |
| 60004/60005 | A | V/H | second start frequency |
| 60006/60007 | B | V/H | second start frequency |

The production YAML uses eight `subbands` entries per server. Test
configurations may omit trailing slots and configure the listed slots
independently. The list position still determines the input UDP pair.
The configured `subbands[].port` values remain outgoing ZeroMQ/TCP result ports
`60000–60007`; they are not the fixed input UDP pairs in the table above.

To copy only the static `config.yaml` files without rebuilding the
application, run:

```sh
ansible-playbook -i ansible/inventory.yml ansible/configure-subbands.yml \
  --forks 10
```

Preview all eight file replacements before writing them:

```sh
ansible-playbook -i ansible/inventory.yml ansible/configure-subbands.yml \
  --forks 10 --check --diff
```

Each selected file replaces the entire remote `config.yaml`. Therefore,
server-specific destination IPs and any other
settings must be edited in that server's static file before deployment.

## Generate the cluster summary

Every successful deployment writes `ansible/deployment-summary.md` on the
controller. Separate Markdown tables contain server identity, management and
BMC addresses, 100G receiver interfaces, configured result destinations, and
subband frequency ranges. `Storage_node_ip` provides the result destination;
Linux routing selects the output interface automatically.

Refresh the summary without rebuilding or restarting the receiver:

```sh
ansible-playbook -i ansible/inventory.yml ansible/summary.yml
```

The file is generated operational data and is excluded from Git and deployment
source archives. If the 100G
interfaces are not detected, verify `ibdev2netdev` is installed and reports
both `mlx5_0` and `mlx5_1`, or provide the inventory fallback values. A BMC
value of `unavailable` means `ipmitool lan print` failed; verify IPMI device
access and set `spectral_line_bmc_channel` if the LAN interface is not channel
1.

Both 100G DPDK ports receive UDP destination ports `60000–60007`. On each
interface, `60000/60001` are beam A V/H, `60002/60003` are beam B V/H,
`60004/60005` are beam A V/H for the next frequency range, and `60006/60007`
are the matching beam B V/H. DPDK port 0 maps these pairs to subbands 0–3;
DPDK port 1 maps them to subbands 4–7. The `subbands[].port` values
`60000–60007` in `config.yaml` are outgoing ZeroMQ/TCP result destination ports on
`Storage_node_ip` and are unrelated to this fixed input mapping despite using
the same numbers.

## Automatic observation archives on STORAGE

Full deployment installs the archive hooks and timers. For an existing cluster
with the project's `spectral-line-logrotate.timer` already installed on each
host, update only archiving between observations from the project root:

```sh
ansible-playbook -i ansible/inventory.yml ansible/observation-archive.yml
```

This reloads systemd definitions, enables local maintenance on observation
hosts and starts the collection timer on STORAGE. It does
not restart the receiver or Recorder. Hooks apply to subsequent service runs.
The compute-only code update path skips this installation.

* Set a unique explicit `Observation_ID` on all participants before starting.
  The start hook snapshots the ID and mode from the service working directory.
  The stop hook creates a local marker under `/var/lib/spectral-line-archive`.
  Neither hook contacts the network. Manual launches and power loss before
  the stop hook runs do not produce a pending marker.
* STORAGE needs a writable `/data` and existing root SSH keys and verified host
  keys for each GPU data address. Defaults are `192.168.101.20` through
  `192.168.101.25` for GPU0–5. Override `spectral_line_archive_ip` per GPU
  in inventory. The playbook does not configure SSH credentials or networking.
* STORAGE polls in parallel 10 seconds after each collection finishes.
  It reads the local snapshot when available, otherwise queries the journal by
  service and invocation. It verifies the startup ID and publishes completed
  files by atomic rename. Failed exports stay pending for retry. Journals
  must retain the startup marker until a snapshot or export succeeds.
* All local users on STORAGE can read `/data/<Observation_ID>/logs/`. It contains
  `GPU*.log`, Recorder's `STORAGE.log` when applicable, `errors.log` (including
  warnings), `summary.txt` and `summary.json`. Additional runs on the same host
  use `<host>.<invocation>.log`. The independent monitor is excluded.
* The expected set is the deployed `spectral_line_servers` group plus Recorder
  for active receivers in modes 1 and 2. Start every listed receiver, setting
  all slots to `enable: false` on idle hosts. A successful explicit skip is
  reported as `SKIPPED` in the text summary and `skipped: true` in each
  corresponding JSON run. If all receivers skip, the overall status is
  `SKIPPED` and Recorder output is not required. Missing hosts are still
  `INCOMPLETE`. Missing statistics on active hosts, overwritten logs
  or conflicting modes also cause this status. Later arrivals refresh the
  summary. `OK`, `WARNING` and `ERROR` describe recorded evidence only.

Inspect or trigger a retry on STORAGE:

```sh
systemctl status spectral-line-log-collector.timer
sudo journalctl -u spectral-line-log-collector.service -n 50 --no-pager
sudo systemctl start spectral-line-log-collector.service
```

### Local observation log retention

On each GPU and STORAGE, the existing `spectral-line-logrotate.timer` checks
every ten minutes. A low-priority step after rotation exports finished
observations to `/var/log/spectral-line/observations/<Observation_ID>.log`.
When the same ID is reused, the invocation ID distinguishes additional files.
Use the existing journal or rolling service log during observation.

* Age is measured from the recorded UTC service end, not file modification.
  STORAGE acknowledgment changes the local marker from `.pending` to
  `.archived`. Only acknowledged snapshots are compressed or removed.
* At 30 days, local logs become `.log.gz`. At 365 days they expire.
  After compression the worker enforces 100 GB (100,000,000,000 bytes) per
  host by removing the oldest acknowledged snapshots first, even if younger
  than 30 days. Unconfirmed logs can exceed this limit and trigger a warning.
* The limit applies only to the local observation directory. It excludes
  journal storage, rolling rsyslog files and central `/data` archives.
  Existing logrotate policies and manual journal queries are unchanged.

```sh
systemctl status spectral-line-logrotate.timer
sudo journalctl -u spectral-line-logrotate.service -n 30 --no-pager
sudo ls -lh /var/log/spectral-line/observations/
```

## Query logs by Observation_ID

Run on the controller from the receiver repository root. Replace the example
ID with the exact `Observation_ID` configured for the scan.

```sh
bash ansible/observation-logs.sh 20261216174000 --summary
bash ansible/observation-logs.sh 20261216174000 --error
bash ansible/observation-logs.sh 20261216174000
bash ansible/observation-logs.sh 20261216174000 --save
```

| Option | Output |
|---|---|
| `--summary` | VDIF statistics, older stream summaries, file close reports, overwritten log counts and errors |
| `--error` | Application warnings, errors and critical messages |
| No option | All available service messages grouped by host and invocation |
| `--save` | Full logs in `logs/<Observation_ID>/<inventory-host>.log` and `summary.txt` in the same directory |

The script uses `ansible/inventory.yml` and up to ten parallel hosts. Override
with `SPECTRAL_LINE_INVENTORY` and `SPECTRAL_LINE_FORKS`. The controller and
remote hosts need temporary space for the selected logs. Exports never
overwrite an existing observation directory.

The query matches the startup marker in the journal of `spectral-line.service`
or `spectral-line-recorder.service` and reads the corresponding
`_SYSTEMD_INVOCATION_ID`. Repeated starts appear separately. During a scan
the results are a snapshot. Final counters normally appear after shutdown.
A missing summary does not establish whether a scan succeeded.

Manual runs without an ID, expired startup records, and the independent
monitor service cannot be matched by this method. If a host is unreachable
or lacks a matching invocation, the command reports the failure on stderr,
keeps results from responding hosts and exits with a nonzero status.

## Coordinated start and stop

`service-control.sh` controls only the compute receivers. For spectral-line
and continuum observations, verify that the storage volume is mounted,
that `observation_mode` and `Observation_ID` match, and that Recorder listens
on every configured result port. Use a new observation ID for a new scan.

Start Recorder first. From the controller, using the example group name, run
the following commands and check that all expected ports are listening before
starting the compute nodes.

```sh
ansible -i ansible/inventory.yml store_node -b -m systemd -a "name=spectral-line-recorder.service state=started"
ansible -i ansible/inventory.yml store_node -b -m command -a "journalctl -u spectral-line-recorder.service -n 30 --no-pager"
```

Confirm a startup message for each expected port in the current run.
Then run `bash ansible/service-control.sh start`. Results sent before Recorder
connects can be lost. Baseband recording uses the compute nodes' local disks.

At the end of the scan, stop the senders first. Check for write errors or
forced stops in the service logs before using the files.

```sh
bash ansible/service-control.sh stop &&
  ansible -i ansible/inventory.yml store_node -b -m systemd -a "name=spectral-line-recorder.service state=stopped"
```

If the inventory uses `spectral_line_storage_servers`, substitute that group
for `store_node` in the commands above.

## Control compute receivers only

Use the cluster control script from the repository root. It targets every host
in the `spectral_line_servers` inventory group and keeps the service disabled
at boot:

```sh
bash ansible/service-control.sh start
bash ansible/service-control.sh stop
bash ansible/service-control.sh restart
bash ansible/service-control.sh status
```

Pass a different inventory as the second argument when required:

```sh
bash ansible/service-control.sh status /path/to/inventory.yml
```

These commands change the current runtime state only; the receiver remains
disabled for automatic startup after a reboot. Systemd does not automatically
restart `7mm`; the process is designed to remain active until an explicit
`systemctl stop` (or the cluster-wide stop command above) terminates it.

## Restore read access for one completed observation

On STORAGE, after recording, transfer, log collection and export have finished,
run the following command for an existing observation. Replace `scan001` with
the observation ID. Add `--storage-root /path` for a data root other than `/data`.

```sh
sudo python3 /opt/Spectral_line_tools/fix_observation_permissions.py --observation-id scan001
```

The command sets observation and result directories to 0755 and recognized
data, plots, metadata and archived logs to 0644. It gives the existing
`manager` account ownership of display outputs only. It skips symlinks,
multiply linked files and unrelated top-level directories. Local service
logs, SSH keys and archive state stay private. All parent directories must
allow traversal. Check access ACLs and mount restrictions separately.
