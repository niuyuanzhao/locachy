# 软件包与源码更新

[English](UPDATES.md)

`packages` 在应用前显示计划。`locachy-pkg plan` 和
`locachy-pkg apply [TARGET...]` 就是该界面使用的后台。检查不会安装软件源的包，
也不会在宿主执行下载的配方。

## 先源码，再更新与之匹配的宿主

选中 LOCachy 的源码更新时，应用先安装该源码及其包管理工具。新的更新程序
重新检查后，才更改宿主软件包或重建容器。因此配方和合约来自同一份已安装源码，
不再是旧配方配新测试。只应用宿主时，保留已安装源码及其测试。

源码已安装但构建失败时，仍保留“未构建”标记。之后检查必须继续提供程序重建；
仅宿主包版本相同，不代表新程序已经构建。包管理工具安装或软件包声明失败时，
应用会先重试这份源码的准备步骤，再规划宿主。第二阶段保持在所选源码上；最后
检查发现的新提交留给下一份计划，不在更新途中悄悄安装。

`/usr/local/lib/locachy/source-commit` 记录已应用的源码，即整个更新都已完成的
提交。获取某个提交，或应用把它的源码树放到位，都不改变它。在计划里不再剩下
该更新的任何部分之前（其本地包已构建、声明的包已安装、程序已构建），该提交
记在 `/usr/local/lib/locachy/source-pending` 中，计划附一条同时写明两者的说明。
因此中途停下的更新（例如某次构建在等待源码签名密钥）仍以之前的提交为已应用；
完成它的那次应用才记录新提交。`packages` 及 `settings` 的“关于”页显示已应用的
提交，`packages` 也显示待完成的提交。获取到的提交就是已应用的提交且没有待完成
的部分时，检查不提供源码更新：安装只把该提交的一部分放进
`/usr/local/src/locachy`，并把所选模块加进其中的 packages 和 rc.conf，因此不拿
源码树与它比较。

`declare-packages` 记录基础及可选模块的软件包定义。源码为已启用模块新增的包
自动进入 `/etc/locachy/packages`；明确删除的包不会重新加入。没有记录时，
以随源码附带的 08d2a66 定义为起点，不假定所有可选模块均已启用。这里以模块
首个包是否已声明判断启用状态。该脚本只声明，不安装。

已声明但缺失的软件源包，与宿主事务一起固定，并装进各候选包的一次性构建、
测试根及宿主最终事务。不能再靠手工补一个新库才能让新测试编译。
本地与 AUR 构建各自独立失败，任一失败都在宿主事务之前中止。

## AUR 源签名密钥、依赖解析与更新

当 AUR 配方依赖某个已启用软件源里没有的虚拟包或 `provides` 依赖时，
`locachy_aur.py` 会直接从 AUR 查询所有满足版本约束的候选包（包括同名配方和
`provides` 索引中的配方），不做任何按包名后缀猜测的默认选择：

- 若**只有一个** AUR 包满足该依赖（且之前没有为它记录过其他包），则直接自动选用；
- 若**多个** AUR 包都能满足该依赖，先查询 `/etc/locachy/aur-providers.conf`
  （`能力名=包名`）里已保存的选择；只要已记录的包仍在 AUR 中且仍满足版本约束，就直接沿用；
- 若没有记录，而其中**恰好一个**已写在某个应用的配置里（`/etc/locachy/containers/NAME.conf`
  的 `package=` 或 `extras=`，由预设填好），就用它：写在那里就是选过了。应用以后单独重新构建时
  也一样，例如只有其中一个包有更新；
- 若**尚未记录**，或者随滚动更新后**先前记录的包已失效/不再满足依赖版本约束**
  （即便此时只剩一个候选包，也不会在用户不知情的情况下改用其他包），任务会在构建或改动
  任何内容之前以状态 `4`（任务的 `choices` 状态）停下，列出所有候选包及其版本、票数、
  过期状态与简介，供用户选择并更新记录。

在 `packages` 中按 `p`（或点击 `[p: choose provider]`）即可从列表直接选中并保存到
`/etc/locachy/aur-providers.conf`，随后按 `g` 继续刚才暂停的任务。在安装过程中，
安装器也会在写入磁盘前的预检阶段和目标构建阶段以相同的状态 `4` 暂停：在安装界面按 `s`
（或点击 `[s: choose provider]`），或在终端执行 `locachy-install --set-provider 能力名 包名`，
随后按 `c`（或执行 `locachy-install --resume`）继续；预检阶段保存的选择会自动带入目标系统的
`/etc/locachy/aur-providers.conf`。在已安装系统的终端里也可用
`sudo locachy-build --set-provider 能力名 包名` 记录、
`sudo locachy-build --clear-provider 能力名` 清除，或用 `locachy-build --providers`
查看已保存记录；在设置的 **软件与更新 → AUR 依赖提供者** 中同样可以查看和清除。

用户明确点名安装的包，只要 AUR 里有同名配方就保持原名不变；同一批请求中已显式列出的
包若满足某项依赖，也会直接用于满足该依赖而不再重复询问。`locachy-build` 会在一次性
构建根中按拓扑顺序先编好选中的 AUR 依赖包，再构建上层包；`locachy-build --files`
也会按包名、`.PKGINFO` 的 `provides` 与同一份已记录选择匹配缓存文件（遇到未决歧义
或与已记录选择不符时直接报错停止，绝不猜测）。

执行 `locachy-pkg apply` 时，宿主 AUR 包分为两类处理：

