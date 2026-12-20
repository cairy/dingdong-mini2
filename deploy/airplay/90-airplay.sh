#!/bin/sh
# Start the AirPlay receiver (and NQPTP for AirPlay 2) on boot.
# Installed to /data/etc/boot.d/90-airplay.sh and run by custom-boot.sh as root.

BASE=/data/opt/shairport
CONF=/data/etc/shairport-sync.conf
LOGDIR="$BASE/log"
RUNDIR="$BASE/run"

[ -x "$BASE/bin/shairport-sync" ] || exit 0
mkdir -p "$LOGDIR" "$RUNDIR"

if [ ! -f "$CONF" ]; then
    echo "$(date) missing $CONF, not starting" >> "$LOGDIR/boot.log"
    exit 0
fi

export LD_LIBRARY_PATH="$BASE/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"

# Only fall back to the bundled ALSA data if the rootfs has no ALSA config.
if [ ! -f /usr/share/alsa/alsa.conf ] && [ -f "$BASE/share/alsa/alsa.conf" ]; then
    export ALSA_CONFIG_PATH="$BASE/share/alsa/alsa.conf"
fi

# 2.4 GHz Wi-Fi power saving can interrupt AirPlay timing; turn it off.
if command -v iw >/dev/null 2>&1; then
    iw dev wlan0 set power_save off 2>/dev/null || true
fi

# NQPTP must be running before Shairport Sync in AirPlay 2 mode.
if [ -x "$BASE/bin/nqptp" ]; then
    if ! pidof nqptp >/dev/null 2>&1; then
        "$BASE/bin/nqptp" </dev/null >>"$LOGDIR/nqptp.log" 2>&1 &
        echo $! > "$RUNDIR/nqptp.pid"
        sleep 1
    fi
fi

if ! pidof shairport-sync >/dev/null 2>&1; then
    "$BASE/bin/shairport-sync" -c "$CONF" </dev/null >>"$LOGDIR/shairport-sync.log" 2>&1 &
    echo $! > "$RUNDIR/shairport-sync.pid"
fi

exit 0
