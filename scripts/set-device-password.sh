#!/usr/bin/env bash
# Change the root password on the DingDong mini2 over USB ADB.
#
# The device rootfs is mounted read-only and only /etc/shadow is bind-mounted
# from /data, so the stock `passwd` command fails in PAM with
# "Authentication token manipulation error" (PAM tries to create a temp file in
# the read-only /etc directory).  This script hashes the new password on the
# PC (SHA-512 crypt) and rewrites only the root entry of /etc/shadow.
set -euo pipefail

export MSYS_NO_PATHCONV=1  # keep adb remote paths like /data/root/... literal

ROOT="$(cd "$(dirname "$0")/.." && pwd)"
ADB="${ADB:-$ROOT/vendor/platform-tools/adb.exe}"
SERIAL="${SERIAL:-DDMINI2-000000}"

command -v openssl >/dev/null 2>&1 || { echo "openssl not found" >&2; exit 1; }
[ -x "$ADB" ] || { echo "adb not found at $ADB" >&2; exit 1; }
"$ADB" -s "$SERIAL" get-state 2>/dev/null | grep -q '^device$' || {
    echo "device $SERIAL not connected via adb" >&2
    exit 1
}

read -r -s -p "New root password: " pw1; echo
read -r -s -p "Retype new root password: " pw2; echo
[ "$pw1" = "$pw2" ] || { echo "passwords do not match" >&2; exit 1; }
[ "${#pw1}" -ge 8 ] || { echo "password too short (use at least 8 characters)" >&2; exit 1; }

salt="$(openssl rand -hex 8)"
hash="$(printf '%s' "$pw1" | openssl passwd -6 -salt "$salt" -stdin)"
case "$hash" in
    '$6$'*) ;;
    *) echo "failed to generate SHA-512 hash" >&2; exit 1 ;;
esac

tmp_host="$(mktemp)"
trap 'rm -f "$tmp_host"' EXIT

cat >"$tmp_host" <<EOF
#!/bin/sh
HASH='$hash'
TMP=/data/root/.shadow.new.\$\$
trap 'rm -f "\$TMP" "\$0"' EXIT
cp -p /etc/shadow /data/root/shadow.backup || exit 1
awk -v h="\$HASH" 'BEGIN { FS=OFS=":" } \$1 == "root" && !done { \$2 = h; done = 1 } { print }' /etc/shadow > "\$TMP" || exit 1
chown root:root "\$TMP" || exit 1
chmod 400 "\$TMP" || exit 1
grep -F -q "root:\$HASH:" "\$TMP" || { echo "shadow verification failed" >&2; exit 1; }
[ "\$(wc -l < "\$TMP")" -eq "\$(wc -l < /etc/shadow)" ] || { echo "shadow line count changed" >&2; exit 1; }
cat "\$TMP" > /etc/shadow || exit 1
echo "root password updated"
EOF

tmp_win="$(cygpath -m "$tmp_host")"
"$ADB" -s "$SERIAL" push "$tmp_win" /data/root/.dd-setpw.sh >/dev/null
"$ADB" -s "$SERIAL" shell 'chmod 700 /data/root/.dd-setpw.sh && sh /data/root/.dd-setpw.sh'
