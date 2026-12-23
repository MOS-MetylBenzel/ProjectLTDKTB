#!/usr/bin/env bash
set -u

MOD_FILE="${1:-./sbpipe.ko}"
MOD_NAME="$(basename "$MOD_FILE" .ko)"
STRESS_SEC="${2:-60}"
TIMEOUT_SEC="${3:-$((STRESS_SEC + 30))}"
FAIL=0

echo "=== Platform Info ==="
echo "Kernel: $(uname -r)"
echo "CPUs:   $(nproc)"
echo "Module: $MOD_FILE"
echo "Stress: ${STRESS_SEC}s"
echo "Timeout: ${TIMEOUT_SEC}s"
echo "==================="

if [ "$(nproc)" -lt 2 ]; then
    echo "[WARN] nproc < 2; assignment requires multi-CPU testing!"
fi

DMESG_START=$(sudo dmesg | wc -l)

# Unload if already loaded
sudo rmmod "$MOD_NAME" 2>/dev/null || true

echo "[INFO] Loading $MOD_FILE..."
if ! sudo insmod "$MOD_FILE"; then
    echo "[FAIL] Failed to insmod $MOD_FILE"
    exit 1
fi
sleep 0.5
sudo chmod 666 /dev/sbpipe0 /dev/sbpipe1

# TC12a: rmmod must be refused while device is open
exec 3</dev/sbpipe0
if sudo rmmod "$MOD_NAME" 2>/dev/null; then
    echo "[FAIL] TC12a: rmmod succeeded while device was open"
    FAIL=$((FAIL + 1))
else
    echo "[PASS] TC12a: rmmod refused while device is open"
fi
exec 3<&-

# Run user-space test suite with timeout to catch deadlocks
timeout "$TIMEOUT_SEC" ./test_sbpipe "$STRESS_SEC"
RC=$?
if [ "$RC" -eq 124 ]; then
    echo "[FAIL] test_sbpipe timed out after ${TIMEOUT_SEC}s (possible deadlock/D-state)"
    FAIL=$((FAIL + 1))
elif [ "$RC" -ne 0 ]; then
    echo "[FAIL] test_sbpipe exited with code $RC"
    FAIL=$((FAIL + 1))
fi

# TC12b: rmmod must succeed and clean up device nodes
if [ "$RC" -eq 124 ]; then
    echo "[FAIL] TC12b: skipped rmmod (previous run timed out in kernel)"
    FAIL=$((FAIL + 1))
elif timeout 5 sudo rmmod "$MOD_NAME" 2>/dev/null; then
    sleep 0.2
    if [ ! -e /dev/sbpipe0 ] && [ ! -e /dev/sbpipe1 ]; then
        echo "[PASS] TC12b: rmmod succeeded and removed /dev/sbpipe0, /dev/sbpipe1"
    else
        echo "[FAIL] TC12b: device nodes still exist after rmmod"
        FAIL=$((FAIL + 1))
    fi
else
    echo "[FAIL] TC12b: rmmod failed"
    FAIL=$((FAIL + 1))
fi

# TC14: separate driver/kernel faults from unrelated workqueue notices
echo "=== New dmesg lines ==="
NEW_DMESG=$(sudo dmesg | tail -n +"$((DMESG_START + 1))")
echo "$NEW_DMESG"
echo "==================="

if echo "$NEW_DMESG" | grep -qE "Oops|BUG:|WARNING:|Call Trace|general protection fault|blocked for more than"; then
    echo "[FAIL] TC14: kernel Oops/BUG/WARNING/hung_task detected"
    FAIL=$((FAIL + 1))
else
    echo "[PASS] TC14: dmesg clean for driver (no Oops/BUG/WARNING)"
fi

if echo "$NEW_DMESG" | grep -qE "workqueue:.*hogged CPU"; then
    echo "[INFO] TC14: kernel workqueue CPU contention notice (unrelated to sbpipe)"
fi

if [ "$FAIL" -ne 0 ]; then
    echo "Result: FAILED (failures=$FAIL)"
    exit 1
fi
echo "Result: ALL PASSED (failures=0)"
exit 0
