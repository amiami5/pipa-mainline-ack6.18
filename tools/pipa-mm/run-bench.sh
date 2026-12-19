#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")/../.."
dir="out-pipa/mm-bench/${1:?unique run name required}"
mkdir -p out-pipa/mm-bench
mkdir "$dir"
adb_cmd=(adb -s "${ANDROID_SERIAL:-$(adb get-serialno)}")
shell() { "${adb_cmd[@]}" shell "$@"; }
snapshot() {
  shell 'date; uname -a; getprop ro.product.device; getprop ro.build.version.incremental
    cat /proc/uptime; grep Cpus_allowed_list /proc/self/status
    dumpsys power |grep "mWakefulness=" |sed -n 1p
    dumpsys battery |grep -E "level:|temperature:|powered"
    dumpsys thermalservice |grep "Thermal Status"
    cat /sys/devices/system/cpu/cpufreq/policy*/scaling_max_freq
    cat /proc/meminfo; cat /proc/vmstat
    for f in /sys/module/{kshrink_slabd,pipa_smart_refill}/parameters/*; do
      if [ -r "$f" ]; then echo "$f"; cat "$f"; fi
    done' > "$dir/$1.txt"
}
[[ $(shell getprop ro.product.device) == pipa ]]
aarch64-linux-gnu-gcc -static -O2 -Wall -Wextra -Werror tools/pipa-mm/heap-bench.c -o "$dir/heap-bench"
sha256sum "$dir/heap-bench" tools/pipa-mm/{heap-bench.c,run-bench.sh} > "$dir/checksums"
remote=$(shell mktemp /data/local/tmp/pipa-dma-XXXXXXXX)
[[ $remote == /data/local/tmp/pipa-dma-???????? ]]
trap 'shell rm -f "$remote"' EXIT
"${adb_cmd[@]}" push "$dir/heap-bench" "$remote"
shell chmod 700 "$remote"
snapshot before
shell "taskset 10 $remote" > "$dir/heap.csv"
snapshot after
test "$(wc -l < "$dir/heap.csv")" = 4321
