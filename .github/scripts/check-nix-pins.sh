#!/bin/bash
# Fail if a submodule fetched by pcsx-redux.nix names a different rev than the gitlink at HEAD.
# The nix build fetches each of these from GitHub instead of using the submodule, so a bump that
# only moves the gitlink leaves the nix packages building the old source.
# An entry is a repo = "..."; rev = "..."; pair, with dest = "..." when it is not third_party/<repo>.

set -u
cd "$(dirname "$0")/../.." || exit 2

nix=pcsx-redux.nix
[ -f "$nix" ] || { echo "$nix not found" >&2; exit 2; }

if [ -n "${CI:-}" ] && ! git config --global --get-all safe.directory 2>/dev/null | grep -qxF "$PWD"; then
    git config --global --add safe.directory "$PWD"
fi
git rev-parse --verify -q HEAD > /dev/null || { echo "cannot read HEAD here, the check is blind" >&2; exit 2; }

entries=$(awk '
    /repo = "/ { if (repo != "") print repo, rev, dest; split($0, a, "\""); repo = a[2]; rev = ""; dest = "" }
    /rev = "/ { split($0, a, "\""); rev = a[2] }
    /dest = "/ && repo != "" { split($0, a, "\""); dest = a[2] }
    END { if (repo != "") print repo, rev, dest }
' "$nix")
n=$(printf '%s\n' "$entries" | grep -c .)
if [ "$n" -eq 0 ]; then
    echo "found no repo/rev entries in $nix, the check is blind" >&2
    exit 2
fi

status=0
while read -r repo rev dest; do
    path=${dest:-third_party/$repo}
    link=$(git ls-tree HEAD "$path" | awk '$2 == "commit" { print $3 }')
    if [ -z "$link" ]; then
        echo "$nix names $repo at $path, which is not a submodule"
        status=1
    elif [ "$link" != "$rev" ]; then
        echo "$path: $nix has $rev, the submodule is at $link"
        status=1
    fi
done <<< "$entries"
echo "checked $n $nix entries against the submodule revisions"
exit $status
