#!/bin/sh
# Add or remove one <script> tag in the HiFiBerry web UI's index.html.
#
#   webui-hook.sh add|remove SRC [INDEX]
#
# hifiberry-webui owns index.html and replaces it on every upgrade, which drops
# any tag an extension put there. The nexxhub-visualizer package therefore runs
# "add" from its postinst, both on configure and when its dpkg file trigger on
# index.html fires, and "remove" from its prerm on removal.
#
# Both actions are idempotent. A missing index is not an error (exit 0), so the
# package still installs on a system without the web UI. Matching is literal,
# and only the exact tag this script writes is ever removed, so tags of other
# extensions on the same line survive.
set -eu

DEFAULT_INDEX=/usr/share/hifiberry/webui/index.html

usage() {
    echo "usage: $0 add|remove SRC [INDEX]" >&2
    exit 2
}

[ $# -ge 2 ] || usage
ACTION=$1
SRC=$2
INDEX=${3:-$DEFAULT_INDEX}

case "$ACTION" in add | remove) ;; *) usage ;; esac
# SRC goes inside a double-quoted HTML attribute: allow only a plain URL path.
case "$SRC" in
    "" | *[!A-Za-z0-9/._-]*) usage ;;
esac

[ -f "$INDEX" ] || exit 0

TAG="<script src=\"$SRC\" defer></script>"

if [ "$ACTION" = add ] && grep -q -F "$TAG" "$INDEX"; then
    exit 0
fi
if [ "$ACTION" = remove ] && ! grep -q -F "$TAG" "$INDEX"; then
    exit 0
fi

TMP=$(mktemp "$INDEX.nexxhook.XXXXXX")
trap 'rm -f "$TMP"' EXIT

if [ "$ACTION" = add ]; then
    # Put the tag in front of the first </body>; without one, append a line.
    awk -v tag="$TAG" '
        !done && (i = index($0, "</body>")) {
            $0 = substr($0, 1, i - 1) tag substr($0, i)
            done = 1
        }
        { print }
        END { if (!done) print tag }
    ' "$INDEX" > "$TMP"
else
    # Cut every copy of the exact tag. A line that held nothing but the tag
    # (the appended form) is dropped, so add + remove restores the file.
    awk -v tag="$TAG" '
        {
            line = $0
            had = 0
            out = ""
            while ((i = index(line, tag)) > 0) {
                out = out substr(line, 1, i - 1)
                line = substr(line, i + length(tag))
                had = 1
            }
            out = out line
            if (had && out ~ /^[ \t]*$/) next
            print out
        }
    ' "$INDEX" > "$TMP"
fi

# Rewrite in place: the index keeps its owner, group and mode.
cat "$TMP" > "$INDEX"
