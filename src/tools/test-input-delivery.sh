#!/bin/bash
# Real headless keyboard delivery, no physical input, host install or lock action.
set -euo pipefail
runtime=${1:?usage: test-input-delivery.sh RUNTIME_ROOT NEW_OUTPUT_DIR}
out=${2:?}
src=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
runtime=$(realpath -e -- "$runtime")
[ ! -e "$out" ] || { printf 'Output already exists: %s\n' "$out" >&2; exit 2; }
mkdir -m 0700 -p "$out"
out=$(realpath -e -- "$out")
case "$out" in *[!a-zA-Z0-9_./-]*) printf 'Output path contains unsupported characters\n' >&2; exit 2;; esac
[ -x "$runtime/usr/bin/labwc" ] && [ -x "$runtime/usr/lib/ld-linux-x86-64.so.2" ]
mkdir "$out/config" "$out/runtime" "$out/bin"
chmod 0700 "$out/runtime"
# The base library (tools/base-library.sh), with the Wayland protocols' code;
# every client and driver below links it.
. "$src/tools/base-library.sh"
base_for_tests "$out/base-lib"
read -r -a base_cflags <<<"$BASE_CFLAGS"
read -r -a base_link <<<"$BASE_TEST_LINK"
flags=(-O2 -g -Wall -Wextra -Werror -D_GNU_SOURCE -ffunction-sections -fdata-sections "${base_cflags[@]}"
       -I"$src/base/include" -I"$src/base" -I"$src/tools" -I"$BASE_TEST_PROTO")
gcc "${flags[@]}" "$src/tools/test-input-delivery-client.c" "${base_link[@]}" -o "$out/bin/client"
gcc "${flags[@]}" "$src/tools/test-keys.c" "${base_link[@]}" -o "$out/bin/keys"
gcc "${flags[@]}" "$src/tools/test-click.c" "${base_link[@]}" -o "$out/bin/click"
gcc "${flags[@]}" -U_GNU_SOURCE "$src/tools/test-seat.c" "${base_link[@]}" -o "$out/bin/seat"
gcc "${flags[@]}" "$src/tools/test-bar-keyboard.c" "${base_link[@]}" -o "$out/bin/bar-driver"

