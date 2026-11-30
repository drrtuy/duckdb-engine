/*
  Copyright (c) 2026, MariaDB Foundation.
  Copyright (c) 2026, Roman Nozdrin <drrtuy@gmail.com>
  Copyright (c) 2026, Leonid Fedorov.

  This program is free software; you can redistribute it and/or modify
  it under the terms of the GNU General Public License as published by
  the Free Software Foundation; version 2 of the License.

  This program is distributed in the hope that it will be useful,
  but WITHOUT ANY WARRANTY; without even the implied warranty of
  MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
  GNU General Public License for more details.

  You should have received a copy of the GNU General Public License
  along with this program; if not, write to the Free Software
  Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1335 USA
*/

#pragma once

#include <sys/types.h>

#include <my_global.h>
#include "my_base.h"
#include "field.h"
#include "sql_class.h"

#undef UNKNOWN

#include "duckdb.hpp"

#include <vector>

extern handlerton *duckdb_hton;

void store_duckdb_field_in_mysql_format(Field *field, duckdb::Value &value,
                                        THD *thd);

class DuckdbChunkReader
{
public:
  void reset(duckdb::DataChunk &chunk);
  void store(Field *field, size_t col, size_t row, THD *thd);

private:
  enum class ColumnKind : unsigned char
  {
    GENERIC,
    CHAR_TEXT,
    VARCHAR_TEXT
  };

  struct ColumnPlan
  {
    const Field *field= nullptr;
    duckdb::LogicalTypeId type= duckdb::LogicalTypeId::INVALID;
    ColumnKind kind= ColumnKind::GENERIC;
  };

  ColumnKind column_kind(Field *field, size_t col) const;
  bool store_text(Field *field, ColumnKind kind, const duckdb::string_t &str);

  duckdb::DataChunk *m_chunk= nullptr;
  std::vector<duckdb::UnifiedVectorFormat> m_formats;
  std::vector<ColumnPlan> m_plans;
};

