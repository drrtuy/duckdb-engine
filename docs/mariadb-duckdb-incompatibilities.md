# MariaDB - DuckDB Incompatibilities

---

## 1. Identifier Quoting

| MariaDB | DuckDB |
|---|---|
| `` `backticks` `` | `"double quotes"` (SQL standard) |

MariaDB uses backticks by default for quoting identifiers. DuckDB follows the SQL standard and uses double quotes.

**Forwarded SELECT/source:** `ha_duckdb_select_handler::init_scan()` (`ha_duckdb_pushdown.cc`) passes the original source and any factory-retained AST to `duckdb_stream_mariadb_query()` (`runtime/duckdb_query.cc`). `parse_mariadb_statement()` (`runtime/mariadb_dialect.cc`) extracts one SELECT AST under the `mariadb` dialect: in factory preflight for supported read-only variables, otherwise in the stream helper when no AST was supplied. The dialect tokenizer accepts backticks and double quotes as identifier delimiters, subject to the source guard below. The base dialect is restored before AST submission, and a retained AST is not reparsed. No top-level identifier requoting occurs.

**Generated SQL and direct DML:** `backticks_to_double_quotes()` in `runtime/duckdb_query.cc` remains in generic text wrappers. It respects quoted/comment regions and doubles embedded double quotes in converted identifiers; it is not an unconditional character replacement. DDL/DML builders in `convertor/ddl_convertor.cc`, `convertor/dml_convertor.cc`, `ha_duckdb.cc`, and `runtime/delta_appender.cc` also construct quoted identifiers directly.

Without `ANSI_QUOTES`, a double-quoted code token is a MariaDB string, not a DuckDB identifier. SELECT/source factories therefore decline pushdown for such text; direct UPDATE/DELETE report a lexical-mismatch error. The guard ignores inert double-quote characters inside validated single-quoted strings or backtick identifiers.

---

## 2. Function Compatibility

MariaDB function semantics differ from DuckDB in several areas. These are handled by **runtime function overrides** registered at startup via `register_mariadb_compat_functions()` in `duckdb_mysql_compat.cc`. No DuckDB source patches are used.

### Overridden functions (registered in `duckdb_mysql_compat.cc`)

