# 系统任务（locachy-jobs）

[English](JOBS.md)

耗时的 root 操作——软件包事务、内核与软件源的更改、启动镜像、容器构建、固件——作为**系统任务**运行：由一个服务持有唯一的队列，**按请求的先后一次只运行一个**，与发起请求的程序分开。关闭、退出、冻结或停止一个程序都不会影响它的任务；两个程序也不会再同时运行 pacman（或 pacman 与 locachy-boot，或两次 flashrom）。

## 服务

`/usr/local/lib/locachy/locachy-jobs`（`progs/locachy-jobs.c`）是 rc.conf 中的服务 `service_jobs`（make.sh 会为旧的 rc.conf 补上）。进程 1 像启动其他服务一样启动它，它结束 5 秒后再次启动；除此之外进程 1 与它无关。

- 它以 root 运行在自己的 cgroup `/sys/fs/cgroup/locachy-jobs/service` 中。
- 每个任务运行在 `/sys/fs/cgroup/locachy-jobs/job-ID` 中，并有自己的会话：一个 *runner*（服务的子进程）先进入该 cgroup，再依次运行任务的各个步骤，输出写入任务日志。任务结束后，它在 cgroup 中留下的一切会被结束（`cgroup.kill`），cgroup 随之删除。
- 服务自己的文件只给 root（umask 077）；每个步骤以 umask 022 运行，与 root 的 shell 相同：步骤写的文件（pacman 的配置和镜像列表、rc.conf、清单）别人也要读，其中包括以构建用户身份运行的 pacman。
- 这些都不是程序的 cgroup（`pN`），也不是容器的（`app_NAME`）：进程 1 冻结和结束的是后者，从不碰前者。屏幕易手时任务不会被冻结，窗口关闭时任务也不会结束。

## 种类

固定的表；每个种类以 `execv` 运行系统中固定的程序，先带固定参数，再带任务自己的参数——不经过 shell。服务检查每一个参数，其他一律拒绝。

