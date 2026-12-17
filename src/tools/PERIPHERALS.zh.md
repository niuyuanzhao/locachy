# 跨机共享外设

LOCachy 可以让已配对的电脑使用彼此的游戏手柄和普通摄像头。此功能默认关闭；只做配对，不会开启共享，也不会给对方使用外设的权限。

## 开启共享

打开 **设置 → 已连接设备（Connected Devices）→ 外设共享（Peripheral Sharing）**。选中开关后按回车，再用左右方向键切换。

| 设置项 | 用途 | `rc.conf` |
| --- | --- | --- |
| 外设共享服务（Peripheral sharing service） | 开启电脑之间的手柄和摄像头共享，服务在 `locachy-net` 网络命名空间中运行。 | 默认没有 `service_periph`；开启时设为 `/usr/local/bin/locachy-net /usr/local/lib/locachy/periphd`。 |
| 共享本机手柄（Share local controllers） | 允许有 `hid` 权限的电脑使用本机符合条件的游戏手柄。 | `periph_share_hid="off"`（默认）或 `"controllers"`。 |
| 共享本机摄像头（Share local cameras） | 允许有 `camera` 权限的电脑使用本机符合条件的摄像头。 | `periph_share_camera="0"`（默认）或 `"1"`。 |
| 当前会话和设备（Active sessions & devices） | 查看服务状态、正在进行的会话和本机设备。按 **R** 刷新、**S** 停止所有共享，或按 **Esc** / **q** 返回。 | 不写入配置。 |

本机正在共享或使用外设时，顶栏会显示共享标记。点击标记会选中 **当前会话和设备**；打开这一项，再点 **停止所有共享**（或按 **S**），即可结束本机的全部外设会话。这是紧急停止，不会修改配对权限或共享设置。若不想让对方重新连接，请关闭相应的共享开关或收回对方的权限。

## 给配对电脑授权

只授予对方需要的权限：`hid` 用于符合条件的游戏手柄，`camera` 用于符合条件的摄像头。已有 `extdisplay` 或 `compute` 权限的电脑不会自动获得外设权限；新配对不指定权限时，也仍然只有默认的 `extdisplay` 和 `compute`。

在提供设备的电脑上，用 `--scopes`（也可写成 `--scope`）指定新配对的权限，再把配对凭据私下交给另一台电脑：

```sh
sudo locachy-pair add --name "采集电脑" --scopes hid,camera
```

`add` 会显示新配对的设备标识和一次性令牌。在要使用这些外设的电脑上，把令牌按这个设备标识保存为本机的客户端凭据：

```sh
sudo install -d -m 700 /etc/locachy/peers /etc/locachy/peers/client
sudo locachy-pair export-client --token - --out-dir /etc/locachy/peers/client/<peer>
```

粘贴令牌后按 Ctrl+D。下面的 `locachy-periph` 命令里也用同一个 `<peer>` 标识。只有这些文件及其所在目录都属于 root、且其他用户无法读取时，外设共享服务才会使用它们，所以要先建好目录。

如果电脑已经配对，先查看它现有的权限：

```sh
sudo locachy-pair show <peer>
sudo locachy-pair scopes <peer> hid camera
```

`scopes` 会**替换整份权限列表**。要保留的旧权限也要写进去；手柄和摄像头只需要一种时，就不必授权另一种。请在终端确认新列表。不要公开配对凭据；如果凭据不再可信，请撤销配对。

## 命令行

| 命令 | 用途 |
| --- | --- |
| `locachy-periph status` | 查看服务能否连通，以及当前是否正在共享。 |
| `locachy-periph list` | 列出本机符合条件的外设及其编号。 |
| `locachy-periph sessions` | 列出正在进行的外设会话、共享方向及会话编号。 |
| `locachy-periph remote-list <peer> <host:port>` | 列出对方允许本机使用的外设。 |
| `locachy-periph attach <peer> <host:port> <hid\|camera> <id>` | 按类型和编号连接一个对方提供的外设。 |
| `locachy-periph detach <slot>` | 按会话编号断开一个外设；编号可用 `sessions` 查到。 |
| `locachy-periph stop-all` | 结束本机的全部外设会话。 |

使用配对时得到的设备标识，以及获准使用的 Thunderbolt（雷电）或 Tailscale 链路地址。外设编号以 `remote-list` 当前列出的结果为准。连接摄像头时，`attach` 还可在设备编号后指定宽度、高度和帧率（`WIDTH HEIGHT FPS`）。

## 工作原理

1. **配对与授权。** `locachy-pair` 提供设备身份和双向 TLS（mTLS）凭据。两端相互验证身份；提供设备的一端还会检查对方的权限和自己的共享设置。
2. **跨系统传输协议。** `locachy-periph-v1` 传送 HID 描述符、手柄报告，或带采集时间的摄像头画面。协议定义统一的字节格式，不直接发送 Linux 内核结构或 USB 总线数据。
3. **各系统的适配层。** 在 Linux 上，本机手柄经 `/dev/hidraw` 读入，远端手柄通过 `/dev/uhid` 呈现；本机摄像头由 V4L2 采集，有 PipeWire 支持时，远端摄像头以 `Video/Source` 视频源出现。其他系统需要自己的适配程序；采用同一协议，不代表这些程序已经过验证。

