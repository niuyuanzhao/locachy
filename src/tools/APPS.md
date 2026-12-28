# App presets

[中文](APPS.zh.md)

The recipes offered in the application store (Edge, Firefox, WeChat,
ChatGPT and the others) live in a repository of their own, `locachy-apps`,
not in this source. This repository keeps only its built-in host tools'
presets (`src/containers/`: `foot.conf`, `code.conf`, `steam.conf`); `code.conf` and `steam.conf` run
system wrappers (`steam.conf` is enabled automatically when `steam` is installed,
using `gamepad="1"` for dedicated gamepad-group access without exposing keyboards
and `seat_stop="1"` so process 1 stops it cleanly before an exclusive seat opens). A format 2 store recipe can request real-system access with
`host="1"`; Packages shows the requested access and requires confirmation
before saving a new grant. Without that key, or with `host="0"`, the app
has the ordinary isolated filesystem.

ChatGPT is selected and installed from its store recipe, not by first
installing a host package manually. Its agent needs the real root, complete
home, host tools and terminal. It still has a process namespace and cgroup,
its own display/bus wiring, and home-managed start/freeze/resume/stop. It
runs as the user; sudo remains subject to authentication.

One helper reads and installs the catalog: `src/link/locachy_apps.py`
(installed by `install-pkg-tools` into `/usr/local/lib/locachy/`). The
updater loads it; `make.sh`, the live entry and `make-installer.sh` run it as
`python3 -I locachy_apps.py validate|catalog|bootstrap ...`.

## The repository (formats 1–5)

```
FORMAT          one line: 4
apps/NAME.conf  the presets
README.md, README.zh.md, LICENSE
tools/check.py  checks it with a system's own helper:
                python3 -I tools/check.py PATH/TO/src/link/locachy_apps.py
```

Its files are data. They are parsed and validated, never sourced or run.
The first invalid file rejects the whole catalog, and the installed catalog
stays as it is:

- `FORMAT` must be a format this system reads (`1`, `2`, `3`, `4` or `5`); otherwise
  `not compatible: format N`. Format 2 adds `host` and `wrapper`; format 3
  adds `tor`, `own_tor` and `own_tor_port`; format 4 adds `optional`, and format 5 adds `microphone` (earlier
  formats still refuse keys added after them). Update the system
  before its catalog: older systems reject a newer format visibly and keep
  their previous catalog.
- `NAME` is `[a-z0-9][a-z0-9._-]{0,62}` (not `window-*`). Each preset is a regular file (not a
  link), 16 KiB at most, and UTF-8. `apps/` holds nothing else and at least
  one preset.
- A line is empty, a `#` comment or `KEY="VALUE"`. Keys are `package`,
  `extras`, `command`, `arguments`, `network`, `camera`, `screencast`, `directories`,
  `desktop`, `x11`, in format 2 `host` and `wrapper`, in format 3 `tor`,
  `own_tor` and `own_tor_port`, in format 4 `optional`, and in format 5 `microphone`. An unknown key, a key given twice or any other
  line rejects the catalog.
