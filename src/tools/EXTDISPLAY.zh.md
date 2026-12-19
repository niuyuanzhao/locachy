# LOCachy 扩展屏

`extdisplay` 通过雷电／USB4 链路将 LOCachy 作为另一台计算机的扩展显示器。发送端创建虚拟显示器并将画面流式传输至 LOCachy，同时将 LOCachy 的键盘、触摸板、鼠标、多点触摸屏与主动手写笔输入回传给发送端。

## 组成

| 文件 | 作用 |
|---|---|
| `progs/extdisplay.c` | 前端：屏幕输出（非阻塞 DRM 翻页 + 多 plane dma-buf）、键盘、指针、多点触控与手写笔转发、会话生命周期。 |
| `progs/extdisplay-worker.c` | 沙箱 worker（`nobody`、Landlock、seccomp）：封包解析、JSON 与视频解码。 |
| `progs/extdisplay-protocol.[ch]` | 封包、能力协商（`h264`/`hevc420`/`hevc444`/`hevc`、`touch`/`tablet`）与控制／输入消息。 |
| `progs/extdisplay-decode.[ch]` | FFmpeg（`libavcodec`、`libavutil`、`libswscale`）H.264/HEVC 解码、VA-API 硬件能力探测与多 plane VPP dma-buf 导出。 |
| `progs/extdisplay-ipc.h`、`progs/extdisplay-client.c` | `SOCK_SEQPACKET` 进程间通信与只读 memfd 帧传递。 |
| `progs/extdisplay-setup.[ch]` | 配对与链路状态客户端。 |
| `progs/extdisplay-broker.c`、`extdisplay-broker-net.c`、`extdisplay-broker-pump.c`、`extdisplay-broker-tls.c`、`extdisplay-broker.h`、`extdisplay-broker-protocol.h` | broker：在隔离网络命名空间中租用雷电接口、启动发现助手与 TLS 1.2 PSK 监听。 |
| `progs/extdisplay-advertise.c`、`extdisplay-discovery.[ch]` | 在租用的雷电链路上发布限定接口的 mDNS/DNS-SD 发现信息。 |
| `base/include/input-raw.h`、`base/input-raw.c` | 原始键盘事件队列。 |

## 安装与硬件加速

在 LOCachy 的 **设置 → 软件与更新 → 可选组件** 中启用 **扩展屏 (extdisplay)**（依赖 FFmpeg、json-c、Avahi 与 OpenSSL）。

- 在 Linux 上，`extdisplay-worker` 会在进入 Landlock + seccomp 沙箱前，通过预打开的 `/dev/dri/renderD*` 描述符向 `libva` 查询真实硬件 VLD 解码能力并初始化 `libgbm`；解码帧经 `VA-API VPP` 写入 `libgbm` 分配的扫描输出缓冲（`GBM_BO_USE_SCANOUT | GBM_BO_USE_LINEAR`，以 `DRM_PRIME_2` 导入；导入被拒时回退至 VA 自管表面，该 `libgbm` 路径已在 Intel xe 上实测），并通过非阻塞 `DRM_IOCTL_MODE_PAGE_FLIP` 零拷贝直出（驱动拒绝翻页时记录日志并回退至 `SETCRTC`）。`hello.videoCaps` 精确声明硬件支持的档案（`h264`、具备 `VAProfileHEVCMain` VLD 时报 `hevc420`、仅当真正具备 `VAProfileHEVCMain444` VLD 时才报 `hevc444` 与旧字段 `hevc`），避免没有 4:4:4 硬解的显卡误入慢速 4:4:4 软件解码。运行在 `nouveau`、`nvidia-drm`、`simpledrm` 或无 VA-API 的虚拟机时，自动回退至沙箱 CPU 解码、FFmpeg `libswscale`（`SWS_BILINEAR | SWS_FULL_CHR_H_INT | SWS_ACCURATE_RND`）、`MADV_HUGEPAGE` 只读 `memfd` 传递与双缓冲 `DRM_IOCTL_MODE_PAGE_FLIP` 扫描输出。
- 在系统安装、组件安装及同步更新期间，`locachy-pkg` 会自动扫描 `/sys/class/drm` 与 PCI 显示设备，为本机硬件自动补全匹配的 Vulkan 与 VA-API 驱动（Intel Gen8+ 自动安装 `intel-media-driver`，Gen4–7.5 安装 `libva-intel-driver`，AMD/Nouveau 安装 `mesa`，专有 NVIDIA 安装 `libva-nvidia-driver`，并在双显卡 Optimus / MX 笔记本上按实际驱动各自匹配）。
- 可在 **设置 → 输入和输出 → Extended display video**（`rc.conf` 的 `extdisplay_decode`：`"auto"` / `"hw"` / `"sw"`）中选择解码方式。`"auto"`：VA-API 能硬解任一编码时只声明硬件解码的编码（只有一个输出时才用 GPU 解码，以便直接扫描输出其 dma-buf），否则声明软件 H.264 与 HEVC 4:2:0。`"hw"`：只用硬件解码，不论输出数量；只声明 VA-API 实际能解的编码，没有可用的渲染节点或 VA-API 既不能解 H.264 也不能解 HEVC 时拒绝本次会话，并在配对界面说明原因。`"sw"`：只在沙箱内用 CPU 解码。

