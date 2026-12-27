#!/bin/sh
# test-i18n.sh: the interface's translation. A catalog and
# the zh_CN locale are made in a scratch directory (LOCPATH: the system's
# locales are not changed); test-i18n runs base/i18n.c over them. Then every
# po/LL_CC.po compiles with msgfmt --check, as make.sh compiles it.
set -eu
src=$(CDPATH= cd -- "$(dirname "$0")/.." && pwd)
out=${1:-/var/tmp/locachy-i18n-test}
rm -rf "$out"
mkdir -p "$out/catalogs/zh_CN/LC_MESSAGES" "$out/locales"
cat >"$out/test.po" <<'EOF'
msgid ""
msgstr ""
"Project-Id-Version: LOCachy\n"
"PO-Revision-Date: 2026-10-24 00:00+0000\n"
"Last-Translator: test\n"
"Language-Team: test\n"
"Language: zh_CN\n"
"MIME-Version: 1.0\n"
"Content-Type: text/plain; charset=UTF-8\n"
"Content-Transfer-Encoding: 8bit\n"
"Plural-Forms: nplurals=1; plural=0;\n"

msgid "Save"
msgstr "保存"

msgctxt "verb"
msgid "Open"
msgstr "打开"

msgctxt "state"
msgid "Open"
msgstr "已打开"

msgid "%d item"
msgid_plural "%d items"
msgstr[0] "%d 项"
EOF
msgfmt --check -o "$out/catalogs/zh_CN/LC_MESSAGES/locachy.mo" "$out/test.po"
# Another library's catalog, as PAM's: its domain is not bound to UTF-8.
cat >"$out/other.po" <<'OTHER'
msgid ""
msgstr ""
"Language: zh_CN\n"
"MIME-Version: 1.0\n"
"Content-Type: text/plain; charset=UTF-8\n"
"Content-Transfer-Encoding: 8bit\n"

msgid "Password: "
msgstr "密码："
OTHER
msgfmt --check -o "$out/catalogs/zh_CN/LC_MESSAGES/other-library.mo" "$out/other.po"
localedef -i zh_CN -f UTF-8 "$out/locales/zh_CN.UTF-8"
localedef -i C -f UTF-8 "$out/locales/C.UTF-8"
# The base library (tools/base-library.sh), as every program links it.
. "$src/tools/base-library.sh"
base_for_tests "$out/base-lib"
# shellcheck disable=SC2086
gcc -O2 -Wall -Wextra -Werror -D_GNU_SOURCE $BASE_CFLAGS -I"$src/base/include" -I"$src/base" \
    "$src/tools/test-i18n.c" $BASE_TEST_LINK -o "$out/test-i18n"
mkdir -p "$out/real/zh_CN/LC_MESSAGES"
msgfmt --check --statistics -o "$out/real/zh_CN/LC_MESSAGES/locachy.mo" "$src/po/zh_CN.po"
LOCPATH="$out/locales" "$out/test-i18n" "$out/catalogs" "$out/real"
for lang in $(cat "$src/po/LINGUAS"); do
    printf '== po/%s.po: ' "$lang"
    msgfmt --check --statistics -o /dev/null "$src/po/$lang.po"
done
python3 -I "$src/tools/test-po-keys.py" "$src"/po/*.po
# A Python function that assigns the name _ and also calls _() for a text fails when it has that text to say.
python3 -I - "$src" <<'PY'
import ast, pathlib, sys
root, bad, seen = pathlib.Path(sys.argv[1]), [], 0
for path in sorted(p for d in ("link", "installer", "progs") for p in (root / d).rglob("*") if p.is_file()):
    head = path.read_bytes()[:64]
    if path.suffix != ".py" and not (head.startswith(b"#!") and b"python3" in head.splitlines()[0]):
        continue
    seen += 1
    for fn in ast.walk(ast.parse(path.read_text(encoding="utf-8"))):
        if not isinstance(fn, ast.FunctionDef):
            continue
        own, stack = [], list(ast.iter_child_nodes(fn))
        while stack:  # a comprehension or an inner function has names of its own
            node = stack.pop()
            own.append(node)
            if not isinstance(node, (ast.FunctionDef, ast.Lambda, ast.ListComp, ast.SetComp, ast.DictComp, ast.GeneratorExp)):
                stack.extend(ast.iter_child_nodes(node))
        if any(isinstance(n, ast.Name) and n.id == "_" and isinstance(n.ctx, ast.Store) for n in own) and any(
                isinstance(n, ast.Call) and isinstance(n.func, ast.Name) and n.func.id == "_" for n in ast.walk(fn)):
            bad.append(f"FAIL {path.relative_to(root)}:{fn.lineno}: {fn.name} assigns _ and calls _() for a translation")
print("\n".join(bad) if bad else f"PASS no function of {seen} Python programs hides the translation call")
sys.exit(bool(bad))
PY
