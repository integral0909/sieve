#!/usr/bin/env python3
"""Generate a deterministic text corpus for benchmarks.

Usage: python3 bench/gen_corpus.py OUT_FILE [SIZE_MB]

The text mixes English-like prose, names, dates, numbers, log lines and
some non-ASCII words. The same seed always gives the same bytes.
"""

import random
import sys

WORDS = (
    "the of and to in a is that for it as was with be by on not he I this are or his "
    "from at which but have an they you were her she there would their we him been has "
    "when who will more no if out so said what up its about into than them can only other "
    "new some could time these two may then do first any my now such like our over man me "
    "even most made after also did many before must through back years where much your way "
    "well down should because each just those people how too little state good very make "
    "world still own see men work long get here between both life being under never day "
    "same another know while last might us great old year off come since against go came "
    "right used take three running looking thinking walking reading writing nothing "
    "something morning evening building string thing during"
).split()
NAMES = ["Sherlock", "Holmes", "Watson", "Irene", "Adler", "Moriarty", "Lestrade",
         "Hudson", "Mycroft", "Baker"]
UNICODE = ["café", "naïve", "Straße", "Ελλάδα", "東京", "Ωmega", "résumé", "jalapeño"]
LEVELS = ["INFO", "WARN", "ERROR", "DEBUG"]


def sentence(r):
    n = r.randint(6, 18)
    out = []
    for i in range(n):
        x = r.random()
        if x < 0.04:
            out.append(r.choice(NAMES))
        elif x < 0.05:
            out.append(r.choice(UNICODE))
        else:
            out.append(r.choice(WORDS))
    s = " ".join(out)
    return s[0].upper() + s[1:] + r.choice([".", ".", ".", "?", "!"])


def line(r):
    x = r.random()
    if x < 0.08:
        return "%04d-%02d-%02d %02d:%02d:%02d %s request id=%d took %dms" % (
            r.randint(2000, 2026), r.randint(1, 12), r.randint(1, 28), r.randint(0, 23),
            r.randint(0, 59), r.randint(0, 59), r.choice(LEVELS), r.randint(1, 99999),
            r.randint(1, 5000))
    if x < 0.12:
        return "    let %s_%d = compute(%s, %d);" % (
            r.choice(WORDS), r.randint(0, 99), r.choice(WORDS), r.randint(0, 999))
    if x < 0.15:
        return ""
    return " ".join(sentence(r) for _ in range(r.randint(1, 3)))


def main():
    if len(sys.argv) < 2:
        sys.stderr.write(__doc__)
        return 2
    size = int(float(sys.argv[2]) * 1024 * 1024) if len(sys.argv) > 2 else 32 * 1024 * 1024
    r = random.Random(20261204)
    total = 0
    with open(sys.argv[1], "w", encoding="utf-8", newline="\n") as f:
        while total < size:
            chunk = "\n".join(line(r) for _ in range(1000)) + "\n"
            f.write(chunk)
            total += len(chunk.encode("utf-8"))
    return 0


if __name__ == "__main__":
    sys.exit(main())
