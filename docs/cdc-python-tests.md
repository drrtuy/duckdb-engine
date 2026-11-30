# Python-тесты CDC

Описание файлов `mysql-test/duckdb/cdc*.py` для текущего bundled CDC: daemon `DUCKDB_CDC` находится в `ha_duckdb.so`. Выделение отдельного модуля/пакета описано в [плане разделения](cdc-plugin-separation-plan.md), но ещё не реализовано.

Набор разделён на unit/mock tests, функциональные integration tests, fault/recovery tests, package smoke и отдельный нагрузочный harness. Это не единый автоматический test runner; Python-файлы запускаются явно.

## 1. Состав набора

### Helpers и unit/mock tests — без MariaDB servers

| Файл | Назначение |
|---|---|
| [cdc_benchmark_stats.py](../mysql-test/duckdb/cdc_benchmark_stats.py) | Helper parser для stdout/stderr sysbench: transactions/TPS, query counters, retries и validation errors. MySQL counter mode учитывает перенос successful zero-affected DML в OTHER. Самостоятельного тестового прогона не содержит. |
| [cdc_benchmark_stats_test.py](../mysql-test/duckdb/cdc_benchmark_stats_test.py) | Unit tests parser: conservation counters, zero-affected DML, retry prefixes, ошибки/неполные отчёты. В baseline — 19 tests. |
| [cdc_benchmark_reuse_test.py](../mysql-test/duckdb/cdc_benchmark_reuse_test.py) | Unit/mock tests preflight `--reuse`: допустимый profile, hashes/checkpoint, корректировка команд и отсутствие bootstrap/load. Читает AST соседнего `cdc_benchmark.py`, не запускает sysbench/MariaDB. В baseline — 7 tests. |
| [cdc_source_head_test.py](../mysql-test/duckdb/cdc_source_head_test.py) | Восемь mock-проверок `source_head`: bootstrap floor, rotation metadata, trimming только распознанного metadata-tail. Не допускает скрыть неизвестный или транзакционный event. Это собственный main, не unittest TestCase. |

Импорт общего fixture может создать пустой `/tmp/cdc-plugin-*`; сам по себе он servers не запускает.

### Функциональные integration и fault/recovery tests

Все перечисленные файлы используют общий fixture `cdc_plugin_integration.py`.

| Файл | Что проверяет | Итоговый JSON в каталоге artifacts |
|---|---|---|
| [cdc_plugin_integration.py](../mysql-test/duckdb/cdc_plugin_integration.py) | Одновременно общий fixture и самостоятельный legacy CDC test. Создаёт source InnoDB/target DuckDB, проверяет OFF/ON, DML, transaction/checkpoint, rotation, target crash/replay, source availability/reconnect, TLS/row-image rejection, DDL barriers, unresolved intent и выгрузку CDC. Экспортирует SQL/status/drain/server helpers. | `summary.json` |
| [cdc_table_filter_integration.py](../mysql-test/duckdb/cdc_table_filter_integration.py) | Qualified allowlist нескольких баз, selected/excluded/mixed DML, checkpoint-only skip, target crash/replay, identity mismatch, case mode, MINIMAL rejection и selected DDL rejection scenario. Без аргументов дополнительно запускает изолированные дочерние scenarios. | `table-filter-summary.json` для каждого fixture |
| [cdc_table_filter_ddl_integration.py](../mysql-test/duckdb/cdc_table_filter_ddl_integration.py) | Selected/excluded DDL, qualified/default scope, rename boundaries, unsupported ALTER, prior-DML prefix, prepared/done/unmarked crash windows, ambiguous ALTER, case folding и source verification до journal replay. Без аргументов запускает также дочерние scenarios. | `table-filter-ddl-summary.json` для каждого fixture |
| [cdc_ddl_recovery_integration.py](../mysql-test/duckdb/cdc_ddl_recovery_integration.py) | Legacy DDL journal/recovery. Удерживает table/checkpoint locks и делает SIGKILL собственного target в контролируемых точках TRUNCATE/ALTER/RENAME; проверяет восстановление либо fail-closed при неоднозначности. | `ddl-recovery-summary.json` |
| [cdc_spool_group_integration.py](../mysql-test/duckdb/cdc_spool_group_integration.py) | RAM-группа до fsync не видна applier/checkpoint; SIGKILL до flush и повтор из durable cursor; byte/timer triggers, oversized whole transaction, flush завершённой группы при OFF и replay при ON. | `spool-group-summary.json` |
| [cdc_batch_ready_integration.py](../mysql-test/duckdb/cdc_batch_ready_integration.py) | Regression serialized-size batch budget: полные batches применяются до длинного timer, хотя payload bytes ниже budget; partial tail продолжает ждать, остаётся durable и применяется ровно один раз после restart. | `batch-ready-summary.json` |
| [cdc_active_shutdown_integration.py](../mysql-test/duckdb/cdc_active_shutdown_integration.py) | Пять SIGTERM/restart циклов при активном SQL applier и удерживаемом checkpoint lock. Проверяет чистый выход и exact source/target rows после resume. | `active-shutdown-summary.json` |
| [cdc_shutdown_order_gdb.py](../mysql-test/duckdb/cdc_shutdown_order_gdb.py) | Детерминированная lifecycle-проверка. Non-stop GDB останавливает checkpoint worker перед UPDATE; SIGTERM не должен пропустить полный teardown до освобождения worker. Затем проверяются exit 0, restart, данные и checkpoint. | `shutdown-order-gdb-summary.json`, также `gdb-mi.log` |
| [cdc_fault_recovery_integration.py](../mysql-test/duckdb/cdc_fault_recovery_integration.py) | Filtered source SIGSTOP/SIGCONT/reconnect; два source SIGKILL с незакоммиченной mixed transaction и проверкой rollback; совместный crash source/target с durable backlog, target-first startup без source, recovery gate и последующий exact replay. | `fault-recovery-summary.json` |

