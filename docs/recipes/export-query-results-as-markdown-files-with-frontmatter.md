# Export query results as Markdown files with frontmatter

Use this when each row of a result must become its own note or page.

## Install

```sql
INSTALL markdown FROM community;
LOAD markdown;
```

## Make the input

```bash
cat > notes.csv <<'EOF'
slug,title,owner,body
backup,Backup runbook,ana,Copy the data every night.
restore,Restore runbook,ben,"Stop the writer, then restore."
EOF
```

## Query

```sql
-- One block for the frontmatter, one for the heading, one for the text.
COPY (
  SELECT n.slug, 'block' AS kind, b.element_type, b.content, 1 AS level,
         b.encoding, b.attributes, b.element_order
  FROM read_csv('notes.csv') AS n,
  LATERAL (VALUES
    ('metadata', 'title: ' || n.title || chr(10) || 'owner: ' || n.owner, 'yaml',
     map {'role': 'frontmatter'}, 0),
    ('heading', n.title, 'text', map {'heading_level': '1'}, 1),
    ('paragraph', n.body, 'text', map {}::MAP(VARCHAR, VARCHAR), 2)
  ) AS b(element_type, content, encoding, attributes, element_order)
  ORDER BY n.slug, b.element_order
) TO 'out' (FORMAT markdown, markdown_mode 'blocks', PARTITION_BY (slug));

-- One file for each slug
SELECT filename, content FROM read_text('out/*/*.md') ORDER BY filename;

-- The frontmatter reads back
SELECT filename, metadata FROM read_markdown('out/*/*.md', filename := true) ORDER BY filename;
```

## Output

```text
┌────────────────────────────┬─────────────────────────────────────────────────────────────────────────────────────────────────────────┐
│          filename          │                                                 content                                                 │
├────────────────────────────┼─────────────────────────────────────────────────────────────────────────────────────────────────────────┤
│ out/slug=backup/data_0.md  │ ---\ntitle: Backup runbook\nowner: ana\n---\n\n# Backup runbook\n\nCopy the data every night.\n\n       │
│ out/slug=restore/data_0.md │ ---\ntitle: Restore runbook\nowner: ben\n---\n\n# Restore runbook\n\nStop the writer, then restore.\n\n │
└────────────────────────────┴─────────────────────────────────────────────────────────────────────────────────────────────────────────┘
┌────────────────────────────┬────────────────────────────────────┐
│          filename          │              metadata              │
├────────────────────────────┼────────────────────────────────────┤
│ out/slug=backup/data_0.md  │ {owner=ana, title=Backup runbook}  │
│ out/slug=restore/data_0.md │ {owner=ben, title=Restore runbook} │
└────────────────────────────┴────────────────────────────────────┘
```

## Notes and limits

- `PARTITION_BY (slug)` writes `out/slug=<value>/data_0.md`. Rename the files if you need other names.
- The frontmatter is the text you build. Quote a value that has a `:` or a `#` in it, or it is not valid YAML.
- The `frontmatter` option of `COPY` writes the same text into every file, so it cannot hold per-row values.

Tested on DuckDB 2.0.1, markdown 1.11.0 (community build).
