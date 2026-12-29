// As in runtime_test, exercise the private session adapter with the offline match fixtures.
#define main match_flow_fixture_main
#include "match_test.cpp"
#undef main
#include "../src/online.cpp"

namespace {
using Fault = MatchConfig::PeerFault;
struct FaultSite : Site {
  FaultSite() : Site("alice") {}
  int reads=0, writes=0, lists=0;
  std::string loadSecret(const std::string& key) override { ++reads; return Site::loadSecret(key); }
  bool saveSecret(const std::string& key,const std::string& bytes) override { ++writes; return Site::saveSecret(key,bytes); }
  std::string replayDataDir(const std::string& dir) override { return dir.empty()?"user":dir; }
  std::vector<std::string> listFiles(const std::string&,const std::string&) override { ++lists; return {"old.receipt"}; }
  Headers received;
  std::unique_ptr<Ws> connectWith(const std::string& url,size_t max,WsHandlers on,const Headers& headers) override {
    received=headers;
    return connect(url,max,std::move(on));
  }
};
void set(const char* name,const char* text) {
#ifdef _WIN32
  assert(_putenv_s(name,text)==0);
#else
  assert((*text?setenv(name,text,1):unsetenv(name))==0);
#endif
}
void switches(const char* agent,const char* copy,const char* pool,const char* drop) {
  set("YOUGAME_AGENT_TEST",agent);
  set("YOUGAME_AGENT_COPY",copy);
  set("OMC_TEST_POOL_FAULT",pool);
  set("OMC_TEST_DROP_PEER",drop);
}
struct Seat {
  Clock clock;
  std::unique_ptr<Platform> platform=std::make_unique<FaultSite>();
  FaultSite& site=static_cast<FaultSite&>(*platform);
  MatchConfig config;
  Seat() { configureAgentSeat(clock,platform,config); }
  int status=-1, replies=0, opened=0, closed=0, refused=0;
  void request(const std::string& url="https://STAGING.YouGame.co:443/api/multiplayer/code") {
    HttpRequest r;
    r.url=url;
    platform->http(r,[this](HttpReply a){ ++replies; status=a.status; });
  }
  WsHandlers handlers() {
    WsHandlers h;
    h.open=[this]{ ++opened; };
    h.close=[this](int code,std::string,bool failed){ assert(code==1006 && failed); ++closed; };
    h.refused=[this](int code,std::string){ assert(!closed && code==503); ++refused; };
    return h;
  }
};
const char* rooms="wss://rooms-staging.yougame.co/game";
void freshSeat() {
  set("YOUGAME_DATA","");
  const std::string key="https://staging.yougame.co/game";
  for (const auto agent:{"","1"}) for (const auto fresh:{"","1","01"}) {
    switches(agent,"1","","");
    set("YOUGAME_AGENT_FRESH",fresh);
    Seat s;
    const bool isolated=*agent && std::string(fresh)=="1";
    assert(bool(yg__fresh_agent())==isolated);
    s.site.secrets[key]="saved";
    assert(s.platform->loadSecret(key)==(isolated?"":"saved") && !s.platform->secretUnread());
    assert(s.platform->saveSecret(key,"run") && s.platform->loadSecret(key)=="run");
    assert(s.site.secrets[key]==(isolated?"saved":"run"));
    assert(s.platform->saveSecret(key,"") && s.platform->loadSecret(key).empty());
    if (!isolated) { assert(s.site.reads && s.site.writes); continue; }
    s.site.journal["pending"]="old";
    assert(s.platform->replayJournal("pending").text.empty());
    assert(s.platform->replayJournal("pending").replace("run") && s.site.journal["pending"]=="old");
    assert(s.platform->replayDataDir("user").empty() && s.platform->listFiles("user/Receipts",".receipt").empty());
    s.config.slug="game"; s.config.staging=true; s.config.dataDir="user";
    s.config.pool="test"; s.config.profile="toy@0"; s.config.fingerprint=std::string(64,'f');
    std::vector<V> asked;
    Match m(s.clock,*s.platform,s.config,[&](const std::string& line) {
      asked.push_back(value(line.substr(line.find('{')))); return true;
    });
    m.find("queue",R"({"account":"auto","guest":true})"); s.clock.pump();
    assert(asked.size()==1 && str(asked.front(),"type")=="hello");
    auto app=Object().flag("signedIn",true).str("account","other").raw("netBroker",R"({"mode":"internet"})");
    m.line("yg "+Object().num("re",num(asked.front(),"id")).flag("ok",true).raw("result",app.text()).text());
    s.clock.pump(); s.clock.at+=31000; m.tick(); s.clock.pump();
    assert(asked.size()>=2 && str(asked[1],"type")=="mpTicket");
    assert(!s.site.reads && !s.site.writes && !s.site.lists && s.site.secrets[key]=="saved");
    m.cancel();
  }
  namespace fs=std::filesystem;
  const auto root=fs::temp_directory_path()/"fresh-seat";
  assert(fs::create_directory(root));
  set("YOUGAME_AGENT_FRESH","1"); set("YOUGAME_DATA",root.string().c_str());
  Seat isolated;
  assert(!relay(nullptr,1,[](void*,const char*,size_t){assert(false);return 0;},nullptr) && !relayUp());
  assert(isolated.platform->replayDataDir("user")==root.string());
  assert(isolated.platform->listFiles("user/Receipts",".receipt").empty());
  assert(fs::create_directory(root/"Receipts"));
  assert(!isolated.platform->listFiles(root.string()+"/Receipts",".receipt").empty());
  Seat reused;
  assert(reused.platform->replayDataDir("").empty());
  assert(reused.platform->listFiles(root.string()+"/Receipts",".receipt").empty() && !reused.site.lists);
  assert(fs::remove(root/"Receipts") && fs::remove(root));
  isolated.request("https://yougame.co/api/multiplayer/code");
  assert(isolated.status==0 && isolated.site.requests.empty());
  set("YOUGAME_AGENT_FRESH",""); set("YOUGAME_DATA","");
  std::cout<<"fresh agent seat: six switch combinations, app comparison, pending files and staging guard ok\n";
}
void direct(Fault fault) {
  Clock clock;
  Copy a(clock,"alice",false,fault!=Fault::None,fault),b(clock,"bob");
  a.find();b.find();go(a,0);go(b,1);pair(a,b);
  assert(a.phase()=="matched");
  a.take();
  a.calls.send(a.calls.ctx,"x",1);
  a.channel->packets.push_back("y");
  uint8_t got[1200];
  const size_t n=a.calls.read(a.calls.ctx,got,0);
  assert(a.channel->packets.empty());
  if (fault==Fault::Silent) assert(!a.channel->sent && !n);
  else assert(a.channel->sent==1 && n==1 && got[0]=='y');
}
void unaffected(bool invalid) {
  Seat s;
  assert(s.config.peerFault==Fault::None);
  s.request();
  auto ws=s.platform->connect(rooms,1024,s.handlers());
  s.clock.pump();
  assert(ws && ws->send("ok") && s.opened==1 && !s.closed && s.status==200 && s.replies==1);
  if (invalid) {
    assert((s.site.logs==std::vector<std::string>{"OMC_FAULT pool ignored","OMC_FAULT drop-peer ignored"}));
  } else {
    assert(s.site.logs.empty() && s.platform.get()==&s.site);
  }
  direct(s.config.peerFault);
}
void poolFault(const std::string& pool) {
  switches("1","",pool.c_str(),"");
  Seat s;
  const Headers headers={{"test","signed"}};
  s.request();
  auto ws=s.platform->connectWith(rooms,1024,s.handlers(),headers);
  assert(ws && !ws->send("pending") && !s.opened && !s.closed);
  if (pool=="slow37") {
    int cancelled=0;
    WsHandlers h;
    h.close=[&](int code,std::string,bool failed){ assert(code==1000 && !failed); ++cancelled; };
    auto early=s.platform->connect(rooms,1024,std::move(h));
    early->close(1000,"cancel");
    s.platform->connect(rooms,1024,{}).reset();
    s.clock.at+=36;s.clock.pump();
    assert(cancelled==1 && s.site.requests.empty() && s.site.wires.empty() && !s.replies);
    ++s.clock.at;
  }
  s.clock.pump();
  assert(s.replies==1 && s.refused==(pool=="5xx"?1:0));
  if (pool=="slow37") {
    assert(s.status==200 && s.opened==1 && !s.closed && ws->send("ok"));
  } else {
    assert(s.status==(pool=="5xx"?503:0) && !s.opened && s.closed==1 && !ws->send("closed"));
  }
  if (pool=="reset" || pool=="slow37") {
    assert(s.site.requests.size()==1 && s.site.wires.size()==1 && s.site.received==headers);
    if (pool=="reset") assert(!s.site.wires.front()->open);
  } else assert(s.site.requests.empty() && s.site.wires.empty());
  // Game traffic and lookalike hostnames go straight through, even with a pool fault.
  const int before=s.opened;
  s.request("https://notyougame.co/api/multiplayer/code");
  auto other=s.platform->connect("wss://rooms-staging.yougame.co.example/game",1024,s.handlers());
  assert(s.status==200 && s.replies==2 && s.opened==before+1 && other->send("ok"));
  assert(s.site.logs==std::vector<std::string>{"OMC_FAULT pool "+pool+" active"});
  // StagingOnly must see production before the fault can fabricate or delay an answer.
  s.request("https://yougame.co/api/multiplayer/code");
  assert(s.replies==3 && s.status==0);
  assert(!s.platform->connect("wss://rooms.yougame.co/game",1024,s.handlers()));
  assert(s.site.logs.size()==2 && s.site.logs.back()=="YouGame online: agent test seat must use staging");
}
} // namespace

