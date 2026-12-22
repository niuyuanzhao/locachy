# libva-intel-driver VPP BT.709 色域标准补丁

## 行为说明

`libva-intel-driver` 软件包在 Arch 官方 `libva-intel-driver` 配方基础上应用 `vpp-bt709.patch`。

在 `intel-vaapi-driver`（`i965`）中，Gen7/Gen8/Gen9 后处理 YUV→RGB 着色器初始化（`gen7_pp_plx_avs_initialize()` 与 `gen8_pp_plx_avs_initialize()`）已经能按 `src_surface->flags & VA_SRC_COLOR_MASK` 从 `i965_yuv_coefs.c` 加载 BT.601、BT.709 或 SMPTE 240M 矩阵系数；但 VPP 入口（`i965_proc_picture_fast()` 与 `i965_proc_picture()`）从未将 `VAProcPipelineParameterBuffer.surface_color_standard` 写入 `src_surface.flags`，`i965_QueryVideoProcPipelineCaps()` 也只声明了 `VAProcColorStandardBT601`。因此在旧款 Intel 核显上走零拷贝 VA-API VPP 时，BT.709 码流（例如扩展屏 H.264 视频）会被固定按 BT.601 转换，导致饱和色彩与彩色边缘整体偏色。

`vpp-bt709.patch` 在 `i965_proc_picture_fast()` 与 `i965_proc_picture()` 中将 `pipeline_param->surface_color_standard`（`VAProcColorStandardBT601`、`VAProcColorStandardBT709`、`VAProcColorStandardSMPTE240M`）映射到 `src_surface.flags`，并在 `i965_QueryVideoProcPipelineCaps()` 中声明这三种色域标准。上游合并同类修复后即移除本补丁。

## 验证命令

```sh
src/tools/test-libva-intel-driver.sh
```

参考：[intel-vaapi-driver](https://github.com/irql-notlessorequal/intel-vaapi-driver)、[Arch 配方](https://gitlab.archlinux.org/archlinux/packaging/packages/libva-intel-driver)。
