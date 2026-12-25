#!/usr/bin/env bash
set -euo pipefail

LOCAL_DIR="dist/weread4kindle"
if [ ! -f "${LOCAL_DIR}/bin/weread4kindle" ]; then
    echo "Error: ${LOCAL_DIR}/bin/weread4kindle not found. Run 'make package' first."
    exit 1
fi

# Mode 1: USB Mass Storage (macOS /Volumes/Kindle)
if [ "${DEPLOY_MODE:-auto}" != "ssh" ] && [ -d "/Volumes/Kindle" ]; then
    echo "Detected Kindle USB drive at /Volumes/Kindle — deploying via USB..."
    export COPYFILE_DISABLE=1
    mkdir -p /Volumes/Kindle/extensions/weread4kindle/bin /Volumes/Kindle/extensions/weread4kindle/data
    mkdir -p /Volumes/Kindle/weread4kindle/cache
    cp -X "${LOCAL_DIR}/config.xml" "${LOCAL_DIR}/menu.json" /Volumes/Kindle/extensions/weread4kindle/
    if [ -f "${LOCAL_DIR}/icon.png" ]; then
        cp -X "${LOCAL_DIR}/icon.png" /Volumes/Kindle/extensions/weread4kindle/icon.png
    fi
    cp -X "${LOCAL_DIR}/bin/start.sh" "${LOCAL_DIR}/bin/weread4kindle" /Volumes/Kindle/extensions/weread4kindle/bin/
    if [ -f "${LOCAL_DIR}/data/dict_pinyin.dat" ]; then
        cp -X "${LOCAL_DIR}/data/dict_pinyin.dat" /Volumes/Kindle/extensions/weread4kindle/data/dict_pinyin.dat
    fi
    if [ -f "${LOCAL_DIR}/data/cacert.pem" ]; then
        cp -X "${LOCAL_DIR}/data/cacert.pem" /Volumes/Kindle/extensions/weread4kindle/data/cacert.pem
    fi
    # Remove old English-named launcher if present
    rm -rf /Volumes/Kindle/documents/WeRead4Kindle.sh /Volumes/Kindle/documents/WeRead4Kindle.sh.sdr
    cat > /Volumes/Kindle/documents/微信读书.sh <<'EOF'
#!/bin/sh
# Name: 微信读书
# Author: WeRead
# Icon: /mnt/us/extensions/weread4kindle/icon.png
# DontUseFBInk
exec sh /mnt/us/extensions/weread4kindle/bin/start.sh
EOF
    if [ -f "data/config.json" ] && [ ! -f "/Volumes/Kindle/weread4kindle/config.json" ]; then
        cp -X data/config.json /Volumes/Kindle/weread4kindle/config.json
        echo "Copied data/config.json (with cookie_override) to Kindle."
    fi
    sync
    echo "USB deploy complete! Eject Kindle safely, then tap '微信读书' directly in your Kindle Library (or KUAL)."
    exit 0
fi

# Mode 2: SSH / USBNetwork (default 192.168.15.244; override via KINDLE_HOST=<wifi-ip>)
KINDLE_HOST="${KINDLE_HOST:-192.168.15.244}"
KINDLE_USER="${KINDLE_USER:-root}"
REMOTE_DIR="/mnt/us/extensions/weread4kindle"

echo "Deploying WeRead4Kindle via SSH to ${KINDLE_USER}@${KINDLE_HOST}:${REMOTE_DIR} ..."
ssh "${KINDLE_USER}@${KINDLE_HOST}" "mkdir -p ${REMOTE_DIR}/bin /mnt/us/weread4kindle/cache"
scp -r "${LOCAL_DIR}/config.xml" "${LOCAL_DIR}/menu.json" "${KINDLE_USER}@${KINDLE_HOST}:${REMOTE_DIR}/"
scp "${LOCAL_DIR}/bin/start.sh" "${LOCAL_DIR}/bin/weread4kindle" "${KINDLE_USER}@${KINDLE_HOST}:${REMOTE_DIR}/bin/"
ssh "${KINDLE_USER}@${KINDLE_HOST}" "chmod +x ${REMOTE_DIR}/bin/start.sh ${REMOTE_DIR}/bin/weread4kindle"
if [ -f "data/config.json" ]; then
    scp data/config.json "${KINDLE_USER}@${KINDLE_HOST}:/mnt/us/weread4kindle/config.json"
fi

echo "Deploy complete! Open KUAL on your Kindle Voyage and select 'WeRead (微信读书) -> 启动微信读书'."
