#!/bin/sh
# Start the AirPlay receiver (and NQPTP for AirPlay 2) on boot.
# Installed to /data/etc/boot.d/90-airplay.sh and run by custom-boot.sh as root.

BASE=/data/opt/shairport
CONF=/data/etc/shairport-sync.conf
LOGDIR="$BASE/log"
RUNDIR="$BASE/run"
LOADER="$BASE/lib/ld-2.26.so"

[ -x "$BASE/bin/shairport-sync" ] || exit 0
mkdir -p "$LOGDIR" "$RUNDIR"

# Turn off the top LED ring. The kernel LED driver leaves it lit on boot;
# this 48-byte "CloseLight" command is what the stock daemon wrote to the
# /dev/leds_control misc device (opcode 0x23 = 35, 0x01, 0x01, then zeros).
if [ -c /dev/leds_control ]; then
    LEDCMD="$RUNDIR/ledoff-cmd.bin"
    { printf '\043\001\001'; dd if=/dev/zero bs=45 count=1 2>/dev/null; } > "$LEDCMD"
    cat "$LEDCMD" > /dev/leds_control 2>/dev/null || true
    rm -f "$LEDCMD"
fi

if [ ! -f "$CONF" ]; then
    echo "$(date) missing $CONF, not starting" >> "$LOGDIR/boot.log"
    exit 0
fi

# Enable the internal codec -> speaker amp path. These are the same mixer
# settings the stock daemon applies in "Init Codec". Without them the DL1
# playback DAI has no backend and ALSA returns EINVAL on hw params.
if command -v amixer >/dev/null 2>&1; then
    amixer -c 0 cset name='O03 I05 Switch' 1 >/dev/null 2>&1 || true
    amixer -c 0 cset name='O04 I06 Switch' 1 >/dev/null 2>&1 || true
    amixer -c 0 cset name='INT ADDA O03_O04 Switch' 1 >/dev/null 2>&1 || true
    amixer -c 0 cset name='HPOUT Mux' AUDIO_AMP >/dev/null 2>&1 || true
    amixer -c 0 cset name='HP Ext Amp Switch' 1 >/dev/null 2>&1 || true
    amixer -c 0 cset name='O05 I05 Switch' 1 >/dev/null 2>&1 || true
    amixer -c 0 cset name='O06 I06 Switch' 1 >/dev/null 2>&1 || true
    amixer -c 0 cset name='Audio Amp Playback Volume' 2 >/dev/null 2>&1 || true
fi

# The device rootfs has glibc 2.24, while the bundle is built against the
# SDK's glibc 2.26. Run through the bundled loader/library path so the host
# glibc is never touched.
run_bundled() {
    if [ -x "$LOADER" ]; then
        exec "$LOADER" --library-path "$BASE/lib" "$@"
    else
        LD_LIBRARY_PATH="$BASE/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" exec "$@"
    fi
}

is_running() {
    name=$1
    pidf="$RUNDIR/$name.pid"
    [ -f "$pidf" ] || return 1
    pid=$(cat "$pidf" 2>/dev/null)
    [ -n "$pid" ] || return 1
    kill -0 "$pid" 2>/dev/null || return 1
    cmdline=$(tr '\0' ' ' <"/proc/$pid/cmdline" 2>/dev/null)
    case "$cmdline" in
        *"$BASE/bin/$name"*) return 0 ;;
    esac
    return 1
}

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
    if ! is_running nqptp; then
        run_bundled "$BASE/bin/nqptp" </dev/null >>"$LOGDIR/nqptp.log" 2>&1 &
        echo $! > "$RUNDIR/nqptp.pid"
        sleep 1
    fi
fi

if ! is_running shairport-sync; then
    run_bundled "$BASE/bin/shairport-sync" -c "$CONF" </dev/null >>"$LOGDIR/shairport-sync.log" 2>&1 &
    echo $! > "$RUNDIR/shairport-sync.pid"
fi

exit 0
