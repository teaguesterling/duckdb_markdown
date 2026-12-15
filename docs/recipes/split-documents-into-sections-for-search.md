# Split documents into sections and search them

Use this when you want one row for each heading, for keyword search or for embeddings.

## Install

```sql
INSTALL markdown FROM community;
LOAD markdown;
INSTALL fts;
LOAD fts;
```

## Make the input

```bash
mkdir -p kb
cat > kb/backup.md <<'EOF'
---
title: Backup
---
# Backup

Copy the database every night.

## Check the copy

Open the copy and count the rows.
EOF
cat > kb/restore.md <<'EOF'
# Restore

Restore the database from a snapshot.

## Restore steps

Stop the writer, then restore the latest copy.
EOF
```

## Query

```sql
CREATE TABLE chunks AS
SELECT filename || '#' || section_id AS id, section_path, title, content::VARCHAR AS body
FROM read_markdown_sections('kb/*.md', filename := true)
WHERE level > 0;

SELECT id, section_path, title FROM chunks ORDER BY id;

PRAGMA create_fts_index('chunks', 'id', 'title', 'body');

SELECT id, round(score, 3) AS score
FROM (SELECT id, fts_main_chunks.match_bm25(id, 'restore copy') AS score FROM chunks)
WHERE score IS NOT NULL
ORDER BY score DESC, id;
```

## Output

```text
┌─────────────────────────────┬───────────────────────┬────────────────┐
│             id              │     section_path      │     title      │
├─────────────────────────────┼───────────────────────┼────────────────┤
│ kb/backup.md#backup         │ backup                │ Backup         │
│ kb/backup.md#check-the-copy │ backup/check-the-copy │ Check the copy │
│ kb/restore.md#restore       │ restore               │ Restore        │
│ kb/restore.md#restore-steps │ restore/restore-steps │ Restore steps  │
└─────────────────────────────┴───────────────────────┴────────────────┘
┌─────────────────────────────┬───────┐
│             id              │ score │
├─────────────────────────────┼───────┤
│ kb/restore.md#restore-steps │ 0.515 │
│ kb/restore.md#restore       │ 0.448 │
│ kb/backup.md#check-the-copy │ 0.202 │
│ kb/backup.md#backup         │ 0.169 │
└─────────────────────────────┴───────┘
```

## Notes and limits

- `level > 0` drops the frontmatter, which is returned as a level-0 section.
- By default a section holds only its own text, not its subsections. `content_mode := 'full'` includes them.
- Sections add `-1`, `-2` to repeated headings in one file, so add the file name to make a unique id.
- The full-text index does not update when the table changes. Create it again after a load.

Combines with: `fts` (a core DuckDB extension).

Tested on DuckDB 2.0.1, markdown 1.11.0 (community build).
