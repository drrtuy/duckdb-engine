#define MYSQL_SERVER 1
#include <my_global.h>
#include "sql_class.h"
#include "sql_plugin.h"
#include <mysql/plugin.h>
#include <mysql_com.h>

#include "../duckdb_plugin_api.h"

#include <algorithm>
#include <cstring>
#include <stdexcept>
#include <string>

namespace
{
void Require(bool condition)
{
  if (!condition) throw std::runtime_error("CDC API probe assertion failed");
}

std::string Probe(const duckdb_engine_api_v1 *api, UDF_ARGS *args)
{
  for (unsigned i = 0; i < 4; ++i) Require(args->args[i] != nullptr);
  std::string database(args->args[0], args->lengths[0]);
  std::string table(args->args[1], args->lengths[1]);
  longlong folded, mode;
  std::memcpy(&folded, args->args[2], sizeof(folded));
  std::memcpy(&mode, args->args[3], sizeof(mode));
  Require(folded >= 0 && folded <= 2);
  if (mode == 3) return "READY:" + std::to_string(api->is_ready());
  auto snapshot = api->catalog_snapshot;
  if (mode == 2)
  {
    std::string guard(8, 'Z');
    size_t required = 0;
    Require(snapshot(nullptr, table.c_str(), 0, &guard[1], 6, &required) == DUCKDB_API_ERROR);
    Require(snapshot(database.c_str(), nullptr, 0, &guard[1], 6, &required) == DUCKDB_API_ERROR);
    Require(snapshot(database.c_str(), table.c_str(), 0, &guard[1], 6, nullptr) == DUCKDB_API_ERROR);
    Require(snapshot(database.c_str(), table.c_str(), 2, &guard[1], 6, &required) == DUCKDB_API_ERROR);
    Require(snapshot(database.c_str(), table.c_str(), 0, nullptr, 1, &required) == DUCKDB_API_ERROR);
    Require(guard == std::string(8, 'Z'));
    return "ERROR:" + std::to_string(DUCKDB_API_ERROR) + ":UNCHANGED";
  }
  Require(mode == 0 || mode == 1);
  size_t required = 0;
  int result = snapshot(database.c_str(), table.c_str(), folded, nullptr, 0, &required);
  Require(result == (required ? DUCKDB_API_BUFFER_TOO_SMALL : DUCKDB_API_OK));
  size_t capacity = required;
  if (mode == 1)
  {
    Require(required > 0);
    capacity = required - 1;
  }
  std::string buffer(required + 2, 'Z');
  size_t filled = 0;
  result = snapshot(database.c_str(), table.c_str(), folded, &buffer[1], capacity, &filled);
  Require(filled == required && buffer.front() == 'Z' && buffer.back() == 'Z');
  if (mode == 1)
  {
    Require(result == DUCKDB_API_BUFFER_TOO_SMALL);
    Require(std::all_of(buffer.begin(), buffer.end(), [](char ch) { return ch == 'Z'; }));
    return "BUFFER_TOO_SMALL:" + std::to_string(result) + ":" + std::to_string(required) + ":UNCHANGED";
  }
  Require(result == DUCKDB_API_OK && buffer[required + 1] == 'Z');
  return buffer.substr(1, required);
}
}

extern "C" my_bool cdc_api_probe_init(UDF_INIT *init, UDF_ARGS *args, char *message)
{
  if (args->arg_count != 4 || args->arg_type[0] != STRING_RESULT ||
      args->arg_type[1] != STRING_RESULT || args->arg_type[2] != INT_RESULT ||
      args->arg_type[3] != INT_RESULT)
  {
    std::strcpy(message, "cdc_api_probe(database, table, folded, mode) requires STRING, STRING, INT, INT");
    return 1;
  }
  try { init->ptr = reinterpret_cast<char *>(new std::string); }
  catch (...) { return 1; }
  init->maybe_null = 1;
  init->const_item = 0;
  init->max_length = 16777215;
  return 0;
}

extern "C" void cdc_api_probe_deinit(UDF_INIT *init)
{
  delete reinterpret_cast<std::string *>(init->ptr);
}

extern "C" char *cdc_api_probe(UDF_INIT *init, UDF_ARGS *args, char *,
                               unsigned long *length, char *is_null, char *error)
{
  plugin_ref engine = nullptr;
  char *result = nullptr;
  *is_null = 0;
  *error = 0;
  *length = 0;
  try
  {
    LEX_CSTRING name = {"DUCKDB", 6};
    engine = plugin_lock_by_name(nullptr, &name, MYSQL_STORAGE_ENGINE_PLUGIN);
    Require(engine != nullptr);
    const auto *declaration = plugin_decl(engine);
    const auto *api = duckdb_engine_api_get(declaration->version_info,
        PLUGIN_VERSION DUCKDB_PLUGIN_API_TAG, declaration->info, MYSQL_HANDLERTON_INTERFACE_VERSION);
    Require(api != nullptr);
    auto *output = reinterpret_cast<std::string *>(init->ptr);
    *output = Probe(api, args);
    *length = output->size();
    result = output->data();
  }
  catch (...) { *error = 1; }
  if (engine) plugin_unlock(nullptr, engine);
  return result;
}
