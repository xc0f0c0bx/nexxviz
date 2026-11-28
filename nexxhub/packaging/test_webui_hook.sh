#!/bin/sh
# Tests for webui-hook.sh. Runs on macOS and on the Pi:
#   sh packaging/test_webui_hook.sh
set -u

HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
HOOK="$HERE/webui-hook.sh"
T=$(mktemp -d)
trap 'rm -rf "$T"' EXIT

n=0
fail=0
check() {
    n=$((n + 1))
    if [ "$2" != "$3" ]; then
        fail=$((fail + 1))
        echo "FAIL: $1"
        echo "  expected: $3"
        echo "  actual:   $2"
    fi
}
same() { cmp -s "$1" "$2" && echo same || echo differs; }

VIS='<script src="/visualizer/embed.js" defer></script>'
OPUS='<script src="/opusquad/embed.js" defer></script>'

# The index.html that hifiberry-webui 0.30.0 ships, without any hook.
pristine() {
    printf '%s\n' '<!DOCTYPE html>' '<html lang="">' '  <head>' \
        '    <title>HiFiBerry</title>' '  </head>' '  <body>' \
        '    <div id="app"></div>' '  </body>' '</html>' > "$1"
}

# 1. A pristine index gets exactly one tag, just before </body>.
pristine "$T/a.html"
sh "$HOOK" add /visualizer/embed.js "$T/a.html"
check "add exits 0" "$?" 0
check "add inserts one tag" "$(grep -c -F "$VIS" "$T/a.html")" 1
check "add puts the tag before </body>" \
    "$(grep -F '</body>' "$T/a.html")" "  $VIS</body>"

# 2. Adding again changes nothing.
cp "$T/a.html" "$T/a-before.html"
sh "$HOOK" add /visualizer/embed.js "$T/a.html"
check "add twice is a no-op" "$(same "$T/a.html" "$T/a-before.html")" same

# 3. A missing index is not an error, and the hook does not create one.
sh "$HOOK" add /visualizer/embed.js "$T/missing.html"
check "missing index exits 0" "$?" 0
check "missing index is not created" \
    "$([ -e "$T/missing.html" ] && echo created || echo absent)" absent

# 4. The live shape: two tags on the </body> line. Removing ours keeps OPUS-QUAD's.
printf '%s\n' '  <body>' '    <div id="app"></div>' \
    "  $VIS  $OPUS</body>" '</html>' > "$T/live.html"
sh "$HOOK" remove /visualizer/embed.js "$T/live.html"
check "remove exits 0" "$?" 0
check "remove drops the visualizer tag" "$(grep -c -F "$VIS" "$T/live.html")" 0
check "remove keeps the OPUS-QUAD tag" \
    "$(grep -c -F "$OPUS</body>" "$T/live.html")" 1

# 5. The live shape already carries our tag, so add leaves it alone.
printf '%s\n' '  <body>' "  $VIS  $OPUS</body>" '</html>' > "$T/live2.html"
cp "$T/live2.html" "$T/live2-before.html"
sh "$HOOK" add /visualizer/embed.js "$T/live2.html"
check "add on the live shape is a no-op" \
    "$(same "$T/live2.html" "$T/live2-before.html")" same

# 6. An index without </body> gets the tag appended as the last line.
printf '%s\n' '<html>' '<div id="app"></div>' > "$T/nobody.html"
sh "$HOOK" add /visualizer/embed.js "$T/nobody.html"
check "no </body> appends the tag" "$(tail -n 1 "$T/nobody.html")" "$VIS"

# 7. Removing from an untagged index changes nothing.
pristine "$T/p.html"
cp "$T/p.html" "$T/p-before.html"
sh "$HOOK" remove /visualizer/embed.js "$T/p.html"
check "remove on an untagged index is a no-op" \
    "$(same "$T/p.html" "$T/p-before.html")" same

# 8. Add then remove gives back the original file, with and without </body>.
pristine "$T/r.html"
cp "$T/r.html" "$T/r-before.html"
sh "$HOOK" add /visualizer/embed.js "$T/r.html"
sh "$HOOK" remove /visualizer/embed.js "$T/r.html"
check "add then remove restores the index" "$(same "$T/r.html" "$T/r-before.html")" same
printf '%s\n' '<html>' '<div id="app"></div>' > "$T/r2.html"
cp "$T/r2.html" "$T/r2-before.html"
sh "$HOOK" add /visualizer/embed.js "$T/r2.html"
sh "$HOOK" remove /visualizer/embed.js "$T/r2.html"
check "add then remove restores an index without </body>" \
    "$(same "$T/r2.html" "$T/r2-before.html")" same

# 9. The file keeps its mode: the web server must still read it.
pristine "$T/m.html"
chmod 644 "$T/m.html"
sh "$HOOK" add /visualizer/embed.js "$T/m.html"
check "add keeps the file mode" "$(ls -l "$T/m.html" | cut -c1-10)" "-rw-r--r--"

# 10. Wrong usage fails with exit code 2 and leaves the file alone.
pristine "$T/u.html"
cp "$T/u.html" "$T/u-before.html"
sh "$HOOK" bogus /visualizer/embed.js "$T/u.html" 2>/dev/null
check "unknown action exits 2" "$?" 2
sh "$HOOK" add "" "$T/u.html" 2>/dev/null
check "empty src exits 2" "$?" 2
sh "$HOOK" add '/x" onload="alert(1)' "$T/u.html" 2>/dev/null
check "a src with a quote exits 2" "$?" 2
check "wrong usage leaves the index alone" "$(same "$T/u.html" "$T/u-before.html")" same

# 11. No temporary files are left next to the index.
check "no temporary files left" "$(ls "$T" | grep -c '\.nexxhook\.')" 0

echo "$((n - fail))/$n passed"
[ "$fail" -eq 0 ]
