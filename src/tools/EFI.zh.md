# UEFI 启动项

[English](EFI.md)

已安装系统登记两个正式 UEFI 启动项：`LOCachy` 指向 `\EFI\locachy\locachy.efi`，
`LOCachy (Previous)` 指向 `\EFI\locachy\locachy-prev.efi`（即便主板没有“从文件启动”
菜单，也能直接在开机启动菜单里选上一版映像）。`EFI/BOOT/BOOTX64.EFI`（ARM64 上是
`EFI/BOOT/BOOTAA64.EFI`，见 [ARCHITECTURES.zh.md](ARCHITECTURES.zh.md)）保留为
可移动介质标准后备，不再是唯一正常启动入口。

上一版是最近一次成功启动过的映像。更新时，只有正在运行的系统就是由即将被替换的那个映像
启动的，才会把它复制为上一版（每个映像的命令行里都有自己的名字 `locachy.image=`）；所以
多次更新而没有重启，或从 Previous 启动后再更新，都不会覆盖上一版。从 Previous 启动的系统
会一直用它运行（见 [UPDATES.zh.md](UPDATES.zh.md) 的“更新何时生效”）。旧版本制作的映像没有
名字；只要它比本次启动更早写入，而且固件表明启动的就是它，就算作正在运行的那个。复制时原样保留，不会
用新生成的密钥重新构建或签名。尤其首次启用
本机密钥安全启动之后，较早的未签名 Previous 不能在安全启动开启时引导。

如果启动在挂载根系统之前就停下了（找不到根系统、加密的根系统没有打开、没有屏幕或键盘可以输入口令），
内核日志会保存到 LOCachy 自己的 EFI 分区上的 `EFI/locachy/boot-failed.txt`，屏幕上会说明；
文件最后几行写着原因。这个分区没有加密，日志里有硬件的名称、地址和序列号，但没有口令和密钥。
下一次正常启动会删掉这个文件。高威胁烈度下（见 [DURESS.zh.md](DURESS.zh.md)）不会写这个文件。

安装器写好映像后，运行已安装源码的 `locachy-efi --esp TARGET --first`，
登记所选 ESP，把 `LOCachy` 和 `LOCachy (Previous)` 放到 BootOrder 前列，保留所有其他条目及其相对顺序。
固件变量不可用或不可写时明确警告；目标映像仍安装完成，fallback 保留。

既有系统首次进行源码优先更新时，先装包管理工具，
之后才完成 LOCachy 编译；前面的 pacman 钩子仍可能运行旧引导工具。更新完成
`make.sh` 后才装好新的 EFI 工具并启用登记路径，不另加包管理 bootstrap 安装步骤。

普通 `locachy-boot` 映像更新也检查启动项：复用完全匹配的条目，必要时启用，
若不在 BootOrder 中就追加，不反复抢占用户选择的首位。不存在匹配项时才新建。
旧的异盘条目即使也叫 LOCachy，也只报告、不删除。普通更新不更改 BootNext、
其他操作系统的条目或安全启动密钥。更改安全策略时，先写好两份新映像并同步到
启动分区，再替换原来的两份；空间不足时，旧映像全部保留。只有两份新映像都
替换并同步后，才删除上一份可回退的映像。若已核实分区是实际挂载的 FAT 文件系统，
但没有可用的 GPT 分区标识（例如采用 MBR 的启动分区），仍会删除上一份映像，
但会警告且不改动固件条目。安装登记发生在最终 ESP 映像及所请求的
安全启动登记之后、记录安装完成之前。Boot####/BootOrder 可能影响固件度量，例如
PCR 1；LOCachy 默认绑定不使用 PCR 1（自有密钥为 PCR 7 加签名 PCR 11，
仅 TPM 为 0+7，TPM 1.2 为 0）。自定义 PCR 策略可能需要重新绑定。

已安装系统仅修复启动项，在 root 下运行：

```sh
locachy-boot --register-only
```

不会重建或替换映像。显式修复失败时退出非零，与普通映像更新的警告不同。
`locachy-efi --esp /efi --first` 可明确将它再设为首位；普通更新从不要求此优先级。

## 身份与失败规则

工具使用标准 `findmnt`、`lsblk --properties-by blkid` 及 `efibootmgr`，不直接写
EFI 变量。目标必须是 GPT EFI System Partition 上显式挂载的 FAT 文件系统，
挂载 major/minor 与块节点相符，父设备必须是磁盘，且非符号链接的引导映像存在。
分区号和 PARTUUID 来自块元数据，不截字符串猜设备名，因此 SATA、NVMe、MMC
走同一条路径。

只复用标签、GPT UUID、分区号、映像路径均匹配的条目。`--create-only` 避免
新建时隐式改变 BootOrder，随后明确写入所需顺序并回读验证。部分失败可重试：
若已建项但写顺序失败，下次复用已有项，不再重复创建。Legacy 启动、efivarfs
缺失或只读、不支持的目标、命令错误及固件未保存状态都明确失败。普通映像更新
中，这些错误不会丢弃已经成功更新的 UKI 和 fallback。软件包任务通过 `ip netns exec`
在 `locachy-net` 中运行 pacman，它会在 `/sys` 上挂载自己的 sysfs，其中没有
efivarfs；重建钩子随后在那里运行。在这种私有挂载命名空间（绝不是进程 1 的）中，
该助手像进程 1 启动时那样重新挂载 efivarfs。普通更新在写 ESP 文件前还
确认 `/efi` 是实际 FAT 挂载点；根文件系统上的遗留目录不算挂载成功。

