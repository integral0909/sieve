# sieve internals

This document walks through how a pattern becomes a match, in the order the
code runs. File names refer to `src/` unless noted.

## 1. Parsing (`parse.c`)

The parser is a recursive descent parser over the pattern bytes. The pattern
must be valid UTF-8. It keeps the current flags (`i m s x U u`) as state:
`(?i)` changes them until the end of the enclosing group, and `(?i:...)`
changes them only inside the group. Flags are applied while parsing, so the
AST has no flag nodes:

- With `i`, a literal becomes a class of its simple case folding orbit (all
  code points that fold to the same thing, from `CaseFolding.txt` statuses C
  and S). `k` becomes `[Kk\x{212A}]`. Classes are folded the same way before
  they are negated, so `(?i)[^k]` excludes all three.
- `.` becomes a class: everything except `\n`, or everything with `s`.
- `^` and `$` become text or line assertions depending on `m`.
- `\b`, `\w`, `\d`, `\s` use Unicode tables unless `u` is off.

The AST has eight node kinds: empty, literal (one code point), class (sorted
code point ranges; an empty class never matches), look (an assertion), repeat
(min, max, greedy), capture group, concatenation and alternation.
Non-capturing groups disappear during parsing.

Every error has a code, a byte offset and a message. Features that cannot be
matched in linear time (backreferences, look-around, possessive quantifiers,
atomic groups, recursion, conditionals) get `SIEVE_ERR_UNSUPPORTED` and a
message that says so. Nesting deeper than 200 levels and repetition counts
above 1000 are rejected so that stack depth and program size stay bounded.

## 2. Simplification (`ast.c`)

`sv_ast_simplify` flattens nested concatenations and alternations, drops
empty pieces of a concatenation, turns one-code-point classes into literals,
merges neighbouring single-character alternatives (`a|b|c` becomes `[a-c]`;
safe because each consumes exactly one character, so order does not matter),
and removes repetitions of zero-width expressions (`(?:^)*` is empty). It also
answers simple questions used later: can the expression match the empty
string, which assertions does it use, and does every match start at `\A`.

## 3. Literal extraction (`literal.c`)

Three kinds of literal sets are pulled from the simplified AST. A set is a
list of at most 64 byte strings of at most 32 bytes, marked exact or not:

- **Prefixes**: every match starts with one of them. Concatenations are
  handled as cross products until the set grows too large; small classes
  (16 code points or fewer) are expanded, larger ones stop the extraction.
  Exact means the literal is the whole match.
- **Suffixes**: the same from the right.
- **Required**: every match contains one of them. For a concatenation, the
  prefixes of each tail and the required sets of each part are scored (a
  longer shortest literal is better; fewer literals is better) and the best
  is kept. A suffix set also counts.

A set containing the empty string is useless and dropped.

## 4. Compilation (`compile.c`)

The AST is compiled into a Thompson NFA over bytes. Instructions:
`MATCH`, `RANGE lo hi -> next`, `SPARSE` (several disjoint byte ranges, each
with its own next), `SPLIT a b` (try `a` first), `SAVE slot`, `LOOK kind`,
`NOP` and `FAIL`. Fragments are joined with patch lists stored in the
unfilled `next` fields, as in RE2. `NOP`s are bypassed after compilation.

Repetition expands counted forms: `x{2,4}` becomes `xx(x(x)?)?` and
`x{3,}` becomes `xxx+`. The whole regex is wrapped in `SAVE 0 ... SAVE 1`, and
an unanchored entry point is added: a lazy loop over any byte in front of the
anchored start.

