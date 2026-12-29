// The room transports commit evidence and links. libomc owns authenticated
// HELLO, packet windows, LEAVEs, gameplay and the unanimous signed receipt.
#include "match.hpp"
#include "omc/omc1.h"
#include "omc/room_relay.h"
#include "omc_sign.hpp"
#include <array>
#include <atomic>
#include <cstring>
#include <set>

namespace ygonline {
namespace {
using V = json::Value;
std::string str(const V& v, const char* k) { return v.str(k).value_or(""); }
std::string decode(const std::string& hex) {
  if (hex.size()%2 || hex.find_first_not_of("0123456789abcdefABCDEF")!=std::string::npos) return {};
  std::string bytes(hex.size()/2,0);
  const auto d=[](char c){return c<='9'?c-'0':(c|32)-'a'+10;};
  for (size_t i=0;i<bytes.size();++i) bytes[i]=char(d(hex[i*2])*16+d(hex[i*2+1]));
  return bytes;
}
std::string raw(const V& v,const char* k) { return decode(str(v,k)); }
const uint8_t* u8(const std::string& s) { return reinterpret_cast<const uint8_t*>(s.data()); }
uint64_t number(const std::string& s) {
  uint64_t n=0;
  for (unsigned char b:s) n=n*256+b;
  return n;
}
// Canonical list reader. Consume exactly the expected keys, in order.
struct Ticket {
  const std::string& bytes;
  size_t at=0;
  std::string field(int key) {
    if (bytes.size()-at<5 || uint8_t(bytes[at])!=key) return {};
    const auto n=number(bytes.substr(at+1,4));
    if (n>bytes.size()-at-5) return {};
    at+=5+n;
    return bytes.substr(at-n,n);
  }
};
bool roster(const std::string& r,const std::string& p,const MatchConfig& config,omc_roster_v4& out) {
  if (r.size()<2 || p.size()!=4) return false;
  const auto* b=u8(r);
  const int n=b[0], m=b[1];
  if (n<2 || n>OMC_MAX_PEERS || m<n || (m==2 && !config.namedMesh()) || m>OMC_MAX_PORTS ||
      m<config.selected.minPlayers || m>config.selected.players || r.size()!=size_t(2+n+4*m)) return false;
  out.struct_size=sizeof out;
  out.n_peers=uint8_t(n); out.n_ports=uint8_t(m);
  uint8_t seats[OMC_MAX_PEERS]{};
  int last=-1;
  for (int i=0;i<m;i++) {
    const auto* row=b+2+n+4*i;
    auto& o=out.ports[i];
    o={row[0],row[1],row[2],row[3]};
    if (o.port<=last || o.port>=OMC_MAX_PORTS || o.peer_id>=n ||
        o.local_seat!=seats[o.peer_id]++ || o.local_seat>=config.selected.seatsPerComputer) return false;
    last=o.port;
    out.port_mask[o.peer_id]|=uint8_t(1u<<o.port);
  }
  for (int i=0;i<n;i++) if (!seats[i] || out.port_mask[i]!=b[2+i]) return false;
  const auto* policy=u8(p);
  out.policy={policy[0],policy[1],policy[2],policy[3]};
  return !policy[0] && policy[1]<=1 && policy[2]<=1 && policy[3]<=1 && !(policy[1] && policy[2]);
}
} // namespace

struct Match::Mesh {
  struct Route {
    Match* owner=nullptr; // only used by the room thread during omc_rr_* calls
    std::string connection;
    uint16_t id=0;
    bool opening=false, closed=false;
    int mine=-1, theirs=-1, minor=-1;
    omc_room_relay* relay=nullptr;
    omc_link pipe{};
    ~Route() {
      if (pipe.done) pipe.done(pipe.ctx);
      if (relay) omc_rr_free(relay);
    }
  };
  std::array<Route,OMC_MAX_PEERS> routes;
  std::shared_ptr<MatchChannel> direct;
  omc_config_v4 config{};
  omc_identity identity{};
  omc_pair_v4 pairs[OMC_MAX_PEERS-1]{};
  std::string ticket, prefix, digest, mode, profile, equiv, name, build, engineRelease;
  std::vector<Delegation> seats;
  uint8_t minor=0, cursor=0;
  bool complete=false, opened=false, settled=false, silent=false;
  std::atomic<bool> stopped{false}, finished{false};
  bool completionQueued=false, drained=false; // loop only
  ~Mesh() {
    crypto_wipe(&identity.session,sizeof identity.session);
    crypto_wipe(pairs,sizeof pairs);
  }
  bool packet(const void* p,size_t len,uint8_t src,uint8_t dst) const {
    const auto* b=static_cast<const uint8_t*>(p);
    return p && len>=34 && len<=OMC_PACKET && !std::memcmp(b,"OMC1",4) &&
           !std::memcmp(b+8,prefix.data(),8) && b[24]==src && b[25]==dst;
  }
  void send(uint8_t to,const void* p,size_t len) {
    if (silent || stopped || to>=config.roster.n_peers || to==config.local_peer ||
        !packet(p,len,config.local_peer,to)) return;
    auto& r=routes[to];
    if (r.id) direct->send(r.id,p,len);
    else r.pipe.send(r.pipe.ctx,p,len);
  }
  size_t read(uint8_t* from,uint8_t* path,void* out,size_t cap) {
    if (silent || stopped || !from || !path || !out) return 0;
    uint8_t buf[OMC_PACKET];
    // One shared direct FIFO plus one independent relay FIFO per remote.
    const auto n=config.roster.n_peers;
    for (int i=0;i<=n;++i) {
      uint8_t peer=cursor;
      cursor=uint8_t((cursor+1)%(n+1));
      const bool ring=peer==n;
      size_t len=0;
      if (ring && direct) {
        uint16_t id=0;
        len=direct->readAny(id,buf);
        if (!len || !id) continue;
        for (peer=0;peer<n && routes[peer].id!=id;peer++) {}
      } else if (!ring && routes[peer].pipe.read) {
        auto& pipe=routes[peer].pipe;
        len=pipe.read(pipe.ctx,buf,0);
      }
      if (!len || len>cap || peer>=n || !packet(buf,len,peer,config.local_peer)) continue;
      *from=peer; *path=ring?OMC_PATH_DIRECT:OMC_PATH_RELAY;
      std::memcpy(out,buf,len);
      return len;
    }
    return 0;
  }
};

bool Match::meshOffer(const V& f) {
  const auto* o=f.get("omc1");
  if (!o || !o->integer("major",1,1)) return false;
  meshStop(); // A replacement proposal never inherits another room's verdict fields.
  auto bytes=str(*o,"offer");
  if (!bytes.empty() && bytes.front()!='{') bytes=decode(bytes);
  if (!bytes.empty() && bytes.front()=='{') {
    // Validate the object but hash its original bytes, including whitespace.
    const auto offer=json::parse(bytes);
    if (!offer) return false;
    if (mode_=="queue" && offer->get("matchId")) {
      offerMatchId_=str(*offer,"matchId");
      if (offerMatchId_.size()!=36 || offerMatchId_.find_first_not_of("0123456789abcdefABCDEF-")!=std::string::npos ||
          str(*offer,"room").empty()) return false;
      for (size_t i=0;i<36;++i)
        if ((offerMatchId_[i]=='-')!=(i==8 || i==13 || i==18 || i==23)) return false;
      offerRoom_=str(*offer,"room");
      offerRevision_=offer->integer("revision",1,9007199254740991LL).value_or(0);
      if (!offerRevision_) return false;
    }
  }
  if (randomTeams() && offerMatchId_.empty()) return false;
  offerRoster_=raw(*o,"roster"); offerPolicy_=raw(*o,"policy");
  omc_roster_v4 r{};
  const auto* peers=o->get("peers");
  if (bytes.empty() || !roster(offerRoster_,offerPolicy_,active_,r) || !peers ||
      peers->array.size()!=r.n_peers || r.policy.friends!=(mode_!="queue") ||
      r.policy.queue!=(json::parseLoose(target_).value_or(V{}).flag("ranked")==true)) return false;
  offerPeers_.clear();
  for (const auto& peer:peers->array) {
    const auto& id=peer.string;
    if (id.empty() || id.size()>128 || id.find('\0')!=std::string::npos ||
        std::find(offerPeers_.begin(),offerPeers_.end(),id)!=offerPeers_.end()) return false;
    offerPeers_.push_back(id);
  }
  offerDigest_=omcSha256(bytes);
  return true;
}

bool Match::meshCommit(const V& f) {
  const auto* o=hosted_?&f:f.get("omc1");
  if (!o || (!hosted_ && !o->integer("major",1,1)) || offerDigest_.empty() || mesh_) return false;
  auto m=std::make_shared<Mesh>();
  auto& c=m->config;
  auto& r=c.roster;
  if (!roster(offerRoster_,offerPolicy_,active_,r)) return false;
  const auto slot=f.integer(hosted_?"machine":"slot",0,r.n_peers-1);
  if (!slot || (!me_.empty() && me_!=offerPeers_[*slot])) return false;
  c.struct_size=sizeof c; c.local_peer=uint8_t(*slot);
  m->ticket=raw(*o,"ticket");
  if (m->ticket.empty() || m->ticket.size()>16384 || findSeed_.size()!=32) return false;
  Ticket t{m->ticket};
  if (t.field(1)!=active_.issuerName) return false;
  const auto keyId=t.field(2);
  // D0 fixtures use the public prefix, YouGame's results keys use H(pub)[:8].
  if (keyId!=omcSha256(active_.issuerKey).substr(0,8) &&
      (hosted_ || keyId!=active_.issuerKey.substr(0,8))) return false;
  const auto id=t.field(3), game=t.field(4);
  m->profile=active_.profile.empty()?active_.slug+"@0":active_.profile;
  m->mode=active_.selected.id;
  if (!hosted_) m->equiv=matchEquiv(&f); // Hosted rooms require identical fingerprints.
  const auto fp=decode(active_.fingerprint);
  if (id.size()!=16 || fp.size()!=32 || game.size()<34 ||
      game.substr(32)!=m->profile+'\0'+m->mode || m->profile.empty() || m->profile.size()>63 ||
      m->mode.empty() || m->mode.size()>63 ||
      !std::all_of(m->mode.begin(),m->mode.end(),[](unsigned char ch){return ch>=32 && ch<=126;}) ||
      !std::all_of(m->profile.begin(),m->profile.end(),[](unsigned char ch){return ch>=32 && ch<=126;}) ||
      (game.substr(0,32)!=fp &&
      (!*slot || m->equiv.find(matchHex(game.substr(0,32)))==std::string::npos))) return false;
  const auto now=uint64_t(loop_.wall()/1000+guestSkew_);
  size_t local=0;
  bool late=false;
  std::set<std::string> players;
  for (int i=0;i<r.n_ports;i++) {
    const auto& row=r.ports[i];
    const auto seat=t.field(5);
    if (seat.size()!=35 || uint8_t(seat[0])!=row.peer_id || uint8_t(seat[1])!=row.local_seat ||
        uint8_t(seat[2])!=row.team_id || !players.insert(seat.substr(3)).second) return false;
    if (hosted_ && matchHex(seat.substr(3))!=hosted_->playerKeys[row.peer_id]) return false;
    if (row.peer_id==*slot) {
      if (local>=localSeats_.size() || localSeats_[local].player!=seat.substr(3)) return false;
      late|=localSeats_[local].expiry<now;
      ++local;
    }
  }
  const auto until=t.field(6);
  if (local!=localSeats_.size() || until.size()!=8 || (hosted_ && number(until)!=hosted_->deadline) ||
      t.field(7)!=offerRoster_ || t.field(8)!=offerPolicy_ || t.field(9)!=offerDigest_) return false;
  const auto signedBytes="omc1 ticket"+m->ticket.substr(0,t.at);
  const auto sig=t.field(15);
  if (sig.size()!=64 || t.at!=m->ticket.size() ||
      crypto_ed25519_check(u8(sig),u8(active_.issuerKey),u8(signedBytes),signedBytes.size())) return false;
  // A guest's time is corrected to the site's. An account has only this PC's clock to go by.
  if (late || number(until)<now || (hosted_ && now>=hosted_->deadline)) { clockOff_=!guest(); return false; }
  const auto* pairs=o->get("pairs");
  if (!pairs || pairs->array.size()!=size_t(r.n_peers-1)) return false;
  std::set<int> ids{int(*slot)};
  for (const auto& pair:pairs->array) {
    const auto peer=pair.integer(hosted_?"machine":"peer",0,r.n_peers-1);
    auto secret=raw(pair,"secret");
    bool valid=peer && ids.insert(int(*peer)).second && secret.size()==32 &&
               (!hosted_ || secret.find_first_not_of('\0')!=std::string::npos);
    for (size_t j=0;valid && j<c.n_pairs;j++)
      if (!std::memcmp(m->pairs[j].pair_secret,secret.data(),32)) valid=false;
    if (valid) {
      auto& p=m->pairs[c.n_pairs++];
      p.peer_id=uint8_t(*peer);
      std::memcpy(p.pair_secret,secret.data(),32);
    }
    crypto_wipe(secret.data(),secret.size());
    if (!valid) return false;
  }
  auto nonce=platform_.random(16);
  if (nonce.size()!=16) return false;
  auto& me=m->identity;
  std::memcpy(me.nonce,nonce.data(),16);
  std::memcpy(me.session.secret,findSeed_.data(),32);
  std::memcpy(me.session.id,OmcSession(findSeed_).publicKey().data(),32);
  m->seats=localSeats_;
  for (const auto& seat:m->seats) {
    auto& s=me.seats[me.n_seats++];
    std::memcpy(s.player,seat.player.data(),32); s.not_after=seat.expiry;
    std::memcpy(s.delegation,seat.signature.data(),64);
    if (!seat.voucher.empty()) {
      s.voucher[0]=seat.voucher.data(); s.voucher_len[0]=seat.voucher.size(); s.n_vouchers=1;
    }
  }
  m->name=accountName(); if (m->name.empty()) m->name="Player"; m->build=active_.copyBuild;
  c.me=&me; c.pairs=m->pairs; c.unix_time=now;
  c.ticket=me.ticket=m->ticket.data(); c.ticket_len=me.ticket_len=m->ticket.size();
  c.profile=m->profile.c_str(); c.mode=m->mode.c_str(); c.name=m->name.c_str(); c.build=m->build.c_str();
  c.equiv=m->equiv.empty()?nullptr:m->equiv.c_str();
  if (active_.engineRelease) {
    m->engineRelease=*active_.engineRelease;
    c.engine_release=m->engineRelease.c_str();
  }
  std::memcpy(c.issuer,active_.issuerKey.data(),32); std::memcpy(c.commit_digest,offerDigest_.data(),32);
  std::memcpy(c.fingerprint,fp.data(),32);
  m->prefix=id.substr(0,8); m->digest=matchHex(omcSha256(m->ticket)); m->minor=active_.maxMinor;
  m->silent=active_.peerFault==MatchConfig::PeerFault::Silent;
  for (int i=0;i<r.n_peers;i++) m->routes[i].connection=offerPeers_[i];
  if (!hosted_ && !offerMatchId_.empty()) {
    if (str(f,"matchId")!=offerMatchId_ || str(f,"room")!=offerRoom_ ||
        !o->integer("revision",offerRevision_,offerRevision_) || !o->integer("machine",*slot,*slot)) return false;
    auto& h=hosted_.emplace();
    h.revision=offerRevision_; h.matchId=offerMatchId_; h.committed=true;
  }
  player_=int(*slot); mesh_=std::move(m);
  return true;
}

void Match::meshDisconnected() {
  for (auto& route:mesh_->routes) if (route.relay) omc_rr_socket(route.relay,0);
  rejoin();
}

void Match::meshFrame(const V& f,const std::string& kind) {
  if (const auto* players=f.get("players")) roomPlayers_=*players;
  if (kind=="welcome") {
    me_=str(f,"me");
    roomRelay_=Object().str("t","welcome").raw("room",f.get("room")?dump(*f.get("room")):"{}").text();
  }
  if (hostedFrame(f,kind)) return;
  // Once a report is in flight, only the room verdict or its deadline ends the wait.
  if (mode_=="queue" && reportingRoom()) return;
  if (kind=="proposal" && phase_=="room" && !mesh_ && accepted_.empty()) {
    auto id=str(f,"id");
    if (decode(id).size()!=16 || !meshOffer(f)) return meshAbort(true);
    accepted_=id;
    return send(conn_,acceptFrame(id,active_.selected.id));
  }
  if (kind=="cancelled" && !mesh_ && str(f,"proposal")==accepted_) {
    accepted_.clear(); meshStop(); return;
  }
  if (kind=="go" && phase_=="room" && !mesh_) {
    if (accepted_.empty() || accepted_!=str(f,"proposal") || !meshCommit(f)) return meshAbort(true);
    accepted_.clear(); roomAt_=loop_.now();
  }
  // A different endpoint may reject its private commit before our first
  // LINK. Bind that failure to this attempt even while peers are arriving.
  if (kind=="msg" && f.get("d") && str(*f.get("d"),"k")=="failed" &&
      !offerDigest_.empty() && str(*f.get("d"),"commit_digest")==matchHex(offerDigest_) &&
      std::find(offerPeers_.begin(),offerPeers_.end(),str(f,"from"))!=offerPeers_.end())
    return meshAbort(str(*f.get("d"),"v")=="update_required");
  if (!mesh_) return;
  auto& m=*mesh_;
  const int n=m.config.roster.n_peers;
  if (kind=="welcome" && me_!=m.routes[player_].connection) return meshAbort(true);
  if (kind=="welcome" && queueMesh() && m.opened) {
    for (auto& route:m.routes) if (route.relay) omc_rr_frame(route.relay,roomRelay_.data(),roomRelay_.size());
  }
  const bool grant=kind=="go" || kind=="start" || kind=="omc1-commit";
  if (const auto* players=grant && roomPlayers_.type==V::Type::Array?&roomPlayers_:f.get("players")) {
    std::set<std::string> live;
    for (const auto& p:players->array) {
      const auto id=str(p,"id");
      const auto pos=std::find(offerPeers_.begin(),offerPeers_.end(),id);
      if (pos==offerPeers_.end() || !live.insert(id).second ||
          (p.get("peerId") && p.integer("peerId",0,n-1)!=pos-offerPeers_.begin())) return meshAbort(true);
    }
    if (queueMesh() && m.opened && (kind=="welcome" || kind=="back" || kind=="join") &&
        loop_.now()-linkAt_<=27000) {
      for (int i=0;i<n;i++) if (i!=player_ && m.routes[i].mine>=0 && live.count(m.routes[i].connection))
        meshVote(i);
    }
    if (int(live.size())!=n) {
      // After an empty restart a returning seat can be the first one back.
      if (queueMesh() && (kind=="welcome" || kind=="join" || kind=="back")) return;
      if (m.opened || kind=="leave") return meshAbort(false);
      return;
    }
    m.complete=true;
  }
  if (!m.opened && m.complete && !me_.empty()) meshOpen();
  if (!mesh_ || !m.opened || (kind!="msg" && kind!="omc")) return;
  const auto from=str(f,"from");
  const auto it=std::find(offerPeers_.begin(),offerPeers_.end(),from);
  if (it==offerPeers_.end() || from==me_) return;
  auto& route=m.routes[it-offerPeers_.begin()];
  const auto* d=f.get("d");
  if (kind=="omc" || (d && str(*d,"k")=="relay")) {
    const auto frame=dump(f);
    omc_rr_frame(route.relay,frame.data(),frame.size());
    return;
  }
  if (!d) return;
  const auto k=str(*d,"k");
  if (k!="link" || m.settled) return;
  const auto answer=str(*d,"v");
  const auto minor=d->integer("minor",0,255);
  if (!d->integer("major",1,1) || !minor || str(*d,"ticket")!=m.digest ||
      (answer!="yes" && answer!="no") ||
      (route.theirs>=0 && (route.theirs!=(answer=="yes") || route.minor!=*minor))) return meshAbort(true);
  route.theirs=answer=="yes"; route.minor=int(*minor);
  m.minor=std::min(m.minor,uint8_t(*minor));
  meshTick();
}

void Match::meshOpen() {
  auto& m=*mesh_;
  m.opened=true; linkAt_=loop_.now();
  stopPreparing(false);
  for (int i=0;i<m.config.roster.n_peers;i++) {
    if (i==player_) continue;
    auto& route=m.routes[i]; route.owner=this;
    omc_room_host host{};
    host.ctx=&route;
    host.send_frame=[](void* ctx,const char* frame,size_t len){
      auto& r=*static_cast<Mesh::Route*>(ctx);
      auto& owner=*r.owner;
      if (!owner.conn_) return -1;
      std::string line(frame,len);
      // libomc's legacy capability and carrier reports are broadcasts. Scope
      // both to this pair. Data already carries its destination.
      if (line.rfind("{\"t\":\"omc\"",0)!=0) line.insert(line.size()-1,",\"to\":"+json::quote(r.connection));
      owner.send(owner.conn_,line);
      return 0;
    };
    host.log=[](void* ctx,const char* line){static_cast<Mesh::Route*>(ctx)->owner->platform_.log(line);};
    route.relay=omc_rr_new(&host);
    if (!route.relay) return meshAbort(false);
    omc_rr_frame(route.relay,roomRelay_.data(),roomRelay_.size());
    omc_rr_peer(route.relay,route.connection.c_str());
  }
  if (active_.peerFault==MatchConfig::PeerFault::Drop) return meshAbort(false);
  if (!links_) return meshTick();
  opening_=true;
  ask("directAttach","{}",[this](const V& a){
    if (!mesh_ || mesh_->settled) return;
    opening_=false;
    const auto* handles=a.get("result");
    if (a.flag("ok")==true && handles) {
      const auto text=dump(*handles);
      if (!channel_ || channelHandles_!=text) { channel_=channelOpen_(*handles); channelHandles_=text; }
      mesh_->direct=channel_;
    }
    if (!mesh_->direct) return meshTick();
    for (int i=0;i<mesh_->config.roster.n_peers;i++) {
      if (i==player_ || mesh_->routes[i].mine>=0) continue;
      auto& route=mesh_->routes[i]; route.opening=true;
      ask("directOpen",Object().num("conn",conn_).str("peer",route.connection).text(),[this,i,local=localBroker()](const V& a){
        const auto* result=a.get("result");
        const auto id=result && a.flag("ok")==true?result->integer("link",1,65535).value_or(0):0;
        if (!mesh_ || mesh_->settled || mesh_->routes[i].mine>=0) return closeDirect(id,local);
        if (id) for (const auto& other:mesh_->routes) if (other.id==id) return meshAbort(true);
        mesh_->routes[i].opening=false;
        mesh_->routes[i].id=uint16_t(id);
        meshTick();
      });
    }
  });
}

void Match::meshVote(int peer) {
  const auto& r=mesh_->routes[peer];
  auto link=Object().str("k","link").str("v",r.mine?"yes":"no").num("major",1)
                    .num("minor",active_.maxMinor).str("ticket",mesh_->digest);
  send(conn_,Object().str("t","msg").str("to",r.connection).raw("d",link.text()).text());
}

void Match::meshTick() {
  if (!mesh_ || !mesh_->opened) return;
  auto& m=*mesh_;
  const int n=m.config.roster.n_peers;
  if (m.settled) {
    for (int i=0;i<n;i++) if (i!=player_) {
      auto& r=m.routes[i];
      if (r.id && (r.closed || m.direct->state(r.id)==MatchChannel::Closed) &&
          !(hosted_ && hosted_->reportUntil)) return meshAbort(false);
      if (r.pipe.ctx) omc_rr_pump(r.relay);
    }
    return;
  }
  const auto elapsed=loop_.now()-linkAt_;
  if (elapsed>27000) return meshAbort(false,true);
  bool all=true;
  for (int i=0;i<n;i++) {
    if (i==player_) continue;
    auto& r=m.routes[i];
    if (r.mine<0) {
      const auto state=r.closed?MatchChannel::Closed:r.id?m.direct->state(r.id):(opening_ || r.opening?MatchChannel::Connecting:MatchChannel::Closed);
      // Lower peer offers first. A higher peer answers only that pair's offer.
      if ((i>player_ || r.theirs>=0) && (state!=MatchChannel::Connecting || elapsed>=22000)) {
        r.mine=state==MatchChannel::Up;
        meshVote(i);
      }
    }
    // Only two yes answers commit this pair to direct. A close may arrive
    // before the other answer or while another pair is still negotiating.
    if (r.mine==1 && r.theirs==1 && (r.closed || m.direct->state(r.id)==MatchChannel::Closed))
      return meshAbort(false);
    if (r.mine<0 || r.theirs<0) all=false;
  }
  if (!all) return;
  { std::lock_guard lock(snapshot_); if (!given_.expired()) return; }
  for (int i=0;i<n;i++) {
    if (i==player_) continue;
    auto& r=m.routes[i];
    const int result=omc_rr_start(r.relay,r.mine,r.theirs,nullptr,&r.pipe);
    if (result<0) return meshAbort(false);
    if (result==1 && r.id) closeDirect(std::exchange(r.id,0),localBroker());
  }
  m.settled=true;
  before_.clear();
  if (!config_.dataDir.empty())
    for (auto& path:platform_.listFiles(config_.dataDir+"/Receipts",".receipt")) before_.insert(std::move(path));
  std::lock_guard lock(snapshot_);
  if (runningFind_!=requestedFind_) return;
  readyMesh_=mesh_; handed_=false; taken_=failed_=false;
  phase_=shownPhase_="matched"; text_="Match ready."; ++shown_;
  status_=Object().str("phase",phase_).str("text",text_).flag("queued",false).num("major",1).num("minor",m.minor).text();
}

bool Match::meshClosed(int64_t id) {
  if (!mesh_ || !id) return false;
  for (auto& route:mesh_->routes) if (route.id==id) {
    route.closed=true;
    meshTick();
    return true;
  }
  return false;
}
void Match::meshAbort(bool admission,bool timeout) {
  if (!admission && !timeout && (roomLobby_ || queueMesh()) && hosted_ && hosted_->committed && phase_=="matched" && conn_) {
    // A peer can close its link before the room broadcasts the verdict.
    // hostedReport preserves an existing report and its deadline.
    hostedReport({},"drop");
    return;
  }
  const std::string why=admission?"update_required":"void_all";
  if (hosted_) hostedReport({},admission?"admission":timeout && mode_=="queue"?"timeout":"drop");
  else if (conn_ && phase_!="queue" && !offerDigest_.empty()) {
    auto failure=Object().str("k","failed").str("v",why).str("commit_digest",matchHex(offerDigest_));
    send(conn_,Object().str("t","msg").raw("d",failure.text()).text());
  }
  if (mode_=="queue" && phase_=="room" && !room_.empty() && mesh_)
    return failMatch("Couldn't start the group match.",true,"peer_no");
  if (phase_=="queue" && !accepted_.empty())
    send(conn_,Object().str("type","didnt-start").str("proposal",accepted_).str("reason",why).text());
  const bool clock=std::exchange(clockOff_,false);
  const std::string message=clock?CLOCK_OFF:mode_!="queue"?why:admission?"Update your game to play this mode.":"The group match ended.";
  if (phase_=="matched" || phase_=="queue") tellMatchFailed(message,why.c_str());
  fail(message,why.c_str(),clock?"clock":"other");
}
void Match::meshEnd() {
  if (hosted_) {
    hostedReport({},"drop"); // Explicit cancel or shutdown after commitment.
    hosted_.reset();
  }
  meshStop();
  roomRelay_.clear(); roomPlayers_=V{};
}
void Match::meshStop() {
  opening_=false;
  if (mesh_) {
    mesh_->stopped=true;
    for (auto& route:mesh_->routes) {
      if (route.relay) omc_rr_end(route.relay);
      if (route.id) closeDirect(route.id,localBroker());
    }
    mesh_.reset();
  }
  offerMatchId_.clear(); offerRoom_.clear(); offerRevision_=0;
  offerDigest_.clear(); offerRoster_.clear(); offerPolicy_.clear(); offerPeers_.clear();
}
bool Match::meshDone(bool closing) {
  if (!mesh_ || !mesh_->finished) return false;
  if (!closing && hosted_ && hosted_->reportUntil) return false;
  // done() can race a timer after Loop::turn took its batch. Put a marker
  // behind receipts already posted by the driver. Close is itself posted.
  // A driver may outlive the session, so only the loop posts this marker.
  if (closing || mesh_->drained) return true;
  if (!mesh_->completionQueued) {
    loop_.post([m=mesh_]{m->drained=true;});
    mesh_->completionQueued=true;
  }
  return false;
}

bool Match::currentReceipt(const std::string& bytes) const {
  // The uploader verifies results. Here we only associate a driver's
  // asynchronous callback or file with this launch.
  Ticket receipt{bytes};
  const auto part=receipt.field(1);
  if (part.empty()) return false;
  if (!signedTicket_.empty()) {
    receipt.field(2);
    while (!receipt.field(3).empty()) {}
    const auto placement=receipt.field(4);
    if (!placement.empty()) return placement==signedTicket_;
  }
  if (resultKey_.size()!=32 || (player_!=0 && player_!=1)) return false;
  Ticket roster{part};
  if (roster.field(1)!=std::string(1,1)) return false;
  for (int k=2;k<5;++k) if (roster.field(k).empty()) return false;
  const auto host=roster.field(5), guest=roster.field(6);
  if (host.size()!=32 || guest.size()!=32) return false;
  if ((player_?guest:host)==resultKey_) return true;
  // A driver can play with its own key if the seat proof was unavailable.
  // Exclude a known late result even when the previous seat was on the other side.
  return lastResultKey_.empty() || (host!=lastResultKey_ && guest!=lastResultKey_);
}

bool Match::hostedReceipt(const std::string& bytes) {
  if (!mesh_ || !hosted_->committed || hosted_->reportUntil) return false;
  // A late driver callback or a file from another match cannot end this room.
  // Rooms verifies signatures and placements. Check the ticket and FFA port rows here.
  Ticket proof{bytes};
  const auto part=proof.field(1), result=proof.field(2);
  if (part.empty() || result.empty()) return false;
  if (active_.freeForAll()) {
    Ticket participation{part};
    if (participation.field(1).empty() || participation.field(2)!=mesh_->profile ||
        participation.field(3)!=mesh_->mode || participation.field(4)!=offerRoster_ ||
        result.size()!=53+4*10 || result[52]!=4) return false;
    for (int port=0;port<4;port++)
      if (result.compare(53+10*port,4,offerRoster_,6+4*port,4)!=0) return false;
  }
  for (int i=0;i<mesh_->config.roster.n_ports;i++)
    if (proof.field(3).size()!=73) return false;
  if (proof.field(4)!=mesh_->ticket) return false;
  hostedReport(bytes,nullptr);
  return true;
}

int Match::takeMesh(void* config,void* callbacks,unsigned char* minor) {
  if (!config || !callbacks || !minor) return -1;
  auto& c=*static_cast<omc_config_v4*>(config);
  auto& cb=*static_cast<omc_callbacks_v4*>(callbacks);
  if (c.struct_size!=sizeof c || c.roster.struct_size!=sizeof c.roster || cb.struct_size!=sizeof cb) return -1;
  std::lock_guard lock(snapshot_);
  if (failed_) return -1;
  if (runningFind_!=requestedFind_ || !readyMesh_ || handed_ || phase_!="matched") return 0;
  using Holder=std::shared_ptr<Mesh>;
  auto* holder=new Holder(readyMesh_);
  c=readyMesh_->config; *minor=readyMesh_->minor;
  cb={}; cb.struct_size=sizeof cb; cb.ctx=holder;
  cb.send=[](void* ctx,uint8_t to,const void* bytes,size_t n){(*static_cast<Holder*>(ctx))->send(to,bytes,n);};
  cb.read=[](void* ctx,uint8_t* from,uint8_t* path,void* out,size_t cap){
    return (*static_cast<Holder*>(ctx))->read(from,path,out,cap);
  };
  cb.done=[](void* ctx){
    auto* held=static_cast<Holder*>(ctx);
    (*held)->finished=true; delete held;
  };
  handed_=taken_=true; given_=readyMesh_;
  return 1;
}
} // namespace ygonline
