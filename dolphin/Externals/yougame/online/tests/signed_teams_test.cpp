// Signed app path, entirely offline. Reuse the Rooms offer and synthetic OMC1
// identities from mesh_test, but enter through four separate code searches.
#include "host_fixture.hpp"
#include "match.hpp"
#include "omc_sign.hpp"
#include <array>
#include <cassert>
#include <fstream>
#include <iostream>
#include <iterator>

using namespace ygonline;
namespace {
using V = json::Value;
constexpr auto pool = "omc-1:pplus-2v2";
constexpr auto profile = "examplegame@0";
constexpr auto room = "abcdefghijkl";
constexpr auto code = "KFQB";
constexpr int expiry = 1800003600;
const std::string fingerprint = omcSha256("2v2");
const std::string claim(32, 'a');

V parse(const std::string& s) {
  auto v = json::parse(s);
  assert(v);
  return *v;
}
const V& field(const V& v, const char* name) {
  const auto* p = v.get(name);
  assert(p);
  return *p;
}
std::string peer(int i) { return "machine-" + std::to_string(9-i); }
OmcSession player(int i) { return OmcSession(std::string(32, char(10+i))); }
OmcSession session(int i) { return OmcSession(std::string(32, char(40+i))); }
std::string delegation(int i) {
  return player(i).sign(omcDelegationBytes(profile, session(i).publicKey(), 0, expiry));
}

MatchConfig config() {
  MatchConfig c;
  c.slug = "examplegame";
  c.profile = profile;
  c.fingerprint = matchHex(fingerprint);
  c.issuerName = "pool.example";
  c.issuerKey = OmcSession(std::string(32, 90)).publicKey();
  c.modes = {{"2v2", pool, 4, 4, 1}, {"unranked", "omc-0:pplus", 2, 2, 1}};
  return c;
}

struct Client : Site {
  int port = 0, tickets = 0, seats = 0, opens = 0;
  bool offered = true, teams = true, pressing = false;
  enum class Fault { None, OldApp, NoApp, SignedOut, Pending, Guest, BadSeat, Public, OtherMode, Redirect };
  Fault fault = Fault::None;
  Clock clock;
  std::unique_ptr<Match> match;
  std::vector<V> controls;

