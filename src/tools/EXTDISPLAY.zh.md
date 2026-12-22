# LOCachy 扩展屏

`extdisplay` 通过雷电／USB4 线缆或局域网，将 LOCachy 作为另一台计算机的扩展显示器。发送端创建虚拟显示器并将画面流式传输至 LOCachy，同时将 LOCachy 的键盘、触摸板、鼠标、多点触摸屏与主动手写笔输入回传给发送端。

## 组成

| 文件 | 作用 |
|---|---|
| `progs/extdisplay.c` | 前端：屏幕输出（非阻塞 DRM 翻页 + 多 plane dma-buf）、键盘、指针、多点触控与手写笔转发、会话生命周期。 |
| `progs/extdisplay-worker.c` | 沙箱 worker（`nobody`、Landlock、seccomp）：封包解析、JSON 与视频解码。 |
| `progs/extdisplay-protocol.[ch]` | 封包、能力协商（`h264`/`hevc420`/`hevc444`/`hevc`、`touch`/`tablet`）与控制／输入消息。 |
| `progs/extdisplay-decode.[ch]` | FFmpeg（`libavcodec`、`libavutil`、`libswscale`）H.264/HEVC 解码、VA-API 硬件能力探测与多 plane VPP dma-buf 导出。 |
| `progs/extdisplay-ipc.h`、`progs/extdisplay-client.c` | `SOCK_SEQPACKET` 进程间通信与只读 memfd 帧传递。 |
| `progs/extdisplay-setup.[ch]` | 配对与链路状态客户端。 |
| `progs/extdisplay-broker.c`、`extdisplay-broker-net.c`、`extdisplay-broker-pump.c`、`extdisplay-broker-tls.c`、`extdisplay-broker.h`、`extdisplay-broker-protocol.h` | broker：在隔离的网络命名空间中租用雷电接口，在 `locachy-net` 中监听局域网，两种连接共用一套 TLS 1.2 PSK 验证和主机选择流程。 |
| `progs/extdisplay-pair.[ch]` | 用配对码配对：SPAKE2+（Botan 的 C 接口）、之后的加密消息，以及交给发送端的凭据（经线缆记住主机时也用它）。 |
| `progs/extdisplay-advertise.c`、`extdisplay-discovery.[ch]` | 在线缆和符合条件的局域网接口上发布 mDNS/DNS-SD 发现信息。 |
| `base/include/input-raw.h`、`base/input-raw.c` | 原始键盘事件队列。 |

## 安装与硬件加速

在 LOCachy 的 **设置 → 软件与更新 → 可选组件** 中启用 **扩展屏 (extdisplay)**（依赖 FFmpeg、json-c、Avahi、OpenSSL 与 Botan；用配对码配对所需的 SPAKE2+ 由 Botan 提供）。

- 在 Linux 上，`extdisplay-worker` 会在进入 Landlock + seccomp 沙箱前，通过预打开的 `/dev/dri/renderD*` 描述符向 `libva` 查询真实硬件 VLD 解码能力并初始化 `libgbm`；解码帧经 `VA-API VPP`（显式以 `surface_region`/`output_region` 裁切到可见帧尺寸，并先查询 `vaQueryVideoProcPipelineCaps`，若驱动未声明支持当前流的色域标准则回退到 CPU `libswscale`，避免按错误矩阵偏色）写入 `libgbm` 分配的扫描输出缓冲（`GBM_BO_USE_SCANOUT | GBM_BO_USE_LINEAR`，按驱动声明以 `DRM_PRIME_2` 或旧版 `DRM_PRIME` 导入；导入被拒时回退至 VA 自管表面，该 `libgbm` 路径已在 Intel xe 上实测），并通过非阻塞 `DRM_IOCTL_MODE_PAGE_FLIP` 零拷贝直出（驱动拒绝翻页时记录日志并回退至 `SETCRTC`）。`hello.videoCaps` 精确声明硬件支持的档案（`h264`、具备 `VAProfileHEVCMain` VLD 时报 `hevc420`、仅当真正具备 `VAProfileHEVCMain444` VLD 时才报 `hevc444` 与旧字段 `hevc`），避免没有 4:4:4 硬解的显卡误入慢速 4:4:4 软件解码。运行在 `nouveau`、`nvidia-drm`、`simpledrm` 或无 VA-API 的虚拟机时，自动回退至沙箱 CPU 解码、FFmpeg `libswscale`（`SWS_BILINEAR | SWS_FULL_CHR_H_INT | SWS_ACCURATE_RND`）、`MADV_HUGEPAGE` 只读 `memfd` 传递与双缓冲 `DRM_IOCTL_MODE_PAGE_FLIP` 扫描输出。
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

