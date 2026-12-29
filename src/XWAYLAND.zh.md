# Xwayland

显示模块使用 labwc 内置的 Xwayland。全系统共用一个 labwc 和一个 X 服务，不会为
每个应用另起合成器或 X 服务。`xorg-xwayland` 和 `xorg-xhost` 属于显示模块的软件包。
支持 Wayland 的程序继续使用 Wayland。

## 会话

`/etc/locachy/labwc/rc.xml` 设置
`<core><xwaylandPersistence>yes</xwaylandPersistence></core>`（labwc-config(5)）：
Xwayland 随共享显示启动，并在共享显示运行期间一直运行。labwc 每次启动 Xwayland
时都会运行 `/etc/locachy/labwc/xinitrc`（labwc-config(5)），此时 `DISPLAY` 为 labwc
实际选择的显示编号（不假定为 `:0`）。该脚本：

1. 把该显示的文件系统套接字设为所有人可连接（0777），与 X 服务自己创建的套接字一致。
   wlroots 按 labwc 的 umask 创建它（0755），只有 root 能连接；容器和宿主程序各有
   自己的网络命名空间，只能使用这个套接字，用不到抽象套接字；
2. 用 `xhost +si:localuser:USER`（xhost(1)）把应用用户（UID 1000）加入 Xwayland 的
   访问控制列表。Xwayland 本身只接纳运行它的用户，即 root。不添加任何主机或网络条目，
   也从不关闭访问控制：决定谁能连接的是这张列表，而不是套接字权限；
3. 然后把显示编号写入仅 root 可读的运行时文件 `/run/user/0/locachy-x11-display`。
   文件为空表示 X11 不可用，Wayland 不受影响。

访问控制列表属于正在运行的 X 服务。常驻设置让它在整个会话中保持；如果 Xwayland
仍然退出（崩溃），labwc 会在同一显示编号上重新启动它，并再次运行 xinitrc。

实测过的其他做法（Xwayland 24.1.14，labwc 0.20.2）：

- labwc 的默认方式是按需启动的 Xwayland：第一个 X11 客户端连接时启动，最后一个
  客户端离开 10 秒后退出。触发启动的那个客户端会被拒绝，无论是首次启动、空闲退出后
  还是崩溃后都一样：它在 xinitrc 加入用户之前就已连接。之后的客户端可以连接。
- `/etc/X0.hosts`（Xserver(1)）会被读取：`local:` 一行会出现在列表中，但 UID 1000
  仍被拒绝。`si:localuser:USER` 一行根本不会进入列表（服务器解释地址的值是
  “类型 NUL 值”，见 os/access.c 的 siCheckAddr，一行文本无法包含 NUL）。此外该文件
  对应固定的显示编号，而 labwc 自己选择编号。

`locachy-seat` 启动 labwc 时不带 `DISPLAY` 和 `XAUTHORITY`，在每个会话开始和结束时
删除该记录文件，并在记录出现后向进程 1 发送 `display-ready`（仅在已安装 Xwayland
时等待；10 秒超时后不带 X11 继续并记录日志）。进程 1 在收到这条消息
之前不在共享显示上启动任何程序，因此随显示一起启动的第一个程序（`x11="1"`）也能拿到
X11：显示的 socket 比 X11 先出现。Xwayland 是 labwc
的子进程，位于共享显示的控制组，不在任何应用的控制组中。

## 容器

`locachy-app` 读取并验证记录（`:N`），不把其内容当作 shell 代码执行。要求 X11 的程序
在没有 X11 时不会启动（没有记录、记录为空，或 Xwayland 正在重启而该显示的套接字不存在）：
它给出原因后退出，程序本身一点也不运行，因此不会保存任何在缺少显示时得到的东西。只有配置中写了
`x11="1"` 的程序才得到 X11（原因见下面的安全边界）；其他程序只用 Wayland，没有
`DISPLAY`，也没有 X11 套接字。这样的容器收到 `DISPLAY`，并在自己私有的
`/tmp/.X11-unix` 中只读绑定这个显示的套接字；不接收宿主 `/tmp` 的其他内容、其他显示、
TCP 访问或 `XAUTHORITY`。写了 `x11="1"` 的宿主程序（`host="1"`）收到相同的
`DISPLAY`。这样的程序还会得到 `GDK_BACKEND=x11`，让它的 GTK 对话框以及它向 GTK
询问的缩放与它的窗口一样属于 X11。由系统缩放时，labwc 按屏幕的比例缩放 X11 窗口，
而 Wayland 上的 GTK 报告的正是这个比例（向上取整）。在 1.5 倍缩放下实测：fre:ac（smooth 调用
`gdk_screen_get_monitor_scale_factor`）先把自己的 X11 窗口画大两倍，再被 labwc
放大，总共大了三倍，控件互相重叠；设置 `GDK_BACKEND=x11` 后大小正常，它的 GTK
文件对话框作为 X11 窗口打开。应用仍各自拥有受管理的进程树以及冻结、关闭控制。

