# LOCachy Multi-Disk Storage Volumes

[中文](STORAGE.zh.md)

`locachy-storage` manages secondary internal disks (NVMe, SATA, SAS, VirtIO) and multi-disk Btrfs arrays without depending on kernel probe order (`/dev/nvmeXn1` or `/dev/sdX`). Every volume is tracked in `/etc/locachy/volumes.json` by GPT `PARTUUID` and LUKS2/filesystem `UUID`, mounted under `/srv/storage/<name>`, and exposed to the desktop and compute subsystem according to its role.

## Components

| File | Role |
|---|---|
| `link/locachy_storage.py` | Shared pure-Python library: schema validation, UUID/PARTUUID resolution, partitioning/LUKS2/mkfs, mount/unmount, `~/Drives` bind projection, `rc.conf` `compute_storage` policy, and installer spec parsing. |
| `link/locachy-storage` | CLI executable (`list-disks`, `status`, `create`, `set-role`, `set-auto`, `mount`, `umount`, `mount-all`, `umount-all`, `remove`, `set-compute-storage`). |
| `init/init.c` | Runs `locachy-storage mount-all` after drivers load (non-fatal if a secondary disk is missing) and `locachy-storage umount-all` at shutdown after stopping processes, with a 5-second wait limit, before wiping swap and remounting the root filesystem read-only. |
| `link/locachy-compute` | Enforces volume role policy for `--volume` bindings and `compute_storage` compute base routing. |

## Configuration (`/etc/locachy/volumes.json`)

Schema version `1`, written atomically with mode `0644`. Kernel device paths (`/dev/nvme*`, `/dev/sd*`) are never stored as member identities:

```json
{
  "schema": 1,
  "volumes": [
    {
      "name": "data",
      "topology": "single",
      "fs": "ext4",
      "raid": "",
      "role": "shared",
      "encrypt": "luks",
      "auto_mount": true,
      "fs_uuid": "11111111-2222-3333-4444-555555555555",
      "members": [
        {
          "part_uuid": "aaaaaaaa-bbbb-cccc-dddd-eeeeeeeeeeee",
          "luks_uuid": "ffffffff-1111-2222-3333-444444444444",
          "mapper": "locachy-vol-data-0",
          "keyfile": "/etc/locachy/keys/vol-data-0.key"
        }
      ],
      "mount_options": "",
      "created_at": "2026-11-24T00:00:00Z"
    }
  ]
}
```

- `name`: `^[a-z0-9][a-z0-9._-]{0,31}$` (unique, never `.` or `..`).
- `topology`: `single` (1 member) or `btrfs-array` (2+ members; 4+ required for `raid10`).
- `fs`: `ext4`, `btrfs`, `xfs`, `ntfs`, `exfat`, or `vfat`. Formatting supports `ext4` and `btrfs`; `btrfs-array` requires `btrfs`.
- `raid`: empty for `single`; `single`, `raid0`, `raid1`, or `raid10` for `btrfs-array`.
  - Btrfs arrays always protect metadata (`-m raid1`, or `-m raid1c3` when `raid1` has 3+ members), even when the data profile is `single` or `raid0`.
  - Adding two members from the same physical parent disk into a `btrfs-array` is rejected.

## Roles and Isolation

| Role | `/srv/storage/<name>` | `~/Drives/<name>` | `locachy-compute` (`--volume`, `compute_storage`) |
|---|---|---|---|
| `data` | Mounted | Bind-projected (`MS_NOSUID\|MS_NODEV`) | Refused |
| `compute` | Mounted | Not projected | Allowed |
| `shared` | Mounted | Bind-projected (`MS_NOSUID\|MS_NODEV`) | Allowed |

