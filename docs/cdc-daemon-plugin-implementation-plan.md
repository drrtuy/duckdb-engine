# План первой реализации batched CDC как MariaDB daemon plugin

## Статус и цель

Первый функциональный MVP реализован в `cdc/` и зарегистрирован как `DUCKDB_CDC` в `ha_duckdb.so`. Разделы ниже сохраняют исходный план; статус и ограничения реализации приведены отдельно. Это не утверждение о готовности всех описанных гарантий или достижении целевых 400 TPS.

### Реализованный объём

- В этой ветке фоновый daemon plugin включён в сборку по умолчанию (`DUCKDB_CDC=ON`, отключение сборки — явным OFF), но runtime enablement по-прежнему OFF; reader и один applier работают отдельными потоками внутри `mariadbd`. Штатный пакетный `duckdb.cnf` сохраняет `plugin-maturity=gamma` и загружает engine и существующие функции по именам, без автозагрузки экспериментального CDC. Для загрузки CDC оператор явно задаёт `plugin-load-add=DUCKDB_CDC=ha_duckdb.so`. В текущем descriptor maturity уже gamma (изменение a4f837a4717), поэтому ослабление server policy до experimental не требуется; production readiness этим не установлена. Доставка CDC в библиотеке не означает включение репликации.
- Connector/C связан приватным PIC static archive с локально скрытыми символами. `dlmopen` не используется: он оказался небезопасен при повторном создании потоков с отдельной libc.
- Reader требует TLS с проверкой сертификата, `mysql_native_password`, ROW/FULL/CRC32. Чтение восстанавливается по file/position, а MariaDB GTID используется для распознавания исходных транзакционных границ. Автоматическое GTID-переключение источника не реализовано.
- Сегментированный spool с CRC32, групповым fsync, exclusive lock, проверкой identity, восстановлением незавершённого хвоста и удалением целиком применённых старых сегментов. `Run`/`flush_group` в `cdc/plugin.cc` накапливают только завершённые source transactions; `Spool::AppendBatch` в `cdc/spool.cc` публикует index/sequence после sync всех затронутых сегментов. Reader reconnect cursor может опережать durable received только в пределах живого RAM-буфера, не сохраняя это опережение как checkpoint.
- Batches из целых исходных транзакций применяются через локальный SQL service и `BINLOG` внутри одного SQL transaction. Данные и checkpoint в `_duckdb_cdc.checkpoints` фиксируются вместе.
- Ограниченные CREATE/DROP/RENAME/TRUNCATE и ADD/DROP COLUMN, принудительный `ENGINE=DuckDB`, durable journal и остановка на неподдерживаемом DDL. `Applier::Impl::Ddl/Recover` в `cdc/applier.cc` записывают снимки обоих каталогов до DDL и completion marker после успешной проверки. При совпадении исходного состояния операция повторяется; выполненные DROP/RENAME распознаются без повтора, TRUNCATE допускает безопасный повтор, а подтверждённый marker позволяет закончить checkpoint без повторного CREATE/ALTER.
- OFF/ON, restart, ротация и выгрузка CDC управляют потоками кооперативно. Ранний engine callback `quack_pre_shutdown` в `ha_duckdb_quack.cc` сначала сохраняет остановку Quack, затем вызывает `cdc::Shutdown` из `cdc/plugin.cc` и join-ит CDC до демонтажа plugin/table infrastructure. Поздние engine/daemon deinit также вызывают идемпотентную остановку как fallback.

### Границы первого MVP

- Bootstrap должен заранее обеспечить совпадающую схему и данные в настроенной базе вместе с исходной file/position. Независимые локальные записи и DDL запрещены эксплуатационным контрактом, но не блокируются отдельным engine-level механизмом; аналитическим пользователям нужны только права чтения.
- Один источник и один ordered applier. Legacy-режим `database` по-прежнему ограничен одной базой и блокирует транзакции вне неё. Режим `include_tables` выбирает таблицы нескольких баз для DML и поддержанного whitelist DDL. Неизвестное/неоднозначное DDL останавливает поток даже на предположительно исключённой таблице.
- Максимальная исходная транзакция ограничена 64 MiB. Запланированная потоковая обработка более крупных транзакций пока отсутствует. Начальный лимит spool — 1 GiB; минимальный настраиваемый — 256 MiB.
- Старые записи `_duckdb_cdc.ddl_intents` без снимков требуют ручной сверки. Новый `_duckdb_cdc.ddl_recovery` хранит исходные/итоговые снимки и completion marker. При расхождении каталогов восстановление останавливается. Для CREATE/ALTER остаётся неоднозначное окно после выполнения SQL, но до durable marker: изменившуюся схему без marker нельзя автоматически подтвердить, пока не реализован ожидаемый post-DDL schema fingerprint. Такой случай проверен SIGKILL-тестом и остаётся fail-closed. Снимки включают MySQL SHOW CREATE и DuckDB names/types/nullability/defaults; это обнаружение изменений относительно собственных снимков, не доказательство полной междвижковой эквивалентности типов.
- DDL-parser намеренно ограничен ASCII, не допускает выражения DEFAULT, UNIQUE, generated columns, partitioning и произвольный ALTER. DDL с TIMESTAMP отклоняется до реализации исходного временного контекста и неявных timestamp-defaults. Это ограничение DDL, не общий запрет row events для заранее созданных temporal-колонок.
- Не реализованы XA, MINIMAL/FULL_NODUP, сжатые/зашифрованные event formats, автоматический failover и resnapshot. Source file positions ограничены 32 битами текущего Connector/C dump API.
- Счётчики `received`/`applied` означают последовательности spool records, включая служебные границы rotate; `spool_bytes` — физически удерживаемые байты, включая применённый хвост активного сегмента. Новые `pending_records`/`pending_bytes` считают точную известную неприменённую очередь и payload bytes (включая FDE/rotate), не число пользовательских транзакций. `received_file/position` и `applied_file/position` публикуют source coordinates. `pending_age_seconds` — возраст самого старого известного события очереди, а `apply_lag_seconds` становится UNKNOWN при отсутствии открытого source connection. Это локальные spool snapshots, а не гарантия достижения upstream head. `metrics_ready=0` означает незавершённую инициализацию; timestamp=0 означает неизвестное время. Заголовки имеют секундное разрешение, отрицательные clock-skew интервалы ограничены нулём.
- `last_apply_us`/`apply_us`/`apply_calls` включают завершённые попытки Apply, в том числе ошибочные; `apply_stage` показывает текущую стадию. `last_injection_us` измеряет BINLOG encoding/application, `last_checkpoint_us` — checkpoint UPDATE вместе с вызываемым им engine flush, `last_commit_us` — явные COMMIT. `last_ddl_us` охватывает всю DDL-операцию и пересекается с checkpoint/commit durations. Отдельная чистая DeltaAppender flush duration пока не инструментирована. SHOW-переменные снимаются по отдельности и не образуют атомарный многоколоночный snapshot.
- Connect/read/write timeouts не дают строгой верхней границы времени DNS resolution или завершения DuckDB commit.
- Полный CDC performance gate на 8 × 10 млн строк ещё не выполнен; результаты native replication не являются измерением этого CDC.

### Фильтрация таблиц: DML, DDL и recovery, этапы 1–3

Matcher `TableSelection` и тип `TableKey` из `cdc/table_filter.h`/`cdc/table_filter.cc` подключены к production: `Run` в `cdc/plugin.cc` создаёт selection, `ReadMap` в `cdc/events.cc` вызывает matcher, а `Applier::Impl::Apply` в `cdc/applier.cc` валидирует выбранные qualified table names. Startup-параметр `duckdb-cdc-include-tables` задаёт allowlist и взаимоисключается с `duckdb-cdc-database`. Отсутствие нового параметра сохраняет legacy-режим; явный пустой/пробельный allowlist — ошибка, не разрешение копировать всё.

Правила первого этапа: `database.table` и `database.*`, CSV с пробелами только вокруг элементов. Компоненты правил — некавыченные ASCII `[A-Za-z0-9_$]` длиной 1..64 байта; размер списка до 64 KiB. Пустые элементы, частичные wildcard, `%`, неоднозначные разделители и системные базы отклоняются; `_` — обычный символ, не SQL LIKE wildcard. Порядок, дубли и точные правила под `database.*` нормализуются в стабильную строку с версией формата и source `lower_case_table_names`. SHA256 канонической строки включён в версионированный filtered binding checkpoint/spool. В filtered checkpoint legacy-колонка `source_database` пуста: область задаёт binding. Старые identity однобазового режима не переинтерпретируются; автоматической миграции нет.

При mode=0 сравнение побайтовое, при mode=1/2 регистр ASCII сворачивается. Полное Unicode case folding не реализовано: если оно необходимо для сравнения, matcher выдаёт ошибку вместо тихого несовпадения. Wildcard не требует сворачивания table name и может выбрать сырое имя из metadata, в том числе с Unicode/пунктуацией; поддержка такой таблицы decoder/applier проверяется отдельно. Пустые/NUL-containing metadata names отклоняются.

Фильтрация выполняется после durable spool: исходные события, в том числе исключённых таблиц, остаются в spool. Это не сокращение сетевого потока и не security boundary. `DecodeSelected` в `cdc/events.cc` отслеживает table_id в границах исходного statement, сохраняет порядок выбранных событий, переносит STMT_END на последнюю выбранную строку и пересчитывает её CRC32. Общий CRC32 helper перенесён без изменения алгоритма из spool в `cdc/crc32.h`. Проверяются FDE, checksums, границы TABLE_MAP/row headers и bitmaps; полного декодирования значений исключённых строк нет. Длины row post-header проверяются для реально встреченного типа, а не неиспользуемых FDE slots: источник 13.2.2 объявляет для DELETE_ROWS v2 длину 30 при генерации обычных v1 events.

Выбранная проекция смешанной транзакции применяется атомарно с checkpoint; полностью исключённая транзакция продвигает только служебный checkpoint. Незавершённые filtered payloads не допускаются к apply, кроме исходных FDE-only rotation markers. Выбранные строки требуют полных column bitmaps, включая защиту от session-level MINIMAL при global FULL. Runtime filtered apply требует CRC32. Upstream INCIDENT останавливает filtered reader вместо тихого пропуска.

Case mode берётся из фактического target `lower_case_table_names` и входит в binding. Reader проверяет равенство source mode при каждом соединении до открытия dump; при filtered startup и spool apply, и восстановление pending DDL journal ждут первой успешной проверки. `Run` в `cdc/plugin.cc` вызывает отложенный `Applier::Recover` из `cdc/applier.cc` до первого Apply; `metrics_ready` остаётся 0, а `apply_stage` — RECOVERING до завершения восстановления. Поэтому для старта filtered replay требуется доступный source. Legacy recovery в Init/offline replay не менялись. Перестановка/дубли/поглощение wildcard сохраняют binding, изменение выбранного набора или case mode — ошибка. Увеличение allowlist требует согласованного bootstrap; нельзя обходить mismatch очисткой checkpoint/spool или новым stream без bootstrap.

