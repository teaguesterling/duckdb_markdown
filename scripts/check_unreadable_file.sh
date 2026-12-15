#!/usr/bin/env bash
# An unreadable markdown file must stop the call and be named, for every reader.
# sqllogictest cannot chmod, so this runs the shell. It must run as a normal
# user: root reads a mode-000 file anyway.
#   usage: scripts/check_unreadable_file.sh [path/to/duckdb [path/to/markdown.duckdb_extension]]
set -u
BIN=${1:-build/release/duckdb}
EXT=${2:-build/release/extension/markdown/markdown.duckdb_extension}
duckdb() { "$BIN" -no-agent -unsigned -c "LOAD '$EXT'" "$@"; }
[ "$(id -u)" -ne 0 ] || { echo "run as a non-root user" >&2; exit 2; }
D=$(mktemp -d); trap 'chmod -R u+rwx "$D"; rm -rf "$D"' EXIT
printf '# Good\n\ntext\n' > "$D/good.md"
printf '# Secret\n\ntext\n' > "$D/locked.md"
chmod 000 "$D/locked.md"
fail=0
check() { # name, sql: must fail with an error that names locked.md
  out=$(duckdb -c "$2" 2>&1); rc=$?
  if [ $rc -ne 0 ] && grep -q 'locked\.md' <<<"$out"; then echo "ok   $1"
  else echo "FAIL $1 (rc=$rc): $out" | head -3; fail=1; fi
}
for f in read_markdown read_markdown_sections read_markdown_blocks; do
  check "$f single file" "SELECT count(*) FROM $f('$D/locked.md');"
  check "$f glob"        "SELECT count(*) FROM $f('$D/*.md');"
  check "$f list"        "SELECT count(*) FROM $f(['$D/good.md','$D/locked.md']);"
done
# The good file alone still reads.
out=$(duckdb -noheader -list -c "SELECT count(*) > 0 FROM read_markdown_blocks('$D/good.md');" 2>&1)
[ "$out" = "true" ] && echo "ok   good file reads" || { echo "FAIL good file: $out"; fail=1; }
exit $fail
