#!/bin/bash
# world.sh: change the world of a remote server
#
# Usage: ./systemd/world.sh look|apply user@host DIR COMMAND...
#
# COMMAND makes a new save out of the last one. It runs on the server, in a copy
# of DIR. look tells what COMMAND says and leaves the world as it is. apply ends
# the server for the time that COMMAND needs, and starts it on the new world.
# world-host.sh has the rest.
#
# Requires sudo on the remote (no password).
set -euo pipefail

if [ $# -lt 4 ] || [[ $1 != @(look|apply) ]] || [ -z "$2" ]; then
	echo "usage: $0 look|apply user@host DIR COMMAND..." >&2
	exit 2
fi
STEP=$1
TARGET=$2
DIR=$3
shift 3
S="sudo -n"

run() {
	ssh -T -o ServerAliveInterval=15 "$TARGET" "$@"
}

UP=$(run "$S mktemp -d /opt/ouo/world.XXXXXX")
if [[ ! $UP =~ ^/opt/ouo/world\.[A-Za-z0-9]+$ ]]; then
	echo "error: no directory for the upload, but '$UP'" >&2
	exit 1
fi
trap 'run "$S rm -rf $UP"' EXIT
tar -C "$DIR" -cf - . | run "$S tar -C $UP -xf - && $S chown -R ouo: $UP"
trap - EXIT

STATUS=0
run "$S bash -s -- $STEP $UP ${*@Q}" <"$(dirname "$0")/world-host.sh" ||
	STATUS=$?
if [ $STATUS -eq 255 ]; then
	echo "The connection to $TARGET broke. A step that has begun goes on" \
		"there. To see how it ended:" >&2
	echo "	ssh $TARGET sudo cat /opt/ouo/world.log" >&2
fi
exit $STATUS
