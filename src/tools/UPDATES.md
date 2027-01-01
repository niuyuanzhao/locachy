# Package and source updates

[中文](UPDATES.zh.md)

`packages` shows the plan before applying it. `locachy-pkg plan` and
`locachy-pkg apply [TARGET...]` are the same backend used by that interface.
Checking does not install repository packages or execute a downloaded recipe on
the host.

## Source first, then the matching host

When LOCachy's source update is selected, Apply installs that source and its
package tools first. The updated updater checks again before changing host
packages or rebuilding containers. Recipes and contracts therefore come from
one installed source tree, rather than old recipes with new tests. Host-only
Apply keeps the installed source and its tests.

A source installed before a failed build remains marked as not built. A later
Check must keep offering its program rebuild; matching host package versions
alone do not mean its new programs were built. If package-tool installation or
package declaration failed, Apply retries that source setup before planning the
host. The second phase stays on the selected source; a newer commit discovered
at the end is offered in the next plan, not silently installed mid-update.

`/usr/local/lib/locachy/source-commit` is the source applied: the commit whose
update has all been done. Fetching a commit, or Apply putting its tree in
place, does not change it. Until a plan has nothing of that update left (its
local packages built, its declared packages installed, its programs built),
the commit is pending in `/usr/local/lib/locachy/source-pending`, and the
plan carries a note naming both. An update that stopped (a build waiting for
source signing keys, say) therefore leaves the earlier commit as the applied
one; the Apply that finishes it records the new one. `packages` and the
About page of `settings` show the applied commit, `packages` the pending one
too. When the commit fetched is the applied one and nothing of it is pending,
Check offers no source update: an installation puts only part of that commit
in `/usr/local/src/locachy` and adds its chosen modules to the packages and
rc.conf there, so the tree is not compared with it.

`declare-packages` records the base and optional-module package definitions.
Source additions for an enabled module enter `/etc/locachy/packages`
automatically. Explicit removals stay removed. A missing record starts from the
shipped 08d2a66 definitions, not from an assumption that every optional module
is enabled. A module is enabled here when its first package is declared. The
script only declares packages; it does not install them.

Missing declared repository packages are pinned with the host transaction and
installed in each candidate's disposable build/test root as well as the host's
final transaction. A newly required library must not be supplied manually just
to make the new tests compile. Local and AUR builds fail separately, and
either failure stops before the host transaction.

## AUR source signing keys, dependency resolution and updates

When an AUR recipe depends on a virtual or `provides` package not supplied by
the enabled repositories, `locachy_aur.py` queries matching candidates from the
AUR (both exact package name and `provides` entries that satisfy the version
constraint) without guessing by package name suffix:

- If **one** AUR package satisfies the dependency (and no different choice was
  previously recorded for it), it is selected automatically.
- If **multiple** AUR packages satisfy the dependency, LOCachy looks up a
  recorded choice in `/etc/locachy/aur-providers.conf` (`CAPABILITY=PACKAGE`).
  If the recorded package still exists and satisfies the dependency, it is used
  automatically.
- If no choice is recorded and **exactly one** of them is named in the
  configuration of an app (`package=` or `extras=` in
  `/etc/locachy/containers/NAME.conf`, which its preset fills in), that one is
  used: naming it there was the choice. This also holds when the app is built
  again alone, as an update of just one of its packages does.
