# 应用预设

[English](APPS.md)

应用商店提供的配方（Edge、Firefox、微信、ChatGPT 等）放在单独的仓库 `locachy-apps` 中，
不在本源码里。本仓库只保留内置宿主工具的预设（`src/containers/`：`foot.conf`、`code.conf`、`steam.conf`）；
`code.conf` 与 `steam.conf` 运行系统自带的包装脚本（`steam.conf` 在宿主安装 `steam` 时自动启用，通过 `gamepad="1"` 使用专用 `gamepad` 组访问手柄而不暴露键盘，并通过 `seat_stop="1"` 让 1 号进程在拉起独立 seat 前先将其正常退出）。格式 2 的商店配方可用 `host="1"` 申请真实系统访问；
Packages 显示申请的模式，并在保存新授权之前要求确认。不写该键或写 `host="0"` 时，应用使用普通隔离文件系统。

ChatGPT 直接从商店配方选择安装，不必先手动安装宿主包。其代理需要实际的根目录、完整 home、
宿主工具和终端。它仍有进程命名空间、cgroup、自身的显示/总线接线，以及 home 管理的启动、冻结、恢复和停止。
它以用户身份运行，sudo 仍需认证。

读取和安装目录只有一个辅助模块：`src/link/locachy_apps.py`（由 `install-pkg-tools` 安装到
`/usr/local/lib/locachy/`）。更新器加载它；`make.sh`、live 入口和 `make-installer.sh` 以
`python3 -I locachy_apps.py validate|catalog|bootstrap ...` 运行它。

## 仓库（格式 4）

```
FORMAT          一行：4
apps/NAME.conf  预设
README.md, README.zh.md, LICENSE
tools/check.py  用某个系统自己的辅助模块检查本仓库：
                python3 -I tools/check.py PATH/TO/src/link/locachy_apps.py
```

其中的文件都是数据：只解析、校验，从不 source 或执行。第一个无效文件会使整个目录被拒绝，
已安装的目录保持不变：

- `FORMAT` 必须是本系统能读的格式（`1`、`2`、`3`、`4` 或 `5`），否则报 `not compatible: format N`。
  格式 2 增加 `host` 和 `wrapper`，格式 3 增加 `tor`、`own_tor` 和 `own_tor_port`，格式 4 增加 `optional`，格式 5 增加 `microphone`（旧格式仍不允许之后新增的键）。先更新系统再更新应用目录：旧系统会明确拒绝新格式，保留之前的目录。
- `NAME` 为 `[a-z0-9][a-z0-9._-]{0,62}`（且不以 `window-` 开头）。每个预设是普通文件（不是链接），至多 16 KiB，UTF-8。
  `apps/` 中不能有其他东西，且至少有一个预设。
- 每行是空行、`#` 注释或 `KEY="VALUE"`。键为 `package`、`extras`、`command`、`arguments`、
  `network`、`camera`、`screencast`、`directories`、`desktop`、`x11`，格式 2 增加 `host` 和 `wrapper`，
  格式 3 增加 `tor`、`own_tor` 和 `own_tor_port`，格式 4 增加 `optional`，格式 5 增加 `microphone`。
  未知键、重复键或其他任何行都会拒绝整个目录。
