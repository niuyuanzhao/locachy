# bluetui rfkill patch

[中文](BEHAVIOR.zh.md)

The `bluetui` package applies `rfkill-skip-unreadable.patch` over the official Arch `bluetui` recipe. Its adapter also replaces the virtual `cargo` build dependency with a versioned `rust` dependency: Rust 2024 needs at least 1.85, and `rustup` provides an unversioned shim with no toolchain in a clean build home.

At start, bluetui reads `type` (and, for Bluetooth, `state`) of every entry in `/sys/class/rfkill` to say when the Bluetooth radio is soft or hard blocked. In bluetui 0.8.3 the first entry it cannot read ends that check. An entry is unreadable when its device sits in another network namespace: a wireless phy moved into `locachy-net` leaves a dangling link in the host's sysfs. A blocked Bluetooth radio listed after it is then not reported, and bluetui starts without saying why it finds no adapter. Up to 0.8.2 the same error ended bluetui at start.

The patch skips an entry whose `type` or `state` cannot be read and keeps the soft-block and hard-block messages for the readable ones. Nothing else changes. The patch is dropped once upstream carries the fix.

## Tests

```sh
src/tools/test-bluetui.sh RESULT_DIRECTORY
```

References: [bluetui](https://github.com/pythops/bluetui), [`src/rfkill.rs`](https://github.com/pythops/bluetui/blob/v0.8.3/src/rfkill.rs), [sysfs-class-rfkill](https://www.kernel.org/doc/Documentation/ABI/stable/sysfs-class-rfkill), [Arch recipe](https://gitlab.archlinux.org/archlinux/packaging/packages/bluetui).
