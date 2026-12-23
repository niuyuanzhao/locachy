# NVIDIA GPU 解锁与机型功耗配置

LOCachy 将独立 NVIDIA GPU 的底层硬件能力直接并入系统的原生分层：`/usr/local/share/locachy/machines/` 机型配置、`rc.conf` 分层覆盖、`/etc/modules-load.d/` 与 `/etc/modprobe.d/`（由 `src/base/modload.c` 加载）、`locachy-boot` 统一内核镜像（UKI），以及由「设置」驱动的 `locachy-jobs` 系统任务。

## 显示路由与独显开关

**设置 → 输入和输出 → NVIDIA GPU** 下有三项独立控制：

- **混合显卡策略**对应 `gpu_graphics_policy="auto"`（默认）或 `"off"`。能确认是内置 NVIDIA 混合显卡、且内屏接在核显上时，原生界面优先使用内屏所在的卡，labwc 优先用核显渲染，同时保留两张卡的输出。不能确认拓扑、手动指定显示卡或关闭策略时，保留原有选择。此项不装驱动，不强制应用使用 NVIDIA，不改固件，也不影响 CUDA。下次启动图形界面时生效。
- **固件显示路由**在内核 `asus-armoury` 驱动确实暴露 MUX 控制时，可选混合或 NVIDIA 独显直连。等待重启时显示的是固件里已设定的值，不是当前生效的路由；系统不会自动重启。
- **NVIDIA 独显**使用 `asus-armoury` 的独立硬件开关。禁用后独显端口和 CUDA 都不可用，直到重新启用。只有能确认当前是混合模式、没有待重启的固件设置、且核显有已连接内屏时，才能请求禁用；独显正在使用时，驱动还可以拒绝。普通运行时省电和 `gpu-unlock` 的 RTD3 设置不变。

固件设置需再次按 Enter 确认。`locachy-gpu-graphics status --json` 可读回固件配置；`set-mux hybrid|discrete` 和 `set-dgpu on|off` 走特权系统任务。未暴露、不可读或冲突的控制不会猜测写入。若机型只能从 BIOS 设置切换，就在 BIOS 中操作；启动旧的 UKI 不能撤销已写入的固件设置。

## 0. NVIDIA DKMS 驱动管理（`locachy-nvidia`）

LOCachy 统一通过 **DKMS** 管理 NVIDIA 驱动，不使用绑定特定内核分支的预编译模块包，并与内核切换（`locachy-pkg kernel select`）协同：

- **软件源候选**：读取启用的软件源，动态发现所有完整的 NVIDIA DKMS + 用户态 `utils` 软件包对。候选集不限定为 `open`、`580xx` 或其他预先列出的分支。只有同一分支、同一驱动版本的两个包都可用，才算完整候选。
- **`auto`**：先检查开源模块，再检查专有模块；各自从新到旧。选中的分支必须支持所有检测到的 NVIDIA GPU。如果无法取得某个候选的兼容数据，就停止选择，不会悄悄跳到优先级较低的候选。成功后在 `rc.conf` 中记录 `nvidia_driver="auto"`。
- **选定分支**：安装该分支完整的 DKMS + `utils` 软件包对、`dkms` 和当前内核头文件。
- **`off`**：移除已安装的 NVIDIA 驱动包、清理 `/etc/locachy/packages` 条目、删除 `/etc/modprobe.d/40-locachy-nvidia.conf` 并重建 UKI。卸载不需要兼容性数据。

### 按驱动的确切版本检查兼容性

`locachy-nvidia` 从 sysfs 读取 PCI 标识。对于同时提供两类模块的版本，工具校验同版本 NVIDIA 安装包的 SHA-256，读取其中的支持列表，不运行安装器。如果旧格式没有标记专有模块的 GSP 支持，工具还会查阅同版本的模块说明。只提供专有模块的旧版，则使用同版本 `supportedchips.html` 中列出的当前支持设备。完整匹配子系统的条目优先于旧格式中只匹配子系统设备的条目，其次是通用设备条目。产品名和芯片代号只用于显示，不参与兼容判断。