// online.cpp's session-free staging resolver reads the file beside the executable; none here.
std::string readNativeConfig() { return "{}"; }
std::unique_ptr<ygonline::Platform> makePlatform(ygonline::Loop&,std::function<void(const std::string&)>) {
  return std::make_unique<FaultSite>();
}
int main() {
  freshSeat();
  switches("","","block","1");unaffected(false);
  switches("01","true","reset","2");unaffected(false);
  for (auto bad:{"slow","slow-1","slow1234567","bad\nvalue"}) {
    switches("1","",bad,"2\nextra");unaffected(true);
  }
  for (auto pool:{"block","slow37","5xx","reset"}) poolFault(pool);
  switches("","1","block","1");
  Seat lost;
  lost.request();lost.clock.pump();
  assert(lost.config.peerFault==Fault::Drop && lost.status==0 && lost.site.requests.empty());
  assert((lost.site.logs==std::vector<std::string>{"OMC_FAULT pool block active","OMC_FAULT drop-peer 1 active"}));
  relayed(true,true,lost.config.peerFault);
  switches("1","","","2");
  Seat silent;
  assert(silent.config.peerFault==Fault::Silent);
  assert(silent.site.logs==std::vector<std::string>{"OMC_FAULT drop-peer 2 active"});
  direct(silent.config.peerFault);
  relayed(true,true,silent.config.peerFault);
  auto session=ensure(1);
  assert(session && ensure(1)==session && session->readConfig("{}").peerFault==Fault::Silent);
  close(nullptr);
  std::cout<<"agent-only pool and peer faults passed (offline)\n";
}