在 macOS 上通过 `niuyuanzhao/locachy` Homebrew tap 安装并启动后台发送端服务：

```sh
brew tap niuyuanzhao/locachy
brew install locachy-macos-sender
brew services start locachy-macos-sender
```

## 连接与显示协商

Thunderbolt/USB4 网络支持线缆直连，或经过兼容的雷电／USB4 Hub、Dock 与菊花链。

在 LOCachy 上打开 `extdisplay` 时：

1. `extdisplay-broker` 将已验证的 `thunderbolt-net` 接口移入独立网络命名空间，配置 IPv6 链路本地地址，并启动 `extdisplay-advertise` 在该链路上发布携带当次会话随机 128 位 PSK 的 `_locachy-ext._tcp.local.` 服务。等待期间屏幕会写明谁可以连进来：已配对的主机按配对时的名字列出（`locachy-pair`），链路仍提供当次配对码时（`extdisplay_paired_only="0"`）另加“新的主机”；没有已配对主机时只写“主机”。
2. macOS 后台服务在雷电链路上自动发现该广播，并使用 `TLS_PSK_WITH_AES_128_GCM_SHA256`（身份与 ALPN 为 `locachy-extdisplay-v1`）自动建立连接。
3. 接收端在已认证的 `hello` 中上报其面板物理像素尺寸（`pixelsWide × pixelsHigh`）、缩放系数、脱敏后的 `host` 与 `model` 机器标识、精确硬件解码能力（`h264`、`hevc420`、`hevc444`、`hevc`）及输入能力（在 5 项基础输入之外协商 `"touch"`、`"tablet"`、`"capsLock"` 与 `"screenState"`）。
4. 发送端根据上报面板尺寸自动推导适用于任意主流分辨率和纵横比的 5 档 HiDPI 缩放比例与对应物理尺寸提示（涵盖“更大文字 ↔ 更多空间”及 `1:1` HiDPI／原生档），并按 `(host, model, pixelsWide × pixelsHigh)` 记入 `~/Library/Application Support/LOCachy/display-modes.json` 供重连自动恢复。处于 `1:1` 档位时零缩放直出；其余缩放档位通过 Apple `MetalPerformanceShaders`（`MPSImageLanczosScale`）采样至面板物理像素后编码传输。

## 会话行为

链路保持连接期间：

- 所有键盘按键事件（含 `Super+Space`、`Super+Esc`、`Super+L`、`Ctrl+Alt+Del`、`Ctrl+Q`、`Esc`、`q`、音量／亮度键及 `Ctrl+Alt+F12`）、触摸板手势与鼠标移动均通过独占原始键盘路由（`BASE_RAW_EXCLUSIVE`）转发给发送端，不保留任何本机键位例外，也不会退出或断开 `extdisplay`。
- 协商启用 `"capsLock"` 后，以 Mac 真实系统的 Caps Lock 状态为唯一权威：发送端通过 `capsLockState` 向所有已连接接收端广播状态（同步更新接收端 Caps Lock 与指示灯，不影响 Num Lock），接收端按下 Caps Lock 只发送 `capsLockToggle`，不在 Mac 确认前本地抢先翻转。
- 协商启用 `"screenState"` 后，发送端在 `streamConfig` 之后报告自己的屏幕：Mac 显示器睡眠或会话锁定时发 `{"type":"screenState","on":false}`，恢复后发 `"on":true`。接收端屏幕跟随：面板关闭（对租用的输出设置连接器 DPMS），不显示画面；键盘、指针、触摸和笔的输入照常发往发送端，所以在这里按键就能唤醒 Mac，面板随之亮起。连接、睡眠抑制和空闲锁屏的推迟都不变。连接器拒绝 DPMS 时，接收端记录原因并保留最后一帧画面。任一端不支持时不会协商启用，面板照旧保留最后一帧。
- 当发送端支持 `"touch"` 与 `"tablet"` 时，触摸屏多点手势（单指点击／拖拽／长按右键、双指平移滚动、双指捏合缩放）和主动手写笔（接近／离开、笔与橡皮擦切换、亚像素定位、压感、X/Y 倾斜角、悬停距离、旋转、笔身按键及提笔手掌防误触）严格映射到扩展屏范围，同时相对鼠标／触控板仍可跨全部屏幕自由移动。
- 活动扩展屏获得焦点期间，本机键盘全局动作（回首页、全局搜索、锁屏、`Ctrl+Alt+Del`）与三指首页/切换手势均被屏蔽（`base_session_hold`）；物理电源键与合盖开关仍由进程 1 带外处理。
- 合盖会强制退出 `extdisplay`（在挂起前先结束解码工作进程并归还雷电接口租约，不再自动重连），锁屏策略取合盖与拔线退出既有规则的并集。
- 扩展屏活动期间不触发空闲自动锁屏；若本机空闲已达锁屏时长，在拔出线缆或退出会话后立即锁屏。
- 拔出线缆或发送端重启后，会话结束且 `extdisplay` 回到等待状态，线缆重新接入时自动重新连接，无需重启或重新打开。配对界面显示上次会话结束的原因，直到下一次会话开始或按下 `Enter`、`F5`；若该原因不会因重试同一链路而改变（没有解码器、所选的纯硬件解码不可用），自动配对会等待 `Enter`、`F5` 或链路变化。等待界面下 `Esc` 取消配对、`Super+Esc` 返回首页、`Ctrl+Q` 退出。
- `extdisplay` 打开期间，若一次尝试结束（取消、超时、握手失败、会话关闭）时线缆仍有载波，接口留在其会话网络命名空间中供下一次尝试使用；退出 `extdisplay`、拔出线缆或租用在准备阶段失败时，接口回到 `locachy-net`。防火墙为雷电链路开放的端口取自 `extdisplay-broker --print-port` 的输出，与监听端口是同一处定义。broker 对每个拒绝标明类别：`error retry TEXT` 表示前端可在短时间内自行重试（上次租用尚未结束、链路尚未就绪），`error TEXT` 表示最终拒绝，原样显示。
- `extdisplay` 打开期间，其 broker 让雷电／USB4 主控制器不进入自动休眠（`power/control` 设为 `on`），避免控制器休眠时漏掉线缆重插事件；退出时恢复为 `auto`。`extdisplay` 关闭时不保持任何控制器唤醒。Type-C 设备接入时（`90-locachy-network.rules`），若后台雷电模式开启（`extdisplay_tb_shared="1"`，或 `service_compute` 且 `compute_bind_tb="1"`），`network-client --wake-tb` 会通过 sysfs 属性对主控制器做一次只读唤醒，从不写入 `power/control`。