- A value has no `"`, `\`, `$`, backquote or control character. `package` is
  one pacman package name; `extras` and `optional` are package names separated by spaces
  (`optional` packages are shown as toggles in Packages when creating or editing a container,
  adding or removing them from `extras`);
  `command` is an absolute path without `..` or spaces; `network`, `tor`, `camera`,
  `screencast` and `x11` (also `host`) are `0` or `1`; `directories` are absolute paths without `..`
  separated by colons; `desktop` are `*.desktop` names. `wrapper` is empty or
  an absolute path without `..` or spaces: a host program's (`host="1"`)
  launcher, run in place of its command, with the command's arguments, when it
  is installed (otherwise the command runs and `locachy-app` says so).
  `own_tor` is `0` or `1`, and `1` needs `tor="1"`. `own_tor_port` is empty
  or a TCP port, 1-65535 without a leading zero and never `9050` (empty:
  `9150`). `package` and `command` are required.
- **Packages → Containers → Microphone** (`microphone="0"` or `"1"`): off
  still allows playback, but denies audio capture, including other playback.
  New blank forms start off and save the value. An older file without the key
  retains recording, and a preset update cannot widen an existing app's access.
  The setting applies at the next app start. It is not a host-program or VM setting.
- **Screen sharing** (`screencast="0"` or `"1"`) controls whether an isolated
  app may ask to share a screen. It applies the next time the app starts.
  The chooser requires a screen selection each time (not an individual
  window). A real-system app can make the same request without this switch.
  The packaged desktop portal stays on the app's private D-Bus session:
  File Chooser and Settings still use their existing backends. Only screen
  sharing uses the app-scoped PipeWire connection; without it, there is no
  fallback to the host's capture or manager socket.
- When `tor="1"` is set with `network="1"`:
  - While full-system Tor (`service_tor`) is on and `tor-enforce` is loaded,
    `locachy-app` exports `TOR_PROVIDER=none TOR_SOCKS_HOST=127.0.0.1 TOR_SOCKS_PORT=9050`
    and loads a per-cgroup `nftables` table (`locachy_tor_app_NAME`, priority `-150`)
    permitting only IPv4 TCP to `127.0.0.1:9050` until the container stops.
  - While full-system Tor is off, the application is refused unless its
    configuration grants its own Tor: `own_tor="1"` (with `tor="1"`, an
    absolute command and a valid `own_tor_port`). Then home, files or the top
    bar warn and start it with its own Tor only after explicit confirmation
    (`--own-tor` on the CLI). The launcher exports
    `TOR_SOCKS_HOST=127.0.0.1 TOR_SOCKS_PORT=PORT` (`own_tor_port`, default
    `9150`), without `TOR_PROVIDER=none`: the program runs its own user-space
    Tor without colliding with port `9050` across mode switches. This mode has
    no host Tor-only firewall.
  - `own_tor` is a grant, never a package or program name. A recipe's
    `own_tor="1"` reaches a configuration only when a person saves it in
    Packages: the form's Tor row (offered with the network) shows no,
    full-system Tor only, or its own Tor too, and saving a new own-Tor grant
    asks on a screen of its own; refused, nothing is saved or built. With its
    own Tor, a Tor port row sets `own_tor_port` (9050 and anything that is
    not a port are refused); Save writes it out, `9150` by default. A
    catalog merge never changes `tor` or `own_tor` (see Merge).
  - Full-system Tor's and Clash's tables change only through
    `link/locachy_network.py` (settings, network-client, tor-client and
    clash-client; tor-enforce only prints its table and refreshes Tor's local
    networks under that helper's lock). Each
    change blocks everything but loopback and DHCP (table
    `locachy-transition`), replaces both layers' tables in one nft batch,
    commits rc.conf, and only then lifts the block. A failure keeps the block
    and `status` says `failed`: an uncommitted request stays blocked until a
    later `set` succeeds, a committed one is finished by `reconcile`. Tor
    through mihomo with Clash off is refused (exit 2), and so is turning a
    layer on when its program (`mihomo`, `tor`, or `lyrebird` for bridges) is
    not installed. tor-client and
    clash-client hold a lifecycle lock that tor and mihomo inherit and die
    with (pdeathsig), so a killed generation never runs beside the next one.

## On the installed system

- `/var/lib/locachy/apps/catalog/`: `NAME.conf` and `CATALOG`
  (`format`, `origin` = `repository`, `medium` or `bootstrap`, `repo`,
  `branch`, `commit`, `installed`, and for a bootstrap catalog
  `system_commit`).
- `/var/lib/locachy/apps/repo.git`: the shallow fetches.
- `/var/lib/locachy/apps/baseline/NAME.conf`: the preset each configuration
  last followed.
- `rc.conf`: `apps_repo` (absent: `https://github.com/niuyuanzhao/locachy-apps.git`
  on the host; `""`, `0` or `off`: no app preset updates) and `apps_branch`
  (absent: `main`). `LOCACHY_APPS_REPO` and `LOCACHY_APPS_BRANCH` override them,
  as `LOCACHY_UPDATE_REPO` and `LOCACHY_UPDATE_BRANCH` do for the source.
- Signatures: when `/etc/locachy/trusted-signers` is not empty, the catalog's
  commit needs a good SSH signature of one of its keys, exactly as the
  source's commits do. No key is imported automatically.

`locachy-pkg search`, the Packages form and the installer read the same
catalog (`LOCACHY_APPS_CATALOG` overrides where it is, for tests and the
live installer), including recipes requesting `host="1"`. The installed
catalog is validated against the format in its own `CATALOG`, not simply
against the newest format supported by the helper.

