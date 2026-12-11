# 机型设备固件（`locachy-firmware`）

[English](MACHINE-FIRMWARE.md)

LOCachy 在 `/usr/local/share/locachy/machines/` 下为各机型提供声明式的设备固件包支持。机型配置只声明所包含的固件包名称，每个固件包声明原厂镜像的校验和、补丁变体、与系统配置的对应条件以及刷写工具元数据。`locachy/` 仓库与已安装系统均**不携带任何专有 `.bin` 固件镜像**——在构建或刷写任何变体之前，必须先由用户导入并校验本地原厂镜像。

## 设计原则

- **仓库不含专有 `.bin` 镜像。** 固件包只包含元数据与补丁声明（`firmware.conf`），绝不随仓库分发厂商二进制固件。
- **通用框架，不写死机型。** 代码中不出现具体机型、控制器或固件包名；所有信息都来自 `machines/<profile>.conf` 与 `machines/<pkg>/firmware.conf`。
- **绝不自动刷写。** 无论开机、`settings --apply` 还是修改 `/etc/locachy/rc.conf` 中的设置，都不会自动向设备刷写固件。刷写只能在用户核对包名、变体名称与完整 SHA-256 并明确确认后，经由 `locachy-jobs` 在 `/run/locachy/firmware.lock` 锁保护下执行。

## 机型配置与固件包结构

机型配置（`src/machines/<profile>.conf`，安装到 `/usr/local/share/locachy/machines/`）用空格分隔声明一个或多个设备固件包目录：

```sh
device_firmware="<pkg> ..."
```

每个固件包位于 `src/machines/<pkg>/`，包含一个 `firmware.conf` 文件，由严格的 `KEY="value"` 解析器读取（绝不作为 shell 脚本执行）：

| 键 | 含义 |
|---|---|
| `description` | 该设备固件包的简短英文说明。 |
| `flasher` | 用于探测、离线校验与写入设备的刷写后端或命令。 |
| `ac_required` | 刷写前是否要求接通交流电源（`1` / `0`）。 |
| `stocks` | 可选的空格分隔原厂固件基线 ID 列表（适用于同一设备存在多个已知原厂版本的情形）。声明后改用下方带 `_<rev>` 后缀的键，不再使用无后缀的 `stock_sha256` / `sha256_<v>`。 |
| `stock_sha256` / `stock_sha256_<rev>` | 未修改原厂镜像必须匹配的 64 位小写 SHA-256 摘要（同包内各基线不可重复）。 |
| `stock_size` / `stock_size_<rev>` | 未修改原厂镜像的精确字节数（未单独指定 `stock_size_<rev>` 时沿用公共 `stock_size`）。 |
| `stock_label` / `stock_label_<rev>` | 可选的原厂基线显示名称（声明 `stocks` 且未指定时默认使用 `<rev>`）。 |
| `source_note` | 简短说明用户如何获取原厂镜像（例如厂商更新包或已有备份）。 |
| `variants` | 空格分隔的变体名列表（必须包含 `stock`）。 |
| `label_<v>` | 在界面与命令行中显示于变体 `<v>` 旁的简短英文说明。 |
| `patch_<v>` / `patch_<v>_<rev>` | 生成变体 `<v>` 时应用于原厂镜像的字节补丁，格式为 `0xOFFSET:OLD->NEW`（`stock` 变体禁止设置补丁）。应用前会逐字节核对原厂镜像在对应偏移处的 `OLD` 字节。 |
| `sha256_<v>` / `sha256_<v>_<rev>` | 变体 `<v>` 生成镜像必须匹配的 64 位小写 SHA-256 摘要（声明 `stocks` 时每个基线均须显式提供）。 |
| `hw_id_<v>` / `hw_id_<v>_<rev>` | 可选的实时硬件版本标识，对应刷写工具 `--check` 输出的 `HW_ID\t<id>`（同一原厂基线下各变体不可重复）。声明后，`device-flash` 会在刷写前核对实时版本（拒绝未知出厂批次），并在刷写后回读确认目标变体已启动生效。 |
| `hw_id_recovery` | 可选的空格分隔恢复态硬件标识列表（例如上次刷写中断留下的引导恢复状态）；仅允许在刷回 `stock` 变体时放行。 |
| `when_<v>` | 可选条件（`KEY=val1|val2`，多键以逗号分隔；空选项匹配未设置或空值），按当前分层生效的 `rc.conf` 求值，用于标示哪一个变体与当前系统设置相匹配。 |

### `make.sh` 安装规则

`make.sh` 会将 `src/machines/*.conf` 以及所有包含 `dkms.conf` 或 `firmware.conf` 的 `src/machines/*/` 子目录安装到 `/usr/local/share/locachy/machines/`：

- 目录权限为 `0755`。
- 普通文件权限为 `0644`。
- 符号链接及其他非常规文件一律跳过。
- 既不含 `dkms.conf` 也不含 `firmware.conf` 的子目录会给出提示并跳过。

## 本地原厂镜像导入与校验

在检查或刷写固件包之前，用户需先导入一份本地原厂镜像：

