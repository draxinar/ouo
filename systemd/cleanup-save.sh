#!/bin/bash
# cleanup-save.sh: the part of cleanup-chars.sh that changes a save
#
# Usage: cleanup-save.sh LIMIT [N[,N...]], for world.sh
#
# Removes characters from the world in old/, beyond LIMIT for each account, and
# all of the accounts N, which are gone. The rest goes to new/. dynconv and
# dynstrip of ../uotools lie beside this script.
set -euo pipefail

LIMIT=$1
GONE=${2-}

if [ -n "$(tail -c 1 old/access.list)" ]; then
	echo "The last line of access.list is cut short" >&2
	exit 1
fi

./dynconv -d old/dynidx0.mul old/dynamic0.mul decoded.txt

# dynstrip takes each line for an account, and removes the characters of all
# others. Give it an empty line for a remark, and a line for each account that
# has characters and none, unless its number is in GONE. A remark may hold any
# byte.
rm -f missing
LC_ALL=C awk -v gone="$GONE" '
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
				print a > "missing"
				printf "missing %016d:%064d %s 0 0\n", 0, 0, a
			}
	}' pass=1 decoded.txt pass=2 old/access.list >access.list
if [ -e missing ]; then
	NUMBERS=$(sort -n missing | paste -sd, -)
	echo "Accounts with characters and no line in access.list: $NUMBERS"
	echo "They keep up to $LIMIT characters each." \
		"To see or remove these, add -g $NUMBERS"
fi

./dynstrip -v -c access.list -m "$LIMIT" decoded.txt >culled.txt
./dynconv -e culled.txt new/dynidx0.mul new/dynamic0.mul
cp old/{regions,resregions}.txt new/
if [ -e old/resbank.mul ]; then cp old/resbank.mul new/; fi