## 测试

`python3 -B tools/test-efi.py SCRATCH_PARENT` 的 15 项测试通过，用替身覆盖目标身份、SATA/NVMe/MMC、
File(PATH) 和直接文件路径两种输出格式、幂等、启用与补顺序、错误目标/标签、
失败及调用顺序。

Linux 开发机上的真实隔离测试：

```sh
bash tools/test-efi-vm.sh RUNTIME_ROOT PACKAGE_CACHE NEW_OUTPUT
```

RUNTIME_ROOT 是已经用 `make.sh --boot` 装好 LOCachy 的根目录，里面要有它的 `boot_kernel`；PACKAGE_CACHE 里要有 `systemd-ukify` 和 `python-pefile` 两个软件包。

启动无盘的 2-vCPU/2-GiB OVMF 客机，使用独立 NVRAM 和一次性 128-MiB GPT ESP。
运行时、源码及缓存只读，缓存中的 ukify/pefile 只在客机 overlay 解包。不暴露
宿主固件、显示、输入或网络。实际写入、回读 Boot#### 与 BootOrder，验证安装首位、
重复无重复项、禁用/缺顺序修复、删除后 `--register-only` 补建，以及真实重建引导
映像后保留人为调整的顺序。

## 只读安装介质

安装器把 `installer/archiso-readonly-seed.patch` 应用到发行包 mkarchiso 的工作副本：
建立空的 `loader/random-seed`，再用 mtools 设置 FAT 只读属性。不分发共享随机种子。
这会阻止 systemd-boot 在光盘上更新 seed，包括 FAT 协议起初看似可写的 USB 光驱固件。
不修改已安装的发行包构建器；上游补丁上下文漂移时构建停止。

`python3 -B tools/test-optical-boot.py 新输出目录` 使用真实上游 EFI 构造函数和
systemd-boot，依次启动两 vCPU、512 MiB 的 OVMF usb-bot/scsi-cd 客机，检查 FAT
属性、复现未修补的 write-protected 故障，并让修补后的镜像进入 tiny init。

## 安装/救援 ISO 的安全启动（发行版签名的引导链）

这条引导链只有 x86-64 版。ARM64 的安装介质只能在安全启动关闭时启动（见 [ARCHITECTURES.zh.md](ARCHITECTURES.zh.md)）。

只要固件信任微软的 UEFI CA，安装介质就能在安全启动开启时直接启动，不弹任何提示，也不需要 LOCachy 自己的任何密钥。出厂状态的机器，以及同时登记了本机密钥和微软密钥的 LOCachy 安装（`sbctl enroll-keys --microsoft`，其中包含 2011 和 2023 两代 CA）都属于这种情况。介质使用的是发行版原样发布、由发行版签名的引导链：

1. 固件加载 `\EFI\BOOT\BOOTx64.EFI`，即 Fedora 由微软签名的 `shimx64.efi`。
2. shim 校验并启动同目录的 `grubx64.efi`：用 Fedora 密钥签名的 Fedora GRUB，shim 自带这把密钥。
3. GRUB 读取 `\EFI\BOOT\grub.cfg`（由介质自己的启动项生成：安装器和 LOCachy Rescue），经 shim 校验后启动 Fedora 签名的内核，配合 LOCachy 自己的 initramfs。

介质里没有任何秘密，所以它自己的 initramfs 和根文件系统不签名：磁盘仍然需要口令；TPM 只为本机自己签名的映像和当时的安全启动状态解锁（PCR 7 记录了由哪个签发方启动了什么，这条链复现不了它）。安全启动开启时内核进入 lockdown（`integrity`），只加载内核自带的已签名模块；Rescue 需要的 dm-crypt、文件系统和网络都在其中。

`installer/sb-chain.py` 在构建时从 Fedora 仓库元数据中取最新正式版本的 `shim-x64`、`grub2-efi-x64` 以及 `kernel-core`/`kernel-modules-core`/`kernel-modules`，经 HTTPS 从 Fedora 官方服务器下载，并逐个文件对照元数据给出的 SHA-256 校验；启动时 shim、GRUB、内核和 lockdown 会再校验一遍签名。`make-installer.sh` 把该内核及其模块放进 live 根文件系统（用 `pkgbase` 文件把内核登记给 mkinitcpio，由它按 archiso 的配置生成 initramfs）；`installer/iso-secureboot.sh` 由 mkarchiso 在计算 EFI 映像大小之前调用，放入 shim、GRUB、MokManager 和菜单。`build.json` 的 `secure_boot` 记录所用的 Fedora 版本和各软件包版本。连不上 Fedora 仓库时，介质会在不带这条链的情况下构建，并明确说明：这时它只能在安全启动关闭时启动。`LOCACHY_ISO_SB=0` 表示不加入这条链。BIOS 启动仍使用介质自己的内核。

参考：[efibootmgr(8)](https://man.archlinux.org/man/efibootmgr.8.en)。