| Function | Issue | Fix |
|---|---|---|
| `concat(...)` | DuckDB skips NULL arguments | Wraps the native function: any NULL argument yields NULL; type resolution and non-NULL behavior stay native. The override is global and independent of `sql_mode`: it applies to SELECT pushdown, direct UPDATE/DELETE and `run_in_duckdb()`, including list arguments (`concat([1,2], NULL)` is NULL; `list_concat` is unchanged). Under `sql_mode=ORACLE` MariaDB's `CONCAT` skips NULLs, so a pushed-down `CONCAT` returns NULL where MariaDB returns a value — a known wrong result. Binary/charset compatibility is not addressed. `concat_ws` and `||` are unchanged. |
| `octet_length(VARCHAR)` | DuckDB builtin only has BLOB overload | Added VARCHAR→BIGINT overload (byte count) |
| `length(VARCHAR)` | DuckDB returns character count; MariaDB returns byte count | Overridden to return byte count |
| `length(BLOB)` | DuckDB builtin `length()` only works on VARCHAR | Added BLOB→BIGINT overload |
| `ascii(VARCHAR)` | DuckDB returns Unicode codepoint; MariaDB returns first byte value | Overridden to return first byte |
| `ord(VARCHAR)` | DuckDB returns Unicode codepoint; MariaDB returns multibyte byte-value | Overridden for MariaDB semantics |
| `hex()` | DuckDB builtin missing several type overloads | Full overload set (VARCHAR, BLOB, BIGINT, UBIGINT, HUGEINT, UHUGEINT, DOUBLE, FLOAT) |
| `oct()` | Not in DuckDB | Full implementation with all numeric + string overloads |
| `bin()` | Not in DuckDB | Full implementation with all numeric + string overloads |
| `locate(substr, str [, pos])` | DuckDB has `instr(str, substr)` with reversed arg order | Custom 2-arg and 3-arg implementations |
| `mid(s, p [, n])` | Not in DuckDB | SQL macro delegating to `substr()` |
| `date_format()`, `from_unixtime()`, `date_sub()` | Not in DuckDB | `duckdb_mariadb_date.cc`, `from_unixtime` in `duckdb_mariadb_tz.cc` and SQL macros. Other `lc_time_names` are left to MariaDB |
| `week(d)`, `yearweek(d)`, `EXTRACT(WEEK ...)` | ISO week | The MariaDB week of `default_week_format` |
| DATE plus or minus an interval of days, months or years | TIMESTAMP | DATE |
| `addtime()`, `subtime()`, `TIME + INTERVAL` | A time of day | Left to MariaDB when the result is a TIME |
| `addtime(TIMESTAMP/TIME, VARCHAR)` | DuckDB INTERVAL doesn't parse MariaDB `'D H:M:S.us'` format | Custom implementation parsing MariaDB interval strings |
| `subtime(TIMESTAMP/TIME, VARCHAR)` | Same as addtime | Custom implementation |
| `rtrim(VARCHAR, VARCHAR)` | DuckDB removes individual chars from set; MariaDB removes substring | Overridden for substring semantics |
| `ltrim(VARCHAR, VARCHAR)` | Same as rtrim | Overridden for substring semantics |
| `LIKE` / `NOT LIKE` (`~~` / `!~~`) | DuckDB has no default `LIKE` escape character; MariaDB defaults to `\` | Overridden so patterns with `\` (or non-constant patterns) bind to `like_escape` / `not_like_escape` with `\` as the escape character, while constant patterns without `\` keep DuckDB's `LikeMatcher` and prefix/suffix/contains optimizations |
| `regexp_instr(VARCHAR, VARCHAR)` | Not in DuckDB | Custom implementation using RE2 |
| `regexp_replace(VARCHAR, VARCHAR, VARCHAR)` | DuckDB has it but with different overload set | Custom 3-arg implementation using RE2 |
| `regexp_substr(VARCHAR, VARCHAR)` | Not in DuckDB | Custom implementation using RE2 |
| `json_unquote(VARCHAR)` | Not in DuckDB | Custom implementation (strip quotes + unescape) |
| `json_contains(VARCHAR, VARCHAR, VARCHAR)` | DuckDB only has 2-arg form | 3-arg placeholder (returns false — needs proper implementation) |
| `week(DATE/TIMESTAMP, INTEGER)` | DuckDB `week()` has no MariaDB mode argument | Added 2-arg overloads honoring the MariaDB week `mode` |
| `yearweek(DATE/TIMESTAMP, INTEGER)` | DuckDB `yearweek()` has no MariaDB mode argument | Added 2-arg overloads returning `year*100 + week` per MariaDB mode |
| `to_days(DATE/VARCHAR)` | DuckDB `to_days(BIGINT)` builds an INTERVAL; no date/string overload | Added DATE/VARCHAR→BIGINT overloads returning MariaDB day number (epoch_days + 719528) |
| `dayofweek(DATE/TIMESTAMP)` | DuckDB is 0=Sunday..6=Saturday | Overloads returning MariaDB 1=Sunday..7=Saturday |
| `weekday(DATE/TIMESTAMP)` | Not in DuckDB with MariaDB semantics | Overloads returning MariaDB 0=Monday..6=Sunday |
| `std(x)`, `stddev(x)`, `variance(x)` | DuckDB lacks `std()` and aliases `stddev()`/`variance()` to the sample aggregates (`stddev_samp`/`var_samp`); MariaDB defines all three as population aggregates | Registered/overridden in the system catalog as aliases of `stddev_pop()` and `var_pop()` |
| `convert_tz(x, from, to)` | DuckDB `timezone()` knows no MariaDB offsets like `'+05:30'` or `SYSTEM` and resolves DST changes differently | SQL macro over `mariadb_convert_tz()` (`duckdb_mariadb_tz.cc`): MariaDB zone names, NULL for an unknown zone, values outside the TIMESTAMP range returned unchanged |
| `unix_timestamp([x])` | DuckDB `epoch()` reads a naive TIMESTAMP as UTC and binds no numbers or MariaDB date strings | SQL macro (`duckdb_manager.cc`): `mariadb_datetime()` converts numbers, strings, DATE and TIME the way MariaDB does; `mariadb_unix_timestamp()` (`duckdb_mariadb_tz.cc`) reads the result in the session time zone with MariaDB's DST rules (start of a skipped hour; earlier instant of a repeated hour, later under `time_zone=SYSTEM`) and returns NULL outside the TIMESTAMP range. Fractional seconds are truncated; MariaDB returns a DECIMAL. With no argument it uses DuckDB `now()`, the transaction start, where MariaDB uses the statement start |

### Compatible aliases (already work in DuckDB)

| User writes | MariaDB canonical | DuckDB status |
|---|---|---|
| `LOWER()` | `lcase()` | Alias exists |
| `UPPER()` | `ucase()` | Alias exists |
| `IFNULL()` / `NVL()` | `ifnull()` | Rewritten to `COALESCE` |
| `CEIL()` | `ceiling()` | Supported natively |
| `POWER()` | `pow()` | Supported natively |
| `SUBSTRING()` | `substr()` | Supported natively |

### Not translated by the pushdown layer

| Function | Issue | Workaround |
|---|---|---|
| `TIMESTAMPDIFF(unit, dt1, dt2)` | The `unit` keyword is not bindable, so the call reaches DuckDB as an unknown `timestampdiff` function and the query fails. DuckDB's own `date_diff()` takes the unit as a string and is not a drop-in match | Use `UNIX_TIMESTAMP()` arithmetic, e.g. `FLOOR((UNIX_TIMESTAMP(dt2) - UNIX_TIMESTAMP(dt1)) / 600) * 10` for minute buckets |

### Potentially incompatible (not yet triggered)

| User writes | MariaDB canonical | DuckDB status |
|---|---|---|
| `SCHEMA()` | `database()` | No `database()` function in DuckDB |
| `ATAN2(x,y)` | `atan(x,y)` | Arity may differ |

---

## 3. MariaDB PEG Syntax (SELECT/source pushdown)

`extract_source_query()` in `ha_duckdb_pushdown.cc` retains the eligible original source. The grammar deltas in `runtime/mariadb_dialect_expression.cc` and `runtime/mariadb_dialect_select.cc` construct standard DuckDB AST nodes. There is no SQL rendering between parsing and submission, and the former `init_scan()` text-rewrite block is deleted.

| MariaDB syntax | AST / execution policy |
|---|---|
| Read-only `@var`, `@a.b`, `@123`, `@'quoted name'`, `` @`quoted name` `` | Typed AST constants from a factory-time snapshot of MariaDB values; admitted only for supported values and expression shapes. Names follow MariaDB's case-insensitive matching; this is not a DuckDB `getvariable()` call. |
| `GROUP BY ... WITH ROLLUP` | Native grouping-set expansion, matching `GROUP BY ROLLUP(...)` |
| `CONVERT(expr, TYPE)` | Native `CastExpression`; SIGNED remains INTEGER, unsupported UNSIGNED retains the baseline error; no added CONVERT USING support |
| `CURRENT_TIME()` / `CURRENT_DATE()` / `CURRENT_TIMESTAMP()` | No-arg SQL-value function AST (`get_current_time` / `current_date` / `get_current_timestamp`), not shadowable by a same-named column; TIME/TIMESTAMP precision 0–6 accepted but ignored |
| `STRAIGHT_JOIN` | Regular qualified join or conditionless CROSS JOIN; SELECT modifier ignored, join ordering not enforced |
| Conditionless plain `JOIN` (no ON/USING) | Native CROSS JOIN; not a general extension to conditionless outer/qualified joins |
| `REGEXP` / `NOT REGEXP` / `RLIKE` / `NOT RLIKE` | Native regex operator AST and NOT handling, preserving the baseline engine behavior rather than promising full MariaDB regex equivalence |
| `LIMIT offset, count` | Native limit/offset modifier; parameter numbering follows source order |
| `DISTINCTROW` | Native DISTINCT |
| `HIGH_PRIORITY`, `SQL_NO_CACHE`, `SQL_CACHE`, `SQL_BUFFER_RESULT`, `SQL_SMALL_RESULT`, `SQL_BIG_RESULT`, `SQL_CALC_FOUND_ROWS` | Parsed and ignored; no new execution semantics |
| `FORCE INDEX(...)`, `USE INDEX(...)`, `IGNORE INDEX(...)` | Parsed and ignored on base tables, including supported INDEX/KEY names and FOR JOIN/ORDER BY/GROUP BY scopes; not supported on derived tables/table functions |

### User variables

`prepare_user_variable_statement()` and `user_variable_value()` in
`ha_duckdb_pushdown.cc` admit a conservative subset of read-only MariaDB session
variables for single SELECTs, eligible whole set-operation units, and eligible
INSERT ... SELECT sources. MariaDB resolves the items first; their current
values are captured during factory-time parsing into an owned DuckDB AST.
Values are never SQL text substitutions or deferred DuckDB session lookups.
This support does not remove the compatibility limits of ordinary pushed SQL.

| Value or use | Current behavior |
|---|---|
| Signed / unsigned integer | BIGINT / UBIGINT; signedness is retained, including 64-bit limits. |
| Finite real value | DOUBLE; non-finite values decline pushdown. |
| DECIMAL | Exact conversion when the value fits DuckDB's 38-digit limit; wider values fall back instead of losing precision. |
| NULL / unset variable | SQL NULL; no invented empty string or zero. |
| Binary string (`my_charset_bin`) | Raw BLOB bytes, not decoded text. A binary value compared with a text operand declines pushdown. A text collation such as `utf8mb4_bin` is not the binary-string charset. |
| Text | Valid UTF-8 (`utf8mb3` / `utf8mb4`) or ASCII, with the variable collation equal to `collation_connection`; other charset/collation cases fall back, not silently transcode. Existing collation-mapping limitations still apply. |
| Repeated references / names | MariaDB case-insensitive name matching; bare, dotted, numeric-looking and quoted names are supported. Double-quoted names require ANSI_QUOTES; whitespace-separated or backslash-containing name forms can fall back. |
| `GROUP BY @n` / `ORDER BY @n` | Scalar constants, not column ordinals even when `@n=1`. DuckDB's existing strict GROUP BY rules still apply. |
| Mixed coercions | Unsupported numeric/text comparisons or arithmetic, text SUM/AVG, string truth tests and mixed conditional-result families fall back. Admission of one operator/function does not mean every argument type is supported. |
| Expression shape | Limited item/function kinds, not all built-ins. Assignments, routines/UDFs, subqueries, window-function items, CASE/LIKE and other unhandled shapes decline variable-bearing pushdown. |
| Prepared / non-conventional execution | Variable-bearing statements stay in MariaDB handler execution; repeated EXECUTE reads the current value. No new prepared-statement pushdown guarantee. |
| `@@session` / `@@global` and other side effects | Not user-variable constants; remain in MariaDB execution. |

MariaDB stores date/time user-variable values as strings rather than a separate
native temporal user-variable type. Comparisons with temporal operands admit
only validated canonical strings: DATE uses `YYYY-MM-DD`; DATETIME/TIMESTAMP
also allow `YYYY-MM-DD HH:MM:SS[.ffffff]`; TIME uses
`HH:MM:SS[.ffffff]` with hours 00–23. Fractions, when present, have 1–6 digits.
Zero/invalid dates, `24:00:00`, negative or long-duration TIME forms, and other
spellings fall back to preserve native conversion behavior rather than raise a
new DuckDB cast error. These are admission limits, not new parsing rules for
MariaDB itself.

The prepared-execution restriction avoids enabling a path with an unresolved
crash: a pushdown probe crashed on its second EXECUTE in MariaDB's
`Item_field::fix_fields()` (`sql/item.cc`). The root cause has not been
established. Repeated execution through the handler was verified; this is not a
claim that prepared pushdown or the underlying crash has been fixed.

Read-only eligible variables do not themselves cause a fallback warning. A
supported actual SELECT/source handler scan emits Warning 1105 once per query;
`SHOW WARNINGS` shows the recorded reason. Missing warnings do not prove
correctness or universal pushdown eligibility; in particular, the following
cross-engine defect is currently accepted rather than refused.

#### Cross-engine predicate caveat

**Known wrong-result case with `duckdb_cross_engine_ryow=OFF` (the default):** an
external-table WHERE fragment containing `@var` is printed separately in
`ha_duckdb_select_handler::init_scan()` (`ha_duckdb_pushdown.cc`).
`build_synthetic_select()` / `fiber_scan_func()` (`runtime/fiber_scan.cc`) execute
it in a background THD. `FiberScanState::init()` in that file copies the time
zone, not the parent user variables. The typed snapshot in the outer DuckDB AST
does not populate that THD, so an otherwise valid variable predicate can see
NULL and lose rows without a fallback warning.

Reproduced locally in an isolated scratch database with committed rows:

```sql
CREATE TABLE uv_duck (id INT PRIMARY KEY) ENGINE=DuckDB;
CREATE TABLE uv_inno (id INT PRIMARY KEY) ENGINE=InnoDB;
INSERT INTO uv_duck VALUES (1),(2),(3);
INSERT INTO uv_inno VALUES (1),(2),(3);
SET @cut=1;
SET SESSION duckdb_cross_engine_ryow=OFF;
SELECT COUNT(*) AS literal_count
FROM uv_duck d JOIN uv_inno i ON d.id=i.id WHERE i.id>1;
SELECT COUNT(*) AS variable_fiber_count
FROM uv_duck d JOIN uv_inno i ON d.id=i.id WHERE i.id>@cut;
SET SESSION duckdb_cross_engine_ryow=ON;
SELECT COUNT(*) AS variable_direct_count
FROM uv_duck d JOIN uv_inno i ON d.id=i.id WHERE i.id>@cut;
```

Observed counts were **2, 0, 2**; the second must be 2 and is a defect. Do not
rely on variable-bearing external predicates in the default fiber path
(`duckdb_cross_engine_ryow=OFF`) until this is fixed. Workaround: set
`SET SESSION duckdb_cross_engine_ryow=ON` so `_mdb_scan_direct`
(`filter_pushdown=false`) is used and DuckDB evaluates the snapshot predicate
directly instead of passing `@var` in the synthetic fiber query. This changes
transaction visibility and loses external range/index access; it is not a
transparent or universally certified workaround. See
[the two scan modes](architecture.md#pushdown-modes-duckdb_cross_engine_ryow).
The passing automated suite did not cover this case; the manual probe does not
fix it or establish complete cross-engine variable compatibility.

### Deliberate refusals and remaining gaps

| Input / feature | Current behavior |
|---|---|
| Double-quoted string with `ANSI_QUOTES` off, e.g. `WHERE product = "MariaDB mug"` | SELECT/source pushdown is declined before DuckDB parsing. MariaDB evaluates its string semantics; the dialect does not reinterpret the token. Direct UPDATE/DELETE reject the lexical mismatch. |
| `#` comments, potential dollar-quote openers, mismatched `--` or nested comments | Pushdown declined; inert occurrences inside validated quoted regions and dollar signs within ordinary ASCII identifiers remain allowed. |
| Executable/versioned comments (`/*!...*/`, `/*M!...*/`) | Pushdown declined, including version-gated forms. No silent treatment as an ordinary DuckDB block comment. |
| Quote-boundary backslash mismatches, malformed regions, NUL in SQL source, E-prefixed or charset-introduced literals | Pushdown declined according to the session's actual quote flags. `NO_BACKSLASH_ESCAPES` does not bypass the other safety checks. |
| Non-ASCII text | Bare non-ASCII tokens and non-ASCII in non-UTF8 client charsets are declined. Quoted UTF-8 text must also survive DuckDB normalization byte-for-byte, so an authorized identifier cannot change during parsing. |
| Reserved-word aliases | No blanket keyword unreservation or text-based alias repair; use an explicit backtick-quoted alias. MariaDB runs a query that DuckDB cannot parse. |
| `sql_mode` operators, literal values, regex/coercion/collation semantics | Fixed-profile parity only; no general mode propagation. `\|\|` keeps the baseline DuckDB AST interpretation, not a new logical-OR transform. N/X/B literals and boundary-preserving backslashes retain existing value-semantic gaps. |

