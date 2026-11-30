"""Post-process the JSON produced by ConcurrentBench.

google/benchmark's reporters already carry execution time, CPU time,
throughput, latency, peak RSS, the optional heap counters and the distribution
statistics.  This script adds the three things that need a whole run (or the
build tree):

* speedup relative to a baseline implementation for the same scenario and
  thread count;
* binary size of the benchmark executable;
* static stack-frame sizes from ``-fstack-usage`` (``.su`` files, GCC/Clang
  only).

With ``--preset`` it also writes the report to
``benchmark/bench_logs/<date>-<preset>-<profile>-BENCH.md`` (override the path
with ``--markdown``).  ConcurrentBench invokes this form automatically after a
run.

Usage:
    python scripts/benchmark_report.py --json benchmark_results.json
"""

from __future__ import annotations

import argparse
import json
import re
import sys
from dataclasses import dataclass
from datetime import UTC, datetime
from pathlib import Path
from typing import TYPE_CHECKING

if TYPE_CHECKING:
    from collections.abc import Mapping, Sequence
    from datetime import date
    from typing import TextIO, TypeGuard

type JsonScalar = str | int | float | bool | None
type JsonValue = JsonScalar | list[JsonValue] | dict[str, JsonValue]
type JsonObject = dict[str, JsonValue]

THREADS_RE = re.compile(r"(?:^|/)threads:(\d+)")
STOP_PARTS = frozenset({"real_time", "manual_time", "iterations"})
PERCENT = 100.0
NANOS_PER_SECOND = 1_000_000_000.0
MEGA = 1_000_000.0
BYTES_PER_KIB = 1024.0
MIN_SU_FIELDS = 2


class ReportError(Exception):
    """Raised when the benchmark report cannot be produced."""


@dataclass(frozen=True)
class Run:
    """One benchmark measurement extracted from the google/benchmark JSON."""

    name: str
    impl: str
    scenario: str
    threads: int
    items_per_second: float
    ns_per_op: float
    cpu_time: float
    real_time: float
    rss_kb: float
    stack_bytes: float
    imbalanced: bool


def _is_object(value: object) -> TypeGuard[JsonObject]:
    """Return whether *value* is a JSON object."""
    return isinstance(value, dict)


def _as_object(value: object) -> JsonObject:
    """Return *value* as a JSON object, or an empty object."""
    return value if _is_object(value) else {}


def _as_list(value: object) -> list[JsonValue]:
    """Return *value* as a JSON array, or an empty array."""
    return value if isinstance(value, list) else []


def _text(obj: JsonObject, key: str) -> str:
    """Return a string field, or an empty string."""
    value = obj.get(key)
    return value if isinstance(value, str) else ""


def _number(obj: JsonObject, key: str) -> float:
    """Return a numeric field as float, or 0.0."""
    value = obj.get(key)
    if isinstance(value, bool) or not isinstance(value, (int, float)):
        return 0.0
    return float(value)


def _integer(obj: JsonObject, key: str, fallback: int) -> int:
    """Return an integer field, or *fallback*."""
    value = obj.get(key)
    if isinstance(value, bool) or not isinstance(value, int):
        return fallback
    return value


def parse_name(name: str) -> tuple[str, str, int]:
    """Split a benchmark name into implementation, scenario and thread count."""
    parts = name.split("/")
    impl = parts[0]
    scenario: list[str] = []
    for part in parts[1:]:
        if part.startswith(("iterations:", "threads:")) or part in STOP_PARTS or part.isdigit():
            break
        scenario.append(part)
    match = THREADS_RE.search(name)
    threads = int(match.group(1)) if match else 1
    return impl, "/".join(scenario), threads


def load_json(path: Path) -> JsonObject:
    """Read a google/benchmark JSON file as a JSON object."""
    data: object = json.loads(path.read_text(encoding="utf-8"))
    if not _is_object(data):
        message = f"expected a JSON object in {path}"
        raise ReportError(message)
    return data