**UTF-8 classes.** A class of code points is split into UTF-8 byte sequences
with the method used by RE2 and Rust's regex-syntax: split ranges at the
boundaries between 1-, 2-, 3- and 4-byte encodings, then at points where
the leading bytes differ, until each piece is a sequence of byte ranges.
For example `[\x{800}-\x{FFFF}]` becomes `[E0][A0-BF][80-BF]` and
`[E1-EF][80-BF][80-BF]` (with surrogates removed). The sequences go into a
trie keyed by byte ranges. Forward sequences arrive sorted, so insertion
only looks at the last child. The trie is emitted bottom-up with hash
consing, so identical subtrees become one set of instructions.

**Reverse programs.** Finding where a match starts uses a second program
that reads text backwards: concatenations are reversed, assertions swap
(`^` and `$`, `\A` and `\z`), captures are dropped and UTF-8 sequences are
read last byte first. Reversed sequences rarely have clean common prefixes
(`[80-BF][A0-BF][E0]` and `[80-BF][80-BF][E1-EF]` overlap in the second
position), and a deterministic trie for them can take quadratic time. So the
reverse class is built by reversing every edge of the merged forward
automaton, which gives a small nondeterministic automaton; the NFA engines
and the DFA handle that without trouble.

Byte classes: all byte values that no instruction (and no assertion) can tell
apart are put in one equivalence class. The DFA and one-pass tables have one
column per class instead of 256.

## 5. Engines

All engines answer the same question: the leftmost-first match in
`text[start..end)`, using bytes outside that window only as context for
assertions. Leftmost-first means: among matches starting at the leftmost
possible position, the one found by preferring the first branch of every
`SPLIT` wins. This is what Perl, PCRE, RE2 and Rust do.

### Pike VM (`pikevm.c`)

Simulates the NFA with a list of threads, one per instruction, kept in
priority order in a sparse set. Each thread carries its capture slots, stored
in a table indexed by instruction. Adding a thread follows `SPLIT`, `SAVE`,
`LOOK` and `NOP` with an explicit stack (restoring slots on the way back).
When a thread reaches `MATCH`, all lower-priority threads are dropped. An
unanchored search adds a new lowest-priority thread at each position until a
match is found. While no thread is alive, the prefilter can jump ahead.
Time is O(program size x input length); memory is O(program size x slots).

### Bounded backtracker (`backtrack.c`)

Explores the NFA depth first in priority order, so the first `MATCH` it
reaches is the leftmost-first match. A bitset of visited (instruction,
position) pairs stops it from exploring any pair twice, which bounds the work
by the same product as the Pike VM. The bitset is limited to 256 KiB, so the
backtracker only runs when program size x window length fits. It is faster
than the Pike VM because it does not copy capture slots for every thread.

### Lazy DFA (`dfa.c`)

A DFA state is the ordered list of NFA instructions reached after reading
some bytes, plus a few flags: was the previous byte a word byte, a newline,
or is this the start of the text. States are made when first needed and kept
in a hash table; transitions are a table of `states x byte classes`.

To give assertions such as `$` and `\b` a look at the next byte, matches are
reported one byte late (as in RE2): the transition on byte `b` computes the
epsilon closure of the source state with `b` as the "next byte", records
whether `MATCH` was reached (a match ending just before `b`), and then
follows `b`. At the end of the window one extra closure is computed with the
real next byte, or end-of-text, as context.

Leftmost-first is kept by cutting the closure at `MATCH`, which also drops
the unanchored loop, so the DFA stops starting new matches once one is
found. The forward DFA runs until the state dies and returns the end of the
last match it saw.

The cache has a byte budget (2 MiB per DFA). When it is full, it is cleared
and the search continues from a copy of the current state. If it is cleared
more than three times in one search and fewer than ten bytes per state were
scanned since the last clear, the DFA gives up and the meta engine runs an
NFA engine instead. The DFA also gives up when a Unicode word boundary is
next to a non-ASCII byte, because deciding it needs the whole code point,
not one byte.

When the DFA is in the unanchored start state (no match in progress), it
calls the prefix prefilter to skip to the next candidate position and
restarts there with the right look-behind context.

