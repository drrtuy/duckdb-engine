# MariaDB - DuckDB Incompatibilities

---

## 1. Identifier Quoting

| MariaDB | DuckDB |
|---|---|
| `` `backticks` `` | `"double quotes"` (SQL standard) |

MariaDB uses backticks by default for quoting identifiers. DuckDB follows the SQL standard and uses double quotes.

**Forwarded SELECT/source:** `ha_duckdb_select_handler::init_scan()` (`ha_duckdb_pushdown.cc`) passes the original source and any factory-retained AST to `duckdb_stream_mariadb_query()` (`runtime/duckdb_query.cc`). `parse_mariadb_statement()` (`runtime/mariadb_dialect.cc`) extracts one SELECT AST under the `mariadb` dialect: in factory preflight for supported read-only variables, otherwise in the stream helper when no AST was supplied. The dialect tokenizer accepts backticks and double quotes as identifier delimiters, subject to the source guard below. The base dialect is restored before AST submission, and a retained AST is not reparsed. No top-level identifier requoting occurs.

**Generated SQL and direct DML:** `backticks_to_double_quotes()` in `runtime/duckdb_query.cc` remains in generic text wrappers. It respects quoted/comment regions and doubles embedded double quotes in converted identifiers; it is not an unconditional character replacement. DDL/DML builders in `convertor/ddl_convertor.cc`, `convertor/dml_convertor.cc`, `ha_duckdb.cc`, and `runtime/delta_appender.cc` also construct quoted identifiers directly.

Without `ANSI_QUOTES`, a double-quoted code token is a MariaDB string, not a DuckDB identifier. SELECT/source factories therefore decline pushdown for such text. The same goes for a string with a backslash escape (unless `NO_BACKSLASH_ESCAPES` is set), because DuckDB reads the backslash as a plain character. UPDATE and DELETE are not affected: the engine takes their constants from MariaDB and not from the text. The guard ignores inert double-quote characters inside validated single-quoted strings or backtick identifiers.

---

## 2. Function Compatibility

MariaDB function semantics differ from DuckDB in several areas. These are handled by **runtime function overrides** registered at startup via `register_mariadb_compat_functions()` in `duckdb_mysql_compat.cc`. No DuckDB source patches are used.

### Overridden functions (registered in `duckdb_mysql_compat.cc`)

