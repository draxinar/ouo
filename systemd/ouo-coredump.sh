#!/bin/sh
#
# Extract the stack trace from the core dump of an ouo process.
# Called by ouo-coredump@.service on server crash.
#
# Usage: ouo-coredump.sh PID
set -u

EXE=/opt/ouo/run/ouo
PID=$1

# The dump is listed when it is written, up to a minute after the crash.
TRIES=60
until coredumpctl info "$PID" "$EXE" > /dev/null 2>&1; do
	TRIES=$((TRIES - 1))
	if [ "$TRIES" -eq 0 ]; then
		echo "no core dump of process $PID: is systemd-coredump installed?"
		exit 1
	fi
	sleep 1
done

echo "=== Core dump info ==="
coredumpctl info -1 "$PID" "$EXE" --no-pager 2>&1

echo "=== Stack trace ==="
coredumpctl debug -1 "$PID" "$EXE" --no-pager \
	-A "-batch -ex 'thread apply all bt full' -ex quit" 2>&1 || true
