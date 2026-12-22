#pragma once

#include "duckdb.hpp"

#include <string>

namespace myduck
{

bool ClaimStageCatalog(duckdb::Connection &connection, std::string &error);

}