A SELECT that DuckDB cannot parse or bind (a function, type or syntax that it does not have, or arguments of a type that it does not take) is refused before pushdown: MariaDB runs it, reading the DuckDB tables row by row, and a warning says why. A factory refusal, including failure of variable-aware preparsing before admission, permits MariaDB's normal row-interface path; it does not guarantee that every fallback plan is supported. After pushdown acceptance, runtime parse/bind/execute failures are reported without retrying either the old text executor or MariaDB execution. Cross-engine WHERE fragments and generated DDL/DML remain separate text channels, not reasons to restore top-level rewrites.

Regression coverage: `duckdb_lexical_guard`, `duckdb_peg_pushdown`, `duckdb_identifier_escaping`, `pushdown_rewrite`, and the standalone AST/result/metadata/error corpora.

---

## 4. Data Type Handling

### DECIMAL Appender

DuckDB upstream Appender API does not accept raw `Append<intN_t>()` for DECIMAL columns -- it interprets them as plain integers and fails the type cast. The fix is to use `duckdb::Value::DECIMAL(value, width, scale)` which tells DuckDB the value is already scaled.

**Affected file**: `delta_appender.cc`

### TIMESTAMP and time zones

MariaDB `TIMESTAMP` is an instant and maps to DuckDB `TIMESTAMPTZ`; `DATETIME` is wall-clock time and maps to naive `TIMESTAMP`. Every path moves TIMESTAMP values as instants: the batch appender (`delta_appender.cc`), the SQL write path (`dml_convertor.cc`, a `+00` literal), cross-engine scans (`cross_engine_scan.cc`, `fiber_scan.cc`) and reads (`store_epoch_us()` in `common/duckdb_timezone.cc`). The zero TIMESTAMP is stored as `zero_timestamp_epoch_us` on all of them.