The **reverse DFA** runs the reverse program from the match end backwards,
anchored, without the leftmost-first cut (it wants the longest match), and
returns the smallest start position it reaches. That is the start of the
leftmost-first match, because no match can start further left.

### One-pass DFA (`onepass.c`)

Some regexes never need more than one thread in an anchored search: at every
point, the next byte picks the path. `(\d+)-(\d+)` is one of them; `(a|ab)c`
is not. The builder walks the closure of every instruction that can follow a
byte, records for each byte class the target, the capture slots set and the
assertions checked on the way, and gives up if two paths reach the same byte
class or the same instruction. The result is a table that fills captures in
one pass with one lookup per byte. A match found on the way is remembered,
and the search goes on only if the path for the next byte has higher
priority than that match.

### Meta engine (`regex.c`)

For each search:

1. If the regex is a single literal string, use `memmem` and stop.
2. If a required literal is missing from a large window, report no match.
3. Run the forward DFA (with the prefilter) to find the match end, then the
   reverse DFA to find the start. Without captures, that is the answer.
4. For captures, run an anchored search over exactly that span: the one-pass
   DFA if the regex is one-pass, otherwise the backtracker if the span is
   small enough, otherwise the Pike VM.
5. If a DFA gave up, run the backtracker or the Pike VM over the whole
   window.

`sieve_search` also drops empty matches that fall inside a UTF-8 encoded
character and searches again from the next byte. A yes/no search
(`SIEVE_EARLIEST`) stops at the first match seen, except for regexes that can
match the empty string, where it does the full search so that the same
filter applies.

## 6. Prefilters (`prefilter.c`)

- One byte: libc `memchr`.
- Two or three bytes: a SWAR loop that loads 8 bytes into a 64-bit word and
  uses the "has zero byte" trick on `word ^ (byte * 0x0101...)`.
- One literal: scan for its rarest byte (by a fixed frequency ranking) with
  `memchr`, then compare.
- More literals: an Aho-Corasick automaton built as a full DFA over byte
  classes. Transitions store row offsets, with the sign bit marking states
  where a literal ends. When the first bytes of the literals are few and rare,
  the root state skips ahead with a byte scan.

A prefilter returns a position at or before the next real candidate, never
after it. Aho-Corasick finds where the first literal occurrence *ends*;
any occurrence ends at or after that point, so it starts at or after
`end - longest literal`, which is what gets returned.

## 7. API extras (`api.c`)

`sieve_replace` iterates matches and expands `$N`, `${N}`, `$name`, `${name}`
and `$$`. Regex sets compile all patterns into one program whose `MATCH`
instructions carry the pattern index, and run it through the Pike VM in a
mode that never cuts threads and marks every `MATCH` it reaches.

## 8. The sv tool (`tool/`)

The main thread walks directories (sorted, skipping hidden entries, `.git`,
symbolic links and anything matched by `.gitignore`/`.ignore` rules and `-g`
globs) and puts files on a queue. Worker threads, each with its own search
cache, read whole files and search them; results go into per-file buffers
that are printed strictly in queue order.

The regex is compiled with `(?m)`. To find matching lines, sv searches the
whole buffer for the next match (or, if the regex has a required literal,
for the next occurrence of that literal), takes the line around it, and
confirms the line with a search bounded to it. That keeps a match from
spanning lines and still skips non-matching text at full speed. When the
regex is just a set of literals, the literal occurrence itself is the match
and no confirmation is needed. Inverted search caches the next matching
line so that each line is not searched again.

## 9. Testing tools

- `tests/ref.c` is the reference matcher: plain recursive backtracking over
  the unsimplified AST with continuations, on decoded code points. It shares
  only the assertion helper with the library.
- `tests/fuzz_diff.c` generates random patterns from a small grammar and
  random inputs from a small alphabet that includes multi-byte characters
  and an invalid byte.
- `tests/harness.c` formats iteration results in the table format, for any
  engine, so that engines can be compared as strings.