## Updates

Check fetches `apps_branch` of `apps_repo` into `repo.git`, verifies and
validates it, and compares its commit with the installed catalog. Its plan
rows (target `apps`):

- `repo locachy-apps OLD NEW_LABEL` and
  `catalog "app presets from branch BRANCH" OLD COMMIT` when they differ;
- `merge NAME "KEY KEY ..."` for each configuration that will follow its new
  preset, and `NAME rebuild "its preset names other packages" OLD NEW` when
  that changes the container's `package` or `extras`, so that the same Apply
  builds it again (also for an already-authorized real-system app);
- `note "NAME: preset requests real-system access; review Access in packages; current access is kept"`
  (or `isolated access`) when a recipe requests another access mode;
- `note "NAME: preset requests full-system Tor; review Tor in packages; current Tor grant is kept"`
  (also `no Tor`, `its own Tor`, `no own Tor`) when a recipe's `tor` or `own_tor`
  differs from the configuration's: neither is ever merged, so the grant stays
  until a person saves the form;
- `note "not checked: WHY"` when it cannot be fetched, verified or
  validated, and `note "bootstrap catalog from the system source, not from
  the apps repository"` while the catalog is the bootstrap one. With app
  preset updates off there are no `apps` rows at all.

Apply goes in this order: the source first (as before), then `apps`, `host`,
`locachy` and the containers. `apps` installs the commit Check pinned, from
`repo.git`, without fetching again: a remote that moved on after Check does
not change what is applied. A re-plan that does not check (after the source
is installed) reuses that pinned commit if `repo.git` still has it;
otherwise the apps part waits for the next Check. A failed `apps` says
`===> apps: not done` and stops nothing else; the containers it would have
rebuilt for a merge are left for later.

An apps-only Apply never runs `make.sh`, `locachy-boot`, pacman or
`locachy-build`, and never writes the source-unbuilt marker. A system
update never removes or overwrites the catalog.

The new catalog is written next to the old one and the two change places
in one step (`renameat2` `RENAME_EXCHANGE`). An interruption leaves either
the old or the new catalog, complete; the next switch removes what was
left aside.

### Merge

For each `/etc/locachy/containers/NAME.conf` whose `NAME` is in the new
catalog, the base is `baseline/NAME.conf`, else the old catalog's `NAME.conf`;
without either it is a configuration the user made and is never touched.
For each ordinary key of the base or the new preset, when the configuration
still has the base's value and the new preset's differs, the configuration
takes the new value (or loses the key when the new preset has none).
**`host`, `tor` and `own_tor` are never merged:** their existing values,
including an absent key, stay exactly as they are through every baseline
update. A changed `host` request is shown for review, not granted or revoked
in the background. Already-granted
real-system apps can follow ordinary argument/package changes. Comments,
other keys and values the user changed stay. The file is replaced in one
step, then its baseline becomes the new preset. A preset removed from the
catalog leaves its configuration as it is. Apply prints each change.

## The first update after the split

