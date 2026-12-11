# LOCachy's cut-only overlay over upstream CachyOS gamescope-session-cachyos.
# Evaluated only by isolated makepkg; never sourced on the host.
#
# Cuts from upstream and why:
# - depends: drop ibus (not used), jupiter-hw-support (Steam Deck hardware), and systemd (LOCachy uses its own init).
# - optdepends: drop galileo-mura (Steam Deck OLED hardware).
# - files: install only the 8 runtime files LOCachy uses; omit usr/lib/systemd/*, usr/share/polkit-1/*,
#   usr/share/wayland-sessions/*, usr/share/xdg-desktop-portal/*, usr/bin/start-gamescope-session,
#   usr/bin/steamos-firmware-update, usr/bin/holo-alias, usr/lib/steamos/steamos-shellutil.sh,
#   usr/lib/steamos/steam-set-session, and usr/lib/steamos/steam-short-session-tracker.
# - gamescope-session: drop QT_QPA_PLATFORM_THEME=kde and kwriteconfig6 (no KDE/Plasma desktop).
# - gamescope-session: drop the DMI board_name branch (no machine/board-specific branches).
# - gamescope-session: drop STEAM_ENABLE_FAN_CONTROL, STEAM_ENABLE_STATUS_LED_BRIGHTNESS,
#   STEAM_ALLOW_DRIVE_UNMOUNT, STEAM_ALLOW_DRIVE_ADOPT, and STEAM_ENABLE_DYNAMIC_BACKLIGHT (handheld/polkit controls).
# - gamescope-session: drop STEAM_LAUNCH_WRAPPER_SCOPE=1 (requires systemd-run).
# - gamescope-session: drop automatic game deletion on low disk space (destructive unprompted deletion).
# - gamescope-session: replace systemd-notify --ready with an atomic write to $XDG_RUNTIME_DIR/gamescope-environment,
#   raise the startup socket read timeout from 3s to 30s for cold Vulkan/DRM startup, and pass
#   --force-composition-rotation when supported by the installed gamescope so rotated internal panels never fail
#   atomic scanout on DRM drivers whose planes advertise rotation but reject rotated modifiers (unrotated displays
#   stay direct scanout).
# - holo-update: drop /etc/handheld-first-boot and systemctl restart; keep exit 7 (nothing to update).
# - steamos-session-select: drop pkexec/systemctl/qdbus and /dev/input/.hidden; desktop switch args
#   ('plasma', 'desktop', 'plasma-'*, '') signal $XDG_RUNTIME_DIR/gaming-session.pid with SIGUSR1
#   (falling back to detached steam -shutdown outside gaming-session), and other modes report unavailability
#   in LOCachy and exit 1.

_locachy_upstream_pkgname=gamescope-session-cachyos
source "$_locachy_recipe" || return

[[ "${pkgname[*]}" == "$_locachy_upstream_pkgname" ]] || {
    _locachy_recipe_error "upstream pkgname (${pkgname[*]}) changed; review it"
    return 1
}
_locachy_forbid pkgver build check && _locachy_layout &&
    _locachy_require prepare package && _locachy_alias prepare package &&
    _locachy_append_sources || return

