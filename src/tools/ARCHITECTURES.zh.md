# 处理器架构

[English](ARCHITECTURES.md)

LOCachy 可以运行在 x86-64 和 64 位 ARM（`aarch64`，下文称 ARM64）上。两者用同一份源码构建，进程 1、程序、设置和更新方式都相同。架构决定软件包、启动和构建工具的哪些行为，都写在同一张表里：`link/locachy_sys.py` 的 `ARCH_TABLE`。

## 当前状态

下面是在 ARM64 上检查过的内容（2026 年 12 月 24 日）。真机上目前只启动过安装介质，机器是联想 IdeaPad Duet Chromebook，从 Ventoy U 盘启动：介质选中了这块主板的专用内核，屏幕上出现了全屏安装器；用 `linux-aarch64`，屏幕一直是黑的。真机上还没有安装过。其余各项都是在模拟的 ARM64 虚拟机里检查的：QEMU 的 `virt` 机器类型，UEFI 启动，Cortex-A53 CPU，1200x1920 屏幕。

- 安装介质可以作为 U 盘启动，也可以作为镜像文件放在 Ventoy U 盘上启动，U-Boot 和 EDK2 两种 UEFI 固件都行。用十块主板的名字试过，每次选的内核都对。介质里有六个专用内核，其中五个能进入临时系统；PinePhone Pro 的那个没有模拟器磁盘的驱动，进不去。
- 用只带 `linux-aarch64` 的介质安装到整块加密的磁盘上，选机型配置 `lenovo-duet-krane`，内存 4 GB，可以走完全程。从安装器菜单进入的救援模式能解锁这块磁盘，并以只读方式挂载。
- 改用这块主板的专用内核 `linux-board` 安装，也能走完全程，装好的系统用它启动。更新能把它换成新版本，并保留之前能启动的那个启动镜像。这个内核没有模拟器屏幕的驱动，所以看不到画面。
- 装好的系统通过 UEFI 从磁盘启动，并询问磁盘口令。主页、终端、网络、设置、图形桌面和锁屏都正常，从主页重启和关机也正常。

这台虚拟机没有 3D 图形加速，这时 Mesa 用 CPU 多线程绘制桌面，顶栏可能缺掉几块；在 `/etc/locachy/labwc/environment` 里加上 `LP_NUM_THREADS=0` 就不会缺。

还没有检查：用平板自己的 GPU 显示图形、睡眠、声音、触摸、蓝牙、摄像头、充电，以及平板上的 TPM。

## 有哪些不同

| | x86-64 | ARM64 |
|---|---|---|
| 软件包的 CPU 级别 | `x86-64`、`x86-64-v2`、`x86-64-v3`、`x86-64-v4` | `aarch64` |
| 最低要求的 CPU | 任何 x86-64 | ARMv8-A |
| 软件包来源 | CachyOS、ALHP、Arch Linux | Arch Linux ARM |
| 软件源分区 | `core`、`extra`、`multilib` | `core`、`extra`、`alarm`、`aur` |
| 用来验证签名的密钥环 | `archlinux`、`cachyos`、`alhp` | `archlinuxarm` |
| 镜像排序保留哪些镜像 | 只保留 HTTPS | HTTPS 和普通 HTTP |
| 内核包（`boot_kernel` 没有另外指定时） | `linux-cachyos-bore` | `linux-aarch64` |
| 主板专用内核 | 无 | `linux-board`，有这种内核的主板才有 |
| ESP 上的后备启动文件 | `EFI/BOOT/BOOTX64.EFI` | `EFI/BOOT/BOOTAA64.EFI` |
| 启动镜像里的 CPU 微码 | Intel 和 AMD 的 | 无 |
| 启动镜像里的设备树 | 无 | 需要它的机器才有 |
| 安装介质的启动方式 | UEFI（安全启动开着也行）和 BIOS | UEFI，需要关闭安全启动 |
| 运行虚拟机的程序 | `qemu-system-x86_64`，机器类型 `q35` | `qemu-system-aarch64`，机器类型 `virt` |

### CPU 级别与软件源

CPU 级别表示软件包可以用到多新的指令。安装器默认选本机 C 库报告支持的最高级别，也可以另选。各级别按下面的顺序使用软件源：

