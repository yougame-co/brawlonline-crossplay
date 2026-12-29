// The game's yg_host and its in-process match finder share one Host/Rooms/Links implementation.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <future>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

// A second client uses yougame.h's existing authenticated local channel, with its own request ids.
// It must never claim the game's stdin/stdout or bridge when the launcher started the game. Only
// this private translation unit suppresses those launcher switches; the environment is untouched.
static char* match_getenv(const char* name) {
  if (!std::strcmp(name,"YOUGAME_STDIO") || !std::strcmp(name,"YOUGAME_BRIDGE") || !std::strcmp(name,"YOUGAME_TOKEN")) return nullptr;
#ifdef _MSC_VER
#pragma warning(suppress : 4996)  // getenv: the pointer is read at once, never kept
#endif
  return std::getenv(name);
}
#define getenv(name) match_getenv(name)
#define YOUGAME_IMPLEMENTATION
#include "yougame.h"
#undef getenv
#define YOUGAME_ONLINE_IMPLEMENTATION
#include "../yougame_online.h"
#include "agent_test.hpp"
#include "dev_site.hpp"
#include "host.hpp"
#include "match.hpp"
#include "omc_codes.hpp"
#include "pool.hpp"
#include "monocypher-ed25519.h"
#include "test_fault.hpp"
#include "win.hpp"

struct yg_pool { std::shared_ptr<ygonline::Pool> client; };
namespace {
using namespace ygonline;
using Say = void (*)(void*, const char*, size_t);
constexpr int64_t PRIVATE_ID = 0x100000000000LL;
struct Session;
void logOut(const std::string& text);
std::atomic<bool> apiEnabled{false}; // set once a game calls yougame_online_match()
// Started by the app over stdio (yg_host relay): the game's own yougame.h client carries this library's
// requests to the app, so Find uses the app's session and site. Guarded so no line goes out after the
// game's yg_shutdown has detached it.
using ToApp = int (*)(void*, const char*, size_t);
std::mutex relayLock;
ToApp relayOut=nullptr; void* relayTo=nullptr;
int relayStaging=-1; // guarded by relayLock, same setting the game passes to host.open
bool relayEver=false;   // once relayed, a detached relay never falls back to the library's own client
std::string relayHello; // the result of the app's answer to the game's own hello (it carries netBroker)
bool relayUp() { std::lock_guard lock(relayLock); return relayOut!=nullptr; }
// The match code from the app when the player pressed Play on a match page. The app sends it once, with its first
// hello answer, often before any Find. It waits here until the game takes it, once. Never logged.
std::mutex cupLock;
std::string cupGiven;
void keepCupCode(const std::string& line) {
  if (line.find("\"omcCupCode\"")==std::string::npos) return;
  const auto at=line.find('{');
  if (at==std::string::npos) return;
  const auto v=json::parseLoose(line.substr(at));
  const auto* result=v?v->get("result"):nullptr;
  if (!result || v->flag("ok")!=true) return;
  auto code=upperCode(result->str("omcCupCode").value_or(""));
  if (!cupCode(code)) return;
  std::lock_guard lock(cupLock);
  if (!cupGiven.empty()) crypto_wipe(cupGiven.data(),cupGiven.size());
  cupGiven=std::move(code);
}
int privateOpen(void*,int,Say,void*);
int privateWrite(void*,const char*,size_t);
void privateClose(void*) {}
void privateHeard(void*,const char*,size_t);
int privateConnects(void*,const char*,size_t);

bool roomReport(const json::Value& request) {
  if (request.str("type")!="netSend") return false;
  const auto data=request.str("data");
  if (!data) return false;
  const auto frame=json::parse(*data);
  return frame && (frame->str("type")=="matchVoid" || frame->str("type")=="matchReceipt" ||
                   frame->str("t")=="set-report" || frame->str("t")=="set-abort");
}

bool appSaysStaging() {
#ifdef YOUGAME_DEV_SITE
  return true; // never the live app
#elif defined(_WIN32)
  // A client linked with its own CRT can set this after loading the DLL.
  // Read the process flag directly, without relying on the DLL's cached copy.
  wchar_t value[2]{};
  return GetEnvironmentVariableW(L"YOUGAME_STAGING",value,2)==1 && value[0]==L'1';
#else
  const char* value=match_getenv("YOUGAME_STAGING");
  return value && !std::strcmp(value,"1");
#endif
}

struct Session {
  Loop loop;
  std::unique_ptr<Platform> platform;
  std::mutex pairKeyLock; // keep the platform alive through a caller-thread random draw
  bool agentRefused=false;
  std::unique_ptr<Host> host;
  std::vector<std::unique_ptr<Host>> retired; // async token answers may still be keeping a refresh safely
  std::unique_ptr<Match> match;
  MatchConfig config, routed;
  const bool appStaging=appSaysStaging();
  bool stagingLogged=false;
  std::atomic<uint64_t> hostRun{1};
  yg_host privateHost{};
  std::promise<void> stopped;
  std::atomic<bool> own{false}, privateOwn{false}, closing{false}, cupAsked{false};
  std::timed_mutex sinks;
  Say gameSay=nullptr, innerSay=nullptr;
  void* gameTo=nullptr; void* innerTo=nullptr;
  bool client=false, connected=false, relayed=false;
  std::deque<std::string> outgoing;