# Keep upstream's tagged git source and its makepkg-verified sha256sum intact.
[[ ${#source[@]} -ge 1 &&
   ${source[0]} == "$_locachy_upstream_pkgname::git+https://github.com/CachyOS/gamescope-session.git#"* &&
   ( ${source[0]} == *"#tag="* || ${source[0]} == *"#commit="* ) ]] || {
    _locachy_recipe_error 'the first upstream source is no longer a pinned gamescope-session git checkout; review it'
    return 1
}
[[ ${sha256sums[0]:-} != '' && ${sha256sums[0]} != SKIP ]] || {
    _locachy_recipe_error 'upstream source sha256sum is missing or SKIP; review it'
    return 1
}

_locachy_prepare_body=$(declare -f _locachy_upstream_prepare)
_locachy_package_body=$(declare -f _locachy_upstream_package)
[[ $_locachy_prepare_body == *'cd "${pkgname}"'* || $_locachy_prepare_body == *'cd "$pkgname"'* ]] || {
    _locachy_recipe_error 'upstream prepare() shape changed; review it'
    return 1
}
[[ $_locachy_package_body == *'cp -a usr/ "${pkgdir}/usr"'* || $_locachy_package_body == *'cp -a usr/ "$pkgdir/usr"'* ]] || {
    _locachy_recipe_error 'upstream package() shape changed; review it'
    return 1
}
unset _locachy_prepare_body _locachy_package_body

pkgname=gamescope-session-locachy
pkgbase=gamescope-session-locachy
provides+=("$_locachy_upstream_pkgname=$pkgver-$pkgrel")
conflicts+=("$_locachy_upstream_pkgname")

_locachy_drop_depends=(ibus jupiter-hw-support systemd)
_locachy_kept_depends=()
_locachy_dropped_count=0
for _dep in "${depends[@]}"; do
    _dep_name=${_dep%%[<>=]*}
    case " ${_locachy_drop_depends[*]} " in
        *" $_dep_name "*)
            _locachy_dropped_count=$((_locachy_dropped_count + 1))
            continue
            ;;
    esac
    _locachy_kept_depends+=("$_dep")
