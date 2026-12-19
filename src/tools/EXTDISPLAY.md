# LOCachy Extended Display

`extdisplay` turns a LOCachy computer into an extended display for another computer over a Thunderbolt/USB4 link. The sender creates a virtual display, streams it to LOCachy, and forwards LOCachy keyboard, trackpad, mouse, multi-touch touchscreen, and stylus pen input back to the sender.

## Components

| File | Role |
|---|---|
| `progs/extdisplay.c` | Frontend: screen output (non-blocking DRM page-flip + multi-plane dma-buf), keyboard, pointer, multi-touch, and tablet pen forwarding, session lifecycle. |
| `progs/extdisplay-worker.c` | Sandboxed worker (`nobody`, Landlock, seccomp): framing, JSON, and video decoding. |
| `progs/extdisplay-protocol.[ch]` | Framing, capability negotiation (`h264`/`hevc420`/`hevc444`/`hevc`, `touch`/`tablet`), and control/input messages. |
| `progs/extdisplay-decode.[ch]` | FFmpeg (`libavcodec`, `libavutil`, `libswscale`) H.264/HEVC decoding, VA-API hardware capability probing, and multi-plane VPP dma-buf export. |
| `progs/extdisplay-ipc.h`, `progs/extdisplay-client.c` | `SOCK_SEQPACKET` IPC with sealed read-only memfd frames. |
| `progs/extdisplay-setup.[ch]` | Pairing and link status client. |
| `progs/extdisplay-broker.c`, `extdisplay-broker-net.c`, `extdisplay-broker-pump.c`, `extdisplay-broker-tls.c`, `extdisplay-broker.h`, `extdisplay-broker-protocol.h` | Broker: Thunderbolt interface lease in an isolated network namespace, discovery helper, and TLS 1.2 PSK listener. |
| `progs/extdisplay-advertise.c`, `extdisplay-discovery.[ch]` | Interface-scoped mDNS/DNS-SD discovery publisher on the leased Thunderbolt link. |
| `base/include/input-raw.h`, `base/input-raw.c` | Raw keyboard event queue. |

## Installation and Hardware Acceleration

Enable **Extended display (extdisplay)** in **Settings → Software & Updates → Optional Components** on LOCachy (requires FFmpeg, json-c, Avahi, and OpenSSL).

- On Linux, `extdisplay-worker` queries VA-API VLD entrypoints (`libva` + `libva-drm`) and initializes `libgbm` over a pre-opened `/dev/dri/renderD*` descriptor before entering its Landlock + seccomp sandbox. Decoded frames convert through `VA-API VPP` into `libgbm` scanout buffers (`GBM_BO_USE_SCANOUT | GBM_BO_USE_LINEAR`, imported via `DRM_PRIME_2`, with fallback to VA-allocated surfaces if the import is refused; the libgbm path is measured on Intel xe) and present via non-blocking `DRM_IOCTL_MODE_PAGE_FLIP` (falling back to synchronous `SETCRTC` with a single startup log if page-flip is refused). `hello.videoCaps` advertises exact hardware profiles (`h264`, `hevc420` when `VAProfileHEVCMain` VLD is present, `hevc444` and legacy `hevc` only when `VAProfileHEVCMain444` VLD is present), so GPUs without 4:4:4 hardware decode use hardware 4:2:0 (`hevc420` / `h264`) rather than falling back to slow CPU 4:4:4 decoding. On `nouveau`, `nvidia-drm`, `simpledrm`, or VMs without VA-API, it uses sandboxed CPU decoding, FFmpeg `libswscale` (`SWS_BILINEAR | SWS_FULL_CHR_H_INT | SWS_ACCURATE_RND`), sealed `MADV_HUGEPAGE` `memfd` frames, and double-buffered `DRM_IOCTL_MODE_PAGE_FLIP` scanout.
- During installation, `extdisplay` setup, and updates, `locachy-pkg` automatically scans `/sys/class/drm` and PCI display controllers to install the matching VA-API/Vulkan drivers for each machine's GPU (`intel-media-driver` on Intel Gen8+, `libva-intel-driver` on Intel Gen4–7.5, `mesa` on AMD/Nouveau, `libva-nvidia-driver` on proprietary NVIDIA, and per-GPU packages on dual-GPU Optimus/MX laptops).
- **Settings → Input & Output → Extended display video** (`extdisplay_decode` in `rc.conf`: `"auto"`, `"hw"`, or `"sw"`) chooses the decoding. `"auto"` offers the hardware-decoded codecs when VA-API decodes any (GPU decoding is used with one output, where its dma-bufs are scanned out) and otherwise software H.264 and HEVC 4:2:0. `"hw"` is hardware only, whatever the outputs: it offers exactly the codecs VA-API decodes, and when there is no render node or VA-API decodes neither H.264 nor HEVC, the session is refused and the setup screen says why. `"sw"` decodes on the CPU in the sandbox only.