`status` 无需获取支持列表就能离线显示已安装的驱动。本地缺少对应版本的数据时，无法检查的兼容性仍是未确认状态。应用驱动选项时可以获取 NVIDIA 官方的同版本支持数据。如果缺少所需数据，或 `auto` 无法确认有一个分支支持所有 GPU，工具会说明原因，在改动软件包前停止。遇到未识别的 PCI ID 不猜测分支，也不借用其他驱动版本的列表。

「设置」在 **输入和输出 → NVIDIA GPU** 顶部提供两行控制：

- **NVIDIA driver (DKMS)**（`nvidia_driver="auto"|BRANCH|"off"`）：按 `Enter` 进入，用 `Left`/`Right` 切换，再按 `Enter` 通过 `gpu-driver-set` 应用。`BRANCH` 是从启用的软件源发现的完整候选之一。
- **NVIDIA GSP firmware**（`nvidia_gsp="auto"|"off"|"on"`）：通过 `gpu-driver-gsp` 应用。`auto` 保持驱动默认；可调时，`off` 写入 `options nvidia NVreg_EnableGpuFirmware=0`，`on` 强制开启 GSP。开源内核模块需要 GSP-RM，因此会保持 GSP 开启。

命令行接口：

```sh
locachy-nvidia status [--json | --tsv]
locachy-nvidia set auto|BRANCH|off [--force]
locachy-nvidia gsp auto|off|on
```

手动执行 `set BRANCH` 时，必须确认兼容性；显式传入 `--force` 可以跳过这项检查，但不会让未经确认的驱动变得兼容，也不会让 `auto` 猜测分支。切换时，工具用一次 pacman 操作解析依赖并替换冲突包，不自动导入签名密钥。核对安装后的版本，再更新 `/etc/locachy/packages`，生成 `/etc/modprobe.d/40-locachy-nvidia.conf`（`blacklist nouveau`、`options nouveau modeset=0`、`options nvidia-drm modeset=1`、`softdep nvidia post: nvidia-uvm`，以及选定候选的功能数据要求的配置），在启用 `nvidia_powerd` 时同步服务，并重建 UKI。工具使用选定候选的软件包元数据和确切版本功能数据，不假定固定的分支或软件包名。

## 1. 驱动前 NVIDIA GPU 解锁（`locachy-gpu-unlock`）

