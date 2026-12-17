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

`add` prints the new peer ID and a one-time token. On the computer that will use the devices, save the token as its client credentials under that peer ID:

```sh
sudo install -d -m 700 /etc/locachy/peers /etc/locachy/peers/client
sudo locachy-pair export-client --token - --out-dir /etc/locachy/peers/client/<peer>
```

Paste the token, then press Ctrl+D. Use the same `<peer>` ID in the `locachy-periph` commands below. The peripheral service uses these files only if they and their directories belong to root and no other user can read them, which is why the directories are created first.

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
2. **Cross-platform protocol.** `locachy-periph-v1` carries HID descriptors and reports or camera frames with capture timestamps. It sends a defined byte format, not Linux kernel structures or USB bus traffic.
3. **Native adapters.** Linux uses `/dev/hidraw` to read local controllers and `/dev/uhid` to present imported controllers. It captures local video via V4L2 and presents imported cameras as PipeWire `Video/Source` nodes when built with PipeWire support. Other operating systems need their own adapters for the same protocol; protocol compatibility alone does not verify a companion implementation.

The controller path accepts a HID descriptor only if every field maps, under the Linux kernel's HID input rules (`hid-input`), to game controller buttons, absolute axes, hat switches or vendor data. Descriptors with keyboard or keypad keys, system controls (power, sleep, wake), consumer keys (media, Home, Back), relative axes, pointer, touch or pen buttons, or LEDs are refused on both computers. The computer that imports a controller decides from the descriptor alone and ignores anything the other computer says about the device. A controller that reports one of its buttons as a consumer key (some report Home, Back or Share this way) is therefore not shared. The imported controller appears under a neutral identity (a virtual bus, no vendor or product ID, the name "LOCachy shared controller") rather than the one the other computer reports, so only the kernel's generic HID driver handles it: vendor drivers, kernel quirks and udev key remaps that match an identity cannot turn its fields into keys or a pointer. Features those vendor drivers add (touchpads, motion sensors, rumble through the vendor driver) and games' recognition of the controller model by its IDs are therefore not available on the computer that imports it. This is not general USB forwarding or remote keyboard input. The camera path excludes infrared face-unlock cameras.

A session ends when the other computer stops answering keepalive messages for 15 seconds (three missed answers at five-second intervals). An imported controller is then removed, which releases any button it was holding. Each computer accepts at most two unfinished connection setups from one address and eight in total, and keeps eight of its 24 session slots for sessions it starts itself, so connections that never finish the handshake cannot block sharing. Peripheral traffic is restricted to allowed Thunderbolt and Tailscale links and must obey the local network policy: if there is no permitted path, sharing fails rather than using a direct LAN or Internet connection or bypassing Tor.

## Combined secondary display and controller mode

When using a paired handheld or secondary laptop as both a touch display and a native game controller, pass `--gamepad <hid-id>` to `locachy-extdisplay-send --peer <peer_id>` (see [EXTDISPLAY.md](EXTDISPLAY.md)). The display sender attaches the receiver's HID controller through `locachy-periph` when the display session starts and detaches it automatically when the session closes.

## Align frames from several cameras

For multi-camera 3D pose estimation or motion capture, align frames by **source capture time in UTC**, not packet arrival time. Each imported camera has a timestamp sidecar at `/run/locachy/periph-cam-<slot>.meta`. The protocol carries a frame sequence number, UTC capture time in nanoseconds, clock uncertainty in microseconds, and flags indicating whether the timestamp is from the start of exposure and whether the source clock is known to be synchronized. Use the timing quality information to reject or flag frame pairs that fall outside your application's tolerance.

If tighter agreement is needed, use `chrony` on the capture machines to align their clocks and check the reported offsets and uncertainty before recording. Clock alignment does not synchronize camera shutters or guarantee sub-millisecond frame alignment. Keep the capture timestamps alongside the frames if you need to align a recording later.

## Verification status

- **Automated Linux regression coverage (`tools/test-interaction-regressions.sh`):**
  - `periph-proto`: `locachy-periph-v1` framing, camera frame UTC metadata pack/unpack, HID report sizing, the HID field policy (an ordinary gamepad passes; descriptors with a power key, pointer buttons and relative axes, keyboard or consumer keys, a button under a mouse collection, codes pushed past the controller ranges by duplicate usages, vendor keys or a sensor collection are refused), and top-bar status parsing.
  - `periphd`: real TLS 1.3 mTLS daemon-to-daemon tests (scope enforcement, refusal of unsafe descriptors on export, HID mock `hidraw` <-> `uhid` round-trips including unnumbered `GET_REPORT` report ID 0 and timeout `EIO`, keepalive loss destroying the imported controller, camera mock frame delivery and atomic UTC sidecar output, `stop-all`, revocation, control requests waiting without busy looping while every request slot is held, and the per-address limit on unauthenticated connections).
  - `peers`, `panel-hits`, `bar-tablet`, `settings`: opt-in `hid`/`camera` scope commands, live top-bar badge layout and hit-testing, Settings rows, defaults, persistence, SIGHUP reload, deep links, and the session management pane.
  - `extdisplay-encode`, `extdisplay-sender`: H.264/HEVC 4-byte Annex-B encode/decode round-trips with forced IDR and `locachy-extdisplay-send` TLS 1.2 PSK end-to-end tests.
- **Still to verify on real hardware:** physical game controllers (which ones pass the HID field policy, vendor HID report round-trips, trackpads, gyro, and rumble), multi-camera UTC alignment for 3D pose estimation or motion capture, real Thunderbolt and Tailscale peripheral sessions, and real DRM/VA-API/NVENC Linux-to-handheld secondary display streaming.
