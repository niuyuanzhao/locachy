# bluetui rfkill 补丁

[English](BEHAVIOR.md)

`bluetui` 软件包在 Arch 官方 `bluetui` 打包配方之上应用 `rfkill-skip-unreadable.patch`。适配脚本还把虚拟构建依赖 `cargo` 改为带最低版本的 `rust`：Rust 2024 至少需要 1.85，而 `rustup` 提供的只是未标版本的入口，新的构建用户目录中没有默认工具链。

bluetui 启动时读取 `/sys/class/rfkill` 中每个条目的 `type`（蓝牙条目还读取 `state`），以便在蓝牙无线电被软件或硬件屏蔽时给出提示。在 bluetui 0.8.3 中，遇到第一个无法读取的条目时这项检查就会结束。条目所属设备位于另一个网络命名空间时便无法读取：移入 `locachy-net` 的无线网卡会在主机的 sysfs 中留下一个悬空链接。排在它之后、已被屏蔽的蓝牙无线电于是不会被报告，bluetui 照常启动，却不说明为何找不到适配器。0.8.2 及更早版本遇到同样的错误会在启动时直接退出。

补丁跳过 `type` 或 `state` 无法读取的条目，可读条目的软件屏蔽与硬件屏蔽提示保持不变，其余行为不变。上游合入修复后即删除此补丁。

## 测试

```sh
src/tools/test-bluetui.sh RESULT_DIRECTORY
```

参考：[bluetui](https://github.com/pythops/bluetui)、[`src/rfkill.rs`](https://github.com/pythops/bluetui/blob/v0.8.3/src/rfkill.rs)、[sysfs-class-rfkill](https://www.kernel.org/doc/Documentation/ABI/stable/sysfs-class-rfkill)、[Arch 打包配方](https://gitlab.archlinux.org/archlinux/packaging/packages/bluetui)。
