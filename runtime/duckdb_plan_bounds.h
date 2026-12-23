/*
  Copyright (c) 2026, MariaDB Foundation.
  Copyright (c) 2026, Roman Nozdrin <drrtuy@gmail.com>
  Copyright (c) 2026, Leonid Fedorov <leontodys@gmail.com>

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

namespace duckdb
{
class ClientContext;
class LogicalOperator;
}

namespace myduck
{

/**
  A product of two DECIMALs gets as many digits as it can need, which often is
  a number of 128 bits instead of 64. That is slower, and no table with prices
  needs it.
  @return true if all such products of the plan have up to 18 digits, by the
  smallest and largest numbers in the tables
*/
bool products_are_short(duckdb::ClientContext &context,
                        duckdb::LogicalOperator &plan);

/* Binds these products with 18 digits. A larger one is an error then. */
class ShortProducts
{
public:
  explicit ShortProducts(bool are_short);
  ~ShortProducts();
  static bool are_kept();
};

} // namespace myduck