done
(( _locachy_dropped_count == ${#_locachy_drop_depends[@]} )) || {
    _locachy_recipe_error 'upstream depends list changed (expected ibus, jupiter-hw-support, systemd); review it'
    return 1
}
depends=("${_locachy_kept_depends[@]}")
for _req in bash coreutils dbus gamescope python steam util-linux; do
    _found=0
    for _dep in "${depends[@]}"; do
        [[ ${_dep%%[<>=]*} == "$_req" ]] && { _found=1; break; }
    done
    (( _found )) || {
        _locachy_recipe_error "required upstream dependency $_req is missing; review it"
        return 1
    }
done

if declare -p optdepends >/dev/null 2>&1; then
    _locachy_kept_optdepends=()
    for _opt in "${optdepends[@]}"; do
        [[ ${_opt%%:*} == galileo-mura ]] && continue
        _locachy_kept_optdepends+=("$_opt")
    done
    optdepends=("${_locachy_kept_optdepends[@]}")
fi
unset _locachy_drop_depends _locachy_kept_depends _locachy_dropped_count _locachy_kept_optdepends _dep _dep_name _req _found _opt

_locachy_adapt_gamescope_session() {
    local file="$srcdir/$_locachy_upstream_pkgname/usr/lib/steamos/gamescope-session"
    [[ -f $file && ! -L $file ]] || {
        _locachy_recipe_error 'upstream usr/lib/steamos/gamescope-session is missing'
        return 1
    }
    awk '
        skip_dmi {
            if ($0 == "export STEAM_UPDATEUI_PNG_BACKGROUND=$ui_background" && prev == "fi") {
                skip_dmi = 0
                dmi_done++
                next
            }
            prev = $0
            next
        }
        skip_disk {
            if (index($0, "rm -rf --one-file-system") > 0) disk_rm = 1
            if ($0 == "fi") {
                skip_disk = 0
                disk_done++
            }
            next
        }
        in_read {
            if (index($0, "read -r -t 3 response_x_display response_wl_display <> \"$socket\"") > 0) saw_t3++
            if (index($0, "env > $XDG_RUNTIME_DIR/gamescope-environment") > 0) saw_env++
            if (index($0, "systemd-notify --ready") > 0) saw_notify++
            if ($0 == "}") {
                in_read = 0
                read_done++
                print "read_gamescope_env() {"
                # 30s allows cold Vulkan/DRM initialization before timing out.
                print "\tif read -r -t 30 response_x_display response_wl_display <> \"$socket\"; then"
                print "\t\texport DISPLAY=\"$response_x_display\""
                print "\t\texport GAMESCOPE_WAYLAND_DISPLAY=\"$response_wl_display\""
                print ""
                print "\t\t# Publish the gamescope environment atomically for the session wrapper."
                print "\t\tlocal env_tmp"
                print "\t\tif env_tmp=$(mktemp -p \"$XDG_RUNTIME_DIR\" .gamescope-environment.XXXXXX); then"
                print "\t\t\tif env > \"$env_tmp\"; then"
                print "\t\t\t\tmv -f -- \"$env_tmp\" \"$XDG_RUNTIME_DIR/gamescope-environment\" || rm -f -- \"$env_tmp\""
                print "\t\t\telse"
                print "\t\t\t\trm -f -- \"$env_tmp\""
                print "\t\t\tfi"
                print "\t\tfi"
                print "\tfi"
                print "}"
            }
            next
        }
        $0 == "export STEAM_ENABLE_DYNAMIC_BACKLIGHT=1" { d_bl++; next }
        $0 == "export STEAM_ENABLE_FAN_CONTROL=1" { d_fan++; next }
        $0 == "export STEAM_ENABLE_STATUS_LED_BRIGHTNESS=1" { d_led++; next }
        $0 == "export STEAM_ALLOW_DRIVE_UNMOUNT=1" { d_unmount++; next }
        $0 == "export STEAM_ALLOW_DRIVE_ADOPT=1" { d_adopt++; next }
        $0 == "export STEAM_LAUNCH_WRAPPER_SCOPE=1" { d_scope++; next }
        $0 == "export QT_QPA_PLATFORM_THEME=kde" { d_kde++; next }
        $0 ~ /^kwriteconfig6[[:space:]]/ { d_kwrite++; next }
        $0 == "board_name=$(cat /sys/class/dmi/id/board_name)" {
            skip_dmi = 1
            prev = $0
            dmi_hits++
            next
        }
        $0 ~ /^free_disk_space_megs=/ {
            skip_disk = 1
            disk_hits++
            next
        }
        $0 == "read_gamescope_env() {" {
            in_read = 1
            read_hits++
            next
        }
        $0 ~ /^exec gamescope([[:space:]]|$)/ {
            exec_hits++
            print "gamescope_extra=()"
            print "if gamescope --help 2>&1 | grep -q -- '\''--force-composition-rotation'\''; then"
            print "\tgamescope_extra+=(--force-composition-rotation)"
            print "fi"
            sub(/^exec gamescope/, "exec gamescope \"${gamescope_extra[@]}\"")
            print
            next
        }
        { print }
        END {
            if (d_bl != 1 || d_fan != 1 || d_led != 1 || d_unmount != 1 || d_adopt != 1 ||
                d_scope != 1 || d_kde != 1 || d_kwrite != 1 ||
                dmi_hits != 1 || dmi_done != 1 || skip_dmi != 0 ||
                disk_hits != 1 || disk_done != 1 || disk_rm != 1 || skip_disk != 0 ||
                read_hits != 1 || read_done != 1 || saw_t3 != 1 || saw_env != 1 || saw_notify != 1 || in_read != 0 ||
                exec_hits != 1) {
                exit 1
            }
        }
    ' "$file" >"$file.locachy" || {
        rm -f -- "$file.locachy"
        _locachy_recipe_error 'upstream gamescope-session shape changed; review cuts'
        return 1
    }
    if grep -qE 'systemd-notify|kwriteconfig6|QT_QPA_PLATFORM_THEME=kde|STEAM_LAUNCH_WRAPPER_SCOPE|STEAM_ENABLE_FAN_CONTROL|STEAM_ENABLE_STATUS_LED_BRIGHTNESS|STEAM_ALLOW_DRIVE_UNMOUNT|STEAM_ALLOW_DRIVE_ADOPT|STEAM_ENABLE_DYNAMIC_BACKLIGHT|board_name|free_disk_space_megs' "$file.locachy" ||
       ! grep -qF 'read -r -t 30 response_x_display response_wl_display' "$file.locachy" ||
       ! grep -qF -- '--force-composition-rotation' "$file.locachy" ||
       ! grep -qF 'exec gamescope "${gamescope_extra[@]}"' "$file.locachy" ||
       ! bash -n "$file.locachy"; then
        rm -f -- "$file.locachy"
        _locachy_recipe_error 'adapted gamescope-session failed post-cut verification'
        return 1
    fi
    chmod 0755 -- "$file.locachy" && mv -f -- "$file.locachy" "$file"
}

_locachy_adapt_holo_update() {
    local file="$srcdir/$_locachy_upstream_pkgname/usr/bin/holo-update"
    [[ -f $file && ! -L $file ]] || {
        _locachy_recipe_error 'upstream usr/bin/holo-update is missing'
        return 1
    }
    awk '
        skip {
            if (index($0, "systemctl") > 0) saw_sys = 1
            if ($0 == "fi") {
                skip = 0
                done_blk++
            }
            next
        }
        $0 == "if [[ -f /etc/handheld-first-boot ]]; then" {
            skip = 1
            hits++
            next
        }
        $0 ~ /^exit 7([[:space:]]|$)/ { saw_exit7++ }
        { print }
        END {
            if (hits != 1 || done_blk != 1 || saw_sys != 1 || saw_exit7 != 1 || skip != 0) exit 1
        }
    ' "$file" >"$file.locachy" || {
        rm -f -- "$file.locachy"
        _locachy_recipe_error 'upstream holo-update shape changed; review cuts'
        return 1
    }
    if grep -qE 'handheld-first-boot|systemctl' "$file.locachy" || ! bash -n "$file.locachy"; then
        rm -f -- "$file.locachy"
        _locachy_recipe_error 'adapted holo-update failed post-cut verification'
        return 1
    fi
    chmod 0755 -- "$file.locachy" && mv -f -- "$file.locachy" "$file"
}

