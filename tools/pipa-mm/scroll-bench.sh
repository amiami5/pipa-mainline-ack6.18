#!/bin/bash
set -euo pipefail
cd "$(dirname "$0")/../.."
dir="out-pipa/mm-bench/${1:?unique run name required}"
mkdir -p out-pipa/mm-bench
mkdir "$dir"
adb_cmd=(adb -s "${ANDROID_SERIAL:-$(adb get-serialno)}")
shell() { "${adb_cmd[@]}" shell "$@"; }
check_settings() {
  local state
  state=$(shell 'dumpsys window displays |grep -E "mCurrentFocus=|init=.*cur="')
  [[ "$state" == *"cur=2880x1800"* && "$state" == *"com.android.settings/"* ]]
}
snapshot() {
  shell 'date; uname -a; cat /proc/uptime; dumpsys battery |grep -E "level:|temperature:"
    dumpsys thermalservice |grep "Thermal Status"
    cat /proc/meminfo; cat /proc/vmstat
    for f in /sys/module/{kshrink_slabd,pipa_smart_refill}/parameters/*; do
      if [ -r "$f" ]; then echo "$f"; cat "$f"; fi
    done' > "$dir/$1.txt"
}
present() {
  shell "dumpsys SurfaceFlinger --latency '$layer'" > "$dir/sf-$1.txt"
}
frames() {
  shell 'dumpsys gfxinfo com.android.settings framestats |grep -E "^([0-9]+,|Flags,|Window:|Total frames rendered:|Janky frames:|Stats since:|\*\* Graphics)"' > "$dir/frame-$1.txt"
}
[[ $(shell getprop ro.product.device) == pipa ]]
check_settings
layer=$(shell 'dumpsys SurfaceFlinger --list' | grep -oE 'VRI-com.android.settings/com.android.settings.MainSettings#[0-9]+' | tail -1)
[[ -n $layer ]]
echo "$layer" > "$dir/layer"
shell 'input swipe 450 420 450 1380 340; sleep 0.7'
for round in {0..12}; do
  check_settings
  shell 'input swipe 450 1380 450 420 340; sleep 0.55'
  present "$round-up"
  check_settings
  shell 'input swipe 450 420 450 1380 340; sleep 0.55'
  present "$round-down"
  frames "$round"
  if [[ "$round" == 0 ]]; then snapshot before; fi
done
check_settings
snapshot after
