#!/system/bin/sh
# Read-only Exynos 9810 CPU/GPU OPP audit.
# This script does not change frequencies, voltage, governors, or thermal limits.

OUT="/sdcard/Download/exynos9810_opp_audit.txt"
TMP="${OUT}.tmp"

mkdir -p /sdcard/Download 2>/dev/null
: > "$TMP" || exit 1

section() {
    echo
    echo "===== $* ====="
}

{
    section "DEVICE"
    getprop ro.product.model
    getprop ro.product.device
    getprop ro.bootloader
    getprop ro.build.fingerprint

    section "KERNEL"
    uname -a

    section "ECT DEBUGFS"
    if [ ! -d /sys/kernel/debug ]; then
        mount -t debugfs debugfs /sys/kernel/debug 2>/dev/null
    fi
    if [ -r /sys/kernel/debug/ect/all_dump ]; then
        cat /sys/kernel/debug/ect/all_dump
    else
        echo "MISSING: /sys/kernel/debug/ect/all_dump"
        echo "Available ECT nodes:"
        ls -la /sys/kernel/debug/ect 2>&1
    fi

    section "CPUFREQ POLICIES"
    for p in /sys/devices/system/cpu/cpufreq/policy*; do
        [ -d "$p" ] || continue
        echo "--- $p ---"
        for f in affected_cpus related_cpus scaling_driver scaling_governor scaling_available_frequencies cpuinfo_min_freq cpuinfo_max_freq scaling_min_freq scaling_max_freq; do
            if [ -r "$p/$f" ]; then
                echo "[$f]"
                cat "$p/$f"
            fi
        done
    done

    section "CPUFREQ PER-CPU LINKS"
    for p in /sys/devices/system/cpu/cpu[0-9]*/cpufreq; do
        [ -d "$p" ] || continue
        echo "$p -> $(readlink -f "$p" 2>/dev/null)"
    done

    section "GPU FREQUENCY NODES"
    for root in /sys/kernel/gpu /sys/devices/platform /sys/class/devfreq /sys/devices/virtual/devfreq; do
        [ -d "$root" ] || continue
        find "$root" -maxdepth 6 -type f 2>/dev/null | grep -Ei '(gpu|mali|g3d).*(freq|opp|clock)|(freq|opp|clock).*(gpu|mali|g3d)' | while read f; do
            echo "--- $f ---"
            case "$f" in
                *set*|*lock*|*min_lock*|*max_lock*) echo "SKIPPED: control/lock node";;
                *) [ -r "$f" ] && cat "$f" 2>&1;;
            esac
        done
    done

    section "GPU DEVFREQ"
    for p in /sys/class/devfreq/*; do
        [ -d "$p" ] || continue
        echo "--- $p ---"
        for f in name available_frequencies min_freq max_freq cur_freq governor; do
            if [ -r "$p/$f" ]; then
                echo "[$f]"
                cat "$p/$f"
            fi
        done
    done

    section "DVFS / CAL / ECT KERNEL LOG"
    dmesg 2>/dev/null | grep -iE 'ect|cpufreq|cpu.*opp|gpu.*opp|mali|g3d|asv|cal.*freq|dvfs' | tail -n 500

    section "END"
    echo "Read-only audit complete."
} >> "$TMP" 2>&1

mv "$TMP" "$OUT"
chmod 0644 "$OUT" 2>/dev/null
echo "Saved: $OUT"
