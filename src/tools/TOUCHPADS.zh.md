# 触摸板

[English](TOUCHPADS.md)

## 触摸板点击

**设置 → 输入和输出 → 鼠标和触摸板 → 触摸板点击**决定触摸板在什么情况下点击，保存为 `/etc/locachy/rc.conf` 中的 `touchpad_clicks`：

| 取值 | rc.conf | 轻触 | 按压表面 | 独立按键 |
| --- | --- | --- | --- | --- |
| 轻触和按压（默认） | 不设置 | 点击 | 点击 | 点击 |
| 仅按压 | `press` | 无 | 点击 | 点击 |
| 仅指点 | `pointing` | 无 | 无 | 点击 |

独立按键指 TrackPoint 的按键，或触摸板自带的按键，例如松下 CF-SV、CF-FV 圆形触摸板下方的按键。

### 实现方式

直连程序和共享显示都经过 libinput，配置方式相同：

- **轻触点击**对应 libinput 的 tapping 设置。`base/pointer.c` 在配置设备时读取 `touchpad_clicks`，关闭轻触时同时显式关闭轻触拖拽（tap-and-drag）与拖拽锁定（drag-lock）。共享显示方面，settings 在 labwc `rc.xml` 的 `<libinput><device category="touchpad">` 配置中写入 `<tap>yes</tap>` 或 `<tap>no</tap>`（关闭轻触时同时写入 `<tapAndDrag>no</tapAndDrag>` 和 `<dragLock>no</dragLock>`）。labwc 只给每个设备匹配最合适的一个配置，因此 `pointerSpeed` 和 `naturalScroll` 在 `<device>` 和 `<device category="touchpad">` 中各写一份。
- **仅指点：按压。** clickpad（内核 `INPUT_PROP_BUTTONPAD`）表面下有按压微动，libinput 没有关闭它的设置。点击方式 `none` 只去掉软件按键区，之后按压任何位置都是左键。labwc 手册说 `none` 不产生按键事件，但 libinput 1.32 实际并非如此。因此，settings 为每个现有的 clickpad 在 libinput 本地 quirks 文件 `/etc/libinput/local-overrides.quirks` 中写一节 `AttrEventCode=-BTN_LEFT;-BTN_RIGHT;-BTN_MIDDLE`。libinput quirks 不能按输入属性匹配，所以这一节按 udev 类型、总线、厂商、产品和名称匹配该设备。当 `touchpad_clicks="pointing"` 时，`locachy-seat` 会在 `udevadm settle` 后再次运行 `settings --apply`，避免晚探测的 clickpad 漏写 quirk。libinput 打开设备时会去掉这些事件码，触摸板仍可指点、滚动和使用手势。
- **仅指点：点击方式。** settings 同时为 labwc 写入 `<clickMethod>none</clickMethod>`，`pointer.c` 也设置相同的方式，因为既然没有点击，软件按键区就没有用处。去掉后，从底部区域开始的手指可以立即指点。高度 50 mm 及以上的触摸板上，libinput 的拇指检测仍会暂时忽略在那里缓慢移动的手指。
- **独立按键照常工作。** TrackPoint 的按键属于 TrackPoint 自己的输入设备。即使硬件上接在触摸板上（Synaptics pass-through、RMI4 F03、Elantech），内核也会把它们转到 TrackPoint 设备。自带按键的触摸板有 `BTN_LEFT` 和 `BTN_RIGHT`，不是 clickpad，不会匹配任何一节，只有轻触点击被关闭。
- **例外：顶部软件按键。** ThinkPad *40 系列（`INPUT_PROP_TOPBUTTONPAD`）没有实体 TrackPoint 按键，它的 TrackPoint 按键是 clickpad 表面的一部分，选“仅指点”后这些按键也不再点击。
- **硬件限制：伪装为普通鼠标的 HID 触摸板。** 部分微型笔记本的触摸板只向内核上报标准 USB HID 鼠标（libinput 识别为无轻触能力的鼠标而非触摸板），单指/双指轻触由控制器固件直接转成 `BTN_LEFT` 与实体左键同节点上报，libinput 触摸板规则无法接管；未检测到标准触摸板时，设置页会给出相应提示。若机型配置声明了可选的设备固件包，`touchpad_clicks="pointing"` 可配合 `firmware`（「机型固件」/ Machine Firmware 标签页，见 [MACHINE-FIRMWARE.zh.md](MACHINE-FIRMWARE.zh.md)）中对应的固件变体使用——刷写始终需要用户明确确认，绝不自动执行。

只要保持“仅指点”，这些 quirks 节就会保留，包括以前见过的 clickpad 的节。`settings --apply` 在开机和唤醒后运行，那时触摸板驱动可能还没完成识别，如果那时删除就会丢失这些节。第一次接入的 clickpad 会在下一次 `settings --apply` 或打开 settings 时得到自己的节。改选其他取值会删除所有这些节，文件其余部分（包括触摸板绕边滚动的那一节）保持不变。

libinput 无法解析的 quirks 文件会让所有 quirks 失效，包括 libinput 自带的。因此，设备名中解析器不能原样接受的字符，settings 都写成 `*`。

### 生效时间

- **直连程序：**下次取得指针时（回 home 后）生效。每个新的 libinput 上下文都会重新读取 rc.conf 和 quirks。
- **共享显示：**轻触和点击方式立即生效，因为 settings 会写 labwc 的 `rc.xml` 副本，labwc 收到 `SIGHUP` 后重新配置设备。libinput 每个上下文只读取一次 quirks，所以按压的去掉或恢复要到共享显示下次启动时才生效。

