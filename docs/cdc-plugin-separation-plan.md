# Отделение CDC-плагина от DuckDB storage engine

Дата согласования: 2026-11-29. Исходная ветка: `repl`, baseline commit: `683be0462e8`.

**Статус: этап 0 (воспроизводимый baseline) завершён; этапы 1–7 ещё не начаты.** Этот документ фиксирует целевую архитектуру и критерии приёмки, а не наличие готового API или отдельных пакетов.

## 1. Цель и границы

Выделить CDC из `ha_duckdb.so` в отдельный `duckdb_cdc.so` и отдельный пакет. Оставить оба плагина в одном репозитории и в одном процессе `mariadbd`, без патча MariaDB server.

```text
MariaDB source
    ↓ asynchronous replication protocol
 duckdb_cdc.so
    reader → durable spool → ordered applier
                                  ↓ local SQL / BINLOG
 ha_duckdb.so
    DeltaAppender → единственный экземпляр DuckDB
```

Отделяется доставка и кодовая зависимость между модулями. CDC остаётся DuckDB-specific: универсальный sink, внешний daemon, дополнительные writers и изменение протокола ingest в этот этап не входят.

## 2. Согласованные решения

| Область | Решение |
|---|---|
| Бинарные модули | `ha_duckdb.so` и отдельный `duckdb_cdc.so` |
| Поставка | Отдельные пакеты engine и CDC |
| Репозиторий | Общий |
| Сборка | Два CMake entry points/build directories, общие версия и API header |
| MariaDB server | Обычный server, без патча |
| SDK | Каждый модуль собирается под соответствующий MariaDB SDK/server; C API не отменяет это требование |
| Форматы пакетов | DEB, RPM и TGZ для обоих плагинов |
| Версии | Точное соответствие согласованной пары engine/CDC и целевого SDK |
| Межмодульный контракт | Узкий versioned C API, без STL/DuckDB objects и исключений через границу `.so` |
| Публикация engine API | Расширенный plugin-owned `info` с сохранением нативного префикса MariaDB |
| Catalog snapshot | Получается через engine API; DuckDB connection создаёт и закрывает engine |
| Память результата | Caller-owned buffer: выделяет и освобождает CDC; engine сообщает required size/buffer-too-small |
| Ранний shutdown | Engine ищет `DUCKDB_CDC` по имени через plugin manager, удерживает временный reference и вызывает отдельный StopAndJoin interface |
| Зависимость lifetime | Сохраняется односторонний pin CDC → engine; постоянной обратной ссылки нет |
| Нет engine/API | Ошибка загрузки CDC до запуска workers |
| Engine найден, но ещё проходит init | Ожидание готовности без SQL/catalog calls |
| Установка пакета CDC | Только `.so` и неактивный пример конфига, без автозагрузки |
| Runtime default | OFF |
| Замена/удаление модулей | Только maintenance с restart MariaDB |
| Запрет горячего UNINSTALL | Только документированный порядок; FORCE_PLUS_PERMANENT не вводится |
| Долгий shutdown | Safe join с диагностикой, без обещания жёсткого deadline |
| Плановый переход | Полный drain и пустой DDL journal |
| Состояние stream | Сохраняются форматы spool, checkpoint/filter binding и journal snapshots |
| Миграция конфига | Ручная maintenance-процедура; пакет не редактирует credentials/config автоматически |

Горячий UNINSTALL/замена вне согласованного порядка технически не запрещаются server policy, но не входят в поддерживаемый контракт первой версии.

## 3. Что нельзя менять при разделении

- MariaDB async replication reader, durable group fsync и сохранение полных source transactions.
- Один ordered applier и атомарная фиксация выбранных данных с checkpoint через local SQL/BINLOG.
- Фильтрация, DDL whitelist/barrier/journal и fail-closed поведение.
- Имена `DUCKDB_CDC`, `duckdb_cdc_*`, `Duckdb_cdc_*`, `_duckdb_cdc` и текущая maturity policy.
- TLS с проверкой сертификата, `mysql_native_password`, ROW/FULL/CRC32 и существующие ограничения форматов.
- Единоличное владение DuckDB instance/file/connection objects со стороны engine.

Нельзя подключать `duckdb_runtime` ко второму модулю ради доступа к manager: это не допустимая замена API. CDC не должен создавать собственный экземпляр DuckDB или самостоятельно открывать `duckdb.db`.

## 4. Текущие зависимости и ограничения