  std::string random(size_t n) override { return std::string(n, char(40+port)); }
  V status() const {
    char buf[4096];
    assert(match->status(buf, sizeof buf) > 0);
    return parse(buf);
  }
  void pump() {
    for (int i=0; i<12; ++i) { clock.turn(); match->tick(); }
    assert(asked.empty() && opened.empty() && !match->guest());
  }
  void find(int i, MatchConfig c = config(), bool singles = false) {
    port = i;
    teams = !singles;
    if (teams) c.engineRelease = "0.9.69";
    match = std::make_unique<Match>(clock, *this, c, [this](const std::string& line) {
      clock.post([this, line]{ answer(parse(line.substr(3))); });
      return true;
    });
    auto options = Object().str("mode", singles ? "unranked" : "2v2");
    if (teams) options.flag("room_lobby", true);
    if (pressing) options.flag("room_ready", true);
    if (port == 0) options.str("room_code", code);
    else options.str("room", "kfqb");
    match->find(port == 0 ? "create_room" : "room", options.text());
    pump();
  }
  void push(const Object& frame) {
    auto event = Object().str("type","net").num("conn",opens).str("event","message").str("data",frame.text());
    match->line("yg " + Object().raw("push",event.text()).text());
    pump();
  }
  void ticket(const V& req, Object& out) {
    ++tickets;
    assert(req.str("queue") == "private" && req.flag("ranked") != true);
    if (tickets>1) {
      assert(req.str("room")==room && !req.get("create_room") && !req.get("room_code"));
    } else if (port == 0) {
      assert(req.flag("create_room") == true && req.str("room_code") == code && !req.get("room"));
      out.flag("create_room",true).num("until",1800001200);
    } else {
      assert(req.str("room") == code && !req.get("create_room") && !req.get("room_code"));
    }
    // The history key: the ticket names the session that signs the seat, on the first join and every renewal.
    assert(req.str("omc_session") == matchHex(session(port).publicKey()) && !req.get("omc_seed"));
    assert((req.flag("room_ready") == true) == pressing);
    if (teams) {
      assert(req.str("mode") == "2v2");
      assert(seats == 1 && req.num("players") == 4 && req.num("local_players") == 1);
      const auto& lobby = field(req,"lobby");
      assert(lobby.num("version") == 1 && lobby.num("minPlayers") == 4 &&
             lobby.num("maxLocalPlayers") == 1 && lobby.str("compatibility") == pool);
      for (auto k : {"channel","release","omc_engine_release","omc_seed","direct","omc_pair"}) assert(!req.get(k));
      assert(req.num("omc_major") == 1 && req.num("omc_minor") == 0);
      assert(req.str("omc_session") == matchHex(session(port).publicKey()));
      assert(req.str("omc_player") == matchHex(player(port).publicKey()));
      assert(req.str("omc_fingerprint") == matchHex(fingerprint));
      const auto& rows = field(req,"omc_seats").array;
      assert(rows.size() == 1 && rows[0].str("player") == req.str("omc_player") &&
             rows[0].num("notAfter") == expiry && rows[0].str("delegation") == matchHex(delegation(port)));
    } else {
      assert(req.str("mode") == "unranked" && req.num("players") == 2 && !req.get("omc_seats"));
    }
    out.str("ticket",tickets==1 ? "fixture" : "renewed").str("room",room).str("room_code",code)
       .str("queue",fault==Fault::Public ? "casual" : "private")
       .str("mode",fault==Fault::OtherMode ? "unranked" : *req.str("mode")).raw("player",Object().str("id",peer(port)).text());
  }
  void answer(const V& req) {
    const auto type = req.str("type");
    Object out;
    if (type == "hello") {
      // A page launch can identify the account without a signedIn field.
      if (port || fault==Fault::SignedOut) out.flag("signedIn",fault!=Fault::SignedOut);
      if (fault==Fault::Pending) out.flag("playerPending",true);
      if (fault!=Fault::OldApp) out.num("omcNativeRooms",1);
      out.flag("app",fault!=Fault::NoApp).str("account",fault==Fault::Guest ? "guest" : peer(port))
         .raw("netBroker",R"({"mode":"yougame","direct":{}})")
         .raw("omcMenuModes",offered ? R"(["unranked","room-2v2"])" : R"(["unranked","room-2v2-local","random-2v2"])");
    } else if (type == "playerSeat") {
      ++seats;
      assert(seats == 1 && req.flag("guest") != true && req.str("profile") == profile);
      if (teams) assert(req.num("seat") == 0);
      assert(req.str("session") == matchHex(session(port).publicKey()));
      out.str("player",matchHex(player(port).publicKey())).num("notAfter",expiry)
         .str("delegation",fault==Fault::BadSeat ? "" : matchHex(delegation(port)));
    } else if (type == "mpTicket") {
      if (fault==Fault::Redirect) {
        ++tickets;
        auto error = Object().raw("re",dump(field(req,"id"))).flag("ok",false)
            .str("code","room_mode").str("mode",teams ? "unranked" : "2v2").str("error","Other mode.");
        match->line("yg " + error.text());
        return;
      }
      ticket(req,out);
    } else if (type == "netOpen") {
      assert(req.str("room") == room && !req.get("accept"));
      out.num("conn",++opens);
    } else if (type == "netSend") {
      auto f = parse(field(req,"data").string);
      if (f.str("t") == "omc1-offer" || f.str("t") == "ready" || f.str("t") == "begin" ||
          f.str("t") == "room-ready")
        controls.push_back(f);
    } else assert(type == "netClose" || type == "matchFailed");
    match->line("yg " + Object().raw("re",dump(field(req,"id"))).flag("ok",true).raw("result",out.text()).text());
  }
};

enum class Case { Valid, WrongMember, WrongSize, MissingOffer };

struct Room {
  std::string players = "[", participants = "[", offer;
  Room() {
    std::ifstream file("tests/omc1/2v2-room.json");
    assert(file);
    auto payload = parse(std::string(std::istreambuf_iterator<char>(file), {}));
    std::string peers = "[";
    for (int i=0; i<4; ++i) {
      if (i) { players += ','; participants += ','; peers += ','; }
      players += Object().str("id",peer(i)).num("peerId",i).text();
      participants += Object().str("id",peer(i)).str("connectionId",peer(i)).num("port",i)
                        .num("slot",i).num("localIndex",0).num("team",i/2).text();
      peers += Object().str("player",peer(i)).str("playerKey",matchHex(player(i).publicKey()))
                 .str("session",matchHex(session(i).publicKey())).str("fingerprint",matchHex(fingerprint)).text();
    }
    players += ']';
    participants += ']';
    // Keep the server's port rows, masks (in the roster digest) and team order.
    for (auto& [name,v] : payload.object) {
      if (name == "code" || name == "room") v.string = room;
      if (name == "claim") v.string = claim;
      if (name == "peers") v = parse(peers + "]");
      if (name == "declaration") {
        for (auto& [key,value] : v.object) if (key == "omcProfile") value.string = profile;
      }
    }
    offer = omcBase64(" " + dump(payload)); // A vote must echo the exact bytes.
  }