DDL-этап использует полный существующий whitelist, не prefix/regex classifier. `DecodeSelected` в `cdc/events.cc` принимает отдельный standalone DDL GTID с QUERY; mixed row/DDL, XA и statement-based DML запрещены. `PlanFilteredDdl` из `cdc/ddl.cc` вызывается в `Applier::Impl::Ddl/Recover` (`cdc/applier.cc`): сначала разбирает SQL целиком, затем разрешает database.table по явному qualifier либо QueryEvent database. Чужой default database не исключает явно выбранную таблицу. Поддержаны CREATE TABLE, DROP TABLE, TRUNCATE, одиночный RENAME и ALTER ADD/DROP COLUMN в пределах ограниченной грамматики. CREATE SELECT/LIKE, MODIFY, database-wide DDL, multi-table statements, FK/UNIQUE/generated и DEFAULT expressions кроме поддержанных литералов и неизвестный синтаксис не пропускаются даже для excluded объектов.

Перед DDL применяется и checkpoint-ится предыдущий DML-префикс. Для выбранного DDL сохраняется qualified canonical SQL и catalog snapshots в существующий journal; для доказанно excluded — только checkpoint, без target DDL/catalog validation/journal. RENAME через границу selection запрещён в обе стороны. Оба имени selected допускаются только в одной схеме: cross-schema rename не поддерживает существующий engine convertor; оба excluded могут быть в разных схемах. Selected cache validation очищается после успешно завершённого DDL.

DDL snapshots в `Applier::Impl::Snapshot` (`cdc/applier.cc`) адресуются явными database/table, не пустым legacy database. В case-insensitive filtered mode metadata lookup разрешает фактическое имя из MariaDB и проверяет соответствующий DuckDB catalog. Recovery повторно классифицирует canonical journal SQL с тем же filter binding и требует selected=true; смена filter по-прежнему блокируется до recovery. Существующий fail-closed для CREATE/ALTER после SQL, но без durable completion marker, не ослаблен. CREATE IF NOT EXISTS не ремонтирует ранее расходящуюся схему и не доказывает source schema equivalence; согласованный bootstrap, поддерживаемая схема с PK и отсутствие независимых target writes/DDL остаются условиями MVP. Автоматического создания выбранных баз нет.

Новых selected/filtered metrics counters пока нет; существующие applied/lag означают обработанный source cursor, включая отфильтрованные транзакции и excluded DDL, а не количество записанных строк.

Результаты предыдущего DML-этапа 2: matcher 99 checks pass в GCC и Clang ASan/UBSan. Добавлены `duckdb_cdc_filter_events_test` и `mysql-test/duckdb/cdc_table_filter_integration.py`. Последний создаёт изолированные source/target и проверяет mixed cross-database DML, исключённые отсутствующие targets, пустую проекцию, STMT_END, rollback при неверном типе target-колонки и replay после исправления, restart/rotation, durable backlog при смене фильтра, а также SIGKILL во время apply с заблокированным checkpoint. Отдельные fixtures проверяют case mismatch, selected/excluded DDL barriers и session-level MINIMAL. На установленном MariaDB 13.2.2 полный DML-прогон этапа 2 — 237 checks pass: основной сценарий 132 (`/tmp/cdc-plugin-v3r0m1c6/`), case mismatch 24 (`/tmp/cdc-plugin-9b8hv96x/`), согласованный mode=1 с mixed-case правилами и canonical restart 31 (`/tmp/cdc-plugin-rq_sbbfm/`), selected DDL barrier 26 (`/tmp/cdc-plugin-73x99ur7/`), session MINIMAL 24 (`/tmp/cdc-plugin-yn058sy_/`). Legacy integration 72 pass (`/tmp/cdc-plugin-f7p9du8h/`), group spool 33 pass (`/tmp/cdc-plugin-jf6e5hz1/`), DDL recovery 28 pass (`/tmp/cdc-plugin-s46n_iah/`). Filtered/legacy event unit suites прошли Clang ASan/UBSan; spool/group/metrics units проходят после выноса CRC. MTR space_reclaim с --check-testcases также pass (`/tmp/space_reclaim_mtr.XpiMYH/filter_stage2/`). Это исторический DML/recovery gate до расширения DDL; он не является полным MTR/удалённым CI или performance gate.

```bash
cmake --build build --target duckdb_cdc_table_filter_test duckdb_cdc_filter_events_test -j 3
./build/duckdb_cdc_table_filter_test
./build/duckdb_cdc_filter_events_test
CDC_TEST_TARGET_BINARY=/usr/sbin/mariadbd CDC_TEST_SOURCE_BINARY=/usr/sbin/mariadbd \
  python3 -B mysql-test/duckdb/cdc_table_filter_integration.py
```

Проверка DDL-этапа 3 на установленном MariaDB 13.2.2: `mysql-test/duckdb/cdc_table_filter_ddl_integration.py` прошёл 341 check. Основной сценарий 89 (`/tmp/cdc-plugin-last0nc1/`), rename-out 26 (`/tmp/cdc-plugin-5lc8rmiu/`), rename-in 26 (`/tmp/cdc-plugin-yht5fmhs/`), selected cross-schema 31 (`/tmp/cdc-plugin-8uvbn6a8/`), unsupported excluded MODIFY 26 (`/tmp/cdc-plugin-rnkk8vwf/`), DML-prefix barrier 27 (`/tmp/cdc-plugin-zats7bcr/`), ambiguous ALTER 47 (`/tmp/cdc-plugin-ipazb5eu/`), folded catalog/restart 35 (`/tmp/cdc-plugin-w6174iv8/`), pending journal с неподтверждённым источником 34 (`/tmp/cdc-plugin-4lwp0110/`). Последний сценарий сохраняет prepared TRUNCATE, перезапускает только owned target и подставляет свежий isolated source с иным case mode; journal/data/checkpoint остаются неизменными.

После DDL-расширения DML suite снова прошёл 237 checks (`/tmp/cdc-plugin-wmtw8hfn/` и дочерние artifacts), legacy 72 (`/tmp/cdc-plugin-s0w_nxho/`), legacy DDL recovery 28 (`/tmp/cdc-plugin-4f_rwpbu/`), group spool 33 (`/tmp/cdc-plugin-1q7tof8m/`). DDL parser и filtered event units проходят GCC и Clang ASan/UBSan. MTR space_reclaim с --check-testcases pass (`/tmp/space_reclaim_mtr.XpiMYH/filter_stage3/`). Это локальный functional/recovery gate, не полный MTR/remote CI, не межверсионная runtime-матрица и не performance/release gate.

В legacy regression обнаружен flaky test fence: после последнего XID source может асинхронно дописать BINLOG_CHECKPOINT, который production reader пропускает. Строки и spool были полностью применены, но сравнение с физическим EOF давало timeout. Тестовый `source_head()` в `cdc_plugin_integration.py` теперь снимает только непрерывный хвост распознанных FORMAT_DESC/GTID_LIST/BINLOG_CHECKPOINT и не отступает раньше bootstrap P0. На XID, QUERY или неизвестном типе обрезка останавливается. Exact row/checkpoint equality сохранены, production reader не изменён. Отдельный `cdc_source_head_test.py` — 8 checks pass, включая этот случай, unknown tail и bootstrap floor.

```bash
cmake --build build --target duckdb_cdc_ddl_test duckdb_cdc_filter_events_test -j 3
./build/duckdb_cdc_ddl_test
./build/duckdb_cdc_filter_events_test
python3 -B mysql-test/duckdb/cdc_source_head_test.py
CDC_TEST_TARGET_BINARY=/usr/sbin/mariadbd CDC_TEST_SOURCE_BINARY=/usr/sbin/mariadbd \
  python3 -B mysql-test/duckdb/cdc_table_filter_ddl_integration.py
```

Пример нового режима (вместо `duckdb-cdc-database`, при уже загруженном CDC и остальных параметрах подключения/bootstrap):

```ini
[mariadbd]
duckdb-cdc-include-tables=app.orders,app.customers,crm.*
duckdb-cdc-enabled=OFF
```

До включения нужны согласованный snapshot выбранных таблиц, одинаковые исходные/целевые имена и совместимые схемы с PK. DDL source должен оставаться в поддержанном подмножестве; неизвестная операция блокирует stream даже для excluded таблицы. Изменять allowlist работающего stream нельзя.

### Сборка и проверка

Нужны соответствующий серверу MariaDB plugin SDK, Connector/C headers и пригодный для shared linkage OpenSSL-built `libmariadb.a` (либо `libmariadbclient.a`), OpenSSL и ZLIB development files. Проверка API/link на configure отклоняет несовместимый client archive, включая GnuTLS archive при текущем OpenSSL link configuration. Символы client archive должны оставаться скрытыми в конечном `ha_duckdb.so`; динамическая зависимость от `libmariadb.so` не требуется. Пакетный путь `build.sh -p` явно включает CDC даже при старом cache OFF; прямой CMake использует default ON только для новой/непереопределённой опции.

```bash
cmake -S . -B build -DDUCKDB_CDC=ON
cmake --build build --target duckdb duckdb_cdc_spool_test duckdb_cdc_spool_group_test duckdb_cdc_ddl_test duckdb_cdc_events_test duckdb_cdc_ddl_recovery_test duckdb_cdc_metrics_test -j 5
./build/duckdb_cdc_spool_test
./build/duckdb_cdc_spool_group_test
./build/duckdb_cdc_ddl_test
./build/duckdb_cdc_events_test
./build/duckdb_cdc_ddl_recovery_test
./build/duckdb_cdc_metrics_test
python3 -B mysql-test/duckdb/cdc_binlog_gate.py
python3 -B mysql-test/duckdb/cdc_plugin_integration.py
python3 -B mysql-test/duckdb/cdc_ddl_recovery_integration.py
python3 -B mysql-test/duckdb/cdc_spool_group_integration.py
python3 -B mysql-test/duckdb/cdc_active_shutdown_integration.py
python3 -B mysql-test/duckdb/cdc_shutdown_order_gdb.py
```

Интеграционные scripts используют отдельные datadir в `/tmp`, сохраняют артефакты и останавливают только созданные ими серверы. Их текущие пути source/target binaries и портов заданы в самих scripts.

