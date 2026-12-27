#!/bin/bash
# Installed-package smoke contract for gamescope-session-locachy inside a
# disposable target root (local-package-gate). No GPU, display, or systemd
# daemon is required: verify the allowlisted files, cut runtime dependencies,
# script syntax, LOCachy-specific cuts, and safe exit behaviour of holo-update
# and steamos-session-select.
set -euo pipefail
usage='usage: test-gamescope-session-locachy.sh RESULT_DIRECTORY [--update-smoke]'
out=${1:?$usage}
if [ "$#" -gt 2 ] || { [ "$#" -eq 2 ] && [ "$2" != --update-smoke ]; }; then
    printf '%s\n' "$usage" >&2
    exit 2
fi
mkdir -p "$out"
rm -f "$out/gate.json"

LC_ALL=C pacman -Q gamescope-session-locachy >"$out/version.txt"
LC_ALL=C pacman -Qi gamescope-session-locachy >"$out/package.txt"
LC_ALL=C pacman -Qlq gamescope-session-locachy >"$out/files.txt"

# Verify exact allowlisted files and cut runtime dependencies.
python3 -IB - "$out/package.txt" "$out/files.txt" <<'PY'
import os, re, stat, sys

pkg_info = open(sys.argv[1], encoding="utf-8").read()
match = re.search(r'^Depends On\s*:\s*(.*?)(?=^\S)', pkg_info, re.M | re.S)
if not match:
    raise RuntimeError("package dependency metadata is missing")
deps = {re.split(r'[<>=]', item)[0] for item in match.group(1).split()}
required = {"bash", "coreutils", "dbus", "gamescope", "python", "steam", "util-linux"}
forbidden = {"ibus", "jupiter-hw-support", "systemd"}
if missing := sorted(required - deps):
    raise RuntimeError(f"missing required dependencies: {' '.join(missing)}")
if leaked := sorted(forbidden & deps):
    raise RuntimeError(f"cut upstream dependencies reintroduced: {' '.join(leaked)}")

keep_exec = {
    "/usr/lib/steamos/gamescope-session",
    "/usr/lib/steamos/steam-launcher",
    "/usr/bin/steam-http-loader",
    "/usr/bin/steamos-select-branch",
    "/usr/bin/holo-update",
    "/usr/bin/steamos-session-select",
}
keep_data = {
    "/usr/share/applications/steam_http_loader.desktop",
    "/usr/share/applications/gamescope-mimeapps.list",
}
allowlist = keep_exec | keep_data
owned_files = {line.strip() for line in open(sys.argv[2], encoding="utf-8")
               if line.strip() and not line.strip().endswith("/")}
if owned_files != allowlist:
    extra = sorted(owned_files - allowlist)
    missing = sorted(allowlist - owned_files)
    raise RuntimeError(f"package file list drifted (extra={extra}, missing={missing})")

for path in sorted(allowlist):
    st = os.lstat(path)
    if not stat.S_ISREG(st.st_mode):
        raise RuntimeError(f"expected regular file: {path}")
    if path in keep_exec and not (st.st_mode & 0o111):
        raise RuntimeError(f"expected executable file: {path}")
PY

for script in /usr/lib/steamos/gamescope-session /usr/lib/steamos/steam-launcher \
              /usr/bin/steamos-select-branch /usr/bin/holo-update /usr/bin/steamos-session-select; do
    bash -n "$script"
done
python3 -IB -c 'import ast, sys; ast.parse(open(sys.argv[1], encoding="utf-8").read(), sys.argv[1])' \
    /usr/bin/steam-http-loader

# Verify adapted cuts remain intact in the installed scripts.
gs=/usr/lib/steamos/gamescope-session
if grep -qE 'QT_QPA_PLATFORM_THEME=kde|kwriteconfig6|board_name|STEAM_ENABLE_FAN_CONTROL|STEAM_ENABLE_STATUS_LED_BRIGHTNESS|STEAM_ALLOW_DRIVE_UNMOUNT|STEAM_ALLOW_DRIVE_ADOPT|STEAM_ENABLE_DYNAMIC_BACKLIGHT|STEAM_LAUNCH_WRAPPER_SCOPE|rm -rf --one-file-system|systemd-notify' "$gs"; then
    echo "FAIL gamescope-session kept a cut upstream hook" >&2
    exit 1
fi
grep -qF 'read -r -t 30 response_x_display response_wl_display' "$gs"
grep -qF -- '--force-composition-rotation' "$gs"
grep -qF '${GAMESCOPE_ARGS:-}' "$gs"
grep -qF 'exec gamescope "${gamescope_extra[@]}"' "$gs"
grep -qF 'mktemp -p "$XDG_RUNTIME_DIR" .gamescope-environment.XXXXXX' "$gs"
grep -qF 'mv -f -- "$env_tmp" "$XDG_RUNTIME_DIR/gamescope-environment"' "$gs"

