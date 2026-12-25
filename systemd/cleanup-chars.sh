#!/bin/bash
# cleanup-chars.sh - cull orphan/excess player characters from a remote
# server's live save, preserving everything else.
#
# A single account can accumulate more than the 5 character slots the
# client shows (the character-select list orders live characters before
# archived ones and displays only 5, so extras become unreachable and
# appear to "disappear" when a character logs out and archives). This
# script downloads the live save + access.list, removes player characters
# that have no name or are beyond the per-account keep limit (default 5,
# ranked by play time then creation time), along with their owned items,
# pets, houses, and corpses, and leaves all other entities untouched.
#
# An account that has no line in access.list, or a remark alone, keeps its
# characters up to the same limit, until -g gives its number. The script
# tells these numbers.
#
# It uses ../uotools (github.com/draxinar/uotools): dynconv (binary<->text)
# and dynstrip -c (the cull).
#
# Usage: ./systemd/cleanup-chars.sh [--apply] [-m N] [-g N[,N...]] user@host
#
#   (default)    Dry run: download, cull, print the report, install nothing.
#   --apply      Stop the service, cull, install (live files backed up as
#                *.bkp.<stamp>), and restart.
#   -m N         Per-account keep limit (default 5).
#   -g N[,N...]  Numbers of accounts that are gone: remove all their
#                characters. A second -g adds more numbers.
#
# A step that fails before the installation leaves the world as it was, and
# the service starts again. So does a stop that could not save. An error in
# the installation leaves the service stopped, for the rollback below.
#
# Requires sudo on the remote (no password).
#
# Rollback (if --apply produced a bad save, or failed in the installation):
#   ssh <target> "sudo systemctl stop ouo && sudo sh -ec '
#       cd /opt/ouo/.rundir/<server>
#       for f in dynamic0.mul dynidx0.mul; do
#           if [ -e \$f.bkp.<stamp> ]; then mv -v \$f.bkp.<stamp> \$f; fi
#       done' && sudo systemctl start ouo"
set -euo pipefail

usage() {
	echo "usage: $0 [--apply] [-m N] [-g N[,N...]] user@host" >&2
	exit 2
}

APPLY=0
KEEP_LIMIT=5
GONE=
TARGET=
while [ $# -gt 0 ]; do
	case $1 in
		--apply) APPLY=1; shift ;;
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
DESTDIR=/opt/ouo
AL="$DESTDIR/.rundir/access.list"
S="sudo -n"
O="$S runuser -u ouo --"
STAMP=$(date +%Y%m%d-%H%M%S)

DYNCONV="$TOOLSDIR/dynconv/dynconv"
DYNSTRIP="$TOOLSDIR/dynutil/dynstrip"

run() {
	ssh -T "$TARGET" "$@"
}

# The target's settings name the directory of its world. systemd reads them here
# as it does for the server's unit.
SERVER=$(run "$S systemd-run -q --pipe --wait \
	-p EnvironmentFile=-/etc/default/ouo env" |
	sed -n 's/^SERVERNAME=//p' | tr '[:upper:]' '[:lower:]')
BD="$DESTDIR/.rundir/${SERVER:-uogolddemo}"

echo "Building cull tooling..."
make -C "$TOOLSDIR/dynconv" >/dev/null
make -C "$TOOLSDIR/dynutil" >/dev/null

TMPDIR=$(mktemp -d)
STOPPED=0
INSTALLING=0

finish() {
	rm -rf "$TMPDIR"
	if [ "$STOPPED" -eq 1 ]; then
		echo "Nothing installed. Starting ouo on $TARGET..." >&2
		run "$S systemctl start ouo"
	fi
	if [ "$INSTALLING" -eq 1 ]; then
		echo "The installation failed, and ouo on $TARGET is stopped." >&2
		echo "For the rollback at the top of $0:" >&2
		echo "<server> is ${BD##*/}, <stamp> is $STAMP" >&2
	fi
	if [ $((STOPPED + INSTALLING)) -gt 0 ]; then
		run "$O rm -f $BD/dynamic0.mul.new $BD/dynidx0.mul.new" || true
	fi
}
trap finish EXIT
mkdir -p "$TMPDIR/saved" "$TMPDIR/out"

if [ "$APPLY" -eq 1 ]; then
	echo "Stopping ouo on $TARGET (apply mode)..."
	STOPPED=1
	run "$S systemctl stop ouo"
	RESULT=$(run "systemctl show -p Result --value ouo")
	if [ "$RESULT" != success ]; then
		echo "The server did not end well ($RESULT): see journalctl -u ouo" >&2
		exit 1
	fi
fi

