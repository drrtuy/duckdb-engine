# Collation Mapping: MariaDB → DuckDB

## Overview

MariaDB and DuckDB have fundamentally different collation systems. MariaDB uses per-charset collations based on UCA (Unicode Collation Algorithm) weight tables at specific Unicode versions. DuckDB stores all strings as UTF-8 internally and provides collation via two mechanisms:

- **Built-in collations** — `NOCASE` (applies `lower()`), `NOACCENT` (strips diacritics), `NFC` (Unicode normalization). These are combinable: `NOCASE.NOACCENT`.
- **ICU locale collations** (from the ICU extension) — one per ICU locale (e.g. `de`, `en_us`, `fr`, `zh`). These use proper UCA via ICU but are not combinable with the built-in collations.

Additionally, DuckDB registers `icu_noaccent` with the ICU tag `und-u-ks-level1-kc-true` (primary strength + case level), providing accent-insensitive, case-insensitive comparison via the full UCA algorithm.

## Current Mapping

The mapping is implemented in `duckdb_charset_collation.cc` (`get_duckdb_collation()`). It is applied in two places:

1. **DDL** (`ddl_convertor.cc`) — VARCHAR columns get `COLLATE <collation>` appended based on the column's `CHARSET_INFO`.
2. **Session context** (`duckdb_context.cc`) — each DuckDB connection's `default_collation` is set from the MariaDB session's `collation_connection`.

DuckDB applies a column collation to comparisons but not to `PRIMARY KEY`/`UNIQUE` checks, which compare bytes. For a primary key with text that is not of a `_bin` collation of utf8, `ddl_convertor.cc` (`pk_index_exprs()`) therefore creates a unique index over `mariadb_text_key(column, collation)` instead of the constraint: the sort key of MariaDB, or its MD5 if that is shorter. Other DuckDB programs do not have this function. They can open the file and read the table, but for a table with this index a condition on the key, `INSERT` and `UPDATE` fail there, and so does `CHECKPOINT` if the WAL has changes to the index, until `DROP INDEX mdb_pk_<table>`. Online compaction leaves such a table out, as every table with an index. A `_bin` key with PAD SPACE keeps the constraint, and `ha_duckdb::may_have_padded_key()` looks for `'a'` and `'a '` when a key ends with a space, which is rare. Two sessions that insert `'a'` and `'a '` at the same moment do not see each other's key, and both rows stay.

### Supported charsets

Only `utf8mb3`, `utf8mb4`, and `ascii` charsets are mapped to ICU-aware collations. All other charsets (e.g. `latin1`, `cp1251`) fall back to `POSIX` (binary comparison) because DuckDB cannot replicate their byte-level sorting rules.

### Mapping table

The mapping uses `CHARSET_INFO` flags — specifically `MY_CS_BINSORT`, `MY_CS_LOWER_SORT`, and `levels_for_order` bits — to determine the collation behavior.

| MariaDB collation type | `levels_for_order` bits | DuckDB collation | Example MariaDB collation |
|---|---|---|---|
| `_bin` | (binsort flag) | `POSIX` | `utf8mb4_bin` |
| `_ai_ci` | primary only | `NOCASE.NOACCENT` | `utf8mb4_general_ci`, `utf8mb4_0900_ai_ci` |
| `_as_ci` | primary + secondary | `NOCASE` | `utf8mb4_0900_as_ci` |
| `_as_cs` | primary + secondary + tertiary | `POSIX` | `utf8mb4_0900_as_cs` |
| `_tolower_ci` | (lower_sort flag) | `NOCASE` | `utf8mb3_tolower_ci` |
| Non-UTF8 charset | — | `POSIX` | `latin1_swedish_ci` |

### Constants

Defined in `duckdb_charset_collation.h`:

```
COLLATION_BINARY        = "POSIX"
COLLATION_NOCASE        = "NOCASE"
COLLATION_NOCASE_NOACCENT = "NOCASE.NOACCENT"
```

`POSIX` is used instead of `binary` because `binary` is a reserved keyword in DuckDB.

## Comparisons in SELECT

The mapping above only says whether case and accents count. A SELECT that DuckDB runs for MariaDB compares, sorts, groups and searches text by the MariaDB collation itself. `MariadbCastRewriter` (`runtime/duckdb_mariadb_tz.cc`) changes the bound plan before DuckDB optimizes it:

- `PlanCollations` (`runtime/duckdb_mariadb_collation.cc`) finds the collation of each comparison from the columns that the text comes from, by the rules of MariaDB: `utf8mb4` wins over `utf8mb3` and that over other charsets, then a `_bin` collation wins. Literals, `CAST(x AS CHAR)`, `HEX()` and the like have `collation_connection`, but any column next to them wins.
- For a collation other than `_bin` the text is replaced by `mariadb_weights(text, collation)`, the sort key of `strnxfrm()`. Equal texts have equal keys and the keys sort as the texts do. `MAX()` and `MIN()` become `arg_max(text, key)`.
- For a `_bin` collation of utf8 with PAD SPACE the trailing spaces are removed.
- `LIKE` and `LOCATE()` become `mariadb_like()` and `mariadb_locate()`, which call `wildcmp()` and `instr()` of the collation.

A comparison of a key with a constant uses that index. In a table of an older version `key = 'constant'` keeps DuckDB's own functions, and so the index of the key, if the collation has no letters like the Czech `ch`, the constant is ASCII and the statistics of the column say that it has only ASCII text. Then both compare alike.

## Known Gaps

- The unique index of a text key holds the sort keys of MariaDB. If a new version of MariaDB changed the sort keys of a collation, `ALTER TABLE ... FORCE` would be needed. Another DuckDB program can read the file, but cannot write to such a table, because it does not have the function.
- Tables that an older version of the engine made keep their index over `lower(strip_accents(column))` until `ALTER TABLE ... FORCE`: it takes `'ß'` and `'ss'` as two keys and refuses `'й'` next to `'и'`.
- Spaces followed by a control character in the middle of a text, such as `'a  \t'`, sort by their bytes, while `'a\t'` sorts before `'a'` as in MariaDB.
- In such an older table a lookup by a key without case does not find a key that has control characters, which MariaDB ignores, such as `'e\0'` for `'e'`.
- `x IN (SELECT y ...)` with columns of different collations of one charset gets an answer in some cases where MariaDB refuses with an "Illegal mix of collations" error.
- Quack sessions compare text by the mapped collation only.
