#!/usr/bin/env python3
"""Generate src/unicode_tables.c from Unicode Character Database files.

Usage:
    python3 scripts/gen_unicode.py UCD_DIR > src/unicode_tables.c

UCD_DIR must contain UnicodeData.txt, Scripts.txt, CaseFolding.txt,
PropList.txt and DerivedCoreProperties.txt from the same Unicode version.
They are available from https://www.unicode.org/Public/<version>/ucd/.
The downloaded files are not checked in; only the generated C file is.
"""

import os
import re
import sys

MAX_CP = 0x10FFFF

GC_LONG = {
    "Lu": "Uppercase_Letter", "Ll": "Lowercase_Letter",
    "Lt": "Titlecase_Letter", "Lm": "Modifier_Letter",
    "Lo": "Other_Letter", "Mn": "Nonspacing_Mark",
    "Mc": "Spacing_Mark", "Me": "Enclosing_Mark",
    "Nd": "Decimal_Number", "Nl": "Letter_Number", "No": "Other_Number",
    "Pc": "Connector_Punctuation", "Pd": "Dash_Punctuation",
    "Ps": "Open_Punctuation", "Pe": "Close_Punctuation",
    "Pi": "Initial_Punctuation", "Pf": "Final_Punctuation",
    "Po": "Other_Punctuation", "Sm": "Math_Symbol",
    "Sc": "Currency_Symbol", "Sk": "Modifier_Symbol",
    "So": "Other_Symbol", "Zs": "Space_Separator",
    "Zl": "Line_Separator", "Zp": "Paragraph_Separator",
    "Cc": "Control", "Cf": "Format", "Cs": "Surrogate",
    "Co": "Private_Use", "Cn": "Unassigned",
}

GC_GROUPS = {
    "L": ("Letter", ["Lu", "Ll", "Lt", "Lm", "Lo"]),
    "LC": ("Cased_Letter", ["Lu", "Ll", "Lt"]),
    "M": ("Mark", ["Mn", "Mc", "Me"]),
    "N": ("Number", ["Nd", "Nl", "No"]),
    "P": ("Punctuation", ["Pc", "Pd", "Ps", "Pe", "Pi", "Pf", "Po"]),
    "S": ("Symbol", ["Sm", "Sc", "Sk", "So"]),
    "Z": ("Separator", ["Zs", "Zl", "Zp"]),
    "C": ("Other", ["Cc", "Cf", "Cs", "Co", "Cn"]),
}


def to_ranges(cps):
    out = []
    for cp in sorted(cps):
        if out and out[-1][1] + 1 == cp:
            out[-1][1] = cp
        else:
            out.append([cp, cp])
    return out


def parse_range_file(path):
    """Parse 'XXXX..YYYY ; Value # comment' lines into {value: set}."""
    res = {}
    with open(path, encoding="utf-8") as f:
        for line in f:
            line = line.split("#", 1)[0].strip()
            if not line:
                continue
            fields = [x.strip() for x in line.split(";")]
            rng, val = fields[0], fields[1]
            if ".." in rng:
                a, b = rng.split("..")
                lo, hi = int(a, 16), int(b, 16)
            else:
                lo = hi = int(rng, 16)
            res.setdefault(val, set()).update(range(lo, hi + 1))
    return res


def parse_unicode_data(path):
    gc = {}
    assigned = set()
    first = None
    with open(path, encoding="utf-8") as f:
        for line in f:
            fields = line.rstrip("\n").split(";")
            cp = int(fields[0], 16)
            name, cat = fields[1], fields[2]
            if name.endswith(", First>"):
                first = cp
                continue
            if name.endswith(", Last>"):
                cps = range(first, cp + 1)
            else:
                cps = [cp]
            for c in cps:
                gc.setdefault(cat, set()).add(c)
                assigned.add(c)
    gc["Cn"] = set(range(0, MAX_CP + 1)) - assigned
    return gc


def parse_case_folding(path):
    """Simple case folding: statuses C and S."""
    fold = {}
    with open(path, encoding="utf-8") as f:
        for line in f:
            line = line.split("#", 1)[0].strip()
            if not line:
                continue
            code, status, mapping = [x.strip() for x in line.split(";")[:3]]
            if status not in ("C", "S"):
                continue
            fold[int(code, 16)] = int(mapping, 16)
    # Build orbits: all code points that fold to the same target.
    groups = {}
    for cp, target in fold.items():
        groups.setdefault(target, set()).update((cp, target))
    orbit = []
    for members in groups.values():
        ms = sorted(members)
        for i, cp in enumerate(ms):
            orbit.append((cp, ms[(i + 1) % len(ms)]))
    orbit.sort()
    return orbit


