# Peripheral sharing

LOCachy lets paired computers use each other's game controllers and ordinary cameras. Peripheral sharing is off by default. Pairing alone does not enable it or give a peer access to a device.

## Enable sharing

Open **Settings → Connected Devices → Peripheral Sharing**. For a switch, press Enter to edit, then Left or Right to change it.

| Setting | What it does | `rc.conf` |
| --- | --- | --- |
| Peripheral sharing service | Enables cross-machine controller and camera exchange in the `locachy-net` namespace. | `service_periph` is absent by default; enabling sets it to `/usr/local/bin/locachy-net /usr/local/lib/locachy/periphd`. |
| Share local controllers | Lets peers with `hid` access use eligible local game controllers. | `periph_share_hid="off"` (default) or `"controllers"`. |
| Share local cameras | Lets peers with `camera` access use eligible local cameras. | `periph_share_camera="0"` (default) or `"1"`. |
| Active sessions & devices | Shows service status, active sessions, and local devices. Press **R** to refresh, **S** to stop all active sharing, or **Esc** / **q** to go back. | No configuration key. |

The top bar shows a sharing indicator during live imports or exports. Click it to focus **Active sessions & devices**, open that row, then click **Stop all sharing** (or press **S**) to end all sessions on this machine. This is an emergency stop, not a change to pairing permissions or sharing preferences. Turn export off or remove the peer's permission to prevent new sessions.

## Grant access to a paired computer

Give each peer only the access it needs. `hid` grants access to eligible game controllers; `camera` grants access to eligible cameras. An existing peer with `extdisplay` or `compute` never gains these permissions automatically. New pairings without explicit scopes retain the default `extdisplay` and `compute` scopes only.

On the machine that will share the devices, pair a new peer using `--scopes` (also spelled `--scope`) and transfer its pairing credentials privately to the other machine:

```sh
sudo locachy-pair add --name "Capture computer" --scopes hid,camera
```

`add` prints the new peer ID and a one-time token. On the computer that will use the devices, save the token as its client credentials:

```sh
sudo locachy-pair export-client --token -
```

Paste the token, then press Ctrl+D. The command saves the credentials under `/etc/locachy/peers/client/<peer>` and prints that peer ID; use it in the `locachy-periph` commands below. The peripheral service uses these files only if they and every directory from `/etc/locachy/peers` down belong to root and no other user can read them; `export-client` creates or tightens those directories that way. `--out-dir DIR` saves the files somewhere else instead, for a program other than the peripheral service.

To change an existing peer, first inspect its current scopes:

```sh
sudo locachy-pair show <peer>
sudo locachy-pair scopes <peer> hid camera
```

`scopes` **replaces** the whole list. Include any current scopes you want to keep, and omit either peripheral scope if it is not needed. Confirm the new list in the terminal. Keep pairing credentials private; revoke the peer if its credentials are no longer trusted.

## Command line

| Command | Purpose |
| --- | --- |
| `locachy-periph status` | Show whether the service is reachable and report its sharing state. |
| `locachy-periph list` | List eligible local devices and their IDs. |
| `locachy-periph sessions` | List active imports and exports and their session slots. |
| `locachy-periph remote-list <peer> <host:port>` | List devices the paired remote machine allows this peer to use. |
| `locachy-periph attach <peer> <host:port> <hid\|camera> <id>` | Connect one of the advertised devices by type and ID. |
| `locachy-periph detach <slot>` | Disconnect the session at that slot; use `sessions` to find it. |
| `locachy-periph stop-all` | End all active peripheral sessions on this machine. |

Use the peer identifier from pairing and an address on the allowed Thunderbolt or Tailscale link. Use `remote-list` to get the current IDs rather than guessing them. For a camera, `attach` also accepts an optional `WIDTH HEIGHT FPS` after the device ID.

## How it works

1. **Pairing and authorization.** `locachy-pair` supplies the peer identities and mutual TLS (mTLS) credentials. Both endpoints authenticate, and the exporting computer checks the peer's scope and its own export settings.
2. **Cross-platform protocol.** `locachy-periph-v2` carries game controller events and rumble requests, or camera frames with capture timestamps. It sends a defined byte format, not Linux kernel structures or USB bus traffic; controller events use the event code numbers of the Linux input layer (`linux/input-event-codes.h`), which other systems' adapters translate.
3. **Native adapters.** Linux reads a local controller from the input event nodes its kernel driver creates and presents an imported controller as `uinput` devices. It captures local video via V4L2 and presents imported cameras as PipeWire `Video/Source` nodes when built with PipeWire support. Other operating systems need their own adapters for the same protocol; protocol compatibility alone does not verify a companion implementation.

