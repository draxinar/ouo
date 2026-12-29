#!/bin/bash
# cleanup-chars.sh - cull orphan/excess player characters from a remote
# server's live save, preserving everything else.
#
# A single account can accumulate more than the 5 character slots the
# client shows (the character-select list orders live characters before
# archived ones and displays only 5, so extras become unreachable and
# appear to "disappear" when a character logs out and archives). This
# script removes player characters that have no name or are beyond the
# per-account keep limit (default 5, ranked by play time), along with their
# owned items, pets and corpses, and the houses and ships to which nobody
# else has a key. It leaves all other entities untouched, and names each
# character, house, ship, vendor and guildstone that goes.
#
# An account that has no line in access.list, or a remark alone, keeps its
# characters up to the same limit, until -g gives its number. The script
# tells these numbers.
#
# It uses ../uotools (github.com/draxinar/uotools): dynconv (binary<->text)
# and dynstrip -c (the cull). They run on the server, on a copy of its save.
#
# Usage: ./systemd/cleanup-chars.sh [--apply] [-m N] [-g N[,N...]] user@host
#
#   (default)    Dry run: cull a copy of the last save, print the report,
#                install nothing. The server runs on.
#   --apply      The same, then stop the service, cull, install (live files
#                backed up as *.bkp.<stamp>), and restart. If a step fails, or
#                the server does not listen on the new save, it runs on the old
#                one again. See world.sh.
#   -m N         Per-account keep limit (default 5).
#   -g N[,N...]  Numbers of accounts that are gone: remove all their
#                characters. A second -g adds more numbers.
#
# Requires sudo on the remote (no password).
#
# Rollback (to the save of before --apply, without what players did since):
#   ssh <target> "sudo sh -ec '
#       cd /opt/ouo/.rundir/<server>
#       ls *.bkp.<stamp>
#       systemctl stop ouo
#       for f in *.bkp.<stamp>; do mv -v \"\$f\" \"\${f%.bkp.*}\"; done
#       systemctl start ouo'"
set -euo pipefail

usage() {
	echo "usage: $0 [--apply] [-m N] [-g N[,N...]] user@host" >&2
	exit 2
}

STEP=look
KEEP_LIMIT=5
GONE=
TARGET=
while [ $# -gt 0 ]; do
	case $1 in
		--apply) STEP=apply; shift ;;
		-m) KEEP_LIMIT="${2:?-m requires an argument}"; shift 2 ;;
		-g) GONE="${GONE:+$GONE,}${2:?-g requires an argument}"; shift 2 ;;
		-*) usage ;;
		*) [ -z "$TARGET" ] || usage; TARGET=$1; shift ;;
	esac
done
[ -n "$TARGET" ] || usage
[[ $KEEP_LIMIT =~ ^[1-9][0-9]*$ ]] || usage
[[ $GONE =~ ^([0-9]+(,[0-9]+)*)?$ ]] || usage

SRCDIR="$(cd "$(dirname "$0")/.." && pwd)"
TOOLSDIR="$(cd "$SRCDIR/../uotools" && pwd)"

echo "Building cull tooling..."
make -C "$TOOLSDIR/dynconv" >/dev/null
make -C "$TOOLSDIR/dynutil" >/dev/null

UPLOAD=$(mktemp -d)
trap 'rm -rf "$UPLOAD"' EXIT
cp "$TOOLSDIR/dynconv/dynconv" "$TOOLSDIR/dynutil/dynstrip" \
	"$SRCDIR/systemd/cleanup-save.sh" "$UPLOAD/"

echo "Culling (keep limit $KEEP_LIMIT per account)..."
"$SRCDIR/systemd/world.sh" $STEP "$TARGET" "$UPLOAD" \
	./cleanup-save.sh "$KEEP_LIMIT" "$GONE"

if [ $STEP = look ]; then
	echo ""
	echo "Dry run complete. Re-run with --apply to install the culled save."
else
	echo "Culled $TARGET. Server restarted."
fi