Проверенный локальный стенд: source 11.4.14, target и SDK 11.4.15. BINLOG gate прошёл 17 проверок атомарности, rollback и отклонения частичных after-images, включая FULL → MINIMAL/FULL_NODUP внутри одного пакета. End-to-end daemon test прошёл 72 проверки (включая новые metrics assertions): объединение 100 исходных транзакций, packet chunking при `max_allowed_packet=16 KiB`, OFF/ON, rotate, SIGKILL/restart, недоступный/restarted source, startup enablement, TLS rejection, DDL и сохранение backlog/intent. Три первоначальных standalone unit executables прошли обычную сборку и ASan/UBSan; добавлены и проверены recovery/metrics unit targets. Отдельный DDL recovery integration прошёл 28 проверок с четырьмя SIGKILL: prepared TRUNCATE, marked ALTER, unmarked RENAME и безопасная остановка на unmarked ALTER. Ранее выбрано и пройдено девять native/security MTR runs. Это не полный MTR suite и не original-scale performance coverage.

Обычная сборка с `-DDUCKDB_CDC=OFF` отдельно проверяется BINLOG gate под неизменённой gamma-политикой: `DUCKDB_TEST_MATURITY=gamma python3 -B mysql-test/duckdb/cdc_binlog_gate.py`.

### Доставка CDC в пакетах ветки repl

Сборка CDC включена по умолчанию и для прямого CMake package path в CI. `build.sh -p deb|rpm|tgz` дополнительно передаёт явный ON, чтобы старый cache OFF не исключил CDC из пакета. Workflow `.github/workflows/build-foundry.yml` включает push ветки `repl`; в build prerequisites добавлены ZLIB development packages. Connector/C headers ищутся в layouts mariadb/mysql, а скрытие client symbols использует basename выбранного static archive. При standalone layout CMake задаёт `etc/my.cnf.d` только если SDK не определил INSTALL_SYSCONF2DIR, чтобы TGZ также содержал конфиг.

Доставка остаётся в существующем `ha_duckdb.so`/пакете движка, без выделения отдельного CDC `.so` и без изменений shutdown lifecycle. Стандартный конфиг содержит gamma и поимённую загрузку engine + 14 существующих функций. Экспериментальный daemon не загружается автоматически. Для него оператор отдельно разрешает experimental и добавляет named load; после загрузки runtime всё равно OFF, до согласованного bootstrap и явного включения.

Новая проверка: `python3 -B mysql-test/duckdb/cdc_package_smoke.py <extracted-package-root>`. Она использует фактические упакованные `.so` и `duckdb.cnf`, создаёт отдельный datadir, проверяет gamma startup без CDC, named experimental CDC startup с runtime OFF, сохранение строки после restart, private client exports и exit=0. `--server`, `--install-db`, повторяемый `--install-db-arg` позволяют использовать отдельную совместимую установку. Неправильный archive отдельно проверен отрицательным configure-тестом: отказ вместо молчаливого отключения CDC.

Локальные проверки выполнены на SDK/server 11.4.15: DEB и standalone TGZ собраны, smoke по 86 checks pass (`/tmp/cdc-package-lyf5qyh8/`, `/tmp/cdc-package-akz1ikc3/`). До включения сборки этот тест обнаруживал отсутствие DUCKDB_CDC; первоначальный TGZ также обнаружил отсутствие конфига, исправленное fallback-ом. CDC integration: 72 pass (`/tmp/cdc-plugin-jh_41q2r/`), deterministic shutdown regression pass (`/tmp/cdc-plugin-5n3v9y33/`). Дополнительно реальный `build.sh -p deb` успешно пересобрал пакет из cache с заранее установленным CDC=OFF; smoke его извлечённого payload также 86 pass (`/tmp/cdc-package-cjovjlwz/`). Полный MTR/RPM и удалённый GitHub CI этим не подтверждаются. Установленный в окружении SDK 13.2.2 выявил существующую несовместимость этой ветки по ha_table_exists в `duckdb_udf_wrappers.cc`, ещё при CDC=OFF; она не исправлялась в данном шаге. Системный MariaDB/datadir не изменялся: недостающие build tools извлечены в изолированный `/tmp/cdc-package-tools.c3fTB0/`.

### CDC workload smoke и открытый performance gate

`mysql-test/duckdb/cdc_benchmark.py` поддерживает `--batch-timeout-ms` и `--batched-only`. По умолчанию сравнивает два настоящих CDC target на одном quiescent snapshot: per-TX (`batch_bytes=1024`, singleton подтверждается по metrics) и batched. Подготовка sysbench выполняется без binlog; snapshot и итоговые ordered-row SHA256 передаются потоково, а не собираются целиком в RAM. Во время нагрузки сохраняются source head и CDC metrics, после неё выполняется ограниченный drain. Watchdog требует минимум 10 GiB свободного диска и 2 GiB MemAvailable. Все datadir/logs сохраняются. Native barrier arm отсутствует на текущем непатченом сервере.

```bash
python3 -B mysql-test/duckdb/cdc_benchmark.py "$(mktemp -d /tmp/cdc-bench.XXXXXX)"
```

Первый smoke: 2 × 1 000 строк, 4 клиента, requested 100 TPS, 10 секунд. Получено 1 011 транзакций / 100.99 TPS, 0 reads и 4 writes на транзакцию. Per-TX сделал 1 011 batches, batched — 79; оба догнали источник, полные ordered-row hashes совпали. Артефакты: `/tmp/cdc-bench.uULJZu/summary.json`.

Расширенный smoke: 8 × 10 000 строк, 16 клиентов, requested 400 TPS, 30 секунд, drain до 60 секунд. Получено 12 082 транзакции / 402.57 TPS. Batched применил все 12 082 в 382 batches и прошёл полное сравнение hashes; per-TX применил 2 475 и не догнал источник. Во время активной нагрузки approximate applied source timestamp age у batched вырос примерно с 1.2 до 13.2 секунды. **Устойчивые 400 TPS этим прогоном не подтверждены**, даже при успешном догонянии после нагрузки. Артефакты: `/tmp/cdc-bench400.JpqvUg/summary.json`. Это 80 тысяч, не 80 миллионов строк; обе реплики делят дисковые/CPU ресурсы одного хоста.

На части load/drain samples расширенного smoke у batched локальная очередь была мала при заметном отставании received position от source head: следующий профиль должен разделить стоимость receive/spool fsync и target apply. Точная причина intake-отставания пока не доказана; нельзя объявлять fsync или сетевой протокол установленной причиной только по этим метрикам. Перед 80M gate нужны устранение роста lag на малом стенде и отдельный capacity preflight; runner пока намеренно ограничен 1M суммарных строк.

### Последовательный tuning batch timeout

Серия 100 → 250 → 500 ms: один batched target, без конкурирующего per-TX target; 8 × 10 000 строк, 16 клиентов, requested 400 TPS, 60 s активной нагрузки, до 120 s drain; лимит batch 4 MiB. Каждый прогон начинает с новой копии данных без backlog. Межпрогонное равенство наполнения/seed не требуется по решению пользователя; source/target hashes внутри каждого прогона проверены и совпали. Это не сравнение с предыдущим dual-target прогоном.

| Timeout, ms | Actual source TPS | Receive records/s, последние 30 s | Apply records/s, последние 30 s | Approx apply age в конце нагрузки, s | Drain после нагрузки, s | Batches во время нагрузки |
|---|---|---|---|---|---|---|
| 100 | 399.23 | 108.42 | 108.69 | 25.39 | 50.76 | 315 |
| 250 | 401.75 | 141.39 | 140.55 | 23.41 | 44.21 | 174 |
| 500 | 401.96 | 173.91 | 175.15 | 20.06 | 34.71 | 100 |

Все три target догнали источник за drain; все серверы завершились с кодом 0. Локальная очередь в конце нагрузки составляла 31 / 77 / 111 records; основное отставание уже находилось перед durable received cursor. Approx apply age во второй половине нагрузки рос на 0.734 / 0.641 / 0.575 s/s соответственно. Увеличение timeout улучшило наблюдаемую сходимость и сократило drain примерно на 32% для 500 ms против 100 ms, но **ни один прогон не удержал 400 TPS без роста lag**. Это один последовательный прогон на настройку, не статистическое доказательство универсального оптимума. Source timestamp resolution — одна секунда; source/target работают на одном хосте.

Артефакты: `/tmp/cdc-timeout-sweep.uF2Oru/{100ms,250ms,500ms}/summary.json`, `samples.jsonl`, logs, datadir. `steady_second_half` содержит расчетную скорость records и линейный slope возраста событий, `load_end_metrics` — снимок после завершения генератора, `catchup_after_load_seconds` — первый обнаруженный catch-up. Совпадение начальных hashes между прогонами не является критерием. Повторная серия через общий SQL fixture не запускалась, код fixture reuse убран. Default плагина остался 100 ms; 500 ms — кандидат для дальнейших нагрузочных проверок, не подтверждение production-готовности.

```bash
python3 -B mysql-test/duckdb/cdc_benchmark.py "$(mktemp -d /tmp/cdc-timeout.XXXXXX)" \
  --batched-only --batch-timeout-ms 500 --tables 8 --rows 10000 \
  --threads 16 --rate 400 --seconds 60 --drain-seconds 120
```

### Проверка timeout 1 → 2 → 5 секунд

Продолжение той же single-target методики: 8 × 10 000 строк, 16 клиентов, requested 400 TPS, 60 s нагрузки и до 120 s drain, batch ≤4 MiB. Плагин и серверные binaries не менялись; начальное наполнение между прогонами может различаться. Startup timeout/bytes проверены через runtime system variables, source/target ordered-row hashes внутри каждого прогона совпали, оба сервера в каждом случае завершились с кодом 0.

| Timeout, s | Actual source TPS | Receive records/s, последние 30 s | Apply records/s, последние 30 s | Approx apply age в конце нагрузки, s | Drain, s | Batches за нагрузку | Рост apply age, s/s |
|---|---|---|---|---|---|---|---|
| 1 | 401.98 | 160.31 | 159.38 | 23.04 | 40.57 | 54 | +0.610 |
| 2 | 401.99 | 162.81 | 160.55 | 31.96 | 62.87 | 28 | +0.579 |
| 5 | 401.99 | 178.24 | 209.91 | 24.06 | 53.79 | 11 | +0.533 |

**5 s не устранило растущий lag.** Во всех случаях slope остаётся положительным, а receive rate существенно ниже source rate. Для 5 s к завершению нагрузки received=15 466, applied=14 871 при 24 123 исходных транзакциях: локальная очередь — 595 records, ещё 8 657 source transactions не дошли до durable received cursor. Последний input batch — 765 records / 1 413 257 payload bytes; до лимита 4 MiB он не дошёл. Суммарное время вызовов Apply за активную нагрузку — около 1.24 s; это не профиль всего applier thread и не включает spool reads/ожидания.