| 种类 | 命令 | 参数 |
|---|---|---|
| `pkg-install`、`pkg-remove` | `locachy-pkg install` / `remove` | 1–32 个软件包名：字母、数字、`@ . _ + -`，不以 `-` 或 `.` 开头 |
| `pkg-swap` | 先 `locachy-pkg remove 旧`，再 `locachy-pkg install 新` | 2 个软件包名 |
| `pkg-sync`、`pkg-plan` | `locachy-pkg sync` / `plan` | 无 |
| `pkg-apply` | `locachy-pkg apply` | 至多 63 个目标名（容器名） |
| `kernel-select` | `locachy-pkg kernel select` | 由 `[a-z0-9+._-]` 组成、以 `linux` 开头的包名 |
| `kernel-headers` | `locachy-pkg kernel headers` | `on` 或 `off` |
| `repos-rank` | `locachy-repos rank` | 无 |
| `repos-rank-due` | `locachy-repos rank --due` | 无（定期排序，`service_repos_rank`：见 tools/UPDATES.zh.md） |
| `repos-set` | `locachy-repos apply --set` | `core`、`extra` 或 `multilib`，加 `=on` 或 `=off` |
| `repos-keyring` | `locachy-repos keyring` | 无（重建 pacman 密钥环、更新密钥环软件包并校验全部软件源；领域为 `packages`） |
| `boot` | `locachy-boot` | 无、`--luks`、`--register-only` 或 `--winmaint-shrink` |
| `locachy-rebuild` | `locachy-pkg rebuild` | 无或 `--force` |
| `locachy-source` | `locachy-pkg source-update` | 无 |
| `tpm-pending` | `locachy-tpm enroll --pending` | 无 |
| `tpm-enroll` | `locachy-tpm enroll --passphrase-stdin` | 可选 PCR 列表及 `/dev` 设备；口令通过匿名 RAM 管道传递 |
| `tpm-prepare` | `locachy-tpm prepare --passphrase-stdin` | 无；口令通过匿名 RAM 管道传递 |
| `tpm-clear` | `locachy-tpm clear` | `/dev` 设备 |
| `secure-boot` | `locachy-tpm secure-boot` | `--enroll`，可加 `--microsoft`；口令通过匿名 RAM 管道传递 |
| `app-build` | `locachy-app build` | 一个容器名，其 `host` 不为 `"1"`，受理时检查（不在软件包域内） |
| `app-host-build` | `locachy-app build` | 一个容器名，其 `host` 为 `"1"`，受理时检查（在软件包域内：其软件包安装到宿主上） |
| `app-rollback` | `locachy-app rollback` | 一个容器名（与 locachy-app 的规则相同） |
| `app-remove` | `locachy-app remove` | 一个容器名，可加 `--data` |
| `fw-refresh`、`fw-update` | `locachy-firmware fwupd-action refresh` / `update` | 无 |
| `fw-verify`、`fw-unlock` | `locachy-firmware fwupd-action verify` / `unlock` | 一个 fwupd 设备 ID |
| `fw-local-install` | `locachy-firmware fwupd-action local-install` | 一个普通文件的绝对路径 |
| `fw-install-release` | `locachy-firmware fwupd-action install-release` | 设备 ID；一个 `https://` 地址（只接受 HTTPS），或 `install`、`upgrade`、`downgrade`、`reinstall`、`update` |
| `fw-device-import` | `locachy-firmware device-import` | 一个机型设备固件包名及一个普通镜像文件的绝对路径（受理时复制暂存；见 [MACHINE-FIRMWARE.zh.md](MACHINE-FIRMWARE.zh.md)） |
| `fw-device-check` | `locachy-firmware device-check` | 一个固件包名 |
| `fw-device-flash` | `locachy-firmware device-flash` | 一个固件包名与一个变体名 |
| `spi-probe` | `locachy-firmware spi-probe` | 一个 flashrom 编程器；`--chip 名称` |
| `spi-backup`、`spi-verify` | `locachy-firmware spi-backup` / `spi-verify` | 编程器，以及文件夹（备份）或镜像文件；`--chip`、`--regions fd,bios,…` |
| `spi-write` | `locachy-firmware spi-write` | 同 `spi-verify`，另加 `--expected-size 字节数` |
| `bios-set` | `locachy-firmware bios-set` | 一个属性（以字母或数字开头，其后为字母、数字或 `_ . : -`，最多 96 字节）和一个值（0–256 字节，不含控制字符；开头的 `-` 只是文字） |
| `security-policy` | `locachy-security` | `set login-skip`/`auto-lock`/`duress`/`fingerprint`/`face` `on`/`off`、`set lock-mode low`/`high`、`remove-duress` 或 `refresh` |
| `tb-sync` | `/usr/local/lib/locachy/network-client --sync-tb-filter` | 无 |
| `winmaint-create` | `locachy-winmaint create` | `--size-gib N`（`40`–`4096`，无前导零），可选 `--disk /dev/NAME`（`NAME` 为 1–32 个 `[A-Za-z0-9_-]` 字符，不以 `-` 开头） |
| `winmaint-reclaim` | `locachy-winmaint reclaim` | 无 |
| `winmaint-boot-once` | `locachy-winmaint boot-once` | 无 |
| `winmaint-boot-default` | `locachy-winmaint boot-default` | `windows`、`locachy`，或 `windows --reboot` |
| `winiso-fetch` | `locachy-winiso fetch windows` | 无，或 `--lang 语言`（如 `en-US`、`zh-CN`、`es-419`：2–3 个小写字母、`-`，再接 2 个大写字母或 3 位数字）（不在软件包域内） |
| `winmaint-heal-boot` | `locachy-winmaint heal-boot` | 无 |
| `gpu-driver-set` | `locachy-nvidia set` | `auto`、`off` 或从已启用的软件源发现的驱动分支 |
| `gpu-driver-gsp` | `locachy-nvidia gsp` | `auto`、`off` 或 `on` |
| `gpu-unlock-install` | `locachy-gpu-unlock install --target` | `all`，或以十六进制数字开头的 `[0-9a-fA-F:.,]` PCI BDF 列表（1–95 字节） |
| `gpu-unlock-set` | `locachy-gpu-unlock set` | `all`、`off`，或以十六进制数字开头的 `[0-9a-fA-F:.,]` PCI BDF 列表（1–95 字节） |
| `gpu-unlock-remove` | `locachy-gpu-unlock remove` | 无 |
| `gpu-power-apply` | `locachy-gpu-power apply` | 无，或一个模式名（`^[a-z][a-z0-9_]{0,31}$`：`auto` 或机型配置提供的模式之一，由 `locachy-gpu-power` 检查） |
| `gpu-powerd` | `locachy-gpu-power nvidia-powerd` | `on` 或 `off` |
| `gpu-graphics-mux` | `locachy-gpu-graphics set-mux` | `hybrid` 或 `discrete` |
| `gpu-graphics-dgpu` | `locachy-gpu-graphics set-dgpu` | `on` 或 `off` |
| `storage-mount`、`storage-umount`、`storage-remove` | `locachy-storage mount` / `umount` / `remove` | 一个卷名（`^[a-z0-9][a-z0-9._-]{0,31}$`） |
| `storage-set-role` | `locachy-storage set-role` | 一个卷名与一个角色（`data`、`shared` 或 `compute`） |
| `storage-set-auto` | `locachy-storage set-auto` | 一个卷名与 `on` 或 `off` |
| `storage-set-compute` | `locachy-storage set-compute-storage` | 只接受一个参数：`NAME`（卷名）或 `none`（系统盘）；只选择默认的计算存储位置，不搬动数据 |
| `storage-attach` | `locachy-storage create --mode attach` | `--name NAME --dev /dev/DEV --role data\|shared\|compute`（参数顺序固定；`DEV` 为 1–64 字符 `[A-Za-z0-9][A-Za-z0-9_-]{0,63}`） |
| `storage-format` | `locachy-storage create --mode format` | `--name NAME --dev /dev/DEV --fs ext4\|btrfs --role data\|shared\|compute --encrypt auto\|none\|luks`（参数顺序固定） |
| `storage-array` | `locachy-storage create --mode array` | `--name NAME --devs /dev/D1,/dev/D2,... --raid single\|raid0\|raid1\|raid10 --role data\|shared\|compute --encrypt auto\|none\|luks`（参数顺序固定；2–16 个逗号分隔的 `/dev/DEV` 路径） |
| `battery-model-fetch` | `locachy-battery-model fetch` | 无 |
| `battery-model-remove` | `locachy-battery-model remove` | 无 |