| Function | Issue | Fix |
|---|---|---|
| `concat(...)` | DuckDB skips NULL arguments | Wraps the native function: any NULL argument yields NULL; type resolution and non-NULL behavior stay native. The override is global and independent of `sql_mode`: it applies to SELECT pushdown, direct UPDATE/DELETE and `run_in_duckdb()`, including list arguments (`concat([1,2], NULL)` is NULL; `list_concat` is unchanged). Under `sql_mode=ORACLE`, where `CONCAT` skips NULLs, SELECTs run in MariaDB. Binary/charset compatibility is not addressed. `concat_ws` and `||` are unchanged. |
| `greatest(...)`, `least(...)` | DuckDB skips NULL arguments | Same wrapper as `concat`: any NULL argument yields NULL |
| `std`, `stddev`, `variance` | DuckDB computes the sample value, MariaDB the population value | Replaced by `stddev_pop` and `var_pop`; the `_pop` and `_samp` functions are unchanged |
| `ln`, `log`, `log2`, `log10`, `sqrt` | DuckDB fails outside the domain; `log(x)` is base 10 | NULL outside the domain; `log(x)` is the natural logarithm |
| `octet_length(VARCHAR)` | DuckDB builtin only has BLOB overload | Added VARCHAR→BIGINT overload (byte count) |
| `length(VARCHAR)` | DuckDB returns character count; MariaDB returns byte count | Overridden to return byte count |
| `length(BLOB)` | DuckDB builtin `length()` only works on VARCHAR | Added BLOB→BIGINT overload |
| `ascii(VARCHAR)` | DuckDB returns Unicode codepoint; MariaDB returns first byte value | Overridden to return first byte |
| `ord(VARCHAR)` | DuckDB returns Unicode codepoint; MariaDB returns multibyte byte-value | Overridden for MariaDB semantics |
| `hex()` | DuckDB builtin missing several type overloads | Full overload set (VARCHAR, BLOB, BIGINT, UBIGINT, HUGEINT, UHUGEINT, DOUBLE, FLOAT) |
| `oct()` | Not in DuckDB | Full implementation with all numeric + string overloads |
| `round()`, `floor()`, `ceil()` of a DOUBLE, cast of DOUBLE to DECIMAL | A DOUBLE that is made of quotients is a few units in the last place off, so `ROUND(2.01/2, 2)` was 1.00 | `duckdb_mariadb_round.cc` takes such a DOUBLE for the short decimal number next to it, unless MariaDB rounds a FLOAT or DOUBLE there, whose halves go to the even number |
| `sum()`, `avg()` of DOUBLE | Loses digits with many rows | The implementation of `fsum()` and `favg()` |
| `+`, `-`, `*`, `abs()` of integers | In the type of the operands, so 100 + 100 of a TINYINT is an error | In BIGINT (`duckdb_mariadb_integer.cc`) |
| `&`, `\|`, `~`, `<<`, `>>`, `bit_count()`, `bit_and()`, `bit_or()`, `bit_xor()` | In the type of the operands | In BIGINT UNSIGNED (`duckdb_mariadb_integer.cc`) |
| `name_const(name, value)` | Not in DuckDB; MariaDB writes procedure variables this way | SQL macro that returns the value |
| `bin()` | Not in DuckDB | Full implementation with all numeric + string overloads |
| `locate(substr, str [, pos])` | DuckDB has `instr(str, substr)` with reversed arg order | Custom 2-arg and 3-arg implementations that ignore case if the collation does, and count characters; `instr()` and `position()` use them too |
| `substring_index(str, delim, count)` | Not in DuckDB | Custom implementation |
| `json_value()`, `json_extract()`, `json_exists()` | Print numbers and lists anew, and fail for a text that is no JSON | `duckdb_mariadb_json.cc` reads the document with MariaDB's parser. Paths that are not constant, several paths, wildcards, ranges and `last` are left to MariaDB, and so are comparisons of `JSON_EXTRACT()` with anything but a constant |
| Condition as text, e.g. `CONCAT(a > 1)` | `true` or `false` | 1 or 0: the cast from BOOLEAN to VARCHAR is replaced |
| `now()`, `current_date` and the like | The start of the transaction | The start of the statement; `SET timestamp` counts |
| `date_format()`, `from_unixtime()`, `date_sub()` | Not in DuckDB | `duckdb_mariadb_date.cc` and SQL macros. A format that is not constant and other `lc_time_names` are left to MariaDB |
| DATE plus an interval of days, months or years | TIMESTAMP | DATE |
| DOUBLE as text | `1.0` | `1`. Also for Quack clients |
| `REGEXP` | Case counts | Follows the collation |
| `\|`, `&`, `<<` without parentheses | From left to right | `<<` before `&` before `\|` |
| Text compared with a number, `WHERE text` | Converts the text to the type of the number, an error for `5abc` | Compared as DOUBLE, with the number that the text starts with (`duckdb_mariadb_tz.cc`) |
| `CAST(x AS SIGNED)` | 32 bits, an error for `5abc` | 64 bits; text gives the number that it starts with. `UNSIGNED` of an integer works, too |
| `ORDER BY` an ENUM or SET, also in window functions and `GROUP_CONCAT()` | By its text | By its number (`duckdb_mariadb_enum.cc`) |
| DATE compared with a string that has a time | Drops the time | Compared as DATETIME (`duckdb_mariadb_tz.cc`) |
| `mid(s, p [, n])` | Not in DuckDB | SQL macro delegating to `substr()` |
| `addtime(TIMESTAMP/TIME, VARCHAR)` | DuckDB INTERVAL doesn't parse MariaDB `'D H:M:S.us'` format | Custom implementation parsing MariaDB interval strings |
| `subtime(TIMESTAMP/TIME, VARCHAR)` | Same as addtime | Custom implementation; TIME results are limited to ±838:59:59 like in MariaDB |
| TIME as text | DuckDB fails on a negative TIME or one over 24 hours, and shuts the database down | `duckdb_time_cast.cc` replaces the two DuckDB functions that print a TIME (linked with `--wrap`) and the cast from text |
| `rtrim(VARCHAR, VARCHAR)` | DuckDB removes individual chars from set; MariaDB removes substring | Overridden for substring semantics |
| `ltrim(VARCHAR, VARCHAR)` | Same as rtrim | Overridden for substring semantics |
| `regexp_instr(VARCHAR, VARCHAR)` | Not in DuckDB | Custom implementation using RE2 |
| `regexp_replace(VARCHAR, VARCHAR, VARCHAR)` | DuckDB has it but with different overload set | Custom 3-arg implementation using RE2 |
| `regexp_substr(VARCHAR, VARCHAR)` | Not in DuckDB | Custom implementation using RE2 |
| `json_type()`, `json_valid()`, `->`, `->>` | Other names of types, other rules, numbers printed anew | `duckdb_mariadb_json.cc` for the functions; the operators become `JSON_EXTRACT()` and `JSON_UNQUOTE()`. Next to an operator that binds tighter in DuckDB, as in `1 + j->'$.a'`, the query runs in MariaDB. There are no warnings about broken documents |
| `json_unquote(VARCHAR)` | Not in DuckDB | Custom implementation (strip quotes + unescape, including `\u`) |
| `json_contains(VARCHAR, VARCHAR, VARCHAR)` | DuckDB only has 2-arg form | 3-arg placeholder (returns false — needs proper implementation) |
| `week(x)`, `yearweek(x)`, `EXTRACT(WEEK FROM x)` | DuckDB returns ISO weeks | Mode from `default_week_format` for `week` and `EXTRACT`, mode 0 for `yearweek`. `run_in_duckdb()` does not see `default_week_format` and uses mode 0 |
| `week(DATE/TIMESTAMP, INTEGER)` | DuckDB `week()` has no MariaDB mode argument | Added 2-arg overloads honoring the MariaDB week `mode` |
| `yearweek(DATE/TIMESTAMP, INTEGER)` | DuckDB `yearweek()` has no MariaDB mode argument | Added 2-arg overloads returning `year*100 + week` per MariaDB mode |
| `to_days(DATE/VARCHAR)` | DuckDB `to_days(BIGINT)` builds an INTERVAL; no date/string overload | Added DATE/VARCHAR→BIGINT overloads returning MariaDB day number (epoch_days + 719528) |
| `dayofweek(x)` | DuckDB is 0=Sunday..6=Saturday | MariaDB 1=Sunday..7=Saturday, for TIMESTAMP columns in the session time zone |
| `weekday(x)` | Not in DuckDB with MariaDB semantics | MariaDB 0=Monday..6=Sunday, for TIMESTAMP columns in the session time zone |
| `convert_tz(x, from, to)` | DuckDB `timezone()` knows no MariaDB offsets like `'+05:30'` or `SYSTEM` and resolves DST changes differently | SQL macro over `mariadb_convert_tz()` (`duckdb_mariadb_tz.cc`): MariaDB zone names, NULL for an unknown zone, values outside the TIMESTAMP range returned unchanged |
| `unix_timestamp([x])` | DuckDB `epoch()` reads a naive TIMESTAMP as UTC and binds no numbers or MariaDB date strings | SQL macro (`duckdb_manager.cc`): `mariadb_datetime()` converts numbers, strings, DATE and TIME the way MariaDB does; `mariadb_unix_timestamp()` (`duckdb_mariadb_tz.cc`) reads the result in the session time zone with MariaDB's DST rules (start of a skipped hour; earlier instant of a repeated hour, later under `time_zone=SYSTEM`) and returns NULL outside the TIMESTAMP range. Fractional seconds are truncated; MariaDB returns a DECIMAL. With no argument it is the start of the statement, as in MariaDB |

