# Find broken links in a docs folder

Use this to check relative links, anchors and wikilinks before you publish.

## Install

```sql
INSTALL markdown FROM community;
LOAD markdown;
```

## Make the input

```bash
mkdir -p docs/guide
cat > docs/index.md <<'EOF'
# Index

Start with [setup](guide/setup.md). See [gone](guide/missing.md),
[steps](guide/setup.md#steps), [bad anchor](guide/setup.md#teardown),
[web](https://example.com), [[setup]] and [[nope]].

Write `[x](fake.md)` to make a link.
EOF
cat > docs/guide/setup.md <<'EOF'
# Setup

Back to [the index](../index.md).

## Steps

Run it, then see [the steps](#steps).
EOF
```

## Query

```sql
CREATE TABLE files AS SELECT filename AS path FROM read_text('docs/**/*.md');
CREATE TABLE anchors AS
SELECT filename AS path, section_id FROM read_markdown_sections('docs/**/*.md', filename := true);

-- Relative links, resolved from the folder of the file
CREATE TABLE links AS
SELECT filename, l.line_number, l.url,
       split_part(l.url, '#', 1) AS target,
       nullif(split_part(l.url, '#', 2), '') AS anchor,
       CASE WHEN split_part(l.url, '#', 1) = '' THEN filename   -- same-file anchor
            ELSE regexp_replace(replace(parse_dirpath(filename) || '/' || split_part(l.url, '#', 1), '/./', '/'),
                                '[^/]+/\.\./', '', 'g')
       END AS resolved
FROM (SELECT filename, unnest(md_extract_links(content)) AS l
      FROM read_markdown('docs/**/*.md', filename := true))
WHERE NOT regexp_matches(l.url, '^[a-z]+:');

SELECT filename, line_number, url,
       CASE WHEN f.path IS NULL THEN 'missing file' ELSE 'missing anchor' END AS problem
FROM links
LEFT JOIN files f ON f.path = links.resolved
LEFT JOIN anchors a ON a.path = links.resolved AND a.section_id = links.anchor
WHERE f.path IS NULL OR (links.anchor IS NOT NULL AND a.section_id IS NULL)
ORDER BY filename, line_number, url;

-- Wikilinks must match a file name
SELECT filename, w.target, w.line_number
FROM (SELECT filename, unnest(md_extract_wikilinks(content)) AS w
      FROM read_markdown('docs/**/*.md', filename := true))
WHERE w.target NOT IN (SELECT parse_filename(path, true) FROM files)
ORDER BY filename, w.target;
```

## Output

```text
┌───────────────┬─────────────┬─────────────────────────┬────────────────┐
│   filename    │ line_number │           url           │    problem     │
├───────────────┼─────────────┼─────────────────────────┼────────────────┤
│ docs/index.md │ 3           │ guide/missing.md        │ missing file   │
│ docs/index.md │ 4           │ guide/setup.md#teardown │ missing anchor │
└───────────────┴─────────────┴─────────────────────────┴────────────────┘
┌───────────────┬────────┬─────────────┐
│   filename    │ target │ line_number │
├───────────────┼────────┼─────────────┤
│ docs/index.md │ nope   │ 5           │
└───────────────┴────────┴─────────────┘
```

## Notes and limits

- `md_extract_links` skips links inside code. `md_extract_wikilinks` does not skip code blocks.
- The path rewrite handles `./` and one `../` step. A link with `../../` is reported as missing, so check those by hand.
- A link that starts with `/` (for example `/docs/x.md`), a link with a `?query`, and a path with `%20` are also reported as missing, even when the file exists. Check those by hand.
- Anchors are compared with `section_id`, which follows pandoc's rule.

Tested on DuckDB 2.0.1, markdown 1.11.0 (community build).