**软件包域。** 软件包（`pkg-*`）、内核（`kernel-*`）、软件源（`repos-*`）类任务、`locachy-source`，以及所有会改动宿主软件包、内核模块或启动镜像的类型（`boot`、`locachy-rebuild`、`tpm-*`、`secure-boot`、`security-policy`、`winmaint-create`、`winmaint-reclaim`、`gpu-driver-set`、`gpu-driver-gsp`、`gpu-unlock-install`、`gpu-unlock-set`、`gpu-unlock-remove`、`gpu-power-apply` 与 `app-host-build`），都像 `locachy-pkg` 一样持有 `/run/locachy/pkg.lock`：任务的 runner 在任务 cgroup 内、第一个步骤之前取得它（`flock` 等待：外部 pacman 的 guard 持有它时，先等 pacman 完成），每个步骤都继承这个描述符，因此工具能发现域已被持有，不会再次打开。工具自己的锁都在域之内取得（先域，再安全锁，再配置）；工具自己从不取 `pkg.lock`。固件类任务不持有它（`locachy-firmware` 持有 `firmware.lock`），`tb-sync`、`winmaint-boot-once`、`winmaint-boot-default`、`winmaint-heal-boot`、`winiso-fetch`、`gpu-powerd`、所有 `storage-*` 类型、`battery-model-fetch`、`battery-model-remove`，以及非宿主容器类任务（`app-build`、`app-rollback`、`app-remove`：`app-build` 不在宿主上安装任何软件包）也不持有它。`app-host-build` 持有它，因为 `host="1"` 的应用会把其软件包安装到宿主上，这是宿主软件包事务。任务种类由应用自身的 host 设置决定，由服务在受理时读取并检查（不符则拒绝：“the app's host setting changed; open it again”，即应用的 host 设置已改变，请重新打开）；任何客户端参数都不能决定它。路径是固定的：没有任何运行时设置能改变它，runner 会从每个步骤的环境中移除 `LOCACHY_PKG_LOCK`（测试构建只在编译时改动路径）。