`drain` в общем fixture проверяет не только received=applied, но и source transaction head, отсутствие RAM buffered records и точное совпадение строк. Состояние ERROR может быть ожидаемым результатом negative scenario; такой test проходит только при сохранённых данных/checkpoint и нужной диагностике.

### Специализированные прогоны

| Файл | Назначение и отличие от integration suite |
|---|---|
| [cdc_binlog_gate.py](../mysql-test/duckdb/cdc_binlog_gate.py) | Низкоуровневый gate пути `BINLOG` → DuckDB, не end-to-end CDC reader/spool test. Сам читает source binlog file, формирует bundles и через persistent SQL session проверяет COMMIT/ROLLBACK данных вместе с test checkpoint, rejection обычного SQL и partial row images. Имеет собственные fixture/constants, не использует общий `CDC_TEST_*` override mechanism. |
| [cdc_package_smoke.py](../mysql-test/duckdb/cdc_package_smoke.py) | Получает уже извлечённый installation prefix. Находит actual module/config, проверяет отсутствие приватных Connector/C exports при наличии nm, штатную GAMMA загрузку без CDC и явную загрузку CDC под той же GAMMA policy с runtime OFF, persistence строки и clean shutdown. Использует Unix socket, сеть выключена. |
| [cdc_benchmark.py](../mysql-test/duckdb/cdc_benchmark.py) | Отдельный actual-CDC sysbench harness: source и один batched target либо два target с разными batching profiles. Bootstrap, workload, samples lag/receive/apply, source fence, drain, полные ordered hashes, retries и clean shutdown. Это нагрузочный эксперимент, не часть обычного functional loop. |

## 2. Зависимости между файлами

```text
cdc_plugin_integration.py
    ← batch_ready / spool_group / ddl_recovery
    ← active_shutdown / shutdown_order_gdb / source_head_test
    ← cdc_table_filter_integration.py
        ← cdc_table_filter_ddl_integration.py
            ← cdc_fault_recovery_integration.py

cdc_benchmark_stats.py ← cdc_benchmark.py
                      ← cdc_benchmark_stats_test.py
cdc_benchmark.py       ← cdc_benchmark_reuse_test.py (читает AST)
```

Filtered DDL импортирует и общий fixture напрямую; fault test импортирует общий fixture и оба filtered modules. Все эти siblings должны присутствовать в checkout, а не только локально как untracked files.

**Не импортируйте integration scripts для discovery:** `cdc_active_shutdown_integration.py`, `cdc_spool_group_integration.py`, `cdc_ddl_recovery_integration.py`, `cdc_shutdown_order_gdb.py` выполняют main при импорте. `cdc_benchmark.py` разбирает CLI arguments на верхнем уровне. `--help` используйте только у argparse entry points benchmark/package smoke; остальные scripts не предоставляют универсального help-mode.