- `~/Drives` is prepared idempotently with `drives.c:setup_top()` as a root-owned `0755` shared mountpoint so containers see projections via shared/rslave propagation.
- Because `drives.c` ignores `DISK_SYSTEM` disks and rejects eject requests for paths not in its removable `drives[]` table, users cannot accidentally eject an internal volume.
- `locachy-storage set-role NAME ROLE` updates `volumes.json` and immediately adds or removes the `~/Drives/<name>` bind projection on a mounted volume. To change a `shared` or `compute` volume to `data`, stop all running compute environments and VMs first. The refusal names the running guests. If `compute_storage` names the volume, also [clear or change the setting](COMPUTE.md#compute-storage).
- `/srv/storage` is made such a shared mountpoint too, before the first volume is mounted. A service or program with a mount namespace of its own that follows the host's (`rslave`) therefore lets go of a volume when it is unmounted. One whose namespace is private keeps its copy: `umount` then says which processes still have the volume mounted, its LUKS mapping stays open, and `status` reports `health=still open` until they end and `umount` is run again. A volume mounted before an update to this version is released only after a restart.
- `sudo locachy-storage` in LOCachy's terminal, whose shell has mounts of its own, changes the host's mounts.
- A different filesystem or directory already mounted at `~/Drives/<name>` is left untouched. The conflict names what is mounted there; unmount it before retrying.

## Encryption and Keyfiles

- With `--encrypt luks` (or `--encrypt auto` when `/` is on LUKS2), each member partition gets a GPT partition, a LUKS2 header, and a 64-byte random keyfile at `/etc/locachy/keys/vol-<name>-<i>.key` (directory `0700`, keyfiles `0600`).
- Passing `--passphrase-file PATH` adds an extra recovery passphrase slot so the volume can also be unlocked in rescue mode. The file must hold the passphrase alone, without a line break at the end (`printf %s`, not `echo`). When a LUKS partition is attached with it, or with `--keyfile`, the volume's keyfile is published, and an earlier one of that name renamed, only once the passphrase or key has opened the partition.
- `status --json` reports `keyfile_on_encrypted_root` for encrypted volumes so settings and operators can see whether keyfiles rest on an encrypted root filesystem.
- `remove NAME` detaches the volume and preserves its LUKS keyfiles by default so encrypted data is never lost by accident; pass `--delete-key` or `--wipe` explicitly to delete keyfiles. A keyfile kept this way is never overwritten: when a new volume takes the same name, it is renamed to `vol-<name>-<i>.key.<N>` and the command says so. To attach the earlier volume again, pass that file with `--keyfile`.

## Multi-NVMe Resolution and Safety

- Members are resolved dynamically from `lsblk` by `UUID` (LUKS2) and `PARTUUID` (GPT). Reordering `/dev/nvme0n1` and `/dev/nvme1n1` across boots does not affect volume mapping.
- During early boot (`init.c` runs `locachy-storage mount-all` before `udev-client` starts, when `/run/udev` is empty), `probe_lsblk()` enriches null `PARTUUID`/`UUID`/`FSTYPE`/`PARTLABEL` fields directly from `blkid -o export`, `sfdisk -J`, and `/sys/class/block/*/uevent`; LUKS unlock ensures `/dev/mapper/control` and `/run/cryptsetup` exist, loads `dm_mod`/`dm_crypt` when needed, passes `--disable-external-tokens`, and materializes `/dev/dm-N` and `/dev/mapper/<name>` nodes from sysfs if udev has not yet created them. `mount-all` also performs bounded retries if a secondary NVMe/SATA device finishes enumerating slightly after `coldplug()`.
- If multiple block devices report the same member `UUID` or `PARTUUID` (for example, a raw clone attached simultaneously), resolution fails closed with `Ambiguous member UUID` instead of guessing.
- A disk is formatted only while nothing uses it. Any mount point on the disk or on one of its partitions (`/`, `/efi`, `/boot`, the live medium under `/run/archiso` or `/run/initramfs`, or any other), active swap there, a holder below it that is not a partition (LVM, dm-crypt, MD RAID), or a mounted Btrfs of several devices with one of them there refuses the format, and the refusal names it. `busy_nodes()` in `link/locachy_storage.py` is this one in-use rule, shared with `locachy-install`; it also keeps a partition in use from being attached. A disk holding an already-registered volume or Maintenance Windows partitions (`locachy-winmaint`), and a read-only disk, are refused too. Maintenance Windows partitions (identified by GPT names `LOCACHY_WIN_ESP`, `LOCACHY_WIN_MSR`, `LOCACHY_WIN_C`, or by `PARTUUID`s in `/var/lib/locachy/winmaint/state.json`) are never attachable and are refused by `remove --wipe`; other partitions on a shared disk can still be attached, and the disk remains protected from formatting even after its storage volume is removed.
- `create` also refuses to format a disk with an EFI System Partition, even when unmounted and differently named, or a disk holding an inactive LUKS, LVM or Linux RAID member. The message says which partition it is and how to clear the disk when nothing on it is needed any more (`sudo wipefs -a DISK`). The installer applies the same refusal to extra volumes; its explicit system-disk options still rebuild the selected system partitions. The boot medium remains protected when it is mounted or its recorded IDs match a disk. An empty record or an unidentifiable mounted boot medium blocks destructive work. Older media may leave neither a record nor a boot mount after copying to RAM; those alone do not prevent installation.
- `list-disks` offers only the computer's own disks. Which those are is decided by `drives` (`progs/drives.c`, the removable-drives service), which publishes its verdict in `/run/locachy/drives-disks`: one line per non-virtual disk, `NAME<TAB>KIND<TAB>DISKSEQ`, with `KIND` one of `system`, `usb`, `firewire`, `removable`, `esata` or `sd`. The service replaces the file atomically after every rescan and removes it when it stops. `locachy-storage` takes only `system` disks; an entry whose `DISKSEQ` no longer matches `/sys/block/NAME/diskseq` (another disk took the name) is ignored, and a disk without a current entry is classified by `drives --classify`. Only when neither answers does it fall back to `lsblk`'s `RM` and `TRAN` columns.
- Btrfs arrays unlock all present LUKS members and run `btrfs device scan` before mounting. Missing members are never silently mounted degraded; `status` reports `degraded`, and an operator must pass `mount NAME --degraded` explicitly.
- On a running system, `locachy-storage remove` refuses to detach or wipe a volume still named in `compute_storage`. [Clear or change the setting](COMPUTE.md#compute-storage) first.

## CLI Reference

```sh
locachy-storage list-disks [--json]
locachy-storage status [--json]
locachy-storage create --name data --mode format --role shared --dev /dev/nvme1n1 --fs ext4 --encrypt auto [--reserve-tail-mib N]
locachy-storage create --name archive --mode attach --role shared --dev /dev/nvme1n1p1
locachy-storage create --name pool --mode array --role compute --devs /dev/nvme1n1,/dev/nvme2n1 --raid raid1 --encrypt auto
locachy-storage set-role data compute
locachy-storage set-auto data off
locachy-storage mount pool [--degraded]
locachy-storage umount pool
locachy-storage mount-all
locachy-storage umount-all
locachy-storage set-compute-storage NAME
locachy-storage set-compute-storage none
locachy-storage remove pool [--wipe] [--delete-key]
```

`set-compute-storage NAME|none` selects the default compute storage location before the store is populated. `NAME` is a volume name; `none` selects the root disk. The command does not move data and refuses to change the location if the live store is populated or any compute workloads are active. See [Compute storage](COMPUTE.md#compute-storage).

`create` accepts `--root TARGET_ROOT --no-mount` so the installer can partition, format, or attach volumes and write `TARGET_ROOT/etc/locachy/volumes.json` and `TARGET_ROOT/etc/locachy/keys/*.key` offline. `locachy_storage.parse_volume_spec()` parses installer `--extra-volume` specifications (`name=...,mode=format|attach|array,...`).

## Reserved tail for Maintenance Windows

`create --mode format --reserve-tail-mib N` partitions the disk so that partition 1 ends `N` MiB before the end of the usable space. The tail stays unallocated, and `locachy-winmaint create --disk ...` places Maintenance Windows there. `N` must be 0 or more, and the volume keeps at least 1 GiB. Partitions are 1 MiB aligned. `list-disks` and `status --json` report `serial`, `log_sec`, `free_tail_bytes` (unallocated bytes after the last partition, excluding the backup GPT; `null` when a partition's start is unknown, so the figure is never overstated), and `maintenance_windows` on disks and partitions. A disk holding Maintenance Windows partitions reports `in_use_reason` containing `Maintenance Windows` and `available_for_format: false`, and each Windows partition reports `attachable: false`.

## Mount Options

| Filesystem | Kernel Type | Default Options |
|---|---|---|
| `btrfs` | `btrfs` | `noatime,compress=zstd,discard=async,nosuid,nodev` |
| `ext4` | `ext4` | `noatime,nosuid,nodev` |
| `xfs` | `xfs` | `noatime,nosuid,nodev` |
| `ntfs` | `ntfs3` | `uid=1000,gid=1000,dmask=022,fmask=133,nosuid,nodev` |
| `exfat` | `exfat` | `uid=1000,gid=1000,dmask=022,fmask=133,nosuid,nodev` |
| `vfat` | `vfat` | `uid=1000,gid=1000,umask=022,showexec,utf8,shortname=mixed,flush,nosuid,nodev` |

Freshly formatted `ext4` and `btrfs` root directories are chowned to uid/gid `1000:1000`.

Managed secondary volumes at `/srv/storage/<name>` and their `~/Drives/<name>`
projections stay mounted `nosuid,nodev`. When a POSIX Linux volume (`btrfs`,
`ext4`, `xfs`) hosts the compute store, LOCachy makes a private bind mount of
`<base>/podman` onto itself, retaining `nodev` but dropping `nosuid` only there.
Before clearing `nosuid`, LOCachy verifies every path component has no symlinks,
that `<base>/podman` is mode `0700` owned by the operator, and that the tree
contains no nested mounts, no setuid/setgid files outside the operator's UID/GID
and subordinate ranges, and no host-namespace file capabilities. The rest of the
volume, including `data/`, `vms/`, `jobs/` and other user files, retains
`nosuid,nodev`. This is done when the volume is selected with
`set-compute-storage` and whenever it is mounted, before anyone fills the store.

Non-POSIX filesystems (`vfat`, `exfat`, `ntfs`) and filesystems with
superblock-level `nosuid` are refused for compute storage: a bind mount cannot
make a usable store there. To unmount a volume hosting the store interactively,
`locachy-storage umount` takes the maintenance lock exclusively. It refuses if any
compute containers or VMs are active; otherwise it unmounts `<base>/podman` before
the volume itself.

## Settings integration

**Settings → Storage → Storage Volumes** lists the managed volumes and unmanaged internal disks. Under **Settings → Compute & VMs → Compute Node → Compute storage volume**, use `Left`/`Right` to choose the default location before the store is populated and while no compute workloads are active. Press `m` to mount or unmount the selected volume. The default `compute_storage=""` in `/etc/locachy/rc.conf` uses `/var/lib/locachy/compute` on the root disk. The private mount lets guest setuid helpers (`sudo`, `newuidmap`) and nested rootless containers work in place on an eligible Linux volume as on the root disk; see [Unprivileged containers](COMPUTE.md#unprivileged-containers). Settings and `locachy-compute status` report whether the active Podman store still sees `nosuid`, checking its live mount namespace when present (`storage.nosuid` in JSON, `storage_nosuid` in TSV).

## Tests

```sh
src/tools/test-storage.sh   # schema, NVMe swap, duplicate-UUID fail-closed, --root, key perms, mkfs.ext4/btrfs RAID1, live ~/Drives projection
src/tools/test-compute.sh   # includes --volume role enforcement and compute_storage fail-closed routing
```

Test seams use `LOCACHY_*` environment variables: `LOCACHY_VOLUMES_FILE`, `LOCACHY_KEYS_DIR`, `LOCACHY_STORAGE_ROOT`, `LOCACHY_DRIVES_DIR`, `LOCACHY_STORAGE_RC` (when unset or empty, `LOCACHY_RC_CONF` is used; when both are unset or empty, `/etc/locachy/rc.conf`; each must be an absolute path when set), `LOCACHY_STORAGE_LSBLK_JSON`, and `LOCACHY_STORAGE_MOUNTINFO`.
