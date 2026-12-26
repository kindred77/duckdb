"""Run one Linux query_pair batch, preserving incomplete output and sampled host state."""

import argparse
import json
import os
from pathlib import Path
import shutil
import signal
import subprocess
import time


def counters(path, keys):
    result = {}
    for line in path.read_text().splitlines():
        parts = line.split()
        if parts and parts[0].rstrip(":") in keys:
            result[parts[0].rstrip(":")] = int(parts[1])
    return result


def snapshot(root, pid=None):
    sensors = [
        p.parent
        for p in Path("/sys/class/hwmon").glob("*/name")
        if p.read_text().strip() == "coretemp"
    ]
    temps = {str(t): int(t.read_text()) for s in sensors for t in s.glob("temp*_input")}
    if len(temps) < 2:
        raise RuntimeError("Missing CPU temperature sensors")
    sample = dict(
        time=time.time(),
        temps=temps,
        load=os.getloadavg(),
        free=shutil.disk_usage(root).free,
    )
    sample.update(counters(Path("/proc/meminfo"), {"MemAvailable", "SwapFree"}))
    sample.update(counters(Path("/proc/vmstat"), {"pswpin", "pswpout"}))
    if pid:
        try:
            sample.update(
                counters(Path(f"/proc/{pid}/status"), {"VmRSS", "VmHWM", "VmSwap"})
            )
        except FileNotFoundError:
            pass
    return sample


def check(sample, initial, hot_seconds, *, isolate_host_swap=False):
    if max(sample["temps"].values()) >= 90000 and (initial is None or hot_seconds >= 5):
        raise RuntimeError("CPU temperature guard")
    if sample["free"] < (144 if initial is None else 16) * 1024**3:
        raise RuntimeError("Low disk space")
    if (
        sample["MemAvailable"] < (24 if initial is None else 4) * 1024**2
        or sample.get("VmHWM", 0) > 21 * 1024**2
    ):
        raise RuntimeError("Memory guard")
    if sample.get("VmSwap", 0) or (
        not isolate_host_swap
        and initial
        and any(sample[k] != initial[k] for k in ("pswpin", "pswpout"))
    ):
        raise RuntimeError("Swap activity")


def bounded_reads(first, sample):
    pages = sample["pswpin"] - first["pswpin"]
    return (
        sample["pswpout"] == first["pswpout"]
        and 0 <= pages * os.sysconf("SC_PAGE_SIZE") <= 256 * 1024
        and sample["pressure_us"] == first["pressure_us"]
    )


def background_read(first, sample, consecutive):
    return (
        0 < consecutive < 3
        and sample.get("VmSwap") == 0
        and bounded_reads(first, sample)
    )


def wait_for_idle(record, idle, wait_limit, *, idle_reads=False):
    if idle_reads and not wait_limit:
        wait_limit = idle
    first = record()
    check(first, None, 0)
    if not wait_limit:
        if idle:
            time.sleep(idle)
            start = record()
            check(start, None, 0)
            check(start, first, 0)
        return first
    if wait_limit < idle or idle <= 0:
        raise ValueError("Wait limit must cover the idle period")
    # Track the whole pre-launch window. Never carry its allowance into execution.
    quiet = 0
    for _ in range(wait_limit):
        time.sleep(1)
        sample = record()
        check(sample, None, 0)
        stable = (
            bounded_reads(first, sample)
            if idle_reads
            else all(sample[k] == first[k] for k in ("pswpin", "pswpout"))
        )
        if not stable:
            first = sample
            quiet = 0
        else:
            quiet += 1
            if quiet == idle:
                return sample
    raise RuntimeError("Swap activity prevented a full idle period")


