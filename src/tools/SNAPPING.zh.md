# 多屏窗口边缘分屏

[English](SNAPPING.md)

## 拖窗跨屏边缘停留

上游 labwc 的 `screenEdgeStrength` 仅对窗口矩形边缘施加阻力，不在屏幕交界处拦住光标。`pkgbuilds/labwc-locachy/inner-edge-hold.patch` 在交互式移动浮动窗口时提供内边缘停留：

- 交互式拖动浮动窗口跨过相邻屏幕交界时，光标在原屏幕边缘停留 750 毫秒（`<snapping><innerEdgeHold>750</innerEdgeHold></snapping>`；设为 `0` 关闭）。
- 停留期间松手触发原屏幕的半屏分屏；继续推动超过 750 毫秒穿过交界进入相邻屏幕；反向拉回立即取消停留。
- 普通指针移动和调整窗口大小不受影响。

## 从左上角打开窗口概览

指针移近屏幕左上角时，角落会亮起主题强调色，越近越亮，与 KDE 相同。
把指针抵住角落继续推，即可打开或关闭窗口概览。

在 **设置 → 输入和输出 → 显示和监视器** 中，**左上角打开窗口概览** 提供 **关闭**、**75 毫秒**、
**150 毫秒**、**250 毫秒**（默认）和 **300 毫秒**。更改立即生效。
此选项保存在 `/etc/locachy/rc.conf` 中，默认值为 `overview_corner_hold_ms="250"`，
也可写成 `off` 或 50 到 300 之间的整数。关闭此选项不影响概览按钮和快捷键。

## 测试

```sh
bash tools/test-bar-corner.sh /tmp/locachy-corner-unit
LOCACHY_TEST_LABWC=/path/to/labwc bash tools/test-snapping.sh /tmp/locachy-inner --inner-edge
LOCACHY_TEST_LABWC=/path/to/labwc bash tools/test-snapping.sh /tmp/locachy-corner --corner
LOCACHY_TEST_LABWC=/path/to/labwc bash tools/test-snapping.sh /tmp/locachy-geometry
```
