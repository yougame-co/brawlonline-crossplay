// A guest queue search (POST /api/omc/queue, no YouGame account) through the real Match, Host and Rooms against a fake
// site and rooms server: the signed bytes against vectors from the web route's own functions, the request, the signed
// socket opened exactly as answered, the clock re-signs, refusals and the queue phase up to the room.
#include "match.hpp"
#include "host.hpp"
#include "omc_sign.hpp"
#include "omc/omc1.h"
#include "monocypher-ed25519.h"
#include <algorithm>
#include <cassert>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <map>
using namespace ygonline;
namespace ygonline {
struct MatchTest {
  static void posted(Match& m,uint64_t id,const std::string& mode,const std::string& target) {
    m.find(mode,target,MatchConfig::read(target,m.config_),id);
  }
  static void enableReceiptScan(Match& m) { m.config_.dataDir="fixture"; }
  static bool ready(const Match& m) { return m.phase_=="room" && m.ready_ && m.current_; }
  // The mesh suite exercises the real handoff. Here inject the saved grant
  // before a real broker welcome to observe the socket and actual writes.
  static void interrupted(Match& m) {
    m.interrupted_=Match::Interrupted{m.friendRoom_,"a","game","claim","offer","digest",1,0,0};
  }
};
}
// Expressions can contain fixture codes. Report the location only.
#define CHECK(x) do { if (!(x)) { std::printf("FAILED line %d: %s\n", __LINE__, __func__); std::exit(1); } } while (0)
namespace {
using V=json::Value;
V value(const std::string& s) { auto v=json::parseLoose(s); CHECK(v); return *v; }
std::string str(const V& v,const char* k) {return v.str(k).value_or("");}
int64_t num(const V& v,const char* k) {return v.integer(k,0,9007199254740991LL).value_or(0);}
std::string hexOf(const std::string& b) {std::string o;for(unsigned char c:b){o+="0123456789abcdef"[c>>4];o+="0123456789abcdef"[c&15];}return o;}
std::string unb64(const std::string& s) {
  const std::string a="ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;uint32_t bits=0;int n=0;
  for(char c:s){if(c=='=')break;const auto i=a.find(c);CHECK(i!=std::string::npos);bits=bits<<6|uint32_t(i);n+=6;if(n>=8){n-=8;out+=char(bits>>n&255);}}
  return out;
}
bool verifies(const std::string& sig,const std::string& pub,const std::string& msg) {
  return sig.size()==64 && pub.size()==32 &&
    crypto_ed25519_check(reinterpret_cast<const uint8_t*>(sig.data()),reinterpret_cast<const uint8_t*>(pub.data()),reinterpret_cast<const uint8_t*>(msg.data()),msg.size())==0;
}
std::string header(const Headers& h,const char* name) {for(const auto& [k,v]:h)if(k==name)return v;return "";}
// The four signed headers verify over `url` and `body`; returns the session key.
std::string checkSigned(const Headers& h,const std::string& url,const std::string& body) {
  CHECK(h.size()==4 && h[0].first=="omc-time" && h[1].first=="omc-nonce" && h[2].first=="omc-session" && h[3].first=="omc-sig");
  CHECK(header(h,"omc-nonce").size()==24 && header(h,"omc-nonce").find_first_not_of("ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_")==std::string::npos);
  const auto pub=unb64(header(h,"omc-session"));
  CHECK(verifies(unb64(header(h,"omc-sig")),pub,omcQueueBytes(url,header(h,"omc-time"),header(h,"omc-nonce"),body)));
  CHECK(!verifies(unb64(header(h,"omc-sig")),pub,omcQueueBytes(url+"x",header(h,"omc-time"),header(h,"omc-nonce"),body)));
  return pub;
}

// Vectors from the site's own signing and delegation functions (seed(n): byte n, 32 times).
void vectors() {
  const auto seed=[](char n){return std::string(32,n);};
  const OmcSession session(seed(3)), player(seed(1));
  CHECK(session.ok() && omcBase64(session.publicKey())=="7UkoxijRwsbq6QM4kFmVYSlZJzpcY/k2NsFGFKyHN9E=");
  CHECK(omcBase64(player.publicKey())=="iojj3XQJ8ZX9UtstPLpdcspnCb8dlBIb83SIAbQPb1w=");
  const std::string url="https://staging.yougame.co/api/omc/queue", body="{\"game\":\"project-rollback\",\"x\":1}";
  CHECK(hexOf(omcQueueBytes(url,"1800000000","abcdefghijklmnopqrstuvwx",body))==
    "6f6d632071756575653168747470733a2f2f73746167696e672e796f7567616d652e636f2f6170692f6f6d632f71756575650031383030303030303030006162636465666768696a6b6c6d6e6f70717273747576777800b7f53d99aff40ae985c6e009d13814e0acf5429b84050ff87709935791a5e188");
  auto h=session.headers(url,body,1800000000,"abcdefghijklmnopqrstuvwx");
  CHECK(header(h,"omc-time")=="1800000000" && header(h,"omc-nonce")=="abcdefghijklmnopqrstuvwx" && header(h,"omc-session")=="7UkoxijRwsbq6QM4kFmVYSlZJzpcY/k2NsFGFKyHN9E=");
  CHECK(header(h,"omc-sig")=="XV1KEv3+zR6P0gnnKC2/3GGbva2W+8XiCBpYBgItdv9kHhiqMuZdH1JiR28gO6Ra/qdVejAKlh21JCA6cstdAw==");
  h=session.headers("wss://rooms-staging.yougame.co/match?ticket=eyJwIjoiYSJ9.c2ln&accept=1","",1800000123,"ZZZZZZZZZZZZZZZZ_-");
  CHECK(header(h,"omc-sig")=="tQbFir4XH/DT/FhviY1EXgIr4NBDYelar5OLc3Df2cy/NqA6jaE4dBNqMaIckmmOUv8y8FCZUU/Sl1S934owAg==");
  const auto d=omcDelegationBytes("pplus-3.1",session.publicKey(),0,1800003600);
  CHECK(hexOf(d)=="6f6d632064656c65673170706c75732d332e31ed4928c628d1c2c6eae90338905995612959273a5c63f93636c14614ac8737d100000000006b49e010");
  CHECK(omcBase64(player.sign(d))=="7aJughNZ5sggok6bSdSqCvZobV/6LON2ITrWChGtcL1rotyOIOf+WlIk+eTeaS/PyRhRPkpSBxtvfOT/ayntCQ==");
  CHECK(omcBase64("")=="" && omcBase64("f")=="Zg==" && omcBase64("fo")=="Zm8=" && omcBase64("\xfb\xff",true)=="-_8");
  CHECK(hexOf(omcSha256(""))=="e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  CHECK(!OmcSession("short").ok());
  std::puts("guest: signature and delegation vectors ok");
}

struct Clock:Loop {
  int64_t at=1000000;
  int64_t now() const override {return at;}
  int64_t wall() const override {return 1800000000000LL;}
  void pump() {for (int i=0;i<80;++i) turn();}
};
struct Wire {
  WsHandlers on; std::string url; Headers headers; bool withHeaders=false; std::vector<std::string> sent; bool open=true;
  std::function<void(const std::string&)> forward;  // to the other seat, through the fake room
  void message(const std::string& s) {on.message(s);}
};
struct Socket:Ws {
  std::shared_ptr<Wire> w;
  explicit Socket(std::shared_ptr<Wire> wire):w(std::move(wire)){}
  bool send(const std::string& text) override {if (!w->open) return false; w->sent.push_back(text);if(w->forward)w->forward(text);return true;}
  void close(int code,const std::string& reason) override {if(!w->open)return;w->open=false;w->on.close(code,reason,false);}
};
std::string b64url(const std::string& bytes) {auto s=omcBase64(bytes,true);return s;}
// A queue ticket as the site signs one: no account, the session key, the pool.
std::string guestTicket(const std::string& extra="") {
  return b64url("{\"p\":\"g-guest\",\"g\":\"game\",\"s\":\"session\",\"n\":\"Guest\",\"u\":null,\"m\":\"unranked\",\"q\":\"casual\",\"k\":2,\"exp\":100000"+extra+",\"ok\":{\"q\":\"pool\",\"s\":\"session\",\"k\":2}}")+".fixture";
}
const std::string roomPath="wss://rooms-staging.yougame.co/room/abc123?ticket=";
std::string roomSocket(int attempt,const std::string& code="abc123") {
  const auto claims=Object().str("p","g-seat").str("g","pool-home").str("s","host-listing").str("q","private")
    .str("m","singles").str("c",code).num("k",2).num("exp",100000+attempt)
    .raw("ok",R"({"q":"pool","s":"session"})");
  const auto ticket=b64url(claims.text())+".fixture";
  return roomPath+"%"+hexOf(ticket.substr(0,1))+ticket.substr(1); // distinguish a rebuilt URL
}
HttpReply roomReply(const std::string& socket,const std::string& code="abc123") {
  return {200,Object().str("socket",socket).str("room",code).str("queue","unique").str("mode","singles")
    .raw("player",R"({"id":"g-seat","name":"Blue · Cross-play"})").str("account","guest").text()};
}
struct Site:Platform {
  Clock& loop; int randomCount=0, connects=0, signedConnects=0;
  std::vector<HttpRequest> requests;
  std::vector<std::shared_ptr<Wire>> wires;
  std::map<std::string,std::string> secrets;
  std::deque<HttpReply> queueReplies;                   // the next /api/omc/queue answers; then 200 with `socket`
  std::deque<HttpReply> ticketReplies;                  // the next signed-in ticket answers
  std::deque<std::pair<int,std::string>> upgradeRefusals; // the next signed upgrades, answered with this status and body
  std::string socket="wss://rooms-staging.yougame.co/match?ticket="+guestTicket()+"&accept=1";
  std::vector<std::string> logs;
  explicit Site(Clock& l):loop(l){}
  std::function<void()> beforePublish;
  std::vector<std::string> listFiles(const std::string&,const std::string&) override {
    if (beforePublish) beforePublish();
    return {};
  }
  int uploads=0; bool holdOpen=false;
  std::deque<std::function<void(HttpReply)>> pairReplies;
  int posts() const {int n=0;for(const auto& r:requests)if(r.url.find("/api/omc/queue")!=std::string::npos)++n;return n;}
  const HttpRequest& post(int i) const {int n=0;for(const auto& r:requests)if(r.url.find("/api/omc/queue")!=std::string::npos&&n++==i)return r;CHECK(false);return requests[0];}
  void http(HttpRequest r,std::function<void(HttpReply)> done) override {
    requests.push_back(r); HttpReply a; a.status=200;
    if (r.url=="https://staging.yougame.co/api/omc/pair-id") {
      CHECK(r.method=="GET" && r.body.empty() && r.bearer.empty() && r.replyLimit==512);
      CHECK(r.headers.size()==1 && header(r.headers,"Cache-Control")=="no-store");
      pairReplies.push_back(std::move(done));
      return;
    }
    if (r.url=="https://staging.yougame.co/.well-known/omc/issuer.json") {
      a.body=R"({"results":"https://staging.yougame.co/api/results"})";
    } else if (r.url=="https://staging.yougame.co/api/results/receipts") {
      CHECK(r.method=="POST" && r.body=="guest-result" && r.bearer.empty());
      ++uploads; a.status=201; a.body="{}";
    } else if (r.url=="https://staging.yougame.co/api/omc/queue") {
      if (!queueReplies.empty()) {a=queueReplies.front();queueReplies.pop_front();}
      else if (value(r.body).get("room")) a=roomReply(roomSocket(posts()));
      else a.body=Object().str("socket",socket).str("queue","casual").str("mode","unranked").raw("player",Object().str("id","g-guest").str("name","Guest").text()).text();
    } else if (r.url.find("/api/multiplayer/ticket")!=std::string::npos && !ticketReplies.empty()) {
      a=ticketReplies.front();ticketReplies.pop_front();
    } else if (r.url.find("/api/multiplayer/ticket")!=std::string::npos) {
      auto claims=Object().str("p","u-alice").str("g","game").str("m","unranked").str("q","casual").num("k",2).num("exp",100000);
      // The site names the room a signed-in join asked for.
      const auto room=value(r.body).str("room");
      if (room) claims.str("c",*room);
      a.body=Object().str("url","wss://rooms-staging.yougame.co/branch").str("ticket",b64url(claims.text())+".fixture").str("queue","casual").raw("player",Object().str("id","u-alice").text()).raw("room",room?json::quote(*room):"null").str("account","name-of-alice").text();
    } else if (r.url.find("/oauth/token")!=std::string::npos) a.body=R"({"access_token":"fixture","refresh_token":"fixture","expires_in":3600})";
    else if (r.url.find("/api/multiplayer/code")!=std::string::npos) a.body=R"({"account":"alice","name":"alice"})";
    else if (r.url.find("/api/native/builds/by-file")!=std::string::npos) a.body=R"({"build_id":"fixture","test_build":true})";
    else {a.status=404;a.body="{}";}
    done(a);
  }
  std::unique_ptr<Ws> connect(const std::string& url,size_t,WsHandlers h) override {
    ++connects;return upgrade(url,std::move(h),{});
  }
  std::unique_ptr<Ws> connectWith(const std::string& url,size_t,WsHandlers h,const Headers& headers) override {
    ++signedConnects;return upgrade(url,std::move(h),headers);
  }
  std::unique_ptr<Ws> upgrade(const std::string& url,WsHandlers h,const Headers& headers) {
    auto w=std::make_shared<Wire>();w->url=url;w->headers=headers;w->withHeaders=!headers.empty();w->on=std::move(h);wires.push_back(w);
    if (!upgradeRefusals.empty()) {
      const auto [status,body]=upgradeRefusals.front();upgradeRefusals.pop_front();w->open=false;
      loop.post([w,status=status,body=body]{ if(w->on.refused) w->on.refused(status,body); w->on.close(1006,"",true); });
    } else if (!holdOpen) w->on.open();
    return std::make_unique<Socket>(w);
  }
  bool openBrowser(const std::string&) override {CHECK(false);return false;}
  std::string random(size_t n) override {std::string s;for(size_t i=0;i<n;++i)s+=char(1+(++randomCount)%200);return s;}
  int reads=0;
  bool unread=false; // locked, or the player said no
  std::string loadSecret(const std::string& name) override {++reads;return unread?"":secrets[name];}
  bool secretUnread() const override {return unread;}
  bool saveSecret(const std::string& name,const std::string& v) override {secrets[name]=v; return true; }
  bool locked=false;
  std::shared_ptr<void> lock(const std::string&) override {return locked?nullptr:std::make_shared<int>(0);}
  std::string programSha256() override {return std::string(64,'a');}
  bool startLinks(Handles*,Handles*,std::function<void(std::string)>) override {return false;}
  void links(const std::string&) override {}
  void log(const std::string& text) override {logs.push_back(text);}
};
struct Channel:MatchChannel {
  State state(uint16_t) const override {return Up;}
  void send(uint16_t,const void*,size_t) override {}
  size_t read(uint16_t,uint8_t*,uint32_t) override {return 0;}
};
struct Copy {
  Clock own; Clock& loop; Site site{loop}; std::shared_ptr<Channel> channel=std::make_shared<Channel>();
  std::unique_ptr<Host> host; std::unique_ptr<Match> match; int64_t wall=1800000000;
  std::vector<V> asked, appAsked;
  bool attached=false;
  explicit Copy(bool signedIn=false,const char* fingerprint=nullptr,Clock* shared=nullptr):loop(shared?*shared:own) {
    if (signedIn) site.secrets["https://staging.yougame.co/game"]=Object().str("refresh","fixture").str("client","fixture").str("id","u-alice").str("name","alice").text();
    MatchConfig cfg;cfg.slug="game";cfg.version="v1";cfg.pool="test";cfg.staging=true;cfg.profile="toy@0";cfg.fingerprint=fingerprint?fingerprint:std::string(64,'F');
    host=std::make_unique<Host>(loop,site,true,[this](const std::string& text){
      auto v=value(text.substr(text.find('{')));
      if (auto* r=const_cast<V*>(v.get("result"))) if(r->get("netBroker")) for(auto& [k,item]:r->object) if(k=="app")item.boolean=false;
      if (match) match->line("yg "+dump(v)+"\n");
    });
    host->wallClock=[this]{return wall;};
    auto local=[this](const std::string& text){
      const auto v=value(text.substr(text.find('{')));asked.push_back(v);
      loop.post([this,text,v]{
        const auto t=str(v,"type");
        if(t=="directAttach") return answer(v,Answer::good("{\"section\":1,\"toApp\":2,\"toGame\":3}"));
        if(t=="directOpen") return answer(v,Answer::good("{\"link\":1}"));
        if(t=="directClose") return answer(v,Answer::good("{}"));
        host->line(text);
      });return true;
    };
    match=std::make_unique<Match>(loop,site,cfg,[this,local](const std::string& text){
      CHECK(!match->guest()); // a guest cannot even probe the app transport
      if (!attached) return local(text);
      appAsked.push_back(value(text.substr(text.find('{'))));
      return true;
    },[this](const V&){return channel;});
    match->localSend=local;
    match->requestPairId=[this](auto done){host->pairId(std::move(done));};
  }
  ~Copy() {match->cancel();loop.pump();host->end();loop.pump();host.reset();}
  void answer(const V& v,Answer a) {Object out;out.num("re",num(v,"id")).flag("ok",a.ok);if(a.ok)out.raw("result",a.result);else out.str("code",a.code).str("error",a.error);match->line("yg "+out.text());}
  void pass(int64_t ms) {loop.at+=ms;loop.pump();match->tick();loop.pump();}
  void find(const char* target="{\"guest\":true}") {match->find("queue",target);loop.pump();match->tick();loop.pump();}
  void join(const std::string& target=R"({"guest":true,"room":"ABC123","player_name":" Blue "})") {
    match->find("room",target);
    loop.pump();
  }
  V status() const {char out[2048];CHECK(match->status(out,sizeof out)>0);return value(out);}
  std::string phase() const {return str(status(),"phase");}
  bool failed() const {return phase()=="idle" && !str(status(),"error").empty();}
  bool askedType(const std::string& t) const {for(const auto& a:asked)if(str(a,"type")==t)return true;return false;}
  // Nothing secret reaches the log: no socket, ticket, signature or key.
  void quiet() const {
    for (const auto& l:site.logs) {
      CHECK(l.find("ticket=")==std::string::npos && l.find(".fixture")==std::string::npos && l.find("wss://")==std::string::npos);
      CHECK(l.find("HostLabel")==std::string::npos && l.find("host-listing")==std::string::npos && l.find("owner-id")==std::string::npos);
      for (const auto& r:site.requests) if (r.url.find("/api/omc/queue")!=std::string::npos)
        for (const auto& [k,v]:r.headers) if (k!="omc-time") CHECK(l.find(v)==std::string::npos);
      for (const auto& w:site.wires) for (const auto& [k,v]:w->headers) if (k!="omc-time") CHECK(l.find(v)==std::string::npos);
    }
  }
};

// Find → POST → the socket exactly as answered, its upgrade signed → proposal → accept → go → the room, unsigned.
void couchGuest() {
  Copy c;
  MatchConfig cfg;cfg.slug="game";cfg.profile="toy@0";cfg.fingerprint=std::string(64,'a');
  cfg.modes={{"teams","",4,4,2}};cfg.seats=2;cfg.issuerKey=std::string(32,'x');cfg.staging=true;
  c.match->configure(cfg);c.find();
  CHECK(c.site.posts()==1);
  const auto& post=c.site.post(0);
  const auto pub=checkSigned(post.headers,post.url,post.body);
  auto body=value(post.body);
  CHECK(num(*body.get("pool"),"major")==1);
  CHECK(!body.get("pool")->get("engine_release"));
  const auto& seats=body.get("identities")->array[0].get("seats")->array;
  CHECK(seats.size()==2 && str(seats[0],"player")!=str(seats[1],"player"));
  for(int i=0;i<2;i++)
    CHECK(verifies(unb64(str(seats[i],"delegation")),unb64(str(seats[i],"player")),
                   omcDelegationBytes("toy@0",pub,i,num(seats[i],"notAfter"))));
}
// The computer is two days fast. Both re-signed seats and T look expired
// locally, so only the server clock can carry this Find through admission.
void couchClock() {
  Copy c;
  const int64_t server=c.wall-2*86400;
  c.site.queueReplies.push_back({401,Object().str("code","clock").num("time",server).text()});
  OmcSession issuer(std::string(32,90));
  const auto fp=omcSha256("teams");
  MatchConfig cfg;cfg.slug="game";cfg.profile="toy@0";cfg.fingerprint=hexOf(fp);
  cfg.modes={{"teams","",3,3,2}};cfg.seats=2;cfg.staging=true;
  cfg.issuerName="pool.example";cfg.issuerKey=issuer.publicKey();
  cfg.engineRelease="0.9.47";
  c.match->configure(cfg);c.find();
  CHECK(c.site.posts()==2 && c.phase()=="queue");
  const auto& retry=c.site.post(1);
  const auto pub=checkSigned(retry.headers,retry.url,retry.body);
  const auto body=value(retry.body);
  CHECK(str(*body.get("pool"),"engine_release")=="0.9.47");
  const auto& seats=body.get("identities")->array[0].get("seats")->array;
  CHECK(seats.size()==2 && header(retry.headers,"omc-time")==std::to_string(server));
  const std::string roster{2,3,3,4, 0,0,0,0, 1,0,1,0, 2,1,0,1};
  const std::string policy(4,0),proposal(32,'a'),offer="couch";
  const auto proposalData=Object().num("major",1).str("offer",hexOf(offer)).str("roster",hexOf(roster))
                                  .str("policy",hexOf(policy)).raw("peers",R"(["a","b"])");
  auto q=c.site.wires.at(0);
  q->message(Object().str("type","proposal").str("id",proposal).raw("omc1",proposalData.text()).text());
  c.loop.pump();
  CHECK(!q->sent.empty());
  const auto accept=value(q->sent.back());
  CHECK(str(accept,"type")=="accept" && accept.get("identity"));
  CHECK(str(*accept.get("identity"),"engine_release")=="0.9.47");
  const auto& accepted=accept.get("identity")->get("seats")->array;
  CHECK(accepted.size()==2);
  const auto be=[](uint64_t n,int width){
    std::string b;
    while(width--) b+=char(n>>(8*width));
    return b;
  };
  const auto field=[&](char k,const std::string& b){return k+be(b.size(),4)+b;};
  auto ticket=field(1,cfg.issuerName)+field(2,cfg.issuerKey.substr(0,8))+field(3,std::string(16,'t'))+
              field(4,fp+cfg.profile+'\0'+"teams");
  for(int i=0;i<2;++i) {
    CHECK(dump(accepted[i])==dump(seats[i]) && num(seats[i],"notAfter")==server+43200);
    const auto player=unb64(str(seats[i],"player"));
    CHECK(verifies(unb64(str(seats[i],"delegation")),player,omcDelegationBytes(cfg.profile,pub,i,server+43200)));
    ticket+=field(5,std::string{0,char(i),0}+player);
  }
  ticket+=field(5,std::string{1,0,1}+OmcSession(std::string(32,70)).publicKey())+
          field(6,be(server+600,8))+field(7,roster)+field(8,policy)+field(9,omcSha256(offer));
  ticket+=field(15,issuer.sign("omc1 ticket"+ticket));
  auto pair=Object().num("peer",1).str("secret",std::string(64,'1'));
  auto commit=Object().num("major",1).str("ticket",hexOf(ticket)).raw("pairs","["+pair.text()+"]");
  q->message(Object().str("type","go").str("proposal",proposal).str("room","abcdef").num("slot",0)
                     .raw("omc1",commit.text()).text());
  c.loop.pump();
  CHECK(c.site.wires.size()==2);
  auto room=c.site.wires.back();
  room->message(R"({"t":"welcome","me":"a","players":[{"id":"a"},{"id":"b"}]})");
  c.loop.pump();
  const auto link=Object().str("k","link").str("v","yes").num("major",1).num("minor",0).str("ticket",hexOf(omcSha256(ticket)));
  room->message(Object().str("t","msg").str("from","b").raw("d",link.text()).text());
  c.pass(10);
  omc_config_v4 config{};omc_callbacks_v4 cb{};unsigned char minor;
  config.struct_size=sizeof config;config.roster.struct_size=sizeof config.roster;cb.struct_size=sizeof cb;
  CHECK(c.match->takeMesh(&config,&cb,&minor)==1 && config.unix_time==uint64_t(server));
  CHECK(config.engine_release && std::string(config.engine_release)=="0.9.47");
  CHECK(config.me->n_seats==2);
  for(int i=0;i<2;++i) {
    const auto& seat=config.me->seats[i];
    CHECK(seat.not_after==uint64_t(server+43200));
    CHECK(!std::memcmp(seat.delegation,unb64(str(seats[i],"delegation")).data(),64));
  }
  cb.done(cb.ctx);
  std::puts("guest: clock retry through OMC1 acceptance and launch ok");
}
// Fixed public test keys.
std::string publicBytes(const std::string& hex) {
  std::string out;
  for (size_t i=0;i<hex.size();i+=2) out+=char(std::stoi(hex.substr(i,2),nullptr,16));
  return out;
}
const std::string vectorId="00112233445566778899aabbccddeeff";
const std::string publicA="d2fc2ff87b6d9866d3a7c7d96e34c6c25939b0d7efbaa1049a970a1707d2b471";
const std::string publicB="f86e006d539fd0382802d516dcd34f585d2a13116aae2178772a90d2fc3a01d6";
void expiredSearch() {
  for (int code:{4001,4002}) {
    Copy c;c.find();
    c.site.wires.at(0)->on.close(code,code==4001?"declined":"accept_timeout",false);c.pass(5000);
    CHECK(c.failed() && c.site.posts()==1);
    CHECK(str(c.status(),"error")== (code==4001?"The match wasn't accepted.":"Time ran out to accept the match."));
  }
  for (bool ranked:{false,true}) for (const char* reason:{"unknown",""}) {
    Copy c;
    for (int attempt:{1,2}) {
      const auto socket="wss://rooms-staging.yougame.co/match?ticket="+guestTicket(",\"attempt\":"+std::to_string(attempt))+"&accept=1";
      c.site.queueReplies.push_back({200,Object().str("socket",socket).str("mode",ranked?"bo3":"unranked").flag("bo3",ranked).text()});
    }
    c.find(ranked?R"({"guest":true,"mode":"bo3","pool":"omc-0:pplus-bo3"})":R"({"guest":true})");
    c.site.wires.at(0)->on.close(4004,reason,false);c.loop.pump();c.pass(5000);
    CHECK(c.phase()=="queue" && c.site.posts()==2 && c.site.wires.size()==2);
  }
  for (bool withFrame:{false,true}) {
    Copy c;c.find(R"({"guest":true,"own_mm":"examplegame"})");
    auto first=c.site.wires.at(0);
    if (withFrame) first->message(R"({"t":"search-error","code":"search_expired"})");
    first->on.close(4004,"search_expired",false);c.loop.pump();
    CHECK(c.phase()=="queue" && !c.failed() && !c.status().flag("queued").value_or(true));
    c.site.socket="wss://rooms-staging.yougame.co/match?ticket="+guestTicket(",\"attempt\":2")+"&accept=1";
    c.pass(4999);CHECK(c.site.posts()==1);c.pass(1);
    CHECK(c.site.posts()==2 && c.site.wires.size()==2 && c.site.wires.back()->url==c.site.socket);
    const auto& a=c.site.post(0);const auto& b=c.site.post(1);
    CHECK(header(a.headers,"omc-nonce")!=header(b.headers,"omc-nonce"));
    CHECK(checkSigned(a.headers,a.url,a.body)==checkSigned(b.headers,b.url,b.body));
    CHECK(str(value(b.body),"own_mm")=="examplegame" && !value(b.body).get("party"));
    auto q=c.site.wires.back();
    q->message(Object().str("type","proposal").str("id",vectorId).text());c.loop.pump();
    q->message(Object().str("type","go").str("proposal",vectorId).str("room","abcdef").num("slot",0).text());c.loop.pump();
    CHECK(c.phase()=="room" && c.site.wires.size()==3);
  }
  Copy c;c.find();
  c.site.wires.at(0)->message(R"({"t":"search-error","code":"search_unavailable"})");c.pass(60000);
  CHECK(c.failed() && c.site.posts()==1);
}
void pairIds() {
  Copy c;
  char out[33]="previous";
  auto poll=[&]{return c.match->pairId(out);};
  auto answer=[&](HttpReply r){
    CHECK(!c.site.pairReplies.empty());
    auto done=std::move(c.site.pairReplies.front());c.site.pairReplies.pop_front();
    done(std::move(r));c.loop.pump();
  };
  c.loop.pump();
  CHECK(c.match->pairId(nullptr)==-1 && c.site.requests.empty());
  for (const std::string id:{std::string(32,'a'),std::string(32,'b')}) {
    CHECK(poll()==0 && !out[0]);c.loop.pump();
    CHECK(poll()==0 && c.site.pairReplies.size()==1);
    answer({200,Object().str("id",id).text()});
    CHECK(poll()==1 && std::string(out)==id && out[32]==0);
  }
  const auto good=Object().str("id",vectorId).text();
  for (const auto& r:std::vector<HttpReply>{{404,"{}"},{409,R"({"code":"search_unavailable"})"},
       {429,R"({"code":"rate","retry_after":60})"},{0,""},{200,"{"},{200,"{}"},{200,good+std::string(513,' ')},
       {200,Object().str("id",std::string(32,'A')).text()},{200,Object().str("id",std::string(31,'a')).text()}}) {
    CHECK(poll()==0 && !out[0]);c.loop.pump();answer(r);
    CHECK(poll()==-1 && !out[0]);c.pass(60001);
    CHECK(c.site.pairReplies.empty());
  }
  for (int stop:{0,1,2}) {
    CHECK(poll()==0);c.loop.pump();
    if (!stop) {
      c.pass(7999);CHECK(poll()==0);c.pass(1);CHECK(poll()==-1 && !out[0]);
    } else c.match->resetSnapshot(stop==2);
    CHECK(poll()==0);c.loop.pump();
    answer({200,good});CHECK(poll()==0 && !out[0]);
    answer({404,"{}"});CHECK(poll()==-1 && !out[0]);
  }
  CHECK(poll()==0);c.match->resetSnapshot();c.loop.pump();
  CHECK(c.site.pairReplies.empty() && !c.site.posts() && c.site.wires.empty());
  for (const auto& line:c.site.logs) CHECK(line.find(vectorId)==std::string::npos);
}

void pairedQueue() {
  const auto first=omcPairBytes(vectorId,publicB), second=omcPairBytes(vectorId,publicA);
  CHECK(first==R"(["omc pair1","00112233445566778899aabbccddeeff","f86e006d539fd0382802d516dcd34f585d2a13116aae2178772a90d2fc3a01d6"])");
  CHECK(second==R"(["omc pair1","00112233445566778899aabbccddeeff","d2fc2ff87b6d9866d3a7c7d96e34c6c25939b0d7efbaa1049a970a1707d2b471"])");
  CHECK(verifies(omcDecodeBase64("hhV+XddoR2vlzc+ijQ2LuAAJJT66iXtAL4GHSHlyAa3nd/wjFLTlcShTtvyQ3RXaiT4+iaufg0OypvbCGPmqDw=="),publicBytes(publicA),first));
  CHECK(verifies(omcDecodeBase64("qLrFPJEbbqTbdfEAqali8fyWgK2f5/7fREQfdgekM6saUToHUZq51uQjBB61WsMpgn9CXeZjoNO89l5/Hpg2CQ=="),publicBytes(publicB),second));
  const auto search=[](Copy& c,const std::string& id,const std::string& partner) {
    MatchConfig config;
    config.slug="game";config.profile="toy@0";config.fingerprint=std::string(64,'a');config.staging=true;
    config.issuerName="pool.example";config.issuerKey=std::string(32,'x');
    config.modes={{"2v2","omc-1:pplus-2v2",4,4,1}};
    auto target=Object().flag("guest",true).str("mode","2v2")
      .raw("pair",Object().str("id",id).str("partner",partner).text()).text();
    const auto request=c.match->resetSnapshot(true,true);
    c.match->find("queue",target,MatchConfig::read(target,config),request);
    c.pass(1);
  };
  for (const char* reason:{"teams_generation","digest_mismatch",""}) {
    Copy c;char key[65]={};CHECK(c.match->pairKey(key));
    c.site.queueReplies.push_back({200,Object().str("socket",c.site.socket).str("mode","2v2").str("pair",vectorId).text()});
    search(c,vectorId,publicB);
    c.site.wires.at(0)->on.close(4004,reason,false);c.loop.pump();c.pass(6000);
    CHECK(c.failed() && c.site.posts()==1);
  }
  // Pair timeout. A 4004 here must not renew the search.
  for (const std::string reason:{"partner_missing","no_opponents","unknown",""}) {
    Copy c;char key[65]={};CHECK(c.match->pairKey(key));
    c.site.queueReplies.push_back({200,Object().str("socket",c.site.socket).str("mode","2v2").str("pair",vectorId).text()});
    search(c,vectorId,publicB);
    c.site.wires.at(0)->message(R"({"t":"pong"})"); // healthy through the team timeout
    c.pass(180001);
    CHECK(c.phase()=="queue" && c.site.posts()==1);
    auto w=c.site.wires.at(0);
    if (!reason.empty()) w->message(Object().str(reason=="partner_missing"?"t":"type","search-error").str("code","pair_timeout")
        .str("reason",reason).str("error","The team search timed out.").text());
    w->on.close(4004,"pair_timeout",false);c.pass(6000);
    const auto status=c.status();
    CHECK(c.failed() && c.site.posts()==1 && str(status,"code")=="pair_timeout");
    if (!reason.empty()) CHECK(str(status,"error")=="The team search timed out.");
    if (reason=="partner_missing" || reason=="no_opponents") CHECK(str(status,"reason")==reason);
    else CHECK(!status.get("reason"));
  }
  for (const std::string scenario:{"ok","missing","wrong","mode","cancel","other","self","id","partner","none"}) {
    Copy c;char key[65]={},again[65]={};
    if (scenario!="none") {
      CHECK(c.match->pairKey(key) && std::strlen(key)==64 && std::strspn(key,"0123456789abcdef")==64);
      CHECK(c.match->pairKey(again) && !std::strcmp(key,again) && c.site.posts()==0);
    }
    if (scenario=="cancel") { c.match->resetSnapshot();c.match->leave(true); }
    if (scenario=="other") c.match->resetSnapshot(true,false);
    auto response=Object().str("socket",c.site.socket).str("mode",scenario=="mode"?"unranked":"2v2");
    if (scenario!="missing") response.str("pair",scenario=="wrong"?std::string(32,'f'):vectorId);
    c.site.queueReplies.push_back({200,response.text()});
    search(c,scenario=="id"?"bad":vectorId,scenario=="self"?key:scenario=="partner"?"bad":publicB);
    if (scenario=="ok" || scenario=="missing" || scenario=="wrong" || scenario=="mode") {
      CHECK(c.site.posts()==1);
      const auto& r=c.site.post(0);const auto session=checkSigned(r.headers,r.url,r.body);
      const auto body=value(r.body);const auto* part=body.get("omc_pair");
      CHECK(body.integer("omc_link",1,1));
      CHECK(part && part->object.size()==3 && str(*part,"id")==vectorId && str(*part,"partner")==publicB);
      CHECK(hexOf(session)==key && verifies(omcDecodeBase64(str(*part,"sig")),session,first));
      CHECK(!body.get("omc_seed") && !body.get("pair") && !body.get("room"));
      if (scenario=="ok") {
        CHECK(c.phase()=="queue" && c.site.wires.size()==1);
        c.match->resetSnapshot();c.match->leave(true);c.loop.pump();
        search(c,vectorId,publicB);CHECK(c.failed() && c.site.posts()==1);
      } else CHECK(c.failed() && c.site.wires.empty() && !c.askedType("netOpen"));
    } else CHECK(c.failed() && !c.site.posts() && c.site.wires.empty());
    CHECK(c.match->pairKey(again) && std::strcmp(key,again));
    c.quiet();
  }
  std::puts("guest: pair vectors, search key lifetime, signed partner and response echo ok");
}
void ranked() {
  const auto first=omcSetBytes(vectorId,"[0,1,0]"), second=omcSetBytes(vectorId,"[1,0,1]");
  CHECK(first==R"(["omc set1","00112233445566778899aabbccddeeff",[0,1,0]])");
  CHECK(second==R"(["omc set1","00112233445566778899aabbccddeeff",[1,0,1]])");
  CHECK(verifies(omcDecodeBase64("hi85zsppKjXfm7ybxrBrUVQhjv+/NxJRmzsO7MsjhMMGaXUbWUpfdDETzHezyPQvyc3bgTnqHN8YIHGodfOiDg=="),publicBytes(publicA),first));
  CHECK(verifies(omcDecodeBase64("dYgxAH6TpHuBZfYgvMiV0gcn8fBND8ytSAh1fac6cg23oHtiEyukagD6GtiCVmBUDxpgzXM3KDSYwKlFyyzmAg=="),publicBytes(publicB),second));
  for (auto target:{R"({"guest":true,"mode":"bo3","pool":"omc-0:pplus-bo3","channel":"test"})",
                    R"({"guest":true,"mode":"unranked","pool":"omc-0:pplus","channel":"test"})"}) {
    Copy c;c.find(target);
    CHECK(c.failed() && !c.site.posts() && c.site.wires.empty());
  }
  for (const std::string mode:{"unranked","bo3",""}) {
    Copy c;
    auto response=Object().str("socket",c.site.socket).str("mode",mode);
    if (mode!="bo3") response.flag("bo3",true);
    c.site.queueReplies.push_back({200,response.text()});
    c.find(R"({"guest":true,"mode":"bo3","pool":"omc-0:pplus-bo3"})");
    CHECK(c.failed() && c.site.wires.empty() && !c.askedType("netOpen"));
    CHECK(str(c.status(),"error")=="Ranked isn't available right now");
    CHECK(!value(c.site.post(0).body).get("pool")->get("channel"));
  }
  for (const auto& id:std::vector<std::string>{"","bad id",std::string(65,'a')}) {
    Copy c;
    c.site.queueReplies.push_back({200,Object().str("socket",c.site.socket).str("mode","bo3").flag("bo3",true).text()});
    c.find(R"({"guest":true,"mode":"bo3","pool":"omc-0:pplus-bo3"})");
    CHECK(c.site.wires.size()==1);
    const auto q=c.site.wires[0];
    q->message(Object().str("type","proposal").str("id",vectorId).text());c.loop.pump();
    auto go=Object().str("type","go").str("proposal",vectorId).str("room","abcdef").num("slot",0);
    if (!id.empty()) go.str("ticket","renewed.fixture").raw("set",Object().str("id",id).num("bestOf",3).num("winsRequired",2).num("expires",1800005400000LL).text());
    q->message(go.text());c.pass(1);
    CHECK(c.failed() && !q->open && c.site.wires.size()==1 && !c.status().get("set"));
  }
  std::puts("guest: ranked server vectors, mode, bo3 and set gates ok");
}
void flow() {
  Copy c;c.find(R"({"guest":true,"own_mm":"own-mm","omc_engine_release":"0.9.47-RC"})");
  CHECK(c.askedType("omcQueue") && !c.askedType("mpTicket"));
  for (const auto& a:c.asked) if (str(a,"type")!="omcQueue") CHECK(str(a,"omc_seed").empty());  // only the in-process host sees the key
  CHECK(c.site.posts()==1);
  const auto& r=c.site.post(0);
  CHECK(r.method=="POST" && r.type=="application/json" && r.bearer.empty());
  const auto session=checkSigned(r.headers,r.url,r.body);
  CHECK(header(r.headers,"omc-time")=="1800000000");
  const auto b=value(r.body);
  CHECK(str(b,"game")=="game" && str(b,"own_mm")=="own-mm" && !b.get("omc_agent_test") && !b.get("name"));
  const auto* pool=b.get("pool");CHECK(pool);
  CHECK(str(*pool,"engine_release")=="0.9.47-RC" && !b.get("omc_engine_release"));
  CHECK(str(*pool,"profile")=="toy@0" && unb64(str(*pool,"fingerprint"))==std::string(32,'\xff') && str(*pool,"mode")=="unranked" && str(*pool,"name")=="test");
  const auto* ids=b.get("identities");CHECK(ids && ids->array.size()==1);
  const auto& id=ids->array[0];CHECK(unb64(str(id,"session"))==session);
  const auto* seats=id.get("seats");CHECK(seats && seats->array.size()==1);
  const auto& seat=seats->array[0];const auto notAfter=num(seat,"notAfter");
  CHECK(notAfter==c.wall+12*3600);  // the host's clock, 12 h ahead: within the route's 24 h
  CHECK(verifies(unb64(str(seat,"delegation")),unb64(str(seat,"player")),omcDelegationBytes("toy@0",session,0,uint64_t(notAfter))));
  // The queue socket: exactly the answered text, through connectWith, signed with the same key and an empty body.
  CHECK(c.site.wires.size()==1 && c.site.signedConnects==1 && c.site.connects==0);
  auto q=c.site.wires[0];
  CHECK(q->url==c.site.socket && q->withHeaders);
  CHECK(checkSigned(q->headers,q->url,"")==session);
  CHECK(header(q->headers,"omc-nonce")!=header(r.headers,"omc-nonce"));
  CHECK(c.phase()=="queue");
  const std::string proposal="00112233445566778899aabbccddeeff";
  q->message(Object().str("type","proposal").str("id",proposal).str("mode","singles").text());c.loop.pump();
  CHECK(!q->sent.empty());
  const auto accept=value(q->sent.back());
  CHECK(str(accept,"type")=="accept" && str(accept,"proposal")==proposal && !accept.get("commit_digest"));
  const auto* proof=accept.get("identity");
  CHECK(proof && proof->object.size()==6 && str(*proof,"mode")=="singles" && str(*proof,"profile")=="toy@0");
  CHECK(str(*proof,"session")==omcBase64(session) && str(*proof,"fingerprint")==str(*pool,"fingerprint"));
  CHECK(proof->get("seats") && dump(*proof->get("seats"))==dump(*seats));
  const auto sig=unb64(str(*proof,"sig"));
  CHECK(omcBase64(sig)==str(*proof,"sig"));
  std::string message="yougame accept1";
  for (int i=0;i<16;++i) message+=char(i*17);
  CHECK(verifies(sig,session,message) && !verifies(sig,session,"yougame accept1"+proposal));
  q->message(Object().str("type","go").str("proposal",proposal).str("room","abcdef").num("slot",0).text());c.loop.pump();
  CHECK(c.site.wires.size()==2 && c.site.connects==1 && c.site.signedConnects==1 && c.site.posts()==1);
  const auto room=c.site.wires[1];
  CHECK(!room->withHeaders && room->url.rfind("wss://rooms-staging.yougame.co/room/abcdef?ticket=",0)==0);
  // The guest seat is the key the request delegated.
  bool seatAsked=false;for(const auto& a:c.asked)if(str(a,"type")=="playerSeat"){seatAsked=true;CHECK(a.flag("guest")==true);}
  CHECK(seatAsked);
  c.quiet();
  std::puts("guest: Find, signed POST, signed socket, proposal, accept, go ok");
}

// The site's clock disagrees: signed once more by its time, and never a third time.
void queueClock() {
  {
    Copy c;c.site.queueReplies.push_back({401,R"({"code":"clock","time":1800172800})"});c.find();
    CHECK(c.site.posts()==2 && header(c.site.post(0).headers,"omc-time")=="1800000000" && header(c.site.post(1).headers,"omc-time")=="1800172800");
    checkSigned(c.site.post(1).headers,c.site.post(1).url,c.site.post(1).body);
    CHECK(header(c.site.post(0).headers,"omc-nonce")!=header(c.site.post(1).headers,"omc-nonce"));
    // The delegation is made again by the site's clock: a computer 2 days behind would otherwise send one expired.
    const auto seatOf=[&](int i){const auto b=value(c.site.post(i).body);return b.get("identities")->array[0].get("seats")->array[0];};
    CHECK(num(seatOf(0),"notAfter")==1800000000+12*3600);
    CHECK(header(c.site.post(1).headers,"omc-time")=="1800172800" && num(seatOf(1),"notAfter")==1800172800+12*3600);
    const auto session=unb64(header(c.site.post(1).headers,"omc-session"));
    CHECK(verifies(unb64(str(seatOf(1),"delegation")),unb64(str(seatOf(1),"player")),omcDelegationBytes("toy@0",session,0,uint64_t(num(seatOf(1),"notAfter")))));
    // The socket's upgrade keeps the site's time too.
    CHECK(c.site.wires.size()==1 && header(c.site.wires[0]->headers,"omc-time")=="1800172800" && c.phase()=="queue");
  }
  {
    Copy c;c.site.queueReplies.push_back({401,R"({"code":"clock","time":1800000500})"});c.site.queueReplies.push_back({401,R"({"code":"clock","time":1800000900})"});
    c.find();CHECK(c.site.posts()==2 && c.failed() && c.site.wires.empty());
    c.pass(10000);CHECK(c.site.posts()==2);
  }
  std::puts("guest: queue clock re-signs once ok");
}
// Exercise both broker paths. With an app, its actual hello shape is learned on a
// preceding Find. The guest Find must never ask it, even when it offers a broker.
void guestLaunch() {
  for (int scenario=0;scenario<4;++scenario) {
    Copy c(scenario==2);
    if (scenario) {
      c.attached=true;
      c.find("{}");
      CHECK(c.appAsked.size()==1 && str(c.appAsked.front(),"type")=="hello");
      const auto first=c.appAsked.front();
      c.answer(first,Answer::good(scenario==2?
        R"({"signedIn":true,"netBroker":{"mode":"yougame"},"player":{"id":"p","name":"Prior"}})":
        R"({"signedIn":false,"player":null})"));
      c.match->cancel(); c.appAsked.clear();
    }
    const auto launch=[&](const std::string& supplied,const std::string& seatName,const std::string& expected) {
      c.site.wires.clear();
      c.site.queueReplies.push_back({200,Object().str("socket",c.site.socket).str("queue","casual").str("mode","unranked")
        .raw("player",Object().str("id","g-guest").str("name",seatName).text()).str("account","guest").text()});
      c.find(Object().flag("guest",true).str("player_name",supplied).text().c_str());
      CHECK(c.phase()=="queue" && c.site.wires.size()==1 && str(c.status(),"account")=="guest");
      if (scenario==3 && c.attached) {
        c.match->line(R"(yg {"push":{"type":"netEnd"}})",Match::Broker::App);
        c.match->disconnected(); c.attached=false;
      }
      auto q=c.site.wires.front();
      if (scenario==2) {
        c.site.secrets.erase("https://staging.yougame.co/game");
        c.pass(2100);
        CHECK(q->open && c.phase()=="queue");
      }
      const std::string proposal(32,'a');
      q->message(Object().str("type","proposal").str("id",proposal).str("mode","singles").text()); c.loop.pump();
      CHECK(c.status().flag("queued")==true);
      const auto accept=value(q->sent.back());
      CHECK(c.phase()=="proposed" && str(accept,"type")=="accept");
      // The valid 32-byte fingerprint enables a proved accept even with a signed-out app.
      const auto* proof=accept.get("identity");
      CHECK(proof && unb64(str(*proof,"fingerprint"))==std::string(32,'\xff'));
      const auto& post=c.site.post(c.site.posts()-1);
      const auto session=checkSigned(post.headers,post.url,post.body);
      CHECK(unb64(str(*proof,"session"))==session);
      const auto* seats=proof->get("seats");
      CHECK(seats && seats->array.size()==1);
      const auto& seat=seats->array.front();
      CHECK(verifies(unb64(str(seat,"delegation")),unb64(str(seat,"player")),
                     omcDelegationBytes("toy@0",session,0,uint64_t(num(seat,"notAfter")))));
      const auto posted=value(post.body);
      CHECK(dump(*seats)==dump(*posted.get("identities")->array.at(0).get("seats")));
      q->message(Object().str("type","go").str("proposal",proposal).str("room","abcdef").num("slot",0).text()); c.loop.pump();
      CHECK(c.phase()=="room" && c.site.wires.size()==2 && c.status().flag("queued")==false);
      CHECK(str(c.status(),"account")=="guest"); // the go names none: the seat is the same
      const int earlier=c.site.uploads;
      c.match->receipt("guest-result"); c.loop.pump(); // the last match's, late: this one hasn't started
      CHECK(c.site.uploads==earlier+1 && q->open && c.phase()=="room");
      auto room=c.site.wires.back();
      room->message(R"({"t":"welcome","me":"a","players":[{"id":"a"},{"id":"b"}]})");
      c.pass(10);
      room->message(R"({"t":"msg","from":"b","d":{"k":"got"}})");
      room->message(R"({"t":"msg","from":"b","d":{"k":"link","v":"yes"}})");
      c.pass(10);
      MatchLinkCalls link; std::string phase,text,bytes;
      CHECK(c.match->next(phase,text,&link,bytes,8192)==2 && phase=="matched");
      CHECK(c.status().flag("queued")==false);
      CHECK(bytes.find("\nOMC_PLAYER_NAME="+expected+"\n")!=std::string::npos);
      if (scenario==2) {
        c.site.secrets["https://staging.yougame.co/game"]=R"({"refresh":"new","client":"game","name":"Sky","id":"u-42"})";
        c.pass(2100);
        c.site.secrets.erase("https://staging.yougame.co/game");
        c.pass(2100);
        CHECK(room->open && c.phase()=="matched");
      }
      const int before=c.site.uploads;
      c.match->receipt("guest-result"); c.loop.pump();
      CHECK(c.site.uploads==before+1 && c.askedType("matchReceipt"));
      CHECK(c.appAsked.empty() && !c.askedType("signIn") && !c.askedType("mpTicket"));
      for (const auto& r:c.site.requests)
        CHECK(r.body.find("player_name")==std::string::npos &&
              (r.url.find("/api/omc/queue")!=std::string::npos || r.body.find("LocalLabel")==std::string::npos));
      link.done(link.ctx); c.pass(3000);
    };
    launch(" \tLocalLabel\n\x7f\xc2\x85 ","Guest 0427","LocalLabel");
    if (!scenario) std::puts("guest: no app, proposal, accept, go, link and receipt upload ok");
    launch(" ","Guest 0427","Guest 0427");
    launch("","","Player");
    launch(std::string(255,'a')+"界","Guest 0427",std::string(255,'a'));
  }
  std::puts("guest: names and launch with absent, signed-out, signed-in and closing app ok");
}

void queueSilence() {
  for (bool guest:{true,false}) {
    Copy c(!guest);
    c.find(R"({"account":"auto","guest":true})");
    auto first=c.site.wires.at(0);
    // Cut the return path without a close. Successful writes are not replies.
    for (int i=0;i<3;++i) c.pass(5000);
    c.pass(4999);
    CHECK(first->open && c.site.wires.size()==1);
    first->message("bad frame");
    c.site.holdOpen=true;
    c.pass(1);
    CHECK(!first->open && c.site.wires.size()==2 && c.status().flag("queued")==false);
    for (const auto& frame:first->sent) CHECK(str(value(frame),"t")!="cancel");
    auto next=c.site.wires.back();
    CHECK(next->withHeaders==guest && str(c.status(),"identity")==(guest?"guest":"library"));
    next->on.open(); c.loop.pump();
    CHECK(c.status().flag("queued")==true);
    c.site.holdOpen=false;
    c.pass(19000);
    first->message(R"({"t":"pong"})"); // too late to save the replacement
    c.pass(1000);
    CHECK(c.site.wires.size()==3);
    c.pass(20000); c.pass(90000);
    CHECK(c.failed() && str(c.status(),"code")=="unreachable" && c.site.wires.size()==3);
    c.find();
    CHECK(c.phase()=="queue" && c.site.wires.size()==4);
  }
  for (const auto frame:{R"({"type":"pong"})",R"({"t":"pong"})",R"({"type":"waiting","waiting":1})"}) {
    Copy c; c.find();
    auto q=c.site.wires.front();
    for (int i=0;i<48;++i) { q->message(frame); c.pass(5000); }
    CHECK(q->open && c.site.wires.size()==1 && c.phase()=="queue");
  }
  {
    Copy c; c.find(); c.site.holdOpen=true;
    c.pass(20000);
    CHECK(c.site.wires.size()==2 && c.status().flag("queued")==false);
    c.match->cancel(); c.pass(60000);
    CHECK(c.phase()=="idle" && !c.failed() && c.site.wires.size()==2);
  }
  std::puts("guest: silent queue recovery and retry limit ok");
}

void queueStatus() {
  for (const bool guest:{true,false}) {
    Copy c(!guest);
    const char* target=guest?R"({"guest":true})":"{}";
    CHECK(c.phase()=="idle" && c.status().flag("queued")==false);
    c.site.holdOpen=true;
    std::string phase,text,ticket;
    const auto next=[&]{return c.match->next(phase,text,nullptr,ticket,8192);};
    c.find(target);
    CHECK(c.site.wires.size()==1 && c.status().flag("queued")==false);
    CHECK(next()==1 && phase=="queue" && next()==0);
    const auto before=text;
    auto w=c.site.wires.back(); w->on.open(); c.loop.pump();
    CHECK(c.status().flag("queued")==true);
    CHECK(next()==1 && phase=="queue" && text==before && next()==0);
    c.pass(11000);
    w->on.close(1006,"",true); c.loop.pump();
    CHECK(c.site.wires.size()==2 && c.status().flag("queued")==false && next()==1);
    w=c.site.wires.back(); w->on.open(); c.loop.pump();
    CHECK(next()==1 && next()==0 && c.status().flag("queued")==true);
    const auto again=c.match->resetSnapshot(true);
    CHECK(c.status().flag("queued")==false && next()==1);
    MatchTest::posted(*c.match,again,"queue",target);c.pass(0);
    CHECK(c.status().flag("queued")==false && next()==1 && c.site.wires.size()==3);
    w=c.site.wires.back(); w->on.open(); c.loop.pump();
    CHECK(c.status().flag("queued")==true && next()==1);
    w->message(R"({"type":"search-error","code":"no_game","message":"Game unavailable."})"); c.loop.pump();
    CHECK(c.status().flag("queued")==false && str(c.status(),"code")=="no_game");
    CHECK(next()==3 && text=="Game unavailable." && next()==0);
    c.match->cancel();
    CHECK(next()==0 && str(c.status(),"code")=="no_game");
    const auto retry=c.match->resetSnapshot(true);
    CHECK(!c.status().get("code"));
    c.pass(3000); c.site.holdOpen=false;
    MatchTest::posted(*c.match,retry,"queue",target);c.pass(0);
    CHECK(c.status().flag("queued")==true && !c.status().get("code"));
    c.site.wires.back()->on.close(1006,"",true); c.loop.pump();
    CHECK(c.status().flag("queued")==false && str(c.status(),"code")=="unreachable" && next()==3);
    c.pass(3000); c.find(target);
    CHECK(c.status().flag("queued")==true);
    if (guest) c.match->cancel(); else c.match->disconnected();
    CHECK(c.status().flag("queued")==false && c.phase()=="idle");
    if (!guest) CHECK(str(c.status(),"code")=="app_closed" && next()==3);
  }
  for (const auto& code:{std::string("Bad.code"),std::string(41,'x'),std::string(40,'-')}) {
    Copy c(true); c.find("{}");
    c.site.wires.back()->message(Object().str("type","search-error").str("code",code).str("message","Stopped.").text());
    c.loop.pump();
    CHECK(str(c.status(),"code")==(code.size()==40?code:"other") && str(c.status(),"error")=="Stopped.");
  }
  std::puts("guest: guest and signed-in status events ok");
}

// Every refusal fails the Find with no second POST and no socket.
// The game's name for its player goes on the signed request, cut to what the site takes, and a refusal's wait to status.
void nameAndWait() {
  const auto sent=[](const std::string& name){
    Copy c;c.find(Object().flag("guest",true).str("player_name",name).text().c_str());
    checkSigned(c.site.post(0).headers,c.site.post(0).url,c.site.post(0).body);
    const auto b=value(c.site.post(0).body);CHECK(!b.get("player_name") && str(*b.get("pool"),"name")=="test");
    c.quiet();return b.get("name")?str(b,"name"):std::string("-");
  };
  CHECK(sent("  Kestrel\n ")=="Kestrel" && sent("")=="-" && sent(" \t")=="-");
  CHECK(sent(std::string(40,'a'))==std::string(32,'a'));
  std::string wide,emoji;for(int i=0;i<40;++i){wide+="\xc3\xa9";emoji+="\xf0\x9f\x8e\xae";}
  CHECK(sent(wide)==wide.substr(0,64) && sent(emoji)==emoji.substr(0,64));
  for (const auto& [reply,wait]:std::vector<std::pair<HttpReply,int>>{
      {{429,R"({"code":"rate"})",60},60},{{503,R"({"code":"busy","retryAfter":7})",0},7},{{503,R"({"code":"busy"})",0},0}}) {
    Copy c;c.site.queueReplies.push_back(reply);c.find();
    CHECK(c.failed());
    if (wait) CHECK(num(c.status(),"retry_after")==wait); else CHECK(!c.status().get("retry_after"));
    c.match->cancel();c.loop.pump();
    CHECK(wait==0 || num(c.status(),"retry_after")==wait);  // readable with the code until the next Find
    c.find();CHECK(c.phase()=="queue" && !c.status().get("retry_after"));
  }
  std::puts("guest: name on the request and the site's wait ok");
}
void refusals() {
  const std::vector<HttpReply> replies={
    {503,R"({"code":"matchmaking_paused","error":"Matchmaking is paused."})",0},{503,R"({"code":"multiplayer_off"})",0},{503,R"({"code":"busy"})",30},
    {403,R"({"code":"not_allowed","error":"This pool isn't open."})",0},{404,R"({"code":"unknown_game"})",0},{409,R"({"code":"conflict"})",0},
    {429,R"({"code":"rate"})",60},{400,R"({"code":"bad_request","error":"Bad request."})",0},{401,R"({"code":"bad_signature"})",0},
    {401,R"({"code":"clock"})",0},{500,"not json",0},{0,"",0}};
  for (const auto& reply:replies) {
    Copy c;c.site.queueReplies.push_back(reply);c.find();
    CHECK(c.site.posts()==1 && c.failed() && c.site.wires.empty());
    c.pass(15000);CHECK(c.site.posts()==1);
    c.quiet();
  }
  for (const std::string code:{"multiplayer_off","matchmaking_paused","busy","no_pool","offline","signedOut"}) {
    Copy c;
    const auto words="Site says "+code;
    c.site.queueReplies.push_back({503,Object().str("code",code).str("error",words).text()});
    c.find();
    std::string phase,text,ticket;
    CHECK(str(c.status(),"code")==code && c.status().flag("queued")==false);
    CHECK(c.failed() && str(c.status(),"text")==words && str(c.status(),"error")==words);
    CHECK(c.match->next(phase,text,nullptr,ticket,8192)==3 && text==words);
    CHECK(c.site.posts()==1 && !c.askedType("signIn"));
  }
  std::puts("guest: refusals fail once, no retry ok");
}
// A 200 whose socket this library won't open: another host, no accept=1, not /match, a room ticket, a fragment.
void badSockets() {
  const auto t=guestTicket();
  for (const auto& s:std::vector<std::string>{"wss://rooms.example.com/match?ticket="+t+"&accept=1","wss://rooms-staging.yougame.co/match?ticket="+t,
       "wss://rooms-staging.yougame.co/room/abcdef?ticket="+t+"&accept=1","wss://rooms-staging.yougame.co/match?ticket="+guestTicket(",\"c\":\"abcdef\"")+"&accept=1",
       "wss://rooms-staging.yougame.co/match?ticket="+t+"&accept=1#x","ws://rooms-staging.yougame.co/match?ticket="+t+"&accept=1",
       "wss://rooms-staging.yougame.co/match?ticket=not-a-ticket&accept=1","ws://127.0.0.1:3241/match?ticket="+t+"&accept=1",
       "wss://127.0.0.1:3241/match?ticket="+t+"&accept=1",std::string()}) {
    Copy c;c.site.socket=s;c.find();
    CHECK(c.site.posts()==1 && c.failed() && c.site.wires.empty());
  }
  // Nor a room on this computer: only a test build (dev_site.hpp) goes there.
  {
    Copy c;const auto far=roomSocket(1);
    c.site.queueReplies.push_back(roomReply("ws://127.0.0.1:3241"+far.substr(far.find("/room/"))));
    c.join();c.match->tick();c.loop.pump();
    CHECK(c.site.posts()==1 && c.site.post(0).url=="https://staging.yougame.co/api/omc/queue" && c.failed() && c.site.wires.empty());
  }
  // Byte for byte: another order and an escaped ticket open exactly as written.
  Copy c;c.site.socket="wss://rooms-staging.yougame.co/match?accept=1&ticket="+t.substr(0,5)+"%"+hexOf(t.substr(5,1))+t.substr(6);c.find();
  CHECK(c.site.wires.size()==1 && c.site.wires[0]->url==c.site.socket && c.phase()=="queue");
  checkSigned(c.site.wires[0]->headers,c.site.socket,"");
  std::puts("guest: answered sockets checked, opened byte for byte ok");
}
// Rooms answers the upgrade 401 "clock": signed once more by its time; a second refusal fails the Find.
void socketClock() {
  {
    Copy c;c.site.upgradeRefusals.push_back({401,R"({"code":"clock","time":1800000777})"});c.find();
    CHECK(c.site.signedConnects==2 && c.site.wires.size()==2 && c.phase()=="queue");
    CHECK(c.site.wires[1]->url==c.site.socket && header(c.site.wires[1]->headers,"omc-time")=="1800000777");
    CHECK(checkSigned(c.site.wires[1]->headers,c.site.socket,"")==checkSigned(c.site.wires[0]->headers,c.site.socket,""));
    CHECK(header(c.site.wires[0]->headers,"omc-nonce")!=header(c.site.wires[1]->headers,"omc-nonce"));
    auto q=c.site.wires[1];q->message(Object().str("type","proposal").str("id",std::string(32,'b')).text());c.loop.pump();
    CHECK(!q->sent.empty() && str(value(q->sent.back()),"type")=="accept");
  }
  for (const auto& second:std::vector<std::pair<int,std::string>>{{401,R"({"code":"clock","time":1800000999})"},{401,R"({"code":"socket_signature"})"}}) {
    Copy c;c.site.upgradeRefusals.push_back({401,R"({"code":"clock","time":1800000777})"});c.site.upgradeRefusals.push_back(second);c.find();
    CHECK(c.site.signedConnects==2 && c.failed() && c.site.posts()==1);
    c.pass(15000);CHECK(c.site.signedConnects==2 && c.site.posts()==1);
  }
  for (const auto& first:std::vector<std::pair<int,std::string>>{{401,R"({"code":"socket_unsigned"})"},{403,"{}"},{401,R"({"code":"clock"})"}}) {
    Copy c;c.site.upgradeRefusals.push_back(first);c.find();
    CHECK(c.site.signedConnects==1 && c.failed() && c.site.posts()==1);
  }
  std::puts("guest: socket clock re-signs once ok");
}
// Guest mode is opt-in: a signed-in queue Find is unchanged, a guest needs the fingerprint, other modes ignore it.
void optIn() {
  {
    Copy c; c.find(R"({"account":"auto","guest":true})");
    CHECK(c.match->guest() && c.site.posts()==1 && c.site.wires.size()==1);
    CHECK(c.site.post(0).bearer.empty() && c.site.wires.front()->withHeaders);
    for (const auto& a:c.asked) if (str(a,"type")!="omcQueue") CHECK(str(a,"omc_seed").empty());
  }
  {
    Copy c; c.find(R"({"account":"auto","guest":true,"ranked":true})");
    CHECK(c.failed() && c.site.posts()==0);
  }
  {
    Copy c(true);c.find("{}");
    CHECK(c.askedType("mpTicket") && !c.askedType("omcQueue") && c.site.posts()==0);
    CHECK(c.site.wires.size()==1 && !c.site.wires[0]->withHeaders && c.site.signedConnects==0);
  }
  {
    Copy c(false,"abcd");c.find();
    CHECK(str(c.status(),"code")=="bad_options");
    CHECK(c.failed() && c.site.posts()==0 && str(c.status(),"error").find("omc_fingerprint")!=std::string::npos);
  }
  {
    Copy c(true);c.match->find("friend","{\"guest\":true,\"name\":\"bob\"}");c.loop.pump();
    CHECK(!c.askedType("omcQueue") && c.site.posts()==0);
  }
  std::puts("guest: opt-in only, signed-in path unchanged ok");
}
// A guest renews the same seat's ticket without opening another queue socket.
void rejoin() {
  Clock clock;Copy a(false,nullptr,&clock),b(false,nullptr,&clock);a.find();b.find();
  const std::string proposal(32,'a');
  int slot=0;
  for (Copy* c:{&a,&b}) {
    auto q=c->site.wires[0];q->message(Object().str("type","proposal").str("id",proposal).text());clock.pump();
    q->message(Object().str("type","go").str("proposal",proposal).str("room","abcdef").num("slot",slot++).text());clock.pump();
    CHECK(c->site.wires.size()==2);
  }
  auto aw=a.site.wires.back(),bw=b.site.wires.back();
  aw->forward=[w=std::weak_ptr<Wire>(bw)](const std::string& s){const auto v=value(s);if(auto x=w.lock())if(str(v,"t")=="msg")x->message(Object().str("t","msg").str("from","alice").raw("d",dump(*v.get("d"))).text());};
  bw->forward=[w=std::weak_ptr<Wire>(aw)](const std::string& s){const auto v=value(s);if(auto x=w.lock())if(str(v,"t")=="msg")x->message(Object().str("t","msg").str("from","bob").raw("d",dump(*v.get("d"))).text());};
  const char* players="[{\"id\":\"alice\"},{\"id\":\"bob\"}]";
  bw->message(Object().str("t","welcome").str("me","bob").str("host","alice").raw("players",players).text());
  aw->message(Object().str("t","welcome").str("me","alice").str("host","alice").raw("players",players).text());
  for (int i=0;i<3;++i) {clock.pump();a.match->tick();b.match->tick();}
  clock.pump();
  CHECK(a.phase()=="matched" && b.phase()=="matched");
  // This room offers no relay of its own (no room.omc): it still hears, once, that the link is direct.
  for (const auto& w:{aw,bw}) {
    int reports=0;for(const auto& t:w->sent){const auto v=value(t);if(str(v,"t")=="carrier"){++reports;CHECK(str(v,"c")=="direct" && v.object.size()==2);}}
    CHECK(reports==1);
  }
  aw->open=false;aw->on.close(1006,"lost",true);clock.pump();
  const std::string queue="wss://rooms-staging.yougame.co/match?ticket=";
  const std::string room="wss://rooms-staging.yougame.co/room/abcdef?ticket=";
  const auto first=guestTicket(",\"attempt\":1"),second=guestTicket(",\"attempt\":2");
  a.site.socket=queue+first+"&accept=1";
  a.site.upgradeRefusals.emplace_back(401,"Bad or expired ticket");
  a.pass(10);
  CHECK(a.site.posts()==2 && a.site.wires.size()==3 && a.site.wires.back()->url==room+first);
  CHECK(!a.site.wires.back()->open && a.phase()=="matched");
  a.pass(249);CHECK(a.site.posts()==2);
  a.pass(1); // The site hands back the refused ticket. Don't open it again.
  CHECK(a.site.posts()==3 && a.site.wires.size()==3);
  a.site.socket=queue+second+"&accept=1";
  a.pass(499);CHECK(a.site.posts()==3);
  a.pass(1);
  CHECK(a.site.posts()==4 && a.site.wires.size()==4 && a.site.wires.back()->url==room+second);
  CHECK(a.site.signedConnects==1 && !a.site.wires.back()->withHeaders && a.phase()=="matched");
  CHECK(header(a.site.post(0).headers,"omc-session")==header(a.site.post(3).headers,"omc-session"));
  a.site.wires.back()->message(Object().str("t","welcome").str("me","alice").raw("players",players).text());
  a.pass(21000);CHECK(a.phase()=="matched" && a.site.posts()==4);
  for (const auto& r:a.site.requests) CHECK(r.url.find("/api/multiplayer/ticket")==std::string::npos);
  a.quiet();
  std::puts("guest: fresh room ticket after a drop and a 401, no new search ok");
}
const char* welcome=R"({"t":"welcome","me":"g-seat","host":"owner-id","players":[{"id":"g-seat"},{"id":"owner-id","name":"HostLabel"}]})";
void drop(Copy& c) {
  auto w=c.site.wires.back();
  w->open=false;
  w->on.close(1006,"lost",true);
  c.loop.pump();
}
void guestLobby() {
  for (const std::string mode:{"ffa","2v2"}) {
    Copy c;
    MatchConfig cfg;cfg.slug="game";cfg.profile="toy@0";cfg.fingerprint=std::string(64,'a');cfg.staging=true;
    cfg.issuerName="pool.example";cfg.issuerKey=std::string(32,'x');
    cfg.modes={{mode,"omc-1:pplus-"+mode,4,4,1}};
    c.match->configure(cfg);
    const std::string other=mode=="2v2"?"ffa":"2v2";
    c.site.queueReplies.push_back({409,Object().str("code","room_mode").str("mode",other).str("error","Other mode.").text()});
    c.join(Object().flag("guest",true).flag("room_lobby",true).str("mode",mode).str("room","KFQB").text());
    CHECK(c.failed() && c.site.posts()==1 && c.site.wires.empty() && str(c.status(),"room_mode")==other);
  }
  for (const std::string scenario:{"confirmed","unclaimed","guest","stalled"}) {
    const bool host=scenario!="guest";
    Copy c;
    MatchConfig cfg;cfg.slug="game";cfg.profile="toy@0";cfg.fingerprint=std::string(64,'a');cfg.staging=true;
    cfg.issuerName="pool.example";cfg.issuerKey=std::string(32,'x');
    cfg.modes={{"2v2","omc-1:pplus-2v2",4,4,1}};
    c.match->configure(cfg);
    auto reply=Object().str("socket",roomSocket(1)).str("room","abc123").str("room_code","KFQB")
                       .str("mode","2v2").str("queue","private").flag("create_room",host);
    c.site.queueReplies.push_back({200,reply.text()});
    auto options=Object().flag("guest",true).flag("room_lobby",true).str("mode","2v2")
                         .str("own_mm","examplegame").str("player_name","Blue").str(host?"room_code":"room","KFQB");
    c.match->find(host?"create_room":"room",options.text());c.pass(1);
    CHECK(c.site.wires.size()==1 && c.phase()=="room");
    const auto& post=c.site.post(0);
    const auto body=value(post.body);
    CHECK(!body.get("omc_link"));
    CHECK(str(body,"queue")=="private" && str(body,"own_mm")=="examplegame" && str(body,"name")=="Blue");
    const auto session=hexOf(checkSigned(post.headers,post.url,post.body));
    auto wire=c.site.wires.front();
    auto lobby=Object().str("t","welcome").str("me",host?"a":"b").str("host","a").num("revision",1)
      .raw("room",R"({"mode":"2v2","queue":"private","code":"abc123","size":4,"lobby":{"minPlayers":4,"maxLocalPlayers":1,"compatibility":"omc-1:pplus-2v2:b0123456789abcdef:t:yg"}})")
      .raw("players",R"([{"id":"a"},{"id":"b","name":"Red"}])").raw("ready",R"(["b"])")
      .raw("participants",R"([{"id":"a","connectionId":"a","localIndex":0,"slot":0,"port":0,"team":0,"name":"Blue","own_mm":true},{"id":"b","connectionId":"b","localIndex":0,"slot":1,"port":1,"team":0}])");
    wire->message(lobby.text()); c.pass(1);
    auto state=c.status();const auto* view=state.get("lobby");
    CHECK(!host || state.flag("room_welcomed")==true);
    CHECK(view && num(*view,"revision")==1 && view->str("host")=="a" && view->str("self")==(host?"a":"b"));
    const auto& rows=view->get("participants")->array;
    CHECK(rows.size()==2 && rows[0].str("name")=="Blue" && rows[0].flag("own_mm")==true &&
          rows[1].str("name")=="Red" && rows[1].flag("ready")==true && rows[1].flag("own_mm")==false);
    CHECK(!c.match->roomCommand("start",1,0,nullptr));
    CHECK(c.status().str("room_error")== (host?"room_not_full":"host_only") && c.phase()=="room");
    CHECK(!c.match->roomCommand("team",0,1,"b") && c.status().str("room_error")=="stale_revision");
    CHECK(!c.match->roomCommand("team",1,2,"b"));
    CHECK(c.match->roomCommand("team",1,1,"b"));c.pass(1);
    CHECK(value(wire->sent.back()).str("t")=="team" && num(value(wire->sent.back()),"revision")==1);
    for(const auto* code:{"team_full","stale_revision","host_fixed"}) {
      wire->message(Object().str("t","command-error").str("action","team").str("code",code).text());c.pass(1);
      CHECK(c.status().str("room_error")==code && c.phase()=="room");
    }
    CHECK(c.match->roomCommand("kick",1,0,"b")==host);c.pass(1);
    if(host) CHECK(wire->sent.back()==R"({"t":"kick","id":"b"})");
    // Returning hosts reopen the short code with their original session.
    // A guest joining by that code renews only the long room id.
    auto returned=Object().str("socket",roomSocket(2)).str("room","abc123").str("mode","2v2").str("queue","private");
    if (scenario=="confirmed") returned.str("room_code","KFQB");
    c.site.queueReplies.push_back({200,returned.text()});
    wire->open=false;wire->on.close(1006,"lost",true);c.pass(1);
    CHECK(!host || c.status().flag("room_welcomed")!=true);
    CHECK(c.site.posts()==2 && c.site.wires.size()==2);
    const auto& renewal=c.site.post(1);
    const auto renewed=value(renewal.body);
    CHECK(hexOf(checkSigned(renewal.headers,renewal.url,renewal.body))==session);
    CHECK(renewed.str("room")=="abc123" && !renewed.get("create_room"));
    CHECK(host ? renewed.str("room_code")=="KFQB" : !renewed.get("room_code"));
    wire=c.site.wires.back();
    if (scenario=="stalled") {
      MatchTest::interrupted(*c.match);
      std::string participants="[";
      for (int i=0;i<4;i++) {
        const std::string id(1,char('a'+i));
        if (i) participants+=',';
        participants+=Object().str("id",id).str("connectionId",id).num("port",i).num("slot",i)
            .num("team",i/2).num("localIndex",0).text();
      }
      auto playing=Object().str("t","welcome").str("me","a").str("host","a").num("revision",1)
          .flag("playing",true).str("matchId","game").raw("room",dump(*value(lobby.text()).get("room")))
          .raw("players",R"([{"id":"a"},{"id":"b"},{"id":"c"},{"id":"d"}])").raw("participants",participants+"]");
      wire->message(playing.text());c.pass(1);
      c.pass(5000);c.pass(14999);
      CHECK(wire->open && c.site.posts()==2 && c.phase()=="room");
      for (const auto& frame:wire->sent) CHECK(value(frame).str("t")!="leave");
      c.pass(1);
      CHECK(!wire->open && c.failed() && c.status().str("code")=="unreachable");
      continue;
    }
    wire->message(lobby.text());c.pass(1);
    CHECK(c.status().get("lobby") && c.status().str("room")=="abc123");
    if (scenario=="unclaimed") {
      CHECK(!c.status().get("room_code") && !c.match->sameRoom("room",R"({"room":"KFQB"})"));
      CHECK(c.status().flag("room_welcomed")==false);
    }
    if (scenario=="confirmed") {
      CHECK(c.status().str("room_code")=="KFQB");
      wire->message(R"({"t":"room-code","create_room":true,"expired":true})");c.pass(1);
      CHECK(!c.status().get("room_code") && c.status().get("lobby"));
    }
    CHECK(c.match->roomCommand("find-pair",1,0,nullptr)==host);c.pass(1);
    if(host) CHECK(wire->sent.back()==R"({"t":"find-pair"})");
    const auto pair=Object().str("id",vectorId).str("partner",publicB);
    auto message=pair;
    wire->message(message.str("t","pair").text());c.pass(1);
    CHECK(!wire->open && c.status().get("pair") && c.status().get("pair")->str("id")==vectorId);
    c.site.queueReplies.push_back({200,Object().str("socket",c.site.socket).str("mode","2v2").str("pair",vectorId).text()});
    auto target=Object().flag("guest",true).str("mode","2v2").raw("pair",pair.text()).text();
    const auto request=c.match->resetSnapshot(true,true);
    c.match->find("queue",target,MatchConfig::read(target,cfg),request); c.pass(1);
    CHECK(!c.status().get("pair") && c.phase()=="queue" && c.site.posts()==3);
    const auto& next=c.site.post(2);
    CHECK(hexOf(checkSigned(next.headers,next.url,next.body))==session && !value(next.body).get("queue"));
  }
}
void guestCodes() {
  const char* direct=R"({"guest":true,"direct":"name#123","connect_code":"ME#1"})";
  const char* create=R"({"guest":true,"room_code":"KFQB"})";
  const char* join=R"({"guest":true,"room":"ykfb"})";
  const auto opened=[](const std::string& fields) {
    auto answer=roomReply(roomSocket(1));
    answer.body.pop_back(); answer.body+=","+fields+"}";
    return answer;
  };
  // The original host can start a fresh Find by long id after a drop.
  {
    Copy c;
    c.site.queueReplies.push_back(opened(R"("create_room":true,"room_code":"KFQB")"));
    c.match->find("create_room",create);c.loop.pump();
    const char* admitted=R"({"t":"welcome","me":"self","host":"self","room":{"code":"abc123","queue":"private"},"players":[{"id":"self"}]})";
    auto first=c.site.wires.back();first->message(admitted);c.loop.pump();
    CHECK(c.status().flag("room_welcomed")==true);
    drop(c);c.loop.pump();
    c.match->leave(true);
    c.site.queueReplies.push_back(roomReply(roomSocket(2)));
    c.join();
    CHECK(c.site.wires.size()==2 && !c.status().get("room_code") && c.status().flag("room_welcomed")==false);
    auto current=c.site.wires.back();
    current->message(R"({"t":"welcome","me":"self","host":"other","room":{"code":"abc123","queue":"private"},"players":[{"id":"self"}]})");
    c.loop.pump();
    CHECK(c.status().flag("room_welcomed")==false);
    current->message(admitted);c.loop.pump();
    CHECK(c.status().flag("room_welcomed")==true && str(c.status(),"room_code")=="KFQB");
  }
  for (const auto* field:{"direct","connect_code","create_room","room_code","pair"}) {
    Copy c;c.find(Object().flag("guest",true).raw(field,"null").text().c_str());
    CHECK(c.failed() && str(c.status(),"code")=="bad_options" && !c.site.posts() && c.site.wires.empty());
  }
  {
    Copy c;c.find(R"({"guest":true,"unknown_legacy_option":true})");
    CHECK(c.site.posts()==1 && c.site.wires.size()==1 && c.phase()=="queue");
  }
  for (const auto& [mode,target]:std::vector<std::pair<std::string,std::string>>{
      {"direct",R"({"guest":true,"direct":"A#1"})"},{"direct",R"({"guest":true,"direct":"A#1","connect_code":"B#2","ranked":true})"},
      {"direct",R"({"guest":true,"direct":"A#1","connect_code":"B#2","room":"YKFB"})"},
      {"direct",R"({"guest":true,"direct":"A#1","connect_code":"B#2","room_code":"KFQB"})"},
      {"create_room",R"({"guest":true})"},{"create_room",R"({"guest":true,"room_code":"YKFB"})"},{"create_room",R"({"guest":true,"room":"abc123"})"},
      {"create_room",R"({"guest":true,"room_code":"KFQ1"})"},{"create_room",R"({"guest":true,"pair":{}})"},
      {"room",R"({"guest":true,"room":"YKFB","room_code":"KFQB"})"},{"room",R"({"guest":true,"room":"abc123","room_code":"KFQB"})"},
      {"room",R"({"guest":true,"room":"YKFB","create_room":true})"},{"room",R"({"guest":true,"room":"YKFB","direct":"A#1"})"}}) {
    Copy c;c.match->find(mode,target);c.pass(1);
    CHECK(c.failed() && c.site.posts()==0 && c.site.wires.empty());
  }
  for (const auto* code:{"A#0","ABC#012","ABCD#1234","A#10000","1#1","A1","A#1#","ME#1"}) {
    Copy c;c.match->find("direct",Object().flag("guest",true).str("direct",code).str("connect_code","ME#1").text());
    c.pass(1);CHECK(c.failed() && !c.site.posts() && str(c.status(),"code")==(!std::strcmp(code,"ME#1")?"own_code":"bad_code"));
  }
  for (const auto& [mode,target]:std::vector<std::pair<std::string,std::string>>{
      {"direct",direct},{"create_room",create},{"room",join}}) {
    for (int status:{200,202}) {
      Copy c;
      auto old=Object().str("socket",c.site.socket).flag("direct",true).str("code","waiting");
      c.site.queueReplies.push_back({status,old.text()});
      c.match->find(mode,target);c.pass(1);
      CHECK(c.failed() && str(c.status(),"code")=="unsupported" && c.site.wires.empty() && !c.askedType("netOpen"));
      if (mode!="direct") CHECK(str(c.status(),"error")=="The room couldn't be opened. Try again later.");
    }
    if (mode=="create_room") {
      for (const auto* partial:{R"("create_room":true)",R"("room_code":"KFQB")"}) {
        Copy host;host.site.queueReplies.push_back(opened(partial));
        host.match->find(mode,target);host.pass(1);
        CHECK(host.failed() && host.site.posts()==1 && !host.askedType("netOpen"));
        CHECK(str(host.status(),"error")=="The room couldn't be opened. Try again later.");
      }
    }
    Copy c;
    c.site.queueReplies.push_back(opened(R"("direct":true,"room_code":"ZZZZ","create_room":true)"));
    c.match->find(mode,target);c.pass(1);
    CHECK(c.failed() && c.site.wires.empty()); // a wrong code or the transport flag alone
  }
  {
    Copy c;
    c.site.queueReplies.push_back({202,R"({"direct_code":true,"code":"waiting"})",8});
    c.site.queueReplies.push_back({202,R"({"direct_code":true,"code":"waiting","retry_after":0})"});
    c.site.queueReplies.push_back(opened(R"("direct_code":true,"direct":false)"));
    c.match->find("direct",direct);c.loop.pump();
    CHECK(c.phase()=="waiting" && !c.status().get("error") && !c.status().flag("queued").value_or(true));
    c.pass(7999);CHECK(c.site.posts()==1);c.pass(1);CHECK(c.site.posts()==2 && c.phase()=="waiting");
    c.pass(4999);CHECK(c.site.posts()==2 && c.site.wires.empty());c.pass(1);
    CHECK(c.site.posts()==3 && c.phase()=="room" && str(c.status(),"room")=="abc123");
    std::set<std::string> nonces;
    for(int i=0;i<3;++i) {
      const auto& r=c.site.post(i);
      checkSigned(r.headers,r.url,r.body);
      const auto body=value(r.body);
      CHECK(str(body,"direct")=="NAME#123" && str(body,"connect_code")=="ME#1");
      CHECK(!body.get("room") && !body.get("create_room") && !body.get("room_code"));
      CHECK(nonces.insert(header(r.headers,"omc-nonce")).second);
    }
    CHECK(c.site.wires.size()==1 && c.site.wires[0]->url==roomSocket(1));
    drop(c);c.pass(1);
    const auto next=value(c.site.post(3).body);
    CHECK(str(next,"room")=="abc123" && !next.get("direct") && !next.get("connect_code"));
    CHECK(c.site.wires.back()->url==roomSocket(4));
    for (const auto& log:c.site.logs) CHECK(log.find("NAME#123")==std::string::npos && log.find("ME#1")==std::string::npos);
    c.quiet();
  }
  for (const std::string how:{"both","close","cancel","expire"}) {
    Copy c;
    c.site.queueReplies.push_back(opened(R"("direct_code":true)"));
    c.site.queueReplies.push_back(opened(R"("direct_code":true)"));
    c.match->find("direct",direct);c.loop.pump();
    auto first=c.site.wires.at(0);
    if (how!="close") first->message(R"({"t":"search-error","code":"direct_retry"})");
    first->on.close(4409,"direct_retry",false);c.loop.pump();
    CHECK(c.phase()=="waiting" && !c.status().get("room") && !c.failed());
    if (how=="cancel") {c.match->leave(true);c.pass(2000);CHECK(c.phase()=="idle" && c.site.posts()==1);continue;}
    if (how=="expire") {c.pass(600000);CHECK(c.failed() && c.site.posts()==1);continue;}
    c.pass(1499);CHECK(c.site.posts()==1);c.pass(256);
    CHECK(c.phase()=="room" && c.site.posts()==2 && c.site.wires.size()==2);
    const auto& a=c.site.post(0);const auto& b=c.site.post(1);
    CHECK(checkSigned(a.headers,a.url,a.body)!=checkSigned(b.headers,b.url,b.body));
    CHECK(header(a.headers,"omc-nonce")!=header(b.headers,"omc-nonce"));
    const auto body=value(b.body);
    CHECK(str(body,"direct")=="NAME#123" && str(body,"connect_code")=="ME#1" && !body.get("room"));
    c.quiet();
  }
  {
    Copy c;
    for (int i=0;i<5;i++) c.site.queueReplies.push_back(opened(R"("direct_code":true)"));
    c.match->find("direct",direct);c.loop.pump();
    const auto start=c.loop.at;
    for (int delay:{1500,3000,5000,8000}) {
      const int n=c.site.posts();
      auto w=c.site.wires.back();
      if (delay==8000) w->message(R"({"t":"search-error","code":"direct_retry","retryAfter":8})");
      w->on.close(4409,"direct_retry",false);c.loop.pump();
      c.pass(delay-1);CHECK(c.phase()=="waiting" && c.site.posts()==n);
      c.pass(256);CHECK(c.phase()=="room" && c.site.posts()==n+1);
    }
    c.pass(start+600000-c.loop.at-500);
    c.site.wires.back()->on.close(4409,"direct_retry",false);c.loop.pump();
    c.pass(500);CHECK(c.failed() && c.site.posts()==5);
    c.quiet();
  }
  {
    Copy c;c.site.queueReplies.push_back(opened(R"("direct_code":true)"));
    c.match->find("direct",direct);c.loop.pump();
    c.site.wires.at(0)->on.close(4409,"group_too_big",false);c.pass(2000);
    CHECK(c.phase()!="waiting");
    if (c.site.posts()>1) CHECK(!value(c.site.post(1).body).get("direct"));
  }
  for (bool left:{false,true}) {
    Copy c;
    if (left) c.site.queueReplies.push_back(opened(R"("direct_code":true)"));
    else {
      c.site.queueReplies.push_back({202,R"({"direct_code":true,"code":"waiting"})"});
      c.site.queueReplies.push_back({404,R"({"code":"no_room"})"});
    }
    c.site.queueReplies.push_back(opened(R"("direct_code":true)"));
    c.match->find("direct",direct);c.loop.pump();
    if (left) {
      auto w=c.site.wires.at(0);
      w->message(welcome);c.loop.pump();
      CHECK(c.phase()=="room" && c.askedType("directOpen"));
      w->message(R"({"t":"leave","players":[{"id":"g-seat"}]})");
      w->message(R"({"t":"roomClosed","reason":"host_left"})");w->on.close(4012,"host_left",false);c.loop.pump();
    } else c.pass(5000);
    CHECK(c.phase()=="waiting" && !c.failed());
    const int n=c.site.posts();
    c.pass(1499);CHECK(c.site.posts()==n);c.pass(256);
    CHECK(c.phase()=="room" && c.site.posts()==n+1);
    const auto& r=c.site.post(n);
    CHECK(str(value(r.body),"direct")=="NAME#123" && !value(r.body).get("room"));
    CHECK(header(r.headers,"omc-session")!=header(c.site.post(0).headers,"omc-session"));
  }
  {
    Copy c;
    const std::string why="One of you needs to sign in to YouGame to play by code.";
    c.site.queueReplies.push_back({409,Object().str("code","direct_sign_in").str("error",why).text()});
    c.match->find("direct",direct);c.pass(60000);
    CHECK(c.failed() && str(c.status(),"error")==why && str(c.status(),"code")=="direct_sign_in");
    CHECK(c.site.posts()==1 && c.site.wires.empty());
  }
  for (bool returns:{false,true}) {
    Copy c;c.site.queueReplies.push_back(opened(R"("direct_code":true)"));
    c.match->find("direct",direct);c.loop.pump();drop(c);
    if (returns) {
      c.pass(1);
      c.site.wires.back()->message(R"({"t":"welcome","me":"g-seat","players":[{"id":"g-seat"}]})");
      c.pass(45000);
    } else c.pass(20001);
    CHECK(c.phase()=="waiting" && !c.failed());
    c.site.queueReplies.push_back(opened(R"("direct_code":true)"));
    c.pass(1756);CHECK(c.phase()=="room" && str(value(c.site.post(c.site.posts()-1).body),"direct")=="NAME#123");
  }
  for (bool joining:{false,true}) {
    Copy c;c.site.queueReplies.push_back({500,""});
    c.match->find(joining?"room":"create_room",joining?join:create);c.loop.pump();c.pass(6000);
    CHECK(c.failed() && c.site.posts()==1 && c.site.wires.empty());
  }
  for (int status:{500,502,504}) {
    Copy c;c.site.queueReplies.push_back({status,""});
    c.site.queueReplies.push_back(opened(R"("direct_code":true)"));
    c.match->find("direct",direct);c.loop.pump();c.pass(4999);
    CHECK(c.phase()=="waiting" && c.site.posts()==1);c.pass(1);CHECK(c.phase()=="room");
  }
  for (bool limited:{false,true}) {
    Copy c;
    c.site.queueReplies.push_back({202,limited?R"({"direct_code":true,"code":"waiting"})":
                                              R"({"room_code":"YKFB","room":"abc123","code":"waiting"})"});
    if (limited) c.site.queueReplies.push_back({429,R"({"code":"rate_limited","retry_after":8})"});
    else c.site.queueReplies.push_back({0,""}); // HTTP timeout
    c.site.queueReplies.push_back(opened(limited?R"("direct_code":true)":R"("room_code":"YKFB")"));
    c.match->find(limited?"direct":"room",limited?direct:join);c.loop.pump();
    c.pass(5000);CHECK(c.phase()=="waiting" && !c.status().get("error") && c.site.posts()==2);
    c.pass(limited?7999:4999);CHECK(c.site.posts()==2 && c.site.wires.empty());
    c.pass(1);CHECK(c.site.posts()==3 && c.phase()=="room" && c.site.wires.size()==1);
  }
  for (const auto& action:{"cancel","expire","room"}) {
    Copy c;const bool room=!std::strcmp(action,"room");
    c.site.queueReplies.push_back({202,room?R"({"code":"waiting","room_code":"YKFB","room":"abc123"})":
                                              R"({"code":"waiting","direct_code":true})",3600});
    c.match->find(room?"room":"direct",room?join:direct);c.loop.pump();CHECK(c.phase()=="waiting");
    if (!std::strcmp(action,"cancel")) { c.match->leave(true);c.pass(3600000);CHECK(!c.failed() && c.phase()=="idle"); }
    else {
      c.pass((room?30:10)*60000-1);CHECK(c.phase()=="waiting");
      c.pass(1);CHECK(c.failed() && str(c.status(),"code")=="timeout");
    }
    CHECK(c.site.posts()==1 && c.site.wires.empty());
  }
  for (const std::string mode:{"ffa","2v2","unknown"}) {
    Copy c;
    const auto error="This is a "+mode+" room.";
    const auto reply=Object().str("code","room_mode").str("mode",mode).str("error",error).text();
    c.site.queueReplies.push_back({409,reply});c.join(join);c.pass(30000);
    CHECK(c.failed() && c.site.posts()==1 && c.site.wires.empty() && str(c.status(),"code")=="room_mode");
    if (mode=="unknown") CHECK(!c.status().get("room_mode"));
    else {
      CHECK(str(c.status(),"room_mode")==mode && str(c.status(),"error")==error);
      c.site.queueReplies.push_back({409,reply});
      c.join(Object().flag("guest",true).str("room","YKFB").str("mode",mode).text());
      CHECK(c.failed() && !c.status().get("room_mode") && c.site.posts()==2 && c.site.wires.empty());
      CHECK(str(c.status(),"error")=="This room isn't available right now.");
    }
  }
  {
    Copy c;c.site.queueReplies.push_back(opened(R"("create_room":true,"room_code":"KFQB","code_shared":true)"));
    c.match->find("create_room",create);c.loop.pump();
    CHECK(c.phase()=="room" && c.status().flag("code_shared")==true);
    c.match->leave(true);CHECK(!c.status().get("code_shared"));
  }
  for (bool joining:{false,true}) {
    Copy c;
    const std::string alias=joining?"YKFB":"KFQB";
    c.site.queueReplies.push_back(opened((joining?"":std::string("\"create_room\":true,"))+"\"room_code\":\""+alias+"\""));
    c.match->find(joining?"room":"create_room",joining?join:create);c.loop.pump();
    if (!joining) {
      CHECK(!c.status().get("room_code") && c.status().flag("room_welcomed")==false);
      c.site.wires.front()->message(R"({"t":"welcome","me":"g-seat","host":"g-seat","room":{"code":"abc123","queue":"private"},"players":[{"id":"g-seat"}]})");
      c.loop.pump();
      CHECK(c.status().flag("room_welcomed")==true);
    }
    CHECK(c.phase()=="room" && str(c.status(),"room")=="abc123" && str(c.status(),"room_code")==alias);
    const auto& r=c.site.post(0); checkSigned(r.headers,r.url,r.body);
    const auto body=value(r.body);
    CHECK((body.flag("create_room")==true)==!joining && str(body,"room_code")==(!joining?alias:""));
    CHECK(str(body,"room")==(joining?alias:"") && !body.get("direct") && !body.get("connect_code"));
    auto w=c.site.wires.at(0);CHECK(w->url==roomSocket(1));
    if (!joining) {
      w->message(R"({"t":"room-code","room_code":"KFQB","until":1800003575000})");c.loop.pump();
      CHECK(!c.status().get("code_shared") && c.phase()=="room");
      w->message(R"({"t":"room-code","room_code":"KFQB","create_room":true,"code_shared":true})");c.loop.pump();
      CHECK(c.status().flag("code_shared")==true && c.phase()=="room");
    }
    c.match->leave(true);c.loop.pump();
    CHECK(!w->open && !c.status().get("room_code") && !c.status().get("room") && c.phase()=="idle");
    for(const auto& line:c.site.logs) CHECK(line.find(alias)==std::string::npos && line.find("abc123")==std::string::npos);
  }
  {
    Copy c;c.site.queueReplies.push_back({404,R"({"code":"no_room","error":"This room isn't available."})"});
    c.join(join);CHECK(str(c.status(),"error")=="Room not found.");
  }
  {
    Copy c;c.site.queueReplies.push_back({200,Object().str("socket",c.site.socket).flag("direct_code",true).str("room","abc123").text()});
    c.match->find("direct",R"({"guest":true,"direct":"ABC#9999","connect_code":"ME#1"})");c.pass(1);
    CHECK(c.site.posts()==1 && c.failed() && !c.askedType("netOpen"));
  }
  std::puts("guest: private codes, echoes, retries, rejoin, expiry and cancellation ok");
}
// Direct with the YouGame account: the account's ticket, never the guest queue and never an own code.
std::vector<V> ticketAsks(const Copy& c) {
  std::vector<V> out;
  for (const auto& r:c.site.requests) if (r.url.find("/api/multiplayer/ticket")!=std::string::npos) {
    CHECK(r.method=="POST" && r.bearer=="fixture");
    out.push_back(value(r.body));
  }
  return out;
}
HttpReply accountTicket(int attempt,const std::string& extra=R"(,"direct_code":true)") {
  const auto claims=Object().str("p","u-alice").str("g","game").str("m","singles").str("q","private")
    .str("c","abc123").num("k",2).num("exp",100000+attempt);
  return {200,R"({"url":"wss://rooms-staging.yougame.co","ticket":")"+b64url(claims.text())+R"(.fixture","queue":"private","mode":"unranked","room":"abc123","opponent_code":"NAME#123","player":{"id":"u-alice"})"+extra+"}"};
}
const HttpReply accountWaiting{202,R"({"mode":"unranked","direct_code":true,"code":"waiting"})"};
void accountDirect() {
  const char* automatic=R"({"account":"auto","guest":true,"direct":"name#123","connect_code":"ME#1","own_mm":"toy"})";
  const char* account=R"({"account":"auto","direct":"name#123"})";
  const auto start=[](Copy& c,const char* target) {c.match->find("direct",target);c.loop.pump();};
  // Waiting, waiting, ticket. A dropped socket comes back to the same room without the code.
  for (const char* target:{automatic,account}) {
    Copy c(true);
    c.site.ticketReplies={accountWaiting,accountWaiting,accountTicket(1),accountTicket(2)};
    start(c,target);
    CHECK(c.phase()=="waiting" && !c.failed() && c.site.wires.empty() && ticketAsks(c).size()==1);
    CHECK(str(c.status(),"identity")=="library");
    c.pass(4999);CHECK(ticketAsks(c).size()==1);
    c.pass(1);CHECK(ticketAsks(c).size()==2 && c.phase()=="waiting" && c.site.wires.empty());
    c.pass(5000);CHECK(ticketAsks(c).size()==3 && c.phase()=="room" && str(c.status(),"room")=="abc123");
    CHECK(c.site.wires.size()==1 && !c.site.wires[0]->withHeaders && c.site.wires[0]->url.find("/room/abc123?")!=std::string::npos);
    for (const auto& body:ticketAsks(c)) {
      CHECK(str(body,"direct")=="NAME#123" && !body.get("connect_code") && !body.get("room"));
      CHECK(str(body,"queue")=="private" && str(body,"visibility")=="invite" && body.flag("public")==false);
      CHECK(str(body,"native_build")=="fixture" && str(body,"omc_fingerprint")==std::string(64,'f'));
      CHECK(str(body,"own_mm")==(target==automatic?"toy":"") && !body.get("omc_seed"));
      CHECK(!body.get("omc_session")); // Direct is as before: its key is made at the seat.
    }
    drop(c);c.pass(1);
    const auto again=ticketAsks(c).back();
    CHECK(ticketAsks(c).size()==4 && str(again,"room")=="abc123" && !again.get("direct") && !again.get("connect_code"));
    CHECK(str(again,"queue")=="private" && str(again,"visibility")=="invite" && c.site.wires.size()==2);
    CHECK(c.site.posts()==0 && !c.askedType("omcQueue") && !c.askedType("signIn"));
    for (const auto& log:c.site.logs) CHECK(log.find("NAME#123")==std::string::npos && log.find("ME#1")==std::string::npos);
    c.quiet();
  }
  // Cancel, and the ten minutes, both end the asking.
  for (bool cancel:{true,false}) {
    Copy c(true);
    if (cancel) c.site.ticketReplies={accountWaiting,accountWaiting};
    else c.site.ticketReplies.assign(200,accountWaiting);
    start(c,account);c.pass(5000);CHECK(c.phase()=="waiting" && ticketAsks(c).size()==2);
    if (cancel) {
      c.match->leave(true);c.pass(60000);
      CHECK(c.phase()=="idle" && !c.failed() && ticketAsks(c).size()==2);
    } else {
      for (int i=0;i<119;++i) c.pass(5000);
      CHECK(c.failed() && str(c.status(),"code")=="timeout");
      const auto n=ticketAsks(c).size();c.pass(60000);CHECK(ticketAsks(c).size()==n);
    }
    CHECK(c.site.wires.empty() && c.site.posts()==0);
  }
  // Nobody signed in: a guest when the game gave a code for that, else the game's sign-in. No browser opens.
  {
    Copy c;c.site.queueReplies.push_back({202,R"({"direct_code":true,"code":"waiting"})"});
    start(c,automatic);
    CHECK(c.phase()=="waiting" && c.match->guest() && c.site.posts()==1 && ticketAsks(c).empty());
    const auto body=value(c.site.post(0).body);
    CHECK(str(body,"direct")=="NAME#123" && str(body,"connect_code")=="ME#1" && c.site.post(0).bearer.empty());
    CHECK(!body.get("queue") && !body.get("visibility") && !body.get("public"));
  }
  for (const char* target:{account,R"({"account":"auto","guest":true,"direct":"name#123"})",R"({"direct":"name#123"})"}) {
    Copy c;start(c,target);
    CHECK(c.failed() && str(c.status(),"code")=="signedOut" && c.site.posts()==0 && ticketAsks(c).empty());
    CHECK(!c.askedType("signIn"));
  }
  // Games that only call next() must also leave the waiting screen.
  for (const std::string mode:{"direct","room","create_room"}) {
    const bool create=mode=="create_room";
    const std::string target=mode=="direct"?automatic:create?
      R"({"account":"auto","guest":true,"room_code":"KFQB"})":R"({"account":"auto","guest":true,"room":"YKFB"})";
    const auto waiting=mode=="direct"?accountWaiting:HttpReply{202,create?
      R"({"code":"waiting","room":"abc123","room_code":"KFQB","create_room":true})":
      R"({"code":"waiting","room":"abc123","room_code":"YKFB"})"};
    Copy c(true); c.site.ticketReplies={waiting,{401,"{}"},waiting};
    auto search=[&]{c.match->find(mode,target);c.loop.pump();};
    search(); CHECK(c.phase()=="waiting");
    const auto saved=c.site.secrets;
    const auto reads=c.site.reads;
    c.site.unread=true; c.pass(5000);
    CHECK(c.failed() && str(c.status(),"code")=="store_unread" && str(c.status(),"error")==STORE_UNREAD);
    std::string phase,text,ticket;
    CHECK(c.match->next(phase,text,nullptr,ticket,8192)==3 && phase=="idle" && text==STORE_UNREAD);
    CHECK(c.match->next(phase,text,nullptr,ticket,8192)==0 && !c.match->sameRoom(mode,target));
    CHECK(c.site.reads==reads+1 && !c.match->guest() && c.site.secrets==saved);
    for (int i=0;i<10;++i) c.pass(61000);
    CHECK(c.site.reads==reads+1 && ticketAsks(c).size()==2 && !c.site.posts());
    CHECK(c.failed() && str(c.status(),"code")=="store_unread");
    c.site.unread=false;
    c.site.ticketReplies.push_front({401,"{}"});
    search(); // player pressed Retry
    CHECK(c.site.reads>reads+1 && ticketAsks(c).size()==4 && !c.failed() && c.phase()=="waiting" && !c.match->guest());
  }
  // The sign-in ends while waiting, here or at the site. Never on as a guest.
  for (bool here:{true,false}) {
    Copy c(true);c.site.ticketReplies={accountWaiting};
    if (!here) c.site.ticketReplies.insert(c.site.ticketReplies.end(),2,HttpReply{401,R"({"error":"Sign in."})"});
    start(c,automatic);CHECK(c.phase()=="waiting");
    if (here) c.site.secrets.erase("https://staging.yougame.co/game");
    c.pass(2100);c.pass(2900);
    CHECK(c.failed() && str(c.status(),"code")=="signedOut" && c.site.posts()==0 && c.site.wires.empty());
    CHECK(!c.match->guest() && !c.askedType("signIn"));
  }
  // The site refuses. Its own reason reaches the game, once.
  for (const char* target:{automatic,account})
  for (const auto& [status,code]:std::vector<std::pair<int,std::string>>{
      {409,"code_required"},{400,"own_code"},{400,"bad_code"},{409,"ambiguous_direct"},{409,"build_mismatch"},
      {409,"search_unavailable"},{404,"no_room"},{409,"direct_sign_in"}}) {
    Copy c(true);const std::string why="Reason "+code+".";
    c.site.ticketReplies={{status,Object().str("code",code).str("error",why).text()}};
    start(c,target);c.pass(60000);
    CHECK(c.failed() && str(c.status(),"code")==code && str(c.status(),"error")==why);
    CHECK(ticketAsks(c).size()==1 && c.site.posts()==0 && c.site.wires.empty());
  }
  // One code, players of two games: the game asks which and searches again. Back in the room, neither field is sent.
  for (bool guest:{false,true}) {
    Copy c(!guest);
    const std::string which=Object().str("code","choose_opponent_game").str("error","Which game?").text();
    (guest?c.site.queueReplies:c.site.ticketReplies).push_back({409,which});
    start(c,automatic);CHECK(c.failed() && str(c.status(),"code")=="choose_opponent_game");
    if (guest) {
      auto reply=roomReply(roomSocket(1));reply.body.pop_back();reply.body+=",\"direct_code\":true}";
      c.site.queueReplies.push_back({202,R"({"direct_code":true,"code":"waiting"})"});
      c.site.queueReplies.push_back(reply);
    } else c.site.ticketReplies={accountWaiting,accountTicket(1),accountTicket(2)};
    const auto last=[&]{return guest?value(c.site.post(c.site.posts()-1).body):ticketAsks(c).back();};
    const auto count=[&]{return guest?size_t(c.site.posts()):ticketAsks(c).size();};
    start(c,R"({"account":"auto","guest":true,"direct":"name#123","connect_code":"ME#1","opponent_game":"other-game"})");
    CHECK(c.phase()=="waiting" && count()==2);
    const auto first=last();
    CHECK(str(first,"opponent_game")=="other-game" && str(first,"direct")=="NAME#123");
    c.pass(4999);CHECK(count()==2);
    c.pass(1);CHECK(count()==3 && c.phase()=="room");
    const auto repeat=last();
    for (const auto* field:{"direct","opponent_game","connect_code"})
      CHECK(str(first,field)==str(repeat,field));
    CHECK(bool(repeat.get("connect_code"))==guest);
    drop(c);c.pass(1);
    CHECK(str(last(),"room")=="abc123" && !last().get("opponent_game") && !last().get("direct"));
  }
  // A friend search in a shared pool: the same wait, cancel, retry and way back. Elsewhere it stays as it was.
  for (bool cancel:{false,true}) {
    Copy c(true);
    MatchConfig cfg;cfg.slug="game";cfg.version="v1";cfg.pool="omc-0:toy";cfg.staging=true;cfg.profile="toy@0";cfg.fingerprint=std::string(64,'f');
    c.match->configure(cfg);
    c.site.ticketReplies={accountWaiting,accountWaiting,accountTicket(1),accountTicket(2),accountTicket(3)};
    c.match->find("friend",R"({"name":"@bob"})");c.loop.pump();
    CHECK(c.phase()=="waiting" && ticketAsks(c).size()==1);
    if (cancel) {c.match->leave(true);c.pass(60000);CHECK(c.phase()=="idle" && !c.failed() && ticketAsks(c).size()==1);continue;}
    c.pass(5000);c.pass(5000);CHECK(c.phase()=="room" && ticketAsks(c).size()==3);
    for (const auto& body:ticketAsks(c))
      CHECK(str(body,"direct")=="@bob" && str(body,"queue")=="private" && str(body,"visibility")=="invite" && body.flag("public")==false);
    drop(c);c.pass(1);
    CHECK(str(ticketAsks(c).back(),"room")=="abc123" && !ticketAsks(c).back().get("direct"));
    auto w=c.site.wires.back();
    w->on.close(4409,"direct_retry",false);c.loop.pump();CHECK(c.phase()=="waiting");
    c.pass(1756);CHECK(str(ticketAsks(c).back(),"direct")=="@bob" && !ticketAsks(c).back().get("room"));
  }
  {
    Copy c(true);c.match->find("friend",R"({"name":"bob"})");c.loop.pump();
    const auto body=ticketAsks(c).back();
    CHECK(str(body,"direct")=="bob" && str(body,"queue")=="casual" && !body.get("visibility") && !body.get("public"));
  }
  // Rooms by code with the account: its own ticket, the same code shown, and the way back by the long id alone.
  for (bool create:{true,false}) for (bool waits:{false,true}) {
    Copy c(true);
    const std::string alias=create?"KFQB":"YKFB";
    const std::string echo=std::string(create?R"(,"create_room":true)":"")+R"(,"room_code":")"+alias+"\"";
    if (waits) c.site.ticketReplies.push_back({202,R"({"mode":"unranked","code":"waiting","room":"abc123")"+echo+"}"});
    c.site.ticketReplies.push_back(accountTicket(1,echo));c.site.ticketReplies.push_back(accountTicket(2,""));
    c.match->find(create?"create_room":"room",create?R"({"account":"auto","guest":true,"room_code":"KFQB"})":R"({"account":"auto","guest":true,"room":"ykfb"})");
    c.loop.pump();
    const auto visible=[&] { return str(c.status(),"room_code"); };
    const auto welcomed=[&] { return c.status().flag("room_welcomed")==true; };
    const auto admitted=R"({"t":"welcome","me":"seat","host":"seat","room":{"code":"abc123","queue":"private"},"players":[{"id":"seat"}]})";
    if (waits) {
      CHECK(c.phase()=="waiting" && visible()==(create?"":alias) && !welcomed() && c.site.wires.empty());
      c.pass(5000);
    }
    if (create) {
      auto wire=c.site.wires.at(0);
      for (int frame=0;frame<4;frame++) { c.pass(16);CHECK(!welcomed() && !c.status().get("room_code")); }
      CHECK(c.match->sameRoom("room",R"({"room":"KFQB"})"));
      for (auto bad:{
        R"({"t":"welcome","me":"seat","host":"seat","room":{"code":"wrong1","queue":"private"},"players":[{"id":"seat"}]})",
        R"({"t":"welcome","me":"seat","host":"seat","room":{"code":"abc123","queue":"casual"},"players":[{"id":"seat"}]})",
        R"({"t":"welcome","me":"seat","host":"other","room":{"code":"abc123","queue":"private"},"players":[{"id":"seat"}]})",
        R"({"t":"welcome","me":"seat","host":"seat","room":{"code":"abc123","queue":"private"},"players":[]})",
        R"({"t":"welcome","me":"seat","host":"seat","room":{"code":"abc123","queue":"private"},"players":[{"id":"seat","away":true}]})"}) {
        wire->message(bad);c.loop.pump();CHECK(!welcomed() && visible().empty());
      }
      wire->message(admitted);c.loop.pump();CHECK(welcomed() && visible()==alias);
    }
    CHECK(c.phase()=="room" && str(c.status(),"room")=="abc123" && str(c.status(),"room_code")==alias);
    CHECK(ticketAsks(c).size()==(waits?2u:1u) && c.site.wires.size()==1 && c.site.posts()==0);
    for (const auto& body:ticketAsks(c)) {
      CHECK(str(body,"queue")=="private" && str(body,"visibility")=="invite" && body.flag("public")==false);
      CHECK(create?body.flag("create_room")==true && str(body,"room_code")=="KFQB" && !body.get("room"):
                   str(body,"room")=="YKFB" && !body.get("create_room") && !body.get("room_code"));
    }
    if (create) {
      c.site.wires[0]->message(R"({"t":"room-code","room_code":"KFQB","create_room":true,"code_shared":true})");c.loop.pump();
      CHECK(c.status().flag("code_shared")==true);
    }
    drop(c);c.pass(1);
    const auto back=ticketAsks(c).back();
    CHECK(str(back,"room")=="abc123" && !back.get("create_room") && !back.get("room_code") && str(back,"queue")=="private");
    if (create) {
      CHECK(!welcomed() && visible().empty());
      c.site.wires.front()->message(admitted);c.loop.pump();CHECK(!welcomed() && visible().empty());
      c.site.wires.back()->message(admitted);c.loop.pump();CHECK(welcomed());
    }
    CHECK(visible()==alias);
    // The next game: a new search for the long id, still private and without an invite's proof.
    c.match->cancel();c.loop.pump();
    CHECK(!welcomed() && visible().empty());
    const auto asks=ticketAsks(c).size();
    c.site.ticketReplies={accountTicket(3,"")};
    c.match->find("room",R"({"account":"auto","guest":true,"room":"abc123"})");c.loop.pump();
    CHECK(c.phase()=="room" && ticketAsks(c).size()==asks+1);
    const auto next=ticketAsks(c).back();
    CHECK(str(next,"room")=="abc123" && str(next,"queue")=="private" && next.flag("public")==false && !next.get("room_code"));
    CHECK(!welcomed() && visible().empty());
    c.site.wires.back()->message(admitted);c.loop.pump();
    CHECK(welcomed()==create && visible()==(create?alias:""));
    c.quiet();
  }
  for (const auto& extra:std::vector<std::string>{"",R"(,"room_code":"ZZZZ","create_room":true)",R"(,"room_code":"KFQB")"}) {
    Copy c(true);c.site.ticketReplies={accountTicket(1,extra)};
    c.match->find("create_room",R"({"account":"auto","guest":true,"room_code":"KFQB"})");c.pass(30000);
    CHECK(c.failed() && str(c.status(),"code")=="unsupported" && c.site.wires.empty() && ticketAsks(c).size()==1);
  }
  for (const auto* code:{"no_room","room_full","room_mode","code_conflict"}) {
    Copy c(true);c.site.ticketReplies={{409,Object().str("code",code).str("error","No.").text()}};
    c.match->find("room",R"({"account":"auto","guest":true,"room":"YKFB"})");c.pass(30000);
    CHECK(c.failed() && str(c.status(),"code")==code && ticketAsks(c).size()==1 && c.site.posts()==0);
  }
  {
    Copy c;c.site.queueReplies.push_back({202,R"({"room_code":"YKFB","room":"abc123","code":"waiting"})"});
    c.match->find("room",R"({"account":"auto","guest":true,"room":"YKFB"})");c.loop.pump();
    CHECK(c.phase()=="waiting" && c.match->guest() && c.site.posts()==1 && ticketAsks(c).empty());
  }
  {
    Copy c(true);c.match->find("room",R"({"account":"auto","guest":true,"room":"KF1B"})");c.pass(1);
    CHECK(c.failed() && str(c.status(),"code")=="bad_options" && ticketAsks(c).empty());
  }
  // The requests by themselves, as a game's own code can send them to the library's host.
  for (const std::string fields:{R"("direct":"NAME#123","opponent_game":"other-game","connect_code":"ME#1")",
                                 R"("create_room":true,"room_code":"KFQB","public":true)",R"("room":"YKFB")"}) {
    Copy c(true);
    c.site.ticketReplies={{202,fields[1]=='d'?accountWaiting.body:R"({"code":"waiting","room":"abc123","room_code":"KFQB"})"}};
    c.host->line(R"(yg {"type":"hello","id":6,"game":"game","version":"v1","engine":"native","connects":1})");c.loop.pump();
    c.host->line("yg {\"type\":\"mpTicket\",\"id\":7,\"mode\":\"unranked\",\"players\":2,\"ranked\":false,"
                 "\"lobby\":{\"version\":1,\"compatibility\":\"omc-0:toy\"},"+fields+"}");
    c.loop.pump();
    const auto asks=ticketAsks(c);CHECK(asks.size()==1);
    const auto& body=asks[0];const auto sent=value("{"+fields+"}");
    CHECK(str(body,"queue")=="private" && str(body,"visibility")=="invite" && body.flag("public")==false && !body.get("connect_code"));
    for (const auto* key:{"direct","opponent_game","room_code","room"}) CHECK(str(body,key)==str(sent,key));
    CHECK(body.flag("create_room")==sent.flag("create_room"));
  }
  // An older site can answer an ordinary ticket. Never play on it.
  for (const auto& reply:std::vector<HttpReply>{accountTicket(1,""),accountTicket(1,R"(,"direct":true)"),
      {202,R"({"code":"waiting"})"}}) {
    Copy c(true);c.site.ticketReplies={reply};start(c,automatic);c.pass(30000);
    CHECK(c.failed() && str(c.status(),"code")=="unsupported" && c.site.wires.empty() && ticketAsks(c).size()==1);
  }
  // A short failure keeps the search.
  {
    Copy c(true);c.site.ticketReplies={accountWaiting,{0,""},{429,R"({"code":"rate","retry_after":8})"},{404,R"({"code":"no_room"})"},accountTicket(1)};
    start(c,automatic);c.pass(5000);CHECK(c.phase()=="waiting");c.pass(5000);CHECK(c.phase()=="waiting" && ticketAsks(c).size()==3);
    c.pass(7999);CHECK(ticketAsks(c).size()==3);c.pass(1);CHECK(ticketAsks(c).size()==4 && c.phase()=="waiting");
    c.pass(1756);CHECK(c.phase()=="room" && str(ticketAsks(c).back(),"direct")=="NAME#123");
  }
  // The room says that the other seat never came: the same search again, by code.
  {
    Copy c(true);c.site.ticketReplies={accountTicket(1),accountTicket(2)};
    start(c,automatic);CHECK(c.phase()=="room");
    auto w=c.site.wires.at(0);
    w->message(R"({"t":"search-error","code":"direct_retry"})");w->on.close(4409,"direct_retry",false);c.loop.pump();
    CHECK(c.phase()=="waiting" && !c.status().get("room"));
    c.pass(1756);CHECK(c.phase()=="room" && ticketAsks(c).size()==2);
    const auto body=ticketAsks(c).back();
    CHECK(str(body,"direct")=="NAME#123" && !body.get("connect_code") && !body.get("room") && str(body,"queue")=="private");
    CHECK(!body.get("omc_seed") && c.site.posts()==0);
  }
  // Through the YouGame app, which hands on the site's own answer.
  {
    Copy c;c.attached=true;start(c,automatic);
    CHECK(c.appAsked.size()==1 && str(c.appAsked[0],"type")=="hello");
    c.answer(c.appAsked[0],Answer::good(R"({"signedIn":true,"netBroker":{"mode":"yougame"},"player":{"id":"p","name":"Sky"}})"));c.loop.pump();
    const auto last=[&]{for(auto i=c.appAsked.rbegin();i!=c.appAsked.rend();++i)if(str(*i,"type")=="mpTicket")return *i;CHECK(false);return V{};};
    const auto count=[&]{int n=0;for(const auto& a:c.appAsked)if(str(a,"type")=="mpTicket")++n;return n;};
    CHECK(count()==1 && str(last(),"direct")=="NAME#123" && !last().get("connect_code") && str(last(),"visibility")=="invite");
    c.answer(last(),Answer::good(R"({"mode":"unranked","direct_code":true,"code":"waiting"})"));c.loop.pump();
    CHECK(c.phase()=="waiting" && str(c.status(),"identity")=="app");
    c.pass(5000);CHECK(count()==2);
    c.answer(last(),Answer::good(accountTicket(1).body));c.loop.pump();
    CHECK(c.phase()=="room" && str(c.status(),"room")=="abc123" && str(c.appAsked.back(),"type")!="mpFriendRoom");
    bool opened=false;for(const auto& a:c.appAsked){CHECK(str(a,"type")!="mpFriendRoom" && !a.get("omc_seed"));opened|=str(a,"type")=="netOpen";}
    CHECK(opened && c.site.requests.empty());
  }
  // Check the label on each frame. A second copy joins on the first visible code.
  // Try both orders of the two final roster updates and one combined pump.
  for (int round=0;round<40;++round) {
    Clock clock;Copy a(true,nullptr,&clock),b(false,nullptr,&clock);
    a.site.ticketReplies={accountTicket(1,R"(,"room_code":"KFQB","create_room":true)")};
    a.match->find("create_room",R"({"account":"auto","guest":true,"room_code":"KFQB"})");clock.pump();
    auto aw=a.site.wires.at(0);
    for (int frame=0;frame<4;++frame) {
      a.pass(16);CHECK(!a.status().get("room_code") && a.status().flag("room_welcomed")==false);
    }
    const auto welcome=[](const char* self,const char* roster) {
      return Object().str("t","welcome").str("me",self).str("host","alice")
        .raw("room",R"({"code":"abc123","queue":"private"})").raw("players",roster).text();
    };
    aw->message(welcome("alice",R"([{"id":"alice"}])"));clock.pump();
    const auto status=a.status();
    CHECK(status.flag("room_welcomed")==true && status.str("room_code")=="KFQB");
    auto reply=roomReply(roomSocket(1));reply.body.pop_back();reply.body+=R"(,"room_code":"KFQB"})";
    b.site.queueReplies.push_back(reply);
    b.join(Object().flag("guest",true).str("room",str(status,"room_code")).text());
    CHECK(b.status().str("room_code")=="KFQB" && str(b.status(),"room")==str(status,"room"));
    auto bw=b.site.wires.at(0);
    const auto pass=[](std::shared_ptr<Wire> from,std::shared_ptr<Wire> to,const char* name) {
      from->forward=[w=std::weak_ptr<Wire>(to),name](const std::string& s){
        const auto v=value(s);auto x=w.lock();
        if (x && str(v,"t")=="msg") x->message(Object().str("t","msg").str("from",name).raw("d",dump(*v.get("d"))).text());
      };
    };
    pass(aw,bw,"alice");pass(bw,aw,"bob");
    const char* players="[{\"id\":\"alice\"},{\"id\":\"bob\"}]";
    if (round<30) bw->message(welcome("bob",players));
    if (round>=20) clock.pump();
    aw->message(welcome("alice",players));
    if (round>=30) {clock.pump();bw->message(welcome("bob",players));}
    for (int i=0;i<3;++i) {clock.pump();a.match->tick();b.match->tick();}
    clock.pump();
    CHECK(a.phase()=="matched" && b.phase()=="matched");
    const auto replacing=a.match->resetSnapshot(true);
    CHECK(!a.status().get("room_code") && a.status().flag("room_welcomed")==false);
    a.match->leave(true,replacing);
  }
  // An opponent on today's guest search, as older versions send it. Both seats talk as before and play.
  {
    Clock clock;Copy a(true,nullptr,&clock),b(false,nullptr,&clock);
    a.site.ticketReplies={accountTicket(1)};
    auto reply=roomReply(roomSocket(1));reply.body.pop_back();reply.body+=",\"direct_code\":true}";b.site.queueReplies.push_back(reply);
    start(a,automatic);start(b,R"({"guest":true,"direct":"ME#1","connect_code":"NAME#123"})");
    CHECK(a.site.wires.size()==1 && b.site.wires.size()==1);
    auto aw=a.site.wires[0],bw=b.site.wires[0];
    const auto pass=[](std::shared_ptr<Wire> from,std::shared_ptr<Wire> to,const char* name) {
      from->forward=[w=std::weak_ptr<Wire>(to),name](const std::string& s){
        const auto v=value(s);auto x=w.lock();
        if (x && str(v,"t")=="msg") x->message(Object().str("t","msg").str("from",name).raw("d",dump(*v.get("d"))).text());
      };
    };
    pass(aw,bw,"alice");pass(bw,aw,"bob");
    const char* players="[{\"id\":\"alice\"},{\"id\":\"bob\"}]";
    bw->message(Object().str("t","welcome").str("me","bob").str("host","alice").raw("players",players).text());
    aw->message(Object().str("t","welcome").str("me","alice").str("host","alice").raw("players",players).text());
    for (int i=0;i<3;++i) {clock.pump();a.match->tick();b.match->tick();}
    clock.pump();
    CHECK(a.phase()=="matched" && b.phase()=="matched");
    const auto line=[](Copy& c,const std::string& name) {
      MatchLinkCalls link;std::string phase,text,bytes;
      CHECK(c.match->next(phase,text,&link,bytes,8192)==2);
      const auto at=("\n"+bytes).find("\n"+name+"=");CHECK(at!=std::string::npos);
      auto out=bytes.substr(at+name.size()+1);out.resize(out.find('\n'));link.done(link.ctx);return out;
    };
    // The matched status keeps the same broker identity as the waiting search.
    CHECK(str(a.status(),"identity")=="library" && str(b.status(),"identity")=="guest");
    CHECK(line(a,"OMC_MODE")=="private");
    CHECK(line(b,"OMC_MODE")=="private");
  }
  std::puts("guest: Direct with an account, sign-in, waiting, refusals and an older opponent ok");
}
void checkRoomRequests(const Copy& c) {
  std::set<std::string> nonces;
  std::string key,player;
  CHECK(!c.askedType("signIn") && !c.askedType("mpTicket") && c.site.connects==0);
  for (int i=0;i<c.site.posts();++i) {
    const auto& r=c.site.post(i);
    CHECK(r.method=="POST" && r.bearer.empty());
    const auto session=checkSigned(r.headers,r.url,r.body);
    const auto b=value(r.body);
    CHECK(str(b,"room")=="abc123" && str(b,"game")=="game" && str(b,"name")=="Blue");
    const auto& pool=*b.get("pool");
    CHECK(str(pool,"profile")=="toy@0" && unb64(str(pool,"fingerprint"))==std::string(32,'\xff'));
    const auto& id=b.get("identities")->array.at(0);
    const auto& seat=id.get("seats")->array.at(0);
    if (!i) { key=session; player=unb64(str(seat,"player")); }
    CHECK(key==session && unb64(str(id,"session"))==key && player==unb64(str(seat,"player")));
    CHECK(verifies(unb64(str(seat,"delegation")),player,omcDelegationBytes("toy@0",key,0,num(seat,"notAfter"))));
    CHECK(nonces.insert(header(r.headers,"omc-nonce")).second);
  }
  for (const auto& w:c.site.wires) {
    CHECK(w->url.rfind(roomPath,0)==0 && checkSigned(w->headers,w->url,"")==key);
    CHECK(nonces.insert(header(w->headers,"omc-nonce")).second);
  }
  c.quiet();
}
void roomPlay() {
  Copy c;
  c.site.queueReplies.push_back({401,R"({"code":"clock","time":1800000123})"});
  c.site.upgradeRefusals.emplace_back(401,R"({"code":"clock","time":1800000456})");
  c.join();
  CHECK(c.site.posts()==2 && c.site.wires.size()==2 && c.site.signedConnects==2);
  CHECK(header(c.site.post(1).headers,"omc-time")=="1800000123");
  auto w=c.site.wires.back();
  CHECK(w->url==roomSocket(2) && header(w->headers,"omc-time")=="1800000456");
  CHECK(c.phase()=="room" && c.status().flag("queued")==false && str(c.status(),"identity")=="guest");
  w->message(R"({"t":"welcome","me":"g-seat","players":[{"id":"g-seat"}]})");
  c.pass(10);
  CHECK(c.phase()=="room" && !c.askedType("directOpen"));
  w->message(R"({"t":"join","host":"owner-id","players":[{"id":"g-seat"},{"id":"owner-id","name":"HostLabel"}]})");
  c.pass(10);
  CHECK(c.askedType("directOpen"));
  drop(c); c.pass(1);
  CHECK(c.phase()=="room" && c.site.posts()==3);
  w=c.site.wires.back();
  w->message(welcome); c.pass(10);
  bool want=false,linkUp=false;
  for (const auto& s:w->sent) {
    const auto f=value(s);
    if (const auto* d=f.get("d")) {
      if (str(*d,"k")=="want") want=true;
      if (str(*d,"k")=="link" && str(*d,"v")=="yes") linkUp=true;
    }
  }
  CHECK(want && linkUp);
  w->message(Object().str("t","msg").str("from","owner-id")
    .raw("d",Object().str("k","code").str("v",matchJoinCode(std::string(10,'x'))).text()).text());
  w->message(R"({"t":"msg","from":"owner-id","d":{"k":"link","v":"yes"}})");
  c.pass(10);
  MatchLinkCalls link; std::string phase,text,bytes;
  CHECK(c.match->next(phase,text,&link,bytes,8192)==2 && phase=="matched");
  CHECK(str(c.status(),"opponent")=="HostLabel" && c.status().flag("queued")==false && str(c.status(),"identity")=="guest");
  CHECK(str(c.status(),"account")=="guest");
  CHECK(bytes.find("OMC_MACHINE=1\n")!=std::string::npos && bytes.find("OMC_TICKET_ID=abc123\n")!=std::string::npos);
  CHECK(bytes.find("OMC_MODE=private\n")!=std::string::npos);
  CHECK(bytes.find("OMC_SECRET="+hexOf(std::string(10,'x'))+"\n")!=std::string::npos);
  CHECK(bytes.find("OMC_IDENTITY=")!=std::string::npos && bytes.find("OMC_PLAYER_NAME=Blue\n")!=std::string::npos);
  drop(c); c.pass(10);
  CHECK(c.phase()=="matched" && c.site.posts()==4 && c.site.wires.back()->url==roomSocket(4));
  w=c.site.wires.back(); w->message(welcome); c.pass(21000);
  CHECK(c.phase()=="matched" && c.site.posts()==4);
  link.send(link.ctx,"x",1);
  c.match->receipt("guest-result"); c.loop.pump();
  CHECK(c.site.uploads==1 && w->open);
  checkRoomRequests(c);
  link.done(link.ctx); c.pass(10);
  CHECK(c.phase()=="idle" && !w->open);
  c.match->receipt("guest-result"); c.loop.pump();
  CHECK(c.site.uploads==2 && c.phase()=="idle"); // the driver's writer finished after done()
  c.join(); CHECK(c.phase()=="room" && c.site.posts()==5);
  c.match->receipt("guest-result"); c.loop.pump();
  CHECK(c.site.uploads==3 && c.phase()=="room" && c.site.wires.back()->open);
  c.match->over(); c.loop.pump();
  CHECK(c.phase()=="idle" && !c.site.wires.back()->open);
  c.quiet();
  std::puts("guest room: signed join, handshake, reconnect, receipt and leave ok");
}
// The host's side of a private match, up to the game taking its link and ticket.
void finishHandshake(Copy& c) {
  auto w=c.site.wires.back();
  w->message(welcome);
  c.pass(10);
  w->message(Object().str("t","msg").str("from","owner-id")
    .raw("d",Object().str("k","code").str("v",matchJoinCode(std::string(10,'x'))).text()).text());
  w->message(R"({"t":"msg","from":"owner-id","d":{"k":"link","v":"yes"}})");
  c.pass(10);
}
void playRoom(Copy& c,MatchLinkCalls& link) {
  finishHandshake(c);
  std::string phase,text,bytes;
  CHECK(c.match->next(phase,text,&link,bytes,8192)==2 && phase=="matched");
}
// Reset on the caller, then allow A's callback to finish before Loop receives B's posted Find.
void lateDirectReplies() {
  const std::string a=R"({"guest":true,"direct":"NAME#123","connect_code":"ME#1"})";
  const std::string b=R"({"guest":true,"direct":"NEXT#42","connect_code":"ME#1"})";
  const auto admit=[](Copy& c,int n) {
    auto reply=roomReply(roomSocket(n));
    reply.body.pop_back();reply.body+=",\"direct_code\":true}";
    c.site.queueReplies.push_back(reply);
  };
  const auto empty=[](Copy& c) {
    const auto status=c.status();
    CHECK(str(status,"phase")=="idle" && str(status,"text").empty());
    CHECK(!status.get("error") && !status.get("code") && !status.get("opponent") && !status.get("room"));
    MatchLinkCalls link{};char buf[4096];
    CHECK(c.match->link(&link)==0 && c.match->take(buf,sizeof buf)==0);
    std::string phase,text,bytes;
    const auto event=c.match->next(phase,text,&link,bytes,sizeof buf);
    CHECK((event==0 || event==1) && phase=="idle" && text.empty() && bytes.empty() && !link.ctx);
  };
  for (const bool cancelOnly:{false,true}) {
    Copy c;admit(c,1);
    MatchTest::posted(*c.match,c.match->resetSnapshot(true),"direct",a);c.loop.pump();
    CHECK(c.phase()=="room" && c.site.wires.size()==1);
    // The receipt scan is the final platform call in start(), after the ticket is ready.
    MatchTest::enableReceiptScan(*c.match);
    uint64_t cancelled=0,next=0;
    c.site.beforePublish=[&] {
      CHECK(!cancelled && MatchTest::ready(*c.match));
      cancelled=c.match->resetSnapshot();
      if (!cancelOnly) next=c.match->resetSnapshot(true);
    };
    finishHandshake(c);
    c.site.beforePublish={};
    CHECK(cancelled!=0);
    empty(c);
    c.match->leave(true,cancelled);c.loop.pump();
    empty(c);
    if (cancelOnly) continue;
    admit(c,2);
    MatchTest::posted(*c.match,next,"direct",b);c.loop.pump();
    CHECK(c.phase()=="room" && c.site.posts()==2 && c.site.wires.size()==2);
    CHECK(str(value(c.site.post(1).body),"direct")==str(value(b),"direct"));
    MatchLinkCalls link{};playRoom(c,link);link.done(link.ctx);
  }
  // Reset also retires a ready result, even between the split link and ticket calls.
  for (const bool tookLink:{false,true}) {
    Copy c;admit(c,1);
    c.match->find("direct",a);c.loop.pump();
    CHECK(c.phase()=="room" && c.site.wires.size()==1);
    finishHandshake(c);
    CHECK(c.phase()=="matched");
    MatchLinkCalls link{};
    if (tookLink) CHECK(c.match->link(&link)==1);
    const auto next=c.match->resetSnapshot(true);
    empty(c);
    if (tookLink) link.done(link.ctx);
    c.site.queueReplies.push_back({202,R"({"direct_code":true,"code":"waiting"})"});
    MatchTest::posted(*c.match,next,"direct",b);c.loop.pump();
    CHECK(c.phase()=="waiting" && c.site.posts()==2);
  }
  // The old app answer still has a live callback until the posted work runs.
  for (const bool refusal:{false,true}) {
    Copy c;c.attached=true;
    c.match->find("direct",R"({"account":"auto","guest":true,"direct":"NAME#123"})");
    c.loop.pump();
    CHECK(c.appAsked.size()==1 && str(c.appAsked.back(),"type")=="hello");
    const auto hello=c.appAsked.back();
    c.answer(hello,Answer::good(R"({"signedIn":true,"netBroker":{"mode":"yougame"},"player":{"id":"p","name":"Sky"}})"));
    c.loop.pump();
    const auto ticket=std::find_if(c.appAsked.rbegin(),c.appAsked.rend(),
      [](const V& request){return str(request,"type")=="mpTicket";});
    CHECK(ticket!=c.appAsked.rend());
    const auto old=*ticket;
    const auto superseded=c.match->resetSnapshot(true);
    const auto next=c.match->resetSnapshot(true);
    c.answer(old,refusal?Answer::bad("choose_opponent_game","Which game?"):Answer::good(accountWaiting.body));
    c.loop.pump();empty(c);
    MatchTest::posted(*c.match,superseded,"direct",a);c.loop.pump();empty(c);
    c.attached=false;
    c.site.queueReplies.push_back({202,R"({"direct_code":true,"code":"waiting"})"});
    MatchTest::posted(*c.match,next,"direct",b);c.loop.pump();
    CHECK(c.phase()=="waiting" && c.site.posts()==1);
    CHECK(str(value(c.site.post(0).body),"direct")==str(value(b),"direct"));
    c.answer(old,Answer::bad("choose_opponent_game","Which game?"));c.loop.pump();
    CHECK(c.phase()=="waiting" && !c.status().get("error"));
  }
  // A failure that reached the game before Cancel retains its reason until Find.
  Copy c;
  c.site.queueReplies.push_back({409,R"({"code":"choose_opponent_game","error":"Which game?"})"});
  c.match->find("direct",a);c.loop.pump();
  CHECK(c.failed());
  const auto cancelled=c.match->resetSnapshot();
  c.match->leave(true,cancelled);
  CHECK(str(c.status(),"code")=="choose_opponent_game");
  c.match->resetSnapshot(true);empty(c);
}
void closeRoom(Copy& c,int code,const std::string& why) {
  auto w=c.site.wires.back();
  w->open=false; w->on.close(code,why,false); c.loop.pump();
}
// A driver that releases its link and joins the same code again at once, with no pump between, as the public find() does.
void roomRematch() {
  for (int order=0;order<3;++order) {
    Copy c;
    MatchLinkCalls link;
    c.join(); playRoom(c,link);
    const auto first=c.site.wires.back();
    const int posts=c.site.posts();
    if (order!=1) { c.match->receipt("guest-result"); c.loop.pump(); }
    link.done(link.ctx);
    const auto again=c.match->resetSnapshot(true);
    if (order==2) c.match->tick(); // the loop can tick between the caller's reset and its posted Find
    MatchTest::posted(*c.match,again,"room",R"({"guest":true,"room":"ABC123","player_name":" Blue "})");
    c.loop.pump();
    CHECK(c.phase()=="room" && c.site.posts()==posts+1 && !first->open);
    CHECK(c.site.wires.back()!=first && c.site.wires.back()->open);
    playRoom(c,link); // the second match gets its own link and ticket
    // While that match is running, a repeated Join of its code changes nothing.
    const auto second=c.site.wires.back();
    c.join(R"({"guest":true,"room":"abc123","player_name":"Blue"})");
    CHECK(c.site.posts()==posts+1 && second->open && c.phase()=="matched");
    link.done(link.ctx); c.pass(10);
    CHECK(c.phase()=="idle" && !second->open);
    c.quiet();
  }
  std::puts("guest room: immediate rematch by the same code ok");
}
// The room ends for this seat: no rejoin. Before the match the game hears why; during one the direct link plays on.
void roomEnds() {
  const std::vector<std::tuple<int,std::string,std::string>> ends{
    {4000,"replaced","replaced"},{4001,"kicked","removed"},{4003,"locked","locked"},{4012,"host left","room_closed"},{4013,"closed","room_closed"}};
  for (const auto& [code,why,says]:ends) for (bool frame:{false,true}) {
    if (frame && code<4012) continue;
    const auto end=[&,code=code,why=why](Copy& c) {
      if (frame) c.site.wires.back()->message(Object().str("t","roomClosed").str("reason",code==4012?"host_left":"host_closed").text());
      if (c.site.wires.back()->open) closeRoom(c,code,why);
    };
    { Copy c; c.join(); end(c); c.pass(30000);
      CHECK(c.site.posts()==1 && c.failed() && str(c.status(),"code")==says && !str(c.status(),"error").empty()); }
    if (code==4001) continue; // a kick ends the match too
    Copy c; MatchLinkCalls link; c.join(); playRoom(c,link);
    end(c); c.pass(30000);
    CHECK(c.site.posts()==1 && c.phase()=="matched");
    link.done(link.ctx); c.pass(10);
    CHECK(c.phase()=="idle" && !c.failed());
  }
  { // Refused for good after a drop in a match: the same.
    Copy c; MatchLinkCalls link; c.join(); playRoom(c,link);
    c.site.queueReplies.push_back({404,R"({"code":"no_room","error":"No room."})"});
    drop(c); c.pass(1); c.pass(30000);
    CHECK(c.site.posts()==2 && c.phase()=="matched");
    link.done(link.ctx); c.pass(10); CHECK(c.phase()=="idle");
  }
  for (const char* body:{R"({"code":"rate","error":"Too many requests."})",R"({"error":"Too many requests."})"}) {
    // The request limit during a match: its 60 s wait would lose the seat, so the reconnect goes on.
    Copy c; MatchLinkCalls link; c.join(); playRoom(c,link);
    c.site.queueReplies.push_back({429,body,60}); c.site.queueReplies.push_back({429,body,60});
    drop(c); c.pass(1); CHECK(c.site.posts()==2 && c.phase()=="matched");
    c.pass(250); c.pass(500);
    CHECK(c.site.posts()==4 && c.phase()=="matched" && c.site.wires.back()->open);
    link.done(link.ctx); c.pass(10); CHECK(c.phase()=="idle" && !c.failed());
  }
  { // Before a match it is the player's to hear, with the wait.
    Copy c; c.site.queueReplies.push_back({429,R"({"code":"rate","error":"Too many requests."})",60}); c.join(); c.pass(30000);
    CHECK(c.failed() && str(c.status(),"code")=="rate" && num(c.status(),"retry_after")==60 && c.site.posts()==1);
  }
  { // A room's own words come with a refusal's close.
    Copy c; c.join();
    c.site.wires.back()->message(R"({"t":"error","error":"Other build.","code":"build_mismatch"})");
    closeRoom(c,4003,"build_mismatch");
    CHECK(c.failed() && str(c.status(),"error")=="Other build." && str(c.status(),"code")=="build_mismatch");
  }
  std::puts("guest room: a room that ended is never rejoined ok");
}
// A second press of Join keeps the running match whole (the public find() asks sameRoom first).
void roomRepeat() {
  const std::string target=R"({"guest":true,"room":"ABC123","player_name":"Blue"})";
  Copy c; CHECK(!c.match->sameRoom("room",target));
  MatchLinkCalls link; c.join(target);
  CHECK(c.match->sameRoom("room",target) && !c.match->sameRoom("room",R"({"room":"abc124"})") && !c.match->sameRoom("queue",target));
  playRoom(c,link);
  CHECK(c.match->sameRoom("room",target));
  const auto w=c.site.wires.back();
  link.done(link.ctx);
  CHECK(!c.match->sameRoom("room",target)); // released: a new Join is a rematch
  c.pass(10); CHECK(c.phase()=="idle" && !w->open);
  c.join(target); CHECK(c.match->sameRoom("room",target));
  c.match->resetSnapshot(); CHECK(!c.match->sameRoom("room",target)); // a Cancel is on its way
  c.match->cancel(); c.loop.pump(); CHECK(!c.match->sameRoom("room",target));
  // Any letter can be typed as a capital.
  Copy z; auto socket=roomSocket(1,"xyz789"); socket.replace(socket.find("abc123"),6,"xyz789");
  z.site.queueReplies.push_back(roomReply(socket,"xyz789"));
  z.join(R"({"guest":true,"room":"XYZ789"})");
  CHECK(z.phase()=="room" && z.site.posts()==1 && str(value(z.site.post(0).body),"room")=="xyz789");
  std::puts("guest room: repeated Join and typed codes ok");
}
// After a match the host can be out for a moment, on the way back to the same code.
void roomHostReturns() {
  const HttpReply gone{404,R"({"code":"no_room","error":"No room."})"};
  const auto played=[&](Copy& c,int code) {
    MatchLinkCalls link; c.join(); playRoom(c,link);
    if (code) closeRoom(c,code,"");
    link.done(link.ctx); c.pass(10); CHECK(c.phase()=="idle" && c.site.posts()==1);
  };
  for (int code:{0,4012}) {
    Copy c; played(c,code);
    for (int i=0;i<3;++i) c.site.queueReplies.push_back(gone);
    c.join(); CHECK(c.phase()=="room" && c.site.posts()==2);
    c.pass(499); CHECK(c.site.posts()==2); c.pass(1); CHECK(c.site.posts()==3);
    c.pass(1000); CHECK(c.site.posts()==4); c.pass(1500);
    CHECK(c.site.posts()==5 && c.phase()=="room" && c.site.wires.back()->open);
  }
  {
    Copy c; played(c,0);
    for (int i=0;i<5;++i) c.site.queueReplies.push_back(gone);
    c.join(); for (int ms:{500,1000,1500,2000}) c.pass(ms);
    CHECK(c.site.posts()==6 && c.failed() && str(c.status(),"code")=="no_room");
    c.site.queueReplies.push_back(gone); c.join(); c.pass(30000); CHECK(c.site.posts()==7 && c.failed()); // once per match
  }
  { Copy c; played(c,4013); c.site.queueReplies.push_back(gone); c.join(); c.pass(30000); CHECK(c.site.posts()==2 && c.failed()); }
  { Copy c; played(c,0); c.pass(61000); c.site.queueReplies.push_back(gone); c.join(); c.pass(30000); CHECK(c.site.posts()==2 && c.failed()); }
  { Copy c; played(c,0); c.site.queueReplies.push_back(gone); c.join(R"({"guest":true,"room":"other99"})"); c.pass(30000); CHECK(c.site.posts()==2 && c.failed()); }
  std::puts("guest room: waits briefly for a returning host ok");
}
void roomRetry() {
  {
    Copy c;
    c.site.upgradeRefusals.emplace_back(401,R"({"error":"Bad or expired ticket"})");
    c.site.upgradeRefusals.emplace_back(401,"Bad or expired ticket");
    c.join(); c.pass(1); CHECK(c.site.posts()==2);
    c.pass(249); CHECK(c.site.posts()==2);
    c.pass(1); CHECK(c.site.posts()==3 && c.phase()=="room");
    c.site.wires.back()->message(welcome); c.pass(21000);
    CHECK(c.phase()=="room" && c.site.posts()==3);
    checkRoomRequests(c);
    drop(c); c.pass(20000);
    CHECK(c.failed() && str(c.status(),"code")=="unreachable");
  }
  for (bool upgrade:{false,true}) {
    Copy c;
    const std::string busy=R"({"code":"busy","error":"Restarting.","retry_after":4})";
    if (upgrade) c.site.upgradeRefusals.emplace_back(503,busy);
    else c.site.queueReplies.push_back({503,busy});
    c.join(); c.pass(3999);
    CHECK(c.site.posts()==1 && c.phase()=="room" && !c.status().get("error"));
    c.pass(1);
    CHECK(c.site.posts()==2 && c.site.wires.back()->open && c.phase()=="room");
    checkRoomRequests(c);
  }
  {
    Copy c;
    for (int i=0;i<6;++i) c.site.queueReplies.push_back({503,R"({"code":"busy","error":"Restarting."})"});
    c.join();
    for (int i=0;i<5;++i) { CHECK(c.phase()=="room" && c.site.posts()==i+1); c.pass(3000); }
    c.pass(10000);
    CHECK(c.site.posts()==6 && c.failed() && str(c.status(),"code")=="busy" && str(c.status(),"error")=="Restarting.");
    checkRoomRequests(c);
  }
  {
    Copy c;
    c.site.queueReplies.push_back({503,R"({"code":"busy","error":"Restarting."})",60});
    c.join(); c.pass(60000);
    CHECK(c.failed() && num(c.status(),"retry_after")==60 && c.site.posts()==1);
  }
  for (bool upgrade:{false,true}) {
    Copy c; c.join(); drop(c);
    const std::string removed=R"({"code":"removed","error":"Removed by host."})";
    if (upgrade) c.site.upgradeRefusals.emplace_back(403,removed);
    else c.site.queueReplies.push_back({403,removed});
    c.pass(1); c.pass(30000);
    CHECK(c.site.posts()==2 && c.failed() && str(c.status(),"code")=="removed" && str(c.status(),"error")=="Removed by host.");
  }
  {
    Copy c; c.join();
    c.site.wires.back()->message(R"({"t":"kicked","by":"HostLabel"})"); c.pass(30000);
    CHECK(c.site.posts()==1 && str(c.status(),"code")=="removed");
    c.quiet();
  }
  std::puts("guest room: expiry, grace, restart and removal ok");
}
void roomRefusals() {
  for (const auto& [status,code]:std::vector<std::pair<int,std::string>>{
      {404,"no_room"},{409,"build_mismatch"},{409,"room_full"},{403,"account_required"},{403,"removed"},
      {400,"bad_request"},{400,"party_unsupported"},{400,"bad_local_players"},{401,"clock"},{401,"unsigned"},
      {401,"bad_signature"},{401,"bad_delegation"},{401,"delegation_expired"},{401,"replay"},{404,"no_game"},
      {404,"no_pool"},{403,"multiplayer_off"},{409,"pool_ambiguous"},{429,"rate"},{503,"matchmaking_paused"},{429,"busy"}}) {
    Copy c; const auto words="Site says "+code;
    c.site.queueReplies.push_back({status,Object().str("code",code).str("error",words).num("retry_after",5).text()});
    c.join(); c.pass(30000);
    CHECK(c.failed() && str(c.status(),"error")==words && str(c.status(),"code")==code && num(c.status(),"retry_after")==5);
    CHECK(c.site.posts()==1 && c.site.wires.empty());
    checkRoomRequests(c);
  }
  for (const auto& code:{"","abcde","too-long-code","abc/12","abcdefghijklm"}) {
    Copy c; c.join(Object().str("room",code).flag("guest",true).text());
    CHECK(c.failed() && str(c.status(),"code")=="bad_options" && !c.site.posts() && !c.askedType("signIn"));
  }
  Copy old;
  for (const auto& [answer,code]:std::vector<std::pair<HttpReply,std::string>>{
      {{200,Object().str("socket",old.site.socket).text()},"unsupported"},
      {{200,Object().str("socket",roomSocket(1)).text()},"unsupported"},
      {roomReply(old.site.socket),"unsupported"},
      {roomReply(roomSocket(1),"xyz789"),"badAnswer"},
      {roomReply(roomSocket(1,"xyz789")),"badAnswer"},
      {roomReply("wss://rooms-staging.yougame.co/room/xyz789?ticket="+roomSocket(1).substr(roomPath.size())),"badAnswer"},
      {roomReply("wss://rooms.yougame.co/room/abc123?ticket="+roomSocket(1).substr(roomPath.size())),"badAnswer"},
      {roomReply(roomPath+guestTicket()),"badAnswer"},
      {roomReply(roomSocket(1)+"&accept=1"),"badAnswer"}}) {
    Copy c; c.site.queueReplies.push_back(answer); c.join(); c.pass(30000);
    CHECK(c.failed() && str(c.status(),"code")==code && c.site.posts()==1 && c.site.wires.empty());
    if (code=="unsupported") CHECK(str(c.status(),"error")=="The room couldn't be opened. Try again later.");
    checkRoomRequests(c);
  }
  for (bool upgrade:{false,true}) {
    Copy c;
    const std::string clock=R"({"code":"clock","time":1800000123,"error":"Clock refused."})";
    for (int i=0;i<2;++i) {
      if (upgrade) c.site.upgradeRefusals.emplace_back(401,clock);
      else c.site.queueReplies.push_back({401,clock});
    }
    c.join(); c.pass(30000);
    CHECK(c.failed() && str(c.status(),"code")=="clock" && c.site.posts()==(upgrade?1:2));
    CHECK(c.site.signedConnects==(upgrade?2:0));
  }
  std::puts("guest room: refusals and mismatched sockets ok");
}
void roomAccounts() {
  for (bool attached:{false,true}) for (bool saved:{false,true}) for (bool automatic:{false,true}) {
    Copy c(saved); c.attached=attached;
    c.join(Object().str("room","abc123").flag("guest",true).str("player_name","Blue").str("account",automatic?"auto":"").text());
    if (attached && automatic) {
      CHECK(c.appAsked.size()==1 && str(c.appAsked.front(),"type")=="hello");
      c.answer(c.appAsked.front(),Answer::good(R"({"signedIn":false})")); c.loop.pump();
    }
    CHECK(c.appAsked.size()==size_t(attached && automatic) && !c.askedType("signIn"));
    CHECK(c.phase()=="room" && c.site.wires.size()==1);
    if (automatic && saved) {
      CHECK(c.site.posts()==0 && c.askedType("mpTicket") && str(c.status(),"identity")=="library");
      CHECK(str(c.status(),"account")=="name-of-alice");
      CHECK(!c.site.wires.front()->withHeaders);
    } else {
      CHECK(c.site.posts()==1 && str(c.status(),"identity")=="guest" && str(c.status(),"account")=="guest");
      checkRoomRequests(c);
    }
  }
  {
    Copy c; c.attached=true; c.join(R"({"room":"abc123","account":"auto","guest":true})");
    c.answer(c.appAsked.front(),Answer::good(R"({"signedIn":true,"netBroker":{"mode":"yougame"}})"));
    CHECK(c.appAsked.size()==2 && str(c.appAsked.back(),"type")=="mpFriendRoom" && !c.appAsked.back().get("omc_seed"));
    c.answer(c.appAsked.back(),Answer::good(R"({"room":"abc123","ticket":"app-room"})"));
    CHECK(!c.status().get("account")); // an older app names none: unknown, not a guest
    CHECK(str(c.status(),"identity")=="app" && !c.site.posts() && str(c.appAsked.back(),"type")=="netOpen");
  }
  {
    Copy c; c.attached=true;
    MatchConfig cfg; cfg.slug="game"; cfg.guest=true; cfg.fingerprint=std::string(64,'f');
    c.match->configure(cfg);
    c.match->line(R"(yg {"push":{"type":"join","room":"abc123","guest":true}})",Match::Broker::App);
    CHECK(!c.match->guest() && c.appAsked.size()==1 && !c.site.posts());
  }
  std::puts("guest room: explicit guest, automatic account and app invitation ok");
}
// Another copy of the game holds the sign-in store. A store nobody could read is never a signed-out player.
void storeBusy() {
  // After an unread store becomes available, this copy has a live session.
  // A subsequent writer must not hold up its next search or turn it into a guest.
  for (bool room:{false,true}) {
    Copy c(true);
    const char* automatic=R"({"account":"auto","guest":true})";
    c.site.locked=true; c.find(automatic);
    c.pass(8000);
    CHECK(c.failed() && str(c.status(),"code")=="busy");
    c.site.locked=false; c.find(automatic);
    CHECK(c.status().flag("queued")==true && str(c.status(),"identity")=="library");
    c.match->cancel(); c.loop.pump();
    c.site.locked=true;
    if (room) c.join(R"({"account":"auto","guest":true,"room":"abc123"})");
    else c.find(automatic);
    CHECK(c.site.wires.size()==2 && str(c.status(),"identity")=="library");
    CHECK(c.phase()==(room?"room":"queue") && !c.match->guest() && !c.site.posts());
    c.match->cancel(); c.loop.pump();
    // An expired session still needs a locked refresh.
    c.pass(3600000); c.find(automatic); c.pass(8000);
    CHECK(c.failed() && str(c.status(),"code")=="busy" && !c.site.posts());
  }
  enum { Held, Freed, Empty };
  for (bool room:{false,true}) for (bool attached:{false,true}) for (int store:{Held,Freed,Empty}) {
    Copy c(store!=Empty); c.attached=attached; c.site.locked=store!=Empty;
    const std::string target=R"({"account":"auto","guest":true,"room":"abc123"})";
    if (room) c.join(target); else c.find(R"({"account":"auto","guest":true})");
    if (attached) { c.answer(c.appAsked.front(),Answer::good(R"({"signedIn":false})")); c.loop.pump(); }
    if (store!=Empty) {
      for (int i=0;i<79;++i) c.pass(100);
      CHECK(!c.failed() && !c.site.posts() && !c.askedType("mpTicket") && !c.askedType("omcQueue"));
      c.site.locked=store==Held;
      for (int i=0;i<5;++i) c.pass(100);
    }
    CHECK(!c.askedType("signIn")); // and openBrowser would stop this test
    if (store==Held) {
      CHECK(c.failed() && str(c.status(),"code")=="busy");
      CHECK(str(c.status(),"error")=="YouGame is busy. Try again in a moment.");
      c.pass(20000);
      CHECK(c.site.posts()==0 && !c.askedType("omcQueue") && !c.askedType("mpTicket") && !c.match->guest());
      // The next try, with the store free again, plays as the account.
      c.site.locked=false; c.attached=false;
      if (room) c.join(target); else c.find(R"({"account":"auto","guest":true})");
    }
    if (store==Empty) CHECK(c.match->guest() && c.site.posts()==1 && str(c.status(),"identity")=="guest");
    else CHECK(c.askedType("mpTicket") && c.site.posts()==0 && str(c.status(),"identity")=="library");
  }
  {
    // Without the guest option the answer is the same: busy, not "signed out".
    Copy c; c.site.locked=true; c.find(R"({"account":"auto"})");
    for (int i=0;i<82;++i) c.pass(100);
    CHECK(c.failed() && str(c.status(),"code")=="busy" && !c.askedType("signIn"));
  }
  {
    Copy c(true); c.site.unread=true;
    for (int i=0;i<=10;++i) {
      c.find(R"({"account":"auto","guest":true})");
      CHECK(c.failed() && str(c.status(),"code")=="busy" && !c.match->guest());
      CHECK(c.site.reads==1 && !c.site.posts());
      c.pass(5000);
    }
    c.site.unread=false; c.pass(5000);
    c.find(R"({"account":"auto","guest":true})");
    CHECK(!c.failed() && !c.match->guest() && c.askedType("mpTicket"));
  }
  // A store the computer doesn't open: an answer at once, no guest and no second look until the next search.
  const auto unread="Couldn't read your YouGame sign-in. Try again.";
  for (const std::string mode:{"queue","room","direct","create_room"}) for (bool attached:{false,true}) {
    Copy c(true); c.attached=attached; c.site.unread=true;
    const auto saved=c.site.secrets;
    const std::string target=mode=="direct"?R"({"account":"auto","guest":true,"direct":"NAME#123","connect_code":"ME#1"})":
      mode=="create_room"?R"({"account":"auto","guest":true,"room_code":"KFQB"})":mode=="room"?R"({"account":"auto","guest":true,"room":"YKFB"})":R"({"account":"auto","guest":true})";
    const auto search=[&]{
      c.match->find(mode,target); c.loop.pump(); c.match->tick(); c.loop.pump();
      if (c.attached) {
        // The first tick comes before the app replies, long after the clock's first 45 seconds.
        CHECK(mode!="direct" || c.phase()=="room");
        CHECK(c.appAsked.size()==1 && str(c.appAsked.front(),"type")=="hello");
        c.answer(c.appAsked.front(),Answer::good(R"({"signedIn":false})")); c.loop.pump();
      }
    };
    search();
    CHECK(c.failed() && str(c.status(),"code")=="busy" && str(c.status(),"error")==unread);
    const auto hellos=std::count_if(c.asked.begin(),c.asked.end(),[](const V& a){return str(a,"type")=="hello";});
    c.pass(20000);
    CHECK(std::count_if(c.asked.begin(),c.asked.end(),[](const V& a){return str(a,"type")=="hello";})==hellos);
    CHECK(c.site.posts()==0 && !c.askedType("omcQueue") && !c.askedType("mpTicket") && !c.askedType("signIn") && !c.match->guest());
    CHECK(c.site.secrets==saved);
    if (mode=="direct") c.site.ticketReplies={accountWaiting,accountWaiting};
    if (mode=="room" || mode=="create_room") {
      const auto echo=mode=="room"?R"(,"room_code":"YKFB")":R"(,"room_code":"KFQB","create_room":true)";
      c.site.ticketReplies={accountTicket(1,echo),accountTicket(2,echo)};
    }
    c.site.unread=false; c.attached=false; c.pass(40000); search();
    CHECK(c.askedType("mpTicket") && c.site.posts()==0 && !c.match->guest());
    CHECK(!c.failed() && str(c.status(),"identity")=="library");
    // Closed again later: this copy still knows who plays.
    c.match->cancel(); c.loop.pump(); c.site.unread=true; c.pass(2100);
    const auto tickets=std::count_if(c.asked.begin(),c.asked.end(),[](const V& a){return str(a,"type")=="mpTicket";});
    search();
    CHECK(std::count_if(c.asked.begin(),c.asked.end(),[](const V& a){return str(a,"type")=="mpTicket";})==tickets+1);
    CHECK(c.site.posts()==0 && !c.match->guest() && !c.askedType("signIn"));
  }
  std::puts("guest: a busy or closed sign-in store is never a signed-out player ok");
}
void roomCancel() {
  for (const std::string step:{"hello","omcQueue","playerSeat","netOpen","directAttach","directOpen","busy","drop","waiting"}) {
    Copy c;
    const auto local=c.match->localSend;
    std::string deferred;
    c.match->localSend=[&](const std::string& line) {
      if (str(value(line.substr(line.find('{'))),"type")==step) { deferred=line; return true; }
      return local(line);
    };
    if (step=="busy") c.site.queueReplies.push_back({503,R"({"code":"busy","error":"Busy."})"});
    c.join();
    if (step=="drop") drop(c);
    else if (step=="directAttach" || step=="directOpen") { c.site.wires.back()->message(welcome); c.pass(1); }
    if (step!="busy" && step!="drop" && step!="waiting") CHECK(!deferred.empty());
    c.match->cancel();
    c.match->localSend=local;
    if (!deferred.empty()) local(deferred);
    c.pass(30000);
    CHECK(c.phase()=="idle" && !c.failed() && !c.status().flag("queued").value_or(true));
    CHECK(c.site.posts()<=1 && !c.askedType("signIn"));
    for (const auto& w:c.site.wires) CHECK(!w->open);
    if (step=="directOpen") CHECK(c.askedType("directClose"));
  }
  Copy c; c.site.holdOpen=true; c.find();
  const auto request=c.match->resetSnapshot(true);
  c.site.wires.front()->on.open(); c.loop.pump();
  CHECK(c.status().flag("queued")==false);
  MatchConfig cfg; cfg.slug="game"; cfg.fingerprint=std::string(64,'f');
  const std::string target=R"({"room":"abc123","guest":true})";
  c.match->find("room",target,MatchConfig::read(target,cfg),request);
  c.loop.pump();
  CHECK(c.phase()=="room" && c.status().flag("queued")==false);
  std::puts("guest room: cancel and superseded queue socket ok");
}
// The host alone: the queue socket opens only as a queue search (accept=1).
void hostOnly() {
  Clock loop;Site site(loop);std::vector<V> said;
  Host host(loop,site,true,[&](const std::string& t){said.push_back(value(t.substr(t.find('{'))));});
  host.wallClock=[]{return int64_t(1800000000);};
  host.agentTest=true;  // an agent's test copy: the route seats nothing on production
  const auto ask=[&](int id,const std::string& type,const std::string& fields){host.line("yg {\"id\":"+std::to_string(id)+",\"type\":\""+type+"\""+fields+"}\n");loop.pump();
    for(const auto& v:said)if(num(v,"re")==id)return v;CHECK(false);return V{};};
  const std::string seed=hexOf(std::string(32,'\x07'));
  CHECK(ask(9,"hello",",\"game\":\"game\",\"version\":\"v1\",\"engine\":\"native\",\"connects\":1").flag("ok")==true);
  const auto a1=ask(1,"omcQueue",",\"profile\":\"toy@0\",\"omc_fingerprint\":\""+std::string(64,'f')+"\"");CHECK(str(a1,"code")=="badRequest" && str(a1,"error").find("session key")!=std::string::npos);  // no key
  const auto a2=ask(2,"omcQueue",",\"profile\":\"toy@0\",\"omc_seed\":\""+seed+"\"");CHECK(str(a2,"error").find("omc_fingerprint")!=std::string::npos);
  CHECK(site.posts()==0);
  const auto a=ask(3,"omcQueue",",\"profile\":\"toy@0\",\"omc_fingerprint\":\""+std::string(64,'f')+"\",\"omc_seed\":\""+seed+"\",\"own_mm\":\"Bad!\"");
  CHECK(a.flag("ok")==true && site.posts()==1 && value(site.post(0).body).get("own_mm")==nullptr && value(site.post(0).body).flag("omc_agent_test")==true);
  const auto* r=a.get("result");CHECK(r);
  const auto ticket=str(*r,"ticket");CHECK(ticket==guestTicket() && r->get("socket")==nullptr && a.get("socket")==nullptr);
  CHECK(unb64(header(site.post(0).headers,"omc-session"))==OmcSession(std::string(32,'\x07')).publicKey());
  CHECK(ask(4,"netOpen",",\"ticket\":\""+ticket+"\"").flag("ok")==false && site.wires.empty());
  CHECK(ask(5,"netOpen",",\"ticket\":\""+ticket+"\",\"accept\":1").flag("ok")==true && site.wires.size()==1 && site.wires[0]->url==site.socket);
  // One socket per private seat: a second one would replace the first.
  const auto room=ask(20,"omcQueue",",\"room\":\"abc123\",\"profile\":\"toy@0\",\"omc_fingerprint\":\""+std::string(64,'f')+"\",\"omc_seed\":\""+seed+"\"");
  CHECK(room.flag("ok")==true);
  const auto seat=",\"ticket\":\""+str(*room.get("result"),"ticket")+"\"";
  const auto wires=site.wires.size();
  CHECK(ask(21,"netOpen",seat).flag("ok")==true && site.wires.size()==wires+1);
  const auto again=ask(22,"netOpen",seat); CHECK(again.flag("ok")!=true && str(again,"code")=="already_open" && site.wires.size()==wires+1);
  host.end();loop.pump();
  std::puts("guest: host omcQueue and accept-only socket ok");
}
}  // namespace
int main() {
  ranked();
  expiredSearch();
  pairIds();
  pairedQueue();
  guestLobby();
  guestCodes();
  accountDirect();
  lateDirectReplies();
  roomPlay();
  roomRematch();
  roomEnds();
  roomRepeat();
  roomHostReturns();roomRetry();roomRefusals();roomAccounts();storeBusy();roomCancel();
  guestLaunch();queueSilence();queueStatus();vectors();couchGuest();couchClock();flow();queueClock();nameAndWait();refusals();badSockets();socketClock();optIn();rejoin();hostOnly();
  std::puts("guest: all ok");
}
