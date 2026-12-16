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
std::string joined(const std::vector<std::string> &items) {
  std::string out;
  for (std::size_t i = 0; i < items.size(); ++i) { if (i) out += ','; out += items[i]; }
  return out;
}
TEST(GoFlag, CorpusMatchesRecordedGoFlagSet) {
  const auto parsed=ws::json::parse(ws::test::read_file(std::string(WS_PROTOCOL)+"/../goflag/goflag.json")); ASSERT_TRUE(parsed);
  int equal=0;
  for(const auto &row:parsed->array()) {
    ws::goflag::FlagSet f("goflag");
    f.Bool("b",false,"boolean flag");
    f.String("s","","string flag");
    f.Int("i",-7,"integer flag");
    f.Int64("i64",-9,"int64 flag");
    f.Uint("u",11,"unsigned flag");
    f.Duration("d",1500000000,"duration flag");
    f.Bool("verbose",true,"be `loud` verbose");
    f.String("name","x y","the `NAME` to use\nsecond line");
    f.Int("count",0,"count of things");
    f.Duration("timeout",0,"timeout `wait`");
    f.Uint("size",0,"size");
    f.Int64("zi64",0,"zero int64");
    f.StringList("list","list items");
    std::vector<std::string> argv; for(const auto &a:row.field("argv")->array()) argv.push_back(a.str());
    const bool ok=f.Parse(argv);
    const auto &want=*row.field("result");
    const std::string defaults=f.PrintDefaults();
    // The caller's usage output as commands_ops.cpp writes it: Go's default
    // Usage is the header plus PrintDefaults, after the error line when the
    // failure is not ErrHelp.
    const std::string usage=ok?"":(f.help()?defaults:f.error()+"\n"+defaults);
    std::string mismatch, got, expected;
    const auto expect_field=[&](const char *name, const std::string &actual, const std::string &wanted) {
      if (!mismatch.empty() || actual==wanted) return;
      mismatch=name; got=actual; expected=wanted;
    };
    expect_field("ok", ok?"true":"false", want.field("ok") && want.field("ok")->boolean()?"true":"false");
    expect_field("error", f.error(), field(want,"error"));
    const auto *want_args=want.field("args");
    if (want_args && want_args->is_array()) {
      const bool same_size=want_args->array().size()==f.args().size();
      if (!same_size) {
        mismatch="args"; got=std::to_string(f.args().size())+" items"; expected=std::to_string(want_args->array().size())+" items";
      } else {
        for (std::size_t i=0;i<f.args().size();++i) {
          if (f.args()[i]!=want_args->array()[i].str()) { mismatch="args["+std::to_string(i)+"]"; got=f.args()[i]; expected=want_args->array()[i].str(); break; }
        }
      }
    } else expect_field("args", joined(f.args()), "<recorded array missing>");
    expect_field("usage", usage, field(want,"usage"));
    expect_field("defaults", defaults, field(want,"defaults"));
    expect_field("b", f.StringValue("b"), field(want,"b"));
    expect_field("s", f.StringValue("s"), field(want,"s"));
    expect_field("i", f.StringValue("i"), field(want,"i"));
    expect_field("i64", f.StringValue("i64"), field(want,"i64"));
    expect_field("u", f.StringValue("u"), field(want,"u"));
    expect_field("d", f.StringValue("d"), field(want,"d"));
    expect_field("verbose", f.StringValue("verbose"), field(want,"verbose"));
    expect_field("name", f.StringValue("name"), field(want,"name"));
    expect_field("count", f.StringValue("count"), field(want,"count"));
    expect_field("timeout", f.StringValue("timeout"), field(want,"timeout"));
    expect_field("size", f.StringValue("size"), field(want,"size"));
    expect_field("zi64", f.StringValue("zi64"), field(want,"zi64"));
    expect_field("list", joined(f.StringListValue("list")), field(want,"list"));
    const std::string case_name=argv.empty()?"<empty>":argv[0];
    if (!mismatch.empty()) { ADD_FAILURE() << "first differing corpus case " << equal << ": " << case_name << " field=" << mismatch << " got=" << got << " want=" << expected; break; }
    ++equal;
  }
  EXPECT_EQ(equal,290);
}
} // namespace
