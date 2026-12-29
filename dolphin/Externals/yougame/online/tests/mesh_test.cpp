// D0 fixtures use only public synthetic keys (OMC1.md section 10).
#include "host_fixture.hpp"
#include "match.hpp"
#include "omc/omc1.h"
#include "omc_sign.hpp"
#include <array>
#include <cassert>
#include <deque>
#include <fstream>
#include <iostream>

using namespace ygonline;
namespace {
using V=json::Value;
V parse(const std::string& s) { auto v=json::parseLoose(s); assert(v); return *v; }
std::string str(const V& v,const char* key) { return v.str(key).value_or(""); }
int num(const V& v,const char* key) { return int(v.integer(key,0,999999).value_or(-1)); }
std::string bytes(const void* p,size_t n) {return std::string(static_cast<const char*>(p),n);}
std::string decode(const std::string& s) {
  std::string out;
  for(size_t i=0;i<s.size();i+=2) out+=char(std::stoi(s.substr(i,2),nullptr,16));
  return out;
}
std::vector<std::string> fields(const std::string& list,int key) {
  std::vector<std::string> out;
  for (size_t i=0;i<list.size();) {
    int k=list.at(i++); size_t n=0;
    for (int j=0;j<4;j++) n=(n<<8)|uint8_t(list.at(i++));
    if (k==key) out.push_back(list.substr(i,n));
    i+=n;
  }
  return out;
}
struct Trace {
  std::string name,ticket,receipt,roster,policy,mode,profile;
  std::vector<std::string> hellos;
  int n,m;
  explicit Trace(std::string stem):name(stem) {
    std::ifstream file("tests/omc1/"+name+".txt");
    std::string k,h;
    while (file>>k>>h) {
      if(k=="TICKET") ticket=decode(h);
      if(k=="HELLO") hellos.push_back(decode(h));
      if(k=="COMPLETE") receipt=decode(h);
    }
    assert(!ticket.empty() && !receipt.empty());
    roster=fields(ticket,7).at(0); policy=fields(ticket,8).at(0);
    const auto game=fields(ticket,4).at(0);
    profile=game.substr(32,game.find('\0',32)-32);
    mode=game.substr(33+profile.size());
    n=roster[0]; m=roster[1];
    assert(int(hellos.size())==n*(n-1));
  }
  int owner(int i) const { return roster[3+n+4*i]; }
  int port(int i) const { return roster[2+n+4*i]; }
  char& team(int i) { return roster[5+n+4*i]; }
};
std::string peer(int i) {return "machine-"+std::to_string(9-i);}
struct Channel:MatchChannel {
  std::deque<std::pair<uint16_t,std::string>> packets;
  std::function<void(int,std::string)> deliver;
  State state(uint16_t) const override {return Up;}
  void send(uint16_t id,const void* p,size_t n) override {deliver(id-1,bytes(p,n));}
  size_t read(uint16_t,uint8_t*,uint32_t) override {assert(false);return 0;}
  size_t readAny(uint16_t& id,uint8_t* p) override {
    if (packets.empty()) return 0;
    auto f=packets.front(); packets.pop_front(); id=f.first;
    std::memcpy(p,f.second.data(),f.second.size()); return f.second.size();
  }
};
struct Machine:Site {
  int id,conn=0,seats=0,asked=0,opens=0,tickets=0;
  std::shared_ptr<Channel> channel=std::make_shared<Channel>();
  std::unique_ptr<Match> match;
  omc_config_v4 config{};
  omc_callbacks_v4 cb{};
  std::string received;
  std::vector<V> controls;
  int closes=0, didntStart=0, leaves=0, votes=0;
  void done() { cb.done(cb.ctx); cb={}; }
  std::string random(size_t n) override {return std::string(n,char((n==16?60:40)+id));}
  void push(const std::string& message) {
    auto p=Object().str("type","net").num("conn",conn).str("event","message").str("data",message);
    match->line("yg "+Object().raw("push",p.text()).text());
  }
  V status() const {char buf[2048];assert(match->status(buf,sizeof buf)>0);return parse(buf);}
  std::string phase() const {return str(status(),"phase");}
  void refuseStart(int revision,const char* reason) {
    assert(!match->roomCommand("start",revision,0,nullptr));
    assert(status().str("room_error")==reason && phase()=="room" && !closes);
  }
  ~Machine() {if(cb.done)cb.done(cb.ctx);}
};
struct Group {
  Trace t;
  Clock loop;
  Machine a[4];
  std::string players="[",peers="[";
  std::string pool="omc-1:fixture";
  bool room, closeRejected=false, rejectedClosed=false;
  bool hexOffer=false, beforeWelcome=false, loseVote=false;
  int revision=1;
  enum Equiv { Same, Ticket, Go, Invalid } equiv;
  std::string tags, group;
  std::string teamCase;
  explicit Group(const std::string& name,Equiv eq=Same,bool persistent=false,bool ffa=false,std::string scenario={}):t(name=="hosted" || name=="random"?"4x1":name),room(t.policy[2]),equiv(eq),teamCase(std::move(scenario)) {
    if (teamCase=="fast") loop.skew=43200000;
    if (teamCase=="slow") loop.skew=-90000000;
    if (name=="random") {
      room=false;pool="omc-1:pplus-2v2";t.mode="2v2";t.profile="examplegame@0";t.policy={0,0,0,0};
    }
    if (name=="hosted") {
      room=true;
      t.mode="2v2"; t.profile="brawl-pplus@0"; t.policy={0,0,1,0};
      if(persistent) {
        pool=ffa?"omc-1:pplus-ffa":"omc-1:pplus-2v2";
        t.mode=ffa?"ffa":"2v2"; t.profile="examplegame@0";
      }
    }
    const std::string other(64,'0'), first=matchHex(omcSha256(t.mode));
    tags=other+","+first;
    group=Object().str("group",eq==Invalid?first:other).raw("tags","["+json::quote(other)+","+json::quote(first)+"]").text();
    for(int i=0;i<t.n;i++) {
      if(i) peers+=',',players+=',';
      peers+=json::quote(peer(i));
      int j=t.n-1-i;
      players+=Object().str("id",peer(j)).num("peerId",j).text();
      auto& x=a[i];x.id=i;
      for(int p=0;p<t.m;p++) if(t.owner(p)==i) x.seats++;
      x.channel->deliver=[this,i](int j,std::string s){a[j].channel->packets.emplace_back(i+1,s);};
      MatchConfig c;c.slug="game";c.profile=t.profile;c.fingerprint=i && eq!=Same?other:first;
      c.issuerName="pool.example"; c.issuerKey=OmcSession(std::string(32,90)).publicKey();
      c.maxMinor=i==1?2:3;
      if(name=="hosted") c.engineRelease="0.9.69";
      c.modes.push_back({t.mode,t.n==t.m?pool:"fixture",t.m,t.m,t.n==t.m?1:2});
      c.seats=x.seats;
      x.match=std::make_unique<Match>(loop,x,c,[this,i](const std::string& line){
        auto req=parse(line.substr(3));loop.post([this,i,req]{answer(i,req);});return true;
      },[&x](const V&){return x.channel;});
      auto options=Object().str("mode",t.mode).flag("ranked",t.policy[1]!=0);
      if(persistent) options.flag("room_lobby",true).flag("guest",i==0);
      if(room) options.str("room","abcdef");
      if (teamCase=="paired" || teamCase=="wrong-pair") {
        char key[65];assert(x.match->pairKey(key));
        options.raw("pair",Object().str("id",std::string(32,'a')).str("partner",std::string(64,'b')).text());
        const auto find=x.match->resetSnapshot(true,true);
        x.match->find("queue",options.text(),MatchConfig::read(options.text(),c),find);
      } else x.match->find(room?"room":"queue",options.text());
    }
    peers+="]";players+="]";pump();
  }
  void pump() {
    for(int turn=0;turn<30;turn++) {
      loop.turn();
      for(int i=0;i<t.n;i++) a[i].match->tick();
    }
  }
  void answer(int i,const V& req) {
    auto& x=a[i];
    const auto type=str(req,"type");
    Object out;bool ok=true;
    if(type=="hello") {
      out.flag("app",true).raw("netBroker",R"({"mode":"yougame","direct":{}})");
      if (!room && pool=="omc-1:pplus-2v2") {
        if (teamCase=="ranked") out.num("omcNativeRanked",1);
        else if (teamCase=="boolean") out.flag("omcNativeTeams",true);
        else if (teamCase!="missing") out.num("omcNativeTeams",1);
      }
    }
    if(type=="playerSeat") {
      const auto index=num(req,"seat");assert(x.asked++==index);
      int p=0,seen=0;
      while(p<t.m && (t.owner(p)!=i || seen++!=index)) p++;
      assert(p<t.m);
      OmcSession player(std::string(32,char(10+t.port(p))));
      auto sig=player.sign(omcDelegationBytes(t.profile,decode(str(req,"session")),index,1800003600));
      out.str("player",matchHex(player.publicKey())).str("delegation",matchHex(sig)).num("notAfter",1800003600)
         .str("voucher",matchHex("voucher"+std::to_string(t.port(p))));
    }
    if(type=="mpTicket" || type=="mpFriendRoom" || type=="omcQueue") {
      ++x.tickets;
      assert(num(req,"local_players")==x.seats && x.asked==x.seats);
      const auto& lobby=*req.get("lobby");
      assert(str(lobby,"compatibility")==(t.n==t.m?pool:"OMC1:fixture"));
      assert(num(lobby,"minPlayers")==t.m && num(lobby,"maxLocalPlayers")== (t.n==t.m?1:2));
      if(!room && pool=="omc-1:pplus-2v2") {
        assert(num(req,"omc_link")==1 && req.flag("ranked")==false && num(req,"players")==4);
        assert(type=="mpTicket" && str(req,"queue")=="casual" && !req.get("room"));
        for (const char* key:{"omc_seats","omc_major","omc_minor","omc_seed","party","channel"}) assert(!req.get(key));
        const OmcSession session(std::string(32,char(40+i)));
        assert(req.str("omc_player")==matchHex(OmcSession(std::string(32,char(10+i))).publicKey()));
        assert(req.str("omc_session")==matchHex(session.publicKey()) && req.str("omc_fingerprint")==matchHex(omcSha256(t.mode)));
        if (teamCase=="paired" || teamCase=="wrong-pair") {
          const auto* pair=req.get("omc_pair");
          const std::string id(32,'a'),partner(64,'b');
          assert(pair && pair->str("id")==id && pair->str("partner")==partner);
          assert(pair->str("sig")==omcBase64(session.sign(omcPairBytes(id,partner))));
          out.str("pair",teamCase=="paired"?id:"wrong");
        } else assert(!req.get("omc_pair"));
        out.str("mode",teamCase=="mode"?"unranked":"2v2").str("queue",teamCase=="queue"?"private":"casual");
      } else {
        assert(num(req,"omc_major")==1 && int(req.get("omc_seats")->array.size())==x.seats);
        for(const auto& s:req.get("omc_seats")->array) assert(!s.get("voucher"));
      }
      if(room && (t.mode=="2v2" || pool=="omc-1:pplus-ffa")) {
        assert(type==(x.match->guest()?"omcQueue":"mpFriendRoom") && str(req,"queue")=="private" && str(req,"room")=="abcdef");
        if(type=="omcQueue")
          out.num("omc_skew",0).raw("omc_seats",dump(*req.get("omc_seats")));
        assert(str(req,"omc_player")==matchHex(OmcSession(std::string(32,char(10+i))).publicKey()));
        assert(str(req,"omc_session")==matchHex(OmcSession(std::string(32,char(40+i))).publicKey()));
        assert(str(req,"omc_fingerprint")==matchHex(omcSha256(t.mode)));
      }
      out.str("ticket",x.conn?"renewed"+std::to_string(x.conn):"fixture");
      if(room) out.str("room","abcdef");
      if(equiv==Ticket) out.raw("equiv",group);
    }
    if(type=="netOpen") {
      if (t.name.front()=='{' && x.conn && req.get("room"))
        assert(req.str("ticket")== (room?"renewed"+std::to_string(x.conn):"match-ticket") && req.str("room")=="abcdef");
      out.num("conn",++x.conn);
    }
    if(type=="directOpen") {
      x.opens++;
      int j=0;while(j<t.n && str(req,"peer")!=peer(j)) j++;
      assert(j<t.n && j!=i);
      if(i==0 && j==1) ok=false; // asymmetric failure: both must elect relay
      else out.num("link",j+1);
    }
    if(type=="matchReceipt") x.received=decode(str(req,"receipt"));
    if(type=="netClose") x.closes++;
    if(type=="netSend") {
      const auto f=parse(str(req,"data"));const auto k=str(f,"t");
      if (k=="leave") ++x.leaves;
      if (k=="omc1-offer" || k=="ready" || k=="begin" || f.str("type")=="matchReceipt" ||
          f.str("type")=="matchVoid") x.controls.push_back(f);
      if(str(f,"type")=="didnt-start") {
        assert(num(req,"conn")==1 && str(f,"proposal")==std::string(32,'a'));
        ++x.didntStart;
      }
      if(str(f,"type")=="accept") {
        const auto& identity=*f.get("identity");
        assert(int(identity.get("seats")->array.size())==x.seats);
        assert(str(f,"commit_digest")==matchHex(omcSha256(t.name)));
        assert(str(identity,"sig")==omcBase64(OmcSession(std::string(32,char(40+i))).sign("yougame accept1"+std::string(16,char(0xaa)))));
      }
      if(k=="msg" || k=="omc") {
        const auto to=str(f,"to");
        if(closeRejected && i==1 && to==peer(0) && str(*f.get("d"),"k")=="link") {
          // We answered yes to peer zero's no. Peer two still owes us an answer.
          assert(str(*f.get("d"),"v")=="yes" && x.phase()=="room");
          assert(x.match->line(R"(yg {"push":{"type":"direct","event":"close","link":1}})"));
          assert(x.phase()=="room");
          rejectedClosed=true;
        }
        if(to.empty()) assert(k=="msg" && str(*f.get("d"),"k")=="failed");
        if (k=="msg" && str(*f.get("d"),"k")=="link") ++x.votes;
        for(int j=0;j<t.n;j++) if(i!=j && (to.empty() || to==peer(j)) && !(loseVote && i==0 && j==1))
          a[j].push(Object().str("t",k).str("from",peer(i)).raw("d",dump(*f.get("d"))).text());
      }
    }
    auto reply=Object().raw("re",dump(*req.get("id"))).flag("ok",ok).raw("result",out.text());
    x.match->line("yg "+reply.text());
  }
  void start(bool mismatch=false,bool major=false,bool corrupt=false) {
    const std::string id(32,'a');
    const auto welcome=[&](int i){
      a[i].push(Object().str("t","welcome").str("me",peer(i)).str("host",peer(t.n-1))
                        .raw("room",R"({"omc":{"fps":600}})").raw("players",players).text());
    };
    if (room) for(int i=0;i<t.n;i++) welcome(i);
    for(int i=0;i<t.n;i++) {
      assert(a[i].conn==1);
      auto r=t.roster;
      if(mismatch && i==0) r.back()^=1; // valid R, but different from T
      auto o=Object().num("major",major?0:1).str("offer",!hexOffer && t.name.front()=='{'?t.name:matchHex(t.name)).str("roster",matchHex(r))
                     .str("policy",matchHex(t.policy)).raw("peers",peers);
      a[i].push(Object().str("type","proposal").str("id",id).raw("omc1",o.text()).text());
    }
    pump();
    if(major)return;
    for(int i=0;i<t.n;i++) {
      std::string pairs="[";
      for(int j=0;j<t.n;j++) if(j!=i) {
        if(pairs.size()>1)pairs+=',';
        auto secret=std::string(32,char(16*std::min(i,j)+std::max(i,j)));
        pairs+=Object().num("peer",j).str("secret",matchHex(secret)).text();
      }
      auto ticket=t.ticket;if(corrupt)ticket.back()^=1;
      auto o=Object().num("major",1).str("ticket",matchHex(ticket)).raw("pairs",pairs+"]");
      if (t.name.front()=='{') o.num("revision",revision).num("machine",i);
      auto go=Object().str("type","go").str("proposal",id).str("room","abcdef").num("slot",i).raw("omc1",o.text());
      if (t.name.front()=='{') go.str("matchId",str(parse(t.name),"matchId")).str("ticket","match-ticket");
      if(equiv==Go || equiv==Invalid) go.raw("equiv",group);
      a[i].push(go.text());
    }
    pump();
    if(mismatch || corrupt || beforeWelcome)return;
    for(int i=0;i<t.n;i++) {
      assert(a[i].conn==(room?1:2));
      if (!room) welcome(i);
    }
    pump();
  }
  void take(int game=1) {
    for(int i=0;i<t.n;i++) {
      auto& x=a[i];auto& c=x.config;
      assert(x.phase()=="matched" && x.opens==game*(t.n-1));
      unsigned char minor=255;
      assert(x.match->takeMesh(&c,&x.cb,&minor)==-1 && !x.cb.ctx);
      c.struct_size=sizeof c;c.roster.struct_size=sizeof c.roster;x.cb.struct_size=sizeof x.cb;
      assert(x.match->takeMesh(&c,&x.cb,&minor)==1 && minor==2);
      assert(x.match->takeMesh(&c,&x.cb,&minor)==0);
      assert(c.local_peer==i && c.roster.n_peers==t.n && c.roster.n_ports==t.m && int(c.n_pairs)==t.n-1);
      assert(bytes(c.ticket,c.ticket_len)==t.ticket && bytes(c.commit_digest,32)==omcSha256(t.name));
      assert(c.me->n_seats==x.seats && bytes(c.me->nonce,16)==std::string(16,char(60+i)));
      auto delegations=fields(t.receipt,3);
      for(int p=0;p<t.m;p++) {
        const auto& row=c.roster.ports[p];
        assert(row.peer_id==t.owner(p) && row.port==t.port(p));
        if(row.peer_id!=i) continue;
        const auto& s=c.me->seats[row.local_seat];
        assert(bytes(s.player,32)==fields(t.ticket,5)[p].substr(3));
        assert(delegations[p].size()==73 && delegations[p][0]==t.port(p));
        assert(bytes(s.delegation,64)==delegations[p].substr(9) && s.not_after==1800003600);
        assert(s.n_vouchers==1 && bytes(s.voucher[0],s.voucher_len[0])=="voucher"+std::to_string(row.port));
      }
    }
  }
  void exchange() {
    for(const auto& h:t.hellos) {
      auto& cb=a[int(h[24])].cb;
      cb.send(cb.ctx,h[25],h.data(),h.size());
    }
    pump();
    for(int i=0;i<t.n;i++) {
      auto& cb=a[i].cb;
      uint8_t from,path;char buf[1200];
      std::set<int> seen;
      while(auto len=cb.read(cb.ctx,&from,&path,buf,sizeof buf)) {
        assert(seen.insert(from).second && from!=i);
        assert(path==(i+from==1?OMC_PATH_RELAY:OMC_PATH_DIRECT));
        assert(std::find(t.hellos.begin(),t.hellos.end(),bytes(buf,len))!=t.hellos.end());
      }
      assert(int(seen.size())==t.n-1);
    }
    // The shared ring's connection ID must agree with header bytes 24 and 25.
    a[0].channel->packets.emplace_back(2,t.hellos.front());
    uint8_t from,path;char buf[1200];
    assert(!a[0].cb.read(a[0].cb.ctx,&from,&path,buf,sizeof buf));
  }
};

// Like the room server, bind the exact JSON (including its whitespace) to
// T, then sign a synthetic completed result under that T with all four seats.
std::string be(uint64_t v,int width) {
  std::string out;
  while(width) out+=char(v>>(8*--width));
  return out;
}
std::string field(int k,const std::string& v) {return char(k)+be(v.size(),4)+v;}
void textOffers() {
  const std::string id="00000000-0000-4000-8000-000000000001";
  const auto prepare=[&](Group& g,int revision) {
    g.revision=revision;
    g.t.name=R"({"pool":"omc-1:examplegame", "k":4, "revision":)"+std::to_string(revision)+
             R"(, "room":"abcdef", "matchId":")"+id+R"("})";
    auto& ticket=g.t.ticket;
    ticket.resize(ticket.size()-field(15,std::string(64,0)).size()-field(9,std::string(32,0)).size());
    ticket+=field(9,omcSha256(g.t.name));
    ticket+=field(15,OmcSession(std::string(32,90)).sign("omc1 ticket"+ticket));
  };
  for (bool voidFirst:{false,true}) {
    Group g("4x1");prepare(g,1);g.start();
    auto& x=g.a[0];
    assert(x.phase()=="matched");
    const auto cancelled=Object().str("type","cancelled").str("proposal",std::string(32,'a')).str("reason","didnt-start");
    const auto held="yg "+Object().raw("push",Object().str("type","net").num("conn",1)
        .str("event","message").str("data",cancelled.text()).text()).text();
    const auto verdict=Object().str("t","matchVoid").str("room","abcdef").num("rev",1).str("matchId",id).text();
    if (voidFirst) x.push(verdict);
    x.match->line(held);
    if (!voidFirst) x.push(verdict);
    g.pump();
    assert(x.phase()=="queue" && x.conn==2 && x.closes==1 && x.didntStart==int(voidFirst));
    x.config.struct_size=sizeof x.config;x.config.roster.struct_size=sizeof x.config.roster;x.cb.struct_size=sizeof x.cb;
    unsigned char minor=0;
    assert(x.match->takeMesh(&x.config,&x.cb,&minor)==0 && !x.cb.ctx);
    auto& taken=g.a[1];
    taken.config.struct_size=sizeof taken.config;taken.config.roster.struct_size=sizeof taken.config.roster;
    taken.cb.struct_size=sizeof taken.cb;
    assert(taken.match->takeMesh(&taken.config,&taken.cb,&minor)==1);
    taken.match->line(held);g.pump();
    assert(taken.phase()=="matched" && !taken.closes && !taken.didntStart);
  }
  for (bool lostAgain:{false,true}) {
    Group g("4x1");prepare(g,1);g.loseVote=true;g.start();
    auto& x=g.a[0];assert(x.phase()=="room" && x.votes==3);
    g.loop.at+=26000;
    g.loseVote=lostAgain;
    x.push(Object().str("t","back").raw("players",g.players).text());g.pump();
    assert(x.votes>3 && x.opens==3);
    g.loop.at+=1001;g.pump();
    if (lostAgain) assert(x.phase()=="queue" && x.didntStart==1);
    else assert(x.phase()=="matched");
  }
  for (bool hex:{false,true}) {
    Group g("4x1");
    g.hexOffer=hex;
    prepare(g,hex?7:1);
    g.start();g.take();
    auto receipt=g.t.receipt;
    const auto oldTicket=fields(receipt,4).at(0);
    receipt.replace(receipt.find(oldTicket),oldTicket.size(),g.t.ticket);
    for (auto& x:g.a) {
      x.push(Object().str("t","omc1-offer").num("revision",g.revision).str("offer",omcBase64(g.t.name)).text());
      x.match->receipt(g.t.receipt); // different ticket
      assert(!x.match->reportingRoom());
      if (x.id) x.match->receipt(receipt);
      x.done();
    }
    g.pump();
    for (auto& x:g.a) {
      assert(x.controls.size()==1 && x.phase()=="matched");
      const auto& r=x.controls[0];
      assert(str(r,"type")== (x.id?"matchReceipt":"matchVoid") && str(r,"matchId")==id &&
             str(r,"room")=="abcdef" && num(r,"rev")==g.revision);
      if (x.id) assert(str(r,"receipt")==omcBase64(receipt));
      else assert(str(r,"reason")=="drop");
      const auto verdict=[&](const char* type,const std::string& match,int rev,const char* room) {
        x.push(Object().str("t",type).str("status","confirmed").str("matchId",match).num("rev",rev).str("room",room).text());
      };
      verdict("match-result",id,g.revision+1,"abcdef");
      verdict("matchVoid",id,g.revision,"xxxxxx");
      verdict("match-result","other",g.revision,"abcdef");
      x.push(R"({"t":"leave","players":[]})");
      assert(x.phase()=="matched");
      if (x.id==3) continue;
      verdict(x.id?"match-result":"matchVoid",id,g.revision,"abcdef");
      assert(x.phase()=="idle");
      verdict("matchVoid",id,g.revision,"abcdef");
    }
    g.loop.at+=19999;g.pump();assert(g.a[3].phase()=="matched");
    g.loop.at++;g.pump();assert(g.a[3].phase()=="idle");
    for (auto& x:g.a) assert(x.controls.size()==1);
  }
  {
    Group g("4x1");prepare(g,1);g.hexOffer=true;g.start();g.take();
    auto receipt=g.t.receipt;
    const auto old=fields(receipt,4).at(0);
    receipt.replace(receipt.find(old),old.size(),g.t.ticket);
    auto& returning=g.a[0];auto& waiting=g.a[1];auto& offline=g.a[2];
    waiting.match->receipt(receipt);
    waiting.done();g.pump();
    for (auto* x:{&returning,&waiting,&offline,&g.a[3]})
      x->match->line(R"(yg {"push":{"type":"net","conn":2,"event":"close","code":1006}})");
    g.pump();
    offline.match->receipt(receipt);offline.done();g.pump();
    assert(offline.controls.empty() && waiting.controls.size()==1);
    for (auto* x:{&returning,&waiting,&offline}) {
      assert(x->conn==3 && x->phase()=="matched" && x->asked==1);
      x->push(Object().str("t","welcome").str("me",peer(x->id)).raw("players","[]")
              .raw("room",R"({"omc":{"fps":600}})").text());
    }
    g.pump();
    assert(returning.phase()=="matched" && returning.controls.empty());
    assert(offline.controls.size()==1 && waiting.controls.size()==2 &&
           dump(waiting.controls[0])==dump(waiting.controls[1]) && dump(offline.controls[0])==dump(waiting.controls[0]));
    const auto confirmed=Object().str("t","match-result").str("matchId",id).num("rev",1)
        .str("room","abcdef").str("status","confirmed").text();
    for (auto* x:{&waiting,&offline}) {
      x->push(confirmed);
      x->push(R"({"t":"leave","players":[]})");
      assert(x->phase()=="idle");
    }
    returning.match->line(R"(yg {"push":{"type":"direct","event":"close","link":3}})");
    g.pump();
    assert(returning.phase()=="matched" && returning.controls.at(0).str("reason")=="drop");
    returning.push(confirmed);g.pump();
    assert(returning.phase()=="idle" && returning.controls.size()==1);
    g.loop.at+=90000;g.pump();assert(g.a[3].phase()=="idle");
  }
  {
    Group g("random"); // signed-in casual request
    for(auto& x:g.a) assert(x.conn==1 && x.phase()=="queue");
    g.a[1].push(R"({"type":"notice","code":"unsupported_version","error":"Update your game to play this mode."})");
    assert(g.a[1].phase()=="idle");
    g.a[0].match->find("queue",R"({"mode":"2v2","channel":"test"})");g.pump();
    assert(g.a[0].phase()=="idle" && g.a[0].conn==1);
  }
  for (const std::string scenario:{"missing","ranked","boolean","mode","queue","paired","wrong-pair"}) {
    Group g("random",Group::Same,false,false,scenario);
    for (auto& x:g.a) {
      const bool unsupported=scenario=="missing" || scenario=="ranked" || scenario=="boolean";
      assert(x.asked==!unsupported && x.tickets==!unsupported && x.conn==(scenario=="paired"));
      if (unsupported) {
        assert(x.status().str("code")=="app_update_required" &&
               x.status().str("text")=="Update YouGame to play this mode." &&
               x.status().str("error")=="Update YouGame to play this mode.");
      }
      assert(x.phase()==(scenario=="paired"?"queue":"idle"));
    }
  }
  // Signed in, on a PC whose own clock is wrong: before the search, and once the match is signed.
  const auto clockOff=[](Machine& x){
    assert(x.phase()=="idle" && !x.opens && x.status().str("code")=="clock");
    assert(x.status().str("error")=="Check your computer's clock, then try again.");
  };
  for (const std::string scenario:{"fast","slow"}) {
    Group g("random",Group::Same,false,false,scenario);
    for (auto& x:g.a) { clockOff(x); assert(x.asked==1 && !x.tickets && !x.conn); }
  }
  {
    Group g("4x1");prepare(g,1);g.beforeWelcome=true;g.loop.skew=43200000;g.start();
    for (auto& x:g.a) clockOff(x);
  }
  {
    Group g("4x1");prepare(g,7);g.revision=1;g.beforeWelcome=true;g.start();
    for (auto& x:g.a) assert(x.phase()=="idle" && x.conn==1 && !x.opens);
  }
  {
    Group g("4x1");prepare(g,1);g.beforeWelcome=true;g.start();
    auto& x=g.a[0];
    x.push(Object().str("t","omc1-offer").num("revision",1).str("offer",omcBase64("other")).text());
    g.a[1].match->line(R"(yg {"push":{"type":"net","conn":2,"event":"close","code":1006}})");
    g.pump();
    assert(x.phase()=="queue" && x.didntStart==1 && str(x.controls.at(0),"reason")=="admission");
    assert(g.a[1].phase()=="queue" && g.a[1].didntStart==1);
    const auto cancelled=Object().str("type","cancelled").str("proposal",std::string(32,'a')).str("reason","didnt-start");
    x.match->line("yg "+Object().raw("push",Object().str("type","net").num("conn",1)
        .str("event","message").str("data",cancelled.text()).text()).text());
    g.loop.at+=60001;
    // Socket 1 returned to the queue. Only the other room times out.
    x.match->line(R"(yg {"push":{"type":"net","conn":1,"event":"message","data":"{\"t\":\"pong\"}"}})");
    g.pump();
    assert(x.phase()=="queue" && x.conn==2 && x.asked==1);
    assert(g.a[1].conn==3 && g.a[1].asked==1);
    assert(str(g.a[2].controls.at(0),"reason")=="timeout" && g.a[2].didntStart==1);
  }
  for (const auto& bad:{std::string("{broken}"),"{"+std::string(65536,' ')+"}"}) {
    Group invalid("4x1");
    auto o=Object().num("major",1).str("offer",bad).str("roster",matchHex(invalid.t.roster))
                   .str("policy",matchHex(invalid.t.policy)).raw("peers",invalid.peers);
    invalid.a[0].push(Object().str("type","proposal").str("id",std::string(32,'a')).raw("omc1",o.text()).text());
    invalid.pump();
    assert(invalid.a[0].phase()=="idle");
  }
}
struct HostedRoom:Group {
  std::string claim=std::string(32,'a'), matchId="00000000-0000-4000-8000-000000000001";
  const std::string compatibility=pool+":b0123456789abcdef:t:yg";
  const std::string fp=omcSha256(t.mode);
  OmcSession issuer{std::string(32,90)};
  std::string participants="[", offer, welcomeRoom, replay[4];
  enum Fault { Good, Revision, Bytes, Digest, Signature, Player, Session, Host, Machine, Pairs, MatchId, Deadline,
               Retired, Away, Expired, Denied, Unbalanced };
  static constexpr auto refusal=R"({"t":"command-error","action":"ready","code":"omc1_admission"})";
  int rev=7;
  explicit HostedRoom(std::array<int,4> layout={0,0,1,1},bool persistent=false,bool ffa=false):Group("hosted",Same,persistent,ffa) {
    prepare(layout);
  }
  void prepare(std::array<int,4> layout) {
    participants="[";
    std::string keys="[", rows="[", teams="[";
    for(int i=0;i<4;i++) {
      if(i) participants+=',',keys+=',',rows+=',',teams+=',';
      t.team(i)=t.mode=="ffa"?char(255):char(layout[i]);
      teams+=std::to_string(layout[i]);
      participants+=Object().str("id",peer(i)).str("connectionId",peer(i)).num("slot",i).num("localIndex",0)
                        .num("port",i).num("team",layout[i]).text();
      keys+=Object().str("player",peer(i)).str("playerKey",matchHex(player(i))).str("session",matchHex(session(i)))
                    .str("fingerprint",matchHex(fp)).text();
      rows+=Object().num("port",i).num("peer",i).num("seat",0).num("team",layout[i]).text();
    }
    participants+="]";
    teams+="]";
    const auto lobby=Object().num("version",1).num("minPlayers",4).num("maxLocalPlayers",1).str("compatibility",compatibility);
    welcomeRoom=Object().str("code","abcdef").str("mode",t.mode).num("size",4).str("queue","private")
                        .raw("lobby",lobby.text()).raw("omc",R"({"fps":450})").text();
    const auto d=Object().num("major",1).str("pool",pool).str("id",t.mode).str("profile","runtime")
        .str("omcProfile",t.profile).num("players",4).num("minPeers",4).num("maxPeers",4).num("teams",2)
        .raw("portTeams",teams).str("policy","void_all").num("queue",0).num("friends",1).num("replay",0);
    const auto hash=matchHex(omcSha256(t.roster));
    t.name=" "+Object().str("claim",claim).str("issuer","pool.example").num("deadline",1800001200)
        .str("code","abcdef").str("room","abcdef").str("matchId",matchId).num("revision",rev)
        .str("compatibility",compatibility).str("mode",t.mode).num("k",4).num("min",4).num("maxLocal",1)
        .raw("declaration",d.text()).raw("peers",keys+"]").raw("ids",peers).raw("rows",rows+"]")
        .str("rosterHash",hash).str("rosterDigest",hash).str("pool",pool)
        .raw("teams",teams).str("queue","private").text();
    if(t.profile=="examplegame@0") {
      // The sample offers retain the server's rows, declaration and roster
      // digests. Bind their identities and revision to this test run.
      std::ifstream file("tests/omc1/"+t.mode+"-room.json");
      assert(file);
      auto payload=parse(std::string(std::istreambuf_iterator<char>(file),{}));
      for(auto& [key,v]:payload.object) {
        if(key=="revision") v.number=rev;
        if(key=="claim") v.string=claim;
        if(key=="matchId") v.string=matchId;
        if(key=="peers") v=parse(keys+"]");
      }
      assert(payload.str("rosterDigest")==hash);
      t.name=dump(payload);
    }
    offer=omcBase64(t.name);
  }
  std::string player(int i) {return OmcSession(std::string(32,char(10+i))).publicKey();}
  std::string session(int i) {return OmcSession(std::string(32,char(40+i))).publicKey();}
  void sign(Fault fault) {
    auto ticket=field(1,"pool.example")+field(2,omcSha256(issuer.publicKey()).substr(0,8))+
        field(3,fields(t.ticket,3).at(0))+field(4,fp+t.profile+'\0'+t.mode);
    for(int i=0;i<4;i++)
      ticket+=field(5,std::string{char(i),0,t.team(i)}+player(fault==Player && i==3?4:i));
    ticket+=field(6,be(fault==Deadline?1800001201:1800001200,8))+field(7,t.roster)+field(8,t.policy)+
            field(9,omcSha256(fault==Digest?t.name.substr(1):t.name));
    t.ticket=ticket+field(15,issuer.sign("omc1 ticket"+ticket));
    if(fault==Signature) t.ticket.back()^=1;
    auto part=field(1,be(2,1))+field(2,t.profile)+field(3,t.mode)+field(4,t.roster)+field(5,t.policy)+
        field(6,omcSha256(t.ticket))+field(7,omcSha256(t.roster))+field(8,omcSha256("setup"))+
        field(9,be(1800000001,8))+field(10,be(0,8));
    std::string result=be(240,4)+std::string(48,0)+char(4),delegations;
    for(int i=0;i<4;i++) {
      part+=field(11,char(i)+session(i)+std::string(16,char(60+i))+fp);
      const int place=t.mode=="ffa"?std::array<int,4>{2,1,2,4}[i]:1+(t.team(i)!=t.team(0));
      result+=t.roster.substr(6+4*i,4)+char(place)+std::string(5,0);
      const auto sig=OmcSession(std::string(32,char(10+i))).sign(omcDelegationBytes(t.profile,session(i),0,1800003600));
      delegations+=field(3,char(i)+be(1800003600,8)+sig);
    }
    part+=field(12,be(0,1));
    t.receipt=field(1,part)+field(2,result)+delegations+field(4,t.ticket);
    for(int i=0;i<4;i++) t.receipt+=field(5,char(i)+OmcSession(std::string(32,char(40+i)))
        .sign("omc1 result"+omcSha256(part)+result));
  }
  Object snapshot(const char* kind,int host=0,int revision=-1) {
    return Object().str("t",kind).str("host",peer(host)).raw("players",players).raw("participants",participants).num("revision",revision<0?rev:revision);
  }
  void startHosted(Fault fault=Good) {
    a[0].push(Object().str("t","welcome").num("revision",4).str("me",peer(0)).str("host",peer(0))
                   .raw("room",welcomeRoom).raw("participants","[]").raw("players","[]").text());
    pump();
    assert(a[0].controls.empty());
    const int first=fault==Expired || fault==Away?6:7;
    a[0].push(snapshot("join",fault==Host,first).text());
    for(int i=1;i<4;i++) a[i].push(snapshot("welcome",fault==Host,first).str("me",peer(i)).raw("room",welcomeRoom).text());
    pump();
    if(fault==Host) return;
    if(first==6) {
      auto old=parse(t.name);
      const std::string oldClaim(32,'b');
      for(auto& [key,field]:old.object) {
        if(key=="claim") field.string=oldClaim;
        if(key=="revision") field.number=6;
      }
      for(auto& x:a) x.push(Object().str("t","omc1-offer").num("revision",6).str("claim",oldClaim)
                                    .str("offer",omcBase64(dump(old))).text());
      pump();
      for(auto& x:a) {
        assert(!x.controls.empty() && x.controls.back().str("t")=="ready" && x.controls.back().str("claim")==oldClaim);
        x.controls.clear();
      }
      if(fault==Away) {
        auto present=players;
        players.insert(2,"\"away\":true,");
        for(int i=0;i<3;i++) a[i].push(snapshot("lobby").raw("ready","[]").text());
        pump();
        for(int i=0;i<3;i++) assert(a[i].phase()=="room" && !a[i].closes && a[i].controls.empty());
        players=present;
        for(auto& x:a) x.push(snapshot("back").text());
      } else {
        // Rooms resets the lobby first, then refuses the old vote without a revision field.
        for(auto& x:a) {
          x.push(snapshot("lobby").raw("ready","[]").text());
          x.push(refusal);
        }
      }
      pump();
      for(auto& x:a) assert(x.phase()=="room" && !x.closes);
    }
    play(fault);
  }
  void play(Fault fault=Good) {
    if(t.profile=="examplegame@0") {
      // Every game waits for a host decision, even with all four seats filled.
      for(auto& x:a) assert(x.controls.empty());
      a[1].refuseStart(rev,"host_only");
      a[0].refuseStart(rev-1,"stale_revision");
      assert(a[0].match->roomCommand("start",rev,0,nullptr));
      a[0].refuseStart(rev,"starting");
      pump();
      assert(a[0].controls.size()==1 && a[0].controls.front().object.size()==2);
    }
    assert(a[0].controls.size()==1 && a[0].controls.front().str("t")=="omc1-offer" &&
           num(a[0].controls.front(),"revision")==rev);
    if(fault==Session) {
      t.name.replace(t.name.find(matchHex(session(0))),64,matchHex(session(4)));
      offer=omcBase64(t.name);
    }
    for(auto& x:a) x.push(Object().str("t","omc1-offer").num("revision",rev).str("claim",claim).str("offer",offer).text());
    pump();
    if(fault==Session || fault==Unbalanced) return;
    if(fault==Denied) {
      for(auto& x:a) x.push(refusal);
      pump();
      return;
    }
    for(auto& x:a) {
      assert(x.controls.size()==size_t(1+(x.id==0)));
      const auto& vote=x.controls.back();
      assert(vote.object.size()==5 && vote.str("t")=="ready" && vote.str("claim")==claim &&
             num(vote,"revision")==rev && vote.str("offer")==offer);
      const auto& id=*vote.get("identity");
      assert(id.object.size()==6 && id.str("session")==omcBase64(session(x.id)) && id.str("mode")==t.mode &&
             id.str("profile")==t.profile && id.str("fingerprint")==omcBase64(fp) &&
             id.str("sig")==omcBase64(OmcSession(std::string(32,char(40+x.id))).sign("yougame accept1"+decode(claim))));
    }
    a[0].push(snapshot("lobby").raw("ready","[]").text()); pump();
    assert(a[0].controls.size()==2);
    for(auto& x:a) x.push(snapshot("lobby").raw("ready",peers).text());
    pump();
    const auto& begin=a[0].controls.back();
    assert(a[0].controls.size()==3 && begin.object.size()==3 && begin.str("t")=="begin" &&
           num(begin,"revision")==rev && begin.str("claim")==claim);
    if(fault==Retired) {
      for(auto& x:a) x.push(snapshot("lobby",0,8).raw("ready",peers).text());
      pump();
      assert(a[0].controls.back().str("t")=="omc1-offer" && num(a[0].controls.back(),"revision")==8);
    }
    sign(fault);
    for(int i=0;i<4;i++) {
      std::string pairs="[";
      for(int j=0;j<4;j++) if(j!=i) {
        if(pairs.size()>1) pairs+=',';
        pairs+=Object().num("machine",fault==Pairs?i:j)
            .str("secret",matchHex(std::string(32,char(16*std::min(i,j)+std::max(i,j))))).text();
      }
      auto grant=Object().str("claim",claim).num("revision",fault==Revision?rev+1:rev)
          .str("offer",fault==Bytes?omcBase64(t.name.substr(1)):offer).str("ticket",matchHex(t.ticket))
          .num("machine",fault==Machine?(i+1)%4:i).raw("pairs",pairs+"]");
      auto flat=grant;
      replay[i]=flat.str("t","omc1-commit").text();
      if(i==3 && fault!=MatchId) a[i].push(replay[i]);
      else a[i].push(snapshot("start").str("matchId",fault==MatchId?"other":matchId).raw("omc1",grant.text()).text());
    }
    pump();
  }
};
void startRefusals() {
  HostedRoom g({0,0,1,1},true);
  g.participants.replace(g.participants.find("\"team\":1"),8,"\"team\":0");
  auto& host=g.a[0];
  host.push(g.snapshot("welcome").str("me",peer(0)).raw("room",g.welcomeRoom).text());
  host.refuseStart(g.rev,"unbalanced_teams");
  ++g.rev;
  g.prepare({0,0,1,1});
  host.push(g.snapshot("lobby").str("compatibility","other").text());
  host.refuseStart(g.rev,"update_required");
  const auto present=g.players;
  g.players.insert(2,"\"away\":true,");
  host.push(g.snapshot("lobby").text());
  host.refuseStart(g.rev,"room_not_full");
  g.players=present;
  host.push(g.snapshot("back").text());
  g.pump();
  assert(host.controls.empty());
  assert(host.match->roomCommand("start",g.rev,0,nullptr));
  g.pump();
  assert(host.controls.size()==1);
  host.push(R"({"t":"command-error","action":"omc1-offer","code":"omc1_admission"})");
  assert(host.status().str("room_error")=="omc1_admission" && host.phase()=="room");
  assert(host.match->roomCommand("start",g.rev,0,nullptr));
  host.push(g.snapshot("lobby",0,++g.rev).text());
  g.pump();
  assert(host.status().str("room_error")=="stale_revision" && host.controls.size()==1);
  // A refusal after an away update must reach the host. The next full
  // revision must still reach the game and accept a fresh Start.
  assert(host.match->roomCommand("start",g.rev,0,nullptr));g.pump();
  g.players.insert(2,"\"away\":true,");
  host.push(g.snapshot("lobby").text());
  host.push(R"({"t":"command-error","action":"omc1-offer","code":"omc1_admission"})");
  assert(host.status().str("room_error")=="omc1_admission");
  g.players=present;
  host.push(g.snapshot("lobby",0,++g.rev).str("state","full").text());
  assert(num(*host.status().get("lobby"),"revision")==g.rev && !host.status().get("room_error"));
  assert(host.match->roomCommand("start",g.rev,0,nullptr));g.pump();
  assert(host.controls.size()==3 && num(host.controls.back(),"revision")==g.rev);
}
void lateRefusals() {
  for (bool start:{false,true}) for (bool versioned:{false,true}) {
    HostedRoom g({0,0,1,1},true);
    auto& host=g.a[0];
    host.push(g.snapshot("welcome").str("me",peer(0)).raw("room",g.welcomeRoom).text());
    const auto offer=[&] {
      host.push(Object().str("t","omc1-offer").num("revision",g.rev).str("claim",g.claim).str("offer",g.offer).text());
      g.pump();
      assert(host.controls.back().str("t")=="ready");
    };
    auto error=Object().str("t","command-error").str("action",start?"omc1-offer":"ready").str("code","omc1_admission");
    if (versioned) error.num("revision",g.rev);
    if (start) {
      assert(host.match->roomCommand("start",g.rev,0,nullptr));g.pump();
      auto present=g.players;
      g.players.insert(2,"\"away\":true,");
      host.push(g.snapshot("lobby").text());
      const auto state=host.status();
      const auto& rows=state.get("lobby")->get("participants")->array;
      for (int i=0;i<4;++i) assert(rows.at(i).flag("away")== (i==3)); // players are in reverse order
      g.players=present;
    } else offer();
    ++g.rev;g.claim.assign(32,'c');g.prepare({0,0,1,1});
    host.push(g.snapshot("lobby").text());
    assert(host.match->roomCommand("start",g.rev,0,nullptr));g.pump();
    offer();
    host.push(error.text());
    if (start) assert(host.status().str("room_error")=="omc1_admission");
    else assert(!host.status().get("room_error"));
    host.push(g.snapshot("lobby").raw("ready",g.peers).text());g.pump();
    assert(host.controls.back().str("t")=="begin" && host.controls.back().str("claim")==g.claim);
  }
}
void returnAndClose() {
  for (int seat:{0,1}) {
    HostedRoom g({0,0,1,1},true);
    g.startHosted();g.take();
    auto& x=g.a[seat];
    int ended=0;x.match->onOver=[&]{++ended;};
    x.controls.clear();
    x.match->line(R"(yg {"push":{"type":"net","event":"close","conn":1,"code":1006}})");
    x.done();g.pump();
    assert(x.conn==2 && x.opens==3 && ended==1);
    x.push(g.snapshot("welcome").str("me",peer(seat)).raw("room",g.welcomeRoom)
        .flag("playing",true).str("matchId",g.matchId).text());
    x.push(g.replay[seat]);x.push(g.replay[seat]);g.pump();
    assert(x.phase()=="room" && !x.status().get("lobby") && x.controls.size()==1 && x.opens==3);
    const auto& drop=x.controls.front();
    assert(drop.str("type")=="matchVoid" && drop.str("reason")=="drop" && drop.str("matchId")==g.matchId &&
           drop.str("room")=="abcdef" && num(drop,"rev")==g.rev);
    x.push(Object().str("t","matchVoid").str("room","abcdef").num("rev",g.rev).str("matchId",g.matchId).text());
    x.push(g.snapshot("lobby",0,++g.rev).text());g.loop.at+=21000;g.pump();
    assert(x.status().get("lobby") && x.controls.size()==1 && x.opens==3 && ended==1);
  }
  for (bool receipt:{false,true}) for (bool earlyVerdict:{false,true}) {
    HostedRoom g({0,0,1,1},true);g.startHosted();g.take();
    auto& x=g.a[1];x.controls.clear();
    if (receipt) x.match->receipt(g.t.receipt);
    x.done();g.pump();
    assert(x.controls.size()==1 && x.controls.front().str("type")== (receipt?"matchReceipt":"matchVoid"));
    g.loop.at+=4000;
    x.match->line(R"(yg {"push":{"type":"net","event":"close","conn":1,"code":1006}})");
    g.pump();
    x.push(g.snapshot("welcome").str("me",peer(1)).raw("room",g.welcomeRoom)
        .flag("playing",true).str("matchId",g.matchId).text());
    if (earlyVerdict) {
      x.push(Object().str("t",receipt?"match-result":"matchVoid").str("status","confirmed")
          .str("room","abcdef").num("rev",g.rev).str("matchId",g.matchId).text());
      assert(!x.match->reportingRoom());
      x.push(g.snapshot("lobby",0,++g.rev).text());
      assert(x.status().get("lobby"));
    } else {
      x.push(g.replay[1]);g.pump();
      g.loop.at+=15999;g.pump();
      assert(x.match->reportingRoom());
      ++g.loop.at;g.pump();
    }
    assert(!x.match->reportingRoom() && x.controls.size()==1 && x.phase()=="room" && x.opens==3);
  }
  for (bool recover:{true,false}) {
    HostedRoom g({0,0,1,1},true);g.startHosted();g.take();
    auto& x=g.a[0];x.controls.clear();
    const auto playing=g.snapshot("welcome").str("me",peer(0)).raw("room",g.welcomeRoom)
        .flag("playing",true).str("matchId",g.matchId).text();
    x.match->line(R"(yg {"push":{"type":"net","event":"close","conn":1,"code":1006}})");
    x.done();g.pump();x.push(playing);
    g.loop.at+=4000;
    x.match->line(R"(yg {"push":{"type":"net","event":"close","conn":2,"code":1006}})");
    g.pump();x.push(playing);
    g.loop.at+=15999;g.pump();
    assert(x.conn==3 && !x.closes && x.controls.empty() && x.opens==3);
    if (recover) {
      x.push(g.replay[0]);g.pump();
      assert(x.controls.size()==1 && x.controls.front().str("type")=="matchVoid" && x.opens==3);
    } else {
      ++g.loop.at;g.pump();
      assert(x.phase()=="idle" && x.status().str("code")=="unreachable" && x.controls.empty());
    }
  }
  for (const std::string wrong:{"seat","claim","match","ticket","pairs"}) {
    HostedRoom g({0,0,1,1},true);
    g.startHosted();g.take();
    auto& x=g.a[0];x.controls.clear();
    x.match->line(R"(yg {"push":{"type":"net","event":"close","conn":1,"code":1006}})");
    x.done();g.pump();
    x.push(g.snapshot("welcome").str("me",peer(std::string(wrong)=="seat"?1:0)).raw("room",g.welcomeRoom)
        .flag("playing",true).str("matchId",std::string(wrong)=="match"?"other":g.matchId).text());
    auto grant=parse(g.replay[0]);
    for (auto& p:grant.object) if (p.first==wrong) {
      if (wrong=="pairs") p.second.array.pop_back();
      else p.second.string[0]^=1;
    }
    x.push(dump(grant));g.pump();
    assert(x.phase()=="idle" && x.controls.empty() && x.opens==3);
  }
  {
    HostedRoom g({0,0,1,1},true);g.startHosted();g.take();
    for (auto& x:g.a) {
      x.controls.clear();
      const bool kicked=x.id==1;
      x.push(kicked?R"({"t":"kicked"})":R"({"t":"roomClosed","reason":"host_left"})");
      assert(x.phase()=="idle" && x.status().str("code")== (kicked?"removed":"room_closed"));
      x.match->line(R"(yg {"push":{"type":"net","event":"close","conn":1,"code":1006}})");
      x.done();
    }
    g.loop.at+=30000;g.pump();
    for (auto& x:g.a) assert(!x.leaves && x.controls.empty() && x.conn==1 && x.closes==1);
  }
  {
    HostedRoom g({0,0,1,1},true);g.startHosted(HostedRoom::Denied);
    for (auto& x:g.a) {
      assert(x.phase()=="room" && x.status().get("lobby") && !x.closes);
      x.controls.clear();
    }
    g.play();g.take();
  }
}
void interruptedRoom(bool ffa) {
  const auto layout=ffa?std::array<int,4>{0,1,2,3}:std::array<int,4>{0,0,1,1};
  HostedRoom g(layout,true,ffa);
  g.startHosted();g.take();
  int ended=0;
  for(auto& x:g.a) {
    x.match->onOver=[&]{++ended;};
    assert(x.match->line(R"(yg {"push":{"type":"net","event":"close","conn":1,"code":1006}})"));
    assert(x.phase()=="room" && !x.status().get("lobby"));
    x.done();
    x.match->over(); // Late driver cleanup cannot cancel the rejoin.
    x.controls.clear();
  }
  g.pump();
  assert(ended==4);
  ++g.rev;
  g.claim.assign(32,'b');
  g.matchId.back()='2';
  g.prepare(layout);
  for(auto& x:g.a) {
    assert(x.conn==2 && x.asked==1 && x.phase()=="room");
    x.push(g.snapshot("welcome").str("me",peer(x.id)).raw("room",g.welcomeRoom).text());
    assert(x.status().get("lobby") && x.status().get("lobby")->str("self")==peer(x.id));
  }
  g.loop.at+=21000;
  g.pump();
  g.play();g.take(2);g.exchange();
  auto& removed=g.a[1];
  assert(removed.match->line(R"(yg {"push":{"type":"net","event":"close","conn":2,"code":4001,"reason":"kicked"}})"));
  g.pump();
  assert(removed.phase()=="idle" && removed.status().str("code")=="removed" && removed.conn==2);
}
void rematches(bool ffa) {
  const auto layout=ffa?std::array<int,4>{0,1,2,3}:std::array<int,4>{0,0,1,1};
  HostedRoom g(layout,true,ffa);
  for (int game=1;game<=2;game++) {
    g.rev=game+(ffa?7:3);
    g.claim.assign(32,char('a'+game));
    g.matchId.back()=char('0'+game);
    g.prepare(layout);
    for(auto& x:g.a) {
      x.controls.clear();
      if(game==1) x.push(g.snapshot("welcome").str("me",peer(x.id)).raw("room",g.welcomeRoom).text());
      else x.push(g.snapshot("lobby").text());
    }
    g.pump();
    if(ffa) {
      assert(!g.a[0].match->roomCommand("team",g.rev,1,nullptr));
      assert(!g.a[0].match->roomCommand("find-pair",g.rev,0,nullptr));
    }
    g.play(); g.take(game); g.exchange();
    for(auto& x:g.a) {
      char status[2048]; assert(x.match->status(status,sizeof status)>0);
      auto state=parse(status);
      const auto& rows=state.get("lobby")->get("participants")->array;
      for(int i=0;i<4;i++) {
        assert(num(rows[i],"team")==layout[i]);
        assert(x.config.roster.ports[i].team_id==(ffa?255:layout[i]));
        assert(uint8_t(fields(g.t.ticket,5)[i][2])==(ffa?255:layout[i]));
      }
      assert(fields(g.t.ticket,7)[0]==g.t.roster);
      if(ffa && game==1) {
        auto bad=g.t.receipt;
        const auto result=fields(bad,2)[0];
        bad.at(bad.find(result)+56)=0; // display team in the first result row
        x.match->receipt(bad);
        assert(!x.match->reportingRoom());
      }
    }
    for(auto& x:g.a) {
      if(game==1) x.match->receipt(g.t.receipt);
      if(x.id==0) {
        // The host loses a direct link after a receipt or before any report.
        assert(x.match->line(R"(yg {"push":{"type":"direct","event":"close","link":3}})"));
        assert(x.phase()=="matched" && x.match->reportingRoom());
      }
      x.done();
    }
    g.pump();
    for(auto& x:g.a) {
      assert(x.controls.size()==size_t(x.id?2:4)); // Exactly one report, even after done.
      assert(num(x.controls.back(),"rev")==g.rev && !x.closes);
      assert(x.controls.back().str("type")==(game==1?"matchReceipt":"matchVoid"));
      auto verdict=Object().str("t",game==1?"match-result":"matchVoid").str("room","abcdef").str("matchId",g.matchId);
      if(game==1) verdict.str("status","confirmed").raw("ratings","null").raw("places",ffa?
        R"([{"port":0,"placement":2},{"port":1,"placement":1},{"port":2,"placement":2},{"port":3,"placement":4}])":
        R"([{"port":0,"placement":1},{"port":1,"placement":1},{"port":2,"placement":2},{"port":3,"placement":2}])");
      else verdict.str("reason","drop").str("reporter",peer(0));
      const auto late=R"({"t":"command-error","action":"matchReceipt","code":"omc1_receipt"})";
      if(game==1 && x.id!=1) {
        x.push(late);
        assert(x.phase()=="matched" && x.match->reportingRoom() && !x.closes);
      }
      auto stale=verdict;
      x.push(stale.num("rev",1).text());
      x.push(Object().str("t","result").str("matchId",g.matchId).text());
      assert(x.phase()=="matched");
      x.push(verdict.num("rev",g.rev).text());
      if(game==1) x.push(late); // A refusal can also follow the verdict.
      x.match->over(); // Late driver notification cannot close the lobby.
      x.push(g.snapshot("lobby").text());
      assert(x.phase()=="room" && x.conn==1 && !x.closes);
    }
  }
  g.pump();
  for(auto& x:g.a) assert(x.phase()=="room" && !x.closes);
}
void hostedTests(bool parity) {
  HostedRoom g({0,1,0,1});g.startHosted();g.take();g.exchange();
  for(auto& x:g.a) {
    assert(x.config.roster.policy.friends==1 && x.config.roster.policy.queue==0);
    assert(x.config.roster.port_mask[x.id]==1<<x.id);
    for(int i=0;i<4;i++) assert(x.config.roster.ports[i].team_id==i%2);
    x.match->receipt(Trace("4x1").receipt); // late file/callback for another T
    x.match->receipt(g.t.receipt);x.match->receipt(g.t.receipt);
    x.done();g.pump();
    const auto& r=x.controls.back();
    assert(r.str("type")=="matchReceipt" && r.str("room")=="abcdef" && r.str("matchId")==g.matchId &&
           num(r,"rev")==7 && r.str("receipt")==omcBase64(g.t.receipt) && x.received==g.t.receipt);
    assert(x.controls.size()==size_t(x.id?2:4) && x.closes==0); // keep alive for the other votes
  }
  for(auto& x:g.a) x.push(Object().str("t","result").str("matchId",g.matchId).flag("void",false).text());
  g.pump();
  for(auto& x:g.a) assert(x.phase()=="idle" && x.closes==1);
  HostedRoom v;v.startHosted();v.take();
  auto& lost=v.a[2];lost.done();v.pump();
  const auto& drop=lost.controls.back();
  assert(drop.str("type")=="matchVoid" && drop.str("room")=="abcdef" && drop.str("matchId")==v.matchId &&
         num(drop,"rev")==7 && drop.str("reason")=="drop" && num(drop,"frame")==0);
  for(auto& x:v.a) {
    x.push(Object().str("t","matchVoid").str("room","abcdef").num("rev",6).str("matchId",v.matchId).text());
    assert(x.phase()=="matched");
    x.push(Object().str("t","matchVoid").str("room","abcdef").num("rev",7).str("matchId",v.matchId).text());
    x.match->receipt(v.t.receipt);
  }
  v.pump();
  for(auto& x:v.a) assert(x.phase()=="idle" && x.closes==1 && x.received.empty());
  if(parity) {
    // Synthetic public fixture only, for the monorepo's offline Rooms verifier.
    std::cout<<Object().str("issuer",matchHex(g.issuer.publicKey())).raw("drop",dump(drop)).text()<<'\n';
    for(auto& x:g.a) std::cout<<dump(x.controls[x.id?0:1])<<'\n'<<dump(x.controls.back())<<'\n';
    return;
  }
  for(auto retry:{HostedRoom::Away,HostedRoom::Expired}) {
    HostedRoom resumed;resumed.startHosted(retry);resumed.take();
  }
  // Rooms permits non-consecutive IDs. Preserve them verbatim for the chosen profile.
  HostedRoom labels({7,201,201,7});labels.startHosted();labels.take();
  for(auto& x:labels.a) for(int i=0;i<4;i++)
    assert(x.config.roster.ports[i].team_id==(i==0 || i==3?7:201));
  for(auto teams:{std::array<int,4>{0,0,0,1},std::array<int,4>{0,1,2,1}}) {
    HostedRoom invalid(teams);invalid.startHosted(HostedRoom::Unbalanced);
    for(auto& x:invalid.a) assert(x.phase()=="idle" && !x.opens && x.controls.size()==size_t(x.id==0));
  }
  for(auto bad:{HostedRoom::Denied,HostedRoom::Revision,HostedRoom::Bytes,HostedRoom::Digest,HostedRoom::Signature,HostedRoom::Player,
                HostedRoom::Host,HostedRoom::Machine,HostedRoom::Pairs,HostedRoom::MatchId,HostedRoom::Deadline,HostedRoom::Retired}) {
    HostedRoom refused;refused.startHosted(bad);
    for(auto& x:refused.a) assert(x.phase()=="idle" && !x.opens);
  }
  HostedRoom wrong;wrong.startHosted(HostedRoom::Session);
  assert(wrong.a[0].phase()=="idle" && wrong.a[0].controls.size()==1);
}
}
int main(int argc,char** argv) {
  const bool parity=argc==2 && std::string(argv[1])=="--hosted";
  hostedTests(parity);
  if(parity) return 0;
  returnAndClose();
  interruptedRoom(false);
  interruptedRoom(true);
  startRefusals();
  lateRefusals();
  rematches(false);
  rematches(true);
  for(bool ffa:{true,false}) for(bool wrongCount:{true,false}) {
    HostedRoom g(ffa?std::array<int,4>{0,1,2,3}:std::array<int,4>{0,0,1,1},true,ffa);
    auto bad=parse(g.t.name);
    for(auto& [key,v]:bad.object) {
      if(wrongCount && key=="declaration") {
        for(auto& [k,n]:v.object) if(k=="teams") n.number=ffa?2:4;
      }
      if(!wrongCount && key=="rows")
        for(auto& [k,n]:v.array[0].object) if(k=="team") n.number=ffa?0:255;
    }
    g.offer=omcBase64(dump(bad));
    g.startHosted(HostedRoom::Unbalanced);
    for(auto& x:g.a) assert(x.phase()=="idle" && !x.opens);
  }
  for(bool ffa:{true,false}) {
    // 25 minutes fast is past the offer's end. The guest's time is corrected, and here it was right.
    HostedRoom g(ffa?std::array<int,4>{0,1,2,3}:std::array<int,4>{0,0,1,1},true,ffa);
    g.loop.skew=1500000;
    g.startHosted(HostedRoom::Unbalanced);
    for(auto& x:g.a) assert(x.phase()=="idle" && !x.opens && x.status().str("code")==(x.id?"clock":"other"));
  }
  textOffers();
  // Unpinned and undeclared clients cannot enter an explicit OMC1 pool.
  auto named=MatchConfig::read(R"({"modes":[{"id":"2v2","pool":"omc-1:fixture","players":4}]})",{});
  assert(named.validationError() && !named.omc1());
  named.issuerName="pool.example";named.issuerKey=std::string(32,'x');
  assert(!named.validationError() && named.omc1());
  auto wrong=MatchConfig::read(R"({"mode":"2v2","pool":"omc-0:fixture"})",named);
  assert(wrong.validationError() && !wrong.omc1());
  assert(MatchConfig::read(R"({"pool":"omc-1:fixture"})",{}).validationError());
  for(auto name:{"1+1","2+1","2+2","2+1+1","4x1"}) {
    Group g(name);g.start();g.take();g.exchange();
    for(int i=0;i<g.t.n;i++) g.a[i].match->receipt(g.t.receipt);
    g.pump();
    for(int i=0;i<g.t.n;i++) assert(g.a[i].received==g.t.receipt);
  }
  for(auto source:{Group::Ticket,Group::Go}) {
    Group g("2+2",source);g.start();g.take();
    for(int i=0;i<g.t.n;i++) assert(g.a[i].config.equiv && g.a[i].config.equiv==g.tags);
    assert(bytes(g.a[1].config.fingerprint,32)==std::string(32,0));
  }
  { Group g("2+2",Group::Invalid);g.start();assert(g.a[1].phase()=="idle"); }
  { Group g("2+1+1");g.closeRejected=true;g.start();assert(g.rejectedClosed);g.take();g.exchange();
    // A closed, mutually agreed direct link still voids the match.
    assert(g.a[0].match->line(R"(yg {"push":{"type":"direct","event":"close","link":3}})"));
    g.pump();
    for(int i=0;i<g.t.n;i++) assert(g.a[i].phase()=="idle");
  }
  { Group g("2+2");g.start();g.take();
    auto& x=g.a[0];
    // The driver's receipt is in the next loop batch, but the timer is due now.
    g.loop.post([&]{x.match->receipt(g.t.receipt);});
    x.cb.done(x.cb.ctx); x.cb={};
    x.match->tick();
    assert(x.phase()=="matched" && x.received.empty());
    g.pump();
    assert(x.phase()=="idle" && x.received==g.t.receipt);
  }
  { Group g("2+2");g.start(true);for(int i=0;i<2;i++) assert(g.a[i].phase()=="idle"); }
  { Group g("4x1");g.start(false,true);for(auto& x:g.a)assert(x.phase()=="idle"); }
  { Group g("4x1");g.start(false,false,true);for(auto& x:g.a)assert(x.phase()=="idle"); }
  { Group g("4x1");g.start();g.take();
    g.a[0].push(R"({"t":"leave","players":[{"id":"machine-9"},{"id":"machine-8"},{"id":"machine-7"}]})");
    g.pump();
    for(auto& x:g.a) {
      x.match->receipt(g.t.receipt);
      uint8_t from,path;char buf[1200];
      assert(!x.cb.read(x.cb.ctx,&from,&path,buf,sizeof buf));
    }
    g.pump();
    for(auto& x:g.a)assert(x.phase()=="idle" && x.received.empty());
  }
  std::cout<<"OMC1 native handoff and addressed links: ok\n";
}