## 3. Окружение и безопасность

Для unit/mock tests достаточно Python 3 и стандартной библиотеки. Общий fixture не требует pip dependencies.

Для server integration в текущем виде нужны:

- Linux и запуск от root: scripts используют `mariadb-install-db --user=root`.
- `mariadb`, `mariadb-install-db`, source/target `mariadbd`, модуль с `DUCKDB_CDC=ON`, собранный под target SDK/server.
- Installed MariaDB test TLS assets в `/usr/share/mariadb/mariadb-test/std_data`: `cacert.pem`, `untrusted-cacert.pem`, `server-cert.pem`, `server-key.pem`.
- Для GDB test — `/usr/bin/gdb` с возможностью отладки собственного дочернего процесса. Если окружение запрещает ptrace, это blocker проверки, а не доказательство корректного shutdown; не ослабляйте системные ограничения автоматически.
- Для benchmark дополнительно — sysbench с MySQL driver и `/usr/share/sysbench/oltp_read_write.lua`, `mariadb-dump`; parser assumptions проверялись на sysbench 1.0.20.

Общий fixture использует TCP 24491/24492; `cdc_binlog_gate.py` использует те же порты. Benchmark использует source 24591, target 24592/24594; 24593/24595 в нём — reader server IDs, не отдельные TCP listeners. **Прогоны с общими портами должны идти последовательно.**

Integration scripts создают собственные datadir/spool под `/tmp/cdc-plugin-*`; binlog gate — `/tmp/cdc-binlog-gate-*`; package smoke — `/tmp/cdc-package-*`. Они сохраняют artifacts и останавливают собственные процессы. Fault tests намеренно используют SIGKILL/SIGSTOP и locks только на созданных ими fixtures. Не подставляйте production datadir/spool и не направляйте их на системную MariaDB.

Есть намеренно устаревшие defaults target binary для отдельной локальной 11.4-сборки. Не считайте их автоматически совместимыми с installed SDK. Для общего fixture явно задавайте matching binaries и module.

## 4. Запуск unit/mock tests

Все команды ниже выполняются из корня checkout.

```bash
python3 -B mysql-test/duckdb/cdc_benchmark_stats_test.py
python3 -B mysql-test/duckdb/cdc_benchmark_reuse_test.py
python3 -B mysql-test/duckdb/cdc_source_head_test.py
```

Ожидаемый baseline — 19+7+8 checks/tests. Это проверки parser/preflight/head logic, не запуск CDC applier. Не заменяйте запуск source-head script одним unittest discovery: его проверки находятся в собственном main.

## 5. Последовательный functional/fault прогон

Пример для installed MariaDB 13.2.2 и модуля, собранного строго под его SDK:

```bash
export CDC_TEST_SOURCE_BINARY=/usr/sbin/mariadbd
export CDC_TEST_TARGET_BINARY=/usr/sbin/mariadbd
export CDC_TEST_PLUGIN="$PWD/build/ha_duckdb.so"

(
for test in \
  cdc_plugin_integration \
  cdc_batch_ready_integration \
  cdc_table_filter_integration \
  cdc_table_filter_ddl_integration \
  cdc_ddl_recovery_integration \
  cdc_spool_group_integration \
  cdc_active_shutdown_integration \
  cdc_shutdown_order_gdb \
  cdc_fault_recovery_integration
do
  python3 -B "mysql-test/duckdb/${test}.py" || exit "$?"
done
)
```

Подоболочка останавливается на первом failed script и сохраняет ненулевой exit code, не завершая интерактивную родительскую shell.

- `CDC_TEST_PLUGIN` по умолчанию — `build/ha_duckdb.so` относительно checkout общего fixture; override полезен для проверки извлечённого package module.
- `CDC_TEST_SOURCE_BINARY` default — `/usr/sbin/mariadbd`; target default — `/git/BuildOf_mdb-w-duckdb/sql/mariadbd`.
- `CDC_TEST_SOURCE_CASE_MODE` / `CDC_TEST_TARGET_CASE_MODE` задают startup `lower_case_table_names`. Обычно не выставляйте их вручную: filtered suites сами создают нужные isolated scenarios.
- Эти overrides не действуют на независимый `cdc_binlog_gate.py`, package smoke или CLI benchmark.

