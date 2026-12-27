# 游戏会话

[English](GAMING.md)

可选模块 `gaming` 在 `locachy-seat` 下运行独立的全屏 `gamescope` Wayland 合成器并启动 Steam Big Picture。它由 1 号进程作为单独画面管理，而不是共享 `labwc` 桌面里的一个窗口。只有在另一台电脑正显示这台电脑时，它才改为在共享桌面里以全屏窗口的形式打开（见[游戏窗口模式](#游戏窗口模式)）。

## 模块安装的内容

`link/modules.json` 中的 `gaming` 模块声明以下软件包：

- `gamescope-session-locachy`：适配后的 `/usr/lib/steamos/gamescope-session` 与 `/usr/lib/steamos/steam-launcher` 脚本。
- `gamescope`、`steam` 与 `mangohud`。
- 本机每块已绑定内核驱动的 GPU 对应的 64 位与 32 位 Vulkan 用户态驱动，由 `locachy-pkg` 根据 `link/gpu-drivers.json` 的 `vulkan` 与 `vulkan32` 自动选择并保持安装。

安装 `gamescope-session-locachy` 后，`make.sh` 会在 `/etc/locachy/rc.conf` 中提供 `program_gaming="/usr/local/bin/locachy-seat /usr/local/lib/locachy/gaming-session"`，并在宿主已安装 `steam` 时自动启用内置桌面宿主应用预设 `steam`（`containers/steam.conf` → `/etc/locachy/containers/steam.conf`；卸载 `steam` 后自动移除未改动的预设）。桌面版 Steam 与全屏 `gaming` 模式共用宿主的 Vulkan 驱动、`mangohud` 与 `~/.local/share/Steam` 游戏库。

## 使用前提

- **x86-64**：ARM64 上不提供这个模块，因为那里没有 Steam 及其 32 位库的软件包（见 [ARCHITECTURES.zh.md](ARCHITECTURES.zh.md)）。
- **启用 multilib 仓库**：必须开启 `repo_multilib`（除非在 `/etc/locachy/rc.conf` 中设为 `"0"` 或在**设置 → 软件与更新 → 软件源**中关闭，否则默认开启）。`steam` 与 `lib32-*` Vulkan 驱动均来自 `multilib`。
- **网络命名空间**：会话进入 `locachy-net`（`locachy-net --keep-sys`）；如果 `/run/netns/locachy-net` 不存在则直接拒绝启动，绝不回退到宿主直连网络。`gamescope` 与 Steam 运行在同一网络命名空间内，使 SteamRT3 沙箱能直接访问 `gamescope` 的次级 Xwayland 抽象套接字（`:1` 等）；同时 `network-client` 通过 `locachy-net-udev` 将 `locachy-net` 内的 `udevd` 过滤为仅处理 `SUBSYSTEM=net`，并把宿主 `udevd` 处理好的非网络设备热插拔事件（键鼠、触控、显示器、手柄）原样转发进 `locachy-net`。
- **音频**：会话脚本使用可选 `audio` 模块提供的宿主套接字 `/run/pipewire/host` 和 `/run/pulse/host`。如果某个宿主套接字目录不存在，脚本会提示改用对应的受限套接字（不能调节音量）；如果两个目录都不存在，则不用该套接字，继续启动。

## 安装与启动

1. 打开**设置 → 软件与更新 → 可选组件**，安装 `gaming`。
2. 回到**主页**，安装完成后**程序**列表里会出现 `gaming`。
3. 选择 `gaming` 即可进入全屏 `gamescope` 会话。1 号进程像管理其他画面一样管理它的 cgroup 与 seat 切换：
   - 1 号进程（开机挂载 `/tmp` 后）与 `locachy-seat`（拉起合成器前）都会将 `/tmp/.X11-unix` 维护为 root 所有的 `01777` 粘滞目录，并在共享 `labwc` 桌面停止时清理残留的 X11 锁与 socket 文件，因此无论先启动 `labwc` 还是先启动 `gamescope`，互相切换时都不会因 Xwayland 目录权限或残留锁文件而失败。
   - 独立 seat（如游戏会话）在前台且共享 `labwc` 桌面仍在运行时，1 号进程会先挂起正在运行的桌面应用（容器与受管 Wayland 窗口，遵循剪贴板冻结屏障、跳过活跃直连会话与配置了不冻结的虚拟机，且不改动用户手动冻结的应用），随后冻结后台 `labwc` 并回收其内存到 swap；对于声明了 `seat_stop="1"` 的应用（如与 `gaming` 共用 `~/.local/share/Steam` 及单实例锁的桌面版 `steam`），1 号进程会在拉起独立 seat 前先将其正常退出（即便此前被手动冻结也会先解冻并停止），避免两端撞锁，切回共享桌面时也不会自动重启它；其余因进入独立 seat 而挂起的应用则随 `labwc` 解冻恢复。
   - 为避免游戏途中误触退出或冻结正在运行的 Vulkan 合成器，全屏游戏会话在前台时停用主页键（`Super+Esc` / `key_home`），但仍可用 `Super+L` 锁屏，或按 `Ctrl+Alt+Del`。如果 Steam 或游戏无响应，在 `Ctrl+Alt+Del` 界面按 `H`，即可结束前台会话并回到主页。

### 在游戏内呼出 Steam 菜单与退出卡死的游戏

没有专门 Steam 键的设备可以直接使用 Steam 与 `gamescope` 内置的组合键（游戏会话在前台时，1 号进程不会拦截这些按键和手柄按钮）：

- **键盘（游戏内）**：`Shift+Tab` 呼出 Steam 主菜单（可选择**退出游戏**或继续游玩），`Ctrl+Shift+Tab` 呼出右侧快速访问菜单（`...`）。这两个快捷键可在 Steam 的**设置 → 游戏中**自定义，由 `gamescope` 的快捷键绑定协议直接转发给 Steam。
- **键盘（Steam 主界面内）**：`Ctrl+1` 呼出 Steam 主菜单，`Ctrl+2` 呼出快速访问菜单。
- **普通手柄（Xbox、PlayStation、Switch Pro 等）**：按 **Guide / Home** 键（西瓜键 / PS 键 / Home 键）呼出 Steam 主菜单，**Guide + A**（PlayStation 为 **PS + ✕**）呼出快速访问菜单，长按 **Guide + B** 数秒强制结束当前游戏。
- **如果 Steam 或 `gamescope` 本身也无响应**：按 `Ctrl+Alt+Del`（或当 `power_button="ask"` 时短按电源键），在 1 号进程的确认界面按 `H` 即可结束前台游戏会话并返回主页。

### Steam Big Picture 的电源菜单

- **切换到桌面**通过私有会话总线上的 `com.steampowered.SteamOSManager1.SessionManagement1` 服务（`gaming-dbus`）或 `steamos-session-select` 发出请求，让 Steam 通过 `steam -shutdown` 正常退出。会话脚本随后停止 `gamescope` 并返回**主页**，可从那里进入共享桌面。
- **关机**或**重启**时，Steam 先写入 `STEAMOS_STEAM_SHUTDOWN_SENTINEL` 或 `STEAMOS_STEAM_REBOOT_SENTINEL` 指定的请求文件，然后退出。会话脚本清理游戏会话后，通过宿主的 `org.freedesktop.login1` 服务（`power-dbus`）发出 `PowerOff` 或 `Reboot` 请求，由 1 号进程实际关机或重启。若请求被拒绝，日志会记下原因，系统继续运行。
- **睡眠**也通过同一个宿主服务 `org.freedesktop.login1` 请求。1 号进程负责锁屏、睡眠和唤醒；`power-dbus` 在睡眠前转发 `PrepareForSleep(true)`，并在这一过程结束时转发 `PrepareForSleep(false)`。

有系统任务运行时，1 号进程拒绝关机或重启；有会话需要保持运行时，则拒绝睡眠。`power-dbus` 也会遵守通过 D-Bus 提出的阻止请求。要求延迟的请求可以查询，但不会推迟操作。

### 开机自动进入的会话和电源键

- **设置 → 系统 → 启动 → 启动会话**对应 `/etc/locachy/rc.conf` 中的 `boot_session`。`"home"`（默认）进入主页，`"desktop"` 进入共享 Wayland 桌面，`"gaming"` 进入全屏游戏会话；如果需要解锁，会先等待解锁。所选会话不可用时留在主页。
- **设置 → 电源与电池 → 电源管理 → 电源键**对应 `/etc/locachy/rc.conf` 中的 `power_button`。短按时，`"sleep"`（默认）进入睡眠，`"lock"` 锁屏，`"ask"` 弹出确认界面（可选睡眠、关机、重启、结束独立会话或取消），`"poweroff"` 正常关机，`"ignore"` 忽略短按以防误触。未设置时可采用机型配置的硬件默认值；用户保存的选择优先。

## 游戏窗口模式

已配对的电脑可以在窗口里显示这台电脑并操作它（见 [EXTDISPLAY.zh.md](EXTDISPLAY.zh.md#在已配对的电脑上显示这台电脑)）。想在那边玩游戏，就在那边显示的主页里打开 `gaming`。独占屏幕的会话无法在另一台电脑上显示，所以 1 号进程会用 `gaming-session --window` 启动同一个会话：`gamescope` 成为共享桌面里的一个全屏窗口。Steam、游戏库、网络命名空间、MangoHud 和 Steam 的电源菜单都与全屏会话相同，不需要打开任何选项。

- **大小和刷新率。** 会话的像素与对方窗口完全一致，刷新率不超过那个窗口所在屏幕的刷新率。对方调整窗口大小或切换全屏时，Steam 和游戏随之改用新的大小，不需要重新启动。
- **键盘、鼠标和手柄。** 两台电脑的键盘和鼠标都能用，接在这台电脑上的手柄也能用；接在对方电脑上的手柄不会传过来。玩用鼠标转动视角的游戏时，请让对方的窗口独占鼠标指针（Mac 配套程序的快捷键是 **Control-Option-Command-C**）。
- **主页键。** 与全屏会话不同，这里可以使用：按 `Super+Esc` 回到那边的主页，游戏继续运行；再次打开 `gaming` 就回到游戏。`Ctrl+Alt+Del` 界面上的 `H` 键只用于全屏会话。
- **声音** 随画面一起传到对方。默认情况下，这台电脑的扬声器在此期间不出声，Steam 的音量滑块调节的是对方那边的音量（见 [EXTDISPLAY.zh.md](EXTDISPLAY.zh.md#两种用法的共同点) 中的 `extdisplay_send_screens`）。
- **桌面版 Steam** 不能与它同时运行，这一点与全屏会话相同：打开前会先让桌面版正常退出；游戏窗口还开着时，启动桌面版会被拒绝，提示 "it cannot run beside the full-screen session that is open; end that first"（不能与已打开的全屏会话同时运行，请先结束那个会话）。
- **锁屏。** 不论在对方那边还是在这台电脑自己的屏幕上，只要游戏窗口在最前面，这台电脑就不会自动锁屏，因为系统察觉不到手柄的操作。手动锁屏后，对方既看不到画面也听不到声音，直到解锁。

哪些会结束，哪些会继续：

- **退出 Steam**（例如选择**切换到桌面**）会结束游戏会话，但不会中断对方的显示，那边接着显示共享桌面。
- **对方的显示先结束时**，Steam 和游戏继续运行。窗口留在共享桌面上，改用这台电脑自己屏幕的大小和刷新率。如果屏幕正显示“扩展屏”或“发送屏幕”的面板，请回到主页打开 `gaming`，把窗口调到最前面。下次再有电脑显示这台电脑时，可以同样接着玩。只要这个窗口还在，打开 `gaming` 就会回到它，不会另外启动全屏会话。
- **对方开始显示之前就已打开的全屏会话** 留在这台电脑自己的屏幕上，继续使用这台电脑的键盘、鼠标和手柄，对方看到的是主页。它不会变成窗口；想在那边玩，请先结束它。

## 手柄操作与掌机

**设置 → 输入与输出 → 键盘 → 手柄导航**对应 `/etc/locachy/rc.conf` 中的 `gamepad_nav`：`"1"`（默认）开启，`"0"` 关闭。标准手柄可操作 LOCachy 的菜单、锁屏和屏幕键盘。当独立的 `gamescope` 会话处于前台时，LOCachy 自动停止处理手柄导航，按键交给游戏。手柄导航只接管手柄自身的按钮和摇杆；同一设备上的其他按键（如音量、主页、录制）与键盘上的同名按键一样，按快捷键设置生效，不论导航开或关。

| 手柄按键 | 操作 |
| --- | --- |
| 方向键或左摇杆 | 上下左右移动 |
| A / B | 确认 / 返回 |
| X / Y | 屏幕键盘 / Tab |
| LB / RB | 向上翻页 / 向下翻页 |
| Select / Start / Guide | 帮助 / 控制中心 / 主页 |

开机时，如果系统在初始内存文件系统（initramfs）阶段提示输入 LUKS 磁盘密码，可以用触摸、手柄或键盘方向键操作屏幕键盘；不需要实体键盘，也不必先打开共享桌面。

`valve-steam-deck` 机型配置（**设置 → 系统 → 关于本机 → 机型配置**）适用于 Steam Deck LCD 和 OLED。它采用内核 DRM 提供的屏幕方向，不另外强制旋转。掌机没有实体键盘或合盖开关，因此配置设为 `power_button="sleep"`（短按电源键睡眠）、`mem_sleep="s2idle"`（轻度睡眠）和 `gamepad_nav="1"`（开启手柄导航）。

## 会话隔离与设备权限

`link/gaming-session` 由 `locachy-seat` 在 1 号进程的画面 cgroup 中以 root 启动，随后降权到主用户（`uid 1000`，主组 gid 与家目录均从 `passwd` 读取）：

- 通过 `locachy-net --keep-sys` 进入 `locachy-net`（以 `nsenter --net` 加从属挂载命名空间绑定 `/etc/netns/locachy-net/resolv.conf`，不重新挂载 `/sys`，保留 `/sys/fs/cgroup` 与 `/sys/kernel/*`），再建立私有挂载命名空间（`unshare --mount --propagation slave`）并在 `/run/user/<uid>` 上挂载仅该用户可访问的 `0700` tmpfs，随后降权运行 `dbus-daemon`、`gaming-dbus`、`gamescope-session`、`mangoapp` 和 `steam-launcher`。`gamescope` 与 Steam 同在 `locachy-net` 中使 SteamRT3 可直接连通 `:1` 等次级 Xwayland 抽象套接字，同时 `locachy-net-udev` 保证键鼠、显示器与手柄热插拔事件来自宿主 `udevd` 的完整属性。
- 从启动之初就把 root 阶段与用户阶段的日志统一写入 `/run/locachy/gaming.log`（后续不再清空早期警告），同时将错误与警告写入 `/dev/kmsg`，确保早期失败也会出现在主页的系统日志（`L`）中。
- 降权前核验 `SEATD_SOCK` 位于 `/run/locachy/seat-*.sock` 且非符号链接，再将其属主改为该用户（`0600`），并把打开文件数的硬/软上限提高到 `524288`。
- 通过 `setpriv --reset-env` 仅附加系统中存在的 `video`、`render`、`gamepad` 与 `pipewire` 组，绑定默认权限的宿主音频 socket（`/run/pipewire/host` 与 `/run/pulse/host`，容器的 `/run/*/restricted` 隔离不变）以支持 Steam 内的音量滑块与音频输出切换，并为 `video` 组赋予 `/sys/class/backlight/*/brightness` 写权限（同时安装通用规则 `link/94-locachy-backlight.rules`）；保留 `LANG`（优先取现有 `LANG`，否则读 `rc.conf` 的 `language=`，默认 `C.UTF-8`），设置 `XDG_CURRENT_DESKTOP=gamescope` 与 `XDG_SESSION_TYPE=wayland`，仅向 `gamescope` 授予 `CAP_SYS_NICE`（`locachy-net` 侧监管进程、`dbus-daemon`、`gaming-dbus`、`mangoapp` 和 `steam-launcher` 均不持有该能力），导出 `STEAMOS_STEAM_SHUTDOWN_SENTINEL`、`STEAMOS_STEAM_REBOOT_SENTINEL` 和 `LOCACHY_GAMING_SESSION_PID`，写入权限为 `0600` 的 `$XDG_RUNTIME_DIR/gaming-session.pid`，以该用户身份在 `$XDG_RUNTIME_DIR/bus` 启动私有 `dbus-daemon --session`（不连接 root 的总线），并在其上运行 `/usr/local/lib/locachy/gaming-dbus` 提供 `com.steampowered.SteamOSManager1.SessionManagement1` 接口（启动后短暂确认其存活并注册到总线；缺失或提前退出时记录警告）。
- 独立游戏会话在前台（无 `locachy-bar`）时，1 号进程直接响应硬件音量、静音、麦克风静音（通过非阻塞子进程调用 `base_audio_key`）和屏幕亮度按键（`base_brightness_key`）。
- 运行时先检查 `gamescope --help`，仅在当前安装的 `gamescope` 支持时传入 `--force-composition-rotation`，使带物理旋转属性的内置屏幕（如竖屏横用）在 DRM 驱动不支持该修饰符硬件旋转扫描时仍能正常合成输出；未旋转的普通显示器不受影响（仍走直接扫描输出），不含该选项的旧版 `gamescope` 也能正常启动。
- 在独立进程组中拉起 `/usr/lib/steamos/gamescope-session`（其 `read_gamescope_env` 启动超时亦为 30 秒），最多等待 30 秒直到 `$XDG_RUNTIME_DIR/gamescope-environment` 出现（核实为该用户所有的普通文件），逐行解析 `KEY=VALUE` 而不经 shell 求值；若已安装 `mangoapp` 则一并启动，随后运行 `/usr/lib/steamos/steam-launcher`。收到 `SIGUSR1`（由 `gaming-dbus` 或 `steamos-session-select` 在切换桌面时发出）后，脚本会在后台触发 `steam -shutdown` 并最多等待 10 秒让 `steam-launcher` 干净退出，再收尾并以 `0` 退出返回主页。会话结束时，脚本依次停止 `mangoapp`、先向 `gamescope-session` 主进程发送 `SIGTERM`（让 `gamescope` 自行干净关闭 Xwayland，仅在等待 10 秒仍未退出时才对整个进程组发送 `SIGKILL`）、停止 `gaming-dbus` 与私有 `dbus-daemon`，并清理 PID 与请求文件。若会话因异常非零退出，脚本会先完成清理再把实际退出的组件及退出码／信号记为 `/run/locachy/gaming.log` 的最后一行，避免收尾日志掩盖真实原因。只有 Steam 启动器已经退出且留下关机或重启请求时，脚本才会在清理后将请求转交宿主。
- 带 `--window [宽 高]` 参数时（见[游戏窗口模式](#游戏窗口模式)）不使用独立 seat：既不需要 `SEATD_SOCK`，也不会传递它。共享桌面没有运行时拒绝启动；它把共享桌面供容器使用的套接字（`/run/user/0/locachy-0`）绑定到私有运行时目录，只供 `gamescope` 使用（Steam 只能看到 `gamescope` 自己的显示），键盘布局取自 `/etc/locachy/labwc/environment`。`gamescope` 的选项（`--backend wayland -f --force-composition`，指定初始大小时再加 `-W`/`-H`）通过 `GAMESCOPE_ARGS` 传给适配后的 `gamescope-session`。画面由 `gamescope` 自己合成：否则画面带黑边时，它会把画面放在一块纯黑的底上，而桌面不绘制这块底，`gamescope` 就永远收不到画面何时显示、刷新率是多少的反馈。`gamescope` 会把窗口上的鼠标当成触摸，用过手柄之后指针就会停住不动，因此脚本另外加载一小段 `gamescope` 配置，让触摸按点击处理。
- 通用 udev 规则（`link/93-locachy-gamepads.rules`，安装到 `/usr/local/lib/udev/rules.d/93-locachy-gamepads.rules`）为 `uinput` 与摇杆类的 `hidraw`/`event*`/`js*` 设备节点（`ID_INPUT_JOYSTICK=="1"`）授予专用的 `gamepad` 系统组（`link/locachy-gamepad.sysusers` → `/usr/local/lib/sysusers.d/locachy-gamepad.conf`，由 `make.sh` 与 `udev-client` 创建）及 `MODE="0660"`，使 `gaming` 会话和桌面中声明了 `gamepad="1"` 的应用都无需 `logind` 的 `uaccess` 标签、不含任何厂商或设备 ID 表，且不暴露键盘与指针设备（`input` 组）。热插拔手柄也会经 `locachy-app gamepads` 同步到声明了 `gamepad="1"` 的隔离容器中；同时 `locachy-app` 会将 `RLIMIT_NOFILE` 提高到 `524288`，确保桌面内运行 Proton/Esync 游戏与全屏模式一致。

## 相对上游 CachyOS gamescope-session 的删减

上游 CachyOS 的 `gamescope-session` 假定运行在 systemd 与 KDE Plasma 桌面下，并带有面向特定掌机的分支逻辑。以下部分有意裁去：

- **systemd 用户单元与 `systemctl` 生命周期管理**：LOCachy 不使用 systemd；合成器、私有会话总线与启动器均由 `locachy-seat` 和 `gaming-session` 在 1 号进程的 cgroup 中直接监管。
- **KDE Plasma 与桌面切换（`kwriteconfig`、登出切换）**：LOCachy 通过 1 号进程在主页、共享 `labwc` 桌面与游戏会话之间切换，不需要通过显示管理器登出再登录。
- **主板型号与厂商分支**：LOCachy 生产代码不按机型、主板或厂商名做分支；与机器相关的硬件策略统一放在机器配置与通用接口中。
- **自动删除游戏**：不会在未经用户操作的情况下自动清理或删除用户游戏数据。
- **风扇曲线与 LED 开关**：特定设备的温控与灯光控制不属于游戏会话包装器的职责，均已移除。

## 验证状态

**自动化测试覆盖范围：** `tools/test-settings-monitors.c` 检查设置项的位置、保存的值、机型默认值与用户设置的优先顺序，以及写入失败时的处理。`tools/test-gaming-session.py` 检查会话脚本在完成清理后转交 Steam 的关机和重启请求。`tools/test-power-dbus.c` 用模拟的 1 号进程检查 D-Bus 接口、请求与错误的转发、阻止电源操作的请求和 `PrepareForSleep` 通知。`tools/test-gamepad.c` 用模拟输入检查手柄按键与屏幕键盘操作。这些测试不使用真实硬件。

已有自动化测试还覆盖 X11 套接字的准备与清理、独立会话接管显示和屏蔽主页键、按需挂起与恢复 `labwc` 及其中的应用、显示会话套接字隔离、软件包配方与更新检查（包括屏幕旋转支持）、Vulkan 驱动和 multilib 依赖选择、`CAP_SYS_NICE` 权限范围，以及安全读取 `gamescope-environment`。

**游戏窗口模式：** `tools/test-init-screen.c` 用替身程序检查 1 号进程负责的部分：等不能同时运行的应用退出后才打开窗口，对方的显示不中断，显示结束后窗口仍在，以及先打开的全屏会话保留自己的屏幕和输入设备。`tools/test-gaming-window.sh` 在本机 GPU 上运行已安装的 `gamescope` 和 `labwc`，用替身程序代替 Steam，检查窗口是否采用对方窗口的大小和刷新率，显示结束时是否转到这台电脑自己的屏幕、下次显示时又转过去，期间 Steam 没有重新启动，以及**切换到桌面**能否结束它。这项测试需要 root 权限和 `gaming` 模块；`gamescope` 无法使用 GPU 时会跳过。

**仍待真机完整验证：**

- 开机进入所选会话、无法进入时回到主页；用真实 GPU 通过 `locachy-seat` 启动 `gamescope`、与 `labwc` 来回切换并返回主页。
- 在 `locachy-net` 内登录 Steam Big Picture、运行 32 位 Vulkan 游戏和 MangoHud，以及通过宿主音频套接字播放声音和调节音量。
- Steam 电源菜单能否让宿主实际关机、重启、睡眠和唤醒；Steam Deck LCD 和 OLED 上短按电源键的表现与 `s2idle` 睡眠。
- 识别实体手柄和 Steam Input，手柄控制权在 LOCachy 与 `gamescope` 之间的切换，以及开机时用触摸、手柄或方向键输入 LUKS 磁盘密码。
- 以游戏窗口模式在另一台电脑上显示时，Steam 本身和真实游戏的画面、声音、鼠标指针独占与手柄。