- If **no** choice is recorded yet — or if a previously recorded package is no
  longer available or no longer satisfies the dependency's version constraint
  (even when only one candidate remains) — the job stops before building or
  changing anything with status `4` (the job's `choices` state) and lists every
  matching candidate with its version, votes, out-of-date status and
  description.

In `packages`, press `p` (or click `[p: choose provider]`) to pick from the live
AUR list and save the choice to `/etc/locachy/aur-providers.conf`, then press
`g` to continue the job. During installation, the installer pauses with the same
status `4` (both during preflight before any disk writes and during the target
build): press `s` (or click `[s: choose provider]`) in the installer UI or run
`locachy-install --set-provider CAPABILITY PACKAGE`, then press `c` (or run
`locachy-install --resume`) to continue; choices made during preflight are
carried into the target's `/etc/locachy/aur-providers.conf`. From a terminal on
an installed system, record or clear a choice with
`sudo locachy-build --set-provider CAPABILITY PACKAGE`,
`sudo locachy-build --clear-provider CAPABILITY`, or inspect saved choices with
`locachy-build --providers`. Saved choices can also be reviewed and cleared in
Settings under **Software & Updates → AUR Dependency Providers**.

Explicitly requested packages keep their exact recipe name when that name
exists in the AUR, and an explicit root requested in the same batch satisfies
dependencies it provides without prompting. `locachy-build` prebuilds the
resolved AUR dependency providers inside the disposable build root before
building the dependent package, and `locachy-build --files` matches cached
packages by both package name and `.PKGINFO` `provides` using the same recorded
choices (failing closed if cached packages are ambiguous or contradict a
recorded choice).

Host AUR packages fall into two groups during `locachy-pkg apply`:

- **Blocking host AUR packages** whose current dependencies would block the
  pinned repository upgrade (such as a shared-library soname bump like `libjxl`
  `0.12` to `0.13` while the AUR package keeps the same version), or whose
  installed files sit under a stale `usr/lib/pythonX.Y/site-packages/`
  directory for a different `python` minor version, are built before the host
  transaction inside a disposable target root upgraded to the pinned repository
  snapshot. Local patched packages build first using the shared jobserver pool,
  then blocking AUR packages build serially with the full slot budget and
  persistent builder home caches (prioritizing any planned package that owns
  `usr/bin/pikaur` so later AUR workers inherit a runnable helper; if `pikaur`
  is absent or cannot run against the upgraded Python, `locachy-build` falls
  back to `makepkg` directly or bootstraps it inside the disposable root). All
  sealed local and blocking AUR outputs are co-installed and verified together
  in a fresh disposable root (target dependency and soname closure via
  `pacman -T` for AUR outputs, smoke gates for tracked local packages), then
  installed alongside the repository upgrades in one host `pacman -Su`
  transaction. A build or validation failure there stops before any host
  package or database changes.
- **Non-blocking host AUR updates** (newer AUR versions that do not block the
  repository upgrade) are built and installed independently per package once
  the host update succeeds (after the `apps` and `host` steps finish, before
  containers). If one such package fails to build, its previous installed
  version stays in place and neither the host upgrade, `locachy`, other host AUR
  updates, nor containers are halted.

Every build starts from pikaur's clones of the AUR recipes as the AUR has
them: a build leaves its clone changed (makepkg's `pkgver()` of a VCS recipe
writes `PKGBUILD`, pikaur writes `.SRCINFO` again), and git refuses the next
pull once the recipe changes on the AUR. `locachy-build` therefore resets each
clone (`git reset --hard`, `git clean -fdx`) before building, and removes one
git cannot clean; pikaur clones it again. pikaur's per-package build
directories go as well: a meson or cmake build directory configured by an
earlier build points at a source layout the recipe may no longer have. The
download caches (Go, Cargo, git) stay until the Apply ends; then the build
user's home keeps only its keyring (One rebuild per Apply, and the caches).

Before Apply changes the app presets, the repository databases or the packages,
it looks up the source signing keys for the **selected** targets' AUR builds
(skipping unselected targets and running or frozen containers), using
`locachy-build --check-keys`. When the same Apply also installs a LOCachy source
commit, that source is installed first, as always, and the updated updater looks
the keys up before any host target; a refusal then leaves that source in place
and changes nothing else. That command resolves each recipe and its AUR
dependencies (stopping with status `4` / `choices` if any multi-provider or
stale recorded dependency needs a choice), reads their `validpgpkeys` from the
AUR, and looks the keys up in the build user's keyring.
It builds nothing and does not fetch, import or trust any key. If any key is not
trusted yet, the whole Apply is refused with status 3 (the job's `keys` state).
For each key it shows the package, the fingerprint, the recipe that declares it
(with its `.SRCINFO` link), the recipe's signature sources, and the upstream project
to check it with. It also shows the command to run as root once the key has
been checked: `locachy-build --trust-key FINGERPRINT` (packages shows it with
`sudo` in front, to run in a terminal). Nothing was changed, so
Apply can simply run again after the keys are trusted. This refusal is reported
as `refused before any change`, never as `not done`. `not done` means a target
failed after it had begun. Only a person adds a key, and no option or variable
skips the lookup. The build itself still stops for an untrusted key as a
second line of defence.

## App presets

The app presets come from their own repository (`apps_repo`, `apps_branch`),
not from the source. Check pins their catalog's commit as the `apps` target;
Apply installs it after the source and before the host, merges the
configurations that follow a preset, and never builds or installs packages
for it. A failure there stops nothing else. See [APPS.md](APPS.md).

## Container rebuilds

After `apps`, `host`, and any non-blocking host AUR updates complete, Apply
processes the remaining container targets. Running or frozen
containers are reported as not done and left untouched without blocking closed
containers. When multiple closed containers are updated, Apply deduplicates
their planned AUR and local packages and builds each unique package once into
`/var/cache/locachy-pkgs` before rebuilding overlays (if a batched AUR build
fails, it isolates per package so unrelated containers still proceed, and logs
which failing package kept a container on its previous build).

Isolated container overlay builds (`locachy-app build`) then run in parallel
up to a bounded worker count (`min(4, max(1, cpus // 2))`, overrideable with
`LOCACHY_CONTAINER_WORKERS`), buffering each container's output so logs stay
grouped under its target header. Inside each overlay build namespace,
`/var/cache/pacman/pkg` is mounted read-only as the first pacman `--cachedir`
and a per-container temporary directory is listed second; completed downloads
are promoted atomically (signatures before archives) back into the shared
host cache. Apps with real-system access (`host="1"`) mutate the host pacman
database and always stay serialized after isolated container builds finish.

Whenever `host` and `locachy` succeed, Apply settles `source-pending` and
refreshes the saved update plan even if an individual app preset, non-blocking
host AUR package, or container fails (Apply still exits non-zero and lists the
failed apps so the failure is visible). If `host` or `locachy` itself fails,
the previous plan stays in place for retry.

## One rebuild per Apply, and the caches

Every pacman transaction runs the rebuild hook (`91-locachy-rebuild.hook`),
which builds LOCachy's programs again against the host (`make.sh --boot`).
An Apply runs several host transactions (keyring, host, GPU packages, host
AUR updates, host apps); while it runs, their hooks only say that the
programs are built when the update ends, and Apply builds them once, last,
after the containers. It does so also when a target failed on the way, so a
deferred rebuild is never lost; one that fails is offered again by the next
Check. A pacman transaction run by hand still rebuilds at once.

Builds share one pool of job slots, as many as the CPUs this process may use
(its affinity and cgroup `cpu.max`) and the GiB of memory it may take
(`MemAvailable`, cgroup `memory.max`): `locachy_transaction.py build-slots`.
The slots are tokens of a GNU make jobserver. A prepared update's package
workers take them as they always have (each package build root also needs 2
GiB of disk). `make.sh` compiles the base library and the programs in the same
way: each compile takes a token, and gcc's link-time optimisation takes the
jobs of a link from the same jobserver, so compiles and links together never
use more slots than the pool has; `make.sh` started inside a build joins that
build's jobserver. Each compile's output is printed whole, in the order the
compiles started, with one `FAIL` line for each output that failed.

A new installation runs `make.sh` twice: against the complete package set, and
again once the choices made for this computer (machine profile, keymap, account,
driver packages) are in the new root. The second run does everything except
compile what would come out the same. Both runs have `--reuse
/.locachy-installer/programs`, a record of what the programs were compiled from:
the source, the compiler, the libraries' flags, each installed package with a
header, a library, a `.pc` file or a part of gcc or musl (by the checksums pacman
keeps of its files), and the checksum of each program made. If any of these
differs, everything is compiled again and the log says what changed. Updates and
the rebuild hook do not use the record: they always compile everything.

An AUR or local build outside a prepared batch (a non-blocking host AUR update,
a container's AUR package) runs alone under the builder lock and gets the pool's
slots as its make jobs; a recipe with `options=(!makeflags)` still builds with
one.
`/etc/pacman.conf` asks pacman for five downloads at once
(`ParallelDownloads = 5`, upstream's default); an installation made before
gets the line the next time `locachy-repos apply` writes the file.

Downloaded packages go to one place, the host's pacman cache
(`/var/cache/pacman/pkg`): the host's transactions, the build roots and the
container builds all take from it and add to it. After an Apply whose `host`
and `locachy` steps succeeded, the package files nothing installed uses are
deleted, so the caches do not grow with every update:

- In pacman's cache a file stays while its exact version is installed on the
  host or in a container (in the container's current build). This is
  `pacman -Sc` with its default `CleanMethod = KeepInstalled`, over the host
  and every container at once, which pacman itself cannot do (it reads one
  database). Older versions, packages nothing has installed, unfinished
  downloads, and pacman's copies of LOCachy's own packages (named with their
  hash, kept as the prepared artifacts instead) go.
- In `/var/cache/locachy-pkgs` (what `locachy-build` made) a file stays while
  its exact version is installed somewhere, or as the newest build of a
  package an installed one needs to be built again (its `makedepends`,
  followed through `provides`).
- Each Check makes a prepared snapshot under
  `/var/lib/locachy/local-packages/transactions`. Saving a plan deletes the
  snapshots that neither it nor an installed local package's record names.
- The build user's home (`/var/lib/locachy/builder/home`) keeps its keyring,
  the source keys a person trusted. What builds left there (recipe copies and
  their sources, AUR clones, Go's, cargo's and npm's caches) goes; the next
  build downloads what it needs again.

A running pacman (its database lock) or a running build keeps its cache as
it is; the next Apply cleans it. The last installed archive of each local
package stays in `last-good`, which Apply keeps for rolling back.

## When an update takes effect

An update takes effect by itself; nobody has to choose when to restart.
When a system job ends (an Apply, a package or kernel change), process 1
looks for what still runs from files the update replaced, and acts on it:

- **Services** whose files changed restart at once.
- **Process 1** itself, when its program changed and the kernel did not, is
  replaced in place: the new program takes over everything that runs.
  Containers, open programs and screens (the shared display, the extended
  display, the lock screen), SSH sessions and compute environments stay as
  they are; nothing closes or pauses. It waits only while a system job runs,
  a screen or input handover is under way, or the lock screen is starting or
  stopping, and is replaced the moment that ends.
- **A new kernel**, or a change to a service that cannot restart while you
  work, needs a system restart. The two message buses are such services
  (restarting one cuts every program's connection); rc.conf declares them
  with `live_restart_session_bus="0"` and `live_restart_system_bus="0"`. The
  restart waits for open programs and app containers, host SSH sessions, active
  compute environments (see below), and system jobs. Extended display
  (`extdisplay` / `extdisplay --send`) does not block this idle restart, so a
  machine serving only as a display or remote screen link still restarts on its
  own once idle.
  Then it switches to the new kernel directly (kexec: a fast switch, without the
  firmware), or restarts fully through the firmware when the setting below asks
  for that, when kexec could not keep the disk's automatic unlock (the TPM sealed
  to PCR 11 with your own Secure Boot keys), when the boot image carries a
  DeviceTree, which kexec does not replace ([ARCHITECTURES.md](ARCHITECTURES.md)),
  or when kexec fails. Until then the running kernel keeps working, its modules
  included.
- **Your programs** still on old files are not closed: they use the new
  version from their next start, and are named until then.

An idle systemd compute container does not hold back a restart. It is idle for
this purpose when it has no SSH sessions, detached background sessions, user
services outside `user@*.service/init.scope`, local maintenance shells, open
GPU or accelerator file descriptors, or guest `systemd-inhibit` `block` or
`block-weak` locks for `shutdown`. A lock for `sleep` alone does not delay a
restart. Active systemd containers, containers running without the systemd
cgroup layout, and running micro-VMs do hold it back. The `blockers=` line in
`/run/locachy/update-state` identifies what the system is waiting for. For a
systemd container it includes the activity summary, for example
`compute:env-NAME (1 SSH; GPU active)` or `compute:env-NAME (4 detached)`.
Process 1 rechecks on kernel `inotify` events from cgroups and the guest's
`/run/systemd/inhibit`, or on GPU device closes when a device is open but no
other workload is detected. See
[Activity and idle detection](COMPUTE.md#activity-and-idle-detection).

No running work is stopped or killed to make the system idle.

A system that was started from another boot image than the installed one, for
example from `LOCachy (Previous)` in the firmware's menu ([EFI.md](EFI.md)), stays
on it: it takes over neither the new kernel nor the new process 1 by itself, and
says so where an update's state is shown. The next update takes effect again as
above, and a restart starts the installed image.

Two settings, in Settings → Software & Updates → Software Update, are
written in rc.conf with their defaults:

| Setting | rc.conf | Values |
|---|---|---|
| Updates take effect | `update_apply="all"` | `all`: all of the above by itself; `services`: only services restart by themselves, process 1 and a new kernel wait for a restart by hand; `off`: nothing restarts by itself |
| System restart for updates | `kernel_swap="kexec"` | `kexec`: a fast switch where the machine allows it; `reboot`: always a full restart through the firmware |
| Allow paired computers to run updates | `extdisplay_remote_update="0"` | Off by default. When on, any paired computer (never a cable one-time session code) may check, trigger updates, view update state and raw job output, and fast-reload Extended display over the authenticated link while Extended display is open. Source signing keys and AUR dependency choices remain local `sudo` decisions on the host, and host restarts continue to follow `update_apply` and `kernel_swap` when idle. |

What is still pending is shown whatever the setting. The top bar has an
**Update** block while something waits (how many things it waits for,
switching, or failed). Home's header names the pending step and what it waits
for, as words: a system job, a screen handover, the lock screen, a program, a
container, an SSH session, a compute environment. packages shows the same line
above the plan, and after an Apply its outcome: still being checked until
process 1 has looked after the job, then the services restarted, process 1
replaced or waiting, a restart and what it waits for, or the failure and its
reason. `locachy-pkg status` prints it, and an Apply prints it at its end.
They all read `/run/locachy/update-state`, which process 1 alone writes, and
show only what it says.

At its end an Apply first records, from what is known on the machine, what was
done, what is left and that the source is installed. It then waits until process
1 has restarted the services whose files were replaced and the network is again
what it was, and checks online once more; if the network does not come back or
that check fails, it says so and the first record stands.

## If the running updater cannot check

Check looks for a newer LOCachy source before anything else. When one is
there and the running updater then cannot check the host (its recipes,
contracts or mirrors fail), the plan still offers that source: the host and
the containers say `checked after the LOCachy source update`, with a note
giving the reason. Applying any of them installs the source first, and the
updater it brings checks the rest. Without a newer source the check fails
as below.

The `c` / Check action runs the current updater first. If it reports that it cannot fetch updates, the message must include pacman's actual repository, HTTP, signature, database, or filesystem reason; `checkupdates`'s generic `Cannot fetch updates` is not enough. A failed check changes no host package database, published repository database, package, or successful plan. The full job log is available in the output pane.

When Check fails because of a repository, mirror, recipe, recipe-check, or AUR error — or whenever LOCachy's own source and updater should move forward before checking the host — update LOCachy's source and updater alone:

- In `packages` (Updates page), press `u` (confirm `y`); or as root run:

  ```sh
  locachy-pkg source-update
  ```

This runs as its own fixed system job (`locachy-source`, holding `/run/locachy/pkg.lock`), fetches `update_branch` of `update_repo` (checking `trusted-signers` when configured), atomically publishes `/usr/local/src/locachy` through the same source journal as Apply, and runs `install-pkg-tools` and `declare-packages` without touching pacman databases, local recipes, AUR, host packages, or containers. While `source-unbuilt` is pending, `install-pkg-tools` leaves the installed shared modules under `/usr/local/lib/locachy/` untouched for un-rebuilt tools and the updated package tools load their own modules from `/usr/local/src/locachy/link/`; on the next Apply, `make.sh --boot` updates all shared modules, scripts, and binaries together before isolated containers build. Any previously saved plan is invalidated by `plan_inputs()`, and `source-unbuilt` remains until the next `c` / Check and `a` / Apply updates the host and rebuilds LOCachy's programs.

If an older installed updater predates `source-update` or itself fails before `source-update` can run, repair it as root (with `sudo`, in a terminal) without reinstalling or rebooting:

1. Obtain the candidate `locachy-pkg` file from the exact reviewed LOCachy source and save it as a normal file. Do not pipe a download into a shell. Verify the complete SHA-256 supplied with that source:

   ```sh
   sha256sum locachy-pkg
   ```

2. Run the repository's `tools/repair-updater.py` with the candidate path and the complete lowercase SHA-256. The helper parses the candidate without executing it, refuses a symlink or writable target, takes `/run/locachy/pkg.lock` without waiting, refuses a running pacman database, saves the old file as a hash-named hard link, and atomically installs the checked file. It performs no package transaction and does not restart a service.

   ```sh
   sudo python3 -I tools/repair-updater.py ./locachy-pkg FULL_SHA256
   ```

3. Run `sudo locachy-pkg source-update`. It installs the rest of the reviewed source, so the updater and its helper modules are of one version. Then press `c` again. That Check is a normal `pkg-plan` job. If it still fails, the displayed pacman error is the reason to fix; no network failure should be guessed from it.

An accepted package job is not killed by the repair helper. If the package-domain lock is busy, wait for the job shown in Home/Packages and run the repair again. The old updater remains in place on every failed verification or interrupted publication.

This is a recovery path for a stale updater, not a second update mechanism. Once the normal source-first update completes, `install-pkg-tools` installs the updater from that committed source in the ordinary job.

## Repository stack

LOCachy reads its repositories as one stack, most optimised first: CachyOS's
builds for this CPU and each level below it, then ALHP's, then `[cachyos]`, then
Arch's (`locachy-repos` writes the order). On ARM64 the stack is Arch Linux ARM's
repositories alone ([ARCHITECTURES.md](ARCHITECTURES.md)). Of a package, the
newest version wins, whichever layer carries it. Only an exact version tie goes
to the higher layer.

A board's own kernel, `linux-board`, has a repository of its own on this machine
([ARCHITECTURES.md](ARCHITECTURES.md), A board's own kernel). Check looks for a
new version where the kernel comes from and makes the package here; Apply then
installs it with everything else. When the server does not answer, or its key is
not trusted, Check says so, the installed kernel stays, and all other updates go
on. If a new one does not start this machine, choose `LOCachy (Previous)` in the
firmware's boot menu ([EFI.md](EFI.md)). The package before is kept as well, in
`/var/cache/locachy-pkgs/board`. To install it by hand, with the kernel's
release for RELEASE (`ls /usr/lib/modules`), whose modules may still be there:

```sh
sudo pacman -U --overwrite 'usr/lib/modules/RELEASE/*' /var/cache/locachy-pkgs/board/FILE
```

The next update brings the newer one again.

A rebuild of the same release carries a higher `pkgrel` suffix (`3.6.5-1.1` is
newer than `3.6.5-1`), so a layer that has rebuilt a release wins over the old
build below it.

pacman by itself takes each package from the first repository that has it, however
old that build is. A layer that has not rebuilt a new release yet keeps its old
version, and the sonames it links, in front of the newer build below. That is how
an optimised openssl and a tor built against it could be held back while Arch's
newer openssl was offered: the update then broke.

`locachy_stack.py` applies the rule. It is used by:

- Check and the plan. A bounded `pacman -Sy` with an explicit private DBPath
  refreshes into a fresh staging directory under
  `/var/lib/locachy/checkupdates`, then atomically replaces
  `/var/lib/locachy/checkupdates/sync` once verified. The staging directory
  starts with only the last completed merge's databases, byte for byte and with
  the mirror's time, as `stack-merge.json` records them (never a `.part` or an
  unrecorded file). pacman then downloads only the databases a mirror reports
  newer (as `pacman -Sy` does, not `-Syy`), and verifies every one its
  repository signs (Arch and Arch Linux ARM sign none), a kept one
  against the signature the mirror serves now; one that does not verify with
  its kept copy is downloaded again whole. When no database changed, the merge
  is not run again. When a mirror answers HTTP 200 with a
  mismatched database and signature (which `libalpm` does not fall back from),
  `locachy_stack.py` visibly retries the affected repository against its next
  configured mirror(s) without weakening `SigLevel`. The stack's view of them is
  `/var/lib/locachy/checkupdates/merged`. The updates, the information shown and
  the search all read that view. ALHP's mirrors are ranked mostly by speed
  (Mirror ranking, below), so an older mirror can still supply the databases;
  the update then follows that mirror's data.
- Apply on the host. The merged databases replace `/var/lib/pacman/sync` under
  pacman's own lock and are recorded in `/var/lib/locachy/sync-published.json`.
  When a host update (or a disposable prepared build root) includes updates to
  installed packages owning `/usr/share/pacman/keyrings/*.gpg`, those keyring
  packages are upgraded first against the same verified snapshot so their
  install scripts populate new keys before `pacman -Su` verifies the rest.
  LOCachy never runs `pacman -Syu`: a raw refresh would take the packages back
  out of the stack.
- Fresh roots (`make-root.sh`). The databases are fetched aside and merged into
  the new system, which records them as its published set and installs with
  `pacman -S`.
- The repository checks and keyring maintenance of `locachy-repos`, before a
  section is turned on or off or when rebuilding the package trust chain.

The merged databases are rewritten, so they carry no signature of their own. Their
packages are still signature-checked: `SigLevel` is `Required DatabaseOptional`,
which accepts the unsigned database, and every package keeps its own signature.

A rewritten database is dated at the epoch. pacman's refresh downloads a database
only when the mirror's copy is newer than the local file, and still fetches a
signature the file lacks. Dated when it was merged, a rewritten database could
look newer than the mirror's: pacman kept it, paired it with the mirror's
signature, which it never matches, and every refresh failed. Dated at the epoch,
it is fetched again whole, with its signature, by a plain `pacman -Sy`, and the
guard below then sees that it was replaced.

`locachy-pacman-guard` refuses a pacman transaction typed by hand when the host's
databases are no longer the ones LOCachy published, for example after a plain
`pacman -Sy`, and it changes nothing. Run `locachy-pkg plan`, then
`locachy-pkg apply host`, to publish the stack again. A system that has not had a
LOCachy update since the record was introduced has no record yet, and nothing is
refused for that reason until its first update writes one.

A build root (`locachy-build`) is a disposable copy of the host, not the
installation, so the host's own hooks in `/etc/pacman.d/hooks` (this guard, the
boot image, the rebuild, `92-locachy-runtime.hook` and `93-locachy-ime-deploy.hook`)
never run in it: a
build's own pacman, installing build dependencies such as `dkms` for an AUR
package, neither takes the host's package domain nor touches host services or
rebuilds the host. On the live host (where LOCachy's PID 1 runs without
systemd), `92-locachy-runtime.hook` (`locachy-runtime-hook`) makes the services
LOCachy already runs reload what a transaction changed: `udevadm control
--reload` (and trigger/settle unless disabled) for udev rules, and system D-Bus
`ReloadConfig` for bus configuration. That is all it does. sysctl, binfmt,
tmpfiles and modules-load files that packages ship are not applied, by this hook
or at boot: process 1 applies only LOCachy's own
`/usr/local/lib/sysctl.d/50-locachy.conf`, and widening what runs or changes at
boot is a person's decision, not something a package update does.
`93-locachy-ime-deploy.hook` (`locachy-ime-deploy --hook`) atomically deploys
`/var/lib/locachy/rime` and signals `locachy-bar` when Rime schemas, plugins,
`librime` or `/usr/share/dict/words` change; `sudo locachy-pkg ime-deploy`
forces the same redeploy and reload on demand, and `sudo locachy-pkg rebuild --force`
passes `--force` through to `make.sh`.

## Package keyring maintenance

`locachy-repos keyring` (system job `repos-keyring`, or **Package keyring** under
Settings → Software Sources) maintains and repairs the pacman PGP trust chain
without weakening `SigLevel` or importing unknown keys automatically:

1. Restores missing verified non-packaged keyring files referenced by
   `/etc/pacman.conf` (using the single checksum-verified source in
   `locachy_install_keys.py`).
2. Rebuilds `GPGDir` atomically in a sibling staging directory via
   `pacman-key --init` and `pacman-key --populate` (covering every `*.gpg` in
   `/usr/share/pacman/keyrings`), refreshes already-trusted root keys through
   `locachy-net`, and swaps the rebuilt directory into place under pacman's
   database lock with rollback on error.
3. Discovers installed keyring packages dynamically (`pacman -Qoq
   /usr/share/pacman/keyrings/*.gpg`), checks for file damage (`pacman -Qkk`),
   and upgrades outdated or reinstalls damaged keyring packages inside a private
   mount namespace (`with_local`, leaving `/var/lib/pacman/sync` intact). If a
   full repository refresh fails because one repository requires a newer keyring
   package hosted in another, each repository is checked individually under
   strict `SigLevel` so verified repositories can upgrade the keyring packages
   first.
4. Runs `/usr/bin/archlinux-keyring-wkd-sync` in `locachy-net` when installed.
5. Verifies a clean full refresh across every configured repository and records
   `/etc/pacman.d/.locachy-keyring` only after all repositories pass. On failure
   it leaves the record unwritten and reports the real pacman error, system UTC
   time, and manual verification commands.

## Mirror ranking

`locachy-repos rank` ranks the mirror lists in `/etc/pacman.d` from this
machine: Arch's with reflector, CachyOS's and ALHP's with rate-mirrors. On ARM64
there is one list, Arch Linux ARM's: rate-mirrors ranks it by speed in its
`archarm` mode, plain HTTP mirrors included, and when that gives no mirror, the
mirrors of the present list are timed. Ranking runs
as a system job and goes through the network layers that are on. A list is
replaced only when its ranking gave mirrors. A list that an earlier ranking
wrote also stays when the new ranking gave fewer than half as many mirrors: one
test round in which most mirrors timed out once cut CachyOS's list from 16
mirrors to 1. The job log then says so, and the ranking still counts as
complete. A list that came with a package is replaced by any ranking that gives
mirrors. Settings ranks them by hand under
Software Sources, on the Mirrors line (Enter). That line also shows when the
last complete ranking ran: the one that gave every list mirrors, recorded in
`/etc/pacman.d/.locachy-ranked`.

What a list holds: CachyOS's mirror API lists every CachyOS mirror with its
health and sync delay. Every mirror it lists as https, healthy, not out of date
and at most 10000 s behind (the RATE_MIRRORS_MAX_DELAY that cachyos-rate-mirrors
uses) is timed, and the list holds every one that answered (27 such mirrors on
2026-11-11). rate-mirrors' own cachyos mode times only two mirrors per country
near this machine, so its list was as long as the few it happened to reach: 16
in one test, 1 a few minutes later. Without an answer from the API, the mirrors
of the present list are timed. ALHP's candidates are the mirrors of ALHP's own
list, as upstream publishes it: the AUR's `alhp-mirrorlist` names the repository
and tag, and that tag's `mirrorlist` is fetched in `locachy-net` at each ranking
and kept as `.alhp-mirrorlist.upstream` beside the lists. When it cannot be
fetched, the ranking says why and times the mirrors of that last list (or of the
present one). The list holds every one of them that answered.

ALHP's and CachyOS's order follows the user's rule. It only orders; every mirror
that answered stays:

- The base order is speed, the fastest first.
- Among the mirrors at least half as fast as the fastest, the newest data comes
  first. ALHP's date is the Last-Modified of the database that was timed, read
  with a one-byte GET (a mirror may redirect to storage that refuses HEAD).
  CachyOS's is the sync delay its API reported, so no request is added. A mirror
  with a known date comes before one without; of two with the same date, or
  with none, the faster one comes first. So the fastest mirror is not always
  first: a mirror with newer data than its own, or with a date when it has
  none, comes before it.
- The other mirrors follow by speed.

The mirrors are also ranked again periodically:

- Who runs it. Process 1 starts the service `service_repos_rank`
  (`locachy-repos rank-timer`). It sleeps until the next ranking is due. Then it
  submits the fixed system job `repos-rank-due` (`locachy-repos rank --due`) and
  waits for it. The job checks again whether a ranking is due before it ranks.
- Interval. The interval is rc.conf's `repos_rank_days`, in days. Fractions are
  allowed: `0.5` means every 12 hours. Install writes `repos_rank_days="1"`
  (once a day) into rc.conf, and every update adds it where it is missing. 0 or
  less means only by hand; a value that is not a number counts as 1; more than
  3650 counts as 3650. In settings it is the line "Rank
  mirrors automatically" under Software Sources. Its choices are only by hand,
  or every 1, 2, 3, 5, 7 or 14 days. The line also shows the next ranking, which
  is the `next` line of `locachy-repos status`: a local time, `now`, or `off`.
- When it is due. The interval counts from the last complete ranking, whoever
  ran it, so a ranking by hand moves the next one later. Without a record, or
  when the last ranking left a list without mirrors, a ranking is due at once.
- Failure. A ranking that failed is tried again one hour later, not sooner.
  That covers a failed or cancelled job, and a ranking that left a list without
  mirrors.
- Changes. The service reads rc.conf and the record every time it wakes. It
  wakes when either changes, through inotify on `/etc/locachy` and
  `/etc/pacman.d`, and at the latest once a day. A new interval therefore needs
  no restart. Its timer runs on the wall clock (`CLOCK_REALTIME`), so a ranking
  that fell due during suspend or hibernation runs at resume.
- Turning it off. Set `repos_rank_days="0"`, or choose "only by hand" in
  settings. The service keeps running and ranks nothing. Do not delete the
  `service_repos_rank` line to turn ranking off: the next update writes it back.

## Package contracts

A prepared update is built and tested against one pinned host snapshot.
`locachy-build --validate-prepared DIR` installs the sealed candidates together
in a disposable target root and runs the trusted update smoke checks before
any host package transaction. The proof binds the complete artifact set,
target packages, source hash and required contract ID. Failed checks, missing
proofs and mismatches stop the update before the host package transaction.

A tracked recipe's `upstream.json` declares what the updater needs to know of it:
`gate` (the contract ID its proof must carry), `inputs` (every file of its
directory but `upstream.json`, the adapter and documents), `jobserver` (`make`,
`ninja` or `cargo`, the build tool that may join the shared job pool; `none`, a
recipe with no build step, which builds in the pool and whose generated recipe
fails if it has a `build()` or `check()`; absent: the build is serial; any other
value stops Check) and an optional `build_weight` (heavier
recipes are started first). The
update gate (`link/local-package-gate`) runs the recipe's own `tools/test-NAME.sh`
and passes `--update-smoke` when that test takes it, so a new recipe needs no
edit of the gate. A recipe with `"provider": "git"` (`pkgbuilds/gpu-unlock`) is
not part of the update's transaction: its upstream is a git repository, pinned
to one commit by `locachy_upstream.prepare_git_candidate`, built by `locachy-build
--local` on request, and its packages are installed and recorded as local
packages of that recipe.

Check asks Arch's packaging GitLab which commit the stable version's tag names
and takes the recipe's files at that commit. A commit's files never change, so
a tree already sealed in a candidate (of any recipe) from the same tag and
commit is read back from `/var/lib/locachy/local-packages/upstream/` instead of
being fetched again, once its recorded hash still matches. The tracked recipes
are checked at once. On ARM64 the stable version is the one Arch Linux ARM has;
when that is its own rebuild, which Arch has no tag for, the recipe is the one
Arch tagged for the release it rebuilt ([ARCHITECTURES.md](ARCHITECTURES.md),
Arch recipes on ARM64).

| Package | Retained in update smoke | Full checks run separately |
| --- | --- | --- |
| `labwc-locachy` | Installed headless startup, Wayland and clipboard-guard sockets | Target host-client rebuild; clipboard, restricted clipboard, guard policy and cgroup freezer; inner-edge snapping, bar-corner unit and corner snapping tests, and drop gate |
| `libmupdf` | Standalone Markdown heading anchors without system `cmark-gfm` | PDF, EPUB and `view-render` |
| `libpaper` | Repeated init/done, catalog cleanup and XDG ownership | ASan/UBSan with leak detection |
| `libva-intel-driver` | Driver `dlopen` ABI check and BT.601/BT.709/SMPTE 240M VPP capability advertisement | Same checks under ASan/UBSan with leak detection |
| `libinput` | Raised epoch, `libinput.so` provides, Panasonic circular-pad quirks, link and context creation | Patched upstream circular-scroll litest and pointer VM tests remain separate release checks |
| `libinput-tools` | CLI commands and helpers, no debug GUI, ELF/runtime dependencies and matching `libinput` release | No separate suite |

A patch that upstream has taken over is withdrawn by deleting its directory
under `pkgbuilds/`. A machine that has LOCachy's build installed goes back to
the repositories' package in its next update. LOCachy's build has a raised
epoch, so pacman takes it for the higher version, and `pacman -Su` alone would
keep it for good. Check therefore lists the package as `repo NAME OLD -> NEW
(the repository's again: LOCachy's build is withdrawn)`, and Apply names it to
pacman in the one transaction that updates the host; in a prepared update it is
in every build and contract root as well. After the transaction the build's
archive, its record and what else was kept of it under
`/var/lib/locachy/local-packages/` (`NAME.json`, `NAME.build.json`,
`upstream/NAME`, `last-good/NAME`) are deleted. Containers need nothing of
their own: they are built again after every change of the host, and what the
repositories have comes from there.

When no selected repository has the package, it is neither removed nor silently
kept: the update stops and names it. Remove the package (`locachy-pkg remove
NAME`), or select a repository that has it.

For development only, run `locachy-build --regress-prepared DIR SHA256`
against the same sealed candidates, normally on a disposable development host
or root before Apply. Pass the trusted SHA-256 of the fixed `plan.json` emitted
by the transaction snapshot/Check lock. Do not hash an untrusted plan after
the fact to authorize it. The command verifies the pinned inputs and the
original installed-package fingerprint before running any tests.

The full labwc gate creates a dedicated cgroup subtree and namespace and fails
without writable delegated cgroup v2. Logs go to `DIR/regression.*`; key-trust
notifications, update proofs and host packages are unchanged. The two libinput
packages use the same installed checks in both modes.

A prepared batch first runs one base stage: it brings a disposable root up to
the pinned repository snapshot once, and downloads into the host's package
cache every repository package the local builds will install (each recipe's
own `pacman -Sw`, which pacman verifies as always). Every later stage of the
batch stacks its own disposable root on a read-only view of that base, so the
snapshot is applied once, not once per package. Each independent package build
still has its own root, package database and keyring; its home is an overlay
on the build user's home that is thrown away after the build, and it reads the
host's package cache read-only (a package not there stops the build and is
named). The serial stages (AUR builds, contracts) use the build user's home
and the host's cache as they are. CPU affinity and quota, plus available
memory and disk space at runtime, determine how many roots can run at once.
`LOCACHY_BUILD_WORKERS` optionally caps that count.

GNU Make, Ninja 1.13+ and Cargo 1.69+ share CPU slots through a GNU Make FIFO
jobserver. Each active root has one implicit slot; every additional job claims
a slot from the shared pool. Workers are not pinned to a static CPU set, and
explicit upstream `-j1` is preserved. Compression and tests that do not use the
jobserver are limited per worker. When every build has ended the pool counts its
slots; a tool that kept or returned one is reported as a warning, as GNU make
does for its own jobserver, and each package is judged by its own result.

Recipes that declare no `jobserver`, unsupported build tools and dependencies
that require AUR use the original serial phase, which has all of the pool's slots: Make, Meson, CMake and Cargo
each get that many jobs. Compilation and signature failures never trigger fallback.
The per-package logs include actual `makepkg` start and end times. Final
validation still installs all candidates together in a fresh disposable root
before the single host transaction.

The builder reuses identical file-manager objects within its trusted build
check, and logs separate preparation, package, contract and host-transaction
stages. This exposes the longest path instead of attributing the whole update
to the last package named in the output. It does not skip a contract or a
post-transaction rebuild.

The output pane keeps the actual stage timings and any failed stage. The
prepared update retains its plan and gate logs under
`/var/lib/locachy/local-packages/transactions/`; a failed batch can be resumed
there without silently reusing an unverified artifact.

`tools/test-local-packages.py`, `test-update-transaction.py` and
`test-prepared-builder.py` check this orchestration with doubles.

## Adding package names

Host's Add field accepts names separated by spaces. Each is passed as its own
argument. The backend validates the entire request and looks up local recipes,
repositories and then the AUR before changing the manifest. Unknown names and
lookup failures leave the manifest untouched. Existing lines containing several
names are read as separate packages; removing one keeps the others.

Adding or removing leaves still runs reconciliation, not only a one-package
pacman command. A failed operation retains its output in
its system job's log, `/run/locachy/jobs/ID.log` (home lists the jobs,
[JOBS.md](JOBS.md)); a failed prepared update retains its plan and gate
logs under `/var/lib/locachy/local-packages/transactions/`.
