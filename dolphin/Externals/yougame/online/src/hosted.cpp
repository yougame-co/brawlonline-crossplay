// Hosted OMC1 rooms. The lobby revision selects one
// immutable offer. Only its signed commit can enter the v4 mesh.
#include "match.hpp"
#include "omc_sign.hpp"
#include <algorithm>

namespace ygonline {
namespace {
using V=json::Value;
constexpr int64_t maxInteger=9007199254740991LL;
std::string str(const V& v,const char* k) { return v.str(k).value_or(""); }
bool hex(const std::string& s,size_t n) {
  return s.size()==n && s.find_first_not_of("0123456789abcdef")==std::string::npos;
}
bool unambiguous(const V& v) {
  std::set<std::string> names;
  for (const auto& [k,value]:v.object)
    if (!names.insert(k).second || !unambiguous(value)) return false;
  return std::all_of(v.array.begin(),v.array.end(),unambiguous);
}
bool samePlayers(const V* players,const std::vector<std::string>& seats,bool ids) {
  if (!players || players->array.size()!=4) return false;
  std::set<std::string> live;
  for (const auto& p:players->array) {
    const auto id=ids?p.string:str(p,"id");
    if (!live.insert(id).second ||
        std::find(seats.begin(),seats.end(),id)==seats.end()) return false;
  }
  return true;
}
// A replay must carry the original per-seat ticket and pair grants. Keep
// only a digest across disconnects, never the link secrets themselves.
std::string grantDigest(const V& grant) {
  const auto* pairs=grant.get("pairs");
  if (!pairs || pairs->array.size()!=3) return {};
  return omcSha256(Object().str("ticket",str(grant,"ticket")).raw("pairs",dump(*pairs)).text());
}
bool privateMode(const V& d,const MatchConfig& config) {
  const int teams=config.freeForAll()?4:2;
  const auto profile=config.profile.empty()?config.slug+"@0":config.profile;
  return d.integer("major",1,1) && d.str("id")==config.selected.id && d.str("pool")==config.selected.pool &&
         d.str(d.get("omcProfile")?"omcProfile":"profile")==profile && d.str("policy")=="void_all" &&
         d.integer("players",4,4) && d.integer("minPeers",4,4) && d.integer("maxPeers",4,4) &&
         d.integer("teams",teams,teams) && d.integer("queue",0,0) && d.integer("friends",1,1) &&
         (!d.get("shareReplay") || d.flag("shareReplay").has_value()) && d.get("portTeams");
}
} // namespace

int Match::roomCommand(const char* command,int64_t revision,int team,const char* id) {
  const std::string action=command?command:"", target=id?id:"";
  const bool start=action=="start", press=action=="room-ready";
  if ((!start && !press && action!="team" && action!="kick" && action!="find-pair") ||
      (action=="team" || press ? team<0 || team>1 : team!=0) ||
      (action=="kick" && target.empty()) || ((start || press || action=="find-pair") && !target.empty())) return 0;
  std::lock_guard lock(snapshot_);
  if (runningFind_!=requestedFind_ || shownPhase_!="room" || lobbyStatus_.empty()) return 0;
  if (!lobbyTeams_ && !start && !press && action!="kick") return 0;
  const auto view=json::parse(lobbyStatus_);
  if (!view || view->integer("revision",0,maxInteger)!=revision) {
    roomError_="stale_revision";
    return 0;
  }
  const auto self=str(*view,"self"), host=str(*view,"host");
  const auto& seats=view->get("participants")->array;
  if (start) {
    if (self!=host) { roomError_="host_only"; return 0; }
    if (!startError_.empty()) { roomError_=startError_; return 0; }
  }
  // Each player presses START for their own seat, only in a room that asked for it.
  if (press && !view->get("roomReady")) return 0;
  if (!press && self!=host && (action!="team" || (!target.empty() && target!=self))) return 0;
  if (!target.empty() && std::none_of(seats.begin(),seats.end(),[&](const V& s){return s.str("id")==target;})) return 0;
  auto frame=Object().str("t",start?"omc1-offer":action);
  if (start) {
    frame.num("revision",revision);
    startError_="starting";
  } else if (press) {
    frame.flag("ready",team==1).num("revision",revision);
  } else if (action=="find-pair") {
    if (seats.size()!=2 || seats[0].num("team")!=seats[1].num("team")) return 0;
  } else {
    if (action=="kick" && target==host) return 0;
    if (action=="team") frame.num("revision",revision).num("team",team);
    if (!target.empty()) frame.str("id",target);
  }
  roomError_.clear();
  loop_.post([this,request=requestedFind_,revision,start,body=frame.text()]{
    {
      std::lock_guard guard(snapshot_);
      if (request!=requestedFind_ || !hosted_ || hosted_->committed || hosted_->retired) return;
      if (revision!=hosted_->revision) { roomError_="stale_revision"; return; }
      if (start) {
        if (!startError_.empty() && startError_!="starting") { roomError_=startError_; return; }
        if (!hosted_->pending.empty() || !hosted_->claim.empty()) return;
        hosted_->pending="omc1-offer";
        startError_="starting";
      }
    }
    send(conn_,body);
  });
  return 1;
}

// Retire just the game. Keep the socket, relay welcome, identity and delegations.
// Outstanding opens belong to the old mesh, even if the new seats are identical.
void Match::nextLobby() {
  ++generation_;
  const bool replay=conn_ && interrupted_.has_value();
  if (conn_) {
    interrupted_.reset();
    meshStop();
    hosted_->retired=true;
    hosted_->reportUntil=0;
  } else {
    // A replacement socket supplies its own welcome, relay and lobby.
    meshEnd();
  }
  receiptSeen_=false;
  {
    std::lock_guard lock(snapshot_);
    clearSnapshot(false);
    lobbyStatus_.clear(); roomError_.clear();
  }
  if (!replay && onOver) onOver();
  show("room",searchText_);
}

bool Match::hostedLobby(const V& f) {
  auto& h=*hosted_;
  const auto revision=f.integer("revision",0,maxInteger);
  if (!revision) return false;
  if (*revision<h.revision || (h.retired && *revision==h.revision)) return roomLobby_;
  if (*revision>h.revision) {
    // Rooms retires a claim on seat changes or expiry. Nobody carries a vote forward.
    auto compatibility=std::move(h.compatibility);
    auto superseded=std::move(h.superseded);
    if (!h.pending.empty()) superseded[h.pending]=h.revision;
    h=Hosted{};
    h.compatibility=std::move(compatibility);
    h.superseded=std::move(superseded);
    h.revision=*revision;
    if (roomLobby_) {
      std::lock_guard lock(snapshot_);
      lobbyStatus_.clear(); roomError_.clear();
    }
    offerDigest_.clear(); offerPeers_.clear(); offerRoster_.clear(); offerPolicy_.clear();
  }
  const auto* participants=f.get("participants");
  const auto* ready=f.get("ready");
  if (roomLobby_ && participants && !participants->array.empty()) {
    if (participants->array.size()>4 || !f.get("players")) return false;
    std::map<int,std::string> rows;
    bool balanced=true;
    std::set<std::string> ids;
    for (const auto& p:participants->array) {
      const auto port=p.integer("port",0,3), team=p.integer("team",0,3);
      const auto id=str(p,"id");
      if (!port || !team || (active_.freeForAll()?*team!=*port:*team>1) ||
          rows.count(int(*port)) || id.empty() || id.size()>128 ||
          id.find('\0')!=std::string::npos || !ids.insert(id).second || id!=str(p,"connectionId") ||
          p.integer("slot",0,3)!=port || !p.integer("localIndex",0,0) || p.flag("cpu")==true ||
          (*port==0)!=(id==str(f,"host"))) return false;
      if (!active_.freeForAll() && *team!=*port/2) balanced=false;
      auto name=str(p,"name");
      bool away=false;
      for (const auto& player:f.get("players")->array) if (player.str("id")==id) {
        if (name.empty()) name=str(player,"name");
        away=player.flag("away")==true;
        break;
      }
      const bool voted=ready && std::any_of(ready->array.begin(),ready->array.end(),
                                          [&](const V& v){return v.string==id;});
      rows[int(*port)]=Object().str("id",id).num("port",*port).num("team",*team)
        .str("name",name.empty()?"Player":name).flag("ready",voted).flag("away",away).flag("own_mm",p.flag("own_mm")==true).text();
    }
    if (!rows.count(0) || !ids.count(me_)) return false;
    std::string list="[";
    for (const auto& row:rows) { if (list.size()>1) list+=','; list+=row.second; }
    auto lobby=Object().num("revision",h.revision).str("host",str(f,"host")).str("self",me_).raw("participants",list+"]");
    // START presses are separate from acceptance of the signed roster.
    if (const auto* pressed=f.get("roomReady")) {
      std::string marks="[";
      std::set<std::string> seen;
      for (const auto& v:pressed->array)
        if (ids.count(v.string) && seen.insert(v.string).second) {
          if (marks.size()>1) marks+=',';
          marks+=json::quote(v.string);
        }
      lobby.raw("roomReady",marks+"]").flag("allRoomReady",f.flag("allRoomReady")==true && seen.size()==4);
    }
    const auto& players=f.get("players")->array;
    std::string blocked;
    if (rows.size()!=4 || players.size()!=4 ||
        std::any_of(players.begin(),players.end(),[](const V& p){return p.flag("away")==true;}))
      blocked="room_not_full";
    else if (!balanced) blocked="unbalanced_teams";
    else if (f.get("compatibility") && f.str("compatibility")!=h.compatibility) blocked="update_required";
    else if (!h.pending.empty() || !h.claim.empty() || f.flag("playing")==true) blocked="starting";
    std::lock_guard lock(snapshot_);
    startError_=std::move(blocked);
    lobbyTeams_=!active_.freeForAll();
    lobbyStatus_=lobby.text();
  }
  if (!participants || participants->array.size()!=4 || !f.get("players") || f.get("players")->array.size()!=4)
    return h.seats.empty() && !f.get("omc1");
  std::vector<std::string> seats(4);
  std::string teams(4,0);
  for (const auto& p:participants->array) {
    const auto slot=p.integer("slot",0,3), team=p.integer("team",0,254);
    const auto id=str(p,"id");
    if (!slot || !team || !seats[*slot].empty() || id.empty() || id.size()>128 || id.find('\0')!=std::string::npos ||
        id!=str(p,"connectionId") || p.flag("cpu")==true || !p.integer("localIndex",0,0) ||
        p.integer("port",0,3)!=slot) return false;
    seats[*slot]=id;
    teams[*slot]=char(*team);
  }
  if (seats[0]!=str(f,"host") || !samePlayers(f.get("players"),seats,false) ||
      std::find(seats.begin(),seats.end(),me_)==seats.end() ||
      (!h.seats.empty() && (seats!=h.seats || teams!=h.teams))) return false;
  h.seats=std::move(seats);
  h.teams=std::move(teams);
  // Away players still own their seats. Rooms cannot start an offer until they return.
  const auto& players=f.get("players")->array;
  if (std::any_of(players.begin(),players.end(),[](const V& p){ return p.flag("away")==true; })) {
    if (h.pending=="omc1-offer") {
      h.superseded[h.pending]=h.revision;
      h.pending.clear();
    }
    return true;
  }
  if (h.pending=="ready" && ready && std::any_of(ready->array.begin(),ready->array.end(),
      [this](const V& id){ return id.string==me_; })) h.pending.clear();
  if (me_!=h.seats[0] || f.get("omc1") || f.flag("playing")==true) return true;
  if (!roomLobby_ && h.pending.empty() && h.claim.empty()) {
    h.pending="omc1-offer";
    send(conn_,Object().str("t","omc1-offer").num("revision",h.revision).text());
  } else if (!h.claim.empty() && h.pending.empty() && samePlayers(ready,h.seats,true)) {
    h.pending="begin";
    send(conn_,Object().str("t","begin").num("revision",h.revision).str("claim",h.claim).text());
  }
  return true;
}

bool Match::hostedOffer(const V& f) {
  auto& h=*hosted_;
  const auto claim=str(f,"claim"), encoded=str(f,"offer");
  if (!hex(claim,32) || !f.integer("revision",h.revision,h.revision) ||
      encoded.size()>4*((8192+2)/3) || h.seats.size()!=4) return false;
  if (!h.claim.empty()) return h.claim==claim && h.encoded==encoded;
  const auto bytes=omcDecodeBase64(encoded);
  const auto value=json::parse(bytes);
  if (!value || bytes.size()>8192 || !unambiguous(*value)) return false;
  const auto& o=*value;
  const auto now=loop_.wall()/1000+guestSkew_;
  const auto deadline=o.integer("deadline",1,maxInteger);
  const auto& mode=active_.selected;
  const auto* d=o.get("declaration");
  const auto* peers=o.get("peers");
  const auto* rows=o.get("rows");
  const auto* ids=o.get("ids");
  const auto* teams=o.get("teams");
  if (!deadline || str(o,"claim")!=claim || str(o,"issuer")!=active_.issuerName ||
      !o.integer("revision",h.revision,h.revision) || str(o,"room")!=friendRoom_ || str(o,"code")!=friendRoom_ ||
      str(o,"queue")!="private" || str(o,"matchId").empty() || str(o,"matchId").size()>128 ||
      str(o,"pool")!=mode.pool || str(o,"compatibility")!=h.compatibility || str(o,"mode")!=mode.id ||
      !o.integer("k",4,4) || !o.integer("min",4,4) || !o.integer("maxLocal",1,1) ||
      !d || !privateMode(*d,active_) ||
      !peers || peers->array.size()!=4 || !rows || rows->array.size()!=4 ||
      !ids || ids->array.size()!=4 || !teams || teams->array.size()!=4 ||
      dump(*d->get("portTeams"))!=dump(*teams) ||
      localSeats_.size()!=1 || findSeed_.size()!=32) return false;
  const bool ffa=active_.freeForAll();
  const int replay=d->flag("shareReplay")==true;
  if (!d->integer("replay",replay,replay)) return false;
  std::string roster{4,4,1,2,4,8}; // four machines, four ports, one mask per machine
  std::map<int,int> teamSizes;
  std::set<std::string> sessions,keys;
  const auto request=json::parse(request_);
  if (!request) return false;
  const auto fp=str(*request,"omc_fingerprint");
  if (!hex(fp,64)) return false;
  for (int i=0;i<4;i++) {
    const auto& p=peers->array[i];
    const auto session=str(p,"session"), key=str(p,"playerKey");
    const auto& row=rows->array[i];
    // FFA uses port numbers for display only. All signed representations
    // use the individual-play sentinel, including both ticket roster fields.
    const int expected=ffa?255:uint8_t(h.teams[i]);
    if (roomLobby_ && !ffa && expected!=i/2) return false;
    const auto team=row.integer("team",expected,expected);
    if (h.seats[i]==me_ && (key!=request->str("omc_player") || session!=request->str("omc_session"))) return false;
    if (str(p,"player")!=h.seats[i] || ids->array[i].string!=h.seats[i] ||
        !hex(session,64) || !sessions.insert(session).second || !hex(key,64) || !keys.insert(key).second ||
        str(p,"fingerprint")!=fp ||
        !row.integer("port",i,i) || !row.integer("peer",i,i) || !row.integer("seat",0,0) ||
        !team || teams->array[i].type!=V::Type::Number || teams->array[i].number!=expected ||
        (!ffa && ++teamSizes[expected]>2)) return false;
    h.playerKeys.push_back(key);
    roster.append({char(i),char(i),0,char(*team)});
  }
  if (!ffa && teamSizes.size()!=2) return false;
  const auto digest=matchHex(omcSha256(roster));
  if (str(o,"rosterHash")!=digest || str(o,"rosterDigest")!=digest) return false;
  if (*deadline<=now || localSeats_[0].expiry<uint64_t(std::max<int64_t>(now,0))) { clockOff_=!guest(); return false; }
  offerPeers_=h.seats;
  offerDigest_=omcSha256(bytes); // Never hash re-serialized JSON.
  offerRoster_=std::move(roster);
  offerPolicy_={0,0,1,char(replay)};
  h.deadline=*deadline;
  h.matchId=str(o,"matchId"); h.claim=claim; h.encoded=encoded;
  h.pending="ready";
  send(conn_,Object().str("t","ready").num("revision",h.revision).str("claim",claim).str("offer",encoded)
               .raw("identity",acceptIdentity(claim,mode.id,true)).text());
  return true;
}

// Consume private control frames here. A verified grant falls through to the
// existing direct/relay negotiation, as do its peer messages.
bool Match::hostedFrame(const V& f,const std::string& kind) {
  const auto reject=[this]{ meshAbort(true); return true; };
  if (kind=="welcome" && mode_!="queue" && active_.namedMesh() && active_.selected.players==4 &&
      f.get("room") && f.get("room")->str("queue")=="private") {
    const auto& room=*f.get("room");
    const auto* lobby=room.get("lobby");
    if (hosted_ || mesh_ || !accepted_.empty() || phase_!="room" || friendRoom_.empty() ||
        room.str("code")!=friendRoom_ || room.str("mode")!=active_.selected.id || !room.integer("size",4,4) ||
        !lobby || !lobby->integer("minPlayers",4,4) || !lobby->integer("maxLocalPlayers",1,1) ||
        str(*lobby,"compatibility").rfind(active_.selected.pool+":b",0)!=0) return reject();
    hosted_.emplace().compatibility=str(*lobby,"compatibility");
  }
  if (!hosted_) {
    if (kind=="omc1-offer" || kind=="omc1-commit" || (kind=="start" && f.get("omc1"))) return reject();
    return false;
  }
  auto& h=*hosted_;
  if (kind=="proposal" || kind=="go") return reject();
  if (interrupted_) {
    auto& old=*interrupted_;
    if (kind=="welcome" && (!f.integer("revision",old.revision,maxInteger) || friendRoom_!=old.room || me_!=old.self))
      return reject();
    if (f.integer("revision",old.revision+1,maxInteger) &&
        (kind=="welcome" || kind=="lobby" || kind=="join" || kind=="back")) {
      if (f.flag("playing")==true) return reject();
      h.committed=false;
      h.reportUntil=0;
      interrupted_.reset();
    } else if (kind=="welcome") {
      if (f.flag("playing")!=true || f.str("matchId")!=old.matchId || !hostedLobby(f) ||
          h.seats.size()!=4 || h.seats[old.machine]!=old.self) return reject();
      h.matchId=old.matchId;
      h.claim=old.claim;
      h.encoded=old.encoded;
      // The original receipt or drop remains authoritative. A verdict can
      // even arrive before the replayed commit on this socket.
      h.reportUntil=old.reportUntil;
      h.committed=old.reportUntil!=0;
      if (!old.giveUpAt) old.giveUpAt=loop_.now()+20000;
      std::lock_guard lock(snapshot_);
      lobbyStatus_.clear();
      return true;
    } else if (kind=="omc1-commit") {
      // The original validated offer contains the match id. Replays carry
      // that exact offer but no separate match id. Never reopen the mesh.
      if (!unambiguous(f) || h.matchId!=old.matchId || !f.integer("revision",old.revision,old.revision) ||
          f.str("claim")!=old.claim || f.str("offer")!=old.encoded || !f.integer("machine",old.machine,old.machine) ||
          grantDigest(f)!=old.grantDigest) return reject();
      old.giveUpAt=0;
      h.committed=true;
      if (!old.reportUntil) {
        hostedReport({},"drop");
        old.reportUntil=h.reportUntil;
      } else h.reportUntil=old.reportUntil;
      return true;
    } else if (kind!="matchVoid" && kind!="match-result") return true;
  }
  if (kind=="command-error") {
    // Rooms can send the new lobby and offer before refusing the old
    // command. A reply without a revision consumes the older action first.
    const auto action=str(f,"action");
    auto old=h.superseded.find(action);
    if (old!=h.superseded.end() && (!f.get("revision") || f.integer("revision",old->second,old->second))) {
      h.superseded.erase(old);
      if (roomLobby_ && action=="omc1-offer") {
        const auto code=str(f,"code");
        std::lock_guard lock(snapshot_);
        roomError_=code.empty() || code.size()>40 ? "other" : code;
      }
      return true;
    }
  }
  if (roomLobby_ && kind=="command-error" && f.str("action")=="room-ready") {
    if (f.get("revision") && !f.integer("revision",h.revision,h.revision)) return true;
    std::lock_guard lock(snapshot_);
    roomError_="stale_revision";
    return true;
  }
  if (roomLobby_ && kind=="command-error" && f.str("action")=="ready") {
    // A stale reply may follow several lobby revisions. Only retract an
    // outstanding vote for this revision, never a committed game.
    if (f.get("revision") && !f.integer("revision",h.revision,h.revision)) return true;
    if (h.committed || h.pending!="ready") return true;
    h.pending.clear(); h.claim.clear(); h.matchId.clear(); h.encoded.clear(); h.playerKeys.clear();
    offerDigest_.clear(); offerPeers_.clear(); offerRoster_.clear(); offerPolicy_.clear();
    std::lock_guard lock(snapshot_);
    if (startError_=="starting") startError_.clear();
    roomError_="omc1_admission";
    return true;
  }
  if (roomLobby_ && kind=="command-error" &&
      (f.str("action")=="team" || f.str("action")=="kick" || f.str("action")=="find-pair")) {
    const auto code=str(f,"code");
    std::lock_guard lock(snapshot_);
    roomError_=code.empty() || code.size()>40 ? "other" : code;
    return true;
  }
  if (roomLobby_ && !active_.freeForAll() && kind=="pair") {
    const auto id=str(f,"id"), partner=str(f,"partner");
    if (h.committed || h.retired || !hex(id,32) || !hex(partner,64) || findSeed_.size()!=32 ||
        partner==matchHex(OmcSession(findSeed_).publicKey())) return reject();
    // Each partner already knows this session's public key. Reserve the same
    // session for the paired Find before the server closes the room.
    {
      std::lock_guard lock(snapshot_);
      if (requestedFind_!=runningFind_) return true;
      nextPairSeed_.swap(findSeed_);
    }
    cancel();
    std::lock_guard lock(snapshot_);
    if (requestedFind_==runningFind_) pairStatus_=Object().str("id",id).str("partner",partner).text();
    return true;
  }
  if (roomLobby_ && kind=="command-error" && f.str("action")=="omc1-offer" &&
      h.pending=="omc1-offer" && h.claim.empty() &&
      (!f.get("revision") || f.integer("revision",h.revision,h.revision))) {
    h.pending.clear();
    const auto code=str(f,"code");
    std::lock_guard lock(snapshot_);
    if (startError_=="starting") startError_.clear();
    roomError_=code.empty() || code.size()>40 ? "other" : code;
    return true;
  }
  if (kind=="command-error" && str(f,"code")=="omc1_admission") {
    return f.integer("revision",0,h.revision-1) || reject();
  }
  if (kind=="command-error" && str(f,"code")=="omc1_receipt") {
    // Another seat may have settled the game. Keep waiting for the verdict
    // without extending the existing report deadline.
    if (roomLobby_) return true;
    return reject();
  }
  if (mode_=="queue" && kind=="omc1-offer")
    return (f.integer("revision",h.revision,h.revision) && omcSha256(omcDecodeBase64(str(f,"offer")))==offerDigest_) || reject();
  if (kind=="matchVoid" || kind=="match-result" || (kind=="result" && !roomLobby_ && mode_!="queue")) {
    if (!h.committed || str(f,"matchId")!=h.matchId) return true;
    // Classic rooms used result without a room or revision. Code rooms always
    // identify the exact offer, including on the second and later games.
    if (kind!="result" && (str(f,"room")!=(mode_=="queue"?room_:friendRoom_) || !f.integer("rev",h.revision,h.revision))) return true;
    if (kind=="match-result" && f.str("status")!="confirmed") return true;
    h.committed=false; // Never echo the verdict back as a new drop.
    if (roomLobby_) { nextLobby(); return true; }
    if (kind=="matchVoid" || f.flag("void")==true) {
      // A held cancellation can race the room verdict. Only an untaken
      // placement can go back to the search that Rooms has reopened.
      if (mode_=="queue" && phase_=="matched" && withdrawPlacement())
        failMatch("Couldn't start the group match.",true,"peer_no");
      else meshAbort(false);
    }
    else over(true);
    return true;
  }
  if (h.committed) return kind=="start" || kind=="omc1-commit" || kind=="omc1-offer";
  if (kind=="leave") {
    // A leave can precede the new revision's lobby. Invalidate the vote now.
    h.retired=true;
    if (roomLobby_) { std::lock_guard lock(snapshot_); lobbyStatus_.clear(); }
    return true;
  }
  if (kind=="welcome" || kind=="join" || kind=="back" || kind=="lobby")
    return hostedLobby(f) || reject();
  if (h.retired && (kind=="omc1-offer" || kind=="start" || kind=="omc1-commit")) return reject();
  if (kind=="omc1-offer") return hostedOffer(f) || reject();
  if (kind!="start" && kind!="omc1-commit") return false;
  // The first broadcast carries a per-socket grant in start.omc1. Rooms
  // replays the same grant as a flat omc1-commit on a repeated begin.
  const auto* grant=kind=="start"?f.get("omc1"):&f;
  if (!grant || h.claim.empty() || !unambiguous(*grant) || !grant->integer("revision",h.revision,h.revision) ||
      str(*grant,"claim")!=h.claim || str(*grant,"offer")!=h.encoded ||
      (kind=="start" && (str(f,"matchId")!=h.matchId || !f.integer("revision",h.revision,h.revision) ||
                         !hostedLobby(f))) || !meshCommit(*grant)) return reject();
  if (roomLobby_) h.grantDigest=grantDigest(*grant);
  h.committed=true;
  h.pending.clear();
  roomAt_=loop_.now();
  return false;
}

void Match::hostedReport(const std::string& receipt,const char* reason) {
  auto& h=*hosted_;
  if ((!conn_ && !(queueMesh() && droppedAt_)) || !h.committed || h.reportUntil) return;
  auto msg=Object().str("type",reason?"matchVoid":"matchReceipt").str("room",mode_=="queue"?room_:friendRoom_)
                   .num("rev",h.revision).str("matchId",h.matchId);
  if (reason) msg.str("reason",reason).num("frame",0); // No frame counter in the driver done callback.
  else msg.str("receipt",omcBase64(receipt));
  if (msg.text().size()>16384) return hostedReport({},"admission");
  h.reportUntil=loop_.now()+20000;
  if (queueMesh()) h.queueReport=msg.text();
  if (!queueMesh() || !droppedAt_) send(conn_,msg.text());
}
} // namespace ygonline