- 值中不能有 `"`、`\`、`$`、反引号或控制字符。`package` 是一个 pacman 包名；`extras` 与 `optional` 是空格分隔的包名（`optional` 会在软件包界面新建或编辑容器时显示为可开关项，勾选或取消会同步增删 `extras`）；
  `command` 是不含 `..` 和空格的绝对路径；`network`、`tor`、`camera`、`screencast`、`x11`、`host` 为 `0` 或 `1`；
  `directories` 是冒号分隔、不含 `..` 的绝对路径；`desktop` 是 `*.desktop` 文件名。
  `wrapper` 为空，或是不含 `..` 和空格的绝对路径：宿主程序（`host="1"`）的启动脚本，装好时代替其命令运行，
  并带上命令的参数（没装时照常运行命令，`locachy-app` 会说明）。`own_tor` 为 `0` 或 `1`，为 `1` 时必须有 `tor="1"`。
  `own_tor_port` 为空，或是 1-65535 之间、不以 0 开头且不是 `9050` 的 TCP 端口（为空即 `9150`）。
  `package` 和 `command` 必须有。
- **软件包 → 容器 → 麦克风**（`microphone="0"` 或 `"1"`）：关闭后仍可播放，但不能录音，也不能录下其他程序播放的声音。
  空白的新建表单默认关闭，保存时会写入这个值。未写此键的旧配置仍可录音；更新预设不会放宽现有权限。
  下次启动应用时生效；不适用于宿主程序或虚拟机。
- **屏幕共享**（`screencast="0"` 或 `"1"`）决定隔离应用能否请求共享屏幕，下次启动应用时生效。
  每次都要亲自选一块屏幕，不能单选窗口。宿主程序不受该开关限制，也可以提出请求。
  桌面门户仍在应用自己的 D-Bus 会话中运行；文件选择和设置仍由原来的组件提供。只有屏幕共享使用该应用专用的 PipeWire 连接；若该连接不可用，不会改用宿主的捕获或管理入口。
- 同时设置 `tor="1"` 与 `network="1"` 时：
  - 全局 Tor（`service_tor`）开启且 `tor-enforce` 已加载时，`locachy-app` 导出
    `TOR_PROVIDER=none TOR_SOCKS_HOST=127.0.0.1 TOR_SOCKS_PORT=9050`，并加载独立
    cgroup `nftables` 表（`locachy_tor_app_NAME`，优先级 `-150`），在容器退出前仅放行到
    `127.0.0.1:9050` 的 IPv4 TCP。
  - 全局 Tor 未开启时，应用拒绝启动，除非其配置授予了自带 Tor：`own_tor="1"`（同时有 `tor="1"`、
    绝对路径的命令和有效的 `own_tor_port`）。这时 home、files 或顶栏先明确警示，经用户确认后才以自带 Tor 启动
    （命令行为 `--own-tor`）。启动器导出 `TOR_SOCKS_HOST=127.0.0.1 TOR_SOCKS_PORT=端口`（取 `own_tor_port`，
    缺省 `9150`），不设 `TOR_PROVIDER=none`：程序启动自带的用户态 Tor，切换模式时不与 `9050` 端口冲突；
    这种模式没有宿主仅限 Tor 的防火墙。
  - `own_tor` 是一项授权，从不按包名或程序名给出。配方里的 `own_tor="1"` 只有在用户于 Packages 中保存时
    才会进入配置：表单的 Tor 一行（有网络时才出现）显示“不用”“只用全局 Tor”或“也可用自带 Tor”，
    保存一项新的自带 Tor 授权时在单独的页面上询问；拒绝则什么都不保存、不构建。用自带 Tor 时，
    另有一行 Tor port 设置 `own_tor_port`（`9050` 和不是端口的值都被拒绝），保存时写入配置，缺省为 `9150`。目录合并从不改动 `tor`
    和 `own_tor`（见“合并”）。
  - 全局 Tor 与 Clash 的规则表只经 `link/locachy_network.py` 变更（settings、network-client、
    tor-client 和 clash-client；tor-enforce 只输出自己的规则表，并在该助手的锁下刷新 Tor 的本地网络）。每次变更先封锁除回环和
    DHCP 外的一切（`locachy-transition` 表），在同一个 nft 批次里替换两层的表，提交 rc.conf，之后才解除封锁。
    失败时封锁保留，`status` 显示 `failed`：未提交的请求保持封锁，直到之后的 `set` 成功；已提交的请求由 `reconcile` 完成。
    Clash 关闭时经 mihomo 的 Tor 被拒绝（退出码 2）；开启未安装对应程序（`mihomo`、`tor` 或网桥所需的 `lyrebird`）的层同样被拒绝。tor-client 与 clash-client 持有生命周期锁，tor 与 mihomo 继承它并随之退出（pdeathsig），
    被杀的一代不会与下一代同时运行。

## 已安装系统上

- `/var/lib/locachy/apps/catalog/`：`NAME.conf` 和 `CATALOG`（`format`、`origin` 为
  `repository`、`medium` 或 `bootstrap`、`repo`、`branch`、`commit`、`installed`，引导目录另有
  `system_commit`）。
- `/var/lib/locachy/apps/repo.git`：浅获取的仓库。
- `/var/lib/locachy/apps/baseline/NAME.conf`：每份配置上次跟随的预设。
- `rc.conf`：`apps_repo`（缺省：宿主上为 `https://github.com/niuyuanzhao/locachy-apps.git`；
  `""`、`0` 或 `off`：不更新应用预设）和 `apps_branch`（缺省 `main`）。`LOCACHY_APPS_REPO`、
  `LOCACHY_APPS_BRANCH` 覆盖它们，与源码的 `LOCACHY_UPDATE_REPO`、`LOCACHY_UPDATE_BRANCH` 相同。
- 签名：`/etc/locachy/trusted-signers` 非空时，目录的提交必须有其中某个密钥的有效 SSH 签名，
  与源码提交完全相同。不会自动导入任何密钥。

