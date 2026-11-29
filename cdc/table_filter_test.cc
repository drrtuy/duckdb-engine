#include "table_filter.h"

#include <cstdio>
#include <functional>
#include <stdexcept>
#include <string>

using namespace myduck::cdc;

static unsigned checks= 0;

static void Need(bool ok, const std::string &name)
{
  ++checks;
  if (!ok) throw std::runtime_error("CDC table filter test failed: " + name);
}

static void Reject(const std::function<void()> &f, const std::string &name)
{
  try { f(); } catch (const std::runtime_error &) { Need(true, name); return; }
  Need(false, name);
}

int main()
{
  TableSelection selected("app.orders,app.customers,crm.*", 0);
  Need(selected.Matches({"app", "orders"}), "exact table");
  Need(selected.Matches({"app", "customers"}), "second table");
  Need(selected.Matches({"crm", "clients"}), "database wildcard");
  Need(!selected.Matches({"app", "audit_log"}), "excluded table");
  Need(!selected.Matches({"other", "orders"}), "excluded database");
  Need(!selected.Matches({"application", "orders"}), "database prefix is not a match");
  Need(!selected.Matches({"app", "orders_archive"}), "table prefix is not a match");
  Need(!selected.Matches({"App", "orders"}), "case-sensitive database");
  Need(!selected.Matches({"app", "Orders"}), "case-sensitive table");
  Need(selected.Canonical() == "table-filter-v1:0:app.customers,app.orders,crm.*", "canonical format");

  TableSelection reordered(" crm.* ,\tapp.orders,\napp.customers,app.orders\r ", 0);
  Need(reordered.Canonical() == selected.Canonical(), "order duplicates and surrounding whitespace");
  for (const auto &rules : {"app.orders,app.*,app.customers", "app.*,app.orders", "app.*,app.*"})
    Need(TableSelection(rules, 0).Canonical() == "table-filter-v1:0:app.*", "wildcard subsumes exact rules");
  Need(TableSelection("app.*,App.orders", 0).Canonical() == "table-filter-v1:0:App.orders,app.*",
       "different case-sensitive databases stay separate");

  for (unsigned mode : {1U, 2U})
  {
    TableSelection folded("App.Orders,APP.orders,CRM.*", mode);
    Need(folded.Matches({"APP", "ORDERS"}), "case-insensitive exact match");
    Need(folded.Matches({"CrM", "Clients"}), "case-insensitive wildcard");
    Need(!folded.Matches({"app", "orders2"}), "case folding does not enable prefix matching");
    Need(folded.Canonical() == "table-filter-v1:" + std::to_string(mode) + ":app.orders,crm.*",
         "canonical lower_case_table_names mode");
    Need(TableSelection("APP.*,app.orders", mode).Canonical() ==
         "table-filter-v1:" + std::to_string(mode) + ":app.*", "case-folded wildcard dominance");
  }
  Need(TableSelection("app.orders", 0).Canonical() != TableSelection("app.orders", 1).Canonical(),
       "case mode changes binding");
  Need(TableSelection("app.orders", 1).Canonical() != TableSelection("app.orders", 2).Canonical(),
       "source case modes are distinct bindings");
  Need(TableSelection("app.orders", 0).Canonical() != TableSelection("app.customers", 0).Canonical(),
       "table selection changes binding");

  TableSelection literals("app.order_items,9db.1table,app.$data", 0);
  Need(literals.Matches({"app", "order_items"}), "underscore is literal");
  Need(!literals.Matches({"app", "orderXitems"}), "underscore is not a LIKE wildcard");
  Need(literals.Matches({"9db", "1table"}), "numeric-leading identifier");
  Need(literals.Matches({"app", "$data"}), "dollar identifier");
  Need(TableSelection("app.*", 0).Matches({"app", "order-items"}), "wildcard accepts raw metadata name");
  Need(!selected.Matches({"app", "order-items"}), "unselected raw metadata name");
  Need(TableSelection("app.*", 1).Matches({"APP", "\xc3\xa9"}), "wildcard needs no Unicode table folding");
  Need(!selected.Matches({"app", "\xc3\xa9"}), "case-sensitive byte comparison");
  Need(!selected.Matches({"\xc3\xa9", "orders"}), "case-sensitive Unicode database mismatch");
  Need(TableSelection("app.*", 0).Matches({"app", "\xc3\xa9"}), "case-sensitive Unicode wildcard");
  Need(TableSelection("app.*", 0).Matches({"app", "*"}), "wildcard accepts raw star metadata");
  Reject([] { TableSelection("app.orders", 1).Matches({"app", "\xc3\xa9"}); },
         "unsupported Unicode folding fails closed");

  for (const auto &text : {"", " \t\r\n", "app", ".t", "app.", "a.b.c", "*.*", "*.t",
                           "app.ord*", "ap*.t", "app.%", "app.t,", ",app.t", "app.t,,crm.t",
                           "app .t", "app. t", "`app`.t", "app.`t`", "app.[t]", "app.\"t\"",
                           "app.t;DROP", "app.t--", "app.t#", "app/t.u", "app\\t.u", "app.\xc3\xa9", "app.*,app.bad?"})
    Reject([&] { TableSelection filter(text, 0); }, "invalid rule: " + std::string(text));
  Reject([] { TableSelection filter(std::string("app.t\0evil", 10), 0); }, "embedded NUL in configuration");
  Reject([] { TableSelection filter(std::string(65537, ' '), 0); }, "oversized configuration");
  const auto boundary= std::string(65531, ' ') + "app.t";
  Need(TableSelection(boundary, 0).Canonical() == "table-filter-v1:0:app.t", "64 KiB valid configuration");
  Reject([&] { TableSelection filter(boundary + ' ', 0); }, "valid configuration exceeds byte limit");
  Reject([] { TableSelection filter("app.orders", 3); }, "invalid lower_case_table_names");

  for (unsigned mode : {0U, 1U, 2U})
    for (const auto &db : {"mysql", "MYSQL", "information_schema", "performance_schema", "sys", "_duckdb_cdc"})
      Reject([&] { TableSelection filter(std::string(db) + ".*", mode); }, "reserved database");
  Need(TableSelection("mysql_app.t,_duckdb_cdc_backup.t", 0).Matches({"mysql_app", "t"}),
       "reserved database prefix is allowed");

  const std::string longest(64, 'a');
  Need(TableSelection(longest + "." + longest, 0).Matches({longest, longest}), "64-byte identifiers");
  Reject([&] { TableSelection filter(longest + "a.t", 0); }, "database identifier too long");
  Reject([&] { TableSelection filter("app." + longest + "a", 0); }, "table identifier too long");
  Reject([&] { selected.Matches({"", "orders"}); }, "empty database metadata");
  Reject([&] { selected.Matches({"app", ""}); }, "empty table metadata");
  Reject([&] { selected.Matches({"app", std::string("t\0x", 3)}); }, "embedded NUL in table metadata");
  Reject([&] { selected.Matches({std::string("a\0p", 3), "orders"}); }, "embedded NUL in database metadata");
  Reject([] { TableSelection("app.*", 2).Matches({"\xc3\xa9", "t"}); }, "unsupported Unicode database folding");

  std::printf("CDC table filter: %u checks passed\n", checks);
}
