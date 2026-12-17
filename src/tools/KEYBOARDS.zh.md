# 键盘布局

[English](KEYBOARDS.md)

在 **设置 → 输入和输出 → 键盘** 中，**系统默认键盘布局** 决定没有单独指定布局的键盘
如何输入。其下各设备的布局是独立覆盖。这些是实体键盘的按键布局，与可选的中文
输入法分开。

系统默认用 US、内置键盘用日文布局时：

1. 给内置键盘明确指定日文布局，例如 `jp106`。
2. 将 **系统默认键盘布局** 设为 `us`。
3. 未单独配置的键盘保留 **跟随系统**；以后新接的键盘也默认 US，除非已为它保存了
   自己的布局。

明确选择的布局即使恰好与当前系统默认相同，也保留为明确指定。只有 **Delete**
或选择 **跟随系统** 才清除设备覆盖。设备覆盖记录在 `/etc/locachy/keyboards.conf`，
系统默认记录在 `/etc/locachy/rc.conf` 的 `keymap`。

系统布局选择器先生成替换键位表，再应用。生成、配置写入或文件替换失败时，旧布局
保持生效。成功后重读直连输入和共享显示，不需要重新编译系统。labwc 在重载配置时
读取标准的 `environment` 文件：layout、model、variant 来自新键位表，不相关的环境
变量和用户明确配置的 XKB options 保留。`/etc/vconsole.conf` 同步系统默认，并保留
其他设置。

## 日文布局上的 Caps Lock

XKB 的 `jp` 在 Caps Lock 键上放 `Eisu_toggle`，Shift+该键才是 `Caps_Lock`。LOCachy
没有日文输入法，所以 `keytable` 给凡是 Caps Lock 键单按为 `Eisu_toggle` 的布局加上
xkeyboard-config 的标准选项 `caps:capslock`：该键单按和 Shift 同按都是 Caps Lock，与其他
布局及控制台键表一致（kbd 的 `jp106` 那里也是 `Caps_Lock`）。该选项写进键位表的
`options` 行，所以直连程序、锁屏、开机口令、顶栏和 labwc 编译的是同一个键表。labwc
的 `environment` 中，空的 `XKB_DEFAULT_OPTIONS` 或只有这个选项时视为来自键位表、随之
更新；其他值视为用户配置，保留不动。

该规则只在单按为 `Eisu_toggle` 时生效；选项里已重映射该键的布局（如
`ctrl:swapcaps`）保持自己的映射。以后若加入日文输入法、需要英数键，删除
`progs/keytable.c` 中的这条规则（`CAPS_OPTION`）即可：Shift+Caps Lock 仍是锁定，单按
恢复为 `Eisu_toggle`。

initramfs 中是键位表和设备覆盖的副本。开机磁盘口令只有在下次生成引导镜像后才使用
新选择；运行时修改布局不会自行生成或替换引导镜像。

共享显示上以窗口打开的设置不持有键盘（按键来自座席），因此从 sysfs
（`/sys/class/input/eventN/device`：有字母和 Enter 的设备，同一 id 只列一次）列出各键盘，
并通过与直连设置相同的 `keyboards.conf` 和重读流程设置它们；不打开 `/dev/input`
中的任何设备（`test-keyboard-devices.c`）。

`test-settings-monitors.c` 覆盖系统默认与设备覆盖的区分、US 默认加明确 JIS 和跟随
默认的 USB、选择确认与取消、生成/配置/替换失败的回滚，以及 labwc 用户选项保留。

## 锁定键与输入法

共享显示向 Rime 传送布局解析的原生 XKB keysym、标准 Shift/Control/Alt/Super 修饰状态
及释放事件；模式切换（`RAW` / `CN` / `EN`）与 Caps Lock 直通完全由宿主前端管理，不保留
Rime 内部的 `ascii_mode`。Num Lock 改变的是解析后的小键盘符号（`KP_1` 或
`KP_End`），不把它的修饰位误当作 Rime 模式切换。JIS 的 Shift+英数通过实际 XKB
Caps Lock 状态变化识别，不再假定其未按 Shift 时就是锁定键。
各键盘共享锁定状态。

直连键位表现在包含 Shift/Caps/AltGr/Num 的十六种组合。旧八态表仍可读取，但不能
提供从未记录的 Num 状态符号。正常 LOCachy 重建会重新生成这些表，不需要手工
装包或修改键盘配置。

`tools/test-input-delivery.sh` 在无头焦点客户端中验证共享显示上的 Rime 输入，
`tools/test-caps-ime.c` 通过 `keytable` 验证直连输入路径。

