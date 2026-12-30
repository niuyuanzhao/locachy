# LOCachy Extended Display

`extdisplay` turns a LOCachy computer into an extended display for another computer over a Thunderbolt/USB4 link or the local network. The sender creates a virtual display, streams it to LOCachy, and forwards LOCachy keyboard, trackpad, mouse, multi-touch touchscreen, and stylus pen input back to the sender.

It also works the other way round: a paired computer shows this computer's screen in a window and uses it. What is in front here is what it sees: home and the programs opened from it, the shared desktop, or gaming mode. There are two entries on home, two ways to use it, and no third:

- **Extended display** (`extdisplay`): this computer is a screen for the other one. While it is open, paired computers may also show this computer's screen, if you switch that on.
- **Send screen** (`sendscreen`): this computer sends its picture to a paired computer, and its own screen becomes an information panel.

While neither is open, nothing listens and nothing is sent (see [Showing This Computer on a Paired Computer](#showing-this-computer-on-a-paired-computer)).

## Components

| File | Role |
|---|---|
| `progs/extdisplay.c` | Frontend of both ways: setup screen and panel, screen output (non-blocking DRM page-flip + multi-plane dma-buf), keyboard, pointer, multi-touch, and tablet pen forwarding, session lifecycle. |
| `progs/extdisplay-worker.c` | Sandboxed worker (`nobody`, Landlock, seccomp): framing, JSON, and video decoding. |
| `progs/extdisplay-protocol.[ch]` | Framing, capability negotiation (`h264`/`hevc420`/`hevc444`/`hevc`, `touch`/`tablet`/`gesture`), and control/input messages. |
| `progs/extdisplay-decode.[ch]` | FFmpeg (`libavcodec`, `libavutil`, `libswscale`) H.264/HEVC decoding, VA-API hardware capability probing, and multi-plane VPP dma-buf export. |
| `progs/extdisplay-ipc.h`, `progs/extdisplay-client.c` | `SOCK_SEQPACKET` IPC with sealed read-only memfd frames. |
| `progs/extdisplay-setup.[ch]` | The frontend's client of the broker: pairing and link status, and one engine per view of this computer's screen, with what it tells of the view. |
| `progs/extdisplay-sender.c`, `extdisplay-encode.[ch]` (`locachy-extdisplay-send`) | The side that sends: the engine of one view (`--stream`), and the command that dials another LOCachy receiver. |
| `progs/extdisplay-audio.[ch]` | The sound of a view, from the host's PipeWire. |
| `base/include/view-screen.h`, `base/uinput.c` | A view of home and the programs opened from it: the screen in shared memory they draw on, and the keyboard and pointer they get from the other computer. |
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
3. Once a host is selected to use the display, the receiver sends `hello` with its physical panel dimensions (`pixelsWide × pixelsHigh`), scale, the panel's refresh rate (`displayMaxFrameRate`; a sender sends no more pictures than that), sanitized `host` and `model` identifiers, exact hardware-backed video codecs (`h264`, `hevc420`, `hevc444`, `hevc`), and input capabilities (negotiating `"touch"`, `"tablet"`, `"capsLock"`, `"screenState"` and `"gesture"` alongside the five core input capabilities). When `"gesture"` is negotiated, LOCachy forwards the high-level touchpad gesture superset (`pinch` for 2–5 fingers with scale and rotation, `swipe` for 3–5 fingers, `hold` for 1–5 fingers, `tap` for 2–5 fingers including 2- and 3-finger double-taps, `press` for 3–5-finger ClickPad presses, and the starting edge on two-finger `scroll`) while suppressing local three-finger swipe switching, and each sender translates those gestures into its own platform's native events.
4. From the receiver's reported panel dimensions, the sender automatically computes HiDPI scaling presets and synthetic physical geometry for any mainstream aspect ratio and panel resolution (exposing 5 proportional steps in System Settings → Displays **Larger Text ↔ More Space**, with 1:1 HiDPI and 1:1 native modes), and persists each machine's choice by `(host, model, pixelsWide × pixelsHigh)` in `~/Library/Application Support/LOCachy/display-modes.json`. At `1:1` modes, frames stream untouched; at scaled modes, the sender captures at backing resolution and applies Apple `MetalPerformanceShaders` (`MPSImageLanczosScale`) downscaling before streaming at the panel's physical resolution.

### TLS v2 and DNS-SD

Update the sender and receiver together; v1 connections are refused. Both ends require TLS 1.2, `ECDHE-PSK-CHACHA20-POLY1305` (0xCCAC), groups `X25519:P-256`, and ALPN `locachy-extdisplay-v2`. There are no certificates, session tickets, resumption, renegotiation, or compression. Authentication uses a 16-byte PSK. Both ends check the negotiated profile before exchanging control or display messages.

- **Cable session code:** the 26-symbol Base32 `code` is a fresh 16-byte key for the current attempt. When the receiver accepts it, the sender uses the TLS identity `locachy-session`.
- **Paired host:** the sender generates a fresh 16-byte nonce for each connection. The TLS identity is one letter, `p` when the host shows its own picture here (a display) or `v` when it asks for this computer's picture (a view), followed by the nonce and the first 16 bytes of `HMAC-SHA256(PSK, "locachy-extdisplay-identity" || nonce)`, both in lowercase hex (65 characters in total). The label has no separator or trailing NUL. The receiver compares the HMAC in constant time against all loaded peers and uses the matching PSK. The stored `extdisplay_identity` remains a record-format check; it is not sent.
- The advertisement has `pv=4` and `n`, a fresh 16-byte nonce in lowercase hex, and only these optional fields: `t0`, `t1`, `t2`, `code` and `o`. `o` says what the receiver does: absent, it is a display only; `ds`, it is a display and may be shown; `sn` (Send screen), it is no display and wants to be shown now. Each paired host contributes a tag: the first 8 bytes of `HMAC-SHA256(PSK, "locachy-extdisplay-tag" || n_bytes)` in lowercase hex. The tags are shuffled and concatenated, up to 15 per field, starting with `t0` and omitting empty fields. `code` appears only while the receiver accepts it. The instance name is random per attempt; Send screen keeps the one it began with for as long as it is open, so that a host can tell this opening from the next. Neither the advertisement nor the TLS identity exposes a stable host ID.
- Discovery ignores unknown, duplicate, or malformed TXT fields. A matching tag selects the stored credential even if a code is also present. Otherwise the sender uses the code on the cable, or ignores the advertisement if there is no code. The sender recognizes a paired receiver by the matched credential, and an unpaired receiver by the current instance name.

## Local Network

Enable **Extended display over the network** under **Settings → Input & Output → Display & Monitor** (`extdisplay_lan="1"` in `rc.conf`; default `"0"`). Changes take effect while the receiver is open. It listens and advertises on eligible Ethernet or Wi-Fi interfaces with usable IPv6 link-local addresses. In the setup screen, `F2` shows the listening interfaces and port. `Esc` stops waiting on both the cable and the network; `Enter` or `F5` resumes listening.

- Up to four eligible interfaces are used; interfaces attached to a bridge are not used. While no host is waiting or showing, the advertisement periodically changes its random instance and nonce and picks up changes to paired hosts. Up to four LAN handshakes can run at once. Failed handshakes are rate-limited per source address and link.
- The firewall opens TCP port 27183 and mDNS only on those interfaces while listening. On a clean stop the openings are removed immediately; if the broker crashes, they expire within 60 seconds.
- Full-system Tor blocks LAN listening, including during an existing LAN session. The setup screen shows the refusal; when Tor turns off, listening can resume automatically if still enabled.
- Only hosts already paired for Extended display can connect over the network. The cable code is never published or accepted there. A new host can be paired there with an 8-digit code (see [Pairing a New Host](#pairing-a-new-host)).
- If the same paired host is reachable several ways, the cable is preferred, then a wired network interface, then a wireless one (listed as **cable**, **network** and **wireless network**). A host already showing moves to its better link without another countdown, and also when it connects again on the same link: it has then found a better path on its own side, such as its Ethernet instead of its Wi-Fi; a different host on a better network interface does not take over, only one on the cable does.
- **Send screen** needs no option for a wired network: it listens on Ethernet as soon as it is open. On wireless interfaces it listens only with `extdisplay_lan="1"`.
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

1. Turn on **Extended display over the network** and open `extdisplay`; or open Send screen, which needs no option on a wired network. Press `P` on the setup screen. If the receiver is not listening on the network, the screen says why instead of opening a window.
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
- **Frames are paced by the receiver**, like the pull pacing of RFB/VNC: no frame rate is set per machine or per resolution. The receiver's `hello` carries `"frameAck":true`, and it answers every `video` message with exactly one `{"type":"frameShown"}`, in order, once it is done with it: the picture is on the screen (page flip or plane commit done), or it was dropped (it failed to decode, a newer picture replaced it first, or the panel is off). It is never sent earlier and never skipped. A sender that sees `frameAck` begins at `EXTDISPLAY_FRAME_WINDOW` (2) unacknowledged video messages and adapts closed-loop from the measured shortest pipeline delay (up to 4 for an extended display, cutting back immediately whenever delay grows by more than one frame period so queues never accumulate). While that window is full it keeps capturing but holds only the newest picture, which goes out (as a keyframe when `kf` asked for one) as soon as a `frameShown` arrives; input echoes, `ping`/`pong`, `capsLockState`, `screenState`, `release` and `closing` are never held back. A `frameShown` that matches no frame, or comes without `frameAck` in `hello`, ends the session with that reason. A sender that does not know `frameAck` ignores `frameShown` and keeps its own frame rate. When this computer is the one that sends to a viewer, it measures how many pictures may be under way up to 16 (see [A View on the Wire](#a-view-on-the-wire)).
- When the sender accepts `"touch"` and `"tablet"`, direct touchscreen multi-touch frames (1-finger tap/drag/long-press right-click, 2-finger pan/scroll, 2-finger pinch zoom) and active stylus pen events (proximity in/out, pen/eraser switching, sub-pixel position, pressure, X/Y tilt, hover distance, rotation, barrel buttons, with stylus-proximity palm rejection) map strictly onto the extended display's bounds while relative mice/touchpads continue roaming across all displays.
- Local keyboard actions (Home, Search, Lock, Ctrl+Alt+Del) and three-finger home/switch swipes are suppressed while the live extended display is focused (`base_session_hold`); the physical power button and lid switch remain handled out of band by process 1.
- Closing the lid force-exits `extdisplay` (stopping the worker and returning the Thunderbolt interface lease before sleep, without auto-reconnecting) and applies the union of the lid-close and cable-unplug lock rules.
- Idle auto-lock and display-off are deferred while `extdisplay` is open on a screen (both while waiting to connect and during a live session). If the idle-lock timeout elapses while `extdisplay` is open, the screen locks immediately without a grace period once `extdisplay` exits or leaves the screen.
- Unplugging the cable ends only the cable session or attempt. An active LAN session keeps running, and the receiver prepares the cable again when it returns. If the sender restarts, the receiver returns to waiting when that session ends. The setup screen shows why the last session ended until the next session, `Enter` or `F5`. A final local refusal (for example, no hardware decoder in hardware-only mode) pauses both listeners; `Enter`, `F5`, or a change to the cable link resumes both. `Esc` stops waiting on both and requires `Enter` or `F5` to resume. While waiting, `Super+Esc` goes home and `Ctrl+Q` quits.
- Closing one session returns to the waiting screen without ending the attempt. Rejecting a failed handshake does not end the wait. While `extdisplay` is open, an attempt that ends (for example, by cancelling or timing out without a waiting host) while the cable keeps carrier keeps the interface in its session namespace for the next attempt; quitting `extdisplay`, unplugging the cable, or a lease that fails while it is prepared returns it to `locachy-net`. The firewall's Thunderbolt port is the one `extdisplay-broker --print-port` prints, the same definition the listener uses. The broker classes each refusal: `error retry TEXT` is one the frontend repeats on its own in a short burst (a lease still settling, a link not ready yet), `error TEXT` is final and shown.
- While `extdisplay` is open, its broker keeps the Thunderbolt/USB4 host controllers out of automatic suspend (`power/control` is `on`), so a replug is not missed while a controller sleeps; it returns them to `auto` when it exits. Nothing is held while `extdisplay` is closed. Separately, when a Type-C partner appears (`90-locachy-network.rules`) and a background Thunderbolt mode is on (`extdisplay_tb_shared="1"`, or `service_compute` with `compute_bind_tb="1"`), `network-client --wake-tb` makes one read-only wake of the host controllers through their sysfs attributes; it never writes `power/control`.

## Showing This Computer on a Paired Computer

There are two ways. In the first this computer is an extended display and may also be shown; in the second it only sends. Both use the same pairing: a computer paired for one is paired for the other. One of the two is open at a time: opening one ends the other. While neither is open, nothing listens for this and no computer can show this one. The shared display (desktop) must be installed for both.

### What the Other Computer Shows

While a paired computer shows this one (a view), its window is one more screen of this computer, and what this computer is used for is on that screen:

| In front | What the window shows |
|---|---|
| Home, and the programs opened from it | The same programs, at the window's size and scale. They run without the shared desktop, as on this computer's own screen. |
| The shared desktop | The desktop, on a screen of its own that is made for this window. |
| Gaming mode | Steam Big Picture as a full-screen window of the shared desktop, with the window's size and rate (see [Gaming window mode](GAMING.md#gaming-window-mode)). |

- **Beginning.** What is in use here when the view begins goes there, with this computer's keyboard and mouse: the program, or the shared desktop. Otherwise home is there.
- **Going from one to another.** Open a program, the desktop or `gaming` from home there, as usual. The view goes on: the window keeps its place and size, stays full screen, and a captured pointer stays captured.
- **This computer's own screens** show the panel of Extended display or Send screen meanwhile. With several screens, a program that was not in use stays on its own, and a screen without a program says `LOCachy: shown on another computer`. Neither home nor the desktop is on them; only with `extdisplay_send_screens="extend"` the desktop, while it is in front, is on them too ([In both ways](#in-both-ways)).
- **Home key.** `Super+Esc` goes home there. At home there, `Super+Esc` on this computer's own keyboard goes on to the panel here, and from the panel back to the view. On the other computer's keyboard it only goes home.
- **Ending.** What was in the view comes back to this computer's own screens. If the panel has the only one, it waits behind the panel, and home opens it again. The same goes for the shared desktop with its windows.
- **A gaming session that already has this computer's own screens** does not end the view, and the view does not end it: it keeps these screens and this computer's keyboard, mouse and controllers. The view shows home, which the other computer uses with its own keyboard and mouse. To play there, end the session and open `gaming` at home in the view.

### While Extended Display Is Open

Both directions work, also at the same time: this computer can be another one's extended display, and paired computers can show this computer's own screen in a window and use it. For the second, switch on **Allow paired computers to show this screen** (`extdisplay_send`, off by default). It is remembered, and it only allows: the other computer decides whether it shows this screen, and this one sends nothing until it does. On a Mac with the companion that is the switch **Show NAME's screen**, remembered for each computer; the picture is sent while both switches are on.

- **Switching it on.** Press `S` on `extdisplay`'s setup screen, or use the row in **Settings → Input & Output → Display & Monitor**: both are the same option. Switching it off ends a view that is open. The option is for this way only: Send screen neither needs it nor changes it.
- **While nobody has it open**, `extdisplay` listens as it always does, and its advertisement also says that this computer may be shown. There is no virtual screen, no capture, no encoder and no recording of sound, and its screens and locking are as without the option.
- **Going home from `extdisplay`** ends nothing while the option is on: it listens and sends in the background until you quit it. With the option off, it is paused in the background like any other program; if you then switch the option on in Settings, it applies when you return to `extdisplay`.
- **One at a time.** One computer has it open at a time, another is told that this one is busy. The same computer opening a new view replaces its older one.
- **Over what.** The Thunderbolt/USB4 cable, and the local network if **Extended display over the network** is on, with the same interfaces, port, firewall openings and Tor rule as for the extended display.

### Send Screen

Open **Send screen** on home. Opening it is the command to send: the picture goes to a paired computer as soon as one is there, and this computer's own screen shows an information panel. No option has to be on. Quitting it ends the sending; going home or to another program does not.

- **Cables.** A Thunderbolt/USB4 cable, or wired Ethernet: through a switch or router, or a network cable straight from one computer to the other. Wireless networks only if **Extended display over the network** (`extdisplay_lan`) is on. Under full-system Tor it does not listen on any network, only on the Thunderbolt/USB4 cable.
- **The other computer** must be paired, and needs a program that can show this one: on a Mac, the companion. The Mac opens the picture by itself, whatever its switch **Show NAME's screen** says. Closing its window ends the picture; it then comes back only when you open Send screen again, or if that switch is on.
- **Pairing a computer** works as in Extended display, from here: `P` shows a code for the network, and a new computer on the Thunderbolt/USB4 cable is listed as **not paired yet** and remembered with `R` (see [Pairing a New Host](#pairing-a-new-host)). It cannot show this screen before that.
- **Several computers.** The panel lists those that are there and the paired ones that are not. The choice is made as in [Choosing a Host](#choosing-a-host), with the same countdown and the same default host (`D`, `extdisplay_default_host`). Select another one and press `Enter`: the picture goes there and ends where it was. A computer whose picture was cut off, by a pulled cable or a dropped connection, has it again as soon as it is back; the others wait ten seconds for that. One you moved the picture away from does not take it back while another one has it.
- **The panel** says who shows this screen, and below that the numbers of the view (see [Statistics](#statistics)).
- **Keyboard and mouse.** When the picture starts, this computer's own keyboard, mouse and controllers go with it to what is shown there. Touch screens and their pens stay with the panel. The panel says whether the keyboard and mouse work here or there. When the picture ends they come back to the panel, which says why, and Send screen waits for the next computer.
- **Locking.** This computer and the viewer each have a lock screen. The viewer can unlock with the password, but receives no sound while locked.

| Key | What it does |
|---|---|
| `Enter` | The keyboard and mouse go to what is shown there; with another computer selected, the picture goes to that one |
| `Super+Esc` | There: home, and at home there back to the panel. On the panel: to what is shown there; while nothing is shown, home here, and Send screen goes on waiting |
| `Up`, `Down` | Select a computer |
| `D`, `P`, `R` | Set or clear the default, pair by code, remember a new computer on the cable |
| `F1` | All keys |
| `Ctrl+Q` | Quit, asking first while a computer shows this screen |

### In Both Ways

- **Who can.** Only a computer paired for Extended display (see [Pairing a New Host](#pairing-a-new-host)); the cable's session code is not enough. Removing its pairing ends its view.
- **Size and frame rate.** The picture has exactly the pixels of the window that shows it, one for one: nothing is scaled. Resizing the window gives what is shown another size, home and its programs as well as the desktop and gaming mode, and full screen takes that screen's pixels. The largest picture is what this computer's hardware encoder takes, never more than 8192 pixels on a side and 8192 × 4608 in all. The other computer is told that size and keeps the window within it; a window that is larger all the same, such as one on a full screen, gets a smaller picture of its shape, with text and controls in the size they have otherwise. There are never more pictures a second than the refresh rate of the screen that shows them, 240 at most.
- **Input.** Keyboard, pointer and scrolling come from the other computer. A viewer that sends touch can use one finger as a mouse; native multi-touch and pen events are not supported in this direction. This computer's own keyboard, mouse and controllers go on working in what is shown. Keys always arrive through the viewer's keyboard device (home, direct programs, the lock and the shared desktop alike), so IME (`Ctrl+Space`), panel shortcuts, volume/brightness keys and Caps Lock work the same as on a local keyboard; held keys are released whenever what is in front changes or the stream ends so none stick. When this computer's own keyboard is on the panel or another screen while the desktop is in the view, only the viewer's keyboard is open to the desktop. The keys for another console (`Ctrl+Alt+F1` to `F12`) and SysRq are not taken from the other computer. When a program in the shared desktop or gaming mode locks the pointer, the compositor turns absolute virtual-pointer motion into relative deltas as a fallback and notifies the viewer (`pointerLock`) so it can capture and release its own pointer automatically.
- **Sound.** The other computer plays what this one plays, if it asks for it. A Mac with the companion does; its switch **Sound** is on at first, is remembered for each computer, and silences only the Mac. This computer needs the `audio` module.
  - With `extdisplay_send_screens="only"` this computer's speakers are silent meanwhile, also when the Mac's switch is off. The sound output here is then called **Viewing computer**: the volume keys, the Control Center, the mixer and Steam's slider set how loud it is there. It begins at 100% each time. This computer's own volume and chosen output stay as they were and are back when the view ends, however it ends.
  - With `"extend"` both computers play. The volume and mute here do not change what the other computer gets.
  - When the sound service here is started again, the sound comes back by itself. The picture never waits for the sound.
- **Locking.** While this computer is locked the view shows a lock screen of its own (password only, using the viewer's keyboard and pointer, with no biometrics or rotation) while this computer's own screens show its own lock screen; unlocking on either computer unlocks both, and failed tries count together. Sound stays silent while locked. The sender stops capturing the previous screen at lock entry; a frame already sent cannot be recalled. What is done at the other computer counts as use of this one, so that it does not lock itself meanwhile. Gaming mode in front in the view counts by itself, because input from a controller is not noticed.
- **Lid.** A view counts as an external screen: closing the lid while a view is shown locks as usual but does not put the computer to sleep and does not stop sending the view (if the same `extdisplay` also shows another computer's picture here, that received picture still ends). When the view ends with the lid still closed, `lid_holdoff` applies before sleeping so a brief reconnect does not sleep.
- **When the shared desktop is not running.** A view does not depend on the shared desktop: home and direct programs work when `labwc` cannot start or stops, and `"stopped"` does not end the view. Opening **Graphical Session** when the desktop cannot start reports the failure in home as on a local screen. A computer that draws with its processor alone (no driver for its graphics, as in a virtual machine with a plain display card) can start the desktop only on its own screen: open **Graphical Session** there once, then send.

| `rc.conf` key | Default | What it controls |
|---|---|---|
| `extdisplay_send` | `"0"` | `"1"` allows paired computers to show this computer's screen while Extended display is open. |
| `extdisplay_remote_update` | `"0"` | `"1"` allows paired computers that also hold the `update` scope (granted in Settings → Software & Updates → Software Update or via `locachy-pair`) to trigger software updates and in-place `extdisplay` reloads over a separate `u` TLS role while `extdisplay` is open (see [UPDATES.md](UPDATES.md#remote-updates-from-a-paired-computer)). |
| `extdisplay_send_screens` | `"only"` | What the shared desktop and the sound have beside the view, in both ways (**Screens while it is shown elsewhere**). `"only"`: nothing. The view is the desktop's only screen, so all its windows are there, this computer's own screens show the panel, and its speakers are silent. `"extend"`: the desktop keeps this computer's screens and the view is one more beside them, as a monitor plugged in would be; the speakers play too. The panel is on these screens while the desktop is not in front, and stays there while they show another computer's picture. Screens and sound are as before when the view ends, however it ends. |

### Statistics

The panel of Send screen shows these numbers. They are measured once a second, and only while the panel is on the screen. A value that is not known yet is shown as that.

| Row | What it says |
|---|---|
| **Link** | Thunderbolt/USB4 cable, wired network or wireless network |
| **Size** | The picture's pixels, and the scale; and the window's pixels, when they are more than this computer encodes |
| **Pictures** | How many are sent a second, and how many both computers agreed on at most |
| **Video** | The codec, and what encodes it. **(copied by the CPU)** means that the CPU copied the last picture on its way to a hardware encoder, as some drivers need it for home and the programs opened from it. **on the CPU** means that no graphics card here encodes video. |
| **Data** | Megabits a second |
| **Delay** | From taking the last picture here until it is on the other screen, or **no change on the screen** while there are no new pictures |

In both ways the log (**System Log** on home, `L`) gets one line every ten seconds while pictures are sent, and one when the view ends:

```text
locachy-extdisplay-send: N pictures in S s (R a second), ENCODER CODEC, on the GPU alone, copying A ms, encoding B ms, from capture to shown C ms, at worst D ms; dropped: E for newer ones, F unfinished, G of sound
```

- **on the GPU alone** or **through the CPU**: whether the CPU touched the last picture.
- **copying** (bringing the picture to the encoder, in its size and format) and **encoding** are averages for one picture; **from capture to shown** is the median, then the longest.
- **dropped**: pictures that a newer one replaced before they were sent, which is normal when the screen changes faster than pictures can be sent; pictures of home that were drawn on while they were read; and messages of sound that would have been too late.

A Mac with the companion writes a line of its own, from receiving a picture to showing it; the companion's README explains it.

### A View on the Wire

TLS, framing, `frameAck` with `frameShown`, and `ping`/`pong` are those of the extended display. The number of pictures under way is not fixed at two: the engine measures the time from sending a picture to its `frameShown` and has as many under way as that time needs, from 2 to 16 (`EXTDISPLAY_VIEW_WINDOW_MAX`), and fewer again when they only queue. A viewer whose window cannot be seen holds `frameShown` back; nothing more is encoded or sent then until it can be seen again. The viewer dials, as every host does, with an identity that begins with `v`; the receiver therefore knows a view from the handshake. It is never a candidate for the display, and a connection made with `p` never becomes one. A view and a display session are two connections, and neither waits for the other.

1. With Extended display open the receiver answers the handshake with `{"type":"viewing"}`, or with `{"type":"refused","reason":"off"|"busy"}` and closes. In Send screen it holds the viewer first, as it holds hosts for the display: `{"type":"held"}`, with `"showing":NAME` while another computer has the picture, and again when that changes; `viewing` follows when this one is chosen here. The viewer sends nothing before `viewing`.
2. The viewer then takes the display's part: it sends `hello` with the size and scale of its window, `"displayMaxFrameRate"` (the refresh rate of the screen the window is on, 1 to 240), `"frameAck":true` and `"displayConfig":true`, and may list `"motion"` in `input` and `"audio":["pcm-s16le-48000-2"]` for sound. This computer opens the encoder, then answers `welcome`, which echoes `displayConfig`, the optional inputs both know and the format of the sound (`"audio":"pcm-s16le-48000-2"`), then `streamConfig` and video. With `displayConfig` the `welcome` also has `"maxEncodeWide"` and `"maxEncodeHigh"` (64 to 8192): any window within them gets a picture pixel for pixel. A viewer that does not know them may ask for more: the picture is then made smaller in proportion (to the nearest size, then down to an even one), and the scale with it. When something else comes to the front here, the stream goes on without another `streamConfig`.
3. `{"type":"displayConfig","pixelsWide":W,"pixelsHigh":H,"scale":S,"displayMaxFrameRate":R}`, sent by the viewer at any time after `welcome` (`scale` as in `hello`), asks for another size or rate. Each one is answered, in order, by exactly one `streamConfig`, also when nothing changed, and the next video message after it is a keyframe of that size. The viewer sends the next one only after that answer, so while a window is dragged only its newest size waits. `frameShown` goes on across it, one for every video message.
4. `streamConfig` has even sizes, never larger than asked; `framesPerSecond` is the lower of the viewer's `displayMaxFrameRate` and what this computer's output and encoder do at that size.
5. `{"type":"motion","dx":DX,"dy":DY}` moves the pointer by that many stream pixels, for a viewer that has captured its own pointer, as in games; `pointer` stays absolute. `button` takes the evdev codes 272 to 279.
   - If `hello.input` and `welcome.input` both list `"motion"` and `"pointerLock"`, the sender reports `{"type":"pointerLock","locked":true|false}` whenever the focused surface on the view's virtual output activates or releases a Wayland pointer lock (and `false` when the view switches to Home, a direct program, or the lock screen), so the viewer can automatically capture and release its pointer while still allowing manual override.
   - If `hello.input` and `welcome.input` both list `"gamepad"`, the viewer can connect up to four controllers as Linux virtual gamepads. `gamepad` announces or removes an `id` (0–3) with `connected` and optional `rumble`; `gamepadState` carries that controller's buttons, sticks, triggers and direction pad. Connections can change even when the screen is dark, but controller input is ignored then. Cancel, locking and changes of the active screen release buttons, center axes and stop vibration without removing the devices. With `rumble` enabled, Linux sends `gamepadRumble` with `id`, `strong`, `weak` and `duration` in milliseconds (0 for an indefinite effect; all three zero to stop).
6. A message of sound begins with the four bytes `LAU1` in place of a video message's start code, then the position of its first frame (32 bits, big-endian, it wraps), then at most 128 frames of 16-bit little-endian stereo at 48 kHz. It gets no `frameShown` and waits for no picture. Nothing is sent while nothing plays, but the position goes on: a message that does not begin where the last one ended comes after a silence, or after sound that was dropped.
7. During lock entry the sender stops taking input and capturing the previous screen. The view resumes with the locked screen and accepts input there; sound stays silent. A connection without a view screen sends `{"type":"screenState","on":false}` while locked and does not capture or take input.
8. When this computer ends the view, or a newer view of the same host or another computer chosen here replaces it, the viewer gets `{"type":"closing"}`.
9. If the shared display stops or cannot start, a view with its own screen still shows Home and direct programs. A connection that only shows the shared display ends with `{"type":"unavailable","reason":"stopped"}` rather than `closing`. The viewer shows the reason and tries again. An older process 1 that does not know the view screen may instead report `"gaming"` for an exclusive gaming session.

`extdisplay-broker` has the port, the cable and the advertisement for both directions. After `send on` it passes each view to `extdisplay` as `viewer SLOT LINK PEERID NAME` with the decrypted stream attached, and reports its end once as `viewer-ended SLOT REASON` (`peer-closed`, `released`, `replaced`, `off`, `unpaired` or `error`). For Send screen the frontend says `send now` before anything else, and then `lan start wired`: viewers are then announced as candidates, like hosts for the display, `choose SLOT` opens one, and `viewer` and `viewer-ended` follow as above. One broker runs at a time; a second one says `waiting` and goes on when the first has ended.

For each view `extdisplay` starts one engine, `locachy-extdisplay-send --stream 3 --viewer NAME --control 4`. On the control descriptor it answers `stats` with one line of what was agreed and sent (`stats W H SCALE_MILLI FPS CODEC BACKEND PICTURES KBYTES DELAY_MS ZERO_COPY`, also unasked after every `streamConfig`; `ZERO_COPY` is `1` when the CPU did not touch the last picture; the window's width and height follow when the encoder has no room for them), and says `state locked` or `state shown`, and `state stopped` (or `state gaming`, as above) before it ends for want of something to show; it never waits for the panel. Only the engine asks process 1 to keep the shared display running, makes the virtual output, captures, encodes and records the sound, and it ends with its stream.

On the same connection to process 1 (`view-hold` on `/run/locachy/power.sock`, falling back to `display-hold` and waiting for `ready` on an older process 1 that first needs the shared display), the engine gives process 1 the view's screen, `view-screen W H SCALE_MILLI` (and ` extend` at its end with `extdisplay_send_screens="extend"`) with the shared memory and an eventfd, again for each new size. Process 1 puts home, direct programs, its own pages, or the view lock screen on that memory and says what is in front, now and at each change: `front host` (the picture is in the memory, and input comes from the engine's own keyboard and pointer devices), `front desktop` or `front gaming` (the picture is the virtual output's; the compositor's virtual pointer takes pointer motion, scrolling and single-finger touch, while keys still go through the engine's uinput keyboard), `front none` (no new pictures or input during the transition to the locked screen), or `front lock` (the view lock screen in memory, with `screenState on:true` and muted sound).

## Linux Host Sender (`locachy-extdisplay-send`)

Any LOCachy desktop can also act as the **sender** for another LOCachy receiver (such as a handheld or secondary laptop), using the same TLS v2 profile. The Linux command takes a receiver address explicitly. While waiting to be chosen it shows the receiver's status; add `--request` to ask to take over. If the receiver switches to another host, the sender reports the switch and exits successfully. Press `Ctrl+C` (or send `SIGTERM`) to give up the display before exiting.

- **Virtual display creation**: `labwc-locachy` (`locachy-vout`) exposes a root-only `$XDG_RUNTIME_DIR/locachy-vout.sock` interface forwarded via `labwc-control` (`virtual-add EXTD-...` / `virtual-remove EXTD-...`) so `locachy-extdisplay-send` creates a transient headless output beside existing physical displays without overwriting saved physical monitor profiles. You may also target an existing output with `--output NAME`.
- **Capture & low-latency encode**: captures the virtual output via `ext-image-copy-capture-v1` (`base/wl-capture.c`), in GPU memory (dma-bufs) where the compositor offers it, and encodes 4-byte Annex-B H.264/HEVC access units (`progs/extdisplay-encode.c`: VA-API or NVENC on the GPU the pictures are on, without the CPU touching a pixel where the driver allows it, otherwise another GPU; `libx264` or `libx265` on the CPU only where no GPU encodes either codec. The picture of home and the direct programs is in memory: VA-API's video processor reads it there, or it is copied to the GPU as it is, and the GPU converts it; zero B-frames and inline parameter sets on every IDR). The buffers get the best arrangement (DRM format modifier) that both the compositor offers and VA-API's driver takes: some GPUs draw in compressed ones that their own encoder does not read. VA-API runs at its driver's fastest level.
- **Output-pinned remote input**: `zwlr_virtual_pointer_manager_v1` (pinned to the virtual output name across layout reloads by `labwc-locachy`'s `virtual-output-ipc.patch`) handles pointer, scroll, and single-finger touch input strictly clamped inside the virtual display; keyboard input goes through the engine's uinput keyboard device (`BASE_VIEW_INPUT_ID`), tracking held keys and releasing all keys/buttons on front change, `cancel`, or disconnect.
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
# extdisplay-encode (H.264/HEVC encode->decode round-trip), extdisplay-sender (TLS 1.2 PSK E2E, and views),
# extdisplay-audio (a view's sound, on a PipeWire of its own), wl-capture (pictures from memory and from the GPU),
# init-screen (what a view shows, the lock, gaming mode there), gaming-window (tools/GAMING.md)
```

Real DRM/compositor multi-display + VA-API/NVENC streaming from a Linux host to a physical handheld receiver remains to be verified on real hardware.