`locachy-pkg search`、Packages 表单和安装器读取同一个目录（`LOCACHY_APPS_CATALOG` 可指定其位置，
供测试和 live 安装器使用），包括申请 `host="1"` 的配方。已装目录按它自身 `CATALOG` 中的格式校验，
不会直接按辅助模块支持的最新格式解释。

## 更新

Check 把 `apps_repo` 的 `apps_branch` 获取到 `repo.git`，验证签名并校验内容，再与已安装目录的提交比较。
计划行（目标 `apps`）：

- 两者不同时：`repo locachy-apps OLD NEW_LABEL` 和 `catalog "app presets from branch BRANCH" OLD COMMIT`；
- 每份将跟随新预设的配置：`merge NAME "KEY KEY ..."`；若这会改变容器的 `package` 或 `extras`，
  另有 `NAME rebuild "its preset names other packages" OLD NEW`，让同一次 Apply 重建它（已授权真实系统访问的应用也如此）；
- 配方申请了不同访问模式时：`note "NAME: preset requests real-system access; review Access in packages; current access is kept"`
  （或 `isolated access`）；
- 配方的 `tor` 或 `own_tor` 与配置不同时：`note "NAME: preset requests full-system Tor; review Tor in packages; current Tor grant is kept"`
  （另有 `no Tor`、`its own Tor`、`no own Tor`）：两者都不会被合并，授权保持不变，直到有人保存表单；
- 无法获取、验证或校验时：`note "not checked: WHY"`；目录仍是引导目录时：
  `note "bootstrap catalog from the system source, not from the apps repository"`。
  关闭应用预设更新时完全没有 `apps` 行。

Apply 的顺序：先源码（同以前），再 `apps`、`host`、`locachy`、各容器。`apps` 从 `repo.git` 安装
Check 固定的那个提交，不再获取：Check 之后远端又有新提交，也不改变所应用的内容。不做检查的重新规划
（源码安装之后）在 `repo.git` 仍有该提交时沿用它，否则应用预设部分等下一次 Check。`apps` 失败时显示
`===> apps: not done`，不阻止其他任何部分；因合并而要重建的容器留待以后。

仅含应用预设的 Apply 从不运行 `make.sh`、`locachy-boot`、pacman 或 `locachy-build`，也不写
source-unbuilt 标记。系统更新从不删除或覆盖该目录。

新目录写在旧目录旁边，两者一步互换（`renameat2` 的 `RENAME_EXCHANGE`）。中断后留下的要么是完整的旧目录，
要么是完整的新目录；下一次切换会清除换下来的那份。

### 合并

对每个 `/etc/locachy/containers/NAME.conf`：若 `NAME` 在新目录中，其基准为 `baseline/NAME.conf`，
否则为旧目录的 `NAME.conf`；两者都没有，说明是用户自己建的配置，从不改动。对基准或新预设中的每个普通键：
配置仍是基准的值而新预设的值不同时，配置改用新值（新预设没有该键则删去）。**`host`、`tor` 和 `own_tor` 绝不合并：**
无论 baseline 如何变化，现有值（包括省略该键）都原样保留。`host` 的申请有变化时提示审阅，不在后台授予或撤销权限。
已授权真实系统访问的应用可以跟随普通参数和软件包变化。注释、其他键和用户改过的值都保留。
文件一步替换，然后其 baseline 改为新预设。从目录中删去的预设不影响对应配置。Apply 会打印每处改动。

## 拆分后的第一次更新

`make.sh` 在替换 `/usr/local/share/locachy/containers`（现在只有宿主程序的预设）之前，对它运行
`locachy_apps.py bootstrap`：若还没有目录，旧系统装在那里的应用预设成为目录（`origin="bootstrap"`，
无提交，`system_commit` 取自 `/usr/local/lib/locachy/source-commit`）。已有的目录从不改动。
第一次 Apply 运行的是旧更新器的 Check；新更新器在源码安装后只重新规划，不获取应用预设。
该次 Apply 末尾的 Check 以及之后的每次 Check 都会获取；在装上第一份来自应用仓库的目录之前，引导说明一直显示。

## 安装

在 Packages 中搜索配方，或在新建应用表单中选择配方。表单显示 Access，有网络时还显示 Tor；保存一份新的真实系统授权或自带 Tor 授权时要求明确确认。
两种模式的“保存并构建”都使用 `locachy-app build NAME`。真实系统访问模式通过 `locachy-pkg install` 安装
`package` 和 `extras`，检查命令之后才写构建成功标记。失败会显示且能重试。这些包是宿主共享的：
移除应用配置不会自动卸载它们。

用过原先系统 ChatGPT 预设的安装保留配置和数据。`make.sh` 只在首次需要时把原来安装的预设存成合并基准，
然后删除过时的系统预设副本。之后 ChatGPT 来自商店目录。

