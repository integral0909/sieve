"""End-to-end tests for the sv command line tool.

Usage: python3 tests/test_sv.py PATH_TO_SV

Builds a small directory tree in a temporary directory and checks sv's
output. Paths in the output are normalized to '/' so the tests also run
on Windows.
"""

import os
import shutil
import subprocess
import sys
import tempfile

SV = None
FAILURES = 0
CHECKS = 0


def write(root, rel, data):
    path = os.path.join(root, *rel.split("/"))
    os.makedirs(os.path.dirname(path), exist_ok=True)
    mode = "wb" if isinstance(data, bytes) else "w"
    kwargs = {} if isinstance(data, bytes) else {"encoding": "utf-8", "newline": "\n"}
    with open(path, mode, **kwargs) as f:
        f.write(data)


def run(args, cwd, stdin=None):
    p = subprocess.run(
        [SV] + args,
        cwd=cwd,
        input=stdin if stdin is not None else b"",
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        timeout=60,
    )
    out = p.stdout.decode("utf-8", "replace").replace("\r\n", "\n").replace("\\", "/")
    err = p.stderr.decode("utf-8", "replace").replace("\\", "/")
    return p.returncode, out, err


def check(name, args, cwd, want_out, want_code=0, stdin=None, contains=None):
    global FAILURES, CHECKS
    CHECKS += 1
    code, out, err = run(args, cwd, stdin)
    ok = code == want_code
    if want_out is not None and out != want_out:
        ok = False
    if contains is not None and contains not in out + err:
        ok = False
    if not ok:
        FAILURES += 1
        print("FAIL %s: sv %s" % (name, " ".join(args)))
        print("  exit %d (want %d)" % (code, want_code))
        print("  got:\n" + "".join("    | " + l + "\n" for l in out.split("\n")))
        if want_out is not None:
            print("  want:\n" + "".join("    | " + l + "\n" for l in want_out.split("\n")))
        if err:
            print("  stderr: " + err)


def build_tree(root):
    write(root, ".gitignore", "build/\n*.log\n!keep.log\n/rootonly.txt\n")
    write(root, "src/main.c", "int main(void) {\n    return foo(1);\n}\n")
    write(root, "src/util.c", "/* foo bar */\nstatic int foo(int x) { return x; }\n")
    write(root, "src/.gitignore", "gen_*.c\n")
    write(root, "src/gen_table.c", "int foo_table[];\n")
    write(root, "src/deep/rootonly.txt", "foo deep\n")
    write(root, "rootonly.txt", "foo root\n")
    write(root, "notes.txt", "alpha\nbeta foo\ngamma\ndelta\nepsilon foo bar\nzeta\neta\ntheta foo\n")
    write(root, "build/out.txt", "foo in build\n")
    write(root, "a.log", "foo log\n")
    write(root, "keep.log", "foo keep\n")
    write(root, ".hidden/h.txt", "foo hidden\n")
    write(root, "bin.dat", b"bin\x00foo\n")
    write(root, "unicode.txt", "café ÉTÉ\nαβγ word\nnaïve\n")
    write(root, "regex.txt", "a.b\naxb\n(x)\n")


def main():
    global SV
    if len(sys.argv) != 2:
        print(__doc__)
        return 2
    SV = os.path.abspath(sys.argv[1])
    root = tempfile.mkdtemp(prefix="sv-test-")
    try:
        build_tree(root)
        tests(root)
    finally:
        shutil.rmtree(root, ignore_errors=True)
    print("sv tests: %d checks, %d failures" % (CHECKS, FAILURES))
    return 1 if FAILURES else 0