## X11 应用缩放

在“设置 → 输入与输出 → 显示与显示器 → X11 应用缩放”中，可以选择由谁缩放 X11 窗口。
选项保存在 `/etc/locachy/rc.conf` 的 `xwayland_scaling` 中：

- **由系统缩放**（`xwayland_scaling="system"`，默认）：labwc 按窗口所在屏幕的比例缩放。
  老应用在高分屏上也能放大，但把已经画好的窗口放大，画面可能变模糊。
- **由应用自行缩放**（`xwayland_scaling="native"`）：所有 X11 应用共用一个比例，取正在
  使用的屏幕中最大的缩放比例，最低为 1 倍。能按 DPI 调整大小的应用在比例最大的屏幕上
  可以逐像素显示；在比例较小的屏幕上，labwc 会把窗口缩小。有些老应用不理会 DPI，用这项
  时可能比由系统缩放时更小。

由应用自行缩放时，如果没有其他程序负责管理 XSettings，labwc 会让 X 资源中的 `Xft.dpi`
和通过 `_XSETTINGS_S0` 向应用提供的 `Xft/DPI` 都随这个比例变化。设置界面更新 labwc 的
XML 配置后，会发送 `SIGHUP` 让它立即读取新设置，无须重启 Xwayland。只在启动时读取 DPI
的应用可能要关掉再打开。Wayland 应用不受影响。

## 安全边界

连接同一个 X 服务的 X11 客户端**彼此之间没有隔离**：能连接的客户端“可以完全支配
屏幕”（Xserver(1)），包括其他 X11 窗口、它们的输入以及 X11 选区，而这些是受限的
Wayland 客户端无法触及的。容器的文件系统隔离不会改变这一点。支持 Wayland 的程序应
使用 Wayland；受限的 Wayland 套接字 `locachy-0` 保持不变。

## 剪贴板

宿主剪贴板（`clipboard`）会立即读取每个新选区，并以自己的名义重新提供。Xwayland 的
选区桥接（wlroots 的 xwm）把 X11 复制转换为 Wayland 选区，并为宿主剪贴板提供的内容
接管 X11 选区。实测结果：

- 容器中的 X11 复制会进入宿主剪贴板，其他 X11 客户端可以粘贴；之后该容器不再拥有
  这个选区；
- 用 `locachy-app freeze` 冻结（此时它无法应答）或关闭后，容器复制的内容仍留在宿主
  剪贴板中，X11 客户端可以粘贴；
- 宿主剪贴板仍在读取一个慢速 X11 复制时发起的 `locachy-app freeze` 会先等待传输完成
  （它的同步步骤），再冻结。

**冻结窗口。** labwc-locachy 在 `clipboard freeze` 捕获内容到写入冻结之间按控制组拦截
写入，会拒绝正被冻结的控制组的 Wayland 复制（`tools/test-clipboard-guard.sh`）。
它看不到 X11 复制：xwm 通过它自己的 X 连接转发 X11 复制（剪贴板用不带 Wayland 客户端
的 `wlr_seat_request_set_selection`，主选区直接用 `wlr_seat_set_primary_selection`）。
这个窗口由宿主剪贴板自己兜住，用的就是它本来就保存的那份内容：每次同步后，它都保留
当时各选区的内容（只是对已保存数据的引用，10 秒后释放）；写入冻结后，`clipboard freeze`
立即请它恢复捕获时的那次同步。此后发生变化的选区，或传输被冻结截断的选区，都换回保留的
内容并重新提供。测试中把这个窗口保持打开后实测：

- 容器在窗口内做的 X11 复制（剪贴板当时显示的是它）让位于捕获时的宿主内容，X11 粘贴
  得到的也是这份内容；
- 冻结截断了这样一次复制的传输时，剪贴板仍是捕获时的宿主内容，X11 粘贴也一样；恢复后，
  容器的下一次 X11 复制能被正常接收。

窗口内的任何复制都会让位，包括其他程序的复制。这个窗口从一次冻结的捕获持续到写入冻结。

## 验证

不需要显示服务：

```sh
python3 -B tools/test-xwayland.py
```

在已构建、安装显示模块并创建应用用户的系统上，以 root 运行：

```sh
bash tools/test-xwayland.sh
```

它从本源码树构建 `locachy-seat` 和 `clipboard`，使用本源码树的 labwc 配置，用替身
进程 1、无头 labwc 和直接使用 XCB 的客户端运行，处于独立的挂载和进程编号空间中。