### Settings and statements

| What | DuckDB default | In the engine |
|---|---|---|
| NULL in `ORDER BY`, window and aggregate order | Last | First with ASC, last with DESC (`default_null_order`). This also applies to `run_in_duckdb()`, `SUMMARIZE` and `list_sort`. The first N rows of each group (`row_number() ... <= N`) of a nullable column with ASC take up to three times longer than with NULLs last; NOT NULL columns keep the faster order (`duckdb_null_order.cc`) |
| Division by zero | Infinity for `/`, an error or NULL for integers | NULL (`ieee_floating_point_ops` and `error_on_division_by_zero` are off). A strict `sql_mode` makes MariaDB fail an UPDATE that divides by zero; DuckDB stores NULL. `INSERT ... SELECT` into a table of another engine fails as in MariaDB, also for a date after 9999 (`runtime/mariadb_checks.cc`) |
| `SELECT *` of a join with `USING` or `NATURAL` | The columns in the order of the tables | The common columns first, as in MariaDB (`runtime/mariadb_names.cc`). In a derived table, CTE or UNION where the order counts, the query runs in MariaDB |
| `OVER (ORDER BY name)` | A column before a name of the select list | The name of the select list first. `PARTITION BY` takes the column first in both |
| `WITH RECURSIVE` | Runs until it finds no more rows | `max_recursive_iterations` ends it with a warning. DuckDB counts the steps of a CTE with `UNION ALL` that reads itself once |
| `USER()`, `CURRENT_USER`, `CURRENT_ROLE`, `VERSION()` | Those of DuckDB | Those of MariaDB |
| `a / b` and `AVG()` | Calculated in DOUBLE | A quotient or average of integers and DECIMALs is a DECIMAL. A result, a group, a part of a UNION and an operand of a comparison are rounded to the digits that MariaDB shows, so `p/3*3 = p` is true. A part of a calculation keeps 18 digits, cut as in MariaDB, and up to 38 in all; it becomes a DOUBLE if that leaves fewer than 14 digits before the point. `adapt_mariadb_statement()` (`runtime/mariadb_statement.cc`), `duckdb_mariadb_round.cc` and `duckdb_mariadb_tz.cc` do this. Known differences: a product of several quotients is exact in the first 15 to 17 digits; with GROUP BY and in window functions MariaDB rounds a quotient before it adds it up, DuckDB after; `CASE p/3*3 WHEN p` is true |
| Product of DECIMALs | Up to 18 digits if both factors have up to 18, an error for a larger number | As many as it can need, up to 38. If the statistics of the tables say that 18 are enough, the product stays a 64-bit number, which is faster (`duckdb_plan_bounds.cc`) |
| Common type of two DECIMALs, as in `CASE` or `UNION` | Takes digits after the point off if both do not fit into 38 | Keeps them; a number that does not fit is an error |
| `GROUP BY ... WITH ROLLUP` without ORDER BY | Any order | Sorted, with the totals after their groups |
| `CAST()` of a number that does not fit | An error | The largest or smallest number that fits; an UNSIGNED number becomes a SIGNED one of the same bits. There is no warning |
| UNSIGNED numbers | A difference can be negative | Error 1690, unless `sql_mode` has `NO_UNSIGNED_SUBTRACTION`. Not in a condition, where the difference is negative: DuckDB may calculate it for rows that another condition excludes |
| Dates outside the years 1 to 9999 | Calculated | NULL |
| Generated columns | Not known | MariaDB computes STORED and VIRTUAL columns, and DuckDB stores the values of both, so queries can use them. An ALTER that adds a VIRTUAL column fails in a strict `sql_mode` if a value of an existing row does not fit it; InnoDB gives a warning when the row is read. A VIRTUAL column that depends on the time or the session, such as one with `NOW()`, is computed when it is read; queries that name it run in MariaDB. Adding or changing one copies the table |
| Text | Compared by its bytes, or by `lower()` and `strip_accents()` | Compared, sorted, grouped and searched by the collation of MariaDB, see [collation-mapping.md](collation-mapping.md): `'ß' = 'ss'` and, with PAD SPACE, `'a' = 'a '`. `key = 'a'` still uses the index of the key: the scan reads the range from `'a'` to `'a!'` and a filter drops the other texts. If the column has text beyond ASCII and a collation without case, such a lookup reads the whole table. In a `_bin` collation `IN` lists and joins on a text key read the whole table, and `GROUP BY` such text with many values takes up to twice as long. |
| Text and a number in `CASE`, `IF()`, `COALESCE()`, `<`, `BETWEEN`, `IN (SELECT ...)` | Refused | Text as a result, DOUBLE in a comparison |
| `UPDATE` of a CHAR column | Keeps trailing spaces | The assignments of a direct UPDATE (`runtime/duckdb_direct_dml.cc`) remove them, as MariaDB does |

