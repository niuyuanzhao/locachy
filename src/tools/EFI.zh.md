# UEFI 启动项

[English](EFI.md)

已安装系统登记两个正式 UEFI 启动项：`LOCachy` 指向 `\EFI\locachy\locachy.efi`，
`LOCachy (Previous)` 指向 `\EFI\locachy\locachy-prev.efi`（即便主板没有“从文件启动”
菜单，也能直接在开机启动菜单里选上一版映像）。`EFI/BOOT/BOOTX64.EFI` 保留为
可移动介质标准后备，不再是唯一正常启动入口。

上一版直接复制旧的当前映像，不会用新生成的密钥重新构建或签名。尤其首次启用
本机密钥安全启动之后，较早的未签名 Previous 不能在安全启动开启时引导。

安装器写好映像后，运行已安装源码的 `locachy-efi --esp TARGET --first`，
登记所选 ESP，把 `LOCachy` 和 `LOCachy (Previous)` 放到 BootOrder 前列，保留所有其他条目及其相对顺序。
固件变量不可用或不可写时明确警告；目标映像仍安装完成，fallback 保留。

既有系统首次进行源码优先更新时，先装包管理工具，
之后才完成 LOCachy 编译；前面的 pacman 钩子仍可能运行旧引导工具。更新完成
`make.sh` 后才装好新的 EFI 工具并启用登记路径，不另加包管理 bootstrap 安装步骤。

普通 `locachy-boot` 映像更新也检查启动项：复用完全匹配的条目，必要时启用，
若不在 BootOrder 中就追加，不反复抢占用户选择的首位。不存在匹配项时才新建。
旧的异盘条目即使也叫 LOCachy，也只报告、不删除。该工具不更改 BootNext、
其他操作系统的条目或安全启动密钥。安装登记发生在最终 ESP 映像及所请求的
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

## 安装/救援 ISO 的安全启动（微软签名 shim）

启用安全启动签名后，安装/救援 ISO 使用标准上游微软签名 `shim-signed` 引导链
（`shimx64.efi` 与 `mmx64.efi`，默认目录 `/usr/share/shim-signed`，可用
`LOCACHY_ISO_SHIM_DIR` 覆盖）：

1. 固件加载 `\EFI\BOOT\BOOTx64.EFI`，即微软签名的 `shimx64.efi`。因为由微软 UEFI CA
   签名，它在出厂默认安全启动的机器，以及使用 `sbctl enroll-keys --microsoft`
   登记过密钥的 LOCachy 机器上都能直接启动。
2. `shimx64.efi` 校验并链式启动同目录的 `\EFI\BOOT\grubx64.efi`，其中放置的是用
   `sbsign` 签名的 `systemd-boot`。
3. `systemd-boot` 校验并启动经 `sbsign` 签名的实时内核（`vmlinuz-*`），提供安装与
   LOCachy Rescue 两个启动项。

`make-installer.sh` 通过环境变量选择签名方式，并将 `secure_boot`（签名模式、shim
文件名与 DER 证书 SHA-256）写入 `build.json`：

- `LOCACHY_ISO_SB_KEY` + `LOCACHY_ISO_SB_CERT`：使用指定的 PEM 私钥与证书签名（两者必须同时设置）。若直接用某台机器自己的 `sbctl` `db` 密钥（`/var/lib/sbctl/keys/db/db.key` 与 `db.pem`）签名，该机器可直接引导，无需 MOK 提示。
- `LOCACHY_ISO_SB_EPHEMERAL=1`：在 `$work/sb/`（权限 `0700`，绝不进入源码树或 ISO）临时生成 RSA-4096 密钥对签名。官方构建流程在配置了签名凭据时使用固定密钥，未配置时回退为临时密钥签名，并在构建输出与 `build.json` 中记录证书 SHA-256 指纹。
- 均未设置：保持未签名的本地构建行为，并明确提示该 ISO 未针对安全启动签名。

只有公开的 DER 证书（`LOCACHY-ISO.cer`，同时放在 ESP 根目录与 `EFI/BOOT/LOCACHY-ISO.cer`）会进入 ISO。在固件 `db` 尚未收录该签名密钥的机器上，首次引导时 `shimx64.efi` 会进入 MokManager（`\EFI\BOOT\mmx64.efi`）：选择 *Enroll key from disk*，选中 `LOCACHY-ISO.cer`，对照 `build.json` 或发布说明核对其 SHA-256 指纹，确认后重启即可。全程无需关闭安全启动，也不会自动导入信任。

参考：[efibootmgr(8)](https://man.archlinux.org/man/efibootmgr.8.en)。
