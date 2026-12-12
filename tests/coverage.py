"""Run gcov -b and merge copies of the same src/ code across test binaries."""

import gzip
import json
import os
from pathlib import Path
import subprocess


ROOT = Path(__file__).resolve().parents[1]
BUILD = ROOT / "build"
REPORT = BUILD / "coverage"


def main():
    REPORT.mkdir(exist_ok=True)
    notes = sorted(BUILD.glob("*.gcno"))
    if not notes:
        raise SystemExit("No coverage notes; run make coverage first")
    # JSON là format của report gcov hỗ trợ. gzip/json có sẵn trong thư viện chuẩn của Python
    result = subprocess.run([os.environ.get("GCOV", "gcov"), "-b", "--json-format",
                             *map(str, notes)], cwd=REPORT, check=True,
                            stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True)
    (REPORT / "gcov.txt").write_text(result.stdout)
    sources = {}
    for report in sorted(REPORT.glob("*.gcov.json.gz")):
        with gzip.open(report, "rt") as stream:
            data = json.load(stream)
        for file in data["files"]:
            path = Path(file["file"])
            if not path.is_absolute():
                path = Path(data["current_working_directory"]) / path
            path = path.resolve()
            if not path.is_relative_to(ROOT / "src"):
                continue
            lines, branches = sources.setdefault(str(path.relative_to(ROOT)), ({}, {}))
            for line in file["lines"]:
                number = line["line_number"]
                lines[number] = lines.get(number, 0) + line["count"]
                for index, branch in enumerate(line.get("branches", [])):
                    key = (number, index)
                    branches[key] = branches.get(key, 0) + branch["count"]
    expected = {str(path.relative_to(ROOT)) for path in (ROOT / "src").rglob("*.c")}
    if set(sources) != expected:
        raise SystemExit(f"Coverage source mismatch: {sorted(expected ^ set(sources))}")
    print("Source                         Lines hit/total (%)       Branches taken/total (%)")
    totals = [0, 0, 0, 0]
    for path, (lines, branches) in sorted(sources.items()):
        values = [sum(count > 0 for count in lines.values()), len(lines),
                  sum(count > 0 for count in branches.values()), len(branches)]
        totals = [old + value for old, value in zip(totals, values)]
        print_row(path, values)
    print_row("TOTAL src/", totals)
    missing = []
    for path, (lines, branches) in sorted(sources.items()):
        missing.append(f"{path}\n  Uncovered lines: " + ", ".join(
            str(number) for number, count in sorted(lines.items()) if count == 0))
        missing.append("  Untaken branches (line:index): " + ", ".join(
            f"{number}:{index}" for (number, index), count in sorted(branches.items())
            if count == 0))
    (REPORT / "uncovered.txt").write_text("\n".join(missing) + "\n")
    print(f"gcov reports: {REPORT.relative_to(ROOT)}/ (branch = taken at least once)")


def print_row(name, values):
    lines, total_lines, branches, total_branches = values
    line_rate = 100 * lines / total_lines if total_lines else 100
    branch_rate = 100 * branches / total_branches if total_branches else 100
    print(f"{name:30} {lines:4}/{total_lines:<4} ({line_rate:6.2f}%)"
          f"       {branches:4}/{total_branches:<4} ({branch_rate:6.2f}%)")


if __name__ == "__main__":
    main()
