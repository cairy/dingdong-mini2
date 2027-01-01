#!/bin/sh
# Apply the stock i2c_tipa TAS5731M init table (new speaker variant) to 0x1b on i2c-0
TABLE=/usr/share/a1/tipa-new.txt
n=0
fail=0
while read -r line; do
	[ -n "$line" ] || continue
	set -- $line
	if ! i2ctransfer -y 0 w$#@0x1b "$@" >/dev/null 2>&1; then
		echo "pa-init: write $n failed: $line"
		fail=1
	fi
	n=$((n + 1))
done < "$TABLE"
echo "pa-init: $n writes, fail=$fail"
