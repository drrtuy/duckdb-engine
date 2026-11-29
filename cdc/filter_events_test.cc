#include "events.h"

#include <functional>
#include <stdexcept>
#include <string>

using namespace myduck::cdc;

static void Need(bool ok)
{
  if (!ok) throw std::runtime_error("CDC filter event test failed");
}

static void Reject(const std::function<void()> &f)
{
  try { f(); } catch (const std::runtime_error &) { return; }
  throw std::runtime_error("CDC filter event test expected rejection");
}

static void Put(std::string &bytes, size_t offset, uint64_t value, unsigned length)
{
  for (unsigned i= 0; i < length; ++i) bytes[offset + i]= (value >> (8 * i)) & 255;
}

static uint32_t Oracle(const std::string &bytes)
{
  uint32_t crc= 0xffffffff;
  for (unsigned char byte : bytes)
  {
    crc^= byte;
    for (unsigned i= 0; i < 8; ++i)
      crc= (crc >> 1) ^ ((crc & 1) ? 0xedb88320 : 0);
  }
  return ~crc;
}

static std::string Seal(std::string event)
{
  auto input= event.substr(0, event.size() - 4);
  if (static_cast<unsigned char>(event[4]) == 15) input[17]&= ~1;
  Put(event, event.size() - 4, Oracle(input), 4);
  return event;
}

static std::string Event(unsigned type, const std::string &body, bool crc= true)
{
  std::string event(19, 0);
  event[4]= type;
  Put(event, 5, 17, 4);
  Put(event, 13, 123456, 4);
  event+= body;
  if (crc) event.append(4, 0);
  Put(event, 9, event.size(), 4);
  return crc ? Seal(event) : event;
}

static std::string Format(unsigned alg= 1, const std::string &version= "11.4.5-MariaDB")
{
  std::string body(57 + 164, 0);
  Put(body, 0, 4, 2);
  body.replace(2, version.size(), version);
  body[56]= 19;
  body[57 + 1]= 13;
  body[57 + 18]= 8;
  for (unsigned type : {23, 24, 25, 30, 31, 32})
    body[57 + type - 1]= type < 30 ? 8 : 10;
  body+= char(alg);
  return Event(15, body);
}

static std::string Map(uint64_t id, const std::string &db, const std::string &table,
                       bool crc= true, unsigned columns= 1)
{
  std::string body(8, 0);
  Put(body, 0, id, 6);
  body+= char(db.size());
  body+= db;
  body+= '\0';
  body+= char(table.size());
  body+= table;
  body+= '\0';
  body+= char(columns);
  body.append(columns, char(3));
  body+= char(0);
  body.append((columns + 7) / 8, char(0));
  return Event(19, body, crc);
}

static std::string Row(uint64_t id, bool last, unsigned type= 23, bool crc= true)
{
  std::string body(type < 30 ? 8 : 10, 0);
  Put(body, 0, id, 6);
  body[6]= last;
  if (type >= 30) body[8]= 2;
  body+= char(1);
  body+= char(1);
  if (type == 24 || type == 31) body+= char(1);
  body.append(5, 0);
  if (type == 24 || type == 31) body.append(5, 0);
  return Event(type, body, crc);
}

static std::string Query(const std::string &sql, const std::string &db= "other", bool crc= true)
{
  std::string body(13, 0);
  body[8]= db.size();
  body+= db;
  body+= '\0';
  body+= sql;
  return Event(2, body, crc);
}