**自适应充电模型。** `battery-model-fetch` 与 `battery-model-remove` 不接受参数（任何参数都会被拒绝），也不持有软件包域。`battery-model-fetch` 以 root 运行 `/usr/local/bin/locachy-battery-model fetch`：该工具在 `locachy-net` 网络命名空间内，以 `nobody` 身份（uid 与 gid 均为 65534，清除附加组，设置 `no_new_privs`）通过 HTTPS 用 `curl` 下载两个固定文件；只有当每个文件的字节数与 SHA-512 都与固定清单一致后，才把它安装到 `/var/lib/locachy/battery/model/`。`battery-model-remove` 以 root 运行 `/usr/local/bin/locachy-battery-model remove`，不建立任何网络连接。

**镜像。** 参数是镜像文件的类型（`fw-local-install`、`fw-device-import`、`spi-verify`、`spi-write`）会在任务被接受时复制该文件，而不是在运行时：不跟随链接打开，必须是最多 64 MiB 的普通文件，复制到 `/run/locachy/jobs/ID.input`（root 所有，0600），其大小和 SHA-256 记录在 `ID.state` 中；任务参数随后改为指向这份副本。无法复制时请求被拒绝。runner 在第一个步骤之前按记录的大小和摘要核对副本，副本被改动的任务不会运行。任务结束或从队列移除时副本被删除。运行的内容就是接受时所指定的内容，无论之后用户的文件如何变化。

每个获接受的请求都是独立的队列事件，重复请求也获得新 ID。交互 TPM 口令只通过写端已关闭的完整匿名管道传递，不进入参数、环境、状态文件或日志。服务不持久保存该描述符；若服务在它运行前重启，该任务明确失败，需重新提交。

已安装的运行系统上，`locachy-boot` 和 `locachy-tpm` 的所有变更命令统一入队。若真实内核 cgroup 为 `/locachy-jobs/job-ID` 且本进程确在其中，则在原任务内执行，包括嵌套 boot 重建和 pacman 钩子，不重复入队等待而死锁。chroot 或并非运行 LOCachy 进程 1 的环境明确报告离线并直接构建；已安装的运行系统缺少服务时是错误，绝不静默绕过。

外部 pacman 的 PostTransaction 钩子只登记启动镜像任务、不等待（pacman 仍持有数据库锁）；结果在 home 的任务中查看，不在 pacman 退出码中。任务内的 pacman 钩子仍直接运行并传播错误。外部 root CLI/软件包事务本身不会因此倒溯变成受管的原子任务。现有咨询锁只是额外防御，不能替代队列。Secure Boot 密钥登记仍由人明确选择，不新增自动登记。

## 状态