  // A disjoint part of the private relay range. Pool calls must survive
  // cancellation of a simultaneous Find, and never become game SDK replies.
  int64_t poolId=2*PRIVATE_ID;
  std::map<int64_t,Answered> poolPending;
  void poolAnswer(int64_t id,Answer a) {
    auto it=poolPending.find(id);
    if (it==poolPending.end()) return;
    auto done=std::move(it->second);
    poolPending.erase(it);
    done(std::move(a));
  }
  // Every pool call goes through the broker that admitted the search: this process's Host,
  // the app over stdio (Relay), or the app's local channel through our own client (Client).
  // A changed broker fails the call instead of renewing the ticket somewhere else.
  enum class PoolRoute { Host, Relay, Client, Standalone };
  void poolCall(const std::string& game, PoolRoute route, const json::Value& m, std::shared_ptr<const OmcSession> guest, Answered done) {
    const auto down=Answer::bad("unavailable","The pool connection closed. Reopen the game.");
    const bool relay=relayUp();
    if (closing || (route==PoolRoute::Relay ? !relay : route==PoolRoute::Client ? relay || !client || !connected : route==PoolRoute::Host && relay))
      return done(down);
    if (!routed.staging || (!config.slug.empty() && config.slug!=game))
      return done(Answer::bad("wrong_game","This pool needs its staging game. Open the registered listing on staging."));
    if (route==PoolRoute::Host || route==PoolRoute::Standalone)
      return host->poolCall(game,m,std::move(guest),std::move(done),route==PoolRoute::Standalone);
    if (guest) return done(down); // session secrets never go through the app
    const auto id=++poolId;
    Object out;
    out.num("id",id);
    for (const auto& [key,value]:m.object) out.raw(key,dump(value));
    const auto line="yg "+out.text();
    poolPending.emplace(id,std::move(done));
    if (route==PoolRoute::Client) {
      const auto text=line+"\n";
      if (yg_write_line(text.data(),text.size())==0) {
        loop.after(15000,[this,id,down]{poolAnswer(id,down);});
        return;
      }
      return poolAnswer(id,down);
    }
    {
      std::lock_guard guard(relayLock);
      if (relayOut && relayOut(relayTo,line.data(),line.size())==0) {
        loop.after(15000,[this,id,down]{poolAnswer(id,down);});
        return;
      }
    }
    poolAnswer(id,down);
  }
  bool resolveStaging(bool requested) {
    if (appStaging && !requested && !stagingLogged) {
      stagingLogged=true;
      platform->log("YouGame online: the YouGame app runs on staging; using staging");
    }
    return appStaging || requested;
  }
  MatchConfig readConfig(const std::string& options) {
    auto active=MatchConfig::read(options,config);
    active.staging=resolveStaging(active.staging);
    return active;
  }
  void tell(const std::string& text,bool inner) {
    std::lock_guard lock(sinks);
    const auto say=inner?innerSay:gameSay;
    if (!closing && say) say(inner?innerTo:gameTo,text.data(),text.size());
  }
  void said(const std::string& text) {
    const auto at=text.find('{'); const auto value=at==std::string::npos?std::optional<json::Value>{}:json::parseLoose(text.substr(at));
    if (value) {
      if (auto re=value->integer("re",PRIVATE_ID,9007199254740991LL)) {
        auto v=*value;
        for (auto& [k,item]:v.object) if (k=="re") item.number=double(*re-PRIVATE_ID);
        const auto line="yg "+dump(v)+"\n";
        if (!match || !match->line(line)) tell(line,true);
        return;
      }
      if (value->get("push")) {
        const bool consumed=apiEnabled && match && match->line(text,relayed?Match::Broker::Local:Match::Broker::Current);
        tell(text,true);
        if (consumed) return;
      }
    }
    tell(text,false);
  }
  void makeHost(const MatchConfig& active) {
    routed=active;
    const auto run=hostRun.load();
    const char* launched=yg__fresh_agent()?nullptr:match_getenv("YOUGAME_GAME");
    host=std::make_unique<Host>(loop,*platform,active.staging,[this,run](const std::string& text){
      if (run==hostRun) return said(text);
      // An old sign-in's reply may still belong to the game's ordinary calls. Its connections
      // are already closed; their late pushes and the match finder's old replies stay private.
      const auto at=text.find('{'); const auto v=at==std::string::npos?std::optional<json::Value>{}:json::parseLoose(text.substr(at));
      if (v && v->integer("re",1,PRIVATE_ID-1)) tell(text,false);
    }, (launched && *launched) || relayUp());
    host->playing=[this] { return match ? match->playing() : 0; };
    host->matchActive=[this] { return match && match->matchActive(); };
    host->sets=[this] { return match ? match->sets() : std::vector<Rooms::Seat>{}; };
    host->closing=[this] { return closing.load(); };
    host->agentTest=active.agentTest;
    if (match) match->newerVersion(false); // another game or site: not known yet
    host->newer=[this,run](bool newer) { if (match && run==hostRun) match->newerVersion(newer); };
  }
  void learn(const json::Value& game,const char* slug) {
    if (config.slug.empty()) routed.slug=config.slug=game.str(slug).value_or("");
    if (config.version.empty()) routed.version=config.version=game.str("version").value_or("");
    match->configure(config);
  }
  void route(const MatchConfig& active) {
    bool gameOpen; { std::lock_guard lock(sinks); gameOpen=gameSay!=nullptr; }
    if (active.staging!=routed.staging || (!gameOpen && (active.slug!=routed.slug || active.version!=routed.version))) {
      match->retireBroker(); match->cancel(); match->disconnected();
      if (relayed) drainReports(true);
      else outgoing.clear();
      if (client) { yg_shutdown(); client=false; }
      ++hostRun; own=privateOwn=false; connected=false;
      { std::lock_guard lock(sinks); innerSay=nullptr; }
      auto* old=host.get(); retired.push_back(std::move(host));
      old->end([this,old]{loop.post([this,old]{
        retired.erase(std::remove_if(retired.begin(),retired.end(),[old](const auto& h){return h.get()==old;}),retired.end());
      });});
      makeHost(active);
    }
  }
  // A guest or standalone account search's lines go to the in-process host whether or not an app is there: the app's channel
  // knows no omcQueue, and the search's session key never leaves this process. Its ids are offset as the private client's.
  void localLine(const std::string& line) {
    const auto at=line.find('{'); auto v=at==std::string::npos?std::optional<json::Value>{}:json::parseLoose(line.substr(at));
    if (!v) return;
    const bool receipt=v->str("type")=="matchReceipt";
    if (receipt && relayed && !closing && !match->localBroker()) return outgoing.push_back(line); // app owns stdio
    for (auto& [k,item]:v->object) if (k=="id" && item.type==json::Value::Type::Number) item.number+=double(PRIVATE_ID);
    auto text="yg "+dump(*v)+"\n";
    // A final receipt can be the last task before close. Queue it durably on
    // this loop turn, even when the private client never gets another pump.
    if (receipt) return host->line(text);
    for (auto& [k,item]:v->object) if (k=="omc_seed") crypto_wipe(item.string.data(),item.string.size());
    loop.post([this,run=hostRun.load(),text=std::move(text)]() mutable { if (run==hostRun) host->line(text); crypto_wipe(text.data(),text.size()); });
  }
  void initClient(const MatchConfig& active,bool guest=false) {
    route(active);
    if (client) return;
    // An agent test seat not pointed at staging stays offline: no app channel or relay either, since a production
    // app would make its connections there (StagingOnly only covers this library's own).
    if (active.agentTest && !active.staging) { if (!agentRefused) agentRefused=true, logOut("YouGame online: agent test seat must use staging"); return; }
#ifdef YOUGAME_DEV_SITE
    guest=true; // every search is
#endif
    if (guest) return;  // a guest search talks to the in-process host only (localLine)
    if (relayUp()) { relayed=true; return; } // the game's own client reaches the app: no client of ours
    yg_config c{};
    c.game_slug=active.slug.c_str(); c.game_version=active.version.c_str(); c.staging=active.staging;
    c.host=&privateHost;
    // Platform lines reach this client as log pushes too; logOut already wrote them once.
    c.log=[](void*,int,const char* text){ if (text && std::strncmp(text,"YouGame online: ",16)) logOut(text); };
    client=yg_init(&c)==0;
  }
  // The caller holds relayLock. Keep private replies separate from the game's own requests.
  bool relayRequest(json::Value& request) {
    for (auto& [k,item]:request.object) if (k=="id" && item.type==json::Value::Type::Number) item.number+=double(PRIVATE_ID);
    const auto text="yg "+dump(request);
    return relayOut && relayOut(relayTo,text.data(),text.size())==0;
  }
  bool drainReports(bool retiring=false) {
    bool sent=false;
    // No more pump turns. Journal raw results locally and give only the room's
    // terminal frames to the same broker that owns the connection.
    for (const auto& line:outgoing) {
      const auto at=line.find('{');
      if (at==std::string::npos) continue;
      auto v=json::parseLoose(line.substr(at));
      if (!v) continue;
      if (v->str("type")=="matchReceipt") localLine(line);
      else if (roomReport(*v) || (retiring && v->str("type")=="netClose")) {
        if (relayed) {
          std::lock_guard lock(relayLock);
          if (relayRequest(*v)) sent=true;
        } else if (client && connected && yg_write_line(line.data(),line.size())==0) sent=true;
      }
    }
    outgoing.clear();
    return sent;
  }
  void pump() {
    if (closing) return;
    if (client) {
      yg_update();
      const bool up=yg_connected()!=0;
      if (connected && !up) { outgoing.clear(); if (!match->localBroker()) match->disconnected(); privateOwn=false; }
      connected=up;
      if (up) {
        while (!outgoing.empty()) {
          const auto line=std::move(outgoing.front()); outgoing.pop_front();
          if (yg_write_line(line.data(),line.size())!=0) { match->disconnected(); outgoing.clear(); break; }
        }
      }
    }
    if (relayed && !closing) {
      std::lock_guard lock(relayLock);
      if (!relayOut) { relayed=false; outgoing.clear(); if (!match->localBroker()) match->disconnected(); }
      while (relayOut && !outgoing.empty()) {
        // The library's ids are offset into their own range, as on the private client, so their answers stay ours.
        const auto line=std::move(outgoing.front()); outgoing.pop_front();
        const auto at=line.find('{'); auto v=at==std::string::npos?std::optional<json::Value>{}:json::parseLoose(line.substr(at));
        if (!v) continue;
        if (v->str("type")=="hello") {
          // Never sent: the page takes a hello as the game starting over (its Teams, Friends and run reset).
          // The game's own hello was answered already; the match reads that answer. None yet: a retry asks again.
          const auto id=v->integer("id",1,9007199254740991LL);
          if (id && !relayHello.empty()) match->line("yg {\"re\":"+std::to_string(*id)+",\"ok\":true,\"result\":"+relayHello+"}\n");
          continue;
        }
        if (!relayRequest(*v)) { outgoing.clear(); match->disconnected(); break; }
      }
    }
    if (match) match->tick();
    host->checkMessages();
    loop.after(client || relayed || apiEnabled?10:100,[this]{pump();}); // idle until a game uses the match API
  }
};
std::mutex sessions;
std::atomic<bool> shuttingDown{false};
std::string replayBase; // under sessions, before ensure() starts the worker
// Kept until yg_host.close, or process exit when the match API is used on its own. Never destroy a
// joinable thread from a static destructor in a game that didn't call yg_shutdown.
std::shared_ptr<Session>* current=new std::shared_ptr<Session>;

// A game that only uses the match API has no channel for the library's log: YOUGAME_ONLINE_LOG=stderr
// (or a file path to append to) shows it. The log never holds a token, code, ticket or address.
void logOut(const std::string& text) {
  // Leaked like `current`: the session thread may still log after static destructors run.
  static const std::string& where=*new std::string([]{ const char* w=match_getenv("YOUGAME_ONLINE_LOG"); return std::string(w?w:""); }());
  if (where.empty()) return;
  static std::mutex& m=*new std::mutex; std::lock_guard lock(m);
  if (where=="stderr") { std::fprintf(stderr,"yougame: %s\n",text.c_str()); return; }
#ifdef _MSC_VER
#pragma warning(suppress : 4996)
#endif
  if (FILE* f=std::fopen(where.c_str(),"ab")) { std::fprintf(f,"yougame: %s\n",text.c_str()); std::fclose(f); }
}
std::shared_ptr<Session> get() { std::lock_guard lock(sessions); return *current; }
void configureAgentSeat(Loop& loop, std::unique_ptr<Platform>& platform, MatchConfig& config) {
  const auto marked=[](const char* name) {
    const char* value=match_getenv(name);
    return value && !std::strcmp(value,"1");
  };
  config.agentTest=marked("YOUGAME_AGENT_TEST");
  if (!config.agentTest && !marked("YOUGAME_AGENT_COPY")) return;
  if (const char* pool=match_getenv("OMC_TEST_POOL_FAULT"); pool && *pool)
    testfault::applyPool(platform,loop,pool);
  if (const char* drop=match_getenv("OMC_TEST_DROP_PEER"); drop && *drop) {
    if (!std::strcmp(drop,"1")) {
      config.peerFault=MatchConfig::PeerFault::Drop;
      platform->log("OMC_FAULT drop-peer 1 active");
    } else if (!std::strcmp(drop,"2")) {
      config.peerFault=MatchConfig::PeerFault::Silent;
      platform->log("OMC_FAULT drop-peer 2 active");
    } else platform->log("OMC_FAULT drop-peer ignored");
  }
  // Keep the existing production guard outermost, ahead of even a simulated 503.
  if (yg__fresh_agent())
    platform=std::make_unique<FreshAgent>(std::move(platform),match_getenv("YOUGAME_DATA"));
  else if (config.agentTest) platform=std::make_unique<StagingOnly>(std::move(platform));
}
std::shared_ptr<Session> ensure(int staging=-1,const std::string& options="") {
  std::lock_guard lock(sessions);
  if (shuttingDown) return {};
  if (*current) return *current;
  auto s=std::make_shared<Session>();
  s->platform=makePlatform(s->loop,[weak=std::weak_ptr<Session>(s)](const std::string& text){
    logOut(text);
    if (auto p=weak.lock()) p->said("yg {\"push\":"+Object().str("type","log").str("text",text).text()+"}\n");
  });
  if (!s->platform) return {};
  configureAgentSeat(s->loop,s->platform,s->config);
  s->platform->replayBase=replayBase;
#ifdef YOUGAME_DEV_SITE
  s->platform=std::make_unique<DevOnly>(std::move(s->platform));
  s->platform->replayBase=replayBase;
  s->platform->log("YouGame online: test build for the site on this computer, without an account");
#endif
  // An omitted file setting inherits the app's choice without logging an override.
  s->config.staging=s->appStaging;
  s->config=s->readConfig(s->platform->nativeConfig());
  if (s->config.dataDir.empty()) if (const char* d=match_getenv("OMC_DATA_DIR")) s->config.dataDir=d;
  // The app names the listing it started, but the file's slug wins.
  if (s->config.slug.empty()) if (const char* g=match_getenv("YOUGAME_GAME"); g && *g && std::strlen(g)<=128) s->config.slug=g;
  if (staging>=0) s->config.staging=s->resolveStaging(staging!=0);
  const auto active=s->readConfig(options);
  s->privateHost={s.get(),privateOpen,privateWrite,privateClose,privateHeard,privateConnects,nullptr};
  s->makeHost(active);
  s->match=std::make_unique<Match>(s->loop,*s->platform,s->config,[p=s.get()](const std::string& text){
    p->outgoing.push_back(text);
    return true;
  });
  s->match->requestPairId=[weak=std::weak_ptr<Session>(s)](auto done) {
    if (auto session=weak.lock(); session && !session->closing)
      session->host->pairId(std::move(done));
    else done({});
  };
  s->match->localSend=[p=s.get()](const std::string& text){ p->localLine(text); return true; };
  // Journal notices on the loop itself. The SDK's outgoing queue may not get
  // another pump between a driver's final receipt and an orderly close.
  s->match->onResult=[p=s.get()](const std::string& bytes){ p->host->replayResult(bytes); };
  s->match->onOver=[p=s.get()]{ p->host->matchOver(); };
  // The worker owns its lifetime. A filesystem call (including one already
  // running at close) cannot be interrupted by a timer on this same loop.
  std::thread([s] {
    try {
      s->loop.after(10,[p=s.get()]{p->pump();});
      s->loop.run();
    } catch (...) { s->loop.stop(); }
    if (s->client) { yg_shutdown(); s->client=false; }
    s->loop.clear();
    // A concurrent snapshot caller may still own the Session and Match.
    s->retired.clear();
    s->host.reset();
    { std::lock_guard lock(s->pairKeyLock); s->platform.reset(); }
    {
      std::lock_guard lock(sessions);
      if (*current == s) current->reset(); // unexpected loop failure before close
      shuttingDown=false;
    }
    s->stopped.set_value();
  }).detach();
  *current=s; return s;
}
int privateOpen(void* ctx,int,Say say,void* to) {
  auto* s=static_cast<Session*>(ctx);
  std::lock_guard lock(s->sinks); s->innerSay=say; s->innerTo=to; return !s->closing;
}
int privateWrite(void* ctx,const char* line,size_t len) {
  auto* s=static_cast<Session*>(ctx);
  const std::string text(line,len); const auto at=text.find('{');
  auto v=at==std::string::npos?std::optional<json::Value>{}:json::parseLoose(text.substr(at));
  if (!v) return 0;
  // Returning failure stops the SDK writer, possibly ahead of the final report.
  if (s->closing && !roomReport(*v)) return 1;
  for (auto& [k,item]:v->object) if (k=="id" && item.type==json::Value::Type::Number) item.number+=double(PRIVATE_ID);
  s->loop.post([s,run=s->hostRun.load(),text="yg "+dump(*v)+"\n"]{if (run==s->hostRun) s->host->line(text);}); return 1;
}
void privateHeard(void* ctx,const char* line,size_t len) {
  auto* s=static_cast<Session*>(ctx); const std::string text(line,len);
  keepCupCode(text);
  if (Host::leaves(text)==1) s->privateOwn=true;
  s->loop.post([s,text,run=s->hostRun.load()]{if (run!=s->hostRun) return;
    // The app's answer to a pool call our client sent over its local channel.
    const auto at=text.find('{');
    if (const auto v=at==std::string::npos?std::optional<json::Value>{}:json::parseLoose(text.substr(at)))
      if (const auto id=v->integer("re",2*PRIVATE_ID,9007199254740991LL)) {
        const auto* r=v->get("result");
        return s->poolAnswer(*id,v->flag("ok")==true && r ? Answer::good(dump(*r)) :
          Answer::bad(v->str("code").value_or("unavailable"),"The app refused the pool request. Restart the game."));
      }
    if (Host::concerns(text)) s->host->heard(text);
    s->match->line(text,Match::Broker::App);});
}
bool localRequest(const char* line,size_t len,bool own) {
  const std::string text(line,len); const auto at=text.find('{');
  const auto v=at==std::string::npos?std::optional<json::Value>{}:json::parseLoose(text.substr(at));
  const auto t=v?v->str("type").value_or(""):"";
  return t=="matchReceipt" || (own && (t.rfind("net",0)==0 || t.rfind("direct",0)==0));
}
int privateConnects(void* ctx,const char* line,size_t len) { return localRequest(line,len,static_cast<Session*>(ctx)->privateOwn); }
int open(void*,int staging,Say say,void* to) {
  try { auto s=ensure(staging); if (!s || s->closing) return 0;
    { std::lock_guard lock(s->sinks); s->gameSay=say; s->gameTo=to; }
    if (staging<0) return 1; // keep the current route, including any find override
    s->loop.post([s,staging]{
      s->config.staging=s->resolveStaging(staging!=0);
      auto active=s->routed; active.staging=s->config.staging;
      s->route(active); s->match->configure(s->config);
    });
    return 1;
  } catch (...) { return 0; }
}
int write(void*,const char* line,size_t len) {
  try { auto s=get(); if (!s || s->closing) return 0; s->loop.post([s,text=std::string(line,len)]{
    const auto at=text.find('{'); const auto v=at==std::string::npos?std::optional<json::Value>{}:json::parseLoose(text.substr(at));
    if (v && v->str("type")=="hello") s->learn(*v,"game");
    s->host->line(text);
  }); return 1; } catch (...) { return 0; }
}
void close(void*) {
  std::shared_ptr<Session> s;
  { std::lock_guard lock(sessions); s=std::move(*current); if (s) shuttingDown=true; }
  if (!s) return;
  const auto deadline=std::chrono::steady_clock::now()+std::chrono::seconds(3);
  s->closing=true;
  // Detach the game's callback before its SDK can go away. The private
  // client and all pending operations remain owned by the worker.
  try {
    auto stopped=s->stopped.get_future();
    s->loop.post([p=s.get()] {
      try {
        p->loop.after(3000,[p]{p->loop.stop();});
        // Cancellation itself can queue the room's only void. Drain after it.
        const bool reporting=p->match->reportingRoom(); // the last pump may already have queued it
        if (!p->match->finishLink(true)) p->match->cancel();
        const auto finish=[p]{p->host->end([p]{p->loop.stop();});};
        // Both SDK transports enqueue asynchronously. Allow a writer turn
        // (including the private host callback) inside the overall close bound.
        if (p->drainReports() || reporting) p->loop.after(300,finish);
        else finish();
      } catch (...) { p->loop.stop(); }
    });
    std::unique_lock lock(s->sinks, std::defer_lock);
    if (lock.try_lock_until(deadline)) {
      s->gameSay=nullptr;
      lock.unlock();
    }
    stopped.wait_until(deadline);
  } catch (...) { s->loop.stop(); }
}
void heard(void*,const char* line,size_t len) {
  if (yg__fresh_agent()) return;
  try {
    const std::string text(line,len);
    const auto at=text.find('{');
    auto v=at==std::string::npos?std::optional<json::Value>{}:json::parseLoose(text.substr(at));
    if (!v) return;
    const auto* push=v->get("push");
    const auto* result=v->get("result");
    const bool hello=result && v->flag("ok")==true && v->integer("re",1,PRIVATE_ID-1) && result->get("netBroker");
    const bool join=push && push->str("type")=="join" && !push->str("room").value_or("").empty();
    const auto room=hello?result->str("room").value_or(""):"";
    bool app;
    {
      std::lock_guard lock(relayLock);
      if (relayEver && !relayOut) return;
      app=relayOut!=nullptr;
      keepCupCode(text);
      const auto* arrived=push && push->str("type")=="playerArrived"?push->get("result"):nullptr;
      if (app && hello) {
        auto kept=*result;
        kept.object.erase(std::remove_if(kept.object.begin(),kept.object.end(),[](const auto& f){ return f.first=="omcCupCode"; }),kept.object.end());
        relayHello=dump(kept);
      }
      else if (app && arrived && arrived->get("netBroker")) relayHello=dump(*arrived);
    }
    // An accepted app invitation may be the first use of the API. Never start a
    // worker for an ordinary hello, a game without the API, or an unrelated room reply.
    auto s=get();
    if (!s && app && apiEnabled && (join || !room.empty())) s=ensure();
    if (!s || s->closing) return;
    if (!app && Host::leaves(text)==1) s->own=true;
    s->loop.post([s,text,app,join,room,v=std::move(*v)]() mutable {
      if (s->closing || (app && !relayUp())) return;
      const auto* r=v.get("result");
      if (const auto* g=r?r->get("game"):nullptr; g && (s->config.slug.empty() || s->config.version.empty()))
        s->learn(*g,"slug");
      if (!app && Host::concerns(text)) s->host->heard(text);
      if (app) if (auto id=v.integer("re",2*PRIVATE_ID,9007199254740991LL)) {
        s->poolAnswer(*id,v.flag("ok")==true && r ? Answer::good(dump(*r)) :
          Answer::bad(v.str("code").value_or("unavailable"),"The app refused the pool request. Restart the game."));
        return;
      }
      if (!apiEnabled) return;
      if (app) {
        if (auto re=v.integer("re",PRIVATE_ID,9007199254740991LL)) {
          if (!s->relayed) return;
          for (auto& [k,item]:v.object) if (k=="re") item.number=double(*re-PRIVATE_ID);
          s->match->line("yg "+dump(v)+"\n");
          return;
        }
      }
      // A fresh join push is explicit. Never replay the launch invitation from
      // the cached hello when a later Find asks the broker for its capabilities.
      const bool requested=!app && r && v.flag("ok")==true &&
        s->match->requestedHello(v.integer("re",1,PRIVATE_ID-1).value_or(0));
      const auto invite=requested?r->str("room").value_or(""):room;
      if (join || (!invite.empty() && s->match->claimHelloRoom())) {
        const auto& invited=join?*v.get("push"):*r;
        // Changing the client route can itself disconnect the active game.
        if (s->match->holdInvite(invited)) return;
        const auto target=s->config.roomTarget(invited);
        auto active=s->readConfig(target);
        if (!active.validationError()) s->initClient(active);
        if (join) s->match->line(text);
        else s->match->find("room",target,std::move(active));
      } else if (const auto* p=v.get("push"); p && ((app && s->relayed) || p->str("type")=="roomPreparing"))
        s->match->line(text,Match::Broker::App);
    });
  } catch (...) {}
}
int connects(void*,const char* line,size_t len) { const auto s=get(); return s && localRequest(line,len,s->own); }
int relay(void*,int staging,ToApp toApp,void* to) {
  if (toApp && yg__fresh_agent()) return 0;
  // Stdio has no host.close callback. Run the same bounded FIFO shutdown
  // before detaching, without taking relayLock while waiting for the worker.
  if (!toApp) close(nullptr);
  { std::lock_guard lock(relayLock); relayOut=toApp; relayTo=toApp?to:nullptr;
    if (toApp) { relayStaging=staging; relayEver=true; relayHello.clear(); }
  }
  if (toApp) if (auto s=get()) s->loop.post([s] { s->host->appStarted(); });
  return 1;
}
bool knownMode(const std::string& m) {
  return m==YG_MATCH_MODE_QUEUE || m==YG_MATCH_MODE_FRIEND || m==YG_MATCH_MODE_ROOM || m==YG_MATCH_MODE_INVITE ||
         m==YG_MATCH_MODE_DIRECT || m==YG_MATCH_MODE_CREATE_ROOM;
}
void find(const char* mode,const char* target) {
  try { const std::string options=target?target:"{}"; auto s=ensure(-1,options); if (!s || s->closing) return;
    if (s->match->sameRoom(mode?mode:"",options)) return; // a second press of Join
    const auto request=s->match->resetSnapshot(true,json::parse(options).value_or(json::Value{}).get("pair")!=nullptr);
    // An unknown mode is the game's own mistake: refuse it here, before any sign-in or connection
    // starts. Match::find then reports FAILED and logs the mode's name.
    const std::string m=mode?mode:"";
    const bool known=knownMode(m);
    s->loop.post([s,mode=m,options,known,request]{
      auto active=s->readConfig(options);
      if (known && !active.validationError()) s->initClient(active,(mode=="queue" || mode=="room" || mode=="direct" || mode=="create_room") && active.guest &&
          json::parseLoose(options).value_or(json::Value{}).str("account")!="auto");
      s->match->find(mode,options,std::move(active),request);
    });
  } catch (...) {}
}
void cancel() {
  try {
    auto s=get();
    if (s && !s->closing) {
      const auto request=s->match->resetSnapshot();
      s->loop.post([s,request]{s->match->leave(true,request);});
    }
  } catch (...) {}
}
void hold(int paused) { try { auto s=get(); if (s && !s->closing) s->loop.post([s,paused]{s->match->hold(paused!=0);}); } catch (...) {} }
void matchOver() { try { auto s=get(); if (s && !s->closing) s->match->leavingRoom(), s->loop.post([s]{if (s->closing) s->match->over(true); else s->match->leave(false);}); } catch (...) {} }
int setReport(const char* id,const int* games,size_t count) {
  try { auto s=get(); return s && !s->closing && s->match->setReport(id,games,count); } catch (...) { return 0; }
}
int setAbort(const char* id) {
  try { auto s=get(); return s && !s->closing && s->match->setAbort(id); } catch (...) { return 0; }
}
int take(void* buf,size_t cap) { try { auto s=get(); return s?s->match->take(buf,cap):0; } catch (...) { return -1; } }
int link(void* out) { try { auto s=get(); return s?s->match->link(out):0; } catch (...) { return 0; } }
int status(char* buf,size_t cap) {
  try { auto s=get(); if (s) return s->match->status(buf,cap);
    constexpr char idle[]="{\"phase\":\"idle\",\"text\":\"\",\"queued\":false}";
    if (!buf || cap<sizeof idle) return -int(sizeof idle);
    std::memcpy(buf,idle,sizeof idle); return int(sizeof idle-1);
  } catch (...) { return -1; }
}
void receipt(const void* bytes,size_t len) {
  try { auto s=get(); if (s && !s->closing && bytes && len && len<=32768) s->loop.post([s,b=std::string(static_cast<const char*>(bytes),len)]{s->match->receipt(b);}); } catch (...) {}
}
// Version 2: status as plain text, and the link with its ticket in one event.
void copyText(char* out,size_t cap,const std::string& in) {
  size_t n=std::min(in.size(),cap-1);
  while (n && n<in.size() && (static_cast<unsigned char>(in[n])&0xC0)==0x80) --n; // whole UTF-8 characters
  std::memcpy(out,in.data(),n); out[n]=0;
}
int next(yg_match_event* ev,void* linkOut) {
  if (!ev) return YG_MATCH_NOTHING;
  try {
    crypto_wipe(ev->ticket,sizeof ev->ticket); ev->ticket_len=0;
    ev->kind=YG_MATCH_NOTHING; ev->phase[0]=0; ev->text[0]=0;
    auto s=get();
    if (!s) { copyText(ev->phase,sizeof ev->phase,"idle"); return YG_MATCH_NOTHING; }
    std::string phase,text,ticket;
    const int kind=s->match->next(phase,text,linkOut,ticket,sizeof ev->ticket);
    copyText(ev->phase,sizeof ev->phase,phase); copyText(ev->text,sizeof ev->text,text);
    if (kind==YG_MATCH_READY) { std::memcpy(ev->ticket,ticket.data(),ticket.size()); ev->ticket_len=ticket.size(); crypto_wipe(&ticket[0],ticket.size()); }
    return ev->kind=kind;
  } catch (...) { return YG_MATCH_NOTHING; }
}
int enableOmc1(const char* name,const unsigned char* key,unsigned char minor) {
  try {
    const std::string issuer=name?name:"";
    if (key && (issuer.empty() || issuer.size()>64)) return 0;
    auto s=ensure(-1,"{}");
    if (!s || s->closing) return 0;
    std::string bytes=key?std::string(reinterpret_cast<const char*>(key),32):"";
    s->loop.post([s,issuer,bytes,minor]{
      s->config.issuerName=issuer; s->config.issuerKey=bytes; s->config.maxMinor=minor;
      s->match->configure(s->config);
    });
    return 1;
  } catch (...) { return 0; }
}
int takeOmc1(void* config,void* callbacks,unsigned char* minor) {
  try { auto s=get(); return s?s->match->takeMesh(config,callbacks,minor):0; }
  catch (...) { return -1; }
}
yg_pool* openPool(yg_pool_config config,char* error,yg_pool_seat_identity* identity) {
  if (error) copyText(error,256,"Couldn't open the pool. Check the game settings.");
  if (!config.game) return nullptr;
  try {
    bool app;
    int staging;
    {
      std::lock_guard lock(relayLock);
      app=relayOut!=nullptr;
      staging=app ? relayStaging : -1;
      if (relayEver && !app) return nullptr;
    }
    auto s=identity ? get() : ensure(staging);
    if (!s || s->closing) return nullptr;
    std::shared_ptr<const PoolFind> find;
    auto route=app ? Session::PoolRoute::Relay : Session::PoolRoute::Host;
    if (identity) {
      find=s->match->poolFind();
      if (!find || find->game!=config.game || (app && find->guest && !find->localFallback)) {
        if (error) copyText(error,256,"Start a joint pool search and wait for admission.");
        return nullptr;
      }
      route=find->localFallback ? Session::PoolRoute::Standalone : !find->app ? Session::PoolRoute::Host : app ? Session::PoolRoute::Relay : Session::PoolRoute::Client;
      config.mode=find->mode.c_str(); config.pool=find->pool.c_str();
      config.fingerprint=find->fingerprint.c_str(); config.profile=find->profile.c_str();
      config.channel=find->channel.c_str(); config.guest=find->guest;
    } else if (app) config.guest=0; // the app always mints its own admission
    auto send=[weak=std::weak_ptr<Session>(s),game=std::string(config.game),route](
        json::Value m,std::shared_ptr<const OmcSession> guest,Answered done) {
      auto session=weak.lock();
      if (!session || session->closing) return done(Answer::bad("closed","The game closed. Start it again."));
      session->loop.post([session,game,route,m=std::move(m),guest=std::move(guest),done=std::move(done)]{
        session->poolCall(game,route,m,guest,done);
      });
    };
    auto client=Pool::open(config,std::move(send),error,find.get());
    if (client && find) {
      std::memcpy(identity->public_session,find->session->publicKey().data(),32);
      copyText(identity->build_id,sizeof identity->build_id,find->build.c_str());
      copyText(identity->declaration,sizeof identity->declaration,matchHex(omcSha256(poolSeatDeclaration(find->ticket))));
    }
    return client ? new yg_pool{std::move(client)} : nullptr;
  } catch (...) { return nullptr; }
}
yg_pool* poolOpen(const yg_pool_config* c,char* error) {
  return c ? openPool(*c,error,nullptr) : nullptr;
}
yg_pool* poolOpenSeat(const yg_pool_seat_config* c,yg_pool_seat_identity* identity,char* error) {
  if (!c || !identity) return nullptr;
  yg_pool_config config{};
  config.game=c->game; config.declaration=c->declaration; config.seat=c->seat;
  config.ctx=c->ctx; config.key=c->key;
  return openPool(config,error,identity);
}
int poolSubmit(yg_pool* p,const yg_pool_request* r) {
  try { return p && r && p->client->submit(*r); } catch (...) { return 0; }
}
int poolRead(yg_pool* p,yg_pool_event* e) {
  try { return p && e && p->client->read(*e); } catch (...) { return 0; }
}
int poolRegistered(yg_pool* p,int status,const char* response,char* error) {
  try { return p && p->client->registered(status,response,error); } catch (...) { return 0; }
}
const yg_pool_api POOL={poolOpen,poolSubmit,poolRead,[](yg_pool* p){delete p;},poolRegistered,poolOpenSeat};
const yg_host HOST={nullptr,open,write,close,heard,connects,relay};
const yg_match_api MATCH={find,cancel,take,link,status,receipt,matchOver,next,hold,enableOmc1,takeOmc1,setReport,setAbort};
}
#ifdef _WIN32
#define YG_EXPORT __declspec(dllexport)
#else
#define YG_EXPORT __attribute__((visibility("default")))
#endif
extern "C" YG_EXPORT int yougame_online_room_command(const char* command,int64_t revision,int team,const char* id) {
  try { auto s=get(); return s && !s->closing && s->match->roomCommand(command,revision,team,id); }
  catch (...) { return 0; }
}
extern "C" YG_EXPORT int yougame_online_pair_id(char out[33]) {
  if (!out) return -1;
  out[0]=0;
  try {
    auto s=ensure();
    return s && !s->closing ? s->match->pairId(out) : -1;
  } catch (...) { return -1; }
}
extern "C" YG_EXPORT int yougame_online_pair_key(char out[65]) {
  if (!out) return 0;
  out[0]=0;
  try {
    auto s=ensure();
    if (!s) return 0;
    std::lock_guard lock(s->pairKeyLock);
    return !s->closing && s->platform && s->match->pairKey(out);
  } catch (...) { return 0; }
}
extern "C" YG_EXPORT int yougame_online_compared(int64_t id,int compatible) {
  try { auto s=get(); return s && !s->closing && s->match->compared(id,compatible!=0); }
  catch (...) { return 0; }
}
extern "C" YG_EXPORT int yougame_online_signed_teams(void) { return 1; }
extern "C" YG_EXPORT int yougame_online_guest_direct(void) { return 1; }
extern "C" YG_EXPORT int yougame_online_cup_code(char out[13]) {
  if (!out) return 0;
  out[0]=0;
  try {
    {
      std::lock_guard lock(cupLock);
      if (!cupGiven.empty()) {
        copyText(out,13,cupGiven);
        crypto_wipe(cupGiven.data(),cupGiven.size());
        cupGiven.clear();
        return 1;
      }
    }
    // Only a game the app started can have one. Without its own YouGame client nothing has said hello yet.
    const char* launched=match_getenv("YOUGAME_GAME");
    if (!launched || !*launched || relayUp()) return 0;
    auto s=ensure();
    if (!s || s->closing || s->cupAsked.exchange(true)) return 0;
    s->loop.post([s] {
      if (s->closing) return;
      // Starting a client can end a search or a match on another route. Ask again once nothing runs.
      if (!s->match->idle()) { s->cupAsked=false; return; }
      const auto active=s->readConfig("{}");
      if (!active.validationError()) s->initClient(active);
    });
  } catch (...) {}
  return 0;
}
extern "C" YG_EXPORT int yougame_online_staging(int requested) {
  if (appSaysStaging()) return 1;
  if (requested>=0) return requested!=0;
  try { return ygonline::MatchConfig::read(readNativeConfig(),{}).staging; }
  catch (...) { return 0; }
}
extern "C" YG_EXPORT int yougame_online_archive_vote(const void* vote, size_t n, const void* file, size_t len) {
  try {
    auto s = get();
    if (!s || s->closing || !vote || n < 5 || n > 4100 || !file || !len || len > (8u << 20)) return 0;
    auto v = static_cast<const unsigned char*>(vote);
    if (v[0] || v[1] || 4u + (v[2] << 8) + v[3] != n) return 0;
    std::string packet(static_cast<const char*>(vote),n);
    packet.append(static_cast<const char*>(file),len);
    s->loop.post([s, packet = std::move(packet)]() mutable {
      if (!s->closing) s->host->archive(std::move(packet));
    });
    return 1;
  } catch (...) { return 0; }
}
// The kit hands off a policy-checked public packet, never a local replay path.
extern "C" YG_EXPORT int yougame_online_archive(const void* data, size_t len) {
  try {
    auto s = get();
    if (!s || s->closing || !data || len < 5 || len > (8u << 20) + 4100) return 0;
    s->loop.post([s, packet = std::string(static_cast<const char*>(data), len)]() mutable {
      if (!s->closing) s->host->archive(std::move(packet));
    });
    return 1;
  } catch (...) { return 0; }
}
extern "C" YG_EXPORT void yougame_online_replay_root(const char* path) {
  try {
    std::lock_guard lock(sessions);
    if (!*current && !shuttingDown) replayBase=path?path:"";
  } catch (...) {}
}
extern "C" YG_EXPORT const yg_host* yougame_online_host(int version) { return version>=1 && version<=3?&HOST:nullptr; }
// A shared library's marker that Find waits for the app to name the game (match.cpp logs the same token).
extern "C" YG_EXPORT const char yougame_online_find_waits_for_app[]="yougame_online_find_waits_for_app";
extern "C" YG_EXPORT const yg_match_api* yougame_online_match(int version) { if (version<1 || version>5) return nullptr; apiEnabled=true; return &MATCH; }

extern "C" YG_EXPORT const yg_pool_api* yougame_online_pool(int version) { return version==1 || version==2 ? &POOL : nullptr; }
