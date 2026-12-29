# 显示器组合布局

[English](MONITORS.md)

设置把当前连接的整组显示器保存为 `/etc/locachy/monitor-profiles.conf` 中的一份布局。
每组分别保留分辨率、精确毫赫兹刷新率、缩放、相对位置、可选的有符号逻辑 X,Y 以及可选的
旋转方向（`transform=`）。笔记本单屏、笔记本加桌面显示器、只用外屏是独立档案。保存一组只替换这一组。

身份取内核提供的原始 EDID 字节的哈希，不自行解析 EDID。唯一的显示器可以换接口。
同组内 EDID 完全相同的显示器用接口名区分；没有 EDID 时就用接口名。因此无法可靠识别
交换接口的两台完全不可区分的显示器。设置、控制器和直连 KMS 都通过相同的宿主 sysfs
路径发现身份。

旧的 `monitors.conf` 保持原样，作为只读的兼容 fallback。没有匹配档案时只在内存中使用
它，不覆盖其他已保存组合。设置会显示正在用已保存组合还是 fallback。记住的一整组
稍后连接齐全时会选回完整布局。控制器在输出增加、移除、稍后启用或公布的模式变化时
重新选择，不做空闲轮询；配置文件变化时也会重新选择。

档案记录由 `profile=HASH` 开始，每块屏一行，以制表符分开的
`IDENTITY CONNECTOR PLACE,WIDTHxHEIGHT@MILLIHZ,SCALE[,X,Y][,transform=T]`，以 `end` 结束。
重写有大小上限，在原文件旁写临时文件，刷新、同步后重命名。这些是本机配置，不放入源码。
旧的不带 `@MILLIHZ` 的模式仍可读，不强制选择最高刷新率。旧值 `preferred` 表示自动：
优先保留仍在公布列表里的当前时序，否则才用首选模式。设置从 DRM 取得可用时序，
分辨率行同时显示每个公布模式的 Hz，不生成自定义 modeline，也不估算带宽。例如
`1920x1080@59940` 表示 59.940 Hz。直连 KMS 的时序被拒绝时，先重试原来正在使用的
公布时序，再尝试像素时钟需求更低的公布时序；记录这个临时 fallback，不修改保存的目标。

如果带有 `transform=T`，`T` 可以是 `normal`、`90`、`180` 或 `270`，对应 `wl_output` 的
旋转变换（画面按该角度逆时针旋转，与 `wlr-randr` 和 `kanshi` 的命名一致：`270` 为
顺时针 90°，`180` 为上下颠倒，`90` 为逆时针 90°）。省略 `transform=` 时，输出优先采用
方向服务写入的运行时自动旋转角度（`/run/locachy/monitor-runtime`，重启后清空），否则
跟随内核 DRM 接口的 `panel orientation` 属性（侧装的竖屏面板会自动扶正，正常或未报告
方向的面板使用 `normal`）。如果某块侧装面板未被内核自动识别，可以通过标准的内核命令行参数
`video=CONNECTOR:panel_orientation=left_side_up|right_side_up|upside_down|normal`
声明（可在“系统 → 启动 → 内核选项”中设置），让内核、直连 KMS 和共享桌面采用一致的默认方向。
实时安装器的首页也提供**屏幕旋转**项（命令行对应 `locachy-install
--screen-rotation CONNECTOR=normal|90|180|270`）：切换后会通过
`/etc/locachy/monitor-profiles.conf` 立即旋转安装界面、终端与救援界面，并在安装时写入目标系统——
内屏以 `video=CONNECTOR:panel_orientation=...` 合并写入 `boot_cmdline`（保留所选机型配置里的其他内核参数，
若机型配置已声明相同方向则不额外覆盖，保证早期 LUKS 解锁页也是正向且平板模式 `auto_rotate` 保持自由）；
外接显示器则保存到目标系统的 `/etc/locachy/monitor-profiles.conf`（纯命令行且无实时 EDID 档案时回退写入 `monitors.conf`）。

在“设置 → 输入与输出 → 显示与显示器”中，每块已连接的屏幕都能设置分辨率、缩放比例和
旋转方向。关于各屏幕的缩放比例如何影响 X11 窗口，见
[X11 应用缩放](../XWAYLAND.zh.md#x11-应用缩放)。
“旋转方向”依次切换“自动”（省略 `transform=`，并显示由 `monitor_transform()`
解析出的当前实际方向，包括生效中的自动旋转或内核面板方向）、“不旋转”（`normal`）、
“顺时针 90°”（`270`）、“上下颠倒”（`180`）和“逆时针 90°”（`90`）。显式选定某个角度后，
即使开启了自动旋转，屏幕也会固定在所选方向；自动旋转策略（`auto_rotate`）见
`TABLET.zh.md`。排列预览在 90° 和 270° 旋转下会互换逻辑宽高；每当实际生效的旋转角度
发生变化时，显示控制器（`labwc-control`）会向触控手势守护进程（`gestures`）发送
`SIGHUP`，让触控坐标随之更新。

旋转后的屏幕上，触摸和触控笔的位置跟随画面：直连程序和共享桌面按同一个旋转换算；
`gestures` 启动 `lisgd` 时用 `-o` 给出内屏的旋转方向，用 `-w`/`-h` 给出它当前模式的
尺寸（取自 `locachy-config monitor panel`，输出格式为 `T W H`）。给出尺寸后，`lisgd`
不再去问第一个 `wl_output` 的尺寸和方向，否则那个方向会覆盖 `-o`。

控制器先测试整份配置，再应用。测试或提交被拒绝时保留当前合成器布局、记录拒绝，
不重复发送同一个失败目标。拓扑变化使待提交测试失效并重新选择。已保存模式不在当前
公布列表时会提示，并保留当前可用模式，不把保存的期望悄悄改成另一刷新率。

`tools/test-monitor-profiles.sh NEW_ABSOLUTE_DIRECTORY` 检查独立组合、fallback 保留、
身份和接口变化、相同身份、原子保存失败、精确毫赫兹往返、晚启用事件以及控制器事务失败和
取消。档案测试还会跑 ASan 和 UBSan。
