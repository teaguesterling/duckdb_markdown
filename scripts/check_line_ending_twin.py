#!/usr/bin/env python3
"""Check that a document with mixed CR, LF and CRLF endings reads as its LF twin.

WHY THIS IS A SCRIPT AND NOT A TEST. The documents are random, built from a fixed
seed in Python, and the compare needs the built CLI. A .test file would hold 20,000
literals. It runs in a few seconds, so it can run in `make check` and in CI.

WHY RANDOM. Three fixes in a row (#132 R1) each closed the shapes a reviewer had
found and missed the next one: the writer of the #120 pre-pass empties the fence
lines of a div, and an emptied line next to another line ending can join into a
CRLF, so cmark counts one line fewer. A hand-written case lists the shapes someone
already knew. This lists shapes nobody did.

THE ORACLE. The LF twin of a document is the same text with every CRLF and every
bare CR replaced by LF. Both must give the same blocks, compared as the whole
output, not as one field. A document that is already all LF is its own twin and
passes, so the check also counts the documents that really had a CR in them: a
generator that stopped making them would pass for the wrong reason.

Exit 0 only when every set has 0 mismatches. A crash, an empty reply or a count
that does not match prints and exits 1: no output is not a pass.

Override the binaries as check_conformance.py does:
  DUCKDB_BIN=<duckdb CLI>  MARKDOWN_EXTENSION=<markdown.duckdb_extension>
"""
import os
import random
import re
import subprocess
import sys

REPO = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
EXT = os.environ.get("MARKDOWN_EXTENSION") or os.path.join(
    REPO, "build/release/extension/markdown/markdown.duckdb_extension")
DUCKDB = os.environ.get("DUCKDB_BIN") or os.path.join(REPO, "build/release/duckdb")

ENDS = ["\n", "\r", "\r\n"]
SEED = 132

# (name, document count, line fragments). d1 and d2 are div fences and attribute
# headings, the shapes behind the R1 residual; d3 is the rest of the block kinds,
# to see whether an ending change moves anything that is not a div.
SETS = [
    ("d1", 20000, [":::", "::: {x=1}", "::: {y=2}", "# A {k=1}", "# B", "# C", "text", "para {k=3}"]),
    ("d2", 20000, [":::", "::: {x=1}", "::: {y=2}", "# A {k=1}", "# C {m=2}"]),
    ("d3", 5000, ["# A {k=1}", "# B", "# C", "code", "    indented", "1. one", "- item", "> quote",
                  "~~~", " ", ":::", "::: {x=1}", "text"]),
]


def documents(seed, count, frags):
    rng = random.Random(seed)
    for _ in range(count):
        doc = ""
        n = rng.randint(2, 8)
        for j in range(n):
            doc += rng.choice(frags)
            if j < n - 1 or rng.random() < 0.7:
                doc += rng.choice(ENDS)
        yield doc


def run_set(name, seed, count, frags):
    rows = ",".join("(%d,'%s')" % (i, d.encode().hex())
                    for i, d in enumerate(documents(seed, count, frags)))
    sql = f"""
LOAD '{EXT}';
CREATE MACRO sig(md) AS CAST(parse_markdown_to_duck_blocks(md) AS VARCHAR);
CREATE TABLE d AS SELECT * FROM (VALUES {rows}) t(id, h);
CREATE TABLE r AS SELECT id, decode(from_hex(h)) AS md,
    replace(replace(decode(from_hex(h)), E'\\r\\n', E'\\n'), E'\\r', E'\\n') AS lf FROM d;
SELECT 'RESULT', count(*), count(*) FILTER (WHERE sig(md) <> sig(lf)),
       count(*) FILTER (WHERE md <> lf) FROM r;
SELECT 'FIRST', replace(replace(md, E'\\r', '<CR>'), E'\\n', '<LF>') FROM r
    WHERE sig(md) <> sig(lf) ORDER BY length(md), id LIMIT 5;
"""
    p = subprocess.run([DUCKDB, "-unsigned", "-noheader", "-list", "-no-agent"],
                       input=sql, capture_output=True, text=True)
    out = p.stdout
    m = re.search(r"^RESULT\|(\d+)\|(\d+)\|(\d+)$", out, re.M)
    if p.returncode != 0 or not m:
        print(f"{name}: FAILED to run (rc={p.returncode})\n{out}{p.stderr}")
        return False
    docs, bad, mixed = map(int, m.groups())
    ok = docs == count and bad == 0 and mixed > 0
    print(f"{name}: {docs} documents, {mixed} with a CR, {bad} differ from the LF twin"
          f"{'' if ok else '  <-- FAIL'}")
    for line in re.findall(r"^FIRST\|(.*)$", out, re.M):
        print(f"    {line}")
    return ok


def main():
    results = [run_set(n, SEED, c, f) for n, c, f in SETS]
    if not all(results):
        print("FAILED: a mixed-ending document did not read as its LF twin")
        return 1
    print("ok: every mixed-ending document read as its LF twin")
    return 0


if __name__ == "__main__":
    sys.exit(main())
