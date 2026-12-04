# LOCachy Compute Node

[中文](COMPUTE.zh.md)

For compute work, use **regular OpenSSH to the guest** at an explicitly
configured and permitted endpoint. Host OpenSSH over Tailscale remains
available for administering the node. Use a Linux compute container for GPU
access; choose a KVM micro-VM when the workload needs its own kernel. Headless
compute does not depend on a graphical session or follow the desktop's freeze/stop lifecycle. The node must run the compute
service (`service_compute`); its HTTPS API with mutual TLS (mTLS) is optional.
Thunderbolt/USB4 is a separate, optional host-to-host path; it is not required
for GPU experiments.

## Compute experiments over SSH

### Host administration and trust

1. Join the node and client to the intended tailnet. In its [network access
   policy](https://tailscale.com/kb/1324/grants), grant only the intended
   operators/devices `tcp:22` to the node and check that no broader existing rule
   allows it. Keep Tailscale SSH disabled on the node: this is ordinary OpenSSH,
   and a Tailscale `ssh` rule does not enroll an OpenSSH user key.
2. In Settings (**Networking → SSH Server (sshd)**), choose **Tailscale only**
   (or **LAN & Tailscale** when LAN access is wanted). The opt-in
   `service_tailnet_ssh` runs OpenSSH inside `locachy-net` in its own cgroup
   (`locachy-tailnet-ssh`), following the addresses of `tailscale0` (and, in
   `lan` mode, global addresses of active non-`lo`, non-`mihomo`,
   non-`thunderbolt-net` interfaces). Per-interface nftables rules drop traffic
   arriving on any other interface (including loopback), and in `lan` mode only
   the exact bound `(interface, address, port)` tuples are opened in
   `locachy-filter`. By default it listens on port 22 (`ssh_port`) and requires
   public-key authentication; password login is optional (`ssh_password="1"`,
   off by default), while root login and empty passwords are always forbidden.
   Local TCP forwarding (`AllowTcpForwarding local`) is enabled for `ProxyJump`
   and `-L` tunnels; remote forwarding (`-R`), agent forwarding, X11, tunnels,
   and user environments stay disabled, and internal SFTP (also used by current
   `scp`) is enabled.
3. Enroll operator **public** keys for the local account either in Settings
   (**Networking → SSH Server (sshd) → sshd AuthorizedKeys**) or on the node
   console as an administrator (replace `USER` and the source filename):

   ```sh
   sudo /usr/local/lib/locachy/tailnet-ssh-client --keys-add USER /path/to/operator.pub
   # or from stdin:
   sudo /usr/local/lib/locachy/tailnet-ssh-client --keys-add USER < /path/to/operator.pub
   # inspect keys staged in ~/.ssh/authorized_keys (e.g. via ssh-copy-id) without trusting them:
   /usr/local/lib/locachy/tailnet-ssh-client --keys-pending USER
   # open a one-shot ephemeral receive URL for curl -T ~/.ssh/id_ed25519.pub:
   sudo /usr/local/lib/locachy/tailnet-ssh-client --receive-key USER --timeout 120
   # or replace the whole file directly:
   sudo install -o root -g root -m 0644 /path/to/operator.pub \
     /etc/locachy/tailnet-ssh/authorized_keys/USER
   ```

   Only root may write `/etc/locachy/tailnet-ssh/authorized_keys/USER`; the
   unprivileged key lookup needs to read it. Remove keys via Settings or
   `--keys-remove USER INDEX` (or delete the file) to deny future logins.
   `sshd` keeps `AuthorizedKeysFile none` and never trusts `~/.ssh/authorized_keys`
   automatically: `--keys-pending` only lists safely read candidate keys for
   explicit operator approval, and `--receive-key` listens on an ephemeral port
   on the active listen addresses (never `0.0.0.0`/`::`, using a short-lived
   `nobody` worker and dedicated `ssh_enroll_v4`/`ssh_enroll_v6` nftables sets
   in `lan` mode) and prints the received key and SHA-256 fingerprint for
   confirmation without writing `authorized_keys`. Keep the private key on the
   client.
4. First start creates the node's persistent Ed25519 host key if absent. It
   does not replace an existing key unless you explicitly regenerate it in
   Settings (**sshd host key**) or with `--host-key-regen` (in which case
   clients must remove the old entry from `known_hosts`). Verify the SHA-256
   fingerprint before accepting it on the client:

   ```sh
   sudo /usr/local/lib/locachy/tailnet-ssh-client --host-key-fingerprint
   ```

   Tailnet access, an enrolled SSH user key, the node's SSH host key, mTLS
   credentials, and the extended-display PSK are independent.
5. Log in as the normal LOCachy user (uid 1000), not root. File transfers use
   that account's ordinary permissions. Use its existing password-based `sudo`
   for privileged compute operations; SSH key access does not grant passwordless
   `sudo`. The examples use an interactive SSH shell (`ssh -t` if invoking
   `sudo` as a remote command). Do not send the sudo password in a script or
   CLI argument.

The host key is generated on the running node, not in the source or the ISO.

In the examples, `locachy-gpu` is a client SSH config alias for the normal user
and the node's tailnet IP or MagicDNS name. `locachy-pair` and a Thunderbolt
cable are not needed for host administration. This alias and the keys enrolled
above are for the host, not for [guest SSH](#guest-ssh-and-vm-proxyjump).

Interactive LOCachy programs (`settings`, `packages`, `firmware`, `files`, and
`edit` and `view` where they are built) and the `reboot` and `poweroff` commands
also work over SSH while an extended display (`extdisplay`) is active on the
physical screen (see [SSH-TUI.md](SSH-TUI.md)).

### Settings TUI (`Compute & VMs → Compute Node`)

Settings exposes six rows under **Compute & VMs → Compute Node**, backed by `locachy-compute status --tsv` (an unmounted `compute_storage` volume is reported as unavailable inventory, not an empty inventory):

1. **Compute service** — toggles `service_compute`, which sets up compute instances (see [Unprivileged containers](#unprivileged-containers)) and also serves the optional HTTPS API; while it is on, the row shows the port and the daemon's state (`port N, running` or `port N, daemon not running`, or `status unavailable` when `status` cannot be read).
2. **Compute API over Thunderbolt** — toggles `compute_bind_tb` and runs `tb-sync`.
3. **Compute GPU passthrough** — toggles `compute_gpu`, showing the number of CDI GPU devices `--gpu` passes (see [GPU](#gpu)).
4. **Compute storage volume** — shows `root disk` or the active volume, its free space or `[UNMOUNTED]`, and whether the active Podman store still sees `nosuid`. Changing the volume opens a single [migration form](#migrate-compute-storage) instead of switching stores immediately. Press `m` to mount or unmount the selected volume.
5. **Compute Node Manager** — its value summarizes the inventory. Inside the manager, if storage or the inventory cannot be read, the header says `Inventory unavailable: REASON` rather than showing zeroes. `Enter` opens a single page (no tabs; in order: the default working container, containers, images, micro-VMs and jobs, where the containers, images and micro-VMs lists each end with a `+` row that adds one, then the storage, client SSH config, pairing and API port rows) under a live status region of three lines: the API (with pairing and the host SSH command), the storage mount and free space, and the CDI GPU state with the inventory (`Inventory: N images, R/T envs, R/T jobs, R/T VMs`). The top status line says `Status unavailable (locachy-compute status failed)` when status cannot be read, `Paired: unknown (root required)` when peers cannot be counted, and `ON (daemon not running)` when the service is enabled but no daemon runs; `r` reads the status again. The default working container (`compute_default_env`) sits at the top: `Left`/`Right` on that row switches it when more than one container exists, and `p` on a container in the list makes it the default (marked `*`). Each container row shows its state (`RUNNING` or `stopped`), its connection count (unknown when not reported), image, GPU, network, memory limit, the instance's pid and start time, and its devices (`dev=`). On the default row or a container row, `Enter` opens a local maintenance shell (not SSH), `e` the Container Settings form (below), `t` the vendor-neutral GPU test (`locachy-compute gpu-test`: every CDI device node and mount checked inside the container), `s` starts a stopped instance; press it twice to stop a running one, which ends all guest sessions and processes, `x` (pressed twice) resets the container (discards its writable changes and keeps its image and volumes), and `Delete` (pressed twice) removes it. A container whose start at boot failed (see [Start at boot](#start-at-boot)) gets an extra row under its own: `Start at boot failed: REASON  (Enter: view and copy)`; `Enter` there opens the whole reason in a viewer where it can be selected and copied. When a reset, a removal or a save fails while the container runs (the tool refuses those changes then), a dialog titled `Container 'NAME' is running` shows the tool's message with **Stop, then reset** (or **Stop, then remove**, **Stop, then save**), **View / copy message** and **Cancel**: the first runs `env stop NAME`, which ends all guest sessions and processes, and then the change again; the second opens the message in a viewer where it can be selected and copied. New imports show `catalog-sha256` or `user-sha256` in the image list. Legacy records may show `unverified` or `not recorded`; they cannot be used to create or start a Podman instance. The built-in image downloader (the `+ Download or import a rootfs image...` row) lists the Simplestreams catalog (fetched with `locachy-compute image catalog --tsv`) in two levels, grouped by the catalog's own `os` names: first one row per OS, in the catalog's order, with its number of versions and, when its releases carry a version (see **Ordering and cache** under [Simplestreams catalog](#simplestreams-catalog)), its newest one, shown as `VERSION (TITLE)` when the title does not already start with the version; an OS whose releases carry no version shows only its count, with no claim about their age. These rows are followed by **Search all images** (every entry in one list, as before), **Refresh catalog**, **Download from custom HTTPS URL** and **Import from local image archive**; `Enter` on an OS lists only its versions, newest first, each with its release (led by its version where one is known), alias, size and build version, and `Esc` there goes back to the OS list. An entry whose catalog product is already imported is marked `(imported)`. Keys: typing filters by substring (OS names in the first level, every field in the others), `Up`/`Down` to move, `Enter` to open, download or import, `F5` or the **Refresh catalog** row to refresh the catalog at either level, `Esc` to clear the filter or go back. The downloader runs under the header `"Downloads over HTTPS; catalog images checked against index SHA-256 (custom images require a SHA-256)"` and never shows `"verified"` before a download; if the catalog cannot be fetched, the real error message is shown, custom URL and local import entries still work, and `F5` retries. The page also creates micro-VMs; on a micro-VM row `Enter` starts it or, when it runs, opens its shell, `s` stops it, `x` (twice) resets it, `Delete` (twice) removes a stopped one, and `a` exports it to Home. On a job row `Enter` opens its log. The host cannot cancel an individual active Podman command; use the guest’s process controls. Storage mount and unmount (`m`, or `Enter` on the storage row), the client SSH config viewer (`c`), client pairing (`locachy-pair`), and the HTTPS API port (`compute_port`: `Enter` asks for a port 1..65535, writes it, and refreshes the Thunderbolt firewall; the API serves on it from its next start) complete the page. Memory and CPU limit options in the container and micro-VM forms are generated from the host's RAM and CPU count (unlimited stays available for containers); the VM form accepts `256` to `1048576` MiB of memory and `1` to `256` vCPUs, and warns when a value is above the host's hardware.
6. **Client SSH config** — `Enter` on the row (or `c` in the manager) opens a scrollable viewer for host and VM entries from `locachy-compute ssh-config`; `Ctrl+C` or the **Copy** button copies it, or the selected part, to the clipboard. When `locachy-compute ssh-config` fails (for example, when `compute_storage` is unmounted and VM records cannot be listed), the notice line shows the error from its stderr, no viewer opens, and no made-up config is ever displayed.

**Container Settings form.** One form creates a container or edits one: its name and base image (fixed once created; a new container starts on the first verified import, `Left`/`Right` cycle the verified ones, skipping legacy records that cannot be used, and `d` downloads an image, which a new container takes as its base), **GPU passthrough**, **Network access** (`locachy-net` or `none`), **Memory limit** and **CPU limit** for the whole container (`Left`/`Right` cycle the presets, `Enter` types a value: a size such as `16G`, or a `cpu.max` `QUOTA PERIOD`; a CPU limit of whole cores is shown in cores with its `cpu.max` value), **Local command working directory**, **Start at boot** (`--autostart`, see [Start at boot](#start-at-boot)), **Guest init path** (for a new container, filled with the init found in the chosen image at import, and filled again when the image changes; it stays editable, and a rootfs with no init found needs one typed; see [Native containers](#native-containers)), then a row per storage volume (`Enter` binds or unbinds it; each shows its target and mode and keeps them as the env has them; `r` switches it between read-only and read-write, `m` mounts or unmounts it; a volume storage no longer lists stays bound), a row per host mount and per device (`Delete` removes one), and a row to add one of each: a host mount is `/host/path:/container/path[:ro|:rw]`, read-only unless `:rw`, and a device is a host character device, `/dev/host[:/dev/container]` (see [Devices](#devices)). Save creates a new container with every value; for an existing one it sends only the values that differ from the current ones (lists are compared as sets, so the same entries in another order are no change) and says `Nothing changed` when none differ. While the instance runs, the form marks GPU, network, limits, init path, volumes, mounts and devices `[after a stop]`. The working directory applies to later local commands, not SSH logins. It and **Start at boot** can be saved without stopping the instance. Saving an `[after a stop]` change while the instance runs brings up the dialog above, whose **Stop, then save** stops the instance and saves the settings; it does not recreate the instance.

In `locachy-compute status --tsv`, meta rows include `port`, `host_mem_bytes`, `host_cpus`, `inventory_error`, `gpu_devices` (CDI devices `--gpu` passes), `gpu_kinds` (their CDI kinds) and `gpu_error` (CDI spec errors), and image rows contain `image`, `name`, `imported_at`, `source`, `verification`, a 12-hex-character `sha256` prefix, the image's `guest_init` (the init found at import, empty when none; see [Native containers](#native-containers)) and the `catalog_product` it was fetched as (empty for a custom URL or a local import); `image list --json` gives `guest_init` too. Env rows hold, in order: `env`, the env's name, image, GPU (`1` or `0`), network, volumes (`NAME:TARGET:MODE`, comma-separated), host mounts (`HOST:TARGET:MODE`, comma-separated), memory limit, CPU limit (`cpu.max`), workdir, the instance's state (`1` running, `0` stopped, empty when unknown), the host PID of the guest init, its start time, its connection count (empty when unknown; guest SSH sessions are not counted), the env's devices (`HOST:CONTAINER`, comma-separated), start at boot (`1` or `0`), the instance status error or last start-at-boot failure (empty when neither applies), and the guest init path (empty when not set). Tabs and line breaks in a field become spaces. The list fields (volumes, host mounts, devices) are never cut, so a reader can write them back; the error field is cut at 240 characters. `status --json` and `env list --json` give each env an `instance` object (`running`, `pid`, `started_at`, `gpu`, `net`, `connections`) and its `autostart` and `autostart_error`; the text `env list` shows each env's state, and the text `status` how many run when known. `locachy-compute status --json` adds a `host` object (`mem_bytes`, `cpus`) and `inventory_error`. Treat inventory counts as unavailable, not zero, when the storage or inventory reports an error. A daemon counts as running when a live `locachy-compute serve` process exists, or when the serve lock on `/run/locachy/compute/serve.pid` is held by one.

### Prepare storage, run, and retrieve

Choose the compute store in Settings (see [Migrate compute storage](#migrate-compute-storage)).
The operator needs write access and enough room for images and writable roots.
You can stage datasets, model weights, checkpoints, results, and logs separately
on a mounted `compute` or `shared` volume, even if the compute store stays on the
root disk. This example calls the staging volume `experiments`. Keep staging
outside `locachy-compute/`, which holds managed state, and bind only the
directories the workload needs.

Run `findmnt --mountpoint /srv/storage/experiments` on the node before placing
files there. Stop if it does not show the intended mount; `scp` and `sftp` do not
check which disk backs the path. Prepare directories writable by the operator:

```sh
locachy-compute storage
sudo install -d -m 0700 -o "$(id -u)" -g "$(id -g)" \
  /srv/storage/experiments/work \
  /srv/storage/experiments/work/probe-001/in \
  /srv/storage/experiments/work/probe-001/out
```

Choose a trusted, bootable rootfs archive with OpenSSH, Python, and a CUDA-enabled
PyTorch build compatible with the host driver for this probe. The steps below
check the workload; they do not establish that CUDA works after migration.
Save this probe as `probe.py` on the client:

```python
from pathlib import Path

import torch

x = torch.arange(1, 5, dtype=torch.float32, device="cuda").reshape(2, 2)
y = x @ x
torch.cuda.synchronize()
result = y.cpu().tolist()
assert y.is_cuda and result == [[7.0, 10.0], [15.0, 22.0]]
text = f"{torch.cuda.get_device_name(y.device)}: {result}\n"
print(text, end="")
output = Path("/output/probe.txt")
output.write_text(text, encoding="utf-8")
output.chmod(0o644)
```

```sh
scp probe.py locachy-gpu:/srv/storage/experiments/work/probe-001/in/
scp torch-rootfs.tar.zst locachy-gpu:/srv/storage/experiments/work/
ssh locachy-gpu
```

On the node, set `TRUSTED_SHA256` to the expected SHA-256 from a trusted
source and `GUEST_INIT` to the absolute init path inside this rootfs. Then
import the tarball and create the environment as the SSH user, without `sudo`
(see [Unprivileged containers](#unprivileged-containers)):

```sh
locachy-compute image import torch-rootfs /srv/storage/experiments/work/torch-rootfs.tar.zst --sha256 "$TRUSTED_SHA256"
locachy-compute env create torch-probe --image torch-rootfs --init "$GUEST_INIT" --gpu --net locachy-net \
  --mount /srv/storage/experiments/work/probe-001/in:/input:ro \
  --mount /srv/storage/experiments/work/probe-001/out:/output:rw
```

Start it with `locachy-compute env start torch-probe`. Set up the guest account
and `sshd` with an explicitly permitted endpoint as described under
[Guest SSH](#guest-ssh-and-vm-proxyjump).
The guest account must be able to read `/input/probe.py` and write to `/output`;
check those permissions in the guest rather than making host directories world-writable.

From the client, run the probe over direct guest SSH, substituting the configured
account, address and port:

```sh
ssh -p GUEST_PORT GUEST_USER@GUEST_ADDRESS python3 /input/probe.py
```

Use a new output directory for each run. Check the command’s exit status and
expected values, then fetch the result from the host’s bound output directory
with `scp` (or `sftp`):

```sh
scp locachy-gpu:/srv/storage/experiments/work/probe-001/out/probe.txt .
```

## Components

| File | Role |
|---|---|
| `link/locachy-compute` | CLI and daemon: images, environments, native containers, jobs, KVM micro-VMs, `serve`, and `remote` (the client). |
| `link/tailnet-ssh-client` | Managed OpenSSH server (`sshd`) in `locachy-net`: Tailscale-only or LAN & Tailscale, configurable port, optional password auth, managed `authorized_keys` (including `.pub` import, `--keys-pending` staging review, and one-shot `--receive-key`), and host key lifecycle. |
| `link/compute-client` | `service_compute` launcher (required for containers). Runs `locachy-compute serve --port "$(locachy-compute port)"` with `nsenter --net` into `locachy-net`. |
| `link/locachy-pair` | Once-forever pairing: add, list, show, revoke, and token export for paired devices. |
| `link/locachy_peers.py` | The shared peer store (`/etc/locachy/peers`), used by `locachy-pair`, `locachy-compute`, and `extdisplay-broker`. |
| `link/network-client` | Inbound filter for `locachy-net`, including the Thunderbolt allow-lists (`tb_ifaces`, `tb_tcp_ports`, `tb_udp_ports`) and LAN SSH / key-enrollment sets (`ssh_lan_v4`, `ssh_lan_v6`, `ssh_enroll_v4`, `ssh_enroll_v6`). |
| `progs/extdisplay-broker*.c`, `progs/extdisplay-advertise.c` | Extended-display broker: persistent peer PSKs, paired-only mode, and shared-link mode. |

## Native containers

LOCachy manages one persistent rootless Podman instance per compute environment.
Use a bootable system image that runs its own init as PID 1, without a LOCachy
launcher or Podman init helper. For a complete rootfs tarball, the image's own
init is found when it is imported: after the SHA-256 check, the archive's member
list (the same verified bytes, read as a stream; nothing is extracted or run) is
searched for `/sbin/init`, then `/usr/sbin/init`, as a file or symlink. The
directories on the way are resolved through the archive's own symlinks, as the
guest resolves them, and never through the host; the init symlink's own target is
not followed. The first one present is recorded as the image's `guest_init`
(empty when neither is present). `locachy-compute env create NAME --image IMAGE`
without `--init` stores that path in the environment exactly as `--init PATH`
would, and the Settings form fills **Guest init path** with it. A rootfs with
no init found is refused at `env create` until a path is given: set the
absolute path to the guest init in **Guest init path** or with
`env create NAME --image IMAGE --init PATH` (`env set NAME --init PATH`
changes it before a start). An environment based on an imported rootfs cannot
start without this path. For an OCI or Docker image archive, leave the field
empty: Podman runs the image's declared entrypoint and command without an
override; such an archive gets no `guest_init`. A tarball that merely contains
a shell is not necessarily bootable.

A normal stop and start preserve the writable root; reset and removal discard
it. If LOCachy changes the container runtime security policy (for example,
`/proc/*` masking, seccomp, or user-namespace capabilities), the next start of
a stopped container applies the new policy in place, provided its `env.json`
startup fingerprint still matches. `locachy-compute` recreates the Podman
container in the same store, copies its writable root and verifies the copy
with SHA-256, atomically swaps the container name, then starts it. No reset or
storage migration is needed.

Old launcher roots and data are not migrated. Import a checked archive under a
new image name and create a new environment to replace an old launcher environment.

Start and stop the instance with `locachy-compute env start NAME` and
`locachy-compute env stop NAME`. A stop affects the whole instance, including
its logins and background processes. Closing a login neither stops the
container nor controls other guest processes. Use the guest's ordinary tools
for work that needs to keep running after logout. LOCachy does not create host
cgroups or quotas per login or schedule guest work.

Memory (`--memory`) and CPU (`--cpu`) limits cover the whole instance. CPU can
be specified in cores (for example `2` or `1.5`) or with a cgroup v2 `cpu.max`
`QUOTA PERIOD` pair in microseconds. A configured limit that cannot be applied
is an error. Changes to instance settings can be saved only while stopped. If
changes to `env.json` cause a startup fingerprint mismatch, the next start is
refused without recreating the container or changing its writable root. Restore
the previous settings, or back up guest data and explicitly run
`locachy-compute env reset NAME` before starting with the new settings. The
working directory applies to local commands, not guest SSH logins, which follow
the guest's account and OpenSSH configuration.

### Start at boot

`env create NAME ... --autostart` marks an env to start with the compute
service, like LXD's `boot.autostart`; `env set NAME --autostart` or
`--no-autostart` changes it at any time, since it is read only when the service
starts. It is off by default and stored as `autostart` in `env.json`. When the
service starts and the cgroup delegation socket is listening, a background
thread starts these instances in name order as `env start` does, with Podman
running as the operator; the service goes on serving. An instance
that already runs is left as it is, and an env that waits or retries does not
hold up the others.

- A failed start is tried 3 times in all, 5 seconds apart.
- An env with GPU passthrough (while `compute_gpu` is not `"0"`) first waits until a CDI
  spec defines a GPU device whose device nodes and mount sources exist, at most
  `LOCACHY_COMPUTE_AUTOSTART_WAIT` seconds (default 120, a positive whole
  number) after the service starts, checked each second; after that it fails
  with what is missing.
- The reason of a failure is shown in `status --json` and `env list --json`
  (`autostart_error`). It also appears in `status --tsv` and Settings unless an
  instance status error takes precedence. The service prints it on standard
  error. It is kept until a start of the env succeeds, `env stop NAME` or
  `env remove NAME`. It lives in the run directory, so a reboot clears it.
- Nothing restarts an instance that exits later. Restarting the service starts
  the autostart envs again (one that runs is left as it is).
- Where the service cannot write the compute cgroup root (no control socket,
  see [Unprivileged containers](#unprivileged-containers)), no env starts at
  boot. When the env list cannot be read (for example while `compute_storage`
  is unmounted) or `LOCACHY_COMPUTE_AUTOSTART_WAIT` is not a positive whole
  number, none starts, the service says why on its standard error, and it does
  not try again until it is restarted.

## Base images

Base images can be pulled from a Simplestreams v1 catalog, fetched from a custom HTTPS URL, or imported from a local archive. To start a compute environment, the image needs its own system init (see [Native containers](#native-containers)). An archive can pass its checksum check without being bootable.

### Simplestreams catalog

- **Format and base URL.** The catalog uses Simplestreams v1: `streams/v1/index.json` points to `streams/v1/images.json`. The default base URL is `https://images.linuxcontainers.org`.
- **Override order.** `--catalog URL` on the command line takes precedence, then environment variable `LOCACHY_COMPUTE_CATALOG_URL`, then `compute_image_catalog` in `/etc/locachy/rc.conf`, then the default. The URL must start with `https://`, and any trailing slash is removed.
- **Architecture and variant.** Host architecture maps as follows: `x86_64` and `amd64` map to `amd64`, `aarch64` and `arm64` to `arm64`, `armv7l` to `armhf`, `riscv64` to `riscv64`, and `loongarch64` to `loong64`; other machine names are passed through. `--arch` overrides this, and `--arch all` lists every architecture. The variant defaults to `default`; `--all-variants` lists all variants.
- **Ordering and cache.** The latest version of each product is used. Each entry's `release_version` is read from the catalog itself: the release when it starts with a digit, otherwise the second segment of the first alias in the product's own namespace (the product id's first field) that starts with a digit (`OS/VERSION` for a release named by a codename), otherwise none; the catalog's `release` and `release_title` are kept as given. Entries sort by OS name; within an OS, releases with a version come first, newest first by its numbers (so `10` before `9`, `26.10` before `26.04`, `10-Stream` before `9-Stream`), then releases without one by release name, which says nothing about their age; ties go by product id. `--json` includes `release_version`. The parsed catalog is cached at `<compute base>/catalog-cache.json` (mode `0644`) for 6 hours (`21600` s); `--refresh` bypasses the cache. If the directory is not writable, caching is skipped silently.
- **Browsing the catalog:**
  - `locachy-compute image catalog [--refresh] [--arch A] [--variant V] [--all-variants] [--catalog URL] [--search TEXT] [--json | --tsv]`
  - `--tsv` outputs one tab-separated line per image with columns: `product_id`, `display_label`, `primary_alias`, `size_bytes`, `version`, `sha256_prefix` (16 hex characters), `catalog_host`, `os` and `release_title` (the catalog's own names; the Settings downloader groups its list by `os`), and `release_version` (empty when the entry has none; see **Ordering and cache**).
- **Fetching from the catalog:**
  - `locachy-compute image fetch REF [--name NAME] [--catalog URL] [--refresh] [--arch A] [--variant V] [--all-variants] [--sha256 HEX]`
  - `REF` is a product id (`OS:RELEASE:ARCH:VARIANT`), an alias (`OS/VERSION`, `OS/RELEASE`, or a bare `OS` where the catalog lists one), or an image-style name with `-` for `/` (`OS-VERSION` becomes `OS/VERSION`), each as `image catalog` lists it. There are no per-distribution shorthand names. If a reference matches more than one entry, the command fails and lists the matches.
  - The default image name is the primary alias with `/` replaced by `-` (`OS/VERSION` gives `OS-VERSION`). The primary alias is the alias with the fewest `/` segments (ties follow list order). `--name` overrides it.
  - Archives are downloaded over HTTPS with `curl` (inside `locachy-net` through `ip netns exec`, failing when that namespace is missing; as `nobody` when the caller is real host root; with `--disable`, HTTPS-only redirects, at most 5 redirects, 16 GiB and one hour). The SHA-256 is always computed. A mismatch against the catalog value fails the command and leaves no image behind. Passing `--sha256` with a catalog `REF` requires it to equal the catalog value, or the command fails.

### Custom URLs and local imports

- `locachy-compute image fetch --url https://... --name NAME --sha256 HEX`: use the expected SHA-256 from a trusted source; a mismatch fails after downloading and leaves no imported image.
- `locachy-compute image import NAME ARCHIVE --sha256 HEX`: supply a regular archive file and its expected SHA-256 from a trusted source. Directories and symlinks are refused. Podman receives the same archive bytes that passed the checksum: `image import` for a complete rootfs rooted at `/`, `image load` for an OCI or Docker image archive. A nonzero `--strip` is refused. LOCachy does not extract guest files or rewrite their ownership, links, whiteouts or startup metadata.

### Verification metadata

Each new import's `image.json` records a `verification` label (also reported in `status --tsv`):

- `catalog-sha256` — downloaded from the Simplestreams catalog and matched its SHA-256. Trust in the catalog rests on HTTPS; no OpenPGP signature is checked.
- `user-sha256` — the operator passed `--sha256` and it matched.

`image.json` also stores `sha256` (the computed archive hash) and, for catalog fetches, `catalog_product`, `catalog_version`, and `catalog_url`.

## Guest SSH and VM ProxyJump

Start the compute environment, then connect to the guest's OpenSSH server:

```sh
ssh -p GUEST_PORT GUEST_USER@GUEST_ADDRESS
```

Substitute the configured guest address, port and account. Use the guest's
account setup and key enrollment, and verify the guest's SSH host key before
accepting it. The guest must explicitly configure `sshd` and its listen
address and port; the existing network policy must permit that endpoint. No
port is opened by default, and `--net none` has no guest SSH endpoint. Host
SSH keys and ports are separate. Do not use an old client `RemoteCommand
locachy-compute shell ...` entry for guest SSH: it starts a command on the host
instead of authenticating to the guest. Direct SSH does not need host `sudo`.

For a local maintenance shell, use `locachy-compute shell --kind env NAME` as
the compute operator. It starts a stopped instance if needed and attaches with
Podman, not SSH. Use direct guest SSH for ordinary sessions. Existing `run`
and HTTPS job submission commands still execute inside the instance and retain
logs and exit status; their memory and CPU options must be replaced with env
limits. `job list`, `job status` and `job log` also read historical records.
`job stop` cannot stop a single active Podman command: use the guest’s own
process controls, or stop the whole environment if that is intended.

- For a running micro-VM, `locachy-compute shell --kind vm NAME` connects over its loopback SSH port; `--console` attaches to the QEMU serial socket, with `Ctrl+]` to detach.
- Under `--net user`, `vm create` automatically assigns a loopback-only SSH forward (`hostfwd=tcp:127.0.0.1:<port>-:22`, auto-allocated in `2222..2999`, or explicit `--ssh-port`, or `--ssh-port 0` to disable; optional `--ssh-user`). It never binds `0.0.0.0`.
- `locachy-compute ssh-config [--host IP] [--user USER] [--port PORT] [--prefix NAME] [--json]` generates host SSH and VM `ProxyJump` entries for the client. VM entries still jump through the host; guest SSH is configured separately.

## Unprivileged containers

Podman runs as the compute operator in a user namespace. Guest root maps to
an unprivileged host identity; subordinate IDs come from the operator's
`/etc/subuid` and `/etc/subgid` entries. The guest cannot gain new host identities
through its own setuid tools. The host service prepares the runtime directory
and delegates the instance cgroup; Podman manages files in its own image and
container storage. The service does not use privileged or rootful Podman or
a host `sudo` rule for logins. LOCachy does not force `nosuid` on the guest
rootfs or `no_new_privs` on the whole guest.

Guest setuid helpers such as `sudo` and `newuidmap`, and rootless containers
running inside the guest, work in place on the root disk or a POSIX Linux volume
(`btrfs`, `ext4`, `xfs`), subject to the guest image, ID mappings, and kernel
support. No storage migration is needed. Managed secondary mounts at
`/srv/storage/<name>` and their `~/Drives/<name>` projections stay `nosuid,nodev`.
On such a secondary volume, LOCachy makes only `<base>/podman` a
[private bind mount onto itself](STORAGE.md#mount-options) with `nodev` but
without `nosuid`. Before clearing `nosuid`, LOCachy walks every path component
without following symlinks, verifies the directory is `0700` owned by the
operator, and scans the tree to refuse nested mounts, host-root or foreign
setuid/setgid files outside the operator's ID ranges, and host-namespace file
capabilities (allowing only VFS revision-3 capabilities scoped to the operator).
The rest of the volume (`data/`, `vms/`, `jobs/`, and other user files) remains
`nosuid,nodev`.

If the operator's Podman mount namespace was already live before the mount
changed, stop its running containers once so Podman can refresh that namespace
with `podman system migrate`. This refresh does not move the store. Settings
and `locachy-compute status` report whether the active Podman store still sees
`nosuid`, checking its live namespace when present (`storage.nosuid` in JSON,
`storage_nosuid` in TSV).

System containers launch with `--security-opt=unmask=/proc/*`,
`--security-opt=seccomp=unconfined`, `--cap-add=SYS_ADMIN`, and
`--cap-add=NET_ADMIN` (both scoped strictly to the rootless user namespace) so
guest `newuidmap`/`newgidmap` can map non-root users' nested user namespaces,
nested PID/mount/network namespaces can mount their own `/proc` and bring up
loopback, and normal Linux syscalls (such as `io_uring`) work inside the guest
without granting control over the host or `locachy-net` network namespaces.
They keep `--privileged=false`, private PID, IPC, UTS, and cgroup namespaces,
and all `/sys/*` masks, and receive the `pids` cgroup v2 controller alongside
`cpu` and `memory` whenever the parent cgroup offers it. Vendor CDI generators
that would overmount `/proc/*` (such as NVIDIA's
`disable-device-node-modification` hook on `/proc/driver/nvidia/params`, which
blocks nested `/proc` mounts under Linux `mnt_already_visible()`) are configured
in `link/gpu-drivers.json` to skip that overmount, since rootless guests cannot
create host device nodes. Application-container hardening is unchanged.

When the compute service initializes or extends the operator's subordinate
UID and GID ranges, it provisions 262,144 IDs (minimum 65,536). When extending
existing ranges while no instances are running, it leaves the existing lines
untouched and appends additional free subordinate IDs (`usermod --add-subuids`
and `--add-subgids`, which also works while non-compute operator processes such
as `locachy-docs` are running), so existing inode IDs never move and rootless
Podman maps all entries in order. The larger mapping lets guest users' standard
subordinate ID ranges fit within the outer user namespace without overlapping
the guest's system or dynamically allocated UIDs.

Host paths and devices exposed to the guest are limited by the operator's
host permissions and the configured bindings. Do not move old mapped roots,
data or ID markers into the new runtime store by hand.

## Locks

Each environment (`envs/NAME/env.lock`) and each micro-VM (`vms/NAME/vm.lock`) has one exclusive `flock(2)` lock. The lock file is a regular file mode `0600`, opened with `O_NOFOLLOW` and `O_CLOEXEC`; a symlink is refused. The lock covers only a change to the environment or VM itself, and is held for that change alone; it is never held by a session, a command, or a job. A started VM's QEMU holds its VM's lock while it runs.

- **Changes take the lock.** `env start`, `env stop`, `env reset`, `env remove`, `env set`, the start of an instance by a local command, and a start at boot take the environment's lock. `vm start`, `vm run`, `vm reset`, `vm remove` take the VM's lock. An environment change waits up to 30 seconds for a concurrent change of the same environment, then fails with `env busy: NAME (held by pid N)`. A VM lock does not wait: a VM change fails at once with `vm busy: NAME (held by pid N)` when the lock is held.
- **Guest sessions take no lifecycle lock.** Direct SSH and guest processes do not hold the host environment lock.
- **Released by the kernel.** A lock is released when its holder exits, including when it is killed, so there is no stale lock to clean up.
- **Refused while running.** `env reset`, `env remove` and changes to an instance setting (`env set --gpu`, `--net`, `--memory`, `--cpu`, `--init`, `--mount`, `--volume`, `--device`, and applicable `--clear-` options; the same list in another order is no change) are refused while the instance runs, and say so: `env NAME is running ... stop it first: locachy-compute env stop NAME`. A running VM's `vm reset` and `vm remove` stop it first, as before.
- **Read-only commands take no lock:** `status`, `env list`, `image list`, `job list`, `job status`, `job log`, `vm list`, `ssh-config`, `gpu-probe`, `storage [--json]` (not `storage migrate`), `remote`. They keep working while an instance runs.
- **One environment lock per command.** Image import and remove, env and VM creation, and the writable-bind check take the store lock, `<compute base>/images.lock`, instead of a second environment lock. Lock order is the environment or VM lock first, then the store lock. The store lock also covers handing a checked archive to Podman. Guest sessions do not hold any of these locks.

### Writable host binds

- Host mounts (`--mount`) and VM directory shares (`--share`) are read-only unless `:rw` is given. Managed storage volumes (`--volume`) keep their default, `rw`.
- A writable bind (`:rw`) is refused when the same host path, or a path overlapping it, is already bound writable by another env, by a VM, or by a running instance (its host mounts and managed volumes). Two managed volumes may share one volume, which is what role `shared` means.
- Records written before this rule keep their stored mode; their writable binds are checked at the next launch.

## Reset and data

- `locachy-compute env reset NAME` discards the stopped instance's writable root without changing its base image or mounted datasets. Stop the instance first with `env stop NAME`. Back up guest data before resetting. Do not reset an old launcher environment to migrate it: reset can remove its old `rootfs` directory.
- Host data is mounted with `--mount HOST:CONTAINER[:ro|:rw]`, read-only unless `:rw` is given, or set on the environment with `env create --mount`. Any absolute, existing path is allowed (for example `/mnt/nvme/...`, `/data/...`, `/srv/storage/<vol>` for `shared`/`compute` volumes, or `<compute base>/data/...`), except these roots: `/`, `/proc`, `/sys`, `/dev`, `/srv/storage` itself or any `data`-only volume under it, the peer store, the compute base (apart from its `data/` area), `/run/locachy/compute`, and the extended-display broker state. Neither path may contain a tab, a line break, a NUL byte or a `..` component. A writable bind that overlaps another writable bind is refused (see [Locks](#locks)).
- Managed multi-disk storage volumes (`tools/STORAGE.md`) can be bound by name with `--volume NAME[:CONTAINER_PATH[:ro|rw]]` (default container path `/volumes/NAME`, default `rw`) on `env create` or `run`. Volume bindings resolve through `/etc/locachy/volumes.json`, require `role` to be `shared` or `compute` (`data`-only volumes are refused), and require the volume to be mounted at `/srv/storage/NAME`.
- A peer using the optional API cannot choose the network, GPU, mounts, volumes or devices of a running instance: a job request whose `gpu` or `net` differs from the env's settings or from the running instance is refused with the same message the CLI gives (the running value, and `env stop NAME` first). Mounts and volumes are set on the env by the node operator, never per job. An operator who runs the CLI over SSH uses the same mount controls as an operator at the node.

### Migrate compute storage

`/etc/locachy/rc.conf` defaults to `compute_storage=""`: `images/`, `envs/`,
`jobs/`, `vms/`, `data/`, and Podman's persistent store (`podman/`) live under
`/var/lib/locachy/compute` on the root disk. A named, mounted `compute` or
`shared` volume puts the store under `/srv/storage/<name>/locachy-compute`.
An explicit `LOCACHY_COMPUTE_BASE` overrides the configured path. If the
configured volume is unmounted, LOCachy reports an error rather than falling
back to the root disk. `locachy-compute storage [--json]` and the optional
API's `GET /v1/health` (`storage_volume`, `compute_base`) report the active store.

Migration is optional: use it to move the store to another disk or volume, for
example to gain space or before detaching a volume. It is not needed to fix
`nosuid` on a managed Linux volume or to apply a container runtime policy update.
You can move in either direction between the root disk and any mounted POSIX
Linux `compute` or `shared` volume. Non-POSIX filesystems (`vfat`, `exfat`,
`ntfs`) and filesystems with superblock-level `nosuid` are refused; a managed
volume's per-mount `nosuid` does not prevent migration.

Changing the store in **Settings → Compute & VMs → Compute Node → Compute storage volume**
opens one migration form showing the current and target stores, whether the
active Podman store still sees `nosuid`, and any running containers and VMs.
You can let the migration stop running containers cleanly; running VMs must be
shut down cleanly before migration. The command-line equivalents are:

```sh
locachy-storage set-compute-storage <name|none> [--stop-envs]
locachy-compute storage migrate <name|none> [--stop-envs]
```

Use `none` for the root-disk store. Without `--stop-envs`, stop the containers
before migrating. The flag does not stop VMs. A VM counts as running while its
QEMU record, its cgroup or its `vm.lock` says so. Containers are recreated from
`env.json`, so a container started with one-off settings (such as
`env start NAME --volume ...`) is refused until those settings are saved with
`env set` or the container is reset.

The destination store must be empty: migration never overwrites or merges an
existing store. It sets up the private `<dst>/podman` bind mount where needed,
copies the non-Podman trees, preserving numeric owners and groups, permission
modes, extended attributes, ACLs, sparse files, and hard links, and verifies the
copied files with SHA-256. In the new copy it rewrites managed `<base>/data`
paths and every VM overlay and backing-file path in the chain that points into
the old store, leaving external mounts untouched. It exports and loads Podman
images, recreates stopped containers in the destination Podman graphroot, syncs
and verifies each container's writable root, and runs `podman system check`.

Only after all checks pass does migration switch `rc.conf` atomically. It then
unmounts the old `<src>/podman` bind mount, if present, so the old volume can be
unmounted. The old store directory stays intact as a rollback copy and is never
auto-deleted. On rollback before the switch, migration unmounts any destination
bind mount and moves the incomplete store aside as `<dir>.failed-<time>`.
An interruption after the switch keeps the new store selected and says so.
`locachy-storage umount` waits for the switch to finish, refuses while containers
are still running, and unmounts `<base>/podman` before the volume itself.
`locachy-storage remove` refuses to detach or wipe the active volume on a
running system; migrate the store elsewhere first.

## Devices

`env create NAME ... --device HOST[:CONTAINER]` (repeatable) gives an environment a host character device: `HOST` must be a character device (anything else is refused); when it is a symlink, the node it names is what is stored and bound, and a host path with `:` cannot be stored and is refused. `CONTAINER` (default: `HOST` as given) is where it appears. The devices are stored in the env's `env.json`, checked again and bound when its instance starts (a node that is gone or no longer a character device fails the start), using Podman's `--device` option. `env set NAME --device HOST[:CONTAINER]` adds or replaces one (by container path) and `--clear-devices` removes them all; like other instance settings, device changes are refused while running, and a changed startup configuration may require an explicit reset (see [Native containers](#native-containers)). Device access depends on the operator's host permissions and Podman's user namespace (see [Unprivileged containers](#unprivileged-containers)). For example, a FUSE file system in an env needs the host's FUSE device given this way. A TUN device does not give an env a VPN: with `--net locachy-net` the env has no `CAP_NET_ADMIN` over that namespace, and with `--net none` it has no network. `status --json` and the devices column of `status --tsv` env rows list them.

## GPU

GPU passthrough uses the [Container Device Interface](https://github.com/cncf-tags/container-device-interface/blob/main/SPEC.md) (CDI), the vendor-neutral interface container runtimes share. `locachy-compute` reads every CDI specification (`.json`, `.yaml`, `.yml`) in `/etc/cdi` and then `/var/run/cdi`; a device of the same name in the later directory replaces the earlier one, as the CDI specification orders them. Vendor generators write YAML by default, so the compute module installs `python-yaml` (`link/modules.json`, module `compute`); should it be missing, a YAML spec is reported and skipped, never read as empty. Nothing in the code names a GPU vendor, driver, device path or library.

The spec is made for you. `locachy-pkg cdi-refresh` runs, for each GPU, the CDI generator of the kernel driver bound to it, as `link/gpu-drivers.json` (section `cdi_refresh`) gives it: NVIDIA Container Toolkit's `nvidia-ctk cdi generate`, which the vendor's own refresh service runs too, after its device-node step, and AMD's `amd-ctk cdi generate`. The spec is written to `/var/run/cdi`, which is rebuilt at each start, so nothing is kept across a reboot. The refresh runs before the compute service serves (`link/compute-client`) and after every package transaction while `service_compute` is on (pacman's rebuild hook runs `locachy-pkg rebuild`). The generator's package is installed as a dependency, and kept, while the compute module is declared and the GPU is present (`sudo locachy-pkg sync` installs it on a running host). A generator that fails (its package missing, a step failing, the time limit reached) is reported with its reason in the service log and by `locachy-pkg cdi-refresh`; the spec it had stays as it was, and the service starts anyway. A spec written by hand goes in `/etc/cdi`. A driver loaded by hand later needs `sudo locachy-pkg cdi-refresh`. The refresh is verified with fixture generators only; a real vendor generator on a real GPU is not yet verified.

With `--gpu` and passthrough enabled, LOCachy selects the `all` device for
each CDI GPU kind when available, otherwise all listed devices of that kind.
It passes the selected CDI names to Podman as `--device` arguments; Podman
applies the CDI container edits. LOCachy no longer injects individual mounts,
loader configuration or hooks with its own launcher. A missing required spec,
device node or mount source is reported; device access must be checked inside
the guest. Explicit `--gpu` is refused while `compute_gpu="0"`; a saved GPU
environment reports that it will not receive GPU devices. If this changes an
existing instance's startup configuration, the start is refused rather than
replacing the instance.

- `locachy-compute gpu-probe [--json]` lists the spec directories, every CDI device, the ones `--gpu` passes, and spec errors.
- `locachy-compute gpu-test ENV` runs the environment with `--gpu` and checks, inside it, that every device node is a readable device and every mount is there (`OK` or `FAIL` per path; exit 0 only when all are there). It assumes no vendor tool.

## KVM micro-VMs

`locachy-compute vm create NAME --disk BASE.qcow2 [--share DIR:TAG[:ro|rw]] [--volume NAME[:TAG[:ro|rw]]] [--cloud-init SEED.img]` creates a copy-on-write overlay (`qemu-img create -b BASE -F qcow2`; a directory share is read-only unless `:rw` is given). `vm start` runs `qemu-system-x86_64` with `-enable-kvm` when `/dev/kvm` exists (TCG otherwise): a `virtio-blk-pci` disk, a serial console socket, a monitor socket, a QMP socket, and optional cloud-init. `vm reset` throws the overlay away and makes a new one. Each VM runs in its own cgroup, `/sys/fs/cgroup/locachy-compute/vm-NAME`.

**The VM's processes run as its own uid.** QEMU, virtiofsd and `qemu-img` always run as the VM's uid (the app uid, `LOCACHY_COMPUTE_APP_UID`), also when root starts them (`vm create`, `vm reset`, `vm start`, `vm run`): `setpriv` gives them that uid and its primary group, plus the group of `/dev/kvm`, and sets `no_new_privs`. The guest's disks, the base image's backing chain, the cloud-init image and the shared directories are named in `vm.json`, which that uid can write, so root must not open them with its own rights: QEMU and `qemu-img` open them as that uid. The overlay is made in the VM's directory through an open directory descriptor (`O_EXCL`, no symlinks followed) and `qemu-img` writes it through that descriptor.

**Records.** `vms/` and `jobs/` are mode `0700` and belong to the operator; root makes them so when it creates them. Records are read through directory descriptors without following symlinks or waiting on a FIFO. `vm list`, `job list`, `env list` and `image list` name each record they skip, and why, on standard error (records this user may not read are mentioned once). Every command that uses a VM's `vm.json`, root's included, checks it first: a record whose `name` is not its directory's name, or whose `overlay_disk` is not that directory's `overlay.qcow2`, is refused with the reason (`vm stop` and `vm remove` still work on it). A share entry without an absolute `host` (for a volume, a `name`), without a valid `tag`, or with a `mode` other than `ro` or `rw` is refused when the VM starts, naming the VM, the entry and what it needs.

The base image stays a read-only qcow2 with a copy-on-write overlay per VM, attached as `virtio-blk-pci` on its own iothread (emulated NVMe is not used):

```
-object iothread,id=iothread0
-drive file=/var/lib/locachy/compute/vms/NAME/overlay.qcow2,format=qcow2,if=none,id=hd0,cache=none,aio=io_uring,discard=unmap
-device virtio-blk-pci,drive=hd0,iothread=iothread0
```

`LOCACHY_COMPUTE_AIO=threads` replaces `aio=io_uring` on hosts where io_uring is disabled (for example by `kernel.io_uring_disabled`). The default is `io_uring`.

Directory shares (`--share`) and storage volumes (`--volume`, see `tools/STORAGE.md`) use **virtiofs**. The VM has one `virtiofsd` per share, started by `locachy-compute` as the VM's own uid, and QEMU's guest RAM is a shared memfd. For a VM with one ro share and one volume, the QEMU arguments are:

```
-object memory-backend-memfd,id=mem,size=1024M,share=on
-machine q35,accel=kvm,memory-backend=mem
-chardev socket,id=vfs0,path=/run/locachy/compute/vm-NAME/vfs-0.sock
-device vhost-user-fs-pci,queue-size=1024,chardev=vfs0,tag=datasets
-chardev socket,id=vfs1,path=/run/locachy/compute/vm-NAME/vfs-1.sock
-device vhost-user-fs-pci,queue-size=1024,chardev=vfs1,tag=vol-shared
```

Each share's daemon is started first, and its socket must exist before QEMU starts:

```
virtiofsd --socket-path=/run/locachy/compute/vm-NAME/vfs-0.sock --shared-dir=/data/dataset --sandbox=namespace --cache=auto --readonly
virtiofsd --socket-path=/run/locachy/compute/vm-NAME/vfs-1.sock --shared-dir=/srv/storage/vol-shared --sandbox=namespace --cache=auto
```

`--readonly` is added only for `:ro` shares. virtiofs is the only share transport (9p is not used).

- **Identity mapping.** `--sandbox=namespace` makes virtiofsd create its own user namespace that maps the caller's uid to itself (upstream `virtiofsd/src/sandbox.rs`, used when virtiofsd runs unprivileged). No `/etc/subuid` entry and no `--translate-uid` option is used. The guest sees files owned by the VM's uid (1000) as uid 1000, and files owned by other host uids as `nobody`. Writes by guest root are not remapped. Not yet run against a real virtiofsd on hardware.
- **Lifecycle.** `vm run` and `vm start` start the daemons before QEMU and stop them after QEMU exits. A failed start stops whatever already started. `vm stop` stops QEMU first, so the guest's writes reach its disk and shares, then the daemons, then what is left in the VM's cgroup. It finds QEMU and the daemons in the cgroup `vm-NAME` by their process names (`qemu-system-x86_64`, and the name of the virtiofsd binary), each reached through a checked pidfd: QEMU gets TERM (then CONT) and up to 5 seconds to exit, then the daemons get TERM (then CONT) and up to 2 seconds, then the cgroup is stopped and removed. A QEMU still running after its 5 seconds is killed with the whole cgroup at once (`cgroup.kill`), and the result carries a `killed` reason saying that guest writes it had not flushed are lost. The run directory's `qemu.pid` and `virtiofsd.pids`, which the operator can write, are removed afterwards; real root never signals a pid from them. Only a caller other than real root signals a process named there, through identity-checked pidfds that the kernel limits to its own processes: without the VM's cgroup (a test without cgroups) it stops its own QEMU that way, then the daemons listed in `virtiofsd.pids`. A QEMU still running after that runs outside `vm-NAME` (a `vm run` in its app's cgroup), and `vm stop` refuses it: stop it from its app.
- **Environment seams.** `LOCACHY_VIRTIOFSD` overrides the binary (default: `virtiofsd` on `PATH`, then `/usr/lib/virtiofsd`, `/usr/libexec/virtiofsd`, `/usr/bin/virtiofsd`). `LOCACHY_VIRTIOFSD_SANDBOX` takes `namespace`, `chroot`, or `none`. `LOCACHY_COMPUTE_APP_UID` (default 1000) is the uid root hands a VM's files to. `LOCACHY_COMPUTE_KVM=0` forces TCG.

Foreground run and app export:

- `locachy-compute vm run NAME [--display none|gtk|sdl] [--qmp-sock PATH]` runs QEMU in the foreground. Its virtiofsd daemons are its own children. SIGTERM and SIGINT are forwarded to QEMU, which powers the guest off. The command creates no cgroup; `locachy-app` runs it inside its `app_NAME` cgroup, and the daemons inherit that cgroup. `--display gtk|sdl` adds `virtio-vga`, `qemu-xhci`, and `usb-tablet`, and sets `window-close=off` on the display, so closing the window (its button, the bar, the overview) never quits QEMU and never cuts the guest's power. QEMU's `-name` is `locachy-compute[NAME]`. The window title carries it, `QEMU (locachy-compute[NAME])` for GTK or `QEMU (locachy-compute[NAME]-N)` for SDL, and the desktop uses it to tell that VM app's window apart from other QEMU windows (`base/open.c`, `open_window_matches`).
- `locachy-compute vm export-app NAME [--app-name APP] [--display gtk|sdl] [--freeze qmp|none] [--network 0|1]` writes `/etc/locachy/containers/APP.conf` (default `APP` is `vm-NAME`; an app name is `[A-Za-z0-9._-]`, at most 63 characters, never `window-*`) with `vm="1"`, `vm_kind="compute"`, `vm_name`, `vm_display`, `vm_freeze`, and `network` (a new file: `gtk`, `qmp`, `0` unless given), through the shared locked transaction (`APP.conf.lock`). Exporting again changes only the values given and keeps every other line; an `APP.conf` that is not this VM's Home app is refused. `locachy-app` reads these keys directly (`vm_command` / `vm_check_keys` in `link/locachy-app`). On real host root it prepares `/run/locachy/compute/vm-<vm_name>` owned by uid 1000 and runs `locachy-compute vm run <vm_name> --display <display> --qmp-sock <sock>` as uid 1000 inside `app_APP` (see [VM-APPS.md](VM-APPS.md)).

Ownership for a VM run as uid 1000 (no root on the `vm run` path):

| Path | What uid 1000 needs |
|---|---|
| `LOCACHY_COMPUTE_RUN` (`/run/locachy/compute`) | Traversable: `compute-client` sets it to `0711` on every start, so uid 1000 reaches its own `vm-NAME` without listing the others. Root refuses it, with the reason, unless it is a directory (not a symlink) owned by root and not group- or world-writable (`chown root` and `chmod go-w` it, or remove it so that it is made again). uid 1000 cannot create `vm-NAME` in it, so `vm-NAME` is created beforehand and owned by uid 1000 (`vm run` refuses a directory it does not own) |
| Run directory `…/compute/vm-NAME/` | Run by uid 1000: owned by it, mode `0700` (`vm run` sets it). Run by root (`vm start`, or `vm run` as root): owned by root, group uid 1000's primary group, mode `1770`, so QEMU and virtiofsd, running as uid 1000, can make their sockets there while the sticky bit keeps root's files (logs, `qemu.pid`, `virtiofsd.pids`) out of uid 1000's reach. Root makes its logs there afresh (`O_EXCL`, no symlinks followed) |
| `vms/` and `jobs/` in the store | Owned by the operator (uid 1000), mode `0700` |
| VM directory `…/compute/vms/NAME/` | Owned by uid 1000 (`vm create` and `vm reset` do this as real root) |
| `vm.json` | Owned by uid 1000, mode 0600 |
| `overlay.qcow2` | Owned by uid 1000 (read and write) |
| `--disk` base image | Readable by uid 1000 |
| `--share` directories and volume trees | Readable and writable by uid 1000 |
| `/dev/kvm` | Group `kvm` |
| `qemu-system-x86_64`, `virtiofsd` | Executable by uid 1000 |
| `/etc/locachy/containers/APP.conf` | Written by root (`export-app`), readable by `locachy-app` |

Root is still needed for `vm start` and `vm stop` (the VM's cgroup `vm-NAME` and its run directory are root's), `export-app` (it writes `/etc/locachy/containers`), and, in `locachy-app`, the app's cgroup and the VM's run directory. `vm create` and `vm reset` need root only to make the VM's directory, overlay and `vm.json` uid 1000's on a real host. Root runs no VM process: QEMU, virtiofsd and `qemu-img` run as uid 1000 in every case.

## Cgroups

The host manages and limits the entire compute instance in a delegated cgroup
v2 subtree. The guest manages its own process tree within it. There is no
host child cgroup per SSH session and no per-session CPU or memory limit.
Failure to obtain the required cgroup or apply a configured limit is an error.

The existing service and VM groups (`service` and `vm-NAME` under
`/sys/fs/cgroup/locachy-compute/`) remain separate from desktop `app_*` groups.

## Pairing

Pairing is off by default. No device is trusted until you add it.

```sh
locachy-pair init
locachy-pair add --name "Work Mac" --scope extdisplay,compute   # asks once on the terminal (--yes for scripts); prints a one-time token
locachy-pair list
locachy-pair revoke "Work Mac"
```

- The store is `/etc/locachy/peers/` (directory `0700`, files `0600`). `host.json` holds the stable `host_id`. `host-cert.pem` and `host-key.pem` hold the node's ECDSA P-256 identity (self-signed, 20 years). Each `peers/PEER_ID.json` holds one paired device: its scopes, its extdisplay PSK (16 bytes), and, for `compute`, the certificate it presents.
- `add` prints a `locachy-pair-v1:` token once. It contains the client's certificate and private key (for `compute`), so copy it to the client once. The node does not keep the private key.
- A paired device stays trusted until `revoke` removes its file. Nothing re-pairs automatically. Revocation takes effect at the next connection: the compute server rebuilds its trust store when the store changes, and the extended-display broker reads the store on each attempt.
- Scopes are separate. An `extdisplay`-only device is refused by the compute API, and a `compute`-only device cannot open an extended-display session.

## Control plane

Besides the root work containers need (see [Unprivileged containers](#unprivileged-containers)), `locachy-compute serve` (started by `service_compute`) provides an **optional** HTTPS control API on `compute_port` (default 27184; `locachy-compute port` prints the port in use), with TLS 1.3 and mandatory client certificates:

- The server trusts only certificates of paired devices with scope `compute`. With none paired, every handshake fails.
- It binds only to the addresses of `tailscale0`, and, when `compute_bind_tb="1"`, to the IPv6 link-local addresses of `thunderbolt-net` interfaces. It never binds `0.0.0.0` or `::`.
- The client pins the server's certificate by fingerprint (`host_cert_sha256` in the client's `peer.json`, checked against the connection's certificate).

Endpoints: `GET /v1/health`, `GET /v1/envs`, `POST /v1/envs/NAME/stop` (`remote env-stop ENV`), `POST /v1/envs/NAME/reset`, `GET /v1/jobs`, `POST /v1/jobs`, `GET /v1/jobs/ID`, `GET /v1/jobs/ID/log`, `POST /v1/jobs/ID/stop`, `GET /v1/vms`, `POST /v1/vms/NAME/start`, `POST /v1/vms/NAME/stop`, and `POST /v1/vms/NAME/reset`.

From another machine:

```sh
locachy-compute remote --creds-dir ./work-mac --host 100.x.y.z health
locachy-compute remote --creds-dir ./work-mac --host 'fe80::1%tb0' run ENV -- python3 train.py
```

## Network: Tailscale and optional Thunderbolt

Host administration over Tailscale and direct guest OpenSSH are separate.
The compute service runs inside `locachy-net`; `compute-client` enters it with
`nsenter --net=/run/netns/locachy-net`, not `ip netns exec`. `ip netns exec`
mounts a new `/sys` and hides `/sys/fs/cgroup`; `nsenter` changes only the
network namespace, so the daemon keeps both the namespace's sockets and the
host cgroup tree. A networked compute guest shares this namespace and binds
its resolver configuration. Configure guest `sshd` to listen only on the
explicitly chosen address and port, separate from host `sshd`. No guest SSH
port is published or opened by LOCachy; existing network policy still governs
reachability. A missing compute network namespace does not fall back to the
host network. `LOCACHY_COMPUTE_NETNS` overrides the compute namespace name.

Thunderbolt/USB4 is a **separate optional heterogeneous path**, not a
prerequisite for SSH, GPU access, or the mTLS API. It may provide a direct
host-to-host link when the optional binding is enabled:

- With `extdisplay_tb_shared="1"`, or with `service_compute` and
  `compute_bind_tb="1"`, the extended-display broker leaves the
  `thunderbolt-net` interface in `locachy-net`. Its TLS pump is still confined
  to the link-local address and `SO_BINDTOIFINDEX` of that interface, with
  Landlock and seccomp.
- `network-client` keeps inbound policy at drop. Link-local IPv6 traffic on a
  verified `thunderbolt-net` interface is accepted only for TCP 27183 (extended
  display), TCP `compute_port` (optional compute API, default 27184), and UDP 5353 (mDNS). Wi-Fi and
  Ethernet are never added to the allow-lists.
- With `extdisplay_tb_shared="0"` (high-isolation cable mode), the broker keeps
  the old behaviour: the interface moves into a private session namespace, and
  compute loses that link while the extended display is open.

Use the backend's own IP transport; do not treat the LOCachy HTTPS API as its
scheduler. The current Thunderbolt allow-list above does not open arbitrary
backend ports. The Open MPI 5 TCP fixture below verifies that an existing
backend can split a numerical workload across two isolated IP peers. It uses
IPv4 on veth, not the link-local IPv6 path above, and does not verify GPU work.
A real Thunderbolt deployment needs two addressed cable endpoints, a supported
backend on both platforms, and narrow access for its actual transport.

For hardware acceptance, verify the route uses the cable and that the intended
remote accelerator produces the expected result. Unplug the cable, verify the
workload does not silently fall back to another network or to CPU, then replug
and verify that a new run succeeds without re-entering the peer address or
restarting the node. A link, ping, or `iperf` is not this test. The complete
LOCachy workflows over real Tailscale and Thunderbolt remain unverified.

## rc.conf keys

| Key | Meaning |
|---|---|
| `service_tailnet_ssh="/usr/local/lib/locachy/tailnet-ssh-client"` | Enables managed OpenSSH (`sshd`); disabled by default. |
| `ssh_listen="tailscale"` or `"lan"` | Bind `sshd` to `tailscale0` only (default) or to active LAN interfaces plus `tailscale0`. |
| `ssh_port="22"` | `sshd` listening port (`1..65535`, default `22`). |
| `ssh_password="0"` or `"1"` | Allow PAM password login for regular accounts (`0` default: public key only; root and empty passwords remain disabled). |
| `service_compute="/usr/local/lib/locachy/compute-client"` | Enables the compute service (off unless set): root's setup and cgroups for containers, which an operator's `shell` and `run` need, and the optional HTTPS API. Settings row **Compute service**. |
| `compute_port="27184"` | Control-plane port (default 27184, `locachy-compute port`); `compute-client` serves on it and `network-client` opens it on Thunderbolt. |
| `compute_bind_tb="1"` | Also listen on Thunderbolt link-local addresses. |
| `compute_gpu="0"` | Never pass GPUs to containers (`--gpu` is then refused). |
| `compute_storage=""` or `"NAME"` | The default `""` uses `/var/lib/locachy/compute` on the root disk. A named `compute` or `shared` volume uses `/srv/storage/NAME/locachy-compute` and must be mounted. Use the [migration form or command](#migrate-compute-storage) to change stores. |
| `compute_default_env="NAME"` | Default working container featured at the top of `Settings → Compute & VMs → Compute Node → Compute Node Manager` (unset: first container). |
| `compute_image_catalog="URL"` | HTTPS base URL for the Simplestreams v1 image catalog (trailing slash removed; default `https://images.linuxcontainers.org`). Override order: `--catalog URL`, then `LOCACHY_COMPUTE_CATALOG_URL`, then `rc.conf`, then the default. |
| `extdisplay_tb_shared="1"` or `"0"` | Shared link (default when compute binds Thunderbolt) or private session namespace. |
| `extdisplay_paired_only="1"` | Accept only paired devices; no cleartext code is advertised or accepted. |

## Tests

```sh
src/tools/test-peers.sh        # peer store, pairing permissions, broker PSK, shared Thunderbolt link, shipped filter
src/tools/test-compute.sh        # compute regression entry point
src/tools/test-sshd-config.py  # managed sshd rc.conf/config/nftables rules, authorized_keys CRUD, .pub import, --keys-pending safety checks, and one-shot --receive-key HTTP flow
src/tools/test-thunderbolt-backend.sh # isolated Open MPI TCP split-sum fixture; not physical Thunderbolt or GPU
src/tools/test-extdisplay-broker.sh
```

`src/tools/test-tailnet-ssh.py` uses real OpenSSH on a mock Tailscale interface.
This is a host SSH regression check, not a direct guest-SSH, real tailnet or
hardware acceptance test. Compute integration acceptance must exercise an
actual guest init, two concurrent guest logins, stop/start persistence, and
orderly guest shutdown before volume unmounting. A fixture or device listing
does not establish any of these on the deployed node.

## Limits

- Revoking an mTLS peer does not terminate its existing API request or stop guest processes. Guest SSH authorization is independent of mTLS pairing.
- CDI device enumeration is not proof of usable GPU compute. Native CDI and TUN, FUSE and KVM device use on the migrated path, and real CUDA workloads, require separate acceptance checks.
- Thunderbolt link discovery, and the nftables allow-list being filled by `sync_tb_filter`, need a real `thunderbolt-net` device to exercise. The tests use a veth pair with the same rules.
- The Simplestreams catalog's SHA-256 values come from the HTTPS catalog; there is no OpenPGP signature check yet.
