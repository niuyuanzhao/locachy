# libva-intel-driver VPP BT.709 color standard patch

## Behaviour

The `libva-intel-driver` package applies `vpp-bt709.patch` over the official Arch `libva-intel-driver` recipe.

In `intel-vaapi-driver` (`i965`), the Gen7/Gen8/Gen9 post-processing YUV-to-RGB shader setup (`gen7_pp_plx_avs_initialize()` and `gen8_pp_plx_avs_initialize()`) already loads BT.601, BT.709, or SMPTE 240M matrix coefficients from `i965_yuv_coefs.c` based on `src_surface->flags & VA_SRC_COLOR_MASK`. However, the VPP entrypoints (`i965_proc_picture_fast()` and `i965_proc_picture()`) never forward `VAProcPipelineParameterBuffer.surface_color_standard` into `src_surface.flags`, and `i965_QueryVideoProcPipelineCaps()` only advertises `VAProcColorStandardBT601`. As a result, zero-copy VA-API VPP on legacy Intel GPUs silently converts BT.709 streams (such as extended-display H.264 video) using BT.601 coefficients, shifting saturated colors and colored edges.

`vpp-bt709.patch` maps `pipeline_param->surface_color_standard` (`VAProcColorStandardBT601`, `VAProcColorStandardBT709`, `VAProcColorStandardSMPTE240M`) into `src_surface.flags` in `i965_proc_picture_fast()` and `i965_proc_picture()`, and advertises all three standards in `i965_QueryVideoProcPipelineCaps()`. Drop this overlay once upstream wires `surface_color_standard` in VPP and advertises `VAProcColorStandardBT709`.

## Verification

```sh
src/tools/test-libva-intel-driver.sh
```

References: [intel-vaapi-driver](https://github.com/irql-notlessorequal/intel-vaapi-driver), [Arch recipe](https://gitlab.archlinux.org/archlinux/packaging/packages/libva-intel-driver).