`queued` → `running` → `done`（状态码 0）、`failed`（其状态码），或 `keys`：某次构建（locachy-pkg 或 locachy-app 的任务）因有尚未被人信任的源码签名密钥而停下——locachy-build 以 3 退出，或在任务期间把它们写入 `/var/lib/locachy/builder/untrusted-keys`（此时 locachy-pkg 只报告失败）。`locachy-pkg apply` 在改动任何东西之前，若宿主 AUR 包的密钥尚未被信任，也会自行以 3 退出。这不是失败：发起请求的程序列出这些密钥，在它们被信任后请求剩下的部分（packages：`g`）。正在被停止的任务处于 `stopping`，之后为 `cancelled`；被移出队列的排队任务立即为 `cancelled`。除 `queued`、`running`、`stopping` 外的状态都表示已结束，下一个任务随即开始。

## 文件

`/run/locachy/jobs/`（0700，属 root），每个文件 0600：

- `ID.state`——`kind=`、`state=`、`status=`、`from=`（发起请求的程序名）、`runner=`、`submitted=`、`started=`、`ended=`（自 1970 年起的秒数），每个参数一行 `arg=`，以及 `last=`（结束后其输出的最后一行）。
- `ID.log`——输出：第一行为 `locachy-jobs: job ID: 种类 参数... (from 程序)`，之后是其程序写出的内容。
- `ID.exit`——runner 写入的结束方式；`ID.run`——runner 存活期间对它加锁。服务取得任务的结束后两者都会删除。

保留最新的 32 个已结束任务及其文件。`/run` 是 tmpfs：队列不会跨越重启。

## 控制 socket

`/run/locachy/jobs/control`：`SOCK_SEQPACKET`，权限 0600，所在文件夹 0700，只有 root 能访问。它从不被绑定进容器（`link/locachy-app` 给容器一个自己的 `/run`；locachy-app 的宿主程序以用户身份运行）。对端用 `SO_PEERCRED`（uid 0）及其 cgroup（`/proc/PID/cgroup`）检查：容器的进程（`app_NAME`）被拒绝；原生窗口（`app_window-PROGRAM-N`，root）和直接程序（`pN`）可以。直接程序和窗口以同样的方式连接它，不经进程 1 或 seat 转发。

每条消息一个请求、一个回复，字段之间以 NUL 分隔：

| 请求 | 回复 |
|---|---|
| `submit 种类 参数...` | `ok ID 位置`（0：立即运行；N：前面还有 N 个任务），或 `error 原因` |
| `list` | `ok 行...`：保留的所有任务，旧的在前 |
| `status ID` | `ok 行` |
| `log ID` | `ok 文本`：其输出的末尾（至多 8 KiB，从某行开头起） |
| `cancel ID` | `ok removed`（它在排队）、`ok ended`，或 `confirm 原因`（它在运行） |
| `cancel ID confirm` | `ok stopping` |
| `drain EPOCH` | （仅限进程 1）在没有任何已接受、排队或运行中的任务之前不回复，之后回复 `drained EPOCH`；期间所有 `submit` 都被拒绝 |

任何请求都可能得到 `error 原因`（未知 ID、格式错误）。“行”为 `ID 种类 状态 状态码 位置 来源 参数 最后一行 领域`，以制表符分隔：状态码结束前为 -1（128 + N：信号 N），位置 0 为运行中、N 为排队、-1 为已结束，参数以空格分隔，最后一行为其输出的最后一行，领域取自服务的种类表：`firmware`（其工具持有 `/run/locachy/firmware.lock`：`fw-*`、`bios-set`、`spi-*` 与 `gpu-graphics-mux`）、`packages`（宿主上的 pacman 事务：`locachy-pkg` 的各种类、`repos-keyring` 与 `app-host-build`）或 `system`（其余所有种类）。`jobs_mine` 按领域跟踪任务；读到不带领域字段的行（旧版服务）时，退回按种类名判断。

`base/include/jobs.h`（`base/jobs.c`，链接进各程序，不进入进程 1）封装了它：`jobs_submit`、`jobs_list`、`jobs_status`、`jobs_log`、`jobs_cancel`、`jobs_mine`（本程序跟踪的任务：按去掉 `-window` 后的名字匹配的自身任务，以及同一领域内所有运行中或排队中的任务，使 `packages`、`settings` 与 `firmware` 互相感知彼此的活动任务）、`jobs_pending`。`locachy-pkg` 与 `locachy-repos` 在执行变更操作时还会持有 `/run/locachy/pkg.lock`，避免 root 终端直接运行命令与正在执行的队列任务冲突。