rime=0
if [ -f "$runtime/usr/include/rime_api.h" ] && [ -f "$runtime/usr/lib/librime.so" ] && command -v bwrap >/dev/null; then
    # The input method's programs, with the runtime's Rime (the host need not
    # have it): the one base library, and base/ime.c alone compiled ahead of it
    # on the runtime's headers (the one module that needs Rime), linked as
    # make.sh's LIB_IME: Rime (and its Lua plugin's Lua) before the shared
    # libraries.
    gcc "${flags[@]}" -DCONFIG_IME -I"$runtime/usr/include" -c "$src/base/ime.c" -o "$out/ime.o"
    lua=$(readelf -d "$runtime/usr/lib/rime-plugins/librime-lua.so" | sed -n 's/.*(NEEDED).*\[\(liblua[^]]*\)\]$/\1/p' | head -n 1)
    read -r -a base_ld <<<"$BASE_LTO $BASE_LINK"
    read -r -a base_libs <<<"$BASE_LIBS"
    ime_link=("$out/ime.o" "${base_ld[@]}" "${BASE_TEST_PROTO%/proto}/liblocachy.a"
              -Wl,-rpath-link,"$runtime/usr/lib" -L"$runtime/usr/lib" -lrime
              ${lua:+-Wl,--push-state,--no-as-needed -l:$lua -Wl,--pop-state} "${base_libs[@]}")
    gcc "${flags[@]}" -DCONFIG_IME -I"$runtime/usr/include" "$src/tools/test-bar-keyboard.c" "${ime_link[@]}" \
        -o "$out/bin/rime-driver"
    # The input method's modes and its key_ime_width_cn, with the runtime's Rime.
    # test-ime-modes.c includes base/ime.c directly to stub rc_read, so skip $out/ime.o.
    gcc "${flags[@]}" -DCONFIG_IME -I"$runtime/usr/include" "$src/tools/test-ime-modes.c" "${ime_link[@]:1}" \
        -o "$out/bin/ime-modes"
    for mode in enabled cn-only disabled none; do
        bwrap --unshare-all --die-with-parent --ro-bind "$runtime" / --proc /proc --dev /dev --tmpfs /tmp \
            --bind "$out" /tmp/work /tmp/work/bin/ime-modes "$mode"
    done
    # Enable ime_english="1" in the test rc.conf so real-Rime English tests exercise EN mode.
    { [ -f "$runtime/etc/locachy/rc.conf" ] && grep -v '^ime_english=' "$runtime/etc/locachy/rc.conf" || true;
      printf 'ime_english="1"\n'; } >"$out/en-rc.conf"
    # Chinese mode's punctuation (test-ime-width) and Rime's Lua beside
    # libinput (test-ime, which opens libinput itself), with the runtime's
    # Rime data: each on a copy of its user directory deployed again with
    # this tree's default.custom.yaml.
    gcc "${flags[@]}" -DCONFIG_IME -I"$runtime/usr/include" "$src/tools/test-ime-width.c" "${ime_link[@]}" \
        -o "$out/bin/ime-width"
    gcc "${flags[@]}" -DCONFIG_IME -I"$runtime/usr/include" "$src/tools/test-ime.c" "${ime_link[@]}" -linput \
        -o "$out/bin/ime"
    for test in ime-width ime; do
        cp -a "$runtime/var/lib/locachy/rime" "$out/$test-user"
        python3 -I "$src/link/locachy-ime-deploy" --prepare-only --source "$src" \
            --user-dir "$out/$test-user" --shared-dir "$runtime/usr/share/rime-data" \
            --words "$runtime/usr/share/dict/words"
        rm -f "$out/$test-user/build/default.yaml"
        bwrap --unshare-all --die-with-parent --ro-bind "$runtime" / --ro-bind "$out/en-rc.conf" /etc/locachy/rc.conf \
            --proc /proc --dev /dev --tmpfs /tmp --bind "$out" /tmp/work /tmp/work/bin/$test /tmp/work/$test-user
    done
    gcc "${flags[@]}" -DCONFIG_IME -I"$runtime/usr/include" "$src/tools/test-caps-ime.c" "${ime_link[@]}" \
        -o "$out/bin/caps-ime"
    # keytable as make.sh builds it.
    gcc "${flags[@]}" $(pkg-config --cflags xkbcommon) "$src/progs/keytable.c" "${base_link[@]}" \
        $(pkg-config --libs xkbcommon) -o "$out/bin/keytable"
    rime=1
else
    printf 'SKIP actual Rime: runtime headers/library or unprivileged bwrap unavailable\n'
fi

export XDG_RUNTIME_DIR=$out/runtime XDG_CONFIG_HOME=$out/config WAYLAND_DISPLAY=wayland-0
export WLR_BACKENDS=headless WLR_RENDERER=pixman WLR_HEADLESS_OUTPUTS=2 XKB_DEFAULT_LAYOUT=us
cat >"$out/bin/mark" <<EOF
#!/bin/sh
printf 'action\\n' >>"$out/global-actions"
EOF
chmod 0700 "$out/bin/mark"
# The input method key's binding as the tracked compositor configuration has it.
ime_bind=$(grep -m 1 'key="IME-KEY"' "$src/link/labwc-rc.xml" | sed 's/IME-KEY/C-space/')
[ -n "$ime_bind" ]
printf '<labwc_config><keyboard><keybind key="W-Escape"><action name="Execute" command="%s/bin/mark"/></keybind>%s</keyboard></labwc_config>\n' \
    "$out" "$ime_bind" >"$out/config/rc.xml"