_locachy_adapt_session_select() {
    local file="$srcdir/$_locachy_upstream_pkgname/usr/bin/steamos-session-select"
    [[ -f $file && ! -L $file ]] || {
        _locachy_recipe_error 'upstream usr/bin/steamos-session-select is missing'
        return 1
    }
    awk '
        BEGIN {
            q = sprintf("%c", 39)
            mode = "head"
        }
        mode == "head" {
            if ($0 == "case \"$1\" in") {
                print "case \"${1:-}\" in"
                saw_case++
                mode = "arms"
                next
            }
            print
            next
        }
        mode == "arms" {
            t = $0
            gsub(/^[[:space:]]+|[[:space:]]+$/, "", t)
            if (t == q "persistent" q ")") saw_persistent++
            else if (t == q "oneshot" q ")") saw_oneshot++
            else if (t == q "gamescope" q ")") saw_gamescope++
            else if (t == q "plasma" q ")") saw_plasma++
            else if (t == "*)") {
                print "    " q "persistent" q "|" q "oneshot" q "|" q "gamescope" q ")"
                print "        printf " q "%s: mode %s is not available in LOCachy\\n" q " \"$(basename \"$0\")\" \"$1\" >&2"
                print "        exit 1;;"
                print "    " q "plasma" q "|" q "desktop" q "|" q "plasma-" q "*|" q q ")"
                print "        pid_file=\"${XDG_RUNTIME_DIR:-}/gaming-session.pid\""
                print "        if [[ -n \"${XDG_RUNTIME_DIR:-}\" && -f \"$pid_file\" && ! -L \"$pid_file\" && -r \"$pid_file\" ]]; then"
                print "            pid="
                print "            read -r pid <\"$pid_file\" || true"
                print "            if [[ \"$pid\" =~ ^[1-9][0-9]*$ ]] && kill -USR1 \"$pid\" 2>/dev/null; then"
                print "                exit 0"
                print "            fi"
                print "        fi"
                print "        setsid -f steam -shutdown </dev/null >/dev/null 2>&1 || steam -shutdown;;"
                print
                saw_default++
                mode = "usage"
            }
            if (index($0, "steam -shutdown") > 0) saw_shutdown++
            next
        }
        mode == "usage" {
            print
            if ($0 ~ /^Usage:/) saw_usage++
            if ($0 == "esac") {
                saw_esac++
                mode = "tail"
            }
            next
        }
        mode == "tail" {
            if (skip_hidden) {
                if ($0 == "fi") {
                    skip_hidden = 0
                    hidden_done++
                }
                next
            }
            if ($0 == "if [[ -e /dev/input/.hidden ]]; then") {
                skip_hidden = 1
                hidden_hits++
                next
            }
            print
        }
        END {
            if (saw_case != 1 || saw_persistent != 1 || saw_oneshot != 1 || saw_gamescope != 1 ||
                saw_plasma != 1 || saw_shutdown != 1 || saw_default != 1 || saw_usage < 1 ||
                saw_esac != 1 || hidden_hits != 1 || hidden_done != 1 || skip_hidden != 0) {
                exit 1
            }
        }
    ' "$file" >"$file.locachy" || {
        rm -f -- "$file.locachy"
        _locachy_recipe_error 'upstream steamos-session-select shape changed; review cuts'
        return 1
    }
    if grep -qE 'pkexec|systemctl|qdbus|/dev/input/\.hidden' "$file.locachy" ||
       ! grep -qF 'gaming-session.pid' "$file.locachy" ||
       ! grep -qF 'steam -shutdown' "$file.locachy" ||
       ! bash -n "$file.locachy"; then
        rm -f -- "$file.locachy"
        _locachy_recipe_error 'adapted steamos-session-select failed post-cut verification'
        return 1
    fi
    chmod 0755 -- "$file.locachy" && mv -f -- "$file.locachy" "$file"
}