## 停止任务

排队中的任务立即移除。运行中的任务只有带 `confirm` 才会停止，服务会先要求确认并说明原因：中途停止的软件包事务可能让系统处于半更改状态。停止时向任务步骤所运行的程序发送 SIGINT（与 Ctrl+C 相同；pacman 自己的中断：在两个软件包之间停下并释放锁），而不发给步骤本身（Python 工具在等待 pacman 时被中断，会在 0.25 秒后杀死 pacman）；步骤没有运行其他程序时才发给它。若 20 秒后任务仍在运行，其 cgroup 中的一切都会被杀死。

由人在 home 中停止：`J` 列出任务，`K` 询问（Y/N，运行中的任务附带警告），Y 将其移除或停止。

## 服务结束或重启

SIGTERM（进程 1 结束该服务、其行从 rc.conf 删除时）只结束服务本身：运行中的任务在自己的会话和 cgroup 中继续。下次启动时读取状态文件，凭 runner 持有的锁找到运行中的任务（并通过 pidfd 监视它），从 `ID.exit` 取得期间已结束任务的结果，然后继续处理队列。被杀死的服务以同样的方式重新开始。等待任务结果的命令（`link/locachy_jobs.py`）会一直等到服务重新应答；例如手动运行的 `make.sh --boot` 刚替换了该服务时。只要 rc.conf 里还有这个服务，进程 1 就会重新启动它。

## 关机

有任务运行或排队时，home 拒绝重启或关机，并说明是哪个任务（`jobs_pending`；服务不在时，仍有进程的任务 cgroup 也算）。

进程 1 自己的关机与重启在有任务运行时先等待，再结束任何东西：root 执行的 `poweroff` 和 `reboot`（SIGUSR2、SIGTERM）、Ctrl+Alt+Del（在其询问页按 Y 之后，见 KEYBOARDS.zh.md）、电源键、home 的请求以及电量严重不足。只要某个 `/sys/fs/cgroup/locachy-jobs/job-*/cgroup.events` 写着 `populated 1`，就算有任务在运行；进程 1 不看任务的其他任何东西（不连 socket，不看队列），读 `/run/locachy/jobs/ID.state` 的第一行只是为了显示任务种类。

- 它用 inotify 监视这些文件及其所在文件夹，没有定时器。等待期间谁也拿不到屏幕：进程 1 自己的屏幕和内核日志说明在等哪个任务（编号与种类），以及如何立即继续。该服务和其他所有服务照常运行，因此需要网络或驱动的任务能继续下去。等待期间合盖不做任何事，正如 logind 在一个动作进行中时忽略它。
- 服务在一个任务结束后立即启动下一个排队的任务，这个任务同样会被等待。没有任务运行满 1 秒后，关机照旧进行：结束一切（SIGTERM，2 秒后 SIGKILL）、卸载 ESP、根分区改为只读。
- **立即继续**，切断任务（日志会写明是哪个）：等待时按 Ctrl+Alt+Del（重启）、电源键（关机），或随时执行 `poweroff --force` / `reboot --force`（也可用 `-f`），无论是否在等待。这两个命令发送 systemd 用于立即关机和立即重启的信号 SIGRTMIN+14 与 +15，按编号即 48 和 49（glibc 的 SIGRTMIN 为 34，进程 1 所用的 musl 为 35）；关机的其余步骤不变。按键只有是新的一次按下才算再次请求：按住 Delete（会自动重复），或同一次按下在两个设备上被看到，距上一次不到 1 秒的，都不算。等待时再执行不带 `--force` 的 `poweroff` 或 `reboot`，或 home 的请求，不会强制继续；以最后一次为准决定是关机还是重启。
- **电量严重不足**时，有恢复设备就休眠，与没有任务时一样：任务在休眠镜像中，恢复后继续。没有恢复设备，或镜像写不进去时就关机，正在运行的任务**最多再等 60 秒**（屏幕上会说明）；到时切断任务，并记录 `POWER: the critical battery's power off waited 60 s; system job ID (KIND) still runs and is cut`。立即切断，pacman 或固件写入必然半途而废；无限等待，电池耗尽同样会切断它，而且根分区仍可写。已经在等待的关机也会得到同样的期限。
- 恢复时会重新启动固件和启动镜像：正在写它们的任务（`boot`、`kernel-select`、固件类任务）若在中途休眠，安全程度只相当于在那一刻断电。
- 等待屏幕是英文的：进程 1 只用 Terminus 字体绘制，其中没有中日韩字符（开机磁盘密码提示也是如此）。