def _runs(data: JsonObject) -> list[JsonObject]:
    """Return the benchmark runs stored in *data*."""
    return [run for run in _as_list(data.get("benchmarks")) if _is_object(run)]


def mean_rows(data: JsonObject) -> list[Run]:
    """Extract one row per benchmark, preferring the mean aggregate."""
    runs = _runs(data)
    has_aggregates = any(_text(run, "aggregate_name") for run in runs)
    rows: list[Run] = []
    for run in runs:
        aggregate = _text(run, "aggregate_name")
        if has_aggregates and aggregate != "mean":
            continue
        if not has_aggregates and aggregate:
            continue
        name = _text(run, "name").removesuffix("_mean")
        impl, scenario, fallback_threads = parse_name(name)
        threads = _integer(run, "threads", fallback_threads)
        items = _number(run, "items_per_second")
        rows.append(
            Run(
                name=name,
                impl=impl,
                scenario=scenario,
                threads=threads,
                items_per_second=items,
                ns_per_op=(threads * NANOS_PER_SECOND / items) if items else 0.0,
                cpu_time=_number(run, "cpu_time"),
                real_time=_number(run, "real_time"),
                rss_kb=_number(run, "rss_kb"),
                stack_bytes=_number(run, "stack_bytes"),
                imbalanced="Imbalanced" in name,
            ),
        )
    return rows


def _speedup(row: Run, baseline: Run | None) -> str:
    """Return the speedup of *row* against *baseline*, or ``n/a``."""
    if baseline is None or not baseline.items_per_second:
        return "n/a"
    return f"{row.items_per_second / baseline.items_per_second:.2f}x"


def print_speedup(rows: Sequence[Run], baseline_impl: str, out: TextIO) -> None:
    """Print throughput and speedup against *baseline_impl*."""
    baseline = {(row.scenario, row.threads): row for row in rows if row.impl == baseline_impl}
    print("\n## Throughput and speedup\n", file=out)
    print(
        "| scenario | threads | impl | items/s | ns/op | CPU ns | RSS KB | stack KB | speedup |",
        file=out,
    )
    print("|---|---:|---|---:|---:|---:|---:|---:|---:|", file=out)
    for row in sorted(rows, key=lambda item: (item.scenario, item.threads, item.impl)):
        ns_per_op = "n/a" if row.imbalanced else f"{row.ns_per_op:.1f}"
        speedup = _speedup(row, baseline.get((row.scenario, row.threads)))
        print(
            f"| {row.scenario} | {row.threads} | {row.impl} | "
            f"{row.items_per_second / MEGA:.2f}M | {ns_per_op} | "
            f"{row.cpu_time:.1f} | {row.rss_kb:.0f} | "
            f"{row.stack_bytes / BYTES_PER_KIB:.0f} | {speedup} |",
            file=out,
        )


def stat_groups(data: JsonObject) -> dict[str, dict[str, JsonObject]]:
    """Group aggregate runs by benchmark name and aggregate name."""
    groups: dict[str, dict[str, JsonObject]] = {}
    for run in _runs(data):
        aggregate = _text(run, "aggregate_name")
        if not aggregate:
            continue
        name = _text(run, "name").removesuffix(f"_{aggregate}")
        groups.setdefault(name, {})[aggregate] = run
    return groups


def _time_stat(group: Mapping[str, JsonObject], name: str) -> float | None:
    """Return a per-iteration time statistic, or ``None`` when unavailable."""
    run = group.get(name)
    if run is None:
        return None
    value = _number(run, "real_time")
    return value if value >= 0 else None


def _jitter(bcet: float | None, wcet: float | None, mean: float | None) -> float | None:
    """Return relative jitter in percent, or ``None`` when it cannot be computed."""
    if bcet is None or wcet is None or mean is None or not mean:
        return None
    return (wcet - bcet) / mean * PERCENT


def _format_stat(value: float | None) -> str:
    """Format a statistic, or ``n/a`` when it is unavailable."""
    return "n/a" if value is None else f"{value:.1f}"