1. `extdisplay-broker` 将已验证的 `thunderbolt-net` 接口移入独立网络命名空间，配置 IPv6 链路本地地址，并启动 `extdisplay-advertise` 只在这条链路上发布 `_locachy-ext._tcp.local.` 服务。等待期间屏幕会写明谁可以连进来：已配对的主机按配对时的名字列出（`locachy-pair`），链路仍提供当次配对码时（`extdisplay_paired_only="0"`）另加“新的主机”；没有已配对主机时只写“主机”。
2. macOS 后台服务在雷电链路上发现接收端，按下文规则优先用已保存的配对凭据连接，否则使用本次广播里的连接码。
3. 选定要显示哪台主机的画面后，接收端在已认证的 `hello` 中上报其面板物理像素尺寸（`pixelsWide × pixelsHigh`）、缩放系数、脱敏后的 `host` 与 `model` 机器标识、精确硬件解码能力（`h264`、`hevc420`、`hevc444`、`hevc`）及输入能力（在 5 项基础输入之外协商 `"touch"`、`"tablet"`、`"capsLock"` 与 `"screenState"`）。
4. 发送端根据上报面板尺寸自动推导适用于任意主流分辨率和纵横比的 5 档 HiDPI 缩放比例与对应物理尺寸提示（涵盖“更大文字 ↔ 更多空间”及 `1:1` HiDPI／原生档），并按 `(host, model, pixelsWide × pixelsHigh)` 记入 `~/Library/Application Support/LOCachy/display-modes.json` 供重连自动恢复。处于 `1:1` 档位时零缩放直出；其余缩放档位通过 Apple `MetalPerformanceShaders`（`MPSImageLanczosScale`）采样至面板物理像素后编码传输。

### TLS v2 与设备发现

发送端和接收端需要一起更新，旧版无法连接。两端只用 TLS 1.2，密码套件为 `ECDHE-PSK-CHACHA20-POLY1305`（0xCCAC），密钥交换组选用 `X25519:P-256`，ALPN 为 `locachy-extdisplay-v2`。双方用 16 字节的共享密钥（PSK）确认身份，不使用证书、会话票据，也不恢复旧会话、不重新协商、不压缩。握手结果符合要求后才交换控制消息或传输画面。

- **用线缆连接码：** `code` 用 26 个 Base32 字符表示本次尝试新生成的 16 字节密钥。接收端允许用连接码时，发送端在 TLS 中使用 `locachy-session` 作为身份。
- **用已保存的配对凭据：** 发送端每次连接都生成 16 字节随机数。TLS 身份以 `p` 开头，后接随机数和 `HMAC-SHA256(PSK, "locachy-extdisplay-identity" || 随机数)` 的前 16 字节；两段都用小写十六进制表示，总长 65 个字符。固定字串后不加分隔符或 NUL。接收端对所有已载入的配对密钥逐一计算，用不因比较结果而改变耗时的方式比对，选出匹配的密钥。记录中的 `extdisplay_identity` 只用于检查记录格式，不会发出去。
- 广播包含 `pv=4` 和 `n`（每次尝试新生成的 16 字节随机数，以小写十六进制表示）。可选字段只有 `t0`、`t1`、`t2` 和 `code`。每个已配对设备对应一个标签：取 `HMAC-SHA256(PSK, "locachy-extdisplay-tag" || n 对应的字节)` 的前 8 字节，写成小写十六进制。标签打乱顺序后从 `t0` 开始依次拼接，每项最多放 15 个，没有标签的项不发送。只有允许用连接码时才发送 `code`。服务实例名每次随机生成；广播和 TLS 身份都不会透露固定的主机标识。
- TXT 中如果有未知字段、重复字段或格式错误，发送端会忽略这条广播。如果标签匹配已保存的凭据，即使广播也有 `code`，仍优先使用该凭据；否则仅在线缆上有连接码时尝试连接。发送端按匹配的凭据识别已配对的接收端；未配对时，只按当前的服务实例名区分。

## 局域网连接