- `CMakeLists.txt` добавляет `cdc/*.cc`, reader OBJECT target и приватный Connector/C archive в engine target.
- CDC descriptor находится в `maria_declare_plugin` в `ha_duckdb.cc`.
- `ServerReady()` в `cdc/plugin.cc` вызывает `DuckdbManager::IsInitialized()`.
- `Applier::Impl::Snapshot()` в `cdc/applier.cc` вызывает `DuckdbManager::CreateConnection()` и проверяет DuckDB catalog независимо от MariaDB catalog.
- `quack_pre_shutdown()` в `ha_duckdb_quack.cc` и `duckdb_deinit_func()` в `ha_duckdb.cc` напрямую вызывают `cdc::Shutdown()` из `cdc/plugin.cc`.
- `Init()` в `cdc/plugin.cc` получает engine plugin reference; `Deinit()` освобождает его после stop/join.

Проверено по установленному MariaDB 13.2.2 и его исходникам:

- Daemon plugins инициализируются раньше storage engines. Наличие descriptor/reference не означает готовность engine.
- Local SQL-service THDs не входят в обычное ожидание закрытия клиентских соединений. Поздний daemon deinit не заменяет ранний stop/join.
- `plugin_lock_by_name` учитывает несколько состояний; успешный lookup не равнозначен READY, а неуспешный не доказывает завершённую остановку.
- Сервер открывает plugin через `RTLD_NOW`, без `RTLD_GLOBAL`; нельзя полагаться на `dlsym(RTLD_DEFAULT)` для sibling module.
- У installed external SDK второй `MARIADB_ADD_PLUGIN()` в одном проекте запрещён. Поэтому выбраны отдельные CMake проекты.
- `return 1` из engine deinit не создаёт повторную фазу отложенного deinit; использовать это как механизм порядка выгрузки нельзя.

Соответствующие lifecycle/API предположения нужно повторно проверить для SDK-матрицы 11.4/12.3/13.2, не переносить детали одного server release вслепую.

## 5. Требования к новому API и lifecycle

Ниже определены обязанности интерфейсов; конкретные имена C-структур и функций будут выбраны при реализации.

### Engine → CDC: остановка

Engine получает временный reference по имени `DUCKDB_CDC`, проверяет совместимость расширенного daemon `info` и вызывает отдельную операцию StopAndJoin. Reference удерживается до возврата. Чужой deinit напрямую не вызывается.

StopAndJoin должен быть идемпотентным и безопасным при конкурентном обращении с собственным CDC deinit. Atomic flags сами по себе не сериализуют `std::thread::join()`.

Ранняя shutdown-точка принадлежит lifecycle engine, а не наличию Quack или CDC-кода. Существующий корректный порядок остановки Quack сохраняется. Поздний CDC deinit остаётся fallback, но не основной гарантией отсутствия SQL после teardown.

Нужно явно обработать отсутствие CDC, startup failure, READY/DELETED/DYING и невозможность получить reference. Неуспешный поиск нельзя молча считать доказательством отсутствия живого worker.

**Блокирующий gate:** доказать безопасность выбранного name-lookup механизма в поддерживаемом restart-only lifecycle. Если проверка выявит неразрешимую гонку в согласованных ограничениях, остановить этап и вернуться к выбору механизма, а не убрать early stop или самостоятельно заменить его регистрацией callback.

### CDC → engine: readiness и catalog

Engine API предоставляет readiness и ограниченное получение DuckDB catalog snapshot. Все DuckDB C++ objects создаются, используются и уничтожаются внутри engine; CDC получает только копируемые данные.

Доступ к API и готовность выполнять catalog operations — отдельные состояния. API negotiation должен учитывать daemon-first startup, не требуя SQL/catalog calls до готовности engine/server.

Перед чтением расширенной структуры обязательно проверить наличие API по безопасно доступной metadata версии/capability. Затем проверять API version, struct size и необходимые capabilities. Нельзя читать новые поля за пределами старого короткого `info` в надежде обнаружить там version/size.

Буфер имеет явные capacity/length и required size; buffer-too-small и остальные ошибки представлены C-compatible результатами. Не допускаются переполнение, освобождение чужой памяти и исключения через ABI boundary.

Независимая проверка MariaDB/DuckDB каталогов сохраняется. Байтовое представление snapshot, сохраняемого в journal, должно совпадать с текущим; новый транспорт не означает новый persisted format.

## 6. Этапы реализации

После каждого этапа — проверка и остановка для согласования продолжения. Performance load не запускается автоматически вместе с функциональными tests.

### Этап 0. Воспроизводимый baseline

- [x] Проверить tracked/untracked CDC helpers и необходимые imports из чистого checkout.
- [x] Согласованно включить нужные исходники/tests в repo, исключив build artifacts.
- [x] Зафиксировать текущие build, functional/fault и package checks.