手柄共享只接受这样的 HID 描述符：按 Linux 内核的 HID 输入映射规则（`hid-input`），其中每个字段都只会变成游戏手柄按键、绝对位置的摇杆轴、方向帽或厂商自定义数据。凡是含有键盘或小键盘按键、系统控制（关机、睡眠、唤醒）、多媒体类按键（媒体键、主页、返回）、相对移动的轴、鼠标或触控笔按键、指示灯的描述符，两端都会拒绝。接入手柄的一端只看描述符本身，不采信对方对设备的任何说明。因此，若某款手柄把自己的按键报告成多媒体类按键（有的手柄这样报告主页、返回或分享键），就无法共享。接入端创建的手柄使用中性身份（虚拟总线、不带厂商和产品编号、名称为“LOCachy shared controller”），不沿用对方报告的身份，因此只由内核的通用 HID 驱动处理：按身份匹配的厂商驱动、内核特殊处理和 udev 按键重映射都无法把它的字段变成键盘按键或指针。相应地，厂商驱动提供的功能（触控板、体感、经由厂商驱动的震动），以及游戏按编号识别手柄型号，在接入端都不可用。这项功能不能拿来转发任意 USB 设备或远程输入键盘。摄像头共享排除用于人脸解锁的红外摄像头。

对方连续 15 秒不回应心跳消息（每 5 秒一次，连续三次没有回应）时，会话随即结束；接入的手柄会被移除，原先按住的按键也随之松开。每台电脑同时最多接受同一地址的两个、总共八个尚未完成握手的连接，并在 24 个会话位置中为本机发起的会话保留八个，因此一直不完成握手的连接无法堵住共享。流量只能走获准的 Thunderbolt 或 Tailscale 链路，并且必须遵守本机网络策略。没有合规路径时不会建立共享，也不会改走普通局域网或公网直连，更不会绕开 Tor。

## 触控副屏与原生手柄联动模式

把已配对的掌机或副屏笔记本同时当作触控副屏与原生游戏手柄使用时，在主机端执行 `locachy-extdisplay-send <主机> --peer <peer_id> --gamepad <hid-id>`（详见 [EXTDISPLAY.zh.md](EXTDISPLAY.zh.md)）。发送端会在副屏会话建立时自动通过 `locachy-periph` 挂载对端手柄，会话结束时自动卸载。

## 对齐多台摄像头的画面

用多个视角估算三维姿态或做动作捕捉时，应按**各摄像头记录的 UTC 采集时间**对齐，而不是按数据包到达的时间。每路接入的摄像头都有单独的时间信息文件 `/run/locachy/periph-cam-<slot>.meta`。协议记录帧序号、以纳秒计的 UTC 采集时间、以微秒计的时钟不确定度，还会注明时间是否取自曝光开始、采集端时钟是否已确认同步。按应用能容许的误差筛选画面；超出范围的帧应标记或丢弃。

如果需要更精确的对齐，可以在各采集电脑上用 `chrony` 校准时钟，并在录制前检查偏差及不确定度。时钟对齐不等于相机快门同步，也不保证画面之间的时间差小于一毫秒。若录完后还要重新对齐，请把采集时间和画面一起保存。

## 验证进度

- **Linux 自动化回归覆盖（`tools/test-interaction-regressions.sh`）：**
  - `periph-proto`：`locachy-periph-v1` 线帧封装、摄像头帧 UTC 时间元数据编解码、HID 报告长度计算、HID 字段策略（普通手柄可以通过；含关机键、鼠标按键与相对移动轴、键盘或多媒体类按键、鼠标集合下的按键、因重复用法被挤出手柄编码范围的按键、厂商按键或传感器集合的描述符都会被拒绝）与顶栏状态解析。
  - `periphd`：真实 TLS 1.3 双向认证端到端守护进程测试（权限检查、提供端拒绝不安全的描述符、HID 模拟 `hidraw` ↔ `uhid` 回环含无编号 `GET_REPORT` 报告 0 及超时返回 `EIO`、心跳中断后移除接入的手柄、摄像头模拟帧与原子 UTC 时间信息文件、`stop-all` 及撤销校验、所有请求位置被占满时控制请求排队等待而不空转，以及同一地址未认证连接的数量上限）。
  - `peers`、`panel-hits`、`bar-tablet`、`settings`：`hid`/`camera` 权限命令、顶栏共享标记布局与点击命中、设置行顺序与默认关闭、保存重载、SIGHUP、深链及会话管理面板。
  - `extdisplay-encode`、`extdisplay-sender`：H.264/HEVC 4 字节 Annex-B 编码→解码回环（含强制 IDR）以及 `locachy-extdisplay-send` TLS 1.2 PSK 端到端测试。
- **仍需实机验证：** 实体游戏手柄（哪些能通过 HID 字段策略，以及双向 HID 报告、触控板、陀螺仪与震动）、多台摄像头用于三维姿态估计或动作捕捉时的 UTC 时间对齐、真实 Thunderbolt 和 Tailscale 外设会话，以及真实 GPU 虚拟副屏推流到掌机接收端。