_locachy_call_upstream() (
    cd "$srcdir" || exit 1
    pkgname=$_locachy_upstream_pkgname
    pkgbase=$_locachy_upstream_pkgname
    if [[ $# -gt 1 ]]; then
        pkgdir=$2
    fi
    GIT_AUTHOR_NAME=locachy GIT_AUTHOR_EMAIL=build@localhost \
    GIT_COMMITTER_NAME=locachy GIT_COMMITTER_EMAIL=build@localhost \
    "_locachy_upstream_$1"
)

prepare() {
    _locachy_call_upstream prepare || return
    _locachy_adapt_gamescope_session || return
    _locachy_adapt_holo_update || return
    _locachy_adapt_session_select || return
}

_locachy_keep_exec=(
    usr/lib/steamos/gamescope-session
    usr/lib/steamos/steam-launcher
    usr/bin/steam-http-loader
    usr/bin/steamos-select-branch
    usr/bin/holo-update
    usr/bin/steamos-session-select
)
_locachy_keep_data=(
    usr/share/applications/steam_http_loader.desktop
    usr/share/applications/gamescope-mimeapps.list
)

package() {
    local stage rel
    stage=$(mktemp -d "$srcdir/.locachy-stage.XXXXXX") || return
    _locachy_call_upstream package "$stage" || { rm -rf -- "$stage"; return 1; }

    for rel in "${_locachy_keep_exec[@]}"; do
        [[ -f "$stage/$rel" && ! -L "$stage/$rel" ]] || {
            rm -rf -- "$stage"
            _locachy_recipe_error "expected upstream file $rel is missing after package()"
            return 1
        }
        install -Dm755 -- "$stage/$rel" "$pkgdir/$rel" || { rm -rf -- "$stage"; return 1; }
    done
    for rel in "${_locachy_keep_data[@]}"; do
        [[ -f "$stage/$rel" && ! -L "$stage/$rel" ]] || {
            rm -rf -- "$stage"
            _locachy_recipe_error "expected upstream file $rel is missing after package()"
            return 1
        }
        install -Dm644 -- "$stage/$rel" "$pkgdir/$rel" || { rm -rf -- "$stage"; return 1; }
    done
    rm -rf -- "$stage"
}
