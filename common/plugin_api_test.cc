#include "../duckdb_plugin_api.h"

#include <iostream>
#include <stdexcept>

namespace
{
void Check(bool value)
{
  if (!value) throw std::runtime_error("plugin API validation assertion failed");
}
int Ready() { return 1; }
int Snapshot(const char *, const char *, uint32_t, char *, size_t, size_t *) { return DUCKDB_API_OK; }
void StageReport(duckdb_cdc_stage_report *report, size_t size) { memset(report, 0, size); }
void Stop() {}
}

int main()
{
  const char *version = PLUGIN_VERSION DUCKDB_PLUGIN_API_TAG;
  duckdb_engine_api_v1 engine{17, DUCKDB_PLUGIN_API_VERSION, sizeof(engine), Ready, Snapshot};
  duckdb_cdc_api_v1 cdc{23, DUCKDB_PLUGIN_API_VERSION, sizeof(cdc), Stop};
  int legacy = 17;
  Check(!duckdb_engine_api_get("2.0.1", version, &legacy, 17));
  Check(!duckdb_engine_api_get("2.0.2;duckdb-api=2", version, &engine, 17));
  Check(!duckdb_engine_api_get(nullptr, version, &legacy, 17));
  Check(!duckdb_engine_api_get(version, nullptr, &engine, 17));
  Check(!duckdb_engine_api_get(version, version, nullptr, 17));
  Check(!duckdb_engine_api_get(version, version, &engine, 18));
  Check(duckdb_engine_api_get(version, version, &engine, 17) == &engine);
  engine.abi_version++;
  Check(!duckdb_engine_api_get(version, version, &engine, 17));
  engine.abi_version--;
  engine.struct_size--;
  Check(!duckdb_engine_api_get(version, version, &engine, 17));
  engine.struct_size++;
  engine.is_ready = nullptr;
  Check(!duckdb_engine_api_get(version, version, &engine, 17));
  engine.is_ready = Ready;
  engine.catalog_snapshot = nullptr;
  Check(!duckdb_engine_api_get(version, version, &engine, 17));
  engine.catalog_snapshot = Snapshot;
  engine.struct_size += 16;
  Check(duckdb_engine_api_get(version, version, &engine, 17));
  // The stage report was appended, not inserted: an engine that leaves it NULL still passes the
  // version check, and the plugin then publishes none of the stage counters instead of failing.
  engine.stage_report= nullptr;
  Check(duckdb_engine_api_get(version, version, &engine, 17) == &engine);
  engine.stage_report= StageReport;
  Check(duckdb_engine_api_get(version, version, &engine, 17) == &engine);
  // A plugin built against the previous API version does not attach to this engine at all: the
  // structure grew, so the version and the tag have to move together.
  Check(!duckdb_engine_api_get(PLUGIN_VERSION ";duckdb-api=9", version, &engine, 17));
  Check(!duckdb_engine_api_get(version, PLUGIN_VERSION ";duckdb-api=9", &engine, 17));
  legacy = 23;
  Check(!duckdb_cdc_api_get("2.0.1", version, &legacy, 23));
  Check(!duckdb_cdc_api_get(version, version, nullptr, 23));
  Check(!duckdb_cdc_api_get(version, version, &cdc, 24));
  Check(duckdb_cdc_api_get(version, version, &cdc, 23) == &cdc);
  cdc.struct_size--;
  Check(!duckdb_cdc_api_get(version, version, &cdc, 23));
  cdc.struct_size++;
  cdc.abi_version++;
  Check(!duckdb_cdc_api_get(version, version, &cdc, 23));
  cdc.abi_version--;
  cdc.stop_and_join = nullptr;
  Check(!duckdb_cdc_api_get(version, version, &cdc, 23));
  std::cout << "plugin API validation tests passed\n";
}
