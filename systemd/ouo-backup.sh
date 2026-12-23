#!/bin/sh
# ouo-backup.sh: back up the world, the resource bank and the accounts
#
# Writes YYYYMMDD-HHMMSS.tar.zst into the backup directory. It holds the
# files that this server alone has, by their paths under .rundir/. To go
# back to one:
#
#   sudo systemctl stop ouo
#   sudo -u ouo zstd -dc /opt/ouo/backups/STAMP.tar.zst |
#       sudo -u ouo tar --overwrite -h -xf - -C /opt/ouo/.rundir
#   sudo systemctl start ouo
#
# With --overwrite -h, a link such as that of access.list stays one.
#
# The server saves every ~17 minutes and at its stop. It renames each new
# file over the old one, so a file is whole at any time, but a save may come
# between two copies. The script copies again until all the files are from
# one moment, and the world's index fits its data. When it cannot read the
# accounts it fails, and has the world in no-accounts.tar.zst.
#
# The map is not among them: on another machine, unpack an archive over a copy
# of .rundir/uogolddemo/ with the server's name.
#
# The archive holds the password hashes, so its owner alone may read it. An
# older archive holds dynidx0.bkp and dynamic0.bkp alone: unpack it elsewhere
# and copy them over dynidx0.mul and dynamic0.mul in the server's directory.
#
# Retention tiers (all configurable via /etc/default/ouo):
#   - Hourly:  keep all backups for KEEP_HOURS hours (default 48)
#   - Daily:   thin to one/day for KEEP_DAYS days (default 30)
#   - Weekly:  thin to one/week for KEEP_WEEKS weeks (default 52)
#   - Monthly: keep one/month forever
#
# Runs periodically via ouo-backup.timer. To back up by hand, start
# ouo-backup.service, which knows the server's name from /etc/default/ouo.
set -eu

: "${SERVERNAME:=UOGoldDemo}"
: "${OUO_RUNDIR:=/opt/ouo/.rundir}"
: "${OUO_BACKUP_DIR:=/opt/ouo/backups}"
: "${OUO_BACKUP_KEEP_HOURS:=48}"
: "${OUO_BACKUP_KEEP_DAYS:=30}"
: "${OUO_BACKUP_KEEP_WEEKS:=52}"

# The server lowercases the paths it opens.
SERVER=$(echo "$SERVERNAME" | tr '[:upper:]' '[:lower:]')
STAMP=$(date +%Y%m%d-%H%M%S)
STATUS=0

umask 077
mkdir -p "$OUO_BACKUP_DIR"
OUO_BACKUP_DIR=$(cd "$OUO_BACKUP_DIR" && pwd)

cd "$OUO_RUNDIR"
if [ ! -f "$SERVER/dynidx0.mul" ] || [ ! -f "$SERVER/dynamic0.mul" ]; then
	echo "backup: no world in $OUO_RUNDIR/$SERVER" >&2
	exit 1
fi
if [ ! -e access.list ] && [ ! -L access.list ] &&
	[ ! -f "$SERVER/dynidx0.bkp" ]; then
	echo "backup: $SERVER has not been saved yet"
	exit 0
fi
set --
for f in "$SERVER/dynidx0.mul" "$SERVER/dynamic0.mul" \
	"$SERVER/resbank.mul" "$SERVER/regions.txt" \
	"$SERVER/resregions.txt" "$SERVER/server.txt"; do
	[ ! -f "$f" ] || set -- "$@" "$f"
done
if [ -f access.list ] && [ -r access.list ]; then
	set -- "$@" access.list
else
	echo "backup: cannot read the accounts in $OUO_RUNDIR/access.list" >&2
	STATUS=1
	STAMP=no-accounts
fi

STAGE=$(mktemp -d)
NEW=
trap 'rm -rf "$STAGE" ${NEW:+"$NEW"}' EXIT
trap 'exit 1' HUP INT TERM
mkdir -p "$STAGE/files/$SERVER"

# state prints what changes when a file is replaced.
state() {
	stat -L -c '%n %i %s %y' "$@"
}

# fits tells whether the copied index is that of the copied data: the last
# block it lists ends where the data ends, or up to 7 bytes before, as in an
# old .rundir, whose index has a few bytes more, too. An entry is the block's
# offset, its length and a third number. An empty block has the offset -1. A
# world without any block is none.
fits() {
	size=$(stat -c %s "$STAGE/files/$SERVER/dynamic0.mul")
	od -An -v -w12 -tu4 --endian=little \
		"$STAGE/files/$SERVER/dynidx0.mul" |
		awk -v size="$size" '
			NF == 3 && $1 != 4294967295 && $1 + $2 > end {
				end = $1 + $2
			}
			END { exit !(end > 0 && end <= size && size < end + 8) }'
}

tries=0
while :; do
	before=$(state "$@")
	for f; do
		cp -p "$f" "$STAGE/files/$f"
	done
	if [ "$(state "$@")" = "$before" ] && fits; then
		break
	fi
	tries=$((tries + 1))
	if [ $tries -eq 10 ]; then
		echo "backup: the files in $OUO_RUNDIR/$SERVER are not of one save" >&2
		exit 1
	fi
	sleep 1