На baseline до разделения получены: legacy 72, batch-ready 36, filtered DML 237 с дочерними fixtures, filtered DDL 341 с дочерними fixtures, legacy DDL recovery 28, group spool 33, active shutdown 22, GDB 23, combined/source fault 83 — суммарно **875 assertions**. Число assertions является результатом конкретного прогона, не версией публичного интерфейса tests.

## 6. Package smoke

Передайте prefix **извлечённого пакета**, а не архив и не установленную системную директорию:

```bash
python3 -B mysql-test/duckdb/cdc_package_smoke.py /path/to/extracted-prefix \
  --server /usr/sbin/mariadbd
```

Опции: `--install-db`, повторяемый `--install-db-arg`, `--client`, `--server`. Они позволяют выбрать matching tools; автоматического исправления ABI mismatch нет. Baseline — 86 assertions. Если nm отсутствует, private-export check может быть SKIPPED — такой прогон не доказывает symbol isolation.

**Безопасность упаковки:** smoke ничего не упаковывает. Если предварительно вызываете CPack из cache с абсолютными install destinations, обязательно задайте `-D CPACK_SET_DESTDIR=ON`. На момент написания безопасный default не закреплён в CMake: запуск без этого флага может затронуть host `/etc` и не включить config в TGZ. Не повторяйте такую упаковку. Подробнее — [этап 0 плана](cdc-plugin-separation-plan.md#этап-0-воспроизводимый-baseline).

## 7. Benchmark — отдельно и только по явному решению

```bash
out=$(mktemp -d /tmp/cdc-smoke.XXXXXX)
python3 -B mysql-test/duckdb/cdc_benchmark.py "$out" \
  --source-server /usr/sbin/mariadbd --target-server /usr/sbin/mariadbd \
  --plugin "$PWD/build/ha_duckdb.so" --batched-only --table-filter \
  --rows 1000 --tables 2 --threads 4 --rate 100 --seconds 10
```

Это небольшой smoke example, **не 2000-TPS capacity gate**. Output directory должен уже существовать, быть пустым и иметь путь не длиннее 75 байт. Текущие guards: не более 1M суммарных строк, 600 секунд, 64 threads и requested 2000 TPS; дополнительно проверяются ресурсы. Эти пределы не доказывают производительность на верхней границе.

- `--batched-only` запускает один target вместо dual-target сравнения.
- `--table-filter` использует `cdc_bench.*`; иначе legacy database mode.
- `--batch-timeout-ms`, `--spool-group-timeout-ms`, `--spool-group-bytes` задают соответствующие budgets/timers.
- `--reuse <previous-artifacts>` повторно использует физические datadir/spool и **изменяет fixture**. Нужны исходный `status=pass`, clean shutdown, совпадающий profile/versions/module, hashes и согласованное состояние. Это не универсальный restore и не способ обойти failed summary. Не запускайте против сохранённого эталона без согласования.
- `--capture-only` / `--capture-no-fsync` предназначены для отдельно инструментированных экспериментов, не обычной проверки durability. Сами flags не переделывают production plugin в такой режим.

Benchmark использует собственные CLI options, а не `CDC_TEST_*` variables. Его следует запускать явно, не включать автоматически в functional loop.

## 8. Интерпретация результатов и ограничения

Проверяйте одновременно process exit code, JSON status, assertions и cleanup/server exits. В части старых entry points cleanup error даёт ненулевой exit code, даже если ранее выставленный JSON status остался pass.

Для integration обычно используется `status=pass/fail`, для package smoke — `passed/failed`; benchmark дополнительно может вернуть `not_caught_up`. Дочерние filtered scenarios имеют отдельные artifacts/summary. Общий JSON родителя не заменяет просмотр child return codes и cleanup errors.

SIGKILL проверяет process crash, не потерю питания/kernel page cache. SIGSTOP — зависший source, не настоящий network partition. Python suite не заменяет standalone C++ spool CRC/torn-tail/fsync-EIO tests, ASan/UBSan, MTR или SDK/package matrix. Smoke и совпавшие hashes не означают production certification или максимальную capacity.

Исторические результаты и ограничения последнего baseline: [план разделения, этап 0](cdc-plugin-separation-plan.md#этап-0-воспроизводимый-baseline). Подключение реальной реплики: [cdc-replica-setup.md](cdc-replica-setup.md).
