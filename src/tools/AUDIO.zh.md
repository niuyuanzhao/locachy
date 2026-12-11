# 音频服务与原生混音器

[English](AUDIO.md)

LOCachy 的可选宿主音频栈由 PipeWire、WirePlumber 与 `pipewire-pulse` 组成，并配有原生混音器程序（`/usr/local/bin/mixer`）。

## 音频服务（`audio-client`）

启用 `audio` 模块后（`/etc/locachy/rc.conf` 中设置 `service_audio="/usr/local/lib/locachy/audio-client"` 与 `program_mixer="/usr/local/bin/mixer"`），进程 1 会启动 `audio-client`。由于 LOCachy 不使用 systemd，`audio-client` 以专用系统用户 `pipewire` 直接拉起三个守护进程（仅附加 `audio` 组、启用 `--no-new-privs`、只保留实时调度所需的 `CAP_SYS_NICE` 环境能力，并清空根环境变量）：

- **PipeWire**（`/usr/bin/pipewire`，`PIPEWIRE_RUNTIME_DIR=/run/pipewire`）：按 `/etc/pipewire/pipewire.conf.d/50-locachy-sockets.conf` 建立四个原生套接字：
  - `/run/pipewire/pipewire-0`（权限 `0660`，`"default"` 访问级别）：宿主程序通过符号链接 `/run/user/0/pipewire-0 → /run/pipewire/pipewire-0` 连接；`locachy-bar` 与基础库状态栏也以该链接是否存在来判断音频服务是否就绪。
  - `/run/pipewire/pipewire-0-manager`（权限 `0600`，`"unrestricted"` 访问级别）：供 WirePlumber 与 `wpctl` 使用。
  - `/run/pipewire/host/pipewire-0`（权限 `0660`，`"default"` 访问级别）：宿主级套接字目录。
  - `/run/pipewire/restricted/pipewire-0`（权限 `0666`，`"restricted"` 访问级别）：由 `locachy-app` 绑定挂载进应用容器。
- **WirePlumber**（`/usr/bin/wireplumber -p main-systemwide`，状态目录 `/var/lib/locachy/audio/wireplumber`）：等待 `udevd` 完成声卡枚举，管理设备配置文件与默认输入/输出节点，并执行 `/etc/wireplumber/wireplumber.conf.d/50-locachy-access.conf` 中的权限规则。
- **pipewire-pulse**（`/usr/bin/pipewire-pulse`，`PULSE_RUNTIME_PATH=/run/pulse`，配置位于 `/etc/pipewire/pipewire-pulse.conf.d/50-locachy-pulse.conf`）：提供 `/run/pulse/host/native` 与 `/run/pulse/restricted/native`（受限端口标记为 `client.access = "restricted"`，并禁用 `pulse.allow-module-loading`）。

### 宿主与容器的音频边界

`/run/pipewire` 与 `/run/pulse` 的目录权限均为 `0700`、属主为 `pipewire:pipewire`，只有音频守护进程与 root 可以进入。应用容器看不到原始 ALSA 设备，也接触不到宿主套接字或管理套接字：`locachy-app` 仅把 `restricted/` 目录绑定挂载到容器中（挂载目录而非单个套接字文件，这样即使音频服务重启并重建套接字，运行中的容器依然能重新连上）。

按照 `50-locachy-access.conf`，所有 `"restricted"` 级别的 PipeWire 或 PulseAudio 客户端仅拥有 `default_permissions = "rx"`（只读与执行权限）：容器内的程序可以查看节点、播放音频和录音，但不能修改硬件配置文件、更改系统默认设备、调整其他程序的音频流、写入元数据或加载/卸载 PulseAudio 模块。宿主程序（包括 `/usr/local/bin/mixer`）通过 `/run/user/0/pipewire-0` 以 `"default"` 权限连接，可以完整管理设备、音频流、默认项与声卡配置文件。

## 原生混音器（`/usr/local/bin/mixer`）

`mixer` 是直接链接 `libpipewire` 与 LOCachy 基础界面库的原生程序，无需套在终端模拟器里，也不再依赖第三方终端混音器。它在三种运行环境下保持一致的界面与交互：

- 直连 KMS 帧缓冲屏幕；
- 共享 Wayland 桌面上的单个受管理窗口（`LOCACHY_BACKEND=wayland`，见 [WINDOWS.zh.md](WINDOWS.zh.md)）；
- SSH 或本地 PTY 终端会话（`LOCACHY_BACKEND=tty`，见 [SSH-TUI.zh.md](SSH-TUI.zh.md)）。

