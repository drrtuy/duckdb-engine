#define MYSQL_SERVER 1
#include <my_global.h>
#include "sql_class.h"
#include "handler.h"
#include <mysql/plugin.h>

#include "../duckdb_plugin_api.h"

namespace
{
int Init(void *data)
{
  auto *hton = static_cast<handlerton *>(data);
  hton->db_type = DB_TYPE_AUTOASSIGN;
  return 0;
}

#ifdef DUCKDB_TEST_BAD_API
int Ready() { return 1; }
int Snapshot(const char *, const char *, uint32_t, char *, size_t, size_t *)
{
  return DUCKDB_API_ERROR;
}
// The stage report is the last field of the engine API. The fixture fills it like every other one
// so that a plugin built against this header never has to tell a missing field from a stub.
void StageReport(duckdb_cdc_stage_report *report, size_t size)
{
  if (report)
    memset(report, 0, size < sizeof(*report) ? size : sizeof(*report));
}
duckdb_engine_api_v1 info = [] {
  duckdb_engine_api_v1 api{};
  api.interface_version= MYSQL_HANDLERTON_INTERFACE_VERSION;
  api.abi_version= 99;
  api.struct_size= sizeof(duckdb_engine_api_v1);
  api.is_ready= Ready;
  api.catalog_snapshot= Snapshot;
  api.stage_report= StageReport;
  return api;
}();
const char *version = PLUGIN_VERSION DUCKDB_PLUGIN_API_TAG;
#else
st_mysql_storage_engine info = {MYSQL_HANDLERTON_INTERFACE_VERSION};
const char *version = "2.0.1";
#endif
}

maria_declare_plugin(cdc_api_fake_engine)
{
    MYSQL_STORAGE_ENGINE_PLUGIN,
    &info,
    "DUCKDB",
    "MariaDB Foundation",
    "CDC API rejection fixture",
    PLUGIN_LICENSE_GPL,
    Init,
    nullptr,
    PLUGIN_HEX_VERSION,
    nullptr,
    nullptr,
    version,
    MariaDB_PLUGIN_MATURITY_GAMMA
}
maria_declare_plugin_end;