## Linux 主机发送端（`locachy-extdisplay-send`）

任意一台运行桌面会话的 LOCachy 主机也可以作为**发送端**，把一块虚拟副屏推给另一台 LOCachy 接收端（例如掌机或副屏笔记本），完整沿用同一套与系统无关的 `locachy-extdisplay-v1` 线协议（TLS 1.2 `PSK-AES128-GCM-SHA256`、ALPN `locachy-extdisplay-v1`）：

- **虚拟副屏生命周期**：`labwc-locachy`（`locachy-vout`）提供仅限 root 访问的 `$XDG_RUNTIME_DIR/locachy-vout.sock`，经 `labwc-control`（`virtual-add EXTD-...` / `virtual-remove EXTD-...`）按会话创建和销毁临时虚拟输出，并在重排物理显示器时保留该输出、绝不覆盖已保存的物理屏配置；也可通过 `--output NAME` 指定既有输出。
- **实时采集与低延迟编码**：复用 `base/wl-capture.c`（`ext-image-copy-capture-v1`）抓取虚拟输出，经 `progs/extdisplay-encode.c` 按 VA-API → NVENC → 软件 `libx264`/`libx265` 顺序编码（零 B 帧、每次 IDR 内联参数集、严格规范为 4 字节 Annex-B 起始码）。
- **锁定在虚拟屏内的远端输入**：`zwlr_virtual_pointer_manager_v1`（由 `labwc-locachy` 的 `virtual-output-ipc.patch` 持久记录目标输出名，重排不漂移）接收指针、滚轮与单指触控，坐标严格钳制在虚拟副屏内；`zwp_virtual_keyboard_manager_v1` 跟踪已按下的键，在收到 `cancel` 或断连时释放全部按键。
- **副屏 + 原生手柄联动模式**：配合 `--peer <peer_id>` 传入 `--gamepad <hid-id>` 时，会话启动自动调用 `locachy-periph`（见 `tools/PERIPHERALS.zh.md`）挂载对端手柄，退出自动卸载，使已配对掌机同时充当主机的触控副屏与手柄（按键、摇杆、体感和震动由掌机自己的驱动提供；触控板不共享）。

```sh
# 使用 locachy-pair 持久配对凭据，或接收端的一次性 26 位 Base32 配对码：
locachy-extdisplay-send <主机[:27183]> --peer <peer_id> [--codec auto|h264|hevc] [--gamepad hid-0]
locachy-extdisplay-send <主机[:27183]> --code XXXX-XXXX-XXXX-XXXX-XXXX-XXXX-XX
```

## 测试

```sh
src/tools/test-extdisplay.sh
src/tools/test-extdisplay-input.sh
src/tools/test-extdisplay-discovery.sh
src/tools/test-extdisplay-broker.sh
# test-interaction-regressions.sh 同时运行：
# extdisplay-encode（H.264/HEVC 编码→解码回环）、extdisplay-sender（TLS 1.2 PSK 端到端）
```

在真实 GPU 与实体掌机之间开启虚拟输出、硬件编码推流及跨屏输入边界仍待真机实测验证。