def tests(root):
    check("basic", ["-n", "-j1", "foo", "."], root,
          "Binary file ./bin.dat matches\n"
          "./keep.log:1:foo keep\n"
          "./notes.txt:2:beta foo\n"
          "./notes.txt:5:epsilon foo bar\n"
          "./notes.txt:8:theta foo\n"
          "./src/deep/rootonly.txt:1:foo deep\n"
          "./src/main.c:2:    return foo(1);\n"
          "./src/util.c:1:/* foo bar */\n"
          "./src/util.c:2:static int foo(int x) { return x; }\n")
    # Several threads give the same, ordered output.
    _, one, _ = run(["-n", "-j1", "foo", "."], root)
    check("threads", ["-n", "-j4", "foo", "."], root, one)
    check("files", ["--files", "."], root,
          "./bin.dat\n./keep.log\n./notes.txt\n./regex.txt\n./src/deep/rootonly.txt\n"
          "./src/main.c\n./src/util.c\n./unicode.txt\n")
    check("hidden", ["-l", "--hidden", "foo", "."], root,
          "./.hidden/h.txt\n./bin.dat\n./keep.log\n./notes.txt\n./src/deep/rootonly.txt\n"
          "./src/main.c\n./src/util.c\n")
    check("no-ignore", ["-c", "--no-ignore", "foo", "."], root,
          "./a.log:1\n./bin.dat:1\n./build/out.txt:1\n./keep.log:1\n./notes.txt:3\n"
          "./regex.txt:0\n./rootonly.txt:1\n./src/deep/rootonly.txt:1\n./src/gen_table.c:1\n"
          "./src/main.c:1\n./src/util.c:2\n./unicode.txt:0\n")
    check("single file", ["foo", "notes.txt"], root, "beta foo\nepsilon foo bar\ntheta foo\n")
    check("with filename", ["-H", "-n", "zeta", "notes.txt"], root, "notes.txt:6:zeta\n")
    check("two files", ["alpha", "notes.txt", "keep.log"], root, "notes.txt:alpha\n")
    check("no match", ["nothing-here", "notes.txt"], root, "", 1)
    check("missing file", ["foo", "missing.txt"], root, "", 2, contains="missing.txt")
    check("regex error", ["a(b", "notes.txt"], root, "", 2, contains="unclosed group")
    check("unsupported", ["(?=x)", "notes.txt"], root, "", 2, contains="look-around")
    check("count", ["-c", "foo", "notes.txt"], root, "3\n")
    check("invert", ["-v", "-n", "foo|ta$", "notes.txt"], root, "1:alpha\n3:gamma\n")
    check("invert count", ["-v", "-c", "foo", "notes.txt"], root, "5\n")
    check("ignore case", ["-i", "ÉTÉ|CAFÉ", "unicode.txt"], root, "café ÉTÉ\n")
    check("unicode class", ["-o", "\\p{Greek}+", "unicode.txt"], root, "αβγ\n")
    check("word", ["-w", "-n", "word|na", "unicode.txt"], root, "2:αβγ word\n")
    check("fixed", ["-F", "a.b", "regex.txt"], root, "a.b\n")
    check("regex dot", ["a.b", "regex.txt"], root, "a.b\naxb\n")
    check("fixed parens", ["-F", "-w", "(x)", "regex.txt"], root, "", 1)
    check("fixed parens 2", ["-F", "(x)", "regex.txt"], root, "(x)\n")
    check("only matching", ["-o", "-n", "fo+|ba.", "notes.txt"], root,
          "2:foo\n5:foo\n5:bar\n8:foo\n")
    check("max count", ["-m", "2", "foo", "notes.txt"], root, "beta foo\nepsilon foo bar\n")
    check("files with matches", ["-l", "foo", "notes.txt", "keep.log", "regex.txt"], root,
          "notes.txt\nkeep.log\n")
    check("quiet", ["-q", "foo", "notes.txt"], root, "", 0)
    check("quiet no match", ["-q", "nope", "notes.txt"], root, "", 1)
    check("context", ["-n", "-C1", "epsilon|theta", "notes.txt"], root,
          "4-delta\n5:epsilon foo bar\n6-zeta\n7-eta\n8:theta foo\n")
    check("context separator", ["-n", "-A1", "alpha|^eta$", "notes.txt"], root,
          "1:alpha\n2-beta foo\n--\n7:eta\n8-theta foo\n")
    check("before context", ["-B2", "gamma", "notes.txt"], root, "alpha\nbeta foo\ngamma\n")
    check("after at end", ["-A3", "theta", "notes.txt"], root, "theta foo\n")
    check("multiple -e", ["-e", "alpha", "-e", "zeta", "notes.txt"], root, "alpha\nzeta\n")
    check("glob include", ["-g", "*.c", "-l", "foo", "."], root, "./src/main.c\n./src/util.c\n")
    check("glob exclude", ["-g", "!*.txt", "-g", "!*.dat", "-l", "foo", "."], root,
          "./keep.log\n./src/main.c\n./src/util.c\n")
    check("glob path", ["-g", "src/*.c", "-l", "foo", "."], root, "./src/main.c\n./src/util.c\n")
    check("binary text", ["-a", "-c", "foo", "bin.dat"], root, "1\n")
    check("binary list", ["-l", "foo", "bin.dat"], root, "bin.dat\n")
    check("color", ["--color=always", "beta", "notes.txt"], root,
          "\x1b[1;31mbeta\x1b[0m foo\n")
    check("color never", ["--color=never", "beta", "notes.txt"], root, "beta foo\n")
    check("stdin", ["-n", "b"], root, "2:b\n", stdin=b"a\nb\nc\n")
    check("stdin no trailing newline", ["c$"], root, "c\n", stdin=b"a\nb\nc")
    check("anchors per line", ["-c", "^[a-z]+$", "notes.txt"], root, "5\n")
    check("empty pattern", ["-c", "", "notes.txt"], root, "8\n")
    check("newline never matches", ["-c", "a\\nb", "notes.txt"], root, "0\n", 1)
    check("crlf", ["-c", "x$"], root, "0\n", 1, stdin=b"x\r\n")
    check("bundled flags", ["-in", "BETA", "notes.txt"], root, "2:beta foo\n")
    check("attached value", ["-A1", "delta", "notes.txt"], root, "delta\nepsilon foo bar\n")


if __name__ == "__main__":
    sys.exit(main())
