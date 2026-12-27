#!/bin/sh
# Start the AirPlay receiver (and NQPTP for AirPlay 2) on boot.
# Installed to /data/etc/boot.d/90-airplay.sh and run by custom-boot.sh as root.

# Keep the background watchdog alive if the launching shell exits (e.g. an
# adb shell running install.sh closes). Services override HUP as needed.
trap '' HUP
umask 022

BASE=/data/opt/shairport
CONF=/data/etc/shairport-sync.conf
LOGDIR="$BASE/log"
RUNDIR="$BASE/run"
LOADER="$BASE/lib/ld-2.26.so"

rotate_log() {
    f=$1
    [ -f "$f" ] || return 0
    size=$(wc -c < "$f" 2>/dev/null || echo 0)
    [ "$size" -gt 524288 ] 2>/dev/null || return 0
    tail -n 200 "$f" > "$f.tmp" 2>/dev/null && cat "$f.tmp" > "$f"
    rm -f "$f.tmp"
}

rotate_logs() {
    rotate_log "$LOGDIR/shairport-sync.log"
    rotate_log "$LOGDIR/nqptp.log"
    rotate_log "$LOGDIR/ringvol.log"
    rotate_log "$LOGDIR/webctl.log"
    rotate_log "$LOGDIR/time-sync.log"
}

# AirPlay is not playing when a fresh shairport-sync starts or after it is
# stopped; clear any leftover state from before a reboot/crash so ringvol
# does not keep the "only when playing" light on.
reset_playback_state() {
    printf 'stopped\n' > "$RUNDIR/playback.state.tmp" 2>/dev/null &&
        mv "$RUNDIR/playback.state.tmp" "$RUNDIR/playback.state" 2>/dev/null || true
}

[ -x "$BASE/bin/shairport-sync" ] || exit 0
mkdir -p "$LOGDIR" "$RUNDIR"

# Turn off the top LED ring. The kernel LED driver leaves it lit on boot;
# this 48-byte "CloseLight" command is what the stock daemon wrote to the
# /dev/leds_control misc device (opcode 0x23 = 35, 0x01, 0x01, then zeros).
# Only run on normal boot: "stop"/"start" are invoked by ringvol and must
# not clear the sleep/mute indicator LED.
close_led_ring() {
    if [ -c /dev/leds_control ]; then
        LEDCMD="$RUNDIR/ledoff-cmd.bin"
        { printf '\043\001\001'; dd if=/dev/zero bs=45 count=1 2>/dev/null; } > "$LEDCMD"
        cat "$LEDCMD" > /dev/leds_control 2>/dev/null || true
        rm -f "$LEDCMD"
    fi
}

if [ ! -f "$CONF" ]; then
    echo "$(date) missing $CONF, not starting" >> "$LOGDIR/boot.log"
    exit 0
fi

# Enable the internal codec -> speaker amp path. This is the verified
# sequence for this board (same as the stock daemon's "Init Codec" plus the
# accdet speaker-mode switch). Without it the DL1 playback DAI has no backend
# and ALSA returns EINVAL on hw params, or the external amp stays muted.
if [ -e /dev/snd/pcmC0D0p ] || [ -e /dev/snd/ ]; then
    for i in 1 2 3 4 5 6 7 8 9 10; do
        [ -e /dev/snd/pcmC0D0p ] && break
        sleep 1
    done
fi
if command -v amixer >/dev/null 2>&1; then
    amixer -c 0 cset name='O03 I05 Switch' 1 >/dev/null 2>&1 || true
    amixer -c 0 cset name='O04 I06 Switch' 1 >/dev/null 2>&1 || true
    amixer -c 0 cset name='INT ADDA O03_O04 Switch' 1 >/dev/null 2>&1 || true
    amixer -c 0 cset name='HPOUT Mux' AUDIO_AMP >/dev/null 2>&1 || true
    amixer -c 0 cset name='HP Ext Amp Switch' 1 >/dev/null 2>&1 || true
    amixer -c 0 cset name='O05 I05 Switch' 1 >/dev/null 2>&1 || true
    amixer -c 0 cset name='O06 I06 Switch' 1 >/dev/null 2>&1 || true
    amixer -c 0 cset name='Codec_DL_Switch' 1 >/dev/null 2>&1 || true
    amixer -c 0 cset name='Master Volume' 100 >/dev/null 2>&1 || true
    amixer -c 0 cset name='Master Switch' 1 >/dev/null 2>&1 || true
    # DAC Master Volume (numid 15) is a dead TAS5751 control on this board
    # (chip absent): changing it does not alter the measured output level.
fi
# Speaker amp starts muted: shairport-sync switches it on only while a stream
# is actually playing (DINGDONG_AMP_SEQ in audio_alsa.c) so the codec's DAPM
# power-up/down transient is never amplified into a "pop".
if [ -w /sys/class/accdet/accdet/switch_attrs/switch_control ]; then
    echo 0 > /sys/class/accdet/accdet/switch_attrs/switch_control 2>/dev/null || true
