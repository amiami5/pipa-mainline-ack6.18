"""Summarize matching pipa heap and Settings runs. Percentiles use nearest rank."""
import csv
import math
import statistics
import sys
from collections import defaultdict
from pathlib import Path

root = Path(__file__).resolve().parents[2] / "out-pipa/mm-bench"


def stats(values):
    x = sorted(values)
    return [len(x), statistics.mean(x), *(x[math.ceil(len(x)*p/100)-1] for p in (50, 95, 99)), max(x)]


def counters(path):
    data = {}
    for line in path.read_text().splitlines():
        parts = line.split()
        if len(parts) >= 2 and parts[1].isdigit():
            data[parts[0].rstrip(":")] = int(parts[1])
    return data


def vm(path):
    a, b = [counters(path / f"{t}.txt") for t in ("before", "after")]
    keys = ["pgscan_direct", "pgscan_kswapd", "slabs_scanned", "pswpin", "pswpout",
            "compact_stall", "oom_kill"]
    print(path.name, "MemAvailable KiB", a["MemAvailable"], "->", b["MemAvailable"],
          "delta", *(f"{k}={b[k]-a[k]}" for k in keys),
          "allocstall=" + str(sum(b[k]-a[k] for k in a if k.startswith("allocstall_"))))


def heap(path, combined):
    data = defaultdict(list)
    with (path / "heap.csv").open() as f:
        for row in csv.DictReader(f):
            key = row["heap"], int(row["bytes"])//1024
            data[key].append(int(row["ns"])/1000)
    assert sum(map(len, data.values())) == 4320
    for key, values in data.items():
        combined[key].extend(values)
    return data


def show(data):
    print("heap KiB N mean_us p50_us p95_us p99_us max_us")
    for key, values in sorted(data.items()):
        print(*key, *(round(v, 3) for v in stats(values)))


def presentation(path):
    def read(name):
        lines = (path / f"sf-{name}.txt").read_text().splitlines()
        stamps = sorted({int(line.split()[1]) for line in lines[1:]
                         if len(line.split()) == 3 and 0 < int(line.split()[1]) < 2**63-1})
        return int(lines[0]), stamps

    period, initial = read("0-down")
    last = max(initial)
    gaps = []
    counts = []
    for i in range(1, 13):
        for direction in ("up", "down"):
            refresh, times = read(f"{i}-{direction}")
            assert abs(refresh - period) < period * .01
            new = [t for t in times if t > last]
            assert new, (i, direction)
            last = new[-1]
            counts.append(len(new))
            gaps.extend((b-a)/1e6 for a, b in zip(new, new[1:]) if a-new[0] < 300_000_000)
    print("SF period_ns", period, "samples per gesture", counts)
    print("N mean_ms p50_ms p95_ms p99_ms max_ms")
    print(*(round(v, 4) for v in stats(gaps)))
    print("gaps > 1.5 periods", sum(v > period*1.5/1e6 for v in gaps))


if __name__ == "__main__":
    combined = defaultdict(list)
    for name in sys.argv[1:]:
        path = root / name
        vm(path)
        if (path / "sf-0-down.txt").exists():
            presentation(path)
        if (path / "heap.csv").exists():
            show(heap(path, combined))
    if combined:
        print("Pooled")
        show(combined)
