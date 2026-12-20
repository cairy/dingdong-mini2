#!/bin/sh
# Sync the system clock on boot. The device has no RTC/NTP and otherwise
# comes up stuck in 2018, which breaks log timestamps and future TLS use.
# Boot hooks run serially -> bounded wait (normally < 1s, worst ~25s).
# NTP (UDP 123) can hang on this network; try the HTTP Date header first
# (works whenever TCP/HTTP works, even with the clock years behind), with a
# bounded NTP fallback. Never overwrite the clock with a hardcoded date.

T_START=$(date +%s 2>/dev/null || echo 0)

set_utc_from_http_date() {
    # Expected: "Fri, 18 Dec 2026 11:14:55 GMT"
    d="$1"
    day=$(echo "$d" | cut -d' ' -f2 | tr -d ',')
    mon=$(echo "$d" | cut -d' ' -f3)
    year=$(echo "$d" | cut -d' ' -f4)
    tm=$(echo "$d" | cut -d' ' -f5 | cut -d'.' -f1)
    case "$mon" in
        Jan) mm=01 ;; Feb) mm=02 ;; Mar) mm=03 ;; Apr) mm=04 ;;
        May) mm=05 ;; Jun) mm=06 ;; Jul) mm=07 ;; Aug) mm=08 ;;
        Sep) mm=09 ;; Oct) mm=10 ;; Nov) mm=11 ;; Dec) mm=12 ;;
        *) return 1 ;;
    esac
    case "$day" in [0-9]|[0-9][0-9]) ;; *) return 1 ;; esac
    case "$year" in [0-9][0-9][0-9][0-9]) ;; *) return 1 ;; esac
    case "$tm" in [0-9][0-9]:[0-9][0-9]:[0-9][0-9]) ;; *) return 1 ;; esac
    [ "$year" -ge 2024 ] || return 1
    date -u -s "$year-$mm-$day $tm" >/dev/null 2>&1
}

http_sync() {
    for url in \
        "http://connect.rom.miui.com/generate_204" \
        "http://www.baidu.com/" \
        "http://captive.apple.com/"; do
        hdr=$(curl -sI -m 3 "$url" 2>/dev/null | tr -d '\r' | grep -i '^date:' | head -n 1)
        [ -n "$hdr" ] || continue
        d=$(echo "$hdr" | sed 's/^[Dd]ate:[[:space:]]*//')
        if set_utc_from_http_date "$d"; then
            echo "time sync OK (http): $(date)"
            return 0
        fi
    done
    return 1
}

ntp_sync() {
    ntpd -q -n -p ntp.aliyun.com -p pool.ntp.org >/dev/null 2>&1 &
    np=$!
    n=0
    while kill -0 "$np" 2>/dev/null && [ "$n" -lt 5 ]; do
        sleep 1
        n=$((n + 1))
    done
    kill "$np" 2>/dev/null
    killall ntpd 2>/dev/null
    now=$(date +%s 2>/dev/null || echo 0)
    diff=$((now - T_START))
    [ "$diff" -gt 60 ] || [ "$diff" -lt -60 ]
}

for round in 1 2 3; do
    http_sync && exit 0
    [ "$round" = 2 ] && ntp_sync && { echo "time sync OK (ntp): $(date)"; exit 0; }
    sleep 1
done

echo "time sync FAILED, keeping date: $(date)"
exit 0
