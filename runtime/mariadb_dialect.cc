#include "mariadb_dialect.h"
#include "duckdb_mariadb_json.h"
#include "duckdb/parser/expression/function_expression.hpp"
#include "duckdb/parser/parsed_expression_iterator.hpp"
#include "duckdb/parser/statement/select_statement.hpp"

#include "duckdb/main/client_config.hpp"
#include "duckdb/main/connection.hpp"
#include "duckdb/main/settings.hpp"
#include "duckdb/parser/peg/dialect_extension.hpp"
#include "duckdb/parser/peg/matcher_factory.hpp"
#include "duckdb/parser/peg/tokenizer/tokenizer.hpp"
#include "duckdb/parser/sql_statement.hpp"

namespace myduck
{

void add_mariadb_expression_grammar(duckdb::ParsedGrammar &grammar);
void add_mariadb_select_grammar(duckdb::ParsedGrammar &grammar);

namespace
{

thread_local const MariadbUserVariableLookup *user_variable_lookup= nullptr;

class MariadbTokenizer : public duckdb::Tokenizer
{
public:
  explicit MariadbTokenizer(const duckdb::PEGKeywordHelper &helper)
      : duckdb::Tokenizer(helper) {}

  bool TokenizeInput(duckdb::TokenizerBehavior &behavior) const override
  {
    auto result= duckdb::Tokenizer::TokenizeInput(behavior);
    auto &tokens= behavior.tokens;
    for (duckdb::idx_t i= 0; i < tokens.size(); i++)
    {
      if (tokens[i].type != duckdb::TokenType::NUMBER_LITERAL)
        continue;
      auto sign= tokens[i].text.find_first_of("+-");
      if (sign == std::string::npos)
        continue;
      auto start= tokens[i].offset;
      while (start > 0 &&
             (IsValidDollarTagCharacter(behavior.sql[start - 1]) ||
              behavior.sql[start - 1] == '$' || behavior.sql[start - 1] == '.'))
        start--;
      if (start == 0 || behavior.sql[start - 1] != '@')
        continue;
      auto token= tokens[i];
      tokens[i]= duckdb::MatcherToken(token.text.substr(0, sign), token.offset,
                                      duckdb::TokenType::IDENTIFIER);
      tokens.insert(tokens.begin() + i + 1, duckdb::MatcherToken(
          token.text.substr(sign, 1), token.offset + sign,
          duckdb::TokenType::OPERATOR));
      if (sign + 1 < token.text.size())
        tokens.insert(tokens.begin() + i + 2, duckdb::MatcherToken(
            token.text.substr(sign + 1), token.offset + sign + 1,
            duckdb::TokenType::NUMBER_LITERAL));
    }
    return result;
  }

protected:
  void PushOperatorToken(duckdb::TokenizerBehavior &behavior,
                         duckdb::idx_t start, duckdb::idx_t end) const override
  {
    for (auto pos= start; pos < end; pos++)
    {
      if (behavior.sql[pos] != '@')
        continue;
      if (pos + 1 < end && behavior.sql[pos + 1] == '@')
        throw duckdb::ParserException(duckdb::QueryLocation(pos),
                                      "MariaDB system variables are unsupported");
      if (start < pos)
        duckdb::Tokenizer::PushOperatorToken(behavior, start, pos);
      behavior.PushToken(pos, pos + 1, duckdb::TokenType::OPERATOR);
      start= pos + 1;
    }
    if (start < end)
      duckdb::Tokenizer::PushOperatorToken(behavior, start, end);
  }
};

class MariadbMatcherFactory : public duckdb::MatcherFactory
{
public:
  explicit MariadbMatcherFactory(duckdb::CreateMatcherFactoryInput &input)
      : duckdb::MatcherFactory(input.allocator, input.parsed_grammar, input.rules,
                               input.keyword_helper, {})
  {
    AddPackratMemoizedRule("Identifier");
    for (auto &entry : input.terminal_rules)
      AddRuleOverride(entry.first.c_str(), std::move(entry.second));
    auto &root= CreateRootMatcher("Program");
    duckdb::ComputeFirstSets(root, input.keyword_helper.GetLiteralTable());
    input.allocator.InitializeListChains();
  }
};

class MariadbDialect : public duckdb::DialectExtension
{
public:
  MariadbDialect() : duckdb::DialectExtension("mariadb") {}

