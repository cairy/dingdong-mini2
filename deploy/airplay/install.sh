#!/bin/sh
# On-device installer. Extract the release tarball anywhere on the (root) shell, e.g.:
#
#   tar -xzf dingdong-mini2-airplay-airplay2-5.8.2.tar.gz -C /data/opt
#   /data/opt/dingdong-airplay/install.sh
#
set -eu

HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
DEST=/data/opt/shairport
CONF=/data/etc/shairport-sync.conf
RVCONF=/data/etc/ringvol.conf
LIGHTCONF=/data/etc/lighting.conf
HOOK=/data/etc/boot.d/90-airplay.sh

if [ "$(id -u)" != "0" ]; then
    echo "Please run as root (this device normally logs in as root)." >&2
    exit 1
fi

if [ ! -x "$HERE/bin/shairport-sync" ]; then
    echo "Invalid bundle: $HERE/bin/shairport-sync not found" >&2
    exit 1
fi

if [ "$HERE" != "$DEST" ]; then
    rm -rf "$DEST"
    mkdir -p /data/opt
    cp -a "$HERE" "$DEST"
fi

mkdir -p "$DEST/log" "$DEST/run" /data/etc/boot.d
chmod 755 "$DEST/bin/"* "$DEST/lib/"* "$DEST/install.sh" "$DEST/boot.d/"*.sh

if [ ! -f "$CONF" ]; then
    cp "$DEST/etc/shairport-sync.conf" "$CONF"
    chmod 644 "$CONF"
    echo "Installed config: $CONF"
else
    cp "$DEST/etc/shairport-sync.conf" "$CONF.new"
    if ! grep -q "ringvol hook" "$CONF"; then
        cat >> "$CONF" <<'RINGVOL_HOOKS'

// Added by install.sh: ringvol playback state hooks for mute/sleep control.
sessioncontrol =
{
    run_this_before_entering_active_state = "/data/opt/shairport/lib/ld-2.26.so --library-path /data/opt/shairport/lib /data/opt/shairport/bin/ringvol hook playing";
    run_this_after_exiting_active_state = "/data/opt/shairport/lib/ld-2.26.so --library-path /data/opt/shairport/lib /data/opt/shairport/bin/ringvol hook stopped";
    active_state_timeout = 0.0;
    wait_for_completion = "yes";
};
RINGVOL_HOOKS
        echo "Updated $CONF with ringvol sessioncontrol hooks"
    else
        echo "Kept existing $CONF (new sample saved as $CONF.new)"
    fi
fi

if [ ! -f "$RVCONF" ]; then
    cp "$DEST/etc/ringvol.conf" "$RVCONF"
    chmod 644 "$RVCONF"
    echo "Installed config: $RVCONF"
else
    cp "$DEST/etc/ringvol.conf" "$RVCONF.new"
    echo "Kept existing $RVCONF (new sample saved as $RVCONF.new)"
fi

if [ ! -f "$LIGHTCONF" ]; then
    cp "$DEST/etc/lighting.conf" "$LIGHTCONF"
    chmod 644 "$LIGHTCONF"
    echo "Installed config: $LIGHTCONF"
else
    cp "$DEST/etc/lighting.conf" "$LIGHTCONF.new"
    echo "Kept existing $LIGHTCONF (new sample saved as $LIGHTCONF.new)"
fi
chmod 644 "$DEST/share/web/index.html" 2>/dev/null || true

for f in "$DEST/boot.d/"*.sh; do
    base=$(basename "$f")
    cp "$f" "/data/etc/boot.d/$base"
    chmod 755 "/data/etc/boot.d/$base"
done
sync

echo "Installed to $DEST"
echo "Start now:   sh $HOOK"
echo "Logs:        tail -f $DEST/log/shairport-sync.log"
if [ -x "$DEST/bin/nqptp" ]; then
    echo "NQPTP log:   tail -f $DEST/log/nqptp.log"
fi
echo "Web settings: http://<device-ip>/  (log: tail -f $DEST/log/webctl.log)"