These settings apply to the whole DuckDB instance, so also to `run_in_duckdb()` and
Quack sessions.

### Compatible aliases (already work in DuckDB)

| User writes | MariaDB canonical | DuckDB status |
|---|---|---|
| `LOWER()` | `lcase()` | `mariadb_lower()`, by the collation: `İ` and `ẞ` as in MariaDB |
| `UPPER()` | `ucase()` | `mariadb_upper()` |
| `IFNULL()` / `NVL()` | `ifnull()` | Rewritten to `COALESCE` |
| `CEIL()` | `ceiling()` | Supported natively |
| `POWER()` | `pow()` | Supported natively; a result that is no number is error 1690, as for `EXP()` |
| `SUBSTRING()` | `substr()` | Supported natively; a negative position or length counts as in MariaDB |

### Left to MariaDB

MariaDB runs a SELECT itself, reading the DuckDB tables row by row, and a warning
says why, if

- DuckDB cannot parse or bind it: functions it does not have (`FIELD()`,
  `FIND_IN_SET()`,
  `TIMESTAMPDIFF()` in months or years, `LAST_INSERT_ID()`), `GROUP_CONCAT()` with a LIMIT, types it
  refuses to mix. `duckdb_can_bind()` (`runtime/duckdb_query.cc`) finds out
  before the query starts;