| 级别 | 软件源 |
|---|---|
| `x86-64` | `[cachyos]`、Arch |
| `x86-64-v2` | ALHP v2、`[cachyos]`、Arch |
| `x86-64-v3` | CachyOS v3、ALHP v3 和 v2、`[cachyos]`、Arch |
| `x86-64-v4` | CachyOS v4 和 v3（Zen 4 和 Zen 5 上先用它的 `znver4` 构建）、ALHP v4、v3 和 v2、`[cachyos]`、Arch |
| `aarch64` | Arch Linux ARM |

同一个软件包，哪个软件源的版本新就用哪个（见 [UPDATES.zh.md](UPDATES.zh.md) 的“软件源分层”）。ARM64 只有一个级别：这里没有哪个软件源专门为较新的 ARM CPU 重新构建软件包。

系统自己编译的东西（LOCachy 的程序、本地包和 AUR 包）按安装器识别出的 CPU 型号构建。如果 gcc 能为这颗 CPU 生成代码，却叫不出它的型号，就记为 `native`。

在“设置 → 软件与更新 → 软件源”里可以开关各个分区。对应的 `rc.conf` 键，x86-64 上是 `repo_extra` 和 `repo_multilib`，ARM64 上是 `repo_extra`、`repo_alarm` 和 `repo_aur`。

### 信任谁的密钥

x86-64 上，Arch 的密钥来自软件包 `archlinux-keyring`，CachyOS 的来自 `cachyos-keyring`。ALHP 的密钥环从 ALHP 下载，并与源码中写定的校验和核对，从 `x86-64-v2` 起使用。ARM64 上四个分区都属于 Arch Linux ARM，其中的软件包只用 `archlinuxarm-keyring` 里的密钥验证。

### ARM64 上不提供的功能

- **游戏会话**（[GAMING.zh.md](GAMING.zh.md)）。Steam 和它需要的 32 位库来自 Arch 的 `multilib`，而 `multilib` 只有 x86-64 版。
- **维护用 Windows**（[WINMAINT.zh.md](WINMAINT.zh.md)）。它安装的是 x64 版 Windows 和 x64 驱动。
- **刷脸解锁**。howdy、它用的 dlib 和红外补光灯工具，在 AUR 里的配方都只适用于 x86-64。
- **32 位程序**。没有 `multilib` 分区。
- **安装介质的安全启动**。x86-64 安装介质用的那套带签名的启动文件（[EFI.zh.md](EFI.zh.md)）只有 x86-64 版。

前三项在 ARM64 的设置里不会出现，`make-root.sh` 和 `locachy-install` 也会拒绝它们。`link/modules.json` 里的 `"arch"` 写明某个可选组件适用于哪些架构；没有写的组件在所有架构上都提供。至于这类组件的每个软件包有没有 ARM64 版，取决于 Arch Linux ARM 和 AUR 配方。

## 经 HTTP 下载、没有签名的软件包数据库

软件包数据库是软件源的清单，列出有哪些软件包、各是什么版本。Arch Linux ARM 发布的数据库没有签名，它的大多数镜像也只提供普通 HTTP。在 ARM64 上，这两点 LOCachy 都接受。（Arch 自己的数据库同样没有签名，但 x86-64 上只保留 HTTPS 镜像。）软件包本身则不同：pacman 的设置是 `SigLevel = Required DatabaseOptional`，每个软件包都必须带有 `archlinuxarm` 密钥环认可的有效签名，否则不会安装。

因此，控制了镜像或中途网络的人，没法让你装上他自己做的软件包，但仍然可以：

- 提供旧的数据库，让更新（包括安全修复）不出现，或者让还没装过的软件包以旧版本提供，而那个旧版本确实是 Arch Linux ARM 签过名的；
- 看到这台机器下载了哪些软件包。

## ARM64 机器需要具备什么