该行的提示会说明刚才的改动属于哪种情况。

## 触摸板滚动

**设置 → 输入和输出 → 鼠标和触摸板 → 触摸板滚动**决定触摸板的滚动方式，保存为 `/etc/locachy/rc.conf` 中的 `touchpad_scroll`（默认 `"auto"`）：

| 取值 | rc.conf | 行为 |
| --- | --- | --- |
| 自动（默认） | `auto` | 使用 libinput 对各设备的默认方式：标准矩形触摸板为双指滚动，仅对硬件 quirk 标记的圆形触摸板启用外圈绕边滚动 |
| 双指 | `twofinger` | 所有触摸板使用双指滚动（`LIBINPUT_CONFIG_SCROLL_2FG`） |
| 边缘 | `edge` | 所有触摸板使用标准线性右/下边缘滚动（`LIBINPUT_CONFIG_SCROLL_EDGE`）；不会把触摸板当作圆形 |
| 绕边（圆形） | `circular` | 通过 libinput 本地 quirks 对所有触摸板强制启用外圈绕边滚动（`ModelCircularTouchpad=1`） |
| 关闭 | `none` | 禁用触摸板滚动（`LIBINPUT_CONFIG_SCROLL_NO_SCROLL`） |

为兼容旧版 `rc.conf`，在未设置 `touchpad_scroll` 时，旧键 `touchpad_circular="1"` 按 `circular` 处理，`touchpad_circular="0"` 按 `twofinger` 处理。

### 绕边滚动参数

`/etc/locachy/rc.conf` 中有两个仅作用于绕边滚动的可选参数，通过 `/etc/libinput/local-overrides.quirks` 传入 libinput：

- `touchpad_circular_width`：外圈滚动环的无量纲坐标范围参数（默认 `25`，范围 `1`–`50`，对应 `AttrCircularScrollRingWidth`），不是按物理毫米校准的距离。
- `touchpad_circular_dwell`：触发绕边滚动前的停留时间，单位毫秒（默认 `300`，范围 `0`–`2000`，对应 `AttrCircularScrollDwell`）。

### 实现方式

- `base/pointer.c` 读取 `touchpad_scroll`（未设置时回退到旧键 `touchpad_circular`），在 `twofinger`、`edge` 和 `none` 下对触摸板调用 `libinput_device_config_scroll_set_method()`；在 `auto` 和 `circular` 下保留 libinput 自身默认方式（或绕边 quirk）。
- 共享显示方面，settings 在 `<libinput><device category="touchpad">` 中写入 `<scrollMethod>`（`twofinger`、`edge`、`none`，或在 `auto` 与 `circular` 时省略该行），并在 `/etc/libinput/local-overrides.quirks` 中维护 `ModelCircularTouchpad` 与绕边滚动参数节。

## 中键滚动

**设置 → 输入和输出 → 鼠标和触摸板 → 中键滚动**控制非触摸板指点设备（鼠标、指点杆）按住中键移动时的滚动行为，保存为 `/etc/locachy/rc.conf` 中的 `middle_button_scroll`（默认 `"auto"`）：

| 取值 | rc.conf | 行为 |
| --- | --- | --- |
| 自动（默认） | `auto` | 使用 libinput 对各设备的默认设置（TrackPoint 等指点杆默认开启，普通鼠标默认关闭） |
| 开启 | `on` | 在支持按键滚动的非触摸板指点设备上启用 `LIBINPUT_CONFIG_SCROLL_ON_BUTTON_DOWN`，滚动键为 `BTN_MIDDLE`（274） |
| 关闭 | `off` | 在非触摸板指点设备上禁用按键滚动（`LIBINPUT_CONFIG_SCROLL_NO_SCROLL`） |

对于被 libinput 识别为普通鼠标而非指点杆的内置指点设备，机型配置（`machines/*.conf`）可以声明 `middle_button_scroll="on"`；在 `/etc/locachy/rc.conf` 或设置界面中修改会覆盖机型配置。

### 实现方式

- `base/pointer.c` 读取 `middle_button_scroll`，对支持 `LIBINPUT_CONFIG_SCROLL_ON_BUTTON_DOWN` 的非触摸板设备设置 `LIBINPUT_CONFIG_SCROLL_ON_BUTTON_DOWN` 加 `BTN_MIDDLE`（`on`）或 `LIBINPUT_CONFIG_SCROLL_NO_SCROLL`（`off`）。
- 共享显示方面，settings 在 labwc `rc.xml` 默认的 `<libinput><device>` 配置中写入 `<scrollMethod>onbutton</scrollMethod>` 和 `<scrollButton>274</scrollButton>`（`on`）、`<scrollMethod>none</scrollMethod>`（`off`），或在 `auto` 时省略这两行。改动在 labwc 收到 `SIGHUP` 后立即生效，在直连程序中于下次取得指针时生效。

## 测试

- `tools/test-settings-monitors.c` 检查 rc.conf 键、两个 `<device>` 对应的 labwc 配置行和 quirks 节：只为 clickpad 写入、保留和删除。
- `tools/test-touchpad-clicks.sh` 不需要设备和 root，通过 `pointer.c` 运行真实的 libinput。在用户和挂载命名空间中，tmpfs 提供 clickpad、TrackPoint、双键触摸板和鼠标的 udev 与 sysfs 信息，evdev 事件通过管道送入，验证触摸板点击模式、触摸板滚动方式（`edge`、`twofinger`、`none`）以及鼠标与 TrackPoint 的中键滚动。

两者都在 `tools/test-interaction-regressions.sh` 中运行。
