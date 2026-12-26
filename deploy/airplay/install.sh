#!/bin/sh
# On-device installer. Extract the release tarball anywhere on the (root) shell, e.g.:
#
#   tar -xzf dingdong-mini2-airplay-airplay2-5.8.2.tar.gz -C /data/opt
#   /data/opt/dingdong-airplay/install.sh
#
set -eu
umask 022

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

# Preserve the software volume level across the upgrade (run/ is recreated).
VOLSAVE=""
if [ -f "$DEST/run/volume.level" ]; then
    VOLSAVE=$(cat "$DEST/run/volume.level" 2>/dev/null || true)
fi

# Stop running services first: the old binaries live under $DEST, which is
# about to be removed, and keeping them alive would leave the old version
# running (and the watchdog would restart them mid-copy). The watchdog goes
# first so it cannot respawn anything while installing.
stop_pidfile() {
    pidf="$1"
    [ -f "$pidf" ] || return 0
    pid=$(cat "$pidf" 2>/dev/null)
    if [ -n "$pid" ]; then
        kill "$pid" 2>/dev/null || true
        n=0
        while kill -0 "$pid" 2>/dev/null && [ "$n" -lt 3 ]; do
            sleep 1
            n=$((n + 1))
        done
        kill -9 "$pid" 2>/dev/null || true
    fi
    rm -f "$pidf"
}
if [ -d "$DEST/run" ]; then
    for name in watchdog webctl ringvol shairport-sync nqptp; do
        stop_pidfile "$DEST/run/$name.pid"
    done
    rm -f "$DEST/run/ringvol.sock"
fi

if [ "$HERE" != "$DEST" ]; then
    rm -rf "$DEST"
    mkdir -p /data/opt
    cp -a "$HERE" "$DEST"
fi

mkdir -p "$DEST/log" "$DEST/run" /data/etc/boot.d
case "$VOLSAVE" in
    ''|*[!0-9]*) ;;
    *) echo "$VOLSAVE" > "$DEST/run/volume.level"; chmod 644 "$DEST/run/volume.level" ;;
esac
chmod 755 "$DEST/bin/"* "$DEST/lib/"* "$DEST/install.sh" "$DEST/boot.d/"*.sh

# Samples are available under $DEST/etc; drop stale .new copies left by
# older installers.
rm -f "$CONF.new" "$RVCONF.new" "$LIGHTCONF.new"

if [ ! -f "$CONF" ]; then
    cp "$DEST/etc/shairport-sync.conf" "$CONF"
    chmod 644 "$CONF"
    echo "Installed config: $CONF"
else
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
        echo "Kept existing $CONF"
    fi
fi

if [ ! -f "$RVCONF" ]; then
    cp "$DEST/etc/ringvol.conf" "$RVCONF"
    chmod 644 "$RVCONF"
    echo "Installed config: $RVCONF"
else
    echo "Kept existing $RVCONF"
fi

if [ ! -f "$LIGHTCONF" ]; then
    cp "$DEST/etc/lighting.conf" "$LIGHTCONF"
    chmod 644 "$LIGHTCONF"
    echo "Installed config: $LIGHTCONF"
else
    echo "Kept existing $LIGHTCONF"
fi
chmod 644 "$DEST/share/web/index.html" 2>/dev/null || true

for f in "$DEST/boot.d/"*.sh; do
    base=$(basename "$f")
    cp "$f" "/data/etc/boot.d/$base"
    chmod 755 "/data/etc/boot.d/$base"
done
sync

# Bring the new binaries up immediately (normal boot branch: clears the
# sleeping flag, initialises the codec, starts watchdogs and services).
if [ -x "$HOOK" ]; then
    /bin/sh "$HOOK" || true
fi

echo "Installed to $DEST"
echo "Services restarted: sh $HOOK (log: $DEST/log/)"
echo "Logs:        tail -f $DEST/log/shairport-sync.log"
if [ -x "$DEST/bin/nqptp" ]; then
    echo "NQPTP log:   tail -f $DEST/log/nqptp.log"
fi
echo "Web settings: http://<device-ip>/  (log: tail -f $DEST/log/webctl.log)"