В baseline `683be0462e8` часть Python helpers/tests осталась untracked, хотя tracked benchmark импортирует `cdc_benchmark_stats.py`. Нельзя строить release gates на случайно присутствующих локальных файлах.

**Приёмка:** чистый checkout содержит все необходимые imports/fixtures; сборка и соответствующие тесты воспроизводимы.

#### Результат этапа 0, 2026-11-29

- В index добавлены девять ранее untracked CDC helpers/tests и этот план; build artifacts не добавлялись. Commit/push не выполнялись.
- Исходный export index воспроизвёл `ModuleNotFoundError: cdc_benchmark_stats`; новый export содержит все локальные imports. Проверяемый code/test snapshot: tree `617a719d99f8351d08d5779a649bc5895339aa6e`, `/tmp/cdc-split-baseline.CvUs02/source/`. Последующие изменения документации не меняют этот проверенный код.
- Общий fixture `cdc_plugin_integration.py` теперь выбирает checkout-relative `build/ha_duckdb.so` или явный `CDC_TEST_PLUGIN`; тесты не используют скрытый абсолютный путь к исходному worktree.
- Старый package smoke воспроизвёл ошибку ожидания EXPERIMENTAL при реальном GAMMA descriptor. Исправлен только test: обе фазы, без CDC и с явной загрузкой CDC, проверяются под GAMMA policy; production descriptor/policy не менялись.
- На установленном MariaDB/SDK 13.2.2 прошёл incremental CMake build bundled plugin и восьми unit targets. Полная clean-пересборка DuckDB backend не выполнялась: использован существующий third-party build cache.
- Из export index отдельно заново скомпилированы и выполнены все восемь standalone CDC unit targets. Python tests: stats **19**, reuse **7**, source-head **8**. Functional/fault integration: **875** assertions; package smoke: **86** assertions. Spool/group tests также прошли Clang ASan/UBSan без diagnostics.
- Integration tests выполнялись из export index без `PYTHONPATH` исходного repo и с модулем из извлечённого TGZ. SHA256 package module совпал с freshly verified build module. Summary со ссылками на все per-fixture результаты: `/tmp/cdc-split-baseline.CvUs02/baseline-summary.json`; runner: `/tmp/cdc-split-baseline.CvUs02/run_baseline.py`.
- Для безопасной упаковки из текущего DEB-layout cache использован `cpack --config build/CPackConfig.cmake -G TGZ -D CPACK_SET_DESTDIR=ON -B <artifact-directory>`. Первый прогон с cached OFF затронул `/etc/mysql/mariadb.conf.d/duckdb.cnf`; текущий hash совпал с repo, пользователь подтвердил, что там был стандартный файл и восстановление не требуется. Системный server не перезапускался. Этот побочный эффект раскрыт и не считается изолированной упаковкой; итоговый проверяемый TGZ собран с ON.
- DEB/RPM, другие SDK и performance workload в этапе 0 не запускались. Это baseline перед разделением, не проверка нового API/отдельных модулей. Перед этапом 1 выполнена предусмотренная остановка.

### Этап 1. Контракт API без разделения `.so`

- [ ] Добавить общий versioned C header и безопасную capability/version negotiation.
- [ ] Определить engine readiness/catalog operations и CDC StopAndJoin interface.
- [ ] Реализовать bounded caller-owned buffer и обработку ошибок.
- [ ] Проверить missing/old/incompatible API и startup до готовности engine.

**Приёмка:** несовместимая пара отклоняется до запуска workers; ни DuckDB objects, ни allocator ownership не пересекают границу контракта.

### Этап 2. Перевести CDC на API внутри общей библиотеки

- [ ] Заменить прямой readiness вызов в `ServerReady()` (`cdc/plugin.cc`).
- [ ] Перевести DuckDB-часть `Applier::Impl::Snapshot()` (`cdc/applier.cc`) на engine API.
- [ ] Сохранить прежние catalog checks и сериализацию.
- [ ] Добавить golden fixtures для snapshot byte compatibility.

**Приёмка:** DML/DDL/recovery tests и сравнение старого/нового snapshot дают прежние результаты без изменения persisted state.

### Этап 3. Заменить прямые lifecycle-вызовы

- [ ] Ввести единую engine pre-shutdown точку с сохранением остановки Quack.
- [ ] Заменить прямые CDC calls на lookup/pin/StopAndJoin/release.
- [ ] Сериализовать stop/deinit и закрытие SQL connections.
- [ ] Проверить startup failure, отсутствие CDC и plugin states на поддержанных SDK.
- [ ] Повторить детерминированную GDB-проверку ранней остановки.