**排空（drain）。** 不立即执行的关机或重启，会先请服务排空（`drain EPOCH`，只接受进程 1 的请求），然后在观察任务 cgroup 的同时等待它的回复：从这个请求起，不再接受新任务；已接受的任务（包括排队的）都会运行并结束，之后才回复 `drained EPOCH`。epoch 保存在 `/run/locachy/jobs/drain`，因此重新启动的服务同样拒绝新任务，直到下次开机。没有服务，或连接在回复前结束（服务已退出），都视为已排空：服务排队的任务留在磁盘上，在整个关机过程中都不会启动（只有服务能启动任务）；仍在运行的任务照旧按其 cgroup 等待。`--force` 和再次按键的行为不变。

## 锁屏

锁屏时不拒绝任务请求：队列不属于屏幕，能访问 socket 的只有容器之外的 root。锁屏下被冻结的程序不会发送请求；锁屏前请求的任务继续进行。

## 程序

- **settings**：软件包相关行（Tailscale、Clash、Tor、蓝牙、人脸及其 dlib、云盘、输入法与中文拼音、可选模块、指纹）、启动内核及其头文件、软件源与镜像、启动镜像都请求任务；相应的行显示其任务输出的最后一行，或在队列中的位置。关闭 settings 立即退出；再次打开时重新跟进它请求过且尚未结束的任务。
- **packages**：检查更新、应用更新、使宿主与清单一致、添加和移除宿主软件包、构建、回滚和移除容器。它的面板显示它最后请求的任务（再次打开时也是）；因源码签名密钥而停下的任务会列出这些密钥，`g` 把剩下的部分作为新任务请求。
- **firmware**：fwupd 的刷新、更新、校验、解锁和安装，机型设备固件的导入、校验与刷写（`tools/MACHINE-FIRMWARE.zh.md`），安装 fwupd 或 flashrom，以及所有 flashrom 操作。
- **home**：队列（`J`）、停止任务（`K` 后按 Y），任务运行或排队时暂缓重启和关机。

## 清单

各程序启动的操作，以及是否作为任务：

