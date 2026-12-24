  /* Null if DuckDB counts in another way: Jan 31 to Feb 28 is a month there */
  static ParsedPtr difference_of_times(ParsedExpression &expression)
  {
    auto &arguments=
        expression.Cast<FunctionExpression>().GetArgumentsMutable();
    if (arguments.size() != 3)
      return nullptr;
    const auto unit= arguments[0].GetExpression().GetName();
    for (const char *known :
         {"microsecond", "second", "minute", "hour", "day", "week"})
    {
      if (unit != Identifier(known))
        continue;
      duckdb::vector<ParsedPtr> children;
      children.push_back(duckdb::ConstantExpression::String(known));
      for (size_t i= 1; i < 3; i++)
        children.push_back(duckdb::make_uniq<duckdb::CastExpression>(
            duckdb::LogicalType::TIMESTAMP,
            std::move(arguments[i].GetExpressionMutable())));
      return duckdb::make_uniq<FunctionExpression>(Identifier("datesub"),
                                                   std::move(children));
    }
    return nullptr;
  }

  static bool is_row(const ParsedExpression &expression)
  {
    return is_function(expression, {"row"}) &&
           expression.Cast<FunctionExpression>().GetArguments().size() > 1;
  }

  static const ParsedExpression &row_part(const ParsedExpression &row,
                                          size_t position)
  {
    return row.Cast<FunctionExpression>().GetArguments()[position]
        .GetExpression();
  }

  /* A column or a constant can be written again without a new meaning */
  static bool is_plain(const ParsedExpression &expression)
  {
    return expression.GetExpressionClass() == ExpressionClass::COLUMN_REF ||
           expression.GetExpressionClass() == ExpressionClass::CONSTANT;
  }

  static ParsedPtr compare_parts(duckdb::ExpressionType type,
                                 const ParsedExpression &left,
                                 const ParsedExpression &right)
  {
    return duckdb::make_uniq<duckdb::ComparisonExpression>(
        type, left.Copy(), right.Copy());
  }

  static ParsedPtr join_parts(duckdb::ExpressionType type,
                              duckdb::vector<ParsedPtr> parts)
  {
    ParsedPtr result= std::move(parts[0]);
    for (size_t i= 1; i < parts.size(); i++)
      result= duckdb::make_uniq<duckdb::ConjunctionExpression>(
          type, std::move(result), std::move(parts[i]));
    return result;
  }

  /*
    (a, b) = (x, y) is a = x AND b = y, with the same result for NULL. DuckDB
    compares rows as a whole, with another result for NULL. The same holds for
    <>, IN, NOT IN and the order of rows, which MariaDB takes by the first
    column that differs. The parts are written more than once, so only columns
    and constants may stand in them.
  */
  static ParsedPtr split_rows(ParsedExpression &expression)
  {
    using duckdb::ExpressionType;
    if (expression.GetExpressionClass() == ExpressionClass::COMPARISON)
    {
      auto &comparison= expression.Cast<duckdb::ComparisonExpression>();
      const auto type= expression.GetExpressionType();
      if (!is_row(comparison.Left()) || !is_row(comparison.Right()))
        return nullptr;
      const size_t size=
          comparison.Left().Cast<FunctionExpression>().GetArguments().size();
      if (size != comparison.Right().Cast<FunctionExpression>()
                      .GetArguments().size())
        return nullptr;
      duckdb::vector<ParsedPtr> parts;
      if (type == ExpressionType::COMPARE_EQUAL ||
          type == ExpressionType::COMPARE_NOTEQUAL)
      {
        for (size_t i= 0; i < size; i++)
          parts.push_back(compare_parts(type, row_part(comparison.Left(), i),
                                        row_part(comparison.Right(), i)));
        return join_parts(type == ExpressionType::COMPARE_EQUAL
                              ? ExpressionType::CONJUNCTION_AND
                              : ExpressionType::CONJUNCTION_OR,
                          std::move(parts));
      }
      const bool less= type == ExpressionType::COMPARE_LESSTHAN ||
                       type == ExpressionType::COMPARE_LESSTHANOREQUALTO;
      if (!less && type != ExpressionType::COMPARE_GREATERTHAN &&
          type != ExpressionType::COMPARE_GREATERTHANOREQUALTO)
        return nullptr;
      for (size_t i= 0; i < size; i++)
        if (!is_plain(row_part(comparison.Left(), i)) ||
            !is_plain(row_part(comparison.Right(), i)))
          return nullptr;
      const auto strict= less ? ExpressionType::COMPARE_LESSTHAN
                              : ExpressionType::COMPARE_GREATERTHAN;
      ParsedPtr result= compare_parts(type, row_part(comparison.Left(), size - 1),
                                      row_part(comparison.Right(), size - 1));
      for (size_t i= size - 1; i-- > 0;)
      {
        duckdb::vector<ParsedPtr> same;
        same.push_back(compare_parts(ExpressionType::COMPARE_EQUAL,
                                     row_part(comparison.Left(), i),
                                     row_part(comparison.Right(), i)));
        same.push_back(std::move(result));
        duckdb::vector<ParsedPtr> either;
        either.push_back(compare_parts(strict, row_part(comparison.Left(), i),
                                       row_part(comparison.Right(), i)));
        either.push_back(
            join_parts(ExpressionType::CONJUNCTION_AND, std::move(same)));
        result= join_parts(ExpressionType::CONJUNCTION_OR, std::move(either));
      }
      return result;
    }
    if (expression.GetExpressionType() != ExpressionType::COMPARE_IN &&
        expression.GetExpressionType() != ExpressionType::COMPARE_NOT_IN)
      return nullptr;
    if (expression.GetExpressionClass() != ExpressionClass::OPERATOR)
      return nullptr;
    const bool negated=
        expression.GetExpressionType() == ExpressionType::COMPARE_NOT_IN;
    auto &children= expression.Cast<duckdb::OperatorExpression>().GetChildren();
    if (children.size() < 2 || !is_row(*children[0]))
      return nullptr;
    const auto &left= *children[0];
    const size_t size= left.Cast<FunctionExpression>().GetArguments().size();
    for (size_t i= 0; i < size; i++)
      if (!is_plain(row_part(left, i)))
        return nullptr;
    for (size_t k= 1; k < children.size(); k++)
      if (!is_row(*children[k]) ||
          children[k]->Cast<FunctionExpression>().GetArguments().size() !=
              size)
        return nullptr;
    /* MariaDB compares a column with all of them as one type */
    for (size_t i= 0; children.size() > 2 && i < size; i++)
    {
      auto kind= [&](size_t k) {
        const auto &part= row_part(*children[k], i);
        return part.GetExpressionClass() != ExpressionClass::CONSTANT ? 'x'
               : part.ToString()[0] == '\''                          ? 't'
                                                                     : 'n';
      };
      for (size_t k= 1; k < children.size(); k++)
        if (kind(k) == 'x' || kind(k) != kind(1))
          return nullptr;
    }
    duckdb::vector<ParsedPtr> alternatives;
    for (size_t k= 1; k < children.size(); k++)
    {
      duckdb::vector<ParsedPtr> parts;
      for (size_t i= 0; i < size; i++)
        parts.push_back(compare_parts(
            negated ? ExpressionType::COMPARE_NOTEQUAL
                    : ExpressionType::COMPARE_EQUAL,
            row_part(left, i), row_part(*children[k], i)));
      alternatives.push_back(join_parts(
          negated ? ExpressionType::CONJUNCTION_OR
                  : ExpressionType::CONJUNCTION_AND,
          std::move(parts)));
    }
    return join_parts(negated ? ExpressionType::CONJUNCTION_AND
                              : ExpressionType::CONJUNCTION_OR,
                      std::move(alternatives));
  }

  /* a <=> b is IS NOT DISTINCT FROM, which DuckDB reads as <=> of arrays */
  static ParsedPtr null_safe_equal(ParsedExpression &expression)
  {
    auto &arguments=
        expression.Cast<FunctionExpression>().GetArgumentsMutable();
    if (arguments.size() != 2)
      return nullptr;
    return duckdb::make_uniq<duckdb::ComparisonExpression>(
        duckdb::ExpressionType::COMPARE_NOT_DISTINCT_FROM,
        std::move(arguments[0].GetExpressionMutable()),
        std::move(arguments[1].GetExpressionMutable()));
  }

  /* With PIPES_AS_CONCAT, a || b is CONCAT(a, b), else it is OR */
  static ParsedPtr concatenation(ParsedExpression &expression)
  {
    auto &arguments=
        expression.Cast<FunctionExpression>().GetArgumentsMutable();
    if (arguments.size() != 2)
      return nullptr;
    duckdb::vector<ParsedPtr> parts;
    parts.push_back(std::move(arguments[0].GetExpressionMutable()));
    parts.push_back(std::move(arguments[1].GetExpressionMutable()));
    return duckdb::make_uniq<FunctionExpression>(Identifier("concat"),
                                                 std::move(parts));
  }

    else if (is_function(*expression, {"+", "-", "date_add", "date_sub",
                                       "adddate", "subdate"}))
      add_to_local_time(*expression);
    else if (is_function(*expression, {"truncate"}) &&
             !has_quotient(*expression))
      expression->Cast<FunctionExpression>().SetFunctionName(MARIADB_TRUNCATE);
    else if (is_function(*expression, {"timestampdiff"}))
      replacement= difference_of_times(*expression);
  /* INTERVAL and not TO_DAYS(date) */
  static bool is_interval_of_number(const ParsedExpression &expression)
  {
    if (!is_function(expression,
                     {"to_years", "to_quarters", "to_months", "to_weeks",
                      "to_days", "to_hours", "to_minutes", "to_seconds",
                      "to_milliseconds", "to_microseconds"}))
      return false;
    const auto &arguments=
        expression.Cast<FunctionExpression>().GetArguments();
    if (arguments.size() != 1)
      return false;
    const auto &amount= arguments[0].GetExpression();
    if (amount.GetExpressionClass() == ExpressionClass::CAST)
    {
      const std::string type=
          amount.Cast<duckdb::CastExpression>().TargetType().ToString();
      return type == "INTEGER" || type == "BIGINT" || type == "DOUBLE";
    }
    return amount.GetExpressionClass() == ExpressionClass::CONSTANT &&
           amount.ToString().find('\'') == std::string::npos;
  }

  /*
    A TIMESTAMP and an INTERVAL is a local time in MariaDB, which does not care
    whether the clocks were changed between them, nor whether there is such a
    time at all.
  */
  static void add_to_local_time(ParsedExpression &sum)
  {
    auto &arguments= sum.Cast<FunctionExpression>().GetArgumentsMutable();
    if (arguments.size() != 2)
      return;
    for (size_t i= 0; i < 2; i++)
      if (is_interval_of_number(arguments[1 - i].GetExpression()))
      {
        auto &time= arguments[i].GetExpressionMutable();
        duckdb::vector<ParsedPtr> children;
        children.push_back(std::move(time));
        time= duckdb::make_uniq<FunctionExpression>(
            Identifier(MARIADB_LOCAL_TIME), std::move(children));
        return;
      }
  }