部分 NVIDIA GPU 在驱动初始化前会应用固件中的速度选择器。`locachy-gpu-unlock` 将上游 [Zagitta/gpu-unlock](https://github.com/Zagitta/gpu-unlock) 直接集成进 LOCachy。上游内核模块为其 recipe 表中的 PCI ID 解除该限制，具体效果与范围见上游 README。「设置」中提供一项操作（`Input & Output -> NVIDIA GPU -> NVIDIA GPU unlock (gpu-unlock)` -> `Enter`），也提供命令行接口：

```sh
locachy-gpu-unlock status [--json]
locachy-gpu-unlock install [--target all|0000:01:00.0] [--repo URL] [--branch NAME]
locachy-gpu-unlock set off|all|0000:01:00.0
locachy-gpu-unlock remove
```

实现机制：

1. **一份配方，像每个本地包一样构建**：`pkgbuilds/gpu-unlock`（`upstream.json`，提供方 `git`：上游仓库、分支、所含软件包）就是配方。执行 `install` 时，`locachy-gpu-unlock` 让 `locachy_upstream` 通过 `locachy-net` 取得上游配方文件在某一次提交上的内容（不检出，也不在宿主上运行任何东西），把这个候选作为生效配方，再运行 `locachy-build -i --local gpu-unlock`：与每个本地包相同的一次性构建根、构建用户和构建记录。配方的 `adapter.sh` 以固定到该提交的第一个源码来载入上游 `PKGBUILD`；其 `prepare()` 把补丁输入 `extra-pci-ids.tsv` 里上游 `kernel/gpu_unlock/recipes.c` 尚未收录的 PCI ID（例如 RTX 3080 Ti Laptop 对应的 `GA103(0x2460)`）各插入一次。上游 `PKGBUILD` 自行下载固定版本的官方 NVIDIA 固件输入并做 SHA-256 校验。
2. **包清单与 DKMS**：`locachy-gpu-unlock` 通过 `locachy-pkg` 声明并安装所选内核的头文件（构建依赖属于配方，只装在一次性构建根里），并用共享的带锁清单编辑器把配方的 `gpu-unlock-dkms` 与 `gpu-unlock-firmware` 登记到 `/etc/locachy/packages`。
3. **原生启动顺序（无需改动 initramfs）**：LOCachy 不将 `nvidia` 打进 initramfs。`switch_root` 之后，1 号进程调用 `modules_start()`（`src/base/modload.c`），严格先于 PCI `coldplug()` 加载 `/etc/modules-load.d/*.conf`，并解析 `/etc/modprobe.d/` 中的 `softdep`。`locachy-gpu-unlock` 写入：
   - `/etc/modules-load.d/50-locachy-gpu-unlock.conf`（`gpu_unlock`）
   - `/etc/modprobe.d/50-locachy-gpu-unlock.conf`（`softdep nvidia pre: gpu_unlock` 与 `options nvidia NVreg_DynamicPowerManagement=0x00`，关闭 RTD3 断电以防止解锁后的频率选择器掉电复位；modload 会把这些选项与 `locachy-nvidia` 的 drop-in 合并，所以两个工具互不点名）
   - `/etc/locachy/rc.conf` 中的 `gpu_unlock_targets="..."`
4. **UKI 启动参数**：`locachy-boot` 按分层配置读取 `gpu_unlock_targets`（`all` 或逗号分隔的 `DDDD:BB:DD.F` PCI 地址），向 UKI 内核命令行追加 `gpu_unlock.targets=...` 并重建启动镜像。
5. **卸载**：在「设置」对应行连续按两次 `Delete`（或运行 `locachy-gpu-unlock remove`），将清理 drop-in 配置、清除 `gpu_unlock_targets`、卸载软件包与清单条目，并重建 UKI。

电源状态说明：上游 `gpu-unlock` 已挂接 S3 挂起/唤醒回调以在睡眠恢复后重新应用设置；当前尚未覆盖 S4 休眠恢复。

驱动兼容性说明：上游报告（`Zagitta/gpu-unlock` #135）显示 GSP-RM 本身并不阻止解锁。595 分支的问题来自 NVIDIA 将 `NVreg_GpuInitOnProbe` 默认值改为 `0`（延迟初始化会让速度选择器重新锁定）；615 及以上分支把默认值恢复为探测时初始化的 `AUTO`。上游 #88 报告 HP RTX 3080 Ti Laptop（`GA103`，`0x2460`）可以正常工作。上游 #206 记录过一例：580 系列 open 模块下速度选择器被复位，而关闭 GSP 的闭源 580xx 仍保持锁定，因此 `580xx` 仍保留为手动回退。

## 2. 机型 GPU 功耗配置（`locachy-gpu-power`）

机型专用的独显功耗控制与默认显卡、`boot_cmdline` 一样，作为数据写在机型配置文件中：`src/machines/PROFILE.conf`，安装到 `/usr/local/share/locachy/machines/`，叠加在 `/etc/locachy/rc.conf` 之下（`rc.conf` 中的非空值覆盖机型配置中的值）。`locachy-gpu-power` 本身不认识任何机型、驱动或模块，所需信息全部来自机型配置和驱动包自带的 `dkms.conf`。

### 机型配置键

| 键 | 含义 |
|---|---|
| `gpu_power_method="module"` | 目前唯一的方式：由一个树外内核模块的参数选择功耗模式。未设置表示该机型没有 GPU 功耗控制；其他取值一律报错。 |
| `gpu_power_driver="PKG"` | 该模块所在的驱动包，即目录 `machines/PKG/`（见下文）。 |
| `driver_packages="PKG ..."` | 与 GPU 无关：这台机器需要的其他驱动包，即 `machines/PKG/` 目录，用空格分隔（见下文）。 |
| `arch="ARCH"` | 与 GPU 无关：这台机器的架构，`x86_64` 或 `aarch64`（即 `uname -m` 的输出）。安装器和「设置」只在这种架构上列出这个机型配置；没有写这个键的，到处都会列出。 |
| `gpu_power_modes="A B ..."` | 该机型提供的模式，按顺序排列。名称只能由 `a-z`、`0-9` 和 `_` 组成，以字母开头，最多 32 个字符，不能是 `auto`。`auto` 总会额外提供。 |
| `gpu_power_params_MODE="k=v ..."` | 每个模式的模块参数（必填）。每一项都是 `name=value`：名称须为 C 标识符，值只能含字母、数字和 `_ . , : + -`；同一名称出现两次会被拒绝。 |
| `gpu_power_label_MODE="..."` | 可选的英文模式说明，须为可打印 ASCII，最多 80 个字符。「设置」把它原样显示在模式名旁边（与 `description=` 一样属于机型数据，不翻译）。 |
| `gpu_power_auto="performance=A balanced=B power=C ac=B battery=C"` | `auto` 对应的模式：先按当前 `power_profile`（`performance`、`balanced`、`power`）查找，没有对应项时按插电或电池选择。`ac=` 与 `battery=` 必填；每个目标都必须在 `gpu_power_modes` 中。 |
| `module_packages_MODULE="PKG ..."` | 绑定到 `link/modules.json` 中某个可选模块（例如 `module_packages_fprintd`）的机型硬件驱动包。仅在该模块已声明时由 `locachy-pkg` 自动安装并保留（遇到 `*-dkms` 包时同步补齐当前活动内核头文件），移除该模块时一并清理。 |
| `boot_devicetree="FILE.dtb ..."` | 与 GPU 无关：需要设备树的机器，在这里写明内核包中属于它的设备树文件。只写文件名，不写目录，用空格分隔，`*` 代表任意字符。`locachy-boot` 把匹配的文件放进启动镜像，启动时选出对的那一个（见 [ARCHITECTURES.zh.md](ARCHITECTURES.zh.md)）。 |

`gpu_power_mode`（默认模式）和 `nvidia_powerd` 是普通的分层键，机型配置同样可以设置。违反上述任一规则的机型配置都会被拒绝，并给出明确的错误：`status` 在 `error` 字段中报告，`apply` 在做任何改动之前就会失败。

### 驱动包

`src/machines/PKG/` 下每个含 `dkms.conf` 的子目录都是一个标准 DKMS 形式的树外内核模块：一个写明 `PACKAGE_NAME`、`PACKAGE_VERSION` 和 `BUILT_MODULE_NAME[0]` 的 `dkms.conf`，加上模块源码；需要补丁时，补丁放在 `patches/` 里。`make.sh` 会安装所有 `machines/*.conf` 和所有这样的目录（目录权限 755，普通文件 644；符号链接等其他类型不复制）；既不是驱动包也不是设备固件包的子目录会给出提示并跳过。

机型配置在 `driver_packages` 中写明这台机器需要的驱动包，在 `gpu_power_driver` 中写明带 GPU 功耗模式的那一个。两者由同一段代码（`locachy_drivers.py`）处理。它只读取上述三个键，读取方式很严格：每个键一行，形如 `KEY="value"` 或 `KEY=value`，值必须是普通字面值；`dkms.conf` 绝不会当作 shell 脚本执行。处理步骤：

1. 把写明的每个驱动包（只复制普通文件）复制到 `/usr/src/PACKAGE_NAME-PACKAGE_VERSION`。源码与那里的副本不同时，替换副本并重新编译模块；副本被删掉时，会重新写回；
2. 驱动包带有 `modules-load.conf` 时，把它放到 `/etc/modules-load.d/50-locachy-PACKAGE_NAME.conf`。只有模块必须提早加载，或者没有设备别名会加载它时才需要这个文件；其他模块在启动时随对应的设备加载；
3. 用 DKMS 为每个已安装、有头文件且还没有该模块的内核编译并安装模块。新模块编译成功之前，原来安装的模块一直保留。没有头文件的内核会列出名称，不为它编译。被驱动包的 `BUILD_EXCLUSIVE_*` 排除的内核，会说明它不需要这个包。内核更新后，LOCachy 会把正在运行的内核的旧模块目录保留到重启，这个目录不作改动；
4. 移除之前注册过、但机型配置不再写明的驱动包；驱动包换了版本时，要等每个有头文件的内核都装好新版本，并且没有头文件的内核都不再使用旧版本，才移除旧版本。移除的内容包括 DKMS 注册和由它编译的模块、`/usr/src` 下的副本，以及加载列表。

编译失败时，给出 DKMS 报告的原因和日志路径。原来能用的模块会保留，其他驱动包、启动镜像和更新照常进行，下次会再次尝试编译。`locachy-pkg sync` 会在最后一行重复这个原因，并以状态 1 退出；安装系统、`locachy-pkg install` 和更换内核不会因此失败。

已注册的驱动包记录在 `/var/lib/locachy/driver-packages`，每行写明一个驱动包版本和它在 `machines/` 下的目录。新编译的模块从下次启动开始使用；只有 `locachy-gpu-power apply` 会立即加载它的模块。

以上步骤在安装时、每次更新或重新构建 LOCachy 之后（`make.sh`，在生成启动镜像之前）、`locachy-pkg` 同步、安装、移除宿主软件包或更换内核时（在「设置」中切换机型配置后，如果所写的驱动包有变化，就会运行 `locachy-pkg sync`），以及 `locachy-gpu-power` 中执行。GPU 功耗驱动要在 `locachy-gpu-power apply` 运行过，或 DKMS 中已有它的任一版本之后才会处理；此后它和其他驱动包一起保持最新，直到执行 `remove`。之后安装的内核，由 DKMS 自带的 pacman 钩子为它编译已注册的驱动包。写明了驱动包的机型配置同时也声明了 `dkms`：`locachy-pkg` 会把它和启动内核的头文件一起安装；在「设置」中选择另一个内核时，也会装上那个内核的头文件；只要还需要 DKMS，就保留每个已声明内核的头文件。

### 应用 GPU 功耗配置

`apply` 成功后，会通过共享的加锁原子写入器（`locachy_config.py`）把已应用的模块和软件包记录到 `/var/lib/locachy/gpu-power.json`；记录不可读或格式错误时报告错误，绝不猜测。`apply` 依次：

1. 若记录中之前已应用的模块与新机型配置的模块不同，且它仍已加载（`/sys/module/MODULE` 存在，按内核的命名，`-` 写作 `_`），则用 `rmmod` 卸载它，在日志中说明，并记录下来供 `status` 显示。若 `rmmod` 失败（例如模块正在使用），`apply` 会说明原因并保留记录（其中带 `unload_error`），以便下次 `apply` 或 `remove` 重试，并在改动任何驱动包之前停止；
2. 按上文更新驱动包，包括 GPU 功耗驱动（尚未安装 DKMS 时，先运行 `locachy-pkg sync`）。若正在运行的内核没有可加载的模块，`apply` 会说明原因并停止，已加载的模块保持不变；
3. 写入 `/etc/modprobe.d/50-locachy-PACKAGE_NAME.conf`（当前生效模式的 `options MODULE PARAMS`），首行为 `# Managed by locachy-gpu-power`；同时删除 `modprobe.d` 中首行相同的其他文件；
4. 更新正在运行的模块：若 `/sys/module/MODULE` 存在，先 `modprobe -r MODULE`（再次加载已加载的模块会沿用旧参数），再 `modprobe MODULE PARAMS`，并把已应用的模块与软件包记录到 `/var/lib/locachy/gpu-power.json`；
5. 按 `nvidia_powerd` 同步 `service_nvidia_powerd`。

在没有 `gpu_power_method` 的机型上，`apply` 先卸载记录中仍已加载的旧模块（`rmmod` 失败时保留记录以便重试），再移除它的驱动包和本工具管理的 `modprobe.d` 文件，并同步 `nvidia-powerd`；`apply MODE` 会被拒绝。

`remove` 先删除本工具管理的 `modprobe.d` 文件并停用 `service_nvidia_powerd`（`nvidia_powerd="0"`），再用 `rmmod` 卸载 `/var/lib/locachy/gpu-power.json` 中记录的已应用模块（失败时保留记录以便之后重试），并移除 GPU 功耗驱动的驱动包，不论机型配置现在写明的是哪一个。`driver_packages` 中的驱动包保留。

### 新增机型

编写 `machines/PROFILE.conf`，除 `description=`、`brand=` 和其他硬件默认值外，写入上述各键。如果该机型需要的内核模块在内核包里没有，或者有但不能正常工作，就以 DKMS 形式添加 `machines/PKG/`，并在 `driver_packages` 中写明；模块用于设置 GPU 功耗模式时，写在 `gpu_power_driver` 中。在它的 `dkms.conf` 里注明源码来自哪里、什么时候可以去掉这个包；改动驱动包时换一个新的 `PACKAGE_VERSION`；并用 DKMS 的 `BUILD_EXCLUSIVE_*` 键限定它适用的内核。由 udev 按硬件查找的数据（例如加速度计的安装方向矩阵，systemd 没有收录或收录有误时）写在 `machines/PROFILE.hwdb` 里（hwdb(7)）；`make.sh` 会安装所有机型的条目，每个条目只对它写明的硬件生效，与选用哪个机型配置无关。无需改动代码：「设置」、`locachy-gpu-power`、`locachy_drivers.py` 和 `make.sh` 都直接从这里读取。

### 示例：HP OMEN 17-ck1xxx（`hp-omen-17-ck1.conf`）

主板 `8A1A`（Intel i9-12900HX + NVIDIA RTX 3080 Ti Laptop）：

- `display_card="xe"`、`extdisplay_card="xe"`：将直连帧缓冲与扩展显示固定在 Intel 核显，避免无故唤醒独显。
- `boot_cmdline="i915.force_probe=!4688 xe.force_probe=4688"`：将 PCI ID `0x4688` 的核显交给 `xe` 驱动（对其排除 `i915`）。（`locachy-boot` 会从激活的机型配置读取 `boot_cmdline` 并在 `/etc/locachy/rc.conf` 未覆盖时自动生效，同时允许 `force_probe` 排除语法中的 `!`；`nouveau` 与 `nvidia-drm` 选项留在 `locachy-nvidia` 的 `/etc/modprobe.d/40-locachy-nvidia.conf` 中，将 NVIDIA 切到 `off` 后不会挡住独显。）
- `gpu_power_method="module"`、`gpu_power_driver="hp-omen-gpu"`、`gpu_power_mode="full"`、`nvidia_powerd="1"`：通过仓库内置的驱动包 `src/machines/hp-omen-gpu/`（模块 `hp_omen_gpu`，参数 `ctgp`、`ppab`、`dstate`；drop-in 配置为 `50-locachy-hp-omen-gpu.conf`）设置 HP BIOS WMI 独显功耗模式，将 RTX 3080 Ti Laptop 从出厂 115 W 提升至 150 W cTGP，配合 `nvidia-powerd` 动态加速最高可达 175 W。

`hp_omen_gpu` 调用与上游 `hp-wmi` 完全一致的 HP BIOS WMI 接口（`GUID 5FB7F034-2C63-45E9-BE91-3D44E2C707E4`，命令 `HPWMI_GM 0x20008`，查询 `0x21` 读 / `0x22` 写），每次写入前都先读回并原样保留 `gpu_slowdown_temp` 温度阈值，不导出 `MODULE_ALIAS`，无常驻轮询进程或后台定时器。

该机型配置声明的模式（`gpu_power_modes="full ctgp stock eco"`）：

| 模式 | `gpu_power_params_MODE` | 含义 |
|---|---|---|
| `full` | `ctgp=1 ppab=1 dstate=1` | 150 W cTGP + PPAB 动态加速（+25 W，最高 175 W），D1 100% |
| `ctgp` | `ctgp=1 ppab=0 dstate=1` | 固定 150 W cTGP，D1 100% |
| `stock` | `ctgp=0 ppab=0 dstate=1` | 出厂 115 W TGP，D1 100% |
| `eco` | `ctgp=0 ppab=0 dstate=2` | 出厂 TGP，D2 50% |

按 `gpu_power_auto="performance=full balanced=ctgp power=eco ac=ctgp battery=stock"`，`power_profile="performance"` 时 `auto` 为 `full`，`balanced` 时为 `ctgp`，`power` 时为 `eco`，其余情况插电为 `ctgp`、电池供电为 `stock`。

### 示例：联想 IdeaPad Duet Chromebook（`lenovo-duet-krane.conf`）

`driver_packages="mt8183-uart mtk-auxadc-thermal"`，两者都只用于这块主板上的联发科 MT8183，且只用于 `aarch64`。两者都可以用 DKMS 编译并安装，在平板上的实际效果还没有检查。

- `mt8183-uart` 用于蓝牙。内核自带的串口驱动（`8250_mtk`）使用的流控寄存器地址与这颗芯片不符，蓝牙需要的流控因此不起作用。这个驱动包就是改正了地址的同一个驱动，不使用 DMA，只接管上面接有设备的那个串口。内核自带的驱动支持 MT8183 的地址之后，就可以去掉它。
- `mtk-auxadc-thermal` 用于读取 CPU 温度，内核要靠它在 CPU 过热时降频。它是内核自带的驱动，但 `linux-aarch64` 软件包没有编译它。内核已有该驱动（`CONFIG_MTK_SOC_THERMAL`）时，DKMS 会跳过它。

启动平板不需要它们：编译失败时，受影响的只有蓝牙或 CPU 温度。`dkms status` 会列出为各个内核编译了哪些模块。

### 「设置」与命令行

「设置」在 `Power & Battery -> NVIDIA GPU power` 下提供两行控制：

- **GPU power mode**（`gpu_power_mode`）：在 `auto` 和机型配置提供的模式之间循环切换，模式列表来自 `locachy-gpu-power status --json`，每项显示为模式名加说明，例如 `full (cTGP 150 W + Dynamic Boost to 175 W)`；`auto` 显示为 `Auto (follow power profile)`。机型没有功耗控制方式时显示 `not on this machine`；机型配置被拒绝时显示 `profile error`，调整该行会显示具体错误；状态里完全没有模式（例如工具缺失）时显示 `unavailable`。已配置的模式不在机型配置提供的列表中时同样显示 `profile error`，从它切换的下一项是 `auto`。模式为 `auto` 时，修改 `power_profile` 会重新应用（`gpu-power-apply`）。
- **NVIDIA Dynamic Boost (nvidia-powerd)**（`nvidia_powerd`）：在 `/usr/bin/nvidia-powerd` 已安装时，通过 1 号进程启停 `service_nvidia_powerd="/usr/bin/nvidia-powerd"`。

在「设置」中切换机型配置（`System -> About This System -> Machine profile`）时，只要新的或之前的机型配置设有 `gpu_power_method`，就会应用 GPU 功耗配置（`gpu-power-apply`），之前的驱动随之移除；`driver_packages` 有变化时会同步宿主软件包（`pkg-sync`），编译新机型的驱动并移除旧机型的驱动，有驱动无法编译时任务会失败并说明原因；`boot_cmdline` 或 `boot_devicetree` 有变化时会重建启动镜像。

命令行接口：

```sh
locachy-gpu-power status [--json]
locachy-gpu-power apply [auto|MODE]     # MODE：机型配置提供的模式之一
locachy-gpu-power nvidia-powerd on|off
locachy-gpu-power remove
```

`status --json` 报告 `method`（未设置时为 `none`）、`driver`、`module`、`modes`（`{name, label, params}` 列表）、`mode`、`effective_mode`、`params`（当前生效模式的参数）、`module_loaded`、`modprobe_configured`、`applied_module`、`applied_package`、`applied_module_loaded`、`unloaded_module`（上次切换或移除时卸载的旧模块）、`stale_module`（仍与当前机型配置不同、且已加载或卸载失败的旧模块）、`unload_error`、`error`（机型配置与已应用记录都有效时为空，否则退出码为 1）、`nvidia_powerd`、`nvidia_powerd_service` 和 `nvidia_powerd_available`。
