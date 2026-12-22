# gamescope 实时几何 ConfigureNotify 补丁

## 行为说明

`gamescope` 软件包在 Arch 官方 `gamescope` 配方基础上应用 `configure-live-geometry.patch`。

在 gamescope 3.17.3（上游提交 `c9bd95e340`、PR #2629）中，`configure_request()` 将收到的 `ConfigureRequest` 与本地缓存的 `w->xwayland().a` 属性比较，并在判定为无变化请求时用缓存尺寸发回合成的 `ConfigureNotify`。当 gamescope 刚通过 `XResizeWindow()` 异步放大窗口（例如把 Steam 大屏幕模式初始 `1280x800` 窗口放大到 `1920x1200` 全屏输出）时，在 Xwayland 回传 `ConfigureNotify` 之前，`w->xwayland().a` 仍停留在旧尺寸；若客户端此时发出 `ConfigureRequest`，gamescope 会在真实 `ConfigureNotify(1920, 1200)` 之后再发一条过期的合成 `ConfigureNotify(1280, 800)`，导致客户端只渲染在屏幕左上角，而 gamescope 会忽略自己发出的合成事件并误以为窗口已是全屏。

`configure-live-geometry.patch` 在 `configure_request()` 调用 `XConfigureWindow()` 前先通过 `XGetWindowAttributes()` 读取 X 服务器的实时几何（与 `DetermineAndApplyFocus()` 中的做法一致），按实时属性判定无变化请求并填充合成 `ConfigureNotify`。上游修复该问题后即移除本补丁。

## 验证命令

```sh
src/tools/test-gamescope.sh
```

参考：[gamescope](https://github.com/ValveSoftware/gamescope)、[提交 `c9bd95e340`](https://github.com/ValveSoftware/gamescope/commit/c9bd95e340)、[Arch 配方](https://gitlab.archlinux.org/archlinux/packaging/packages/gamescope)。