comp= client= seat=
cleanup() {
    [ -z "$seat" ] || kill "$seat" 2>/dev/null || true
    [ -z "$client" ] || kill "$client" 2>/dev/null || true
    [ -z "$comp" ] || kill "$comp" 2>/dev/null || true
    wait 2>/dev/null || true
}
trap cleanup EXIT
"$runtime/usr/lib/ld-linux-x86-64.so.2" --library-path "$runtime/usr/lib" "$runtime/usr/bin/labwc" \
    -C "$out/config" -c "$out/config/rc.xml" >"$out/labwc.log" 2>&1 &
comp=$!
for _ in {1..80}; do
    kill -0 "$comp" || { cat "$out/labwc.log"; exit 1; }
    [ ! -S "$XDG_RUNTIME_DIR/$WAYLAND_DISPLAY" ] || break
    sleep 0.1
done
[ -S "$XDG_RUNTIME_DIR/$WAYLAND_DISPLAY" ]
"$out/bin/client" "$out/client.log" >"$out/client.stdout" 2>&1 &
client=$!
"$out/bin/seat" >"$out/seat.stdout" 2>&1 &
seat=$!
# The persistent virtual keyboard exposes keyboard capability on the headless seat.
timeout 10 "$out/bin/keys" F12
for _ in {1..60}; do grep -q '^FOCUS' "$out/client.log" 2>/dev/null && break; sleep 0.1; done
grep -q '^FOCUS' "$out/client.log"
# Its configured compositor action is harmless and counted locally, never home/lock.
timeout 10 "$out/bin/keys" Super+Escape Right
for _ in {1..60}; do [ -f "$out/global-actions" ] && break; sleep 0.1; done
[ "$(wc -l <"$out/global-actions")" -eq 1 ]
# Direct-input mode: the bar acts on the input method key; the compositor only consumes it.
timeout 10 "$out/bin/keys" Ctrl+space Right
for _ in {1..60}; do [ "$(grep -c '^KEY 106 0' "$out/client.log")" -ge 2 ] && break; sleep 0.1; done
wc -l <"$out/client.log" >"$out/ime-mark"
# The maximized client covers the first 1280x720 headless output.
timeout 10 "$out/bin/click" 640 360 2560 720 left

timeout 25 "$out/bin/bar-driver" --headless >"$out/bar.log" 2>&1
if [ "$rime" = 1 ]; then
    bwrap --unshare-all --die-with-parent --ro-bind "$runtime" / --ro-bind "$out/en-rc.conf" /etc/locachy/rc.conf \
        --proc /proc --dev /dev --tmpfs /tmp \
        --bind "$out" /tmp/work --setenv HOME /tmp/work --setenv XDG_RUNTIME_DIR /tmp/work/runtime \
        --setenv WAYLAND_DISPLAY wayland-0 --setenv XKB_DEFAULT_LAYOUT us \
        /usr/bin/timeout 35 /tmp/work/bin/rime-driver --headless /tmp/work/rime-schema /tmp/work/rime-user >"$out/rime.log" 2>&1
    bwrap --unshare-all --die-with-parent --ro-bind "$runtime" / --ro-bind "$out/en-rc.conf" /etc/locachy/rc.conf \
        --proc /proc --dev /dev --tmpfs /tmp \
        --bind "$out" /tmp/work --setenv HOME /tmp/work --setenv LC_ALL C.UTF-8 \
        /usr/bin/timeout 35 /tmp/work/bin/caps-ime /tmp/work/bin/keytable /tmp/work/caps-tables \
        /tmp/work/rime-schema /tmp/work/rime-user >"$out/caps-direct.log" 2>&1
