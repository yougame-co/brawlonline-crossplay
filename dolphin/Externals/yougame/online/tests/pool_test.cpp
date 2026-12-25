// The real C table, worker, guest/signed-in Host, and stdio relay. Only the
// listing owner, site, peer, app and Rooms are fixtures. No real credentials.
#include "host_fixture.hpp"
#include "pool.hpp"
#include "../yougame_pool.hpp"
#include "match.hpp"
#include <cassert>
#include <chrono>
#include <iostream>
#include <thread>

extern "C" const yg_pool_api* yougame_online_pool(int);
extern "C" const yg_match_api* yougame_online_match(int);
extern "C" const yg_host* yougame_online_host(int);
using namespace ygonline;
using V=json::Value;
namespace {
const std::string seat(32,'a'), other(32,'b'), hash(64,'c'), fp(64,'d'), seed(32,'s');
const std::string site="https://staging.yougame.co", rooms="https://rooms-staging.yougame.co/pool";
const std::string member="race:west", peer="kart:east";
const OmcSession service(std::string(32,'1')), rival(std::string(32,'2')), session(seed);
const auto ticket=omcBase64(R"({"p":"g-a","g":"game","s":"session","n":"Guest","u":null,"m":"race","q":"casual","k":2,"exp":2000000000})",true)+".fixture";
const auto api=yougame_online_pool(1);
const auto host=yougame_online_host(3);
const OmcSession findKey(std::string(32,'Z'));
const auto seatOwner="race:seat-"+seat;
std::string b64(const std::string& s) {
  const std::string alphabet="ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  unsigned b=0,n=0;
  std::string out;
  for (char c:s) {
    if (c=='=') break;
    auto i=alphabet.find(c); assert(i!=s.npos);
    b=(b<<6)|unsigned(i); n+=6;
    if (n>=8) out+=char(b>>(n-=8));
  }
  assert(omcBase64(out)==s);
  return out;
}
bool valid(const std::string& key,const std::string& message,const std::string& sig) {
  return sig.size()==64 && key.size()==32 &&
    !crypto_ed25519_check((const uint8_t*)sig.data(),(const uint8_t*)key.data(),(const uint8_t*)message.data(),message.size());
}
std::string entry(bool mine,int seq=1,bool withdraw=false) {
  return Object().str("ID",mine?seat:other).str("Owner",mine?member:peer).str("Declaration",hash)
    .str("Region","na").num("Rating",100).num("Seq",seq).num("Until",1900000030000)
    .flag("Withdraw",withdraw).text();
}
std::string capable() {
  auto e=entry(false);
  e.pop_back();
  return e+",\"Caps\":[\"omc1:0\",\"x.y+z\"]}";
}
const auto offer=Object().str("ID","race_1").str("Member",member)
  .raw("Roster","["+entry(true,2)+","+entry(false)+"]").num("Until",1900000004000).text();
const auto play=Object().str("ID","race_1").str("Seat",seat).text();
std::string vote(const std::string& id) { return Object().raw("Offer",offer).str("Seat",id).flag("Yes",true).text(); }
std::string proof(const std::string& path,const std::string& name,const std::string& body) {
  return "[\"pool-proof-1\",\""+path+"\",\""+name+"\","+body+"]";
}
std::string peerProof(const std::string& path) { return omcBase64(rival.sign(proof(path,peer,vote(other)))); }
struct Fixture {
  bool app=false, corrupt=false, registered=false, failed=false;
  bool direct=false;
  std::string raw=ticket, proposal, ballot;
  std::set<std::string> requests;
  std::map<std::string,std::string> retry;
  std::string status, ourVote;
  std::mutex mutex;
  std::deque<V> incoming;
  int tickets=0,entries=0;
  HttpReply seatPool(const std::string& path,std::string body,std::map<std::string,std::string> h) {
    assert(!registered && !h.count("Member") && !h.count("Signature") && !h.count("Player-Signature"));
    assert(h["Pool-Ticket"]==raw);
    const bool get=body.empty();
    if (get) {
      assert(!h.count("Pool-Request"));
      Object read;
      if (path=="/entries") read.str("Seat",seat);
      body=read.num("Until",1900000009000).text();
    } else {
      const auto now=std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
      assert(std::stoll(h["Until"])>now && std::stoll(h["Until"])<=now+30000);
      assert(h["Pool-Request"].size()==32);
      if (!requests.insert(h["Pool-Request"]).second) {
        assert(h==retry);
        retry.clear();
      } else if (requests.size()==1) {
        retry=h;
        return {503,"{}"};
      }
    }
    const auto signedBytes="[\"pool-seat-1\",\"staging.yougame.co\",\""+std::string(get?"GET":"POST")+"\",\""+path+"\",\""+matchHex(omcSha256(raw))+
      "\","+(get?"null":json::quote(h["Pool-Request"]))+","+h["Until"]+","+body+"]";
    assert(valid(findKey.publicKey(),signedBytes,b64(h["Pool-Signature"])));
    if (path=="/entries") {
      // A peer's optional capability tokens are kept byte for byte.
      if (get) return {200,Object().raw(other,capable()).text()};
      const auto identity=json::parse(b64(h["Pool-Identity"])).value();
      assert(identity.str("session")==omcBase64(findKey.publicKey()));
      return {200,body};
    }
    const auto peerVote=Object().raw("Offer",proposal).str("Seat",other).flag("Yes",true).text();
    if (path=="/claims") {
      assert(body==proposal);
      const auto choices=json::parse(b64(h["Pool-Choices"])).value();
      assert(valid(findKey.publicKey(),proof("/choices",seatOwner,ballot),b64(*choices.str(seat))));
      status="held";
    } else if (path=="/votes") {
      assert(body==ballot && status=="held");
      ourVote=h["Pool-Vote"];
      assert(valid(findKey.publicKey(),proof(path,seatOwner,body),b64(ourVote)));
      status="committed";
    } else if (get) assert(path=="/claims/race_1");
    else assert((path=="/started" || path=="/exit") && body==play);
    auto out=Object().raw("Offer",proposal).str("Status",status);
    if (status=="committed") out.raw("Votes",Object().str(seat,ourVote)
      .str(other,omcBase64(rival.sign(proof(corrupt?"/choices":"/votes",peer,peerVote)))).text())
      .str("Ticket",omcBase64("signed match"));
    else out.raw("Votes","{}");
    return {200,out.text()};
  }
  HttpReply pool(std::string path,std::string body,std::map<std::string,std::string> h) {
    assert(registered && h["Member"]==member);
    const bool get=body.empty();
    if (get) {
      assert(h["Until"]=="1900000009000");
      Object read;
      if (path=="/entries") { assert(h["Seat"]==seat); read.str("Seat",seat); }
      read.num("Until",1900000009000);
      if (h.count("After")) read.str("After",h["After"]);
      body=read.text();
    }
    assert(valid(service.publicKey(),proof(path,member,body),b64(h["Signature"])));
    if (path=="/entries") {
      if (get) {
        if (!h.count("After")) return {200,"{}",0,other};
        assert(h["After"]==other);
        return {200,Object().raw(other,entry(false)).text()};
      }
      ++entries;
      assert(h["Pool-Ticket"]==ticket);
      const auto id=json::parse(b64(h["Pool-Identity"])).value();
      assert(id.str("session")==omcBase64(session.publicKey()) && id.str("profile")=="kart" && id.str("mode")=="race");
      const auto& row=id.get("seats")->array.at(0);
      auto player=*row.str("player");
      auto until=*row.integer("notAfter",1,9007199254740991LL);
      assert(valid(b64(player),omcDelegationBytes("kart",session.publicKey(),0,until),b64(*row.str("delegation"))));
      const auto grant="[\"pool-player-1\",\"staging.yougame.co\",\"/entries\",\"race:west\","+body+
        ",\""+matchHex(omcSha256(ticket))+"\",\"kart\",\"race\",\""+omcBase64(std::string(32,char(0xdd)))+"\",\""+player+"\"]";
      assert(valid(session.publicKey(),grant,b64(*id.str("sig"))));
      return {200,body};
    }
    if (path=="/claims") {
      assert(body==offer);
      auto choices=json::parse(b64(h["Pool-Choices"])).value();
      assert(choices.str(other)==peerProof("/choices"));
      if (!valid(service.publicKey(),proof("/choices",member,vote(seat)),b64(*choices.str(seat)))) return {403,"null"};
      status="held";
    } else if (path=="/cancel") {
      assert(body=="\"race_1\""); status="cancelled";
    } else if (get) {
      assert(path=="/claims/race_1");
    } else {
      assert(valid(session.publicKey(),"[\"pool-player-1\",\"staging.yougame.co\",\""+path+"\",\"race:west\","+body+"]",
                   b64(h["Player-Signature"])));
      if (path=="/votes") {
        assert(body==vote(seat) && status=="held");
        ourVote=h["Signature"]; status="committed";
      } else {
        assert(body==play);
        if (path=="/didnt-start") { status="cancelled"; failed=true; }
        else if (path=="/started" && failed) return {409,"null"};
        else assert(path=="/exit" || path=="/started");
      }
    }
    auto out=Object().raw("Offer",offer).str("Status",status);
    if (status=="committed") out.raw("Votes",Object().str(seat,ourVote)
      .str(other,peerProof(corrupt?"/choices":"/votes")).text()).str("Ticket",omcBase64("signed match"));
    else out.raw("Votes","{}");
    if (failed) out.str("Reason","failed_start");
    return {200,out.text()};
  }
  void pump() {
    V msg;
    {
      std::lock_guard lock(mutex);
      if (incoming.empty()) return;
      msg=std::move(incoming.front()); incoming.pop_front();
    }
    const auto id=msg.integer("id",direct?0x100000000000LL:0x200000000000LL,9007199254740991LL).value();
    assert(!msg.get("omc_seed"));
    const auto& expected=direct?findKey:session;
    Object result;
    if (msg.str("type")=="mpTicket") {
      ++tickets;
      assert(msg.str("omc_session")==matchHex(expected.publicKey()));
      result.str("ticket",raw);
    } else if (msg.str("type")=="playerSeat") {
      assert(msg.str("session")==matchHex(expected.publicKey()));
      OmcSession player(std::string(32,'Z'));
      result.str("player",matchHex(player.publicKey())).num("notAfter",1900001000)
        .str("delegation",matchHex(player.sign(omcDelegationBytes("kart",expected.publicKey(),0,1900001000))));
    } else {
      assert(msg.str("type")=="poolMember");
      std::map<std::string,std::string> headers;
      for (auto& [k,v]:msg.get("headers")->object) headers[k]=v.string;
      auto reply=direct?seatPool(*msg.str("path"),msg.str("body").value_or(""),headers):
        pool(*msg.str("path"),msg.str("body").value_or(""),headers);
      result.num("status",reply.status).str("body",reply.body).str("next",reply.poolNext);
    }
    auto line="yg "+Object().num("re",id).flag("ok",true).raw("result",result.text()).text();
    host->heard(nullptr,line.data(),line.size());
  }
};
Fixture* active;
struct Fake : Site {
  Fake() { secrets[site+"/race"]=R"({"refresh":"stub","client":"fixture","id":"u-test","name":"Guest"})"; }
  void http(HttpRequest r,std::function<void(HttpReply)> done) override {
    assert(!active->app);
    if (r.url.find(site+"/api/native/builds/by-file?")==0) return done({200,R"({"build_id":"one"})"});
    if (r.url==site+"/oauth/token") return done({200,R"({"access_token":"stub","refresh_token":"stub"})"});
    if (r.url==site+"/api/results/voucher") return done({404,"{}"});
    auto headers=std::map<std::string,std::string>(r.headers.begin(),r.headers.end());
    if (r.url==site+"/api/multiplayer/ticket") {
      assert(!r.bearer.empty() && json::parse(r.body)->str("omc_session")==matchHex(session.publicKey()));
      ++active->tickets;
      return done({200,Object().str("ticket",ticket).text()});
    }
    assert(r.bearer.empty());
    if (r.url==site+"/api/omc/queue") {
      const auto& expected=active->direct?findKey:session;
      assert(headers["omc-session"]==omcBase64(expected.publicKey()));
      assert(valid(expected.publicKey(),omcQueueBytes(r.url,headers["omc-time"],headers["omc-nonce"],r.body),b64(headers["omc-sig"])));
      ++active->tickets;
      return done({200,Object().str("socket","wss://rooms-staging.yougame.co/match?ticket="+active->raw+"&accept=1").text()});
    }
    assert(r.url.find(rooms+"/")==0 && (r.method=="GET")==r.body.empty());
    if (active->direct) return done(active->seatPool(r.url.substr(rooms.size()),r.body,headers));
    done(active->pool(r.url.substr(rooms.size()),r.body,headers));
  }
};
int relay(void* ctx,const char* text,size_t n) {
  auto& f=*static_cast<Fixture*>(ctx);
  std::lock_guard lock(f.mutex);
  f.incoming.push_back(json::parse(std::string(text,n).substr(3)).value());
  return 0;
}
void run(bool app,bool guest,int end) {
  Fixture f;
  f.app=app; active=&f;
  auto start=[&] {
    if (app) assert(host->relay(nullptr,1,relay,&f));
    else assert(host->open(nullptr,1,[](void*,const char*,size_t){},nullptr));
  };
  auto stop=[&] { if (app) host->relay(nullptr,1,nullptr,nullptr); else host->close(nullptr); };
  start();
  yg_pool_config c{"race","west",hash.c_str(),"shared","race",nullptr,"kart",fp.c_str(),seat.c_str(),
    (const unsigned char*)seed.data(),guest,&f,
    [](void*,const char* bytes,size_t n,unsigned char* sig) {
      std::memcpy(sig,service.sign(std::string(bytes,n)).data(),64); return 1;
    },
    [](void*,const char* id,unsigned char* key) {
      if (member!=id && peer!=id) return 0;
      std::memcpy(key,(member==id?service:rival).publicKey().data(),32); return 1;
    },
    [](void* ctx,const char* url,const char* body) {
      assert(url==site+"/api/games/race/pool-member");
      auto v=json::parse(body).value();
      assert(v.str("key")==omcBase64(service.publicKey()));
      assert(valid(service.publicKey(),"{\"channel\":null,\"declaration\":\""+hash+
        "\",\"host\":\"staging.yougame.co\",\"member\":\"race:west\",\"mode\":\"race\",\"pool\":\"shared\"}",b64(*v.str("signature"))));
      static_cast<Fixture*>(ctx)->registered=true; return 1;
    }};
  char error[256];
  auto client=api->open(&c,error);
  assert(client && !*error);
  yg_pool_event e{};
  auto call=[&](int kind,std::string body="",std::string extra="",bool fail=false) {
    yg_pool_request r{kind,body.c_str(),1900000009000,extra.c_str(),nullptr};
    assert(api->submit(client,&r));
    for (int i=0;i<3000;++i) {
      if (app) f.pump();
      if (api->read(client,&e)) {
        if (bool(*e.error)!=fail) std::cerr<<"unexpected pool result "<<kind<<" "<<e.error<<"\n";
        assert(e.kind==kind && bool(*e.error)==fail); return std::string(e.body);
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    assert(false); return std::string{};
  };
  call(YG_POOL_REGISTER);
  assert(!api->registered(client,503,"null",error) && std::strstr(error,"registration fix"));
  assert(api->registered(client,200,Object().str("member",member).str("declaration",hash).str("url",rooms).text().c_str(),error));
  call(YG_POOL_ENTRY,entry(true)); call(YG_POOL_ENTRY,entry(true,2));
  assert(std::strlen(e.identity_suffix)==208 && std::string(e.identity_suffix,64)==matchHex(OmcSession(std::string(32,'Z')).publicKey()));
  assert(call(YG_POOL_LIST)=="{}" && other==e.next);
  assert(json::parse(call(YG_POOL_LIST,e.next))->get(other));
  assert(call(YG_POOL_OFFER,offer)==offer);
  call(YG_POOL_REPLY,offer,"busy"); assert(std::string(e.reason)=="busy");
  call(YG_POOL_CHOOSE,offer);
  const auto choices=Object().str(seat,e.signature).str(other,peerProof("/choices")).text();
  call(YG_POOL_CLAIM,offer,Object().str(seat,peerProof("/votes")).str(other,peerProof("/choices")).text(),true);
  assert(e.status==403);
  assert(json::parse(call(YG_POOL_CLAIM,offer,choices))->str("Status")=="held");
  if (end==YG_POOL_CANCEL) {
    call(end,"\"race_1\""); call(YG_POOL_ENTRY,entry(true,3,true));
  } else {
    assert(json::parse(call(YG_POOL_VOTE,vote(seat)))->str("Status")=="committed");
    api->close(client); stop(); start();
    client=api->open(&c,error);
    f.corrupt=true; call(YG_POOL_RECOVER,"race_1","",true); f.corrupt=false;
    assert(json::parse(call(YG_POOL_RECOVER,"race_1"))->str("Status")=="committed");
    if (end==YG_POOL_EXIT) {
      yougame::PoolMember helper(c,api);
      assert(helper);
      const auto unexpected=[](const yg_pool_event&){ assert(false); };
      std::optional<std::string> ready;
      for (int i=0;!ready && i<3000;++i) {
        if (app) f.pump();
        ready=helper.TakeGo(offer,unexpected);
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
      assert(ready && json::parse(*ready)->str("Ticket")==omcBase64("signed match"));
      assert(!helper.TakeGo(offer,unexpected));
    }
    call(end,play);
    if (end==YG_POOL_DIDNT_START) {
      assert(std::string(e.reason)=="failed_start" && !json::parse(e.body)->get("Ticket"));
      call(YG_POOL_STARTED,offer,"",true);
      assert(e.status==409 && std::strstr(e.error,"Recover"));
      yougame::PoolMember helper(c,api);
      assert(helper.Recover("race_1",1900000009000));
      bool cancelled=false;
      for (int i=0;!cancelled && i<3000;++i) {
        if (app) f.pump();
        helper.Read([&](const yg_pool_event& event) {
          assert(event.kind==YG_POOL_RECOVER && std::string(event.reason)=="failed_start");
          cancelled=true;
        });
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
      assert(cancelled && !helper.TakeGo(offer,[](const yg_pool_event&){ assert(false); }));
    }
  }
  assert(f.tickets==f.entries && f.entries>=2);
  api->close(client); stop();
}
void runSeat(bool verified,bool guest=false) {
  const auto v2=yougame_online_pool(2);
  const auto match=yougame_online_match(4);
  Fixture f;
  f.app=!guest; f.direct=true; active=&f;
  auto payload=Object().str("s","race").str("p","player").str("g","home").num("exp",2000000000)
    .str("m","race").str("q","casual").num("k",2)
    .raw("l",Object().num("version",1).num("minPlayers",2).num("maxLocalPlayers",1).str("compatibility","shared:b1:t:yg").text());
  if (guest) payload.raw("ok",Object().str("s",matchHex(findKey.publicKey())).text());
  else payload.str("os",matchHex(findKey.publicKey()));
  if (verified) payload.str("poolProgram",hash);
  f.raw=omcBase64(payload.text(),true)+".fixture";
  if (guest) assert(host->open(nullptr,1,[](void*,const char*,size_t){},nullptr));
  else {
    assert(host->relay(nullptr,1,relay,&f));
    const std::string hello=R"(yg {"re":1,"ok":true,"result":{"game":{"slug":"race"},"netBroker":{"mode":"yougame"}}})";
    host->heard(nullptr,hello.data(),hello.size());
  }
  yg_pool_seat_config c{"race",hash.c_str(),seat.c_str(),nullptr,[](void*,const char* name,unsigned char* key) {
    if (peer!=name) return 0;
    std::memcpy(key,rival.publicKey().data(),32); return 1;
  }};
  char error[256];
  yg_pool_seat_identity id{};
  assert(!v2->open_seat(&c,&id,error));
  auto target=Object().str("mode","race").str("pool","shared").str("profile","kart")
    .str("omc_fingerprint",fp).flag("staging",true).flag("guest",guest).flag("joint_pool",true);
  if (guest) target.str("slug","race"); // no app hello to name the listing
  match->find("queue",target.text().c_str());
  yg_pool* client=nullptr;
  for (int i=0;i<3000 && !client;++i) {
    f.pump();
    client=v2->open_seat(&c,&id,error);
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  assert(client && !*error && !std::memcmp(id.public_session,findKey.publicKey().data(),32));
  assert(id.build_id==(verified?"verified:"+hash:"declared:"+std::string(64,'a')+":0"));
  const auto declared=matchHex(omcSha256(R"(["pool-seat-declaration-1","home","race",2,"shared:b1:t:yg"])"));
  assert(id.declaration==declared);
  char output[8192];
  assert(match->take_match(output,sizeof output)==0);
  const auto mine=Object().str("ID",seat).str("Owner",seatOwner).str("Declaration",declared).str("Region","na")
    .num("Rating",100).num("Seq",1).num("Until",1900000030000).flag("Withdraw",false).str("BuildID",id.build_id).text();
  f.proposal=Object().str("ID","race_1").str("Member",seatOwner)
    .raw("Roster","["+mine+","+entry(false)+"]").num("Until",1900000004000).text();
  f.ballot=Object().raw("Offer",f.proposal).str("Seat",seat).flag("Yes",true).text();
  yg_pool_event event{};
  auto call=[&](int kind,std::string body,std::string extra="",bool fail=false) {
    yg_pool_request r{kind,body.c_str(),1900000009000,extra.c_str(),nullptr};
    assert(v2->submit(client,&r));
    for (int i=0;i<3000;++i) {
      f.pump();
      if (v2->read(client,&event)) {
        assert(event.kind==kind && bool(*event.error)==fail && !*event.identity_suffix && !*event.voucher);
        return;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    assert(false);
  };
  call(YG_POOL_REGISTER,"","",true);
  call(YG_POOL_ENTRY,mine);
  assert(f.requests.size()==1 && f.retry.empty());
  call(YG_POOL_LIST,"");
  assert(std::string(event.body).find(R"("Caps":["omc1:0","x.y+z"])")!=std::string::npos);
  call(YG_POOL_CHOOSE,f.proposal);
  const auto rivalChoice=Object().raw("Offer",f.proposal).str("Seat",other).flag("Yes",true).text();
  call(YG_POOL_CLAIM,f.proposal,Object().str(seat,event.signature)
    .str(other,omcBase64(rival.sign(proof("/choices",peer,rivalChoice)))).text());
  call(YG_POOL_VOTE,f.ballot);
  f.corrupt=true; call(YG_POOL_RECOVER,"race_1","",true); f.corrupt=false;
  call(YG_POOL_RECOVER,"race_1");
  call(YG_POOL_STARTED,f.proposal);
  call(YG_POOL_EXIT,play);
  assert(f.requests.size()==5 && f.tickets==1);
  v2->close(client);
  match->cancel();
  assert(!v2->open_seat(&c,&id,error));
  if (guest) host->close(nullptr);
  else host->relay(nullptr,1,nullptr,nullptr);
}
// A seat handle driven directly, with a scripted broker: renewal consistency and restart recovery.
struct Script {
  std::deque<std::string> renewals;
  std::vector<std::string> used;
  std::string reply;
  int status=200, tickets=0;
};
std::string seatTicket(const std::string& program,int64_t exp) {
  auto payload=Object().str("s","race").str("p","player").str("g","home").num("exp",exp).str("m","race")
    .str("q","casual").num("k",2).str("os",matchHex(findKey.publicKey()))
    .raw("l",Object().num("version",1).num("minPlayers",2).num("maxLocalPlayers",1).str("compatibility","shared:b1:t:yg").text());
  if (!program.empty()) payload.str("poolProgram",program);
  return omcBase64(payload.text(),true)+".fixture";
}
const auto declaredBuild="declared:"+std::string(64,'a')+":0";
const auto seatDeclared=matchHex(omcSha256(R"(["pool-seat-declaration-1","home","race",2,"shared:b1:t:yg"])"));
std::string seatEntry(const std::string& id,bool withdraw=false) {
  return Object().str("ID",id).str("Owner","race:seat-"+id).str("Declaration",seatDeclared).str("Region","na")
    .num("Rating",100).num("Seq",2).num("Until",1900000030000).flag("Withdraw",withdraw).str("BuildID",declaredBuild).text();
}
std::shared_ptr<Pool> scripted(Script& r,const std::string& first,
                               std::optional<std::string> release={},bool guest=false) {
  PoolFind find{std::make_shared<OmcSession>(std::string(32,'Z')),first,"race","shared","race","kart",fp,"",
    declaredBuild,release,guest,-1000000000LL,!guest};
  yg_pool_config c{};
  c.guest=guest; c.game="race"; c.seat=seat.c_str(); c.mode="race"; c.pool="shared"; c.profile="kart"; c.fingerprint=fp.c_str(); c.channel="";
  c.key=[](void*,const char*,unsigned char*) { return 0; };
  char error[256];
  auto p=Pool::open(c,[&r,release,guest](V m,std::shared_ptr<const OmcSession>,Answered done) {
    const auto type=m.str("type").value_or("");
    if (type=="mpTicket" || type=="omcQueue") {
      assert(type==(guest?"omcQueue":"mpTicket"));
      assert(release ? m.str("omc_engine_release")==release : !m.get("omc_engine_release"));
      ++r.tickets;
      const auto t=r.renewals.front();
      if (r.renewals.size()>1) r.renewals.pop_front();
      return done(Answer::good(Object().str("ticket",t).text()));
    }
    if (type=="playerSeat") {
      OmcSession player(std::string(32,'Z'));
      return done(Answer::good(Object().str("player",matchHex(player.publicKey())).num("notAfter",1900001000)
        .str("delegation",matchHex(player.sign(omcDelegationBytes("kart",findKey.publicKey(),0,1900001000)))).text()));
    }
    r.used.push_back(*m.get("headers")->str("Pool-Ticket"));
    done(Answer::good(Object().num("status",r.status).str("body",r.reply.empty()?m.str("body").value_or(""):r.reply).text()));
  },error,&find);
  assert(p && !*error);
  return p;
}
yg_pool_event& submitted(const std::shared_ptr<Pool>& p,int kind,const std::string& body) {
  static yg_pool_event e;
  yg_pool_request r{kind,body.c_str(),0,"",nullptr};
  assert(p->submit(r) && p->read(e) && e.kind==kind);
  return e;
}
void renewals() {
  const auto now=std::chrono::duration_cast<std::chrono::seconds>(std::chrono::system_clock::now().time_since_epoch()).count();
  const auto verified=seatTicket(hash,now+600);
  { // A renewal that lost the program lookup is retried once, then the still-live first ticket is kept.
    const auto first=seatTicket("",now+600);
    Script r; r.renewals={verified};
    auto& e=submitted(scripted(r,first),YG_POOL_ENTRY,seatEntry(seat));
    assert(!*e.error && r.tickets==2 && r.used==std::vector<std::string>{first});
  }
  { // The first ticket can't cover the write: a refresh fails plainly, a withdrawal still goes out.
    Script r; r.renewals={verified};
    auto p=scripted(r,seatTicket("",now+10));
    auto& e=submitted(p,YG_POOL_ENTRY,seatEntry(seat));
    assert(std::string(e.error).find("program check changed")!=std::string::npos && r.used.empty());
    auto& w=submitted(p,YG_POOL_ENTRY,seatEntry(seat,true));
    assert(!*w.error && r.used==std::vector<std::string>{verified});
  }
  // Both brokers must renew with the exact Find release, or omit the field when unknown.
  for (bool guest : {false,true}) for (bool known : {false,true}) {
    const auto again=seatTicket("",now+900);
    Script r; r.renewals={again};
    const auto release=known?std::optional<std::string>("Net-1.RC"):std::nullopt;
    auto& e=submitted(scripted(r,seatTicket("",now+600),release,guest),YG_POOL_ENTRY,seatEntry(seat));
    assert(!*e.error && r.tickets==1 && r.used==std::vector<std::string>{again});
  }
  { // After a crash a fresh Find learns the claim that still holds it, and exits its old alias.
    Script r; r.renewals={seatTicket("",now+600)};
    auto p=scripted(r,seatTicket("",now+600));
    r.status=409; r.reply=R"({"code":"busy","Claim":"race_1","Seat":")"+other+"\"}";
    auto& e=submitted(p,YG_POOL_ENTRY,seatEntry(seat));
    const auto exit=Object().str("ID","race_1").str("Seat",other).text();
    assert(std::string(e.error).find("earlier match")!=std::string::npos && std::string(e.reason)=="busy" && e.body==exit);
    auto rival=entry(false);
    rival.replace(rival.find(other),other.size(),std::string(32,'c'));
    const auto old=Object().str("ID","race_1").str("Member","race:seat-"+other)
      .raw("Roster","["+seatEntry(other)+","+rival+"]").num("Until",1900000004000).text();
    r.status=200;
    r.reply=Object().raw("Offer",old).str("Status","committed").raw("Votes",Object().str(other,"x").str(seat,"y").text())
      .str("Ticket",omcBase64("signed match")).text();
    auto& x=submitted(p,YG_POOL_EXIT,exit);
    assert(!*x.error && json::parse(x.body)->str("Status")=="committed");
    // Only an exit may name another alias.
    auto& bad=submitted(p,YG_POOL_STARTED,old);
    assert(*bad.error);
    auto& vote=submitted(p,YG_POOL_DIDNT_START,exit);
    assert(*vote.error);
  }
}
} // namespace
std::string readNativeConfig() { return R"({"slug":"race","staging":true})"; }
std::unique_ptr<Platform> makePlatform(Loop&,std::function<void(const std::string&)>) { return std::make_unique<Fake>(); }
int main() {
  runSeat(false,true);
  for (bool app:{false,true}) for (int end:{YG_POOL_EXIT,YG_POOL_CANCEL,YG_POOL_DIDNT_START}) {
    run(app,false,end);
    if (!app) run(false,true,end);
  }
  runSeat(false); runSeat(true);
  renewals();
  std::cout<<"joint pool: v1 direct, guest and app relay, v2 Find seat, renewal and restart recovery ok\n";
}
