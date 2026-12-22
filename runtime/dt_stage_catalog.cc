#include "dt_stage_catalog.h"

#include "duckdb/main/attached_database.hpp"
#include "duckdb/catalog/catalog.hpp"
#include <mutex>

namespace myduck
{
namespace
{
std::mutex catalog_mutex;
duckdb::weak_ptr<duckdb::AttachedDatabase> owner;
}

bool ClaimStageCatalog(duckdb::Connection &connection, std::string &error)
{
  std::lock_guard<std::mutex> guard(catalog_mutex);
  auto &context= *connection.context;
  const duckdb::Identifier name("cdc_stage");
  auto catalog= duckdb::Catalog::GetCatalogEntry(context, name);
  if (catalog)
  {
    if (owner.lock().get() == &catalog->GetAttached())
      return false;
    error= "database cdc_stage already exists and was not created by the data transfer";
    return true;
  }
  auto attached= connection.Query("ATTACH ':memory:' AS cdc_stage");
  if (attached->HasError())
  {
    error= attached->GetError();
    return true;
  }
  owner= duckdb::Catalog::GetCatalog(context, name).GetAttached().shared_from_this();
  return false;
}

}