On macOS, install the companion sender service from the `niuyuanzhao/locachy` Homebrew tap:

```sh
brew tap niuyuanzhao/locachy
brew install locachy-macos-sender
brew services start locachy-macos-sender
```

## Connection and Display Negotiation

Thunderbolt/USB4 networking works over a direct cable or through a compatible Thunderbolt/USB4 hub, dock, or daisy chain.

When `extdisplay` is opened on LOCachy:

1. `extdisplay-broker` moves the verified `thunderbolt-net` interface into an isolated network namespace, configures link-local IPv6, and starts `extdisplay-advertise` to publish `_locachy-ext._tcp.local.` with a fresh per-session 128-bit PSK on that link. While it waits, the screen names who may connect: each paired host by the name it was paired under (`locachy-pair`), and "a new host" while the link still offers the session code (`extdisplay_paired_only="0"`); with no paired host it says "a host".
2. The macOS background service discovers the advertisement on the Thunderbolt link and dials `TLS_PSK_WITH_AES_128_GCM_SHA256` (identity and ALPN `locachy-extdisplay-v1`) automatically.
3. The receiver sends `hello` with its physical panel dimensions (`pixelsWide × pixelsHigh`), scale, sanitized `host` and `model` identifiers, exact hardware-backed video codecs (`h264`, `hevc420`, `hevc444`, `hevc`), and input capabilities (negotiating `"touch"`, `"tablet"`, `"capsLock"` and `"screenState"` alongside the five core input capabilities).
4. From the receiver's reported panel dimensions, the sender automatically computes HiDPI scaling presets and synthetic physical geometry for any mainstream aspect ratio and panel resolution (exposing 5 proportional steps in System Settings → Displays **Larger Text ↔ More Space**, with 1:1 HiDPI and 1:1 native modes), and persists each machine's choice by `(host, model, pixelsWide × pixelsHigh)` in `~/Library/Application Support/LOCachy/display-modes.json`. At `1:1` modes, frames stream untouched; at scaled modes, the sender captures at backing resolution and applies Apple `MetalPerformanceShaders` (`MPSImageLanczosScale`) downscaling before streaming at the panel's physical resolution.

## Session Behavior

While the link is active:

- All keyboard input (including `Super+Space`, `Super+Esc`, `Super+L`, `Ctrl+Alt+Del`, `Ctrl+Q`, `Esc`, `q`, volume/brightness, and `Ctrl+Alt+F12`), trackpad gestures, and mouse movements are forwarded to the sender via exclusive raw keyboard routing (`BASE_RAW_EXCLUSIVE`), with no local keyboard exceptions.
- When `"capsLock"` is negotiated, macOS is the sole Caps Lock authority: `capsLockState` broadcasts Mac's real Caps Lock state to all connected receivers (updating local keyboard state and LEDs without touching Num Lock), and pressing Caps Lock on a receiver sends `capsLockToggle` without flipping local state ahead of Mac's confirmation.
- When `"screenState"` is negotiated, the sender reports its own screen after `streamConfig`: `{"type":"screenState","on":false}` while the Mac's displays sleep or its session is locked, `"on":true` when they are back. The receiver's panel follows it: the panel turns off (connector DPMS on the leased outputs) and shows no pictures, while keyboard, pointer, touch and pen input still go to the sender, so a key pressed here wakes the Mac and the panel comes back with it. The link, the sleep inhibitor and the idle-lock deferral stay as they are. If a connector refuses DPMS, the receiver logs the reason and keeps its last picture. A receiver or sender without it never negotiates it, and its panel keeps the last picture as before.
- When the sender accepts `"touch"` and `"tablet"`, direct touchscreen multi-touch frames (1-finger tap/drag/long-press right-click, 2-finger pan/scroll, 2-finger pinch zoom) and active stylus pen events (proximity in/out, pen/eraser switching, sub-pixel position, pressure, X/Y tilt, hover distance, rotation, barrel buttons, with stylus-proximity palm rejection) map strictly onto the extended display's bounds while relative mice/touchpads continue roaming across all displays.
- Local keyboard actions (Home, Search, Lock, Ctrl+Alt+Del) and three-finger home/switch swipes are suppressed while the live extended display is focused (`base_session_hold`); the physical power button and lid switch remain handled out of band by process 1.
- Closing the lid force-exits `extdisplay` (stopping the worker and returning the Thunderbolt interface lease before sleep, without auto-reconnecting) and applies the union of the lid-close and cable-unplug lock rules.
- Idle auto-lock is deferred while the live extended display is shown, and takes effect immediately once the cable is unplugged or the session closes.
- When the cable is unplugged or the sender restarts, the session ends and `extdisplay` returns to the waiting state, reconnecting automatically when a cable link returns without rebooting or relaunching. The setup screen shows why the last session ended until the next session, `Enter` or `F5`; when the reason cannot change by trying the same link again (no decoder, hardware-only decoding unavailable), automatic pairing waits for `Enter`, `F5` or a changed link. While waiting, `Esc` cancels pairing, `Super+Esc` goes home, and `Ctrl+Q` quits.
- While `extdisplay` is open, an attempt that ends (cancel, timeout, a failed handshake, a closed session) while the cable keeps carrier keeps the interface in its session namespace for the next attempt; quitting `extdisplay`, unplugging the cable, or a lease that fails while it is prepared returns it to `locachy-net`. The firewall's Thunderbolt port is the one `extdisplay-broker --print-port` prints, the same definition the listener uses. The broker classes each refusal: `error retry TEXT` is one the frontend repeats on its own in a short burst (a lease still settling, a link not ready yet), `error TEXT` is final and shown.
- While `extdisplay` is open, its broker keeps the Thunderbolt/USB4 host controllers out of automatic suspend (`power/control` is `on`), so a replug is not missed while a controller sleeps; it returns them to `auto` when it exits. Nothing is held while `extdisplay` is closed. Separately, when a Type-C partner appears (`90-locachy-network.rules`) and a background Thunderbolt mode is on (`extdisplay_tb_shared="1"`, or `service_compute` with `compute_bind_tb="1"`), `network-client --wake-tb` makes one read-only wake of the host controllers through their sysfs attributes; it never writes `power/control`.