done

tar -cf "$STAGE/tar" -C "$STAGE/files" "$@"
LATEST=$(ls -1t "$OUO_BACKUP_DIR"/*.tar.zst 2>/dev/null | head -1)
# cmp ends at the first difference, which zstd calls an error.
if [ -n "$LATEST" ] &&
	zstd -q -dc "$LATEST" 2>/dev/null | cmp -s - "$STAGE/tar"; then
	echo "backup: nothing new since $LATEST, skipping"
	exit $STATUS
fi

# zstd at level 19 gives near-lzma compression at much higher speed.
NEW="$OUO_BACKUP_DIR/.new.tar.zst"
zstd -q -f -19 "$STAGE/tar" -o "$NEW"
zstd -q -dc "$NEW" | cmp - "$STAGE/tar"
sync "$NEW"
mv "$NEW" "$OUO_BACKUP_DIR/$STAMP.tar.zst"
echo "backup: saved $SERVER to $OUO_BACKUP_DIR/$STAMP.tar.zst"

# Retention: four-tier thinning
#
# Walk backups oldest-first. Each backup falls into exactly one tier
# based on its age. Within a tier, we keep only the last backup per
# time bucket (day, week, or month) and remove earlier ones in the
# same bucket.
#
# Tier boundaries (from newest to oldest):
#   < KEEP_HOURS   -> hourly:  keep all
#   < KEEP_DAYS    -> daily:   one per day
#   < KEEP_WEEKS   -> weekly:  one per week (ISO week number)
#   >= KEEP_WEEKS  -> monthly: one per month (kept forever)

HOUR_CUTOFF=$(date -d "-${OUO_BACKUP_KEEP_HOURS} hours" +%Y%m%d%H%M%S 2>/dev/null) || \
	HOUR_CUTOFF=$(date -v-${OUO_BACKUP_KEEP_HOURS}H +%Y%m%d%H%M%S)
DAY_CUTOFF=$(date -d "-${OUO_BACKUP_KEEP_DAYS} days" +%Y%m%d%H%M%S 2>/dev/null) || \
	DAY_CUTOFF=$(date -v-${OUO_BACKUP_KEEP_DAYS}d +%Y%m%d%H%M%S)
WEEK_CUTOFF=$(date -d "-${OUO_BACKUP_KEEP_WEEKS} weeks" +%Y%m%d%H%M%S 2>/dev/null) || \
	WEEK_CUTOFF=$(date -v-${OUO_BACKUP_KEEP_WEEKS}w +%Y%m%d%H%M%S)

PREV_DAY=""
PREV_WEEK=""
PREV_MONTH=""
PREV_DAY_FILE=""
PREV_WEEK_FILE=""
PREV_MONTH_FILE=""

for f in "$OUO_BACKUP_DIR"/[0-9]*.tar.zst; do
	[ -f "$f" ] || continue
	NAME=$(basename "$f" .tar.zst)
	# Somebody has renamed a file with a longer name, to keep it.
	[ ${#NAME} -eq 15 ] || continue
	# YYYYMMDD from YYYYMMDD-HHMMSS
	DAY=$(echo "$NAME" | cut -c1-8)
	MONTH=$(echo "$NAME" | cut -c1-6)
	TS=$(echo "$NAME" | tr -d '-')

	# Hourly tier: keep everything
	if [ "$TS" -ge "$HOUR_CUTOFF" ] 2>/dev/null; then
		continue
	fi

	# Daily tier: one per day
	if [ "$TS" -ge "$DAY_CUTOFF" ] 2>/dev/null; then
		if [ "$DAY" = "$PREV_DAY" ]; then
			rm -f "$PREV_DAY_FILE"
			echo "backup: thinned $PREV_DAY_FILE"
		fi
		PREV_DAY="$DAY"
		PREV_DAY_FILE="$f"
		continue
	fi

	# Weekly tier: one per ISO week
	# Derive YYYYWW from the date portion of the filename
	YEAR=$(echo "$NAME" | cut -c1-4)
	MON=$(echo "$NAME" | cut -c5-6)
	MDAY=$(echo "$NAME" | cut -c7-8)
	WEEK=$(date -d "${YEAR}-${MON}-${MDAY}" +%G%V 2>/dev/null) || \
		WEEK=$(date -j -f "%Y-%m-%d" "${YEAR}-${MON}-${MDAY}" +%G%V 2>/dev/null) || \
		WEEK="$DAY"

	if [ "$TS" -ge "$WEEK_CUTOFF" ] 2>/dev/null; then
		if [ "$WEEK" = "$PREV_WEEK" ]; then
			rm -f "$PREV_WEEK_FILE"
			echo "backup: thinned $PREV_WEEK_FILE"
		fi
		PREV_WEEK="$WEEK"
		PREV_WEEK_FILE="$f"
		continue
	fi

	# Monthly tier: one per month, kept forever
	if [ "$MONTH" = "$PREV_MONTH" ]; then
		rm -f "$PREV_MONTH_FILE"
		echo "backup: thinned $PREV_MONTH_FILE"
	fi
	PREV_MONTH="$MONTH"
	PREV_MONTH_FILE="$f"
done

exit $STATUS