  Object snapshot(const char* type) const {
    return Object().str("t",type).str("host",peer(0)).num("revision",4)
        .raw("players",players).raw("participants",participants);
  }
  void welcome(Client& c, Case scenario = Case::Valid) const {
    auto lobby = Object().num("version",1).num("minPlayers",4).num("maxLocalPlayers",1)
                     .str("compatibility",std::string(pool)+":b0123456789abcdef:t:yg");
    auto info = Object().str("queue","private").str("code",room).str("mode","2v2")
                    .num("size",scenario == Case::WrongSize ? 2 : 4).raw("lobby",lobby.text());
    c.push(snapshot("welcome").str("me",scenario == Case::WrongMember ? "absent" : peer(c.port))
                            .raw("room",info.text()));
  }
  Object proposal() const {
    return Object().str("t","omc1-offer").num("revision",4).str("claim",claim);
  }
  void checkVote(const Client& c) const {
    const int i = c.port;
    assert(c.controls.size() == (i == 0 ? 2u : 1u));
    const auto& v = c.controls.back();
    assert(v.str("t") == "ready" && v.num("revision") == 4 && v.str("claim") == claim && v.str("offer") == offer);
    const auto& id = field(v,"identity");
    assert(id.object.size() == 6 && id.str("profile") == profile && id.str("mode") == "2v2");
    assert(id.str("fingerprint") == omcBase64(fingerprint) && id.str("session") == omcBase64(session(i).publicKey()));
    assert(id.str("sig") == omcBase64(session(i).sign("yougame accept1" + std::string(16,char(0xaa)))));
    const auto& rows = field(id,"seats").array;
    assert(rows.size() == 1 && rows[0].str("player") == omcBase64(player(i).publicKey()) &&
           rows[0].str("delegation") == omcBase64(delegation(i)) && rows[0].num("notAfter") == expiry);
  }
};

void checkLobby(const Client& c) {
  const auto status = c.status();
  assert(status.str("phase") == "room" && status.str("room_code") == code);
  if (c.port == 0) assert(status.flag("room_welcomed") == true);
  const auto& lobby = field(status,"lobby");
  assert(lobby.str("self") == peer(c.port) && lobby.str("host") == peer(0) && lobby.num("revision") == 4);
  const auto& rows = field(lobby,"participants").array;
  assert(rows.size() == 4);
  for (int i=0; i<4; ++i)
    assert(rows[i].str("id") == peer(i) && rows[i].num("port") == i && rows[i].num("team") == i/2);
  assert(c.controls.empty());
}

void vote(const Room& r, std::array<Client,4>& clients) {
  for (auto& c : clients) {
    assert(c.seats == 1 && c.tickets == 1 && c.opens == 1 && c.status().str("identity") == "app");
    if (c.port == 0) assert(!c.status().get("room_code") && c.status().flag("room_welcomed") == false);
    r.welcome(c);
    checkLobby(c);
  }
  auto& host = clients[0];
  assert(!clients[1].match->roomCommand("start",4,0,nullptr));
  assert(host.match->roomCommand("start",4,0,nullptr));
  host.pump();
  assert(host.controls.size() == 1 && host.controls[0].str("t") == "omc1-offer" && host.controls[0].num("revision") == 4);
  for (auto& c : clients) {
    c.push(r.proposal().str("offer",r.offer));
    r.checkVote(c);
  }
  host.push(r.snapshot("lobby").raw("ready",R"(["machine-9","machine-8","machine-7"])"));
  assert(host.controls.size() == 2);
  host.push(r.snapshot("lobby").raw("ready",R"(["machine-9","machine-8","machine-7","machine-6"])"));
  assert(host.controls.size() == 3 && host.controls.back().str("t") == "begin" &&
         host.controls.back().num("revision") == 4 && host.controls.back().str("claim") == claim);
}

// Everyone presses START for their own seat. The presses never count as acceptance of the roster.
void presses(const Room& r) {
  std::array<Client,4> clients;
  const auto all=R"(["machine-9","machine-8","machine-7","machine-6"])";
  for (int i=0; i<4; ++i) {
    auto& c=clients[i];
    c.pressing=true;
    c.find(i);
    r.welcome(c);
    assert(!c.match->roomCommand("room-ready",4,1,nullptr)); // this room leaves START to the host
    c.push(r.snapshot("lobby").raw("roomReady","[]").flag("allRoomReady",false));
    assert(!c.match->roomCommand("room-ready",4,2,nullptr) && !c.match->roomCommand("room-ready",4,1,"machine-8"));
    assert(!c.match->roomCommand("room-ready",3,1,nullptr));
    for (int on : {1,0,1}) {
      assert(c.match->roomCommand("room-ready",4,on,nullptr));
      c.pump();
      const auto& f=c.controls.back();
      assert(f.object.size()==3 && f.str("t")=="room-ready" && f.flag("ready")==(on==1) && f.num("revision")==4);
    }
    assert(c.controls.size()==3);
    c.push(Object().str("t","command-error").str("action","room-ready").str("code","stale_revision").num("revision",4));
    assert(c.status().str("room_error")=="stale_revision" && c.status().str("phase")=="room");
    c.push(r.snapshot("lobby").raw("roomReady",R"(["machine-9","stranger","machine-9"])").flag("allRoomReady",true));
    auto lobby=field(c.status(),"lobby");
    assert(field(lobby,"roomReady").array.size()==1 && lobby.flag("allRoomReady")==false);
    c.push(r.snapshot("lobby").raw("roomReady",all).flag("allRoomReady",true));
    lobby=field(c.status(),"lobby");
    assert(field(lobby,"roomReady").array.size()==4 && lobby.flag("allRoomReady")==true);
    for (const auto& row : field(lobby,"participants").array) assert(row.flag("ready")==false);
    assert(c.controls.size()==3);
    c.controls.clear();
  }
  auto& host=clients[0];
  assert(host.match->roomCommand("start",4,0,nullptr));
  host.pump();
  assert(host.controls.size()==1 && host.controls[0].str("t")=="omc1-offer");
  for (auto& c : clients) {
    c.push(r.proposal().str("offer",r.offer));
    r.checkVote(c);
  }
}

void rejoin(const Room& r) {
  Client c;
  c.find(0);
  r.welcome(c);
  checkLobby(c);
  const auto closed = Object().str("type","net").num("conn",1).str("event","close").num("code",1006);
  c.match->line("yg " + Object().raw("push",closed.text()).text());
  assert(c.status().flag("room_welcomed")==false && !c.status().get("room_code"));
  c.pump();
  assert(c.opens==2 && c.tickets==2 && c.seats==1);
  assert(c.status().flag("room_welcomed")==false && !c.status().get("room_code"));
  r.welcome(c);
  checkLobby(c);
  c.match->cancel();
  c.pump();
  assert(c.status().flag("room_welcomed")==false && !c.status().get("room_code"));
}

void refusedFrames(const Room& r) {
  // An incomplete lobby can have fewer than four players, but it must seat this socket.
  Client absent;
  absent.find(0);
  Room partial = r;
  partial.players = "[]";
  partial.welcome(absent);
  assert(absent.status().str("phase")=="idle" && !absent.status().get("room_code"));
  for (auto scenario : {Case::WrongMember, Case::WrongSize, Case::MissingOffer}) {
    Client c;
    c.find(2);
    assert(c.opens == 1 && c.status().str("phase") == "room");
    r.welcome(c,scenario);
    if (scenario == Case::MissingOffer) {
      checkLobby(c);
      c.push(r.proposal());
    }
    assert(c.status().str("phase") == "idle" && c.controls.empty());
  }
}
} // namespace