По наблюдённому drain лучший результат среди всех шести настроек по-прежнему у 500 ms (34.71 s), но единичные последовательные прогоны с разным наполнением и общей дисковой системой не доказывают универсальный оптимум. Линейная экстраполяция размера timeout в пропускную способность не подтвердилась. Дальнейшее увеличение timeout без receive/spool профиля не обосновано. Default плагина не менялся.

Артефакты: `/tmp/cdc-timeout-long.yF2NR8/{1000ms,2000ms,5000ms}/summary.json`, `samples.jsonl` и logs/datadir.

### Изоляция receive/spool: применение временно отключено

Диагностический прогон: один target, 8 × 10 000 строк, 16 клиентов, requested 400 TPS, 60 s нагрузки; runtime batch timeout 1000 ms, batch ≤4 MiB. Временная сборка `cdc/plugin.cc` переводила applier loop в `CAPTURE_ONLY` до чтения spool для применения: не выполнялись BINLOG/SQL apply, checkpoint update, чтение очереди applier-ом и GC. Reader, `Spool::Append` и его fsync в `cdc/spool.cc` оставались неизменными. При отключённом applier timeout больше не задаёт период применения; это capture-only измерение с той же конфигурацией, а не batching fsync на одну секунду.

| Метрика | Обычный apply, timeout 1 s | Capture-only, timeout 1 s |
|---|---|---|
| Actual source TPS | 401.98 | 401.96 |
| Durable receive records/s, последние 30 s | 160.31 | 161.58 |
| Source transactions всего | 24 123 | 24 123 |
| Received к концу нагрузки | 15 295 | 16 061 |
| Approx received event age в конце нагрузки | 23.04 s | 20.63 s |
| Applied к концу нагрузки | 15 129 | 0 |
| Apply calls | 54 | 0 |

Capture-only receive age во второй половине нагрузки рос примерно на +0.626 s/s; приём не успевал за источником даже без target apply. После остановки генератора durable received cursor догнал source head за 28.05 s. Это время receive drain, его нельзя напрямую сравнивать с apply drain обычного режима.

После остановки серверов отдельная утилита повторно открыла spool, проверила CRC и непрерывность всех 24 123 records и конечные coordinates `source-bin.000001:51997964`; physical retained bytes=46 134 742. `applied=0`, `apply_calls=0`, checkpoint остался `0 / source-bin.000001:1333`, hashes пользовательских таблиц target не изменились относительно bootstrap. Оба сервера завершились с кодом 0.

**Вывод:** ограничение воспроизводится на участке source dump/TLS/client receive/durable spool и не требует наличия target application. Какой именно этап внутри этого участка доминирует, пока не измерено; считать виновником fsync только по этому прогону нельзя. Разница receive rate 160.31 → 161.58 не показывает существенного ускорения после удаления applier на данном стенде.

Артефакты: `/tmp/cdc-capture-only.cifFtw/run1000ms/summary.json`, `samples.jsonl`, spool/datadir; временный patch, диагностический `plugin/ha_duckdb.so` и `verify_spool.cc` сохранены в `/tmp/cdc-capture-only.cifFtw/`. Runner поддерживает `--plugin /path/to/ha_duckdb.so --capture-only --batched-only`: флаг сам не отключает код, а проверяет sentinel, отсутствие применения, неизменность target и catch-up именно received cursor. Обычный исходник и `build/ha_duckdb.so` восстановлены ещё до измерения; после эксперимента обычная сборка прошла 72 end-to-end проверки. Никакого постоянного capture-only bypass в production code не оставлено.

### Диагностический шаг 1: capture-only без per-transaction fsync

По отдельному подтверждению пользователя выполнен ровно один следующий шаг: тот же capture-only bypass плюс удаление только `Sync(s.active.value)` после header/body writes в `Spool::Append` (`cdc/spool.cc`). Запись файлов, CRC, memory index, metrics и startup/segment/directory sync оставлены. Это **недолговечный buffered capture**: поле с именем received в диагностических samples не означает durable prefix. Плагин и benchmark помечают режим `CAPTURE_ONLY_NO_TX_SYNC` / `received_durability=buffered-no-transaction-fsync`. Checkpoint и applied не продвигаются.

Условия прежние: один target, 8 × 10 000 строк, 16 клиентов, 60 s нагрузки при requested 400 TPS, timeout 1000 ms. Source выдал 24 123 транзакции / 401.97 TPS. В последние 30 s buffered receive составил **400.78 records/s** вместо **161.58 records/s** в durable capture-only baseline. Approx received event age в этом окне держался около 1.01 s (max 1.05 s), slope −0.004 s/s вместо +0.626 s/s. После завершения генератора observed event age был 0.43 s; все 24 123 records уже были приняты, первый catch-up sample зафиксирован через 0.19 s вместо 28.05 s в baseline.

В конце нагрузки `apply_calls=0`, `applied=0`, checkpoint `0 / source-bin.000001:1333`, hashes target равны bootstrap. Оба сервера завершились с кодом 0. Сохранение данных при power loss этим тестом не проверялось и не гарантируется: успешное закрытие и чтение page cache не заменяют fsync.

**Вывод:** исключение per-transaction fsync в этом прогоне сняло ограничение intake при 400 TPS. Это сильное указание на стоимость синхронизации/ожидания хранилища, а не доказательство production-ready durable throughput. Следующий практический кандидат — групповой fsync с публикацией durable cursor только после успешной синхронизации. К нему и к исходному шагу 2 (отключение всего spool) автоматически не переходили: после каждого шага требуется подтверждение пользователя.

Артефакты: `/tmp/cdc-capture-nosync.0Cn0ZR/run1000ms/summary.json`, `samples.jsonl`, logs/datadir; patch и отдельная диагностическая `.so` — `/tmp/cdc-capture-nosync.0Cn0ZR/`. Обычные `cdc/plugin.cc`, `cdc/spool.cc` и `build/ha_duckdb.so` восстановлены до начала нагрузки: все три SHA256 совпали с исходными, `duckdb_cdc_spool_test` прошёл. Никакого fsync bypass в обычной сборке не осталось. В runner добавлен только проверочный флаг `--capture-no-fsync`; он не меняет поведение плагина и требует соответствующий sentinel диагностической сборки.

### Групповой durable fsync: реализация и один нагрузочный прогон

По подтверждённому шагу реализован реальный group fsync, не semisync и не отключение durability. Startup-параметры `duckdb_cdc_spool_group_timeout_ms=1000` (диапазон 1..60000 ms) и `duckdb_cdc_spool_group_bytes=4194304` (1024..64 MiB) независимы от target `batch_timeout_ms`/`batch_bytes`. В RAM накапливаются целые source transactions; byte budget считает framed bytes (48-byte header + filename + payload). Одна source transaction больше group budget не делится и фиксируется отдельной группой. Таймаут — порог начала flush, не realtime-гарантия завершения sync: проверяется между сетевыми операциями, время connect/read/fsync может добавить задержку. Stop/OFF синхронизирует завершённый RAM-хвост; неполная source transaction не публикуется.

`Spool::AppendBatch` в `cdc/spool.cc` держит mutex на записи и sync, синхронизирует старый активный сегмент перед rotation/close и последний сегмент перед публикацией всех новых entries/sequence. При ошибке published bytes/sequence не продвигаются, instance переходит в failed state. При recovery валидный полный префикс синхронизируется до возврата конструктора; неполный последний record обрезается, полная CRC-коррупция остаётся fail-closed. Прерванная группа может восстановиться как префикс целых source transactions, а не обязательно целиком.

Reader сохраняет отдельный volatile reconnect cursor вместе с живым буфером и публикует `received`/pending metrics только после успешного durable append. `buffered_records`/`buffered_bytes` показывают завершённые, ещё не durable RAM records и не входят в `pending_records/bytes`. `spool_groups`, `last_spool_group_records/bytes/us` описывают успешные append-группы; bytes включают framing, us включают mutex/CRC/writes/sync, это не чистая fsync latency. Число групп не равно точному числу syscalls при rotation. В hot path используется консервативный cached upper bound физического spool size; GC может только уменьшать его, а append увеличивает и обновляет, так что проверка backpressure не берёт spool mutex на каждую исходную транзакцию.

Проверки: существующий spool test и новый wrapped-fsync test прошли, последний также под ASan/UBSan. Проверены отказ sync/dirsync, неизменность published prefix, блокировка читателя до sync, multi-segment groups, SIGKILL перед финальным sync, recovery sync failure. Новый `cdc_spool_group_integration.py` прошёл 33 проверки: RAM-группа не видна applier/checkpoint, SIGKILL до flush и повтор из durable source cursor, byte/timer thresholds, oversized whole transaction, flush на Stop и resume. DDL recovery integration — 28 pass, основной CDC — 72 pass. Test helper `drain` теперь проверяет source head и отсутствие buffered records, а не ошибочно приравнивает received==applied к полному catch-up.

Выполнен **один** workload: normal apply включён, 8 × 10 000 строк, 16 клиентов, requested 400 TPS, 60 s нагрузки; group fsync 1 s/4 MiB и target batch 1 s/4 MiB. Источник выдал **24 123 транзакции / 401.98 TPS**. Во второй половине прогона durable receive = **403.62 records/s**, observed apply = **388.59 records/s**. Approx applied event age колебался от примерно 1.04 до 3.08 s; линейный slope +0.0075 s/s близок к нулю на этом коротком окне, но не является гарантией долгосрочной стабильности. В конце нагрузки applied age=2.51 s: 406 records ещё в RAM, 451 в durable queue. После завершения генератора target догнал источник за **1.36 s**. Итог: received=applied=24 123, buffered/pending=0, **56 durable spool groups**, **46 target batches**, source/target полные ordered hashes совпали. Оба сервера завершились с кодом 0.

Для сравнения, прежний normal apply с per-TX fsync и target batch 1 s показывал receive/apply около 160/159 records/s, applied event age 23.04 s и drain 40.57 s. Новый результат поддерживает решение о group fsync, но это один 60-секундный smoke на 80 тысячах строк, не полный 80M performance gate и не power-loss certification.

Артефакты: `/tmp/cdc-group-fsync.VvxtyM/summary.json`, samples/logs/datadir. Следующий нагрузочный эксперимент автоматически не запускался: требуется подтверждение пользователя.

```bash
python3 -B mysql-test/duckdb/cdc_benchmark.py "$(mktemp -d /tmp/cdc-group.XXXXXX)" \
  --batched-only --batch-timeout-ms 1000 --spool-group-timeout-ms 1000 \
  --spool-group-bytes 4194304 --tables 8 --rows 10000 --threads 16 \
  --rate 400 --seconds 60 --drain-seconds 120
```