在 **设置 → 输入和输出 → 显示与监视器** 中打开 **通过网络使用扩展显示**（`rc.conf` 中的 `extdisplay_lan="1"`，默认 `"0"`）。接收端打开时，设置变更立即生效；它会在具有可用 IPv6 链路本地地址的以太网或 Wi-Fi 接口上等待连接并发布发现信息。在等待界面按 `F2` 可查看监听接口与端口；`Esc` 停止等待线缆与网络连接，按 `Enter` 或 `F5` 恢复。

- 最多使用四个符合条件的接口，加入网桥的接口不使用。没有主机等待或显示画面时，发现广播会定期换用新的随机服务实例名和随机数，并载入更新后的配对名单。局域网最多同时进行四次握手，握手失败按来源地址和链路分别限流。
- 防火墙只在监听期间为这些接口开放 TCP 27183 端口和 mDNS。正常停止后立即收回；若 broker 崩溃，开放规则在 60 秒内失效。
- 全系统 Tor 开启时不监听局域网；如果已有局域网会话，也会断开。等待界面会说明原因；Tor 关闭后，只要仍允许通过网络连接，就可自动恢复监听。
- 只有已为扩展屏配对的主机才能通过网络连接。线缆连接码不会在局域网发布，也不能用来从局域网连接。新主机可以在局域网上用 8 位配对码配对（见[配对新主机](#配对新主机)）。
- 同一台已配对主机能以几种方式连接时，优先用线缆，其次是有线网络接口，最后是无线网络接口（列表中分别标为 **线缆**、**网络** 和 **无线网络**）。已经在显示画面的主机会直接换到更优先的连接方式，不再倒计时；另一台主机即使经由更优先的网络接口连进来，也不会自动换下当前画面，只有线缆上的主机才会。
- 在无线接口（`/sys/class/net/IF` 下有 `phy80211` 或 `wireless` 的接口）上，接收端用单独的服务实例名发布发现信息，并加上 `w=1`；发送端能经由几条路径连到同一台接收端时，先用线缆，其次是有线网络，最后才是无线网络。
- 所有符合条件的网络（包括不可信的网络）都会使用。如果不希望在某个网络上发布发现信息或接受连接，请保持关闭。

## 选择要显示的主机

扩展屏一次只显示一台主机的画面。其他已通过身份验证的主机保持连接，等选中后才创建副屏。没有主机在使用扩展屏时，等待界面会列出已连接的主机、它们的连接方式，并标出默认主机。用连接码连进来的主机显示为“新主机”。

- 扩展屏空着或正在通过网络显示时，符合条件的线缆连接可以立即使用屏幕。有多台可选的线缆主机在等时，先选默认主机，其次是已配对的主机，再按连进来的先后。已经通过线缆显示画面时，另一台线缆主机不会打断当前画面，除非它主动要求切换。唯一的例外是屏幕空着时通过线缆连进来的“新主机”：它会先倒计时，好让你决定要不要记住它（见[配对新主机](#配对新主机)）。
- 不享有线缆优先权的连接，优先选已连上的默认主机；否则，只有一台符合条件时才会自动选它。多台都符合条件、又没有默认主机可用时，则等你选择。如果出现倒计时，按任意键即可停下。按 `↑` 或 `↓` 选中主机，按 `Enter` 显示它的画面；按 `D` 把选中的已配对主机设为默认，再按一次可取消。
- 等待中的主机可以主动要求切换到自己的画面。主动停止共享或被换下的主机，即使重新连上也不会再被自动选中，直到它主动要求显示，或你重开 `extdisplay`；你仍可手动选中它。一段连接结束后，接收端会等十秒再按倒计时规则选下一台。主动要求切换、优先线缆连接或手动选择不必等这十秒。
- broker 最多同时接受八个连接，第九个会被立即关闭。每个连接须在 20 秒内完成 TLS 握手，握手失败只关闭这一个连接。同一地址在 60 秒内失败三次，会被拒绝 60 秒。通过验证的主机会立刻收到当前正在显示哪台主机（`held`，没有在显示的主机时名称为空）；等待中的主机只能发送 `request`，发其他任何内容都会被断开。某台主机接管时，接收端先给原来的主机发 `replaced`，带上新主机的名称，再关闭它。只有在没有主机等待、也没有主机在显示时，这次连接尝试才会超时。TCP 保活（空闲 5 秒、间隔 2 秒、探测 3 次）用来发现已经消失的主机。

在 **设置 → 输入和输出 → 显示与监视器** 中，扩展屏视频设置旁有两项：

| `rc.conf` 设置项 | 默认值 | 作用 |
|---|---|---|
| `extdisplay_choose_seconds` | `"3"` | 自动选择前的倒计时，也是线缆上的新主机显示前的倒计时，可设 0 至 30 秒。设为 `0`，主机一旦符合条件就会立即选中，线缆上的新主机也直接显示，不再问要不要记住它。这不会跳过连接结束后的十秒等待，也不会拖住已配对的线缆主机。 |
| `extdisplay_default_host` | `""` | 保存一台允许使用扩展屏的已配对主机的标识。从当前配对列表中选一台，或选择“不指定”。 |

## 配对新主机

还没有保存凭据的主机，可以在接收端用两种方式配对：在局域网上输入配对码，或在它第一次用连接码通过线缆连进来时记住它。两种方式的保存方法相同，都经由 `locachy-pair` 保存，只用于扩展屏，而且都要你先确认主机报上的名字。

### 在局域网上用配对码配对

1. 打开 **通过网络使用扩展显示**，再打开 `extdisplay`，在等待界面按 `P`。如果接收端此时没有在网络上等待连接，界面会说明原因，不会开始配对。
2. 界面用大号数字显示一个 8 位配对码（例如 `1234 5678`）和剩余时间：“请在 1:59 内在主机上输入此码”。每次配对限时两分钟。这段时间里，局域网发现信息会带上 `pair=1` 和接收端的名字；配对码本身既不广播，也不经网络发送。
3. 在主机上选中这台接收端，输入配对码，中间的空格可有可无：在 macOS 发送端菜单里选 **Pair with NAME…**；Linux 主机则运行 `locachy-extdisplay-send --pair-code - --peers-dir DIR`，从标准输入读入配对码。
4. 配对码正确后，接收端会问 **与 NAME 配对？Enter：配对   Esc：拒绝**。按 `Enter` 保存这台主机并把凭据交给它；按 `Esc` 拒绝它，这次配对随之结束。同一时间只能有一台主机等你答复，其他主机这时来配对会被告知稍后再试。如果这台主机在你答复前断开，界面会重新显示配对码，直到两分钟用完。
5. 输错时显示 **配对码错误（已错 N 次，最多 5 次）**，可以接着输入。输错五次或两分钟到时，这次配对结束。随时可以按 `Esc` 停止配对；关闭网络等待也会结束配对。

结果会留在界面上，直到你进行下一步操作：**已与 NAME 配对**、**配对已结束：** 加原因，或 **配对失败：** 加中转进程或 `locachy-pair` 给出的原因。和等待界面上的其他提示一样，可以用指针选中，再按 `Ctrl+C` 复制。

接收端在网络端口上用 SPAKE2+（RFC 9383，P-256 与 SHA-256）核对配对码：猜错一次，猜的一方得不到任何关于正确配对码的信息，每次配对最多只能猜五次。保存的凭据是接收端新生成的 16 字节随机密钥，与配对码无关。配对完成后，发现信息会重新发布，不再带 `pair=1`，新主机随即可以作为已配对主机连接。

### 记住线缆上的新主机

用连接码通过线缆连进来的主机显示为“新主机”。屏幕空着且 `extdisplay_choose_seconds` 大于 `0` 时，接收端不会立即显示它，而是先倒计时：**线缆上有新主机，N 秒后显示它的画面。R：记住它   Enter：立即显示**。

- 按 `Enter` 立即显示。按其他任意键会停下倒计时，这一点和其他主机相同；这台主机随后留在列表里，选中它按 `R` 仍可记住它。
- 按 `R` 会先询问主机的名字，然后问 **记住 NAME？Enter：记住   Esc：不记住**。按 `Enter` 保存它并把凭据交给它，下次它就以已配对主机的身份连接，经线缆或网络都可以。按 `Esc` 则不保存；还在询问名字时按 `Esc` 也一样。无论选哪个，接下来都会显示这台主机的画面；当前这次连接仍按连接码连接处理。
- 如果保存失败，或这台主机不能保存凭据，界面会说明原因，并在倒计时再次结束时显示它。
- `extdisplay_choose_seconds="0"` 时，线缆上的新主机会直接显示，不做任何询问。已配对的线缆主机总是直接显示。在配对进行中，或你正在回答“记住 NAME？”时，接收端不会自动选择任何主机。

## 会话行为

主机使用扩展屏期间：

- 所有键盘按键事件（含 `Super+Space`、`Super+Esc`、`Super+L`、`Ctrl+Alt+Del`、`Ctrl+Q`、`Esc`、`q`、音量／亮度键及 `Ctrl+Alt+F12`）、触摸板手势与鼠标移动均通过独占原始键盘路由（`BASE_RAW_EXCLUSIVE`）转发给发送端，不保留任何本机键位例外，也不会退出或断开 `extdisplay`。
- 协商启用 `"capsLock"` 后，以 Mac 真实系统的 Caps Lock 状态为唯一权威：发送端通过 `capsLockState` 向所有已连接接收端广播状态（同步更新接收端 Caps Lock 与指示灯，不影响 Num Lock），接收端按下 Caps Lock 只发送 `capsLockToggle`，不在 Mac 确认前本地抢先翻转。
- 协商启用 `"screenState"` 后，发送端在 `streamConfig` 之后报告自己的屏幕：Mac 显示器睡眠或会话锁定时发 `{"type":"screenState","on":false}`，恢复后发 `"on":true`。接收端屏幕跟随：面板关闭（对租用的输出设置连接器 DPMS），不显示画面；键盘、指针、触摸和笔的输入照常发往发送端，所以在这里按键就能唤醒 Mac，面板随之亮起。连接、睡眠抑制和空闲锁屏的推迟都不变。连接器拒绝 DPMS 时，接收端记录原因并保留最后一帧画面。任一端不支持时不会协商启用，面板照旧保留最后一帧。
- **画面节奏由接收端决定**，与 RFB/VNC 的按需拉取相同：不按机器或分辨率设定帧率。接收端的 `hello` 带有 `"frameAck":true`，对每条 `video` 消息按顺序回且只回一条 `{"type":"frameShown"}`，时机是它处理完这条消息之后：画面已经上屏（翻页或平面提交完成），或者已被丢弃（解码失败、先被更新的画面替换、面板已关闭）。它从不提前发送，也从不遗漏。看到 `frameAck` 的发送端最多让两条视频消息处于未收到 `frameShown` 的状态（`EXTDISPLAY_FRAME_WINDOW`：一条在传输或解码中，一条排队）。名额占满期间它照常采集，但只保留最新的一幅画面，收到 `frameShown` 后立即发出这一幅（若 `kf` 要求过关键帧，就以关键帧发出）；输入回显、`ping`/`pong`、`capsLockState`、`screenState`、`release` 和 `closing` 从不因此等待。对不上任何视频帧的 `frameShown`，或 `hello` 中没有 `frameAck` 时收到的 `frameShown`，会使会话结束并说明原因。不认识 `frameAck` 的发送端忽略 `frameShown`，仍按自己的帧率发送。
- 当发送端支持 `"touch"` 与 `"tablet"` 时，触摸屏多点手势（单指点击／拖拽／长按右键、双指平移滚动、双指捏合缩放）和主动手写笔（接近／离开、笔与橡皮擦切换、亚像素定位、压感、X/Y 倾斜角、悬停距离、旋转、笔身按键及提笔手掌防误触）严格映射到扩展屏范围，同时相对鼠标／触控板仍可跨全部屏幕自由移动。
- 活动扩展屏获得焦点期间，本机键盘全局动作（回首页、全局搜索、锁屏、`Ctrl+Alt+Del`）与三指首页/切换手势均被屏蔽（`base_session_hold`）；物理电源键与合盖开关仍由进程 1 带外处理。
- 合盖会强制退出 `extdisplay`（在挂起前先结束解码工作进程并归还雷电接口租约，不再自动重连），锁屏策略取合盖与拔线退出既有规则的并集。
- `extdisplay` 在前台打开期间（包括等待连接与已连接显示）不触发空闲自动锁屏与自动息屏；若在此期间本机空闲已达锁屏时长，则在退出或离开 `extdisplay` 时立即锁屏（不给免密码宽限期）。
- 拔出线缆只会结束线缆上的连接或尝试，正在使用的局域网会话不受影响；线缆重新接入时，接收端会自动准备线缆连接。发送端重启时，接收端在会话结束后回到等待界面。界面会保留上次会话结束的原因，直到下一次会话开始或按下 `Enter`、`F5`。如果接收端拒绝重试（例如选择了纯硬件解码，但没有可用的硬件解码器），会同时停止等待线缆和局域网连接；按 `Enter`、`F5` 或线缆链路发生变化时恢复。主动按 `Esc` 停止等待后，只能通过 `Enter` 或 `F5` 恢复。等待界面下 `Super+Esc` 返回首页，`Ctrl+Q` 退出。
- 一台主机断开后会回到等待界面，其他主机仍可保持连接；拒绝一次握手也不会停止等待。`extdisplay` 打开期间，如果因取消或一直没有主机连上而超时，线缆接口仍可供下一次连接使用；退出 `extdisplay`、拔出线缆或租用在准备阶段失败时，接口回到 `locachy-net`。防火墙为雷电链路开放的端口取自 `extdisplay-broker --print-port` 的输出，与监听端口是同一处定义。broker 对每个拒绝标明类别：`error retry TEXT` 表示前端可在短时间内自行重试（上次租用尚未结束、链路尚未就绪），`error TEXT` 表示最终拒绝，原样显示。
- `extdisplay` 打开期间，其 broker 让雷电／USB4 主控制器不进入自动休眠（`power/control` 设为 `on`），避免控制器休眠时漏掉线缆重插事件；退出时恢复为 `auto`。`extdisplay` 关闭时不保持任何控制器唤醒。Type-C 设备接入时（`90-locachy-network.rules`），若后台雷电模式开启（`extdisplay_tb_shared="1"`，或 `service_compute` 且 `compute_bind_tb="1"`），`network-client --wake-tb` 会通过 sysfs 属性对主控制器做一次只读唤醒，从不写入 `power/control`。

## Linux 主机发送端（`locachy-extdisplay-send`）

任意一台运行桌面会话的 LOCachy 主机也可以作为**发送端**，把一块虚拟副屏送到另一台 LOCachy 接收端（例如掌机或副屏笔记本），仍使用上述 TLS v2 规则。Linux 命令需要明确指定接收端地址。等候期间会显示接收端的状态；加 `--request` 可要求切换到本机画面。接收端切换到另一台主机时，发送端会说明切换结果并正常退出。按 `Ctrl+C`（或发送 `SIGTERM`）会先停止共享，再退出。

- **虚拟副屏生命周期**：`labwc-locachy`（`locachy-vout`）提供仅限 root 访问的 `$XDG_RUNTIME_DIR/locachy-vout.sock`，经 `labwc-control`（`virtual-add EXTD-...` / `virtual-remove EXTD-...`）按会话创建和销毁临时虚拟输出，并在重排物理显示器时保留该输出、绝不覆盖已保存的物理屏配置；也可通过 `--output NAME` 指定既有输出。
- **实时采集与低延迟编码**：复用 `base/wl-capture.c`（`ext-image-copy-capture-v1`）抓取虚拟输出，经 `progs/extdisplay-encode.c` 按 VA-API → NVENC → 软件 `libx264`/`libx265` 顺序编码（零 B 帧、每次 IDR 内联参数集、严格规范为 4 字节 Annex-B 起始码）。
- **锁定在虚拟屏内的远端输入**：`zwlr_virtual_pointer_manager_v1`（由 `labwc-locachy` 的 `virtual-output-ipc.patch` 持久记录目标输出名，重排不漂移）接收指针、滚轮与单指触控，坐标严格钳制在虚拟副屏内；`zwp_virtual_keyboard_manager_v1` 跟踪已按下的键，在收到 `cancel` 或断连时释放全部按键。
- **副屏 + 原生手柄联动模式**：配合 `--peer <peer_id>` 传入 `--gamepad <hid-id>` 时，会话启动自动调用 `locachy-periph`（见 `tools/PERIPHERALS.zh.md`）挂载对端手柄，退出自动卸载，使已配对掌机同时充当主机的触控副屏与手柄（按键、摇杆、体感和震动由掌机自己的驱动提供；触控板不共享）。

```sh
# 使用 locachy-pair 持久配对凭据，或接收端的一次性 26 位 Base32 配对码：
locachy-extdisplay-send <主机[:27183]> --peer <peer_id> [--codec auto|h264|hevc] [--gamepad hid-0]
locachy-extdisplay-send <主机[:27183]> --code XXXX-XXXX-XXXX-XXXX-XXXX-XXXX-XX
# 用接收端按 P 后显示的 8 位配对码配对（从标准输入读入）：
locachy-extdisplay-send --pair-code - --peers-dir DIR [--name NAME]
```

加上 `--peers-dir DIR` 后，接收端经线缆提出记住这台发送端时，发送端也会应答，并把凭据存进该目录。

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
