# Query the frontmatter of a folder of notes

Use this to list the frontmatter of each note as columns. Then filter the rows by owner, tag or review date with a `WHERE` clause.

## Install

```sql
INSTALL markdown FROM community;
LOAD markdown;
INSTALL yaml FROM community;
LOAD yaml;
```

## Make the input

```bash
mkdir -p notes
cat > notes/backup.md <<'EOF'
---
title: Backup runbook
owner: ana
tags: [ops, backup]
reviewed: 2026-01-15
---
# Backup runbook

See [restore](restore.md).
EOF
cat > notes/restore.md <<'EOF'
---
title: Restore runbook
owner: ben
tags: [ops]
reviewed: 2026-11-30
---
# Restore runbook

Steps follow.
EOF
cat > notes/scratch.md <<'EOF'
# Scratch

No frontmatter here.
EOF
```

## Query

```sql
WITH docs AS (
  SELECT filename, yaml_to_json(yaml(md_extract_frontmatter(content))) AS fm
  FROM read_markdown('notes/*.md', filename := true)
)
SELECT filename, fm->>'title' AS title, fm->>'owner' AS owner,
       from_json(fm->'tags', '["VARCHAR"]') AS tags,
       (fm->>'reviewed')::DATE AS reviewed
FROM docs
ORDER BY reviewed NULLS FIRST;
```

## Output

```text
┌──────────────────┬─────────────────┬───────┬───────────────┬────────────┐
│     filename     │      title      │ owner │     tags      │  reviewed  │
├──────────────────┼─────────────────┼───────┼───────────────┼────────────┤
│ notes/scratch.md │ NULL            │ NULL  │ NULL          │ NULL       │
│ notes/backup.md  │ Backup runbook  │ ana   │ [ops, backup] │ 2026-01-15 │
│ notes/restore.md │ Restore runbook │ ben   │ [ops]         │ 2026-11-30 │
└──────────────────┴─────────────────┴───────┴───────────────┴────────────┘
```

## Notes and limits

- `md_extract_frontmatter` returns the raw text. The `yaml` extension parses it.
- `md_extract_metadata` splits each line at the first colon. It returns a list such as `[ops, backup]` as one string.
- A note without frontmatter gives a row of `NULL` values. It is not dropped.
- To filter, add a clause before `ORDER BY`, for example `WHERE owner = 'ana'`. A note without frontmatter has a `NULL` owner, so it is dropped by that filter.

Combines with: `yaml`.

Tested on DuckDB 2.0.1, markdown 1.11.0, yaml 1.12.3 (community builds).