### Подтверждённый прогон: 32 клиента / 800 TPS / 600 секунд

По отдельному запросу пользователя выполнен один более длительный single-target прогон. Данные — прежний малый масштаб 8 × 10 000 строк, normal apply и durable group fsync включены; group/apply timeout 1 s, оба byte budget 4 MiB. Requested rate=800 TPS, threads=32, active load=600 s, drain limit=120 s. В runner расширены только явно запрошенные пределы клиентов/rate до 32/800; ограничения 1M total rows, 600 s и watchdog 10 GiB disk / 2 GiB MemAvailable сохранены. Binaries плагина/сервера не пересобирались для этого шага.

Источник выполнил **480 924 транзакции**, actual rate **801.52 TPS**: 0 reads, 1 923 696 writes, 961 848 BEGIN/COMMIT statements. Во второй половине нагрузки (301 samples за последние 300 s) durable receive = **802.80 records/s**, observed apply = **805.49 records/s**. Approx received event age: начало/конец окна 1.01/1.04 s, max 2.07 s, slope −0.000336 s/s. Approx applied event age: начало/конец 3.01/2.04 s, max **3.13 s**, slope **−0.000210 s/s**. Измеримого накопления lag на этом интервале не обнаружено; колебания соответствуют двум независимым batch timers и секундному разрешению source timestamp.

Снимок после остановки генератора: applied age=2.82 s, buffered=846 records, durable pending=958, received=480 078, applied=479 120. Через **1.42 s** target достиг final source coordinates. Итог: received=applied=480 924, buffered/pending=0, **560 durable spool groups**, **390 target batches**, ошибок CDC нет. Полные ordered-row hashes source/target совпали для всех восьми таблиц; оба сервера завершились с кодом 0.

Вывод ограничен этим стендом: 32 клиента и около 800 TPS в течение 10 минут на 80 тысячах строк не вызвали растущего lag. Это не 80M-row gate, не тест максимальной мощности и не гарантия 800 TPS при сканировании больших DuckDB таблиц. Source и target делят CPU/диск одного хоста; новые эксперименты без подтверждения не запускались.

Артефакты: `/tmp/cdc-group-32x800.38dHNW/summary.json`, `samples.jsonl`, logs и datadir.

```bash
python3 -B mysql-test/duckdb/cdc_benchmark.py "$(mktemp -d /tmp/cdc-32x800.XXXXXX)" \
  --batched-only --batch-timeout-ms 1000 --spool-group-timeout-ms 1000 \
  --spool-group-bytes 4194304 --tables 8 --rows 10000 --threads 32 \
  --rate 800 --seconds 600 --drain-seconds 120
```

### Прогон 64 клиента / 1600 TPS: lag стабилен, полная проверка не завершена

По отдельному запросу выполнен один нагрузочный интервал: 64 клиента, requested 1600 TPS, 600 s, 8 × 10 000 строк, прежние group/apply 1 s/4 MiB. Изменены только разрешённые пользователем пределы runner до 64/1600, resource watchdog и row/time caps сохранены; binaries и настройки CDC не менялись.

Нагрузочная часть sysbench завершилась за **600.0202 s**: **961 387 transactions / 1602.26 TPS**, read=0, write=3 845 550, other=1 922 776, ignored errors=2, reconnects=0. После этого строгий assertion runner `write==4*transactions && other==2*transactions` завершил программу ошибкой до drain/hash verification. Поэтому исходный `/tmp/cdc-group-64x1600.mgYf8P/summary.json` оставлен со статусом **fail**, не переписан в pass. Коды двух ignored errors в сохранённом отчёте отсутствуют; считать их доказанными deadlocks нельзя.

Offline analysis тех же 602 load samples (без нового запуска) дал для последних ~300 s:

| Метрика | Receive | Apply |
|---|---|---|
| Observed records/s | 1605.40 | 1598.20 |
| Event age в начале окна | 1.32 s | 1.32 s |
| Event age в конце окна | 0.32 s | 2.32 s |
| Max event age, последние 300 s | 1.43 s | 3.37 s |
| Max event age, все load samples | 1.47 s | 3.42 s |
| Linear slope age | +0.000021 s/s | −0.000210 s/s |

По нагрузочным samples накопления lag не обнаружено; source и target перешли на `source-bin.000002` без CDC ERROR. Чтение headers исходных binlog после bootstrap position подтвердило **961 387 GTID/XID**, 1 922 774 UPDATE events и по 961 387 DELETE/INSERT events: committed workload сохранил ровно 2 UPDATE + DELETE + INSERT, несмотря на два дополнительных учитываемых sysbench failed/ignored attempts. Это проверка source event counts, не доказательство финального совпадения target.

**Выявлен отдельный shutdown defect.** Во время cleanup target завершился SIGSEGV (exit −11), source — exit 0. `batched.err` показывает начало normal shutdown и завершение InnoDB shutdown, затем `plugin_lock` → открытие optimizer statistics tables → local SQL service → `Applier::Impl::Apply/Sql` при checkpoint UPDATE. Стек указывает на продолжающий SQL applier во время демонтажа server subsystems; точная цепочка lifecycle и исправление ещё не проверены. На последнем load sample были received=960 285 и applied=958 103 (spool records включают один rotate boundary). Последний source XID заканчивается на `source-bin.000002:999084143`.

**Итог:** нагрузочную способность без роста lag на малом стенде наблюдали, но весь прогон не считается успешным: catch-up time и final source/target hashes **не проверены**, корректный shutdown не пройден. Автоматического исправления или повторного workload не выполнялось. Перед следующей нагрузкой нужно отдельно подтвердить устранение shutdown lifecycle и корректный учёт ignored attempts в runner.

Артефакты: `/tmp/cdc-group-64x1600.mgYf8P/summary.json` (original fail), `samples.jsonl`, `workload-sysbench.out`, `batched.err`; `/tmp/cdc-group-64x1600.mgYf8P/load-analysis.json` и `analyze_load.py` сохраняют воспроизводимый offline разбор, не подменяя исходный статус.

### Исправление shutdown crash (отдельно подтверждённый шаг)

Причина порядка lifecycle подтверждена по серверному коду: `mysql_real_connect_local` в `sql/sql_prepare.cc` создаёт private THD и учитывает его в local_connection_thread_count, но не как обычного клиента server_threads. `close_connections` в `sql/mysqld.cc` намеренно не ждёт эти local connections: их должны завершить владельцы. Остановка CDC только из поздних deinit позволяла checkpoint SQL обращаться к optimizer statistics/table plugins после начала teardown.

Исправление минимально и только в plugin repo: в существующем `quack_pre_shutdown` (`ha_duckdb_quack.cc`) после неизменённого `quack_stop()` добавлен `myduck::cdc::Shutdown()`. `quack_init` уже устанавливал этот callback в handlerton, поэтому отдельное назначение нового callback могло бы перезаписать Quack hook или быть перезаписано им. `ha_pre_shutdown` в `sql/handler.cc` вызывает callback без LOCK_plugin до `clean_up`/`plugin_shutdown` в `mysqld.cc`; worker может закончить текущий SQL/rollback, закрыть local connection и завершиться до уничтожения этих подсистем. Код ядра не изменялся. Повторные поздние stop остаются идемпотентны; это не обещание мгновенной отмены произвольного зависшего SQL/I/O.

Обычный малый regression с пятью checkpoint-table-lock shutdown/restart циклами проходил даже до исправления и не воспроизводил гонку надёжно. Поэтому добавлен `cdc_shutdown_order_gdb.py`: GDB non-stop приостанавливает только CDC thread на checkpoint UPDATE, остальные потоки продолжают работать. На собственный изолированный target отправляется SIGTERM. До исправления полный InnoDB teardown завершался при ещё приостановленном worker, а его продолжение воспроизвело SIGSEGV в `plugin_lock`. После исправления teardown остаётся заблокирован join-ом CDC; после продолжения worker server выходит с кодом 0, а restart/resume даёт точные строки source и checkpoint. В production code не добавлены fault-injection переменные или тестовые паузы. GDB-тест требует `/usr/bin/gdb`, текущих libstdc++ symbols и RelWithDebInfo/Debug build.

Артефакты red: `/tmp/cdc-plugin-am3kgvxe/shutdown-order-gdb-summary.json`; green: `/tmp/cdc-plugin-hncvk9e6/` и повтор `/tmp/cdc-plugin-63wrjcfj/`. `full_teardown_while_paused`: true → false, inferior exit после исправления — 0. Обычный active shutdown/restart test: 22 checks pass, пять циклов, `/tmp/cdc-plugin-tng1qzi_/active-shutdown-summary.json`. Последние regression runs: основной CDC 72 pass, group spool 33 pass, DDL recovery 28 pass. Сборка CDC=OFF также прошла 17 BINLOG gate checks с gamma maturity; финальная `build/ha_duckdb.so` оставлена с CDC=ON.

Дополнительные Quack MTR assertions (`quack_server`, `quack_server_off`, `quack_bridge`) прошли; internal state checker для `quack_bridge` отдельно сообщил изменение checksum mysql.global_priv. Поэтому чистый полный MTR gate этим запуском не заявляется, и cleanup/grant-сценарий не изменялся в данном шаге. Логи — `build/cdc_shutdown_quack_regression/`.

Повтор 64/1600 и исправление учёта ignored attempts в runner **не выполнялись**: это отдельные шаги после подтверждения. Исходный status=fail и отсутствие финальных hashes в `/tmp/cdc-group-64x1600.mgYf8P/summary.json` остаются неизменными.

### Прогон 32 клиента / 2000 TPS: корректность pass, устойчивый apply ниже нагрузки

Выполнен один изолированный прогон на MariaDB 13.2.2 source/target и текущем branch-built plugin: 8 × 10 000 строк, 32 sysbench clients, requested 2000 TPS, 600 s, одна batched replica, allowlist `cdc_bench.*`, group/apply 1000 ms и 4 MiB. Ограничители 1M total rows, 600 s, 64 threads, disk >=10 GiB и MemAvailable >=2 GiB сохранены; rate cap runner расширен только до запрошенных 2000. Плагин и его defaults для этого эксперимента не менялись и не пересобирались.