def ident(name):
    return re.sub(r"[^A-Za-z0-9]", "_", name)


def emit_ranges(out, cname, ranges):
    out.append("static const sv_urange %s[] = {" % cname)
    line = "   "
    for lo, hi in ranges:
        item = " {0x%X, 0x%X}," % (lo, hi)
        if len(line) + len(item) > 78:
            out.append(line)
            line = "   "
        line += item
    if line.strip():
        out.append(line)
    out.append("};")


def main():
    if len(sys.argv) != 2:
        sys.stderr.write(__doc__)
        return 2
    ucd = sys.argv[1]
    version = "unknown"
    with open(os.path.join(ucd, "Scripts.txt"), encoding="utf-8") as f:
        m = re.search(r"Scripts-([0-9.]+)\.txt", f.readline())
        if m:
            version = m.group(1)

    gc = parse_unicode_data(os.path.join(ucd, "UnicodeData.txt"))
    scripts = parse_range_file(os.path.join(ucd, "Scripts.txt"))
    props = parse_range_file(os.path.join(ucd, "PropList.txt"))
    derived = parse_range_file(os.path.join(ucd, "DerivedCoreProperties.txt"))
    orbit = parse_case_folding(os.path.join(ucd, "CaseFolding.txt"))

    out = []
    out.append("/* Generated by scripts/gen_unicode.py from Unicode %s data. Do not edit. */" % version)
    out.append("// clang-format off")
    out.append('#include "unicode.h"')
    out.append("")
    out.append('const char sv_unicode_version[] = "%s";' % version)
    out.append("")

    gc_entries = []
    for short in sorted(GC_LONG):
        cname = "gc_" + short
        emit_ranges(out, cname, to_ranges(gc.get(short, set())))
        gc_entries.append((short, cname))
        gc_entries.append((GC_LONG[short], cname))
    for short in sorted(GC_GROUPS):
        long_name, members = GC_GROUPS[short]
        cps = set()
        for m in members:
            cps |= gc.get(m, set())
        cname = "gc_" + short
        emit_ranges(out, cname, to_ranges(cps))
        gc_entries.append((short, cname))
        gc_entries.append((long_name, cname))

    out.append("")
    out.append("const sv_uprop sv_ugc[] = {")
    for name, cname in gc_entries:
        out.append('    {"%s", %s, sizeof(%s) / sizeof(%s[0])},' % (name, cname, cname, cname))
    out.append("};")
    out.append("const size_t sv_ugc_count = sizeof(sv_ugc) / sizeof(sv_ugc[0]);")
    out.append("")

    sc_entries = []
    for name in sorted(scripts):
        cname = "sc_" + ident(name)
        emit_ranges(out, cname, to_ranges(scripts[name]))
        sc_entries.append((name, cname))
    out.append("")
    out.append("const sv_uprop sv_uscript[] = {")
    for name, cname in sc_entries:
        out.append('    {"%s", %s, sizeof(%s) / sizeof(%s[0])},' % (name, cname, cname, cname))
    out.append("};")
    out.append("const size_t sv_uscript_count = sizeof(sv_uscript) / sizeof(sv_uscript[0]);")
    out.append("")

    word = set(derived["Alphabetic"])
    for cat in ("Mn", "Mc", "Me", "Nd", "Pc"):
        word |= gc.get(cat, set())
    word |= props["Join_Control"]
    perl = [
        ("sv_uperl_word", word),
        ("sv_uperl_digit", gc["Nd"]),
        ("sv_uperl_space", props["White_Space"]),
    ]
    for cname, cps in perl:
        rs = to_ranges(cps)
        emit_ranges(out, cname + "_r", rs)
        out.append("const sv_uprop %s = {\"%s\", %s_r, %d};" % (cname, cname[9:], cname, len(rs)))
    out.append("")

    out.append("const sv_ufold sv_ufold_orbit[] = {")
    line = "   "
    for cp, nxt in orbit:
        item = " {0x%X, 0x%X}," % (cp, nxt)
        if len(line) + len(item) > 78:
            out.append(line)
            line = "   "
        line += item
    if line.strip():
        out.append(line)
    out.append("};")
    out.append("const size_t sv_ufold_orbit_count = sizeof(sv_ufold_orbit) / sizeof(sv_ufold_orbit[0]);")
    out.append("// clang-format on")
    sys.stdout.write("\n".join(out) + "\n")
    return 0


if __name__ == "__main__":
    sys.exit(main())