- a string constant is used as a number, DATE or TIME that it is not, except in a
  comparison with a number, or loses its form, as in `IFNULL(number, '07')`;
- it uses the number of an ENUM or SET other than to sort by it, or sorts by one in a
  way that DuckDB's plan does not show, for example one of another engine's table;
- it compares rows that are more than columns, constants and `+`, `-` or `*` of them, or constants of several
  types for one column, or `x IN (SELECT y ...)`, `x > ANY (SELECT y ...)` have columns
  of different collations;
- it calculates with `~a` (`~a & 1` runs in DuckDB), shows a ZEROFILL column or makes
  text of it, reads a YEAR(2), uses `%` of a FLOAT,
  compares a YEAR with a number below 100, has `SELECT DISTINCT` with ORDER BY of a column that is not
  selected, or NOT while `sql_mode` has `HIGH_NOT_PRECEDENCE`;
- it makes a DATE, DATETIME or TIME of text, or compares one with a text column, and
  among the rows is a text that is no whole date or that DuckDB reads in another way, such as
  `''`, `'20240131'` or `'0000-00-00'`. The engine looks for such text before the query starts, in
  the rows that its conditions on numbers and dates leave. If the text is calculated in a way that
  it does not follow, MariaDB runs the query, too;
- it compares a DATETIME, TIMESTAMP or TIME column with a number column, or a DATETIME column with a text column without a CAST;
- it is an `INSERT ... SELECT` that converts text to numbers and `sql_mode` is strict;
- it takes `GREATEST()` or `LEAST()` of more than four texts, the difference of two dates,
  `AVG(date)`, an INTERVAL with a fraction that is no constant, text from a column or two units such as `YEAR_MONTH`,
  or builds or searches JSON;
- it compares or calculates with `JSON_EXTRACT()` other than in a comparison with one
  constant;
- it reads a VIRTUAL column whose value depends on the session, for example the date of
  a TIMESTAMP, or a constant with more than 38 digits;
- it uses `GROUP_CONCAT()` with several DISTINCT values or with one sorted by another value. A text
  that `group_concat_max_len` cuts has no warning in DuckDB;
- it uses a recursive UNION on text, or EXCEPT or INTERSECT
  whose text has different collations in three or more parts or in `x IN (SELECT ...
  EXCEPT SELECT ...)`;
- it makes text of a YEAR column that has the year 0, which is `0000` in MariaDB;
- it takes a function other than `YEAR()` of a DATE or DATETIME column that may have the
  date `0000-00-00`, or uses a date with a year of two digits, such as `'01-04-15'`;
- it takes `EXTRACT()` of a TIME column with values outside a day, `DATE_FORMAT()` of a
  TIME or with `%Z` or `%z`, or `STR_TO_DATE()` with a format that leaves out the year,
  month or day, also if only one row of the column has such a format;
- the pattern of LIKE has a backslash and is no constant, or ends with one;
- it searches for a regular expression that is not a constant, that RE2 does not know
  (`(?=`), that has `[:graph:]`, `[:print:]` or `[:word:]`, or `[:upper:]` or `[:lower:]` together with
  other characters, or that finds empty
  text in `REGEXP_REPLACE()`, `REGEXP_INSTR()` or `REGEXP_SUBSTR()`;