Runner `mysql-test/duckdb/cdc_benchmark.py` получил явные source/target binary overrides, опцию `--table-filter` для всех workload tables, фиксируемый retry policy и обязательную проверку clean shutdown. Lua hook выполняет ROLLBACK перед повтором 1213/1020/1205 и сохраняет код/номер thread, не SQL/password. `parse_workload` из `cdc_benchmark_stats.py` вызывается в `main` runner: без retries сохраняет точные 4 writes/2 control queries на transaction; с retries требует matching code evidence и ограниченный успешный prefix откатившихся попыток. 15 unit tests проходят. Невалидный accounting больше не обрывает drain/hash verification. После load выполняется отдельный fence из четырёх UPDATE в одной transaction; его XID определяется по короткому SHOW BINLOG EVENTS диапазону, чтобы async BINLOG_CHECKPOINT не делал ложный timeout. Fence не входит в sysbench interval; source record count учитывает его и rotation markers.

Sysbench: **1 201 986 committed events / 600.0134 s / 2003.26 TPS**; read=0, write=4 807 952, other=2 403 982. Все **5 retries — 1213 deadlock**, reconnects=0; extra writes=8, extra control=10, accounting valid. Source transaction latency avg 9.02 ms, p95 8.13 ms, max 1270.12 ms — это latency источника, не SLA свежести CDC.

Во второй половине нагрузки receive = **2003.29 records/s**, apply = **1800.65 records/s**. Approx received event age 0.93 → 0.93 s, max 1.99 s; applied age **34.93 → 64.93 s**, slope **+0.10159 s/s**. На load end durable pending **127 867 records / 236 812 660 bytes**, ещё 238 records в RAM. Следовательно, steady receive справляется, но **устойчивый apply около 2000 TPS этим профилем не достигнут**. Status=pass в исходном summary означает корректность полного run/drain/hash/shutdown, не отсутствие роста lag.

После load catch-up до fence занял **73.37 s**. Итог received=applied=**1 201 989**: sysbench transactions + один fence + две rotations; pending/buffered=0. Полные ordered-row SHA256 source/target совпали для всех восьми таблиц. Source и target завершились 0, forced shutdown не было. Старый 64/1600 run по-прежнему fail/incomplete; этот результат его не переопределяет.

Offline analysis: 514 из 601 load samples показывают BATCH_WAIT при durable backlog; суммарное измеренное Apply — 102.65 s / 550 calls. В `Run` (`cdc/plugin.cc`) readiness сравнивает только сумму payload с byte budget, тогда как `Spool::ReadAfter` (`cdc/spool.cc`) ограничивает полные сериализованные записи (48-byte header + filename + payload). Поэтому даже полный набор при этом workload имеет payload меньше 4 MiB и ждёт timeout. Это подтверждённый путь дополнительного ожидания, не полный CPU/I/O профиль и не доказательство результата будущей правки. Плагин не исправлялся и второй load автоматически не запускался — требуется отдельное подтверждение.

Артефакты: `/tmp/cdc-32x2000.iuLjIt/summary.json`, `samples.jsonl`, `workload-sysbench.out/.err`, datadirs/logs; `/tmp/cdc-32x2000.iuLjIt.runner.log`. Исходный summary не переписывался; offline вывод — `analysis.json` и воспроизводимый `analyze_load.py` в том же каталоге.

```bash
python3 -B mysql-test/duckdb/cdc_benchmark_stats_test.py
python3 -B mysql-test/duckdb/cdc_benchmark.py "$(mktemp -d /tmp/cdc-32x2000.XXXXXX)" \
  --source-server /usr/sbin/mariadbd --target-server /usr/sbin/mariadbd \
  --batched-only --table-filter --batch-timeout-ms 1000 --spool-group-timeout-ms 1000 \
  --spool-group-bytes 4194304 --tables 8 --rows 10000 --threads 32 \
  --rate 2000 --seconds 600 --drain-seconds 180
```

### Исправление ожидания заполненного batch и reuse performance-стенда

По отдельному подтверждению исправлен только readiness guard. `Spool::ReadAfter` (`cdc/spool.cc`) принимает необязательный `bool *full`: под существующим spool mutex возвращает true при достижении serialized-byte budget, при первом oversized record или когда следующая durable запись уже не помещается. Для пустого результата, нулевого бюджета и неполного хвоста возвращает false. Формат spool, fsync, checkpoint и source transaction boundaries не менялись. `Run` (`cdc/plugin.cc`) использует этот snapshot flag вместо сравнения payload-only bytes; payload metrics сохранены. Это избегает гонки отдельного чтения Last после ReadAfter и сохраняет timeout для настоящего неполного хвоста.

Добавлены unit cases в `cdc/spool_test.cc` для exact/under/over budget, oversized first, variable filename framing, EOF/zero budget и reopen. На старом plugin regression `cdc_batch_ready_integration.py` воспроизвёл received=20/applied=0/BATCH_WAIT при batch budget 1024 и timeout 60 s (`/tmp/cdc-plugin-_m0f6or0/`). После исправления — 36 checks pass (`/tmp/cdc-plugin-ksimdd9l/`): первые 19 transactions применены без ожидания минуты; последний partial tail остаётся pending, затем replay с timeout 100 ms проходит ровно один раз без повторной загрузки fixture. Spool/group units и Clang ASan/UBSan проходят. DML 237 pass (`/tmp/cdc-plugin-o77ju_63/`), DDL/recovery 341 pass (`/tmp/cdc-plugin-9847cvkn/`), group spool integration 33 pass (`/tmp/cdc-plugin-j706nkp0/`).

Runner получил `--reuse <previous-artifacts>` с отдельным новым пустым output. Поддержан normal batched-only fixture с совпадающим профилем, успешным старым status/clean shutdown и полными hashes. Старые datadir/spool используются in-place; accounts/prepare/schema creation/dump/load не выполняются. Перед enable/workload проверяются обе версии серверов, все source/target hashes против старых final hashes, row counts, точный checkpoint и пустой DDL journal. Initial P0 binding сохраняется; expected record count включает прежний cumulative sequence, новый workload, fence и rotations после baseline checkpoint file. Новые socket/pid/error-log/summary/samples отделены от старых результатов. Старые summary/samples/reports не переписываются, но физические datadir/spool изменяются новым прогоном, поэтому это не immutable snapshot/универсальный restore framework. Reuse-validator unit suite — 7 tests pass; workload stats — 19 tests pass после описанного ниже исправления классификации zero-affected DML.

Выполнен один повтор того же 32×2000/600s профиля с group/apply 1s/4MiB и allowlist cdc_bench.*: `/tmp/cdc-32x2000-fixed.PI2BzJ/`. Reuse preflight подтвердил прежний checkpoint 1201989/source-bin.000003:447793122 и совпадение новых bootstrap hashes со старыми final hashes; prepare/dump/load отсутствуют. Данные уже прошли предыдущую нагрузку, поэтому это reused/warmed fixture, не побитово одинаковый fresh A/B dataset.

Источник выполнил **1 199 410 transactions / 600.0073 s / 1998.99 TPS**. Во второй половине receive = **2001.77 records/s**, apply = **2002.59 records/s**. Approx applied age **1.57 → 1.66 s**, max **2.65 s**, slope **−0.0000911 s/s**: роста lag на этом интервале не обнаружено. Load-end durable pending уменьшился с 127 867 до **2188 records**, drain с 73.37 до **2.643 s**. Итог received=applied=**2 401 403** cumulative records, pending/buffered=0; все восемь final hashes совпали, оба server exits=0, forced kill не было. Это подтверждает обработку примерно 2000 TPS на данном малом стенде, не максимальную/80M-row/production capacity.

Важная оговорка: исходный runner завершился **status=fail** только на старом query accounting, несмотря на успешные drain/hash/shutdown. Он ожидал классификацию всех четырёх DML как write. Исходники sysbench **1.0.20**, `src/drivers/mysql/drv_mysql.c::mysql_drv_execute`, показывают WRITE iff affected_rows>0, иначе OTHER; zero-change UPDATE на reused данных попадает в OTHER. Отчёт: write=4 796 193, other=2 400 297, read=0; 9 logged retries — все 1213, reconnects=0. Общее число запросов = 6×transactions+30; явный retry hook даёт 18 дополнительных BEGIN/ROLLBACK и 12 успешных DML до откатов. Остальные 1459 OTHER выводятся как zero-affected DML при известной форме workload.

`main` runner теперь вызывает `parse_workload(..., mysql_counters=True)` из `cdc_benchmark_stats.py`: учитывает эту классификацию, требует сохранения общего числа запросов, полного matching retry evidence, нулевых reads/reconnects, bounded retry prefixes и максимум одного no-op non-index UPDATE на попытку. Старый strict режим сохранён для исторических отчётов. Добавлен failing test на реальные новые counters; после правки **19 parser tests** и **7 reuse tests** проходят. Это исправление семантики MySQL-счётчиков, не ослабление подбора произвольных чисел под pass. Модель привязана к этому id-preserving workload, не к произвольному Lua script; zero-affected count выводится агрегатно и не устанавливает тип/номер конкретного DML. Проверка соответствует https://raw.githubusercontent.com/akopytov/sysbench/1.0.20/src/drivers/mysql/drv_mysql.c ; внешние исходники не заменяют сохранённый отчёт.

Повторного workload после parser-правки не выполнялось. Исходные `summary.json` со статусом fail и stdout/stderr оставлены неизменными; offline revalidation в `/tmp/cdc-32x2000-fixed.PI2BzJ/analysis.json` и `analyze_comparison.py` подтверждает counters, bootstrap reuse, cumulative record count, fence, hashes, нулевой backlog и clean shutdown. SHA256 старого baseline summary совпадает с записанным до reuse. Автоматический pass нового runner на повторном load этим не заявляется; функциональные/производительные выводы относятся к сохранённым измерениям и их offline проверке. Новых нагрузочных прогонов без подтверждения нет.

### Failure-resilience campaign 2026-11-29

По отдельному запросу проверена текущая branch-built CDC версия на установленном MariaDB 13.2.2/Linux. Кампания `/tmp/cdc-resilience.9LmxXm/` сохраняет build/unit/sanitizer logs, stdout integration scripts и `campaign-summary.json`; `collect_results.py` проверяет все assertions, cleanup, graceful server exit codes и GDB ordering в исходных per-fixture summaries. Итог — **811 integration checks pass**, standalone fault units и Clang ASan/UBSan pass. Performance fixtures не переиспользовались и не изменялись; все servers/faults — собственные процессы свежих малых datadir.

