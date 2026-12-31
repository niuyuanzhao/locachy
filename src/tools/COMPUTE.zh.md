# LOCachy 计算节点

[English](COMPUTE.md)

运行计算任务时，用**普通 OpenSSH 直连客体**，地址和端口须明确配置并由网络规则放行。管理节点时仍可通过 Tailscale 连接宿主的 OpenSSH。GPU 工作负载使用 Linux 计算容器；需要独立内核时再选 KVM 微型虚拟机。无界面计算节点不依赖图形会话，也不会随桌面冻结/停止。节点必须运行计算服务（`service_compute`）；它带双向 TLS 的 HTTPS 接口（mTLS）是可选的。Thunderbolt/USB4 是独立的可选主机间链路，不是 GPU 实验的前置条件。

## 通过 SSH 进行计算实验

### 宿主管理与信任

1. 让节点和客户端加入预期的 tailnet。在 [网络访问策略](https://tailscale.com/kb/1324/grants)
   中只允许指定操作者或设备访问节点的 `tcp:22`，并检查是否有更宽泛的规则也放行了这个端口。
   节点不要启用 Tailscale SSH：这里用的是普通 OpenSSH，tailnet 的 `ssh` 规则不能代替用户公钥登记。
2. 在设置中进入 **网络 → SSH 服务器（sshd）**，选择 **仅 Tailscale**（需要局域网访问时选 **局域网与 Tailscale**）。可选的 `service_tailnet_ssh` 在 `locachy-net` 中运行 OpenSSH：监听进程在 cgroup `locachy-tailnet-ssh/daemon` 里；每个登录后的会话在会话打开时由 PAM（服务名 `locachy-tailnet-ssh`，即 sshd 自带的流程再加这一步）移到 `locachy-tailnet-ssh/sessions`。监听进程重启（更新后或改了设置）时，已经打开的会话照常保留；关掉 SSH 服务器时会话才结束。因为登录经过 PAM，用密钥登录也会经过 PAM 的账户和会话检查（`limits.conf`、`/etc/environment`、`nologin`、`access.conf`），和 Arch 自带的 sshd 一样。它跟随 `tailscale0` 的地址（`lan` 模式下还包括活动的非 `lo`、非 `mihomo`、非 `thunderbolt-net` 接口的全局地址）。按接口划分的 nftables 规则会丢弃从其他接口（包括回环接口）到达的流量；`lan` 模式下，`locachy-filter` 只放行精确绑定的 `(接口, 地址, 端口)` 三元组。默认监听 22 端口（`ssh_port`），只接受公钥认证；密码登录可选（`ssh_password="1"`，默认关闭），root 登录和空密码始终禁止。本地 TCP 转发（`AllowTcpForwarding local`）开放，用于 `ProxyJump` 和 `-L` 隧道；远程转发（`-R`）、代理转发、X11、隧道和用户环境保持禁用，内置 SFTP（当前 `scp` 也使用它）启用。
3. 操作者的**公钥**可以在设置（**网络 → SSH 服务器（sshd）→ sshd 授权公钥**）中登记，也可以由管理员在节点控制台上登记（将 `USER` 和源文件名替换为实际值）：

   ```sh
   sudo /usr/local/lib/locachy/tailnet-ssh-client --keys-add USER /path/to/operator.pub
   # 或从标准输入传入：
   sudo /usr/local/lib/locachy/tailnet-ssh-client --keys-add USER < /path/to/operator.pub
   # 查看暂存在 ~/.ssh/authorized_keys 中（例如通过 ssh-copy-id 写入）的候选公钥，不自动信任：
   /usr/local/lib/locachy/tailnet-ssh-client --keys-pending USER
   # 开启一次性临时接收地址，供对端用 curl -T ~/.ssh/id_ed25519.pub 发送：
   sudo /usr/local/lib/locachy/tailnet-ssh-client --receive-key USER --timeout 120
   # 或直接整体替换文件：
   sudo install -o root -g root -m 0644 /path/to/operator.pub \
     /etc/locachy/tailnet-ssh/authorized_keys/USER
   ```

   只有 root 能写入 `/etc/locachy/tailnet-ssh/authorized_keys/USER`；非特权的公钥查询需要读取它。删除密钥可以在设置中进行，也可以使用 `--keys-remove USER 序号`（或删除文件），之后即禁止登录。`sshd` 始终保持 `AuthorizedKeysFile none`，绝不自动信任用户的 `~/.ssh/authorized_keys`：`--keys-pending` 只以安全方式读取候选公钥供操作者显式批准，`--receive-key` 仅在当前监听地址上绑定临时端口（绝不绑定 `0.0.0.0`/`::`，由降权为 `nobody` 的短生命周期子进程接收，`lan` 模式下使用专用的 `ssh_enroll_v4`/`ssh_enroll_v6` nftables 集合），收到后只输出公钥与 SHA-256 指纹等待人工确认，不会自动写入 `authorized_keys`。私钥始终留在客户端。
4. 服务首次启动时会生成持久的 Ed25519 主机密钥；已有密钥不会被替换，除非你在设置（**sshd 主机密钥**）中或使用 `--host-key-regen` 明确重新生成（此时客户端需删除 `known_hosts` 中的旧条目）。在客户端接受前，先核对 SHA-256 指纹：

   ```sh
   sudo /usr/local/lib/locachy/tailnet-ssh-client --host-key-fingerprint
   ```

   tailnet 访问权限、SSH 用户公钥、SSH 主机密钥、mTLS 凭据和扩展显示 PSK 彼此独立。
5. 使用普通 LOCachy 用户（uid 1000）登录，不要使用 root。文件传输遵循该用户的普通权限。
   需要特权的计算操作使用现有的、以该用户密码认证的 `sudo`；SSH 密钥不会带来免密码 `sudo`。
   示例在执行远程 `sudo` 命令时使用交互式 SSH shell（需要时加 `ssh -t`）。不要把 sudo 密码
   放入脚本或命令行参数。

主机密钥在运行中的节点上生成，不随源码或 ISO 分发。

以下示例中的 `locachy-gpu` 是客户端 SSH 配置中的别名，指向节点的 tailnet IP 或 MagicDNS 名称，并使用普通用户。管理宿主不需要 `locachy-pair` 或 Thunderbolt 线缆。这个别名与上面登记的公钥用于登录宿主，不用于[客体 SSH](#客体-ssh-与虚拟机-proxyjump)。

LOCachy 的交互式程序（`settings`、`packages`、`firmware`、`files`，以及构建时包含的 `edit` 和 `view`）和 `reboot`、`poweroff` 命令，即使本机物理屏幕正处于扩展显示（`extdisplay`）会话中，也可以直接通过 SSH 运行（见 [SSH-TUI.zh.md](SSH-TUI.zh.md)）。

### 设置界面入口（**计算与虚拟机 → 计算节点**）

「设置」在 **计算与虚拟机 → 计算节点** 下提供 6 行直接管理入口，由 `locachy-compute status --tsv` 驱动（`compute_storage` 未挂载时显示无法读取清单，而不是清单为空）：

1. **Compute service**：开关 `service_compute`。它准备计算实例的运行条件（见下文[无特权容器](#无特权容器)），也提供可选的 HTTPS 接口；服务开启时，该行显示端口和守护进程状态（`port N, running` 或 `port N, daemon not running`；读不到 `status` 时显示 `status unavailable`）。
2. **Compute API over Thunderbolt**：开关 `compute_bind_tb` 并同步雷电放行规则（`tb-sync`）。
3. **Compute GPU passthrough**：开关 `compute_gpu`，并显示 `--gpu` 会交给容器的 CDI GPU 设备数（见下文 [GPU](#gpu)）。
4. **Compute storage volume**：显示 `root disk` 或当前卷名、剩余空间或 `[UNMOUNTED]`，以及当前 Podman 存储是否仍受 `nosuid` 限制。计算存储尚未写入内容、也没有计算容器或虚拟机在运行时，可用 `Left`/`Right` 选择默认位置。按 `m` 可挂载或卸载所选卷。
5. **计算节点管理（Compute Node Manager）**：该行概括清单。进入管理界面后，存储或清单无法读取时，页眉显示 `Inventory unavailable: REASON`，不会用 0 代替未知值。按 `Enter` 打开单页管理界面（无标签页；依次为默认工作容器、容器、镜像和微型虚拟机，其中容器、镜像和微型虚拟机列表各以一行 `+` 结尾，用来新增；最后是存储、客户端 SSH 配置、配对和 API 端口几行），上方是三行实时状态区：API（含配对数与宿主 SSH 命令）、存储挂载与剩余空间、CDI GPU 状态与资源计数（`Inventory: N images, R/T envs, R/T VMs`）。顶部状态行在无法读取状态时显示 `Status unavailable (locachy-compute status failed)`，无法统计已配对设备时显示 `Paired: unknown (root required)`，服务已启用但守护进程未运行时显示 `ON (daemon not running)`；按 `r` 重新读取状态。默认工作容器（`compute_default_env`）置顶：多于一个容器时，在该行按 `Left`/`Right` 切换；在列表中的容器上按 `p` 可将其设为默认（以 `*` 标出）。每个容器行显示状态（`RUNNING`、`stopped` 或 `status unavailable`）、镜像、GPU、网络、内存限额、实例的进程号与启动时间，以及设备（`dev=`）。运行中的容器有活动摘要时，状态显示为 `RUNNING (<activity>)`。在默认行或容器行上：`Enter` 打开本地维护终端（不是 SSH 登录），`e` 打开容器配置表单（见下文），`t` 运行与厂商无关的 GPU 测试（`locachy-compute gpu-test`：在容器内逐一检查 CDI 给出的设备节点与挂载），`s` 启动已停止的实例；停止运行中的实例须按两次，停止会结束所有客体会话和进程，连按两次 `x` 重置容器（丢弃可写改动，保留镜像与存储卷），连按两次 `Delete` 删除容器。开机启动失败的容器（见下文[开机启动](#开机启动)）下方会多出一行 `Start at boot failed: REASON  (Enter: view and copy)`；在这一行按 `Enter`，会在查看器中打开完整原因，可以选中和复制。容器运行期间重置、删除或保存失败时（这些改动此时会被工具拒绝），会弹出标题为 `Container 'NAME' is running` 的对话框，显示工具给出的消息，并提供 **Stop, then reset**（或 **Stop, then remove**、**Stop, then save**）、**View / copy message** 和 **Cancel**：第一个按钮先执行 `env stop 名称`（这会结束所有客体会话和进程），再重新执行这次改动；第二个按钮在查看器中打开消息，可以选中和复制。镜像列表中新导入的镜像显示 `catalog-sha256` 或 `user-sha256`。未经校验的镜像记录可能显示 `unverified` 或 `not recorded`。创建或启动实例时，会拒绝未经校验或不属于 Podman 的记录。内置镜像下载界面（`+ Download or import a rootfs image...` 一行）展示 Simplestreams 目录（通过 `locachy-compute image catalog --tsv` 获取），按目录自身的 `os` 名称分两级：第一级每个操作系统一行，按目录原有顺序排列，显示版本数；若它的发行版本带有版本号（见[Simplestreams 目录](#simplestreams-目录)中的**排序与缓存**），再显示最新的一个，标题不以版本号开头时写作 `版本号 (标题)`；发行版本都不带版本号的操作系统只显示数量，不对新旧作任何判断。这些行之后是 **Search all images**（全部条目列在一个列表里，与以前相同）、**Refresh catalog**、**Download from custom HTTPS URL** 和 **Import from local image archive**；在某个操作系统上按 `Enter` 只列出它的各个版本，最新的在前，每行显示发行版本（已知版本号时以版本号开头）、别名、大小和构建版本，在这一级按 `Esc` 回到操作系统列表。目录条目已经导入过的，标为 `(imported)`。按键：直接输入即按子串过滤（第一级按操作系统名称，其他列表按全部字段），`Up`/`Down` 移动，`Enter` 打开、下载或导入，`F5` 或 **Refresh catalog** 一行在任一级刷新目录，`Esc` 清除过滤或返回。下载界面的页眉提示 `"Downloads over HTTPS; catalog images checked against index SHA-256 (custom images require a SHA-256)"`，下载前绝不显示 `"verified"`；若目录拉取失败，界面显示实际错误信息，自定义链接与本地导入条目仍可正常使用，按 `F5` 可重试。页面还可创建微型虚拟机；在虚拟机行上，`Enter` 启动它（已运行时进入它的终端），`s` 停止，连按两次 `x` 重置，连按两次 `Delete` 删除已停止的虚拟机，`a` 导出到主屏幕。此外还有存储卷挂载/卸载（`m`，或在存储行上按 `Enter`）、客户端 SSH 配置查看（`c`）、客户端配对（`locachy-pair`），以及 HTTPS API 端口（`compute_port`：按 `Enter` 输入 1 到 65535 的端口，写入配置并刷新雷电防火墙规则；API 在下次启动时改用该端口）。容器与微型虚拟机表单中的内存与 CPU 限额选项根据宿主机实际内存与 CPU 核心数生成（容器仍保留不限选项）；虚拟机表单允许输入 `256` 到 `1048576` MiB 内存与 `1` 到 `256` 个 vCPU，超过宿主机硬件规格时会给出警告。
6. **Client SSH config**：在该行按 `Enter`（或在管理界面按 `c`）打开可滚动的 `locachy-compute ssh-config` 预览，内容仅为宿主和虚拟机条目；按 `Ctrl+C` 或 **Copy** 按钮，把全文或选中部分复制到剪贴板。`locachy-compute ssh-config` 失败时（例如 `compute_storage` 未挂载，无法列出虚拟机记录），提示行显示其标准错误输出中的错误信息，不打开查看器，也绝不展示拼凑的假配置。

**容器配置表单。** 同一个表单用于新建和修改容器：名称与基础镜像（创建后固定；新容器默认选第一个已校验的导入镜像，`Left`/`Right` 在可用的镜像间切换，跳过未经校验或不属于 Podman 的记录；按 `d` 下载镜像，新建的容器以它作为基础镜像）、**GPU passthrough**、**Network access**（`locachy-net` 或 `none`）、整个容器的 **Memory limit** 与 **CPU limit**（`Left`/`Right` 在预设值间切换，`Enter` 手动输入：内存如 `16G`，CPU 为 `cpu.max` 格式的 `QUOTA PERIOD`；整数核数的 CPU 限额显示为核数并附 `cpu.max` 值）、**Local command working directory**、**Start at boot**（`--autostart`，见下文[开机启动](#开机启动)）、**Guest init path**（新容器会填入所选镜像导入时找到的 init，更换镜像时重新填入；仍可修改，找不到 init 的 rootfs 需要手动填写；见下文[原生容器](#原生容器)），然后是每个存储卷一行（`Enter` 绑定或取消绑定；每行显示其容器内路径与读写方式，并按环境原有设置保留；`r` 在只读与读写之间切换，`m` 挂载或卸载；存储服务不再列出的卷也继续保留绑定），每个宿主目录挂载和每个设备各一行（`Delete` 删除），以及各自用来新增的一行：宿主目录挂载写作 `/host/path:/container/path[:ro|:rw]`，未写 `:rw` 时只读；设备是宿主机字符设备，写作 `/dev/host[:/dev/container]`（见下文[设备](#设备)）。保存时，新容器带上全部取值；已有容器只发送与当前值不同的项（列表按集合比较，同样的条目换个顺序不算改动），没有任何不同时提示 `Nothing changed`。实例运行时，GPU、网络、限额、init 路径、存储卷、宿主目录挂载和设备都标为 `[after a stop]`（停止后才能修改）。工作目录只影响此后在本地启动的命令，不影响客体 SSH 登录。它和 **Start at boot** 都可以在实例运行时保存。实例运行时保存标有 `[after a stop]` 的改动，会弹出上面的对话框，选 **Stop, then save** 会先停止实例再保存配置，不会重建实例。

在 `locachy-compute status --tsv` 中，元信息行包含 `port`、`host_mem_bytes`、`host_cpus`、`inventory_error`、`gpu_devices`（`--gpu` 交给容器的 CDI 设备数）、`gpu_kinds`（这些设备的 CDI 类型）与 `gpu_error`（CDI 规格文件的错误），镜像行包含 `image`、`name`、`imported_at`、`source`、`verification`、12 位十六进制 `sha256` 前缀、镜像的 `guest_init`（导入时找到的 init，没有时为空；见[原生容器](#原生容器)）以及下载时对应的 `catalog_product`（自定义链接或本地导入时为空）；`image list --json` 同样给出 `guest_init`。

环境行依次为：`env`、环境名、镜像、GPU（`1` 或 `0`）、网络、存储卷（`卷名:容器路径:读写方式`，逗号分隔）、宿主目录挂载（`主机路径:容器路径:读写方式`，逗号分隔）、内存限额、CPU 限额（`cpu.max`）、工作目录、实例状态（运行为 `1`，已停止为 `0`，未知时为空）、客体 init 在宿主上的进程号、开始运行的时间、`activity`（列号从 0 起算，编号为 13）、环境的设备（`主机路径:容器路径`，逗号分隔）、开机启动（`1` 或 `0`）、实例状态错误或上次开机启动失败的原因（都没有时为空），以及客体 init 路径（未设置时为空）。`activity` 根据内核的 cgroup、`/proc`、CDI、Linux DRM 和计算加速器设备节点，以及客体的 `systemd-inhibit` 锁给出简明的状态，例如 `idle`（空闲）、`1 SSH; GPU active`（一个 SSH 会话，仍有进程打开着 GPU 设备）、`4 detached`（四个会话仍在后台运行）、`inhibited`（有阻止关机的锁）；非 systemd 容器运行时显示 `running`，实例停止时此列为空。见[如何判断计算环境是否空闲](#如何判断计算环境是否空闲)。字段中的制表符和换行会替换为空格。列表字段（存储卷、宿主目录挂载、设备）从不截断，读取方可以原样写回；错误字段最多保留 240 个字符。

`status --json` 与 `env list --json` 在每个环境的 `instance` 对象中给出 `running`，实例运行时还给出 `pid`、`started_at`、`gpu` 和 `net`。如果有活动报告，`instance` 中也会有 `activity` 对象。`autostart` 和 `autostart_error` 则在环境记录本身。文字版 `env list` 显示每个环境的状态，文字版 `status` 在能读取实例状态时显示运行中的个数。`status --json` 还给出 `counts.envs_busy`（运行中、尚未判定为空闲可重启的环境数）、`host` 对象（`mem_bytes`、`cpus`）和 `inventory_error`。存储或清单报错时，不能把输出的清单数量当作实际为 0。只要存在存活的 `locachy-compute serve` 进程，或 `/run/locachy/compute/serve.pid` 上的服务锁正被该进程持有，即视为守护进程正在运行。

### 准备存储、运行并取回结果

在写入计算存储之前，先在设置中选择默认位置（见[计算存储](#计算存储)）。操作者须有写入权限，并为镜像和可写根文件系统留足空间。即使计算存储留在系统盘上，也可以将数据集、模型权重、检查点、结果和日志另放在已挂载的 `compute` 或 `shared` 卷上。本例把暂存用的卷称为 `experiments`。暂存目录不要放进 `locachy-compute/`（那里存放系统管理的数据），也只需绑定任务实际用到的目录。

放入文件前，先在节点上运行 `findmnt --mountpoint /srv/storage/experiments`。如果没有显示预期的挂载，就先不要继续；`scp` 和 `sftp` 不会检查路径实际落在哪块盘上。准备操作者有权写入的目录：

```sh
locachy-compute storage
sudo install -d -m 0700 -o "$(id -u)" -g "$(id -g)" \
  /srv/storage/experiments/work \
  /srv/storage/experiments/work/probe-001/in \
  /srv/storage/experiments/work/probe-001/out
```

为本例选用可信、可启动的根文件系统归档，其中应有 OpenSSH、Python 和与宿主驱动兼容的 CUDA 版 PyTorch。要检查任务能否正常运行，请在客户端保存下面的 `probe.py`：

```python
from pathlib import Path

import torch

x = torch.arange(1, 5, dtype=torch.float32, device="cuda").reshape(2, 2)
y = x @ x
torch.cuda.synchronize()
result = y.cpu().tolist()
assert y.is_cuda and result == [[7.0, 10.0], [15.0, 22.0]]
text = f"{torch.cuda.get_device_name(y.device)}: {result}\n"
print(text, end="")
output = Path("/output/probe.txt")
output.write_text(text, encoding="utf-8")
output.chmod(0o644)
```

```sh
scp probe.py locachy-gpu:/srv/storage/experiments/work/probe-001/in/
scp torch-rootfs.tar.zst locachy-gpu:/srv/storage/experiments/work/
ssh locachy-gpu
```

在节点上将 `TRUSTED_SHA256` 设为从可信来源取得的 SHA-256，将 `GUEST_INIT`
设为这个 rootfs 内 init 的绝对路径。然后以 SSH 用户身份导入归档并创建环境，
无需 `sudo`（见下文[无特权容器](#无特权容器)）：

```sh
locachy-compute image import torch-rootfs /srv/storage/experiments/work/torch-rootfs.tar.zst --sha256 "$TRUSTED_SHA256"
locachy-compute env create torch-probe --image torch-rootfs --init "$GUEST_INIT" --gpu --net locachy-net \
  --mount /srv/storage/experiments/work/probe-001/in:/input:ro \
  --mount /srv/storage/experiments/work/probe-001/out:/output:rw
```

用 `locachy-compute env start torch-probe` 启动。按[客体 SSH](#客体-ssh-与虚拟机-proxyjump)
一节设置客体账号、`sshd` 和获准访问的地址与端口。客体账号须能读取
`/input/probe.py` 并写入 `/output`；请在客体内核对权限，不要把宿主目录设为所有人可写。

在客户端用配置好的账号、地址和端口直连客体运行检查：

```sh
ssh -p GUEST_PORT GUEST_USER@GUEST_ADDRESS python3 /input/probe.py
```

每次运行使用新的输出目录。核对命令退出状态和预期数值，再通过 `scp`（或 `sftp`）
从宿主绑定的输出目录取回结果：

```sh
scp locachy-gpu:/srv/storage/experiments/work/probe-001/out/probe.txt .
```

## 组成

| 文件 | 作用 |
|---|---|
| `link/locachy-compute` | 命令行工具和守护进程：镜像、环境、原生容器、KVM 微型虚拟机、`serve`，以及作为客户端的 `remote`。 |
| `link/tailnet-ssh-client` | 受管 OpenSSH 服务（`sshd`），运行在 `locachy-net` 中：仅 Tailscale 或局域网与 Tailscale、可配置端口、可选密码认证、受管 `authorized_keys`（支持 `.pub` 文件导入、`--keys-pending` 候选审核与一次性 `--receive-key` 接收），以及主机密钥生命周期。 |
| `link/compute-client` | `service_compute` 启动脚本（容器必需）。用 `nsenter --net` 进入 `locachy-net`，再运行 `locachy-compute serve --port "$(locachy-compute port)"`。 |
| `link/locachy-pair` | 一次配对、永久信任：添加、列出、查看、撤销已配对设备，并导出令牌。 |
| `link/locachy_peers.py` | 共享的对端存储（`/etc/locachy/peers`），由 `locachy-pair`、`locachy-compute` 和 `extdisplay-broker` 共用。 |
| `link/network-client` | `locachy-net` 的入站过滤规则，包括雷电（Thunderbolt）允许名单（`tb_ifaces`、`tb_tcp_ports`、`tb_udp_ports`）、局域网 SSH 与密钥接收集合（`ssh_lan_v4`、`ssh_lan_v6`、`ssh_enroll_v4`、`ssh_enroll_v6`），以及会过期的局域网扩展显示放行条目（`extdisplay_lan_tcp` 用于连接，`extdisplay_lan_udp` 用于发现）。 |
| `progs/extdisplay-broker*.c`、`progs/extdisplay-advertise.c` | 扩展显示代理：持久对端 PSK、仅已配对模式、共享链路模式。 |

## 原生容器

每个计算环境由 LOCachy 管理一个持久的无特权 Podman 实例。请使用可启动的
系统镜像，以客体自己的 init 作为 1 号进程，不启用 Podman 的 init 辅助程序。对于完整的 rootfs 归档，导入时会找出镜像自带的 init：
SHA-256 校验通过后，按流读取归档的成员列表（即校验过的同一份数据，不解包，
不执行任何内容），依次查找 `/sbin/init` 和 `/usr/sbin/init`，文件或符号链接
都算。路径上的目录按归档自己的符号链接解析，与客体内的解析方式相同，绝不经过
宿主机；init 本身若是符号链接，不追踪其目标。找到的第一个记为镜像的
`guest_init`（两者都没有时为空）。`locachy-compute env create 名称 --image 镜像`
不带 `--init` 时，把这个路径写入环境，效果与 `--init 路径` 完全相同；设置中的
表单也用它预先填好 **Guest init path**。找不到 init 的 rootfs，在给出路径之前
`env create` 会拒绝：在 **Guest init path** 填写客体 init 的绝对路径，或用
`env create 名称 --image 镜像 --init 路径` 填写（启动前可用
`env set 名称 --init 路径` 修改）。基于 rootfs 归档的环境未设置此路径就不能
启动。对于 OCI 或 Docker 镜像归档，请留空：Podman 原样执行镜像声明的入口程序
和命令，这类归档也不记录 `guest_init`。只包含 shell 的归档不一定能启动。

正常停止再启动会保留可写根文件系统；重置或删除会丢弃它。LOCachy 更新容器运行时
的安全策略（例如取消对 `/proc/*` 的屏蔽、调整 seccomp 或用户命名空间内的能力）后，
只要 `env.json` 的启动配置指纹仍一致，已停止的容器在下次启动时就会原地更新。
`locachy-compute` 在同一存储中重建 Podman 容器，复制可写根文件系统，用 SHA-256
校验副本，再原子切换容器名称并启动。无需重置容器。

改用 Podman 以前的根文件系统和记录不会迁移。要替换原有环境，请用新的镜像名称导入
通过校验的归档，再新建环境。

用 `locachy-compute env start 名称` 启动实例，用 `locachy-compute env stop 名称`
停止实例。停止会结束整个实例，包括其中的登录会话和后台进程。退出一次登录不
会停止容器，也不影响其他客体进程。需要在退出登录后继续运行的工作，请使用
客体系统的普通工具。LOCachy 不为每次登录建立宿主 cgroup 或设置限额，也不调度
客体中的工作。

内存（`--memory`）和 CPU（`--cpu`）限额作用于整个实例。CPU 可用核数（如 `2`
或 `1.5`），也可用 cgroup v2 的 `cpu.max` 格式 `QUOTA PERIOD`（单位为微秒）。
无法应用已配置的限额时会报错。实例设置只能在停止后保存。若修改 `env.json` 后
启动配置指纹不一致，下次启动会被拒绝，不会重建容器或改动其可写根文件系统。
请恢复原有设置，或备份客体数据并明确执行 `locachy-compute env reset 名称`，再用新设置启动。
工作目录只影响本地命令；客体 SSH 登录的目录由客体账号与 OpenSSH 配置决定。

### 开机启动

`env create 名称 ... --autostart` 把环境设为随计算服务一起启动，相当于 LXD 的 `boot.autostart`；`env set 名称 --autostart` 或 `--no-autostart` 随时可以修改，因为只在服务启动时读取它。默认关闭，保存在 `env.json` 的 `autostart` 中。服务启动并开始监听用于下放 cgroup 的控制套接字后，后台线程按名称顺序像 `env start` 一样启动这些实例，Podman 以操作者身份运行，服务同时照常响应请求；已在运行的实例保持原样，某个环境在等待或重试时不会耽误其他环境。

- 启动失败时总共尝试 3 次，每次间隔 5 秒。
- 开启 GPU 直通的环境（且 `compute_gpu` 不为 `"0"`）会先等待，直到 CDI 规格定义了 GPU 设备，且其设备节点和挂载来源都已存在；从服务启动算起最多等 `LOCACHY_COMPUTE_AUTOSTART_WAIT` 秒（默认 120，须为正整数），每秒检查一次；超时后以缺少的内容作为失败原因。
- 失败原因会显示在 `status --json` 与 `env list --json` 的 `autostart_error` 中。`status --tsv` 和设置界面也会显示它，但实例状态错误优先显示。服务也会把失败原因写到标准错误输出。这条原因一直保留，直到该环境成功启动一次，或执行 `env stop 名称`、`env remove 名称`。它存放在运行目录里，所以机器重启后即清除。
- 实例之后自行退出时，不会有任何机制再次启动它。重启服务会再次启动设为开机启动的环境（已在运行的保持原样）。因此更新不会自行重启这个服务：在重启服务或重启电脑之前，packages 会把 `compute` 列在仍运行旧版本的程序里。正在运行的实例不受影响。
- 服务无法写入计算 cgroup 根目录时（没有控制套接字，见下文[无特权容器](#无特权容器)），开机时不启动任何环境。读不到环境列表时（例如 `compute_storage` 未挂载），或 `LOCACHY_COMPUTE_AUTOSTART_WAIT` 不是正整数时，一个也不启动，服务在标准错误输出中说明原因，并且在服务重启之前不会再试。

## 基础镜像

基础镜像可以从 Simplestreams v1 目录拉取、从自定义 HTTPS 链接下载，或从本地归档导入。计算环境要启动，镜像必须带自己的系统 init（见[原生容器](#原生容器)）。归档通过校验并不代表它能启动。

### Simplestreams 目录

- **格式与默认地址**：目录采用 Simplestreams v1 格式：`streams/v1/index.json` 指向 `streams/v1/images.json`。默认基础 URL 为 `https://images.linuxcontainers.org`。
- **覆盖顺序**：命令行 `--catalog URL` 优先级最高，其次是环境变量 `LOCACHY_COMPUTE_CATALOG_URL`，再次是 `/etc/locachy/rc.conf` 中的 `compute_image_catalog`，最后回退到默认值。URL 必须以 `https://` 开头，末尾斜杠会被去除。
- **架构与变体**：宿主机架构映射规则为 `x86_64` 与 `amd64` 映射到 `amd64`，`aarch64` 与 `arm64` 映射到 `arm64`，`armv7l` 映射到 `armhf`，`riscv64` 映射到 `riscv64`，`loongarch64` 映射到 `loong64`；其余机器名原样透传。`--arch` 可覆盖自动检测，`--arch all` 列出全部架构。变体默认为 `default`；`--all-variants` 列出所有变体。
- **排序与缓存**：每个产品只取最新版本。每个条目的 `release_version` 取自目录本身：发行版本以数字开头时就用它；否则取该产品自身命名空间（产品 ID 的第一段）内第一个第二段以数字开头的别名的第二段（以代号命名的发行版本对应 `操作系统/版本号` 这样的别名）；都没有时为空。目录给出的 `release` 与 `release_title` 原样保留。条目按操作系统名排序；同一操作系统内，带版本号的发行版本在前，按其中的数字从新到旧（`10` 在 `9` 前，`26.10` 在 `26.04` 前，`10-Stream` 在 `9-Stream` 前），不带版本号的排在后面，按发行版本名排列，不表示新旧；其余相同时按产品 ID。`--json` 也包含 `release_version`。解析后的目录缓存在 `<计算根目录>/catalog-cache.json`（权限 `0644`），有效期 6 小时（`21600` 秒）；`--refresh` 跳过缓存。目录不可写时静默跳过缓存写入。
- **浏览目录**：
  - `locachy-compute image catalog [--refresh] [--arch A] [--variant V] [--all-variants] [--catalog URL] [--search TEXT] [--json | --tsv]`
  - `--tsv` 每行输出一个镜像，制表符分隔，列依次为 `product_id`、`display_label`、`primary_alias`、`size_bytes`、`version`、`sha256_prefix`（16 位十六进制字符）、`catalog_host`、`os` 与 `release_title`（目录自身的名称；设置中的下载界面按 `os` 分组），以及 `release_version`（条目没有版本号时为空；见**排序与缓存**）。
- **从目录拉取**：
  - `locachy-compute image fetch REF [--name 名称] [--catalog URL] [--refresh] [--arch A] [--variant V] [--all-variants] [--sha256 HEX]`
  - `REF` 可以是产品 ID（`操作系统:发行版本:架构:变体`）、别名（`操作系统/版本号`、`操作系统/发行版本`，或目录列出的单独 `操作系统`）或以 `-` 代替 `/` 的镜像式名称（`操作系统-版本号` 转为 `操作系统/版本号`），均以 `image catalog` 列出的为准。没有针对某个发行版的简写。若引用匹配多条记录，命令报错并列出全部匹配项。
  - 默认镜像名为主别名中的 `/` 替换为 `-`（`操作系统/版本号` 得到 `操作系统-版本号`）。主别名是 `/` 段数最少的别名（段数相同时按列表顺序）。可用 `--name` 覆盖。
  - 归档通过 `curl` 经 HTTPS 下载（经 `ip netns exec` 在 `locachy-net` 内运行，该命名空间不存在时直接失败；真实宿主机 root 调用时降权为 `nobody`；带 `--disable`，重定向只允许 HTTPS，最多 5 次重定向、16 GiB、一小时）。下载后始终计算 SHA-256；若与目录记录不一致，命令失败且不保留任何镜像文件。配合目录 `REF` 传入 `--sha256` 时，该值必须与目录中的值一致，否则命令失败。

### 自定义链接与本地导入

- `locachy-compute image fetch --url https://... --name 名称 --sha256 HEX`：自定义链接必须提供可信来源的 SHA-256；下载后校验不匹配则不保留导入的镜像。
- `locachy-compute image import 名称 归档 --sha256 HEX`：提供普通归档文件和可信来源的 SHA-256，不接受目录或符号链接。交给 Podman 的归档与通过校验的内容一致：以 `/` 为根的完整根文件系统用 `image import`，OCI 或 Docker 镜像归档用 `image load`。LOCachy 不自行解包或改写客体文件的属主、链接、删除标记或启动声明。
- `locachy-compute image remove 名称`：删除镜像的记录和 Podman 里的那一份。还有环境在用的镜像不会被删除；另一条镜像记录也用到的那一份会留下。

### 校验元数据

每份新导入镜像的 `image.json` 会记录 `verification` 标记（`status --tsv` 也会输出）：

- `catalog-sha256`：从 Simplestreams 目录下载并与目录中的 SHA-256 一致。目录信任仅依赖 HTTPS，未做 OpenPGP 签名校验。
- `user-sha256`：操作者传入 `--sha256` 且校验一致。

`image.json` 还会保存 `sha256`（计算得到的归档哈希值），目录拉取的镜像还会记录 `catalog_product`、`catalog_version` 和 `catalog_url`。

## 客体 SSH 与虚拟机 ProxyJump

启动计算环境后，连接客体自己的 OpenSSH 服务：

```sh
ssh -p GUEST_PORT GUEST_USER@GUEST_ADDRESS
```

把占位值换成客体已配置的地址、端口和账号。在客体中设置账号和公钥，并在客户端
接受密钥之前核对客体 SSH 主机密钥。客体必须明确配置 `sshd` 及监听地址和端口，
既有网络策略也必须允许访问。默认不开放端口，`--net none` 没有客体 SSH 地址。
宿主的 SSH 密钥和端口与客体分开。直连客体不需要在宿主上执行 `sudo`。

节点操作者可用 `locachy-compute shell --kind env 名称` 或
`locachy-compute run 名称 -- 命令...` 打开本地维护终端或直接执行单条命令；
两者在需要时先启动实例，再经由 `podman exec` 直接进入（`run` 不分配
TTY），并返回客体命令的真实退出码。普通会话与后台任务请直连客体 OpenSSH；
LOCachy 不在宿主维护作业队列或命令监督进程。
联网的容器要从处在 `locachy-net` 中的会话启动和进入。如果在 **设置 → 网络 → 终端 →
终端联网** 关闭了终端的网络（`term_network="0"`），请在 LOCachy 终端里加 `sudo` 运行。

- `locachy-compute shell --kind vm 名称` 通过回环 SSH 端口连接运行中的微型虚拟机；`--console` 则连接 QEMU 串口套接字，按 `Ctrl+]` 脱离。
- 在 `--net user` 下，`vm create` 会自动分配仅绑定回环的 SSH 转发（`hostfwd=tcp:127.0.0.1:<端口>-:22`，在 `2222..2999` 中自动选取，或使用 `--ssh-port` 指定，`--ssh-port 0` 则禁用；可选 `--ssh-user`）。它从不绑定 `0.0.0.0`。
- `locachy-compute ssh-config [--host IP] [--user 用户] [--port 端口] [--prefix 前缀] [--json]` 为客户端生成宿主 SSH 和虚拟机 `ProxyJump` 配置。客户端 SSH 配置生成器现在只包含宿主和虚拟机条目；客体 SSH 需在客体中单独配置并核对。

## 无特权容器

Podman 以计算节点操作者的身份在用户命名空间中运行。客体 root 映射到宿主上的
非特权身份，从属 ID 来自操作者在 `/etc/subuid` 和 `/etc/subgid` 中的分配。
客体 setuid 工具不能因此取得新的宿主身份。宿主服务准备运行目录并下放实例
cgroup；Podman 自己管理镜像和容器存储中的文件。服务不使用特权或 rootful
Podman，也不为登录配置宿主 `sudo` 规则。LOCachy 不强制给客体根文件系统加
`nosuid`，也不强制整个客体使用 `no_new_privs`。

无论计算存储在系统盘上，还是在支持 POSIX 的 Linux 卷（`btrfs`、`ext4`、`xfs`）上，
客体内的 `sudo`、`newuidmap` 等 setuid 工具和嵌套的无特权容器都能就地使用。
具体能否使用还取决于客体镜像、ID 映射和内核支持。受管副盘卷 `/srv/storage/<名称>` 及其
在 `~/Drives/<名称>` 下的投影仍以 `nosuid,nodev` 挂载。在这类副盘卷上，LOCachy 只把
`<base>/podman` [绑定挂载到它自身](STORAGE.zh.md#挂载选项)，设为私有挂载点，保留
`nodev`，去掉 `nosuid`。去掉 `nosuid` 前，LOCachy 会逐级检查路径不跟随任何符号链接、
核实目录属主为操作者且权限为 `0700`，并扫描目录树，拒绝嵌套挂载、操作者及其从属 ID
范围之外的 setuid/setgid 文件，以及宿主命名空间的文件能力（只允许限定在操作者名下的
v3 命名空间文件能力）。卷上的 `data/`、`vms/` 和其他用户文件仍受
`nosuid,nodev` 限制。

如果挂载变更前操作者的 Podman 挂载命名空间就已存在，只需把正在运行的容器都停一次，
让 Podman 用 `podman system migrate` 刷新命名空间；这不会移动存储。设置界面和
`locachy-compute status` 会报告当前 Podman 存储是否仍受 `nosuid` 限制；若 Podman 的挂载
命名空间仍在，则以其中看到的状态为准（JSON 字段 `storage.nosuid`，TSV 字段 `storage_nosuid`）。

系统容器启动时使用 `--security-opt=unmask=/proc/*`、
`--security-opt=seccomp=unconfined`、`--cap-add=SYS_ADMIN` 和
`--cap-add=NET_ADMIN`（均仅限无特权用户命名空间内），让客体内的
`newuidmap`/`newgidmap` 可以为非 root 客体用户的子用户命名空间写入映射，让新建的
PID、挂载和网络命名空间可以挂载自己的 `/proc` 并拉起回环接口，并正常使用常规内核
系统调用（如 `io_uring`），同时不赋予对宿主或 `locachy-net` 网络命名空间的修改权限。
`--privileged=false` 和独立的 PID、IPC、UTS、cgroup 命名空间均保留，原先屏蔽的
`/sys/*` 路径也继续屏蔽；只要上级 cgroup 提供 `pids` 控制器，宿主也会与
`cpu`、`memory` 一并下发。对于会在 `/proc/*` 上叠加挂载文件的厂商 CDI 生成器（例如
NVIDIA 的 `disable-device-node-modification` 钩子覆盖 `/proc/driver/nvidia/params`，
会导致内核 `mnt_already_visible()` 拒绝子用户命名空间挂载 `/proc`），已在
`link/gpu-drivers.json` 中跳过该钩子，因为无特权客体本来就无法创建设备节点。应用
容器的安全设置不变。

计算服务首次为操作者分配或扩充从属 UID 和 GID 范围时，按 262,144 个 ID 配置
（至少 65,536 个）。在没有实例运行时扩充已有范围，会保持既有条目不变，仅用
`usermod --add-subuids` 和 `--add-subgids` 追加空闲从属 ID（即便 `locachy-docs` 等
操作者进程正在运行也能成功），既不移动已有文件属主，又能由无特权 Podman 按顺序合并映射。
这样，客体用户常用的从属 ID 范围能落在外层用户命名空间的映射内，又不会与客体系统账号或
动态分配的 UID 重叠。

客体对挂载的宿主路径和设备的访问受操作者的宿主权限和绑定配置限制。

## 锁

每个环境（`envs/名称/env.lock`）和每台微型虚拟机（`vms/名称/vm.lock`）各有一把排他的 `flock(2)` 锁。锁文件是权限为 `0600` 的普通文件，用 `O_NOFOLLOW` 和 `O_CLOEXEC` 打开；遇到符号链接直接拒绝。锁只覆盖对环境或虚拟机本身的改动，且只在这一改动期间持有；会话和运行中的命令从不持有它。已启动虚拟机的 QEMU 在运行期间持有该虚拟机的锁。

- **改动时取锁。** `env start`、`env stop`、`env reset`、`env remove`、`env set`、本地命令启动实例，以及开机启动，都要取环境的锁；`vm start`、`vm run`、`vm reset`、`vm remove` 取虚拟机的锁。环境的改动遇到同一环境的并发改动时最多等待 30 秒，然后报 `env busy: 名称 (held by pid N)`。虚拟机的操作锁不等待：锁被占用时，另一项改动会报 `vm busy: 名称 (held by pid N)`。后台虚拟机还在等待辅助进程或 QMP 时，`vm stop` 可以取消启动，等启动清理完再继续。
- **客体会话不持有生命周期锁。** 直连 SSH 和客体进程不持有宿主的环境锁。
- **由内核释放。** 持有锁的进程一旦退出（包括被强制结束），锁就随之释放，因此没有需要清理的残留锁。
- **运行中拒绝。** 实例运行时，`env reset`、`env remove`，以及修改实例设置（`env set --gpu`、`--net`、`--memory`、`--cpu`、`--init`、`--mount`、`--volume`、`--device` 及适用的 `--clear-` 选项；同样的列表换个顺序不算修改）都会被拒绝，并说明原因：`env 名称 is running ... stop it first: locachy-compute env stop 名称`（即先执行 `env stop`）。运行中的虚拟机，`vm reset` 与 `vm remove` 仍会先停止它。
- **只读命令不取锁：** `status`、`env list`、`image list`、`vm list`、`ssh-config`、`gpu-probe`、`storage [--json]`、`remote`。实例运行时它们照常可用。
- **每条命令最多持有一把环境锁。** 镜像导入与删除、创建环境和虚拟机，以及可写绑定检查，使用存储锁 `<计算根目录>/images.lock`，而不是第二把环境锁。取锁顺序固定为先环境或虚拟机的锁，再存储锁。将通过校验的归档交给 Podman 导入时也持有存储锁。客体会话不持有这些锁。

### 可写的主机绑定

- 主机挂载（`--mount`）和虚拟机目录共享（`--share`）默认只读，需要写入时显式写 `:rw`。受管存储卷（`--volume`）保持原有默认值 `rw`。
- 可写绑定（`:rw`）的主机路径，如果与另一个环境、某台虚拟机或某个运行中的实例（它的主机挂载和受管存储卷）已可写绑定的路径相同或互相包含，就会被拒绝。两个受管存储卷绑定同一个卷是允许的，这正是 `shared` 角色的含义。
- 本规则之前写入的记录保留原来保存的模式；其中的可写绑定在下次启动时检查。

## 重置与数据

- `locachy-compute env reset 名称` 丢弃已停止实例的可写根文件系统，不改变基础镜像或挂载的数据集。先用 `env stop 名称` 停止实例，再备份客体数据，然后重置。
- 主机数据用 `--mount 主机路径:容器路径[:ro|:rw]` 挂载（未写 `:rw` 时只读），或在创建环境时用 `env create --mount` 写入配置。与其他可写绑定重叠的可写绑定会被拒绝（见上文[锁](#锁)）。允许任何已存在的绝对路径，例如 `/mnt/nvme/...`、`/data/...`、角色为 `shared`/`compute` 的 `/srv/storage/<卷名>` 或 `<计算根目录>/data/...`。以下位置禁止挂载：`/`、`/proc`、`/sys`、`/dev`、`/srv/storage` 根目录及其下仅限桌面的 `data` 卷、对端存储、计算根目录（其 `data/` 子目录除外）、`/run/locachy/compute`，以及扩展显示代理的状态目录。两个路径都不能含制表符、换行、NUL 字节或 `..` 路径段。
- 由 `locachy-storage` 管理的多盘存储卷（见 `tools/STORAGE.zh.md`）可在 `env create` 或 `run` 中按卷名绑定：`--volume 卷名[:容器路径[:ro|rw]]`（默认容器路径为 `/volumes/卷名`，默认 `rw`）。绑定时按 `/etc/locachy/volumes.json` 校验，仅允许角色为 `shared` 或 `compute` 且已挂载在 `/srv/storage/卷名` 的卷，仅桌面使用的 `data` 卷会被拒绝。
- 挂载和存储卷由节点操作者在环境上设置。通过 SSH 运行命令行工具的操作者使用与节点本地操作者相同的挂载控制。

### 计算存储

`/etc/locachy/rc.conf` 默认设为 `compute_storage=""`，因此 `images/`、`envs/`、
`vms/`、`data/` 和 Podman 的持久存储（`podman/`）都在系统盘的
`/var/lib/locachy/compute` 下。选择已挂载的 `compute` 或 `shared` 卷后，存储目录为
`/srv/storage/<卷名>/locachy-compute`。显式设置了 `LOCACHY_COMPUTE_BASE` 时以它为准。
所选卷未挂载时会报错，不会退回系统盘。
`locachy-compute storage [--json]` 和可选 API 的 `GET /v1/health`（`storage_volume`、
`compute_base` 字段）会报告当前使用的存储位置。

在写入计算存储之前，用 `locachy-storage set-compute-storage NAME|none` 选择默认位置。
`none` 表示使用系统盘。指定卷名时，该卷必须已挂载，角色为 `compute` 或 `shared`，并使用支持
POSIX 且未在超级块层面启用 `nosuid` 的 Linux 文件系统（见[挂载选项](STORAGE.zh.md#挂载选项)）。
这个命令不会搬动数据；如果当前存储已有内容，或者有计算容器或虚拟机在运行，就会拒绝更改。
环境、镜像和虚拟机都删除后，存储就算空的；Podman 自己留下的文件不算内容，也不会移走。

手动用 `locachy-storage umount` 卸载计算存储所在的卷时，命令会独占维护锁；若仍有计算容器或
虚拟机在运行，就拒绝卸载。否则先卸载 `<base>/podman`，再卸载卷。运行中的系统不会把仍由
`compute_storage` 指定的卷改为 `data`，也不会解除登记。请先清除该设置或改选其他位置。

## 设备

`env create 名称 ... --device 主机路径[:容器路径]`（可重复）给环境一个主机字符设备：`主机路径` 必须是字符设备（其他一律拒绝）；它是符号链接时，保存和绑定的是它指向的节点；含 `:` 的主机路径无法保存，会被拒绝。`容器路径`（默认为原样给出的主机路径）是它在环境中出现的位置。设备保存在环境的 `env.json` 里，实例启动时重新检查并绑定（节点已不存在或不再是字符设备时启动失败），通过 Podman 的 `--device` 选项交给容器。`env set 名称 --device 主机路径[:容器路径]` 添加或替换一项（按容器路径区分），`--clear-devices` 全部清除；和其他实例设置一样，实例运行时拒绝修改设备；改变启动配置可能需要明确重置（见上文[原生容器](#原生容器)）。能否使用设备取决于操作者在宿主机上的权限和 Podman 的用户命名空间（见上文[无特权容器](#无特权容器)）。例如，环境里的 FUSE 文件系统需要以这种方式交出主机的 FUSE 设备。TUN 设备并不能让环境变成 VPN：使用 `--net locachy-net` 时，环境在该命名空间上没有 `CAP_NET_ADMIN`；使用 `--net none` 时，环境没有网络。`status --json` 与 `status --tsv` 环境行的设备列会列出这些设备。

## GPU

GPU 直通使用 [容器设备接口](https://github.com/cncf-tags/container-device-interface/blob/main/SPEC.md)（CDI），这是各容器运行时共用、与厂商无关的接口。`locachy-compute` 先后读取 `/etc/cdi` 与 `/var/run/cdi` 中的全部 CDI 规格文件（`.json`、`.yaml`、`.yml`）；两处有同名设备时，按 CDI 规范以后者为准。厂商工具默认生成 YAML，因此计算模块会安装 `python-yaml`（`link/modules.json` 中的 `compute` 模块）；若它缺失，YAML 规格会被报告并跳过，绝不当作空规格读取。代码里不出现任何 GPU 厂商、驱动、设备路径或库的名字。

规格由 `locachy-pkg` 自动生成，不需要手动运行厂商工具。`locachy-pkg cdi-refresh` 会为每块 GPU 运行其绑定的内核驱动所对应的 CDI 生成工具，设置写在 `link/gpu-drivers.json` 的 `cdi_refresh` 一节：NVIDIA Container Toolkit 的 `nvidia-ctk cdi generate`（厂商自带的刷新服务也这样运行，先执行设备节点一步），以及 AMD 的 `amd-ctk cdi generate`。规格写入 `/var/run/cdi`，每次启动都会重新生成，因此重启后不保留旧文件。刷新在计算服务开始提供服务之前运行（`link/compute-client`），并且在 `service_compute` 开启期间，每次软件包变更之后也会运行（pacman 在软件包变更后执行的重建钩子，调用 `locachy-pkg rebuild`）。在计算模块已声明且存在该 GPU 时，生成工具所在的软件包会作为依赖项安装并保留（运行中的主机上执行 `sudo locachy-pkg sync` 即可安装）。生成失败（软件包缺失、某一步出错、超过时限）时，原因会写入服务日志，也可由 `locachy-pkg cdi-refresh` 查看；原有的规格文件保持不变，服务照常启动。手写的规格放在 `/etc/cdi`。驱动是手动加载的，需要运行 `sudo locachy-pkg cdi-refresh`。目前刷新只用测试用的假生成工具验证过，尚未在真实 GPU 和厂商生成工具上运行。

使用 `--gpu` 且已启用直通时，LOCachy 对每类 CDI GPU 优先选 `all` 设备；没有
`all` 时选择该类列出的全部设备。把所选 CDI 名称以 `--device` 交给 Podman，由
Podman 应用规格中的改动。缺少必需的规格、设备节点或挂载来源时会报告；设备是否能用须在
客体内检查。`compute_gpu="0"` 时拒绝显式的 `--gpu`；已有的 GPU 环境在此配置下
启动时会提示不会交出 GPU。若这改变了已有实例的启动配置，工具会拒绝启动，
不会替换原实例。

- `locachy-compute gpu-probe [--json]`：列出规格目录、全部 CDI 设备、`--gpu` 会交出的设备以及规格错误。
- `locachy-compute gpu-test 环境名`：带 `--gpu` 运行该环境，并在容器内检查每个设备节点是可读的设备、每个挂载都存在（逐个路径输出 `OK` 或 `FAIL`，全部存在时才以 0 退出）。它不依赖任何厂商工具。

## KVM 微型虚拟机

`locachy-compute vm create 名称 --disk 基础.qcow2 [--share 目录:标签[:ro|rw]] [--volume 卷名[:标签[:ro|rw]]] [--cloud-init 种子.img]` 会创建写时复制的覆盖层（`qemu-img create -b 基础 -F qcow2`；目录共享未写 `:rw` 时只读）。`vm start` 运行本机架构的 QEMU（`qemu-system-x86_64`，ARM64 上为 `qemu-system-aarch64`）：若存在 `/dev/kvm`，加上 `-enable-kvm`，否则使用 TCG。它提供 `virtio-blk-pci` 磁盘、串口控制台套接字、监视器套接字、QMP 套接字，以及可选的 cloud-init。`vm reset` 丢弃覆盖层并新建一份，恢复干净状态。每台虚拟机运行在自己的 cgroup 中：`/sys/fs/cgroup/locachy-compute/vm-名称`。

在 ARM64 宿主机上，基础镜像必须是能通过 UEFI 启动的 ARM64 镜像。必须先装好对应的 UEFI 固件（`aarch64` 版 edk2，`compute` 组件不会安装它），否则虚拟机会被拒绝启动；UEFI 变量也不会保存。机器类型是 `virt` 而不是 `q35`，其他不同之处见 [VM-APPS.zh.md](VM-APPS.zh.md) 的“ARM64 宿主机”。目前还没有在 ARM64 宿主机上实际运行过虚拟机。

**虚拟机的进程以它自己的 uid 运行。** QEMU、virtiofsd 和 `qemu-img` 始终以虚拟机的 uid（应用 uid，即 `LOCACHY_COMPUTE_APP_UID`）运行，由 root 启动时也一样（`vm create`、`vm reset`、`vm start`、`vm run`）：`setpriv` 让它们使用这个 uid 和它的主组，另加 `/dev/kvm` 的属组，并设置 `no_new_privs`。客户机的磁盘、基础镜像的后备链、cloud-init 镜像和共享目录都写在 `vm.json` 里，而这个 uid 可以改写 `vm.json`，所以 root 不能用自己的权限去打开它们：QEMU 和 `qemu-img` 以这个 uid 的身份打开。覆盖层通过已打开的目录描述符在虚拟机目录里新建（`O_EXCL`，不跟随符号链接），`qemu-img` 也经由这个描述符写入。

**记录。** `vms/` 的权限为 `0700`，属于操作者；root 创建它时就这样设置。记录通过目录描述符读取，不跟随符号链接，也不会卡在 FIFO 上。`vm list`、`env list` 和 `image list` 会在标准错误输出中逐条列出跳过的记录及原因（当前用户无权读取的记录只提示一次）。任何要用到虚拟机 `vm.json` 的命令（包括以 root 运行的）都会先检查它：`name` 与所在目录名不一致，或 `overlay_disk` 不是该目录下的 `overlay.qcow2` 的记录会被拒绝，并说明原因（`vm stop` 和 `vm remove` 仍可处理它）。共享条目缺少绝对路径的 `host`（存储卷则是 `name`）、`tag` 不合规，或 `mode` 不是 `ro` 或 `rw` 时，虚拟机启动会被拒绝，并指出是哪台虚拟机、哪一条以及缺什么。

基础镜像继续是只读 qcow2，每台虚拟机保留一份写时复制覆盖层，通过独立 iothread 挂到 `virtio-blk-pci`（计算虚拟机不使用模拟 NVMe）：

```
-object iothread,id=iothread0
-drive file=/var/lib/locachy/compute/vms/名称/overlay.qcow2,format=qcow2,if=none,id=hd0,cache=none,aio=io_uring,discard=unmap
-device virtio-blk-pci,drive=hd0,iothread=iothread0
```

在禁用 io_uring 的主机上（例如 `kernel.io_uring_disabled`），可设 `LOCACHY_COMPUTE_AIO=threads`；默认使用 `io_uring`。

目录共享（`--share`）和存储卷（`--volume`，见 `tools/STORAGE.zh.md`）默认走 **virtiofs**。每个共享由 `locachy-compute` 以虚拟机自身的 uid 启动一个 `virtiofsd` 进程，QEMU 客户机内存改为共享 memfd。对于包含一个只读目录共享与一个存储卷的虚拟机，x86-64 上的 QEMU 参数为：

```
-object memory-backend-memfd,id=mem,size=1024M,share=on
-machine q35,accel=kvm,memory-backend=mem
-chardev socket,id=vfs0,path=/run/locachy/compute/vm-名称/vfs-0.sock
-device vhost-user-fs-pci,queue-size=1024,chardev=vfs0,tag=datasets
-chardev socket,id=vfs1,path=/run/locachy/compute/vm-名称/vfs-1.sock
-device vhost-user-fs-pci,queue-size=1024,chardev=vfs1,tag=vol-shared
```

对应 `virtiofsd` 先于 QEMU 启动，且套接字就绪后才拉起 QEMU：

```
virtiofsd --socket-path=/run/locachy/compute/vm-名称/vfs-0.sock --shared-dir=/data/dataset --sandbox=namespace --cache=auto --readonly
virtiofsd --socket-path=/run/locachy/compute/vm-名称/vfs-1.sock --shared-dir=/srv/storage/vol-shared --sandbox=namespace --cache=auto
```

仅对 `:ro` 共享加上 `--readonly`。virtiofs 是唯一的目录共享方式（不使用 9p）。

- **身份映射**：非特权用户下 `--sandbox=namespace` 会由 virtiofsd 自行建立用户命名空间并将调用者 uid 做一对一映射（见上游 `virtiofsd/src/sandbox.rs`），不依赖 `/etc/subuid`，也不传 `--translate-uid`。客户机看到属主为 uid 1000 的文件仍是 uid 1000，其余主机 uid 显示为 `nobody`，客户机 root 写入不做重映射。尚未在真实硬件上跑过真正的 virtiofsd。
- **生命周期**：`vm run` 和 `vm start` 先启守护进程再启 QEMU，QEMU 退出后再停止守护进程；启动中途失败会清理已启动的进程。`vm stop` 先停 QEMU，让客户机的写入先落到磁盘和共享目录，再停守护进程，最后处理虚拟机 cgroup 里剩下的进程。它在 cgroup `vm-名称` 中按进程名（本机架构的 QEMU，以及 virtiofsd 程序的文件名）找到 QEMU 和守护进程，每个都经核对过的 pidfd 处理：QEMU 先收到 TERM（随后 CONT），最多有 5 秒退出；然后守护进程收到 TERM（随后 CONT），最多 2 秒；之后停止并删除整个 cgroup。QEMU 在 5 秒内没有退出时，整个 cgroup 会被一次性结束（`cgroup.kill`），结果中带有 `killed` 说明，指出 QEMU 尚未写出的客户机数据已经丢失。运行目录里的 `qemu.pid` 和 `virtiofsd.pids` 操作者可以改写，事后会被删除；真正的 root 从不按其中的进程号发信号。只有非 root 的调用者会向这些文件里记录的进程发信号，而且是经身份核对的 pidfd（内核只允许它操作自己的进程）：没有该虚拟机的 cgroup 时（测试中没有 cgroup 的情况），它就这样先停自己的 QEMU，再停 `virtiofsd.pids` 中列出的守护进程。之后仍在运行的 QEMU 是在 `vm-名称` 之外运行的（在其应用 cgroup 中的 `vm run`），`vm stop` 会拒绝它：请从它的应用停止。
- **环境变量**：`LOCACHY_VIRTIOFSD` 指定二进制（默认先查 `PATH` 中的 `virtiofsd`，再依次找 `/usr/lib/virtiofsd`、`/usr/libexec/virtiofsd`、`/usr/bin/virtiofsd`）；`LOCACHY_VIRTIOFSD_SANDBOX` 可取 `namespace`、`chroot`、`none`；`LOCACHY_COMPUTE_APP_UID`（默认 1000）决定 root 把虚拟机文件交接给哪个 uid；`LOCACHY_COMPUTE_KVM=0` 强制 TCG。

前台运行与导出为应用：

- `locachy-compute vm run 名称 [--display none|gtk|sdl] [--qmp-sock 路径]` 在前台运行 QEMU，其 `virtiofsd` 进程作为子进程跟随存活，收到 SIGTERM/SIGINT 转发给 QEMU 触发关机。该命令不建 cgroup，`locachy-app` 把它放进 `app_名称` cgroup，`virtiofsd` 自动继承同一分组。`--display gtk|sdl` 会附上 `virtio-vga`（ARM64 上为 `virtio-gpu-pci` 和 `usb-kbd`）、`qemu-xhci` 和 `usb-tablet`，并在显示参数中加上 `window-close=off`：关闭窗口（其按钮、顶栏、概览）既不会让 QEMU 退出，也不会切断客户机电源。QEMU 的 `-name` 为 `locachy-compute[名称]`，窗口标题带有它：GTK 为 `QEMU (locachy-compute[名称])`，SDL 为 `QEMU (locachy-compute[名称]-N)`，桌面据此把该虚拟机应用的窗口与其他 QEMU 窗口区分开（见 `base/open.c` 的 `open_window_matches`）。
- `locachy-compute vm export-app 名称 [--app-name 应用名] [--display gtk|sdl] [--freeze qmp|none] [--network 0|1]` 写入 `/etc/locachy/containers/应用名.conf`（默认 `vm-名称`；应用名只含 `[A-Za-z0-9._-]`，最长 63 个字符，不能以 `window-` 开头），含 `vm="1"`、`vm_kind="compute"`、`vm_name`、`vm_display`、`vm_freeze` 和 `network`（新文件未给出时为 `gtk`、`qmp`、`0`），经由共享的加锁事务（`应用名.conf.lock`）写入。再次导出只修改给出的值，其余各行原样保留；若该文件不是这台虚拟机的主屏幕应用，则拒绝写入。`locachy-app` 会直接读取这些键（`link/locachy-app` 中的 `vm_command` / `vm_check_keys`）。在真实宿主机 root 下，它准备属主为 uid 1000 的 `/run/locachy/compute/vm-<vm_name>`，并在 `app_应用名` 中以 uid 1000 启动 `locachy-compute vm run <vm_name> --display <display> --qmp-sock <sock>`（见 [VM-APPS.zh.md](VM-APPS.zh.md)）。

以 uid 1000 运行虚拟机时的路径权限（`vm run` 路径上无需 root）：

| 路径 | uid 1000 所需权限 |
|---|---|
| `LOCACHY_COMPUTE_RUN`（`/run/locachy/compute`） | 可穿越：`compute-client` 每次启动都把它设为 `0711`，uid 1000 无需列出目录即可进入自己的 `vm-名称`。除非它是属主为 root、组和其他用户都不可写的目录（不是符号链接），否则 root 会拒绝它并说明原因（修复办法：对它执行 `chown root` 和 `chmod go-w`，或删除它让程序重新创建）。uid 1000 不能在其中创建 `vm-名称`，所以要事先创建属主为 uid 1000 的 `vm-名称` 目录（非本 uid 属主时 `vm run` 会拒绝） |
| 运行目录 `…/compute/vm-名称/` | 由 uid 1000 运行时：属主为它，权限 `0700`（`vm run` 会设置）。由 root 运行时（`vm start`，或以 root 运行 `vm run`）：属主 root，属组为 uid 1000 的主组，权限 `1770`，这样以 uid 1000 运行的 QEMU 和 virtiofsd 能在其中创建套接字，而粘滞位让 root 的文件（日志、`qemu.pid`、`virtiofsd.pids`）不受 uid 1000 改动。root 在其中重新创建自己的日志（`O_EXCL`，不跟随符号链接） |
| 存储中的 `vms/` | 属于操作者（uid 1000），权限 `0700` |
| 虚拟机目录 `…/compute/vms/名称/` | 属主 uid 1000（真实 root 执行 `vm create`、`vm reset` 时自动交接） |
| `vm.json` | 属主 uid 1000，权限 0600 |
| `overlay.qcow2` | 属主 uid 1000（读写） |
| `--disk` 基础镜像 | uid 1000 可读 |
| `--share` 目录与存储卷目录 | uid 1000 可读写 |
| `/dev/kvm` | 属组 `kvm` |
| 本机架构的 QEMU、`virtiofsd` | uid 1000 可执行 |
| `/etc/locachy/containers/应用名.conf` | root 写入（`export-app`），`locachy-app` 可读 |

仍需要 root 的有：`vm start` 和 `vm stop`（虚拟机的 cgroup `vm-名称` 和它的运行目录属于 root）、`export-app`（它写入 `/etc/locachy/containers`），以及 `locachy-app` 中应用的 cgroup 和虚拟机运行目录。从主屏幕启动已停止的计算虚拟机时，系统会在持有虚拟机操作锁的情况下把运行目录交回前台用户。`vm create` 和 `vm reset` 只在真实主机上需要 root，用来把虚拟机目录、覆盖层和 `vm.json` 交给 uid 1000。root 不运行任何虚拟机进程：QEMU、virtiofsd 和 `qemu-img` 在任何情况下都以 uid 1000 运行。

## Cgroup

宿主在下放的 cgroup v2 子树中管理整个计算实例，限额也作用于整个实例。客体在
其中自行管理进程。宿主不为每次 SSH 会话建立子组，也不为单次会话设置 CPU 或
内存限额。无法取得所需 cgroup 或应用已配置的限额时会报错。

现有服务与虚拟机分组（`/sys/fs/cgroup/locachy-compute/` 下的 `service` 和
`vm-名称`）仍与桌面的 `app_*` 分组分开。

`locachy-compute` 启动的每个 Podman 客户端都在 `/sys/fs/cgroup/locachy-compute/` 下的共用分组 `podman` 里运行。无特权运行的 Podman 会为操作者的用户命名空间留一个常驻的暂停进程，这个进程会留在启动它的那个分组里；客户端在这里启动，它就不会落进某个 SSH 会话或某个程序的分组。这个分组不放环境的工作：实例仍在 `env-名称`，虚拟机仍在 `vm-名称`。更新等待重启时，它不算“还开着的东西”。root 自己移进去；操作者由计算服务移进去，所以操作者运行会调用 Podman 的命令（`status`、`env list`、`env stop`、`env reset`、`env remove`、导入和删除镜像）时，需要 `service_compute` 正在运行，否则会说明原因。

### 如何判断计算环境是否空闲

进程 1 与 `locachy-config compute activity` 共用 `base/compute-activity.c` 中的检查逻辑。
如果容器的 cgroup 下有 `init.scope`、`system.slice` 和 `user.slice`，就按 systemd 的布局检查。

- **用户会话和服务。** 客体使用 `pam_systemd` 时，登录会向 systemd-logind 登记，
  进程进入 `user.slice` 下的 `session-*.scope`。有进程的会话组里如果有 `sshd` 或
  `sshd-session`，就算一个活跃的 SSH 会话；两者都没有，则算仍在后台运行的会话，
  比如退出登录后留下的 `tmux`、`nohup` 任务或虚拟机。`user@UID.service` 下不在
  `init.scope` 里的进程算作用户服务。仅用 `loginctl enable-linger` 让用户服务管理器常驻，
  如果没有用户服务在运行，也没有别的活动，容器仍算空闲。本地 `podman exec` 命令和维护终端也算活动。
- **`user.slice` 之外的任务。** 还会检查 `system.slice/ssh*.service` 或
  `system-ssh*.slice` 下额外的 SSH 进程，并通过 `/proc` 查找客体进程是否仍打开着 GPU 或计算加速器的字符设备。
  识别的设备包括 Linux DRM 渲染节点（`/dev/dri/renderD*`）、Linux 计算加速器节点（`/dev/accel/*`），
  以及类型为 `*/gpu` 的 CDI 规格中声明的 `/dev/...` 设备节点。客体通过 `systemd-inhibit` 持有的
  `block` 锁（包括 `block-weak`）记录在 `/run/systemd/inhibit` 中：`shutdown` 对应更新所需的重启，
  `sleep` 对应睡眠请求。即使 CPU 或 GPU 占用率很低，只要还有会话、后台进程、打开的 GPU 设备或相应的锁，
  就不能按空闲处理。

有计算任务在运行时，合盖或手动请求睡眠都不会让宿主机睡眠。合盖仍按设置锁屏，电量告急时仍会休眠或关机。
如果没有任务，也没有针对相应操作的锁，systemd 计算容器不会阻止睡眠或推迟[更新所需的重启](UPDATES.zh.md#更新何时生效)。
不具备 systemd 布局的容器和 KVM 微型虚拟机（`vm-NAME`）只要在运行，就算忙碌。

如果系统服务只用 CPU、又不在 SSH 会话里运行（例如 `cron` 任务），可在客体内用
`systemd-inhibit --what=sleep:shutdown COMMAND`（或直接用 `systemd-inhibit COMMAND`）启动任务，
避免任务执行期间宿主机睡眠或为更新而重启。

`service_compute` 启动后，会以 root 身份通过本地控制套接字响应操作者的活动查询。
服务未运行时，普通用户执行 `locachy-compute status`，可能读不到映射到从属 UID 的进程的 `/proc/<pid>/fd`。
如果没有发现其他活动，但没能检查 GPU 是否被占用，摘要会显示 `idle (GPU unchecked)`，JSON 的
`activity` 对象中则显示 `"busy": null`，不会把未经检查的情况当作已经确认空闲。

## 配对

默认不配对。在你添加之前，没有任何设备会被信任。

```sh
locachy-pair init
locachy-pair add --name "工作用 Mac" --scope extdisplay,compute   # 在终端确认一次（脚本加 --yes），并打印一次性令牌
locachy-pair list
locachy-pair revoke "工作用 Mac"
```

- 存储位于 `/etc/locachy/peers/`（目录权限 `0700`，文件权限 `0600`）。`host.json` 保存稳定的 `host_id`；`host-cert.pem` 与 `host-key.pem` 保存节点的 ECDSA P-256 身份（自签名，有效期 20 年）。每个 `peers/对端ID.json` 保存一台已配对设备的信息：它的权限范围、扩展显示用的 PSK（16 字节），以及在 `compute` 范围下它出示的证书。
- `add` 只打印一次 `locachy-pair-v1:` 令牌。对于 `compute` 范围，令牌中包含客户端证书和私钥，因此只需把它复制到客户端一次。节点本身不保存这把私钥。
- `add --psk-stdin` 从标准输入读取扩展显示 PSK（一行，32 个十六进制字符），代替 `--psk-hex`，这样密钥不会出现在任何命令行中。标准输入中有其他内容时会拒绝并说明原因。主机输入配对码后经你同意，或你在线缆上选择记住它时，扩展显示接收端就用这种方式保存该主机（`--scope extdisplay --no-client-cert`），并立即生效。
- 已配对设备一直有效，直到 `revoke` 删除它的文件。不会自动重新配对。撤销在下一次连接时生效：计算服务器在存储变化时重建信任列表，扩展显示代理则在每次尝试时重新读取存储。
- 权限范围彼此独立。只有 `extdisplay` 范围的设备会被计算接口拒绝；只有 `compute` 范围的设备无法打开扩展显示会话。

## 控制接口

除容器所需的宿主准备工作外（见上文[无特权容器](#无特权容器)），`locachy-compute serve`（由 `service_compute` 启动）还提供**可选的** HTTPS 控制接口，端口为 `compute_port`（默认 27184，`locachy-compute port` 输出实际使用的端口），使用 TLS 1.3，并强制要求客户端证书：

- 服务器只信任权限范围为 `compute` 的已配对设备的证书。若没有任何已配对设备，所有握手都会失败。
- 它只绑定到 `tailscale0` 的地址；当 `compute_bind_tb="1"` 时，还绑定到 `thunderbolt-net` 接口的 IPv6 链路本地地址。它从不绑定 `0.0.0.0` 或 `::`。
- 客户端按指纹固定服务器证书（对照客户端 `peer.json` 中的 `host_cert_sha256` 检查连接所出示的证书）。

接口：`GET /v1/health`、`GET /v1/envs`、`POST /v1/envs/名称/stop`（`remote env-stop 环境名`）、`POST /v1/envs/名称/reset`、`GET /v1/vms`、`POST /v1/vms/名称/start`、`POST /v1/vms/名称/stop`、`POST /v1/vms/名称/reset`。

从另一台机器访问：

```sh
locachy-compute remote --creds-dir ./work-mac --host 100.x.y.z health
locachy-compute remote --creds-dir ./work-mac --host 'fe80::1%tb0' envs
```

## 网络：Tailscale 与可选雷电

通过 Tailscale 管理宿主和直连客体 OpenSSH 是两条不同的路径。计算服务运行在
`locachy-net` 中；`compute-client` 用
`nsenter --net=/run/netns/locachy-net` 进入该命名空间，而不是
`ip netns exec`。后者会挂载新的 `/sys` 并隐藏 `/sys/fs/cgroup`；
`nsenter` 只切换网络命名空间，因此守护进程既能使用该命名空间内的套接字，
也能访问宿主机的 cgroup 树。联网的计算客体使用此命名空间并绑定其 DNS 配置。
客体 `sshd` 只能监听明确选择且与宿主 `sshd` 分开的地址及端口。LOCachy 不发布
或放行客体 SSH 端口；能否连接取决于既有网络策略。计算网络命名空间不存在时不会
回退到宿主网络。`LOCACHY_COMPUTE_NETNS` 可指定另一个计算网络命名空间。

Thunderbolt/USB4 是**独立的可选异构路径**，不是 SSH、GPU 访问或 mTLS
接口的前置条件。启用可选绑定后，它可以提供主机间直连链路：

- 当 `extdisplay_tb_shared="1"` 时，或当 `service_compute` 与
  `compute_bind_tb="1"` 同时存在时，扩展显示代理让 `thunderbolt-net`
  接口留在 `locachy-net` 中。TLS 数据泵仍然只能使用该接口的链路本地地址，
  以 `SO_BINDTOIFINDEX` 绑定，并受 Landlock 与 seccomp 限制。
- `network-client` 将入站策略保持为丢弃。只有在已校验的
  `thunderbolt-net` 接口上，链路本地 IPv6 流量才会被放行，并且仅限于
  TCP 27183（扩展显示）、TCP `compute_port`（可选计算 API，默认 27184）和 UDP 5353（mDNS）。
  Wi-Fi 和以太网接口从不加入允许名单。
- 当 `extdisplay_tb_shared="0"`（高隔离线缆模式）时，代理保持原有行为：
  接口被移入专用的会话命名空间；扩展显示开启期间，计算节点会失去这条链路。

应使用后端自己的 IP 传输，不应把 LOCachy HTTPS API 当作它的调度器。上面的
Thunderbolt 放行规则不会替任意后端端口打开通路。下面的 Open MPI 5 TCP 测试验证
已有后端可以在两个隔离的 IP 对端之间分割数值任务。它在 veth 上使用 IPv4，不是
上面的链路本地 IPv6 路径，也不验证 GPU 计算。真实的 Thunderbolt 部署仍需要两个
有地址的线缆端点、两端都支持的后端，以及只允许其实际传输所需端口的规则。

在真实硬件上检查时，要证明路线确实经过线缆，并证明预期的远端加速器产生了正确结果。拔掉
线缆后应确认任务不会悄悄回退到另一张网卡或 CPU；重新插回后，新任务应能成功，
不需要重新输入对端地址或重启节点。只看链路、ping 或 `iperf` 不能说明这些。目前
LOCachy 通过真实 Tailscale 和 Thunderbolt 的完整流程还没有检查过。

## rc.conf 键

| 键 | 含义 |
|---|---|
| `service_tailnet_ssh="/usr/local/lib/locachy/tailnet-ssh-client"` | 启用受管 OpenSSH（`sshd`），默认关闭。 |
| `ssh_listen="tailscale"` 或 `"lan"` | `sshd` 只绑定 `tailscale0`（默认），或同时绑定活动的局域网接口与 `tailscale0`。 |
| `ssh_port="22"` | `sshd` 监听端口（`1..65535`，默认 `22`）。 |
| `ssh_password="0"` 或 `"1"` | 允许普通账号使用 PAM 密码登录（默认 `0`，只允许公钥；root 与空密码始终禁用）。 |
| `service_compute="/usr/local/lib/locachy/compute-client"` | 启用计算服务（默认关闭）：容器所需的 root 工作与 cgroup，以及可选的 HTTPS API。设置中的 **Compute service** 一行。 |
| `compute_port="27184"` | 控制接口端口（默认 27184，见 `locachy-compute port`）；`compute-client` 在此端口提供服务，`network-client` 在雷电接口上放行它。 |
| `compute_bind_tb="1"` | 同时监听雷电链路本地地址。 |
| `compute_gpu="0"` | 从不把 GPU 交给容器（此时显式的 `--gpu` 会被拒绝）。 |
| `compute_storage=""` 或 `"卷名"` | 默认为 `""`，使用系统盘上的 `/var/lib/locachy/compute`。指定 `compute` 或 `shared` 卷时，使用 `/srv/storage/卷名/locachy-compute`，且该卷必须已挂载。请在写入计算存储之前[选择默认位置](#计算存储)。 |
| `compute_default_env="容器名"` | 在 `设置 → 计算与虚拟机 → 计算节点 → 计算节点管理` 顶部作为默认工作容器显示与直接进入的容器（未设置时默认取第一个容器）。 |
| `compute_image_catalog="URL"` | Simplestreams v1 镜像目录的 HTTPS 基础 URL（末尾斜杠会被去除；默认 `https://images.linuxcontainers.org`）。覆盖顺序：`--catalog URL`，其次环境变量 `LOCACHY_COMPUTE_CATALOG_URL`，再次 `rc.conf`，最后为默认值。 |
| `extdisplay_tb_shared="1"` 或 `"0"` | 共享链路（计算绑定雷电时的默认值），或专用会话命名空间。 |
| `extdisplay_paired_only="1"` | 只接受已配对设备；不广播也不接受明文配对码。 |

## 测试

```sh
src/tools/test-peers.sh        # 对端存储、配对权限、代理 PSK、共享雷电链路、过滤规则
src/tools/test-compute.sh        # 计算功能的全部测试
src/tools/test-sshd-config.py  # 受管 sshd 的 rc.conf/配置/nftables 规则、授权公钥增删、.pub 文件导入、`--keys-pending` 安全校验与一次性 `--receive-key` HTTP 接收流程
src/tools/test-thunderbolt-backend.sh # 在隔离环境里用 Open MPI 经 TCP 分割求和；不涉及真实雷电或 GPU
src/tools/test-extdisplay-broker.sh
```

`src/tools/test-tailnet-ssh.py` 在模拟的 Tailscale 接口上使用真正的 OpenSSH。
这只检查宿主 SSH，不能说明客体直连、真实 tailnet 或硬件可用。要检查整个计算功能，需要运行
客体自己的 init，检查两个并行的客体登录、停启后数据仍在，以及客体正常关机后
才卸载卷。测试用替身和设备列表不能证明部署后的节点通过了这些检查。

## 限制

- 撤销 mTLS 对端不会中断它已发出的 API 请求，也不会停止客体进程。客体 SSH 授权与 mTLS 配对无关。
- 能列出 CDI 设备不等于能用 GPU 计算。原生 CDI、客体能否访问 TUN、FUSE 和 KVM 设备，以及实际的 CUDA 运算，都要分别检查。
- 雷电链路发现，以及 `sync_tb_filter` 填充允许名单的过程，需要真实的 `thunderbolt-net` 设备才能运行。测试使用一对 veth 虚拟网卡，并套用相同的规则。
- Simplestreams 目录中的 SHA-256 值来自 HTTPS 目录；目前还没有 OpenPGP 签名校验。