`make.sh`, before it replaces `/usr/local/share/locachy/containers` (now with
the host programs' presets only), runs `locachy_apps.py bootstrap` on it.
When there is no catalog yet, the app presets the old system installed
there become one (`origin="bootstrap"`, no commit, `system_commit` from
`/usr/local/lib/locachy/source-commit`). An existing catalog is never
touched. That first Apply runs the old updater's Check; the new updater only
re-plans after the source, without fetching app presets. The Check at the
end of that Apply, and every later one, fetches them; until the first
catalog from the apps repository is installed, the bootstrap note says so.

## Installation

In Packages, search for a recipe or select it in the new-app form. The form
shows Access and, with the network, Tor; saving a new real-system or own-Tor
grant asks for explicit confirmation.
Save and build uses the same `locachy-app build NAME` operation in both
modes. For real-system access it installs `package` and `extras` through
`locachy-pkg install`, checks the command, and only then marks the app built.
A failed install is visible and retryable. These packages are shared on the
host: removing the app configuration does not automatically uninstall them.

Systems that had the former system ChatGPT preset keep their configuration
and data. `make.sh` saves that old installed preset as its merge baseline
once, then removes only the obsolete system-preset copy. ChatGPT thereafter
comes from the store catalog.

- The live entry (`installer/locachy-install`) fetches the apps repository
  the way it fetches the source: `--apps-repo` and `--apps-branch`, else
  those of the installation being continued, else `apps_repo` and
  `apps_branch` of `/etc/locachy/source-origin.json`. The fetched source's
  own helper makes the catalog. When that fails, the catalog fetched before
  from there is used, else the medium's own
  (`/usr/local/share/locachy/apps-catalog`). It exports
  `LOCACHY_APPS_CATALOG` and `LOCACHY_APPS` (`fetched`, `fetched earlier`,
  `fetched before: WHY`, `bundled: WHY`).
- `locachy-install` offers the host programs (`SOURCE/containers`, host only)
  and the catalog's presets. `--describe-json` has
  `"apps": {"text", "not_newest"}` and `defaults.apps_repo`/`apps_branch`.
  An app it does not have stops the installation before any disk is
  touched (`Unknown app: NAME`); there is no generic preset for unknown
  names. Selecting a real-system recipe shows the existing host-program
  label and adds its `package` and `extras` to the target's host manifest,
  including when resuming from the target's pinned catalog. The whole catalog goes into the target's
  `/var/lib/locachy/apps/catalog`, the chosen presets into
  `/etc/locachy/containers`, and `apps_repo` (and `apps_branch` when not
  `main`) into `rc.conf`. The resume record keeps the catalog's commit; a
  continued installation uses the catalog its target has already.
- `make-installer.sh` needs `LOCACHY_APPS_SRC`, a checkout of the apps
  repository. A missing or invalid one stops the build with the reason,
  before anything is made; the medium never has an empty catalog.
  `LOCACHY_APPS_REPO`, `LOCACHY_APPS_BRANCH` and `LOCACHY_APPS_COMMIT` (else
  the checkout's git) are recorded in `source-origin.json` and the catalog.
  `.github/workflows/release-iso.yml` checks out
  `niuyuanzhao/locachy-apps` for it.

## Tests

`tools/test-apps-catalog.py` (in `test-interaction-regressions.sh`) uses
local git repositories as the apps repository. It covers every validation
rule, the incompatible format and the fetch failure that keep the old
catalog, an interrupted switch, a remote that moves on after Check, required
signatures, the merge rules, the rebuild row, an apps-only Apply that builds
nothing, the bootstrap, and search. `test-install.py` and
`test-installer-profile.py` cover the installer, the live entry and the
medium's catalog, including format 2 and host package/extras selection.

`tools/test-network-policy.sh`, `test-tor.sh` and `test-clash.sh` (in
`test-interaction-regressions.sh`) run as any user, in user and network
namespaces, with nothing leaving them. Subordinate ids (`/etc/subuid`,
`/etc/subgid`) add the nobody, tor-user and group checks. They count the
packets that leave under every network policy: in each transition, with a
failure injected at each step, through repeated toggles and when tor,
mihomo or their services are killed. `test-tor.sh` also checks that
`locachy-app` refuses a `tor="1"` container while full-system Tor is off or
its firewall is not loaded. The parts that need the tor program or a
delegated cgroup are skipped without them.

`tools/test-apps-lifecycle.sh` (in `test-interaction-regressions.sh`) drives
process 1's application operations (`init/apps.c`) with real processes: the
launcher, its helpers and the application are forked by the code under test,
and `locachy-app` is a stand-in (`tools/test-apps-lifecycle-tool.sh`) that puts
its processes in fixture cgroups and reports each step on a pipe, waiting at
FIFO gates the test opens, so no step is timed by a sleep. As built and with
AddressSanitizer and UBSan it checks: a stop while the launcher still waits
outside the application's cgroup kills that launcher with its process group,
the application ends stopped, and the launcher's late exit changes nothing;
open, show, resume and start are refused while a start or a stop is pending,
never a second launcher; a stale freeze or open helper that ends after a stop
overwrites nothing; a stop of a running application whose freeze or open helper
is under way stops it; a start after a stop, or after an application ended
while its launcher still cleans up, waits for that cleanup; a start whose
launcher timed out while still outside the cgroup is refused until that
launcher has ended, and a stop kills it. The display is fixture files and the
clock is offset for the timeouts.