- `cdc_fault_recovery_integration.py` — **83 pass**, `/tmp/cdc-plugin-q_9n_vr5/`: SIGSTOP source с истечением read/connect timeouts, target SQL доступен, rows/checkpoint неизменны; SIGCONT и автоматический reconnect без OFF/ON. Два SIGKILL source с открытой незакоммиченной mixed transaction — после InnoDB recovery increments отсутствуют и последующие commits применяются ровно один раз. Совместный SIGKILL target/source при 20 durable transactions и заблокированном checkpoint: target поднимается первым, filtered replay остаётся gated до source verification; затем source возвращается и backlog восстанавливается без потерь/дублей. В owned source зафиксированы sync_binlog=1/innodb_flush_log_at_trx_commit=1.
- `cdc_active_shutdown_integration.py` — **22 pass**, `/tmp/cdc-plugin-m3s5bo1u/`: пять циклов SIGTERM/restart во время активного checkpoint SQL с удерживаемым lock, чистый выход и exact rows после resume.
- `cdc_shutdown_order_gdb.py` — **23 pass**, `/tmp/cdc-plugin-vlw7ij5u/`: worker детерминированно остановлен GDB перед UPDATE checkpoint; после SIGTERM остальные threads работают, полного InnoDB teardown до освобождения worker нет; inferior exit-code=0, после restart данные/checkpoint совпадают. Проверка существования target binary теперь уважает `CDC_TEST_TARGET_BINARY`, как фактический запуск helper; это единственная правка существующего теста в кампании.
- Filtered DML — **237 pass**, `/tmp/cdc-plugin-8nw_3v3s/` и дочерние fixtures: active target SIGKILL, atomic projection/checkpoint rollback, replay, invalid filter/case/image fail-closed.
- Filtered DDL/recovery — **341 pass**, `/tmp/cdc-plugin-1ndkfvji/` и дочерние fixtures: prepared/done/unmarked journal crash windows, ambiguous unmarked ALTER сохраняет ERROR/journal/checkpoint, scope boundaries не обходятся.
- Group spool integration — **33 pass**, `/tmp/cdc-plugin-x7zum5ef/`: SIGKILL до flush RAM-group, graceful flush и restart/re-fetch.
- Legacy integration — **72 pass**, `/tmp/cdc-plugin-v6r_rx90/`: target crash, unavailable source/reconnect, TLS/source format rejection, unsupported DDL и unresolved intent.

`duckdb_cdc_spool_test` проверяет tail truncation recovery, CRC/header/body corruption, missing identity, nonfinal torn segment rejection, capacity/sequence integrity и concurrent access. `duckdb_cdc_spool_group_test` через linker-only fsync wrapper проверяет EIO file/directory fsync, blocked publication, fail-closed после I/O error, rotation failures, sequence overflow и SIGKILL перед fsync с повторной синхронизацией полного хвоста при reopen. Production fault knobs не добавлялись и production-код в этом шаге не менялся. Новым является только source/combined fault script и target-binary prerequisite fix в GDB test.

Ограничения результата: SIGKILL — process crash, не потеря питания/OS page cache. Fsync EIO вводился в standalone executable, не физическом накопителе. Реальные ENOSPC/short writes, сетевой partition/packet loss и отказ устройства не моделировались; SIGSTOP — зависший source, не сетевой partition. Это маленькие изолированные fixtures одного server/SDK, не 2000-TPS fault soak, не 80M-row gate, не межверсионная матрица и не HA/production certification.

```bash
CDC_TEST_SOURCE_BINARY=/usr/sbin/mariadbd CDC_TEST_TARGET_BINARY=/usr/sbin/mariadbd \
  python3 -B mysql-test/duckdb/cdc_fault_recovery_integration.py
```

### Отложенное разделение lifecycle DuckDB и CDC

По решению пользователя текущий deinit и ранний shutdown пока оставлены без изменений. `duckdb_deinit_func` в `ha_duckdb.cc` вызывает `cdc::Shutdown()`, `quack_stop()` и `DuckdbManager::Cleanup()`; собственный `cdc::Deinit` в `cdc/plugin.cc` также останавливает worker и освобождает plugin reference на DuckDB. Ранний вызов CDC из `quack_pre_shutdown` в `ha_duckdb_quack.cc` сохраняется, чтобы не вернуть воспроизведённую shutdown race.

DuckDB и CDC планируются к раздельной поставке. Прямые вызовы CDC из lifecycle движка/Quack — временная связь, которую предстоит убрать отдельным согласованным шагом. Обсуждён вариант интерфейса регистрации необязательного callback: DuckDB хранит указатель, CDC регистрирует свою остановку при init и снимает регистрацию при deinit. Это предложение, а не реализованный механизм. Регистрацию/снятие необходимо синхронизировать с вызовом, чтобы CDC module не выгружался при выполнении callback; одного atomic-указателя недостаточно.

Альтернатива явной регистрации callback — обнаружение CDC через plugin manager в раннем DuckDB pre-shutdown. Предлагается получить временный plugin reference на `DUCKDB_CDC`, через handle его загруженного модуля найти версионированный экспортированный интерфейс Stop и вызвать кооперативный stop/join, удерживая reference до возврата. Постоянный указатель на CDC callback в DuckDB тогда не нужен; окончательный deinit остаётся ответственностью самого CDC и plugin manager. Это проектный вариант, не реализованный путь. В текущем сервере поиск по имени выполняет `plugin_lock_by_name` в `sql/sql_plugin.cc`; он учитывает состояние плагина, а не гарантирует доступность CDC в любой фазе shutdown. При реализации необходимо проверить допустимые состояния, отсутствие CDC, гонку с UNINSTALL/deinit и порядок ссылок, не создавая постоянной взаимной зависимости DuckDB↔CDC. Неуспешный поиск нельзя считать доказательством, что CDC worker уже остановлен. Plugin manager сам по себе не предоставляет стандартного daemon Stop; интерфейс остановки ещё предстоит определить. Вызов чужого deinit напрямую недопустим: он обходит управление состояниями и очистку plugin manager. Получение module handle использует private SDK; динамический поиск интерфейса и его ABI требуют отдельной проверки при выделении CDC в `.so`.

Вызов такого callback только из позднего DuckDB deinit не заменяет раннюю остановку: к plugin deinit MariaDB уже освобождает часть общей SQL-инфраструктуры. При последующем разделении нужно сохранить ранний stop/join CDC, идемпотентный собственный CDC deinit и корректное время жизни callback/ссылки на engine. Окончательный механизм раннего уведомления и выделение отдельного `.so` в этом шаге не реализуются; патч сервера также не согласован.

### Начальная конфигурация

Параметры подключения и spool задаются при старте сервера. Пароль не публикуется как SQL system variable; хранить его следует в защищённом конфигурационном файле, а не в командной строке. Пример — дополнительный защищённый конфиг, читаемый после штатного пакетного `duckdb.cnf`, который уже загружает DuckDB engine и функции. Он содержит только placeholders и явное согласие оператора на экспериментальный CDC:

```ini
[mariadbd]
plugin-maturity=gamma
plugin-load-add=DUCKDB_CDC=ha_duckdb.so
duckdb-cdc-enabled=OFF
duckdb-cdc-source-host=oltp-primary
duckdb-cdc-source-port=3306
duckdb-cdc-source-user=cdc
duckdb-cdc-server-id=112405
duckdb-cdc-source-password=REPLACE_IN_PROTECTED_CONFIG
duckdb-cdc-source-tls-ca=/path/to/ca.pem
duckdb-cdc-source-file=SOURCE_SNAPSHOT_BINLOG_FILE
duckdb-cdc-source-position=SOURCE_SNAPSHOT_POSITION
duckdb-cdc-database=app
duckdb-cdc-spool-group-timeout-ms=1000
duckdb-cdc-spool-group-bytes=4194304
```

Hostname должен соответствовать source TLS certificate. Source account должен иметь `REPLICATION SLAVE`; bootstrap выполняется отдельно. `duckdb-cdc-server-id` обязателен при включении и должен быть уникален среди подключённых к источнику реплик и CDC readers. Исходные `source-file`/`source-position` остаются привязкой bootstrap: при рестарте продолжение идёт из checkpoint, менять начальные координаты для обычного resume не нужно.

После bootstrap:

```sql
SET GLOBAL duckdb_cdc_enabled=ON;
SHOW GLOBAL STATUS LIKE 'Duckdb_cdc_%';
SELECT * FROM _duckdb_cdc.checkpoints;
```

Для остановки установить `duckdb_cdc_enabled=OFF` и дождаться `Duckdb_cdc_state=STOPPED`. После ERROR переключение OFF/ON повторяет попытку с durable checkpoint; неподтверждённый DDL intent таким способом не обходится. Перед выгрузкой движка сначала остановить и выгрузить `DUCKDB_CDC`.

Цель — получать MariaDB binlog по async replication protocol, надёжно сохранять неприменённые события и применять несколько исходных транзакций одним batch через существующий DeltaAppender на целевой MariaDB с `ENGINE=DuckDB`.

Не изменять семантику `BEGIN`/`COMMIT` штатного replication applier. Серверный патч группового барьера для native replication — отдельный механизм, не архитектурная зависимость CDC.

## 1. Упаковка и границы MVP

Зарегистрировать отдельный `MYSQL_DAEMON_PLUGIN` с рабочим названием `duckdb_cdc` в существующей библиотеке `ha_duckdb.so`. Логику разместить отдельно, например в `cdc/`, не смешивая её с методами handler.

Для первой версии не создавать отдельный executable, отдельный сетевой endpoint или внешние staging-таблицы. Физическое разделение `.so` можно рассмотреть позже при необходимости независимого распространения.

```text
mariadbd
├── DuckDB storage engine
└── duckdb_cdc — daemon plugin
    ├── upstream reader
    ├── durable spool
    └── batch applier
         ↓ local SQL service
       row injection → DeltaAppender
```

Daemon plugin запускает потоки внутри `mariadbd`, а не отдельный ОС-процесс. Ошибка плагина потенциально затрагивает весь сервер.

Ограничения MVP:

- Один upstream, один упорядоченный поток и один active writer на назначении.
- `binlog_format=ROW`, `binlog_row_image=FULL`.
- Пользовательские таблицы назначения — DuckDB, с PK.
- На целевых таблицах нет других писателей и независимых DDL.
- Ограниченный whitelist DDL; неподдерживаемые события блокируют применение без удаления очереди.
- Без XA, автоматического failover источника и автоматического resnapshot.
- Начальная копия данных и соответствующая source position предоставляются отдельной bootstrap-процедурой.
- По умолчанию CDC выключен.

## 2. Первый этап: проверить техническую связку внутри сервера

До реализации полного reader/spool сделать минимальный plugin-прототип.

### 2.1. Upstream reader

Проверить использование MariaDB Connector/C replication API внутри `mariadbd`:

- Получение raw events через доступные `mariadb_rpl_open()` и `mariadb_rpl_fetch()`.
- Reconnect и прерывание блокирующего чтения.
- Отсутствие конфликтов клиентских символов с сервером и SQL service.
- Поддерживаемые версии и форматы исходного binlog.