- **阻塞软件源升级的宿主 AUR 包**：当前依赖会卡住本次软件源升级的已装 AUR 包
  （例如共享库版本升级如 `libjxl` `0.12` 升到 `0.13`，即使 AUR 包本身版本号没变），
  以及文件仍留在旧版 `usr/lib/pythonX.Y/site-packages/` 下的 Python AUR 包，都会在改动
  宿主之前，在已升到目标软件源版本的一次性隔离根里重编。本地补丁包继续走共享任务池
  并行编译；随后阻塞类 AUR 包按完整槽位预算串行编译并复用持久构建缓存（若计划中包含
  拥有 `usr/bin/pikaur` 的包则优先编好封存，使后续 AUR 任务直接继承新版助手；若
  `pikaur` 缺失或因 Python 跨次版本升级而无法运行，`locachy-build` 会自动退回
  `makepkg` 直接编译，或在一次性根内重新自举）。所有封存的本地包和阻塞类 AUR 产物会在
  全新一次性根中一起安装核验（AUR 包检查完整依赖与动态库闭环 `pacman -T`，受跟踪本地
  包运行更新前的快速检查），再与软件源升级合并进**同一次**宿主 `pacman -Su` 事务。此处任一
  构建或核验失败都在改动宿主前中止。
- **非阻塞的宿主 AUR 更新**：仅自身有新版本、不会阻塞软件源升级的宿主 AUR 包，会在
  宿主升级成功之后（`apps`、`host` 阶段结束之后、容器更新之前）逐个独立
  构建并安装。单个包编不过时，保留它原来装好的版本，不会中断宿主升级、`locachy`、
  其他宿主 AUR 包或容器更新。

每次构建都从 pikaur 里与 AUR 一致的配方克隆开始：构建会改动克隆（VCS 配方的
makepkg `pkgver()` 改写 `PKGBUILD`，pikaur 重写 `.SRCINFO`），AUR 上的配方一变，
git 就会拒绝下一次拉取。因此 `locachy-build` 在构建前把每个克隆复原
（`git reset --hard`、`git clean -fdx`），git 无法复原的克隆直接删除，由 pikaur
重新克隆。pikaur 为各个包保留的构建目录也一并删除：上次构建配置好的 meson 或 cmake
构建目录指向的源码布局，配方现在可能已经没有了。下载缓存（Go、Cargo、git）保留到 Apply 结束；之后构建用户的 home 只留下密钥环（见“每次 Apply 只重建一次，以及各类缓存”）。

Apply 在改动应用预设、软件源数据库或软件包之前，先用 `locachy-build --check-keys`
查看**本次选中目标**（跳过未选中的目标以及正在运行或已冻结的容器）的 AUR 构建将核对
的源签名密钥。若同一次 Apply 还要安装 LOCachy 的源提交，该源照常先安装，再由更新后
的更新程序在改动任何宿主目标之前查看密钥；此时的拒绝会保留已安装的源，其他一概不改。
该命令会解析配方及其 AUR 依赖（若存在未记录的多候选依赖或失效旧记录，则以状态 `4` /
`choices` 在改动前拒绝），读取各配方在 AUR 上的 `validpgpkeys`，并只在构建用户的密钥环中
查找这些密钥。它不构建任何东西，也不获取、导入或信任任何密钥。
只要有一个密钥尚未被信任，整次 Apply 即以状态 3 拒绝（任务的 `keys` 状态）。对每个密钥，
它会显示：包名、指纹、声明该密钥的配方（及其 `.SRCINFO` 链接）、配方中的签名源，以及
用来核对的上游项目。它还会显示 root 在核对之后要执行的命令：
`locachy-build --trust-key 指纹`（packages 里显示为前面加 `sudo` 的版本，在终端里执行）。
由于什么都没有改动，密钥信任之后直接重新 Apply 即可。这种拒绝报告为“事务前拒绝”
（refused before any change），绝不写成“not done”。“not done”只表示某个目标已经开始
执行后失败。只有人能添加密钥，没有任何选项或变量能跳过这次查看。构建本身遇到未信任的
密钥时仍会停下，作为第二道防线。

## 应用预设

应用预设来自单独的仓库（`apps_repo`、`apps_branch`），不来自源码。检查把其目录的提交固定为
`apps` 目标；应用在源码之后、宿主之前安装它，合并跟随预设的配置，从不为此构建或安装软件包。
这一步失败不阻止其他部分。见 [APPS.zh.md](APPS.zh.md)。

## 容器重建

`apps`、`host` 及非阻塞的宿主 AUR 更新完成后，Apply 再处理剩余的容器目标。
正在运行或已冻结的容器会报告未完成并保持原样，不阻塞已关闭的容器。多个已关闭容器一起
更新时，Apply 先合并去重它们计划中的 AUR 与本地包，在重建 overlay 之前先把每个唯一的包
统一构建一次到 `/var/cache/locachy-pkgs`（批量 AUR 构建失败时按单包拆分隔离，避免拖累
无关容器，并在日志里写明是哪个包编不过导致该容器保留旧构建）。

随后，隔离容器的 overlay 构建（`locachy-app build`）按有界并发数并行执行（默认
`min(4, max(1, cpus // 2))`，可用 `LOCACHY_CONTAINER_WORKERS` 覆写），每个容器的输出单独缓冲，
完成后再整段输出到对应目标标题下以免日志交错。每次 overlay 构建的挂载命名空间内，宿主共享缓存
`/var/cache/pacman/pkg` 以只读方式作为第一个 pacman `--cachedir` 挂载，容器私有的临时缓存目录
作为第二个；下载完成的包在构建成功后按先签名后归档的顺序原子提升回宿主共享缓存。具有真实系统
访问权限的应用（`host="1"`）会修改宿主 pacman 数据库，始终在隔离容器构建全部结束后串行执行。

只要 `host` 和 `locachy` 本身成功，即使个别应用预设、非阻塞宿主 AUR 包或容器失败，
Apply 也会正常结算 `source-pending` 并刷新已保存的更新计划（同时仍返回非零状态并列出
失败的应用，让用户看到失败项）。只有 `host` 或 `locachy` 本身失败时，才保留原计划供重试。

## 每次 Apply 只重建一次，以及各类缓存