  void ApplyGrammarChanges(duckdb::GrammarChangesInput &input) override
  {
    add_mariadb_expression_grammar(input.parsed_grammar);
    add_mariadb_select_grammar(input.parsed_grammar);
  }

  duckdb::unique_ptr<duckdb::Tokenizer> CreateTokenizer(
      duckdb::CreateTokenizerInput &input) override
  {
    return duckdb::make_uniq<MariadbTokenizer>(input.keyword_helper);
  }

  duckdb::unique_ptr<duckdb::MatcherFactory> CreateMatcherFactory(
      duckdb::CreateMatcherFactoryInput &input) override
  {
    return duckdb::make_uniq<MariadbMatcherFactory>(input);
  }
};

class MariadbDialectScope
{
public:
  MariadbDialectScope(duckdb::Connection &connection,
                       const MariadbUserVariableLookup &lookup)
      : context(*connection.context), previous_lookup(user_variable_lookup)
  {
    auto &config= duckdb::ClientConfig::GetConfig(context);
    if (config.current_dialect || config.connected_grammar)
      throw duckdb::InvalidInputException(
          "MariaDB dialect parsing requires the base DuckDB dialect");
    duckdb::CurrentDialectSetting::SetLocal(context, duckdb::Value("mariadb"));
    user_variable_lookup= &lookup;
  }

  ~MariadbDialectScope()
  {
    user_variable_lookup= previous_lookup;
    duckdb::CurrentDialectSetting::ResetLocal(context);
  }

  MariadbDialectScope(const MariadbDialectScope &)= delete;
  MariadbDialectScope &operator=(const MariadbDialectScope &)= delete;

private:
  duckdb::ClientContext &context;
  const MariadbUserVariableLookup *previous_lookup;
};

}

duckdb::Value resolve_mariadb_user_variable(const std::string &name)
{
  if (!user_variable_lookup || !*user_variable_lookup)
    throw duckdb::InvalidInputException(
        "MariaDB user variables require an explicit lookup");
  return (*user_variable_lookup)(name);
}

void register_mariadb_dialect(duckdb::DBConfig &config)
{
  duckdb::DialectExtension::Register(
      config, duckdb::make_uniq<MariadbDialect>());
}

static void use_mariadb_functions(
    duckdb::unique_ptr<duckdb::ParsedExpression> &expression)
{
  if (expression->GetExpressionClass() == duckdb::ExpressionClass::FUNCTION)
  {
    auto &function= expression->Cast<duckdb::FunctionExpression>();
    if (duckdb::StringUtil::CIEquals(
            function.FunctionName().GetIdentifierName(), "json_extract") &&
        function.GetArguments().size() == 2)
      function.SetFunctionName(MARIADB_JSON_EXTRACT);
  }
  duckdb::ParsedExpressionIterator::EnumerateChildren(
      *expression, [](duckdb::unique_ptr<duckdb::ParsedExpression> &child) {
        use_mariadb_functions(child);
      });
}

duckdb::unique_ptr<duckdb::SQLStatement>
parse_mariadb_statement(duckdb::Connection &connection, const std::string &query)
{
  return parse_mariadb_statement(connection, query, MariadbUserVariableLookup{});
}

duckdb::unique_ptr<duckdb::SQLStatement>
parse_mariadb_statement(duckdb::Connection &connection, const std::string &query,
                        const MariadbUserVariableLookup &lookup)
{
  MariadbDialectScope scope(connection, lookup);
  auto statements= connection.ExtractStatements(query);
  if (statements.size() != 1 ||
      statements[0]->type != duckdb::StatementType::SELECT_STATEMENT)
    throw duckdb::InvalidInputException(
        "MariaDB dialect parsing requires exactly one SELECT statement");
  duckdb::ParsedExpressionIterator::EnumerateQueryNodeChildren(
      *statements[0]->Cast<duckdb::SelectStatement>().node,
      [](duckdb::unique_ptr<duckdb::ParsedExpression> &child) {
        use_mariadb_functions(child);
      });
  return std::move(statements[0]);
}

}
