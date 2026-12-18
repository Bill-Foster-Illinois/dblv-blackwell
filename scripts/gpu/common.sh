# Shared by the scripts that run on the GPU VM, as root. Settings can be
# overridden in the environment.
top="$(cd "$(dirname "${BASH_SOURCE[0]}")/../.." && pwd)"
build="${SENTRY_BUILD_DIR:-$HOME/dblv-build}"
version="$(cat "$build/driver-version" 2>/dev/null || modinfo -F version nvidia 2>/dev/null || true)"
driver="$top/spdm-relay/driver-src-$version"
CHIP="${CHIP:-GB202}"                   # the GPU's profile: GB202 is the RTX PRO 6000
profile="$build/nvidia-profiles/$CHIP"
CHANNEL="${CHANNEL:-8}"                 # the channel whose host-to-GPU key the Sentry withholds
GPU_CLOCK="${GPU_CLOCK:-2430}"          # the RTX PRO 6000's maxima (nvidia-smi -q -d CLOCK)
MEM_CLOCK="${MEM_CLOCK:-12481}"
key="$build/dblv-key"                   # TEST-ONLY: the session's export master key
gate="$top/semaphore-gate"
nonce="$build/sentry/dblv_nonce"

[ "$(id -u)" = 0 ] || { echo "error: run as root" >&2; exit 1; }

# start_gpu SENTRY_OPTIONS...: start the relay program, and a watcher that
# starts the Sentry the moment the driver's relay device appears; then load
# the patched driver. On Verda's image the GPU gives up if its session starts
# 3 to 5 seconds late, so the order matters.
start_gpu() {
    [ -d "$driver/kernel-open" ] || { echo "error: no patched driver at $driver: run prepare-vm.sh" >&2; exit 1; }
    dmesg -C
    modprobe ecdsa_generic; modprobe ecdh
    "$top/spdm-relay/spdm_relayd" --device > "$out/relayd.log" 2>&1 &
    local relayd=$!
    (
        for _ in $(seq 1 60000); do [ -e /dev/nvidia-spdm-relay ] && break; sleep 0.01; done
        "$build/sentry/sentry_nv_test" --profile "$profile" --no-measurements --no-heartbeat --no-extras \
            --leave-session-open --key-out "$key" "$@" > "$out/sentry.log" 2>&1
        echo "sentry exit $?" >> "$out/sentry.log"
    ) &
    local watcher=$!
    "$top/spdm-relay/load.sh" "$driver" --relay --capture --gate-test > "$out/load.log" 2>&1
    wait $watcher
    timeout 120 nvidia-smi --query-gpu=name --format=csv,noheader
    sleep 1
    kill $relayd 2>/dev/null || true
    wait $relayd 2>/dev/null || true
    echo "== the Sentry"; tail -6 "$out/sentry.log"
    [ -s "$key" ] || { echo "no key file: the session failed; see $out"; exit 1; }
    nvidia-smi conf-compute -srs 1 > /dev/null
    nvidia-smi conf-compute -grs
    nvidia-smi -lgc "$GPU_CLOCK,$GPU_CLOCK" | tail -1
    nvidia-smi -lmc "$MEM_CLOCK,$MEM_CLOCK" | tail -1
}

# run NAME OPTIONS...: one call of the gate test's runner, records in $out
run() {
    local name=$1; shift
    echo "== $name: $*"
    "$gate/dblv_gate" "$@" --out "$out/$name.csv" 2>&1 | grep -v "registered\|Confidential\|queuing" || true
}

faults() { echo "== faults in the kernel log: $(dmesg | grep -i 'xid\|fault' | grep -vc defaulting)"; }