int main() {
  using Fault = Client::Fault;
  for (int i : {0,1}) {
    Client singles;
    singles.offered = false;
    singles.find(i,config(),true);
    assert(singles.opens == 1 && singles.tickets == 1 && singles.status().str("identity") == "app" &&
           singles.status().str("phase") == "room");
    Client missing;
    missing.offered = false;
    missing.find(i);
    assert(!missing.tickets && !missing.opens && missing.status().str("phase") == "idle");
    for (auto f : {Fault::OldApp, Fault::NoApp, Fault::SignedOut, Fault::Pending, Fault::Guest,
                   Fault::BadSeat, Fault::Public, Fault::OtherMode}) {
      Client refused;
      refused.fault = f;
      refused.find(i);
      const bool issued = f==Fault::Public || f==Fault::OtherMode;
      assert(refused.tickets==int(issued) && refused.seats==int(issued || f==Fault::BadSeat));
      assert(!refused.opens && refused.status().str("phase")=="idle");
    }
    Client extra;
    auto c = config();
    c.modes[0].seatsPerComputer = 2;
    extra.find(i,c);
    assert(!extra.tickets && !extra.opens && extra.status().str("phase") == "idle");
  }
  std::cerr << "Signed singles and private team request refusals ok\n";
  std::array<Client,4> clients;
  bool entered = true;
  for (int i=0; i<4; ++i) {
    auto& c = clients[i];
    c.find(i);
    if (c.opens != 1) {
      std::cerr << (i ? "join" : "create") << " port " << i << ": "
                << c.status().str("code").value_or("no code") << ", tickets " << c.tickets << '\n';
      entered = false;
    }
  }
  if (!entered) return 1;
  for (bool singles : {true,false}) {
    Client redirect;
    redirect.fault = Fault::Redirect;
    redirect.find(1,config(),singles);
    assert(redirect.tickets==1 && !redirect.opens && redirect.status().str("phase")=="idle");
    assert(redirect.status().str("code")=="room_mode" &&
           redirect.status().str("room_mode")==(singles ? "2v2" : "unranked"));
  }
  Room r;
  vote(r,clients);
  refusedFrames(r);
  rejoin(r);
  presses(r);
  std::cerr << "Signed private 2v2 create, join, 0011, votes and room refusals ok\n";
}