- it adds the numbers of an ENUM or SET, or makes text of a FLOAT or DOUBLE column with numbers whose text
  is longer than the 12 or 22 characters that MariaDB gives it;
- a quotient, average or `MEDIAN()` becomes text without `ROUND()`, or `a || b` is used without
  `PIPES_AS_CONCAT`, which is `OR` in MariaDB;
- it reads a DECIMAL column with more than 38 digits and a scale above 18, or puts a VARBINARY or BLOB column
  into `CONCAT()` that has other bytes than ASCII, quotes or backslashes;
- it calculates with INET4, INET6 or BIT columns, which DuckDB has as text or BLOB. `bit_column = b'101'`
  runs in DuckDB if both have the same number of bytes;
- it reads a table of another engine that has a date such as `0000-00-00` or `2024-01-00`
  among the rows and columns that the query needs. A query reads the DATE, DATETIME and
  TIMESTAMP columns of such tables once before it starts to look for one;
- it has `ROUND()` or `TRUNCATE()` of a constant with more digits than the constant,
  such as `ROUND(1000, 1)`, inside another function, or `ROUND(integer, -1)` where the result may not fit;
- it takes `FORMAT()` of text, `BIN()` or `OCT()` of anything
  but an integer, `JSON_QUOTE()` of a number, `UNIX_TIMESTAMP()` or
  `TIME_TO_SEC()` with a fraction of a second, `AVG()` of `YEARWEEK()`, or `AVG()` of `HOUR()`,
  `BIT_COUNT()` or `ORD()` if a value in the column is so large that the average has more digits than MariaDB says;
- it compares a UUID column with text that is no UUID, or a number with `b'1'` or `x'01'`;
- it compares two constants inside a function that are equal only by the collation, as in
  `NULLIF('A ', 'a')`;
- `sql_mode` has `PAD_CHAR_TO_FULL_LENGTH`, and it shows a CHAR column or calculates with one;
- it calls a stored function or UDF, or `sql_mode` has `ORACLE` or `EMPTY_STRING_IS_NULL`;
- it takes a DATE, DATETIME or TIME as a condition, or a TIME as a date;
- it has a recursive CTE with `UNION DISTINCT` that calculates its values, or one that
  reads itself twice, in a subquery or on the outer side of a join. With `UNION DISTINCT`
  of plain columns DuckDB follows also a chain of more than 1000 steps, where MariaDB stops;
- it is an `INSERT ... SELECT` with a strict `sql_mode` that divides by a column, or adds
  an INTERVAL to one, in another place than the select list, behind AND, OR or IN, with a
  LIMIT or in a transaction of several statements. Or it takes a logarithm or
  `STR_TO_DATE()` of a column. Behind a comparison, BETWEEN, `GREATEST()`, `CONCAT()` and
  the like, too, where MariaDB may stop at a NULL;
- it is an `INSERT ... SELECT` of a quotient or average into a DOUBLE, or a DECIMAL with
  more digits than MariaDB shows;
- it has DISTINCT and WITH ROLLUP but no ORDER BY;
- it has `SQL_CALC_FOUND_ROWS` and a LIMIT, and is a UNION or reads a table of another engine.

This is slower on large tables.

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
| `CONVERT(expr, TYPE)` | Native `CastExpression`; SIGNED and UNSIGNED have 64 bits; no added CONVERT USING support |
| `CURRENT_TIME()` / `CURRENT_DATE()` / `CURRENT_TIMESTAMP()` | No-arg SQL-value function AST (`get_current_time` / `current_date` / `get_current_timestamp`), not shadowable by a same-named column; TIME/TIMESTAMP precision 0–6 accepted but ignored |
| `STRAIGHT_JOIN` | Regular qualified join or conditionless CROSS JOIN; SELECT modifier ignored, join ordering not enforced |
| Conditionless plain `JOIN` (no ON/USING) | Native CROSS JOIN; not a general extension to conditionless outer/qualified joins |
| `REGEXP` / `NOT REGEXP` / `RLIKE` / `NOT RLIKE` | Native regex operator AST and NOT handling. Case follows the collation; MariaDB runs patterns that DuckDB does not know or reads in another way |
| `LIMIT offset, count` | Native limit/offset modifier; parameter numbering follows source order |
| `DISTINCTROW` | Native DISTINCT |
| `HIGH_PRIORITY`, `SQL_NO_CACHE`, `SQL_CACHE`, `SQL_BUFFER_RESULT`, `SQL_SMALL_RESULT`, `SQL_BIG_RESULT`, `SQL_CALC_FOUND_ROWS` | Parsed and ignored; with a LIMIT DuckDB counts the rows in a second query |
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
correctness or universal pushdown eligibility.

