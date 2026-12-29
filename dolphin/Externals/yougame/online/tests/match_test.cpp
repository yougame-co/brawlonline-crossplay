#include "omc_codes.hpp"
// Offline match flow through the real Host/Rooms, plus a fake app and datagram ring.
#include "match.hpp"
#include "omc_sign.hpp"
#include "host.hpp"
#include "monocypher-ed25519.h"
#include "ring.hpp"
#ifndef _WIN32
#include <fcntl.h>
#include <sys/mman.h>
#include <unistd.h>
#endif
#include <algorithm>
#include <cassert>
#include <cstring>
#include <deque>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
using namespace ygonline;
namespace ygonline {
struct MatchTest {
  static void postedDirect(Match& m,uint64_t request) {
    const std::string target=R"({"account":"auto","pool":"omc-0:pplus","direct":"PAL#3"})";
    m.find("direct",target,MatchConfig::read(target,m.config_),request);
  }
  static void postedQueue(Match& m,uint64_t request) {
    m.find("queue","{}",MatchConfig::read("{}",m.config_),request);
  }
  static void playerFind(Match& m) {
    m.find("queue","{}",MatchConfig::read("{}",m.config_),m.resetSnapshot(true));
  }
  static std::string result(const Match& m,bool placement=true,bool driverKey=false) {
    auto field=[](char key,const std::string& value) {
      assert(value.size()<256);
      return std::string{key,0,0,0,char(value.size())}+value;
    };
    auto session=m.resultKey_;
    assert(session.size()==32);
    if (driverKey) session[0]^=1;
    return field(1,field(1,std::string(1,1))+field(2,"examplegame")+field(3,std::string(32,'f'))+
                   field(4,"singles")+field(5,session)+field(6,std::string(32,'p')))+
           field(2,"result")+(!placement || m.signedTicket_.empty()?"":field(4,m.signedTicket_));
  }
  static size_t outstanding(const Match& m) { return m.deliveries_.size(); }
  static void openAppDelivery(Match& m) {
    auto d=std::make_shared<Match::SetDelivery>();
    d->route=Match::Broker::App; d->giveUpAt=m.loop_.now()+60000;
    d->room="abcdef"; d->ticket="fixture"; d->id="old";
    m.deliveries_.push_back(d);
  }
  static bool hasFindSeed(const Match& m) { return !m.findSeed_.empty(); }
  static const std::string& placement(const Match& m) { return m.signedTicket_; }
  static void ready(Match& m) { m.output_=std::string(96,'x'); m.handed_=true; m.failed_=false; m.phase_="matched"; }
  static void committedRoom(Match& m,bool receipt) {
    m.conn_=1; m.friendRoom_="abcdef";
    auto& h=m.hosted_.emplace();
    h.revision=7; h.matchId="game-7"; h.committed=true;
    m.send(m.conn_,R"({"t":"ping"})"); // unrelated traffic must not be drained on close
    if (receipt) m.hostedReport("proof",nullptr);
  }
  static void wipes(Match& m,bool cancel) {
    m.sessionSeed_=std::string(32,'s'); m.identity_=std::string(272,'i'); m.secret_=std::string(64,'k'); ready(m);
    const std::vector<std::pair<const std::string*,size_t>> keys={{&m.sessionSeed_,32},{&m.identity_,272},{&m.secret_,64},{&m.output_,96}};
    if (cancel) m.cancel(); else m.endRoom();
    for (const auto& [s,n]:keys) { assert(s->empty()); for(size_t i=0;i<n;++i) assert(s->data()[i]==0); }
  }
  static void dataDir(Match& m,const std::string& dir) { m.config_.dataDir=dir; }
  static std::string request(const Match& m) { return m.request_; }
  static void consumed(const Match& m) {
    for (const auto& [s,n]:std::vector<std::pair<const std::string*,size_t>>{{&m.sessionSeed_,32},{&m.identity_,272},{&m.secret_,64}}) {
      assert(s->empty()); if(s->capacity()>=n)for(size_t i=0;i<n;++i)assert(s->data()[i]==0);
    }
    assert(m.output_.empty()); for(size_t i=0;i<96;++i) assert(m.output_.data()[i]==0);
  }
};
}
namespace {
using V=json::Value;
V value(const std::string& s) { auto v=json::parseLoose(s); assert(v); return *v; }
std::string str(const V& v,const char* k) {return v.str(k).value_or("");}
int64_t num(const V& v,const char* k) {return v.integer(k,0,9007199254740991LL).value_or(0);}
std::string b64(const std::string& bytes) {
  const char* alphabet="ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_";
  uint32_t bits=0; int count=0; std::string out;
  for (unsigned char c:bytes) { bits=bits<<8|c; count+=8; while (count>=6) {count-=6;out+=alphabet[(bits>>count)&63];} }
  if (count) out+=alphabet[(bits<<(6-count))&63]; return out;
}
struct Clock:Loop {
  int64_t at=1000000;
  int64_t now() const override {return at;}
  int64_t skew=0; // how far this PC's own clock is off
  int64_t wall() const override {return 1800000000000LL+at+skew;}
  void pump() {for (int i=0;i<80;++i) turn();}
};
struct Wire {
  std::string closedAs;
  WsHandlers on; std::string url; std::vector<std::string> sent; bool open=true;
  std::function<void(const std::string&)> forward;
  void message(const std::string& s) {on.message(s);}
  void drop() {open=false;on.close(1006,"lost",true);}
};
struct Socket:Ws {
  std::shared_ptr<Wire> w;
  explicit Socket(std::shared_ptr<Wire> wire):w(std::move(wire)){}
  bool send(const std::string& text) override {if (!w->open) return false; w->sent.push_back(text);if(w->forward)w->forward(text);return true;}
  void close(int code,const std::string& reason) override {w->closedAs=reason;w->open=false;w->on.close(code,reason,false);}
};
struct Site:Platform {
  std::string accountSetCase, cupCase, cupWords;
  std::string directCase; // an account's search by connect code: how the site answers
  std::string codeCase, codePlayer; // rooms by code: how the site answers, and as whom (empty: this player)
  int cupLength=5;
  int fronted=0;
  bool foreground=false;
  bool gameInFront() const override { return foreground; }
  void bringToFront() override { ++fronted; }
  bool ignoreRoom=false; // Old site returns an ordinary public ticket.
  std::string ticketName; // the ticket's player.name
  std::string player; int randomCount=0, tickets=0, uploads=0; bool signedIn=false, pendingSignIn=false, failUploads=false, failTickets=false;
  int uploadAttempts=0, retryAfter=0;
  HttpReply age; bool ageSilent=false, hashLater=false; // the by-file address: status 0 keeps the fixture's usual answer
  std::function<void(std::string)> hashed;
  void hashProgram(std::function<void(std::string)> done) override { if (hashLater) hashed=std::move(done); else done(programSha256()); }
  int ageAsks() const { int n=0; for (const auto& r:requests) if (r.url.find("/api/native/builds/by-file")!=std::string::npos) ++n; return n; }
  std::map<std::string,std::string> journal;
  ReplayJournalFile replayJournal(const std::string& key) override {
    auto it=journal.find(key);
    return {it==journal.end()?"":it->second,[this,key](const std::string& data){
      if(data.empty()) journal.erase(key); else journal[key]=data;
      return true;
    }};
  }
  std::vector<HttpRequest> requests;
  std::vector<std::shared_ptr<Wire>> wires;
  std::map<std::string,std::string> secrets;
  explicit Site(std::string p):player(std::move(p)){}
  bool closing = false;
  bool revoked = false; // the saved sign-in expired or was taken back
  std::vector<std::string> listFiles(const std::string& dir, const std::string& suffix) override {
    assert(!closing);
    return Platform::listFiles(dir, suffix);
  }
  void http(HttpRequest r,std::function<void(HttpReply)> done) override {
    if (r.url.find("/.well-known/omc/issuer.json") != std::string::npos)
      return done({200, Object().str("results", r.url.substr(0, r.url.find('/', 8)) + "/api/results").text()});
    requests.push_back(r); HttpReply a; a.status=200;
    if (r.url.find("/api/native/builds/by-file")!=std::string::npos) {
      if (ageSilent) return;
      if (age.status) return done(age);
    }
    if (r.url.find("/oauth/game-client")!=std::string::npos) a.body=R"({"client_id":"fixture"})";
    else if (r.url.find("/oauth/device_authorization")!=std::string::npos) a.body=R"({"device_code":"fixture","user_code":"fixture","verification_uri":"https://staging.yougame.co/link","verification_uri_complete":"https://staging.yougame.co/link?code=fixture","expires_in":600,"interval":5})";
    else if (r.url.find("/oauth/token")!=std::string::npos && revoked && r.body.find("refresh_token")!=std::string::npos) {a.status=400;a.body=R"({"error":"invalid_grant"})";}
    else if (r.url.find("/oauth/token")!=std::string::npos && pendingSignIn && r.body.find("refresh_token")==std::string::npos) {a.status=400;a.body=R"({"error":"authorization_pending"})";}
    else if (r.url.find("/oauth/token")!=std::string::npos) {signedIn=true;a.body=R"({"access_token":"fixture","refresh_token":"fixture","expires_in":3600})";}
    else if (r.url.find("/api/multiplayer/code")!=std::string::npos) a.body=Object().str("account",player).str("name",player).text();
    else if (r.url.find("/api/native/builds/by-file")!=std::string::npos)
      a.body=accountSetCase.empty()?R"({"build_id":"fixture","test_build":true})":
        accountSetCase=="listing"?R"({"build_id":"fixture","by":"listing"})":R"({"build_id":"fixture"})";
    else if (!directCase.empty() && r.url.find("/api/multiplayer/ticket")!=std::string::npos) {
      ++tickets;
      const auto req=value(r.body);
      const bool renew=!req.get("direct");
      assert(req.str("queue")=="private" && num(req,"players")==2 && !req.get("connect_code") && !req.get("omc_seed"));
      assert(req.str("native_build")=="fixture" && req.str("omc_fingerprint")==std::string(64,'f'));
      const auto me=codePlayer.empty()?player:codePlayer;
      if (renew) assert(str(req,"room")=="abcdef"); else assert(str(req,"direct")=="NAME#123" && !req.get("room"));
      if (directCase=="waiting") return done({202,R"({"mode":"unranked","direct_code":true,"code":"waiting"})",8});
      if (directCase=="limited") return done({429,R"({"code":"rate_limited","retry_after":8})"});
      if (directCase=="off") return done({409,R"({"code":"search_unavailable","error":"Room codes are unavailable. Try again later."})"});
      if (directCase=="lookup") return done({404,R"({"code":"unknown_code","error":"No player has the code NAME#123"})"});
      if (directCase=="files") return done({409,R"({"code":"build_mismatch","error":"Different files."})"});
      if (directCase=="collision") return done({409,R"({"code":"code_conflict","error":"That code has more than one player waiting."})"});
      const auto claims=Object().str("p",me).str("g","game").str("m","unranked").str("q","private").num("k",2)
        .num("exp",1800100000+tickets).str("c","abcdef");
      auto reply=Object().str("url","wss://rooms-staging.yougame.co/branch").str("ticket",b64(claims.text())+".fixture")
        .str("queue","private").raw("player",Object().str("id",me).str("name",me).text()).str("room","abcdef");
      if (directCase!="noecho") reply.flag("direct_code",true);
      return done({200,reply.text()});
    }
    else if (!codeCase.empty() && (r.url.find("/api/omc/queue")!=std::string::npos ||
                                   r.url.find("/api/multiplayer/ticket")!=std::string::npos)) {
      ++tickets;
      const auto req=value(r.body);
      const bool guest=r.url.find("/api/omc/queue")!=std::string::npos;
      const bool create=req.flag("create_room")==true;
      const auto typed=str(req,"room"), named=str(req,"room_code");
      if (create && guest) assert(!named.empty()); // only an account may leave the code to the site
      const auto code=create?named.empty()?"YHLM":codeCase=="replaced"?"YHLM":named:typed.size()==4?typed:"";
      assert(create==!req.get("room") && !req.get("direct") && !req.get("connect_code"));
      if (!guest) assert(req.str("queue")=="private" && num(req,"players")==2 && !req.get("omc_seed"));
      if (codeCase=="2v2") return done({409,R"({"code":"room_mode","mode":"2v2","error":"Other mode."})"});
      if (codeCase=="no_room") return done({404,R"({"code":"no_room","error":"Gone."})"});
      const auto me=codePlayer.empty()?player:codePlayer;
      const bool old=codeCase=="old";
      auto claims=Object().str("p",me).str("g","game").str("m","unranked").str("q",old?"casual":"private")
        .num("k",2).num("exp",1800100000+tickets);
      if (!old) claims.str("c","abcdef");
      if (guest) claims.raw("ok",R"({"q":"pool","s":"session"})");
      const auto ticket=b64(claims.text())+".fixture";
      auto reply=Object().str("queue",guest?"unique":old?"casual":"private").str("mode","unranked")
        .raw("player",Object().str("id",me).str("name",me).text());
      if (guest) reply.str("socket","wss://rooms-staging.yougame.co/room/abcdef?ticket="+ticket);
      else reply.str("url","wss://rooms-staging.yougame.co/branch").str("ticket",ticket);
      if (old) reply.raw("room","null");
      else reply.str("room",codeCase=="badroom"?"NOT A ROOM":"abcdef");
      if (create && !old && codeCase!="nocreate") reply.flag("create_room",true);
      if (!code.empty() && !old && codeCase!="nocode") reply.str("room_code",codeCase=="othercode"?"ZZZZ":code);
      if (!create && !old) reply.raw("room_host",R"({"name":"Ada","game":"Example \"Game\""})");
      return done({200,reply.text()});
    }
    else if (!cupCase.empty() && (r.url.find("/api/omc/queue")!=std::string::npos ||
                                  r.url.find("/api/multiplayer/ticket")!=std::string::npos)) {
      ++tickets;
      const auto req=value(r.body);
      const bool guest=r.url.find("/api/omc/queue")!=std::string::npos;
      assert(req.str("cup")=="KFQBTX" && !req.get("room") && !req.get("omc_seed"));
      if (guest) {
        assert(req.get("pool")->str("mode")=="cup" && req.get("pool")->str("name")=="omc-0:pplus-cup");
      } else {
        assert(req.str("mode")=="cup" && req.get("lobby")->str("compatibility")=="omc-0:pplus-cup");
        assert(str(req,"omc_player").size()==64 && str(req,"omc_session").size()==64);
      }
      if (cupCase.rfind("cup_",0)==0 || cupCase=="build_mismatch" || cupCase=="update_required")
        return done({cupCase=="cup_wait"?429:409,(cupWords.empty()?Object():Object().str("error",cupWords))
                     .str("code",cupCase).num("retry_after",60).text()});
      const auto ticket=b64(Object().str("p",player).str("g","game").str("m","cup").str("findPool","omc-0:pplus-cup")
        .str("q","casual").num("k",2).num("exp",1800001300).text())+".fixture";
      auto reply=Object().str("mode",cupCase=="wrong-mode"?"bo3":"cup").str("queue","casual");
      if (cupCase!="missing") reply.raw("cup",Object().str("match","round1").num("bestOf",cupLength)
          .str("opponent","Blue").num("until",1800006700000LL).text());
      if (guest) reply.str("socket","wss://rooms-staging.yougame.co/match?ticket="+ticket+"&accept=1");
      else reply.str("ticket",ticket).str("url","wss://rooms-staging.yougame.co/branch")
          .raw("player",Object().str("id",player).text());
      return done({200,reply.text()});
    }
    else if (r.url.find("/api/omc/queue")!=std::string::npos && str(*value(r.body).get("pool"),"mode")=="bo3") {
      ++tickets;
      const auto claims=Object().str("p",player).str("g","game").str("m","bo3").str("findPool","omc-0:pplus-bo3").str("q","casual").num("k",2).num("exp",1800001300);
      a.body=Object().str("socket","wss://rooms-staging.yougame.co/match?ticket="+b64(claims.text())+".fixture&accept=1")
        .str("queue","casual").str("mode","bo3").flag("bo3",true).text();
    }
    else if (r.url.find("/api/multiplayer/ticket")!=std::string::npos) {
      ++tickets;
      if (failTickets) return done({403,"{}"});
      const auto req=value(r.body); const bool room=!str(req,"direct").empty() || (!ignoreRoom && !str(req,"room").empty());
      auto claims=Object().str("p",player).str("g","game").str("m",str(req,"mode")).str("q","casual").num("k",num(req,"players")).num("exp",1800100000+tickets);
      if (!accountSetCase.empty() && str(req,"mode")=="bo3") {
        assert(req.integer("local_players",1,1));
        assert(req.str("queue")=="casual" && !room && req.str("native_build")=="fixture");
        assert(req.str("copy_sha256")==std::string(64,'a') && req.str("omc_fingerprint")==std::string(64,'f'));
        assert(str(req,"omc_player").size()==64 && str(req,"omc_session").size()==64);
        assert(!req.get("omc_seed") && !req.get("omc_seats") && !req.get("omc_engine_release") && !req.get("channel"));
        if (accountSetCase=="refused") return done({409,R"({"code":"search_unavailable","error":"Unavailable."})"});
        const auto ranked=b64(Object().str("p",player).str("g","game").str("m","bo3").str("q","casual")
                              .num("k",2).num("exp",1800001300).text())+".fixture";
        auto response=Object().str("url","wss://rooms-staging.yougame.co/branch").str("ticket",ranked)
           .str("queue",accountSetCase=="queue"?"ranked":"casual").raw("player",Object().str("id",player).text());
        if (accountSetCase!="missing") response.str("mode",accountSetCase=="mode"?"unranked":"bo3");
        if (accountSetCase!="echo") response.flag("bo3",true);
        return done({200,response.text()});
      }
      if (room) claims.str("c","abcdef");
      a.body=Object().str("url","wss://rooms-staging.yougame.co/branch").str("ticket",b64(claims.text())+".fixture").str("queue","casual").raw("player",(ticketName.empty()?Object().str("id",player):Object().str("id",player).str("name",ticketName)).text()).raw("room",room?"\"abcdef\"":"null").text();
    } else if (r.url.find("/api/results/receipts")!=std::string::npos) { ++uploadAttempts;if(failUploads){a.status=retryAfter?429:503;a.retryAfter=retryAfter;a.body="{}";} else {++uploads; a.status=201;a.body="{}";} }
    else { a.status=404;a.body="{}"; }
    done(a);
  }
  std::unique_ptr<Ws> connect(const std::string& url,size_t,WsHandlers h) override {
    auto w=std::make_shared<Wire>();w->url=url;w->on=std::move(h);wires.push_back(w);
    if (refuseRooms && url.find("/room/")!=std::string::npos) {
      w->open=false;assert(w->on.refused);
      w->on.refused(refuseRooms,R"({"error":"This room isn't available."})");w->on.close(1006,"",true);
    } else w->on.open();
    return std::make_unique<Socket>(w);
  }
  std::unique_ptr<Ws> connectWith(const std::string& url,size_t size,WsHandlers h,const Headers&) override {
    return connect(url,size,std::move(h));
  }
  int refuseRooms=0; // the HTTP status Rooms answers a room socket with, 0: it opens
  int opened=0;
  bool openBrowser(const std::string&) override {++opened;return true;}
  std::string random(size_t n) override {return std::string(n,char(1+(++randomCount)%200));}
  int failReads=0; // the store answers nothing this many times
  std::string loadSecret(const std::string& name) override {return failReads && failReads--?"":secrets[name];}
  bool saveSecret(const std::string& name,const std::string& v) override {secrets[name]=v; return true; }
  bool locked=false;
  std::shared_ptr<void> lock(const std::string&) override {return locked?nullptr:std::make_shared<int>(0);}
  std::string programSha256() override {return std::string(64,'a');}
  bool startLinks(Handles*,Handles*,std::function<void(std::string)>) override {return false;}
  void links(const std::string&) override {}
  std::vector<std::string> logs;
  void log(const std::string& text) override {logs.push_back(text);}
};
struct Channel:MatchChannel {
  State up=Up; std::deque<std::string> packets; int sent=0;
  State state(uint16_t) const override {return up;}
  void send(uint16_t,const void*,size_t n) override {if(n)++sent;}
  size_t read(uint16_t,uint8_t* p,uint32_t) override {if(packets.empty())return 0;auto s=packets.front();packets.pop_front();std::memcpy(p,s.data(),s.size());return s.size();}
};
struct Copy {
  Clock& loop; Site site; std::shared_ptr<Channel> channel=std::make_shared<Channel>();
  std::unique_ptr<Host> host; std::unique_ptr<Match> match;
  MatchLinkCalls calls{};
  bool delayHello=false, delayOpen=false, delaySocket=false, delayTicket=false;
  std::string helloRoom, brokerMode;
  std::string pageAnswer; // the app's page answers a ticket itself, with this line's fields
  bool app, direct=true, delaySeat=false, fakeSeat=false, inViewPage=false, oldApp=false; int noBroker=0; std::string lateSeat;
  std::vector<V> asked; std::vector<std::string> game;
  std::string ticketLine;
  Copy(Clock& l,std::string name,bool application=false,bool agent=false,
       MatchConfig::PeerFault fault=MatchConfig::PeerFault::None):loop(l),site(std::move(name)),app(application) {
    site.secrets["https://staging.yougame.co/game"]=Object().str("refresh","fixture").str("client","fixture").str("id","u-"+site.player).str("name",site.player).text();
    MatchConfig cfg;cfg.slug="game";cfg.version="v1";cfg.pool="test";cfg.staging=true;cfg.profile="toy@0";cfg.fingerprint=std::string(64,'F'); // upper case in the config; the ticket sends lower
    cfg.agentTest=agent;
    cfg.peerFault=fault;
    host=std::make_unique<Host>(loop,site,true,[this](const std::string& text){
      auto v=value(text.substr(text.find('{')));
      // Fake app uses its own request connection and marks hello as app-owned.
      if (auto* r=const_cast<V*>(v.get("result"))) if(r->get("netBroker")) {
        for(auto& [k,item]:r->object) if(k=="app")item.boolean=app;
        if (app && (site.cupCase=="app" || !site.cupWords.empty())) r->object.emplace_back("omcCup",value("1"));
        if (app && site.accountSetCase=="app") r->object.emplace_back("omcNativeRanked",value("1"));
        if (app && site.accountSetCase=="invalid-cap") r->object.emplace_back("omcNativeRanked",value("true"));
        if(!helloRoom.empty()) r->object.emplace_back("room",value(json::quote(helloRoom)));
        const auto broker=std::find_if(r->object.begin(),r->object.end(),[](const auto& p){return p.first=="netBroker";});
        if(noBroker>0) {--noBroker;r->object.erase(broker);}
        else if(!brokerMode.empty()) broker->second=value(Object().str("mode",brokerMode).text());
      }
      const auto line="yg "+dump(v)+"\n";
      if (!match || !match->line(line)) game.push_back(line);
    });
    host->playing=[this]{return match->playing();};
    host->sets=[this]{return match?match->sets():std::vector<Rooms::Seat>{};};
    host->newer=[this](bool out){match->newerVersion(out);};
    host->wallClock=[this]{return loop.wall()/1000;};
    match=std::make_unique<Match>(loop,site,cfg,[this](const std::string& text){
      const auto v=value(text.substr(text.find('{')));asked.push_back(v);
      if (str(v,"type")=="mpTicket") ticketLine=text;
      loop.post([this,text,v]{
        const auto t=str(v,"type");
        if(t=="hello" && delayHello) return;
        if(t=="mpTicket" && !pageAnswer.empty()) {match->line("yg {\"re\":"+std::to_string(num(v,"id"))+","+pageAnswer+"}");return;}
        if(t=="mpTicket" && delayTicket) return;
        // An app older than the library: it doesn't know the request.
        if(t=="mpFriend" && app && oldApp) return answer(v,Answer::bad("error","Unknown request type: mpFriend"));
        if(t=="mpFriend" && app) return answer(v,Answer::good("{\"code\":\"abcdef\"}"));
        // The page of a game the app started answers mpFriendRoom as an unknown request.
        if(t=="mpFriendRoom" && app && inViewPage) return answer(v,Answer::bad("error","Unknown request"));
        if(t=="mpFriendRoom" && app) {
          auto ticket=v;for(auto& [k,item]:ticket.object)if(k=="type")item=value("\"mpTicket\"");
          host->line("yg "+dump(ticket));return;
        }
        if(t=="directAttach") return answer(v,direct?Answer::good("{\"section\":1,\"toApp\":2,\"toGame\":3}"):Answer::bad("offline","No link."));
        if(t=="netOpen" && delaySocket) return;
        if(t=="directOpen" && delayOpen) return;
        if(t=="directOpen") return answer(v,Answer::good("{\"link\":1}"));
        if(t=="directClose") return answer(v,Answer::good("{}"));
        if(t=="playerSeat" && delaySeat) {lateSeat=text;return;}
        if(t=="playerSeat" && fakeSeat) return answer(v,Answer::good("{\"player\":\""+std::string(64,'b')+"\",\"notAfter\":4102444800,\"delegation\":\""+std::string(128,'c')+"\",\"voucher\":\"ABCDEF01\"}"));
        host->line(text);
      });return true;
    },[this](const V&){return channel;});
  }
  ~Copy() {if(calls.ctx)calls.done(calls.ctx);match->cancel();loop.pump();host->end();loop.pump();host.reset();}
  void answer(const V& v,Answer a) {Object out;out.num("re",num(v,"id")).flag("ok",a.ok);if(a.ok)out.raw("result",a.result);else out.str("code",a.code).str("error",a.error);match->line("yg "+out.text());}
  void find(const char* mode="queue",const char* target="{}") {match->find(mode,target);loop.pump();match->tick();loop.pump();}
  void pass(int64_t ms) {loop.at+=ms;loop.pump();match->tick();loop.pump();}
  const V& once(const std::string& type) const {
    const V* found=nullptr;
    for (const auto& a:asked) if (str(a,"type")==type) { assert(!found); found=&a; }
    assert(found); return *found;
  }
  bool askedType(const std::string& t) const {for(const auto& a:asked)if(str(a,"type")==t)return true;return false;}
  V status() const {char out[2048];assert(match->status(out,sizeof out)>0);return value(out);}
  std::string phase() const {return str(status(),"phase");}
  std::string take() {if(!calls.ctx)assert(match->link(&calls)==1);char bytes[4096];const int n=match->take(bytes,sizeof bytes);assert(n>0);return std::string(bytes,size_t(n));}
};
const std::string proposal(32,'a');
V go(Copy& c,int slot,const std::string& equiv="",const std::string& encoded="",const std::string& access="",const std::string& set="",const char* room="abcdef") {
  assert(c.site.wires.size()==1);auto q=c.site.wires[0];assert(q->url.find("accept=1")!=std::string::npos);
  q->message(Object().str("type","proposal").str("id",proposal).text());c.loop.pump();
  assert(!q->sent.empty() && str(value(q->sent.back()),"type")=="accept");
  auto frame=Object().str("type","go").str("proposal",proposal).str("room",room).num("slot",slot);
  const auto accept=value(q->sent.back());
  if (!equiv.empty()) frame.raw("equiv",equiv);
  if (!encoded.empty()) frame.str("signedTicket",encoded);
  if (!access.empty()) frame.str("ticket",access);
  if (!set.empty()) frame.raw("set",set);
  q->message(frame.text());c.loop.pump();
  assert(c.site.wires.size()==2 && q->open);
  return accept;
}
void versionNotices() {
  const auto notice=R"({"type":"notice","code":"other_version","others":3})";
  for(const std::string event:{"zero","matched","cancel","leave"}) {
    Clock clock;Copy c(clock,"alice");c.find();
    auto q=c.site.wires.at(0);
    q->message(notice);clock.pump();
    assert(c.status().integer("other_version",3,3));
    q->message(R"({"type":"notice","code":"other_version","others":-1})");clock.pump();
    assert(c.status().integer("other_version",3,3));
    if(event=="zero") q->message(R"({"type":"notice","code":"other_version","others":0})");
    if(event=="matched") go(c,0);
    if(event=="cancel") {
      c.match->resetSnapshot();
      assert(!c.status().get("other_version"));
      c.match->leave(true);
    }
    if(event=="leave") c.match->leave(false);
    clock.pump();
    assert(!c.status().get("other_version"));
    if(event=="matched") {
      q->message(notice); c.site.wires.back()->message(notice);clock.pump();
      assert(c.phase()=="room" && !c.status().get("other_version"));
    }
  }
}
const char* const PLAYERS="[{\"id\":\"alice\"},{\"id\":\"bob\"}]";
void welcome(Copy& c,const std::string& me,const std::string& host="alice",const char* players=PLAYERS) {
  c.site.wires.back()->message(Object().str("t","welcome").str("me",me).str("host",host).raw("players",players).text());c.loop.pump();
}
void pair(Copy& a,Copy& b,const char* players=PLAYERS) {
  auto aw=a.site.wires.back(),bw=b.site.wires.back();
  aw->forward=[weak=std::weak_ptr<Wire>(bw)](const std::string& s){const auto v=value(s);if(auto bw=weak.lock())if(str(v,"t")=="msg")bw->message(Object().str("t","msg").str("from","alice").raw("d",dump(*v.get("d"))).text());};
  bw->forward=[weak=std::weak_ptr<Wire>(aw)](const std::string& s){const auto v=value(s);if(auto aw=weak.lock())if(str(v,"t")=="msg")aw->message(Object().str("t","msg").str("from","bob").raw("d",dump(*v.get("d"))).text());};
  welcome(b,"bob","alice",players);welcome(a,"alice","alice",players);a.match->tick();b.match->tick();a.loop.pump();a.match->tick();b.match->tick();a.loop.pump();
}
// No direct link on either side: a room that relays (welcome room.omc) carries the match over its socket, on the
// wire of libomc's room relay. An older room, or a copy that never says relay, fails as before.
// aDirect: alice's own direct link comes up but bob's doesn't; alice closes hers and both relay.
void relayed(bool roomRelays,bool aDirect=false,MatchConfig::PeerFault fault=MatchConfig::PeerFault::None,bool compare=false) {
  Clock clock;Copy a(clock,"alice",false,fault!=MatchConfig::PeerFault::None,fault),b(clock,"bob");
  a.direct=aDirect;b.direct=false;a.find("queue",compare?R"({"compare_before_play":true})":"{}");b.find();
  const std::string placement("relay\0\xff",7);
  go(a,aDirect?1:0,"",omcBase64(placement));go(b,aDirect?0:1,"",omcBase64(placement));
  auto aw=a.site.wires.back(),bw=b.site.wires.back();
  // The room passes a frame on only to a seat it has welcomed; until then it waits here.
  struct Held {bool up=false;std::vector<std::string> frames;};auto ah=std::make_shared<Held>(),bh=std::make_shared<Held>();
  const auto route=[](std::weak_ptr<Wire> to,std::shared_ptr<Held> held,std::string from){return [to,held,from](const std::string& s){
    const auto v=value(s);auto w=to.lock();if(!w)return;std::string f;
    if(str(v,"t")=="msg")f=Object().str("t","msg").str("from",from).raw("d",dump(*v.get("d"))).text();
    if(str(v,"t")=="omc")f=Object().str("t","omc").str("from",from).str("d",str(v,"d")).text();
    if(f.empty())return;
    if(held->up)w->message(f);else held->frames.push_back(f);
  };};
  aw->forward=route(bw,bh,"alice");bw->forward=route(aw,ah,"bob");
  const auto hi=[&](Copy& c,const char* me,std::shared_ptr<Held> held){
    auto f=Object().str("t","welcome").str("me",me).str("host","alice");
    if(roomRelays)f.raw("room","{\"code\":\"abcdef\",\"omc\":{\"fps\":150,\"bps\":327680,\"chars\":2048}}");
    auto& w=*c.site.wires.back();w.message(f.raw("players","[{\"id\":\"alice\"},{\"id\":\"bob\"}]").text());
    held->up=true;for(const auto& x:held->frames)w.message(x);held->frames.clear();c.loop.pump();
  };
  hi(b,"bob",bh);hi(a,"alice",ah);
  for(int i=0;i<4;++i){a.match->tick();b.match->tick();clock.pump();}
  const auto said=[](const Wire& w,const std::string& frame){for(const auto& s:w.sent)if(s==frame)return true;return false;};
  if(!roomRelays) {
    assert(a.phase()=="queue" && b.phase()=="queue");
    for(const auto& s:aw->sent)assert(str(value(s),"t")!="carrier" && s.find("\"relay\"")==std::string::npos);
    return;
  }
  assert(said(*aw,"{\"t\":\"msg\",\"d\":{\"k\":\"relay\",\"v\":\"1\"}}"));
  if(fault==MatchConfig::PeerFault::Drop) {
    assert(!a.askedType("directAttach") && !a.askedType("directOpen"));
    assert(a.phase()=="queue" && str(a.once("matchFailed"),"reason")=="link_no");
    assert(a.match->link(&a.calls)==0);
    return;
  }
  assert(!compare || !said(*aw,"{\"t\":\"carrier\",\"c\":\"relay\",\"why\":\"no_direct\"}"));
  assert(a.phase()=="matched" && b.phase()=="matched");
  assert(!a.askedType("matchFailed") && !b.askedType("matchFailed"));
  if(aDirect) assert(num(a.once("directClose"),"link")==1);
  else assert(!a.askedType("directClose"));
  assert(!b.askedType("directClose"));
  for(auto* copy:{&a,&b})
    assert(copy->take().find("OMC_SIGNED_TICKET="+matchHex(placement)+"\n")!=std::string::npos);
  if (compare) {
    assert(a.match->compared(num(a.status(),"comparison_id"),true)); clock.pump();
  }
  assert(said(*aw,R"({"t":"carrier","c":"relay","why":"no_direct"})"));
  const std::string hello="relayed packet";uint8_t got[1200];
  a.calls.send(a.calls.ctx,hello.data(),hello.size());a.match->tick();clock.pump();
  if(fault==MatchConfig::PeerFault::Silent) {
    assert(b.calls.read(b.calls.ctx,got,0)==0);
    b.calls.send(b.calls.ctx,"x",1);b.match->tick();clock.pump();
    assert(a.calls.read(a.calls.ctx,got,0)==0);
    return;
  }
  assert(b.calls.read(b.calls.ctx,got,0)==hello.size() && !std::memcmp(got,hello.data(),hello.size()));
  b.calls.send(b.calls.ctx,"x",1);b.match->tick();clock.pump();
  assert(a.calls.read(a.calls.ctx,got,0)==1 && got[0]=='x');
  // The restarted room welcomes us first. The same link carries packets once the peer is back.
  aw->drop();clock.pump();a.pass(10);
  assert(a.site.tickets==2 && a.site.wires.back()->url!=aw->url);
  assert(MatchTest::placement(*a.match)==placement);
  aw=a.site.wires.back();aw->forward=route(bw,bh,"alice");bw->forward=route(aw,ah,"bob");
  welcome(a,"alice","alice","[{\"id\":\"alice\"}]");
  for(const auto& log:a.site.logs) assert(log.find("other player left")==std::string::npos);
  aw->message(Object().str("t","players").raw("players",PLAYERS).text());clock.pump();
  a.calls.send(a.calls.ctx,"w",1);a.match->tick();clock.pump();
  assert(b.calls.read(b.calls.ctx,got,0)==1 && got[0]=='w');
  b.calls.send(b.calls.ctx,"z",1);b.match->tick();clock.pump();
  assert(a.calls.read(a.calls.ctx,got,0)==1 && got[0]=='z');
  // The other player leaves the room: the relayed link stops (its queued packet goes with it), so the driver ends
  // the match.
  b.calls.send(b.calls.ctx,"y",1);b.match->tick();clock.pump();
  aw->message("{\"t\":\"leave\",\"players\":[{\"id\":\"alice\"}]}");clock.pump();
  assert(a.calls.read(a.calls.ctx,got,0)==0);
}
// The matched status names the opponent as the room does ("opponent"); a room entry with no name gives "" (the game
// then shows its own, e.g. the HELLO name), and leaving the room forgets it.
void opponentName() {
  Clock clock;Copy a(clock,"alice"),b(clock,"bob");a.find();b.find();go(a,0);go(b,1);
  pair(a,b,"[{\"id\":\"alice\",\"name\":\"Ada\"},{\"id\":\"bob\"}]");
  assert(a.phase()=="matched" && b.phase()=="matched");
  char out[2048];
  assert(b.match->status(out,sizeof out)>0 && str(value(out),"opponent")=="Ada");
  assert(a.match->status(out,sizeof out)>0 && value(out).get("opponent") && str(value(out),"opponent").empty());
  b.take(); // a game that takes the ticket first still reads the name afterwards
  assert(b.match->status(out,sizeof out)>0 && str(value(out),"opponent")=="Ada");
  a.match->cancel();a.loop.pump();
  assert(a.match->status(out,sizeof out)>0 && !value(out).get("opponent"));
}
std::string field(const std::string& bytes,const std::string& key) {const auto at=bytes.find(key+"=");assert(at!=std::string::npos);const auto start=at+key.size()+1;return bytes.substr(start,bytes.find('\n',start)-start);}
// A fresh Find on the same attached game asks hello again. Check what the driver actually gets.
void repeatedFindName() {
  Clock clock; Copy a(clock,"left",true);
  a.host->line(R"(yg {"id":900,"type":"hello","game":"game","version":"v1"})"); clock.pump();
  a.delayHello=true;
  const auto play=[&](const std::string& fields) {
    Copy b(clock,"right",true);
    a.asked.clear(); a.site.wires.clear();
    a.find("queue",R"({"player_name":"Ignored"})");
    a.answer(a.once("hello"),Answer::good(
      R"({"started":"outside","host":"app","channel":1,"netBroker":{"mode":"internet","direct":{}},)"+fields+"}"));
    clock.pump();
    b.find(); go(a,0); go(b,1); pair(a,b);
    const auto name=field(a.take(),"OMC_PLAYER_NAME");
    a.calls.done(a.calls.ctx); a.calls.ctx=nullptr; a.pass(3000); // replenish the broker's open budget
    assert(a.phase()=="idle");
    return name;
  };
  const std::string first=R"("signedIn":true,"player":{"id":"p1","name":"Blue"},"nameShared":true)";
  const std::string waiting=R"("signedIn":true,"player":null)";
  assert(play(first)=="Blue");
  // A slow replacement page answers null even without playerPending once it already told a player.
  assert(play(waiting)=="Blue");
  assert(play(waiting+R"(,"playerPending":true)")=="Blue");
  assert(play(R"("signedIn":true)")=="Blue");
  assert(play(R"("signedIn":true,"player":{"id":"p1","name":"Player"},"playerPending":true)")=="Blue");
  assert(play(R"("signedIn":true,"player":{"id":"p1","name":""},"nameShared":true)")=="Blue");
  assert(play(R"("signedIn":true,"player":{"id":"p2","name":""},"nameShared":true)")=="Player");
  assert(play(R"("signedIn":true,"player":{"id":"p2","name":"Gold"},"nameShared":true)")=="Gold");
  assert(play(R"("signedIn":true,"player":{"id":"p2","name":"Gold"},"nameShared":false)")=="Player");
  assert(play(waiting)=="Player");
  assert(play(first)=="Blue");
  assert(play(R"("signedIn":false,"player":null)")=="Player");
  assert(play(waiting)=="Player");
  assert(play(first)=="Blue");
  a.match->disconnected();
  assert(play(waiting)=="Player");
  // A browser's player id can stay the same when its account changes.
  assert(play(first+R"(,"account":"one")")=="Blue");
  assert(play(waiting+R"(,"account":"one")")=="Blue");
  assert(play(waiting+R"(,"account":"two")")=="Player");
  assert(play(first+R"(,"account":"two")")=="Blue");
  a.match->line(R"(yg {"push":{"type":"signedOut"}})");
  assert(play(waiting+R"(,"account":"two")")=="Player");
}
// The first match after a start: Find's hello came before the app's page knew the player.
// An invitation the player didn't take up inside the game never ends the match it is in.
void heldInvite() {
  const std::string join=R"(yg {"push":{"type":"join","room":"ghijkl"}})";
  for (const bool app:{true,false}) {
    Clock clock; Copy a(clock,"alice",app), b(clock,"bob",app);
    a.find(); b.find(); go(a,0); go(b,1); pair(a,b);
    a.take(); b.take();
    assert(!a.status().get("invite"));
    const auto asked=a.asked.size(), wires=a.site.wires.size();
    a.match->line(R"(yg {"push":{"type":"join","room":"mnopqr"}})"); a.match->line(join); clock.pump();
    assert(a.phase()=="matched" && a.asked.size()==asked && a.site.wires.size()==wires && a.site.wires.back()->open);
    a.calls.send(a.calls.ctx,"packet",6); assert(a.channel->sent==1); // the link still carries the match
    const auto held=a.status();
    assert(held.get("invite") && str(*held.get("invite"),"room")=="ghijkl" && held.get("invite")->flag("guest")==false); // the newest one
    // It is still there once the match is over, and its options are a Find's.
    a.calls.done(a.calls.ctx); a.calls.ctx=nullptr; a.pass(100); a.pass(100);
    const auto after=a.status(); assert(str(after,"phase")=="idle" && after.get("invite"));
    a.asked.clear(); a.find("room",dump(*after.get("invite")).c_str());
    assert(str(a.once(app?"mpFriendRoom":"mpTicket"),"room")=="ghijkl" && !a.status().get("invite"));
    // Outside a match an invitation joins at once, as before.
    a.match->cancel(); clock.pump(); a.asked.clear();
    a.match->line(R"(yg {"push":{"type":"join","room":"stuvwx"}})"); clock.pump();
    assert(str(a.once(app?"mpFriendRoom":"mpTicket"),"room")=="stuvwx" && !a.status().get("invite"));
  }
}
// A held invite is a room code and one of the game's own modes, nothing else: it can't fill the game's buffer.
void heldInviteBounds() {
  Clock clock; Copy a(clock,"alice",true), b(clock,"bob",true);
  a.find(); b.find(); go(a,0); go(b,1); pair(a,b); a.take(); b.take();
  MatchConfig c; c.modes={{"singles","",2,2,1},{"teams","",4,4,2}};
  a.match->configure(c); clock.pump();
  const auto push=[&](const std::string& room,const std::string& mode){
    a.match->line("yg "+Object().raw("push",Object().str("type","join").str("room",room).str("inviteMode",mode).text()).text()+"\n"); clock.pump();
    char buf[1024]; assert(a.match->status(buf,sizeof buf)>0); return value(buf);
  };
  for (const auto& bad:{std::string(),std::string("abc"),std::string("abc/12"),std::string(64,'a'),std::string(13,'a'),std::string(5000,'a')})
    assert(!push(bad,"teams").get("invite"));
  auto s=push("GHIJKL","teams"); assert(str(*s.get("invite"),"room")=="ghijkl" && str(*s.get("invite"),"mode")=="teams");
  for (const auto& mode:{std::string(2000,'m'),std::string("else"),std::string()}) {
    s=push("mnopqr",mode); assert(str(*s.get("invite"),"room")=="mnopqr" && !s.get("invite")->get("mode"));
  }
  const auto request=a.match->resetSnapshot();
  assert(!a.status().get("invite"));
  a.match->leave(true,request); clock.pump();
  assert(!a.status().get("invite"));
  a.calls.done(a.calls.ctx); a.calls.ctx=nullptr;
}
void firstMatchName() {
  const auto play=[](const std::string& fields,const std::string& ticket,const std::string& arrived="") {
    Clock clock; Copy a(clock,"left",true), b(clock,"right",true);
    a.host->line(R"(yg {"id":900,"type":"hello","game":"game","version":"v1"})"); clock.pump();
    a.delayHello=true; a.site.ticketName=ticket;
    a.find();
    a.answer(a.once("hello"),Answer::good(
      R"({"started":"outside","host":"app","channel":1,"netBroker":{"mode":"internet","direct":{}},)"+fields+"}"));
    clock.pump();
    b.find(); go(a,0); go(b,1);
    if (!arrived.empty()) a.match->line(R"(yg {"push":{"type":"playerArrived","result":{"started":"outside","host":"app",)"+arrived+"}}}");
    pair(a,b);
    return field(a.take(),"OMC_PLAYER_NAME");
  };
  const std::string pending=R"("signedIn":true,"player":null,"playerPending":true)";
  assert(play(pending,"Blue")=="Blue");                 // the ticket names this seat, as the room does
  assert(play(pending,"Player")=="Player");             // the site made it neutral: the game may not have it
  assert(play(pending,"")=="Player");
  assert(play(pending,"  ")=="Player");
  assert(play(R"("signedIn":true,"player":{"id":"p1","name":"Gold"},"nameShared":true)","Blue")=="Gold");
  assert(play(R"("signedIn":true,"player":{"id":"p1","name":"Player"},"nameShared":false)","Blue")=="Player");
  const std::string gold=R"("signedIn":true,"player":{"id":"p1","name":"Gold"},"nameShared":true)";
  assert(play(pending,"",gold)=="Gold");                // the app says who it is during the search
  assert(play(pending,"Blue",R"("signedIn":true,"player":{"id":"p1","name":"Player"},"nameShared":false)")=="Player");
}
// The site's signed equivalence group rides the ticket as OMC_EQUIV, only when it is exactly valid.
void equivalence() {
  const std::string lo(64,'1'),mine(64,'f'),other(64,'e'); // each copy's own fingerprint is 64 'f'
  const auto run=[&](const std::string& equiv){
    Clock clock;Copy a(clock,"alice"),b(clock,"bob");a.find();b.find();go(a,0,equiv);go(b,1,equiv);pair(a,b);
    assert(a.phase()=="matched");return a.take();
  };
  const auto q=[](const std::string& t){return "\""+t+"\"";};
  const auto make=[&](const std::string& group,const std::vector<std::string>& tags,bool withGroup=true){
    std::string out="{";if(withGroup)out+="\"group\":"+q(group)+",";out+="\"tags\":[";
    for(size_t i=0;i<tags.size();++i)out+=(i?",":"")+q(tags[i]);return out+"]}";
  };
  assert(field(run(make(lo,{lo,mine})),"OMC_EQUIV")==lo+","+mine);
  std::vector<std::string> many;for(int i=0;i<23;++i){char h[3];std::snprintf(h,sizeof h,"%02x",i);many.push_back(std::string(h)+std::string(62,'0'));}
  many.push_back(mine);assert(field(run(make(many[0],many)),"OMC_EQUIV").size()==24*65-1);   // 24 tags: the most
  auto tooMany=many;tooMany.insert(tooMany.begin()+23,std::string(64,'d'));                    // 25 tags
  for (const auto& bad:{make(mine,{mine,lo}),        // not ascending
                        make(lo,{lo}),               // one build is no group
                        make(mine,{lo,mine}),        // group isn't the smallest
                        make(lo,{lo,mine},false),    // no group
                        make(lo,{lo,other}),         // our own build isn't in it
                        make(lo,{lo,std::string(64,'F')}), // upper case
                        make(tooMany[0],tooMany),
                        "{\"group\":"+q(lo)+",\"tags\":["+q(lo)+",7]}",
                        std::string("[]"),std::string()})
    assert(run(bad).find("OMC_EQUIV=")==std::string::npos);
}
void engineRelease() {
  // A room request has no random session field. Pin the old bytes even with a fingerprint.
  {
    Clock clock; Copy c(clock,"alice");
    c.find("room",R"({"room":"abcdef"})");
    assert(c.ticketLine==R"(yg {"id":4294967298,"type":"mpTicket","players":2,"mode":"unranked","ranked":false,"lobby":{"version":1,"minPlayers":2,"maxLocalPlayers":1,"compatibility":"test"},"omc_fingerprint":")"
           +std::string(64,'f')+"\",\"room\":\"abcdef\"}\n");
  }
  const auto file=MatchConfig::read(R"({"slug":"game","staging":true,"pool":"test","omc_engine_release":"0.9.47-RC"})",{});
  {
    Clock clock; Copy a(clock,"alice"),b(clock,"bob");
    a.match->configure(file); a.find();
    b.match->configure(MatchConfig::read(R"({"engine_release":"older"})",file));
    b.find("queue",R"({"engine_release":"0.9.47-RC"})");
    for (auto* c:{&a,&b}) {
      assert(str(c->once("mpTicket"),"omc_engine_release")=="0.9.47-RC");
      assert(c->site.tickets==1);
      for (const auto& r:c->site.requests) if (r.url.find("/api/multiplayer/ticket")!=std::string::npos)
        assert(str(value(r.body),"omc_engine_release")=="0.9.47-RC");
    }
    go(a,0);go(b,1);pair(a,b);
    assert(field(a.take(),"OMC_ENGINE_RELEASE")=="0.9.47-RC");
  }
  for (const auto& release:{std::string("!"),std::string(64,'~')}) {
    Clock clock; Copy c(clock,"alice"); c.match->configure(file);
    c.find("queue",Object().str("omc_engine_release",release).text().c_str());
    assert(str(c.once("mpTicket"),"omc_engine_release")==release);
  }
  for (const auto& raw:std::vector<std::string>{"null","42","\"\"",R"("a\nb")",R"("a\u0000b")",R"("a b")",
                                               R"("\u007f")",R"("\u00e9")",json::quote(std::string(65,'x'))}) {
    for (bool inFile:{false,true}) {
      Clock clock; Copy c(clock,"alice");
      auto options=Object().raw("engine_release",raw).text();
      c.match->configure(inFile?MatchConfig::read(options,file):file);
      c.match->find("queue",inFile?"{}":options);
      std::string phase,error,ticket;
      assert(c.match->next(phase,error,&c.calls,ticket,8192)==3 && c.asked.empty());
      assert(error.find("omc_engine_release")!=std::string::npos && error.find("1-64")!=std::string::npos);
    }
  }
}
void singlesBytes() {
  // Deterministic fake RNG and seat response. Compare the complete Find request,
  // every room handshake frame on both sockets, and both driver launch buffers.
  const auto trace=[](bool v4) {
    Clock clock;Copy a(clock,"alice"),b(clock,"bob");
    MatchConfig c;c.slug="game";c.profile="toy@0";c.staging=true;c.pool="test";
    c.modes={{"singles","",2,2,1},{"teams","",4,4,2}};
    if (v4) { c.issuerName="pool.example"; c.issuerKey=std::string(32,'x'); c.maxMinor=2; }
    for (auto* copy:{&a,&b}) {
      copy->fakeSeat=true;
      copy->match->configure(c);
      copy->find("queue",R"({"mode":"singles"})");
    }
    go(a,0);go(b,1);pair(a,b);
    std::vector<std::string> frames;
    for (auto* copy:{&a,&b}) {
      frames.push_back(copy->ticketLine);
      for(const auto& wire:copy->site.wires)
        frames.insert(frames.end(),wire->sent.begin(),wire->sent.end());
      frames.push_back(copy->take());
      assert(frames.back().rfind("OMC_SECRET=",0)==0);
    }
    return frames;
  };
  assert(trace(false)==trace(true));
}
void playerCounts() {
  MatchConfig base; base.slug="game"; base.staging=true; base.pool="test";
  const auto modes=MatchConfig::read(R"({"modes":[{"id":"unranked","players":2},
    {"id":"trio","players":3},{"id":"four","players":4,"minPlayers":3,"seatsPerComputer":3}]})",base);
  for (const auto& config:{base,modes}) {
    // Exact pre-change wire, including the envelope and field order. A room ticket has no random session field.
    Clock clock; Copy c(clock,"alice"); c.match->configure(config);
    c.find("room",R"({"room":"abcdef"})");
    assert(c.ticketLine==R"(yg {"id":4294967298,"type":"mpTicket","players":2,"mode":"unranked","ranked":false,"lobby":{"version":1,"minPlayers":2,"maxLocalPlayers":1,"compatibility":"test"},"room":"abcdef"})" "\n");
  }
  const auto check=[](const V& ticket,int total,int minimum,int capacity) {
    const auto* lobby=ticket.get("lobby");
    assert(num(ticket,"players")==total && lobby && num(*lobby,"minPlayers")==minimum && num(*lobby,"maxLocalPlayers")==capacity);
  };
  {
    Clock clock; Copy a(clock,"alice"),b(clock,"bob");
    for (auto* c:{&a,&b}) {
      c->match->configure(modes); c->find("queue",R"({"mode":"four","seats":2})");
      check(c->once("mpTicket"),4,3,3);
    }
    // Two machines, each with two local players. The driver's count is occupancy, not capacity.
    go(a,0); go(b,1); pair(a,b);
    assert(field(a.take(),"OMC_SEATS")=="2" && field(b.take(),"OMC_SEATS")=="2");
  }
  {
    Clock clock; Copy c(clock,"alice"); c.match->configure(modes);
    c.find("queue",R"({"mode":"trio","seats":2})");
    check(c.once("mpTicket"),3,3,2);
  }
  {
    Clock clock; Copy c(clock,"alice",true); c.match->configure(modes);
    c.find("invite",R"({"mode":"four"})");
    assert(num(c.once("mpFriend"),"players")==4 && str(c.once("mpFriend"),"mode")=="four");
    check(c.once("mpFriendRoom"),4,3,3);
  }
  {
    Clock clock; Copy c(clock,"alice"); c.match->configure(modes);
    c.find("friend",R"({"name":"bob","mode":"four","players":3})");
    check(c.once("mpTicket"),3,3,3);
  }
  {
    Clock clock; Copy c(clock,"alice");
    c.match->configure(MatchConfig::read(R"({"modes":[{"id":"unranked","players":8}],"seats":5})",base));
    c.find(); check(c.once("mpTicket"),8,8,5);
  }
  const auto refused=[](const MatchConfig& cfg,const char* options) {
    Clock clock; Copy c(clock,"alice"); c.match->configure(cfg); c.find("queue",options);
    char out[1024]; assert(c.match->status(out,sizeof out)>0);
    assert(str(value(out),"error")=="Couldn't read the match options.");
    assert(c.asked.empty() && c.site.requests.empty() && c.site.wires.empty());
  };
  for (auto options:{R"({"players":1})",R"({"players":9})",R"({"players":"2"})",R"({"seats":0})",
                     R"({"seats":3})",R"({"seats":1.5})",R"({"mode":"four","players":2})",
                     R"({"mode":"four","players":5})",R"({"mode":"four","seats":4})",
                     R"({"mode":"trio","players":2})",R"({"mode":"missing"})"})
    refused(modes,options);
  for (auto fields:{R"("players":1)",R"("players":9)",R"("players":3.5)",R"("players":3,"minPlayers":4)",
                    R"("players":4,"minPlayers":0)",R"("players":4,"seatsPerComputer":5)"})
    refused(MatchConfig::read(std::string(R"({"modes":[{"id":"unranked",)")+fields+"}]}",base),"{}");
}
void focusOnJoin() {
  // A join received after the caller's reset wins over the older post still in transit.
  for (bool pendingFind:{false,true}) {
    Clock clock;Copy a(clock,"alice");
    a.find();
    const auto pending=a.match->resetSnapshot(pendingFind);
    a.match->line(R"(yg {"push":{"type":"join","room":"abcdef"}})");
    if (pendingFind) MatchTest::postedQueue(*a.match,pending);
    else a.match->leave(true,pending);
    a.pass(1);
    assert(a.phase()=="room" && a.match->sameRoom("room",R"({"room":"abcdef"})"));
    // A later player action supersedes the invitation as usual.
    MatchTest::playerFind(*a.match);a.pass(1);
    assert(a.phase()=="queue" && !a.match->sameRoom("room",R"({"room":"abcdef"})"));
  }
  for (const std::string scenario:{"fresh","old","background","automatic","cancelled"}) {
    Clock clock;Copy a(clock,"alice"),b(clock,"bob");
    a.site.foreground=scenario!="background";
    if (scenario=="automatic") a.find();
    else MatchTest::playerFind(*a.match);
    a.pass(1);a.site.foreground=false;
    if (scenario=="old") a.pass(10000);
    b.find();go(a,0);go(b,1);pair(a,b);
    assert(!a.site.fronted);
    a.take();
    if (scenario=="cancelled") a.match->resetSnapshot();
    a.pass(1);a.pass(1);
    assert(a.site.fronted==(scenario=="fresh"?1:0));
  }
  Clock clock;Copy a(clock,"alice"),b(clock,"bob");
  a.match->line(R"(yg {"push":{"type":"join","room":"abcdef"}})");
  b.find("room",R"({"room":"abcdef"})");
  pair(a,b);a.take();a.pass(1);
  assert(a.site.fronted==1);
  a.match->line(R"(yg {"push":{"type":"join","room":"abcdef"}})");
  a.pass(1);
  assert(a.site.fronted==1);
}
void cupSets() {
  for (int n:{5,6,8,12,13})
    assert(ygonline::cupCode(std::string(n,'K'))==(n>=6 && n<=12));
  const char* guest=R"({"guest":true,"mode":"cup","pool":"omc-0:pplus-cup","cup":" kfq-bTx "})";
  const char* account=R"({"account":"auto","mode":"cup","pool":"omc-0:pplus-cup","cup":"KFQBTX"})";
  for (auto bad:{R"({"mode":"bo3","pool":"omc-0:pplus-bo3","cup":"KFQBTX"})",
                 R"({"mode":"cup","pool":"omc-0:pplus-cup"})",
                 R"({"mode":"cup","pool":"omc-0:pplus-cup","cup":"KFQ-BT1"})",
                 R"({"mode":"cup","pool":"omc-0:pplus-cup","cup":"KF#BTX"})",
                 R"({"mode":"cup","pool":"omc-0:pplus-bo3","cup":"KFQBTX"})"}) {
    Clock clock;Copy a(clock,"alice");a.find("queue",bad);
    assert(a.status().get("error") && a.asked.empty());
  }
  {
    Clock clock;Copy a(clock,"alice",true);a.site.accountSetCase="app";a.find("queue",account);
    assert(a.status().str("code")=="app_update_required" && a.site.tickets==0 && !a.askedType("playerSeat"));
  }
  for (bool saved:{false,true}) {
    Clock clock;Copy a(clock,"alice");a.site.cupCase="auto";a.site.accountSetCase="signed";
    if (!saved) a.site.secrets.clear();
    a.find("queue",R"({"account":"auto","guest":true,"mode":"cup","pool":"omc-0:pplus-cup","cup":"KFQBTX"})");
    assert(a.phase()=="queue" && a.askedType("mpTicket")==saved && a.askedType("omcQueue")!=saved);
    assert(a.status().str("identity")==(saved?"library":"guest"));
  }
  // A program the site doesn't know, or only stands a build in for, plays a cup with no build named.
  for (const std::string program:{"known","unknown","listing","replaced","busy","test"}) {
    Clock clock;Copy a(clock,"alice");a.site.cupCase="auto";a.site.accountSetCase=program=="listing"?program:"signed";
    if (program=="unknown") a.site.age={404,"{}"};
    if (program=="replaced") a.site.age={410,"{}"};
    if (program=="busy") a.site.age={503,"{}"};
    if (program=="test") a.site.accountSetCase.clear();
    a.find("queue",R"({"account":"auto","guest":true,"mode":"cup","pool":"omc-0:pplus-cup","cup":"KFQBTX"})");
    assert(!a.askedType("omcQueue") && !a.askedType("signIn"));
    if (program=="replaced" || program=="busy" || program=="test") {
      assert(a.phase()=="idle" && !a.site.tickets);
      assert(str(a.status(),"code")==(program=="replaced"?"build_replaced":program=="busy"?"busy":"search_unavailable"));
      continue;
    }
    assert(a.phase()=="queue" && a.site.tickets==1 && a.status().str("identity")=="library");
    const auto sent=std::find_if(a.site.requests.rbegin(),a.site.requests.rend(),[](const HttpRequest& r){
      return r.url.find("/api/multiplayer/ticket")!=std::string::npos;});
    const auto body=value(sent->body);
    assert(!sent->bearer.empty() && !body.get("build") && str(body,"slug")=="game" && str(body,"cup")=="KFQBTX");
    for (const char* key:{"native_build","copy_sha256"}) assert(bool(body.get(key))==(program=="known"));
    assert(!body.get("omc_engine_release"));
    if (program!="known") assert(!body.get("copy_version") && !body.get("copy_by"));
    assert(str(body,"omc_fingerprint")==std::string(64,'f') && str(*body.get("lobby"),"compatibility")=="omc-0:pplus-cup");
  }
  for (const std::string mode:{"unranked","bo3"}) for (const std::string program:{"unknown","listing"}) {
    Clock clock;Copy a(clock,"alice");a.site.accountSetCase=program=="listing"?program:"signed";
    if (program=="unknown") a.site.age={404,"{}"};
    a.find("queue",mode=="bo3"?R"({"account":"auto","mode":"bo3","pool":"omc-0:pplus-bo3"})":R"({"account":"auto"})");
    const bool through=mode=="unranked" && program=="listing";
    assert(a.site.tickets==through && a.phase()==(through?"queue":"idle"));
    assert(str(a.status(),"code")==(through?"":mode=="bo3"?"search_unavailable":"unknown_build"));
  }
  for (bool signedIn:{false,true}) for (const std::string why:{"missing","wrong-mode","cup_unknown","cup_early",
       "cup_over","cup_taken","cup_account","cup_same_key","cup_replaced","cup_wait","build_mismatch","update_required"}) {
    Clock clock;Copy a(clock,"alice");a.site.accountSetCase="signed";a.site.cupCase=why;
    a.find("queue",signedIn?account:guest);a.pass(61000);
    assert(a.phase()=="idle" && a.site.wires.empty() && a.site.tickets==1);
    assert(a.askedType("omcQueue")!=signedIn && a.askedType("mpTicket")==signedIn);
    assert(a.status().get("error") && a.status().str("code")==((why=="missing" || why=="wrong-mode")?
           (signedIn?"search_unavailable":"update_required"):why));
    if (why=="cup_wait") assert(num(a.status(),"retry_after")==60);
    if (why=="cup_unknown") assert(a.status().str("text")=="That match code isn't right. Check it and try again.");
    if (why=="cup_over") assert(a.status().str("error")=="This match is over.");
    if (why=="cup_same_key") assert(a.status().str("error")=="Both players are using the same copy of the game's player data. Each needs their own.");
    if (why=="cup_replaced") assert(a.status().str("error")=="Your code was replaced. Enter the new one.");
    for (const auto& line:a.site.logs) assert(line.find("KFQBTX")==std::string::npos);
  }
  for (const std::string scenario:{"app","resume","organizer","leave","wrong-match","bad-games","bad-wins","missing",
                                   "unsigned","malformed","oversized"}) {
    Clock clock;Copy a(clock,"alice",scenario=="app");
    a.site.accountSetCase="signed";a.site.cupCase=scenario=="app"?"app":"guest";
    const int best=scenario=="app"?3:5;
    a.site.cupLength=best;
    const bool resume=scenario=="resume";
    for (int round=0;round<=(resume?1:0);++round) {
      Copy b(clock,"bob");b.site.cupCase="guest";b.site.cupLength=best;
      const std::string id(32,round?'b':'a');
      const bool badTicket=scenario=="unsigned" || scenario=="malformed" || scenario=="oversized";
      const bool reject=badTicket || scenario=="wrong-match" || scenario=="bad-games" || scenario=="bad-wins" || scenario=="missing";
      for (auto* c:{&a,&b}) {
        c->find("queue",c->app?account:guest);
        const auto waiting=c->status();
        assert(waiting.str("text")=="Waiting for Blue" && waiting.get("cup")->str("match")=="round1");
        assert(num(*waiting.get("cup"),"bestOf")==best && !waiting.get("set"));
        const auto q=c->site.wires.back();
        q->message(Object().str("type","proposal").str("id",proposal).str("mode","cup").text());clock.pump();
        assert(value(q->sent.back()).str("type")=="accept");
        const auto access=b64(Object().str("p",c->site.player).str("g","game").str("m","cup").str("q","casual")
          .num("k",2).num("rn",1800001300).num("exp",1800009900).text())+".fixture";
        auto set=Object().str("id",id).num("bestOf",best).num("winsRequired",scenario=="bad-wins"?2:best/2+1)
          .num("expires",1800009900000LL);
        auto start=Object().str("t","go").str("proposal",proposal).str("room","abcdef").num("slot",c==&a?0:1)
          .str("ticket",access).raw("set",set.text());
        if (scenario!="unsigned") start.str("signedTicket",scenario=="malformed"?"!":
          omcBase64(scenario=="oversized"?std::string(1025,'x'):"placement"));
        auto cup=Object().str("match",scenario=="wrong-match"?"other":"round1")
          .raw("names",R"(["Red","Blue"])").raw("games",scenario=="bad-games"?"[0,0,0]":round?"[0,1]":"[]");
        if (round) cup.str("live","https://example.org/live/round1");
        if (round) start.num("now",1800000123456LL);
        if (scenario!="missing") start.raw("cup",cup.text());
        q->message(start.text());clock.pump();
        if (reject) {
          c->pass(60000);
          assert(c->phase()=="idle" && c->site.wires.size()==1 && c->site.tickets==1 && !c->status().get("set"));
          if (badTicket) assert(c->status().str("code")=="cup_ticket" &&
            c->status().str("error")=="YouGame couldn't verify this tournament match. Enter your code again.");
          break;
        }
      }
      if (reject) break;
      pair(a,b);
      assert(field(a.take(),"OMC_SIGNED_TICKET")==matchHex("placement"));
      assert(field(b.take(),"OMC_SIGNED_TICKET")==matchHex("placement"));
      auto w=a.site.wires.back();
      const auto view=a.status();
      assert(view.get("set")->object.size()==4 && view.get("set")->str("id")==id);
      assert(dump(*view.get("cup")->get("games"))==(round?"[0,1]":"[]") && !view.get("set")->get("games"));
      assert(str(*view.get("cup"),"live")== (round?"https://example.org/live/round1":""));
      assert(bool(view.get("cup")->get("now"))==(round==1) && (!round || view.get("cup")->integer("now",0,9000000000000LL)==1800000123456LL));
      if (resume && !round) {
        w->drop();a.pass(1);
        a.calls.done(a.calls.ctx);a.calls.ctx=nullptr;a.pass(1);
        for (const auto& wire:a.site.wires) for (const auto& text:wire->sent)
          assert(value(text).str("t")!="set-abort");
        continue;
      }
      if (scenario=="leave") {
        assert(a.match->setAbort(id.c_str()));a.pass(1);
        assert(value(w->sent.back()).str("t")=="set-abort");
        break;
      }
      int full[]={0,1,0,1,0},wrong[]={1,0,1,0,1};
      if (round) assert(!a.match->setReport(id.c_str(),wrong,5));
      assert(a.match->setReport(id.c_str(),full,best));a.pass(1);
      const auto report=value(w->sent.back());
      assert(report.str("t")=="set-report" && report.str("id")==id);
      assert(dump(*report.get("games"))==(best==3?"[0,1,0]":"[0,1,0,1,0]"));
      const bool organizer=scenario=="organizer";
      auto verdict=Object().str("t","set-result").str("id",id).str("status",organizer?"organizer":"confirmed");
      if (organizer) verdict.str("why","gone");
      w->message(verdict.text());a.pass(1);
      const auto result=a.status();
      assert(result.get("set_result")->str("status")== (organizer?"organizer":"confirmed"));
      if (organizer) assert(result.get("set_result")->str("why")=="gone");
    }
  }
}
// A match picked up again 16 minutes before Rooms ends it, on PCs whose own clock is hours off.
// The opponent's game doesn't start at first: this player goes on waiting, and the next go plays.
void cupReturns() {
  const std::string next(32,'c');
  for (const int64_t skew:{0,7200000,-7200000}) for (bool app:{false,true}) {
    Clock clock;clock.skew=skew;Copy a(clock,"alice",app),b(clock,"bob");
    a.site.accountSetCase="signed";a.site.cupCase=app?"app":"guest";b.site.cupCase="guest";
    a.find("queue",app?R"({"account":"auto","mode":"cup","pool":"omc-0:pplus-cup","cup":"KFQBTX"})":
                       R"({"guest":true,"mode":"cup","pool":"omc-0:pplus-cup","cup":"KFQBTX"})");
    b.find("queue",R"({"guest":true,"mode":"cup","pool":"omc-0:pplus-cup","cup":"KFQBTX"})");
    const auto q=a.site.wires.front();
    const auto start=[&](Copy& c,const std::string& offer,const std::string& id,int exp) {
      const auto queue=c.site.wires.front();
      queue->message(Object().str("type","proposal").str("id",offer).str("mode","cup").text());clock.pump();
      assert(value(queue->sent.back()).str("type")=="accept" && value(queue->sent.back()).str("proposal")==offer);
      const auto access=b64(Object().str("p",c.site.player).str("g","game").str("m","cup").str("q","casual")
        .num("k",2).num("rn",1800001300).num("exp",exp).text())+".fixture";
      const auto set=Object().str("id",id).num("bestOf",5).num("winsRequired",3).num("expires",1800001960000LL);
      const auto cup=Object().str("match","round1").raw("names",R"(["Red","Blue"])").raw("games","[0,1]");
      queue->message(Object().str("t","go").str("proposal",offer).str("room","abcdef").num("slot",&c==&a?0:1)
        .str("ticket",access).raw("set",set.text()).str("signedTicket",omcBase64("placement")).raw("cup",cup.text()).text());
      clock.pump();assert(c.phase()=="room" && dump(*c.status().get("cup")->get("games"))=="[0,1]");
    };
    start(a,proposal,std::string(32,'a'),1800002100);
    q->message(Object().str("type","cancelled").str("reason","didnt-start").str("proposal",proposal).text());clock.pump();
    const auto waiting=a.status();
    assert(a.phase()=="queue" && waiting.str("text")=="Waiting for Blue" && !waiting.get("set") && !waiting.get("error"));
    assert(waiting.get("cup")->str("match")=="round1" && num(*waiting.get("cup"),"bestOf")==5 && !waiting.get("cup")->get("games"));
    const std::string id(32,'b');
    start(a,next,id,1800002101);start(b,next,id,1800002101);
    pair(a,b);a.take();b.take();
    const auto w=a.site.wires.back();
    const int games[]={0,1,0,0};
    assert(a.match->setReport(id.c_str(),games,4));a.pass(1);
    const auto report=value(w->sent.back());
    assert(report.str("t")=="set-report" && report.str("id")==id && dump(*report.get("games"))=="[0,1,0,0]");
    a.calls.done(a.calls.ctx);a.calls.ctx=nullptr;a.pass(1);
    assert(a.phase()=="matched");
    w->message(Object().str("t","set-result").str("id",id).str("status","confirmed").text());a.pass(1);
    assert(a.phase()=="idle" && str(*a.status().get("set_result"),"status")=="confirmed");
  }
}
// A best of five that both players have started.
const char* const CUP_GUEST=R"({"guest":true,"mode":"cup","pool":"omc-0:pplus-cup","cup":"KFQBTX"})";
const char* const CUP_SIGNED=R"({"account":"auto","mode":"cup","pool":"omc-0:pplus-cup","cup":"KFQBTX"})";
// One seat's way to the other in a room that carries the match. A seat gets nothing before its welcome.
struct Carrier {
  std::weak_ptr<Wire> to;
  std::string from;
  bool up=false;
  std::vector<std::string> waiting;
};
std::shared_ptr<Carrier> carry(const std::shared_ptr<Wire>& from,const std::shared_ptr<Wire>& to,const std::string& name,bool up=false) {
  auto carrier=std::make_shared<Carrier>();carrier->to=to;carrier->from=name;carrier->up=up;
  from->forward=[carrier](const std::string& text) {
    const auto v=value(text);
    std::string out;
    if (str(v,"t")=="msg") out=Object().str("t","msg").str("from",carrier->from).raw("d",dump(*v.get("d"))).text();
    if (str(v,"t")=="omc") out=Object().str("t","omc").str("from",carrier->from).str("d",str(v,"d")).text();
    if (out.empty()) return;
    if (!carrier->up) carrier->waiting.push_back(out);
    else if (auto wire=carrier->to.lock()) wire->message(out);
  };
  return carrier;
}
void carriedWelcome(Copy& c,const std::string& me) {
  c.site.wires.back()->message(Object().str("t","welcome").str("me",me).str("host","alice")
    .raw("room",R"({"code":"abcdef","omc":{"fps":150,"bps":327680,"chars":2048}})").raw("players",PLAYERS).text());
}
void carriedPair(Copy& a,Copy& b) {
  const auto aw=a.site.wires.back(),bw=b.site.wires.back();
  const auto toBob=carry(aw,bw,"alice"),toAlice=carry(bw,aw,"bob");
  for (auto* c:{&b,&a}) {
    const auto& way=c==&a?toAlice:toBob;
    carriedWelcome(*c,c==&a?"alice":"bob");
    way->up=true;
    for (const auto& text:std::exchange(way->waiting,{})) c->site.wires.back()->message(text);
    c->loop.pump();
  }
  for (int i=0;i<4;++i) { a.match->tick();b.match->tick();a.loop.pump(); }
  assert(a.phase()=="matched" && b.phase()=="matched" && !a.askedType("directClose"));
}
void cupMatch(Copy& a,Copy& b,const std::string& id,bool carried=false,bool own=false) {
  if (carried) a.direct=b.direct=false;
  a.site.accountSetCase="signed";a.site.cupCase=a.app || own?"app":"guest";b.site.cupCase="guest";
  a.find("queue",a.app || own?CUP_SIGNED:CUP_GUEST);b.find("queue",CUP_GUEST);
  for (auto* c:{&a,&b}) {
    const auto q=c->site.wires.front();
    q->message(Object().str("type","proposal").str("id",proposal).str("mode","cup").text());c->loop.pump();
    const auto access=b64(Object().str("p",c->site.player).str("g","game").str("m","cup").str("q","casual")
      .num("k",2).num("rn",1800001300).num("exp",1800009900).text())+".fixture";
    const auto set=Object().str("id",id).num("bestOf",5).num("winsRequired",3).num("expires",1800009900000LL);
    const auto cup=Object().str("match","round1").raw("names",R"(["Red","Blue"])").raw("games","[]");
    q->message(Object().str("t","go").str("proposal",proposal).str("room","abcdef").num("slot",c==&a?0:1)
      .str("ticket",access).raw("set",set.text()).str("signedTicket",omcBase64("placement")).raw("cup",cup.text()).text());
    c->loop.pump();
  }
  if (carried) carriedPair(a,b); else pair(a,b);
  a.take();b.take();
}
// The room can hand a set to the organizer before this player's own report went out, such as when both lost their
// connection at the end. The report still goes to them, once.
void cupOrganizer() {
  const std::string id(32,'b');
  const int games[]={0,1,0,0};
  for (bool app:{false,true}) for (const std::string scenario:{"open","returns","find","unfinished"}) {
    Clock clock;Copy a(clock,"alice",app),b(clock,"bob");
    cupMatch(a,b,id);
    const auto first=a.site.wires.back();
    const auto verdict=Object().str("t","set-result").str("id",id).str("status","organizer").str("why","gone").text();
    const auto reports=[&]{
      int n=0;
      for (const auto& w:a.site.wires) for (const auto& text:w->sent) {
        const auto f=value(text);
        assert(f.str("t")!="set-abort");
        if (f.str("t")!="set-report") continue;
        assert(w->url==first->url && f.str("id")==id && dump(*f.get("games"))=="[0,1,0,0]" && !str(f,"sig").empty());
        ++n;
      }
      return n;
    };
    const auto done=[&]{a.calls.done(a.calls.ctx);a.calls.ctx=nullptr;};
    if (scenario=="open" || scenario=="unfinished") {
      first->message(verdict);a.pass(1);
      assert(a.phase()=="matched" && str(*a.status().get("set_result"),"status")=="organizer" && reports()==0);
      if (scenario=="open") {
        assert(a.match->setReport(id.c_str(),games,4));a.pass(1);
        assert(reports()==1 && a.match->setReport(id.c_str(),games,4));
        a.pass(6000);
      }
      done();a.pass(1);
      assert(a.phase()=="idle" && str(*a.status().get("set_result"),"status")=="organizer");
      assert(reports()==(scenario=="open"?1:0));
      continue;
    }
    first->drop();clock.pump();
    assert(a.match->setReport(id.c_str(),games,4));
    done();
    if (scenario=="find") a.find("queue",app?CUP_SIGNED:CUP_GUEST);
    std::shared_ptr<Wire> room;
    for (int i=0;i<20 && !room;++i) {
      a.pass(500);
      for (const auto& w:a.site.wires) if (w!=first && w->open && w->url==first->url) room=w;
    }
    assert(room && reports()==0);
    room->message(verdict);a.pass(1);
    assert(reports()==0 && room->open);
    room->message(Object().str("t","welcome").str("me","alice").str("host","alice").raw("players",PLAYERS).text());a.pass(1);
    assert(reports()==1);
    a.pass(6000);
    const auto opened=a.site.wires.size();
    // The detached report is expiring. The replacement search is still connected.
    if (scenario=="find") for (const auto& wire:a.site.wires)
      if (wire->open && wire->url.find("accept=1")!=std::string::npos) wire->message(R"({"t":"pong"})");
    a.pass(120000);
    assert(reports()==1 && !room->open && a.site.wires.size()==opened && MatchTest::outstanding(*a.match)==0);
    assert(a.phase()==(scenario=="find"?"queue":"idle"));
    if (scenario=="returns") assert(str(*a.status().get("set_result"),"status")=="organizer");
  }
}
// The connection goes again right after a late report. Rooms keeps the first report of a seat, so the same one may
// come twice, but never a different one, and nothing keeps knocking afterwards.
void cupSecondDrop() {
  const std::string id(32,'b');
  const int games[]={0,1,0,0};
  for (bool app:{false,true}) for (bool background:{false,true}) for (bool decided:{false,true}) {
    Clock clock;Copy a(clock,"alice",app),b(clock,"bob");
    cupMatch(a,b,id);
    std::vector<std::shared_ptr<Wire>> rooms={a.site.wires.back()};
    const auto verdict=Object().str("t","set-result").str("id",id).str("status","organizer").str("why","gone").text();
    const auto reports=[&]{
      std::vector<std::string> out;
      for (const auto& w:a.site.wires) for (const auto& text:w->sent) {
        assert(str(value(text),"t")!="set-abort");
        if (str(value(text),"t")=="set-report") out.push_back(text);
      }
      for (const auto& text:out) assert(text==out[0]);
      return out.size();
    };
    const auto back=[&]{
      for (int i=0;i<40;++i) {
        a.pass(500);
        for (const auto& w:a.site.wires)
          if (w->open && w->url==rooms[0]->url && std::find(rooms.begin(),rooms.end(),w)==rooms.end()) {
            rooms.push_back(w);
            w->message(Object().str("t","welcome").str("me","alice").str("host","alice").raw("players",PLAYERS).text());
            clock.pump();
            return true;
          }
      }
      return false;
    };
    if (decided) { rooms[0]->message(verdict);a.pass(1); }
    rooms[0]->drop();clock.pump();
    assert(a.match->setReport(id.c_str(),games,4));
    a.calls.done(a.calls.ctx);a.calls.ctx=nullptr;
    if (background) a.find("queue",app?CUP_SIGNED:CUP_GUEST);
    assert(reports()==0 && back() && reports()==1);
    rooms[1]->drop();clock.pump();
    if (!decided) {
      assert(back() && reports()==2);
      rooms[2]->message(verdict);
    }
    a.pass(1);a.pass(1);
    const auto opened=a.site.wires.size();
    if (background) for (const auto& wire:a.site.wires)
      if (wire->open && wire->url.find("accept=1")!=std::string::npos) wire->message(R"({"t":"pong"})");
    a.pass(120000);
    assert(a.site.wires.size()==opened && reports()==size_t(decided?1:2) && MatchTest::outstanding(*a.match)==0);
    assert(a.phase()==(background?"queue":"idle") && !a.status().get("error"));
    if (background) assert(!a.status().get("set_result"));
    else assert(str(*a.status().get("set_result"),"status")=="organizer");
  }
}
// The next player on this PC signs in before the first one's report could go out.
void cupNextPlayer() {
  const std::string id(32,'b');
  const int games[]={0,1,0,0};
  Clock clock;Copy a(clock,"alice",true),b(clock,"bob");
  cupMatch(a,b,id);
  const auto first=a.site.wires.back();
  first->drop();clock.pump();
  a.site.refuseRooms=503;
  assert(a.match->setReport(id.c_str(),games,4));
  a.calls.done(a.calls.ctx);a.calls.ctx=nullptr;
  a.find("queue",CUP_SIGNED);
  assert(MatchTest::outstanding(*a.match)==1);
  a.match->leave(true);clock.pump();
  a.host->line(R"(yg {"id":9001,"type":"signOut"})");clock.pump();
  a.site.player="carol";
  a.host->line(R"(yg {"id":9002,"type":"signIn"})");
  for (int i=0;i<4;++i) a.pass(3000);
  assert(a.site.signedIn);
  // The first player's code isn't theirs, and their own search says nothing about the first player's set.
  const auto usual=a.site.cupCase;
  a.site.cupCase="cup_account";a.site.cupWords="Other account.";
  a.find("queue",CUP_SIGNED);
  assert(a.phase()=="idle" && str(a.status(),"code")=="cup_account" && !a.status().get("set_result"));
  a.site.cupCase=usual;a.site.cupWords.clear();
  a.find("queue",CUP_SIGNED);
  assert(a.phase()=="queue");
  const auto search=a.site.wires.back();
  assert(search->url!=first->url && search->url.find(b64(R"({"p":"carol")").substr(0,16))!=std::string::npos);
  a.site.refuseRooms=0;
  // Signing out ended the first player's room access. Their report never goes out from another account.
  // Keep the new player's queue alive throughout the old report's retry window.
  for (int i=0;i<160;++i) {
    if (i%20==0) search->message(R"({"t":"pong"})");
    a.pass(500);
  }
  for (const auto& w:a.site.wires) {
    assert(w==first || w->url!=first->url || !w->open);
    for (const auto& text:w->sent) assert(str(value(text),"t")!="set-report");
  }
  assert(search->open && a.phase()=="queue" && !a.status().get("set_result") && !a.status().get("error"));
  assert(MatchTest::outstanding(*a.match)==0); // no ticket is left, so nothing keeps trying
}
// The sign-in ends without the player choosing it. The set's own ticket still returns to its room, and only there.
void setTickets() {
  const std::string id(32,'b'),hello=R"(yg {"id":9001,"type":"hello","game":"game","version":"v1"})";
  const std::string saved="https://staging.yougame.co/game";
  const char* const gone="The match room is gone. Enter your code again or check your bracket.";
  const int games[]={0,1,0,0};
  for (const std::string end:{"expired","account","read","chosen"}) for (bool waiting:{false,true})
  for (int refused:{0,401,404,403,409}) {
    Clock clock;Copy a(clock,"alice"),b(clock,"bob");
    cupMatch(a,b,id,false,true);
    const auto first=a.site.wires.back();
    const auto rooms=[&]{
      size_t n=0;
      for (const auto& w:a.site.wires) n+=w->url.find("/room/")!=std::string::npos;
      return n;
    };
    const auto reports=[&]{
      int n=0;
      for (const auto& w:a.site.wires) for (const auto& text:w->sent) {
        const auto f=value(text);
        assert(f.str("t")!="set-abort");
        if (f.str("t")!="set-report") continue;
        assert(w->url==first->url && f.str("id")==id && dump(*f.get("games"))=="[0,1,0,0]");
        ++n;
      }
      return n;
    };
    const auto done=[&]{a.calls.done(a.calls.ctx);a.calls.ctx=nullptr;};
    const auto signedIn=[&]{
      a.game.clear();a.host->line(hello);clock.pump();
      for (const auto& line:a.game) if (line.find("\"re\":9001")!=std::string::npos)
        return value(line.substr(3)).get("result")->flag("signedIn")==true;
      assert(false);return false;
    };
    assert(rooms()==1 && str(a.status(),"phase")=="matched");
    a.site.refuseRooms=503;
    if (waiting) { first->drop();clock.pump(); }
    if (waiting) {
      // The report waits in the background while the player does something else.
      assert(a.match->setReport(id.c_str(),games,4));
      done();a.match->leave(true);a.pass(1);
      assert(a.phase()=="idle" && MatchTest::outstanding(*a.match)==1);
    }
    if (end=="expired") {
      a.site.revoked=true;a.pass(3700000);
      a.host->line(R"(yg {"id":9002,"type":"mpTicket","players":2,"mode":"unranked"})");clock.pump();
      assert(a.site.secrets[saved].empty() && !signedIn());
    } else if (end=="account") {
      a.site.player="carol";
      a.site.secrets[saved]=Object().str("refresh","other").str("client","fixture").str("id","u-carol").str("name","carol").text();
      assert(signedIn());
    } else if (end=="read") {
      // One failed read ends the sign-in here, and it comes back by itself. The saved one is never cleared.
      const auto before=a.site.secrets[saved];
      a.site.failReads=1;signedIn();
      assert(!a.site.failReads && a.site.secrets[saved]==before && signedIn());
    } else {
      a.host->line(R"(yg {"id":9003,"type":"signOut"})");clock.pump();
      assert(a.site.secrets[saved].empty());
    }
    if (!waiting) {
      // The match itself goes on, on its open connection.
      assert(first->open && a.phase()=="matched");
      first->drop();clock.pump();
    }
    // A connection that is only down keeps trying.
    const auto tried=rooms();
    a.pass(1000);for (int i=0;i<130;++i) a.pass(1000);
    if (end=="chosen") {
      assert(rooms()==tried && MatchTest::outstanding(*a.match)==0);
      if (!waiting) { assert(a.phase()=="matched");done();a.pass(1); }
      assert(a.phase()=="idle" && str(a.status(),"code")=="cup_over" && str(a.status(),"error")==gone && reports()==0);
      continue;
    }
    assert(rooms()>tried && !a.status().get("error"));
    // The kept ticket opens nothing but this set's room.
    const auto ticket=first->url.substr(first->url.find("ticket=")+7);
    for (const std::string more:{"",R"(,"accept":true)",R"(,"room":"zzzzzz")"}) {
      const auto n=a.site.wires.size();
      a.game.clear();
      a.host->line("yg {\"id\":9004,\"type\":\"netOpen\",\"ticket\":\""+ticket.substr(0,ticket.find('&'))+"\""+more+"}");
      assert(a.site.wires.size()==n && a.game.size()==1 && a.game[0].find("no_ticket")!=std::string::npos);
    }
    // Nor a new search, with the ticket the first one began with.
    {
      const auto queue=a.site.wires.front()->url;
      const auto old=queue.substr(queue.find("ticket=")+7);
      const auto n=a.site.wires.size();
      a.game.clear();
      a.host->line("yg {\"id\":9006,\"type\":\"netOpen\",\"accept\":true,\"ticket\":\""+old.substr(0,old.find('&'))+"\"}");
      assert(a.site.wires.size()==n && a.game.size()==1 && a.game[0].find("no_ticket")!=std::string::npos);
    }
    if (refused==403 || refused==409) {
      // Neither says that the room or the ticket is over, so the set keeps trying.
      a.site.refuseRooms=refused;
      const auto before=rooms();
      for (int i=0;i<140;++i) a.pass(1000);
      assert(rooms()>before+1 && !a.status().get("error"));
      assert(waiting?MatchTest::outstanding(*a.match)==1:a.phase()=="matched");
    } else if (refused) {
      // The ticket is over at the first 401. A missing room must stay missing. The player reads why.
      a.site.refuseRooms=refused;
      const auto before=rooms();
      for (int i=0;i<140;++i) a.pass(1000);
      const auto after=rooms();
      assert(refused==401?after==before+1:after>before+1);
      for (int i=0;i<140;++i) a.pass(1000);
      assert(rooms()==after);
      if (!waiting) { assert(a.phase()=="matched");done();a.pass(1); }
      assert(a.phase()=="idle" && str(a.status(),"code")=="cup_over" && str(a.status(),"error")==gone);
      assert(reports()==0 && MatchTest::outstanding(*a.match)==0);
      continue;
    }
    if (!waiting) { assert(a.match->setReport(id.c_str(),games,4));done(); }
    a.site.refuseRooms=0;
    std::shared_ptr<Wire> room;
    for (int i=0;i<140 && !room;++i) {
      a.pass(500);
      for (const auto& w:a.site.wires) if (w!=first && w->open && w->url==first->url) room=w;
    }
    assert(room && reports()==0);
    room->message(Object().str("t","welcome").str("me","alice").str("host","alice").raw("players",PLAYERS).text());a.pass(1);
    assert(reports()==1);
    room->message(Object().str("t","set-result").str("id",id).str("status","confirmed").text());a.pass(1);a.pass(1);
    assert(a.phase()=="idle" && !a.status().get("error") && MatchTest::outstanding(*a.match)==0);
    // The set is finished, and so is its ticket.
    const auto n=a.site.wires.size();
    a.game.clear();
    a.host->line("yg {\"id\":9005,\"type\":\"netOpen\",\"room\":\"abcdef\",\"ticket\":\""+ticket.substr(0,ticket.find('&'))+"\"}");
    a.pass(120000);
    assert(a.site.wires.size()==n && reports()==1 && a.game.size()>=1 && a.game[0].find("no_ticket")!=std::string::npos);
    for (const auto& line:a.site.logs) assert(line.find(ticket.substr(0,ticket.find('&')))==std::string::npos);
    // The next player's own search never carries the first one's.
    if (end=="account") {
      a.find("queue",CUP_SIGNED);
      const auto search=a.site.wires.back();
      assert(a.phase()=="queue" && search->url.find(b64(R"({"p":"carol")").substr(0,16))!=std::string::npos);
      for (const auto& text:search->sent) assert(str(value(text),"t")!="set-report");
    }
  }
}
// The room itself carries the match here, so without it neither player can play on.
void cupCarried() {
  const std::string id(32,'b');
  for (bool app:{false,true}) for (int refused:{0,401,404}) {
    Clock clock;Copy a(clock,"alice",app),b(clock,"bob");
    cupMatch(a,b,id,true);
    const auto first=a.site.wires.back(),other=b.site.wires.back();
    uint8_t got[1200];
    const auto passes=[&]{
      a.calls.send(a.calls.ctx,"w",1);a.match->tick();clock.pump();
      const bool there=b.calls.read(b.calls.ctx,got,0)==1 && got[0]=='w';
      b.calls.send(b.calls.ctx,"z",1);b.match->tick();clock.pump();
      return there && a.calls.read(a.calls.ctx,got,0)==1 && got[0]=='z';
    };
    assert(passes());
    a.site.refuseRooms=refused;
    first->drop();clock.pump();
    if (!refused) {
      // Back in time: the same link goes on.
      a.pass(500);
      const auto room=a.site.wires.back();
      assert(room!=first && room->url==first->url);
      carry(room,other,"alice",true);carry(other,room,"bob",true);
      carriedWelcome(a,"alice");clock.pump();
      assert(passes() && a.phase()=="matched");
      continue;
    }
    for (int i=0;i<20;++i) a.pass(1000);
    a.calls.send(a.calls.ctx,"w",1);a.match->tick();clock.pump();
    assert(a.calls.read(a.calls.ctx,got,0)==0 && b.calls.read(b.calls.ctx,got,0)==0);
    // The driver notices the silence and lets go. The player reads why.
    assert(a.phase()=="matched");
    a.calls.done(a.calls.ctx);a.calls.ctx=nullptr;a.pass(1);
    assert(a.phase()=="idle" && str(a.status(),"code")=="cup_over" && !a.status().get("set_result"));
    assert(str(a.status(),"error")=="The match room is gone. Enter your code again or check your bracket.");
    const auto opened=a.site.wires.size();
    a.pass(120000);assert(a.site.wires.size()==opened);
  }
}
// However a tournament match ended, the player reads which way it was. The site's sentence comes first.
void cupEndings() {
  const std::string id(32,'b'), gone="The match room is gone. Enter your code again or check your bracket.";
  std::string accents;for (int i=0;i<150;++i) accents+="\xc3\xa9";
  const std::pair<std::string,std::string> said[]={
    {"You won this match.","You won this match."}, {"The organizer will decide this match.","The organizer will decide this match."},
    {"You lost\nthis\x01 match.\x7f ","You lost this match."}, {accents,accents.substr(0,200)},
    {"","This match is over."}, {" \x02 ","This match is over."}, {"<b>Won</b>","This match is over."}};
  for (bool app:{false,true}) for (const auto& [words,shown]:said) for (bool waiting:{false,true}) {
    Clock clock;Copy a(clock,"alice",app);
    a.site.accountSetCase="signed";a.site.cupCase=app?"app":"guest";
    if (!waiting) { a.site.cupCase="cup_over";a.site.cupWords=words; }
    if (!waiting && app && words.empty()) continue; // the fixture's app knows tournaments by these words
    a.find("queue",app?CUP_SIGNED:CUP_GUEST);
    if (waiting) {
      assert(a.phase()=="queue");
      a.site.wires.back()->message((words.empty()?Object():Object().str("error",words)).str("t","search-error").str("code","cup_over").text());
      a.pass(1);
    }
    assert(a.phase()=="idle" && str(a.status(),"code")=="cup_over" && str(a.status(),"error")==shown);
    a.pass(60000);assert(a.site.tickets==1);
  }
  for (const auto& [code,shown]:std::map<std::string,std::string>{
         {"cup_same_key","Both players are using the same copy of the game's player data. Each needs their own."},
         {"cup_replaced","Your code was replaced. Enter the new one."}}) {
    Clock clock;Copy a(clock,"alice");a.site.cupCase="guest";a.find("queue",CUP_GUEST);
    a.site.wires.back()->message(Object().str("t","search-error").str("code",code).text());a.pass(1);
    assert(a.phase()=="idle" && str(a.status(),"code")==code && str(a.status(),"error")==shown);
  }
  const int games[]={0,1,0,0};
  for (bool app:{false,true}) for (int refused:{401,404})
  for (const std::string scenario:{"reported","pending","playing","again","cancel","organizer","back","hours","background","background-gone"}) {
    Clock clock;Copy a(clock,"alice",app),b(clock,"bob");
    cupMatch(a,b,id);
    const auto first=a.site.wires.back();
    const auto verdict=[&](const char* status){return Object().str("t","set-result").str("id",id).str("status",status).text();};
    const auto done=[&]{a.calls.done(a.calls.ctx);a.calls.ctx=nullptr;};
    const auto reports=[&]{
      int n=0;
      for (const auto& w:a.site.wires) for (const auto& text:w->sent) {
        assert(str(value(text),"t")!="set-abort");
        n+=str(value(text),"t")=="set-report";
      }
      return n;
    };
    const auto wait=[&](int seconds){while (seconds--) a.pass(1000);};
    const bool background=scenario.rfind("background",0)==0;
    if (scenario=="pending") {
      assert(a.match->setReport(id.c_str(),games,4));a.pass(1);
      first->message(verdict("pending"));a.pass(1);
      assert(reports()==1 && str(*a.status().get("set_result"),"status")=="pending");
    }
    if (scenario=="organizer") { first->message(verdict("organizer"));a.pass(1); }
    a.site.refuseRooms=scenario=="hours"?503:refused;
    first->drop();clock.pump();
    if (scenario=="playing" || scenario=="again" || scenario=="cancel") {
      // The game itself still runs on its own link, so nothing cuts it off.
      wait(20);
      assert(a.phase()=="matched" && !a.status().get("error") && !a.match->setReport(id.c_str(),games,4));
      if (scenario=="cancel") { a.match->leave(true);a.pass(1); }
      else done();
      if (scenario=="again") a.find("queue",app?CUP_SIGNED:CUP_GUEST);
      a.pass(1);
      assert(a.phase()==(scenario=="again"?"queue":"idle"));
      if (scenario=="playing") assert(str(a.status(),"code")=="cup_over" && str(a.status(),"error")==gone);
      else assert(!a.status().get("error"));
      continue;
    }
    if (scenario!="pending" && scenario!="organizer") assert(a.match->setReport(id.c_str(),games,4));
    done();
    if (background) {
      // The report is still on its way when the player enters the code again. The site already knows who won.
      a.site.cupCase="cup_over";a.site.cupWords="You won this match.";
      if (scenario=="background") a.site.refuseRooms=0;
      a.find("queue",app?CUP_SIGNED:CUP_GUEST);
      std::shared_ptr<Wire> room;
      for (int i=0;i<80 && !room;++i) {
        a.pass(500);
        for (const auto& w:a.site.wires) if (w!=first && w->open && w->url==first->url) room=w;
      }
      if (room) {
        room->message(Object().str("t","welcome").str("me","alice").str("host","alice").raw("players",PLAYERS).text());a.pass(1);
        assert(reports()==1);
        room->message(verdict("confirmed"));a.pass(1);a.pass(1);
      }
      assert(bool(room)==(scenario=="background") && reports()==(room?1:0) && MatchTest::outstanding(*a.match)==0);
      assert(a.phase()=="idle" && str(a.status(),"code")=="cup_over" && str(a.status(),"error")=="You won this match.");
      continue;
    }
    if (scenario=="back") {
      // One bad answer alone doesn't end it. The verdict comes after the reconnect.
      wait(4);a.site.refuseRooms=0;a.pass(2000);
      const auto room=a.site.wires.back();assert(room->open && room->url==first->url);
      room->message(Object().str("t","welcome").str("me","alice").str("host","alice").raw("players",PLAYERS).text());a.pass(1);
      assert(reports()==1);
      room->message(verdict("confirmed"));a.pass(1);
      assert(a.phase()=="idle" && !a.status().get("error") && str(*a.status().get("set_result"),"status")=="confirmed");
      continue;
    }
    if (scenario=="hours") { wait(20);assert(a.phase()=="matched");a.pass(10800000); }
    wait(20);
    const auto end=a.status();
    assert(a.phase()=="idle");
    if (scenario=="organizer") assert(!end.get("error") && str(*end.get("set_result"),"status")=="organizer");
    else assert(str(end,"code")=="cup_over" && str(end,"error")==gone && !end.get("set_result"));
    const auto opened=a.site.wires.size();
    a.pass(120000);assert(a.site.wires.size()==opened && a.site.tickets==1);
  }
}
void rankedSets() {
  const char* id="00112233445566778899aabbccddeeff";
  const auto info=Object().str("id",id).num("bestOf",3).num("winsRequired",2).num("expires",1800005400000LL).text();
  auto frames=[](const std::shared_ptr<Wire>& w,const char* kind) {
    std::vector<std::string> out;
    for (const auto& line:w->sent) if (str(value(line),"t")==kind) out.push_back(line);
    return out;
  };
  for (const auto* target:{R"({"mode":"custom"})",R"({"mode":"bo3"})"}) {
    // No mode echo on the signed-in route, even on renewal. A similarly
    // named pool in another game does not opt in to this protocol.
    Clock clock;Copy a(clock,"alice"),b(clock,"bob");
    a.find("queue",target);b.find("queue",target);
    go(a,0,"","","","false");go(b,1);pair(a,b);a.take();
    assert(!a.status().get("set"));a.site.wires.back()->drop();a.pass(10);
    assert(a.site.wires.size()==3 && a.site.tickets==2);welcome(a,"alice");a.pass(21000);
    assert(a.phase()=="matched");
  }
  {
    // An app relay may still answer after the local host was replaced.
    Clock clock;Copy a(clock,"alice",true);a.delaySocket=true;
    MatchTest::openAppDelivery(*a.match);a.pass(1);
    const auto request=a.once("netOpen");
    a.match->retireBroker();
    a.answer(request,Answer::good(R"({"conn":77})"));
    assert(num(a.once("netClose"),"conn")==77);
  }
  {
    // Two completed sets, both verdicts delayed. Rotate through the real
    // broker before either report has been acknowledged.
    Clock clock;Copy a(clock,"alice");
    const char* options=R"({"guest":true,"mode":"bo3","pool":"omc-0:pplus-bo3"})";
    std::vector<std::shared_ptr<Wire>> rooms;
    const std::string ids[]={id,std::string(32,'b')};
    a.find("queue",options);
    for (int i=0;i<2;++i) {
      Copy b(clock,"bob");b.find("queue",options);
      const auto set=Object().str("id",ids[i]).num("bestOf",3).num("winsRequired",2).num("expires",1800005400000LL).text();
      for (Copy* c:{&a,&b}) {
        const auto access=b64(Object().str("p",c->site.player).str("g","game").str("m","bo3")
          .str("q","casual").num("k",2).num("rn",1800001300).num("exp",1800006700+i).text())+".fixture";
        go(*c,c==&a?0:1,"","",access,set,i?"ghijkl":"abcdef");
      }
      pair(a,b);a.take();int games[]={1,0,1};
      rooms.push_back(a.site.wires.back());
      assert(a.match->setReport(ids[i].c_str(),games,3));
      a.calls.done(a.calls.ctx);a.calls.ctx=nullptr;
      a.site.wires.clear();
      a.find("queue",options);
      assert(a.phase()=="queue" && frames(rooms.back(),"set-report").size()==1);
    }
    assert(MatchTest::outstanding(*a.match)==2 && rooms[0]->open && !rooms[1]->open);
    for (const auto& wire:a.site.wires)
      if (wire->open && wire->url.find("accept=1")!=std::string::npos) wire->message(R"({"t":"pong"})");
    a.pass(20000);
    for (const auto& w:rooms) assert(w->closedAs=="rejoin" && frames(w,"leave").empty());
    for (int i:{1,0}) {
      const auto w=a.site.wires.back();
      assert(w->url==rooms[i]->url);
      welcome(a,"alice");
      assert(frames(w,"set-report")==frames(rooms[i],"set-report"));
      w->message(Object().str("t","set-result").str("id",ids[i]).str("status","confirmed").text());
      a.pass(1000);
      assert(!w->open && a.phase()=="queue" && MatchTest::outstanding(*a.match)==size_t(i));
    }
  }
  // A set ends when Rooms says so, however far this PC's own clock is off.
  for (const int64_t skew:{0,7200000,-7200000})
  for (const std::string situation:{"pending","silent","offline","gone","cancel","over"}) {
    Clock clock;clock.skew=skew;Copy a(clock,"alice"),b(clock,"bob");
    const char* options=R"({"guest":true,"mode":"bo3","pool":"omc-0:pplus-bo3"})";
    a.find("queue",options);b.find("queue",options);
    for (Copy* c:{&a,&b}) {
      const auto access=b64(Object().str("p",c->site.player).str("g","game").str("m","bo3")
        .str("q","casual").num("k",2).num("rn",1800001300).num("exp",1800006700).text())+".fixture";
      go(*c,c==&a?0:1,"","",access,info);
    }
    pair(a,b);a.take();int games[]={1,1};
    const auto original=a.site.wires.back();
    const bool offline=situation=="offline" || situation=="gone";
    if (situation=="over") a.site.refuseRooms=401; // it ran out while we were away, and so did its ticket
    if (offline || situation=="over") { original->drop();clock.pump(); }
    assert(a.match->setReport(id,games,2));
    a.calls.done(a.calls.ctx);a.calls.ctx=nullptr;
    auto verdict=[&](const char* state) {
      return Object().str("t","set-result").str("id",id).str("status",state).text();
    };
    if (situation=="pending") {
      a.pass(1);original->message(verdict("pending"));a.pass(1);
    }
    if (situation=="cancel") {
      a.match->leave(true);clock.pump();
      assert(a.phase()=="idle" && original->open);
    }
    const auto before=clock.at;
    a.find();
    assert(clock.at==before && a.phase()=="queue" && a.site.tickets==2 && !a.status().get("set"));
    const auto search=a.site.wires.at(2);
    assert(search->url.find("accept=1")!=std::string::npos);
    // Advance the report clock with a responsive queue alongside it.
    const auto waiting=[&](int ms) { search->message(R"({"t":"pong"})");a.pass(ms); };
    if (situation=="over") {
      for (int i=0;i<30;++i) waiting(1000);
      assert(MatchTest::outstanding(*a.match)==0);
      const auto n=a.site.wires.size();waiting(120000);
      assert(a.site.wires.size()==n && search->open && a.phase()=="queue" && a.site.tickets==2);
      continue;
    }
    if (offline) {
      // The first replacement receives no welcome. Six seconds after
      // release, only a fresh room socket may carry the old report.
      a.pass(5000);waiting(1000);
      assert(a.site.wires.size()==5 && a.site.wires.back()->url==original->url);
      for (const auto& socket:a.site.wires) assert(frames(socket,"set-report").empty());
      const auto stalled=a.site.wires.at(3);
      assert(stalled->closedAs=="rejoin" && frames(stalled,"leave").empty());
      if (situation=="gone") {
        a.site.wires.back()->on.close(4004,"room_closed",false);a.pass(1);
      } else welcome(a,"alice");
    }
    const auto w=offline?a.site.wires.back():original;
    if (situation!="gone") assert(frames(w,"set-report").size()==1);
    if (situation=="silent" || situation=="gone") {
      waiting(60000);
      const auto n=a.site.wires.size();
      waiting(10800000);waiting(60000);
      assert(a.site.wires.size()==n);
      if (situation=="silent") assert(!w->open);
    } else {
      w->message(verdict("pending"));a.pass(6000);
      assert(w->open && frames(w,"set-report").size()==1);
      w->message(verdict("confirmed"));a.pass(1);
      assert(!w->open);
    }
    assert(search->open && a.phase()=="queue" && a.site.tickets==2 && !a.status().get("set_result"));
    assert(frames(search,"set-report").empty() && frames(w,"set-abort").empty());
  }
  const char* signedTarget=R"({"mode":"bo3","pool":"omc-0:pplus-bo3","own_mm":"examplegame"})";
  for (const std::string why:{"missing","mode","echo","queue","refused","listing","fake","timeout","no-set","old","invalid-cap","test-seat"}) {
    Clock clock;Copy a(clock,"alice",why=="old" || why=="invalid-cap");a.site.accountSetCase=why=="test-seat"?"":why;
    a.fakeSeat=why=="fake";a.delaySeat=why=="timeout";
    a.find("queue",signedTarget);a.pass(4100);
    if (why=="no-set") {
      auto q=a.site.wires.at(0);
      q->message(Object().str("type","proposal").str("id",proposal).text());clock.pump();
      q->message(Object().str("type","go").str("proposal",proposal).str("room","abcdef").num("slot",0)
          .str("ticket","match-ticket").text());clock.pump();
    }
    assert(a.phase()=="idle" && a.status().get("error") && !a.askedType("omcQueue"));
    assert(a.site.wires.size()==size_t(why=="no-set"));
    if (why=="fake" || why=="timeout" || why=="listing" || why=="test-seat" || why=="old") assert(!a.site.tickets);
    if (why=="old" || why=="invalid-cap") {
      assert(!a.askedType("playerSeat") && !a.askedType("mpTicket"));
      assert(a.status().str("code")=="app_update_required" && a.status().str("text")=="Update YouGame to play Ranked." &&
             a.status().str("error")=="Update YouGame to play Ranked.");
    }
    if (why=="echo" || why=="refused") assert(a.status().str("error")=="Ranked is unavailable.");
  }
  // Morning and evening mixed up is exactly 12 hours. Say what's wrong instead of doubting the player.
  for (bool cup:{false,true}) for (const int64_t skew:{43200000,-43200000}) {
    Clock clock;clock.skew=skew;Copy a(clock,"alice");a.site.accountSetCase="signed";
    if (cup) a.site.cupCase="signed";
    a.host->wallClock=[&clock]{return (clock.wall()-clock.skew)/1000;}; // corrected against the site
    a.find("queue",cup?CUP_SIGNED:signedTarget);a.pass(100);
    if (skew<0) { assert(a.phase()=="queue" && a.site.tickets==1); continue; }
    assert(a.phase()=="idle" && !a.site.tickets && a.site.wires.empty() && a.status().str("code")=="clock");
    assert(a.status().str("error")=="Check your computer's clock, then try again.");
  }
  for (const int64_t skew:{0,7200000,-7200000})
  for (std::string scenario:{"signed","app","confirmed","void","timeout","rejoin","offline","minute","expires","ran-out","over","blip",
                             "cancel","abort","done","lost","plain"}) {
    Clock clock; clock.skew=skew; Copy a(clock,"alice",scenario=="app"),b(clock,"bob");
    const bool plain=scenario=="plain";
    const bool account=scenario=="signed" || scenario=="app";
    if (account) a.site.accountSetCase=scenario;
    const auto target=plain?"{}":R"({"guest":true,"mode":"bo3","pool":"omc-0:pplus-bo3"})";
    a.find("queue",account?signedTarget:target); b.find("queue",target);
    const auto access=[&](const char* player) {
      return plain?std::string{}:b64(Object().str("p",player).str("g","game").str("m","bo3").str("q","casual")
        .num("k",2).num("rn",1800001300).num("exp",1800006700).text())+".fixture";
    };
    const auto accept=go(a,0,"","",access("alice"),plain?"":info); go(b,1,"","",access("bob"),plain?"":info);
    pair(a,b); const auto launch=a.take(); b.take();
    if (account) {
      const auto& ask=a.once("mpTicket");
      const auto& seat=a.once("playerSeat");
      assert(!a.askedType("omcQueue") && !seat.get("guest") && seat.integer("seat",0,0));
      assert(ask.str("omc_session")==seat.str("session") && ask.str("own_mm")=="examplegame");
      const auto& identity=*accept.get("identity");
      assert(matchHex(omcDecodeBase64(str(identity,"session")))==str(ask,"omc_session"));
      assert(matchHex(omcDecodeBase64(str(identity.get("seats")->array.at(0),"player")))==str(ask,"omc_player"));
      assert(field(launch,"OMC_IDENTITY").substr(64,64)==str(ask,"omc_player"));
    }
    const auto joined=clock.at;
    const auto q=a.site.wires.front(), room=a.site.wires.back();
    auto& m=*a.match;
    auto done=[&]{a.calls.done(a.calls.ctx);a.calls.ctx=nullptr;a.pass(1);};
    int games[]={0,1,0};
    if (plain) {
      assert(!a.status().get("set") && !m.setReport(id,games,3) && !m.setAbort(id));
      done();assert(!room->open && a.phase()=="idle" && frames(room,"set-abort").empty());
      continue;
    }
    assert(a.status().get("set") && dump(*a.status().get("set"))==info && !a.status().get("set_result"));
    const auto result=[&](const char* status) {
      auto f=Object().str("t","set-result").str("status",status).str("id",id);
      if (std::string(status)=="confirmed") f.num("winner",0).raw("games","[0,1,0]");
      return f.text();
    };
    q->message(result("void")); room->message(R"({"t":"set-result","id":"wrong","status":"void"})");
    room->message(result("invented")); a.pass(1); assert(!a.status().get("set_result"));
    if (scenario=="cancel" || scenario=="abort") {
      if (scenario=="cancel") m.leave(true);
      else { assert(m.setAbort(id) && !m.setReport(id,games,3)); a.pass(1); m.leave(false); }
      a.pass(1);
      assert(frames(room,"set-abort").size()==1 && frames(q,"set-abort").empty() && !room->open);
      continue;
    }
    if (scenario=="done" || scenario=="lost") {
      if (scenario=="lost") { room->drop();a.pass(1);a.pass(20000); }
      else {
        assert(m.line(R"(yg {"push":{"type":"direct","event":"close","link":1,"code":"peer_left"}})"));
        clock.pump();
        for (const auto& line:q->sent) assert(str(value(line),"type")!="didnt-start");
      }
      done();assert(a.phase()=="idle" && !m.setAbort(id));
      for (const auto& w:a.site.wires) assert(frames(w,"set-abort").empty());
      continue;
    }
    assert(room->url.find("ticket="+access("alice"))!=std::string::npos);
    if (scenario=="ran-out") {
      // Rooms ends the set at its own deadline.
      a.pass(5400000);room->message(result("void"));a.pass(1);
      assert(a.phase()=="matched" && str(*a.status().get("set_result"),"status")=="void");
      assert(!m.setReport(id,games,3) && !m.setAbort(id));
      done();assert(a.phase()=="idle" && frames(room,"set-abort").empty());
      continue;
    }
    if (scenario=="over" || scenario=="blip") {
      // The set is over at Rooms while this player is away. One bad answer alone doesn't end it.
      a.site.refuseRooms=404;room->drop();a.pass(1);
      assert(m.setReport(id,games,3));done();
      for (int i=0;i<5;++i) a.pass(1000);
      assert(a.phase()=="matched" && a.site.wires.size()>3);
      if (scenario=="blip") {
        a.site.refuseRooms=0;a.pass(2000);
        const auto back=a.site.wires.back();assert(back->open);
        welcome(a,"alice");assert(frames(back,"set-report").size()==1);
        back->message(result("confirmed"));a.pass(1);
        assert(a.phase()=="idle");continue;
      }
      for (int i=0;i<10;++i) a.pass(1000);
      assert(a.phase()=="idle");
      const auto n=a.site.wires.size();a.pass(120000);
      assert(a.site.wires.size()==n && a.site.tickets==1);
      continue;
    }
    if (scenario=="minute" || scenario=="expires") {
      room->drop();a.pass(1);
      a.pass(60000); // no welcome on the first replacement
      assert(a.phase()=="matched" && a.site.tickets==1);
      if (scenario=="expires") {
        const auto attempts=a.site.wires.size();
        a.pass(10800000);a.pass(60000);
        assert(a.phase()=="matched" && a.site.wires.size()==attempts && !m.setReport(id,games,3));
        done(); continue;
      }
      a.pass(2000);
      assert(a.site.wires.size()==4 && a.site.wires.back()->url==room->url);
      welcome(a,"alice");
    }
    if (scenario=="offline") { a.pass(310000); room->drop(); clock.pump(); }
    const int bad[]={1,2,1}, early[]={1,1,0};
    assert(!m.setReport("other",games,3) && !m.setAbort("other") && !m.setReport(id,nullptr,3));
    assert(!m.setReport(id,games,1) && !m.setReport(id,games,2) && !m.setReport(id,games,4));
    assert(!m.setReport(id,bad,3) && !m.setReport(id,early,3));
    assert(m.setReport(id,games,3) && m.setReport(id,games,3) && !m.setAbort(id));
    games[0]=1; assert(!m.setReport(id,games,2));
    a.pass(1);
    auto reports=frames(scenario=="minute"?a.site.wires.back():room,"set-report");
    assert(frames(q,"set-report").empty());
    if (scenario=="offline") {
      assert(reports.empty() && a.site.tickets==1 && a.site.wires.size()==3);
      assert(a.site.wires.back()->url==room->url);
      welcome(a,"alice");
      reports=frames(a.site.wires.back(),"set-report");
    }
    assert(reports.size()==1);
    const auto report=value(reports[0]);
    assert(str(report,"id")==id && dump(*report.get("games"))=="[0,1,0]");
    const auto sig=omcDecodeBase64(str(report,"sig"));
    const auto session=str(a.once(account?"mpTicket":"omcQueue"),"omc_session");
    const auto bytes=omcSetBytes(id,"[0,1,0]");
    std::string pub;
    for(size_t i=0;i<session.size();i+=2) pub+=char(std::stoi(session.substr(i,2),nullptr,16));
    const auto raw=[](const auto& s){return reinterpret_cast<const uint8_t*>(s.data());};
    assert(sig.size()==64 && pub.size()==32 && !crypto_ed25519_check(raw(sig),raw(pub),raw(bytes),bytes.size()));
    a.site.wires.back()->message(result("pending")); done();
    assert(a.phase()=="matched" && str(*a.status().get("set_result"),"status")=="pending");
    if (scenario=="rejoin") {
      room->drop();a.pass(10);
      assert(a.site.wires.size()==3 && frames(a.site.wires.back(),"set-report").empty());
      welcome(a,"alice");assert(frames(a.site.wires.back(),"set-report")==reports);
    }
    const auto finalRoom=a.site.wires.back();
    if (scenario=="timeout") {
      a.pass(joined+10800000-clock.at-1);assert(finalRoom->open);
      a.pass(1);assert(!finalRoom->open);
      finalRoom->message(result("confirmed")); a.pass(1);
      assert(str(*a.status().get("set_result"),"status")=="pending");
    } else {
      a.pass(4200);assert(finalRoom->open);
      const auto verdict=scenario=="void"?"void":"confirmed";
      finalRoom->message(result(verdict));finalRoom->message(result("pending"));a.pass(1);
      const auto status=a.status();
      assert(str(*status.get("set_result"),"status")==verdict);
      if (scenario!="void") assert(dump(*status.get("set_result")->get("games"))=="[0,1,0]");
      assert(!finalRoom->open && a.phase()=="idle" && !m.setAbort(id));
    }
    assert(frames(finalRoom,"set-abort").empty());
    a.find();assert(!a.status().get("set_result"));
  }
}
void placementTickets() {
  std::string bytes;
  for(int i=0;i<1024;++i) bytes+=char(i);
  const auto encoded=omcBase64(bytes);
  for(int host:{0,1}) {
    Clock clock;Copy a(clock,"alice",true),b(clock,"bob");
    a.delaySeat=true;a.find();b.find();
    assert(!a.lateSeat.empty() && a.site.wires.empty());
    a.host->line(a.lateSeat);clock.pump();
    if (host) { a.site.wires.front()->message(R"({"t":"pong"})"); a.pass(181000); } // go without room access forces renewal before connecting
    const auto access=b64(R"({"p":"alice","g":"game","m":"unranked","q":"casual","k":2,"rn":1800100001,"exp":1800100002})")+".fixture";
    auto accept=go(a,host,"",encoded,host?"":access);
    if (!host) assert(a.site.wires.back()->url.find(access)!=std::string::npos);
    assert(accept.get("identity") && str(*accept.get("identity"),"mode")=="unranked");
    assert(a.site.tickets==1+host);
    go(b,1-host,"",encoded);pair(a,b);
    std::string phase,text,launch;
    assert(a.match->next(phase,text,&a.calls,launch,8192)==2);
    assert(field(launch,"OMC_MACHINE")==std::to_string(host));
    assert(field(launch,"OMC_SIGNED_TICKET")==matchHex(bytes));
    assert(field(b.take(),"OMC_SIGNED_TICKET")==matchHex(bytes));
    const auto& seat=accept.get("identity")->get("seats")->array.at(0);
    const auto identity=field(launch,"OMC_IDENTITY");
    assert(identity.substr(64,64)==matchHex(omcDecodeBase64(str(seat,"player"))));
    assert(identity.substr(144)==matchHex(omcDecodeBase64(str(seat,"delegation"))));
    // A rematch uses the same driver session. Each result closes only the held queue.
    for (int round=0;round<2;++round) {
      a.match->receipt("round-"+std::to_string(round));clock.pump();
      assert(a.phase()=="matched" && MatchTest::placement(*a.match)==bytes);
    }
    a.match->cancel();clock.pump();
    assert(MatchTest::placement(*a.match).empty());
  }
  // 1025 bytes have the same encoded length as 1024. Reject after decoding too.
  for(const auto& bad:{omcBase64(bytes+"x"),omcBase64(bytes+"xyz"),encoded+"!",std::string("AQ==junk"),std::string("Af==")}) {
    Clock clock;Copy a(clock,"alice"),b(clock,"bob");a.find();b.find();
    go(a,0,"",bad);go(b,1);pair(a,b);
    assert(a.take().find("OMC_SIGNED_TICKET=")==std::string::npos);
  }
  {
    Clock clock;Copy c(clock,"alice");c.find("queue",R"({"omc_fingerprint":""})");
    assert(!go(c,0,"",encoded).get("identity") && MatchTest::placement(*c.match).empty());
  }
  {
    Clock clock;Copy c(clock,"alice");c.find();go(c,0,"",encoded);
    assert(MatchTest::placement(*c.match)==bytes);
    c.find();assert(MatchTest::placement(*c.match).empty());
  }
  {
    Clock clock;Copy c(clock,"alice");c.find();go(c,0,"",encoded);
    c.pass(61000);assert(c.phase()=="queue" && MatchTest::placement(*c.match).empty());
    c.delaySeat=true;
    auto q=c.site.wires.front();
    q->message(R"({"type":"cancelled","reason":"didnt-start"})");clock.pump();
    const std::string next(32,'b');
    q->message(Object().str("type","proposal").str("id",next).text());clock.pump();
    assert(c.phase()=="queue" && !c.lateSeat.empty());
    c.host->line(c.lateSeat);clock.pump();
    assert(c.phase()=="proposed" && value(q->sent.back()).get("identity"));
    q->message(Object().str("type","go").str("room","abcdef").str("proposal",proposal).str("signedTicket",encoded).text());
    clock.pump();assert(c.phase()=="proposed" && MatchTest::placement(*c.match).empty());
    q->message(Object().str("type","go").str("room","abcdef").str("proposal",next).num("slot",0).text());
    clock.pump();assert(c.phase()=="room" && MatchTest::placement(*c.match).empty());
  }
}
void placementRetries() {
  // The transport must work before a game can compare the two copies.
  for (const std::string step:{"ok","peer","confirm","old","refused","drop","timeout","cancel"}) {
    Clock clock; Copy a(clock,"alice"), b(clock,"bob");
    a.find("queue",R"({"compare_before_play":true})"); b.find();
    auto q=a.site.wires.front();
    if (step!="old") q->message(R"({"type":"waiting","retry_differs":true})");
    clock.pump();
    go(a,0); go(b,1); pair(a,b); a.take();
    auto room=a.site.wires.back();
    const auto carriers=[&] {
      return std::count_if(room->sent.begin(),room->sent.end(),[](const auto& line){return str(value(line),"t")=="carrier";});
    };
    const auto id=num(a.status(),"comparison_id");
    assert(id>0 && !carriers() && !a.match->compared(id+1,true));
    assert(!b.status().get("comparison_id"));
    const auto confirmed=Object().str("type","cancelled").str("reason","didnt-start")
      .str("proposal",proposal).flag("retry_differs",true).text();
    if (step=="cancel") {
      a.match->resetSnapshot(); assert(!a.match->compared(id,false)); continue;
    }
    if (step=="peer") {
      q->message(confirmed); clock.pump();
      assert(a.phase()=="queue" && !a.match->compared(id,false) && !carriers() && q->open);
      continue;
    }
    assert(a.match->compared(id,step=="ok") && !a.match->compared(id,false));
    if (step=="ok") { clock.pump(); assert(carriers()==1 && a.phase()=="matched"); continue; }
    a.calls.done(a.calls.ctx); a.calls.ctx=nullptr; a.pass(1);
    assert(!carriers() && a.site.tickets==1);
    if (step!="old") {
      const auto report=value(q->sent.back());
      assert(q->open && str(report,"type")=="didnt-start" && str(report,"reason")=="differs");
      assert(str(report,"proposal")==proposal && a.phase()=="waiting");
      q->message(Object().str("type","cancelled").str("proposal",proposal).str("reason","didnt-start").text());
      q->message(Object().str("type","cancelled").str("proposal",std::string(32,'b')).str("reason","didnt-start").flag("retry_differs",true).text());
      clock.pump(); assert(a.phase()=="waiting");
      if (step=="confirm") {
        q->message(confirmed); clock.pump();
        assert(q->open && a.phase()=="queue" && !a.status().get("comparison_id") && a.site.tickets==1);
        continue;
      }
      if (step=="refused") q->message(Object().str("type","retry-refused").str("proposal",proposal).str("reason","started").text());
      if (step=="drop") q->on.close(1006,"",false);
      a.pass(step=="timeout"?85000:1);
    }
    assert(a.phase()=="idle" && str(a.status(),"code")=="build_mismatch" && a.site.tickets==1);
  }
  const std::string bytes="placement",encoded=omcBase64(bytes),next(32,'b');
  const auto offer=Object().str("type","proposal").str("id",next).text();
  const auto cancelled=Object().str("type","cancelled").str("reason","didnt-start").str("proposal",proposal).text();
  const auto close=R"(yg {"push":{"type":"direct","event":"close","link":1,"code":"peer_left"}})";
  for (const std::string scenario:{"friend","done","one-sided"}) {
    Clock clock;Copy a(clock,"alice"),b(clock,"bob");
    if (scenario=="friend") {
      a.find("friend",R"({"name":"bob"})");b.find("friend",R"({"name":"alice"})");
    } else {
      a.find();b.find();go(a,0,"",encoded);go(b,1);
    }
    pair(a,b);a.take();
    const auto proof=MatchTest::result(*a.match,false);
    if (scenario=="done") {a.calls.done(a.calls.ctx);a.calls.ctx=nullptr;a.pass(10);}
    std::string replay;
    a.match->onResult=[&](const auto& result){replay=result;};
    a.match->receipt(proof);clock.pump();
    assert(a.site.uploads==1 && replay==proof && a.once("matchReceipt").flag("ended")==true);
    if (scenario=="one-sided") assert(!a.site.wires.front()->open);
  }
  // A's delayed result must not prove that B started, even if the
  // two launches share a session key but have distinct placements.
  for (bool placed:{false,true}) {
    Clock clock;Copy a(clock,"alice"),b(clock,"bob");
    a.find();b.find();go(a,0,"",placed?omcBase64("previous"):"");go(b,1);pair(a,b);a.take();
    const auto previous=MatchTest::result(*a.match);
    a.calls.done(a.calls.ctx);a.calls.ctx=nullptr;a.pass(10);
    a.site.wires.clear();a.find();
    Copy c(clock,"bob");c.find();go(a,0,"",placed?encoded:"");go(c,1);pair(a,c);a.take();
    auto q=a.site.wires.front();
    assert(previous!=MatchTest::result(*a.match));
    a.match->receipt(previous);clock.pump();
    assert(a.site.uploads==1 && a.site.requests.back().body==previous && q->open);
    assert(a.once("matchReceipt").flag("ended")!=true);
    a.match->line(close);clock.pump();
    assert(str(value(q->sent.back()),"type")=="didnt-start");
  }
  // A v1 link() claims the launch even before the caller supplies a large enough buffer.
  for(bool peer:{false,true}) {
    Clock clock;Copy a(clock,"alice"),b(clock,"bob");a.find();b.find();
    go(a,0,"",encoded);go(b,1,"",encoded);pair(a,b);
    assert(a.match->link(&a.calls)==1 && a.match->take(nullptr,0)==-2);
    if (peer) a.site.wires.front()->message(cancelled);
    else a.match->line(close);
    clock.pump();
    assert(a.phase()=="matched" && MatchTest::placement(*a.match)==bytes);
    assert(field(a.take(),"OMC_SIGNED_TICKET")==matchHex(bytes));
    a.calls.done(a.calls.ctx);a.calls.ctx=nullptr;a.pass(10);
    assert(a.phase()=="idle" && !MatchTest::hasFindSeed(*a.match));
  }
  // An unclaimed launch is withdrawn even after the queue socket disappears.
  // The next proposal, on either the same or a new socket, uses the original Find key.
  enum Failure { Peer, Direct, QueueThenDirect };
  for(auto failure:{Peer,Direct,QueueThenDirect}) {
    Clock clock;Copy a(clock,"alice"),b(clock,"bob");a.find();b.find();
    const auto first=go(a,0,"",encoded);go(b,1,"",encoded);pair(a,b);
    assert(a.phase()=="matched" && first.get("identity"));
    auto q=a.site.wires.front();
    if (failure==QueueThenDirect) { q->drop();clock.pump(); }
    if (failure==Peer) q->message(cancelled);
    else a.match->line(close);
    clock.pump();
    assert(a.phase()=="queue" && MatchTest::placement(*a.match).empty());
    std::string phase,text,launch;
    assert(a.match->next(phase,text,&a.calls,launch,8192)!=2 && launch.empty());
    if (failure==Direct) a.pass(5001);
    if (failure!=Peer) q=a.site.wires.back();
    assert(q->open);
    q->message(offer);clock.pump();
    const auto retry=value(q->sent.back());
    assert(str(retry,"proposal")==next && retry.get("identity"));
    assert(str(*retry.get("identity"),"session")==str(*first.get("identity"),"session"));
    a.match->cancel();assert(!MatchTest::hasFindSeed(*a.match));
  }
  {
    // A slow seat refresh must not spend the entire proposal window.
    Clock clock;Copy c(clock,"alice");c.find();go(c,0,"",encoded);
    c.delaySeat=true;auto q=c.site.wires.front();
    q->message(cancelled);clock.pump();assert(!c.lateSeat.empty());
    q->message(offer);clock.pump();c.pass(1999);assert(c.phase()=="queue");
    c.pass(1);assert(c.phase()=="proposed");
    const auto accept=value(q->sent.back());
    assert(str(accept,"type")=="accept" && str(accept,"proposal")==next && !accept.get("identity"));
    const auto count=q->sent.size();
    c.host->line(c.lateSeat);clock.pump();assert(q->sent.size()==count);
    q->message(Object().str("type","go").str("room","abcdef").str("proposal",next).str("signedTicket",encoded).text());
    clock.pump();assert(c.phase()=="room" && MatchTest::placement(*c.match).empty());
  }
  for(bool oldFirst:{false,true}) {
    // A 1006 during a held requeue replaces the refresh. Deliver both replies in either order.
    Clock clock;Copy c(clock,"alice");c.find();go(c,0,"",encoded);c.pass(11000);
    c.delaySeat=true;auto q=c.site.wires.front();
    q->message(cancelled);clock.pump();const auto stale=c.lateSeat;
    q->drop();clock.pump();const auto current=c.lateSeat;
    assert(!stale.empty() && current!=stale);
    c.host->line(oldFirst?stale:current);clock.pump();
    c.host->line(oldFirst?current:stale);clock.pump();
    assert(c.site.wires.size()==3);
    q=c.site.wires.back();q->message(offer);clock.pump();
    const auto accept=value(q->sent.back());
    assert(accept.get("identity") && accept.get("identity")->get("seats")->array.size()==1);
  }
  for(int offset:{-172800,172800}) {
    // The signed-in broker has corrected its time against the site. The game's clock has not.
    Clock clock;Copy c(clock,"alice");
    const auto siteTime=clock.wall()/1000+offset;
    c.host->wallClock=[siteTime]{return siteTime;};
    c.find();const auto accept=go(c,0,"",encoded);
    assert(accept.get("identity"));
    const auto& seat=accept.get("identity")->get("seats")->array.at(0);
    assert(num(seat,"notAfter")==siteTime+43200);
  }
}
void tickets(bool app) {
  Clock clock;Copy a(clock,"alice",app),b(clock,"bob",app);a.find();b.find();go(a,0);go(b,1);pair(a,b);
  assert(a.phase()=="matched" && b.phase()=="matched");
  char pending[4096];assert(a.match->take(pending,sizeof pending)==0); // ticket retained until link
  assert(a.match->link(&a.calls)==1 && a.match->link(&a.calls)==0);
  char small[2];assert(a.match->take(small,sizeof small)==-2);
  const auto at=a.take(),bt=b.take();assert(field(at,"OMC_SECRET")==field(bt,"OMC_SECRET") && field(at,"OMC_SECRET").size()==20); // omc join-code secret[10]
  assert(field(at,"OMC_MACHINE")=="0" && field(bt,"OMC_MACHINE")=="1");
  assert(field(at,"OMC_TICKET_ID")=="abcdef" && field(at,"OMC_MODE")=="casual" && field(at,"OMC_SEATS")=="1");
  assert(field(at,"OMC_PLAYER_NAME")=="alice" && field(at,"OMC_FINGERPRINT")==std::string(64,'f'));
  const auto identity=field(at,"OMC_IDENTITY");assert(identity.size()==272);
  assert(at.find("OMC_VOUCHER=")==std::string::npos);
  std::string raw;
  for(size_t i=0;i<identity.size();i+=2) raw+=char(std::stoul(identity.substr(i,2),nullptr,16));
  uint8_t seed[32],pub[32],session[64];std::memcpy(seed,raw.data(),32);crypto_ed25519_key_pair(session,pub,seed);
  const auto delegated=std::string("omc deleg1toy@0")+std::string(reinterpret_cast<char*>(pub),32)+std::string(1,'\0')+raw.substr(64,8);
  assert(crypto_ed25519_check(reinterpret_cast<const uint8_t*>(raw.data()+72),reinterpret_cast<const uint8_t*>(raw.data()+32),reinterpret_cast<const uint8_t*>(delegated.data()),delegated.size())==0);
  crypto_wipe(session,sizeof session);
  assert(at.find("OMC_PEERS")==std::string::npos && at.find("OMC_RELAY")==std::string::npos && at.find("OMC_UDP_PORT")==std::string::npos);
  assert(a.match->take(small,sizeof small)==0 && a.game.empty() && b.game.empty());
  MatchTest::consumed(*a.match);
  auto& calls=a.calls;assert(calls.ctx && calls.send && calls.read && calls.done);
  a.channel->packets.push_back("packet");uint8_t packet[1200];assert(calls.read(calls.ctx,packet,0)==6);calls.send(calls.ctx,packet,6);assert(a.channel->sent==1);
  a.match->receipt(std::string("\0\xff\x41",3));clock.pump();assert(a.site.uploads==1);
  assert(a.site.requests.back().body==std::string("\0\xff\x41",3));
  a.match->cancel();clock.pump(); // Driver's ctx remains valid after the room/match lets go.
  calls.send(calls.ctx,packet,6);assert(a.channel->sent==2);calls.done(calls.ctx);calls.ctx=nullptr;
  assert(a.phase()=="idle");
}
// A status repeated with nothing changed is not a new event (the game polls next() every frame), and a
// seat the app never answers is logged, not dropped silently.
void quiet() {
  std::string ph,tx,tk;
  {
    Clock clock;Copy a(clock,"alice");
    a.match->find("queue","{}");
    assert(a.match->next(ph,tx,&a.calls,tk,8192)==1 && ph=="queue");
    const auto words=tx;
    clock.pump();a.match->tick();clock.pump(); // same words, but the queue socket just opened
    assert(a.match->next(ph,tx,&a.calls,tk,8192)==1 && ph=="queue" && tx==words);
    char out[2048]; assert(a.match->status(out,sizeof out)>0 && value(out).flag("queued")==true);
    assert(a.match->next(ph,tx,&a.calls,tk,8192)==0 && ph=="queue");
  }
  {
    Clock clock;Copy a(clock,"alice");a.match->find("1v1","{}");
    assert(a.match->next(ph,tx,&a.calls,tk,8192)==3 && !tx.empty());
    bool named=false;for(const auto& l:a.site.logs)if(l.find("find(\"1v1\") is not a match mode")!=std::string::npos)named=true;
    assert(named);
  }
  {
    // An agent test seat (YOUGAME_AGENT_TEST=1) searches on staging, and fails at once anywhere else with no ticket asked.
    Clock clock;Copy a(clock,"alice",false,true);
    a.match->find("queue","{\"staging\":false}");
    assert(a.match->next(ph,tx,&a.calls,tk,8192)==3 && tx=="This test seat plays on staging only.");
    a.match->find("queue","{}");
    assert(a.match->next(ph,tx,&a.calls,tk,8192)==1 && ph=="queue");
  }
  {
    Clock clock;Copy a(clock,"alice"),b(clock,"bob");a.delaySeat=true;a.find();b.find();
    assert(!a.lateSeat.empty() && !a.askedType("netOpen"));
    auto seatless=[&]{for(const auto& l:a.site.logs)if(l.find("no player seat")!=std::string::npos)return true;return false;};
    assert(!seatless());a.pass(4100);assert(seatless());
    assert(!go(a,0,"",omcBase64("ignored")).get("identity"));
    a.host->line(a.lateSeat);clock.pump(); // an answer after timeout cannot change the accepted seat
    go(b,1);pair(a,b);
    const auto bytes=a.take();
    assert(bytes.find("OMC_IDENTITY=")==bytes.npos && bytes.find("OMC_SIGNED_TICKET=")==bytes.npos);
    const auto proof=MatchTest::result(*a.match,false,true); // the driver used another key
    std::string replay;
    a.match->onResult=[&](const auto& result){replay=result;};
    a.match->receipt(proof);clock.pump();
    assert(replay==proof && a.once("matchReceipt").flag("ended")==true);
    a.calls.done(a.calls.ctx);a.calls.ctx=nullptr;a.pass(20);
    for(const auto& m:a.site.wires.front()->sent)assert(str(value(m),"type")!="didnt-start");
  }
}
// Version 2: next() reports status changes, hands the link and ticket together, a link's done() ends
// the match, and receipt files in <data dir>/Receipts are uploaded and deleted with no game code.
void v2() {
  namespace fs=std::filesystem;
  std::string ph,tx,tk;
  {
    Clock clock;Copy a(clock,"alice"),b(clock,"bob");
    assert(a.match->next(ph,tx,&a.calls,tk,8192)==0 && ph=="idle" && tx.empty());
    a.find();b.find();
    assert(a.match->next(ph,tx,&a.calls,tk,8192)==1 && ph=="queue" && !tx.empty());
    assert(a.match->next(ph,tx,&a.calls,tk,8192)==0 && ph=="queue" && tk.empty());
    go(a,0);go(b,1);pair(a,b);
    assert(a.match->next(ph,tx,nullptr,tk,8192)==1 && ph=="matched" && tx=="Match ready." && tk.empty()); // no link buffer: not handed
    assert(a.match->next(ph,tx,&a.calls,tk,8192)==2 && a.calls.ctx && field(tk,"OMC_MACHINE")=="0" && field(tk,"OMC_IDENTITY").size()==272);
    std::string again;assert(a.match->next(ph,tx,&a.calls,again,8192)==0 && again.empty());
    char bytes[4096];assert(a.match->take(bytes,sizeof bytes)==0 && a.match->link(bytes)==0); // handed once, either way
    MatchTest::consumed(*a.match);
    // The driver wrote its receipt to a file and let go of the link: that is the end of the match.
    const auto dir=fs::temp_directory_path()/("yg-match-v2-"+std::to_string(clock.at)+"-"+std::to_string(reinterpret_cast<uintptr_t>(&a)));
    fs::create_directories(dir/"Receipts");MatchTest::dataDir(*a.match,dir.string());
    const auto file=dir/"Receipts"/"20261207-224500-host.receipt";
    const auto proof=MatchTest::result(*a.match);
    { std::ofstream f(file,std::ios::binary);f<<proof; }
    { std::ofstream f(dir/"Receipts"/"notes.txt");f<<"x"; }
    std::string result;
    bool over=false;
    a.match->onResult=[&](const std::string& bytes){result=bytes;};
    a.match->onOver=[&]{over=true;};
    a.calls.done(a.calls.ctx);a.calls.ctx=nullptr;
    // Close checks the driver's done flag before cancelling, even without another tick.
    assert(!a.match->finishLink() && !over); clock.pump(); // receipts already posted go first
    assert(over && result==proof);
    assert(!a.match->finishLink());
    a.pass(10);
    assert(a.phase()=="idle" && a.site.uploads==1 && a.site.requests.back().body==proof);
    assert(!fs::exists(file) && fs::exists(dir/"Receipts"/"notes.txt")); // deleted once YouGame had it, even after the match ended
    for(const auto& w:a.site.wires)for(const auto& m:w->sent)assert(str(value(m),"type")!="didnt-start"); // a receipt proves it started
    assert(a.match->next(ph,tx,&a.calls,tk,8192)==1 && ph=="idle" && tk.empty()); // the last ticket is wiped
    // Later receipts are picked up while idle.
    { std::ofstream f(dir/"Receipts"/"20261207-230000-guest.receipt",std::ios::binary);f<<"R2"; }
    a.pass(5001);assert(a.site.uploads==2 && !fs::exists(dir/"Receipts"/"20261207-230000-guest.receipt"));
    a.pass(5001);assert(a.site.uploads==2);
    fs::remove_all(dir);
  }
  {
    // The close path observes done without enumerating a driver's receipt directory.
    Clock clock;Copy a(clock,"alice"),b(clock,"bob");a.find();b.find();go(a,0);go(b,1);pair(a,b);a.take();
    MatchTest::dataDir(*a.match, "do-not-enumerate");
    a.site.closing = true;
    bool ended = false; a.match->onOver = [&] { ended = true; };
    a.calls.done(a.calls.ctx);a.calls.ctx=nullptr;
    assert(a.match->finishLink(true) && ended);
  }
  {
    // v1 games too: a link done after take_match ends the match (match_over afterwards is harmless).
    Clock clock;Copy a(clock,"alice"),b(clock,"bob");a.find();b.find();go(a,0);go(b,1);pair(a,b);a.take();
    a.calls.done(a.calls.ctx);a.calls.ctx=nullptr;a.pass(10);assert(a.phase()=="idle");
    bool told=false;for(const auto& m:a.site.wires[0]->sent)told|=str(value(m),"type")=="didnt-start";assert(told); // no receipt: it may not have started
    a.match->over();clock.pump();assert(a.phase()=="idle");
  }
  {
    // The driver's receipt is posted, then done(): a tick between the two must not report didnt-start.
    Clock clock;Copy a(clock,"alice"),b(clock,"bob");a.find();b.find();go(a,0);go(b,1);pair(a,b);a.take();
    clock.post([&]{a.match->receipt(MatchTest::result(*a.match));});
    a.calls.done(a.calls.ctx);a.calls.ctx=nullptr;a.match->tick();assert(a.phase()=="matched");
    a.pass(20);assert(a.phase()=="idle" && a.site.uploads==1);
    for(const auto& w:a.site.wires)for(const auto& m:w->sent)assert(str(value(m),"type")!="didnt-start");
  }
  {
    // A rejoin is for the same seat. A new Find names a new key.
    Clock clock;Copy a(clock,"alice"),b(clock,"bob");a.find();b.find();
    std::string key;for(const auto& q:a.asked)if(str(q,"type")=="mpTicket")key=str(q,"omc_session");
    assert(key.size()==64 && str(value(MatchTest::request(*a.match)),"omc_session")==key);
    go(a,0);go(b,1);pair(a,b);a.take();
    a.site.wires.back()->drop();clock.pump();a.pass(10);
    assert(a.site.tickets==2 && a.site.wires.size()==3 && a.phase()=="matched");
    assert(str(value(a.site.requests.back().body),"omc_session")==key);
    a.find();
    const auto next=str(value(MatchTest::request(*a.match)),"omc_session");
    assert(next.size()==64 && next!=key);
  }
  {
    // A ticket too large for the event fails once instead of hanging on "Match ready.".
    Clock clock;Copy a(clock,"alice"),b(clock,"bob");a.find();b.find();go(a,0);go(b,1);pair(a,b);
    assert(a.match->next(ph,tx,&a.calls,tk,16)==3 && !a.calls.ctx && tk.empty() && !tx.empty());
    char bytes[4096];assert(a.match->take(bytes,sizeof bytes)==-1);
  }
  {
    // A receipt left from an earlier match doesn't prove this one started: didnt-start is still sent.
    namespace fs=std::filesystem;
    Clock clock;Copy a(clock,"alice"),b(clock,"bob");
    const auto dir=fs::temp_directory_path()/("yg-match-v2-old-"+std::to_string(reinterpret_cast<uintptr_t>(&a)));
    fs::create_directories(dir/"Receipts");MatchTest::dataDir(*a.match,dir.string());
    { std::ofstream f(dir/"Receipts"/"20261206-100000-host.receipt",std::ios::binary);f<<"OLD"; }
    a.site.retryAfter=90;a.site.failUploads=true;a.find();b.find();go(a,0);go(b,1);pair(a,b);a.site.failUploads=false;
    assert(a.match->next(ph,tx,&a.calls,tk,8192)==2);
    a.calls.done(a.calls.ctx);a.calls.ctx=nullptr;a.pass(10);assert(a.phase()=="idle");
    bool told=false;for(const auto& m:a.site.wires[0]->sent)told|=str(value(m),"type")=="didnt-start";assert(told);
    const auto old=dir/"Receipts"/"20261206-100000-host.receipt";
    for (int i=0;i<17;++i) a.pass(5001);
    assert(a.once("matchReceipt").flag("file")==true);
    assert(fs::exists(old) && a.site.uploadAttempts==1); // 429, no early idle retry
    clock.at+=5000; clock.pump(); // journal succeeds without a Match tick
    assert(a.site.uploadAttempts==2 && a.site.uploads==1);
    {
      Copy next(clock,"alice");
      next.site.journal=a.site.journal;
      MatchTest::dataDir(*next.match,dir.string());
      next.find();
      assert(!fs::exists(old) && !next.site.uploadAttempts); // collect the file across restart
    }
    fs::remove_all(dir);
  }
  {
    // Link done before the ticket was taken: only the link closes; the match is still there.
    Clock clock;Copy a(clock,"alice"),b(clock,"bob");a.find();b.find();go(a,0);go(b,1);pair(a,b);
    assert(a.match->link(&a.calls)==1);a.calls.done(a.calls.ctx);a.calls.ctx=nullptr;a.pass(10);assert(a.phase()=="matched");
  }
  for(const auto* mode:{"internet","yougame"}) {
    Clock clock;Copy c(clock,"alice",true);c.brokerMode=mode;c.find();
    assert(c.asked.size()>=3 && str(c.asked[0],"type")=="hello");
    assert(str(c.asked[1],"type")=="mpTicket" && str(c.asked[2],"type")=="playerSeat");
    assert(c.phase()=="queue" && c.askedType("netOpen"));
  }
  for(const auto* mode:{"lan",""}) {
    // An app reply without a usable broker ends Find immediately, with one diagnostic and no retry.
    Clock clock;Copy c(clock,"alice",true);c.brokerMode=mode;
    if(c.brokerMode.empty()) c.noBroker=1;
    c.find();
    assert(c.match->next(ph,tx,&c.calls,tk,8192)==3 && ph=="idle" && !c.calls.ctx);
    assert(tx=="Online play through YouGame isn't available for this copy right now.");
    assert(c.site.logs.size()==1 && c.site.logs.front()==
      "YouGame online: the YouGame app gave this build no network access for online play "
      "(its yougame-native.json needs \"net\": \"yougame\"; a test build also needs online turned on)");
    for(int i=0;i<6;++i)c.pass(5000);
    assert(c.asked.size()==1 && str(c.asked.front(),"type")=="hello" && c.site.logs.size()==1);
    assert(c.match->next(ph,tx,&c.calls,tk,8192)==0 && !tx.empty());
  }
  {
    // A silent app still gets six attempts, each with five seconds to answer.
    Clock clock;Copy c(clock,"alice",true);c.delayHello=true;c.find();
    for(size_t attempt=1;attempt<=6;++attempt) {
      c.pass(4999);
      assert(c.phase()=="queue" && c.asked.size()==attempt);
      c.pass(1);
    }
    assert(c.asked.size()==6 && c.site.logs.empty());
    for(const auto& q:c.asked) assert(str(q,"type")=="hello");
    assert(c.match->next(ph,tx,&c.calls,tk,8192)==3 && ph=="idle" && !c.calls.ctx);
    assert(tx=="Online play through YouGame isn't available for this copy right now.");
    assert(c.match->next(ph,tx,&c.calls,tk,8192)==0 && !tx.empty());
  }
}
#ifndef _WIN32
void ring() {
  namespace S=yglink::section;
  std::string pattern=std::string(std::getenv("TMPDIR"))+"/ring.XXXXXX";
  const int fd=mkstemp(pattern.data());assert(fd>=0);unlink(pattern.c_str());assert(ftruncate(fd,S::SIZE)==0);
  auto* m=static_cast<uint8_t*>(mmap(nullptr,S::SIZE,PROT_READ|PROT_WRITE,MAP_SHARED,fd,0));assert(m!=MAP_FAILED);S::init(m);
  int out[2],in[2];assert(pipe(out)==0 && pipe(in)==0);
  for(int f:{out[0],out[1],in[0],in[1]})assert(fcntl(f,F_SETFL,fcntl(f,F_GETFL)|O_NONBLOCK)==0);
  const auto handles=value(Object().raw("posix",Object().num("version",1).num("section",fd).num("wake",out[1]).num("wait",in[0]).num("size",S::SIZE).text()).text());
  auto c=MatchChannel::open(handles);assert(c && c->state(7)==MatchChannel::Connecting);
  S::put16le(m+S::OFF_LINK_ID,7);S::store_byte(m+S::OFF_LINK_STATE,S::UP);
  assert(c->state(7)==MatchChannel::Up);c->send(7,"hello",5);
  S::Reader reader{m+S::OUT_RING,0};uint16_t id=0,n=0;uint8_t bytes[1200];
  assert(reader.pop(&id,bytes,&n)==S::Pop::Ok && id==7 && n==5 && std::memcmp(bytes,"hello",5)==0);
  S::Writer writer{m+S::IN_RING,0};assert(writer.push(7,reinterpret_cast<const uint8_t*>("world"),5)==S::Push::Ok);
  assert(c->read(7,bytes,0)==5 && std::memcmp(bytes,"world",5)==0);
  for(uint16_t link:{9,7}) assert(writer.push(link,bytes,5)==S::Push::Ok);
  for(uint16_t link:{9,7}) assert(c->readAny(id,bytes)==5 && id==link);
  // Independent Rings never adopt the cached game-side descriptors, even on a rejected open.
  auto second=MatchChannel::open(handles);assert(second && second->state(7)==MatchChannel::Up);
  c.reset();assert(fcntl(fd,F_GETFD)>=0 && fcntl(out[1],F_GETFD)>=0 && fcntl(in[0],F_GETFD)>=0);
  c=MatchChannel::open(handles);assert(c && c->state(7)==MatchChannel::Up);second.reset();
  m[0]='X';assert(!MatchChannel::open(handles));m[0]='Y';
  const auto bad=value(Object().raw("posix",Object().num("version",1).num("section",fd).num("wake",out[1]).num("wait",in[0]).num("size",S::SIZE-1).text()).text());
  assert(!MatchChannel::open(bad));
  assert(ftruncate(fd,1)==0 && !MatchChannel::open(handles));assert(ftruncate(fd,S::SIZE)==0);
  S::init(m);S::put16le(m+S::OFF_LINK_ID,7);S::store_byte(m+S::OFF_LINK_STATE,S::UP);
  const int flags=fcntl(out[1],F_GETFL);assert(fcntl(out[1],F_SETFL,flags & ~O_NONBLOCK)==0);
  assert(!MatchChannel::open(handles));assert(fcntl(out[1],F_SETFL,flags)==0);
  const auto invalid=value(Object().raw("posix",Object().num("version",1).num("section",fd).num("wake",INT32_MAX).num("wait",in[0]).num("size",S::SIZE).text()).text());
  assert(!MatchChannel::open(invalid));
  assert(fcntl(fd,F_GETFD)>=0 && fcntl(out[1],F_GETFD)>=0 && fcntl(in[0],F_GETFD)>=0);
  assert(c->state(7)==MatchChannel::Up);
  close(out[0]);c->send(7,"closed doorbell",15); // no SIGPIPE on the calling game thread
  S::store_release(m+S::OFF_CLOSED,1);assert(c->state(7)==MatchChannel::Closed && c->read(7,bytes,0)==0);
  c.reset();assert(fcntl(fd,F_GETFD)>=0 && fcntl(out[1],F_GETFD)>=0 && fcntl(in[0],F_GETFD)>=0);
  close(fd);close(out[1]);close(in[0]);close(in[1]);munmap(m,S::SIZE);
}
#endif

}
const char* const CREATE=R"({"room_code":"KFQB"})";
const char* const JOIN=R"({"room":"ykfb"})";
V lastTicket(const Copy& c) {
  const V* found=nullptr;
  for (const auto& v:c.asked) if (str(v,"type")=="mpTicket") found=&v;
  assert(found);return *found;
}
// The key goes on beside the game's own matchmaker, in an ordinary search only.
void ownKeys() {
  for (bool app:{false,true}) for (const auto& [options,key]:std::vector<std::pair<const char*,std::string>>{
      {R"({"own_mm":"examplegame","own_mm_key":"start-1"})","start-1"},{R"({"own_mm":"examplegame"})",""},
      {R"({"own_mm_key":"start-1"})",""},{R"({"own_mm":"Example Game","own_mm_key":"start-1"})",""},
      {R"({"own_mm":"examplegame","own_mm_key":"Start 1"})",""},{R"({"own_mm":"examplegame","own_mm_key":7})",""},
      {R"({"own_mm":"examplegame","own_mm_key":"start-1","ranked":true})",""}}) {
    Clock clock;Copy c(clock,"alice",app);c.find("queue",options);
    const auto ask=lastTicket(c);
    assert(str(ask,"own_mm_key")==key && bool(ask.get("own_mm_key"))==!key.empty());
  }
  Clock clock;Copy c(clock,"alice");c.site.accountSetCase="signed";
  c.find("queue",R"({"mode":"bo3","pool":"omc-0:pplus-bo3","own_mm":"examplegame","own_mm_key":"start-1"})");c.pass(100);
  assert(str(lastTicket(c),"own_mm")=="examplegame" && !lastTicket(c).get("own_mm_key"));
}
// Create or join a room by its four-letter code with a YouGame sign-in: this library's own, or the app's.
void codeRooms() {
  for (bool app:{false,true}) for (bool create:{false,true})
  for (const std::string answer:{"ok","old","nocode","othercode","badroom","nocreate"}) {
    Clock clock;Copy c(clock,"alice",app);c.site.codeCase=answer;
    c.find(create?"create_room":"room",create?CREATE:JOIN);
    assert(c.site.tickets==1 && !c.askedType("omcQueue") && !c.askedType("mpFriendRoom"));
    const auto ask=lastTicket(c);
    assert(str(ask,"queue")=="private" && str(ask,"room")==(create?"":"YKFB") && str(ask,"room_code")==(create?"KFQB":""));
    if (answer=="ok" || (answer=="nocreate" && !create)) {
      assert(c.phase()=="room" && c.site.wires.size()==1 && c.site.wires[0]->url.find("/room/abcdef?")!=std::string::npos);
      const auto status=c.status();
      assert(str(status,"room")=="abcdef" && str(status,"room_code")==(create?"":"YKFB"));
      assert(str(status,"identity")==(app?"app":"library"));
      // Only the player who typed a code is told whose room it is.
      const auto* host=status.get("room_host");
      assert(create?!host:host && str(*host,"name")=="Ada" && str(*host,"game")=="Example \"Game\"");
      continue;
    }
    // The site didn't open the room that was asked for. Never play whoever else is there.
    assert(c.phase()=="idle" && c.site.wires.empty() && !c.askedType("netOpen"));
    assert(str(c.status(),"code")=="unsupported" && !str(c.status(),"error").empty());
  }
  for (bool app:{false,true}) {
    Clock clock;Copy c(clock,"alice",app);c.site.codeCase="2v2";c.find("room",JOIN);
    assert(c.phase()=="idle" && str(c.status(),"code")=="room_mode" && str(c.status(),"room_mode")=="2v2" && c.site.wires.empty());
    c.site.codeCase="no_room";c.find("room",JOIN);
    assert(c.phase()=="idle" && str(c.status(),"code")=="no_room" && str(c.status(),"error")=="Room not found.");
    const int asked=c.site.tickets;
    for (auto bad:{R"({"room":"YK1B"})",R"({"room":"YKFB","ranked":true})",R"({"room":"YKFB","room_code":"KFQB"})"}) {
      c.find("room",bad);assert(str(c.status(),"code")=="bad_options");
    }
    c.find("create_room",R"({"room_code":"YKFB"})");
    assert(str(c.status(),"code")=="bad_options" && c.site.tickets==asked);
  }
  // A signed-in host names no code: the site makes one. Any answer that isn't such a room ends the search.
  for (bool app:{false,true}) for (const char* options:{"{}",R"({"guest":false,"own_mm":"examplegame","own_mm_key":"start-1"})"})
  for (const std::string answer:{"ok","old","nocode","othercode","badroom","nocreate"}) {
    Clock clock;Copy c(clock,"alice",app);c.site.codeCase=answer;
    c.find("create_room",options);
    const auto ask=lastTicket(c);
    assert(c.site.tickets==1 && !c.askedType("omcQueue"));
    assert(ask.flag("create_room")==true && !ask.get("room_code") && !ask.get("room") && str(ask,"queue")=="private" && !ask.get("own_mm_key"));
    if (answer=="ok") {
      const auto status=c.status();
      assert(c.phase()=="room" && c.site.wires.size()==1 && str(status,"room")=="abcdef" && !status.get("room_code") && status.flag("room_welcomed")==false);
      for (int round=0;round<2;++round) {
        if (round) {
          c.match->leave(true); c.find("room",R"({"room":"abcdef"})");
          assert(!c.status().get("room_code") && c.status().flag("room_welcomed")==false);
        }
        c.site.wires.back()->message(R"({"t":"welcome","me":"alice","host":"alice","room":{"code":"abcdef","queue":"private"},"players":[{"id":"alice"}]})");
        clock.pump();
        assert(c.status().flag("room_welcomed")==true && str(c.status(),"room_code")=="YHLM");
      }
      continue;
    }
    assert(c.phase()=="idle" && c.site.wires.empty() && !c.askedType("netOpen"));
    assert(str(c.status(),"code")=="unsupported" && !c.status().get("room_code"));
  }
  {
    // A code the game named is never swapped for another one.
    Clock clock;Copy c(clock,"alice");c.site.codeCase="replaced";c.find("create_room",CREATE);
    assert(c.phase()=="idle" && c.site.wires.empty() && str(c.status(),"code")=="unsupported");
  }
  for (const char* options:{R"({"account":"auto"})",R"({"guest":true})",R"({"room_code":""})",R"({"room_code":null})",R"({"room_code":"KF1B"})"}) {
    Clock clock;Copy c(clock,"alice");c.site.codeCase="ok";c.find("create_room",options);
    assert(c.phase()=="idle" && str(c.status(),"code")=="bad_options" && !c.site.tickets);
  }
  // "auto": the sign-in when there is one, else a guest.
  for (bool saved:{false,true}) {
    Clock clock;Copy c(clock,"alice");c.site.codeCase="ok";
    if (!saved) c.site.secrets.clear();
    c.find("create_room",R"({"account":"auto","guest":true,"room_code":"KFQB"})");
    assert(c.phase()=="room" && c.askedType("mpTicket")==saved && c.askedType("omcQueue")!=saved);
    assert(str(c.status(),"identity")==(saved?"library":"guest") && !c.status().get("room_code"));
  }
}
// A signed-in search by connect code asks the app or the site first. Guest play is named only when they can't.
void directCodes() {
  const char* const GUEST="Direct matches aren't available here yet.";
  const char* const FIND=R"({"direct":"name#123"})";
  for (bool app:{false,true}) for (const char* options:{FIND,R"({"direct":"NAME#123","connect_code":"ME#1"})",
      R"({"account":"auto","guest":true,"direct":"NAME#123","connect_code":"ME#1"})"}) {
    Clock clock;Copy c(clock,"alice",app);c.site.directCase="waiting";
    c.find("direct",options);
    assert(c.phase()=="waiting" && c.site.tickets==1 && c.site.wires.empty() && !c.askedType("omcQueue"));
    assert(str(c.status(),"error").empty() && str(c.status(),"identity")==(app?"app":"library"));
    c.pass(7999);assert(c.site.tickets==1);
    c.site.directCase="ok";c.pass(1);
    assert(c.site.tickets==2 && c.phase()=="room" && str(c.status(),"room")=="abcdef" && c.site.wires.size()==1);
    assert(c.site.wires[0]->url.find("/room/abcdef?")!=std::string::npos);
    // A drop comes back by the long room id, never by the code.
    c.site.wires[0]->drop();c.pass(10);
    const auto again=lastTicket(c);
    assert(c.site.tickets==3 && str(again,"room")=="abcdef" && !again.get("direct"));
    // The other player left before a match: the search goes on with the same code.
    c.site.wires.back()->on.close(4409,"direct_retry",false);clock.pump();
    assert(c.phase()=="waiting");c.pass(1756);
    const auto retry=lastTicket(c);
    assert(c.phase()=="room" && str(retry,"direct")=="NAME#123" && !retry.get("room") && !retry.get("connect_code"));
    assert(!retry.get("omc_seed") && str(retry,"queue")=="private");
    c.match->leave(true);clock.pump();
    const int asked=c.site.tickets;c.pass(60000);
    assert(c.phase()=="idle" && c.site.tickets==asked);
  }
  // The other player left and the account changed before the search came back: never go on as the new one.
  for (bool app:{false,true}) for (bool waited:{false,true}) {
    Clock clock;Copy c(clock,"alice",app);c.site.directCase="ok";c.find("direct",FIND);
    assert(c.phase()=="room" && c.site.wires.size()==1);
    c.site.wires.back()->on.close(4409,"direct_retry",false);clock.pump();
    c.site.codePlayer="carol";
    if (waited) {
      c.site.directCase="waiting";c.pass(1756);
      assert(c.phase()=="waiting" && c.site.tickets==2);
      c.site.directCase="ok";c.pass(8000);
    } else c.pass(1756);
    assert(c.site.tickets==(waited?3:2) && c.phase()=="idle" && c.site.wires.size()==1);
    assert(str(c.status(),"code")=="room_player" && str(c.status(),"error")=="The YouGame account changed. Search again.");
    // The new account's own search is a fresh one.
    c.find("direct",FIND);assert(c.phase()=="room" && c.site.wires.size()==2);
  }
  // The app or the site was asked and can't do it: never whoever else is in that room.
  for (bool app:{false,true}) for (const std::string no:{"off","lookup","noecho"}) {
    Clock clock;Copy c(clock,"alice",app);c.site.directCase=no;c.find("direct",FIND);
    assert(c.site.tickets==1 && c.phase()=="idle" && c.site.wires.empty() && !c.askedType("netOpen") && !c.askedType("omcQueue"));
    assert(str(c.status(),"error")==GUEST && str(c.status(),"code")=="unsupported");
  }
  for (const char* page:{R"("ok":false,"error":"Unknown request type: mpTicket")",R"("ok":false,"code":"bad_request","error":"Invalid private invite")",
                         R"("ok":true,"result":{"ticket":"t.t","room":"abcdef","queue":"private"})",R"("ok":true,"result":{"code":"waiting"})",
                         R"("ok":true,"result":{"queue":"private"})"}) {
    Clock clock;Copy c(clock,"alice",true);c.pageAnswer=page;c.find("direct",FIND);
    assert(c.phase()=="idle" && c.site.wires.empty() && str(c.status(),"error")==GUEST && str(c.status(),"code")=="unsupported");
  }
  {
    // The app's page passes the site's own waiting answer on.
    Clock clock;Copy c(clock,"alice",true);c.pageAnswer=R"("ok":true,"result":{"code":"waiting","mode":"unranked","direct_code":true})";
    c.find("direct",FIND);assert(c.phase()=="waiting");
    c.pageAnswer.clear();c.site.directCase="ok";c.pass(5000);assert(c.phase()=="room" && c.site.tickets==1);
  }
  // Any other refusal keeps its own words. A limit waits.
  for (const auto& [answer,code]:std::vector<std::pair<std::string,std::string>>{{"files","build_mismatch"},{"collision","code_conflict"}}) {
    Clock clock;Copy c(clock,"alice");c.site.directCase=answer;c.find("direct",FIND);
    assert(c.phase()=="idle" && str(c.status(),"code")==code && str(c.status(),"error")!=GUEST && !str(c.status(),"error").empty());
  }
  {
    Clock clock;Copy c(clock,"alice");c.site.directCase="limited";c.find("direct",FIND);
    assert(c.phase()=="waiting" && c.site.tickets==1);c.pass(7999);assert(c.site.tickets==1);
    c.site.directCase="ok";c.pass(1);assert(c.phase()=="room");
  }
  // Signed out with "auto": the guest's own search, which needs the player's own code.
  for (bool own:{false,true}) {
    Clock clock;Copy c(clock,"alice");c.site.secrets.clear();
    c.find("direct",own?R"({"account":"auto","guest":true,"direct":"NAME#123","connect_code":"ME#1"})":R"({"account":"auto","direct":"NAME#123"})");
    assert(!c.askedType("mpTicket") && c.askedType("omcQueue")==own);
    if (own) assert(str(c.once("omcQueue"),"connect_code")=="ME#1" && str(c.once("omcQueue"),"direct")=="NAME#123");
    else assert(str(c.status(),"code")=="signedOut");
  }
  for (const auto& [bad,code]:std::vector<std::pair<const char*,const char*>>{{R"({"direct":"NAME"})","bad_code"},
      {R"({"direct":"NAME#123","connect_code":"ME"})","bad_code"},{R"({"direct":"ME#1","connect_code":"ME#1"})","own_code"},
      {R"({"direct":"NAME#123","ranked":true})","bad_options"},{R"({"direct":"NAME#123","room":"YKFB"})","bad_options"}}) {
    Clock clock;Copy c(clock,"alice");c.site.directCase="ok";c.find("direct",bad);
    assert(c.site.tickets==0 && str(c.status(),"code")==code);
  }
}
// An account and a guest meet in one room by code, whoever opened it.
void codeRoomMatches() {
  for (bool accountHosts:{false,true}) for (bool app:{false,true})
  for (const std::string after:{"return","moved","other","rematch","switched"}) {
    Clock clock;Copy a(clock,"alice",app && accountHosts),b(clock,"bob",app && !accountHosts);
    Copy& account=accountHosts?a:b;Copy& guest=accountHosts?b:a;
    const auto find=[&](Copy& c,bool create) {
      c.site.codeCase="ok";
      auto options=value(create?CREATE:R"({"room":"kfqb"})");
      if (&c==&guest) options.object.emplace_back("guest",value("true"));
      c.find(create?"create_room":"room",dump(options).c_str());
      assert(c.phase()=="room" && str(c.status(),"room")=="abcdef");
    };
    find(a,true);find(b,false);
    pair(a,b);
    assert(a.phase()=="matched" && b.phase()=="matched");
    assert(str(account.status(),"identity")==(app?"app":"library") && str(guest.status(),"identity")=="guest");
    assert(field(a.take(),"OMC_MODE")=="private" && field(b.take(),"OMC_MODE")=="private");
    for (auto* c:{&a,&b}) for (const auto& w:c->site.wires) assert(w->url.find("/room/abcdef?")!=std::string::npos);
    const auto n=account.site.wires.size();
    // The history key: the account's ticket names the session its result is signed with. A guest's own rules stay.
    const auto named=[&]{return str(lastTicket(account),"omc_session");};
    const auto signs=[&]{return str(value(MatchTest::request(*account.match)),"omc_session");};
    const auto key=named();
    assert(key.size()==64 && signs()==key);
    if (after=="rematch" || after=="switched") {
      account.calls.done(account.calls.ctx);account.calls.ctx=nullptr;account.pass(1);
      assert(account.phase()=="idle");
      if (after=="switched") account.site.codePlayer="carol";
      account.find("room",R"({"room":"abcdef"})");
      const auto ask=lastTicket(account);
      assert(str(ask,"queue")=="private" && str(ask,"room")=="abcdef" && !ask.get("create_room") && !ask.get("room_code"));
      assert(str(ask,"omc_session").size()==64 && str(ask,"omc_session")!=key); // a new Find, a new key
      if (after=="rematch") assert(account.phase()=="room" && account.site.wires.size()==n+1 && signs()==named());
      else assert(account.phase()=="idle" && str(account.status(),"code")=="room_player" && account.site.wires.size()==n);
      continue;
    }
    // The room's socket drops mid-match. The match keeps its own link whatever the site answers.
    if (after=="moved") account.site.codeCase="old";
    if (after=="other") account.site.codePlayer="carol";
    account.site.wires.back()->drop();account.pass(10);
    const auto ask=lastTicket(account);
    assert(account.site.tickets==2 && str(ask,"queue")=="private" && str(ask,"room")=="abcdef");
    assert(!ask.get("create_room") && !ask.get("room_code"));
    assert(str(ask,"omc_session")==key && signs()==key); // the same seat
    if (after=="return") {
      assert(account.site.wires.size()==n+1);
      welcome(account,accountHosts?"alice":"bob");
    } else assert(account.site.wires.size()==n);
    if (after=="moved") {
      account.site.codeCase="ok";account.pass(1000);
      assert(account.site.wires.size()==n+1);welcome(account,accountHosts?"alice":"bob");
    }
    account.pass(21000);
    assert(account.phase()=="matched");
  }
}
// Rooms says that the other player left. Only then may the game show the calm line instead of a lost connection.
void leftRoom() {
  for (const std::string frame:{R"({"type":"leave","player":{"id":"bob"},"reason":"left"})",
                                R"({"type":"roomClosed","reason":"host_left"})",
                                R"({"type":"leave","player":{"id":"bob"},"reason":"lost"})",
                                R"({"type":"leave","player":{"id":"bob"}})",
                                R"({"type":"leave","player":{"id":"carol"},"reason":"left"})","drop"}) {
    const bool left=frame.find("\"bob\"},\"reason\":\"left\"")!=std::string::npos || frame.find("host_left")!=std::string::npos;
    Clock clock;Copy a(clock,"alice"),b(clock,"bob");a.site.codeCase=b.site.codeCase="ok";
    a.find("create_room",CREATE);b.find("room",R"({"room":"kfqb"})");pair(a,b);a.take();
    assert(a.phase()=="matched" && !a.status().get("room_left"));
    if (frame=="drop") a.site.wires.back()->drop(); else a.site.wires.back()->message(frame);
    a.pass(10);
    assert(bool(a.status().get("room_left"))==left);
    if (left) assert(!str(a.status(),"room_left").empty());
    // It outlives the match, and the next Find forgets it.
    a.calls.done(a.calls.ctx);a.calls.ctx=nullptr;a.pass(10);
    assert(bool(a.status().get("room_left"))==left);
    a.find("room",R"({"room":"kfqb"})");
    assert(!a.status().get("room_left"));
  }
}
// The app gives an old copy no network and never says why. Ask the site once, then end with its reason.
void oldCopy() {
  struct Case { const char* name; Answer answer; const char* code; const char* text; };
  const Case cases[]={
    {"update_required",Answer::bad("update_required","A newer version of this game is out. Update to play online."),"update_required","A newer version of this game is out. Update to play online."},
    {"old_build",Answer::bad("old_build","Update this game to play online."),"old_build","Update this game to play online."},
    {"build_replaced",Answer::bad("build_replaced","This copy is out of date. Update it to play online."),"build_replaced","This copy is out of date. Update it to play online."},
    {"a ticket for an older copy",Answer::good(R"({"ticket":"fixture","url":"wss://rooms-staging.yougame.co/branch","updateAvailable":"0.2.68"})"),"update_required","This version is out of date. Get the new one from the game's YouGame page."},
    {"an ordinary ticket",Answer::good(R"({"ticket":"fixture","url":"wss://rooms-staging.yougame.co/branch","updateAvailable":null})"),"app_not_ready",""},
    {"old app",Answer::bad("app_update_required","Unsupported."),"app_update_required","Your YouGame app is out of date. Update it to play online."},
    {"unknown build",Answer::bad("unknown_build","YouGame doesn't recognise this copy."),"app_not_ready",""},
    {"another refusal",Answer::bad("busy","YouGame is busy."),"app_not_ready",""},
    {"no answer",Answer::bad("",""),"app_not_ready",""},
  };
  const char* targets[]={
    R"({"account":"auto","guest":true})",
    R"({"account":"auto","guest":true,"mode":"cup","pool":"omc-0:pplus-cup","cup":"KFQBTX"})",
    R"({"account":"auto","mode":"bo3","pool":"omc-0:pplus-bo3"})"};
  for (const auto& one:cases) for (const char* target:targets) {
    Clock clock; Copy c(clock,"sky",true);
    c.site.accountSetCase="app"; c.site.cupCase="app";
    c.delayHello=c.delayTicket=true;
    c.find("queue",target);
    const auto old=R"({"signedIn":true,"omcCup":1,"omcNativeRanked":1})";
    int waited=0;
    for (;waited<30 && !c.askedType("mpTicket");++waited) {
      for (const auto& a:std::vector<V>(c.asked)) if (str(a,"type")=="hello") c.answer(a,Answer::good(old));
      clock.pump();
      if (!c.askedType("mpTicket")) c.pass(500);
    }
    assert(waited>=16 && waited<30 && c.phase()=="queue"); // not before the eight seconds are over
    const auto asked=c.once("mpTicket");
    for (const char* key:{"cup","room","direct","omc_session","omc_player","omc_seed","own_mm"}) assert(!asked.get(key));
    assert(num(asked,"players")==2 && !asked.get("lobby")->get("compatibility"));
    const auto hellos=std::count_if(c.asked.begin(),c.asked.end(),[](const V& a){return str(a,"type")=="hello";});
    if (std::string(one.name)=="no answer") { c.pass(6000); assert(c.phase()=="queue"); c.pass(4000); }
    else { c.answer(asked,one.answer); clock.pump(); }
    const auto ended=c.status();
    assert(str(ended,"phase")=="idle" && str(ended,"code")==one.code);
    if (*one.text) assert(str(ended,"error")==one.text);
    // It ends there: no guest, no other search, no connection, and no second question.
    c.pass(60000);
    assert(c.phase()=="idle" && str(c.status(),"code")==one.code);
    c.once("mpTicket");
    assert(hellos==std::count_if(c.asked.begin(),c.asked.end(),[](const V& a){return str(a,"type")=="hello";}));
    assert(!c.askedType("omcQueue") && !c.askedType("netOpen") && !c.askedType("signIn") && c.site.wires.empty() && !c.match->guest());
  }
  // Cancelled while the question is out: a late answer changes nothing.
  Clock clock; Copy c(clock,"sky",true);
  c.delayHello=c.delayTicket=true;
  c.find("queue",targets[0]);
  while (!c.askedType("mpTicket")) {
    for (const auto& a:std::vector<V>(c.asked)) if (str(a,"type")=="hello") c.answer(a,Answer::good(R"({"signedIn":true})"));
    clock.pump();
    if (!c.askedType("mpTicket")) c.pass(500);
  }
  c.match->cancel(); c.answer(c.once("mpTicket"),cases[0].answer); clock.pump();
  assert(c.phase()=="idle" && !c.status().get("error"));
}
// A guest hears that a newer version is out. Nothing about the search may depend on that answer.
void newerVersion() {
  struct Case { const char* name; HttpReply age; bool silent, hashLater, out; };
  const Case cases[]={
    {"replaced, still plays",{200,R"({"build_id":"old","current":false,"replaced":true})"},false,false,true},
    {"replaced",{410,R"({"error":"Replaced build"})"},false,false,true},
    {"current",{200,R"({"build_id":"now","current":true})"},false,false,false},
    {"unknown",{404,R"({"error":"Unknown build"})"},false,false,false},
    {"busy",{429,"{}"},false,false,false},
    {"silent",{},true,false,false},
    {"program still being read",{410,"{}"},false,true,false},
  };
  for (const auto& one:cases) for (const bool room:{false,true}) {
    Clock clock; Copy c(clock,"sky");
    c.site.secrets.clear();
    c.site.age=one.age; c.site.ageSilent=one.silent; c.site.hashLater=one.hashLater;
    c.site.cupCase="guest";
    c.find("queue",R"({"guest":true,"mode":"cup","pool":"omc-0:pplus-cup","cup":"KFQBTX"})");
    if (room) c.find("queue",R"({"guest":true,"mode":"cup","pool":"omc-0:pplus-cup","cup":"KFQBTX"})");
    const auto status=c.status();
    // The same search in every case, at the same moment.
    assert(str(status,"phase")=="queue" && status.flag("queued")==true && !status.get("error"));
    assert(c.site.tickets==1+room && c.site.wires.back()->open);
    assert((status.flag("newer_version")==true)==one.out && bool(status.get("newer_version"))==one.out);
    assert(c.site.ageAsks()==(one.hashLater?0:1)); // a second search soon after doesn't ask again
    for (const auto& r:c.site.requests) if (r.url.find("by-file")!=std::string::npos)
      assert(r.bearer.empty() && r.body.empty() && r.url.find("sha256="+std::string(64,'a'))!=std::string::npos);
    if (one.hashLater) {
      c.site.hashed(std::string(64,'a')); clock.pump();
      assert(c.status().flag("newer_version")==true && c.phase()=="queue");
    }
    c.pass(1000);
    assert(c.phase()=="queue" && c.site.wires.back()->open && c.site.tickets==1+room);
    c.match->cancel(); clock.pump();
    assert(bool(c.status().get("newer_version"))==(one.out || one.hashLater)); // about the copy, not the search
  }
  // The host can go while the program is still being read.
  Clock clock; Copy c(clock,"sky");
  c.site.secrets.clear(); c.site.hashLater=true; c.site.cupCase="guest";
  c.find("queue",R"({"guest":true,"mode":"cup","pool":"omc-0:pplus-cup","cup":"KFQBTX"})");
  c.host->end(); c.site.hashed(std::string(64,'a')); clock.pump();
  assert(!c.site.ageAsks());
}
int main() {
  {
    Clock clock; Copy c(clock,"alice",true); c.delayTicket=true;
    const auto target=R"({"account":"auto","guest":true,"pool":"omc-0:pplus","direct":"abc#9","connect_code":"ME#1"})";
    c.find("direct",target);
    const auto first=c.once("mpTicket");
    assert(str(first,"direct")=="ABC#9" && str(first,"queue")=="private" && !first.get("connect_code"));
    c.answer(first,Answer::bad("choose_opponent_game","Choose."));
    assert(str(c.status(),"code")=="choose_opponent_game");
    c.asked.clear();
    c.find("direct",R"({"account":"auto","guest":true,"pool":"omc-0:pplus","direct":"abc#9","opponent_game":"yougame"})");
    const auto asked=c.once("mpTicket");
    assert(str(asked,"opponent_game")=="yougame" && str(asked,"direct")=="ABC#9");
    c.answer(asked,Answer::good(R"({"code":"waiting","direct_code":true,"retryAfter":5,"retry_after":8})"));
    assert(c.phase()=="waiting" && !c.askedType("omcQueue"));
    c.asked.clear(); c.pass(7999); assert(!c.askedType("mpTicket")); c.pass(1);
    const auto again=c.once("mpTicket");
    assert(str(again,"opponent_game")=="yougame" && str(again,"direct")=="ABC#9");
    c.answer(again,Answer::bad("not_found","No room."));
    assert(str(c.status(),"code")=="not_found" && !c.askedType("netOpen"));
    c.asked.clear(); c.find("direct",target);
    c.answer(c.once("mpTicket"),Answer::good(R"({"queue":"private","room":"abcdef","ticket":"legacy"})"));
    assert(str(c.status(),"code")=="unsupported" && !c.askedType("netOpen"));
    c.asked.clear(); c.find("direct",target);
    c.answer(c.once("mpTicket"),Answer::good(R"({"direct_code":true,"code":"waiting"})"));
    c.pass(600000); assert(str(c.status(),"code")=="timeout" && !c.askedType("netOpen"));
    c.asked.clear(); c.find("queue",target);
    assert(!c.askedType("mpTicket") && !c.askedType("omcQueue") && str(c.status(),"code")=="bad_options");
  }
  for (const char* target : {R"({"opponent_game":"yougame"})",R"({"opponent_game":null})"}) {
    Clock clock; Copy c(clock,"alice",true); c.find("queue",target);
    assert(str(c.status(),"code")=="bad_options" && !c.askedType("mpTicket"));
  }
  for (const char* target : {R"({"direct":"ABC#9","opponent_game":" "})",R"({"direct":"ABC#9","opponent_game":3})"}) {
    Clock clock; Copy c(clock,"alice",true); c.find("direct",target);
    assert(str(c.status(),"code")=="bad_options" && !c.askedType("mpTicket"));
  }
  for (bool beforePump : {true,false}) {
    Clock clock; Copy c(clock,"alice",true); c.delayTicket=c.delaySocket=true;
    c.find("direct",R"({"account":"auto","pool":"omc-0:pplus","direct":"ABC#9"})");
    const auto first=c.once("mpTicket");
    const auto cancel=c.match->resetSnapshot(); // Cancel and Find have been submitted by the game.
    const auto replacement=c.match->resetSnapshot(true);
    auto resume=[&] {
      c.match->leave(true,cancel); c.asked.clear();
      MatchTest::postedDirect(*c.match,replacement); c.pass(1);
    };
    if (!beforePump) resume();
    c.answer(first,Answer::good(R"({"queue":"private","room":"abcdef","ticket":"fixture","direct_code":true,"opponent_game":"yougame","opponent_code":"ABC#9"})"));
    assert(!c.askedType("netOpen") && !c.status().get("opponent_code"));
    if (beforePump) resume();
    const auto second=c.once("mpTicket");
    assert(str(second,"direct")=="PAL#3");
    c.answer(second,Answer::good(R"({"code":"waiting","direct_code":true})"));
    assert(c.phase()=="waiting" && !c.askedType("netOpen"));
  }
  {
    Clock clock; Copy c(clock,"alice",true); c.delayTicket=true;
    c.find();
    const auto first=c.once("mpTicket");
    const auto replacement=c.match->resetSnapshot(true);
    c.answer(first,Answer::bad("no_room","No room."));
    assert(!c.status().get("code"));
    c.asked.clear(); MatchTest::postedQueue(*c.match,replacement); c.pass(1);
    c.answer(c.once("mpTicket"),Answer::bad("no_room","No room."));
    assert(str(c.status(),"code")=="no_room");
  }
  oldCopy();
  newerVersion();
  ownKeys();codeRooms();directCodes();codeRoomMatches();leftRoom();
  versionNotices();
  focusOnJoin();
  cupSets();
  cupReturns();
  cupOrganizer();
  cupEndings();
  cupSecondDrop();
  cupNextPlayer();
  setTickets();
  cupCarried();
  rankedSets();
  repeatedFindName();
  heldInvite(); heldInviteBounds(); firstMatchName();
  placementTickets();
  placementRetries();
  engineRelease();
  singlesBytes();
  playerCounts();
#ifndef _WIN32
  ring();
#endif
  {
    Clock clock; Copy c(clock,"alice");
    c.site.secrets.clear();
    c.find("queue",R"({"ask_sign_in":false})");
    assert(c.phase()=="idle" && !c.askedType("signIn") && !c.askedType("matchFailed"));
    c.site.pendingSignIn=true; c.find();
    assert(c.phase()=="signing_in" && c.askedType("signIn"));
    c.match->line(R"(yg {"push":{"type":"signInExpired"}})"); clock.pump();
    assert(str(c.once("matchFailed"),"reason")=="signin");
  }
  {
    Clock clock; Copy c(clock,"alice");
    c.match->find("queue","{}");
    c.match->hold(true); clock.pump(); // paused while the ticket was in flight
    auto q=c.site.wires.front();
    const auto count=[&](const std::string& type) {
      int n=0; for (const auto& line:q->sent) n+=str(value(line),"type")==type; return n;
    };
    const auto offer=Object().str("type","proposal").str("id",proposal).text();
    c.match->hold(true); q->message(offer); clock.pump();
    assert(count("pause")==1 && !count("accept") && !count("decline") && c.phase()=="queue");
    c.match->hold(false); c.match->hold(false); clock.pump();
    q->message(offer); q->message(offer); clock.pump();
    assert(count("resume")==1 && count("accept")==1 && c.phase()=="proposed");
    std::string ph,tx,tk;
    assert(c.match->next(ph,tx,nullptr,tk,8192)==1 && ph=="proposed");
    q->message(Object().str("type","cancelled").str("proposal",std::string(32,'b')).text()); clock.pump();
    assert(c.phase()=="proposed");
    q->message(Object().str("type","cancelled").str("proposal",proposal).text()); clock.pump();
    assert(c.phase()=="queue" && c.match->next(ph,tx,nullptr,tk,8192)==1 && ph=="queue");
    assert(c.site.tickets==1 && q->open);
  }
  {
    Clock clock; Copy c(clock,"alice",true); c.find();
    // The desktop broker uses strict equality with the JSON boolean.
    assert(c.once("netOpen").flag("accept")==true);
    assert(c.site.wires.front()->url.find("accept=1")!=std::string::npos);
  }
  {
    Clock clock;Copy c(clock,"alice");c.find();
    auto q=c.site.wires.front();
    auto offer=[&](const std::string& id) {
      q->message(Object().str("type","proposal").str("id",id).text());clock.pump();
    };
    const std::string replacement(32,'c');
    offer(proposal);q->drop();clock.pump();q=c.site.wires.back();
    const auto count=q->sent.size();
    offer(proposal);assert(q->sent.size()==count);
    offer(replacement);
    assert(str(value(q->sent.back()),"type")=="accept" && str(value(q->sent.back()),"proposal")==replacement);
    for (const auto& id:{proposal,replacement}) {
      q->message(Object().str("type","go").str("proposal",id).str("room","abcdef").num("slot",0).text());
      clock.pump();assert(c.phase()==(id==replacement?"room":"proposed"));
    }
  }
  for (bool early:{true,false}) {
    Clock clock; Copy c(clock,"alice"); c.find();
    if (!early) c.pass(11000);
    auto q=c.site.wires.front();
    q->message(Object().str("type","proposal").str("id",proposal).text()); clock.pump();
    assert(c.phase()=="proposed");
    q->drop(); clock.pump();
    assert(c.site.wires.size()==2 && c.phase()=="proposed");
    q=c.site.wires.back();
    const auto replay=[&](const std::string& id) {
      q->message(Object().str("type","go").str("proposal",id).str("room","abcdef").num("slot",0).text());
      clock.pump();
    };
    replay(std::string(32,'b'));
    assert(c.phase()=="proposed" && c.site.wires.size()==2);
    if (early) {
      c.match->hold(true); replay(proposal);
      assert(c.site.wires.size()==2);
      q->message(Object().str("type","cancelled").str("proposal",proposal).text()); clock.pump();
      c.match->hold(false); replay(proposal);
      assert(c.phase()=="queue" && c.site.wires.size()==2);
    } else {
      replay(proposal);
      assert(c.phase()=="room" && c.site.wires.size()==3);
    }
  }
  {
    Clock clock; Copy c(clock,"alice",true); c.delaySocket=true; c.find();
    const auto old=c.once("netOpen");
    std::vector<V> local;
    c.match->localSend=[&](const std::string& line) {
      local.push_back(value(line.substr(3))); return true;
    };
    c.find("queue",R"({"guest":true})");
    c.answer(local.front(),Answer::good(R"({"app":false,"netBroker":{"mode":"internet"}})"));
    c.answer(local.back(),Answer::good(R"({"ticket":"guest"})"));
    assert(str(local.back(),"type")=="playerSeat");
    c.answer(local.back(),Answer::bad("unavailable","No seat."));
    assert(str(local.back(),"type")=="netOpen");
    c.answer(local.back(),Answer::good(R"({"conn":1})"));
    const auto count=local.size();
    c.answer(old,Answer::good(R"({"conn":1})"));
    assert(num(c.once("netClose"),"conn")==1 && local.size()==count && c.phase()=="queue");
    c.match->line(R"(yg {"push":{"type":"net","conn":1,"event":"close","code":1000}})",Match::Broker::App);
    assert(c.phase()=="queue" && local.size()==count);
    c.match->cancel(); // local is still alive
  }
  // A failed room reports exactly once before an automatic retry discards its context.
  {
    Clock clock; Copy c(clock,"alice"); c.find(); go(c,0); c.pass(61000);
    const auto& failure=c.once("matchFailed");
    assert(str(failure,"room")=="abcdef" && failure.flag("queued")==true);
    assert(str(failure,"reason")=="peer_silent" && !str(failure,"text").empty());
    assert(c.phase()=="queue" && !c.askedType("directClose"));
  }
  for (const auto* reply:{"no","silent","failed"}) {
    Clock clock; Copy c(clock,"alice"); c.find(); go(c,0); welcome(c,"alice");
    auto room=c.site.wires.back();
    room->message(R"({"t":"msg","from":"bob","d":{"k":"got"}})");
    if (std::string(reply)=="no") room->message(R"({"t":"msg","from":"bob","d":{"k":"link","v":"no"}})");
    if (std::string(reply)=="failed") room->message(R"({"t":"msg","from":"bob","d":{"k":"failed"}})");
    c.pass(1); c.pass(28000);
    assert(str(c.once("matchFailed"),"reason")==(std::string(reply)=="silent"?"peer_silent":"peer_no"));
    assert(num(c.once("directClose"),"link")==1 && c.phase()=="queue");
  }
  {
    Clock clock; Copy c(clock,"bob"); c.find("room",R"({"room":"abcdef"})"); welcome(c,"bob");
    c.match->line(R"(yg {"push":{"type":"direct","event":"close","link":1,"code":"peer_left"}})");
    clock.pump();
    const auto& failure=c.once("matchFailed");
    assert(str(failure,"reason")=="peer_no" && str(failure,"link")=="peer_left");
    assert(str(failure,"room")=="abcdef" && failure.flag("queued")==false);
    assert(c.phase()=="idle" && num(c.once("directClose"),"link")==1);
  }
  {
    Clock clock; Copy c(clock,"alice"); c.find(); go(c,0); welcome(c,"alice");
    c.match->cancel(); c.match->cancel(); clock.pump();
    assert(!c.askedType("matchFailed") && num(c.once("directClose"),"link")==1);
  }
  {
    Clock clock; Copy c(clock,"alice"); c.delayOpen=true; c.find(); go(c,0); welcome(c,"alice");
    const auto request=c.once("directOpen");
    c.match->cancel(); clock.pump();
    assert(!c.askedType("directClose"));
    c.answer(request,Answer::good(R"({"link":42})")); clock.pump();
    assert(!c.askedType("matchFailed") && num(c.once("directClose"),"link")==42);
  }
  {
    Clock clock; Copy c(clock,"alice"); c.delayOpen=true; c.find(); go(c,0); welcome(c,"alice");
    const auto request=c.once("directOpen");
    c.match->localSend=[](const std::string& line) { assert(str(value(line.substr(3)),"type")!="directClose"); return true; };
    c.find("queue",R"({"guest":true})");
    c.answer(request,Answer::good(R"({"link":33})")); clock.pump();
    assert(num(c.once("directClose"),"link")==33); // still goes to the original non-guest broker
  }
  {
    Clock clock; Copy c(clock,"alice",true); c.helloRoom="abcdef"; c.find();
    assert(str(c.once("mpFriendRoom"),"room")=="abcdef");
    c.match->cancel(); c.find();
    assert(str(c.once("mpTicket"),"room").empty()); // the cached room is single-use
  }
  {
    Clock clock; Copy c(clock,"alice"); c.delayOpen=true; c.find(); go(c,0); welcome(c,"alice");
    const auto request=c.once("directOpen");
    c.pass(23000); // settled "no", same search, still waiting for the peer
    c.answer(request,Answer::good(R"({"link":23})")); clock.pump();
    c.match->cancel(); clock.pump();
    assert(num(c.once("directClose"),"link")==23);
  }
  {
    Clock clock; Copy c(clock,"alice"); c.find(); go(c,0); welcome(c,"alice");
    c.site.wires.back()->drop(); clock.pump();
    assert(str(c.once("matchFailed"),"reason")=="room_closed");
  }
  tickets(false);tickets(true);quiet();equivalence();opponentName();v2();relayed(true);relayed(true,false,MatchConfig::PeerFault::None,true);relayed(false);relayed(true,true);
  { // the site's voucher rides beside the identity (libomc 73e16d0+); none without one
    Clock clock;Copy a(clock,"alice",false),b(clock,"bob",false);a.fakeSeat=b.fakeSeat=true;a.find();b.find();go(a,0);go(b,1);pair(a,b);
    const auto at=a.take();assert(field(at,"OMC_IDENTITY").size()==272 && field(at,"OMC_VOUCHER")=="ABCDEF01");
  }
  {
    Clock clock;Copy c(clock,"alice");MatchTest::wipes(*c.match,false);MatchTest::wipes(*c.match,true);
    MatchTest::ready(*c.match);char bytes[4096];assert(c.match->take(bytes,sizeof bytes)==96);MatchTest::consumed(*c.match);
  }
  {
    Clock clock;Copy c(clock,"bob");c.find();go(c,1);welcome(c,"bob");
    const auto code=[&](char hex){c.site.wires.back()->message(Object().str("t","msg").str("from","alice").raw("d",Object().str("k","code").str("v",std::string(64,hex)).text()).text());clock.pump();};
    code('A');code('a');code('B'); // same bytes are accepted; another secret cannot replace them
    c.site.wires.back()->message("{\"t\":\"msg\",\"from\":\"alice\",\"d\":{\"k\":\"link\",\"v\":\"yes\"}}");
    clock.pump();c.match->tick();clock.pump();assert(c.phase()=="matched" && field(c.take(),"OMC_SECRET")==std::string(64,'a'));
    code('B');MatchTest::consumed(*c.match); // late codes cannot repopulate wiped launch keys
  }
  { // omc join codes (reference values from libomc's own algorithm)
    std::string s;for(int i=1;i<=10;i++)s+=char(i);
    assert(matchJoinCode(s)=="041061050R3GG28A00000000030G");
    assert(matchCodeSecret("041061050R3GG28A00000000030G")==s);
    assert(matchCodeSecret("041061050r3gg-28a0410610zj2bg")==s); // with an address, lowercase and dashes
    assert(matchCodeSecret("041061050R3GG28A000000000300").empty()); // bad check byte
    assert(matchCodeSecret("041061050R3GG28A").empty() && matchCodeSecret("").empty() && matchCodeSecret("U").empty());
    Clock clock;Copy c(clock,"bob");c.find();go(c,1);welcome(c,"bob");
    c.site.wires.back()->message(Object().str("t","msg").str("from","alice").raw("d",Object().str("k","code").str("v","041061050R3GG28A0410610ZJ2BG").text()).text());clock.pump();
    c.site.wires.back()->message("{\"t\":\"msg\",\"from\":\"alice\",\"d\":{\"k\":\"link\",\"v\":\"yes\"}}");
    clock.pump();c.match->tick();clock.pump();assert(c.phase()=="matched" && field(c.take(),"OMC_SECRET")=="0102030405060708090a");
  }
  {
    Clock clock;Copy c(clock,"alice");c.find();auto q=c.site.wires[0];c.match->cancel();clock.pump();
    assert(c.phase()=="idle" && !q->open);bool cancel=false;for(auto& s:q->sent)cancel|=str(value(s),"t")=="cancel";assert(cancel);
  }
  {
    Clock clock;Copy c(clock,"alice");c.channel->up=MatchChannel::Connecting;c.find();go(c,0);welcome(c,"alice");
    for (const auto& d:{Object().str("k","got").text(),Object().str("k","link").str("v","yes").text()})
      c.site.wires.back()->message(Object().str("t","msg").str("from","bob").raw("d",d).text());
    clock.pump();c.pass(23000);
    bool told=false;for(const auto& s:c.site.wires[0]->sent)told|=str(value(s),"type")=="didnt-start";
    assert(str(c.once("matchFailed"),"reason")=="link_no" && num(c.once("directClose"),"link")==1);
    assert(told && c.site.tickets==1);c.pass(5000);assert(c.site.tickets==2 && c.phase()=="queue");
  }
  {
    Clock clock;Copy a(clock,"alice"),b(clock,"bob");a.find("friend","{\"name\":\"bob\"}");b.find("friend","{\"name\":\"alice\"}");
    assert(a.site.wires.size()==1 && a.site.wires[0]->url.find("/room/abcdef")!=std::string::npos && a.site.wires[0]->url.find("accept=1")==std::string::npos);
    pair(a,b);assert(field(a.take(),"OMC_MACHINE")=="0" && field(b.take(),"OMC_MACHINE")=="1");
  }
  {
    // Friend room: the first opponent leaves before the match starts; the next one's code must win.
    Clock clock;Copy b(clock,"bob");b.find("friend","{\"name\":\"alice\"}");auto w=b.site.wires.back();
    const auto say=[&](const char* from,const std::string& d){w->message(Object().str("t","msg").str("from",from).raw("d",d).text());b.loop.pump();};
    const auto code=[](char x){return Object().str("k","code").str("v",matchJoinCode(std::string(10,x))).text();};
    w->message(Object().str("t","welcome").str("me","bob").str("host","carol").raw("players","[{\"id\":\"carol\"},{\"id\":\"bob\"}]").text());b.loop.pump();
    say("carol",code('\x11'));assert(b.phase()=="room");
    w->message(Object().str("t","players").raw("players","[{\"id\":\"bob\"}]").text());b.loop.pump();
    w->message(Object().str("t","players").str("host","alice").raw("players","[{\"id\":\"alice\"},{\"id\":\"bob\"}]").text());b.loop.pump();
    b.match->tick();b.loop.pump();say("alice",code('\x22'));say("alice",Object().str("k","link").str("v","yes").text());
    assert(b.phase()=="matched" && field(b.take(),"OMC_SECRET")=="22222222222222222222");
  }
  {
    Clock clock;Copy c(clock,"alice");c.site.secrets.clear();c.site.pendingSignIn=true;c.find();assert(c.phase()=="signing_in");
    {char out[2048];assert(c.match->status(out,sizeof out)>0);assert(str(value(out),"text").find("enter the code")!=std::string::npos);} // shown even when a browser "opened"
    c.site.pendingSignIn=false;c.pass(5500);assert(c.site.tickets==1 && c.phase()=="queue");
  }
  {
    Clock clock;Copy c(clock,"alice");c.noBroker=2;c.find();assert(!c.askedType("mpTicket"));c.pass(5000);c.pass(5000);assert(c.askedType("mpTicket") && c.phase()=="queue");
    // The ticket request carries the copy's omc name tag, lower case, for the site's equivalence group lookup.
    for(const auto& q:c.asked) if(str(q,"type")=="mpTicket") assert(str(q,"omc_fingerprint")==std::string(64,'f') && str(q,"copy_build").empty());
  }
  {
    // The game's omc HELLO name goes on the ticket for the pool's build-pair record; an over-long one doesn't.
    Clock clock;Copy c(clock,"alice");c.find("queue","{\"copy_build\":\"Your Game v1.2.3\"}");
    bool seen=false;for(const auto& q:c.asked) if(str(q,"type")=="mpTicket") {seen=true;assert(str(q,"copy_build")=="Your Game v1.2.3");}
    assert(seen);
    Clock clock2;Copy d(clock2,"bob");const std::string long_="{\"copy_build\":\""+std::string(257,'x')+"\"}";d.find("queue",long_.c_str());
    for(const auto& q:d.asked) if(str(q,"type")=="mpTicket") assert(str(q,"copy_build").empty());
  }
  {
    Clock clock;Copy c(clock,"alice");c.find();go(c,0);c.pass(61000);bool told=false;for(const auto& s:c.site.wires[0]->sent)told|=str(value(s),"type")=="didnt-start";assert(told);
  }
  {
    // The app refuses every renewal. Never reopen the stale ticket, and stop at the link's deadline.
    Clock clock;Copy a(clock,"alice",true),b(clock,"bob");a.find();b.find();go(a,0);go(b,1);pair(a,b);a.take();
    a.site.wires.back()->drop();clock.pump();
    a.site.failTickets=true;
    for(int i=0;i<200;++i) a.pass(100);
    assert(a.phase()=="idle" && a.site.wires.size()==2 && a.site.tickets>1 && a.site.tickets<20);
    const int tries=a.site.tickets;a.pass(30000);assert(a.site.tickets==tries);
  }
  // Standalone, the app's friend page, and the in-app mpTicket fallback.
  for (int broker:{0,1,2}) {
    Clock clock;Copy c(clock,"alice",broker!=0);c.inViewPage=broker==2;
    c.find("room",R"({"room":"abcdef"})");
    assert(c.phase()=="room" && c.site.tickets==1 && c.site.wires.size()==1);
    Copy typed(clock,"bob",broker!=0);typed.inViewPage=broker==2;
    typed.find("room",R"({"room":"ABCdef"})");
    assert(typed.phase()=="room" && typed.site.tickets==1 && typed.site.wires.size()==1);
    assert(typed.site.wires[0]->url.find("/room/abcdef")!=std::string::npos);
  }
  for (int broker:{0,1,2}) for (bool ignored:{false,true}) {
    Clock clock;Copy c(clock,"alice",broker!=0);c.inViewPage=broker==2;
    c.site.ignoreRoom=ignored;
    c.find("room",ignored?R"({"room":"abcdef"})":R"({"room":"fedcba"})");
    assert(c.site.tickets==1 && c.phase()=="idle" && c.site.wires.empty() && !c.askedType("netOpen"));
    assert(str(c.status(),"error")=="The room couldn't be opened. Try again later.");
  }
  {
    Clock clock;Copy c(clock,"alice",true);c.find("invite");assert(c.askedType("mpFriend") && c.askedType("mpFriendRoom") && c.phase()=="room");
  }
  {
    Clock clock;Copy c(clock,"alice");c.find("room","{\"room\":\"abcdef\"}");assert(c.phase()=="room" && c.site.wires[0]->url.find("/room/abcdef")!=std::string::npos);
  }
  {
    // An invited friend still getting the build: the app's roomPreparing push. The room says so with "preparing":true
    // (games hold their own "nobody came" wait on it); each word counts for 60 s, 15 minutes at most; done ends it.
    Clock clock;Copy c(clock,"alice");c.find("room","{\"room\":\"abcdef\"}");
    auto status=[&]{char out[2048];assert(c.match->status(out,sizeof out)>0);return value(out);};
    auto push=[&](const std::string& body){c.match->line("yg {\"push\":{\"type\":\"roomPreparing\",\"room\":\"abcdef\""+body+"}}\n");c.loop.pump();};
    assert(status().get("preparing")==nullptr);
    push(",\"name\":\"Bo\",\"percent\":40");
    assert(str(status(),"text")=="Bo is getting the game, 40%" && status().flag("preparing")==true && c.phase()=="room");
    c.match->line("yg {\"push\":{\"type\":\"roomPreparing\",\"room\":\"zzzzzz\",\"name\":\"Cy\",\"percent\":90}}\n");c.loop.pump();
    assert(str(status(),"text")=="Bo is getting the game, 40%");  // another room's friend changes nothing
    c.pass(50000);push(",\"percent\":70");
    assert(str(status(),"text")=="Your friend is getting the game, 70%" && status().flag("preparing")==true);
    c.pass(50000);assert(status().flag("preparing")==true);  // 50 s after the last word: still waiting
    c.pass(11000);assert(status().get("preparing")==nullptr && str(status(),"text")=="Waiting for your friend..." && c.phase()=="room");
    push(",\"name\":\"Bo\"");assert(str(status(),"text")=="Bo is getting the game..." && status().flag("preparing")==true);
    push(",\"done\":true");assert(status().get("preparing")==nullptr && str(status(),"text")=="Waiting for your friend...");
    // 15 minutes at most from the first word: later words are ignored.
    push(",\"percent\":1");
    for(int i=0;i<30;++i){c.pass(30000);push(",\"percent\":"+std::to_string(i+2));}
    assert(status().get("preparing")==nullptr && str(status(),"text")=="Waiting for your friend...");
    // A friend who arrives ends it at once.
    Clock clock2;Copy d(clock2,"alice");d.find("room","{\"room\":\"abcdef\"}");
    d.match->line("yg {\"push\":{\"type\":\"roomPreparing\",\"room\":\"abcdef\",\"name\":\"Bo\"}}\n");d.loop.pump();
    welcome(d,"alice");
    char out[2048];assert(d.match->status(out,sizeof out)>0 && value(out).get("preparing")==nullptr);
  }
  {
    // A request the app doesn't know is never the player's text: "Update YouGame", and the log names the request.
    Clock clock;Copy c(clock,"alice",true);c.oldApp=true;c.find("invite");
    char out[2048];assert(c.match->status(out,sizeof out)>0);
    const auto text=str(value(out),"text");
    assert(text=="This YouGame version can't do that yet. Update YouGame and try again." && text.find("Unknown request")==std::string::npos);
    bool logged=false;for(const auto& l:c.site.logs)logged=logged||l.find("\"mpFriend\"")!=std::string::npos;
    assert(logged);
  }
  {
    // A game the app started, joining the room the app pushed: its page refuses mpFriendRoom, so the room's in-app ticket follows.
    Clock clock;Copy c(clock,"alice",true);c.inViewPage=true;c.find("room","{\"room\":\"abcdef\"}");
    int tickets=0;for(const auto& a:c.asked)tickets+=str(a,"type")=="mpTicket";
    assert(c.askedType("mpFriendRoom") && tickets==1 && c.phase()=="room" && c.site.wires[0]->url.find("/room/abcdef")!=std::string::npos);
  }
  {
    Clock clock;Copy c(clock,"alice");c.match->find("queue","{}");clock.turn();clock.turn();c.match->cancel();clock.pump();
    assert(c.phase()=="idle" && c.game.empty());for(auto& w:c.site.wires)assert(!w->open);
  }
  {
    Clock clock;Copy c(clock,"alice");c.find();go(c,0);
    c.site.wires[0]->message("{\"type\":\"cancelled\",\"reason\":\"didnt-start\"}");clock.pump();
    assert(str(c.once("matchFailed"),"reason")=="peer_no");
    assert(c.phase()=="queue" && c.site.tickets==1 && c.site.wires[0]->open && !c.site.wires[1]->open);
    // A queue Find's ticket names its session key (omc_session); every seat this Find takes, a requeue's included,
    // signs with that same key, so the site's go and the receipt agree.
    std::string key;std::vector<std::string> seats;
    for(const auto& q:c.asked){if(str(q,"type")=="mpTicket")key=str(q,"omc_session");if(str(q,"type")=="playerSeat")seats.push_back(str(q,"session"));}
    assert(key.size()==64 && key.find_first_not_of("0123456789abcdef")==std::string::npos);
    assert(seats.size()==2 && seats[0]==key && seats[1]==key);
    // A new Find makes a new key.
    c.match->cancel();clock.pump();c.asked.clear();c.find();
    for(const auto& q:c.asked)if(str(q,"type")=="mpTicket")assert(str(q,"omc_session").size()==64 && str(q,"omc_session")!=key);
  }
  {
    // Only a queue Find sends it: a friend search's seat key is made at the seat.
    Clock clock;Copy c(clock,"bob");c.find("friend","{\"name\":\"alice\"}");
    bool ticket=false;for(const auto& q:c.asked)if(str(q,"type")=="mpTicket"){ticket=true;assert(str(q,"omc_session").empty());}
    assert(ticket);
  }
  {
    Clock clock;Copy c(clock,"alice");c.find();go(c,0);c.pass(91000);
    for(const auto& s:c.site.wires[0]->sent)assert(str(value(s),"type")!="didnt-start");
    assert(c.site.tickets==2);
  }
  {
    // Inside the app a build need not name its game: Find asks hello with no slug and takes the one the answer names.
    Clock clock;Copy c(clock,"alice",true);
    c.host->line("yg {\"id\":900,\"type\":\"hello\",\"game\":\"game\",\"version\":\"v1\"}");c.loop.pump(); // the app knows its listing
    MatchConfig blank;blank.pool="test";blank.staging=true;blank.fingerprint=std::string(64,'f');c.match->configure(blank);
    c.find();
    assert(c.phase()=="queue" && c.askedType("mpTicket"));
    bool named=false;for(const auto& l:c.site.logs)if(l.find("yougame_online_find_waits_for_app")!=std::string::npos)named=true;
    assert(named);
    char out[2048];assert(c.match->status(out,sizeof out)>0 && str(value(out),"error").empty());
  }
  {
    // The app supplied neither a game slug nor a broker. Report the missing slug first.
    Clock clock;Copy c(clock,"alice",true);c.delayHello=true;
    MatchConfig blank;blank.pool="test";blank.staging=true;c.match->configure(blank);
    c.find();c.answer(c.once("hello"),Answer::good(R"({"app":true})"));
    char out[2048];assert(c.match->status(out,sizeof out)>0);
    assert(str(value(out),"error")=="This game hasn't set its YouGame slug." && c.site.logs.empty() && !c.askedType("mpTicket"));
  }
  {
    // A copy with no app and no slug: the slug message at once, not after the hello retries, and no ticket.
    Clock clock;Copy c(clock,"alice");
    MatchConfig blank;blank.pool="test";blank.staging=true;c.match->configure(blank);
    c.find();
    char out[2048];assert(c.match->status(out,sizeof out)>0);
    assert(str(value(out),"error")=="This game hasn't set its YouGame slug." && !c.askedType("mpTicket"));
  }
  {
    const auto c=MatchConfig::read("{\"slug\":\"x\",\"staging\":true,\"omc_pool\":\"p\",\"version\":\"v\",\"seats\":2}",{});
    assert(c.slug=="x" && c.staging && c.pool=="p" && c.version=="v" && c.seats==2 && c.dataDir.empty());
    assert(MatchConfig::read("{\"omc_data_dir\":\"/games/bo/User\"}",{}).dataDir=="/games/bo/User");
    // Pools declared per mode: the searched mode's entry, else the top-level pool; a target's own pool wins.
    const auto m=MatchConfig::read("{\"pool\":\"top\",\"modes\":[{\"id\":\"unranked\",\"players\":2,\"pool\":\"omc-0:pplus\"},{\"id\":\"doubles\",\"players\":4},{\"id\":\"ranked\",\"pool\":\"\"}]}",{});
    assert(m.modes.size()==3 && MatchConfig::read("{}",m).selected.pool=="omc-0:pplus");
    assert(MatchConfig::read(R"({"mode":"doubles"})",m).selected.pool=="top");
    assert(MatchConfig::read(R"({"mode":"ranked","ranked":true})",m).selected.pool=="top");
    assert(MatchConfig::read(R"({"pool":"mine"})",m).selected.pool=="mine");
    assert(MatchConfig::read(R"({"modes":[{"id":"unranked","pool":"x"}]})",{}).selected.pool=="x");
  }
  {
    // A search pings its queue socket at once and then every 5 s (rooms leaves a search that misses its pings out of
    // proposals, so a socket that died without its close is never proposed).
    Clock clock;Copy c(clock,"alice");c.find();assert(c.phase()=="queue" && c.site.wires.size()==1);
    const auto q=c.site.wires[0];
    const auto pings=[&]{int n=0;for(const auto& m:q->sent)n+=str(value(m),"t")=="ping";return n;};
    assert(pings()==1);
    c.pass(4000);assert(pings()==1);
    c.pass(1000);assert(pings()==2);
    c.pass(5000);assert(pings()==3);
  }
  // An in-flight installation can delay auto for up to eight seconds in total.
  for (bool timeout : {false,true}) {
    Clock clock; Copy c(clock,"sky");
    c.site.locked=true;
    c.find("queue",R"({"account":"auto","guest":true})");
    c.pass(7900);
    assert(!c.askedType("mpTicket") && !c.askedType("omcQueue"));
    c.site.locked=timeout;
    c.pass(100);
    assert(c.askedType("mpTicket")!=timeout && !c.askedType("omcQueue") && !c.askedType("signIn") && c.site.opened==0);
    if (timeout) assert(c.phase()=="idle" && str(c.status(),"code")=="busy");
    c.match->cancel();
    assert(!c.match->localBroker() && !c.match->guest());
  }
  {
    Clock clock; Copy c(clock,"sky");
    c.find("queue",R"({"account":"auto","guest":true,"joint_pool":true,"channel":"invite"})");
    assert(!c.askedType("mpTicket") && !c.askedType("omcQueue") && c.phase()=="idle");
  }
  for (bool lobby : {false,true}) {
    Clock clock; Copy c(clock,"sky");
    c.find();
    if (lobby) go(c,0);
    c.site.secrets.clear();
    c.pass(2500);
    assert(c.phase()=="idle" && !c.site.wires.back()->open);
  }
  {
    Clock clock; Copy a(clock,"alice"), b(clock,"bob");
    a.find(); b.find(); go(a,0); go(b,1); pair(a,b);
    assert(a.phase()=="matched");
    a.site.secrets.clear();
    a.pass(2500);
    assert(a.phase()=="matched" && a.site.wires.back()->open);
    assert(!a.take().empty());
  }
  // The app hello is independent of the real Host, including when it stays attached signed out.
  for (const auto& app : {"absent", "signedOut", "same", "different"}) for (bool saved : {false,true}) {
    Clock clock; Copy c(clock,"sky");
    const std::string state=app, key="https://staging.yougame.co/game";
    if (!saved) c.site.secrets.erase(key);
    const auto before=c.site.secrets[key];
    const bool attached=state!="absent", signedApp=state=="same" || state=="different";
    std::vector<std::string> local;
    c.match->localSend=[&](const std::string& line) {
      local.push_back(str(value(line.substr(line.find('{'))),"type"));
      clock.post([&,line]{c.host->line(line);}); return true;
    };
    c.delayHello=attached;
    c.find("queue",R"({"account":"auto","guest":true})");
    if (attached) {
      c.answer(c.once("hello"),Answer::good(Object().flag("signedIn",signedApp)
          .str("account",signedApp?(state=="same"?"971651ca-5c40-4099-ad79-ca0f080dc819":"f4c29794-5151-4ad5-85f7-877b9ad1043c"):"")
          .raw("netBroker",R"({"mode":"internet"})").text()));
      clock.pump();
    }
    // This fixture refuses guest admission. A failed search has no route.
    assert(!c.match->guest());
    assert(c.match->localBroker()==(!signedApp && saved));
    if (signedApp) {
      assert(c.askedType("mpTicket") && local.empty() && c.site.secrets[key]==before);
      int warnings=0;
      for(const auto& log:c.site.logs) if(log.find("saved account is different")!=std::string::npos) ++warnings;
      assert(warnings==int(saved && state=="different"));
    } else {
      assert(std::count(local.begin(),local.end(),saved?"mpTicket":"omcQueue")==1);
      if (saved) assert(c.site.tickets==1);
    }
    assert(c.site.opened==0 && !c.askedType("signIn"));
    c.match->cancel(); clock.pump();
    assert(!c.match->localBroker() && !c.match->guest());
  }
  {
    Clock clock; Copy c(clock,"sky");
    c.site.secrets.clear();
    c.find("queue",R"({"account":"auto"})");
    assert(c.site.opened==0 && !c.askedType("signIn") && !c.askedType("omcQueue") && !c.askedType("mpTicket"));
  }
  // Signed in, but the app can't carry the game yet: waits, never a guest or the saved account. Ready in time: the app's.
  for (const bool ready : {false,true}) {
    Clock clock; Copy c(clock,"sky");
    c.delayHello=true;
    c.host->line(R"(yg {"id":900,"type":"hello","game":"game","version":"v1","engine":"native","connects":1})"); clock.pump(); // it answers the ticket below
    c.find("queue",R"({"account":"auto","guest":true})");
    c.answer(c.once("hello"),Answer::good(R"({"signedIn":true})")); clock.pump();
    c.asked.clear(); c.pass(600);
    c.answer(c.once("hello"),Answer::good(ready?R"({"signedIn":true,"netBroker":{"mode":"internet"}})":R"({"signedIn":true})")); clock.pump();
    assert(!c.match->localBroker() && !c.match->guest() && !c.askedType("omcQueue"));
    if (ready) { assert(c.askedType("mpTicket") && str(c.status(),"identity")=="app"); continue; }
    for (int i=0;i<20 && str(c.status(),"error").empty();++i) {
      c.asked.clear(); c.pass(600);
      if (c.askedType("hello")) c.answer(c.once("hello"),Answer::good(R"({"signedIn":true})")), clock.pump();
    }
    // Asked once why. This ticket names no newer version, so it changes nothing and is not played on.
    c.pass(10);
    assert(str(c.status(),"code")=="app_not_ready" && !c.askedType("omcQueue") && !c.askedType("netOpen"));
    assert(c.site.tickets==1 && c.site.wires.empty());
  }
  {
    // A game the app started is never told signedIn: it stays with the app, signed out or not.
    Clock clock; Copy c(clock,"sky");
    c.delayHello=true;
    c.find("queue",R"({"account":"auto","guest":true})");
    c.answer(c.once("hello"),Answer::good(R"({"account":"","player":null,"netBroker":{"mode":"yougame"}})")); clock.pump();
    assert(c.askedType("mpTicket") && !c.askedType("omcQueue") && !c.match->localBroker() && !c.match->guest());
  }
  // The local app omits account in hello. Compare only its identified ticket.
  for (const auto& id:{"u-sky","u-other","a-alias"}) {
    Clock clock; Copy c(clock,"sky");
    c.delayHello=true;
    c.find("queue",R"({"account":"auto"})");
    c.answer(c.once("hello"),Answer::good(R"({"signedIn":true,"netBroker":{"mode":"internet"}})"));
    c.answer(c.once("mpTicket"),Answer::good(Object().str("ticket","fixture").raw("player",Object().str("id",id).text()).text()));
    int warnings=0;
    for(const auto& log:c.site.logs) if(log.find("saved account is different")!=std::string::npos) ++warnings;
    assert(warnings==int(std::string(id)=="u-other"));
    assert(c.site.opened==0);
  }
  std::cout<<"match_test: flow, identity and POSIX ring checks passed (offline)\n";
  return 0;
}