def run(
    root,
    command,
    schedule,
    log,
    idle=60,
    direct=False,
    wait_limit=0,
    *,
    idle_reads=False,
    diagnostic_reads=False,
):
    def record(pid=None):
        sample = snapshot(root, pid)
        if diagnostic_reads or (idle_reads and pid is None):
            some = Path("/proc/pressure/memory").read_text().splitlines()[0]
            sample["pressure_us"] = int(some.split("total=")[1])
        print(json.dumps(sample), file=log, flush=True)
        return sample

    first = wait_for_idle(record, idle, wait_limit, idle_reads=idle_reads)
    output = root / "records.tsv"
    with schedule.open("rb") as source, output.open("xb") as out, (
        root / "stderr"
    ).open("xb") as err:
        proc = subprocess.Popen(command, stdin=source, stdout=out, stderr=err)
        try:
            progress = time.monotonic()
            size = 0
            hot = None
            previous = first
            before = 0
            swap_samples = 0
            while proc.poll() is None:
                try:
                    proc.wait(timeout=1)
                except subprocess.TimeoutExpired:
                    pass
                now = time.monotonic()
                offset = output.stat().st_size
                sample = record(proc.pid)
                hot = (hot or now) if max(sample["temps"].values()) >= 90000 else None
                current = output.stat().st_size
                pages = sum(sample[k] - previous[k] for k in ("pswpin", "pswpout"))
                swap_samples = swap_samples + 1 if pages else 0
                tolerated = diagnostic_reads and background_read(
                    first, sample, swap_samples
                )
                if tolerated:
                    print(
                        json.dumps(
                            {"background_read_bytes": [before, current], "pages": pages}
                        ),
                        file=log,
                        flush=True,
                    )
                elif direct and pages:
                    # Conservatively invalidate every pair overlapping this sampling interval.
                    print(
                        json.dumps({"invalid_bytes": [before, current]}),
                        file=log,
                        flush=True,
                    )
                    if (
                        swap_samples >= 3
                        or pages * os.sysconf("SC_PAGE_SIZE") >= 128 * 1024**2
                        or sample["SwapFree"] < 1024**2
                    ):
                        raise RuntimeError("Sustained host swap activity")
                check(
                    sample,
                    previous,
                    now - hot if hot else 0,
                    isolate_host_swap=direct or tolerated,
                )
                previous, before = sample, offset
                if current != size:
                    size, progress = current, now
                if now - progress > 660:
                    raise RuntimeError("No query progress for 660 seconds")
            return proc.returncode
        finally:
            if proc.poll() is None:
                proc.kill()
            proc.wait()
            print(json.dumps({"exit": proc.returncode}), file=log, flush=True)


def main():
    def terminate(signum, frame):
        raise SystemExit(128 + signum)

    signal.signal(signal.SIGTERM, terminate)
    parser = argparse.ArgumentParser(description=__doc__)
    for name in ("driver", "yihudb", "extension", "schedule", "output"):
        parser.add_argument(name, type=Path)
    parser.add_argument(
        "mode", choices=["observe", "plain", "aa", "native-toggle", "cbo-toggle"]
    )
    parser.add_argument(
        "--direct",
        action="store_true",
        help="Isolate incidental host swap to affected direct pairs",
    )
    parser.add_argument(
        "--wait-limit",
        type=int,
        default=0,
        help="Maximum one-second samples to wait for 60 idle seconds before launch",
    )
    parser.add_argument(
        "--idle-reads",
        action="store_true",
        help="Allow up to 256 KiB of host swap-ins during preflight only, with no memory stalls or swap-outs",
    )
    parser.add_argument(
        "--diagnostic-reads",
        action="store_true",
        help="Diagnostic batches only: log isolated host swap-ins up to 256 KiB total during execution",
    )
    parser.add_argument(
        "--release-cache",
        action="store_true",
        help="Release idle database blocks between direct arms for diagnostics only",
    )
    args = parser.parse_args()
    if args.release_cache and not args.direct:
        parser.error("--release-cache requires --direct")
    if args.direct and (
        args.mode != "observe"
        or any(
            line.split()[1:] not in (["AB"], ["BA"])
            for line in args.schedule.read_text().splitlines()
        )
    ):
        parser.error("--direct requires observed single pairs")
    root = args.output.resolve()
    root.mkdir()
    schedule = root / "schedule"
    shutil.copyfile(args.schedule, schedule)
    command = [
        str(p.resolve())
        for p in (args.driver, args.yihudb, root / "tmp", args.extension)
    ] + ["observe-release" if args.release_cache else args.mode]
    with (root / "host.jsonl").open("x") as log:
        print(
            json.dumps(
                {
                    "command": command,
                    "idle_reads": args.idle_reads,
                    "diagnostic_reads": args.diagnostic_reads,
                }
            ),
            file=log,
        )
        try:
            return run(
                root,
                command,
                schedule,
                log,
                direct=args.direct,
                wait_limit=args.wait_limit,
                idle_reads=args.idle_reads,
                diagnostic_reads=args.diagnostic_reads,
            )
        except BaseException as exc:
            print(json.dumps({"invalid": repr(exc)}), file=log)
            raise


if __name__ == "__main__":
    raise SystemExit(main())