### Deliberate refusals and remaining gaps

| Input / feature | Current behavior |
|---|---|
| Double-quoted string with `ANSI_QUOTES` off, e.g. `WHERE product = "MariaDB mug"` | SELECT/source pushdown is declined before DuckDB parsing. MariaDB evaluates its string semantics; the dialect does not reinterpret the token. An UPDATE or DELETE runs row by row. |
| `#` comments, potential dollar-quote openers, mismatched `--` or nested comments | Pushdown declined; inert occurrences inside validated quoted regions and dollar signs within ordinary ASCII identifiers remain allowed. |
| Executable/versioned comments (`/*!...*/`, `/*M!...*/`) | Pushdown declined, including version-gated forms. No silent treatment as an ordinary DuckDB block comment. |
| Quote-boundary backslash mismatches, malformed regions, NUL in SQL source, E-prefixed or charset-introduced literals | Pushdown declined according to the session's actual quote flags. `NO_BACKSLASH_ESCAPES` does not bypass the other safety checks. |
| Non-ASCII text | Bare non-ASCII tokens and non-ASCII in non-UTF8 client charsets are declined. Quoted UTF-8 text must also survive DuckDB normalization byte-for-byte, so an authorized identifier cannot change during parsing. |
| Reserved-word aliases | No blanket keyword unreservation or text-based alias repair; use an explicit backtick-quoted alias. MariaDB runs a query that DuckDB cannot parse. |
| `sql_mode` operators, literal values, regex/coercion/collation semantics | Fixed-profile parity only; no general mode propagation. MariaDB runs queries with `\|\|`. N/X/B literals and boundary-preserving backslashes retain existing value-semantic gaps. |

A factory refusal, including failure of variable-aware preparsing before admission, permits MariaDB's normal row-interface path; it does not guarantee that every fallback plan is supported. DuckDB parses and binds a query before it is accepted; if that fails, MariaDB runs it. An error while an accepted query runs is reported, and the query is not tried again. Cross-engine WHERE fragments and generated DDL/DML remain separate text channels, not reasons to restore top-level rewrites.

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

### DECIMAL with more than 38 digits

DuckDB holds up to 38 digits. A wider column with a scale up to 18 is a `DECIMAL(38,scale)`: queries run in DuckDB, and a number with more than 38 - scale digits before the point is refused with an error. So is one next to a number with more digits after the point (`big + 0.5`), if both together need more than 38. MariaDB runs a query with a product of such columns that has a scale above 18. With a larger scale the column is a `VARCHAR` with the number as MariaDB prints it: no leading zeros, all digits of the scale, and no sign for zero, such as `-0.50` for a scale of 2. All digits stay, and a primary key works, because equal numbers have equal text. A SELECT that reads such a column runs in MariaDB row by row, and so do UPDATE and DELETE with a condition on it. That holds for every wide column of a table of another engine. Quack sessions see the text.

`duckdb_use_double_for_decimal=ON` stores a new column as `DOUBLE`, which keeps about 15 digits. This was the default before, and such columns keep working; the error log names them once, and `ALTER TABLE ... FORCE` changes them. Digits that are lost already do not come back. `FORCE` always copies the table.

### INET6 and INET4

They are stored in DuckDB as text in a `BLOB`. DuckDB cannot order them as addresses or compare them with other types. A query runs in DuckDB only if it shows, counts or groups by such a column, tests it for NULL or joins it to a column of the same type; any other query runs in MariaDB row by row, and so do UPDATE and DELETE on it.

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
| Collations | -- | A SELECT and a PRIMARY KEY follow the collations of MariaDB. Quack sessions only know about case and accents |
| `$` in `REGEXP` | end of the text only | Matches before a newline at the end of the text in MariaDB, too |