fi
sleep 0.3
kill -0 "$comp"
kill -0 "$client"
python3 -I - "$out" "$rime" <<'PY'
from pathlib import Path
import json, sys
root = Path(sys.argv[1])
text = (root / 'client.log').read_text()
keys = [line.split(' ', 3) for line in text.splitlines() if line.startswith('KEY ')]
assert not any(int(row[1]) == 1 for row in keys), 'consumed Escape press/release leaked'
before_ime_mark = text.splitlines()[:int((root / 'ime-mark').read_text())]
assert not any(line.startswith('KEY 57 ') for line in before_ime_mark), 'consumed input method Space leaked'
assert sum(line.startswith('KEY 106 1') for line in before_ime_mark) == 2, 'Right after Ctrl+Space missing'
assert (root / 'global-actions').read_text().splitlines() == ['action'], 'global action did not fire once'
held = {}
for _, code, value, *_ in keys:
    code, value = int(code), int(value)
    if value:
        assert not held.get(code), ('duplicate press', code)
        held[code] = True
    else:
        assert held.get(code), ('unmatched release', code)
        held[code] = False
assert not any(held.values()), ('keys left held', held)
assert any(row[1:3] == ['106', '1'] for row in keys), 'plain Right missing'
buttons = [line.split() for line in text.splitlines() if line.startswith('BUTTON ')]
assert buttons == [['BUTTON', '272', '1'], ['BUTTON', '272', '0']], ('plain click missing/unbalanced', buttons)
received = ''.join(row[3] for row in keys if row[2] == '1' and len(row) == 4)
assert '你好' in received, ('virtual UTF-8 commit missing', received)
actual_rime = sys.argv[2] == '1'
if actual_rime:
    assert received.count('你好') >= 3, ('actual CN commit missing beyond two synthetic commits', received)
    assert 'hello' in received, ('actual EN commit missing', received)
    assert 'PASS real Rime CN/EN composition and commit' in (root / 'rime.log').read_text()
# A keyboard with its own layout (us) beside the system's (jp): each key in
# its keyboard's keymap, the modifiers of both keyboards, one Caps Lock.
pressed = [(row[1], row[3]) for row in keys if row[2] == '1' and len(row) == 4]
assert ('3', '"') in pressed and ('3', '@') in pressed, ('per-keyboard layouts', [p for p in pressed if p[0] == '3'])
assert ('30', 'A') in pressed, 'Caps Lock of one keyboard missing on the other'
depressed, ctrl_c = 0, False
for line in text.splitlines():
    fields = line.split(' ')
    if fields[0] == 'MOD':
        depressed = int(fields[1])
    elif fields[:3] == ['KEY', '46', '1'] and depressed & 4:
        ctrl_c = True
assert ctrl_c, 'Ctrl of one keyboard missing on the other'
for code in (63, 64, 65, 66): # F5..F8, two keyboards after first setup and re-enable
    assert any(row[1:3] == [str(code), '1'] for row in keys), ('layout transition lost a keyboard', code)
