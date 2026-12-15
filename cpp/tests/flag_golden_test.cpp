// SPDX-License-Identifier: GPL-2.0-or-later
// Go values were recorded directly by tests/protocol/record_goflag.py.
#include "core/json_go.hpp"
#include "support.hpp"
#include <fcntl.h>
#include <sys/wait.h>
#include <unistd.h>
#include <filesystem>
#include <fstream>

#ifndef WS_CONTROL
#error WS_CONTROL is required
#endif
#ifndef WS_PROTOCOL
#error WS_PROTOCOL is required
#endif
namespace {
struct Result { int code; std::string out, err; };
std::string read(std::string const& path) { return ws::test::read_file(path); }
std::string fold(std::string text, std::string const& root) {
  constexpr std::string_view go_root="/home/marcusmae/scratch/wst/goflag-record";
  for (auto at=text.find(go_root); at!=std::string::npos; at=text.find(go_root,at+root.size())) text.replace(at,go_root.size(),root);
  for (auto key : {std::string("workspaced: request "),std::string("request=\""),std::string("request=")}) {
    for (auto at=text.find(key); at!=std::string::npos; at=text.find(key,at+key.size())) {
      auto begin=at+key.size(), end=key=="workspaced: request "?text.find(' ',begin):key=="request=\""?text.find('"',begin):text.find(' ',begin);
      if(end!=std::string::npos) text.replace(begin,end-begin,"<request>");
      if (key == "workspaced: request ") {
        const auto explain = text.find("workspaced explain ", at);
        if (explain != std::string::npos) {
          const auto id = explain + std::string("workspaced explain ").size();
          const auto id_end = text.find(')', id);
          if (id_end != std::string::npos) text.replace(id, id_end - id, "<request>");
        }
      }
    }
  }
  for (auto key : {std::string("time="),std::string("invocation="),std::string("pid=")}) for(auto at=text.find(key);at!=std::string::npos;at=text.find(key,at+key.size())) {auto b=at+key.size(),e=text.find(' ',b);if(e!=std::string::npos) text.replace(b,e-b,key=="time="?"<time>":key=="invocation="?"<invocation>":"<pid>");}
  for (auto key : {std::string("\"time\":\""),std::string("\"invocation\":\""),std::string("\"pid\":")}) for(auto at=text.find(key);at!=std::string::npos;at=text.find(key,at+key.size())) {auto b=at+key.size(),e=key=="\"pid\":"?text.find_first_not_of("0123456789",b):text.find('"',b);if(e!=std::string::npos) text.replace(b,e-b,key=="\"time\":\""?"<time>":key=="\"invocation\":\""?"<invocation>":"<pid>");}
  return text;
}
Result run(std::vector<std::string> const& args, std::string const& config, std::string const& root) {
  auto out=root+"/stdout",err=root+"/stderr"; int of=open(out.c_str(),O_CREAT|O_TRUNC|O_WRONLY,0600),ef=open(err.c_str(),O_CREAT|O_TRUNC|O_WRONLY,0600); auto pid=fork();
  if(pid==0){dup2(of,1);dup2(ef,2);clearenv();setenv("PATH","/usr/bin:/bin",1);setenv("BUILD_SNAPSHOTTER_CONFIG",config.c_str(),1);setenv("BUILD_SNAPSHOTTER_REQUEST","0123456789ab",1);std::vector<char*> argv{const_cast<char*>(WS_CONTROL),const_cast<char*>("--request")};for(auto const& a:args)argv.push_back(const_cast<char*>(a.c_str()));argv.push_back(nullptr);execv(WS_CONTROL,argv.data());_exit(127);} close(of);close(ef);int status;waitpid(pid,&status,0);return {WEXITSTATUS(status),read(out),read(err)};
}
std::string field(ws::json::Value const& object, char const* key) { auto value=object.field(key); return value && value->kind()==ws::json::Value::Kind::String ? value->str() : ""; }
TEST(FlagGolden, RequestChildMatchesGoSocketFreeFlagTable) {
  auto table=ws::json::parse(read(std::string(WS_PROTOCOL)+"/goflag.json")); ASSERT_TRUE(table);
  ws::test::TempDir dir; auto root=dir.path(); for(auto n:{"root","state","view","projects","src"}) std::filesystem::create_directories(root+"/"+n);
  auto config=root+"/config.json"; std::ofstream c(config); c << "{\"root\":\""<<root<<"/root\",\"socket\":\""<<root<<"/s/plugin.sock\",\"state\":\""<<root<<"/state\",\"view\":\""<<root<<"/view\",\"log_file\":\""<<root<<"/audit.jsonl\",\"log_max_bytes\":4096,\"log_keep\":1,\"projects\":\""<<root<<"/projects\",\"project_paths\":[\""<<root<<"/src\"],\"control\":\""<<root<<"/s/control.sock\",\"checkpoint_depth\":2,\"maintenance_every\":1,\"lock_timeout_seconds\":1,\"publication_wait_seconds\":1,\"sweep_timeout_seconds\":1,\"reap_interval_seconds\":1,\"cleanup_timeout_seconds\":1,\"request_timeout_seconds\":1,\"max_clients\":1,\"max_clients_per_uid\":1,\"user_quota\":\"off\"}\n"; c.close();
  int equal=0; for(auto const& want:table->array()){std::vector<std::string> argv;for(auto const& a:want.field("argv")->array())argv.push_back(a.str());std::filesystem::remove(root+"/audit.jsonl");auto got=run(argv,config,root);EXPECT_EQ(got.code,want.field("exit")->integer())<<argv[0];EXPECT_EQ(fold(got.out,root),fold(field(want,"stdout"),root))<<argv[0];EXPECT_EQ(fold(got.err,root),fold(field(want,"stderr"),root))<<argv[0];EXPECT_EQ(fold(read(root+"/audit.jsonl"),root),fold(field(want,"audit"),root))<<argv[0];++equal;} EXPECT_EQ(equal,static_cast<int>(table->array().size()));
}
} // namespace