def print_stats(data: JsonObject, rows: Sequence[Run], out: TextIO) -> None:
    """Print the distribution statistics table."""
    groups = stat_groups(data)
    print("\n## Distribution statistics (per iteration, ns)\n", file=out)
    if not groups:
        print("n/a (a single repetition has no distribution)", file=out)
        return
    print(
        "p50/p95/p99 are nearest-rank; ci95 is the 95% confidence interval of "
        "the mean; jitter=(max-min)/mean.  CI and p50 disagree when the "
        "distribution is right-skewed.",
        file=out,
    )
    print(file=out)
    print(
        "| benchmark | mean | p50 | p95 | p99 | ci95(mean) | stddev | cv | jitter | bcet | wcet |",
        file=out,
    )
    print("|---|---:|---:|---:|---:|---|---:|---:|---:|---:|---:|", file=out)
    for row in sorted(rows, key=lambda item: item.name):
        group = groups.get(row.name, {})
        mean = _time_stat(group, "mean")
        stddev = _time_stat(group, "stddev")
        cv = stddev / mean * PERCENT if stddev is not None and mean else None
        low = _time_stat(group, "ci95_low")
        high = _time_stat(group, "ci95_high")
        ci = f"[{low:.1f}, {high:.1f}]" if low is not None and high is not None else "n/a"
        jitter = _jitter(
            _time_stat(group, "bcet"),
            _time_stat(group, "wcet"),
            mean,
        )
        jitter_text = "n/a" if jitter is None else f"{jitter:.1f}%"
        cv_text = "n/a" if cv is None else f"{cv:.1f}%"
        print(
            f"| {row.name} | {_format_stat(mean)} | "
            f"{_format_stat(_time_stat(group, 'p50'))} | "
            f"{_format_stat(_time_stat(group, 'p95'))} | "
            f"{_format_stat(_time_stat(group, 'p99'))} | {ci} | "
            f"{_format_stat(stddev)} | {cv_text} | {jitter_text} | "
            f"{_format_stat(_time_stat(group, 'bcet'))} | "
            f"{_format_stat(_time_stat(group, 'wcet'))} |",
            file=out,
        )


def _missing(explicit: str, option: str) -> ReportError:
    """Build the error raised for a missing explicit path."""
    message = f"{option} not found: {explicit}"
    return ReportError(message)


def find_exe(explicit: str | None) -> Path | None:
    """Return the benchmark executable, or ``None`` when it cannot be found."""
    if explicit:
        path = Path(explicit)
        if not path.is_file():
            raise _missing(explicit, "--exe")
        return path
    candidates: list[Path] = []
    for name in ("ConcurrentBench", "ConcurrentBench.exe"):
        candidates.extend((Path("builddir") / name, Path(name)))
        candidates.extend(Path("build").rglob(name))
    existing = [path for path in candidates if path.is_file()]
    if not existing:
        return None
    return max(existing, key=lambda path: path.stat().st_mtime)


def print_binary(path: Path | None, out: TextIO) -> None:
    """Print the benchmark executable size."""
    print("\n## Binary size\n", file=out)
    if path is None:
        print("n/a (pass --exe)", file=out)
        return
    print(f"{path}: {path.stat().st_size / BYTES_PER_KIB:.1f} KiB", file=out)


def find_su(explicit: str | None, exe: Path | None) -> Path | None:
    """Return the ``-fstack-usage`` file, or ``None`` when it cannot be found."""
    if explicit:
        path = Path(explicit)
        if not path.is_file():
            raise _missing(explicit, "--su")
        return path
    # Look next to the executable first: the build tree may be the current
    # directory when the benchmark is launched from its output directory.
    roots: list[Path] = []
    if exe is not None:
        roots.append(exe.parent)
    roots.extend((Path("build"), Path("builddir")))
    for root in roots:
        candidates = list(root.rglob("benchmark*.su"))
        existing = [path for path in candidates if path.is_file()]
        if existing:
            return max(existing, key=lambda path: path.stat().st_mtime)
    return None