The session `time_zone` reaches DuckDB in `DuckdbThdContext::config_duckdb_timezone()`: offsets become ICU ids such as `GMT+05:30`, `SYSTEM` becomes the zone the server process uses (`TZ` or `/etc/localtime`) so DST rules hold, and a named zone ICU does not know falls back to its current offset with a warning. Around DST changes a local time can be skipped or occur twice. MariaDB takes the start of a skipped hour and the earlier instant of a repeated one (the later one under `time_zone=SYSTEM`), and compares a TIMESTAMP with a DATETIME, DATE or string as DATETIME, i.e. on the TIMESTAMP's local time. DuckDB's ICU casts resolve local times the other way and compare on instants. For MariaDB sessions, `runtime/duckdb_mariadb_tz.cc` registers an optimizer extension (before DuckDB's own optimizers) that replaces casts to TIMESTAMPTZ with `mariadb_to_timestamptz()` and rewrites such comparisons, `BETWEEN`, `IN` lists and join conditions; against a constant it emits the exact condition on instants, so filters on the TIMESTAMP column are still pushed into the scan. `CONVERT_TZ()` is `mariadb_convert_tz()` with MariaDB zone names. The rules are switched on per session by the `mariadb_tz_rules` DuckDB variable, which `DuckdbThdContext::config_duckdb_timezone()` sets; Quack and other DuckDB sessions keep DuckDB's behaviour.

#### SYSTEM time zone resolution and fallback

For `time_zone=SYSTEM`, `resolve_system_zone()` in `common/duckdb_timezone.cc` attempts to recover an IANA zone name for DuckDB. If `TZ` is set, it resolves that value as a zoneinfo path or a name under `TZDIR` (default `/usr/share/zoneinfo`); an empty `TZ` selects UTC. Otherwise it examines `/etc/localtime`, then `/etc/timezone`. It does not derive the zone from `@@system_time_zone` or identify a copied zoneinfo file by its contents.

When the recovered name is accepted by DuckDB, conversions use that zone's rules for the date being converted, including DST transitions. For example, `Europe/Paris` supplies different offsets for January and July; the current server offset is not used for both dates.

Name resolution can fail, for example, when `/etc/localtime` is a regular copy with no usable `/etc/timezone`, when a required zoneinfo file is missing, or when `TZ` contains a POSIX rule string rather than a resolvable zoneinfo name. These conditions can occur in containers but are not container-specific.

If no name is recovered, `get_system_timezone()` uses the current offset obtained from MariaDB's `my_tz_SYSTEM` and logs the following server Warning:

```text
DuckDB: cannot resolve the system time zone to a zone name; time_zone=SYSTEM uses the current UTC offset, without daylight saving changes
```

The resolution result, including failure to recover a name, is cached for the lifetime of the loaded plugin. The fallback offset is calculated when requested, but does not encode historical or future offset changes. A date whose actual offset differs from the selected offset can therefore produce a different result from native MariaDB. An unresolved name does not necessarily mean UTC; the fallback offset can be nonzero.

MariaDB's `SYSTEM` conversions can still work correctly through libc even when the plugin cannot recover an IANA name, for example with a copied `/etc/localtime`. To retain date-dependent rules in DuckDB, provide a resolvable zone name through the server process's `TZ`, or configure `/etc/localtime` and `/etc/timezone` consistently with the actual system zone before starting the server. Changing the log level or suppressing this message in MTR does not change conversion semantics.

Limits: the rewrite does not run when DuckDB's optimizer or its `extension` optimizer is disabled (`duckdb_disabled_optimizers`); DuckDB folds a cast of a pure constant such as `TIMESTAMP '...'::TIMESTAMPTZ` before the rewrite (MariaDB SQL cannot express that cast); casts inside lambda bodies and the column conversion of `ALTER TABLE ... MODIFY` from DATETIME to TIMESTAMP keep DuckDB's rules; zone data comes from DuckDB's ICU copy, which can differ from the server's time zone tables. `mariadb_to_timestamptz()` raises an error on an out-of-range value or an unknown zone and is registered as a function that can fail, so DuckDB's optimizer does not move it ahead of a condition that would have excluded the row.

Rows written by the batch appender before this change hold wall-clock time instead of the instant, and read back shifted by the writer's offset.

### Text types

MariaDB `MEDIUMTEXT`, `LONGTEXT`, `TEXT`, `TINYTEXT` all map to DuckDB `VARCHAR`.

---

## 5. Table Partitioning

MariaDB table partitioning is not supported for `ENGINE=DuckDB`. The handlerton declares `HTON_NO_PARTITION`, so the server rejects both partitioned table creation and conversion of an existing DuckDB table:

```sql
CREATE TABLE t (id INT) ENGINE=DuckDB PARTITION BY HASH(id);
ALTER TABLE t PARTITION BY HASH(id);
```

Both statements fail with `ER_PARTITION_MERGE_ERROR` (`Engine cannot be used in partitioned tables`) before MariaDB creates partition child handlers or starts the `ALGORITHM=COPY` protocol.

---

## 6. DuckDB API Differences (AliSQL fork vs upstream v1.5.2)

The AliSQL fork of DuckDB has custom extensions to the API that do not exist in upstream DuckDB:

| Feature | AliSQL fork | Upstream v1.5.2 |
|---|---|---|
| `scheduler_process_partial` config option | YES | NO - Does not exist |
| `appender_allocator_flush_threshold` config option | YES | NO - Does not exist |
| `Appender(conn, schema, table, AppenderType)` constructor | YES | NO - No `AppenderType` parameter |
| `LengthFun` for VARCHAR | Uses `StrLenOperator` (byte count) | Uses `StringLengthOperator` (codepoint count) — overridden at runtime via `duckdb_mysql_compat.cc` |

---

## 7. DuckDB Extensions

Loaded via `cmake/duckdb_extensions.cmake`:

| Extension | Required for | Explicitly loaded? |
|---|---|---|
| **ICU** | `SET TimeZone = ...`, locale-aware collations | YES |
| **JSON** | JSON functions | YES |
| **core_functions** | Basic scalar/aggregate functions | YES |
| **parquet** | Parquet I/O | YES |

`cmake/duckdb_extensions.cmake` statically links these extensions; `DuckdbManager::Initialize()` (`runtime/duckdb_manager.cc`) registers the generated loader before opening the database. Compile-time autoload/autoinstall defaults do not describe the runtime policy: initialization sets `autoinstall_known_extensions=false`, `allow_community_extensions=false`, and `lock_configuration=true`. Autoload stays enabled. External access is still enabled by default; configuration locking does not disable it. See [security-model.md](security-model.md).

---

## 8. ABI Compatibility

DuckDB is built as a static library (`libduckdb_bundle.a`) via `ExternalProject_Add` in `cmake/duckdb.cmake`.

| Concern | Detail |
|---|---|
| **`_GLIBCXX_DEBUG`** | MariaDB debug builds define `_GLIBCXX_DEBUG` which changes `sizeof(std::vector)` etc. The plugin target strips this via `-U_GLIBCXX_DEBUG -U_GLIBCXX_ASSERTIONS` in `CMakeLists.txt`. Mismatch causes SIGSEGV in `~DuckDB()`. |
| **C++ standard** | Plugin is built with C++17 (`CXX_STANDARD 17`), as is the pinned DuckDB build. |
| **`_GLIBCXX_USE_CXX11_ABI`** | Not explicitly set — uses the compiler default (ABI=1). Both DuckDB and the plugin use the same default. |

---

## 9. Potential Future Incompatibilities

These have not been triggered yet but are likely to cause issues when more complex queries are pushed down:

| MariaDB function | DuckDB equivalent | Notes |
|---|---|---|
| `GROUP_CONCAT()` | `string_agg()` / `list_aggr()` | Different syntax and separator handling |
| `DATE_FORMAT()` | `strftime()` | Different format specifiers |
| `FORMAT(number, decimals)` | -- | MariaDB: locale-aware number formatting; DuckDB: printf-style |
| `FOUND_ROWS()` | -- | No equivalent |
| `LAST_INSERT_ID()` | -- | No equivalent |
| Collations | -- | MariaDB collation rules do not transfer to DuckDB |