参考：[fcitx5-rime](https://github.com/fcitx/fcitx5-rime) 的 Rime 按键事件/修饰适配。

英文模式（`EN`，Rime 的 `easy_en`）默认关闭（`/etc/locachy/rc.conf` 中
`ime_english="0"`，可在 **设置 → 输入和输出 → 键盘 → 英文补全模式** 中单独开关）。
关闭时模式轮换会跳过 `EN`（`RAW` ↔ `CN`）；若关闭时正处于 `EN`，`locachy-bar` 重载后
立即退回直接输入。开启后（`ime_english="1"`，使用 `locachy-install --ime=en` 安装时也会
写入），英文模式按 fcitx5 键盘引擎的单词提示方式工作：字母组成
单词，显示其补全，初始不选中任何一项；Tab 与 Shift+Tab 在补全间移动（越过两端后
回到不选中）；BackSpace 编辑单词。其他任何键（空格、回车、Esc、主键盘或小键盘数字、
标点、方向键、Ctrl/Alt/Super 组合键）先按原样提交所输入的字母（或 Tab 移到的补全），
再输入该键本身。英文模式下数字从不选词；中文模式保留数字选词。切换模式或锁定
Caps 也会提交该单词。共享显示上的窗口（term、view）不再启动自己的 Rime：该显示上
所有窗口的输入法都是状态栏。`link/locachy-ime-deploy` 按当前已安装的方案
生成 `/var/lib/locachy/rime/default.custom.yaml`（选用首个已安装的中文方案，
有词表时再加入 `easy_en`），在同级私密暂存目录中调用 `rime_deployer` 编译，
通过原子交换替换 `/var/lib/locachy/rime/build` 并向 `locachy-bar` 发送
`SIGHUP`；编译失败时保留原有构建产物并报告错误。它在 `make.sh` 中执行，失败时
给出原因和重部署命令，但不让整个构建失败（输入法的问题不应挡住安装和更新）；也会在
实机宿主上由 pacman 钩子 `93-locachy-ime-deploy.hook` 在 Rime 数据、插件、
`librime` 或词表变动后自动触发。需要随时手动强制重部署并重载状态栏时，运行
`sudo locachy-pkg ime-deploy`（`sudo locachy-pkg rebuild --force` 也会把
`--force` 传入 `make.sh` 一并强制重部署）。`tools/test-ime-keys.c` 用 Rime
会话替身覆盖各模式；`test-ime.c` 与状态栏的 `test-bar-keyboard.c`（在
`test-input-delivery.sh` 中）使用真实 Rime；`tools/test-ime-deploy.py` 覆盖
方案过滤、原子失败保留与钩子触发。

## 谁读取键盘

进程 1 启动时关闭文本控制台自身的键盘处理（`K_OFF`），拿到屏幕后把控制台设为图形
模式（`KD_GRAPHICS`），与 logind、seatd 为图形会话所做的相同。按键只到达借到键盘的
程序和进程 1（它只看自己的快捷键）；控制台上不再排队任何字符，进程 1 启动的程序和
服务的标准输入是 `/dev/null`。

- **Ctrl+Alt+Del** 由进程 1 处理，并且先问：只要它看到这组键（直连程序、home、开机
  磁盘口令、直接输入模式下的共享显示），就在自己的屏幕上问“现在重启电脑吗？”，并写明
  重启要等哪个系统任务。按 Y 干净地重启；按 N 或 Esc 把屏幕原样还回去；其他键继续等，
  按住 Delete 也只算一次。锁屏时不响应这组键。输入法占用键盘时（CN/EN），按键只到
  状态栏，与以前一样。重启或关机已经在等系统任务时，再按一次 Ctrl+Alt+Del（新的一次
  按下，而不是按住 Delete）则立即重启，和那个屏幕上写的一样（`JOBS.zh.md`，“关机”一节）。
- **Caps Lock、Num Lock：一个状态**：控制台的处理关闭后，进程 1 为所有程序保存锁定
  状态，并把它显示在每个键盘的指示灯上（`EV_LED`，写法同 libinput），之后插入的键盘
  也一样；开机时所有锁定都是关闭的。指示灯只写不读：任何地方都不从指示灯读回锁定
  状态，因为指示灯由固件驱动的键盘（X230 的嵌入式控制器）未必如实报告写入的值
  （`EVIOCGLED`）。直连程序看到的锁定键它都看得到（借出的键盘是只读副本），并随键盘一起给出状态
  （`take LOCKS`、`keys LOCKS`）；程序从这个状态开始，而不是从某一个键盘的指示灯读取。
  共享显示上，状态栏在 CN/EN 模式下抓取键盘、进程 1 看不到按键，所以每次变化都经
  seat 的链路上报（`locks LOCKS`，转给进程 1）；它从随座位给出的状态开始，并通过虚拟
  键盘的修饰状态交给 labwc。labwc-locachy 的 `keyboard-locks.patch` 让新键盘带着座位
  的锁定状态加入，把宿主虚拟键盘的锁定状态当作座位的状态，会话停用时清空。进程 1 每次
  分配键盘时都重新显示自己的状态。全屏安装器同样设置指示灯。
- **状态栏**只读取进程 1 随座位借出的键盘，由 seat 转交。home 或其他直连程序到前台时，
  进程 1 撤销这些键盘（`EVIOCREVOKE`，同时解除抓取）；seat 在停用 labwc 的座位之前
  先撤销 labwc 的输入设备，与 seatd 相同。借来的键盘仍按它自己的布局输入：状态栏按
  键盘的 id 在 `keyboards.conf` 中查找。
- **输入队列溢出**（`SYN_DROPPED`）：丢弃该帧余下的事件，再从内核重新读取按键状态
  （`EVIOCGKEY`），丢失的松开不会让修饰键或按键一直按住，也不会打出字符。

`test-keyboard-devices.c` 覆盖指示灯、只读的借出键盘和 `SYN_DROPPED`；
`test-keyboard-locks.c` 覆盖进程 1、直连程序和共享显示之间的同一锁定状态（开机时两个
键盘不一致、抓取键盘的桌面上报、热插拔）；`test-bar-keyboard.c` 覆盖状态栏借到的键盘、
清空旧事件、撤销和它的锁定状态；`test-keytable.c` 覆盖
状态栏所读键盘的布局；`test-input-hotplug.c`
覆盖共享显示在前台时的热插拔。

## 按键与动作

程序不再对共用按键直接判断原始键值。`base/key-action.c` 把按键和修饰键映射成一个动作（`key_action`；列表里没有文字输入时用 `key_list_action`，此时 q 就是 Esc），程序只对动作作出反应。按键送到程序时的形式是：Ctrl 加字母送出控制码（Ctrl+Q 为 17，Ctrl+C 为 3，Ctrl+Shift+字母送出同一个码并带 Shift）；Ctrl 加数字为 `K_CTRL_0` 加数字；功能键为 `K_F1` 加 n；Alt 与 Super 加字母送出普通字母并带修饰键。`test-key-actions` 固定住这张表，`test-key-literals.py` 会在程序直接判断这些原始键时报错。

| 动作 | 按键 |
| --- | --- |
| 退出（有未保存内容时先问） | Ctrl+Q；窗口关闭与 Alt+F4 是同一个请求 |
| 取消最里层的菜单、对话框、输入框、搜索或选择；没有则回到上一级；顶层无动作 | Esc |
| 回首页：冻结当前程序并保留状态，不退出 | Super+Esc（Ctrl+Alt+Esc、Ctrl+Alt+Super 以及机型配置加上的键同样）|
| 帮助：本程序的按键 | F1 |
| 下一个、上一个焦点 | Tab、Shift+Tab |
| 复制、剪切、粘贴 | Ctrl+C、Ctrl+X、Ctrl+V（Ctrl+Insert、Shift+Insert）|
| 撤销、重做 | Ctrl+Z、Ctrl+Shift+Z |
| 全选；取消全选 | Ctrl+A；Ctrl+Shift+A（日志或窗格里，Ctrl+A 再 Ctrl+C 复制全部） |
| 查找；在文件中查找；下一个、上一个匹配 | Ctrl+F；Ctrl+Shift+F；F3、Shift+F3 |
| 新建、打开、保存、另存为 | Ctrl+N、Ctrl+O、Ctrl+S、Ctrl+Shift+S |
| 新建文件夹 | Ctrl+Shift+N |
| 新建标签、重新打开标签、关闭标签 | Ctrl+T、Ctrl+Shift+T、Ctrl+W |
| 下一个、上一个标签 | Ctrl+PgDn、Ctrl+PgUp（Ctrl+Tab、Ctrl+Shift+Tab）|
| 后退、前进、上一级 | Alt+Left、Alt+Right、Alt+Up |
| 重命名；刷新 | F2；F5 |
| 移到回收站；永久删除 | Delete；Shift+Delete |
| 属性 | Alt+Enter |
| 显示或隐藏文件 | Alt+. |
| 放大、缩小、实际大小 | Ctrl+=（即 Ctrl++）、Ctrl+-、Ctrl+0 |
| 右键菜单 | Shift+F10 或菜单键 |

有些键不能单独绑定：Ctrl+H、Ctrl+I、Ctrl+J、Ctrl+M 与 Ctrl+[ 分别就是 Backspace、Tab、Enter 和 Esc 的码。共用动作只用表中的键：复制是 Ctrl+C，不是字母 y（c、x、v、u 同样如此）。程序自己的单字母命令，在列表里用该动作英文词的首字母（R 启动、K 结束、L 日志）；在输入框里输入的字母就是文字。

每个程序自己的键（edit 用 Ctrl+Shift+[ 和 ] 折叠，view 用 Ctrl+G 跳到某页，files 用 Ctrl+Alt+C 复制路径，等等）都列在它的 F1 帮助里，位于所有程序共有的键之上。

输入框先于表处理自己的编辑键：Ctrl+W 删除光标前的一个词（输入框里没有标签可关），Ctrl+U 删到开头，Ctrl+K 删到末尾；Home、End 到开头、末尾（Ctrl+A 是全选）。

表中动作不适用的地方：终端把每个键交给它的 shell，回首页和关闭窗口除外；扩展屏会话连着时，每个键都交给 Mac，什么也不会让它离开（见 EXTDISPLAY.zh.md）；安装器在安装进行中不能退出（在步骤页上 Ctrl+Q 会先问，因为已做的选择会丢）；锁屏既不退出，也不回首页。