def _stack_entries(path: Path) -> list[tuple[int, str]]:
    """Parse a ``.su`` file into ``(bytes, location)`` pairs, largest first."""
    entries: list[tuple[int, str]] = []
    for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
        parts = line.split("\t")
        if len(parts) < MIN_SU_FIELDS or not parts[1].isdigit():
            continue
        entries.append((int(parts[1]), parts[0]))
    entries.sort(reverse=True)
    return entries


def print_stack(explicit: str | None, top: int, out: TextIO, exe: Path | None) -> None:
    """Print the largest individual static stack frames."""
    path = find_su(explicit, exe)
    print("\n## Largest individual static stack frames (-fstack-usage)\n", file=out)
    if path is None:
        print("n/a (MSVC has no -fstack-usage; pass --su for a GCC/Clang build)", file=out)
        return
    print(f"source: {path}\n", file=out)
    print("| bytes | location |", file=out)
    print("|---:|---|", file=out)
    for size, location in _stack_entries(path)[:top]:
        print(f"| {size} | {location} |", file=out)


def today() -> date:
    """Return today's local calendar date."""
    return datetime.now(tz=UTC).astimezone().date()


def slugify(text: str) -> str:
    """Turn a preset name into a filesystem-safe lower-case slug."""
    slug = re.sub(r"[^A-Za-z0-9]+", "-", text).strip("-").lower()
    return slug or "local"


def markdown_target(preset: str, profile: str, explicit: str | None) -> Path | None:
    """Return the Markdown output path, or ``None`` when no file is requested."""
    if explicit:
        return Path(explicit)
    if not preset:
        return None
    name = f"{today().isoformat()}-{slugify(preset)}-{profile}-BENCH.md"
    return Path("benchmark/bench_logs") / name


def print_heading(
    out: TextIO,
    preset: str,
    profile: str,
    json_path: Path,
    peak_rss_kb: int,
) -> None:
    """Print the report title and run metadata."""
    print(f"# Benchmark report ({preset}, {profile})\n", file=out)
    print(f"- date: {today().isoformat()}", file=out)
    print(f"- preset: {preset}", file=out)
    print(f"- profile: {profile}", file=out)
    print(f"- json: {json_path}", file=out)
    if peak_rss_kb >= 0:
        print(f"- peak RSS: {peak_rss_kb} KiB", file=out)
    print(file=out)


def main() -> None:
    """Parse the arguments, print the report and write the Markdown file."""
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--json", default="benchmark_results.json")
    parser.add_argument("--exe", help="ConcurrentBench executable")
    parser.add_argument("--su", help="benchmark*.su from -fstack-usage")
    parser.add_argument("--top", type=int, default=10, help="stack frames to show")
    parser.add_argument(
        "--baseline",
        default="Mutex",
        help="implementation used for the speedup baseline",
    )
    parser.add_argument("--markdown", help="write the report to this Markdown file")
    parser.add_argument("--preset", default="", help="CMake preset name for the title")
    parser.add_argument("--profile", default="quick", choices=("quick", "full"))
    parser.add_argument("--quiet", action="store_true", help="do not print to stdout")
    parser.add_argument(
        "--peak-rss",
        type=int,
        default=-1,
        help="process peak RSS in KiB (shown in the heading)",
    )
    args = parser.parse_args()

    data = load_json(Path(args.json))
    rows = mean_rows(data)
    json_path = Path(args.json)
    exe_path = find_exe(args.exe)
    target = markdown_target(args.preset, args.profile, args.markdown)

    streams: list[TextIO] = [] if args.quiet else [sys.stdout]
    handle: TextIO | None = None
    if target is not None:
        target.parent.mkdir(parents=True, exist_ok=True)
        handle = target.open("w", encoding="utf-8")
        streams.append(handle)
    try:
        for out in streams:
            print_heading(
                out,
                args.preset or "local",
                args.profile,
                json_path,
                args.peak_rss,
            )
            print_speedup(rows, args.baseline, out)
            print_stats(data, rows, out)
            print_binary(exe_path, out)
            print_stack(args.su, args.top, out, exe_path)
    finally:
        if handle is not None:
            handle.close()


if __name__ == "__main__":
    main()