assert 'PASS first per-keyboard setup' in (root / 'bar.log').read_text()
print('PASS focused client receives both keyboards after first layout setup and clear/re-enable')
print('PASS focused client: Super+Escape consumed, action once, no Escape press or unmatched release')
print('PASS two keyboard layouts at once: " and @ on the same key, Ctrl and Caps Lock across keyboards')
print('PASS direct-input mode: the configured input method key is consumed by the compositor binding')
print('PASS ordinary Right and left click reach the focused client with balanced state')
print('PASS actual virtual UTF-8 commit, duplicate physical keycodes, unplug and output reset delivery')
if actual_rime:
    print('PASS actual librime CN and EN commit reaches a standard client')
    assert 'PASS real Rime Caps in RAW/CN/EN' in (root / 'rime.log').read_text()
    assert (root / 'caps-direct.log').read_text().count('PASS direct real Rime Caps mode') == 3
    for start in (67, 68, 87): # F9, F10, F11: the Caps scenario's mode markers
        section = text.split(f'KEY {start} 1', 1)[1].split('KEY 88 1', 1)[0]
        chars = ''.join(line.split(' ', 3)[3] for line in section.splitlines()
                        if line.startswith('KEY ') and len(line.split(' ', 3)) == 4 and line.split(' ', 3)[2] == '1')
        assert 'AB' in chars and 'CD' in chars, ('Caps text did not reach the focused client', start, chars)
        assert '12' in chars, ('Num Lock keypad digits did not reach the focused client', start, chars)
        assert 'KEY 79 1 \n' in section and 'KEY 80 1 \n' in section, ('keypad navigation missing', start)
        if start == 68: assert '你好' in chars, ('pinyin did not resume after Caps off', chars)
        if start == 87: assert 'hello' in chars, ('English IME did not resume after Caps off', chars)
    punctuation = text.split('KEY 62 1', 1)[1].split('KEY 88 1', 1)[0]
    chars = ''.join(line.split(' ', 3)[3] for line in punctuation.splitlines()
                    if line.startswith('KEY ') and len(line.split(' ', 3)) == 4 and line.split(' ', 3)[2] == '1')
    assert chars == ',./', ('idle English punctuation changed in the native bar event path', chars)
    release_section = text.split('KEY 61 1', 1)[1].split('KEY 59 1', 1)[0]
    release_chars = ''.join(line.split(' ', 3)[3] for line in release_section.splitlines()
                            if line.startswith('KEY ') and len(line.split(' ', 3)) == 4 and line.split(' ', 3)[2] == '1')
    assert release_chars == '你好，', ('modifier/release commit or clamped ascii_mode failed', release_chars)
    # English mode (#291), F1..F12: every key as typed (Return's text is a
    # carriage return, kept out of the log's lines), Tab's completion.
    english = text.split('KEY 59 1', 1)[1].split('KEY 88 1', 1)[0]
    english_chars = ''.join(line.split(' ', 3)[3] for line in english.splitlines()
                            if line.startswith('KEY ') and len(line.split(' ', 3)) == 4 and line.split(' ', 3)[2] == '1')
    assert english_chars == 'hel hel3hel-helhel1hello ', ('English mode lost or changed typing', english_chars)
    assert 'KEY 28 1' in english, 'Return after an English word did not reach the client'
    assert 'PASS real Rime English through the bar' in (root / 'rime.log').read_text()
    print('PASS English mode through the bar reaches the client exactly as typed; Tab chooses the completion')
    assert 'PASS native Rime modifier/release commits are delivered immediately' in (root / 'rime.log').read_text()
    print('PASS native Rime modifier/release commits reach the focused client without a following key')
    print('PASS idle English punctuation passes through the native bar Rime path unchanged')
    print('PASS Caps produces actual shared uppercase text on JIS and US in RAW/CN/EN; composition resumes')
    ctrl_sec = text.split('KEY 60 1', 1)[1].split('KEY 88 1', 1)[0]
    dep = 0
    ctrl_commits = []
    ctrl_leaks = []
    for line in ctrl_sec.splitlines():
        parts = line.split(' ', 3)
        if parts[0] == 'MOD':
            dep = int(parts[1])
        elif parts[0] == 'KEY' and len(parts) >= 3 and parts[2] == '1':
            ch = parts[3] if len(parts) == 4 else ''
            if dep & 4:
                ctrl_leaks.append((int(parts[1]), ch, len(ctrl_commits)))
            elif ch:
                ctrl_commits.append(ch)
    assert ''.join(ctrl_commits) == '一上丞丢', ('CN page 1/2 Ctrl+digit commits wrong or had Ctrl held', ctrl_commits, ctrl_leaks)
    assert ctrl_leaks == [(2, '1', 4)], ('unexpected Ctrl+digit leak while composing or missing idle Ctrl+1', ctrl_leaks)
    assert 'PASS real Rime CN Ctrl+1..0 on page 1 and page 2' in (root / 'rime.log').read_text()
    print('PASS CN Ctrl+1..0 on page 1 and page 2 commits cleanly to the focused client with zero Ctrl leak; idle passes through')
(root / 'result.json').write_text(json.dumps({'passed': True, 'global_shortcut': True,
    'balanced_keyboard': True, 'plain_click': True, 'actual_rime': actual_rime, 'two_layouts': True},
    sort_keys=True) + '\n')
PY
printf 'Input delivery evidence: %s\n' "$out"
