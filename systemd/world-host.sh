#!/bin/bash
# world-host.sh: the part of world.sh that root runs on the server
#
# Usage: world-host.sh STEP DIR COMMAND..., from standard input through ssh
#
# DIR has what COMMAND needs, and goes in the end. COMMAND runs in it as ouo. It
# finds a save in old/ and makes a new one in new/. A file that it leaves out
# there goes:
#
#   dynidx0.mul, dynamic0.mul    the world
#   regions.txt, resregions.txt  what the server fills it with, and where
#   resbank.mul                  what the resource banks have left. A server that
#                                lacks it starts with full ones
#   access.list                  the accounts, in old/ alone
#
# The steps:
#   look   COMMAND changes a copy of the last save, and the world stays as it is
#   apply  COMMAND does so to see that it can. Then the server ends, COMMAND
#          changes what it has saved, and the new files take their place. The old
#          ones stay beside them, with .bkp.TIME behind their names
#
# A step goes on when the connection breaks. After apply a server runs: on the
# old world if anything has failed, or if the server does not listen on the new
# one. /opt/ouo/world.log has what the last step said, with names of players.
set -euo pipefail
export LC_ALL=C

TOP=/opt/ouo
R=$TOP/.rundir
LOG=$TOP/world.log
NOW=$(date -u +%Y%m%d-%H%M%S)
HALF=$TOP/half # there until a release or a deployment has come to its end
FILES=(dynidx0.mul dynamic0.mul regions.txt resregions.txt resbank.mul)
D=       # DIR
W=       # the directory of the world
STOPPED= # the step has ended the server
PLACING= # files of new/ may be in place, and no server has listened on them

die() {
	echo "error: $*" >&2
	exit 1
}

property() { systemctl show -p "$1" --value ouo; }

# alive: a server runs, though it may still load
alive() { [ "$(property MainPID)" != 0 ]; }

listening() {
	alive && [[ "$(ss -tlnpH)" == *"pid=$(property MainPID),"* ]]
}

# settled: the server listens. Waits for one that loads, and gives up on one
# that has ended or starts again and again.
settled() {
	local i
	for ((i = 0; i < 600; i++)); do
		if listening; then return; fi
		case $(property ActiveState) in inactive | failed) return 1 ;; esac
		if [ "$(property NRestarts)" -gt 2 ]; then return 1; fi
		sleep 0.5
	done
	return 1
}

# as_ouo COMMAND...: as the user who has the world. Root would follow a link
# that lies in it.
as_ouo() { runuser -u ouo -- "$@"; }

# state: changes when a file of the save or the accounts is replaced
state() {
	stat -L -c '%n %i %s %y' "${FILES[@]/#/$W/}" "$R/access.list" \
		2>/dev/null || true
}

# copy: copies the save and the accounts to old/, and empties new/
copy() {
	local f
	as_ouo rm -rf old new && as_ouo mkdir old new || return
	for f in "${FILES[@]/#/$W/}" "$R/access.list"; do
		if [ -e "$f" ]; then as_ouo cp -L "$f" old/ || return; fi
	done
}

# take: copies the last save. Another one may come meanwhile, so it copies until
# all the files are of one moment.
take() {
	local i before
	for ((i = 0; i < 10; i++)); do
		before=$(state)
		if copy && [ "$(state)" = "$before" ]; then return; fi
		sleep 1
	done
	die "no whole copy of the last save"
}

# change COMMAND...: makes new/ out of old/. The server has to have the scripts of
# all things in it: a thing goes on without one that is missing.
change() {
	local names name lacks=
	as_ouo "$@" || die "the world stays as it is"
	[ -e new/regions.txt ] && [ -e new/resregions.txt ] ||
		die "the new world lacks regions.txt or resregions.txt"
	names=$(sed -zn 's/^wom_scr=\([^ ]*\) .*/\1/p' new/dynamic0.mul |
		sort -zu | tr '\0' ' ') || die "no new world came of it"
	for name in $names; do
		[ -e "$R/scripts/$name.m" ] || lacks+=" $name.m"
	done
	[ -z "$lacks" ] ||
		die "things of the new world have scripts that the server lacks." \
			"Deploy them first:$lacks"
}

