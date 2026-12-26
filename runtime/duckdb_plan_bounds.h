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

#include <memory>

namespace duckdb
{
class ClientContext;
class Expression;
class LogicalOperator;
}

namespace myduck
{

/**
  What the smallest and largest numbers in the tables say about the DECIMALs of
  a plan.
*/
struct DecimalPlan
{
  /**
    All products of two numbers of up to 18 digits have up to 18, too. They need
    not be numbers of 128 bits then, which is faster.
  */
  bool short_products= false;
  /** Some number would need more than 38 digits if quotients were exact */
  bool double_quotients= false;
  /** The statistics have all rows that the statement sees */
  bool knows_rows= false;
  bool checking_query= false;
};

DecimalPlan plan_decimals(duckdb::ClientContext &context,
                          duckdb::LogicalOperator &plan);

class PlanBounds;

/** How large the numbers of an expression in a plan can be, without a sign */
class LargestNumbers
{
public:
  LargestNumbers(duckdb::ClientContext &context, duckdb::LogicalOperator &plan);
  ~LargestNumbers();
  double of(const duckdb::Expression &expression,
            const duckdb::LogicalOperator &op) const;

private:
  std::unique_ptr<PlanBounds> m_bounds;
};

/* For the types that a statement gets while it is bound */
class UseDecimalPlan
{
public:
  explicit UseDecimalPlan(DecimalPlan plan);
  ~UseDecimalPlan();
  static DecimalPlan current();
};

} // namespace myduck
