// SPDX-License-Identifier: GPL-2.0-or-later
#include "core/goflag.hpp"
#include "core/json_go.hpp"
#include "support.hpp"
#include <filesystem>
#include <fstream>

#ifndef WS_PROTOCOL
#error WS_PROTOCOL is required
#endif
namespace {
std::string field(const ws::json::Value &v, const char *key) { auto x=v.field(key); return x && x->kind()==ws::json::Value::Kind::String ? x->str() : ""; }
TEST(GoFlag, CorpusMatchesRecordedGoFlagSet) {
  const auto parsed=ws::json::parse(ws::test::read_file(std::string(WS_PROTOCOL)+"/../goflag/goflag.json")); ASSERT_TRUE(parsed);
  int equal=0;
  for(const auto &row:parsed->array()) {
    ws::goflag::FlagSet f("goflag"); f.Bool("b",false,"boolean flag"); f.String("s","","string flag"); f.Int("i",-7,"integer flag"); f.Int64("i64",-9,"int64 flag"); f.Uint("u",11,"unsigned flag"); f.Duration("d",1500000000,"duration flag");
    std::vector<std::string> argv; for(const auto &a:row.field("argv")->array()) argv.push_back(a.str()); const bool ok=f.Parse(argv); const auto &want=*row.field("result");
    const std::string case_name=argv.empty()?"<empty>":argv[0];
    const bool matches=ok==want.field("ok")->boolean() && f.error()==field(want,"error") && f.BoolValue("b")==want.field("b")->boolean() && f.StringValue("s")==field(want,"s") && f.StringValue("i")==field(want,"i") && f.StringValue("i64")==field(want,"i64") && f.StringValue("u")==field(want,"u") && f.StringValue("d")==field(want,"d") && f.PrintDefaults()=="Usage of goflag:\n  -b\n    \tboolean flag\n  -d\n    \tduration flag (default 1.5s)\n  -i\n    \tinteger flag (default -7)\n  -i64 int\n    \tint64 flag (default -9)\n  -s\n    \tstring flag\n  -u\n    \tunsigned flag (default 11)\n";
    if (!matches) { ADD_FAILURE() << "first differing corpus case " << equal << ": " << case_name << " got error=" << f.error() << " d=" << f.StringValue("d"); break; }
    ++equal;
  }
  EXPECT_EQ(equal,220);
}
} // namespace