每次 pacman 事务都会触发重建钩子（`91-locachy-rebuild.hook`），针对当前宿主重新编译
LOCachy 的程序（`make.sh --boot`）。一次 Apply 会执行好几次宿主事务（密钥环、宿主、GPU 包、
宿主 AUR 更新、宿主应用）；Apply 期间，这些事务的钩子只提示程序会在更新结束时编译，
Apply 在最后、容器之后统一编译一次。中途有目标失败也照样编译，所以推迟的重建不会丢；
编译失败的话，下次检查会再列出来。手动执行的 pacman 事务仍然立即重建。

所有构建共用一个任务槽位池。槽位数取当前进程可用的 CPU 数（CPU 亲和性与 cgroup `cpu.max`）
和可用内存的 GiB 数（`MemAvailable` 与 cgroup `memory.max`）中较小的那个，由
`locachy_transaction.py build-slots` 给出。槽位就是 GNU make jobserver 里的令牌。预构建更新的
软件包工作进程照旧从中取用（每个软件包构建根还要求 2 GiB 磁盘）。`make.sh` 编译基础库和各个程序
也用同一套办法：每个编译任务先取一个令牌，gcc 链接时优化拆出的任务也从同一个 jobserver 取，
编译和链接加起来不会超过池子的槽位数；在别的构建里启动的 `make.sh` 直接加入那个构建的 jobserver。
每个编译结束后整段打印它的输出，按开始顺序排列，每个失败的产物各有一行 `FAIL`。

全新安装会运行两次 `make.sh`：第一次在软件包装齐之后；第二次在这台电脑的各项选择（机型配置、键盘布局、
账户、驱动包）写进新系统之后。第二次照常做其余所有步骤，只是不再编译结果不会变的程序。两次都带
`--reuse /.locachy-installer/programs`，这个文件记录程序是用什么编译出来的：源码、编译器、各个库的编译参数、
每个含有头文件、库、`.pc` 文件或 gcc、musl 组成部分的已安装软件包（用 pacman 保存的文件校验和来识别），
以及编译出的每个程序的校验和。只要有一项不同，就全部重新编译，并在日志里写明变了什么。
系统更新和重建钩子不使用这份记录，始终全部编译。

预构建批次之外的 AUR 或本地构建（不阻塞的宿主 AUR 更新、容器的 AUR 包）在构建锁下单独运行，
make 任务数就用池子的槽位数；写了 `options=(!makeflags)` 的配方仍然只用一个。
`/etc/pacman.conf` 让 pacman 同时下载五个文件
（`ParallelDownloads = 5`，上游默认值）；此前装好的系统要等下次 `locachy-repos apply`
写这个文件时才会加上这一行。

下载的软件包只放在一个地方：宿主的 pacman 缓存（`/var/cache/pacman/pkg`）。宿主事务、
构建根和容器构建都从这里取，也往这里放。`host` 与 `locachy` 都成功的 Apply 结束后，
没有任何已装软件用到的包文件会被删除，缓存不会随每次更新越积越多：

- pacman 缓存里的文件，只要它的确切版本仍装在宿主或某个容器（该容器当前这一版构建）里，
  就保留。这相当于 `pacman -Sc` 的默认 `CleanMethod = KeepInstalled`，只是同时照顾宿主和
  所有容器，pacman 自己做不到（它一次只读一个数据库）。旧版本、哪里都没装的包、没下完的文件，
  以及 pacman 为 LOCachy 自己的包另存的带哈希名的副本（这些包已经作为预构建产物保存）都会删除。
- `/var/cache/locachy-pkgs`（`locachy-build` 的产物）里的文件，确切版本装在某处的保留；
  已装软件重新构建时要用到的包（它的 `makedepends`，按 `provides` 追溯）保留最新一版。
- 每次检查都会在 `/var/lib/locachy/local-packages/transactions` 下生成一份预构建快照。
  保存计划时，新计划和已装本地包的记录都没有引用的快照会被删除。
- 构建用户的 home（`/var/lib/locachy/builder/home`）只保留密钥环，也就是人确认信任过的源签名密钥。
  构建留下的东西（配方副本及其源码、AUR 克隆、Go/cargo/npm 的缓存）都会删除，下次构建需要时重新下载。

pacman 正在运行（持有数据库锁）或有构建正在进行时，对应的缓存保持原样，下一次 Apply 再清理。
每个本地包上一次安装的归档保存在 `last-good` 里，Apply 保留它以便回退。

## 更新何时生效

更新装好后会自己生效，不用谁来挑时间重启。每当一个系统任务结束（Apply、增删软件包、换内核），
进程 1 会查看还有哪些东西在用已被更新替换掉的旧文件，再分别处理：

- **服务**：文件有变化的服务立即重启。
- **进程 1**：如果它自己的程序换了新版而内核没变，就原地换成新程序，由新程序接管正在运行的一切。
  容器、打开的程序和画面（共享显示、扩展屏、锁屏）、SSH 会话、计算环境都保持原样，不会关闭，
  也不会暂停。只有在系统任务正在运行、屏幕或输入正在交接、锁屏正在打开或关闭时它才稍等，
  这些一结束就立即换上。
- **新内核**，或者某个不能在你使用时重启的服务有了变化，就需要重启整个系统。两条消息总线就属于这种服务
  （重启其中一条会断开所有程序的连接）；rc.conf 用 `live_restart_session_bus="0"` 和
  `live_restart_system_bus="0"` 标明它们。系统会等打开的程序和应用容器关闭、宿主机上的 SSH 会话退出、
  计算环境不再忙碌（见下文）、系统任务结束，再重启。扩展显示程序本身（`extdisplay` / `extdisplay --send`）不会推迟这次重启，
  因此只跑着连接程序的机器在空闲时仍会自动切入新内核。然后直接切到新内核（kexec：快速切换，不经过固件）；
  如果下面的设置要求完整重启、kexec 会让磁盘无法自动解锁（用自己的安全启动密钥并把 TPM 绑定到 PCR 11 时）、
  启动镜像里带有设备树（kexec 不会换掉它，见 [ARCHITECTURES.zh.md](ARCHITECTURES.zh.md)），或者 kexec 失败，
  就经过固件完整重启。在此之前，正在运行的内核照常工作，包括它的模块。
