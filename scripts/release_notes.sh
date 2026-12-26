#!/bin/sh
# Generate the Release body in Keep-a-Changelog style, matching the v0.1.27 release page:
#
#     # Changelog
#
#     ## <X.Y.Z> - <YYYY-MM-DD>
#
#         <original text of this version's entry in docs/CHANGELOG.md (### subsections)>
#
#     ---
#
#     Full history: [docs/CHANGELOG.md](<permalink>)
#
# The entry comes from the "## <X.Y.Z> - <date>" section of docs/CHANGELOG.md, printed verbatim:
# the body is the CHANGELOG, with no second account to maintain.
#
# Usage: release_notes.sh <dist dir> [repo root]
set -eu

# Strip leading and trailing blank lines of the entry (cat -s only squeezes consecutive ones)
trim() {
    awk 'NF && !started { started = 1 }
         started        { buf[++n] = $0 }
         NF             { last = n }
         END { for (i = 1; i <= last; i++) print buf[i] }'
}

DIST="${1:-dist}"
ROOT="${2:-.}"

REPO_SLUG="${REPO_SLUG:-misaka5202/droidspaces-lkm}"
PKG_PREFIX="${PKG_PREFIX:-droidspaces-lkm}"

# ---------------------------------------------------------------------------
# Version: taken from the zip file name
#
# Not from the git tag: the zip name always carries the version and is the only reliable source here.
# ---------------------------------------------------------------------------
VER=""
for z in "$DIST"/"$PKG_PREFIX"-arm64-*.zip; do
    [ -f "$z" ] || continue
    VER=$(basename "$z" | grep -oE 'v[0-9]+\.[0-9]+\.[0-9]+' | head -1)
    [ -n "$VER" ] && break
done
[ -n "$VER" ] || { echo "::error::dist 里没有 $PKG_PREFIX-arm64-v*.zip，取不到版本号" >&2; exit 1; }

EN="$ROOT/docs/CHANGELOG.md"
[ -f "$EN" ] || { echo "::error::缺少 $EN" >&2; exit 1; }

# ---------------------------------------------------------------------------
# Cut the current version's entry: from the "## <X.Y.Z> - " heading up to the next "## ".
# The heading line is kept: it is the "## <version> - <date>" section itself.
# ---------------------------------------------------------------------------
ENTRY=$(awk -v v="${VER#v}" '
    $0 ~ "^## " v " - " { found = 1 }
    found && /^## / && $0 !~ "^## " v " - " { exit }
    found { print }
' "$EN" | cat -s | trim)

[ -n "$ENTRY" ] || {
    echo "::error::$EN 里没有 $VER 的条目（标题形如 \"## ${VER#v} - YYYY-MM-DD\"）" >&2
    exit 1
}

echo '# Changelog'
echo
echo "$ENTRY" | sed -E "s|#([0-9]+)|[#\1](https://github.com/$REPO_SLUG/issues/\1)|g"
echo
echo '---'
echo
echo "Full history: [docs/CHANGELOG.md](https://github.com/$REPO_SLUG/blob/master/docs/CHANGELOG.md)"