if grep -qE 'systemctl|/etc/handheld-first-boot' /usr/bin/holo-update; then
    echo "FAIL holo-update kept systemd or first-boot hooks" >&2
    exit 1
fi
hu_rc=0
timeout 10 /usr/bin/holo-update </dev/null >/dev/null 2>&1 || hu_rc=$?
if [ "$hu_rc" -ne 7 ]; then
    echo "FAIL holo-update exited $hu_rc, expected 7" >&2
    exit 1
fi

if grep -qE 'pkexec|systemctl|qdbus|/dev/input/\.hidden' /usr/bin/steamos-session-select; then
    echo "FAIL steamos-session-select kept polkit/systemd/qdbus hooks" >&2
    exit 1
fi
sel_rc=0
sel_err=$(timeout 10 /usr/bin/steamos-session-select gamescope </dev/null 2>&1 >/dev/null) || sel_rc=$?
if [ "$sel_rc" -ne 1 ] || [[ "$sel_err" != *"not available in LOCachy"* ]]; then
    echo "FAIL steamos-session-select gamescope exited $sel_rc: $sel_err" >&2
    exit 1
fi

tmpbin=$(mktemp -d)
cleanup() { rm -rf -- "$tmpbin"; }
trap cleanup EXIT
cat >"$tmpbin/steam" <<EOF
#!/bin/sh
printf '%s\n' "\$*" >"$tmpbin/steam.args"
EOF
chmod 0755 "$tmpbin/steam"

for arg in plasma desktop plasma-wayland-persistent ""; do
    rm -f "$tmpbin/steam.args" "$tmpbin/gaming-session.pid"
    XDG_RUNTIME_DIR="$tmpbin" PATH="$tmpbin:/usr/bin" \
        timeout 10 /usr/bin/steamos-session-select "$arg" </dev/null
    for _ in $(seq 1 50); do
        [ -s "$tmpbin/steam.args" ] && break
        sleep 0.05
    done
    if [ "$(cat "$tmpbin/steam.args" 2>/dev/null || true)" != "-shutdown" ]; then
        echo "FAIL steamos-session-select '$arg' fallback did not run steam -shutdown" >&2
        exit 1
    fi
done

for arg in plasma desktop plasma-wayland-persistent ""; do
    rm -f "$tmpbin/steam.args" "$tmpbin/usr1.got" "$tmpbin/gaming-session.pid" "$tmpbin/gaming-session.pid.tmp"
    bash -c '
        sleep 10 &
        sp=$!
        trap "printf \"got\\n\" >\"$1\"; kill $sp 2>/dev/null || true; exit 0" USR1
        printf "%s\n" "$$" >"$2.tmp" && mv -f "$2.tmp" "$2"
        wait "$sp" || true
    ' _ "$tmpbin/usr1.got" "$tmpbin/gaming-session.pid" &
    recv_pid=$!
    for _ in $(seq 1 50); do
        [ -s "$tmpbin/gaming-session.pid" ] && break
        sleep 0.05
    done
    XDG_RUNTIME_DIR="$tmpbin" PATH="$tmpbin:/usr/bin" \
        timeout 10 /usr/bin/steamos-session-select "$arg" </dev/null
    for _ in $(seq 1 50); do
        [ -s "$tmpbin/usr1.got" ] && break
        sleep 0.05
    done
    kill "$recv_pid" 2>/dev/null || true
    wait "$recv_pid" 2>/dev/null || true
    if [ "$(cat "$tmpbin/usr1.got" 2>/dev/null || true)" != "got" ]; then
        echo "FAIL steamos-session-select '$arg' did not signal gaming-session.pid with SIGUSR1" >&2
        exit 1
    fi
    if [ -e "$tmpbin/steam.args" ]; then
        echo "FAIL steamos-session-select '$arg' ran steam -shutdown despite live gaming-session.pid" >&2
        exit 1
    fi
done

python3 -IB - "$out/gate.json" <<'PY'
import json, sys
proof = {
    "name": "gamescope-session-locachy",
    "id": "gamescope-session-locachy-smoke-v1",
    "passed": True,
    "scope": "update-smoke",
    "tests": ["package-files", "runtime-deps", "script-syntax", "adapted-cuts", "holo-update", "session-select"],
}
with open(sys.argv[1], "w", encoding="utf-8") as result:
    json.dump(proof, result, sort_keys=True)
PY
printf '%s\n' 'PASS gamescope-session-locachy files, dependencies, cuts, holo-update and session-select smoke'