- 导入任务（`fw-device-import`）使用 `locachy-jobs` 在受理请求时暂存的文件副本（普通文件、不跟随符号链接，执行前按字节数与 SHA-256 复核；见 [JOBS.zh.md](JOBS.zh.md)）。
- `locachy-firmware device-import` 计算镜像 SHA-256，在所有已声明的 `stock_sha256` / `stock_sha256_<rev>` 中唯一识别对应的原厂基线，核对精确字节数（`stock_size` / `stock_size_<rev>`），再调用固件包声明的刷写工具执行 `--dry-run` 校验。未登记的未知原厂版本一律拒绝，绝不尝试按特征码盲改补丁。
- 全部校验通过后，镜像才会保存到：
  ```
  /var/lib/locachy/firmware/<pkg>/stock.bin
  ```
  权限为 `0600`，属主为 `root:root`。
- 之后每次生成变体时，都会重新读取并哈希 `stock.bin` 以复核对应的原厂基线与字节数，验证该基线对应的 `patch_<v>` / `patch_<v>_<rev>` 中每一处的 `OLD` 字节，应用补丁，并核对输出镜像的 `sha256_<v>` / `sha256_<v>_<rev>`，全部无误后才交给刷写工具。

## 界面、命令行与系统任务

### `firmware` 界面（「机型固件」/ Machine Firmware 标签页）

`firmware` 程序提供 **机型固件**（Machine Firmware）标签页，列出当前机型配置 `device_firmware` 声明的每个固件包、原厂镜像的导入与基线校验状态、与当前 `rc.conf` 匹配的推荐变体（`when_<v>`），以及所有可用变体。

- 导入原厂镜像时提示输入本地文件路径，并提交 `fw-device-import` 任务。
- 检查设备时提交 `fw-device-check` 任务（执行只读设备探测，不写入闪存）。
- 刷写变体时必定弹出明确确认界面，完整展示固件包名、所选变体、已校验的原厂基线名称（若声明了基线名）与待写入镜像的完整 64 位 SHA-256 摘要；只有用户确认后才提交 `fw-device-flash` 任务。

### 命令行（`locachy-firmware`）

```sh
locachy-firmware device-list
locachy-firmware device-info <pkg> <variant>
locachy-firmware device-import <pkg> <file>
locachy-firmware device-check <pkg>
locachy-firmware device-flash <pkg> <variant>
```

### 系统任务（`locachy-jobs`）

所有写入或访问设备硬件的机型固件操作都通过 `locachy-jobs` 在 **`firmware`** 领域中运行（由 `/run/locachy/firmware.lock` 串行保护，不占用 `/run/locachy/pkg.lock`）：

| 任务种类 | 命令 | 说明 |
|---|---|---|
| `fw-device-import` | `locachy-firmware device-import` | 受理时将 `<file>` 复制到 `/run/locachy/jobs/ID.input`（`0600`，属 root）；核对 `stock_size`、`stock_sha256` 并通过 `--dry-run` 校验后，安装到 `/var/lib/locachy/firmware/<pkg>/stock.bin`。 |
| `fw-device-check` | `locachy-firmware device-check` | 执行固件包的只读设备探测（`--check`），不向闪存写入数据；若刷写工具输出 `HW_ID\t<id>`，会将结果记录到 `/var/lib/locachy/firmware/<pkg>/last-check.json`（`0600`）并标明当前运行的变体。 |
| `fw-device-flash` | `locachy-firmware device-flash` | 写入设备前再次校验原厂镜像、实时硬件版本（若声明了 `hw_id_*`）、补丁、`sha256_<v>` 以及交流电源状态（`ac_required`），写入完成后再回读实时硬件版本确认目标变体生效。 |

任务队列机制、镜像副本暂存规则及关机等待行为详见 [JOBS.zh.md](JOBS.zh.md)。

## 示例：GPD Pocket 3 触摸板（`machines/gpd-pocket3-touchpad/`）

GPD Pocket 3 的内置触摸板向 Linux 上报为标准 USB HID 鼠标而非触摸板，单指轻触由触摸板控制器固件直接转为 `BTN_LEFT`（见 [TOUCHPADS.zh.md](TOUCHPADS.zh.md)）。由于 libinput 无法拦截硬件层合成的轻触事件，若要在保留实体按键的同时关闭轻触点击，需要刷写控制器固件变体。

该机型配置声明 `device_firmware="gpd-pocket3-touchpad"`，`machines/gpd-pocket3-touchpad/firmware.conf` 基于用户导入的原厂镜像（基线 `a305a108`）定义两个变体：

- **仅指点变体**（`when_<v>` 匹配 `touchpad_clicks=pointing`）：对已校验的原厂镜像应用 2 字节补丁 `0x14d5:d1->e0 0x0e9c:12->92`——既关闭硬件轻触点击并保留光标移动与实体按键，又将控制器只读 I2C 版本寄存器（`0x1D`）标记为 `92`（`hw_id_notap_a305a108="92"`），使设备探测能实时区分原厂与补丁版，并按 `sha256_<v>_<rev>` 校验生成结果。
- **原厂恢复变体**（`when_<v>` 匹配 `touchpad_clicks=tap|press`，或 `touchpad_clicks` 未设置/默认值时）：写回未修改的已校验 `stock.bin`（`hw_id_stock_a305a108="12"`），恢复出厂轻触行为；`hw_id_recovery="00"` 允许在上次刷写中断时通过 `stock` 恢复，同时拒绝向未知原厂版本刷入补丁变体。

修改 **设置 → 输入和输出 → 鼠标和触摸板 → 触摸板点击** 只会更新 `/etc/locachy/rc.conf` 中的 `touchpad_clicks`，并在 **firmware → 机型固件** 中反映当前匹配的变体，绝不会自动刷写控制器；需要用户手动打开 `firmware`，核对包名、变体与完整 SHA-256 后再确认执行 `fw-device-flash`。