| 位置 | 操作 | 任务？ | 原因 |
|---|---|---|---|
| settings | `locachy-pkg install/remove`、dlib 切换 | 是 | pacman 事务及其后的重建：数分钟 |
| settings | `locachy-pkg kernel select / headers` | 是 | pacman 事务和启动镜像 |
| settings | `locachy-repos apply --set`、`rank`、`keyring` | 是 | 改写 pacman 配置、检查声明的软件包、联网为镜像排序，或重建并更新软件包密钥环 |
| settings | `locachy-boot` | 是 | 写 ESP；pacman 的钩子也会运行它，不能与事务重叠 |
| settings | `locachy-tpm enroll`、Secure Boot 密钥 | 是 | 终端只收集口令并保留密钥选择；变更和嵌套启动镜像重建属于同一个系统任务 |
| settings | fwupd 报告、`tailscale up --qr`、howdy 及其摄像头、bluetui | 否 | 交互报告或设备交互 |
| settings | `fprintd-enroll` | 否 | 需要手指放在读取器上，用 Esc 取消 |
| settings | `locachy-tpm clear` | 是 | LUKS/pending 变更和启动镜像重建属于同一个任务 |
| settings | `locachy_network.py set`（Tor 与 Clash）、`locachy-setup debug-link`、`nmcli`、`keytable`、各状态查询 | 否 | 短小的辅助操作 |
| packages | `locachy-pkg plan/apply/sync/install/remove`、`locachy-app build/rollback/remove` | 是 | 软件包事务、构建、网络 |
| packages | `locachy-pkg plan --cached`、`status`、`info`、`search`、`commands` | 否 | 查询 |
| firmware | fwupd 刷新、更新、校验、解锁、本地安装、版本安装 | 是 | 写入固件和下载 |
| firmware | 机型设备固件导入、校验、刷写（`fw-device-*`） | 是 | 受理时复制校验镜像，并在 `firmware.lock` 下串行刷写设备 |
| firmware | 安装 fwupd 或 flashrom | 是 | pacman 事务 |
| firmware | SPI 探测、备份、校验、写入 | 是 | flashrom 操作芯片：绝不能同时两个 |
| firmware | `bios-set`，设备、版本、属性和编程器列表 | 否 | 一次 sysfs 写入，或查询 |
| 进程 1 | 启动时的 `locachy-tpm enroll --pending --submit-only` | 是 | 服务启动后提交；不会在队列外写启动镜像 |
| locachy-bar | 托盘的 `locachy-app open/stop` | 否 | 容器生命周期，属于进程 1 的注册表 |

此前 packages 和 firmware 把任务放进根 cgroup 运行，不受任何管理；settings 在任务运行时扣住窗口的关闭。两者都已去除。

## 测试

- `tools/test-jobs.sh`（在 `test-interaction-regressions.sh` 中）：在用户命名空间中以 root 运行服务，使用私有的 `/run`、作为夹具的 cgroup 和对端 `/proc/PID/cgroup`，并以 `test-jobs-tool.sh` 代替各程序；分别以普通方式和 AddressSanitizer/UBSan 构建运行。检查种类及其参数、一次一个且按顺序、重复请求各自登记、因密钥停下的状态、文件及其权限、任务比发起请求的客户端活得更久、移除和停止（SIGINT 发给步骤运行的程序、宽限期后杀死）、对端（容器、窗口、直接程序、用户）、服务被结束（SIGTERM）和被杀死后重新启动、服务不在时仍能看到队列。排空（drain）：只有当它接受的每个任务都已结束（排队的先运行，确认等待它）时才确认；等待期间以及确认之后都不接受新任务；被杀死的服务留下的排空仍然有效（保留其 epoch，拒绝更早的 epoch，凭锁找到运行中的任务，之后是排队的任务）。
- `tools/test-home.c`：列出队列，只有按 Y 后才停止或移除，任务运行或排队时拒绝重启和关机。
- `tools/test-init-shutdown.c`（在 `test-interaction-regressions.sh` 中）：用作为夹具的任务 cgroup 和状态文件测试进程 1：没有任务时立即进行；有任务时等待（屏幕、日志、无定时器的监视），看到下一个排队任务启动，最后一个结束 1 秒后才继续，并且到那时才结束一切；再次按 Ctrl+Alt+Del 和电源键、`--force`；电量严重不足时休眠，或最多等 60 秒；`progs/poweroff.c`（构建为 `poweroff` 并软链为 `reboot`）在用户与 PID 命名空间中以 root 运行，由该命名空间的进程 1 检查各自发送的信号。
- `tools/test-settings-close.c`：有任务时 settings 立即退出，按种类和参数请求任务，再次打开时重新跟进其任务。
- `tools/test-packages.c`、`tools/test-firmware.c`、`tools/test-settings-*.c`：各程序使用队列替身（`tools/jobs-double.h`，或运行其工具替身的替身）。
