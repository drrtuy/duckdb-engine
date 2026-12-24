static void resolve_truncate(duckdb::ResolveScalarFunctionTypesInput &input)
{
  auto &function= input.GetBoundFunction();
  const auto &argument= input.GetArgument(0);
  const LogicalType type= argument.GetReturnType();
  uint8_t width, scale;
  if (!type.GetDecimalProperties(width, scale))
    throw duckdb::BinderException("TRUNCATE() of a number that is not exact");
  const int digits=
      std::max(input.GetNonNullConstant(1).GetValue<int32_t>(), -38);
  function.GetArguments()[0]=
      scale ? LogicalType::DECIMAL(38, scale) : LogicalType::HUGEINT;
  const int shown= std::min(std::max(digits, 0), (int) scale);
  function.SetReturnType(
      type.IsIntegral()
          ? LogicalType::HUGEINT
          : LogicalType::DECIMAL(
                std::min(std::max(width - scale + shown, 19), 38), shown));
  /* What goes off, and the zeros that take its place */
  const int cut= std::min(scale - std::min(digits, (int) scale), 38);
  const int zeros= cut - (scale - shown);
  function.SetFunctionCallback([cut, zeros](duckdb::DataChunk &args,
                                            duckdb::ExpressionState &,
                                            duckdb::Vector &result) {
    keep_quotient();
    const uint128 power= powers_of_ten()[cut], fill= powers_of_ten()[zeros];
    duckdb::UnaryExecutor::Execute<duckdb::hugeint_t, duckdb::hugeint_t>(
        args.data[0], result, args.size(), [&](duckdb::hugeint_t value) {
          const uint128 number= magnitude(value) / power * fill;
          const duckdb::hugeint_t positive((int64_t) (number >> 64),
                                           (uint64_t) number);
          return value.upper < 0 ? -positive : positive;
        });
  });
}

  duckdb::ScalarFunction truncate({LogicalType::ANY, LogicalType::INTEGER},
                                  LogicalType::ANY, quotient_func);
  truncate.SetResolveTypesCallback(resolve_truncate);
  add_function(catalog, transaction, MARIADB_TRUNCATE, std::move(truncate));