- 64 位 ARM CPU，ARMv8-A 或更新。
- UEFI 固件，能从 EFI 系统分区启动 `EFI/BOOT/BOOTAA64.EFI` 或 UEFI 启动项。LOCachy 没有引导加载程序，也没有别的启动方式。
- 支持这台机器的内核包。“设置 → 系统 → 启动 → 启动内核”列出已启用的软件源中带有对应 headers 包、并且能与当前内核并存的内核。Arch Linux ARM 的各个内核互相冲突，所以在 ARM64 上只列出当前这一个，以及主板专用内核（见[下文](#主板专用内核)）。内核包里必须恰好有一个内核映像，而且它必须是 EFI 程序：要么是和模块放在一起的 `vmlinuz`，要么是 `/boot` 里的 `Image`、`vmlinuz` 或压缩过的 `Image.gz`。
- 供内核使用的硬件描述：由固件提供（ACPI 或设备树），或者使用启动镜像里的设备树。

## 主板专用内核

软件源里的内核不一定能启动每一块主板，也不一定能让它的所有设备工作。别的发行版可能专门为这块主板做了内核。在由设备树描述的主板上，LOCachy 可以把它作为软件包 `linux-board` 使用。它来自 postmarketOS（现名 Nura），哪个内核适合哪块主板，由那边的软件源自己说明，LOCachy 不另外维护清单。地址是 `rc.conf` 里的 `board_kernel_repo`，也可以在“设置 → 软件与更新 → 软件源 → 主板内核来源”里修改。

### 它怎样来到这台机器

`link/locachy_board.py` 下载那个软件源带签名的索引，按设备树的 `compatible` 字符串在里面找到这块主板，下载内核，并做成一个 pacman 软件包：只有内核映像、模块和设备树，不含任何脚本。这个软件包放在本机一个单独的软件源里，也就是 `pacman.conf` 里的 `[board]`（`/var/cache/locachy-pkgs/board`）。别的软件包不会从这里来，`linux-board` 也不会从别处来。

### 信任谁的密钥

索引由那个发行版的密钥签名。LOCachy 自带这把密钥的公钥，但不会自动信任它：第一次用到时，安装器、设置或 `locachy-pkg kernel select linux-board` 会停下来，显示密钥的持有者、指纹和信任它意味着什么，不做任何改动。**持有这把密钥的人可以更换这台机器的内核，也就等于控制这台机器。**运行

```sh
sudo locachy-build --trust-key 指纹
```

之后，刚才的选择会接着进行。接受过的密钥保存在 `/etc/locachy/board-keys/`；没有它，就不会取用新的内核。

索引的签名是 RSA 加 SHA-1，这是它的格式规定的，比 Arch 用的弱；内核包本身用 SHA-256 核对。索引比上次见过的旧时会被拒绝，所以镜像没法把旧内核再送回来。

### 选用它

安装器默认选它自己正在用的内核，因为已经亲眼看到这个内核能启动这块主板；“内核”一行可以改。在写入磁盘之前，内核必须已经下载、验证完毕并且完整，启动镜像需要的模块一个都不能少。装好的系统上，在“设置 → 系统 → 启动 → 启动内核”里选，或者运行 `locachy-pkg kernel select linux-board`。

它的发行版没有提供头文件包，LOCachy 目前也还不会自己生成，所以暂时不能配合它使用在本机编译的驱动（`driver_packages`、DKMS 软件包）；设备需要的驱动必须已经在那个内核里。

### 更新

它随系统一起更新（见 [UPDATES.zh.md](UPDATES.zh.md) 的“软件源分层”）。

## 启动镜像里的设备树

设备树（DeviceTree）是一个 `.dtb` 文件，告诉内核一块主板上有哪些设备、怎样连接。它的 `compatible` 里有一组字符串，第一个就是主板的名称。固件可以把设备树交给内核，但那一份未必与正在使用的内核相配。内核包自带设备树，`locachy-boot` 可以把它们放进启动镜像 `locachy.efi`。

### 放进哪些

只考虑所选内核包安装的 `.dtb` 文件：

1. **当前运行的主板。**`locachy-boot` 读取当前设备树的第一个 `compatible` 字符串（`/sys/firmware/devicetree/base/compatible`），凡是包含它的文件都会放进去，不需要任何设置。
2. **`boot_devicetree` 指定的文件**。这是机型配置里的一个键：只写文件名，不写目录，用空格分隔，`*` 代表任意字符。在别的机器上制作镜像时用它。

`locachy-boot` 会打印放进去的文件名。`boot_devicetree` 里的名字如果没有对应的文件，就什么也不会加进去，`locachy-boot` 会指出是哪一个。

### 启动时用哪一个

启动镜像的开头是 systemd-stub，由固件启动。它把固件设备树的第一个 `compatible` 字符串，与镜像里每个设备树的第一个字符串比较，用第一个相同的替换固件的设备树。如果固件没有提供设备树，systemd-stub 就改用 SMBIOS 里的硬件 ID 识别机器（见 [systemd-stub(7)](https://man.archlinux.org/man/systemd-stub.7.en)）。

如果都不匹配，镜像照样启动，内核得到的就是固件提供的硬件描述。这时机器能不能启动、哪些设备能用，都取决于那份描述。LOCachy 不会为此显示提示。

### 更新

软件包更新带来新内核或新设备树时，会重新制作启动镜像。镜像里带有设备树时，为换用新内核而进行的重启总是经过固件，因为 kexec 会把当前的设备树原样交给新内核（见 [UPDATES.zh.md](UPDATES.zh.md) 的“更新何时生效”）。

## 挂载根系统之前的屏幕

加密磁盘的口令要在挂载根系统之前输入，显示输入页面需要一个 DRM 设备（内核的显示接口）；提示找不到根系统的页面也一样。如果内核内置了 `CONFIG_DRM_SIMPLEDRM` 或 `CONFIG_DRM_EFIDRM`，这两个页面就显示在固件已经点亮的屏幕上。Arch Linux ARM 的 `linux-aarch64`（7.4）两个都没有。

对这样的内核，`locachy-boot` 会把屏幕自己的驱动放进 initramfs：凡是与镜像里设备树的某个 `compatible` 字符串对应的模块，或者与制作镜像的这台机器上某个设备对应的模块（例如虚拟机的 virtio 显卡），连同它们依赖的模块，都会放进去。对 `lenovo-duet-krane` 来说是 8 个模块，解压后 0.6 MB。在别的机器上制作的镜像只有设备树对应的驱动；在本机上重新制作一次，两类就都有了。根系统加密时，触摸屏和键盘的驱动在所有架构上也都在 initramfs 里，所以可以用屏幕键盘输入口令。

声明了固件文件的显示驱动不会放进去：它在 initramfs 里找不到这些文件，就会以缺少固件的状态启动，一直到下次开机。如果一块主板的屏幕只有这样的驱动（在这个内核里，Rockchip 和 Tegra 的就是），用这个内核时，上面两个页面都看不到。

## 添加需要设备树的机器

1. 找出主板的名称。在这台机器上，用任何以设备树启动的 Linux 运行下面的命令，第一行就是：

   ```sh
   tr '\0' '\n' </sys/firmware/devicetree/base/compatible
   ```

   systemd-stub 比较的是固件自带的设备树里的名称。如果那个 Linux 启动时换用了别的设备树，两个名称可能不同。

2. 找出内核包里包含这个名称的文件：

   ```sh
   pacman -Qlq linux-aarch64 | grep '\.dtb$' | xargs grep -laF -- '名称'
   ```

   应当使用的，是第一个 `compatible` 字符串就是这个名称的文件；`fdtget 文件 / compatible`（软件包 `dtc`）按顺序列出这些字符串。如果没有这样的文件，说明这个内核包没有这块主板的设备树；它可能有专用内核（见[上文](#主板专用内核)），可以这样查：`python3 -I /usr/local/lib/locachy/locachy_board.py find 名称`。

3. 新建 `machines/PROFILE.conf`，写入文件名。同一机型有多种版本时，把它们都写上，启动时会选出对的那一个。例如机型配置 `lenovo-duet-krane` 的内容有：

   ```conf
   brand="Lenovo"
   description="IdeaPad Duet Chromebook (krane)"
   arch="aarch64"
   board="of:google,krane"
   boot_devicetree="mt8183-kukui-krane-*.dtb"
   ```

   `board` 是主板的名称，或匹配多个名称的模式，安装器据此认出这台机器。

   其他硬件默认值也写在这个文件里（见 [GPU-HARDWARE.zh.md](GPU-HARDWARE.zh.md) 的“机型配置键”）。

4. 选用这个机型配置：在 `rc.conf` 里写 `machine="PROFILE"`，或在“设置 → 系统 → 关于此系统 → 机型配置”中选择。然后用“设置 → 系统 → 启动 → 启动镜像”或 `sudo locachy-boot` 重新制作启动镜像，并核对它打印的文件名。

## 制作 ARM64 安装介质

`make-installer.sh` 在什么架构的机器上运行，就制作什么架构的安装介质。在装有 pacman 的 ARM64 机器上（例如一台运行 Arch Linux ARM 的虚拟机），做出来的就是给带 UEFI 的 ARM64 机器用的镜像。它的临时系统、全屏安装器和救援模式都与 x86-64 的相同，也同样由 archiso 制作。镜像里没有你的任何密钥、密码或账户。

在哪些机器上启动过，见[当前状态](#当前状态)。

需要准备：

- 下面这些软件包，都是 archiso 用到的工具。临时系统里的程序会在制作镜像时，直接在镜像自己的系统里用它自己的软件包编译：

  ```sh
  sudo pacman -S --needed arch-install-scripts dosfstools mtools libisoburn \
      erofs-utils grub dtc apk-tools archlinuxarm-keyring git patch python
  ```

- archiso 本身。Arch Linux ARM 没有打包它，要从它的仓库取一个发行版本。`installer/archiso-readonly-seed.patch` 必须能打到这个版本上，否则构建会停止。v92 可以：

  ```sh
  git clone --depth 1 --branch v92 https://gitlab.archlinux.org/archlinux/archiso.git ~/archiso
  ```

- 应用预设 `locachy-apps` 的一份检出，这里假定它和源码的检出放在同一个目录下。
- `/etc/pacman.d/mirrorlist` 里至少有一行 `Server`。
- 主板专用内核所在软件源的密钥（见[信任谁的密钥](#信任谁的密钥-1)），要先在这台机器上接受：运行 `sudo locachy-build --trust-key 指纹`；机器上没有 LOCachy 时，在源码目录里运行 `sudo python3 -I link/locachy_board.py trust-key 指纹`。没有接受过，构建会停下来并显示指纹。连不上软件源，或者其中某个内核不能用，构建同样会停止。设置 `LOCACHY_BOARD_KERNELS=0`，就只用通用内核制作。做好的介质里不带这个“已接受”的决定，用它安装的人要自己重新决定。

然后在源码目录里运行下面的命令，最后两个目录必须还不存在：

```sh
sudo env MKARCHISO="$HOME/archiso/archiso/mkarchiso" \
    ARCHISO_BASELINE="$HOME/archiso/configs/baseline" \
    LOCACHY_APPS_SRC="$PWD/../../locachy-apps" \
    ./make-installer.sh /var/tmp/medium-work /var/tmp/medium
```

mkarchiso 会警告软件包列表里没有 `stubble`，设备树不会合并进内核。它说的是 archiso 自己添加设备树的办法，这里没有用到。

做好的镜像是 `/var/tmp/medium/locachy-installer-日期-aarch64.iso`。把它写入 U 盘，U 盘上原有的内容会全部清除；`lsblk` 可以查看 U 盘的设备名：

```sh
sudo dd if=/var/tmp/medium/locachy-installer-日期-aarch64.iso of=/dev/sdX bs=4M conv=fsync status=progress
```

### 它怎样启动

固件启动 U 盘上的 `EFI/BOOT/BOOTAA64.EFI`，也就是介质自带的 GRUB。GRUB 读取主板的名字，即固件提供的设备树里第一个 `compatible` 字符串，再按名字选内核：

| 主板 | 内核 | 硬件描述 |
|---|---|---|
| 介质上有它的专用内核 | 那个专用内核 | 该内核里这块主板的设备树 |
| 通用内核认识它 | `linux-aarch64` | 该内核里这块主板的设备树 |
| 两边都没有，或者同一个名字对应几种不同的主板 | `linux-aarch64` | 固件提供的 |
| 没有设备树（ACPI） | `linux-aarch64` | 固件提供的 |

菜单会显示主板名和所用的内核，五秒后启动安装器；第二行是救援模式。有专用内核的主板还会多出两行，用来改用通用内核启动。

哪些主板有专用内核，LOCachy 里没有写死，每次制作时都从那个软件源带签名的数据里读取。放进介质的条件是：这块主板的设备软件包只要求这一个内核，不需要用电脑刷机安装，并且通过 systemd-boot 或 Chromebook 的固件启动。2026 年 12 月符合条件的有 6 个内核、116 块主板，清单在镜像旁边的 `build.json` 里。安装时默认采用临时系统正在使用的内核（见[选用它](#选用它)）。

镜像可以写入 U 盘，也可以作为文件和别的镜像一起放在 Ventoy U 盘上。每个镜像都有自己独有的编号，靠它找到自己，所以文件叫什么名字都行。它最多可以放在两层文件夹里，所在分区要是 exFAT、NTFS、FAT 或 UDF；没有复制完的镜像不会被选中。查找时不会挂载其他类型的文件系统，比如已经装好的系统所在的分区。x86-64 的安装介质也用同样的办法查找。

制作介质时，软件包从制作它的机器所用的镜像下载。临时系统则使用 Arch Linux ARM 的软件包 `pacman-mirrorlist` 里的列表。

临时系统直接从 U 盘运行；如果可用内存比它的大小还多 2 GiB，archiso 会先把它复制到内存里。与 x86-64 上一样，新系统在目标机器上构建，CPU 慢的机器要花很长时间。

## 构建 ARM64 的根系统

`make-root.sh` 要在装有 pacman 的 ARM64 机器上运行，例如一台 Arch Linux ARM 机器，虚拟机也可以。软件包的安装脚本和各项构建都在这台机器上执行，所以它的 CPU 必须能运行这些程序。还需要：

- 软件包 `archlinuxarm-keyring`，下载的所有软件包都用它的密钥验证；
- `/etc/pacman.d/mirrorlist` 里至少有一行 `Server`。

如果目标机器需要设备树，先在源码的 `rc.conf` 里写上 `machine="PROFILE"`，它的 `boot_devicetree` 才会生效。然后在源码目录里运行：

```sh
sudo ./make-root.sh
```

不带参数时，按运行它的机器的基准级别构建，这里就是 `aarch64`，编译出的程序可在任何 ARMv8-A CPU 上运行；`--cpu` 可以指定别的 CPU。`WITH_REPOS` 选择软件源分区（不设置时为 `core,extra,alarm,aur`），`WITH_FEATURES` 选择可选组件。结果在 `out/aarch64/`：

| 文件 | 内容 |
|---|---|
| `root.tar.zst` | 根文件系统。 |
| `esp/locachy.efi` | 启动镜像。 |
| `packages.txt` | 每个软件包的名称、版本和打包者。 |

根文件系统放到卷标为 `locachy-root` 的 ext4 分区。启动镜像在 EFI 系统分区上放两份：`EFI/locachy/locachy.efi` 和 `EFI/BOOT/BOOTAA64.EFI`。`make-root.sh` 不创建用户，不设密码，也不加密磁盘；这些由安装器完成。

没有用户就过不了锁屏。第一次启动之前，把新的根文件系统挂载到 `/mnt`，在那台 ARM64 机器上建一个：

```sh
sudo arch-chroot /mnt /usr/local/bin/locachy-setup
```

它会询问用户名和密码，并让这个用户可以使用 `sudo`。

## 在 ARM64 上构建 Arch 的配方

有几个 Arch 软件包由 LOCachy 加上自己的改动后自行构建（`pkgbuilds/`）。它们大多以 Arch 的配方为基础，而 Arch 的配方只写了 `x86_64`。在 ARM64 上：

- 版本取 Arch Linux ARM 的 `extra` 里的版本，配方取 Arch 为这个版本写的那一份，来自 Arch 的打包 GitLab。
- Arch Linux ARM 把自己对 `X-1` 的重新构建编号为 `X-1.1`。如果 Arch 没有发布过这个编号，就用 `X-1` 的配方。
- makepkg 带 `--ignorearch` 运行，所以配方没有写 `aarch64` 也照样构建。配方里专为 `aarch64` 列出的依赖也会安装。

AUR 配方不加这个选项：能不能在 ARM64 上构建，取决于配方本身。如果 LOCachy 需要的某个配方只是源码、仅仅漏写了 `aarch64`，就由 `aur-patches/` 里的补丁补上（`tree-sitter-cpp`）。