# Only ouo may read some of these files, so they come through the connection.
# The server of a dry run may save between two of them. They come again then.
FILES="$BD/dynidx0.mul $BD/dynamic0.mul $AL"
echo "Downloading save + access.list from $TARGET..."
while :; do
	BEFORE=$(run "$S stat -L -c '%i %y' $FILES")
	for f in $FILES; do
		run "$S cat $f" > "$TMPDIR/saved/${f##*/}"
	done
	[ "$(run "$S stat -L -c '%i %y' $FILES")" != "$BEFORE" ] || break
	echo "The server has saved. Downloading again..."
done

if [ -n "$(tail -c 1 "$TMPDIR/saved/access.list")" ]; then
	echo "The last line of access.list is cut short" >&2
	exit 1
fi

"$DYNCONV" -d "$TMPDIR/saved/dynidx0.mul" "$TMPDIR/saved/dynamic0.mul" \
	"$TMPDIR/decoded.txt"

# dynstrip takes each line for an account, and removes the characters of all
# others. Give it an empty line for a remark, and a line for each account that
# has characters and none, unless its number is in $GONE. A remark may hold any
# byte.
LC_ALL=C awk -v gone="$GONE" -v missing="$TMPDIR/missing" '
	pass == 1 {
		if (/^@=/)
			player = /^@=P/
		else if (player && sub(/^acct=/, ""))
			played[$1] = 1
		next
	}
	FNR == 1 { sub(/^\357\273\277/, "") } # the mark that some editors write
	{ sub(/\r$/, ""); sub(/^[ \t]*#.*/, "") }
	NF {
		# The number stands behind the only field with a colon.
		for (i = 1; i < NF && $i !~ /:/; i++)
			;
		listed[$(i + 1) + 0] = 1
	}
	{ print }
	END {
		n = split(gone, number, ",")
		for (i = 1; i <= n; i++) {
			if (number[i] in listed)
				why = "access.list has the account " number[i]
			else if (!(number[i] in played))
				why = "no character has the account " number[i]
			if (why != "") {
				print "-g: " why > "/dev/stderr"
				exit 1
			}
			goes[number[i]] = 1
		}
		for (a in played)
			if (!(a in listed) && !(a in goes)) {
				print a > missing
				printf "missing %016d:%064d %s 0 0\n", 0, 0, a
			}
	}' pass=1 "$TMPDIR/decoded.txt" pass=2 "$TMPDIR/saved/access.list" \
	> "$TMPDIR/access.list"
if [ -e "$TMPDIR/missing" ]; then
	NUMBERS=$(sort -n "$TMPDIR/missing" | paste -sd, -)
	echo "Accounts with characters and no line in access.list: $NUMBERS"
	echo "They keep up to $KEEP_LIMIT characters each." \
		"To see or remove these, add -g $NUMBERS"
fi

echo "Culling (keep limit $KEEP_LIMIT per account)..."
# dynstrip -v prints the per-category cull report to stderr.
"$DYNSTRIP" -v -c "$TMPDIR/access.list" -m "$KEEP_LIMIT" \
	"$TMPDIR/decoded.txt" > "$TMPDIR/culled.txt"
"$DYNCONV" -e "$TMPDIR/culled.txt" "$TMPDIR/out/dynidx0.mul" \
	"$TMPDIR/out/dynamic0.mul"

if [ "$APPLY" -eq 0 ]; then
	echo ""
	echo "Dry run complete. Re-run with --apply to install the culled save."
	exit 0
fi

echo "Uploading culled save to $TARGET..."
for f in dynamic0.mul dynidx0.mul; do
	run "$O sh -c 'cat > $BD/$f.new'" < "$TMPDIR/out/$f"
done

echo "Backing up live files and installing culled ones..."
STOPPED=0
INSTALLING=1
run "$S mv $BD/dynamic0.mul $BD/dynamic0.mul.bkp.$STAMP && \
	$S mv $BD/dynidx0.mul $BD/dynidx0.mul.bkp.$STAMP && \
	$S mv $BD/dynamic0.mul.new $BD/dynamic0.mul && \
	$S mv $BD/dynidx0.mul.new $BD/dynidx0.mul"
INSTALLING=0
echo "$BD/dynamic0.mul"
echo "$BD/dynidx0.mul"
echo "$BD/dynamic0.mul.bkp.$STAMP"
echo "$BD/dynidx0.mul.bkp.$STAMP"

echo "Starting ouo on $TARGET..."
run "$S systemctl start ouo"
run "for i in \$(seq 300); do
	sleep 1
	pid=\$(systemctl show -p MainPID --value ouo)
	[ \"\$pid\" != 0 ] || exit 1
	! $S ss -tlnpH | grep -q \"pid=\$pid,\" || exit 0
done; exit 1" || {
	echo "The server does not listen: see journalctl -u ouo." >&2
	echo "For the rollback at the top of $0:" >&2
	echo "<server> is ${BD##*/}, <stamp> is $STAMP" >&2
	exit 1
}

echo "Culled $TARGET. Server restarted."
