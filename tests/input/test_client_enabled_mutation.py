#!/usr/bin/env python3
"""Exercise the production access toggle against controlled persistence edges."""
from pathlib import Path
import argparse
import subprocess
import tempfile
parser=argparse.ArgumentParser()
parser.add_argument('--compiler',default='c++')
parser.add_argument('--json-include',action='append',default=[])
args=parser.parse_args()
root=Path(__file__).resolve().parents[2]
s=(root/'src/nvhttp.cpp').read_text()
a=s.index('  bool set_client_enabled(')
b=s.index('  bool set_client_sleep_allowed(',a)
method=s[a:b]
update_start=s.index('  bool update_device_info(')
settings_update=s[update_start:a]
code=r'''
#include <atomic>
#include <cstdlib>
#include <iostream>
#include <memory>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>
using namespace std::literals;
#define CHECK(x) do { if (!(x)) {std::cerr << "failed: " #x << '\n';std::exit(1);} } while(false)
std::ostringstream logs;
#define BOOST_LOG(x) logs
namespace config { namespace flag { constexpr int FRESH_STATE=0; } struct {bool flags[1]{};} sunshine; }
namespace host_stream_control { struct activity_guard_t {operator bool()const {return true;}}; }
namespace statefile { std::mutex state; std::mutex &state_mutex(){return state;} void migrate_recent_state_keys(){} }
using config_overrides_t = std::unordered_map<std::string, std::string>;
struct Client {
 std::string uuid;
 bool enabled=true;
 unsigned perm=4;
 std::string name {};
 std::string display_mode {};
 std::string output_name_override {};
 bool always_use_virtual_display=false;
 std::string virtual_display_mode_override {};
 std::string virtual_display_layout_override {};
 bool prefer_10bit_sdr=false;
 bool requested_resolution_only=false;
 config_overrides_t config_overrides {};
 std::string hdr_profile {};
};
struct { std::vector<std::shared_ptr<Client>> named_devices; } client_root;
std::mutex client_mutex;
std::atomic<bool> authorization_state_ready=true;
bool save_ok=true;
std::vector<Client> persisted;
auto save_state_snapshot_locked(const auto &root) {
 if(!save_ok) return false;
 persisted.clear();for(auto &p:root.named_devices)persisted.push_back(*p);return true;
}
std::vector<std::string> revoked;
void revoke_paired_client_access(std::string_view uuid) {
 CHECK(client_mutex.try_lock());client_mutex.unlock();
 CHECK(statefile::state.try_lock());statefile::state.unlock();
 revoked.emplace_back(uuid);
}
METHOD
int main() {
 auto first=std::make_shared<Client>(Client{"first",true,4});
 auto second=std::make_shared<Client>(Client{"second",true,8});
 client_root.named_devices={first,second};
 CHECK(set_client_enabled("first",false));
 CHECK(!first->enabled && first->perm==4 && second->enabled && second->perm==8);
 CHECK(!persisted[0].enabled && persisted[0].perm==4);
 *first=persisted[0]; // simulated reload of the persisted production mutation
 CHECK(set_client_enabled("first",true));
 CHECK(first->enabled && first->perm==4);
 save_ok=false;
 CHECK(!set_client_enabled("first",false));
 CHECK(!first->enabled && first->perm==4 && revoked.back()=="first");
 CHECK(!set_client_enabled("first",true));
 CHECK(!first->enabled && first->perm==4);
 save_ok=true;
 first->perm=0;
 CHECK(set_client_enabled("first",true));
 CHECK(first->enabled && first->perm==0);
 CHECK(!set_client_enabled("missing",false));
 authorization_state_ready=false;
 CHECK(!set_client_enabled("first",true));
 std::cout << "production client access mutation tests passed\n";
}
'''.replace('METHOD',method)
handler_source=(root/'src/confighttp.cpp').read_text()
a=handler_source.index('  void updateClient(')
b=handler_source.index('  void unpair(',a)
handler=handler_source[a:b]
api_edges=r'''
#include <nlohmann/json.hpp>
#include <tuple>
namespace crypto {enum class PERM:unsigned {_no=0,_all=0x07ffffff};}
namespace util {template<class T> T get_non_string_json_value(const nlohmann::json &j,const std::string &key,T fallback) {return j.value(key,fallback);}}
int full_updates=0;
struct {std::string name;unsigned perm=0;std::size_t do_cmds=0;bool legacy_ordering=false;bool client_commands=true;} last_update;
// The settings fixtures use names and override values that need no normalization.
namespace boost::algorithm {
 std::string trim_copy(const std::string &value) {return value;}
}
namespace pairing_policy {
 constexpr std::size_t max_paired_client_name_length=1024;
}
namespace config {
 void merge_config_overrides(config_overrides_t &base,const config_overrides_t &overrides) {base=overrides;}
}
namespace nvhttp {
 bool is_placeholder_client_name(const std::string &name) {return name=="self";}
 bool save_state() {
  ++full_updates;
  return save_state_snapshot_locked(client_root);
 }
 SETTINGS_UPDATE
 using ::set_client_enabled;
 bool set_client_hdr_profile(const std::string&,const std::string&) {return true;}
 bool set_client_sleep_allowed(const std::string&,bool) {return true;}
 std::vector<int> extract_command_entries(const nlohmann::json &j,const std::string &key) {return std::vector<int>(j.contains(key)?j.at(key).size():0);}
 // The stored record deliberately differs from every handler default.
 nlohmann::json get_all_clients() {
  auto clients=nlohmann::json::array();
  for(auto &p:client_root.named_devices) clients.push_back({{"uuid",p->uuid},{"name",p->name},{"perm",p->perm},{"display_mode","1920x1080x60"},{"enable_legacy_ordering",false},{"allow_client_commands",false},{"do",{{{"cmd","stored"},{"elevated",false}}}}});
  return clients;
 }
 // Fake the general update and let the production settings overload handle overrides.
 template<class... T> requires (sizeof...(T)==13)
 bool update_device_info(T&&...args) {
  ++full_updates;
  auto fields=std::forward_as_tuple(args...);
  last_update={std::get<1>(fields),static_cast<unsigned>(std::get<6>(fields)),std::get<4>(fields).size(),std::get<7>(fields),std::get<8>(fields)};
  for(auto &client:client_root.named_devices) {
   if(client->uuid==std::get<0>(fields)) {
    client->name=last_update.name;
    client->perm=last_update.perm;
    return true;
   }
  }
  return false;
 }
}
struct Response {nlohmann::json output;bool bad=false;};
struct Request {std::stringstream content;};
using resp_https_t=Response*;using req_https_t=Request*;
bool validateContentType(Response*,Request*,const char*) {return true;}
bool authenticate(Response*,Request*) {return true;}
void print_req(Request*) {}
void send_response(Response*r,const nlohmann::json &out) {r->output=out;}
void bad_request(Response*r,Request*,const char*) {r->bad=true;}
HANDLER
Response request(const nlohmann::json &body) {
 Response result;Request input;input.content<<body.dump();updateClient(&result,&input);return result;
}
void test_api() {
 auto first=std::make_shared<Client>(Client{"first",true,4});
 auto second=std::make_shared<Client>(Client{"second",true,8});
 first->name="Stored first";
 second->name="Stored second";
 client_root.named_devices={first,second};
 auto response=request({{"uuid","first"},{"enabled",false}});
 CHECK(!response.bad && response.output["status"]==true && response.output["enabled_updated"]==true);
 CHECK(!first->enabled && first->perm==4 && second->enabled && full_updates==0);
 response=request({{"uuid","first"},{"enabled",true}});
 CHECK(response.output["status"]==true && first->enabled && first->perm==4 && full_updates==0);
 response=request({{"uuid","first"},{"enabled","false"}});
 CHECK(response.bad && first->enabled && full_updates==0);
 response=request({{"uuid","first"},{"enabled",false},{"hdr_profile","profile"},{"allow_sleep",false}});
 CHECK(response.output["status"]==true && !first->enabled && first->perm==4 && full_updates==0);
 response=request({{"uuid","first"},{"enabled",true},{"name","Edited name"},{"perm",4}});
 CHECK(response.output["status"]==true && response.output["enabled_updated"]==true && first->enabled && full_updates==1);
 CHECK(last_update.name=="Edited name" && last_update.perm==4);
 // Fields the caller supplies win; fields it omits keep their stored values.
 CHECK(last_update.do_cmds==1 && !last_update.legacy_ordering && !last_update.client_commands);
 response=request({{"uuid","second"},{"config_overrides",{{"max_bitrate","20000"}}}});
 CHECK(!response.bad && response.output["status"]==true && full_updates==3);
 CHECK(last_update.name=="Stored second" && last_update.perm==8 && last_update.do_cmds==1);
 CHECK(!last_update.legacy_ordering && !last_update.client_commands);
 response=request({{"uuid","second"},{"perm",0},{"do",nlohmann::json::array()},{"allow_client_commands",true}});
 CHECK(last_update.name=="Stored second" && last_update.perm==0 && last_update.do_cmds==0 && last_update.client_commands);
 response=request({{"uuid","missing"},{"enabled",false}});
 CHECK(response.output["status"]==false);
 std::cout<<"production client access HTTP handler tests passed\n";
}
void test_partial_update_with_stored_self() {
 auto client=std::make_shared<Client>(Client{"stored-self",true,8});
 client->name="self";
 client->config_overrides={{"max_bitrate","10000"}};
 client_root.named_devices={client};

 auto response=request({{"uuid","stored-self"},{"config_overrides",{{"max_bitrate","20000"}}}});
 CHECK(!response.bad && response.output["status"]==true);
 CHECK(client->name=="self" && client->perm==8 && client->config_overrides.at("max_bitrate")=="20000");
 CHECK(persisted.size()==1 && persisted[0].name=="self" && persisted[0].config_overrides.at("max_bitrate")=="20000");

 response=request({{"uuid","stored-self"},{"name","self"},{"config_overrides",{{"max_bitrate","30000"}}}});
 CHECK(!response.bad && response.output["status"]==false);
 CHECK(client->config_overrides.at("max_bitrate")=="20000");

 response=request({{"uuid","stored-self"},{"name",""},{"config_overrides",nullptr}});
 CHECK(!response.bad && response.output["status"]==true);
 CHECK(client->name.empty() && client->config_overrides.empty());
}
'''.replace('SETTINGS_UPDATE',settings_update).replace('HANDLER',handler)
api_code=code[:code.index('int main()')]+api_edges+'int main(){test_api();test_partial_update_with_stored_self();}\n'
with tempfile.TemporaryDirectory(prefix='client-enabled-') as tmp:
 p=Path(tmp);(p/'test.cpp').write_text(code)
 subprocess.run([args.compiler,'-std=c++23','-DNDEBUG','-O2','-Wall','-Wextra','-Werror',str(p/'test.cpp'),'-o',str(p/'test')],check=True)
 subprocess.run([str(p/'test')],check=True)

with tempfile.TemporaryDirectory(prefix='client-enabled-api-') as tmp:
 p=Path(tmp);(p/'test.cpp').write_text(api_code)
 includes=[flag for group in args.json_include for directory in group.split(';') if directory for flag in ['-I',directory]]
 subprocess.run([args.compiler,'-std=c++23','-DNDEBUG','-O2','-Wall','-Wextra','-Werror',*includes,str(p/'test.cpp'),'-o',str(p/'test')],check=True)
 subprocess.run([str(p/'test')],check=True)