int main()
{
  Need(Oracle("123456789") == 0xcbf43926);
  TableSelection selection("db.t,second.*", 0);
  auto decode= [&](const std::string &payload) { return DecodeEffects(payload, "", &selection); };
  auto format= Format();
  auto selected= Map(1, "db", "t");
  auto excluded= Map(2, "db", "other");
  auto other= Map(0x123456789abc, "second", "t");
  auto first= Row(1, false);
  auto last= Row(2, true, 32);
  auto original= format + Query("BEGIN") + selected + excluded + first + last + Event(16, std::string(8, 0));
  auto saved= original;
  auto effects= decode(original);
  Need(original == saved && effects.format == format && effects.transaction_end);
  Need(effects.tables.size() == 1 && effects.tables[0].database == "db" && effects.tables[0].table == "t");
  auto patched= first;
  patched[25]|= 1;
  patched= Seal(patched);
  Need(effects.statements == std::vector<std::string>{selected + patched});
  auto projected= Events(effects.statements[0]);
  Need(EventLength(projected.back().data() + projected.back().size() - 4) ==
       Oracle(projected.back().substr(0, projected.back().size() - 4)));
  Need(projected.back().substr(0, 25) == first.substr(0, 25));
  auto mixed= decode(format + selected + excluded + other + first + Row(2, false, 24) +
                    Row(0x123456789abc, true, 31));
  Need(mixed.statements == std::vector<std::string>{selected + other + first + Row(0x123456789abc, true, 31)});
  Need(mixed.tables.size() == 2 && mixed.tables[1].database == "second");
  for (unsigned type : {23, 24, 25, 30, 31, 32})
    Need(decode(format + selected + Row(1, true, type)).statements ==
         std::vector<std::string>{selected + Row(1, true, type)});
  auto empty= decode(format + excluded + Row(2, true) + Event(16, std::string(8, 0)));
  Need(empty.format == format && empty.statements.empty() && empty.tables.empty() && empty.transaction_end);
  Need(decode(format + excluded + Row(2, true) + selected + Row(1, true)).statements.size() == 1);
  auto reused= Map(1, "second", "new_table");
  auto reuse= decode(format + selected + Row(1, true) + reused + Row(1, true));
  Need(reuse.statements.size() == 2 && reuse.tables.size() == 2 && reuse.tables[1].table == "new_table");
  Need(decode(format + selected + excluded + Row(2, true)).tables.empty());
  auto rollback= decode(format + selected + Row(1, true) + Query("ROLLBACK"));
  Need(rollback.rollback && rollback.transaction_end && rollback.tables.empty() && rollback.statements.empty());
  Need(decode(format + Query("BEGIN") + Query("COMMIT")).transaction_end);
  Need(decode(format + selected + selected + Row(1, true)).statements.size() == 1);
  Need(decode(format + excluded + Row(2, true) + Map(2, "db", "t") + Row(2, true)).tables.size() == 1);
  Need(decode(format + selected + first + Map(3, "second", "unused") + excluded + last).statements ==
       std::vector<std::string>{selected + patched});
  std::string gtid(19, 0);
  gtid[0]= 1;
  gtid[12]= 4;
  Need(decode(format + Event(162, gtid) + Query("BEGIN") + selected + Row(1, true) +
              Query("COMMIT")).transaction_end);
  gtid[12]= 6;
  Reject([&] { decode(format + Event(162, gtid)); });
  gtid.append(2, 0);
  Reject([&] { decode(format + Event(162, gtid)); });
  Reject([&] { decode(format + Query("BEGIN")); });
  Reject([&] { decode(format + Event(162, gtid) + selected + Row(1, true)); });
  gtid[12]= 0x40;
  Reject([&] { decode(format + Event(162, gtid)); });
  gtid[12]= 0x80;
  Reject([&] { decode(format + Event(162, gtid)); });
  gtid[12]= 0x20;
  Reject([&] { decode(format + Event(162, gtid)); });
  Need(decode(format + Event(160, "INSERT INTO db.t VALUES (0)") + selected + Row(1, true)).tables.size() == 1);
  for (const auto &sql : {"CREATE TABLE t (i INT)", "DROP TABLE t", "ALTER TABLE t ADD i INT",
                          "RENAME TABLE t TO u", "TRUNCATE TABLE t", "INSERT INTO t VALUES (1)",
                          "XA START 'x'"})
  {
    Reject([&] { decode(format + Query(sql)); });
    Reject([&] { decode(format + excluded + Row(2, true) + Query(sql)); });
  }
  Reject([&] { DecodeEffects(format, "db", &selection); });
  Reject([&] { decode(selected + Row(1, true)); });
  Reject([&] { decode(format + format); });
  Reject([&] { decode(format + Row(1, true)); });
  Reject([&] { decode(format + selected + Row(2, true)); });
  Reject([&] { decode(format + selected + Row(1, true) + Row(1, true)); });
  Reject([&] { decode(format + excluded + Row(2, true) + Row(2, true)); });
  Reject([&] { decode(format + selected + reused + Row(1, true)); });
  Reject([&] { decode(format + selected + Map(1, "db", "t", true).substr(0, 30)); });
  Reject([&] { decode(format + selected); });
  Reject([&] { decode(format + excluded + Row(2, false)); });
  Reject([&] { decode(format + excluded + Query("COMMIT")); });
  Reject([&] { decode(format + selected + Row(1, false) + Query("BEGIN") + Row(1, true)); });
  Reject([&] { decode(format + Query("COMMIT") + selected + Row(1, true)); });
  Reject([&] { decode(format + Event(38, "")); });
  Reject([&] { decode(format + Event(162, std::string(12, 0) + char(0x40))); });
  Reject([&] { decode(format + Map(0xffffffffffff, "db", "other") + Row(0xffffffffffff, true)); });
  auto bad= excluded;
  bad[20]^= 1;
  Reject([&] { decode(format + bad + Row(2, true)); });
  bad= Row(2, true);
  bad[bad.size() - 1]^= 1;
  Reject([&] { decode(format + excluded + bad); });
  bad= excluded;
  bad[30]= 'x';
  bad= Seal(bad);
  Reject([&] { decode(format + bad + Row(2, true)); });
  bad= excluded.substr(0, excluded.size() - 6);
  bad.append(4, 0);
  Put(bad, 9, bad.size(), 4);
  bad= Seal(bad);
  Reject([&] { decode(format + bad + Row(2, true)); });
  bad= Row(2, true, 30);
  bad[27]= 1;
  bad= Seal(bad);
  Reject([&] { decode(format + excluded + bad); });
  bad= Event(23, std::string(8, 0));
  Put(bad, 19, 2, 6);
  bad[25]= 1;
  bad= Seal(bad);
  Reject([&] { decode(format + excluded + bad); });
  for (size_t offset : {size_t(19), size_t(75), size_t(76 + 18), size_t(76 + 22)})
  {
    bad= format;
    bad[offset]= 7;
    bad= Seal(bad);
    Reject([&] { decode(bad + excluded + Row(2, true)); });
  }
  bad= format;
  bad[76 + 29]= 7;
  bad= Seal(bad);
  Reject([&] { decode(bad + excluded + Row(2, true, 30)); });
  auto maria_format= format;
  maria_format[76 + 31]= 30;
  maria_format= Seal(maria_format);
  Need(decode(maria_format + selected + Row(1, true, 23)).statements.size() == 1);
  Reject([&] { decode(maria_format + excluded + Row(2, true, 32)); });
  auto two_columns= Map(1, "db", "t", true, 2);
  auto partial= Row(1, true);
  partial[27]= 2;
  partial= Seal(partial);
  Reject([&] { decode(format + two_columns + partial); });
  auto partial_update= Row(1, true, 24);
  partial_update[27]= 2;
  partial_update[28]= 3;
  partial_update= Seal(partial_update);
  Reject([&] { decode(format + two_columns + partial_update); });
  std::string full_body(8, 0);
  Put(full_body, 0, 1, 6);
  full_body[6]= 1;
  full_body+= char(2);
  full_body+= char(3);
  full_body.append(9, 0);
  Need(decode(format + two_columns + Event(23, full_body)).statements.size() == 1);
  for (size_t offset : {size_t(27), excluded.size() - 8, excluded.size() - 6})
  {
    bad= excluded;
    bad[offset]= char(255);
    bad= Seal(bad);
    Reject([&] { decode(format + bad + Row(2, true)); });
  }
  bad= Row(2, true);
  bad[27]= 2;
  bad= Seal(bad);
  Reject([&] { decode(format + excluded + bad); });
  bad= Row(2, true);
  bad[28]= 0;
  bad= Seal(bad);
  Reject([&] { decode(format + excluded + bad); });
  bad= excluded;
  bad[bad.size() - 7]= 4;
  bad= Seal(bad);
  Reject([&] { decode(format + excluded + bad + Row(2, true)); });
  bad= format;
  bad[30]^= 1;
  Reject([&] { decode(bad); });
  Reject([&] { decode(Format(2)); });
  auto in_use= format;
  in_use[17]|= 1;
  Need(decode(in_use).format == in_use);
  auto off= Format(0);
  Need(decode(off + Map(1, "db", "t", false) + Row(1, true, 30, false)).statements.size() == 1);
  auto unchecked= Row(1, false, 23, false);
  auto unchecked_last= unchecked;
  unchecked_last[25]|= 1;
  Need(decode(off + Map(1, "db", "t", false) + unchecked + Map(2, "db", "other", false) +
              Row(2, true, 23, false)).statements ==
       std::vector<std::string>{Map(1, "db", "t", false) + unchecked_last});
  TableSelection folded("db.t", 1);
  auto folded_effects= DecodeEffects(format + Map(1, "DB", "T") + Row(1, true), "", &folded);
  Need(folded_effects.tables.size() == 1 && folded_effects.tables[0].database == "DB" &&
       folded_effects.tables[0].table == "T");
  bad= off;
  bad.back()^= 1;
  Reject([&] { decode(bad); });
  std::string ddl_gtid(19, 0);
  ddl_gtid[0]= 1;
  ddl_gtid[12]= 0x21;
  const std::string create= "CREATE TABLE second.created (id INT PRIMARY KEY) ENGINE=InnoDB";
  auto ddl= decode(format + Event(162, ddl_gtid) + Query(create, "excluded"));
  Need(ddl.transaction_end && !ddl.rollback && ddl.statements.empty() && ddl.tables.empty());
  Need(ddl.ddl.database == "excluded" && ddl.ddl.query == create);
  ddl= decode(format + Event(162, ddl_gtid) + Query("DROP TABLE second.t /* generated by server */", ""));
  Need(ddl.transaction_end && ddl.ddl.database.empty() && ddl.ddl.query == "DROP TABLE second.t ");
  for (const auto &control : {"BEGIN", "COMMIT", "ROLLBACK"})
    Reject([&] { decode(format + Event(162, ddl_gtid) + Query(control)); });
  Reject([&] { decode(format + Event(162, ddl_gtid) + Event(16, std::string(8, 0))); });
  Reject([&] { decode(format + Event(162, ddl_gtid) + selected + Row(1, true)); });
  Reject([&] { decode(format + Event(162, ddl_gtid) + Query(create) + Query(create)); });
  ddl_gtid[12]= 0x20;
  Reject([&] { decode(format + Event(162, ddl_gtid) + Query(create)); });
  ddl_gtid[12]= 1;
  Reject([&] { decode(format + Event(162, ddl_gtid) + Query(create)); });
}
