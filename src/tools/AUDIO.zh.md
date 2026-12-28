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
- **pipewire-pulse**（`/usr/bin/pipewire-pulse`，`PULSE_RUNTIME_PATH=/run/pulse`，配置位于 `/etc/pipewire/pipewire-pulse.conf.d/50-locachy-pulse.conf`）：提供 `/run/pulse/host/native` 与 `/run/pulse/restricted/native`（受限端口标记为 `client.access = "restricted"`，并禁用 `pulse.allow-module-loading`）。root 的 PulseAudio 客户端（如播放音量提示音的 libcanberra）通过符号链接 `/run/user/0/pulse/native → /run/pulse/host/native` 连接，这正是 libpulse 默认查找服务器的位置。

### 声卡先设置好，再使用

有些声卡，内核加载后所有线路都是断开的：输入输出都打不开，WirePlumber 就只剩 `Dummy Output`。
接通线路的步骤写在该声卡的 ALSA 配置里（UCM，`alsa-ucm-conf` 的 `BootSequence`），PipeWire 不会执行它。
与其他发行版一样，由 `alsa-utils` 执行：每出现一块声卡（开机时，或插上时），它的 udev 规则
（`90-alsa-restore.rules`）就运行 `alsactl restore`，这发生在 WirePlumber 得知该声卡之前。
LOCachy 自己不保存混音器状态（`alsactl store`），所以每次设成的是该配置的或 ALSA 的默认值；
之后 WirePlumber 再设成它保存的音量。

正在使用的声卡如果被重新设置，会丢掉音量；WirePlumber 发现声卡打不开，就当它不可用。所以顺序是固定的：

- 只有 `udev-client` 宣告设备，每个设备只作为新设备宣告一次。该服务重新启动时，已登记的设备只宣告为有变化。
- `audio-client` 等 udev 处理完现有的每一块声卡（`udevadm wait`），或该声卡已被拔掉，然后才启动各个服务程序。
- WirePlumber 结束时会断开它用过的线路。所以下一个启动之前，`audio-client` 自己先运行一次 `alsactl restore`。

### 宿主与容器的音频边界

`/run/pipewire` 的目录权限为 `2710`、属主为 `pipewire:root`，`/run/pulse` 为 `0700`、属主为 `pipewire:pipewire`，只有音频守护进程与 root 可以进入；前者也允许已放弃特权（capabilities）的 root 程序进入，例如发送本机画面和声音的程序。应用容器看不到原始 ALSA 设备，也接触不到宿主套接字或管理套接字：`locachy-app` 只挂载选定权限对应的两个套接字目录（挂载目录而非单个套接字文件，这样即使音频服务重启并重建套接字，运行中的容器依然能重新连上）。

按照 `50-locachy-access.conf`，受限客户端只有 `rx`（读取和执行）权限。允许录音的隔离应用可以播放和录音，但不能修改硬件配置文件、更改系统默认设备、调整其他程序的音频流、写入元数据或加载/卸载 PulseAudio 模块。宿主程序（包括 `/usr/local/bin/mixer`）通过 `/run/user/0/pipewire-0` 以 `"default"` 权限连接，可以完整管理设备、音频流、默认项与声卡配置文件。

软件包 → 容器中的**麦克风**写入 `microphone="0"`（仅播放）或 `"1"`。未写此键的旧应用仍可录音。
关闭后，WirePlumber 拒绝应用自行建立的音频连接以及系统代建的录音连接；PipeWire 的 PulseAudio 入口也拒绝创建录音流。
启动器不会在仅播放入口缺失时改用可录音的入口。音频服务没有运行，或 PipeWire 低于 1.6.12、WirePlumber 低于 0.5.21 时，隔离应用没有声音，应用日志和系统日志会说明原因。摄像头仍由**摄像头**开关控制设备访问。宿主程序和虚拟机音频不使用这个开关。

**屏幕共享**使用独立的 PipeWire 连接。用户选定屏幕后，桌面门户只能看到由本应用可信捕获服务建立的画面节点；普通音频连接看不到这些节点。门户把连接交给应用后，其中的权限不会扩大。建立画面连接时，WirePlumber 只让可信的捕获服务看到与它配对的读取节点，不给任何一端随意连接其他节点的权限。结束共享时，画面节点随之移除。PipeWire 重启后，启动器会重新建立监听入口；下次共享仍需重新选择屏幕。

## 基础库共享 PipeWire 引擎与控制中心音频

`/usr/local/bin/mixer`、共享控制中心（`base/control-center.c`）与顶部状态栏（`base/status.c`、`locachy-bar`）共用基础库中的同一套 PipeWire 客户端引擎（`base/audio.c`，启用 `CONFIG_PIPEWIRE` 时编译）：

- **控制中心音频区域：** 音量滑条与 **`[Mute]`** 静音按钮；有多个输出时，下面还有一个显示当前输出的下拉框。点开后列出各个输出（最多 8 个），当前输出高亮；选中任意一个（包括正在用的）即设为默认输出、收起列表，并在该输出上播放音量提示音（见下文）。只有一个输出时不显示下拉框，标题行直接写出这个输出。和 GNOME 的输出菜单一样，端口未接入的输出（没接显示器的 HDMI/DisplayPort、没插耳机的耳机口）不列出，除非它正是当前输出。输出名按 GNOME 和 plasma-pa 的方式先写端口、再写声卡，例如 `HDMI / DisplayPort 2 Output (Built-in Audio)`，这样同一块声卡的几个输出在窄行里也分得清。音量调节、静音与默认输出切换全部直连 PipeWire 完成，无需拉起 `wpctl` 子进程。完整的左右声道测试与实时麦克风电平检测仍在原生混音器（`/usr/local/bin/mixer`，见下文）中进行。
- **事件驱动与按需连接：** `locachy-bar` 将 PipeWire 事件循环直接接入自身 `poll` 主循环，完全消除定时调用 `wpctl` 的轮询开销；直连帧缓冲程序在顶栏显示于屏幕期间持有同一个连接，与输入在同一次等待中处理，其他程序接管屏幕时即断开：顶栏和控制中心在 PipeWire 报告音量变化时立即显示。
- **`wpctl` 后备路径：** 进程 1（静态 musl 程序，不链接 `libpipewire`）用 `wpctl` 处理音量与静音按键。其余部分不回退到它：未链接 `libpipewire` 的构建不显示音量。

### 音量提示音

与 KDE Plasma 的音量小程序（plasma-pa）一样，音量变化时会在对应的输出设备上响一声短促的提示音：播放的是 XDG 声音主题中的 `audio-volume-change` 事件，由 libcanberra（经其 PulseAudio 驱动）在该输出上播放。`libcanberra` 及默认主题 `sound-theme-freedesktop` 随 `audio` 模块一并安装。以下情况会响：

- 用音量键（`key_volume_up`、`key_volume_down`）调节音量；
- 用静音键（`key_volume_mute`）取消静音；
- 在控制中心拖动音量滑条后松手，或用滑条的 − / + 按钮逐级调节；
- 在控制中心的输出下拉框中选择某个输出。

可在**设置 → 已连接设备 → 声音 → 音量提示音**中开关，对应 `/etc/locachy/rc.conf` 中的 `volume_feedback`：默认 `"1"`（开启），`"0"` 为关闭，未写该项时按开启处理。它对应 Plasma 的「调节音量时播放音频反馈」（`AudioFeedback`，默认开启）。进程 1 的 `wpctl` 后备路径调节音量时不发声。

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
