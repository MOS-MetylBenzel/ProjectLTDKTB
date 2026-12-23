#!/usr/bin/env bash
set -u

MOD_FILE="${1:-./sbpipe.ko}"
MOD_NAME="$(basename "$MOD_FILE" .ko)"
STRESS_SEC="${2:-60}"
FAIL=0

echo "=== Platform Info ==="
echo "Kernel: $(uname -r)"
echo "CPUs:   $(nproc)"
echo "Module: $MOD_FILE"
echo "Stress: ${STRESS_SEC}s"
echo "====================="

if [ "$(nproc)" -lt 2 ]; then
    echo "[WARN] nproc < 2; assignment requires multi-CPU testing!"
fi

DMESG_START=$(sudo dmesg | wc -l)

# Unload if already loaded
sudo rmmod "$MOD_NAME" 2>/dev/null || true

echo "[INFO] Loading $MOD_FILE..."
if ! sudo insmod "$MOD_FILE"; then
    echo "[FAIL] insmod failed"
    exit 1
fi
sleep 0.5

if [ ! -e /dev/sbpipe0 ] || [ ! -e /dev/sbpipe1 ]; then
    echo "[FAIL] /dev/sbpipe0 or /dev/sbpipe1 missing"
    sudo rmmod "$MOD_NAME" 2>/dev/null || true
    exit 1
fi

sudo chmod 666 /dev/sbpipe0 /dev/sbpipe1

# TC12a: rmmod must fail while device is open
exec 3</dev/sbpipe0
if sudo rmmod "$MOD_NAME" 2>/dev/null; then
    echo "[FAIL] TC12: rmmod succeeded while /dev/sbpipe0 was open"
    FAIL=1
    sudo insmod "$MOD_FILE"
    sudo chmod 666 /dev/sbpipe0 /dev/sbpipe1
else
    echo "[PASS] TC12a: rmmod refused while device is open"
fi
exec 3<&-

# Run TC01..TC11, TC13
if ! timeout 90 ./test_sbpipe "$STRESS_SEC"; then
    FAIL=1
fi

# TC12b: rmmod must succeed and remove /dev nodes after close
if sudo rmmod "$MOD_NAME"; then
    if [ ! -e /dev/sbpipe0 ] && [ ! -e /dev/sbpipe1 ]; then
        echo "[PASS] TC12b: rmmod succeeded and removed /dev/sbpipe0, /dev/sbpipe1"
    else
        echo "[FAIL] TC12b: /dev nodes remained after rmmod"
        FAIL=1
    fi
else
    echo "[FAIL] TC12b: rmmod failed after all files closed"
    FAIL=1
fi

# TC14: check new dmesg lines for Oops/BUG/WARNING
NEW_DMESG=$(sudo dmesg | tail -n +"$((DMESG_START + 1))")
echo "=== New dmesg lines ==="
echo "$NEW_DMESG"
echo "======================="

if echo "$NEW_DMESG" | grep -Eqi "oops|BUG:|WARNING:|sleeping function called from invalid context|Call Trace:"; then
    echo "[FAIL] TC14: kernel error/warning found in dmesg"
    FAIL=1
else
    echo "[PASS] TC14: dmesg clean (no Oops/BUG/WARNING)"
fi

exit "$FAIL"