Ограниченный SQL service не считать заменой полноценному replication API. Совместимость библиотек — отдельный обязательный результат этапа.

### 2.2. Локальное применение

Открыть выделенную локальную SQL-сессию через SQL service и проверить схему:

```text
START TRANSACTION
→ несколько BINLOG-команд с row events
→ обновление checkpoint
→ COMMIT
```

Исходные `BEGIN`, XID и GTID не исполняются как целевые границы транзакций: ими управляет CDC. DDL передаётся отдельно обычным SQL.

Нужно доказать:

- Несколько исходных транзакций остаются одной целевой транзакцией.
- Промежуточные события и `STMT_END` не вызывают целевой commit.
- UPDATE/DELETE попадают в read-free DeltaAppender без поиска строк.
- Несколько BINLOG-команд, повторное использование table-id и жизненный цикл TABLE_MAP-контекста обрабатываются корректно.
- Rollback отменяет и данные, и checkpoint.
- Обычные клиентские SELECT/UPDATE не получают возможность фиктивного read-free поиска.

### 2.3. Минимальная адаптация engine

Если необходимость подтвердится, разрешить read-free путь только для корректного авторизованного BINLOG row-injection context. Не расширять его на произвольные клиентские запросы.

Проверить переходы insert-only/mixed DeltaAppender и отсутствие лишних flush при применении batch. Не вводить новый API до доказательства недостаточности существующего входа.

**Критерий завершения этапа:** интеграционный тест INSERT/UPDATE/DELETE, смены PK и двух таблиц проходит commit и rollback внутри daemon plugin. Если путь не подходит, сначала уточнить минимальное расширение engine, а не строить вокруг непроверенного предположения полный агент.

## 3. Жизненный цикл плагина

`init` проверяет конфигурацию, создаёт состояние и запускает управляемые потоки. Он не должен надолго блокировать старт MariaDB подключением к источнику.

Применение начинается только после готовности DuckDB и служебных таблиц.

При STOP, unload и shutdown:

1. Прекратить формирование новой работы.
2. Прервать upstream read.
3. Закончить либо откатить текущий batch.
4. Закрыть локальную SQL-сессию.
5. Завершить и присоединить потоки.
6. Освободить зависимости.

Не использовать `pthread_cancel()` для транзакционного applier. Не оставлять detached-потоки после выгрузки кода.

Нельзя деинициализировать DuckDB, пока CDC его использует. Нужны явное удержание зависимости или согласованная остановка. Проверить реальный порядок shutdown; размещение двух плагинов в одном `.so` само по себе не гарантирует корректный порядок.

**Проверки:** запуск без доступного upstream, остановка во время сетевого ожидания, остановка во время batch, unload/reload CDC и попытка выгрузки используемого движка.

## 4. Reader и durable spool

Reader подключается к OLTP как async-реплика с отдельными replication credentials и уникальным `server_id`. Проверяет checksum и поддерживаемые типы событий, отслеживает транзакционные границы, GTID, rotate и format description.

Одно append-only хранилище исходных событий содержит:

- Идентификатор источника/потока и source coordinates.
- Необходимый format context.
- События и контроль целостности.
- Восстанавливаемый индекс завершённых транзакций.

Отдельные постоянные файлы декодированных effects не создавать. Batch — диапазон spool из целых исходных транзакций. Значения строк агенту не требуется декодировать, если этап 2 подтвердит передачу raw row events штатному decoder-у MariaDB.

Курсоры:

- `received` — надёжно сохранённый завершённый исходный transaction.
- `applied` — checkpoint, подтверждённый целевым хранилищем.

Порядок курсоров определяется исходным потоком, а не произвольным численным сравнением GTID из разных domains.

При рестарте:

1. Проверить сегменты и распознать незавершённый хвост.
2. Получить checkpoint назначения.
3. Сверить его с имеющимся spool.
4. Продолжить чтение и применение без пропусков.

Удалять сегмент можно только когда всё его содержимое применено и он больше не нужен для восстановления контекста.

При достижении лимита spool приостанавливать чтение. Async CDC не останавливает OLTP автоматически: retention binlog источника должен покрывать простой. Утрата необходимой истории — явная ошибка с необходимостью нового snapshot, не повод молча продолжать.

**Проверки:** обрыв записи, повреждённый хвост, reconnect, заполнение диска, сохранение и восстановление format context, рестарт всего сервера.

## 5. Batch applier

Один writer, два основных ограничения накопления:

- Бюджет объёма.
- Максимальное время накопления.

Граница batch проходит между исходными транзакциями. Одна большая исходная транзакция может передаваться частями внутри одного целевого SQL transaction, но не разбивается на несколько целевых коммитов.

Передача выполняется через выделенную локальную SQL-сессию с отключённым binlog в MVP.

Внутри одной DuckDB-транзакции:

1. Row effects поступают в DeltaAppender в исходном порядке.
2. Выполняется flush.
3. Сохраняется checkpoint.
4. Выполняется commit.

Не создавать вторую обязательную дедупликацию в агенте. Использовать PK и существующую свёртку DeltaAppender. Полезность дополнительной предварительной свёртки горячих ключей оценить отдельно измерением.

Учитывать:

- Суммарный бюджет всех appender-ов транзакции, а не одной таблицы.
- UPDATE может создавать две записи эффектов.
- Внутренний Appender flush не является commit и не задаёт жёсткий общий предел RAM.
- Размер SQL-команд должен учитывать лимит пакета и расширение base64.
- Неподдерживаемые сжатые форматы явно отклоняются до появления проверенного пути их обработки.

**Проверки:** повторные изменения одного PK, DELETE → INSERT, смена PK, несколько таблиц, большие значения, крупная исходная транзакция и корректное направление эффектов в mixed batch.

## 6. Checkpoint и повторная доставка

Одна служебная checkpoint-таблица в DuckDB содержит:

- Идентификатор исходного потока.
- Применённую source position и необходимое GTID-состояние.
- Версию формата и схемы.

Данные и checkpoint фиксируются одной DuckDB-транзакцией. Не хранить авторитетный applied checkpoint отдельно в spool или InnoDB.

После ошибки откатывать весь batch. После потери подтверждения перечитывать checkpoint и перестраивать оставшийся диапазон из spool. Отдельная постоянная история receipts для каждого batch в MVP не требуется.

Crash-тесты:

- До commit.
- Во время commit.
- После commit до получения подтверждения.
- После подтверждения до удаления spool.
- Рестарт CDC и рестарт целевого сервера.

**Критерий:** нет потерянных эффектов и повторного изменения уже применённого префикса при заданных настройках durability.

## 7. DDL coordinator

DDL — отдельный упорядоченный барьер:

```text
завершить предыдущие DML
→ сохранить DDL intent
→ выполнить DDL через MariaDB
→ проверить оба каталога
→ подтвердить DDL checkpoint
→ продолжить DML
```

Начальный whitelist:

- CREATE/DROP TABLE.
- RENAME TABLE.
- TRUNCATE.
- Ограниченные ADD/DROP COLUMN.

Для каждого оператора отдельно определить поддерживаемые параметры, правила повторного запуска и восстановления. Произвольный ALTER, generated columns, partitioning и другие неподдерживаемые конструкции блокируют поток.

Проверять оба слоя метаданных — MariaDB и DuckDB. Не считать DDL и checkpoint атомарными только потому, что DML checkpoint атомарен. При неоднозначном состоянии после сбоя применение остаётся остановленным, следующие события сохраняются в spool.

Не строить полноценный независимый каталог будущих схем: обработка следует за DDL-барьером, затем обновляется текущая схема. Нельзя подменять историческую схему текущим `SHOW CREATE TABLE` источника при наличии отставания.

Локальная SQL-сессия плагина доверенная. Поэтому явно ограничить разрешённые базы и операции; не передавать произвольный upstream QUERY без проверки. Обработку выполняет SQL-слой MariaDB, но политика выбора DuckDB и допустимости DDL остаётся ответственностью CDC.

**Проверки:** данные до/после DDL, рестарт между выполнением и подтверждением, повторная доставка, смена схемы между batches, неподдерживаемый DDL с сохранением backlog.

## 8. Bootstrap и управление

Использовать отдельную проверенную процедуру snapshot → source position. На время bootstrap запретить DDL. Возможность продолжать DML и сохранять хвост в spool зависит от корректной согласованной snapshot-процедуры.

Предоставить собственные plugin system/status variables:

- Enabled и текущее состояние.
- Параметры upstream и spool.
- Received/applied positions.
- Receive/apply lag.
- Неприменённые байты и транзакции.
- Размер batch и время flush/commit.
- Последняя блокирующая ошибка.

В MVP параметры подключения менять только в остановленном состоянии. Credentials не выводить в логи.

CDC не является штатным replication channel. Интеграцию с `SHOW SLAVE STATUS` не планировать.

## 9. Проверка корректности и производительности

Специфичные для plugin проверки:

- MariaDB стартует при недоступном upstream.
- Блокирующее чтение и текущий batch корректно останавливаются.
- DuckDB не выгружается во время использования CDC.
- Unload/reload CDC не оставляет потоков, соединений и открытых транзакций.
- Штатный shutdown и crash recovery сохраняют необходимые данные spool/checkpoint.
- Обрабатываемая ошибка CDC не прерывает остальные SQL-сессии.

Сравнить на одинаковых данных:

1. Native replication с групповым барьером.
2. CDC с одной исходной транзакцией на целевой commit.
3. CDC с batching.

Сначала выполнить небольшие тесты с полной сверкой данных. Затем использовать исходный масштаб MDEV-42299: восемь таблиц по десять миллионов строк, шестнадцать sysbench клиентов, две UPDATE, одна DELETE и одна INSERT на транзакцию.

Провести ступени TPS с пустым backlog перед каждой ступенью. Измерять устойчивое изменение lag во время работающего OLTP, а не только догоняние после остановки. Отдельно фиксировать размер исходных group-commit-групп, фактический source TPS, apply throughput, backlog и длительности стадий.

Цель — проверить достижимость 400 TPS. Это целевой результат измерения, а не обещание производительности до реализации.

## Итоговый объём изменений

- **CDC daemon plugin:** upstream reader, spool, batch applier, checkpoint, DDL coordinator и управление жизненным циклом.
- **DuckDB engine:** минимальная адаптация безопасного row-injection пути при подтверждённой необходимости и регрессионные тесты.
- **Ядро MariaDB:** изменений для CDC-пути заранее не планировать. Сначала доказать достаточность существующих daemon plugin, SQL service и BINLOG-входа.

Первый результат реализации — доказанный атомарный путь «несколько исходных row-транзакций → один DeltaAppender batch → данные + checkpoint» внутри daemon plugin. От него зависит реализация остальных компонентов.