- live 入口（`installer/locachy-install`）用获取源码的同样方式获取应用仓库：`--apps-repo` 和
  `--apps-branch`，否则为被继续的那次安装所用的，否则为 `/etc/locachy/source-origin.json` 的
  `apps_repo`、`apps_branch`。由获取到的源码自己的辅助模块生成目录。失败时使用之前从同一处获取的目录，
  否则使用介质自带的目录（`/usr/local/share/locachy/apps-catalog`）。它导出 `LOCACHY_APPS_CATALOG`
  和 `LOCACHY_APPS`（`fetched`、`fetched earlier`、`fetched before: WHY`、`bundled: WHY`）。
- `locachy-install` 提供宿主程序（`SOURCE/containers`，仅宿主）和目录中的预设。`--describe-json`
  含 `"apps": {"text", "not_newest"}` 及 `defaults.apps_repo`/`apps_branch`。选了目录中没有的应用，
  会在动任何磁盘之前停止（`Unknown app: NAME`）；不再为未知名称生成通用预设。选择真实系统配方时，已有的宿主程序
  标签会说明其访问模式，并把 `package` 和 `extras` 加入目标宿主清单；继续安装时使用目标已固定的目录也是如此。
  整个目录复制到目标的
  `/var/lib/locachy/apps/catalog`，所选预设复制到 `/etc/locachy/containers`，`apps_repo`
  （非 `main` 时还有 `apps_branch`）写入 `rc.conf`。继续安装的记录保存目录的提交；继续的安装使用其目标上已有的目录。
- `make-installer.sh` 需要 `LOCACHY_APPS_SRC`，即应用仓库的一份检出。缺失或无效时，在生成任何东西之前
  说明原因并停止；介质上绝不会有空目录。`LOCACHY_APPS_REPO`、`LOCACHY_APPS_BRANCH`、
  `LOCACHY_APPS_COMMIT`（否则取自检出的 git）记录到 `source-origin.json` 和目录中。
  `.github/workflows/release-iso.yml` 为此检出 `niuyuanzhao/locachy-apps`。

## 测试

`tools/test-apps-catalog.py`（已加入 `test-interaction-regressions.sh`）以本地 git 仓库充当应用仓库，
覆盖每条校验规则、保留旧目录的不兼容格式和获取失败、中断的切换、Check 之后远端前进、签名要求、合并规则、
重建行、什么都不构建的仅应用预设 Apply、引导和搜索。`test-install.py` 与 `test-installer-profile.py`
覆盖安装器、live 入口和介质自带的目录，包括格式 2、宿主软件包及 extras 的选择。

`tools/test-network-policy.sh`、`test-tor.sh` 和 `test-clash.sh`（已加入 `test-interaction-regressions.sh`）
以任意用户运行，在用户与网络命名空间里进行，不向外发出任何数据包。从属 ID（`/etc/subuid`、`/etc/subgid`）
会加入 nobody、tor 用户和组的检查。它们统计每种网络策略下离开的数据包：每次切换中、在每一步注入失败时、
反复切换时，以及 tor、mihomo 或其服务被杀时。`test-tor.sh` 还检查全局 Tor 关闭或其防火墙未加载时，
`locachy-app` 拒绝 `tor="1"` 容器。需要 tor 程序或委派 cgroup 的部分在缺少时跳过。

`tools/test-apps-lifecycle.sh`（在 `test-interaction-regressions.sh` 中）以真实进程驱动进程 1 的应用操作（`init/apps.c`）：
启动器、其辅助进程和应用都由被测代码派生；`locachy-app` 由替身（`tools/test-apps-lifecycle-tool.sh`）代替，它把自己的进程放进夹具
cgroup，并在管道上报告每一步，在测试打开的 FIFO 门处等待，因此没有任何步骤靠 sleep 计时。分别以普通方式和 AddressSanitizer/UBSan
构建运行，检查：启动器仍在应用 cgroup 之外等待时停止它，启动器连同其进程组一并被杀死，应用以停止结束，启动器之后的退出不改变任何状态；
启动或停止未完成时 open、show、resume 和 start 被拒绝，绝不出现第二个启动器；停止之后才结束的旧 freeze 或 open 辅助进程不覆盖任何状态；
停止一个正在 freeze 或 open 的运行中应用，会让它停止；停止之后的 start，或应用已结束而其启动器仍在清理时的 start，都等待该清理结束；
超时但启动器仍在 cgroup 之外的 start，在该启动器结束之前被拒绝，stop 则杀死它。显示为夹具文件，时钟为超时计算加了偏移。