- **你的程序**如果还在用旧文件，不会被关掉：下次启动时就用上新版本，在那之前会列出它们的名字。

空闲的 systemd 计算容器不会推迟重启。判断时，容器里不能有 SSH 会话、退出登录后仍在运行的后台会话、
`user@*.service/init.scope` 以外的用户服务、本地维护终端、仍打开的 GPU 或计算加速器文件描述符，
也不能有客体通过 `systemd-inhibit` 为 `shutdown` 持有的 `block` 或 `block-weak` 锁。只阻止 `sleep` 的锁不影响重启。
如果 systemd 容器仍在忙碌，或有非 systemd 容器、微型虚拟机仍在运行，系统就会继续等待。
`/run/locachy/update-state` 中的 `blockers=` 一行会写明正在等什么。对于 systemd 容器，还会附上活动摘要，例如
`compute:env-NAME (1 SSH; GPU active)` 或 `compute:env-NAME (4 detached)`。进程 1 通过内核的
`inotify` 监听 cgroup 和客体的 `/run/systemd/inhibit`；如果容器里仍有进程打开 GPU 设备，但没有其他任务活动，
也会监听设备关闭的事件。收到通知后会重新判断。见[如何判断计算环境是否空闲](COMPUTE.zh.md#如何判断计算环境是否空闲)。

系统不会为了等到空闲而停止或强行结束正在运行的任务。

如果系统是用另一个启动映像启动的，而不是已安装的那个，比如你在固件菜单里选了 `LOCachy (Previous)`
（见 [EFI.zh.md](EFI.zh.md)），它就一直用这个映像运行：不会自己切到新内核，也不会自己换上新的进程 1，
并在显示更新状态的地方说明。下一次更新会照常生效；重启则会启动已安装的映像。

两个设置在“设置 → 软件与更新 → 软件更新”，默认值写在 rc.conf 里：

| 设置 | rc.conf | 取值 |
|---|---|---|
| 更新生效方式 | `update_apply="all"` | `all`：以上全部自动进行；`services`：只自动重启服务，进程 1 和新内核等你手动重启；`off`：什么都不自动重启 |
| 更新所需的系统重启 | `kernel_swap="kexec"` | `kexec`：机器允许时快速切换；`reboot`：总是经过固件完整重启 |
| 允许已配对的电脑运行更新 | `extdisplay_remote_update="0"` | 默认关闭。开启后，已配对的电脑（不含一次性线缆会话码）在扩展显示打开期间可通过已认证连接检查更新、发起更新、查看状态与原始任务输出，并快速原地重载扩展显示。软件源签名密钥与 AUR 依赖选择仍由本机 `sudo` 决定，主机重启继续按 `update_apply` 与 `kernel_swap` 在空闲时自动进行。 |

无论怎么设置，还没生效的部分都会显示出来。有东西在等时，顶栏出现“更新”块（显示在等几项、正在切换或失败）。
主页标题下多一行，写明待完成的步骤和在等什么，用的是平常的说法：系统任务、屏幕交接、锁屏、程序、容器、
SSH 会话、计算环境。packages 在计划上方显示同样的一行；Apply 之后还显示结果：进程 1 在任务结束后查看完之前，
显示“仍在检查”，之后显示重启了哪些服务、进程 1 已换上还是在等、需要重启系统以及在等什么，或者失败及其原因。
`locachy-pkg status` 会打印这些内容，Apply 结束时也会打印。这些地方读的都是 `/run/locachy/update-state`，
这个文件只由进程 1 写入，它们只显示文件里写的内容。

Apply 结束时，先按本机已知的结果记下做完了什么、还剩什么、源码已经装好；然后等进程 1 重启完文件被换掉的服务、
网络恢复到更新前的样子，再联网检查一次。网络没有恢复或这次检查失败时会说明原因，先前的记录照样有效。

## 运行中的旧更新器无法检查时

检查最先查找更新的 LOCachy 源码。若有更新的源码，而当前更新器随后无法检查宿主
（其配方、合约或镜像出错），计划仍会给出这份源码：宿主和容器显示
`checked after the LOCachy source update`，并附一条说明原因的提示。应用其中任何一项都会
先安装这份源码，再由它带来的更新器检查其余部分。没有更新的源码时，检查照下文所述失败。

`c` / 检查操作先运行当前更新器。同步失败必须显示 pacman 的具体软件源、HTTP、签名、数据库或文件系统错误；`checkupdates` 那句笼统的 `Cannot fetch updates` 不足以诊断，也不代表没有网络。检查失败不更改宿主软件包数据库、已发布的软件源数据库、软件包或成功计划；完整错误进入已有任务输出区与日志。

若检查因软件源、镜像、本地补丁配方、配方检查或 AUR 问题失败——或者需要先单独把 LOCachy 源码与更新器升级到最新再检查宿主——可以单独更新 LOCachy 源码与更新器：

- 在 `packages` 的「更新」页按 `u`（确认 `y`），或以 root 运行：

  ```sh
  locachy-pkg source-update
  ```

该操作作为固定系统任务 `locachy-source` 运行（持有 `/run/locachy/pkg.lock`），只拉取 `update_repo` 的 `update_branch`（配置了 `trusted-signers` 时照常校验签名），复用与正常应用相同的源码发布日志原子更新 `/usr/local/src/locachy`，并运行 `install-pkg-tools` 与 `declare-packages`，不碰 pacman 数据库、本地配方、AUR、宿主包或容器。在 `source-unbuilt` 尚未完成重建前，`install-pkg-tools` 不覆写 `/usr/local/lib/locachy/` 下旧程序正在使用的共享模块，新版更新工具直接从 `/usr/local/src/locachy/link/` 加载自身配套模块；下一次应用更新时，`make.sh --boot` 会在隔离容器构建之前一次性把共享模块、脚本与程序全部换齐。原有旧计划会被 `plan_inputs()` 自动作废，`source-unbuilt` 保持到下次按 `c` 检查、`a` 应用更新宿主并重编程序为止。

如果更早期的旧更新器还没有 `source-update`，或更新器本身已损坏无法执行，可在终端里用 `sudo` 以 root 身份热替换脚本，不必重装或重启：

1. 从核对过的确切 LOCachy 源码取得候选 `locachy-pkg`，保存成普通文件，核对随该修复提供的完整 SHA-256；不把下载内容直接接给 shell。

   ```sh
   sha256sum locachy-pkg
   ```

2. 用仓库里的 `tools/repair-updater.py`，传入候选文件及完整 SHA-256。它只解析语法而不执行候选，拒绝 symlink 或可被其他用户写入的目标，不等待地取得 `/run/locachy/pkg.lock`，在 pacman 数据库忙时拒绝；用带旧哈希名称的硬链接保存旧文件，再原子换入已核验文件。不执行包事务、不重启任何服务。

   ```sh
   sudo python3 -I tools/repair-updater.py ./locachy-pkg FULL_SHA256
   ```

3. 运行 `sudo locachy-pkg source-update`。它会装上这份已审阅源码的其余部分，让更新器和它用到的辅助模块保持同一版本。然后回软件包界面再按 `c`，这次检查仍是普通 `pkg-plan` 任务。若仍失败，就按它保留下来的 pacman 原因处理，不能猜成断网。

恢复工具不会杀掉已登记的包任务。包域锁忙时，等 Home/Packages 显示的任务结束后重试。校验失败或发布中断时，原更新器保持完整。此入口仅用于旧更新器恢复，不是另一套更新机制；后续正常源码优先更新完成后，仍由普通任务中的 `install-pkg-tools` 安装该已提交源码的更新器。

## 软件源分层

LOCachy 把软件源当作一组分层来读，优化程度最高的在最前：本 CPU 及其以下各级的
CachyOS 构建，然后 ALHP，然后 `[cachyos]`，最后 Arch（顺序由 `locachy-repos`
写定）。ARM64 上只有 Arch Linux ARM 的软件源（见 [ARCHITECTURES.zh.md](ARCHITECTURES.zh.md)）。
对某个软件包，无论它在哪一层，都取版本最新者；只有版本完全相同时，才取
更高（更优化）的一层。同一发布版的重新构建带有更高的 `pkgrel` 后缀（`3.6.5-1.1`
比 `3.6.5-1` 新），因此已重新构建某发布版的那一层，胜过其下的旧构建。

主板专用内核 `linux-board` 在本机有一个单独的软件源（见 [ARCHITECTURES.zh.md](ARCHITECTURES.zh.md)
的“主板专用内核”）。检查更新时会到内核的来源处查找新版本，并在本机做成软件包；应用更新时与其他
更新一起安装。对方服务器没有响应，或者它的密钥没有被信任时，检查会说明原因，已装的内核保持不变，
其他更新照常进行。如果新内核启动不了这台机器，在固件的启动菜单里选 `LOCachy (Previous)`
（见 [EFI.zh.md](EFI.zh.md)）。上一个软件包也保留在 `/var/cache/locachy-pkgs/board` 里。要手动装回它，
把 RELEASE 换成那个内核的版本名（`ls /usr/lib/modules`），它的模块可能还在：

```sh
sudo pacman -U --overwrite 'usr/lib/modules/RELEASE/*' /var/cache/locachy-pkgs/board/文件名
```

下一次更新会再次装上较新的版本。

pacman 自身只从第一个含有该软件包的软件源取包，不管那个构建多旧。尚未重新构建新
发布版的那一层，会把旧版本及其链接的 soname 摆在更新的下层构建之前。优化过的
openssl 以及基于它构建的 tor 因此可能被压住，而 Arch 较新的 openssl 却被提供，更新
就会出错。

`locachy_stack.py` 实现这一规则，用于：

- 检查与计划。有超时限制的 `pacman -Sy` 使用明确指定的私有 DBPath，先在 `/var/lib/locachy/checkupdates`
  下新建的暂存目录中取回并验签数据库，通过后再原子替换 `/var/lib/locachy/checkupdates/sync`。
  暂存目录里事先只放上一次完整合并时的数据库，内容和镜像时间都与 `stack-merge.json` 的记录逐字节一致，
  绝不放半截 `.part` 或记录里没有的文件。pacman 随后只下载镜像表示已更新的数据库（与 `pacman -Sy`
  相同，不是 `-Syy`），并对软件源签过名的数据库逐个验签（Arch 和 Arch Linux ARM 的数据库都没有签名）；沿用的旧副本按镜像当前提供的签名验证，验不过就整份重新下载。
  所有数据库都没变时，不再重做合并。若某镜像返回
  HTTP 200 但数据库与签名错配（`libalpm` 不会自动切换镜像），`locachy_stack.py` 会在不降低 `SigLevel`
  的前提下可见地改试该软件源列表中的下一个镜像。分层视图位于 `/var/lib/locachy/checkupdates/merged`。
  更新列表、显示的信息及搜索都读这个视图。ALHP 的镜像主要按速度排序（见下文“镜像排序”），
  因此较旧的镜像仍可能提供数据库，更新随之使用该镜像的数据。
- 宿主应用。合并后的数据库在 pacman 自己的锁下替换 `/var/lib/pacman/sync`，并记录
  在 `/var/lib/locachy/sync-published.json`。当宿主更新（或一次性预构建根）中包含拥有
  `/usr/share/pacman/keyrings/*.gpg` 的已装密钥环软件包时，系统会在同一份已验证快照上先单独升级这些密钥环
  软件包，让其安装脚本完成密钥导入，再执行 `pacman -Su` 校验并安装其余软件包。LOCachy
  从不运行 `pacman -Syu`：原始刷新会把软件包从分层中拿出来。
- 全新根（`make-root.sh`）。数据库另行取回并合并进新系统，新系统把它们记为已发布
  的数据库，然后用 `pacman -S` 安装。
- `locachy-repos` 在启用或停用某个分区前的软件源检查，以及软件包密钥环重建与校验。

合并后的数据库经过改写，本身不带签名。其中的软件包仍逐个验证签名：`SigLevel` 为
`Required DatabaseOptional`，接受未签名的数据库，而每个软件包都保留自己的签名。

改写后的数据库时间设为纪元时间（0）。pacman 刷新时，只有镜像上的副本比本地文件新，
才会下载数据库，但本地缺少的签名仍会取回。若按合并时刻标时间，改写后的数据库可能
比镜像上的新：pacman 保留它，却配上镜像的签名，两者永远对不上，每次刷新都会失败。
时间为 0 时，普通的 `pacman -Sy` 会连同签名把它完整重新下载，下面的 guard 随后便能
发现它已被替换。

`locachy-pacman-guard` 会拒绝手动输入的 pacman 事务，前提是宿主的数据库已不再是
LOCachy 发布的那一份（例如手动执行过 `pacman -Sy`），且不做任何改动。运行
`locachy-pkg plan`，再运行 `locachy-pkg apply host`，即可重新发布分层。自记录引入
以来还没有过 LOCachy 更新的系统尚无记录，因此在首次更新写入记录之前，不会因此原因
被拒绝。

构建根（`locachy-build`）是宿主的一次性副本，不是已安装的系统，所以宿主自己的
`/etc/pacman.d/hooks`（这个 guard、启动映像、重建、`92-locachy-runtime.hook`
以及 `93-locachy-ime-deploy.hook`）不会在其中运行：
构建自身的 pacman 为 AUR 包装构建依赖（例如 `dkms`）时，既不会占用宿主的软件包域，也不会影响宿主服务或重建宿主。
在运行 LOCachy 进程 1（无 systemd）的实机宿主上，`92-locachy-runtime.hook`（`locachy-runtime-hook`）
让 LOCachy 已经在运行的服务重新读取这次事务改动的配置：udev 规则变了就 `udevadm control --reload`
（未禁用时再触发并等待），系统 D-Bus 配置变了就 `ReloadConfig`。它只做这两件事。软件包自带的
sysctl、binfmt、tmpfiles 和 modules-load 文件，无论这个钩子还是开机流程都不会套用：进程 1 只套用
LOCachy 自己的 `/usr/local/lib/sysctl.d/50-locachy.conf`；开机时要多执行或多改什么，由人决定，
不随软件包更新自动发生。`93-locachy-ime-deploy.hook`（`locachy-ime-deploy --hook`）会在
Rime 方案、插件、`librime` 或 `/usr/share/dict/words` 变动后原子部署 `/var/lib/locachy/rime`
并向 `locachy-bar` 发送重载信号；`sudo locachy-pkg ime-deploy` 可随时手动强制重部署并重载，
`sudo locachy-pkg rebuild --force` 也会把 `--force` 传给 `make.sh`。

## 软件包密钥环维护

`locachy-repos keyring`（系统任务 `repos-keyring`，或在「设置 → 软件源」中的「软件包密钥环」一行按 Enter）
在不降低 `SigLevel`、也不自动信任陌生公钥的前提下，维护并修复 pacman 的 PGP 信任链：

1. 若 `/etc/pacman.conf` 引用了非打包密钥环（如 ALHP）且本地缺失文件，则通过 `locachy_install_keys.py`
   中带校验和核对的单一来源补齐。
2. 在同级暂存目录中用 `pacman-key --init` 与 `pacman-key --populate`（覆盖 `/usr/share/pacman/keyrings`
   下全部 `*.gpg`）原子重建 `GPGDir`，经 `locachy-net` 刷新已信任的根密钥，再在 pacman 数据库锁下原子替换（失败自动回滚）。
3. 通过 `pacman -Qoq /usr/share/pacman/keyrings/*.gpg` 动态发现已装密钥环软件包并用 `pacman -Qkk` 检查完整性；
   在私有挂载命名空间（`with_local`，不改写 `/var/lib/pacman/sync`）中升级过期或重装受损的密钥环软件包。
   若某个软件源因依赖另一软件源里的新版密钥环软件包而导致全量刷新失败，会逐源在严格 `SigLevel` 下同步，
   先由已验签的软件源升级密钥环软件包。
4. 若系统装有 `/usr/bin/archlinux-keyring-wkd-sync`，则经 `locachy-net` 运行以更新已有打包者密钥签名。
5. 最后对全部已配置软件源做一次干净的全量严格同步校验；全部通过后才写入 `/etc/pacman.d/.locachy-keyring`。
   失败时不写入已验证记录，并直接输出真实 pacman 错误、系统 UTC 时间及人工核验指纹步骤。

## 镜像排序

`locachy-repos rank` 从本机为 `/etc/pacman.d` 中的镜像列表排序：Arch 的用 reflector，
CachyOS 和 ALHP 的用 rate-mirrors。ARM64 上只有一个列表，即 Arch Linux ARM 的：由 rate-mirrors 的
`archarm` 模式按速度排序，普通 HTTP 镜像也收录；它没有给出镜像时，改测当前列表里的镜像。
排序作为系统任务运行，经过已开启的网络层。某个列表只有
在排序得到镜像时才会被替换。若列表是之前的排序写入的，而这次排序得到的镜像不到它的一半，列表
也保持不变：曾有一轮测速中大部分镜像超时，把 CachyOS 的列表从 16 个镜像缩成了 1 个。此时任务
日志会说明这一点，这次排序仍算完整排序。软件包自带的列表，只要排序得到镜像就会被替换。在设置的"软件源"中，"镜像"一行按 Enter 即手动排序。这一行
也显示上次完整排序的时间。完整排序指每个列表都得到了镜像的那一次，记录在
`/etc/pacman.d/.locachy-ranked`。

列表收录哪些镜像：CachyOS 的镜像 API 列出每个 CachyOS 镜像的健康状态和同步延迟。凡是它列为
https、健康、未过期且落后不超过 10000 秒（cachyos-rate-mirrors 使用的 RATE_MIRRORS_MAX_DELAY）
的镜像都会测速，列表收录其中每个有响应的镜像（2026-11-11 有 27 个这样的镜像）。rate-mirrors 自带
的 cachyos 模式只测本机附近每个国家的两个镜像，所以它给出的列表只有它碰巧测到的那几个：一次测试
得到 16 个，几分钟后只有 1 个。API 没有响应时，测速的是当前列表里的镜像。ALHP 的候选镜像来自 ALHP 自己的
列表，取上游发布的版本：AUR 的 `alhp-mirrorlist` 指明仓库和标签，每次排序时在 `locachy-net`
中取该标签的 `mirrorlist`，并留作列表旁的 `.alhp-mirrorlist.upstream`。取不到时，排序会说明原因，
并对上一次取得的列表（或当前列表）里的镜像测速。列表收录其中每个有响应的镜像。

ALHP 和 CachyOS 的顺序遵循用户的规则。规则只决定顺序，每个有响应的镜像都保留：

- 基本顺序按速度，最快的在前。
- 速度不低于最快镜像一半的镜像中，数据最新的在前。ALHP 的日期取所测数据库的 Last-Modified，用只取
  一个字节的 GET 读取（有的镜像会重定向到不接受 HEAD 的存储）。CachyOS 的日期用其 API 报告的同步
  延迟，因此不增加请求。
  有已知日期的镜像排在没有日期的前面；日期相同或都没有日期时，较快的在前。所以最快的镜像
  不一定排第一：数据比它新的镜像，或在它没有日期时有日期的镜像，会排在它前面。
- 其余镜像按速度排列。

镜像还会定期重新排序：

- 由谁运行。进程 1 启动服务 `service_repos_rank`（`locachy-repos rank-timer`）。它一直
  睡到下一次排序到期，然后提交固定的系统任务 `repos-rank-due`（`locachy-repos rank --due`）
  并等它结束。任务在排序之前会再判断一次是否到期。
- 间隔。间隔是 rc.conf 的 `repos_rank_days`，单位为天，允许小数：`0.5` 表示每 12 小时。
  安装时会把 `repos_rank_days="1"`（每天一次）写进 rc.conf，每次更新也会在缺少时补上。
  0 或更小表示只手动；不是数字的值按 1 处理；大于 3650 的按 3650 处理。在设置中它对应
  "软件源"下的"自动重新排序镜像"一行，可选只手动，或每 1、2、3、5、7、14 天。这一行也
  显示下一次排序的时间，即 `locachy-repos status` 的 `next` 行：本地时间、`now` 或 `off`。
- 何时到期。间隔从上次完整排序算起，不论是谁做的，所以手动排序会把下一次推后。没有记录，
  或上次排序留下了没有镜像的列表时，立即到期。
- 失败。排序失败后一小时再试，不会更早。失败包括任务失败或被取消，以及排序留下了没有
  镜像的列表。
- 修改。服务每次醒来都重新读取 rc.conf 和记录。两者任一改变时（通过对 `/etc/locachy`
  和 `/etc/pacman.d` 的 inotify），以及最迟每天一次，它都会醒来。因此改间隔不需要重启。
  它的定时器按墙上时钟（`CLOCK_REALTIME`）计时，所以在睡眠或休眠期间到期的排序会在唤醒后
  运行。
- 关闭。设置 `repos_rank_days="0"`，或在设置中选择"只手动"。服务继续运行，但不再排序。
  不要靠删除 `service_repos_rank` 一行来关闭排序：下次更新会把它写回去。

## 软件包合约

准备好的更新针对一个固定的宿主快照构建和测试。`locachy-build
--validate-prepared DIR` 在一次性目标根中一起安装封存的候选包，再运行可信的
快速检查，然后才允许宿主软件包事务。证明绑定完整候选包集合、目标包、源码哈希
和合约 ID。检查失败、证明缺失或不匹配都会在宿主事务前停止更新。

受跟踪配方的 `upstream.json` 声明更新器需要知道的事：`gate`（其证明必须带有的契约 ID）、`inputs`
（其目录里除 `upstream.json`、适配脚本和文档外的每个文件）、`jobserver`（`make`、`ninja` 或 `cargo`，
可加入共享任务池的构建工具；`none` 表示配方没有编译步骤，它进池子构建，
生成的配方若含 `build()` 或 `check()` 就会报错；缺省则串行构建；其他取值会让检查更新停下）和可选的
`build_weight`（较重的配方先开始）。更新检查
（`link/local-package-gate`）运行配方自己的 `tools/test-NAME.sh`，该测试支持时传入 `--update-smoke`，
所以新增配方不必改检查脚本。`"provider": "git"` 的配方（`pkgbuilds/gpu-unlock`）不属于更新事务：
它的上游是一个 git 仓库，由 `locachy_upstream.prepare_git_candidate` 固定到某一次提交，按需由
`locachy-build --local` 构建，其软件包作为该配方的本地包安装并记录。

检查更新时，先问 Arch 打包仓库（GitLab）稳定版本的标签指向哪一次提交，再取那次提交里的配方文件。
同一次提交的文件不会再变，所以只要某个候选（不论属于哪个配方）已经封存过同一标签、同一提交的
文件，而且记录的散列仍然对得上，就直接从 `/var/lib/locachy/local-packages/upstream/` 读回，
不再下载。各个受跟踪配方同时检查。ARM64 上的稳定版本取 Arch Linux ARM 的版本；如果那是它自己的
重新构建，Arch 没有对应的标签，就用 Arch 为被重新构建的那个发布版打过标签的配方
（见 [ARCHITECTURES.zh.md](ARCHITECTURES.zh.md) 的“在 ARM64 上构建 Arch 的配方”）。

| 软件包 | 更新时运行的快速检查 | 单独运行的完整检查 |
| --- | --- | --- |
| `labwc-locachy` | 无头启动，以及 Wayland 和 clipboard-guard 套接字 | 宿主客户端重建；clipboard、restricted clipboard、guard 策略、cgroup freezer；inner-edge、bar-corner、corner snapping 与 drop gate |
| `libmupdf` | 独立打开 Markdown 标题锚点，且不加载系统 `cmark-gfm` | PDF、EPUB 和 `view-render` |
| `libpaper` | 重复 init/done、目录清理和 XDG 所有权 | 启用泄漏检测的 ASan/UBSan |
| `libva-intel-driver` | 驱动 `dlopen` ABI 校验及 VPP 声明支持 BT.601/BT.709/SMPTE 240M | 启用泄漏检测的 ASan/UBSan 下复跑上述检查 |
| `libinput` | epoch、`libinput.so` 提供项、Panasonic 圆形触控板 quirks、链接和 context 创建 | 修补后的 circular-scroll litest 与 pointer VM 仍是单独的发布检查 |
| `libinput-tools` | CLI 命令和辅助程序、无 debug GUI、ELF/运行库依赖及与 `libinput` 的版本匹配 | 没有另一套完整套件 |

上游自己修好了某个问题后，删除 `pkgbuilds/` 下对应的目录，就不再带这个补丁。装着 LOCachy 自己构建的
那个包的机器，会在下一次更新时换回软件源里的包。LOCachy 构建的包 epoch 更高，pacman 会认为它更新，
只靠 `pacman -Su` 永远换不回来。所以检查更新时会列出 `repo 包名 旧版本 -> 新版本 (the repository's again:
LOCachy's build is withdrawn)`，应用更新时在升级宿主的同一次事务里向 pacman 点名安装它；更新需要预先构建时，
每个构建根和检查根里装的也是软件源的包。事务完成后，原来构建出的包文件、它的构建记录，以及
`/var/lib/locachy/local-packages/` 下的其他留存文件（`NAME.json`、`NAME.build.json`、`upstream/NAME`、
`last-good/NAME`）一并删除。容器不需要另外处理：宿主每次变化后容器都会重新构建，软件源里有的包就从软件源装。

如果选用的软件源里都没有这个包，既不会删掉它，也不会不声不响地留着它：更新会停下并报出包名。这时可以卸载它
（`locachy-pkg remove NAME`），或选用有这个包的软件源。

仅供开发者使用：通常在应用前，于一次性开发宿主或根环境中对同一批封存候选包运行
`locachy-build --regress-prepared DIR SHA256`。传入事务快照／检查锁定时输出的固定
`plan.json` 的可信 SHA-256，不要事后对不可信的计划计算摘要来授权。命令在运行任何测试
之前校验固定的输入和原始已安装软件包指纹。

labwc 的完整检查会创建专用的 cgroup 子树和命名空间；没有可写的委派 cgroup v2 就会
失败。日志写到 `DIR/regression.*`；密钥信任通知、更新证明和宿主软件包均不变。两个
libinput 包在两种模式中使用同样的已安装检查。

预构建批次先跑一个基础阶段：把一个一次性根升级到固定的软件源快照，只做一次，并把各本地构建
要安装的软件源包下载到宿主的软件包缓存里（每个配方各自一次 `pacman -Sw`，pacman 照常验签）。
批次里后面的每个阶段都把自己的一次性根叠在这个基础层的只读视图上，快照只应用一次，而不是每个包一次。
每个独立构建的软件包仍有自己的根、包数据库和密钥环；它的 home 是叠在构建用户 home 上的一层，
构建完就丢弃；它以只读方式读取宿主的软件包缓存，缓存里没有的包会让构建停下并报出包名。
串行阶段（AUR 构建、合约检查）直接使用构建用户的 home 和宿主缓存。
同时运行的构建根数量由 CPU 亲和性和配额，以及运行时的可用内存和磁盘空间决定。
可用 `LOCACHY_BUILD_WORKERS` 另设上限。

GNU Make、Ninja 1.13 及以上版本和 Cargo 1.69 及以上版本通过 GNU Make FIFO jobserver 共享 CPU 槽位。
每个活动构建根自带一个隐式槽位，每个额外任务从共享池领取一个槽位。不为 worker
静态绑核，保留上游显式指定的 `-j1`。不使用 jobserver 的压缩和测试按 worker 限制并发。
所有构建结束后，池子会清点槽位；某个工具多拿或多还了槽位时只给出警告（GNU make 对自己的
jobserver 也是这样处理），每个包按它自己的结果判定。

配方没有声明 `jobserver`、工具不受支持或依赖需要从 AUR 获取时，走原来的串行阶段。这一阶段拥有池子的全部槽位：
Make、Meson、CMake 和 Cargo 都按这个数并行。编译或签名失败不会触发回退。
每个包的日志记录实际的 `makepkg` 开始和结束时间。最终验证仍会在新的一次性根中
一起安装全部候选包，之后才允许唯一的宿主事务。

构建检查会复用可信检查中相同的文件管理器对象，并分别记录准备、包构建、合约和宿主事务的耗时；输出显示最长路径，而不会把整个更新错误归给最后出现的包。它不会跳过合约或事务后重建。失败的批次保留在 `/var/lib/locachy/local-packages/transactions/`，不会静默复用未经验证的产物。

`tools/test-local-packages.py`、`test-update-transaction.py` 和 `test-prepared-builder.py` 会用替身检查这套编排。

## 添加包名

宿主的添加输入框接受空格分隔的多个包名，每个作为独立参数传递。后台先验证
整批请求，依次查询本地配方、软件源及 AUR，再更改清单。未知包名和查询失败
均不更改清单。既有的多名同一行按独立包读取；删除一个保留其他名字。

添加、删除声明仍会运行系统对账，而不只是单包 pacman 命令。
失败输出保存在其系统任务的日志 `/run/locachy/jobs/ID.log` 中（home 列出各任务，见 [JOBS.zh.md](JOBS.zh.md)）；prepared 更新失败时，计划及合约日志
保留在 `/var/lib/locachy/local-packages/transactions/` 下。