# place: puts the files of new/ in the place of the old ones, which stay
place() {
	local f
	for f in "${FILES[@]}"; do
		if [ -e "new/$f" ]; then as_ouo cp "new/$f" "$W/$f.new"; fi
		if [ -e "$W/$f" ]; then as_ouo ln "$W/$f" "$W/$f.bkp.$NOW"; fi
	done
	sync -f "$W"
	for f in "${FILES[@]}"; do
		if [ -e "new/$f" ]; then
			as_ouo mv "$W/$f.new" "$W/$f"
		else
			as_ouo rm -f "$W/$f"
		fi
	done
	sync -f "$W"
}

# unplace: takes back what place has done so far
unplace() {
	local f
	for f in "${FILES[@]}"; do
		as_ouo rm -f "$W/$f.new"
		if [ "$W/$f.bkp.$NOW" -ef "$W/$f" ]; then
			as_ouo rm -f "$W/$f.bkp.$NOW"
		elif [ -e "$W/$f.bkp.$NOW" ]; then
			as_ouo mv "$W/$f.bkp.$NOW" "$W/$f"
		elif [ ! -e "old/$f" ]; then
			as_ouo rm -f "$W/$f"
		fi
	done
	echo "The old world is in its place"
}

# finish: takes back a change that is not done, starts a server that the step has
# ended, and removes DIR
finish() {
	set +e
	trap '' TERM
	if [ "$PLACING" ]; then
		systemctl stop ouo
		unplace
	fi
	cd /
	rm -rf "$D"
	if [ "$STOPPED" ] && ! alive; then
		echo "$(date +%T) starting the server"
		systemctl start ouo
		settled || echo "it does not listen: see journalctl -u ouo"
	fi
}

look() {
	take
	change "$@"
}

apply() {
	local said before
	echo "Trying it on a copy of the last save..."
	take
	said=$(change "$@" 2>&1) || {
		echo "$said"
		exit 1
	}
	echo "$(date +%T) stopping the server"
	STOPPED=1
	systemctl stop ouo
	[ "$(property Result)" = success ] ||
		die "the server did not end well: see journalctl -u ouo"
	take
	before=$(state)
	change "$@"
	if alive || [ "$(state)" != "$before" ]; then
		die "somebody has started the server meanwhile"
	fi
	PLACING=1
	place
	echo "$(date +%T) starting the server"
	systemctl start ouo
	settled || die "it does not listen on the new world"
	PLACING=
	echo "$(date +%T) it runs. The old world stays in $W/*.bkp.$NOW"
}

# stay COMMAND...: the command goes on when the connection ends
stay() {
	install -m 600 /dev/null "$LOG"
	(
		trap '' HUP
		trap 'exit 1' TERM
		trap finish EXIT
		"$@"
	) >>"$LOG" 2>&1 </dev/null &
	tail -n +1 -f -s 0.2 --pid=$! "$LOG"
	wait $!
}

main() {
	local step=$1 server
	D=$2
	shift 2
	cd "$D"
	trap 'rm -rf "$D"' EXIT
	# The settings name the world, as systemd reads them for the server.
	server=$(systemd-run -q --pipe --wait \
		-p EnvironmentFile=-/etc/default/ouo env |
		sed -n 's/^SERVERNAME=//p') ||
		die "systemd cannot read /etc/default/ouo"
	server=${server:-uogolddemo}
	W=$R/${server,,}
	[ -e "$W/dynidx0.mul" ] || die "no world lies in $W"
	exec 9>>/run/ouo-release.lock
	flock -n 9 || die "another change of the world, a release or a deployment" \
		"is at work"
	[ ! -e "$HALF" ] || die "a release or a deployment has not come to its" \
		"end: see release.sh look"
	trap - EXIT
	stay "$step" "$@"
}

main "$@"
exit
