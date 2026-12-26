#!/bin/sh
# KUAL / Scriptlet launcher for WeRead4Kindle on Kindle Voyage

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
APP_BIN="${SCRIPT_DIR}/weread4kindle"
DATA_DIR="/mnt/us/weread4kindle"
LOG_FILE="${DATA_DIR}/weread4kindle.log"

mkdir -p "${DATA_DIR}/cache"

# Use bundled up-to-date Mozilla CA certificates (Kindle 5.13.x built-in certs are outdated)
BUNDLED_CA="${SCRIPT_DIR}/../data/cacert.pem"
if [ -f "${BUNDLED_CA}" ]; then
    export SSL_CERT_FILE="${BUNDLED_CA}"
    export CURL_CA_BUNDLE="${BUNDLED_CA}"
elif [ -f /etc/ssl/certs/ca-certificates.crt ]; then
    export SSL_CERT_FILE=/etc/ssl/certs/ca-certificates.crt
    export CURL_CA_BUNDLE=/etc/ssl/certs/ca-certificates.crt
fi

# Default to China Standard Time (UTC+8) for musl localtime_r
export TZ="${TZ:-CST-8}"
export WEREAD_DATA_DIR="${DATA_DIR}"

# Always restore Kindle UI on exit (normal or abnormal)
cleanup() {
    rm -f /tmp/weread4kindle
    killall -CONT awesome cvm pillowd kb 2>/dev/null || true
    if command -v xset >/dev/null 2>&1; then
        DISPLAY=:0 xset r on 2>/dev/null || true
    fi
    lipc-set-prop com.lab126.powerd preventScreenSaver 0 2>/dev/null || true
    # Wait briefly for awesome/cvm to wake from SIGCONT, then force X11 & winmgr redraw (no eips -c white wipe!)
    usleep 200000 2>/dev/null || sleep 1
    if command -v xrefresh >/dev/null 2>&1; then
        DISPLAY=:0 xrefresh 2>/dev/null || true
    fi
    lipc-set-prop com.lab126.winmgr refresh 1 2>/dev/null || true
}
trap cleanup EXIT INT TERM

# Prevent Kindle screensaver while reading & stop X11 key repeat (fixes Voyage PagePress double-turn)
lipc-set-prop com.lab126.powerd preventScreenSaver 1 2>/dev/null &
if command -v xset >/dev/null 2>&1; then
    DISPLAY=:0 xset r off 2>/dev/null &
fi

# Enable Kindle Voyage PagePress (WhisperTouch fsr_keypad) hardware sensors via deviced!
lipc-set-prop com.lab126.deviced fsrkeypadEnable 1 2>/dev/null &
lipc-set-prop com.lab126.deviced fsrkeypadPrevEnable 1 2>/dev/null &
lipc-set-prop com.lab126.deviced fsrkeypadNextEnable 1 2>/dev/null &

# Pause Amazon UI (cvm, awesome, pillowd, kb) directly — Kindle 5.13.x uses Upstart, not /etc/init.d/framework!
# Pausing these stops Xorg/awesome from stealing top-bar taps or restoring stale fb0 rects.
killall -STOP cvm awesome pillowd kb 2>/dev/null || true

# Copy binary to /tmp so it executes cleanly even if /mnt/us (FAT32) lacks exec permissions
RUN_BIN="/tmp/weread4kindle"
if [ ! -x "${RUN_BIN}" ] || [ "${APP_BIN}" -nt "${RUN_BIN}" ]; then
    cp -f "${APP_BIN}" "${RUN_BIN}"
    chmod +x "${RUN_BIN}"
fi

# Run native app
"${RUN_BIN}" >> "${LOG_FILE}" 2>&1
exit $?