## Linux Host Sender (`locachy-extdisplay-send`)

Any LOCachy desktop can also act as the **sender** for another LOCachy receiver (such as a handheld or secondary laptop), using the exact same `locachy-extdisplay-v1` wire protocol (TLS 1.2 `PSK-AES128-GCM-SHA256`, ALPN `locachy-extdisplay-v1`):

- **Virtual display creation**: `labwc-locachy` (`locachy-vout`) exposes a root-only `$XDG_RUNTIME_DIR/locachy-vout.sock` interface forwarded via `labwc-control` (`virtual-add EXTD-...` / `virtual-remove EXTD-...`) so `locachy-extdisplay-send` creates a transient headless output beside existing physical displays without overwriting saved physical monitor profiles. You may also target an existing output with `--output NAME`.
- **Capture & low-latency encode**: captures the virtual output via `ext-image-copy-capture-v1` (`base/wl-capture.c`) and encodes 4-byte Annex-B H.264/HEVC access units (`progs/extdisplay-encode.c`, preferring VA-API → NVENC → software `libx264`/`libx265` with zero B-frames and inline parameter sets on every IDR).
- **Output-pinned remote input**: `zwlr_virtual_pointer_manager_v1` (pinned to the virtual output name across layout reloads by `labwc-locachy`'s `virtual-output-ipc.patch`) handles pointer, scroll, and single-finger touch input strictly clamped inside the virtual display; `zwp_virtual_keyboard_manager_v1` tracks held keys and releases all keys/buttons on `cancel` or disconnect.
- **Combined secondary display + native controller mode**: pass `--gamepad <hid-id>` with `--peer <peer_id>` to attach the receiver's game controller over `locachy-periph` (`tools/PERIPHERALS.md`) for the lifetime of the display session (turning a paired handheld into a secondary touch screen and controller: buttons, sticks, motion sensors and rumble through the handheld's own driver; its trackpads are not shared).

```sh
# Pair once with locachy-pair, or use the receiver's one-time 26-char Base32 code:
locachy-extdisplay-send <host[:27183]> --peer <peer_id> [--codec auto|h264|hevc] [--gamepad hid-0]
locachy-extdisplay-send <host[:27183]> --code XXXX-XXXX-XXXX-XXXX-XXXX-XXXX-XX
```

## Tests

```sh
src/tools/test-extdisplay.sh
src/tools/test-extdisplay-input.sh
src/tools/test-extdisplay-discovery.sh
src/tools/test-extdisplay-broker.sh
# Also wired in test-interaction-regressions.sh:
# extdisplay-encode (H.264/HEVC encode->decode round-trip), extdisplay-sender (TLS 1.2 PSK E2E)
```

Real DRM/compositor multi-display + VA-API/NVENC streaming from a Linux host to a physical handheld receiver remains to be verified on real hardware.