**Приёмка:** teardown не проходит мимо живого SQL worker; нет цикла постоянных plugin refs и обращения к выгруженному модулю. Сомнительные lookup cases блокируют этап до решения, а не игнорируются.

### Этап 4. Разделить targets и descriptors

- [ ] Убрать CDC implementation/descriptor/Connector linkage из engine target.
- [ ] Создать отдельный CMake entry point и descriptor для `duckdb_cdc.so`.
- [ ] Сохранить приватный Connector/C PIC archive и symbol isolation в CDC.
- [ ] Не включать DuckDB backend/runtime в CDC target.
- [ ] Обеспечить engine-only build/install без CDC и его Connector/C dependency.

**Приёмка:** обе сборки независимы в пределах общего repo/API header; проверки dependencies/symbols не находят нежелательную C++/backend связь или утечку Connector symbols.

### Этап 5. Отдельные пакеты

- [ ] Общий источник версии для двух CMake проектов.
- [ ] Точные package dependencies согласованной пары/SDK.
- [ ] DEB/RPM/TGZ для обоих модулей.
- [ ] Только неактивный пример CDC config, runtime OFF; без изменения load policy и maturity.
- [ ] Package smoke для engine-only, согласованной и несовместимой пары.

**Приёмка:** состав, зависимости, install paths и opt-in поведение проверены для заявленных форматов. Наличие DEB CI не выдаётся за проверенный RPM/TGZ.

### Этап 6. Ручная migration/maintenance-процедура

- [ ] Зафиксировать source transaction barrier и обеспечить полный drain, при необходимости приостановив записи source.
- [ ] Проверить достижение барьера, нулевые buffered/pending и пустой DDL journal. Одного received=applied недостаточно.
- [ ] Сохранить config и checkpoint/source coordinates; не менять первоначальные bootstrap file/position.
- [ ] Учесть старые persistent registrations в `mysql.plugin` штатной maintenance-процедурой; не редактировать файлы таблиц вручную.
- [ ] Остановить server для установки согласованной пары.
- [ ] Обновить named load с `DUCKDB_CDC=ha_duckdb.so` на `DUCKDB_CDC=duckdb_cdc.so`.
- [ ] Restart и проверка продолжения без reset/перезаливки.

Пакет не переписывает credentials/config автоматически. Compatibility stub с дублирующим CDC descriptor не вводится. Плановый переход с pending backlog/journal не входит в первую процедуру, хотя форматы сохраняются и обычное crash recovery остаётся обязательным.

**Приёмка:** старые данные/checkpoint/spool продолжаются после полного maintenance-перехода; нет двойной регистрации CDC или нового writer.

### Этап 7. Release gates

- [ ] Engine-only startup; CDC package установлен, но не загружен.
- [ ] Missing/incompatible API, daemon-first init, supported restart/shutdown и startup failure.
- [ ] C API buffer bounds, error handling и snapshot golden fixtures.
- [ ] Spool/transaction/checkpoint/DDL recovery и fail-closed tests.
- [ ] GDB stop barrier и полная текущая fault-кампания.
- [ ] Package tests DEB/RPM/TGZ и SDK-матрица 11.4/12.3/13.2.
- [ ] Отдельно согласованный performance comparison 32 clients / requested 2000 TPS.

Исторический functional baseline: 811 integration assertions в `/tmp/cdc-resilience.9LmxXm/campaign-summary.json`, плюс spool fault units/ASan/UBSan. Исторический fixed batching performance на 80 тысячах строк: steady apply около 2002.59 records/s, drain 2.643 s; `/tmp/cdc-32x2000-fixed.PI2BzJ/analysis.json`. Исходный runner summary этого performance run остался fail из-за старой трактовки sysbench counters; offline revalidation не означает автоматический pass. Это ориентиры для сравнения, не проверка ещё не реализованного split и не production/max-capacity gate.

## 7. Неподдерживаемые в первом этапе расширения

- Независимые minor releases с диапазоном совместимости вместо точной пары.
- Отдельный repo, универсальный CDC sink или внешний процесс.
- Hot replacement/UNINSTALL как поддерживаемый lifecycle.
- Принудительный unload после stop timeout.
- Новый формат spool/journal или автоматическая migration/reset состояния.
- Автоматическое редактирование защищённых конфигов/credentials.
- Отказ от двойной catalog validation ради удаления зависимости.
- Прямой cross-module DuckDB C++ API или второй backend instance.

## 8. Связанные документы

- [Текущая реализация и результаты CDC](cdc-daemon-plugin-implementation-plan.md).
- [Настройка CDC-реплики](cdc-replica-setup.md).
- [Архитектура engine](architecture.md).