### 打开方式

- **主页**：在「系统与硬件」分组中选择 **Mixer**。
- **顶栏**：中键点击顶栏的**音量**状态块；或打开**控制中心**（点击**控制**或左键点击音量块）后选择 **Mixer**。
- **全局搜索**：打开搜索（默认 `Super+Space`）并运行 **Mixer**。
- **SSH / 终端**：直接运行 `mixer`（或 `/usr/local/bin/mixer`）。

共享桌面上同时只保留一个混音器窗口；再次打开会把已有窗口调到前台。

### 界面与五个标签页

顶部摘要栏始终显示当前默认输出与默认输入的设备名、音量百分比、静音状态以及连接状态。下方通过五个标签页组织实时 PipeWire 节点：

1. **输出（Outputs）**：硬件与虚拟音频输出（扬声器、耳机、HDMI、蓝牙音频等），当前默认输出带有 `[DEFAULT]` 标记。
2. **输入（Inputs）**：音频输入源（内置麦克风、耳麦、USB 麦克风等），当前默认输入带有 `[DEFAULT]` 标记。
3. **播放（Playback）**：宿主程序与容器正在播放的音频流，同时显示每条流当前路由到的输出设备。
4. **录音（Recording）**：正在录音的采集流，同时显示每条流当前连接的输入源。
5. **配置文件（Profiles）**：各张声卡及其可用的硬件配置文件（如模拟立体声双工、HDMI/DisplayPort 输出、蓝牙 A2DP 或免提模式等）。

按下 `Enter` 的行为随当前标签页而定：

- 在**输出**或**输入**页：将所选设备设为系统默认输出或默认输入。
- 在**播放**或**录音**页：打开目标选择菜单，将该音频流改路由到其他输出或输入设备。
- 在**配置文件**页：打开配置选择菜单，切换所选声卡的当前硬件配置文件。

### 内置声道测试与麦克风电平检测

- **左右声道测试（在输出页按 `t`）**：向所选输出依次播放左声道、右声道（L → R）测试音，无需外部音频文件即可确认扬声器连接、声道方向、平衡与静音状态。
- **实时麦克风电平检测（在输入页按 `t`）**：在所选输入上建立实时采集流并绘制实时音量电平条，便于当场检查麦克风选择、增益与静音状态。

再次按 `t`，或按 `Esc` / `q`，即可停止当前声道测试或麦克风检测。

### 按键与指针操作

`mixer` 遵循 LOCachy 共用按键动作表（`base/key-action.c`，见 [KEYS.zh.md](KEYS.zh.md)）：

| 操作 | 作用 |
|---|---|
| `Up` / `Down`、`PgUp` / `PgDn`、`Home` / `End`、滚轮 | 在当前列表或选择菜单中移动选中项 |
| `Left` / `Right` | 按 ±5% 调整所选项音量 |
| `Shift+Left` / `Shift+Right` | 按 ±1% 微调所选项音量 |
| 在音量条上点击或拖动 | 直接定位或连续拖动音量 |
| `m` 或 `Space` | 切换所选设备或音频流的静音状态 |
| `Enter` | 设为默认输出/输入、改路由播放/录音流，或选择声卡配置文件 |
| `Tab` / `Ctrl+Tab` / `1`–`5` | 在输出、输入、播放、录音、配置文件五个标签页之间切换（也可直接点击标签） |
| `t` | 启动或停止左右声道测试（输出页）或实时麦克风电平检测（输入页） |
| `r` 或 `F5` | 重新连接 PipeWire 并刷新节点列表 |
| `Esc` 或 `q` | 停止进行中的声道测试/麦克风检测，或关闭已打开的选择菜单（绝不退出程序） |
| `Ctrl+Q` | 退出混音器（窗口关闭按钮 / `Alt+F4` 走同一退出路径） |
| `F1` | 打开内置帮助浮层 |

### 事件驱动与零空闲唤醒

`mixer` 直接将 PipeWire 的事件循环文件描述符（`pw_loop_get_fd()`）接入基础库主事件循环，而不是靠定时轮询刷新状态。没有 PipeWire 图变化、用户输入或活动测试音时，程序完全阻塞等待，空闲唤醒次数为零。