fi
if command -v amixer >/dev/null 2>&1; then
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

watchdog_running() {
    pidf="$RUNDIR/watchdog.pid"
    [ -f "$pidf" ] || return 1
    pid=$(cat "$pidf" 2>/dev/null)
    [ -n "$pid" ] || return 1
    kill -0 "$pid" 2>/dev/null || return 1
    cmdline=$(tr '\0' ' ' <"/proc/$pid/cmdline" 2>/dev/null)
    case "$cmdline" in
        *"watchdog"*) return 0 ;;
    esac
    return 1
}

start_services() {
    # While sleeping, only keep ringvol (moon key/wake) and webctl alive;
    # AirPlay and NQPTP stay stopped.
    if [ ! -f "$RUNDIR/sleeping" ]; then
        if [ -x "$BASE/bin/nqptp" ]; then
            if ! is_running nqptp; then
                run_bundled "$BASE/bin/nqptp" </dev/null >>"$LOGDIR/nqptp.log" 2>&1 &
                echo $! > "$RUNDIR/nqptp.pid"
                sleep 1
            fi
        fi
        if ! is_running shairport-sync; then
            reset_playback_state
            run_bundled "$BASE/bin/shairport-sync" -c "$CONF" </dev/null >>"$LOGDIR/shairport-sync.log" 2>&1 &
            echo $! > "$RUNDIR/shairport-sync.pid"
        fi
    fi
    if [ -x "$BASE/bin/ringvol" ]; then
        if ! is_running ringvol; then
            run_bundled "$BASE/bin/ringvol" </dev/null >>"$LOGDIR/ringvol.log" 2>&1 &
            echo $! > "$RUNDIR/ringvol.pid"
        fi
    fi
    # Settings page stays reachable while sleeping too.
    if [ -x "$BASE/bin/webctl" ]; then
        if ! is_running webctl; then
            run_bundled "$BASE/bin/webctl" </dev/null >>"$LOGDIR/webctl.log" 2>&1 &
            echo $! > "$RUNDIR/webctl.pid"
        fi
    fi
}

stop_services() {
    for name in shairport-sync nqptp; do
        if is_running "$name"; then
            kill "$(cat "$RUNDIR/$name.pid" 2>/dev/null)" 2>/dev/null || true
        fi
    done
    sleep 1
    for name in shairport-sync nqptp; do
        if is_running "$name"; then
            kill -9 "$(cat "$RUNDIR/$name.pid" 2>/dev/null)" 2>/dev/null || true
        fi
        rm -f "$RUNDIR/$name.pid"
    done
    reset_playback_state
}

# Only fall back to the bundled ALSA data if the rootfs has no ALSA config.
if [ ! -f /usr/share/alsa/alsa.conf ] && [ -f "$BASE/share/alsa/alsa.conf" ]; then
    export ALSA_CONFIG_PATH="$BASE/share/alsa/alsa.conf"
fi

# 2.4 GHz Wi-Fi power saving can interrupt AirPlay timing; turn it off.
if command -v iw >/dev/null 2>&1; then
    iw dev wlan0 set power_save off 2>/dev/null || true
fi

case "$1" in
    stop)
        # ringvol calls this when entering sleep (the "sleeping" flag is
        # already present, so the watchdog will not restart AirPlay).
        stop_services
        exit 0
        ;;
    start)
        # ringvol calls this to wake from sleep.
        rm -f "$RUNDIR/sleeping"
        rotate_logs
        start_services
        if ! watchdog_running; then
            /bin/sh "$0" watchdog </dev/null >/dev/null 2>&1 &
        fi
        exit 0
        ;;
esac

if [ "$1" = "watchdog" ]; then
    echo $$ > "$RUNDIR/watchdog.pid"
    tick=0
    while :; do
        sleep 30
        rotate_logs
        tick=$((tick + 1))
        # No RTC: re-sync the clock every 6 hours (720 * 30 s) so crystal
        # drift does not skew logs or the night auto-off window over months.
        if [ $((tick % 720)) -eq 0 ] && [ -x /data/etc/boot.d/10-time-sync.sh ]; then
            /bin/sh /data/etc/boot.d/10-time-sync.sh >> "$LOGDIR/time-sync.log" 2>&1
        fi
        [ -x "$BASE/bin/shairport-sync" ] || continue
        [ -f "$CONF" ] || continue
        start_services
    done
fi

# Normal boot / manual start: always come up awake.
rm -f "$RUNDIR/sleeping"
close_led_ring
rotate_logs
start_services

if ! watchdog_running; then
    /bin/sh "$0" watchdog </dev/null >/dev/null 2>&1 &
fi

exit 0
