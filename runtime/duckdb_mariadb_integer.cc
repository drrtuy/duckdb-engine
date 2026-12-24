#include <cmath>

template <class T>
static void unsigned_func(duckdb::DataChunk &args, duckdb::ExpressionState &,
                          duckdb::Vector &result)
{
  duckdb::UnaryExecutor::Execute<T, T>(
      args.data[0], result, args.size(), [](T value) {
        if (value < T(0))
          throw duckdb::OutOfRangeException(
              "BIGINT UNSIGNED value is out of range");
        return value;
      });
}

/* pow() and exp() */
static double finite(double value, const char *name)
{
  if (!std::isfinite(value))
    throw duckdb::OutOfRangeException("DOUBLE value is out of range in '%s'",
                                      name);
  return value;
}

static void pow_func(duckdb::DataChunk &args, duckdb::ExpressionState &,
                     duckdb::Vector &result)
{
  duckdb::BinaryExecutor::Execute<double, double, double>(
      args.data[0], args.data[1], result, args.size(),
      [](double a, double b) { return finite(std::pow(a, b), "pow()"); });
}

static void exp_func(duckdb::DataChunk &args, duckdb::ExpressionState &,
                     duckdb::Vector &result)
{
  duckdb::UnaryExecutor::Execute<double, double>(
      args.data[0], result, args.size(),
      [](double a) { return finite(std::exp(a), "exp()"); });
}

static void add_function(duckdb::Catalog &catalog,
                         duckdb::CatalogTransaction transaction,
                         const char *name, duckdb::ScalarFunction function)
{
  duckdb::ScalarFunctionSet set{duckdb::Identifier(name)};
  set.AddFunction(std::move(function));
  set.SetFallible();
  add_overloads(catalog, transaction, std::move(set));
}

  const auto DOUBLE= LogicalType::DOUBLE, BIGINT= LogicalType::BIGINT,
             HUGEINT= LogicalType::HUGEINT;
  add_function(catalog, transaction, MARIADB_UNSIGNED,
               duckdb::ScalarFunction({BIGINT}, BIGINT, unsigned_func<int64_t>));
  add_function(catalog, transaction, MARIADB_UNSIGNED,
               duckdb::ScalarFunction({HUGEINT}, HUGEINT,
                                      unsigned_func<hugeint_t>));
  for (const char *name : {"pow", "power"})
    add_function(catalog, transaction, name,
                 duckdb::ScalarFunction({DOUBLE, DOUBLE}, DOUBLE, pow_func));
  add_function(catalog, transaction, "exp",
               duckdb::ScalarFunction({DOUBLE}, DOUBLE, exp_func));