A controller is shared as the events its own driver produces on the computer it is plugged into: buttons, sticks, triggers, hats and motion sensors, plus the rumble that programs on the other computer request. If the kernel has a vendor driver for the controller, it runs there and gives the controller its button layout, motion sensors and rumble. The computer using the controller binds no driver and applies no quirk on the other computer's word, so nothing the other computer says about the device can turn its events into keys or a pointer. Both computers pass only game controller event codes: joystick, gamepad, wheel shifter, d-pad and extra trigger buttons; stick, trigger, throttle, rudder, wheel, pedal and hat axes; motion sensor sample times; and rumble. Keyboard keys, system controls (power, sleep), consumer keys (media, Home, Back), pointer, touch and pen buttons, relative, multitouch, pressure and tilt axes, switches and LEDs never cross. A controller button reported as one of these (some controllers report Home or Share as a consumer key) is left out, and the rest of the controller is shared. A controller's touchpad is not shared, because on the other computer it would move the pointer. The computer using the controller creates it from the description alone and refuses any description that contains another code. The imported controller keeps its name and its vendor and product IDs, so games recognize the model; on that computer they select no kernel driver, because uinput devices bind none. While a controller is shared it is lent: the computer it is plugged into gets none of its events until the session ends. Controllers that other programs create through uinput (for example Steam Input's virtual controllers), and controllers this computer imports, are not offered. This is not general USB forwarding or remote keyboard input. The camera path excludes infrared face-unlock cameras.

A session ends when the other computer stops answering keepalive messages for 15 seconds (three missed answers at five-second intervals). An imported controller is then removed, which releases any button it was holding. Each computer accepts at most two unfinished connection setups from one address and eight in total, and keeps eight of its 24 session slots for sessions it starts itself, so connections that never finish the handshake cannot block sharing. Peripheral traffic is restricted to allowed Thunderbolt and Tailscale links and must obey the local network policy: if there is no permitted path, sharing fails rather than using a direct LAN or Internet connection or bypassing Tor.

## Combined secondary display and controller mode

When using a paired handheld or secondary laptop as both a touch display and a native game controller, pass `--gamepad <hid-id>` to `locachy-extdisplay-send --peer <peer_id>` (see [EXTDISPLAY.md](EXTDISPLAY.md)). The display sender attaches the receiver's game controller through `locachy-periph` when the display session starts and detaches it automatically when the session closes.

## Align frames from several cameras

For multi-camera 3D pose estimation or motion capture, align frames by **source capture time in UTC**, not packet arrival time. Each imported camera has a timestamp sidecar at `/run/locachy/periph-cam-<slot>.meta`. The protocol carries a frame sequence number, UTC capture time in nanoseconds, clock uncertainty in microseconds, and flags indicating whether the timestamp is from the start of exposure and whether the source clock is known to be synchronized. Use the timing quality information to reject or flag frame pairs that fall outside your application's tolerance.

If tighter agreement is needed, use `chrony` on the capture machines to align their clocks and check the reported offsets and uncertainty before recording. Clock alignment does not synchronize camera shutters or guarantee sub-millisecond frame alignment. Keep the capture timestamps alongside the frames if you need to align a recording later.

## Verification status

- **Automated Linux regression coverage (`tools/test-interaction-regressions.sh`):**
  - `periph-proto`: `locachy-periph-v2` framing, camera frame UTC metadata pack/unpack, the controller allowlist (pad, wheel, hat and motion sensor codes pass; keyboard, power, consumer, pointer, touch, pen, tablet pad, relative, multitouch, pressure, tilt, switch, LED and non-rumble force feedback codes are refused), which input nodes count as controllers, and top-bar status parsing.
  - `periphd`: real TLS 1.3 mTLS daemon-to-daemon tests (scope enforcement; refusal of controllers with a letter key, a mouse, touch or tool button, a multitouch axis, no gamepad buttons, too many rumble effects, an inverted axis range, or buttons on a motion sensor part; event-node to uinput round trips for a pad and its motion sensors with undeclared events dropped; rumble store, play and erase requests and a refused out-of-range effect; keepalive loss removing the imported controller; camera mock frame delivery and atomic UTC sidecar output; `stop-all`; revocation; control requests waiting without busy looping while every request slot is held; and the per-address limit on unauthenticated connections).
  - `peers`, `panel-hits`, `bar-tablet`, `settings`: opt-in `hid`/`camera` scope commands, live top-bar badge layout and hit-testing, Settings rows, defaults, persistence, SIGHUP reload, deep links, and the session management pane.
  - `extdisplay-encode`, `extdisplay-sender`: H.264/HEVC 4-byte Annex-B encode/decode round-trips with forced IDR and `locachy-extdisplay-send` TLS 1.2 PSK end-to-end tests.
- **Still to verify on real hardware:** physical game controllers through their own drivers (button layout, motion sensors and rumble on the computer using them, and the lending grab), multi-camera UTC alignment for 3D pose estimation or motion capture, real Thunderbolt and Tailscale peripheral sessions, and real DRM/VA-API/NVENC Linux-to-handheld secondary display streaming.
