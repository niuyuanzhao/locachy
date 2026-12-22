# LOCachy Extended Display

`extdisplay` turns a LOCachy computer into an extended display for another computer over a Thunderbolt/USB4 link or the local network. The sender creates a virtual display, streams it to LOCachy, and forwards LOCachy keyboard, trackpad, mouse, multi-touch touchscreen, and stylus pen input back to the sender.

## Components

| File | Role |
|---|---|
| `progs/extdisplay.c` | Frontend: screen output (non-blocking DRM page-flip + multi-plane dma-buf), keyboard, pointer, multi-touch, and tablet pen forwarding, session lifecycle. |
| `progs/extdisplay-worker.c` | Sandboxed worker (`nobody`, Landlock, seccomp): framing, JSON, and video decoding. |
| `progs/extdisplay-protocol.[ch]` | Framing, capability negotiation (`h264`/`hevc420`/`hevc444`/`hevc`, `touch`/`tablet`), and control/input messages. |
| `progs/extdisplay-decode.[ch]` | FFmpeg (`libavcodec`, `libavutil`, `libswscale`) H.264/HEVC decoding, VA-API hardware capability probing, and multi-plane VPP dma-buf export. |
| `progs/extdisplay-ipc.h`, `progs/extdisplay-client.c` | `SOCK_SEQPACKET` IPC with sealed read-only memfd frames. |
| `progs/extdisplay-setup.[ch]` | Pairing and link status client. |
| `progs/extdisplay-broker.c`, `extdisplay-broker-net.c`, `extdisplay-broker-pump.c`, `extdisplay-broker-tls.c`, `extdisplay-broker.h`, `extdisplay-broker-protocol.h` | Broker: Thunderbolt interface lease in an isolated network namespace, LAN listener in `locachy-net`, and one TLS 1.2 PSK lobby. |
| `progs/extdisplay-pair.[ch]` | Pairing by code: SPAKE2+ (Botan's C FFI), the sealed messages after it, and the credential handed to a sender (also when remembered on the cable). |
| `progs/extdisplay-advertise.c`, `extdisplay-discovery.[ch]` | Interface-scoped mDNS/DNS-SD discovery on the cable and eligible LAN links. |
| `base/include/input-raw.h`, `base/input-raw.c` | Raw keyboard event queue. |

## Installation and Hardware Acceleration

Enable **Extended display (extdisplay)** in **Settings → Software & Updates → Optional Components** on LOCachy (requires FFmpeg, json-c, Avahi, OpenSSL, and Botan; Botan provides the SPAKE2+ used for pairing by code).

- On Linux, `extdisplay-worker` queries VA-API VLD entrypoints (`libva` + `libva-drm`) and initializes `libgbm` over a pre-opened `/dev/dri/renderD*` descriptor before entering its Landlock + seccomp sandbox. Decoded frames convert through `VA-API VPP` (cropping explicitly to the visible frame via `surface_region`/`output_region`, and checking `vaQueryVideoProcPipelineCaps` so a driver that does not advertise the stream's input color standard falls back to CPU `libswscale` rather than using the wrong YUV matrix) into `libgbm` scanout buffers (`GBM_BO_USE_SCANOUT | GBM_BO_USE_LINEAR`, imported via `DRM_PRIME_2` or legacy `DRM_PRIME` as advertised by the driver, with fallback to VA-allocated surfaces if the import is refused; the libgbm path is measured on Intel xe) and present via non-blocking `DRM_IOCTL_MODE_PAGE_FLIP` (falling back to synchronous `SETCRTC` with a single startup log if page-flip is refused). `hello.videoCaps` advertises exact hardware profiles (`h264`, `hevc420` when `VAProfileHEVCMain` VLD is present, `hevc444` and legacy `hevc` only when `VAProfileHEVCMain444` VLD is present), so GPUs without 4:4:4 hardware decode use hardware 4:2:0 (`hevc420` / `h264`) rather than falling back to slow CPU 4:4:4 decoding. On `nouveau`, `nvidia-drm`, `simpledrm`, or VMs without VA-API, it uses sandboxed CPU decoding, FFmpeg `libswscale` (`SWS_BILINEAR | SWS_FULL_CHR_H_INT | SWS_ACCURATE_RND`), sealed `MADV_HUGEPAGE` `memfd` frames, and double-buffered `DRM_IOCTL_MODE_PAGE_FLIP` scanout.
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

1. `extdisplay-broker` moves the verified `thunderbolt-net` interface into an isolated network namespace, configures link-local IPv6, and starts `extdisplay-advertise` to publish `_locachy-ext._tcp.local.` on that link. While it waits, the screen names who may connect: each paired host by the name it was paired under (`locachy-pair`), and "a new host" while the link still offers the session code (`extdisplay_paired_only="0"`); with no paired host it says "a host".
2. The macOS background service discovers the receiver on the Thunderbolt link and connects using a stored credential or the advertised session code, as described below.
3. Once a host is selected to use the display, the receiver sends `hello` with its physical panel dimensions (`pixelsWide × pixelsHigh`), scale, sanitized `host` and `model` identifiers, exact hardware-backed video codecs (`h264`, `hevc420`, `hevc444`, `hevc`), and input capabilities (negotiating `"touch"`, `"tablet"`, `"capsLock"` and `"screenState"` alongside the five core input capabilities).
4. From the receiver's reported panel dimensions, the sender automatically computes HiDPI scaling presets and synthetic physical geometry for any mainstream aspect ratio and panel resolution (exposing 5 proportional steps in System Settings → Displays **Larger Text ↔ More Space**, with 1:1 HiDPI and 1:1 native modes), and persists each machine's choice by `(host, model, pixelsWide × pixelsHigh)` in `~/Library/Application Support/LOCachy/display-modes.json`. At `1:1` modes, frames stream untouched; at scaled modes, the sender captures at backing resolution and applies Apple `MetalPerformanceShaders` (`MPSImageLanczosScale`) downscaling before streaming at the panel's physical resolution.

### TLS v2 and DNS-SD

Update the sender and receiver together; v1 connections are refused. Both ends require TLS 1.2, `ECDHE-PSK-CHACHA20-POLY1305` (0xCCAC), groups `X25519:P-256`, and ALPN `locachy-extdisplay-v2`. There are no certificates, session tickets, resumption, renegotiation, or compression. Authentication uses a 16-byte PSK. Both ends check the negotiated profile before exchanging control or display messages.

- **Cable session code:** the 26-symbol Base32 `code` is a fresh 16-byte key for the current attempt. When the receiver accepts it, the sender uses the TLS identity `locachy-session`.
- **Paired host:** the sender generates a fresh 16-byte nonce for each connection. The TLS identity is `p` followed by the nonce and the first 16 bytes of `HMAC-SHA256(PSK, "locachy-extdisplay-identity" || nonce)`, both in lowercase hex (65 characters in total). The label has no separator or trailing NUL. The receiver compares the HMAC in constant time against all loaded peers and uses the matching PSK. The stored `extdisplay_identity` remains a record-format check; it is not sent.
- The advertisement has `pv=4` and `n`, a fresh 16-byte nonce in lowercase hex, and only these optional fields: `t0`, `t1`, `t2` and `code`. Each paired host contributes a tag: the first 8 bytes of `HMAC-SHA256(PSK, "locachy-extdisplay-tag" || n_bytes)` in lowercase hex. The tags are shuffled and concatenated, up to 15 per field, starting with `t0` and omitting empty fields. `code` appears only while the receiver accepts it. The instance name is random per attempt; neither the advertisement nor the TLS identity exposes a stable host ID.
- Discovery ignores unknown, duplicate, or malformed TXT fields. A matching tag selects the stored credential even if a code is also present. Otherwise the sender uses the code on the cable, or ignores the advertisement if there is no code. The sender recognizes a paired receiver by the matched credential, and an unpaired receiver by the current instance name.

## Local Network

Enable **Extended display over the network** under **Settings → Input & Output → Display & Monitor** (`extdisplay_lan="1"` in `rc.conf`; default `"0"`). Changes take effect while the receiver is open. It listens and advertises on eligible Ethernet or Wi-Fi interfaces with usable IPv6 link-local addresses. In the setup screen, `F2` shows the listening interfaces and port. `Esc` stops waiting on both the cable and the network; `Enter` or `F5` resumes listening.

- Up to four eligible interfaces are used; interfaces attached to a bridge are not used. While no host is waiting or showing, the advertisement periodically changes its random instance and nonce and picks up changes to paired hosts. Up to four LAN handshakes can run at once. Failed handshakes are rate-limited per source address and link.
- The firewall opens TCP port 27183 and mDNS only on those interfaces while listening. On a clean stop the openings are removed immediately; if the broker crashes, they expire within 60 seconds.
- Full-system Tor blocks LAN listening, including during an existing LAN session. The setup screen shows the refusal; when Tor turns off, listening can resume automatically if still enabled.
- Only hosts already paired for Extended display can connect over the network. The cable code is never published or accepted there. A new host can be paired there with an 8-digit code (see [Pairing a New Host](#pairing-a-new-host)).
- If the same paired host is reachable several ways, the cable is preferred, then a wired network interface, then a wireless one (listed as **cable**, **network** and **wireless network**). A host already showing moves to its better link without another countdown; a different host on a better network interface does not take over, only one on the cable does.
- On a wireless interface (one with `phy80211` or `wireless` under `/sys/class/net/IF`) the receiver publishes under an instance name of its own and adds `w=1`, so a sender that reaches the same receiver several ways uses the cable first, then a wired interface, then a wireless one.
- Every eligible network is used, including untrusted ones. Leave the switch off on networks where you do not want the receiver to advertise or accept connections.

## Choosing a Host

Only one host uses the screen at a time. Other authenticated hosts stay connected and wait without creating a display. With no session active, the setup screen lists the waiting hosts by name, shows their connection type, and marks the default. A host using the cable code appears as **New host**.

- An eligible cable connection gets the screen immediately if no session is active or if the current session is over the network. If multiple eligible cable hosts are already waiting, the default wins, then paired hosts, otherwise the first to arrive. A second cable host does not interrupt an active cable session unless it asks to take over. The one exception is a **New host** on the cable while nothing is shown: it gets a countdown first, so you can remember it (see [Pairing a New Host](#pairing-a-new-host)).
- For connections that do not get cable priority, the default is chosen if it is available; otherwise a sole eligible host is chosen. If several are eligible and none is the default, the receiver waits for you. When a countdown is shown, any key stops it. Press `Up` or `Down` to select a host, `Enter` to show it, or `D` to set a paired host as the default (press `D` again on that host to clear it).
- A waiting host can ask to take over. When a host gives up the display or is replaced, it will not be picked automatically again until it asks or you restart `extdisplay`. You can still select it yourself. After a session ends, the receiver waits ten seconds before making another timed choice; a takeover request, a cable with priority, or a manual selection can act immediately.
- The broker accepts up to eight connections at once; a ninth is closed at once. Each must finish its TLS handshake within 20 seconds, and a failed handshake closes only that connection. Three failures from one address within 60 seconds block that address for 60 seconds. An authenticated host is told straight away which host is showing (`held`, with an empty name when none is), and a waiting host may send nothing except `request`; anything else closes it. A host that takes over makes the receiver send the previous host `replaced` with the new host's name before closing it. The attempt times out only while no host is waiting or showing. TCP keepalive (5 s idle, 2 s interval, 3 probes) notices hosts that vanish.

Under **Settings → Input & Output → Display & Monitor**, next to the extended-display video settings:

| `rc.conf` key | Default | What it controls |
|---|---|---|
| `extdisplay_choose_seconds` | `"3"` | Countdown before an automatic timed choice, from 0 to 30 seconds, and before a new cable host is shown. `0` chooses immediately once the host is eligible, and shows a new cable host at once without offering to remember it. This does not override the ten-second pause after a session or delay a paired cable host. |
| `extdisplay_default_host` | `""` | The saved ID of a paired host allowed to use Extended display. Choose a host from the live list or choose **None**. |

## Pairing a New Host

A host without a stored credential can be paired from the receiver in two ways: with a code over the local network, or by remembering it the first time it connects over the cable with the session code. Both save it the same way, through `locachy-pair` with the Extended display scope only, and only after you confirm the name the host gave.

### With a code over the network

1. Turn on **Extended display over the network** and open `extdisplay`. Press `P` on the setup screen. If the receiver is not listening on the network, the screen says why instead of opening a window.
2. The screen shows an 8-digit code in large digits (for example `1234 5678`) and how long is left: "Type this code on the host within 1:59". The window is open for two minutes. While it is open, the network advertisement carries `pair=1` and the receiver's name; the code itself is never advertised or sent.
3. On the host, choose the receiver and type the code, with or without the space: **Pair with NAME…** in the macOS sender's menu, or `locachy-extdisplay-send --pair-code - --peers-dir DIR` on a Linux host (the code on standard input).
4. When the code matches, the receiver asks **Pair with NAME? Enter: pair   Esc: refuse**. `Enter` saves the host and sends it its credential; `Esc` refuses it and closes the window. Only one host at a time can wait for this answer; another host trying meanwhile is told to try again. If the host asking disconnects first, the code is shown again for the rest of the two minutes.
5. A wrong code shows **Wrong code (N of 5)** and the window stays open. After five wrong codes, or when the two minutes are up, the window closes. `Esc` stops pairing at any time, and turning off listening on the network closes the window too.

The outcome stays on the screen until the next action: **Paired with NAME**, **Pairing closed:** with the reason, or **Pairing failed:** with the broker's or `locachy-pair`'s message. Like the other messages on the setup screen, it can be selected with the pointer and copied with `Ctrl+C`.

The code is checked with SPAKE2+ (RFC 9383, P-256 with SHA-256) on the network port, so a wrong guess tells the guesser nothing about the right code, and each window allows five guesses. The saved credential is a new random 16-byte key from the receiver, never derived from the code. After a pairing the advertisement is renewed without `pair=1`, and the new host can connect as a paired host straight away.

### Remembering a new host on the cable

A host that connects over the cable with the session code appears as **New host**. When nothing is being shown and `extdisplay_choose_seconds` is above `0`, the receiver does not show it at once but counts down: **New host on the cable — showing it in N s.  R: remember it   Enter: show it now**.

- `Enter` shows it now. Any other key stops the countdown, as for other hosts; the host then waits in the list, and `R` on it still remembers it.
- `R` asks the host for its name, then **Remember NAME? Enter: remember   Esc: don't**. `Enter` saves it and gives the host its credential, so next time it connects as a paired host, over the cable or the network. `Esc` does not save it, also while the host is still being asked for its name. Either way the host is shown next; the current connection stays a session-code connection.
- If saving fails, or the host cannot keep a credential, the screen says why and the host is shown when the countdown runs out again.
- With `extdisplay_choose_seconds="0"`, a new cable host is shown at once and nothing is asked. A paired cable host is always shown at once. While a pairing window is open or you are answering **Remember NAME?**, the receiver makes no automatic choice.

## Session Behavior

While a host is using the display:

- All keyboard input (including `Super+Space`, `Super+Esc`, `Super+L`, `Ctrl+Alt+Del`, `Ctrl+Q`, `Esc`, `q`, volume/brightness, and `Ctrl+Alt+F12`), trackpad gestures, and mouse movements are forwarded to the sender via exclusive raw keyboard routing (`BASE_RAW_EXCLUSIVE`), with no local keyboard exceptions.
- When `"capsLock"` is negotiated, macOS is the sole Caps Lock authority: `capsLockState` broadcasts Mac's real Caps Lock state to all connected receivers (updating local keyboard state and LEDs without touching Num Lock), and pressing Caps Lock on a receiver sends `capsLockToggle` without flipping local state ahead of Mac's confirmation.
- When `"screenState"` is negotiated, the sender reports its own screen after `streamConfig`: `{"type":"screenState","on":false}` while the Mac's displays sleep or its session is locked, `"on":true` when they are back. The receiver's panel follows it: the panel turns off (connector DPMS on the leased outputs) and shows no pictures, while keyboard, pointer, touch and pen input still go to the sender, so a key pressed here wakes the Mac and the panel comes back with it. The link, the sleep inhibitor and the idle-lock deferral stay as they are. If a connector refuses DPMS, the receiver logs the reason and keeps its last picture. A receiver or sender without it never negotiates it, and its panel keeps the last picture as before.
- **Frames are paced by the receiver**, like the pull pacing of RFB/VNC: no frame rate is set per machine or per resolution. The receiver's `hello` carries `"frameAck":true`, and it answers every `video` message with exactly one `{"type":"frameShown"}`, in order, once it is done with it: the picture is on the screen (page flip or plane commit done), or it was dropped (it failed to decode, a newer picture replaced it first, or the panel is off). It is never sent earlier and never skipped. A sender that sees `frameAck` keeps at most two video messages without `frameShown` (`EXTDISPLAY_FRAME_WINDOW`: one on the wire or decoding, one queued). While that window is full it keeps capturing but holds only the newest picture, which goes out (as a keyframe when `kf` asked for one) as soon as a `frameShown` arrives; input echoes, `ping`/`pong`, `capsLockState`, `screenState`, `release` and `closing` are never held back. A `frameShown` that matches no frame, or comes without `frameAck` in `hello`, ends the session with that reason. A sender that does not know `frameAck` ignores `frameShown` and keeps its own frame rate.
- When the sender accepts `"touch"` and `"tablet"`, direct touchscreen multi-touch frames (1-finger tap/drag/long-press right-click, 2-finger pan/scroll, 2-finger pinch zoom) and active stylus pen events (proximity in/out, pen/eraser switching, sub-pixel position, pressure, X/Y tilt, hover distance, rotation, barrel buttons, with stylus-proximity palm rejection) map strictly onto the extended display's bounds while relative mice/touchpads continue roaming across all displays.
- Local keyboard actions (Home, Search, Lock, Ctrl+Alt+Del) and three-finger home/switch swipes are suppressed while the live extended display is focused (`base_session_hold`); the physical power button and lid switch remain handled out of band by process 1.
- Closing the lid force-exits `extdisplay` (stopping the worker and returning the Thunderbolt interface lease before sleep, without auto-reconnecting) and applies the union of the lid-close and cable-unplug lock rules.
- Idle auto-lock and display-off are deferred while `extdisplay` is open on a screen (both while waiting to connect and during a live session). If the idle-lock timeout elapses while `extdisplay` is open, the screen locks immediately without a grace period once `extdisplay` exits or leaves the screen.
- Unplugging the cable ends only the cable session or attempt. An active LAN session keeps running, and the receiver prepares the cable again when it returns. If the sender restarts, the receiver returns to waiting when that session ends. The setup screen shows why the last session ended until the next session, `Enter` or `F5`. A final local refusal (for example, no hardware decoder in hardware-only mode) pauses both listeners; `Enter`, `F5`, or a change to the cable link resumes both. `Esc` stops waiting on both and requires `Enter` or `F5` to resume. While waiting, `Super+Esc` goes home and `Ctrl+Q` quits.
- Closing one session returns to the waiting screen without ending the attempt. Rejecting a failed handshake does not end the wait. While `extdisplay` is open, an attempt that ends (for example, by cancelling or timing out without a waiting host) while the cable keeps carrier keeps the interface in its session namespace for the next attempt; quitting `extdisplay`, unplugging the cable, or a lease that fails while it is prepared returns it to `locachy-net`. The firewall's Thunderbolt port is the one `extdisplay-broker --print-port` prints, the same definition the listener uses. The broker classes each refusal: `error retry TEXT` is one the frontend repeats on its own in a short burst (a lease still settling, a link not ready yet), `error TEXT` is final and shown.
- While `extdisplay` is open, its broker keeps the Thunderbolt/USB4 host controllers out of automatic suspend (`power/control` is `on`), so a replug is not missed while a controller sleeps; it returns them to `auto` when it exits. Nothing is held while `extdisplay` is closed. Separately, when a Type-C partner appears (`90-locachy-network.rules`) and a background Thunderbolt mode is on (`extdisplay_tb_shared="1"`, or `service_compute` with `compute_bind_tb="1"`), `network-client --wake-tb` makes one read-only wake of the host controllers through their sysfs attributes; it never writes `power/control`.

## Linux Host Sender (`locachy-extdisplay-send`)

Any LOCachy desktop can also act as the **sender** for another LOCachy receiver (such as a handheld or secondary laptop), using the same TLS v2 profile. The Linux command takes a receiver address explicitly. While waiting to be chosen it shows the receiver's status; add `--request` to ask to take over. If the receiver switches to another host, the sender reports the switch and exits successfully. Press `Ctrl+C` (or send `SIGTERM`) to give up the display before exiting.

- **Virtual display creation**: `labwc-locachy` (`locachy-vout`) exposes a root-only `$XDG_RUNTIME_DIR/locachy-vout.sock` interface forwarded via `labwc-control` (`virtual-add EXTD-...` / `virtual-remove EXTD-...`) so `locachy-extdisplay-send` creates a transient headless output beside existing physical displays without overwriting saved physical monitor profiles. You may also target an existing output with `--output NAME`.
- **Capture & low-latency encode**: captures the virtual output via `ext-image-copy-capture-v1` (`base/wl-capture.c`) and encodes 4-byte Annex-B H.264/HEVC access units (`progs/extdisplay-encode.c`, preferring VA-API → NVENC → software `libx264`/`libx265` with zero B-frames and inline parameter sets on every IDR).
- **Output-pinned remote input**: `zwlr_virtual_pointer_manager_v1` (pinned to the virtual output name across layout reloads by `labwc-locachy`'s `virtual-output-ipc.patch`) handles pointer, scroll, and single-finger touch input strictly clamped inside the virtual display; `zwp_virtual_keyboard_manager_v1` tracks held keys and releases all keys/buttons on `cancel` or disconnect.
- **Combined secondary display + native controller mode**: pass `--gamepad <hid-id>` with `--peer <peer_id>` to attach the receiver's game controller over `locachy-periph` (`tools/PERIPHERALS.md`) for the lifetime of the display session (turning a paired handheld into a secondary touch screen and controller: buttons, sticks, motion sensors and rumble through the handheld's own driver; its trackpads are not shared).

```sh
# Pair once with locachy-pair, or use the receiver's one-time 26-char Base32 code:
locachy-extdisplay-send <host[:27183]> --peer <peer_id> [--codec auto|h264|hevc] [--gamepad hid-0]
locachy-extdisplay-send <host[:27183]> --code XXXX-XXXX-XXXX-XXXX-XXXX-XXXX-XX
# Pair with the 8-digit code the receiver shows after P (read from standard input):
locachy-extdisplay-send --pair-code - --peers-dir DIR [--name NAME]
```

With `--peers-dir DIR`, the sender also answers a receiver that offers to remember it over the cable, and stores the credential in that directory.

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
