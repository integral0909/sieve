#!/usr/bin/env python3
"""Compare sv with the system grep on a generated corpus.

Usage: python3 bench/bench.py PATH_TO_SV CORPUS [RUNS]

Each pattern is run with -c (count matching lines) so output cost does not
dominate. For each tool the best of RUNS runs (default 5) is reported, both
as CPU time (user + system, from wait4) and as wall time. CPU time is the
more stable number on a busy machine. The counts of both tools are shown so
differences in semantics are visible. POSIX only (uses os.wait4).
"""

import os
import shutil
import subprocess
import sys
import time

# (name, sv args, grep args)
CASES = [
    ("literal", ["Sherlock"], ["Sherlock"]),
    ("literal, no match", ["zqxjv"], ["zqxjv"]),
    ("literal -i", ["-i", "sherlock"], ["-i", "sherlock"]),
    ("5 names", ["Sherlock|Holmes|Watson|Irene|Adler"], ["-E", "Sherlock|Holmes|Watson|Irene|Adler"]),
    ("[a-z]+ing", ["[a-z]+ing"], ["-E", "[a-z]+ing"]),
    ("date", ["[0-9]{4}-[0-9]{2}-[0-9]{2}"], ["-E", "[0-9]{4}-[0-9]{2}-[0-9]{2}"]),
    ("two words", ["[A-Z][a-z]+ [A-Z][a-z]+"], ["-E", "[A-Z][a-z]+ [A-Z][a-z]+"]),
    ("ERROR.*took", ["ERROR.*took [0-9]{4}ms"], ["-E", "ERROR.*took [0-9]{4}ms"]),
    ("non-ASCII", ["Straße|東京"], ["-E", "Straße|東京"]),
    ("\\w+ word count", ["\\w{12}"], ["-E", "[[:alnum:]_]{12}"]),
]


def best_time(cmd, runs):
    best_cpu = best_wall = None
    out = b""
    for _ in range(runs):
        t0 = time.perf_counter()
        p = subprocess.Popen(cmd, stdout=subprocess.PIPE, stderr=subprocess.DEVNULL)
        out = p.stdout.read()
        p.stdout.close()
        _, _, ru = os.wait4(p.pid, 0)
        p.returncode = 0
        wall = time.perf_counter() - t0
        cpu = ru.ru_utime + ru.ru_stime
        if best_cpu is None or cpu < best_cpu:
            best_cpu = cpu
        if best_wall is None or wall < best_wall:
            best_wall = wall
    return best_cpu, best_wall, out.decode().strip()


def main():
    if len(sys.argv) < 3:
        sys.stderr.write(__doc__)
        return 2
    sv, corpus = sys.argv[1], sys.argv[2]
    runs = int(sys.argv[3]) if len(sys.argv) > 3 else 5
    grep = shutil.which("grep")
    size = os.path.getsize(corpus) / (1024 * 1024)
    ver = subprocess.run([grep, "--version"], stdout=subprocess.PIPE,
                         stderr=subprocess.STDOUT).stdout.decode().splitlines()[0]
    print("corpus: %s (%.1f MB), grep: %s, LANG=%s" % (corpus, size, ver,
                                                       os.environ.get("LANG", "")))
    print("| pattern | sv cpu (s) | grep cpu (s) | sv wall (s) | grep wall (s) | sv count | grep count |")
    print("|---|---:|---:|---:|---:|---:|---:|")
    for name, sargs, gargs in CASES:
        cs_, ws, cs = best_time([sv, "-c"] + sargs + [corpus], runs)
        cg_, wg, cg = best_time([grep, "-c"] + gargs + [corpus], runs)
        print("| `%s` | %.3f | %.3f | %.3f | %.3f | %s | %s |" % (name, cs_, cg_, ws, wg, cs, cg))
    return 0


if __name__ == "__main__":
    sys.exit(main())
