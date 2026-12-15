# Pull the tables out of documents into one table

Use this when many Markdown files hold the same kind of table.

## Install

```sql
INSTALL markdown FROM community;
LOAD markdown;
```

## Make the input

```bash
mkdir -p stock
cat > stock/north.md <<'EOF'
# North store

| item | qty |
|------|-----|
| apple | 3 |
| pear | 5 |
EOF
cat > stock/south.md <<'EOF'
# South store

Counted on Monday.

| item | qty |
|------|-----|
| fig | 1 |

| who | shift |
|-----|-------|
| ana | early |
EOF
```

## Query

```sql
-- See every table and its headers
SELECT filename, t.table_index, t.headers, t.num_rows
FROM (SELECT filename, unnest(md_extract_tables_json(content)) AS t
      FROM read_markdown('stock/*.md', filename := true))
ORDER BY filename, t.table_index;

-- Stack the tables that have the headers you want
CREATE TABLE stock AS
SELECT parse_filename(filename, true) AS store, r[1] AS item, r[2]::INTEGER AS qty
FROM (SELECT filename, unnest(t.table_data) AS r
      FROM (SELECT filename, unnest(md_extract_tables_json(content)) AS t
            FROM read_markdown('stock/*.md', filename := true))
      WHERE t.headers = ['item', 'qty']);

SELECT * FROM stock ORDER BY store, item;
```

## Output

```text
┌────────────────┬─────────────┬──────────────┬──────────┐
│    filename    │ table_index │   headers    │ num_rows │
├────────────────┼─────────────┼──────────────┼──────────┤
│ stock/north.md │ 0           │ [item, qty]  │ 2        │
│ stock/south.md │ 0           │ [item, qty]  │ 1        │
│ stock/south.md │ 1           │ [who, shift] │ 1        │
└────────────────┴─────────────┴──────────────┴──────────┘
┌───────┬───────┬─────┐
│ store │ item  │ qty │
├───────┼───────┼─────┤
│ north │ apple │ 3   │
│ north │ pear  │ 5   │
│ south │ fig   │ 1   │
└───────┴───────┴─────┘
```

## Notes and limits

- `table_data` holds the body rows as text. Cast each column yourself.
- Filter on `headers` so that a different table in the same file does not mix in.
- `md_extract_table_rows` gives one row for each cell, if the tables do not share a shape.

Tested on DuckDB 2.0.1, markdown 1.11.0 (community build).
